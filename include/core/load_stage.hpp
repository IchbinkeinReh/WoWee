#pragma once

#include <atomic>

namespace wowee::core {

/// The step of a load the main thread is in, for the lines that report a
/// stall: the watchdog's (written from its own thread while the stall lasts)
/// and the loading screen's gap between two frames. Only string literals are
/// set, so a reader on another thread never sees a freed string.
inline std::atomic<const char*> gLoadStage{""};

inline void setLoadStage(const char* stage) { gLoadStage.store(stage ? stage : "", std::memory_order_relaxed); }
[[nodiscard]] inline const char* loadStage() { return gLoadStage.load(std::memory_order_relaxed); }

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
