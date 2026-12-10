#pragma once

/// The aim preview of a vehicle that throws (UnitMissileTrajectory_C): the
/// path the active mover's shot would fly, drawn over the world as a strip of
/// the row's MsslTrgtArcTexture, its MsslTrgtImpactTexture laid on the ground
/// where it lands and the row's two impact models stood there.
///
/// 0x006fe9b0 takes the mover's Vehicle.dbc row when it is given one (one
/// with any of Flags 0x0f800000) and loads its textures and models; each
/// frame 0x006fda20 decides how strongly it shows, picks the spell whose
/// path is shown and solves it (0x006fcd60, exactly, keeping the points);
/// 0x006fdfb0 draws the strip and the ground's texture, before the
/// selection circles (0x004f6f90).
///
/// What is here is the arithmetic, kept apart from the world so it can be
/// tested: when it shows, which spell it is for, and the strip's vertices.

#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <glm/glm.hpp>

namespace wowee::game::vehicle_aim_arc {

/// Vehicle.dbc Flags that show the preview (0x006fda20).
inline constexpr uint32_t kShowAlways = 0x00800000u;
inline constexpr uint32_t kShowTurning = 0x01000000u;   ///< lingers MsslTrgtTurnLingering
inline constexpr uint32_t kShowPitching = 0x02000000u;  ///< lingers MsslTrgtPitchLingering
inline constexpr uint32_t kShowMouse = 0x04000000u;     ///< lingers MsslTrgtMouseLingering
inline constexpr uint32_t kShowSpell = 0x08000000u;     ///< while a spell with a missile is cast
inline constexpr uint32_t kShowAny = 0x0f800000u;       ///< 0x006fe9b0: a row with none has no preview

/// What 0x006fda20 reads each frame.
struct Inputs {
    /// The input control turns the mover by keys (its +4 0x300, without the
    /// mouse's 0x2000001 - 0x005f9830).
    bool turning = false;
    /// The mover's pitch was asked for since the last frame (0x005fb3a0 ->
    /// 0x006fbf80, DAT_00ca0ab4).
    bool pitchAsked = false;
    /// The input control pitches it by keys (+4 0xc00).
    bool pitchKeys = false;
    /// The mouse steers the vehicle (0x005fa110).
    bool mouseSteering = false;
    /// The mover casts, or the cursor waits to place, a spell with a
    /// SpellMissile row (+0xa60, else DAT_00d3f4e8 +0x20, 0x0065c290).
    bool spellWithMissile = false;
    /// A spell's path was shown before (DAT_00ca0ab0 > 0).
    bool shownBefore = false;
};

/// The row's columns 0x006fda20 reads for the lingering.
struct Lingering {
    float turn = 0.0f;   ///< +0x50
    float pitch = 0.0f;  ///< +0x54
    float mouse = 0.0f;  ///< +0x58
};

/// How strongly the preview shows (DAT_00ca0ab8): fully while one of the
/// row's reasons holds, and for that reason's lingering after it stops -
/// held, then faded out over half of it, at most 0.3 s. A preview that never
/// showed a spell's path does not linger.
class Visibility {
public:
    /// 0x006fda20's first half, at `nowMs` (DAT_00cd76ac). 0 hides it.
    float update(uint32_t vehicleFlags, const Lingering& linger, const Inputs& in, uint32_t nowMs) {
        int reason = -1;
        if (vehicleFlags & kShowAlways) {
            reason = 0;
        } else if ((vehicleFlags & kShowTurning) && in.turning) {
            reason = 1;
        } else if ((vehicleFlags & kShowPitching) && (in.pitchAsked || in.pitchKeys)) {
            reason = 2;
        } else if ((vehicleFlags & kShowMouse) && in.mouseSteering) {
            reason = 3;
        } else if ((vehicleFlags & kShowSpell) && in.spellWithMissile) {
            reason = 0;
        }
        if (reason >= 0) {
            reason_ = reason;
            lingerFromMs_ = 0;
            return 1.0f;
        }
        if (reason_ == 0) return stop();
        if (lingerFromMs_ == 0) {
            if (!in.shownBefore) return stop();
            lingerFromMs_ = nowMs != 0 ? nowMs : 1;
            return 1.0f;
        }
        const float seconds = reason_ == 1 ? linger.turn : (reason_ == 2 ? linger.pitch : linger.mouse);
        float fade = seconds * 0.5f;
        if (fade > 0.3f) fade = 0.3f;
        const auto holdMs = static_cast<int32_t>(std::lround((seconds - fade) * 1000.0f));
        const auto fadeMs = static_cast<int32_t>(std::lround(fade * 1000.0f));
        const auto past = static_cast<int32_t>(nowMs - (static_cast<uint32_t>(holdMs) + lingerFromMs_));
        if (past < 0) return 1.0f;
        if (fadeMs == 0) return stop();
        const float shown = 1.0f - static_cast<float>(past) / static_cast<float>(fadeMs);
        if (shown <= 0.0f) return stop();
        return shown;
    }
    /// 0x006fe9b0 / 0x006fbf00: a new row, or none.
    void reset() {
        lingerFromMs_ = 0;
        reason_ = 0;
    }

private:
    float stop() {
        reset();
        return 0.0f;
    }
    uint32_t lingerFromMs_ = 0;  ///< DAT_00ca0ac0
    int reason_ = 0;             ///< DAT_00ca0ac4: 0 none, 1 turn, 2 pitch, 3 mouse
};

/// Which spell's path is shown (0x006fda20's second half): the one cast or
/// waiting for a place, where it has a missile; else the one shown last;
/// else, where that is none or no spell, the first of the pet bar's ten
/// slots holding a spell (type 1, or 8 .. 0x11 in bits 24-29) with a
/// SpellMissile id. 0 for none. `spellExists` is the Spell.dbc lookup and
/// `missileIdOf` its +0x28c.
[[nodiscard]] inline uint32_t pickSpell(uint32_t castWithMissile, uint32_t shownLast,
                                        const std::array<uint32_t, 10>& petBar,
                                        const std::function<bool(uint32_t)>& spellExists,
                                        const std::function<uint32_t(uint32_t)>& missileIdOf) {
    uint32_t spell = castWithMissile != 0 ? castWithMissile : shownLast;
    if (spell != 0 && static_cast<int32_t>(spell) >= 0 && spellExists(spell)) return spell;
    for (uint32_t action : petBar) {
        const uint32_t type = (action >> 24) & 0x3fu;
        if (type != 1 && !(type > 7 && type < 0x12)) continue;
        const uint32_t id = action & 0xffffffu;
        if (spellExists(id) && missileIdOf(id) != 0) return id;
    }
    return 0;
}

/// One of the strip's vertices: the place, its texture's coordinates and
/// its alpha (the colour is white).
struct StripVertex {
    glm::vec3 position{0.0f};
    glm::vec2 uv{0.0f};
    float alpha = 0.0f;
};

/// The strip's columns (+0x5c .. +0x68).
struct StripStyle {
    float endOpacity = 1.0f;  ///< +0x5c, the alpha at the far end as a share of the near
    float arcSpeed = 0.0f;    ///< +0x60, the texture's turns a second along the path
    float arcRepeat = 0.0f;   ///< +0x64, the texture's run from one point to the next
    float arcWidth = 0.0f;    ///< +0x68, yards across
};

/// 0x006fdfb0's strip, a triangle strip of two vertices a point: the launch
/// point, then each of the path's points, each pushed half the width either
/// side across the mover's facing (by the client's sine and cosine,
/// 0x006f7a10 / 0x005fff80). The texture's u runs from 1 less the part of a
/// turn `elapsedMs` (since the row was taken) has moved it, by the repeat a
/// point; v is 0 on the left and 1 on the right. The launch point's pair has
/// alpha 0; the path's run from `shown` to `shown` x EndOpacity, a share
/// more a point, each to the byte (the client's ftol of x + 0.5).
[[nodiscard]] inline std::vector<StripVertex> strip(const glm::vec3& launch, const std::vector<glm::vec3>& path,
                                                    float facing, const StripStyle& style, float shown,
                                                    uint32_t elapsedMs) {
    std::vector<StripVertex> out;
    if (path.empty()) return out;
    out.reserve(path.size() * 2 + 2);
    const float half = style.arcWidth * 0.5f;
    const glm::vec3 across(-std::sin(facing) * half, std::cos(facing) * half, 0.0f);
    const float turns = static_cast<float>(elapsedMs) * 0.001f * style.arcSpeed;
    float u = 1.0f - std::fmod(turns, 1.0f);
    out.push_back({launch + across, {u, 0.0f}, 0.0f});
    out.push_back({launch - across, {u, 1.0f}, 0.0f});
    const float nearAlpha = shown * 255.0f;
    const float step = (1.0f / static_cast<float>(path.size())) * (style.endOpacity * shown * 255.0f - nearAlpha);
    float alpha = step + nearAlpha;
    for (const glm::vec3& p : path) {
        u += style.arcRepeat;
        if (alpha < 0.0f) alpha = 0.0f;
        const auto byte = static_cast<uint32_t>(static_cast<int32_t>(alpha + 0.5f)) & 0xffu;
        const float a = static_cast<float>(byte) / 255.0f;
        out.push_back({p + across, {u, 0.0f}, a});
        out.push_back({p - across, {u, 1.0f}, a});
        alpha += step;
    }
    return out;
}

/// What the renderer draws for one frame: the strip, and where the shot
/// lands with the ground's texture and the models there.
struct Preview {
    std::vector<StripVertex> strip;
    std::string arcTexture;               ///< +0x74
    std::string impactTexture;            ///< +0x78
    float impactTexRadius = 0.0f;         ///< +0x8c, the ground texture's half-size
    std::array<std::string, 2> impactModels;  ///< +0x7c, +0x80
    std::array<float, 2> impactRadius{};  ///< +0x6c, +0x70, each model's radius
    glm::vec3 impact{0.0f};
    float facing = 0.0f;                  ///< the mover's
    float shown = 0.0f;                   ///< DAT_00ca0ab8
};

}  // namespace wowee::game::vehicle_aim_arc
