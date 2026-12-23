#pragma once

/// The point lights the ray traced lighting shades with: torches, braziers,
/// lamps and spell effects (M2 lights, pipeline::M2Light), and the omni lights
/// a building carries (WMO MOLT). The client bakes the building's into
/// its vertex colours and links an M2's into a grid that lights models near it;
/// it never lights the world with either at runtime. RtLighting does, in its
/// modes only, with a shadow ray to each. What glows - emissive surfaces and
/// particle emitters - gives lights of its own beside these (rt_glow.hpp).
///
/// Gathered on the CPU every frame - from the instances that carry lights,
/// not from every instance - culled to what can reach the view, ranked, and
/// cut to what the shader's buffer holds (rt_point_lights in rt_trace.comp).
/// Pure: the parts here are what tests/test_rt_point_lights.cpp checks.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include <glm/glm.hpp>

#include "pipeline/m2_loader.hpp"
#include "rendering/m2_track_sampler.hpp"
#include "rendering/m2_particle_motion.hpp"
#include "rendering/rt_particle_lights.hpp"

namespace wowee::rendering::rt_lights {

/// What gave a light, for the Debug Graphics settings to scale each kind on
/// its own (Renderer::LightingTune::sourceIntensity and sourceReach).
enum class Source : uint8_t {
    Model = 0,     // an M2 light of a doodad or game object
    Fire = 1,      // fireLight: a fire that carries none of its own
    Lamp = 2,      // lampLight: a lamp that carries none of its own
    Building = 3,  // a WMO's MOLT light
    Unit = 4,      // an M2 light of a character or creature
    Emissive = 5,  // glowLight: a model's or a building's glowing surfaces (rt_glow.hpp)
    Particle = 6,  // glowLight: a particle emitter's live particles (rt_glow.hpp)
};
inline constexpr size_t kSourceCount = 7;

struct PointLight {
    glm::vec3 position{0.0f};
    float attenuationStart = 0.0f;  // yards: full strength within
    glm::vec3 color{0.0f};          // linear, intensity folded in
    float attenuationEnd = 0.0f;    // yards: nothing beyond
    /// A building's own light (MOLT), which its interior already carries in its
    /// vertex colours (MOCV), its doodads in their MODD colour and the units on
    /// its floors in the floor's colour. Those surfaces take only its shadows;
    /// adding its light again would light them twice (rt_lighting.glsli,
    /// rtPointLightOwn and rtBakedShade).
    bool baked = false;
    bool carried = false;  // moves with what bears it: meets the fixtures (RtScene::kMeshFixture)
    Source source = Source::Model;
    /// A building's light: the storey whose baked colours alone it shades,
    /// from its floor to its ceiling in world z (rt_light_storey.hpp,
    /// Renderer gives it after selectLights). Without one, every baked colour.
    bool hasStorey = false;
    float storeyFloor = 0.0f;
    float storeyCeiling = 0.0f;
    /// The source it is one of (U21): the lights one fire, torch or lamp
    /// gives - a doodad's every light, at its flames' path and its glow -
    /// share a group, which a crowded view brings down to fewer lights before
    /// it drops any source (selectLights). 0: a source of its own.
    uint32_t group = 0;
    /// Its place among its source's lights, as the source gives them (the
    /// first its strongest): what of a source stays a light of its own when
    /// it is cut down, by an order that holds from frame to frame.
    uint32_t groupPart = 0;
    /// A fire's light: the share of its flames drawn this moment
    /// (visibleFlameShare), for the diagnostics; below 0 for any other.
    float flameShare = -1.0f;
    /// What its glow card's pulse (rt_glow_pulse.hpp) multiplied it by, for
    /// the diagnostics; 1 where none did.
    float cardPulse = 1.0f;
    /// The visible flame it is a part of (rt_lights::flameVolumeAt): while
    /// the lights shadow themselves its shadow rays are taken from a box
    /// this wide either side of it, from it up by the rise. Zero: from its
    /// point. Not sent for a light with a storey (the same place carries it).
    float flameRadius = 0.0f;
    float flameRise = 0.0f;
    /// A lamp whose light's point sits closed in by its own opaque faces
    /// (lampEnclosed): its own fixture stops it only by the faces turned
    /// toward the light, as a fire's, or it would light nothing. Sent as a
    /// storey y of -1, or with a storey as a storey z of 2 (toGpu).
    bool fixtureFacesOnly = false;
};

/// What the shader reads per light (std430): position and end, colour and
/// start, and the storey (floor, ceiling, 1 when it has one - 2 for a lamp
/// whose own faces close it in, fixtureFacesOnly) with in w what
/// gave the light (Source, for the view of the lights' kinds). Must match
/// RtPointLight in rt_trace.comp.glsl. A baked light's end goes negative; an
/// end is never zero (selectLights drops those). An open ceiling goes up as
/// a large finite height, which the shader's comparison takes alike.
struct PointLightGPU {
    glm::vec4 positionEnd;
    glm::vec4 colorStart;
    glm::vec4 storey;
};
static_assert(sizeof(PointLightGPU) == 48, "PointLightGPU is uploaded as std430");

inline constexpr float kOpenCeiling = 1e30f;

/// Without a storey (z below 0.5) x and y carry the flame volume
/// (PointLight::flameRadius, flameRise) for rt_trace's shadow ray.
inline PointLightGPU toGpu(const PointLight& l) {
    return {glm::vec4(l.position, l.baked ? -l.attenuationEnd : l.attenuationEnd),
            glm::vec4(l.color, l.attenuationStart),
            l.hasStorey ? glm::vec4(l.storeyFloor, std::min(l.storeyCeiling, kOpenCeiling),
                                    l.fixtureFacesOnly ? 2.0f : 1.0f,
                                    static_cast<float>(l.source))
                        : glm::vec4(std::max(l.flameRadius, 0.0f),
                                    l.fixtureFacesOnly ? -1.0f : std::max(l.flameRise, 0.0f),
                                    l.carried ? -1.0f : 0.0f, static_cast<float>(l.source))};
}

/// How much of a light reaches `distance` yards: all of it within the start,
/// none past the end, and a smooth ramp between - the window an artist set for
/// the light, which the client's own uses of it treat as linear. The ramp is
/// smoothed so the edge of a torch's reach does not show as a ring. The
/// shader's rtLightFalloff must agree.
inline float attenuation(float distance, float start, float end) {
    if (!(end > 0.0f) || distance >= end) return 0.0f;
    start = std::clamp(start, 0.0f, end);
    if (distance <= start) return 1.0f;
    const float t = (end - distance) / (end - start);
    return t * t * (3.0f - 2.0f * t);
}

/// The same with the Ray Tracing page's "Realistic light falloff": the
/// inverse square from a core of radius r0 - the start, or the source's size
/// (rtLightRadius: 0.04 x end, 0.15 to 0.5 yd) where that is larger -
/// windowed to nothing at the same end, times 2 so it crosses the window's
/// full strength at r0. rt_trace.comp.glsl's rtLightFalloffRealistic must agree.
inline float realisticAttenuation(float distance, float start, float end) {
    if (!(end > 0.0f) || distance >= end) return 0.0f;
    const float source = std::clamp(0.04f * end, 0.15f, 0.5f);
    const float r0 = std::max(std::clamp(start, 0.0f, end), source);
    const float q = distance / r0;
    const float x = distance / end;
    const float w = 1.0f - x * x * x * x;
    return 2.0f * w * w / (1.0f + q * q);
}

/// What of a point light's light a surface takes for one shadow sample `vis`
/// at point shadow strength `strength` (Debug Graphics): mix(1, vis, s), so a
/// shadow lets 1 - s through - as rtGather and rt_apply's findTraced have it,
/// never below nothing.
inline float shadowedShare(float vis, float strength) {
    return std::max(1.0f + strength * (vis - 1.0f), 0.0f);
}

/// The shadow sample rt_trace writes for a light that the ground or a
/// building (RtScene::kRayStructure) stops: one that shadowedShare takes to
/// nothing at that strength, so no light comes through a floor or a wall
/// however soft the shadows are set - the Goldshire inn's cellar took 30% of
/// the hearth's flames seven yards above it at 70%. Below 0 as it must be;
/// the baked lamps' shadow takes it clamped to 0..1, a whole shadow. At
/// strength 0 there are no point shadows at all. rt_trace.comp.glsl's
/// rtHardShadowVis must agree.
inline float hardShadowVisibility(float strength) {
    return strength > 1e-3f ? (strength - 1.0f) / strength : 0.0f;
}

/// A rough measure of what a light adds to the view from `eye`, to keep the
/// ones that matter when there are more than the buffer holds: its strength,
/// times how much of its reach it shows - full when the eye is inside it,
/// falling with the square of the distance outside.
inline float importance(const PointLight& l, const glm::vec3& eye) {
    const float strength = std::max(l.color.r, std::max(l.color.g, l.color.b));
    const float reach = std::max(l.attenuationEnd, 0.01f);
    const float outside = std::max(glm::length(l.position - eye) - reach, 0.0f);
    return strength * reach * reach / (reach * reach + outside * outside);
}

/// How many point lights one frame may trace at most: the Debug Lights
/// "Light count limit" (dbglightcountlimit). Past it a crowded view keeps
/// the most important (selectLights) and drops the rest, so a light can come
/// and go as the camera moves; a higher limit keeps more of a city's at a
/// cost of the trace's time, which loops over every kept light per pixel.
/// The buffer the shader reads holds kMaxLightLimit (RtLighting).
inline constexpr int kMinLightLimit = 8;
inline constexpr int kMaxLightLimit = 2048;
/// The volumetric light's lamp array (volumetric_light::kMaxLights) holds as
/// many, so its High takes every lamp the trace hands it; a static_assert in
/// volumetric_light.cpp keeps the two together.
inline constexpr int kDefaultLightLimit = 512;
inline size_t lightLimit(int requested) {
    return static_cast<size_t>(std::clamp(requested, kMinLightLimit, kMaxLightLimit));
}

/// The group of a doodad's lights (PointLight::group): its instance's id,
/// never 0, apart from any other renderer's.
[[nodiscard]] inline uint32_t m2SourceGroup(uint32_t instanceId) { return 0x80000000u | (instanceId & 0x7fffffffu); }

/// Several lights of one source as one (U21, the user's request): their
/// colours summed - the source's whole strength, in its flames' colour, which
/// each part carries already - at their middle weighted by strength, as far
/// and as wide as the farthest-reaching of them; baked, carried, kind and
/// storey of the strongest. `parts` is never empty.
inline PointLight mergedLight(const std::vector<const PointLight*>& parts) {
    const auto strengthOf = [](const PointLight& l) { return std::max(l.color.r, std::max(l.color.g, l.color.b)); };
    const PointLight* strongest = parts.front();
    glm::vec3 color(0.0f), weighted(0.0f);
    float weights = 0.0f, start = 0.0f, end = 0.0f;
    for (const PointLight* p : parts) {
        if (strengthOf(*p) > strengthOf(*strongest)) strongest = p;
        color += p->color;
        const float w = std::max(strengthOf(*p), 0.0f);
        weighted += p->position * w;
        weights += w;
        start = std::max(start, p->attenuationStart);
        end = std::max(end, p->attenuationEnd);
    }
    PointLight out = *strongest;
    out.color = color;
    out.position = weights > 0.0f ? weighted / weights : strongest->position;
    out.attenuationStart = start;
    out.attenuationEnd = end;
    out.groupPart = parts.front()->groupPart;
    // The flame volume (flameRadius, flameRise) the widest of theirs, up to
    // the highest of their flames' tops.
    float flameTop = -1e30f;
    bool anyFlame = false;
    out.flameRadius = 0.0f;
    for (const PointLight* p : parts) {
        if (!(p->flameRadius > 0.0f) && !(p->flameRise > 0.0f)) continue;
        anyFlame = true;
        out.flameRadius = std::max(out.flameRadius, p->flameRadius);
        flameTop = std::max(flameTop, p->position.z + p->flameRise);
    }
    out.flameRise = anyFlame ? std::max(flameTop - out.position.z, 0.0f) : 0.0f;
    out.fixtureFacesOnly = false;
    for (const PointLight* p : parts) out.fixtureFacesOnly = out.fixtureFacesOnly || p->fixtureFacesOnly;
    return out;
}

/// How many lights each source may keep when `maxLights` must hold the
/// `counts` of the sources' lights, no fewer than one each (U21): every
/// source cut to the same most, the highest that fits, and one more each with
/// what is left over for the sources first in `order` (indices into counts)
/// that have more. Only for counts.size() <= maxLights; a source within the
/// most keeps all of its own.
inline std::vector<size_t> lightsPerSource(const std::vector<size_t>& counts, size_t maxLights,
                                           const std::vector<size_t>& order) {
    const auto total = [&](size_t cap) {
        size_t sum = 0;
        for (size_t c : counts) sum += std::min(c, cap);
        return sum;
    };
    size_t largest = 1;
    for (size_t c : counts) largest = std::max(largest, c);
    size_t most = 1;
    while (most < largest && total(most + 1) <= maxLights) ++most;
    std::vector<size_t> allowed(counts.size(), 0);
    for (size_t s = 0; s < counts.size(); ++s) allowed[s] = std::min(counts[s], most);
    size_t left = maxLights - std::min(maxLights, total(most));
    for (size_t s : order) {
        if (left == 0) break;
        if (s < counts.size() && counts[s] > allowed[s]) {
            ++allowed[s];
            --left;
        }
    }
    return allowed;
}

/// Why selectLights leaves a light out before any budget, the first test it
/// fails (the MCP server's rt_lights says it of a light not kept).
enum class LightDrop : uint8_t { None = 0, Faint, ShortReach, NotFinite, Far, OutOfView };
template <class Visible>
[[nodiscard]] LightDrop lightDropBeforeBudget(const PointLight& l, const glm::vec3& eye, float maxDistance,
                                              Visible&& visible) {
    constexpr float kMinStrength = 0.02f;
    constexpr float kMinReach = 0.25f;
    const float strength = std::max(l.color.r, std::max(l.color.g, l.color.b));
    if (!(strength >= kMinStrength)) return LightDrop::Faint;
    if (!(l.attenuationEnd >= kMinReach)) return LightDrop::ShortReach;
    if (!std::isfinite(l.position.x) || !std::isfinite(l.position.y) || !std::isfinite(l.position.z))
        return LightDrop::NotFinite;
    if (glm::length(l.position - eye) - l.attenuationEnd > maxDistance) return LightDrop::Far;
    if (!visible(l.position, l.attenuationEnd)) return LightDrop::OutOfView;
    return LightDrop::None;
}

/// Keep the lights that can light something within `maxDistance` of the eye
/// and that `visible(position, radius)` says reach into the view, at most
/// `maxLights`, most important first. Lights too faint or too small to see go
/// too (lightDropBeforeBudget). Returns the count kept.
///
/// More of them than that (U21, the user's request): first a source with
/// several lights (PointLight::group) gives up lights of its own, down to one,
/// so that every source still shines - its first ones (groupPart) kept, the
/// rest of it merged into one (mergedLight); every source cut to the same
/// most, the nearer sources keeping one more where there is room. Only where
/// even one light a source is too many, each source as one light and the most
/// important of those kept, as before. All of it from this frame's lights
/// alone, in an order that does not follow their flicker.
template <class Visible>
size_t selectLights(std::vector<PointLight>& lights, const glm::vec3& eye, float maxDistance,
                    size_t maxLights, Visible&& visible) {
    std::vector<uint32_t> candidates;
    candidates.reserve(lights.size());
    for (uint32_t i = 0; i < lights.size(); ++i) {
        if (lightDropBeforeBudget(lights[i], eye, maxDistance, visible) != LightDrop::None) continue;
        candidates.push_back(i);
    }
    std::vector<PointLight> pool;
    std::vector<uint32_t> poolIndex;  // the least index of the lights each pooled one stands for
    pool.reserve(std::min(candidates.size(), maxLights));
    if (candidates.size() <= maxLights) {
        for (uint32_t i : candidates) {
            pool.push_back(lights[i]);
            poolIndex.push_back(i);
        }
    } else {
        // The sources: a group's lights together, a light of no group alone,
        // each one's lights in their groupPart order.
        struct SourceLights {
            uint32_t group;
            std::vector<uint32_t> members;
        };
        std::vector<SourceLights> sources;
        {
            std::vector<std::pair<uint32_t, uint32_t>> keyed;  // (group, index)
            keyed.reserve(candidates.size());
            for (uint32_t i : candidates) keyed.emplace_back(lights[i].group, i);
            std::stable_sort(keyed.begin(), keyed.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            for (const auto& [group, index] : keyed) {
                if (group == 0 || sources.empty() || sources.back().group != group) sources.push_back({group, {}});
                sources.back().members.push_back(index);
            }
            for (SourceLights& s : sources) {
                std::stable_sort(s.members.begin(), s.members.end(), [&](uint32_t a, uint32_t b) {
                    return lights[a].groupPart != lights[b].groupPart ? lights[a].groupPart < lights[b].groupPart
                                                                      : a < b;
                });
            }
        }
        const auto rest = [&](const std::vector<uint32_t>& members, size_t from) {
            std::vector<const PointLight*> parts;
            uint32_t least = ~0u;
            for (size_t k = from; k < members.size(); ++k) {
                parts.push_back(&lights[members[k]]);
                least = std::min(least, members[k]);
            }
            pool.push_back(parts.size() == 1 ? *parts.front() : mergedLight(parts));
            poolIndex.push_back(least);
        };
        if (sources.size() <= maxLights) {
            std::vector<size_t> counts;
            counts.reserve(sources.size());
            for (const SourceLights& s : sources) counts.push_back(s.members.size());
            // The one more first for the nearer sources: by their first
            // light's distance, which moves with the camera and not with a
            // flame's flicker; ties by index.
            std::vector<float> away(sources.size());
            for (size_t s = 0; s < sources.size(); ++s) {
                away[s] = glm::length(lights[sources[s].members.front()].position - eye);
            }
            std::vector<size_t> order(sources.size());
            for (size_t s = 0; s < order.size(); ++s) order[s] = s;
            std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                if (away[a] != away[b]) return away[a] < away[b];
                return sources[a].members.front() < sources[b].members.front();
            });
            const std::vector<size_t> allowed = lightsPerSource(counts, maxLights, order);
            for (size_t s = 0; s < sources.size(); ++s) {
                const std::vector<uint32_t>& m = sources[s].members;
                const size_t own = allowed[s] >= m.size() ? m.size() : allowed[s] - 1;
                for (size_t k = 0; k < own; ++k) {
                    pool.push_back(lights[m[k]]);
                    poolIndex.push_back(m[k]);
                }
                if (own < m.size()) rest(m, own);
            }
        } else {
            for (const SourceLights& s : sources) rest(s.members, 0);
        }
    }
    struct Ranked {
        float score;
        uint32_t index;
        uint32_t pooled;
    };
    std::vector<Ranked> ranked;
    ranked.reserve(pool.size());
    for (uint32_t k = 0; k < pool.size(); ++k) ranked.push_back({importance(pool[k], eye), poolIndex[k], k});
    const size_t kept = std::min(ranked.size(), maxLights);
    // Ties by index, so the same lights keep the same order from frame to
    // frame and the accumulated shadows do not shuffle.
    auto better = [](const Ranked& a, const Ranked& b) {
        if (a.score != b.score) return a.score > b.score;
        return a.index != b.index ? a.index < b.index : a.pooled < b.pooled;
    };
    if (kept < ranked.size()) {
        std::nth_element(ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(kept), ranked.end(), better);
        ranked.resize(kept);
    }
    std::sort(ranked.begin(), ranked.end(), better);
    std::vector<PointLight> out;
    out.reserve(kept);
    for (const Ranked& r : ranked) out.push_back(pool[r.pooled]);
    lights.swap(out);
    return lights.size();
}

/// Two lights this close are one place: never two sources there.
inline constexpr float kCoincidentLights = 0.1f;
[[nodiscard]] inline bool coincide(const glm::vec3& a, const glm::vec3& b) {
    return glm::dot(a - b, a - b) < kCoincidentLights * kCoincidentLights;
}

/// Of lights standing in one place, the strongest alone. What is left for this
/// is what no one source can see: the map placing one fire twice, a crystal's
/// glow and the sparks over it. Summed, a doodad placed twice would burn double.
/// Which one is kept depends on nothing but the lights themselves (U28): the
/// stronger, between two as strong the one reaching farther, then by place.
/// An instance portal's two emitters stand 0.03 yards apart at one x, both at
/// the glow's strength ceiling; sorted by x alone, in whatever order they came,
/// the one kept and its reach (19 or 64 yards) changed from frame to frame.
template <class Light>
[[nodiscard]] bool outshines(const Light& a, const Light& b) {
    const float sa = std::max(a.color.r, std::max(a.color.g, a.color.b));
    const float sb = std::max(b.color.r, std::max(b.color.g, b.color.b));
    if (sa != sb) return sa > sb;
    if (a.attenuationEnd != b.attenuationEnd) return a.attenuationEnd > b.attenuationEnd;
    if (a.position.x != b.position.x) return a.position.x < b.position.x;
    if (a.position.y != b.position.y) return a.position.y < b.position.y;
    return a.position.z < b.position.z;
}
template <class Light>
void keepOneLightPerPlace(std::vector<Light>& lights) {
    // By x, then outshines. Sorted as a small key of each and then put in
    // that order, rather than moving the lights themselves about - a city's
    // few thousand, each a large record, every frame (T697). Lights equal
    // in all of it keep the order they came in.
    struct Key {
        float x, strength, end, y, z;
        uint32_t index;
    };
    thread_local std::vector<Key> keys;
    thread_local std::vector<Light> sorted;
    keys.resize(lights.size());
    for (size_t i = 0; i < lights.size(); ++i) {
        const Light& l = lights[i];
        keys[i] = {l.position.x, std::max(l.color.r, std::max(l.color.g, l.color.b)), l.attenuationEnd,
                   l.position.y, l.position.z, static_cast<uint32_t>(i)};
    }
    std::sort(keys.begin(), keys.end(), [](const Key& a, const Key& b) {
        if (a.x != b.x) return a.x < b.x;
        if (a.strength != b.strength) return a.strength > b.strength;
        if (a.end != b.end) return a.end > b.end;
        if (a.y != b.y) return a.y < b.y;
        if (a.z != b.z) return a.z < b.z;
        return a.index < b.index;
    });
    sorted.clear();
    sorted.reserve(lights.size());
    for (const Key& k : keys) sorted.push_back(std::move(lights[k.index]));
    lights.swap(sorted);
    size_t kept = 0;
    for (size_t i = 0; i < lights.size(); ++i) {
        bool merged = false;
        for (size_t k = kept; k-- > 0;) {
            if (lights[i].position.x - lights[k].position.x >= kCoincidentLights) break;
            if (!coincide(lights[i].position, lights[k].position)) continue;
            if (outshines(lights[i], lights[k])) lights[k] = lights[i];
            merged = true;
            break;
        }
        if (!merged) lights[kept++] = lights[i];
    }
    lights.resize(kept);
}

/// One part of a light shared out along its particles' path (a model's own
/// light in M2Renderer::pushAlongParticles, an emitter's glow light): onto
/// `anchor`, the first part of its path, when too faint to be traced; onto an
/// earlier part of the same split (from `splitFirst` on) that stands where it
/// does; else a light of its own. Answers where it went. Parts in one place
/// would otherwise meet keepOneLightPerPlace, which keeps the strongest alone:
/// a brazier's three parts a tenth of a yard apart came and went as their
/// spacing crossed kCoincidentLights - every brazier of the model at once, on
/// their shared global sequence (T443). Summed, the split stays the one light.
/// A part summed onto another keeps the flame volume (PointLight::flameRadius,
/// flameRise) that takes in both.
inline void joinFlameVolume(PointLight& into, const PointLight& part) {
    if (!(part.flameRadius > 0.0f) && !(part.flameRise > 0.0f)) return;
    const float top = std::max(into.position.z + into.flameRise, part.position.z + part.flameRise);
    into.flameRadius = std::max(into.flameRadius, part.flameRadius);
    into.flameRise = std::max(top - into.position.z, 0.0f);
}
template <class Light>
void joinFlameVolume(Light&, const Light&) {}

template <class Light>
size_t addSplitPart(std::vector<Light>& out, size_t splitFirst, std::optional<size_t> anchor, const Light& part) {
    const float strength = std::max(part.color.r, std::max(part.color.g, part.color.b));
    if (anchor && *anchor < out.size() && strength < kMinParticlePartStrength) {
        out[*anchor].color += part.color;
        joinFlameVolume(out[*anchor], part);
        return *anchor;
    }
    for (size_t k = splitFirst; k < out.size(); ++k) {
        if (coincide(out[k].position, part.position)) {
            out[k].color += part.color;
            joinFlameVolume(out[k], part);
            return k;
        }
    }
    out.push_back(part);
    return out.size() - 1;
}

/// The least reach an M2 light is given in the world, in yards (evaluateM2Light).
inline constexpr float kMinM2LightReach = 3.0f;
/// How much farther than its authored window a light reaches in the world.
/// The windows were set for lighting a model and its neighbours by vertex,
/// or a building's walls in its baked colours; on the ground beneath a
/// street lamp they stop short of the ground itself (Dalaran's lamps hang
/// nine and a half yards up with a reach of nine).
inline constexpr float kWorldReachScale = 1.5f;

/// A light's own place in its flicker, from where it stands (U19, the user's
/// wish): a stable hash of its position to a tenth of a yard, as a fraction
/// in [0, 1). The same fire keeps it over reloads; neighbours differ.
[[nodiscard]] inline float lightPhase01(const glm::vec3& at) {
    const auto q = [](float v) { return static_cast<uint32_t>(static_cast<int32_t>(std::floor(v * 10.0f))); };
    uint32_t h = 2166136261u;
    for (const uint32_t v : {q(at.x), q(at.y), q(at.z)}) {
        for (int b = 0; b < 4; ++b) {
            h ^= (v >> (8 * b)) & 0xffu;
            h *= 16777619u;
        }
    }
    h ^= h >> 15;
    h *= 0x2c1b3c6du;
    h ^= h >> 12;
    return static_cast<float>(h & 0xffffffu) / 16777216.0f;
}
/// That phase as a time offset into an M2 light's tracks (a minute's span,
/// taken modulo each loop) and as an angle for fireLight.
inline constexpr float kLightPhaseSpanMs = 60000.0f;
[[nodiscard]] inline float lightPhaseMs(const glm::vec3& at) { return lightPhase01(at) * kLightPhaseSpanMs; }
[[nodiscard]] inline float lightPhaseRadians(const glm::vec3& at) { return lightPhase01(at) * 6.2831853f; }

/// An M2 light as it is this frame: the diffuse colour times its intensity,
/// the attenuation window, and the position carried by its bone into the
/// world. None for a directional light, one switched off by its visibility
/// track, or one with no light to give. `bones` may be empty (an unanimated
/// model); the radii scale with the model.
inline std::optional<PointLight> evaluateM2Light(const pipeline::M2Light& light, int sequence,
                                                 float timeMs, float globalTimeMs,
                                                 const std::vector<uint32_t>& globalSequenceDurations,
                                                 const glm::mat4& modelMatrix,
                                                 const std::vector<glm::mat4>& bones,
                                                 float flickerStrength = 1.0f, float sequenceLoopMs = 0.0f,
                                                 float phaseMs = 0.0f) {
    if (light.type != 1) return std::nullopt;
    const auto& gs = globalSequenceDurations;
    if (m2_track::sampleFloat(light.visibility, sequence, timeMs, globalTimeMs, gs, 1.0f) == 0.0f)
        return std::nullopt;
    // Colour and strength as loops without a jump at the wrap, at the light's
    // own phase (U19/U20; m2_track::sampleLooped).
    const glm::vec3 color = m2_track::sampleVec3Looped(light.diffuseColor, sequence, timeMs, globalTimeMs, gs,
                                                       glm::vec3(0.0f), sequenceLoopMs, phaseMs);
    const float intensity = m2_track::sampleFloatLooped(light.diffuseIntensity, sequence, timeMs, globalTimeMs, gs,
                                                        0.0f, sequenceLoopMs, phaseMs);
    PointLight out;
    out.color = glm::max(color, glm::vec3(0.0f)) * std::max(intensity, 0.0f);
    // Debug Glow, "Model light flicker strength": the tracks' swing about
    // their own means (m2_track::meanFloat) scaled; 1 as they are.
    if (flickerStrength != 1.0f) {
        const float meanI = m2_track::meanFloat(light.diffuseIntensity, sequence, gs, 0.0f);
        const glm::vec3 meanC = m2_track::meanVec3(light.diffuseColor, sequence, gs, glm::vec3(0.0f));
        const float i = std::max(meanI + (intensity - meanI) * flickerStrength, 0.0f);
        const glm::vec3 c = glm::max(meanC + (color - meanC) * flickerStrength, glm::vec3(0.0f));
        out.color = glm::max(c, glm::vec3(0.0f)) * i;
    }
    if (std::max(out.color.r, std::max(out.color.g, out.color.b)) <= 0.0f) return std::nullopt;

    glm::mat4 toWorld = modelMatrix;
    if (light.bone >= 0 && static_cast<size_t>(light.bone) < bones.size()) {
        toWorld = toWorld * bones[static_cast<size_t>(light.bone)];
    }
    out.position = glm::vec3(toWorld * glm::vec4(light.position, 1.0f));
    const float scale = glm::length(glm::vec3(modelMatrix[0])) * kWorldReachScale;
    out.attenuationStart =
        std::max(m2_track::sampleFloat(light.attenuationStart, sequence, timeMs, globalTimeMs, gs, 0.0f), 0.0f) *
        scale;
    out.attenuationEnd =
        std::max(m2_track::sampleFloat(light.attenuationEnd, sequence, timeMs, globalTimeMs, gs, 0.0f), 0.0f) *
        scale;
    if (!(out.attenuationEnd > 0.0f)) return std::nullopt;
    // A torch's or a candle's window is often under a yard: what the client
    // lights with it is the model itself and the few models nearest, by
    // distance alone (the four nearest lights). Taken as it is it would light
    // nothing past the flame; the world gets at least this reach.
    out.attenuationEnd = std::max(out.attenuationEnd, kMinM2LightReach);
    return out;
}

/// An ordinary fire's colour, and a torch's.
inline constexpr glm::vec3 kFireColor{1.0f, 0.55f, 0.22f}, kTorchColor{1.0f, 0.62f, 0.3f};

/// The light of a fire that carries none of its own: a brazier, a bonfire, a
/// torch (the classifier's isBrazierOrFire and isTorch), whose glow the
/// original draws only as a card. At the top of its box, warm, reaching
/// some three times its size; flickering with `timeMs` and a phase of its
/// own so a row of torches does not breathe in step. `flickerScale` (Debug
/// Glow, "Fire flicker strength"): how much of the flicker's swing about its
/// mean 0.88 is kept, 1 as it is, 0 a steady light.
inline PointLight fireLight(const glm::vec3& boxMin, const glm::vec3& boxMax, const glm::mat4& modelMatrix,
                            bool torch, float timeMs, float phase, float flickerScale = 1.0f) {
    const glm::vec3 size = boxMax - boxMin;
    const glm::vec3 local(0.5f * (boxMin.x + boxMax.x), 0.5f * (boxMin.y + boxMax.y), boxMax.z - 0.2f * size.z);
    const float scale = glm::length(glm::vec3(modelMatrix[0]));
    const float extent = std::max(std::max(size.x, size.y), size.z) * scale;
    PointLight out;
    out.position = glm::vec3(modelMatrix * glm::vec4(local, 1.0f));
    const float t = timeMs * 0.001f;
    const float swing = 0.08f * std::sin(t * 7.3f + phase) + 0.04f * std::sin(t * 17.9f + 2.1f * phase);
    const float flicker = std::max(0.88f + swing * flickerScale, 0.0f);
    out.color = (torch ? kTorchColor : kFireColor) * flicker;
    out.attenuationEnd = std::clamp(extent * 3.0f, torch ? 4.0f : 5.0f, 14.0f) * kWorldReachScale;
    out.attenuationStart = 0.25f * out.attenuationEnd;
    out.source = Source::Fire;
    return out;
}

/// Whether an emitter's particles are a flame's: added to what is behind
/// them (blending 3 and 4), where smoke and ash are blended over it.
inline bool isFlameEmitter(const pipeline::M2ParticleEmitter& emitter) {
    return emitter.blendingType == 3 || emitter.blendingType == 4;
}

/// Where a fire's flame is in the world: the middle of its flame emitters,
/// each carried into the world by `carried(bone)` (the model's matrix times
/// the bone's), or of all its emitters where none is a flame's. None without
/// emitters. The top of the box fireLight takes is no place for it on many
/// fires: the box the file gives takes in how far the particles climb, and
/// the geometry can reach far above the flame - Orgrimmar's bonfire's box
/// goes up 23 of its yards where the flames burn one up, so its light hung
/// forty yards over the Valley of Strength, out of the view, and was culled.
///
/// `clouds`, one per emitter where given (particleCloudOffset), puts each
/// emitter's point at its particles rather than at the emitter itself.
template <class Carried>
std::optional<glm::vec3> flameCentre(const std::vector<pipeline::M2ParticleEmitter>& emitters,
                                     Carried&& carried,
                                     const std::vector<glm::vec3>* clouds = nullptr) {
    const bool anyFlame = std::any_of(emitters.begin(), emitters.end(), isFlameEmitter);
    glm::vec3 sum(0.0f);
    int count = 0;
    for (size_t i = 0; i < emitters.size(); ++i) {
        const pipeline::M2ParticleEmitter& e = emitters[i];
        if (anyFlame && !isFlameEmitter(e)) continue;
        const glm::mat4 toWorld = carried(e.bone);
        const glm::vec3 cloud = clouds && i < clouds->size() ? (*clouds)[i] : glm::vec3(0.0f);
        sum += glm::vec3(toWorld * glm::vec4(e.position + cloud, 1.0f));
        ++count;
    }
    if (count == 0) return std::nullopt;
    return sum / static_cast<float>(count);
}

/// What an emitter starts its particles with, read off its tracks at the
/// start of its animation (the values the cloud below is worked out from).
struct EmitterStart {
    float speed = 0.0f;
    float verticalRange = 0.0f;
    float horizontalRange = 0.0f;
    float gravity = 0.0f;
    float lifespan = 1.0f;
    float areaLength = 0.0f;
    float areaWidth = 0.0f;
    float zSource = 0.0f;
};

/// Where an emitter's particles are on average a second after it starts, in its
/// own space, from its emitter position: each particle given the mean of the
/// emitter's spreads instead of a roll of them - a grid of directions over its
/// vertical and horizontal ranges, born evenly over the second and moved by the
/// client's particle step (m2_particle::step) for its age - and those still
/// alive averaged. A fire's light at its emitter sat in the coals of Camp
/// Narache's braziers, under the flames it gives the light of, and the bowl's
/// rim threw long wedges of shadow over the ground from there; the flames
/// themselves are this far above it. The emitter's shape is taken as the client
/// gives it; a spline's particles are left at the emitter.
inline glm::vec3 particleCloudOffset(const pipeline::M2ParticleEmitter& emitter, const EmitterStart& start,
                                     float dragPerSecond) {
    if (emitter.emitterType == 3) return glm::vec3(0.0f);
    constexpr int kGrid = 5;          // directions across each range
    constexpr int kBirths = 24;       // birth times over the second
    constexpr float kWindow = 1.0f;   // seconds of emission
    constexpr float kStep = 1.0f / 60.0f;
    const float life = std::max(start.lifespan, 0.001f);
    m2_particle::StepParams params;
    params.gravity = start.gravity;
    params.drag = dragPerSecond;
    params.wind = emitter.windVector;
    params.windTime = emitter.windTime;
    const float zSource = m2_particle::zSourceValue(start.zSource);
    glm::dvec3 sum(0.0);
    double alive = 0.0;
    for (int b = 0; b < kBirths; ++b) {
        const float age = kWindow * (1.0f - (static_cast<float>(b) + 0.5f) / kBirths);
        if (age >= life) continue;
        for (int gi = 0; gi < kGrid; ++gi) {
            for (int gj = 0; gj < kGrid; ++gj) {
                const float u = -1.0f + 2.0f * (static_cast<float>(gi) + 0.5f) / kGrid;
                const float v = -1.0f + 2.0f * (static_cast<float>(gj) + 0.5f) / kGrid;
                const float pol = u * start.verticalRange;
                const float az = v * start.horizontalRange;
                glm::vec3 offset(0.0f);
                glm::vec3 dir(0.0f, 0.0f, 1.0f);
                if (emitter.emitterType == 2) {
                    const glm::vec3 out(std::cos(az) * std::cos(pol), std::sin(az) * std::cos(pol), std::sin(pol));
                    offset = out * (0.5f * (start.areaLength + start.areaWidth));
                    if (zSource != 0.0f) dir = m2_particle::sphereZSourceDirection(offset, zSource);
                    else if (emitter.flags & 0x8000) dir = glm::vec3(0.0f, 0.0f, 1.0f);
                    else dir = out;
                } else if (zSource != 0.0f) {
                    dir = m2_particle::zSourceDirection(offset, zSource);
                } else {
                    dir = glm::vec3(std::cos(az) * std::sin(pol), std::sin(az) * std::sin(pol), std::cos(pol));
                }
                glm::vec3 pos = offset;
                glm::vec3 vel = dir * start.speed;
                float t = 0.0f;
                while (t + 1e-6f < age) {
                    const float dt = std::min(kStep, age - t);
                    m2_particle::step(pos, vel, t, dt, params);
                    t += dt;
                }
                sum += glm::dvec3(pos);
                alive += 1.0;
            }
        }
    }
    if (alive <= 0.0) return glm::vec3(0.0f);
    return glm::vec3(sum / alive);
}

/// The light of a lamp that carries none of its own: a street lamp, a
/// hanging lantern, a sconce (the classifier's isLanternLike). None of the
/// human lamps and lanterns has an M2 light (their files list none); the
/// original draws only their glowing glass. The light sits at `local`, the
/// middle of that glass in the model's space (lampGlowCentre), warm, reaching
/// some nine yards. Its glass glows at every hour, and so does its light.
inline constexpr float kLampReach = 6.0f;
inline constexpr glm::vec3 kLampColor{1.0f, 0.78f, 0.48f};
inline PointLight lampLight(const glm::vec3& local, const glm::mat4& modelMatrix) {
    PointLight out;
    out.position = glm::vec3(modelMatrix * glm::vec4(local, 1.0f));
    const float scale = glm::length(glm::vec3(modelMatrix[0]));
    out.color = kLampColor;
    out.attenuationEnd = std::clamp(kLampReach * scale, 3.0f, 12.0f) * kWorldReachScale;
    out.attenuationStart = 0.2f * out.attenuationEnd;
    out.source = Source::Lamp;
    return out;
}

/// A lamp's light sized to what of it is seen glowing (T704, user decision
/// 2026-12-22): a candle is no street lamp. `size` is the visible source's
/// width in yards in the world - its glowing batches' extent, or with none
/// its flames' particles across where they are emitted - and a lamp at least
/// kLampFullSize wide (a lantern's glass, a street lamp's) keeps lampLight's
/// strength and reach. A smaller one is the share size / kLampFullSize of
/// it (no less than kLampMinShare): its reach that share, its strength that
/// share squared, as the glowing area. Dalaran's cellar candles - a flame of
/// a tenth of a yard under a glow of half a yard, a third of a yard on the
/// mean - each lit as a street lamp, and twenty-two of them filled the air
/// with light. Unknown (0): as before.
inline constexpr float kLampFullSize = 0.5f;
inline constexpr float kLampMinShare = 0.15f;
[[nodiscard]] inline float lampSizeShare(float size) {
    if (!(size > 0.0f)) return 1.0f;
    return std::clamp(size / kLampFullSize, kLampMinShare, 1.0f);
}
inline void sizeLampToSource(PointLight& l, float size) {
    const float share = lampSizeShare(size);
    l.color *= share * share;
    l.attenuationEnd *= share;
    l.attenuationStart *= share;
}

/// Where a lamp's light comes from in its model's space: the middle of what
/// glows - its unlit or additive batches, or its glow cards - weighted by
/// their vertices; the top of its box, as a fire's, when none does.
/// `glowing(i)` says whether index i of `indices` belongs to such a batch.
template <class Glowing>
glm::vec3 lampGlowCentre(const std::vector<glm::vec3>& positions, const std::vector<uint16_t>& indices,
                         Glowing&& glowing, const glm::vec3& boxMin, const glm::vec3& boxMax) {
    glm::dvec3 sum(0.0);
    double count = 0.0;
    for (size_t i = 0; i < indices.size(); ++i) {
        if (indices[i] >= positions.size() || !glowing(i)) continue;
        sum += glm::dvec3(positions[indices[i]]);
        count += 1.0;
    }
    if (count > 0.0) return glm::vec3(sum / count);
    const glm::vec3 size = boxMax - boxMin;
    return {0.5f * (boxMin.x + boxMax.x), 0.5f * (boxMin.y + boxMax.y), boxMax.z - 0.2f * size.z};
}

/// How much of the sphere round a lamp's light `point` its own opaque faces
/// close off: the share of `directions` evenly spread rays from it that meet
/// a triangle `opaque(i)` names (i its first index in `indices`), whichever
/// way the triangle faces. A lamp's own faces but its glass stop its light
/// (T664); one whose point sits inside its opaque body - this near 1 - would
/// light nothing by that rule (lampEnclosed).
template <class Opaque>
float enclosedShare(const std::vector<glm::vec3>& positions, const std::vector<uint16_t>& indices,
                    Opaque&& opaque, const glm::vec3& point, int directions = 64) {
    if (directions <= 0) return 0.0f;
    int blocked = 0;
    const float golden = 2.39996323f;
    for (int k = 0; k < directions; ++k) {
        const float z = 1.0f - (2.0f * float(k) + 1.0f) / float(directions);
        const float r = std::sqrt(std::max(0.0f, 1.0f - z * z));
        const glm::vec3 dir(r * std::cos(golden * float(k)), r * std::sin(golden * float(k)), z);
        for (size_t i = 0; i + 2 < indices.size(); i += 3) {
            if (indices[i] >= positions.size() || indices[i + 1] >= positions.size() ||
                indices[i + 2] >= positions.size() || !opaque(i)) {
                continue;
            }
            const glm::vec3 a = positions[indices[i]], b = positions[indices[i + 1]], c = positions[indices[i + 2]];
            const glm::vec3 e1 = b - a, e2 = c - a;
            const glm::vec3 pv = glm::cross(dir, e2);
            const float det = glm::dot(e1, pv);
            if (std::abs(det) < 1e-9f) continue;
            const float inv = 1.0f / det;
            const glm::vec3 tv = point - a;
            const float u = glm::dot(tv, pv) * inv;
            if (u < 0.0f || u > 1.0f) continue;
            const glm::vec3 qv = glm::cross(tv, e1);
            const float v = glm::dot(dir, qv) * inv;
            if (v < 0.0f || u + v > 1.0f) continue;
            if (glm::dot(e2, qv) * inv > 1e-4f) {
                ++blocked;
                break;
            }
        }
    }
    return float(blocked) / float(directions);
}

/// Over this share closed off, a lamp is enclosed (enclosedShare): its own
/// fixture stops its light only by the faces turned toward it.
inline constexpr float kLampEnclosedShare = 0.85f;

/// The bone that carries most of what glows - each glowing vertex's
/// heaviest bone, counted once per index - for a lamp on a chain, a lantern
/// that swings, whose glass the bones move away from its bind pose. ~0u when
/// nothing glows or no vertex has a weight. `glowing(i)` as lampGlowCentre's.
template <class Glowing>
uint32_t dominantBone(const std::vector<pipeline::M2Vertex>& vertices, const std::vector<uint16_t>& indices,
                      Glowing&& glowing) {
    std::vector<uint32_t> votes;
    for (size_t i = 0; i < indices.size(); ++i) {
        if (indices[i] >= vertices.size() || !glowing(i)) continue;
        const pipeline::M2Vertex& v = vertices[indices[i]];
        int best = -1;
        for (int k = 0; k < 4; ++k) {
            if (v.boneWeights[k] > 0 && (best < 0 || v.boneWeights[k] > v.boneWeights[best])) best = k;
        }
        if (best < 0) continue;
        const uint32_t bone = v.boneIndices[best];
        if (bone >= votes.size()) votes.resize(bone + 1, 0);
        ++votes[bone];
    }
    uint32_t bone = ~0u;
    uint32_t most = 0;
    for (uint32_t b = 0; b < votes.size(); ++b) {
        if (votes[b] > most) {
            most = votes[b];
            bone = b;
        }
    }
    return bone;
}

/// A model that is a flat sheet: half a yard or more across and no thicker
/// than a tenth of that (nor than 0.15 yards) - a rug, a doormat. It is kept
/// out of the ray traced scene as an occluder (M2Renderer::registerRtModel).
inline bool isFlatSheet(const std::vector<pipeline::M2Vertex>& vertices) {
    if (vertices.empty()) return false;
    glm::vec3 lo(vertices[0].position), hi(vertices[0].position);
    for (const auto& v : vertices) {
        lo = glm::min(lo, v.position);
        hi = glm::max(hi, v.position);
    }
    const glm::vec3 size = hi - lo;
    const float across = std::max(size.x, size.y);
    return across >= 0.5f && size.z < 0.15f && size.z < 0.1f * across;
}

/// The matrix that carries a point of a model's space into the world this
/// frame: the model's, times `bone`'s pose where the instance has one.
inline glm::mat4 boneCarried(const glm::mat4& modelMatrix, const std::vector<glm::mat4>& bones, uint32_t bone) {
    return bone < bones.size() ? modelMatrix * bones[bone] : modelMatrix;
}

/// For each bone, the bone that turns what it carries toward the camera:
/// itself where it is a spherical billboard (`billboard[b]`), else the
/// nearest of its parents that is (`parents[b]`, below 0 for a root); ~0u
/// where none is. A cycle in a broken file ends the walk.
inline std::vector<uint32_t> billboardOwners(const std::vector<int16_t>& parents, const std::vector<bool>& billboard) {
    std::vector<uint32_t> owners(parents.size(), ~0u);
    for (size_t b = 0; b < parents.size(); ++b) {
        size_t at = b;
        for (size_t hops = 0; hops <= parents.size(); ++hops) {
            if (at < billboard.size() && billboard[at]) {
                owners[b] = static_cast<uint32_t>(at);
                break;
            }
            if (parents[at] < 0 || static_cast<size_t>(parents[at]) >= parents.size()) break;
            at = static_cast<size_t>(parents[at]);
        }
    }
    return owners;
}

/// boneCarried for what the traced lighting places - a light, a piece of a
/// model that casts - the same from wherever the camera looks at it. A
/// billboard bone (`billboard`, from billboardOwners; ~0u for none) turns
/// its card to face the camera about its `pivot` every frame, and a light
/// at the card or a piece hanging from it went round with the camera: a
/// Hallow's End skull lantern's glow, a few tenths of a yard off its pivot,
/// swung its light about the beam it hangs from, and the beam's shadow
/// turned across the ground as the camera moved. Such a point is carried
/// to where the bones take the pivot - which the turn leaves in place -
/// and keeps its authored offset from it, turned only by the model.
inline glm::mat4 steadyBoneCarried(const glm::mat4& modelMatrix, const std::vector<glm::mat4>& bones, uint32_t bone,
                                   uint32_t billboard, const glm::vec3& pivot) {
    if (billboard < bones.size()) {
        const glm::vec3 at = glm::vec3(bones[billboard] * glm::vec4(pivot, 1.0f));
        glm::mat4 shift(1.0f);
        shift[3] = glm::vec4(at - pivot, 1.0f);
        return modelMatrix * shift;
    }
    return boneCarried(modelMatrix, bones, bone);
}

/// A WMO's omni light (MOLT type 0) placed by its instance. Spot,
/// directional and ambient lights are only the baked lighting's.
inline std::optional<PointLight> placeWmoLight(const glm::vec3& localPosition, const glm::vec3& color,
                                               float intensity, float attenuationStart,
                                               float attenuationEnd, uint32_t type,
                                               const glm::mat4& modelMatrix) {
    if (type != 0) return std::nullopt;
    if (!(attenuationEnd > 0.0f) || !(intensity > 0.0f)) return std::nullopt;
    PointLight out;
    out.position = glm::vec3(modelMatrix * glm::vec4(localPosition, 1.0f));
    const float scale = glm::length(glm::vec3(modelMatrix[0])) * kWorldReachScale;
    out.color = glm::max(color, glm::vec3(0.0f)) * intensity;
    out.attenuationStart = std::max(attenuationStart, 0.0f) * scale;
    out.attenuationEnd = attenuationEnd * scale;
    out.baked = true;
    out.source = Source::Building;
    return out;
}

}  // namespace wowee::rendering::rt_lights
