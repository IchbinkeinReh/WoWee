#pragma once

/// The circle on the ground while a spell waits for a place (0x004f8a40,
/// placed by 0x004f66c0): Spell-Shadow-Acceptable or -Unacceptable laid on the
/// ground's own triangles through the blob shadow's projector (0x007e4370),
/// blend mode 2 (alpha) in white.
///
/// Everything here is arithmetic; BlobShadowRenderer gathers and draws.

#include "game/ground_target.hpp"
#include "rendering/blob_shadow.hpp"

#include <glm/glm.hpp>

#include <cmath>
#include <optional>
#include <vector>

namespace wowee::rendering::spell_target_circle {

/// 0x004f8a40 through 0x007e2d60: the box is the place +-r across the ground
/// and +-2 up and down; the texture spans the box turned a quarter back
/// (-pi/2) and no further, since no turn is passed (its third argument is
/// 0); the height fade runs over the box's four yards. Positions are the
/// renderer's, which are the client's world.
inline std::optional<blob_shadow::Projection> project(const glm::vec3& place, float r) {
    if (!(r > 0.0f)) return std::nullopt;
    constexpr float h = game::ground_target::kCircleHalfHeight;
    blob_shadow::Projection p;
    p.boxMin = place - glm::vec3(r, r, h);
    p.boxMax = place + glm::vec3(r, r, h);
    const float k = 1.0f / (2.0f * r);
    // (x, y) about the centre over the box, turned to (y, -x).
    p.uRow = glm::vec4(0.0f, k, 0.0f, 0.5f - k * place.y);
    p.vRow = glm::vec4(-k, 0.0f, 0.0f, 0.5f + k * place.x);
    const float kh = 1.0f / (2.0f * h);
    p.hRow = glm::vec4(0.0f, 0.0f, kh, 0.5f - place.z * kh);
    return p;
}

/// A vehicle's aim preview lays MsslTrgtImpactTexture where its shot lands
/// the same way (0x006fdfb0 -> 0x007e4370), over a box +-r every way, and
/// passes a turn: the texture is turned back by the mover's facing as well
/// as the quarter. Every turn here is about z and the box is square, so the
/// two add.
inline std::optional<blob_shadow::Projection> projectTurned(const glm::vec3& place, float r, float facing) {
    if (!(r > 0.0f)) return std::nullopt;
    blob_shadow::Projection p;
    p.boxMin = place - glm::vec3(r);
    p.boxMax = place + glm::vec3(r);
    const float k = 1.0f / (2.0f * r);
    const float a = -1.5707964f - facing;
    const float c = std::cos(a) * k;
    const float s = std::sin(a) * k;
    // (dx, dy) about the centre turned by a: (c dx - s dy, s dx + c dy).
    p.uRow = glm::vec4(c, -s, 0.0f, 0.5f - c * place.x + s * place.y);
    p.vRow = glm::vec4(s, c, 0.0f, 0.5f - s * place.x - c * place.y);
    const float kh = 1.0f / (2.0f * r);
    p.hRow = glm::vec4(0.0f, 0.0f, kh, 0.5f - place.z * kh);
    return p;
}

/// 0x004f8a40 draws the circle twice: after the world (the gather's flags
/// 0x200122 - doodads, buildings, terrain, units) and again after the
/// liquids with 0x20000, the liquids' own surfaces in the box. Those cells
/// lie on the terrain's grid, `unit` (an eighth of a chunk) a side counted
/// down from `origin`; a cell whose four corners all have a surface within
/// the box's height (`levelAt(x, y, zLo, zHi)` -> optional height) gives
/// two triangles at those heights. The corners are read a hair inside the
/// cell, so a cell on a surface's edge reads its own.
template <class LevelAt>
void gatherLiquid(const glm::vec3& boxMin, const glm::vec3& boxMax, float unit, float origin,
                  LevelAt&& levelAt, std::vector<glm::vec3>& out) {
    constexpr float kInset = 1e-3f;
    using blob_shadow::forEachGridCell;
    forEachGridCell(boxMin, boxMax, unit, origin, [&](float x0, float y0, float x1, float y1) {
        const std::optional<float> h00 = levelAt(x0 + kInset, y0 + kInset, boxMin.z, boxMax.z);
        const std::optional<float> h10 = levelAt(x1 - kInset, y0 + kInset, boxMin.z, boxMax.z);
        const std::optional<float> h11 = levelAt(x1 - kInset, y1 - kInset, boxMin.z, boxMax.z);
        const std::optional<float> h01 = levelAt(x0 + kInset, y1 - kInset, boxMin.z, boxMax.z);
        if (!h00 || !h10 || !h11 || !h01) return;
        const glm::vec3 p00(x0, y0, *h00), p10(x1, y0, *h10), p11(x1, y1, *h11), p01(x0, y1, *h01);
        for (const glm::vec3& v : {p00, p10, p11, p00, p11, p01}) out.push_back(v);
    });
}

/// One fragment before blend mode 2 lays it over the ground by its alpha:
/// the texture in white, its alpha by the "ShadowAdd" height fade
/// (0x007e2c60 on the second stage, as the target's circle has it).
inline glm::vec4 shade(const glm::vec4& texel, float heightCoord) {
    const float fade = 1.0f - blob_shadow::modAt(heightCoord);
    return glm::vec4(glm::vec3(texel), texel.a * fade);
}

}  // namespace wowee::rendering::spell_target_circle
