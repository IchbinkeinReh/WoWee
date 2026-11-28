#pragma once

/// The light of what glows: a model's or a building's emissive surfaces - its
/// unlit and additive batches, glow cards, lava, crystals, lamp glass
/// - and a particle emitter's particles. The original
/// lights nothing with either; RtLighting does, in its modes only, beside the
/// lights the files carry (rt_point_lights.hpp).
///
/// A surface's glow is gathered once, when its model loads: the glowing
/// triangles binned by place into a few patches, each with its area, its
/// middle and its colour - the glowing texture's mean (VkTexture::averageColor,
/// from the BLP's small mip) times the batch's colour. Per frame each patch
/// near the camera is one light. An emitter's glow is its steady state - its
/// rate, lifespan and tracks over a particle's life (steadyParticleGlow) -
/// and it shines while any of its particles is drawn.
///
/// Pure: the parts here are what tests/test_rt_glow.cpp checks.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <unordered_map>
#include <vector>

#include <glm/glm.hpp>

#include "rendering/rt_point_lights.hpp"

namespace wowee::rendering::rt_lights {

/// A glowing patch of a model in its own space.
struct GlowPatch {
    glm::vec3 centre{0.0f};  // area-weighted middle
    float area = 0.0f;       // square yards, before the instance's scale
    glm::vec3 color{0.0f};   // area-weighted emitted colour, 0..1 a channel
    /// The batch that gives most of it, whose colour and transparency tracks
    /// scale it per frame where they move (~0 where none does).
    uint32_t animatedBatch = ~0u;
    /// The bone that carries most of it (rt_lights::boneCarried), ~0 for the
    /// model's own space.
    uint32_t bone = ~0u;
    /// The area-weighted mean of its triangles' face normals (by their
    /// winding): about unit length for a flat glow seen from one side - a
    /// window, a sign - and short where its faces turn every way (a crystal,
    /// a two-sided card). See glowStandOff.
    glm::vec3 normal{0.0f};
};

/// Where a patch's light sits: off its middle along its normal, on the side
/// it shows, where its faces mostly agree on one (|normal| over a half) - a
/// light in the plane of a window or a wall's glowing trim lit the room
/// behind the wall as much as the street before it, since a ray stopping
/// short of the light never meets the wall it sits in. In the middle where
/// they do not.
inline constexpr float kGlowStandOff = 0.4f;
inline glm::vec3 glowStandOff(const GlowPatch& patch) {
    const float len = glm::length(patch.normal);
    if (!(len > 0.5f)) return patch.centre;
    return patch.centre + patch.normal / len * kGlowStandOff;
}

/// How large a cell glowing triangles are binned by, in yards of the model's
/// own space: one light for a lamp's glass, a few along a lava flow.
inline constexpr float kGlowCell = 6.0f;
/// The most lights one model's glow becomes.
inline constexpr size_t kMaxGlowPatches = 4;
/// A patch dimmer than this (its brightest channel) or smaller than this
/// (square yards) lights nothing worth a light.
inline constexpr float kMinGlowBrightness = 0.12f;
inline constexpr float kMinGlowArea = 0.0005f;

/// What a batch glows with, by its material alone - nothing by what the model
/// is or is called: an added batch (blend 3, 4), an unlit one (material flag
/// 0x1) or a glow card shows its texture's mean over what of it is visible
/// (`texel`, times `alphaCoverage` for a blended one) times its colour; a
/// modulate (blend 5 and up) darkens and glows at nothing; an unlit opaque
/// or alpha batch whose texture is dark (a statue's stone, a black cloth)
/// glows at nothing either - lit by nothing, it shows its texture as it is,
/// and only a bright one (kMinUnlitGlow) reads as a source. Nullopt for a
/// batch that does not glow; finish() drops what is too dim or too small.
inline constexpr float kMinUnlitGlow = 0.35f;
inline std::optional<glm::vec3> batchGlowColor(uint16_t blendMode, bool unlit, bool glowCard, float opacity,
                                               const glm::vec3& texel, float alphaCoverage, const glm::vec3& tint) {
    if (opacity < 0.01f || blendMode >= 5) return std::nullopt;
    const bool additive = blendMode == 3 || blendMode == 4;
    if (!additive && !unlit && !glowCard) return std::nullopt;
    glm::vec3 color = texel;
    if (blendMode != 0) color *= alphaCoverage;
    color *= tint;
    const float bright = std::max(color.r, std::max(color.g, color.b));
    if (!additive && !glowCard && bright < kMinUnlitGlow) return std::nullopt;
    return color;
}

/// Gathers glowing triangles into patches (GlowPatch).
class GlowBuilder {
public:
    /// `cell`: how large a cell triangles are binned by (kGlowCell for a model).
    explicit GlowBuilder(float cell = kGlowCell) : cell_(cell) {}

    /// One triangle of a glowing batch, `color` what it emits (the texture's
    /// mean times the batch's colour), `batch` the batch it is of and whether
    /// that batch's colour moves, `bone` the bone that carries it (~0 none).
    void addTriangle(const glm::vec3& a, const glm::vec3& b, const glm::vec3& c, const glm::vec3& color,
                     uint32_t batch, bool animated, uint32_t bone = ~0u) {
        const float area = 0.5f * glm::length(glm::cross(b - a, c - a));
        if (!(area > 0.0f) || !std::isfinite(area)) return;
        const glm::vec3 mid = (a + b + c) / 3.0f;
        const glm::ivec3 k = glm::ivec3(glm::floor(mid / cell_));
        const int64_t key = (int64_t(k.x & 0x1fffff) << 42) | (int64_t(k.y & 0x1fffff) << 21) | int64_t(k.z & 0x1fffff);
        Cell& cell = cells_[key];
        cell.area += area;
        cell.normal += glm::dvec3(glm::cross(b - a, c - a)) * 0.5;  // area-weighted
        cell.centre += glm::dvec3(mid) * double(area);
        cell.color += glm::dvec3(color) * double(area);
        if (animated && area > cell.animatedArea) {
            cell.animatedArea = area;
            cell.animatedBatch = batch;
        }
        if (bone != ~0u) {
            float& w = cell.boneArea[bone];
            w += area;
            if (w > cell.bestBoneArea) {
                cell.bestBoneArea = w;
                cell.bone = bone;
            }
        }
    }

    /// The patches: the brightest cells, at most `maxPatches`, the rest merged
    /// into the nearest of them so their light is not lost; the dim and the
    /// tiny dropped.
    std::vector<GlowPatch> finish(size_t maxPatches = kMaxGlowPatches) const {
        struct Ranked {
            GlowPatch patch;
            double power;
        };
        std::vector<Ranked> all;
        all.reserve(cells_.size());
        for (const auto& [key, cell] : cells_) {
            if (!(cell.area > 0.0)) continue;
            GlowPatch p;
            p.area = float(cell.area);
            p.centre = glm::vec3(cell.centre / cell.area);
            p.color = glm::vec3(cell.color / cell.area);
            p.animatedBatch = cell.animatedBatch;
            p.bone = cell.bone;
            p.normal = glm::vec3(cell.normal / cell.area);
            const float bright = std::max(p.color.r, std::max(p.color.g, p.color.b));
            all.push_back({p, double(bright) * cell.area});
        }
        // By power, then by place, so the same model gives the same patches.
        std::sort(all.begin(), all.end(), [](const Ranked& lhs, const Ranked& rhs) {
            if (lhs.power != rhs.power) return lhs.power > rhs.power;
            if (lhs.patch.centre.x != rhs.patch.centre.x) return lhs.patch.centre.x < rhs.patch.centre.x;
            if (lhs.patch.centre.y != rhs.patch.centre.y) return lhs.patch.centre.y < rhs.patch.centre.y;
            return lhs.patch.centre.z < rhs.patch.centre.z;
        });
        const size_t kept = std::min(all.size(), maxPatches);
        std::vector<GlowPatch> out;
        for (size_t i = 0; i < kept; ++i) out.push_back(all[i].patch);
        // The rest into the nearest kept patch, area-weighted.
        for (size_t i = kept; i < all.size(); ++i) {
            const GlowPatch& r = all[i].patch;
            size_t best = 0;
            float bestD = INFINITY;
            for (size_t j = 0; j < out.size(); ++j) {
                const float d = glm::length(out[j].centre - r.centre);
                if (d < bestD) {
                    bestD = d;
                    best = j;
                }
            }
            GlowPatch& m = out[best];
            const float total = m.area + r.area;
            m.centre = (m.centre * m.area + r.centre * r.area) / total;
            m.color = (m.color * m.area + r.color * r.area) / total;
            m.normal = (m.normal * m.area + r.normal * r.area) / total;
            m.area = total;
        }
        out.erase(std::remove_if(out.begin(), out.end(),
                                 [](const GlowPatch& p) {
                                     const float bright = std::max(p.color.r, std::max(p.color.g, p.color.b));
                                     return !(bright >= kMinGlowBrightness) || !(p.area >= kMinGlowArea);
                                 }),
                  out.end());
        return out;
    }

    [[nodiscard]] bool empty() const { return cells_.empty(); }

private:
    struct Cell {
        double area = 0.0;
        glm::dvec3 centre{0.0};
        glm::dvec3 color{0.0};
        glm::dvec3 normal{0.0};
        float animatedArea = 0.0f;
        uint32_t animatedBatch = ~0u;
        std::unordered_map<uint32_t, float> boneArea;
        float bestBoneArea = 0.0f;
        uint32_t bone = ~0u;
    };
    std::unordered_map<int64_t, Cell> cells_;
    float cell_ = kGlowCell;
};

/// A glow's light by its power - its mean brightness times the square yards
/// it glows over, what it sends out in all: its strength and its reach
/// grow with the power's square root (the distance a given light level is
/// reached at), up to a ceiling. Set so a lamp's glass (some 0.2) lights as a
/// lamp does, about 0.9 and five yards, a hearth fire's flames (some 0.5) as
/// a fire does, and a candle's (some 0.01) a little, close by; a lava flow or
/// a wall of glowing crystals stops at the ceiling.
inline constexpr float kGlowStrengthPerRootPower = 2.0f;
inline constexpr float kGlowMaxStrength = 1.2f;
inline constexpr float kGlowReachPerRootPower = 12.0f;
inline constexpr float kGlowMinReach = 2.5f;
inline constexpr float kGlowMaxReach = 16.0f;

/// The light of a glowing patch or emitter at `position` (world), emitting
/// `color` (its mean over the glow, 0..1 a channel) over `area` square yards
/// (world): of the glow's hue, as strong and reaching as far as its power
/// says. Zero colour for one that gives none (selectLights drops it).
///
/// `scale`: the instance's size over its model's. The ceiling on the reach is
/// set for a model as authored; one placed at seven times its size - the
/// demon crystals over Sunstrider Isle, their glow a dozen yards up -
/// reaches farther, by the square root of its size, or its light gave out
/// before it reached the ground under it. By the size itself, seven of the
/// ceiling's reach, a crystal lit the isle green for a hundred yards.
inline PointLight glowLight(const glm::vec3& position, const glm::vec3& color, float area, Source source,
                            float scale = 1.0f) {
    PointLight out;
    out.position = position;
    out.source = source;
    const glm::vec3 c = glm::clamp(color, glm::vec3(0.0f), glm::vec3(1.0f));
    const float bright = std::max(c.r, std::max(c.g, c.b));
    if (!(bright > 0.0f) || !(area > 0.0f) || !std::isfinite(area)) return out;
    const float root = std::sqrt(bright * area);
    const float ceiling = kGlowMaxReach * std::sqrt(std::isfinite(scale) ? std::max(scale, 1.0f) : 1.0f);
    out.attenuationEnd = std::clamp(kGlowReachPerRootPower * root, kGlowMinReach, ceiling);
    out.attenuationStart = 0.15f * out.attenuationEnd;
    out.color = c / bright * std::min(kGlowStrengthPerRootPower * root, kGlowMaxStrength);
    return out;
}

/// Lava: a magma liquid surface (LiquidType's material 2) glows as an
/// emissive area the original lights nothing with. Its drawn tiles become
/// glowing triangles binned as a model's glow is (GlowBuilder), in cells of
/// kLavaCell yards - one light each, every cell kept, since one surface may
/// be a whole ADT tile's lava (533 yards across) - each lifted kLavaLightLift
/// above the lava so the ground about it is lit from above rather than along
/// itself, of a lava's orange. A cell's light is a full glow's (16 yards,
/// glowLight's caps), so a point by a lava lake takes three or four of them;
/// WaterRenderer::collectRtLights keeps the nearest kMaxLavaLights.
inline constexpr float kLavaCell = 16.0f;
inline constexpr float kLavaLightLift = 1.0f;
inline constexpr glm::vec3 kLavaGlowColor{1.0f, 0.42f, 0.1f};

/// The glowing patches of a liquid grid: `positions` its (width + 1) x
/// (height + 1) vertices row by row, `rendered(x, y)` whether tile (x, y) is
/// drawn. Empty for a grid with no drawn tile.
template <class Rendered>
std::vector<GlowPatch> liquidGlowPatches(const std::vector<glm::vec3>& positions, int width, int height,
                                         Rendered&& rendered, const glm::vec3& color = kLavaGlowColor) {
    GlowBuilder builder(kLavaCell);
    const int row = width + 1;
    if (width <= 0 || height <= 0 || positions.size() < size_t(row) * size_t(height + 1)) return {};
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            if (!rendered(x, y)) continue;
            const glm::vec3& a = positions[size_t(y) * row + x];
            const glm::vec3& b = positions[size_t(y) * row + x + 1];
            const glm::vec3& c = positions[size_t(y + 1) * row + x];
            const glm::vec3& d = positions[size_t(y + 1) * row + x + 1];
            builder.addTriangle(a, c, b, color, ~0u, false);
            builder.addTriangle(b, c, d, color, ~0u, false);
        }
    }
    std::vector<GlowPatch> patches = builder.finish(std::numeric_limits<size_t>::max());
    for (GlowPatch& p : patches) p.centre.z += kLavaLightLift;
    return patches;
}

/// What an emitter's particles give of light by how they are blended: the
/// adds (3 and 4) all of theirs, an unlit alpha or opaque one some (its
/// colour is its own, but it covers as much as it shows), and none for one
/// lit by the world (smoke, dust) or a modulate, which darkens.
inline float particleGlowWeight(uint16_t blendType, bool unlit) {
    if (blendType == 3 || blendType == 4) return 1.0f;
    if (blendType >= 5) return 0.0f;
    return unlit ? 0.35f : 0.0f;
}

/// An emitter's light against a surface's of the same power: a fire is
/// several emitters (flames, embers, sparks) over one another, each summed
/// on its own, and its particles crowd into a small space, so as a surface
/// would each of them lit a hearth's room like a bonfire. A third of the
/// strength (kParticleGain), and the model's emitters together capped
/// (kMaxParticleModelStrength). Their reach is a glow's of the same power, up
/// to a glow's ceiling: a fixed 10 yards here cut a big bonfire's light short
/// while its strength still grew (user decision, 2026-11-11).
inline constexpr float kParticleGain = 0.35f;

/// The most one model's emitters give together (their brightest channels
/// summed): a fire's few emitters about a fireLight's, while a model with
/// a flame on every hoof and along its mane (the Dreadsteed, a dozen and
/// more emitters) gives no more than that, not a dozen fires' worth.
inline constexpr float kMaxParticleModelStrength = 1.0f;

/// Scale lights[first..] down together so their strengths sum to at most
/// `cap`; what they light keeps its share of each.
inline void capTotalStrength(std::vector<PointLight>& lights, size_t first, float cap) {
    float total = 0.0f;
    for (size_t i = first; i < lights.size(); ++i) {
        const glm::vec3& c = lights[i].color;
        total += std::max(c.r, std::max(c.g, c.b));
    }
    if (!(total > cap)) return;
    const float scale = cap / total;
    for (size_t i = first; i < lights.size(); ++i) lights[i].color *= scale;
}

/// The most one model's glow patches give together (user decision
/// 2026-11-29): the same total as its emitters'. A patch's strength grows
/// with the square root of its power, so a model whose glow falls into
/// several cells - the Halls of Reflection portal, four patches of some 0.74
/// - summed to three lamps' worth where one surface glows. Scaled together
/// (capTotalStrength) from this frame's strengths alone: each patch keeps its
/// hue, its reach and its share; a model under the total is as it was.
inline constexpr float kMaxGlowModelStrength = kMaxParticleModelStrength;

/// lights[first..] being one model instance's glow patches: their total held
/// to kMaxGlowModelStrength.
inline void capModelGlow(std::vector<PointLight>& lights, size_t first) {
    capTotalStrength(lights, first, kMaxGlowModelStrength);
}

/// One emitter's glow in its steady state (U28): what its particles give on
/// average while it emits at its rate - so many alive at a time (rate x
/// lifespan), each over its life by its colour (times its texture's mean),
/// alpha and size - not the particles alive this frame. Summed from those
/// alive, an emitter whose few large particles came and went lit by fits,
/// and two of an instance portal's emitters in one place, whose strengths
/// met at the ceiling, gave its light the one's reach or the other's from
/// frame to frame. Where the light stands is the particles' mean path
/// (rt_particle_lights.hpp), worked out from the emitter as well; whether it
/// shines at all is whether any of its particles is drawn (`shown`), as a
/// light follows only what is seen of its source.
struct ParticleGlow {
    glm::vec3 weightedColor{0.0f};
    float weight = 0.0f;  // the area its particles emit over, by alpha and blend
    /// Its particles drawn this frame. What it lights is not counted by them.
    uint32_t shown = 0;

    /// One sample of its particles' life: `many` of them at a time with this
    /// colour (times the texture's mean), alpha and half size, its emitter's
    /// particleGlowWeight.
    void addSample(const glm::vec3& color, float alpha, float halfSize, float blendWeight, float many) {
        const float w = std::max(alpha, 0.0f) * 4.0f * halfSize * halfSize * blendWeight * many;
        if (!(w > 0.0f) || !std::isfinite(w)) return;
        weightedColor += color * w;
        weight += w;
    }

    /// Its light at `position`, of its particles' mean colour, as large as
    /// they are together on average - nothing while none of them is drawn.
    /// `scale`: the instance's size over its model's, which raises the
    /// reach's ceiling as it does a glow's.
    [[nodiscard]] std::optional<PointLight> light(const glm::vec3& position, float scale = 1.0f) const {
        if (shown == 0 || !(weight > 0.0f)) return std::nullopt;
        PointLight l = glowLight(position, weightedColor / weight, weight, Source::Particle, scale);
        l.color *= kParticleGain;
        return l;
    }
};

/// An emitter's light this frame: its steady glow (steadyParticleGlow, which
/// counts no particles drawn) with `shown`, how many of its particles are
/// drawn now - nothing while none is (T475).
inline std::optional<PointLight> shownEmitterLight(ParticleGlow steady, uint32_t shown, const glm::vec3& position,
                                                   float scale = 1.0f) {
    steady.shown = shown;
    return steady.light(position, scale);
}

/// How many samples of a particle's life steadyParticleGlow takes.
inline constexpr int kParticleGlowSamples = 16;

/// What a size spread (the file's scale variation) leaves on a particle's
/// area on average: its size times 1 + a roll of -1..1 times the spread, the
/// mean of that square.
inline float sizeVaryMeanArea(float spread) {
    if (!std::isfinite(spread)) return 1.0f;
    return 1.0f + spread * spread / 3.0f;
}

/// An emitter's steady glow (ParticleGlow): `perSecond` particles a second
/// living `life` seconds, `areaShare` what the twinkle and the size spread
/// leave of their area on average, and at a share 0..1 of a particle's life
/// its colour `colorAt(share)` (times the texture's mean), alpha
/// `alphaAt(share)` and half size `halfSizeAt(share)` in world yards.
template <class ColorAt, class AlphaAt, class HalfSizeAt>
ParticleGlow steadyParticleGlow(float perSecond, float life, float blendWeight, float areaShare, ColorAt&& colorAt,
                                AlphaAt&& alphaAt, HalfSizeAt&& halfSizeAt) {
    ParticleGlow g;
    const float many = std::max(perSecond, 0.0f) * std::max(life, 0.0f) * std::max(areaShare, 0.0f);
    if (!(many > 0.0f) || !std::isfinite(many) || !(blendWeight > 0.0f)) return g;
    for (int i = 0; i < kParticleGlowSamples; ++i) {
        const float share = (static_cast<float>(i) + 0.5f) / static_cast<float>(kParticleGlowSamples);
        g.addSample(colorAt(share), alphaAt(share), halfSizeAt(share), blendWeight,
                    many / static_cast<float>(kParticleGlowSamples));
    }
    return g;
}

}  // namespace wowee::rendering::rt_lights
