#pragma once

/// What the pointer may find in the world: the
/// pick flags the world frame asks for, and which objects those flags let the
/// scene ray pick take - the filter its model search runs every candidate
/// through. Arithmetic only: the objects and the spell held are the caller's.
///
/// The ray pick itself runs in this order:
///  1. the world (flags 0x1000124 - the
///     terrain and what buildings and doodads draw opaque, not their
///     collision, rendering/pointer_pick.hpp; with 0x20000 the liquid surface
///     besides when the flags ask for liquid) from the near plane to the far
///     plane, shortening the ray to its first hit;
///  2. with any object flag (0x7c), the nearest model of an object these
///     filters take along what is left of the ray;
///  3. with a ground flag (0x3), the world again (flags 0x100151) for the
///     place on the ground;
/// and answers 2 for an object, 3 for a world hit that belongs to an object
/// (a transport, an object's own collision), 1 for the ground where the
/// flags asked for it, else 0. The world hides every object behind it.

#include <cstdint>

namespace wowee::game::world_pick {

/// The flags the client builds and the client takes.
inline constexpr uint32_t kGround = 0x1;            ///< the ground's place (with kLiquid both bits)
inline constexpr uint32_t kLiquid = 0x2;            ///< ...the liquid surface counting as ground
inline constexpr uint32_t kGameObjects = 0x4;       ///< OBJECT_FIELD_TYPE 0x21
inline constexpr uint32_t kUnits = 0x8;             ///< 0x9
inline constexpr uint32_t kPlayers = 0x10;          ///< 0x19
inline constexpr uint32_t kSelf = 0x20;             ///< the active player and what it possesses
inline constexpr uint32_t kCorpses = 0x40;          ///< 0x81
inline constexpr uint32_t kObjectMask = 0x7c;       ///< any of the above objects
inline constexpr uint32_t kParty = 0x10000;
inline constexpr uint32_t kRaid = 0x20000;
inline constexpr uint32_t kFriendly = 0x40000;      ///< (player, unit, 0)
inline constexpr uint32_t kHostile = 0x80000;
inline constexpr uint32_t kRelationMask = 0xf0000;
inline constexpr uint32_t kAlive = 0x100000;        ///< UNIT_FIELD_HEALTH above 0
inline constexpr uint32_t kDead = 0x200000;
inline constexpr uint32_t kCompanion = 0x400000;    ///< creature type 12, the non-combat pet
inline constexpr uint32_t kCharmedEnemy = 0x800000; ///< a charmed unit the player may attack, for an ally

/// SpellCastTargetFlags of the spell the cursor holds the flags are built from.
inline constexpr uint32_t kTargetUnitAny = 0x1878e;
inline constexpr uint32_t kTargetSelfOk = 0x850e;
inline constexpr uint32_t kTargetParty = 0x408;
inline constexpr uint32_t kTargetRaid = 0x404;
inline constexpr uint32_t kTargetAlly = 0x500;
inline constexpr uint32_t kTargetEnemy = 0x480;
inline constexpr uint32_t kTargetDead = 0x8600;
inline constexpr uint32_t kTargetLocation = 0x60;
inline constexpr uint32_t kTargetGameObject = 0x4800;
inline constexpr uint32_t kTargetMinipet = 0x10000;
inline constexpr uint32_t kTargetCorpseAlly = 0x8000;
inline constexpr uint32_t kTargetCorpseEnemy = 0x200;

/// Movement flags the client reads of the active mover (+0xd8 +0x44).
inline constexpr uint32_t kMoveSwimming = 0x200000;
inline constexpr uint32_t kMoveWaterWalking = 0x10000000;

/// UNIT_FIELD_FLAGS the filter reads.
inline constexpr uint32_t kUnitFlagImmuneToPc = 0x100;
inline constexpr uint32_t kUnitFlagPossessed = 0x01000000;  ///< +0xd7 bit 0

/// Creature type 12, the non-combat pet.
inline constexpr uint32_t kCreatureTypeCompanion = 12;

/// What the client reads.
struct FlagsInput {
    /// A spell the cursor holds, and what it still wants.
    bool spellHeld = false;
    uint32_t targetMask = 0;
    uint32_t attrEx = 0;   ///< 0x80000: never the caster
    uint32_t attrEx2 = 0;  ///< 0x1: the dead
    uint32_t attrEx6 = 0;  ///< 0x200: a charmed enemy for an ally
    /// The active player is in the world.
    bool activePlayer = false;
    /// Of the active mover: alive, and autoInteract (click to move) on; with no
    /// click-to-move under way.
    bool moverClickToMove = false;
    bool clickToMoveIdle = true;
    uint32_t moverMoveFlags = 0;
};

/// With no spell held, every object kind once there is an active player (0x5c),
/// and the ground with click to move (the liquid surface too while walking on
/// water, not swimming); with one, only what the spell wants. The two corpse
/// wants count either way.
[[nodiscard]] constexpr uint32_t pickFlags(const FlagsInput& in) {
    uint32_t f = 0;
    const uint32_t m = in.targetMask;
    if (!in.spellHeld) {
        if (in.moverClickToMove && in.clickToMoveIdle) {
            f = kGround;
            if ((in.moverMoveFlags & kMoveWaterWalking) != 0 && (in.moverMoveFlags & kMoveSwimming) == 0)
                f = kGround | kLiquid;
        }
        if (in.activePlayer) f |= kGameObjects | kUnits | kPlayers | kCorpses;
    } else {
        if ((m & kTargetLocation) != 0) f = kGround | kLiquid;
        if ((m & kTargetGameObject) != 0) f |= kGameObjects;
        if ((m & kTargetUnitAny) != 0) {
            const bool selfOk = (m & kTargetSelfOk) != 0 && (in.attrEx & 0x80000u) == 0;
            f |= selfOk ? (kUnits | kPlayers | kSelf) : (kUnits | kPlayers);
            if ((m & kTargetParty) != 0) f |= kParty;
            if ((m & kTargetAlly) != 0) f |= kFriendly;
            if ((m & kTargetEnemy) != 0) f |= kHostile;
            if ((m & kTargetRaid) != 0) f |= kRaid;
            if ((m & kTargetDead) != 0 || (in.attrEx2 & 0x1u) != 0) f |= kDead | kCorpses;
            if ((m & kTargetDead) == 0) f |= kAlive;
            if ((m & kTargetMinipet) != 0) f |= kCompanion;
            if ((in.attrEx6 & 0x200u) != 0) f |= kCharmedEnemy;
        }
    }
    if ((m & kTargetCorpseAlly) != 0) f |= kFriendly | kCorpses;
    if ((m & kTargetCorpseEnemy) != 0) f |= kHostile | kCorpses;
    return f;
}

/// What the client reads of a unit or player. The relations are the active
/// player's to it.
struct UnitInput {
    bool isActivePlayer = false;
    /// UNIT_FLAG_POSSESSED, and its charmer - else its creator - the active
    /// player.
    bool possessedByActivePlayer = false;
    bool inParty = false;
    bool inRaid = false;
    bool mayAssist = false;   ///< (unit, 0)
    bool mayAttack = false;
    bool charmed = false;     ///< UNIT_FIELD_CHARMEDBY set
    int32_t health = 0;       ///< UNIT_FIELD_HEALTH
    uint32_t creatureType = 0;
    uint32_t unitFlags = 0;
    /// The spell the cursor holds, if any: AttributesEx3 0x10000000 or
    /// AttributesEx5 0x200000 take a unit immune to players.
    bool spellHeld = false;
    uint32_t attrEx3 = 0;
    uint32_t attrEx5 = 0;
};

/// Never the player itself or the unit it possesses but with kSelf; with a
/// relation wanted, one of them (an ally wanted and the unit not one: only a
/// charmed enemy, where kCharmedEnemy lets it); alive or dead as wanted; a
/// companion wherever one is wanted; and while a spell is held, no unit immune
/// to players unless the spell says otherwise.
[[nodiscard]] constexpr bool unitPickable(uint32_t f, const UnitInput& u) {
    if ((f & kSelf) == 0) {
        if (u.isActivePlayer) return false;
        if (u.possessedByActivePlayer) return false;
    }
    if ((f & kRelationMask) != 0) {
        if ((f & kFriendly) != 0 && !u.mayAssist) {
            if ((f & kCharmedEnemy) == 0 || !u.charmed) return false;
            return u.mayAttack;
        }
        const bool related = ((f & kParty) != 0 && u.inParty) || ((f & kRaid) != 0 && u.inRaid) ||
                             ((f & kFriendly) != 0 && u.mayAssist) || ((f & kHostile) != 0 && u.mayAttack);
        if (!related) return false;
    }
    if ((f & (kAlive | kDead)) != 0) {
        if ((f & (u.health < 1 ? kDead : kAlive)) == 0) return false;
    }
    if ((f & kCompanion) != 0 && u.creatureType == kCreatureTypeCompanion) return true;
    if (!u.spellHeld) return true;
    if ((u.unitFlags & kUnitFlagImmuneToPc) == 0) return true;
    return (u.attrEx3 & 0x10000000u) != 0 || (u.attrEx5 & 0x200000u) != 0;
}

/// Wanted, and with a spell held one the spell may open.
[[nodiscard]] constexpr bool gameObjectPickable(uint32_t f, bool spellHeld, bool spellTakesObject) {
    return (f & kGameObjects) != 0 && (!spellHeld || spellTakesObject);
}

/// What the client reads of a corpse.
struct CorpseInput {
    bool spellHeld = false;
    uint32_t targetMask = 0;
    bool bones = false;     ///< CORPSE_FIELD_FLAGS 0x1
    bool friendly = false;  ///< The player's reaction to it above neutral
};

/// Wanted, and with a spell held one it takes - an ally's for an ally's corpse,
/// else an enemy's for an enemy's; never bones.
[[nodiscard]] constexpr bool corpsePickable(uint32_t f, const CorpseInput& c) {
    if ((f & kCorpses) == 0) return false;
    if (!c.spellHeld) return true;
    if (c.bones) return false;
    if ((c.targetMask & kTargetCorpseAlly) != 0) return c.friendly;
    return (c.targetMask & kTargetCorpseEnemy) != 0 && !c.friendly;
}

/// The client's answer.
enum class Hit : uint8_t {
    None = 0,
    Ground = 1,       ///< the ground, where the flags asked for it
    Object = 2,       ///< an object's model
    WorldObject = 3,  ///< the world, where what was hit belongs to an object
};

/// The client's choice between what it met: an object's model where one was met
/// in front of the world; else the world where it belongs to an object; else
/// the ground where the flags asked for it.
[[nodiscard]] constexpr Hit resolveHit(uint32_t f, bool objectHit, bool worldHit, bool worldHitIsObject) {
    if (objectHit) return Hit::Object;
    if (!worldHit) return Hit::None;
    if (worldHitIsObject) return Hit::WorldObject;
    return (f & (kGround | kLiquid)) != 0 ? Hit::Ground : Hit::None;
}

}  // namespace wowee::game::world_pick
