#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "game/spell_defines.hpp"

namespace wowee {
namespace game {

/// Who caused a line, as the client answers it: the active player itself, a
/// unit of the player's (its CHARMEDBY, else CREATEDBY, is the player, or is a
/// unit whose own is - a pet's totem or guardian), or neither.
enum class FloaterSource : uint8_t { Other, Player, PlayersUnit };

/// The world-text kinds the client's floaters are drawn as: a mechanic 0, a
/// crit 2, the miss table's 3 (absorb 1, no-text 11), experience 4, honour 5, a
/// heal 6 or a crit heal 7, threat 10.
enum class FloaterKind : uint8_t {
    Mechanic = 0, Absorb = 1, Crit = 2, Miss = 3, Experience = 4, Honor = 5,
    Heal = 6, CritHeal = 7, Threat = 10, None = 11,
};

/// The settings a damage, miss or heal floater over the world reads.
struct FloaterSettings {
    bool combatDamage = true;           ///< CombatDamage
    bool periodicSpells = true;         ///< CombatLogPeriodicSpells
    bool petMeleeDamage = true;         ///< PetMeleeDamage
    bool petSpellDamage = true;         ///< PetSpellDamage
    bool combatHealing = true;          ///< CombatHealing
};

/// Whether a combat text line is drawn over the unit it landed on.
///
/// Never over the active player (each of the three returns first for it), and
/// only for a source the client claims. A miss and its kin and damage need
/// CombatDamage, a periodic one also CombatLogPeriodicSpells, and a unit of the
/// player's also PetMeleeDamage for a swing (no spell, or one with
/// AttributesEx3 0x8000) or PetSpellDamage for a spell. Healing is the player's
/// own alone, under CombatHealing. Nothing else in the combat text is a
/// floater: what happens to the character is Blizzard_CombatText's.
inline bool worldFloaterShown(CombatTextEntry::Type type, FloaterSource source, bool onActivePlayer,
                              bool periodic, bool meleeLike, const FloaterSettings& s) {
    using T = CombatTextEntry;
    if (onActivePlayer || source == FloaterSource::Other) return false;
    switch (type) {
        case T::MISS: case T::RESIST: case T::DODGE: case T::PARRY: case T::BLOCK:
        case T::EVADE: case T::IMMUNE: case T::DEFLECT: case T::ABSORB: case T::REFLECT:
        case T::MELEE_DAMAGE: case T::SPELL_DAMAGE: case T::CRIT_DAMAGE: case T::PERIODIC_DAMAGE:
        case T::GLANCING: case T::CRUSHING: {
            if (!s.combatDamage) return false;
            if ((periodic || type == T::PERIODIC_DAMAGE) && !s.periodicSpells) return false;
            if (source == FloaterSource::PlayersUnit)
                return meleeLike ? s.petMeleeDamage : s.petSpellDamage;
            return true;
        }
        case T::HEAL: case T::CRIT_HEAL: case T::PERIODIC_HEAL:
            return source == FloaterSource::Player && s.combatHealing;
        default:
            return false;
    }
}

/// The world-text kind a floater is drawn as: damage 0 and a crit 2, a heal 6
/// and a crit heal 7, and for a miss and its kin the table - absorb 1, the rest
/// 3.
inline uint8_t floaterKindOf(CombatTextEntry::Type type) {
    using T = CombatTextEntry;
    switch (type) {
        case T::CRIT_DAMAGE: return static_cast<uint8_t>(FloaterKind::Crit);
        case T::HEAL: case T::PERIODIC_HEAL: return static_cast<uint8_t>(FloaterKind::Heal);
        case T::CRIT_HEAL: return static_cast<uint8_t>(FloaterKind::CritHeal);
        case T::ABSORB: return static_cast<uint8_t>(FloaterKind::Absorb);
        case T::MISS: case T::RESIST: case T::DODGE: case T::PARRY: case T::BLOCK:
        case T::EVADE: case T::IMMUNE: case T::DEFLECT: case T::REFLECT:
            return static_cast<uint8_t>(FloaterKind::Miss);
        default: return 0;
    }
}

/// Whether the client takes a damage line for a swing: its maker's input flag
/// (the low byte of its last argument) clear, and no spell record or one with
/// AttributesEx3 0x8000. Only SMSG_SPELLDAMAGESHIELD's line sets the flag, and
/// passes no record: a spell's line. A swing is gated and coloured as one
/// (PetMeleeDamage, the pet's orange); anything else as a spell
/// (PetSpellDamage, the spell's yellow).
[[nodiscard]] inline bool floaterIsSwing(bool spellFlag, bool hasSpell, uint32_t attrEx3) {
    return !spellFlag && (!hasSpell || (attrEx3 & 0x8000u) != 0);
}

/// The colour a damage or miss floater's maker gives it: a swing (no spell, or
/// AttributesEx3 0x8000) the player's own none - its kind's
/// (world_text::colourOf) - and one of the player's unit's 0xffff8400; anything
/// a spell did 0xffffde00. A heal gives none. Zero for none.
inline uint32_t floaterColour(CombatTextEntry::Type type, FloaterSource source, bool meleeLike) {
    using T = CombatTextEntry;
    switch (type) {
        case T::MISS: case T::RESIST: case T::DODGE: case T::PARRY: case T::BLOCK:
        case T::EVADE: case T::IMMUNE: case T::DEFLECT: case T::ABSORB: case T::REFLECT:
        case T::MELEE_DAMAGE: case T::SPELL_DAMAGE: case T::CRIT_DAMAGE: case T::PERIODIC_DAMAGE:
        case T::GLANCING: case T::CRUSHING:
            if (!meleeLike) return world_text::kSpellColour;
            return source == FloaterSource::PlayersUnit ? world_text::kPetSwingColour : 0u;
        default:
            return 0u;
    }
}

/// The text of a spell's damage, or a tick's, over its target: the amount, or
/// why there was none - absorbed, blocked, resisted.
inline std::optional<CombatTextEntry::Type> spellDamageText(uint32_t damage, uint32_t absorbed, uint32_t blocked,
                                                            uint32_t resisted, bool crit, bool periodic = false) {
    using T = CombatTextEntry;
    if (damage != 0) return crit ? T::CRIT_DAMAGE : periodic ? T::PERIODIC_DAMAGE : T::SPELL_DAMAGE;
    if (absorbed != 0) return T::ABSORB;
    if (blocked != 0) return T::BLOCK;
    if (resisted != 0) return T::RESIST;
    return std::nullopt;
}

/// Whether a heal's number shows: of a spell neither hidden (Attributes 0x80) nor
/// kept out of the log (0x100), and a tick's only where the spell lasts no more than
/// half a minute.
inline bool healTextShown(std::optional<uint32_t> attributes, bool periodic, int32_t durationMs) {
    return attributes && (*attributes & 0x180u) == 0 && (!periodic || durationMs <= 30000);
}

/// The global string the client shows for a miss and its kin - the table - or
/// nullptr for a line that is not one.
inline const char* missFloaterKey(CombatTextEntry::Type type) {
    using T = CombatTextEntry;
    switch (type) {
        case T::MISS: return "COMBAT_TEXT_MISS";
        case T::RESIST: return "COMBAT_TEXT_RESIST";
        case T::DODGE: return "COMBAT_TEXT_DODGE";
        case T::PARRY: return "COMBAT_TEXT_PARRY";
        case T::BLOCK: return "COMBAT_TEXT_BLOCK";
        case T::EVADE: return "COMBAT_TEXT_EVADE";
        case T::IMMUNE: return "COMBAT_TEXT_IMMUNE";
        case T::DEFLECT: return "COMBAT_TEXT_DEFLECT";
        case T::ABSORB: return "COMBAT_TEXT_ABSORB";
        case T::REFLECT: return "COMBAT_TEXT_REFLECT";
        default: return nullptr;
    }
}

/// Whether the threat floater shows for a status moving from `before` to `now`
/// (its callers raise it only on a change): not for 2 -> 1 nor 3 -> 4. Its text
/// is the global string COMBAT_THREAT_INCREASE_<now> where `now` is above
/// `before`, else COMBAT_THREAT_DECREASE_<now>.
constexpr bool threatFloaterShown(int before, int now) {
    if (before == 2 && now == 1) return false;
    if (before == 3 && now == 4) return false;
    return true;
}

/// The mechanic floater's gate: fctAllSpellMechanics, or fctSpellMechanics with
/// the record concerning the player or fctSpellMechanicsOther.
constexpr bool mechanicFloaterShown(bool all, bool mechanics, bool mechanicsOther, bool concernsPlayer) {
    return all || (mechanics && (concernsPlayer || mechanicsOther));
}

} // namespace game
} // namespace wowee
