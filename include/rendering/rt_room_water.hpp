#pragma once
// The lamps a painted room's water takes its shade from (water.frag's
// rtwRoomShade). A room painted with its light (a group with vertex colours)
// has its floor drawn as painted, and the tracing scales that by the room's
// own light where it reaches (rtInteriorShade) - the lamps' light at each
// pixel, as the trace sums it. The water there takes the same shade at its
// own surface, from the same lamps with the trace's falloff; the surface is
// not traced, so they are evaluated in the water's shader. Read off the bed
// behind the water, the shade was the deep bed's, which the lamps do not
// reach: Booty Bay's lamplit cave drew its water at half its brightness.
//
// Which lamps: those that reach a painted room's water, the strongest there
// first, up to kLamps. Where more reach it, the weakest chosen fade out as
// they come down to the first left out, so a lamp leaves or enters the choice
// without a step in the water's light.

#include "rendering/rt_point_lights.hpp"
#include "rendering/rt_see_through.hpp"

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <vector>

namespace wowee::rendering::rt_room_water {

/// How many: the most the water's per-frame block has room for beside what
/// it holds (water_frame.glsli, 16 KB), and more than a cave's lamps over its
/// water - Booty Bay's has about half a dozen within reach.
inline constexpr int kLamps = 16;
/// What a lamp must give the water at its nearest to be chosen.
inline constexpr float kLeast = 0.004f;

/// A box of water: where a painted room's water lies.
struct Box {
    glm::vec3 lo{0.0f};
    glm::vec3 hi{0.0f};
};

struct Lamp {
    glm::vec3 position{0.0f};  // where it shines from (rt_see_through::aim)
    float end = 0.0f;
    glm::vec3 color{0.0f};     // times its fade at the edge of the choice
    float start = 0.0f;
};

struct Chosen {
    std::array<Lamp, kLamps> lamps{};
    int count = 0;
};

/// The distance from p to the box, 0 inside.
inline float distanceTo(const Box& b, const glm::vec3& p) {
    const glm::vec3 q = glm::clamp(p, b.lo, b.hi);
    return glm::length(p - q);
}

/// What a light gives the water of `boxes` at its nearest: its brightest
/// channel by the trace's falloff (realistic or not), 0 for none.
inline float gives(const rt_lights::PointLight& l, const std::vector<Box>& boxes, bool realistic) {
    const glm::vec3 from = rt_see_through::aim(l);
    float best = 0.0f;
    for (const Box& b : boxes) {
        const float d = distanceTo(b, from);
        if (d >= l.attenuationEnd) continue;
        const float f = realistic ? rt_lights::realisticAttenuation(d, l.attenuationStart, l.attenuationEnd)
                                  : rt_lights::attenuation(d, l.attenuationStart, l.attenuationEnd);
        best = std::max(best, f);
    }
    return best * std::max(l.color.r, std::max(l.color.g, l.color.b));
}

/// The fade of a chosen lamp that gives `g` where the first left out gives
/// `next` (0 when none is): whole from twice that, nothing at it.
inline float fadeAtEdge(float g, float next) {
    if (!(next > 0.0f)) return 1.0f;
    return std::clamp((g - next) / next, 0.0f, 1.0f);
}

/// The lamps for the water of `boxes`, the strongest there first.
inline Chosen choose(const std::vector<rt_lights::PointLight>& lights, const std::vector<Box>& boxes,
                     bool realistic) {
    Chosen out;
    if (boxes.empty()) return out;
    struct Ranked {
        float gives = 0.0f;
        size_t index = 0;
    };
    std::vector<Ranked> ranked;
    for (size_t i = 0; i < lights.size(); ++i) {
        const float g = gives(lights[i], boxes, realistic);
        if (g >= kLeast) ranked.push_back({g, i});
    }
    std::sort(ranked.begin(), ranked.end(), [](const Ranked& a, const Ranked& b) {
        return a.gives != b.gives ? a.gives > b.gives : a.index < b.index;
    });
    const float next = ranked.size() > static_cast<size_t>(kLamps) ? ranked[kLamps].gives : 0.0f;
    for (const Ranked& r : ranked) {
        if (out.count == kLamps) break;
        const float fade = fadeAtEdge(r.gives, next);
        if (!(fade > 0.0f)) continue;
        const rt_lights::PointLight& l = lights[r.index];
        Lamp& lamp = out.lamps[static_cast<size_t>(out.count++)];
        lamp.position = rt_see_through::aim(l);
        lamp.end = l.attenuationEnd;
        lamp.color = l.color * fade;
        lamp.start = l.attenuationStart;
    }
    return out;
}

}  // namespace wowee::rendering::rt_room_water
