#pragma once

#include <cstdint>
#include <optional>

namespace wowee {
namespace game {
namespace unit_combat {

/// UNIT_COMBAT's third argument, from the hit's amount and its hit flags. A hit
/// that did nothing says why - ABSORB (0x20), else BLOCK (0x2000), else RESIST
/// (0x80); one that landed says how - CRITICAL (0x200), else GLANCING
/// (0x10000), else CRUSHING (0x20000). So a fully absorbed swing is a WOUND of
/// 0 with the ABSORB flag, not an ABSORB of its amount.
inline const char* flag(int32_t amount, uint32_t hitInfo) {
    if (amount < 1) {
        if (hitInfo & 0x20u) return "ABSORB";
        if (hitInfo & 0x2000u) return "BLOCK";
        if (hitInfo & 0x80u) return "RESIST";
        return "";
    }
    if (hitInfo & 0x200u) return "CRITICAL";
    if (hitInfo & 0x10000u) return "GLANCING";
    if (hitInfo & 0x20000u) return "CRUSHING";
    return "";
}

/// A swing's action by the victim's state; null for a state past the table,
/// which raises nothing.
inline const char* meleeAction(uint32_t victimState) {
    static constexpr const char* kByState[] = {
        "MISS", "WOUND", "DODGE", "PARRY", "INTERRUPT", "BLOCK", "EVADE", "IMMUNE", "DEFLECT",
    };
    return victimState < 9 ? kByState[victimState] : nullptr;
}

/// A spell's miss by its miss reason; null past the table. Both IMMUNE reasons
/// read IMMUNE.
inline const char* missAction(uint32_t missInfo) {
    static constexpr const char* kByReason[] = {
        "NONE", "MISS", "RESIST", "DODGE", "PARRY", "BLOCK",
        "EVADE", "IMMUNE", "IMMUNE", "DEFLECT", "ABSORB", "REFLECT",
    };
    return missInfo < 12 ? kByReason[missInfo] : nullptr;
}

/// The school a miss or a heal reports: the mask of the Resistances row flagged
/// physical, which is row 0.
inline constexpr int32_t kPhysicalSchoolMask = 1;

/// The school mask of each environmental damage type: fatigue, drowning and
/// falling physical, lava and fire fire, slime nature, the void shadow.
inline uint32_t environmentSchoolMask(uint32_t type) {
    static constexpr uint32_t kSchoolBit[7] = {0, 0, 0, 2, 3, 2, 5};
    return 1u << (type < 7 ? kSchoolBit[type] : 0u);
}

/// Whether SMSG_SPELL_GO itself raises its misses' UNIT_COMBAT: only for a
/// spell with no Speed (+0xbc) whose AttributesEx2 (+0x18) lacks 0x80. Any
/// other spell's misses are raised where its missile lands - or never, where no
/// missile flies.
inline bool missesRaisedAtCast(float spellSpeed, uint32_t attributesEx2) {
    return spellSpeed == 0.0f && (attributesEx2 & 0x80u) == 0;
}

/// Whether a spell's log raises UNIT_COMBAT: the client has its record and its
/// Attributes lack 0x100, the hidden-from-log bit.
inline bool spellRaises(std::optional<uint32_t> attributes) {
    return attributes && (*attributes & 0x100u) == 0;
}

/// Hit flags built from a spell or periodic log's amounts and the client build
/// them: absorbed 0x20, resisted 0x80, blocked 0x2000, critical 0x200.
inline uint32_t hitInfoFromLog(uint32_t absorbed, uint32_t resisted, uint32_t blocked, bool crit) {
    uint32_t h = 0;
    if (crit) h |= 0x200u;
    if (absorbed != 0) h |= 0x20u;
    if (blocked != 0) h |= 0x2000u;
    if (resisted != 0) h |= 0x80u;
    return h;
}

}  // namespace unit_combat
}  // namespace game
}  // namespace wowee
