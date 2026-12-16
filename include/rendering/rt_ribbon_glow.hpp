#pragma once

/// The light a model's ribbons give while ray tracing (T684). A ribbon drawn
/// to glow - an additive strip, or an unlit one, as particleGlowWeight takes
/// a particle's blend - is a visible glowing source like a particle cloud:
/// it shines while its strip is drawn, as strong as its strip is large and
/// bright (its edges' colour and alpha times its textures' mean), from the
/// middle of what is drawn of it. Penance's hands (Holy_Precast_High_Hand)
/// trail three yellow ribbons, its brightest part, and they lit nothing.
///
/// Its kind is a particle's (Source::Particle): emitted and aged out by an
/// emitter as particles are, its shadow as soft as the cloud's.

#include <optional>
#include <vector>

#include <glm/glm.hpp>

#include "rendering/client_ribbon.hpp"
#include "rendering/rt_glow.hpp"

namespace wowee::rendering::rt_lights {

struct RibbonGlow {
    glm::vec3 weightedColor{0.0f};
    glm::vec3 weightedPlace{0.0f};
    float weight = 0.0f;  ///< the area it glows over, by alpha and blend

    /// One drawn strip (client_ribbon::Emitter::appendStrip: bottom, top per
    /// edge, oldest first), `tint` what its materials show of a white strip
    /// (their textures' mean times what of them is not transparent) and
    /// `blendWeight` how much its blend glows (particleGlowWeight).
    void addStrip(const std::vector<client_ribbon::Vertex>& strip, const glm::vec3& tint, float blendWeight) {
        if (!(blendWeight > 0.0f) || strip.size() < 4) return;
        const auto rgb = [](uint32_t c) {
            return glm::vec3(static_cast<float>((c >> 16) & 0xFFu), static_cast<float>((c >> 8) & 0xFFu),
                             static_cast<float>(c & 0xFFu)) /
                   255.0f;
        };
        const auto alpha = [](uint32_t c) { return static_cast<float>((c >> 24) & 0xFFu) / 255.0f; };
        const auto triangle = [&](const client_ribbon::Vertex& a, const client_ribbon::Vertex& b,
                                  const client_ribbon::Vertex& c) {
            const float area = 0.5f * glm::length(glm::cross(b.position - a.position, c.position - a.position));
            const float shown = (alpha(a.color) + alpha(b.color) + alpha(c.color)) / 3.0f;
            const float w = area * shown * blendWeight;
            if (!(w > 0.0f) || !std::isfinite(w)) return;
            weightedColor += (rgb(a.color) + rgb(b.color) + rgb(c.color)) / 3.0f * tint * w;
            weightedPlace += (a.position + b.position + c.position) / 3.0f * w;
            weight += w;
        };
        for (size_t i = 0; i + 3 < strip.size(); i += 2) {
            triangle(strip[i], strip[i + 1], strip[i + 2]);
            triangle(strip[i + 1], strip[i + 3], strip[i + 2]);
        }
    }

    /// Its light, a particle cloud's of the same size and colour (the gain
    /// and the reach of ParticleGlow::light); nothing while nothing of it
    /// is drawn.
    [[nodiscard]] std::optional<PointLight> light(float scale = 1.0f) const {
        if (!(weight > 0.0f)) return std::nullopt;
        PointLight l = glowLight(weightedPlace / weight, weightedColor / weight, weight, Source::Particle, scale);
        if (!(l.attenuationEnd > 0.0f)) return std::nullopt;
        l.color *= kParticleGain;
        return l;
    }
};

}  // namespace wowee::rendering::rt_lights
