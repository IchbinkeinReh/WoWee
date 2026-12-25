#pragma once

// Using a game object, as the client decides it: what may be used and what
// a lock asks for.
//
// A right click on an object asks the object's type handler whether it can be
// used and says the refusal when not, uses it when so, and then reports the use
// (CMSG_GAMEOBJ_REPORT_USE) whatever the use did. Using it opens it by the
// lock's walk: a key the player carries, a known spell of the lock's type
// strong enough for it, or the spell the lock names, cast at the object - or a
// plain CMSG_GAMEOBJ_USE when the object has no lock or nothing opens it but
// the object itself. When the walk finds a lock it cannot open, the use says
// what it wanted from the lock's first slot.

#include <cstdint>

namespace wowee::game::go_use {

/// GAMEOBJECT_FLAGS 0x2 (GO_FLAG_LOCKED).
constexpr uint32_t kFlagLocked = 0x2;

/// The game errors the use says.
namespace err {
constexpr uint16_t kPlayerDead = 0x87;
constexpr uint16_t kClientLockedOut = 0x88;
constexpr uint16_t kChestInUse = 0xe8;
constexpr uint16_t kCantOpen = 0xe9;
constexpr uint16_t kUseLocked = 0xea;
constexpr uint16_t kDoorLocked = 0xeb;
constexpr uint16_t kButtonLocked = 0xec;
constexpr uint16_t kLockedWithItem = 0xed;
constexpr uint16_t kLockedWithSpell = 0xee;
constexpr uint16_t kLockedWithSpellKnown = 0xef;
constexpr uint16_t kTooFar = 0xf0;
constexpr uint16_t kCantImmune = 0x181;
constexpr uint16_t kGenericStunned = 0x1b2;
constexpr uint16_t kNotWhileMounted = 0x1c0;
constexpr uint16_t kNotWhileShapeshifted = 0x1c1;
constexpr uint16_t kNotInCombat = 0x1c2;
constexpr uint16_t kPreventedByMechanic = 0x200;
}  // namespace err

/// The data fields the object's data getter is asked for, by the id the client gives
/// each: the lock (4), "usable mounted" (0x5b), "not in combat" (0x3e) and "not
/// while immune" (0x39).
enum class Field : uint8_t { Lock, Mounted, NoCombat, NoImmune, ChairSlots, RitualSpell, CreatorOnly };

/// Which of a type's 24 data fields holds that field, -1 where the type has
/// none.
[[nodiscard]] constexpr int dataIndex(uint32_t goType, Field field) {
    switch (field) {
        case Field::Lock:
            switch (goType) {
                case 0: case 1: return 1;    // door, button
                case 2: case 3: case 6: case 10: case 12: case 13: case 24: case 26: return 0;
                case 25: return 4;           // fishing hole
                default: return -1;
            }
        case Field::Mounted:
            switch (goType) {
                case 2: return 8;
                case 9: return 3;
                case 10: return 17;
                case 22: return 3;
                default: return -1;
            }
        case Field::NoCombat:
            return goType == 3 ? 12 : -1;
        case Field::ChairSlots:   // 0xb, a chair's seats
            return goType == 7 ? 0 : -1;
        case Field::RitualSpell:  // 0xa, the ritual's spell
            return goType == 18 ? 1 : -1;
        case Field::CreatorOnly:  // 0x5e, only for the one who made it
            return goType == 7 ? 2 : -1;
        case Field::NoImmune:
            switch (goType) {
                case 0: return 3;
                case 1: return 4;
                case 2: return 5;
                case 10: return 11;
                case 24: return 5;
                case 26: return 3;
                default: return -1;
            }
    }
    return -1;
}

/// A refusal the client's overrides return without naming an error (the
/// ritual's): nothing is said.
constexpr uint16_t kRefusedSilently = 0xFFFF;

/// A chair's seats in its own frame, before its scale: a row along y a yard
/// apart, centred on the chair.
[[nodiscard]] constexpr float seatOffset(uint32_t seats, uint32_t i) {
    return -((static_cast<float>(seats) - 1.0f) * 0.5f) + static_cast<float>(i);
}

/// What the type's handler answers when asked whether the object can be clicked
/// at all: the common test, the fishing bobber's, a chair's, or never.
enum class Clickable : uint8_t { Never, Common, Bobber, Chair };
[[nodiscard]] constexpr Clickable clickableBy(uint32_t goType) {
    switch (goType) {
        case 0: case 1: case 2: case 3: case 4: case 6: case 9: case 10: case 12: case 13:
        case 18: case 19: case 22: case 23: case 24: case 26: case 27: case 34:
            return Clickable::Common;
        case 7: case 32: return Clickable::Chair;
        case 17: return Clickable::Bobber;
        default: return Clickable::Never;
    }
}

/// GAMEOBJECT_DYNAMIC's GO_DYNFLAG_LO_ACTIVATE and _NO_INTERACT, and
/// GAMEOBJECT_FLAGS' IN_USE, INTERACT_COND and NOT_SELECTABLE.
constexpr uint32_t kDynActivate = 0x1;
constexpr uint32_t kDynNoInteract = 0x4;
constexpr uint32_t kFlagInUse = 0x1;
constexpr uint32_t kFlagInteractCond = 0x4;
constexpr uint32_t kFlagNotSelectable = 0x10;

/// The client's last part, on the object's own state: not with the dynamic
/// NO_INTERACT, not in use or unselectable, and with INTERACT_COND only while
/// the dynamic ACTIVATE is set.
[[nodiscard]] constexpr bool stateLetsClick(uint32_t dynamic, uint32_t flags) {
    if ((dynamic & kDynNoInteract) != 0) return false;
    if ((flags & (kFlagInUse | kFlagNotSelectable)) != 0) return false;
    if ((flags & kFlagInteractCond) != 0 && (dynamic & kDynActivate) == 0) return false;
    return true;
}

/// `reaction` is how it regards the player (0 hated to 7 exalted). Any type but
/// a trap wants it no worse than unfriendly-but-not-hostile (2 and up); a trap
/// wants a lock and an enemy that set it (1 or worse). What a trap a player set
/// asks of that player, and an object for its maker alone, the caller adds.
[[nodiscard]] constexpr bool usableByState(uint32_t goType, bool hasLock, uint32_t flags, uint32_t dynamic,
                                           int reaction) {
    if (goType == 6) {
        if (!hasLock || reaction > 1) return false;
    } else if (reaction < 2) {
        return false;
    }
    return stateLetsClick(dynamic, flags);
}

/// Whether the pointer may rest on an object at all (asking the type's handler,
/// the world frame drops what it refuses): never, always, only with the template's
/// highlight set, the player's own bobber while usable, whenever usable, or - a
/// destructible building - by its DestructibleModelData row
/// (destructibleTracked).
enum class Mouseover : uint8_t { Never, Always, Highlight, Bobber, Usable, Destructible };
[[nodiscard]] constexpr Mouseover mouseoverBy(uint32_t goType) {
    switch (goType) {
        case 11: case 14: case 15: case 20: case 21: case 28: case 31: case 35:
            return Mouseover::Never;
        case 33: return Mouseover::Destructible;
        case 8: case 16: case 25: case 30:
            return Mouseover::Always;
        case 5: case 29: return Mouseover::Highlight;
        case 17: return Mouseover::Bobber;
        default: return Mouseover::Usable;
    }
}
/// A destructible building's handler (type 33): not the object the player's own
/// model stands on (player +0xb8); else only with the DestructibleModelData row
/// its template's data18 names, and that row's DoNotHighlight (column 16,
/// +0x40) clear. Its tooltip then carries the building's health.
inline constexpr int kDestructibleDataIndex = 18;
inline constexpr uint32_t kDestructibleDoNotHighlightColumn = 16;
[[nodiscard]] constexpr bool destructibleTracked(bool standingOnIt, bool hasModelDataRow, uint32_t doNotHighlight) {
    if (standingOnIt) return false;
    return hasModelDataRow && doNotHighlight == 0;
}

/// The data field holding a type's highlight: data1, or data19 for a
/// capture point.
[[nodiscard]] constexpr int highlightIndex(uint32_t goType) { return goType == 29 ? 19 : 1; }

/// The quest an object of this type is only there for (the property table,
/// property 0x14): a chest's data8, a generic object's data5, a spell focus's
/// data4, a goober's data1; 0 for none. An object with one is tracked only
/// while that quest is in the log.
[[nodiscard]] constexpr int requiredQuestIndex(uint32_t goType) {
    switch (goType) {
        case 3: return 8;
        case 5: return 5;
        case 8: return 4;
        case 10: return 1;
        default: return -1;
    }
}

/// Whether that field names a quest to ask the log for: the game reads it
/// signed and asks only above 0, so a template's -1 is none, as 0 is.
[[nodiscard]] constexpr bool questGatesMouseover(uint32_t field) { return static_cast<int32_t>(field) > 0; }

/// The type handler's reach and the error a locked object refuses with.
struct Handler {
    float reach = 5.0f;
    uint16_t lockedError = err::kUseLocked;
};
[[nodiscard]] constexpr Handler handlerFor(uint32_t goType) {
    constexpr float kTalk = 5.5555553f;  // 0x40b1c71c
    switch (goType) {
        case 0: return {5.0f, err::kDoorLocked};
        case 1: return {5.0f, err::kButtonLocked};
        case 2: case 9: case 23: case 24: case 26: case 27: return {kTalk, err::kUseLocked};
        case 4: return {10.0f, err::kUseLocked};
        case 7: case 32: return {3.0f, err::kUseLocked};
        case 12: return {0.0f, err::kUseLocked};
        case 17: return {100.0f, err::kUseLocked};
        default: return {5.0f, err::kUseLocked};
    }
}

/// Whether a lock slot's Action fits the object as it is - its
/// GAMEOBJECT_BYTES_1 state and its flags. Action 4 wants state 2; actions 0, 1
/// and 3 want state 1; none but 4 is done in state 2; 0 wants the object
/// unlocked and 1 locked; 2 wants state 0.
[[nodiscard]] constexpr bool actionFits(uint32_t action, uint32_t state, uint32_t flags) {
    if (action == 4) return state == 2;
    if (state == 2) return false;
    if ((action == 0 || action == 1 || action == 3) && state != 1) return false;
    if (action == 0) return (flags & kFlagLocked) == 0;
    if (action == 1) return (flags & kFlagLocked) != 0;
    if (action == 2) return state == 0;
    return true;
}

/// A Lock.dbc row: Type, Index, Skill and Action for each of eight slots.
struct LockRow {
    uint32_t type[8] = {};
    uint32_t index[8] = {};
    uint32_t skill[8] = {};
    uint32_t action[8] = {};
};

/// SPELL_EFFECT_OPEN_LOCK.
constexpr uint32_t kEffectOpenLock = 0x21;

/// Which of the object's two cast bar captions a spell opening it reads
/// (UnitCastingInfo): for each OPEN_LOCK effect, the first lock slot of skill
/// type (2) whose kind is the effect's misc value - Action 0 or 1 the first
/// caption, 2 the second, any other nothing. A later effect's answer replaces
/// an earlier one. 0 none, 1 the first, 2 the second.
inline int openingCaption(const LockRow& lock, const uint32_t (&effects)[3], const uint32_t (&misc)[3]) {
    int which = 0;
    for (int k = 0; k < 3; ++k) {
        if (effects[k] != kEffectOpenLock) continue;
        for (int i = 0; i < 8; ++i) {
            if (lock.type[i] != 2 || lock.index[i] != misc[k]) continue;
            const int32_t action = static_cast<int32_t>(lock.action[i]);
            if (action >= 0 && action < 2) which = 1;
            else if (action == 2) which = 2;
            break;
        }
    }
    return which;
}

/// What the walk found.
struct Opening {
    bool locked = false;    ///< some slot wanted something and nothing opened it
    uint32_t spell = 0;     ///< the spell it opens with, or the last one tried
    int32_t value = 0;      ///< that spell's effect value
    int32_t required = 0;   ///< what the slot wanted of it
    uint32_t keyItem = 0;   ///< the key carried, when a key opens it
    int slot = -1;          ///< the slot that opened it
};

/// Over a lock row, for an object in `state` with `flags` and `level`. `known`
/// is the player's spells in order, `targeting` the spell on the cursor (0 for
/// none), tried after each known spell. `effects(id, e, m)` fills a spell's
/// three effects and misc values, answering false for no spell; `value(id, k)`
/// is effect k's value; `carries(item)` whether the player has the item, and
/// `keySpell(item)` the item's own OPEN_LOCK spell, 0 for none or an item not
/// yet described.
template <class Known, class Effects, class Value, class Carries, class KeySpell>
[[nodiscard]] Opening evaluate(const LockRow& lock, uint32_t state, uint32_t flags, int32_t level,
                               const Known& known, uint32_t targeting, Effects&& effects,
                               Value&& value, Carries&& carries, KeySpell&& keySpell) {
    Opening o;
    bool wants = false;
    // A spell of the lock's type: true where it opens the slot.
    const auto tries = [&](uint32_t spellId, int i) {
        uint32_t e[3] = {}, m[3] = {};
        if (!effects(spellId, e, m)) return false;
        for (int k = 0; k < 3; ++k) {
            if (e[k] != kEffectOpenLock || m[k] != lock.index[i]) continue;
            const int32_t required = lock.skill[i] != 0 ? static_cast<int32_t>(lock.skill[i]) : level * 5;
            o.spell = spellId;
            o.value = value(spellId, k);
            o.required = required;
            if (required <= o.value) return true;
        }
        return false;
    };
    for (int i = 0; i < 8; ++i) {
        const uint32_t type = lock.type[i];
        if (type == 2) {
            wants = true;
            if (!actionFits(lock.action[i], state, flags)) continue;
            for (const uint32_t spellId : known) {
                if (tries(spellId, i) || (targeting != 0 && tries(targeting, i))) {
                    o.slot = i;
                    return o;
                }
            }
        } else if (type == 3) {
            wants = true;
            if (!actionFits(lock.action[i], state, flags)) continue;
            uint32_t e[3] = {}, m[3] = {};
            if (!effects(lock.index[i], e, m)) continue;
            for (int k = 0; k < 3; ++k) {
                if (e[k] == kEffectOpenLock) {
                    o.spell = lock.index[i];
                    o.slot = i;
                    return o;
                }
            }
        } else if (type == 1) {
            wants = true;
            if (!actionFits(lock.action[i], state, flags) || !carries(lock.index[i])) continue;
            o.spell = keySpell(lock.index[i]);
            o.keyItem = lock.index[i];
            o.slot = i;
            return o;
        }
    }
    o.locked = wants;
    return o;
}

/// The refusal the client says for a lock it cannot open, from the row's first
/// slot: 0 for none (an action that does not fit, unless the object is a chest
/// in state 0 - ERR_CHEST_IN_USE).
[[nodiscard]] constexpr uint16_t lockedRefusal(const LockRow& lock, uint32_t goType, uint32_t state,
                                               uint32_t flags, bool spellFound) {
    if (!actionFits(lock.action[0], state, flags))
        return goType == 3 && state == 0 ? err::kChestInUse : 0;
    switch (lock.type[0]) {
        case 1: return err::kLockedWithItem;
        case 2: return spellFound ? err::kLockedWithSpellKnown : err::kLockedWithSpell;
        case 3: return err::kLockedWithSpell;
        default: return err::kCantOpen;
    }
}

/// An effect's least value, the base points plus one and the points per level
/// over the spell's level - which for the player is its skill in the spell's
/// line over five (the level times five where the spell is on no line), capped
/// at MaxLevel times five, less BaseLevel - before the spell's modifiers.
[[nodiscard]] constexpr float effectValue(int32_t basePoints, float pointsPerLevel, int32_t casterValue,
                                          int32_t baseLevel, int32_t maxLevel) {
    int32_t v = casterValue;
    if (maxLevel > 0 && maxLevel * 5 <= v) v = maxLevel * 5;
    if (v < 0) v = 0;
    int32_t level = v / 5;
    if (baseLevel > 0) level -= baseLevel;
    if (level < 0) level = 0;
    return static_cast<float>(basePoints + 1) + pointsPerLevel * static_cast<float>(level);
}

/// The glitter on an object: Particles\LootFX, the corpses'
/// loot sparkle, hung on the object's model while the server marks it - the
/// dynamic field's 0x8, which it sends while the object is of use to this
/// player (a quest's beacon, a chest that holds what a quest wants) - or
/// while the player tracks what opens it. No range, hour or light beyond the
/// object's own: it goes when the mark does, and with the object.
constexpr uint32_t kDynSparkle = 0x8;

/// The LockType bits a lock opens to skill: 1 << (Index - 1) for each of its
/// eight slots of Type 2, against PLAYER_TRACK_RESOURCES.
[[nodiscard]] constexpr uint32_t lockTrackMask(const uint32_t (&type)[8], const uint32_t (&index)[8]) {
    uint32_t mask = 0;
    for (int i = 0; i < 8; ++i) {
        if (type[i] == 2 && index[i] >= 1 && index[i] <= 32) mask |= 1u << (index[i] - 1);
    }
    return mask;
}

/// Tracking shows the object - the player neither dead nor a
/// ghost, the object a fishing hole or one a click would use now (its
/// handler's +0x18), and its lock one the tracked skills open.
/// `clickable` is asked last, so it may be worked out only when needed.
template <typename Clickable>
[[nodiscard]] constexpr bool trackingSparkles(bool deadOrGhost, uint32_t goType, uint32_t lockMask,
                                              uint32_t trackResources, Clickable&& clickable) {
    if (deadOrGhost || (lockMask & trackResources) == 0) return false;
    return goType == 25 || clickable();
}

/// The sparkle's size on an object: its scale times its model's
/// height (the M2 header's box) times 1.15, held to 1 to 5.
[[nodiscard]] constexpr float sparkleScale(float objectScale, float modelHeight) {
    const float s = objectScale * modelHeight * 1.15f;
    return s < 1.0f ? 1.0f : (s > 5.0f ? 5.0f : s);
}

/// The model point the sparkle hangs on: 19, the base; an object's model
/// without one carries it at its origin.
constexpr uint32_t kSparkleAttachment = 19;

}  // namespace wowee::game::go_use
