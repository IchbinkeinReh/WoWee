#pragma once
// What the world socket keeps for the trace it writes when the server
// closes it (WorldSocket's "WS CLOSE TRACE"): every packet of the last
// minute both ways, by opcode and size only - nothing of what is in them,
// nothing that names the account or the host - and how the socket was last
// read. Twice the server fell silent for ten to thirty seconds and then
// closed the session: the last dozen packets the trace kept then
// reached back only to the silence's middle, and it could not tell "the
// server sent nothing" from "we did not read".
//
// Bounded: a ring of kLimit entries (16 bytes each), filled and pruned as
// packets go, nothing per frame; the read state is a handful of fields set
// by each pump of the socket.

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace wowee::network::close_trace {

using Clock = std::chrono::steady_clock;

inline constexpr auto kWindow = std::chrono::seconds(60);
/// A minute of a crowded city's packets - a few hundred a second at most.
inline constexpr size_t kLimit = 16384;

/// What the last recv() on the socket gave.
enum class ReadResult : uint8_t {
    None,        // not read yet
    Data,        // bytes
    Closed,      // 0, or an error that means the peer closed
    WouldBlock,  // nothing waiting
    Error,       // another error
    HeldBack,    // not asked: what was read before is still waiting to be parsed
};

struct Entry {
    Clock::time_point when{};
    bool outbound = false;
    uint16_t opcode = 0;
    uint16_t size = 0;
};

class History {
public:
    History() { ring_.resize(kLimit); }

    void record(Clock::time_point now, bool outbound, uint16_t opcode, uint16_t size) {
        // Older than the window, from the front.
        while (count_ > 0 && now - ring_[head_].when > kWindow) pop();
        if (count_ == kLimit) {
            pop();
            ++dropped_;
        }
        ring_[(head_ + count_) % kLimit] = Entry{now, outbound, opcode, size};
        ++count_;
    }

    void noteRead(Clock::time_point now, ReadResult result, size_t bytes, int error) {
        lastRead_ = now;
        lastResult_ = result;
        lastError_ = error;
        if (result == ReadResult::Data) {
            lastData_ = now;
            lastDataBytes_ = bytes;
        }
        if (result == ReadResult::HeldBack) lastHeldBack_ = now;
    }

    [[nodiscard]] size_t size() const { return count_; }
    [[nodiscard]] size_t dropped() const { return dropped_; }
    [[nodiscard]] const Entry& at(size_t i) const { return ring_[(head_ + i) % kLimit]; }
    [[nodiscard]] ReadResult lastResult() const { return lastResult_; }

    /// The trace's lines: a head with the read state, then each packet by
    /// its age at `now`. `unread` is what the socket still held (FIONREAD,
    /// -1 not known), `buffered` what was read and not yet parsed,
    /// `queued` parsed packets the game has not taken yet.
    [[nodiscard]] std::vector<std::string> report(Clock::time_point now, const char* reason, long unread,
                                                  size_t buffered, size_t queued, bool parseDeferred,
                                                  const std::function<const char*(uint16_t)>& name) const {
        std::vector<std::string> out;
        size_t tx = 0;
        size_t rx = 0;
        long lastRx = -1;
        long lastTx = -1;
        uint16_t lastRxOpcode = 0;
        for (size_t i = 0; i < count_; ++i) {
            const Entry& e = at(i);
            if (e.outbound) {
                ++tx;
                lastTx = ageMs(now, e.when);
            } else {
                ++rx;
                lastRx = ageMs(now, e.when);
                lastRxOpcode = e.opcode;
            }
        }
        char line[320];
        std::snprintf(line, sizeof(line),
                      "WS CLOSE TRACE reason='%s' window=%llds packets=%zu (tx %zu, rx %zu) dropped=%zu",
                      reason, static_cast<long long>(kWindow.count()), count_, tx, rx, dropped_);
        out.emplace_back(line);
        std::snprintf(line, sizeof(line),
                      "WS CLOSE TRACE read: last recv %s gave %s; last data %s (%zu bytes); "
                      "last held back %s; socket unread=%ld buffered=%zu queued=%zu parseDeferred=%d",
                      ago(now, lastRead_).c_str(), resultText(lastResult_, lastError_).c_str(),
                      ago(now, lastData_).c_str(), lastDataBytes_, ago(now, lastHeldBack_).c_str(), unread, buffered,
                      queued, parseDeferred ? 1 : 0);
        out.emplace_back(line);
        if (lastRx >= 0) {
            std::snprintf(line, sizeof(line), "WS CLOSE TRACE last RX -%ldms opcode=0x%x logical=%s; last TX %s",
                          lastRx, lastRxOpcode, name ? name(lastRxOpcode) : "?", msText(lastTx).c_str());
        } else {
            std::snprintf(line, sizeof(line), "WS CLOSE TRACE no RX in the window; last TX %s", msText(lastTx).c_str());
        }
        out.emplace_back(line);
        for (size_t i = 0; i < count_; ++i) {
            const Entry& e = at(i);
            std::snprintf(line, sizeof(line), "WS CLOSE TRACE %s -%ldms opcode=0x%x logical=%s payload=%u",
                          e.outbound ? "TX" : "RX", ageMs(now, e.when), e.opcode, name ? name(e.opcode) : "?",
                          static_cast<unsigned>(e.size));
            out.emplace_back(line);
        }
        return out;
    }

    static std::string resultText(ReadResult r, int error) {
        switch (r) {
            case ReadResult::None: return "nothing (never read)";
            case ReadResult::Data: return "data";
            case ReadResult::Closed: return error ? "closed (error " + std::to_string(error) + ")" : "0 (closed)";
            case ReadResult::WouldBlock: return "would-block";
            case ReadResult::Error: return "error " + std::to_string(error);
            case ReadResult::HeldBack: return "held back (unparsed data waiting)";
        }
        return "?";
    }

private:
    void pop() {
        head_ = (head_ + 1) % kLimit;
        --count_;
    }
    static long ageMs(Clock::time_point now, Clock::time_point when) {
        return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(now - when).count());
    }
    static std::string msText(long ms) { return ms < 0 ? std::string("never") : "-" + std::to_string(ms) + "ms"; }
    static std::string ago(Clock::time_point now, Clock::time_point when) {
        return msText(when == Clock::time_point{} ? -1 : ageMs(now, when));
    }

    std::vector<Entry> ring_;
    size_t head_ = 0;
    size_t count_ = 0;
    size_t dropped_ = 0;
    Clock::time_point lastRead_{};
    Clock::time_point lastData_{};
    Clock::time_point lastHeldBack_{};
    ReadResult lastResult_ = ReadResult::None;
    int lastError_ = 0;
    size_t lastDataBytes_ = 0;
};

}  // namespace wowee::network::close_trace
