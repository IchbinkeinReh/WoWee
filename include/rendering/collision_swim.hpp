#pragma once

/// Swimming and flying as the client moves them, and when it swims at all.
///
/// A unit swims when the liquid at its feet stands more than three quarters of
/// its height over them, and stops when that falls a thirty-sixth of a yard
/// short of it, or there is no liquid, unless it flies. Starting clears flying
/// and stepping; stopping drops the unit from where it is unless gravity is off
/// for it.
///
/// Swimming and flying share one step: a plain sweep along the move in three
/// dimensions, sliding off what it meets with a thousandth of a yard to spare -
/// no step up, no keeping to the ground. A swimmer is also swept against the
/// liquid's surface turned upside down, with a body three quarters of its
/// height, so the surface is a ceiling three quarters of a body above its feet:
/// that is what holds it at the surface. Rising (ascending) into that ceiling
/// jumps it out, at the swimmer's jump speed.

#include <cstdint>
#include <optional>

#include <glm/glm.hpp>

#include "rendering/collision_walk.hpp"

namespace wowee::rendering::collision {

/// The client's two swim constants: swim from three quarters of the height, stop
/// a thirty-sixth of a yard under that.
inline constexpr float kSwimDepthShare = kLiquidBodyShare;
inline constexpr float kSwimStopSlack = kMinLookAhead;
/// The jump speed out of water (0xc1118c48).
inline constexpr float kSwimJumpSpeed = -9.096748f;

/// A swimmer rising this close over the depth it swims from, or less, is near
/// enough to the surface to jump out of it.
inline constexpr float kSurfaceJumpReach = 1.0f / 3.0f;

/// Still rising in a jump.
bool risingInJump(const Mover& m);

/// For the active player before it asks whether the unit still swims: one
/// swimming and rising (+0x44 0x400000) whose depth (the liquid level over its
/// feet, 0 with none) is no more than kSurfaceJumpReach over the depth it swims
/// from jumps out of the water (event 10) - when it moves along (+0x44 & 0xf)
/// and gravity holds it. Whatever is in front of it: the swim step's own jump
/// out (swimFlyStep) is only for a rise that meets the surface before anything
/// solid, and against a wall too high to climb the rise went on past the depth
/// swimming stops at, and swimming stopped and started again every few frames.
bool surfaceJumpDue(const Mover& m, const std::optional<float>& liquidLevel, bool ascending, bool movingAlong,
                    bool gravityDisabled);

/// The fall begun at kSwimJumpSpeed, swimming cleared.
void startSwimJump(Mover& m);

/// Start or stop swimming for the liquid level at the feet (none: not in
/// liquid). `canSwim` is the unit's own say; `gravityDisabled` keeps a unit
/// that stops from falling. True when the state changed.
bool updateSwimming(Mover& m, const std::optional<float>& liquidLevel, bool canSwim, bool gravityDisabled);

/// A swim that ends in a fall leaves the speed across the ground (+0x8c) and
/// its way (+0x70 / +0x74) as the swim's last move had them, so the fall
/// carries the swimmer on. `speed` and the horizontal `dir` are those; a zero
/// `dir` or speed is no move. Left as an earlier fall had them, a swimmer
/// pushed up a bank past the depth swimming stops at dropped straight back into
/// the water, swam up the bank again, and swam / fell in one place several
/// times a second (T634).
void keepSwimMotionInFall(Mover& m, float speed, const glm::vec2& dir);

/// The swim or flight step over `ms`, `dist` yards along the unit direction
/// `dir`. `liquid` sweeps against the liquid's surface (facets facing down,
/// gathered only while swimming); null for a flyer. `ascending` is the unit
/// rising (+0x44 0x400000). Answers whether the unit jumped out of the liquid.
bool swimFlyStep(Mover& m, uint32_t ms, float dist, const glm::vec3& dir, Sweeper& solid,
                 Sweeper* liquid, bool gravityDisabled, bool ascending);

/// The liquid's surface as the swimmer's ceiling: a facet facing up made to
/// face down.
inline Facet underside(const Facet& f) {
    Facet out = f;
    out.n = -f.n;
    out.d = -f.d;
    return out;
}

}  // namespace wowee::rendering::collision
