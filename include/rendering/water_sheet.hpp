#pragma once

// How much the untraced water's sheet covers of what lies under it: its
// alpha, as water.frag.glsl works it out (the twin of its "Alpha and fog"
// part, the depth fade and the Fresnel term it takes). For what is drawn after
// the traced water but stands under the surface: the traced water writes its
// own colour whole, where the client's sheet blends over what is under it
// (an alpha blend), so a name under it keeps 1 - alpha of itself.

#include <algorithm>
#include <cmath>

namespace wowee::rendering::water_sheet {

/// The surface's alpha terms (WaterMaterial and the push constants).
struct Material {
    bool lightRamp = false;   ///< push.lightColors: the light's water colours
    float closeAlpha = 0.0f;  ///< push.closeColor.a
    float farAlpha = 0.0f;    ///< push.farColor.a
    float waterAlpha = 0.0f;  ///< WaterMaterial's waterAlpha
    float alphaScale = 1.0f;  ///< WaterMaterial's alphaScale
    float bodyFloor = 0.0f;   ///< WaterMaterial's bodyFloor
};

/// water.frag's depthFade: `verticalDepth` yards of water over what lies under.
[[nodiscard]] inline float depthFade(float verticalDepth, float bodyFloor) {
    return std::max(1.0f - std::exp(-verticalDepth * 0.15f), bodyFloor);
}

/// water.frag's Schlick Fresnel term at `NdotV`.
[[nodiscard]] inline float fresnel(float NdotV) {
    constexpr float F0 = 0.02f;
    return F0 + (1.0f - F0) * std::pow(1.0f - std::max(NdotV, 0.001f), 5.0f);
}

/// The sheet's alpha over a point `verticalDepth` under it, seen at `NdotV`
/// from `dist` yards: baseAlpha by the depth, more at a grazing view, clamped,
/// faded out far away. Without the shore's bands (wet sand, foam, wake),
/// which are not over anything that stands in deep water.
[[nodiscard]] inline float alpha(const Material& m, float verticalDepth, float NdotV, float dist) {
    const float fade = depthFade(verticalDepth, m.bodyFloor);
    const auto mix = [](float a, float b, float t) { return a + (b - a) * t; };
    const float baseAlpha = m.lightRamp ? mix(m.closeAlpha, m.farAlpha, fade)
                                        : mix(m.waterAlpha, std::min(1.0f, m.waterAlpha * 1.5f), fade);
    float a = mix(baseAlpha, std::min(1.0f, baseAlpha * 1.3f), fresnel(NdotV)) * m.alphaScale;
    a = std::clamp(a, 0.15f, 0.92f);
    // smoothstep(2400.0, 600.0, dist)
    const float t = std::clamp((dist - 2400.0f) / (600.0f - 2400.0f), 0.0f, 1.0f);
    return a * (t * t * (3.0f - 2.0f * t));
}

}  // namespace wowee::rendering::water_sheet
