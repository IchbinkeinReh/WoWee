// The Android native crash report (core/android_crash.hpp).
#include "core/android_crash.hpp"

#if defined(__ANDROID__)
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/prctl.h>
#include <ucontext.h>
#include <unistd.h>
#include <unwind.h>

#include <cstddef>
#include <cstdint>
#endif

namespace wowee::core::android_crash {

#if defined(__ANDROID__)
namespace {

constexpr int kSignals[] = {SIGSEGV, SIGABRT, SIGBUS, SIGFPE};
constexpr int kSignalCount = static_cast<int>(sizeof(kSignals) / sizeof(kSignals[0]));
constexpr int kMaxFrames = 64;

int g_fd = -1;
struct sigaction g_previous[kSignalCount];
volatile sig_atomic_t g_reporting = 0;

/// One line, built in place: no allocation, no locale, no printf.
class Line {
public:
    Line& text(const char* s) {
        while (s && *s && n_ < sizeof(buf_) - 1) buf_[n_++] = *s++;
        return *this;
    }
    Line& hex(uintptr_t v) {
        char tmp[2 * sizeof(uintptr_t)];
        int len = 0;
        do {
            const unsigned digit = static_cast<unsigned>(v & 0xFu);
            tmp[len++] = static_cast<char>(digit < 10 ? '0' + digit : 'a' + digit - 10);
            v >>= 4;
        } while (v != 0 && len < static_cast<int>(sizeof(tmp)));
        text("0x");
        while (len > 0 && n_ < sizeof(buf_) - 1) buf_[n_++] = tmp[--len];
        return *this;
    }
    Line& dec(long v) {
        char tmp[24];
        int len = 0;
        const bool negative = v < 0;
        unsigned long u = negative ? 0ul - static_cast<unsigned long>(v) : static_cast<unsigned long>(v);
        do {
            tmp[len++] = static_cast<char>('0' + u % 10);
            u /= 10;
        } while (u != 0 && len < static_cast<int>(sizeof(tmp)));
        if (negative) text("-");
        while (len > 0 && n_ < sizeof(buf_) - 1) buf_[n_++] = tmp[--len];
        return *this;
    }
    /// The line and its newline, to the log.
    void put() {
        buf_[n_++] = '\n';
        size_t done = 0;
        while (done < n_) {
            const ssize_t w = ::write(g_fd, buf_ + done, n_ - done);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) break;
            done += static_cast<size_t>(w);
        }
        n_ = 0;
    }

private:
    char buf_[768];
    size_t n_ = 0;
};

const char* signalName(int sig) {
    switch (sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGABRT: return "SIGABRT";
    case SIGBUS:  return "SIGBUS";
    case SIGFPE:  return "SIGFPE";
    default:      return "signal";
    }
}

/// The program counter the signal interrupted, 0 where this ABI is not known.
uintptr_t interruptedPc(void* ucontext) {
    if (!ucontext) return 0;
    const auto* uc = static_cast<const ucontext_t*>(ucontext);
#if defined(__aarch64__)
    return static_cast<uintptr_t>(uc->uc_mcontext.pc);
#elif defined(__arm__)
    return static_cast<uintptr_t>(uc->uc_mcontext.arm_pc);
#elif defined(__x86_64__)
    return static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
#elif defined(__i386__)
    return static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_EIP]);
#else
    (void)uc;
    return 0;
#endif
}

struct Frames {
    uintptr_t pc[kMaxFrames];
    int count = 0;
};

_Unwind_Reason_Code collectFrame(_Unwind_Context* context, void* arg) {
    auto* frames = static_cast<Frames*>(arg);
    const uintptr_t pc = static_cast<uintptr_t>(_Unwind_GetIP(context));
    if (pc != 0) {
        if (frames->count >= kMaxFrames) return _URC_END_OF_STACK;
        frames->pc[frames->count++] = pc;
    }
    return _URC_NO_REASON;
}

/// One frame: its pc, then the library and offset, then the symbol, where
/// dladdr knows them.
void putFrame(int index, uintptr_t pc) {
    Line line;
    line.text("  #").dec(index).text(" pc ").hex(pc);
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(pc), &info) != 0) {
        if (info.dli_fname) {
            const char* base = info.dli_fname;
            for (const char* p = info.dli_fname; *p; ++p)
                if (*p == '/') base = p + 1;
            line.text(" ").text(base).text("+").hex(pc - reinterpret_cast<uintptr_t>(info.dli_fbase));
        }
        if (info.dli_sname) {
            line.text(" (").text(info.dli_sname).text("+").hex(pc - reinterpret_cast<uintptr_t>(info.dli_saddr)).text(")");
        }
    }
    line.put();
}

void report(int sig, siginfo_t* info, void* ucontext) {
    char thread[17] = {};
    prctl(PR_GET_NAME, thread, 0, 0, 0);
    Line head;
    head.text("\n=== CRASH: ").text(signalName(sig)).text(" (").dec(sig).text(") code ")
        .dec(info ? info->si_code : 0).text(" fault address ")
        .hex(info ? reinterpret_cast<uintptr_t>(info->si_addr) : 0)
        .text(" thread ").dec(static_cast<long>(gettid())).text(" '").text(thread).text("' ===");
    head.put();
    const uintptr_t pc = interruptedPc(ucontext);
    if (pc != 0) {
        Line at;
        at.text("interrupted at:");
        at.put();
        putFrame(0, pc);
    }
    Frames frames;
    _Unwind_Backtrace(collectFrame, &frames);
    Line count;
    count.text("backtrace (").dec(frames.count).text(" frames, the first are this handler's):");
    count.put();
    for (int i = 0; i < frames.count; ++i) putFrame(i, frames.pc[i]);
    Line end;
    end.text("=== END CRASH ===");
    end.put();
    fsync(g_fd);
}

void handler(int sig, siginfo_t* info, void* ucontext) {
    // Once: a fault inside the report itself goes straight on.
    if (!g_reporting && g_fd >= 0) {
        g_reporting = 1;
        report(sig, info, ucontext);
    }
    // The handler that was there before (debuggerd's) takes it from here,
    // for logcat and the tombstone.
    for (int i = 0; i < kSignalCount; ++i)
        if (kSignals[i] == sig) sigaction(sig, &g_previous[i], nullptr);
    // A fault the kernel raised comes again as the instruction is retried,
    // now with the previous handler and the original context; one sent by a
    // call (abort, kill) is sent again.
    if (info && info->si_code > 0 && sig != SIGABRT) return;
    raise(sig);
}

}  // namespace

void install(const std::filesystem::path& logFile) {
    if (g_fd >= 0 || logFile.empty()) return;
    g_fd = ::open(logFile.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC);
    if (g_fd < 0) return;
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = handler;
    // On the thread's signal stack, which bionic gives every thread, so a
    // stack overflow can still be reported.
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    for (int i = 0; i < kSignalCount; ++i) sigaction(kSignals[i], &action, &g_previous[i]);
}

#else

void install(const std::filesystem::path&) {}

#endif

}  // namespace wowee::core::android_crash
