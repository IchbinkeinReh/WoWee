#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace wowee::core {

/// The step of a load the main thread is in, for the lines that report a
/// stall: the watchdog's (written from its own thread while the stall lasts)
/// and the loading screen's gap between two frames. Only string literals are
/// set, so a reader on another thread never sees a freed string.
inline std::atomic<const char*> gLoadStage{""};

namespace load_stage_detail {
[[nodiscard]] inline int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}
// When the current stage was set (or last measured from), and the longest
// stage that ended since the last takeLongestStep - for the loading screen's
// gap line, whose own stage is only the last one set before its frame.
inline std::atomic<int64_t> gStageSinceMs{0};
inline std::atomic<const char*> gLongestStage{""};
inline std::atomic<int64_t> gLongestMs{0};
}  // namespace load_stage_detail

inline void setLoadStage(const char* stage) {
    using namespace load_stage_detail;
    const int64_t now = nowMs();
    const char* outgoing = gLoadStage.load(std::memory_order_relaxed);
    if (outgoing && *outgoing) {
        const int64_t ms = now - gStageSinceMs.load(std::memory_order_relaxed);
        if (ms > gLongestMs.load(std::memory_order_relaxed)) {
            gLongestMs.store(ms, std::memory_order_relaxed);
            gLongestStage.store(outgoing, std::memory_order_relaxed);
        }
    }
    gStageSinceMs.store(now, std::memory_order_relaxed);
    gLoadStage.store(stage ? stage : "", std::memory_order_relaxed);
}
[[nodiscard]] inline const char* loadStage() { return gLoadStage.load(std::memory_order_relaxed); }

/// The longest stage since the last call (the current one counted up to now),
/// with its milliseconds; "" and 0 when none ran. Starts the next count.
/// Main thread (the loading screen, at each frame drawn).
inline const char* takeLongestStep(int64_t& msOut) {
    using namespace load_stage_detail;
    const int64_t now = nowMs();
    const char* longest = gLongestStage.load(std::memory_order_relaxed);
    int64_t ms = gLongestMs.load(std::memory_order_relaxed);
    const char* current = gLoadStage.load(std::memory_order_relaxed);
    if (current && *current) {
        const int64_t running = now - gStageSinceMs.load(std::memory_order_relaxed);
        if (running > ms) {
            ms = running;
            longest = current;
        }
    }
    gLongestStage.store("", std::memory_order_relaxed);
    gLongestMs.store(0, std::memory_order_relaxed);
    gStageSinceMs.store(now, std::memory_order_relaxed);
    msOut = ms;
    return longest ? longest : "";
}

/// Sets a stage for a scope and puts the one before it back at the end.
class LoadStageScope {
public:
    explicit LoadStageScope(const char* stage) : previous_(loadStage()) { setLoadStage(stage); }
    ~LoadStageScope() { setLoadStage(previous_); }
    LoadStageScope(const LoadStageScope&) = delete;
    LoadStageScope& operator=(const LoadStageScope&) = delete;

private:
    const char* previous_;
};

}  // namespace wowee::core
