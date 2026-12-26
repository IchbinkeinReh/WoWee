#pragma once

// A unit's upper body on an animation of its own while the rest goes on
// with another: a cast or a swing on the move, the legs still running.
//
// The client keeps three animations for a unit: its mount model's, its own
// model's body, and the bone set at its upper-body key bone. Every animation it
// is asked goes, which decides from what each plays now and how the unit moves
// which of them takes it, and which hands what it plays on to another: a swing
// asked of a running unit goes to the upper body; the run asked of a unit
// mid-swing takes the body and the swing goes on above it; the stand asked as
// it stops gives the swing back to the whole body. Whether the upper body may
// differ at all is a rule of its own. What an upper-body one-shot ends into is
// the client's: the bone set goes back to following the body, blended over 150
// ms.

#include "rendering/animation/animation_data.hpp"

#include <cstdint>
#include <optional>

namespace wowee {
namespace rendering {
namespace upper_body {

/// The movement flags (+0x7cc, MOVEMENTFLAG_*) the client read.
inline constexpr uint32_t kMoveDirection = 0x0000000f;  ///< forward, backward, strafing
inline constexpr uint32_t kMoveStrafe = 0x0000000c;
inline constexpr uint32_t kMoveTurn = 0x00000030;
inline constexpr uint32_t kMoveFalling = 0x00001000;
inline constexpr uint32_t kMoveSwimming = 0x00200000;
inline constexpr uint32_t kMoveFlying = 0x02000000;
/// Direction, turning, pitch; swimming, ascending, descending, flying.
inline constexpr uint32_t kMoveAny = 0x02e000ff;
/// The same with no turning or pitch.
inline constexpr uint32_t kMoveTravel = 0x02e0000f;
inline constexpr uint32_t kMoveSwimOrFly = kMoveSwimming | kMoveFlying;

/// What the client read of the unit itself.
struct Unit {
    uint32_t moveFlags = 0;
    /// Falling with a fall speed, or on a falling spline.
    bool leaping = false;
    /// +0xa38 0x1800: turning on the spot.
    bool turningInPlace = false;
    /// UNIT_FIELD_BYTES_1 byte 0.
    uint8_t standState = 0;
    /// UNIT_FIELD_MOUNTDISPLAYID (+0xfc) set.
    bool mounted = false;
    /// +0xa38 0x400: casting a spell whose PrecastKit has a StartAnimID or
    /// AnimID above 0 (cleared as the cast ends). Without the kits, any cast
    /// with a cast time.
    bool castTimed = false;
    /// UNIT_CHANNEL_SPELL (+0x40).
    bool channeling = false;
    /// +0xa20: a melee target (SMSG_ATTACKSTART).
    bool autoAttacking = false;
    /// +0xb5c == 2: the ranged weapon out.
    bool rangedDrawn = false;
    /// +0xa38 0x20000: CreatureModelData Flags 0x8, a model that moves only as
    /// a whole.
    bool wholeBodyOnly = false;
    /// +0x98c: on a mount model, whose animations it plays while it holds
    /// its pose.
    bool riding = false;
    /// +0xb7c: the pose it holds there (Mount, or a mount aura kit's), and what
    /// the client makes of it for the model.
    uint32_t riderPose = 91;
    uint32_t riderPoseShown = 91;
    /// What the client makes of SwimIdle for the model.
    uint32_t swimIdle = 41;
    /// In its seat (state 3) with the seat's ride animation on its body.
    bool seatedRide = false;
    /// Health 1 or more (+0x48), which the seat's hold on the body asks.
    bool alive = true;
    /// A vehicle whose upper-body key bone plays an animation of its seats'
    /// (+0xf5c +0x58 has its bit): that bone is the vehicle's, and nothing
    /// asked of the unit changes it.
    bool vehicleHoldsUpper = false;

    // What the base animation (base_animation.hpp) reads besides.
    /// UNIT_FIELD_FLAGS_2 0x1 (+0xd8): feigning death, dead.
    bool feignDeath = false;
    /// GetCurrentSpeed, and the walk speed (+0x818): Walk at or under twice it,
    /// Run over, Sprint over 11.
    float speed = 0.0f;
    float walkSpeed = 2.5f;
    /// UNIT_FIELD_BYTES_1 byte 2 0x2 (+0x112): stealthed - the stealth walk
    /// and stand.
    bool stealthed = false;
    /// Hovering (MOVEMENTFLAG_HOVER 0x40000000) or with gravity off (0x400).
    bool hovering = false;
    /// Turning left on the spot (+0xa38 0x800).
    bool turningLeft = false;
    /// The combat ready for its weapons (meleeReady).
    uint32_t meleeReady = 25;
    /// The AnimID of its UNIT_NPC_EMOTESTATE's Emotes row.
    std::optional<uint32_t> emoteStateAnim;
    /// The loop its cast or channel holds it in (the kit's AnimID) and the
    /// kit's Flags.
    std::optional<uint32_t> castLoopAnim;
    uint32_t castLoopKitFlags = 0;
    /// The AnimID of the newest state kit on it that animates it, and whether
    /// it is put in it by its tier.
    std::optional<uint32_t> kitAnim;
    bool kitAnimTiered = true;
    /// +0x9f8: the stand state the unit's animation was last given for - the
    /// one it stands up, sits down or lies down from. The renderer keeps it.
    uint8_t standStateSeen = 0;
    /// Whether it may loot, and loots - for another unit UNIT_FIELD_FLAGS
    /// 0x10000000 clear and 0x400 set.
    bool canLoot = false;
    bool looting = false;
    /// +0xa38 0x200: an auto-repeating ranged spell going, and the ranged
    /// weapon's subclass, for the ranged readies.
    bool autoRepeat = false;
    std::optional<uint32_t> rangedSubClass;
    /// Its spline flies, or falls (0x200) or arcs.
    bool splineFlying = false;
    bool splineFalling = false;
    /// The AnimID of a kit on it whose animation is a death, and the kit's
    /// Flags - such a unit is dead to it.
    std::optional<uint32_t> deathKitAnim;
    uint32_t deathKitFlags = 0;
    /// A vehicle whose VehicleFlags have 0x10000 - while it casts, only its
    /// cast loop is picked for it.
    bool vehicleCastOnly = false;
    /// In combat (UNIT_FIELD_FLAGS 0x800) or with a melee target - a dance then
    /// ends.
    bool inCombat = false;
};

/// Whether the active player's text emote animation plays at once as it is sent
/// rather than when the server's SMSG_EMOTE comes back. Only on the move -
/// forward, back or strafing - and only standing (stand state 0, and given for
/// 0, +0x9f8): not dead, a ghost or feigning death; not in a leap or a long
/// fall (or with a fall speed); not looting; neither channelling, casting with
/// a precast animation (+0xa38 0x400), swinging (+0xa20), turning on the spot
/// nor auto-shooting with the ranged weapon out (+0xb5c 2, +0xa38 0x200).
[[nodiscard]] constexpr bool localEmotePlays(const Unit& u, bool ghost) {
    const bool deadPose = !u.alive || u.feignDeath || u.standState == 7 || u.deathKitAnim.has_value();
    if (deadPose || ghost) return false;
    if (u.standState == 9) return false;
    if ((u.moveFlags & kMoveFalling) != 0 && u.leaping) return false;
    if ((u.moveFlags & kMoveDirection) == 0) return false;
    if (u.looting && u.canLoot) return false;
    if (u.channeling || u.castTimed || u.autoAttacking || u.turningInPlace) return false;
    if (u.rangedDrawn && u.autoRepeat) return false;
    return u.standState == 0 && u.standStateSeen == 0;
}

/// Whether SMSG_EMOTE's animation `anim` plays on the unit: not asleep (stand
/// state 3) or swimming; not what it already plays; not channelling or casting
/// with a precast animation (+0xa38 0x400); and in combat (UNIT_FIELD_FLAGS
/// 0x800 or a melee target) only LiftOff (192) and Land (200).
[[nodiscard]] constexpr bool serverEmotePlays(const Unit& u, uint32_t anim, int32_t playing) {
    if (u.standState == 3 || (u.moveFlags & kMoveSwimming) != 0) return false;
    if (anim >= 0x1fa || static_cast<int32_t>(anim) == playing) return false;
    if (u.channeling || u.castTimed) return false;
    return anim == 0xc0 || anim == 200 || !u.inCombat;
}

/// What a slot plays, from where: -1 for an upper body with nothing of its own.
struct Slot {
    int32_t anim = -1;
    float timeMs = 0.0f;
    bool loop = true;
};

struct Slots {
    Slot body;
    Slot upper;
};

/// What the client asks when the body's one-shot has ended (+0xa38 0x40 alone):
/// the upper body is left as it is.
enum class Pass : uint8_t { Asked, BodyEnded };

enum class Action : uint8_t {
    Keep,     ///< what plays goes on
    Play,     ///< the slot starts what the decision holds
    Release,  ///< the upper body follows the body again
};

struct Decision {
    Slot body;
    Slot upper;
    Action bodyAction = Action::Keep;
    Action upperAction = Action::Keep;
    /// The client's blend: from the pose before, else straight in.
    bool bodyBlend = true;
    bool upperBlend = true;
    /// Asked of a rider, it is the mount model's to play.
    bool toMount = false;
    /// What one slot played the other takes up, from where it had got.
    bool bodyFromUpper = false;
    bool upperFromBody = false;
    /// A swing asked while a swing plays: the one playing - the upper body's,
    /// else the body's - runs on at twice the speed (2.0) and the asked one
    /// waits for it (+0xb88), which the base animation gives once it ends.
    /// Nothing else changes.
    bool queue = false;
};

// The animation lists the client test, by BehaviorID except the first, which
// takes the id as asked.

/// A cast's or a channel's end as the client has it: the unit is taken out
/// of its cast first, then the base animation is asked, so the cast loop is
/// not what is kept. A channel's end the same. With neither going on, no
/// loop is held.
constexpr void endCast(Unit& u, bool channel) {
    if (channel) u.channeling = false;
    else u.castTimed = false;
    if (!u.castTimed && !u.channeling) u.castLoopAnim.reset();
}

/// Moving - walking, running, strafing, jumping, swimming, flying, sprinting,
/// the stealth walk and run.
[[nodiscard]] bool isMovement(uint32_t anim);
/// The emotes.
[[nodiscard]] bool isEmote(uint32_t behavior);
/// Swings, parries, blocks, dodges and the specials.
[[nodiscard]] bool isAttack(uint32_t behavior);
/// The spell casts.
[[nodiscard]] bool isSpell(uint32_t behavior);
/// The combat readies (25-29).
[[nodiscard]] bool isReady(uint32_t behavior);
/// The spell readies (51, 52).
[[nodiscard]] bool isReadySpell(uint32_t behavior);
/// The jump (37-39, JumpLandRun).
[[nodiscard]] bool isJump(uint32_t behavior);
/// The jump's landing (JumpEnd, JumpLandRun).
[[nodiscard]] bool isLanding(uint32_t behavior);
/// Fishing (133, 134).
[[nodiscard]] bool isFishing(uint32_t behavior);
/// Dying and dead.
[[nodiscard]] bool isDeath(uint32_t behavior);
/// The whole-body specials (Special1H, Special2H, SpecialUnarmed).
[[nodiscard]] bool isWholeBodySpecial(uint32_t behavior);
/// What an upper body plays of its own.
[[nodiscard]] bool isUpperBody(uint32_t behavior);
/// What a rider's mount plays for it.
[[nodiscard]] bool isMountAnimation(uint32_t behavior);

/// Whether `asked` may go to the upper body while `current` - the upper body's,
/// else the body's - plays.
[[nodiscard]] bool splits(const anim::AnimationDataTable& data, const Unit& unit, uint32_t asked, int32_t current);

/// A slot of a hovering unit neither swimming nor flying whose model would play
/// Stand, StandWound or ReadyUnarmed for it plays Hover instead, unblended.
inline constexpr uint32_t kHover = 193;
[[nodiscard]] bool hoverReplaces(uint32_t modelPlays);
/// Applies it to what the client decided, after the decision and before it is
/// played: `modelPlays` is the client's id for an animation. What was to start
/// that turns out to be what already plays goes on.
template <class ModelPlays>
void applyHover(const Unit& unit, const Slots& now, Decision& d, const ModelPlays& modelPlays) {
    if (!unit.hovering || (unit.moveFlags & kMoveSwimOrFly) != 0) return;
    const auto hover = [&modelPlays](Slot& slot, Action& action, bool& blend, int32_t playing) {
        if (action != Action::Play || slot.anim < 0 || !hoverReplaces(modelPlays(static_cast<uint32_t>(slot.anim))))
            return;
        slot = Slot{static_cast<int32_t>(kHover), 0.0f, true};
        blend = false;
        if (playing == static_cast<int32_t>(kHover)) action = Action::Keep;
    };
    hover(d.body, d.bodyAction, d.bodyBlend, now.body.anim);
    hover(d.upper, d.upperAction, d.upperBlend, now.upper.anim);
}

/// The body and, where it has one of its own, the upper body play the kit's
/// animation `kit` (as the unit is put in it), unblended - what already plays
/// it goes on. The body loops it, the upper body plays it once: its end asks
/// again, and the kit's own end asks the body alone.
void applyKitAnimation(const Slots& now, Decision& d, uint32_t kit);
/// What an upper body's one-shot ending goes on to: a state kit animating the
/// unit takes it again (`kitShown`, as the unit is put in it), once; else the
/// base animation as the unit is put in it (`shown`, its pick looped or not)
/// where it is one of the upper body's, may differ from what the body plays
/// and is not that; else the upper body follows the body again.
struct UpperEnd {
    bool release = true;
    uint32_t anim = 0;
    bool once = true;
};
[[nodiscard]] UpperEnd upperBodyEnded(const anim::AnimationDataTable& data, const Unit& unit,
                                      std::optional<uint32_t> kitShown, uint32_t shown, bool pickLoop, int32_t body);

/// The same for a rider (+0x98c): the kit's animation goes to its upper body
/// where it is one of the upper body's and not one its mount plays; the body is
/// left in the rider's pose.
void applyRiderKitAnimation(const anim::AnimationDataTable& data, const Slots& now, Decision& d, uint32_t kit);

/// What the client plays for a blow taken: StandWound, CombatWound with a melee
/// target, CombatCritical for a critical - on the upper body, or on the whole
/// body (`upper` false).
struct Wound {
    uint32_t anim = 8;
    bool upper = true;
};

/// The wound for a blow a unit takes, `shown` and `body` what plays; nothing
/// for a dead unit, or one knocked down. The whole body takes it standing still
/// out of a fight - not riding, moving, falling, swimming, flying, hovering,
/// sitting or getting up from the ground - or where the body stands or is
/// ready.
[[nodiscard]] std::optional<Wound> wound(const anim::AnimationDataTable& data, const Unit& unit, bool critical,
                                         int32_t shown, int32_t body);

/// Where `asked` goes, and what each slot plays after it.
[[nodiscard]] Decision decide(const anim::AnimationDataTable& data, const Unit& unit, const Slot& asked,
                              const Slots& now, Pass pass = Pass::Asked);

}  // namespace upper_body
}  // namespace rendering
}  // namespace wowee
