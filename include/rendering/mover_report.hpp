#pragma once

// What the movement state is told of the followed character after a step.
//
// The client keeps one state: FALLING (+0x44 0x1000) and SWIMMING (0x200000)
// are what its step goes by, set as a fall or a swim starts (0x00988370,
// 0x00989660) and cleared as it ends (0x00988490, 0x0098bff0), whether or not
// a packet goes out for it. Here the step and the flags are two things, and
// told apart by an edge of the step's - the frame it landed in, the frame it
// first swam in - one missed is missed for good: FALLING stayed set on a
// character standing on the ground, which casts nothing then, and a swimmer
// logged in afloat never had SWIMMING. So what the flags say is asked each
// time, and made to say what the step did.

#include <cstdint>

namespace wowee {
namespace rendering {

/// Where a step left the mover, and what its movement flags say.
struct MoverStep {
    bool onGround = false;
    bool swimming = false;
    bool flying = false;
    /// Gravity is off (0x400): it neither falls nor lands.
    bool floating = false;
    /// Carried by something else - a flight path, a server's spline - and not
    /// stepped at all.
    bool carried = false;
    bool saidFalling = false;
    bool saidSwimming = false;
};

enum class FallChange : uint8_t {
    None,
    Began,   ///< The ground gone from under it without a jump: FALLING on.
    Landed,  ///< On ground with FALLING on, however it came there.
    Over,    ///< FALLING on where nothing falls: over, with no landing said.
};

[[nodiscard]] constexpr FallChange fallChange(const MoverStep& s) noexcept {
    if (s.carried || s.floating || s.swimming || s.flying) {
        return s.saidFalling ? FallChange::Over : FallChange::None;
    }
    if (s.onGround) return s.saidFalling ? FallChange::Landed : FallChange::None;
    return s.saidFalling ? FallChange::None : FallChange::Began;
}

enum class SwimChange : uint8_t { None, Starts, Stops };

[[nodiscard]] constexpr SwimChange swimChange(const MoverStep& s) noexcept {
    if (s.carried || s.swimming == s.saidSwimming) return SwimChange::None;
    return s.swimming ? SwimChange::Starts : SwimChange::Stops;
}

/// Out of the water by a jump this frame (the swim step rose into the
/// surface, 0x009883f0): whether MSG_MOVE_START_SWIM goes out before the
/// jump. 12340 asks whether the unit swims after its move (0x0073ab20: the
/// move, then 0x00730d10), so one that fell into the water told the server
/// its swim (0x00721210 -> 0x006ee940) a frame before the swim step that
/// jumped it out. Here the swim is asked first in the frame and that step
/// follows at once, so a swim begun and jumped out of in one frame still
/// says its start first - when the flags do not say SWIMMING yet. Sent
/// alone, the jump went out while still FALLING from the jump before: jump
/// after jump with no START_SWIM between, and FALLING_FAR built up (T635).
[[nodiscard]] constexpr bool swimStartBeforeJump(const MoverStep& s) noexcept {
    return !s.carried && !s.saidSwimming;
}

}  // namespace rendering
}  // namespace wowee
