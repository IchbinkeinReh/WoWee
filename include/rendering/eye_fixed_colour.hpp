#pragma once

// A colour drawn into the frame that has to come out of the eye adaptation's
// exposure as itself: the names over heads. The 3.3.5a client draws them in
// fixed colours (grey 127 for the dead, 96 96 255 for the own side without
// PvP, 170 170 255 for the group) and has no eye adaptation; under ray
// tracing the exposure scales the finished frame, names and all, and in a
// dark room a dead unit's grey name came out white.
//
// The names are drawn into the frame before the exposure, blended over it,
// and given back over it afterwards from the frame before it
// (WorldTextRenderer::renderOverExposure) - all but those under a liquid's sheet, which the
// redraw would lose. For those a colour put in as c / exposure comes out as c, and the frame under a
// glyph's soft edge is scaled as it would be without the name. Where the
// exposure darkens (under one) the colour can be raised only until its
// brightest channel is full: it is raised as a whole, so it keeps its hue
// and comes out as near its own brightness as 8 bits allow.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace wowee::rendering::eye_fixed_colour {

// The 8-bit colour to draw for `rgb` to show after `exposure`.
inline std::array<uint8_t, 3> underExposure(const std::array<uint8_t, 3>& rgb, float exposure) {
    if (!(exposure > 0.0f) || !std::isfinite(exposure)) return rgb;
    float gain = 1.0f / exposure;
    const uint8_t top = std::max({rgb[0], rgb[1], rgb[2]});
    if (top > 0) gain = std::min(gain, 255.0f / static_cast<float>(top));
    std::array<uint8_t, 3> out{};
    for (int i = 0; i < 3; ++i) {
        out[i] = static_cast<uint8_t>(std::clamp(std::round(static_cast<float>(rgb[i]) * gain), 0.0f, 255.0f));
    }
    return out;
}

}  // namespace wowee::rendering::eye_fixed_colour
