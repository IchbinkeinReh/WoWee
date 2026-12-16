#pragma once

#include "rendering/animation/animation_ids.hpp"
#include <cstdint>

namespace wowee {
namespace rendering {

/// How a unit touches down from a jump or a long fall.
enum class JumpLanding : uint8_t {
    None,       // Straight back to its locomotion
    End,        // JumpEnd (39), then its rest animation
    LandRun,    // JumpLandRun (187), then Run
};

/// The client's landing, for the local player and for every other unit alike:
/// with no direction held it plays JumpEnd; running on - forward or strafing,
/// not backing up, and faster than twice walk speed - JumpLandRun; walking or
/// backing up goes straight back to moving.
[[nodiscard]] constexpr JumpLanding chooseJumpLanding(bool moving, bool backward,
                                                      bool running) noexcept {
    if (!moving) return JumpLanding::End;
    return !backward && running ? JumpLanding::LandRun : JumpLanding::None;
}

/// The same landing from the movement flags the unit lands with: the direction
/// bits (& 0xF), backward (0x2) and walking (0x100) as the client tests them,
/// and the speed those flags move it at against
/// twice its walk speed.
[[nodiscard]] constexpr JumpLanding jumpLandingForFlags(uint32_t moveFlags, float currentSpeed,
                                                        float walkSpeed) noexcept {
    return chooseJumpLanding((moveFlags & 0xFu) != 0, (moveFlags & 0x2u) != 0,
                             (moveFlags & 0x100u) == 0 && currentSpeed > walkSpeed + walkSpeed);
}

/// What touching down asks of a unit's animation, from the movement flags it
/// had in the air and has now.
enum class Landed : uint8_t {
    Nothing,      // What plays goes on
    Base,         // Its base animation again
    End,          // JumpEnd (39)
    LandRun,      // JumpLandRun (187)
};

/// A fall that was neither launched (a jump or a knockback) nor far (0x2000)
/// leaves what plays, unless the direction it moves in (0x40f) changed on the
/// way down; then its base animation is asked. A launched or far one lands into
/// JumpEnd with no direction held, into JumpLandRun running on - not backing
/// up, not walking, faster than twice walk speed - and into its base animation
/// otherwise; one that ends in water or in flight (0x2200000) into its base
/// animation too.
[[nodiscard]] constexpr Landed landed(uint32_t flagsBefore, uint32_t flagsNow, bool launched,
                                      bool running) noexcept {
    constexpr uint32_t kFallingFar = 0x2000, kSwimOrFly = 0x2200000, kDirection = 0x40f;
    if (!launched && (flagsBefore & kFallingFar) == 0) {
        return ((flagsNow ^ flagsBefore) & kDirection) == 0 ? Landed::Nothing : Landed::Base;
    }
    if ((flagsNow & kSwimOrFly) != 0) return Landed::Base;
    if ((flagsNow & 0xfu) == 0) return Landed::End;
    if ((flagsNow & 0x2u) == 0 && (flagsNow & 0x100u) == 0 && running) return Landed::LandRun;
    return Landed::Base;
}

/// What the per-frame sync of another unit's animation does about its jump.
enum class AirborneAnimSync : uint8_t {
    None,       // Nothing to do with a jump: pick locomotion as usual
    Hold,       // Leave the jump animation playing
    Fall,       // Airborne without a jump animation: play Fall (40)
    Refresh,    // Down again in an airborne loop, or a landing cut short:
                // pick locomotion now
};

/// While a unit is airborne - falling (0x1000) with a vertical speed, after a
/// jump or knockback, or falling far (0x2000), as the client has it - the
/// client's locomotion choice keeps whichever of JumpStart, Jump, JumpEnd and
/// Fall (37-40) is playing and otherwise plays Fall; a JumpStart gives way to
/// the Jump loop when it ends. Once down, the landing one-shot (JumpEnd,
/// JumpLandRun) plays out, unless a movement opcode asked for the unit's
/// locomotion again, which replaces it at once; a unit still in an airborne
/// loop (a landing that plays nothing) goes back to its locomotion. Taking off
/// into flight, the JumpStart plays out before the flight's locomotion (case
/// 0x25 with FLYING).
[[nodiscard]] constexpr AirborneAnimSync airborneAnimSync(bool airborne, uint32_t currentAnim,
                                                          bool flying,
                                                          bool locomotionAsked) noexcept {
    const bool inAirLoop = currentAnim == anim::JUMP_START || currentAnim == anim::JUMP ||
                           currentAnim == anim::FALL;
    const bool landing = currentAnim == anim::JUMP_END || currentAnim == anim::JUMP_LAND_RUN;
    if (airborne) return inAirLoop || currentAnim == anim::JUMP_END ? AirborneAnimSync::Hold
                                                                    : AirborneAnimSync::Fall;
    if (flying && currentAnim == anim::JUMP_START) return AirborneAnimSync::Hold;
    if (landing) return locomotionAsked ? AirborneAnimSync::Refresh : AirborneAnimSync::Hold;
    return inAirLoop ? AirborneAnimSync::Refresh : AirborneAnimSync::None;
}

} // namespace rendering
} // namespace wowee
