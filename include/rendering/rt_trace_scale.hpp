#pragma once
// The ray traced lighting's trace resolution (Settings > Ray Tracing, "Trace
// resolution", user decision 2026-12-03): a percentage of the scene's render
// size per axis, 10 to 100. 50 is the half resolution the tracing always ran
// at, 100 one texel per pixel.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace wowee::rendering::rt_trace {

inline constexpr int kMinPercent = 10;
inline constexpr int kMaxPercent = 100;
inline constexpr int kDefaultPercent = 50;

[[nodiscard]] constexpr int clampPercent(int percent) {
    return percent < kMinPercent ? kMinPercent : (percent > kMaxPercent ? kMaxPercent : percent);
}

/// The fraction per axis a percentage stands for, held to the slider's range.
[[nodiscard]] constexpr float scaleOf(int percent) { return static_cast<float>(clampPercent(percent)) / 100.0f; }

/// One axis of the trace images for a scene axis of `scene` pixels: rounded
/// up, so every scene pixel has a texel, and never 0. At 0.5 this is
/// (scene + 1) / 2, the half resolution's.
[[nodiscard]] inline uint32_t traceSize(uint32_t scene, float scale) {
    scale = std::clamp(scale, 0.1f, 1.0f);
    // Less a thousandth, so a float's rounding (0.1f is a hair above a
    // tenth) does not add a texel to 1920 * 0.1.
    const double s = std::ceil(static_cast<double>(scene) * static_cast<double>(scale) - 1e-3);
    return std::max<uint32_t>(1u, static_cast<uint32_t>(s));
}

/// The settings file's old switch (rt_full_resolution): on was every pixel,
/// off the half resolution.
[[nodiscard]] constexpr int percentFromFullResolution(bool full) { return full ? kMaxPercent : kDefaultPercent; }

}  // namespace wowee::rendering::rt_trace
