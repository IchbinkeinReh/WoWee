#pragma once

#include <chrono>
#include <cstdint>
#include <string>

#include "core/logger.hpp"
#include "rendering/vk_pipeline.hpp"

namespace wowee {
namespace rendering {

/// The time a long rebuild spends in each of its steps, and the pipelines each
/// one made, logged as one line when it goes out of scope:
///
///     MSAA change to 1x: 13540 ms - swapchain 3400 ms; m2 9300 ms (412); ...
///
/// A change of anti-aliasing froze the client for seven to eleven seconds, and
/// the only account of where they went was the gap between log lines that
/// happened to be printed on the way. This says it per step, with the count of
/// pipelines made, so a step that builds a few hundred can be told from one
/// that waits on something else.
class BuildStepTimer {
public:
    explicit BuildStepTimer(std::string what)
        : what_(std::move(what)), start_(Clock::now()), last_(start_), lastBuilt_(pipelinesBuilt()) {}
    BuildStepTimer(const BuildStepTimer&) = delete;
    BuildStepTimer& operator=(const BuildStepTimer&) = delete;

    /// The step just finished: the time and pipelines since the last one.
    void step(const char* name) {
        const auto now = Clock::now();
        const uint64_t built = pipelinesBuilt();
        if (!steps_.empty()) steps_ += "; ";
        steps_ += name;
        steps_ += ' ';
        steps_ += std::to_string(msBetween(last_, now));
        steps_ += " ms";
        if (built != lastBuilt_) steps_ += " (" + std::to_string(built - lastBuilt_) + ")";
        last_ = now;
        lastBuilt_ = built;
    }

    ~BuildStepTimer() {
        LOG_INFO(what_, ": ", msBetween(start_, Clock::now()), " ms - ", steps_);
    }

private:
    using Clock = std::chrono::steady_clock;
    static long long msBetween(Clock::time_point a, Clock::time_point b) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
    }
    std::string what_;
    std::string steps_;
    Clock::time_point start_;
    Clock::time_point last_;
    uint64_t lastBuilt_;
};

}  // namespace rendering
}  // namespace wowee
