#pragma once

// Which unit the client moves: the active mover, the unit its keys drive and
// its movement packets name. It is the player, or - in a vehicle's control
// seat, or possessing - the unit the player looks through (PLAYER_FARSIGHT)
// once the server gives the client control of it (SMSG_CLIENT_CONTROL_UPDATE,
// the unit's +0xa30 0x400).

#include <cmath>
#include <cstdint>
#include <optional>

namespace wowee::game::vehicle {

/// What a unit's SMSG_CLIENT_CONTROL_UPDATE does to the active mover; nothing
/// where it stays. `cameraTarget` is the unit the camera looks through (the
/// camera's +0x88: the farsight object, else the player);
/// `cameraTargetControlled` says it is a unit the client controls.
[[nodiscard]] inline std::optional<uint64_t> moverAfterControlUpdate(uint64_t unit, bool allow, uint64_t cameraTarget,
                                                                     uint64_t mover, bool cameraTargetControlled) {
    if (unit == cameraTarget) {
        if (allow) return unit;
        if (unit != mover) return std::nullopt;
        return 0;
    }
    if (unit != mover || allow) return std::nullopt;
    // The mover lost control: the camera's unit where the client controls it.
    if (cameraTargetControlled) return cameraTarget;
    return 0;
}

/// The active mover after the player's PLAYER_FARSIGHT changes: the farsight
/// unit where it is in view and controlled, else the player where the player
/// is, else none.
[[nodiscard]] inline uint64_t moverAfterFarsight(uint64_t farsight, bool farsightKnown, bool farsightControlled,
                                                 uint64_t player, bool playerControlled) {
    if (farsight != 0 && farsightKnown && farsightControlled) return farsight;
    return playerControlled ? player : 0;
}

/// Whether the active mover is a unit the player moves without riding it - a
/// possessed one (Eye of Kilrogg, Mind Control, the Eye of Acherus): no vehicle
/// (it has no VehicleID) and the player in no seat. Such a unit goes where the
/// keys take it while the player stays where it stood, and the camera looks
/// through it as the farsight object. A vehicle the player drives carries the
/// player along instead.
[[nodiscard]] inline bool moverIsPossessed(uint64_t mover, uint64_t player, uint32_t moverVehicleId,
                                           bool playerSeated) {
    return mover != 0 && mover != player && moverVehicleId == 0 && !playerSeated;
}

/// Whether CMSG_FAR_SIGHT goes out on that change and with what (the player's
/// +0x1858 0x1): 1 the first time the farsight object is in view, 0 once it is
/// cleared after that.
[[nodiscard]] inline std::optional<bool> farSightAnnouncement(uint64_t farsight, bool farsightKnown, bool announced) {
    if (farsight != 0) {
        if (farsightKnown && !announced) return true;
        return std::nullopt;
    }
    if (announced) return false;
    return std::nullopt;
}

/// A pitch asked of a unit that pitches over time (movement flags2 0x10): the
/// way it turns (up where the target is above) and how long it pitches at its
/// pitch rate, in ms - the way there wrapped to a half turn, over the rate.
struct PitchOverTime {
    bool up = false;
    uint32_t durationMs = 0;
};
[[nodiscard]] inline PitchOverTime pitchOverTime(float current, float target, float pitchRate) {
    constexpr float kPi = 3.14159265f;
    float delta = target - current;
    while (delta > kPi) delta -= 2.0f * kPi;
    while (delta < -kPi) delta += 2.0f * kPi;
    PitchOverTime p;
    p.up = delta > 0.0f;
    if (pitchRate > 0.0f) p.durationMs = static_cast<uint32_t>(std::lround(std::fabs(delta) / pitchRate * 1000.0f));
    return p;
}

/// The keys' pitch: up, down or neither (the input control's 0x400 and 0x800).
[[nodiscard]] inline int aimKeyDirection(bool up, bool down) { return (up ? 1 : 0) - (down ? 1 : 0); }

/// What a full-speed pitcher's or turner's start is held for: a START_PITCH or
/// START_TURN waits 100 ms and goes out after; a stop before then goes as one
/// MSG_MOVE_SET_PITCH or MSG_MOVE_SET_FACING instead, and none where neither
/// the facing nor the pitch moved 0.1 from what was last sent.
inline constexpr uint32_t kPitchStartHoldMs = 100;
[[nodiscard]] inline bool pitchUnchangedSinceSent(float facing, float sentFacing, float pitch, float sentPitch,
                                                  bool pitchSent) {
    if (std::fabs(facing - sentFacing) >= 0.1f) return false;
    if (pitchSent && std::fabs(pitch - sentPitch) >= 0.1f) return false;
    return true;
}

/// A unit's move spline as the client keeps it (its movement's +0xbc): from a
/// monster move with a path, until it has run its time or is let go - the
/// client marks one finished with its flags' 0x400 rather than freeing it, and
/// a move that comes with 0x400 is done from the start. A cyclic one (0x80000)
/// does not run out.
struct MoveSpline {
    uint32_t startMs = 0;
    uint32_t durationMs = 0;
    bool cyclic = false;
    /// Its MoveSplineFlags: Falling 0x200, Parabolic 0x800, Flying 0x2000.
    uint32_t flags = 0;
    /// The SMSG_MONSTER_MOVE's spline id (+0xbc +0x30), which
    /// CMSG_MOVE_SPLINE_DONE carries when the mover's spline ends.
    uint32_t splineId = 0;
};
[[nodiscard]] inline std::optional<MoveSpline> moveSplineFrom(bool hasPath, uint32_t splineFlags, uint32_t durationMs,
                                                              uint32_t nowMs) {
    if (!hasPath || (splineFlags & 0x400u) != 0) return std::nullopt;
    return MoveSpline{.startMs = nowMs,
                      .durationMs = durationMs,
                      .cyclic = (splineFlags & 0x80000u) != 0,
                      .flags = splineFlags};
}
[[nodiscard]] inline bool moveSplineRunning(const MoveSpline& s, uint32_t nowMs) {
    return s.cyclic || static_cast<int32_t>(nowMs - s.startMs) < static_cast<int32_t>(s.durationMs);
}

/// How long after a unit's spline has run out a flying or swimming one is
/// still taken as moving on it, for its animation only. A server moves a
/// creature along its waypoints one piece at a time and sends the next
/// piece only once its own has ended, in the map update after: here the
/// next came 11 ms after the last ended in the middle, 26 ms in nine of ten
/// and at most 70 ms (two Blackrock drakes over five minutes), on a server
/// whose updates take up to about 130 ms under load. A quarter of a second
/// covers that with room for a slow frame, and a real stop - a waypoint's
/// delay is seconds - goes to the idle animation that much late. Without it
/// the flight and swim animations dropped to the idle one in each such gap
/// and started their cycle anew with the next piece. A departure from the
/// 3.3.5a client, which asks the idle animation at once when a spline ends.
inline constexpr uint32_t kSplineGapHoldMs = 250;

/// Whether `s`, run out, is still in that hold. Not a cyclic one, which
/// never runs out.
[[nodiscard]] inline bool moveSplineGapHeld(const MoveSpline& s, uint32_t nowMs) {
    if (s.cyclic) return false;
    const int32_t since = static_cast<int32_t>(nowMs - s.startMs) - static_cast<int32_t>(s.durationMs);
    return since >= 0 && since < static_cast<int32_t>(kSplineGapHoldMs);
}

/// Whether a unit whose spline is in that hold keeps its movement animation
/// through it: one that flew on it (MoveSplineFlag Flying 0x2000) or swims.
/// One that walks stops at once, as it always has.
[[nodiscard]] inline bool gapKeepsMoving(uint32_t splineFlags, bool swimming) {
    return (splineFlags & 0x2000u) != 0 || swimming;
}

/// What the hold makes of a unit's movement animation in one frame, given
/// the flags of its spline in the hold (none outside it) and whether the
/// unit's own path still moves it.
struct SplineGapAnimation {
    bool keepsMoving = false;  ///< moving for its animation, its path ended
    bool flying = false;       ///< on a flying spline for the animation pick
};

/// The unit's path is stepped by the frame's time and its spline's record
/// by the clock when it is asked, later in the frame: the record can run out
/// a frame before the path does. A flyer is still on its flying spline in
/// that frame. Without it the pick there - a monster move's ask, as the
/// server's 8 ms hop onto a waypoint comes - found it moving and not flying,
/// and chose by speed: Sprint, kept through the hold.
[[nodiscard]] inline SplineGapAnimation splineGapAnimation(std::optional<uint32_t> heldFlags, bool pathMoving,
                                                           bool swimming) {
    if (!heldFlags) return {};
    return {.keepsMoving = !pathMoving && gapKeepsMoving(*heldFlags, swimming),
            .flying = (*heldFlags & 0x2000u) != 0};
}

/// The unit whose move spline the client's own character goes along instead of
/// stepping by the keys, 0 for none: SMSG_MONSTER_MOVE is any unit's, the active
/// mover's as well - the player's own Charge, and the charge of the vehicle or
/// the possessed unit it moves, where that rides in no seat itself (its vehicle
/// has it there). `playerCarried` is camera_smooth's playerOnServerSpline,
/// `driven` the unit moved in the player's stead.
[[nodiscard]] inline uint64_t splineCarriedUnit(uint64_t player, bool playerCarried, uint64_t driven,
                                                bool drivenOnSpline, bool drivenSeated) {
    if (driven != 0 && driven != player) return drivenOnSpline && !drivenSeated ? driven : 0;
    return playerCarried ? player : 0;
}

/// Whether the mover may not move for its seat: its own seat state is on the
/// way in or out (not 0 or 3), or a move of its is held for its vehicle's
/// animation (+0x10 0x200); or - where a driver controls it - the same of the
/// driver's, or the driver, in a seat, asked for a seat change it has not yet
/// had.
[[nodiscard]] inline bool moverHeldBySeat(uint8_t moverState, bool moverAnimHeld, uint8_t driverState,
                                          bool driverAnimHeld, bool driverAskedSeatChange) {
    if (moverState != 0 && moverState != 3) return true;
    if (moverAnimHeld) return true;
    if (driverState != 0 && driverState != 3) return true;
    if (driverAnimHeld) return true;
    return driverState != 0 && driverAskedSeatChange;
}

/// SendCast: a spell with AttributesEx7 (+0x2c) 0x80 cast by the active mover
/// asks the seated player's seat change and stops the mover (MSG_MOVE_STOP).
/// That stop leaves the input as it is - its forward/back move still started
/// (+4 0x10000) - so a key held starts nothing again: the mover stays stopped
/// until the forward and back keys come to rest, which stops and forgets it, or
/// until its keys are let go, as a mover that may not move has them (the seat
/// change's hold among it). At rest is the client's count: one for each of
/// autorun (+4 0x1000), the forward key (0x10) and both mouse buttons (0x1 and
/// 0x2), less one for the back key (0x20), coming to 0. Autorun counts as a
/// forward key held, and ends only when it is turned off or a forward or back
/// key or both mouse buttons are pressed, which then count instead.
[[nodiscard]] constexpr bool forwardBackStopHolds(bool stopped, int forwardKeys, int backKeys, bool moverHeld) {
    return stopped && forwardKeys != backKeys && !moverHeld;
}
inline constexpr uint32_t kAttrEx7PrepareForVehicleControlEnd = 0x80;
[[nodiscard]] inline bool castEndsVehicleControl(uint32_t attrEx7, uint64_t caster, uint64_t mover) {
    return caster != 0 && caster == mover && (attrEx7 & kAttrEx7PrepareForVehicleControlEnd) != 0;
}

/// The keys the mover's movement flags2 hold: 0x1 starts no strafe and no rise
/// or dive in water or air; 0x2 starts no jump.
struct MoverKeyRestrictions {
    bool noStrafe = false;
    bool noJump = false;
};
[[nodiscard]] inline MoverKeyRestrictions moverKeyRestrictions(uint32_t flags2) {
    return {.noStrafe = (flags2 & 0x1u) != 0, .noJump = (flags2 & 0x2u) != 0};
}

}  // namespace wowee::game::vehicle
