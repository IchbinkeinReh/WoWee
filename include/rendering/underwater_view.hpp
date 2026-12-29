#pragma once

// What is laid over the view where the eye meets a liquid's surface.
//
// The original lays nothing over the view under water: what it looks like
// there is the liquid's or the area's underwater light set - its fog and its
// light - and nothing else, and the light is not darkened with depth either. WoWee had a sheet of the fog colour over the whole view, 0.38 at
// the surface deepening to 0.75, on top of the fog; it is gone. What stays
// is the meniscus, the thin seam on the near plane where it cuts the surface,
// while the eye crosses it.

namespace wowee::rendering::underwater_view {

struct Seam {
    /// Whether anything is drawn at all: only while the near plane cuts the
    /// surface, i.e. the eye is within its half-height of it.
    bool draw = false;
    /// The opacity of the water either side of the seam: none, the view
    /// under water is the light's fog alone.
    float sheetAlpha = 0.0f;
};

/// `eyeDepth`: yards the eye is under the surface (negative above it);
/// `crossingBand`: the near plane's half-height in world units.
[[nodiscard]] inline Seam seamAt(float eyeDepth, float crossingBand) {
    Seam s;
    s.draw = eyeDepth > -crossingBand && eyeDepth < crossingBand;
    return s;
}

}  // namespace wowee::rendering::underwater_view
