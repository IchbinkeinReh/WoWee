#pragma once

/// Where a point under the traced water is seen from above it: the picture
/// the traced water shows of a submerged unit is lifted by its refraction,
/// and the unit's name stands over that picture, not over the unbent body
/// the depth buffer holds. The water is taken as flat, its surface at
/// `level`.

#include "rendering/rt_water.hpp"

#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>
#include <optional>

namespace wowee::rendering::name_through_water {

/// How far toward the camera from the surface the name is moved, so it is
/// tested against what stands in front of the water there and not against
/// the water's own bed or the body under it. No more than the point is
/// deep, so a point rising to the surface comes to rest on itself.
inline constexpr float kInFrontOfSurface = 0.05f;

/// The point on the flat surface through which `eye` sees `point` under it:
/// where the line of sight bends by Snell's law (n = `ior`) to reach it.
/// Nothing unless the eye is above the surface and the point below it.
[[nodiscard]] inline std::optional<glm::vec3> surfacePoint(const glm::vec3& point, const glm::vec3& eye, float level,
                                                           float ior = rt_water::kIor) {
    const float a = eye.z - level;    // the eye's height over the surface
    const float b = level - point.z;  // the point's depth under it
    if (!(a > 0.0f) || !(b > 0.0f)) return std::nullopt;
    const glm::vec2 across(point.x - eye.x, point.y - eye.y);
    const float d = glm::length(across);
    if (d < 1e-5f) return glm::vec3(eye.x, eye.y, level);
    // sin of the angle in the air against n times the one in the water,
    // rising with x from below 0 at the eye's foot to above it under the
    // point: its one root by halving.
    const auto f = [&](float x) {
        return x / std::sqrt(x * x + a * a) - ior * (d - x) / std::sqrt((d - x) * (d - x) + b * b);
    };
    float lo = 0.0f, hi = d;
    for (int i = 0; i < 48; ++i) {
        const float mid = 0.5f * (lo + hi);
        (f(mid) < 0.0f ? lo : hi) = mid;
    }
    const glm::vec2 at = glm::vec2(eye.x, eye.y) + across * (0.5f * (lo + hi) / d);
    return glm::vec3(at.x, at.y, level);
}

/// The name's anchor for a point under the flat surface: on the bent line of
/// sight, just in front of the surface (kInFrontOfSurface, no more than the
/// point's depth). On screen it is where the traced water shows the point;
/// tested in depth against what stands in front of that place. The point as
/// it is where it is not under the surface, and as it nears the surface the
/// two meet: no jump where a head breaks the surface.
[[nodiscard]] inline glm::vec3 seenAnchor(const glm::vec3& point, const glm::vec3& eye, float level,
                                          float ior = rt_water::kIor) {
    const auto s = surfacePoint(point, eye, level, ior);
    if (!s) return point;
    const glm::vec3 toEye = eye - *s;
    const float len = glm::length(toEye);
    if (len < 1e-5f) return *s;
    return *s + toEye * (std::min(kInFrontOfSurface, level - point.z) / len);
}

}  // namespace wowee::rendering::name_through_water
