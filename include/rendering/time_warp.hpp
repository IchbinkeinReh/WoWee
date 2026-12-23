#pragma once

/**
 * time_warp.hpp - /timewarp: the time of day run on fast, as a preview.
 *
 * `/timewarp [seconds] [days]` lets the drawn time of day run through
 * `days` in-game days (default 1) in `seconds` of real time (default 5),
 * at an even pace, from the time drawn when it starts. Afterwards the light
 * follows its own clock again (the server's, or the Debug Time override):
 * after whole days that is the same hour, so nothing jumps.
 *
 * Only what is drawn; the server's clock is left alone, as with the
 * Debug Time override.
 */

#include <algorithm>
#include <cmath>
#include <optional>
#include <sstream>
#include <string>

namespace wowee {
namespace rendering {
namespace time_warp {

inline constexpr float kDefaultSeconds = 5.0f;
inline constexpr float kDefaultDays = 1.0f;
inline constexpr float kMaxSeconds = 3600.0f;
inline constexpr float kMaxDays = 365.0f;

struct Args {
    float seconds = kDefaultSeconds;
    float days = kDefaultDays;
};

/// The command's arguments: none, the real time ("10" or "10s"), or the real
/// time and the in-game days ("10 3" or "10s 3d"). Both above 0, at most an
/// hour and a year; nothing for anything else.
inline std::optional<Args> parse(const std::string& text) {
    auto number = [](std::string w, char unit, float maxValue, float& out) {
        if (!w.empty() && (w.back() == unit || w.back() == unit - 'a' + 'A')) w.pop_back();
        if (w.empty()) return false;
        try {
            size_t used = 0;
            const float v = std::stof(w, &used);
            if (used != w.size() || !std::isfinite(v) || v <= 0.0f || v > maxValue) return false;
            out = v;
            return true;
        } catch (...) {
            return false;
        }
    };
    std::istringstream in(text);
    std::string word;
    Args args;
    int n = 0;
    while (in >> word) {
        if (n == 0 && !number(word, 's', kMaxSeconds, args.seconds)) return std::nullopt;
        if (n == 1 && !number(word, 'd', kMaxDays, args.days)) return std::nullopt;
        if (n >= 2) return std::nullopt;
        ++n;
    }
    return args;
}

/// A warp under way: the hour it started from, how many hours it runs
/// through and in how many seconds.
struct Warp {
    float startHours = 0.0f;
    float hours = 24.0f;
    float seconds = kDefaultSeconds;
};

inline Warp start(float drawnHours, const Args& args) {
    return {std::fmod(std::max(drawnHours, 0.0f), 24.0f), args.days * 24.0f, args.seconds};
}

/// Whether the warp is over `elapsed` seconds after it started.
inline bool finished(const Warp& w, float elapsed) { return elapsed >= w.seconds; }

/// The time of day drawn `elapsed` seconds into the warp, in [0, 24).
inline float hoursAt(const Warp& w, float elapsed) {
    const float t = std::clamp(elapsed / w.seconds, 0.0f, 1.0f);
    // Whole days of it add nothing to the hour, and leaving them out keeps
    // a year's warp as exact as a day's.
    const float run = std::fmod(w.hours * t, 24.0f);
    return std::fmod(w.startHours + run, 24.0f);
}

}  // namespace time_warp
}  // namespace rendering
}  // namespace wowee
