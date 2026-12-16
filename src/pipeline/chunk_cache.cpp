#include "pipeline/chunk_cache.hpp"

#include "core/logger.hpp"
#include "pipeline/stream_wait.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <system_error>
#include <thread>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#else
#include <fcntl.h>
#ifdef __linux__
#include <linux/falloc.h>
#endif
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace wowee {
namespace pipeline {

namespace fs = std::filesystem;

namespace {
thread_local uint64_t t_fetches = 0;
}

uint64_t ChunkCache::threadFetchCount() { return t_fetches; }

namespace {
std::atomic<uint32_t> g_run{1};
constexpr const char* kUseMagic = "wowee-chunk-use 1";
}

void ChunkCache::setRun(uint32_t run) { g_run = run; }

namespace {
std::atomic<uint64_t> g_diskBytes{0};
std::atomic<uint64_t> g_diskLimit{0};
std::atomic<uint64_t> g_memoryBytes{0};
// The private memory chunks past the limit may take: 256 MiB, about a zone's
// worth (a new zone fetched 300-400 MB in the streaming proofs, of which the
// textures and models are most), small beside what the client holds anyway.
std::atomic<uint64_t> g_memoryLimit{256ull * 1024 * 1024};
}

void ChunkCache::setDiskLimit(uint64_t bytes) { g_diskLimit = bytes; }
uint64_t ChunkCache::diskLimit() { return g_diskLimit.load(); }
uint64_t ChunkCache::diskBytes() { return g_diskBytes.load(); }
uint64_t ChunkCache::memoryBytes() { return g_memoryBytes.load(); }
void ChunkCache::setMemoryLimit(uint64_t bytes) { g_memoryLimit = bytes; }

bool ChunkCache::readMemory(uint64_t offset, uint64_t length, uint8_t* dst) const {
    // Every read of a streamed archive asks; almost always nothing is held.
    if (length == 0 || memoryChunks_.load(std::memory_order_acquire) == 0) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (chunk_ == 0 || offset >= size_) return false;
    const uint64_t end = offset + std::min(length, size_ - offset);
    bool any = false;
    for (auto it = memory_.lower_bound(offset / chunk_); it != memory_.end(); ++it) {
        const uint64_t chunkStart = it->first * chunk_;
        if (chunkStart >= end) break;
        any = true;
        if (!dst) return true;
        const uint64_t from = std::max(offset, chunkStart);
        const uint64_t to = std::min<uint64_t>(end, chunkStart + it->second.size());
        if (to > from) std::memcpy(dst + (from - offset), it->second.data() + (from - chunkStart), to - from);
    }
    return any;
}

void ChunkCache::dropMemory() {
    uint64_t freed = 0;
    for (const auto& [c, bytes] : memory_) {
        freed += bytes.size();
        if (c < inMemory_.size()) inMemory_[static_cast<size_t>(c)] = 0;
    }
    memory_.clear();
    memoryChunks_.store(0, std::memory_order_release);
    g_memoryBytes -= freed;
}

uint64_t ChunkCache::chunksInMemory() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return memory_.size();
}

// ---- bitmap --------------------------------------------------------------------

namespace {
constexpr const char* kIndexMagic = "wowee-chunks 1";
}

void ChunkBitmap::reset(uint64_t fileSize, uint32_t chunkSize, const std::string& identity) {
    size_ = fileSize;
    chunk_ = chunkSize;
    count_ = chunkSize ? (fileSize + chunkSize - 1) / chunkSize : 0;
    identity_ = identity;
    bits_.assign(static_cast<size_t>((count_ + 7) / 8), 0);
}

bool ChunkBitmap::has(uint64_t c) const {
    return c < count_ && (bits_[static_cast<size_t>(c / 8)] & (1u << (c % 8))) != 0;
}

void ChunkBitmap::set(uint64_t c) {
    if (c < count_) bits_[static_cast<size_t>(c / 8)] |= static_cast<uint8_t>(1u << (c % 8));
}

void ChunkBitmap::unset(uint64_t c) {
    if (c < count_) bits_[static_cast<size_t>(c / 8)] &= static_cast<uint8_t>(~(1u << (c % 8)));
}

uint64_t ChunkBitmap::present() const {
    uint64_t n = 0;
    for (uint8_t b : bits_) {
        for (; b; b &= static_cast<uint8_t>(b - 1)) ++n;
    }
    return n;
}

bool ChunkBitmap::save(const std::string& path) const {
    // Written beside and renamed over, so a crash mid-write leaves the old
    // bitmap rather than half of one.
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << kIndexMagic << '\n' << size_ << ' ' << chunk_ << ' ' << count_ << ' '
            << (identity_.empty() ? std::string("-") : identity_) << '\n';
        out.write(reinterpret_cast<const char*>(bits_.data()), static_cast<std::streamsize>(bits_.size()));
        if (!out) return false;
    }
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(path, ec);
        fs::rename(tmp, path, ec);
    }
    return !ec;
}

bool ChunkBitmap::load(const std::string& path, uint64_t fileSize, uint32_t chunkSize,
                       const std::string& identity) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::string magic, line;
    if (!std::getline(in, magic) || magic != kIndexMagic) return false;
    if (!std::getline(in, line)) return false;
    std::istringstream hs(line);
    uint64_t size = 0, count = 0;
    uint32_t chunk = 0;
    std::string id;
    if (!(hs >> size >> chunk >> count >> id)) return false;
    if (id == "-") id.clear();
    if (size != fileSize || chunk != chunkSize || id != identity || chunk == 0 ||
        count != (size + chunk - 1) / chunk) {
        return false;
    }
    std::vector<uint8_t> bits(static_cast<size_t>((count + 7) / 8));
    in.read(reinterpret_cast<char*>(bits.data()), static_cast<std::streamsize>(bits.size()));
    if (in.gcount() != static_cast<std::streamsize>(bits.size())) return false;
    size_ = size;
    chunk_ = chunk;
    count_ = count;
    identity_ = id;
    bits_ = std::move(bits);
    return true;
}

// ---- cache ---------------------------------------------------------------------

namespace {
// The background fetch of ranges a read under a NoWait did not wait for
// (stream_wait.hpp). The newest first: what was asked for last is nearest to
// where the player is now. Never destroyed - a cache going away waits here
// for a fetch of its own to finish (forget), and that may be at exit.
class Filler {
public:
    static Filler& get() {
        static Filler* filler = new Filler();
        return *filler;
    }

    void add(ChunkCache* cache, uint64_t offset, uint64_t length) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto it = jobs_.begin(); it != jobs_.end(); ++it) {
                if (it->cache == cache && it->offset == offset && it->length == length) {
                    jobs_.erase(it);
                    break;
                }
            }
            jobs_.push_front({cache, offset, length});
            // A long flight asks for more than can come; what was asked for
            // longest ago is furthest behind and is asked for again if wanted.
            while (jobs_.size() > kMaxJobs) jobs_.pop_back();
            if (threads_.empty()) {
                busy_.assign(kThreads, nullptr);
                for (size_t i = 0; i < kThreads; ++i) threads_.emplace_back([this, i] { run(i); });
                for (auto& t : threads_) t.detach();
            }
        }
        wake_.notify_one();
    }

    /// Drops the jobs of a cache going away and waits out its fetch.
    void forget(ChunkCache* cache) {
        std::unique_lock<std::mutex> lock(mutex_);
        for (auto it = jobs_.begin(); it != jobs_.end();) {
            if (it->cache == cache) it = jobs_.erase(it);
            else ++it;
        }
        idle_.wait(lock, [&] { return std::find(busy_.begin(), busy_.end(), cache) == busy_.end(); });
    }

    size_t pending() {
        std::lock_guard<std::mutex> lock(mutex_);
        size_t n = jobs_.size();
        for (ChunkCache* c : busy_) n += c ? 1 : 0;
        return n;
    }

private:
    struct Job {
        ChunkCache* cache;
        uint64_t offset, length;
    };
    static constexpr size_t kThreads = 2;
    static constexpr size_t kMaxJobs = 1024;

    void run(size_t index) {
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            wake_.wait(lock, [&] { return !jobs_.empty(); });
            const Job job = jobs_.front();
            jobs_.pop_front();
            busy_[index] = job.cache;
            lock.unlock();
            (void)job.cache->ensure(job.offset, job.length);
            lock.lock();
            busy_[index] = nullptr;
            idle_.notify_all();
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_, idle_;
    std::deque<Job> jobs_;
    std::vector<ChunkCache*> busy_;
    std::vector<std::thread> threads_;
};
}  // namespace

size_t ChunkCache::backgroundPending() { return Filler::get().pending(); }

ChunkCache::~ChunkCache() {
    Filler::get().forget(this);
    g_diskBytes -= diskCounted_;
    uint64_t memory = 0;
    for (const auto& [c, bytes] : memory_) memory += bytes.size();
    g_memoryBytes -= memory;
#ifdef _WIN32
    if (file_) CloseHandle(static_cast<HANDLE>(file_));
#else
    if (fd_ >= 0) ::close(fd_);
#endif
}

bool ChunkCache::open(const std::string& dataPath, uint64_t fileSize, uint32_t chunkSize,
                      const std::string& identity, Fetcher fetcher) {
    std::lock_guard<std::mutex> lock(mutex_);
    path_ = dataPath;
    indexPath_ = dataPath + ".idx";
    size_ = fileSize;
    chunk_ = chunkSize;
    fetcher_ = std::move(fetcher);
    std::error_code ec;
    fs::create_directories(fs::path(dataPath).parent_path(), ec);

    const bool known = bitmap_.load(indexPath_, fileSize, chunkSize, identity);
    if (!known) {
        // Another version of the file, or none yet: what the copy holds is
        // not to be trusted, so it starts over empty.
        bitmap_.reset(fileSize, chunkSize, identity);
        fs::remove(dataPath, ec);
    }

#ifdef _WIN32
    HANDLE h = CreateFileW(fs::path(dataPath).wstring().c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    file_ = h;
    // Sparse, so a copy of a 3 GB archive takes the room of what was read.
    DWORD ret = 0;
    DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &ret, nullptr);
    LARGE_INTEGER cur{};
    GetFileSizeEx(h, &cur);
    if (static_cast<uint64_t>(cur.QuadPart) != fileSize) {
        LARGE_INTEGER want{};
        want.QuadPart = static_cast<LONGLONG>(fileSize);
        if (!SetFilePointerEx(h, want, nullptr, FILE_BEGIN) || !SetEndOfFile(h)) return false;
    }
#else
    fd_ = ::open(dataPath.c_str(), O_RDWR | O_CREAT, 0600);
    if (fd_ < 0) return false;
    struct stat st{};
    if (fstat(fd_, &st) != 0) return false;
    if (static_cast<uint64_t>(st.st_size) != fileSize &&
        ftruncate(fd_, static_cast<off_t>(fileSize)) != 0) {
        return false;
    }
#endif
    if (!known) bitmap_.save(indexPath_);

    // The chunks' last-read runs. Missing or for another size: what is held
    // counts as read before any run (0), the first to go.
    dropMemory();
    inMemory_.assign(static_cast<size_t>(bitmap_.chunkCount()), 0);
    {
        // This copy's bytes in the shared on-disk count (the limit's).
        const uint64_t count = bitmap_.chunkCount();
        uint64_t held = bitmap_.present() * chunk_;
        if (count && bitmap_.has(count - 1)) held -= count * chunk_ - size_;
        g_diskBytes -= diskCounted_;
        diskCounted_ = held;
        g_diskBytes += diskCounted_;
    }
    usePath_ = dataPath + ".use";
    lastUse_.assign(static_cast<size_t>(bitmap_.chunkCount()), 0);
    useDirty_ = false;
    if (known) {
        std::ifstream in(usePath_, std::ios::binary);
        std::string magic, line;
        uint64_t count = 0;
        if (in && std::getline(in, magic) && magic == kUseMagic && std::getline(in, line) &&
            (std::istringstream(line) >> count) && count == lastUse_.size()) {
            in.read(reinterpret_cast<char*>(lastUse_.data()),
                    static_cast<std::streamsize>(lastUse_.size() * sizeof(uint32_t)));
            if (in.gcount() != static_cast<std::streamsize>(lastUse_.size() * sizeof(uint32_t))) {
                std::fill(lastUse_.begin(), lastUse_.end(), 0u);
            }
        }
    }
    return true;
}

bool ChunkCache::saveUse() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!useDirty_ || usePath_.empty()) return true;
    const std::string tmp = usePath_ + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << kUseMagic << '\n' << lastUse_.size() << '\n';
        out.write(reinterpret_cast<const char*>(lastUse_.data()),
                  static_cast<std::streamsize>(lastUse_.size() * sizeof(uint32_t)));
        if (!out) return false;
    }
    std::error_code ec;
    fs::rename(tmp, usePath_, ec);
    if (ec) {
        fs::remove(usePath_, ec);
        fs::rename(tmp, usePath_, ec);
    }
    if (!ec) useDirty_ = false;
    return !ec;
}

void ChunkCache::addBytesByLastUse(std::map<uint32_t, uint64_t>& out) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t count = bitmap_.chunkCount();
    for (uint64_t c = 0; c < count; ++c) {
        if (!bitmap_.has(c)) continue;
        const uint64_t bytes = c + 1 == count ? size_ - c * chunk_ : chunk_;
        out[lastUse_[static_cast<size_t>(c)]] += bytes;
    }
}

uint64_t ChunkCache::dropReadBefore(uint32_t cutoff) {
    std::lock_guard<std::mutex> lock(mutex_);
    // Chunks in flight are not present, so none of them is dropped here.
    const uint64_t count = bitmap_.chunkCount();
    std::vector<uint64_t> drop;
    for (uint64_t c = 0; c < count; ++c) {
        if (bitmap_.has(c) && lastUse_[static_cast<size_t>(c)] < cutoff) drop.push_back(c);
    }
    if (drop.empty()) return 0;
    // The bitmap first: a crash before the holes are punched leaves bytes on
    // disk that are not marked, which costs a fetch, never the reverse.
    for (uint64_t c : drop) bitmap_.unset(c);
    bitmap_.save(indexPath_);
    uint64_t freed = 0;
    for (size_t i = 0; i < drop.size();) {
        size_t j = i;
        while (j + 1 < drop.size() && drop[j + 1] == drop[j] + 1) ++j;
        const uint64_t from = drop[i] * chunk_;
        const uint64_t to = std::min<uint64_t>((drop[j] + 1) * chunk_, size_);
        punchHole(from, to - from);
        freed += to - from;
        i = j + 1;
    }
    diskCounted_ -= freed;
    g_diskBytes -= freed;
    return freed;
}

void ChunkCache::punchHole(uint64_t offset, uint64_t length) {
#ifdef _WIN32
    FILE_ZERO_DATA_INFORMATION zero{};
    zero.FileOffset.QuadPart = static_cast<LONGLONG>(offset);
    zero.BeyondFinalZero.QuadPart = static_cast<LONGLONG>(offset + length);
    DWORD ret = 0;
    DeviceIoControl(static_cast<HANDLE>(file_), FSCTL_SET_ZERO_DATA, &zero, sizeof(zero), nullptr, 0,
                    &ret, nullptr);
#elif defined(__linux__)
    fallocate(fd_, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(offset),
              static_cast<off_t>(length));
#elif defined(__APPLE__)
    fpunchhole_t hole{};
    hole.fp_offset = static_cast<off_t>(offset);
    hole.fp_length = static_cast<off_t>(length);
    fcntl(fd_, F_PUNCHHOLE, &hole);
#else
    // No way to give the room back here: the chunks are unmarked all the
    // same and fetched again when read.
    (void)offset;
    (void)length;
#endif
}

bool ChunkCache::writeAt(uint64_t offset, const uint8_t* data, size_t length) {
#ifdef _WIN32
    HANDLE h = static_cast<HANDLE>(file_);
    size_t done = 0;
    while (done < length) {
        OVERLAPPED ov{};
        const uint64_t at = offset + done;
        ov.Offset = static_cast<DWORD>(at & 0xFFFFFFFFu);
        ov.OffsetHigh = static_cast<DWORD>(at >> 32);
        const DWORD want = static_cast<DWORD>(std::min<size_t>(length - done, 1u << 30));
        DWORD wrote = 0;
        if (!WriteFile(h, data + done, want, &wrote, &ov) || wrote == 0) return false;
        done += wrote;
    }
    return true;
#else
    size_t done = 0;
    while (done < length) {
        const ssize_t n = ::pwrite(fd_, data + done, length - done, static_cast<off_t>(offset + done));
        if (n <= 0) return false;
        done += static_cast<size_t>(n);
    }
    return true;
#endif
}

bool ChunkCache::ensure(uint64_t offset, uint64_t length) {
    if (length == 0) return true;
    std::unique_lock<std::mutex> lock(mutex_);
    if (offset >= size_ || length > size_ - offset || chunk_ == 0) return false;
    const uint64_t first = offset / chunk_;
    const uint64_t last = (offset + length - 1) / chunk_;
    const uint64_t perRequest = std::max<uint64_t>(1, kMaxRequestBytes / chunk_);
    const uint64_t epoch0 = failedEpoch_;
    // This run read these chunks (the size limit's "last read").
    const uint32_t run = g_run.load(std::memory_order_relaxed);
    for (uint64_t k = first; k <= last && k < lastUse_.size(); ++k) {
        if (lastUse_[static_cast<size_t>(k)] != run) {
            lastUse_[static_cast<size_t>(k)] = run;
            useDirty_ = true;
        }
    }
    if (stream_wait::noWait()) {
        // Not waited for, neither a fetch of its own nor one another reader
        // has under way: whatever is missing goes to the background fetch.
        for (uint64_t c = first; c <= last; ++c) {
            if (present(c)) continue;
            lock.unlock();
            Filler::get().add(this, offset, length);
            stream_wait::noteDeferred();
            return false;
        }
        return true;
    }
    // A thread with a pump (stream_wait::PumpWhileWaiting: the loading screen
    // on a phone) does not sit in the wait: its fetch runs beside it, and the
    // pump is called at least this often until the bytes are here.
    constexpr auto kPumpEvery = std::chrono::milliseconds(33);
    const bool pumps = stream_wait::canPump();
    auto lastPump = std::chrono::steady_clock::now();
    const auto pumpIfDue = [&] {
        const auto now = std::chrono::steady_clock::now();
        if (now - lastPump < kPumpEvery) return;
        // A frame that fails is no reason to leave the chunks claimed below
        // in flight for ever (every other reader of them would hang).
        try {
            stream_wait::pump();
        } catch (...) {
        }
        lastPump = std::chrono::steady_clock::now();
    };
    for (;;) {
        // The first chunk still missing that nobody is fetching: claim the
        // run of missing chunks from there and fetch it without the lock, so
        // other readers of this file go on (and fetch other runs) meanwhile.
        bool waiting = false;
        uint64_t c = first;
        for (; c <= last; ++c) {
            if (present(c)) continue;
            if (inFlight_.count(c)) { waiting = true; continue; }
            break;
        }
        if (c > last) {
            if (!waiting) return true;
            if (pumps) {
                (void)inFlightDone_.wait_for(lock, kPumpEvery);
                lock.unlock();
                pumpIfDue();
                lock.lock();
            } else {
                inFlightDone_.wait(lock);
            }
            // Another reader's fetch of these chunks failed: this read takes
            // them on itself (the loop claims them), a few times at most.
            if (failedEpoch_ - epoch0 > 2) return false;
            continue;
        }
        uint64_t end = c;
        while (end + 1 <= last && !present(end + 1) && !inFlight_.count(end + 1) &&
               end + 1 - c < perRequest) {
            ++end;
        }
        for (uint64_t k = c; k <= end; ++k) inFlight_.insert(k);
        const uint64_t from = c * chunk_;
        const uint64_t to = std::min<uint64_t>((end + 1) * chunk_, size_);
        lock.unlock();

        std::vector<uint8_t> bytes;
        std::string error;
        bool ok = false;
        bool fetched = false;
        if (pumps && fetcher_) {
            try {
                auto fetch = std::async(std::launch::async,
                                        [&] { return fetcher_(from, to - from, bytes, error); });
                const auto waitStart = std::chrono::steady_clock::now();
                bool said = false;
                while (fetch.wait_for(kPumpEvery) != std::future_status::ready) {
                    pumpIfDue();
                    // A long one is said in the log while it lasts: a load
                    // that ends with no crash report shows what it waited on.
                    if (!said && std::chrono::steady_clock::now() - waitStart >= std::chrono::milliseconds(500)) {
                        said = true;
                        LOG_WARNING("Loading: waiting on stream fetch ", fs::path(path_).filename().string(),
                                    " bytes ", from, "-", to, " (", Filler::get().pending(),
                                    " background fetches pending)");
                    }
                }
                ok = fetch.get();
                fetched = true;
                if (said) {
                    LOG_WARNING("Loading: stream fetch ", fs::path(path_).filename().string(), " done after ",
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - waitStart).count(),
                                " ms", ok ? "" : " (failed)");
                }
            } catch (const std::system_error&) {
                // No thread to be had: fetched here, as without a pump.
            }
        }
        if (!fetched) ok = fetcher_ && fetcher_(from, to - from, bytes, error);
        ok = ok && bytes.size() == to - from;
        // Past the disk limit: held in memory (memory_), not written to the
        // copy. Only chunks no reader has yet - they are in flight, so every
        // reader of them waits until they are in memory_ below.
        bool toMemory = false;
        if (ok) {
            const uint64_t limit = g_diskLimit.load();
            if (limit != 0 && g_diskBytes.load() + bytes.size() > limit) {
                const uint64_t mem = g_memoryBytes.fetch_add(bytes.size());
                if (mem + bytes.size() <= g_memoryLimit.load()) {
                    toMemory = true;
                } else {
                    g_memoryBytes -= bytes.size();
                }
            }
        }
        if (ok && !toMemory && !writeAt(from, bytes.data(), bytes.size())) {
            ok = false;
            error = "could not write the cache copy";
        }

        lock.lock();
        for (uint64_t k = c; k <= end; ++k) inFlight_.erase(k);
        if (ok) {
            ++t_fetches;
            stream_wait::noteFetch();
            ++requests_;
            fetched_ += bytes.size();
            if (toMemory) {
                for (uint64_t k = c; k <= end; ++k) {
                    const uint64_t at = (k - c) * chunk_;
                    const uint64_t n = std::min<uint64_t>(chunk_, bytes.size() - at);
                    memory_[k].assign(bytes.begin() + static_cast<std::ptrdiff_t>(at),
                                      bytes.begin() + static_cast<std::ptrdiff_t>(at + n));
                    inMemory_[static_cast<size_t>(k)] = 1;
                }
                memoryChunks_.store(memory_.size(), std::memory_order_release);
            } else {
                if (g_diskLimit.load() != 0 && g_diskBytes.load() + bytes.size() > g_diskLimit.load() &&
                    !loggedMemoryFull_) {
                    loggedMemoryFull_ = true;
                    LOG_WARNING("STREAM: cache limit reached and the memory for chunks past it is full; ",
                                fs::path(path_).filename().string(), " writes to disk past the limit");
                }
                for (uint64_t k = c; k <= end; ++k) bitmap_.set(k);
                bitmap_.save(indexPath_);
                diskCounted_ += bytes.size();
                g_diskBytes += bytes.size();
            }
        } else {
            ++failedEpoch_;
            if (!loggedFailure_) {
                LOG_WARNING("STREAM: could not fetch ", fs::path(path_).filename().string(), " bytes ",
                            from, "-", to, ": ", error.empty() ? std::string("short reply") : error);
                loggedFailure_ = true;
            }
        }
        inFlightDone_.notify_all();
        if (!ok) return false;
    }
}

uint64_t ChunkCache::chunksPresent() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return bitmap_.present();
}

uint64_t ChunkCache::bytesPresent() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t count = bitmap_.chunkCount();
    if (count == 0) return 0;
    uint64_t bytes = bitmap_.present() * chunk_;
    // The last chunk is short when the size is not a multiple of the chunk.
    if (bitmap_.has(count - 1)) bytes -= count * chunk_ - size_;
    return bytes;
}

bool ChunkCache::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!inFlight_.empty()) return false;
    const std::string identity = bitmap_.identity();
    bitmap_.reset(size_, chunk_, identity);
    g_diskBytes -= diskCounted_;
    diskCounted_ = 0;
    std::fill(lastUse_.begin(), lastUse_.end(), 0u);
    useDirty_ = true;
    dropMemory();
    // The bitmap first: a crash between the two leaves chunks that are on
    // disk but not marked, which costs a fetch, never the reverse.
    const bool saved = bitmap_.save(indexPath_);
#ifdef _WIN32
    HANDLE h = static_cast<HANDLE>(file_);
    if (!h) return false;
    LARGE_INTEGER zero{};
    LARGE_INTEGER want{};
    want.QuadPart = static_cast<LONGLONG>(size_);
    const bool cut = SetFilePointerEx(h, zero, nullptr, FILE_BEGIN) && SetEndOfFile(h) &&
                     SetFilePointerEx(h, want, nullptr, FILE_BEGIN) && SetEndOfFile(h);
#else
    if (fd_ < 0) return false;
    const bool cut = ftruncate(fd_, 0) == 0 && ftruncate(fd_, static_cast<off_t>(size_)) == 0;
#endif
    return saved && cut;
}


uint32_t chooseUseCutoff(const std::map<uint32_t, uint64_t>& bytesByRun, uint64_t limit,
                         uint32_t current) {
    if (limit == 0) return 0;
    uint64_t total = 0;
    for (const auto& [run, bytes] : bytesByRun) total += bytes;
    if (total <= limit) return 0;
    const uint64_t target = limit - limit / 10;
    const uint32_t newest = bytesByRun.rbegin()->first;
    for (const auto& [run, bytes] : bytesByRun) {
        // What the last start read stays even when it alone is over: the
        // next one most likely reads it again.
        if (run >= current || run == newest) return run;
        total -= bytes;
        if (total <= target) return run + 1;
    }
    return current;
}

uint32_t chooseLoadCutoff(const std::map<uint32_t, uint64_t>& bytesByRun, uint64_t limit,
                          uint32_t current) {
    if (limit == 0) return 0;
    uint64_t total = 0;
    for (const auto& [run, bytes] : bytesByRun) total += bytes;
    // Down to nine tenths at every loading screen, not only once over the
    // limit: a cache just under it would send all the new place to memory.
    const uint64_t target = limit - limit / 10;
    if (total <= target) return 0;
    for (const auto& [run, bytes] : bytesByRun) {
        if (run >= current) return current;   // this run's chunks stay
        total -= bytes;
        if (total <= target) return run + 1;
    }
    return current;
}

uint64_t ChunkCache::chunkCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return bitmap_.chunkCount();
}

} // namespace pipeline
} // namespace wowee
