#pragma once

/// The events a unit's fields raise as their values change, for every token that
/// names the unit (0x00614190 -> 0x0060c240 -> 0x0060bf10: the event of a field
/// is the one of its number), and those its watchers raise besides.

#include "game/power_prediction.hpp"

#include <cstdint>
#include <vector>

namespace wowee::game {

/// A run of fields under one event of 0x00614190's table: `count` fields from
/// `first`, each its own watcher (4 bytes), or with `whole` one watcher over
/// all of them that raises once however many moved (0x7d and 0x84, the power
/// cost runs: 0x1c bytes).
struct UnitEventRun {
    uint16_t first = 0xFFFF;
    uint16_t count = 1;
    const char* event = nullptr;
    bool whole = false;
};

/// Where the fields are, 0xFFFF for one the expansion has not.
struct UnitEventFields {
    uint16_t bytes0 = 0xFFFF, health = 0xFFFF, power1 = 0xFFFF, maxHealth = 0xFFFF, maxPower1 = 0xFFFF;
    uint16_t level = 0xFFFF, faction = 0xFFFF, flags = 0xFFFF, flags2 = 0xFFFF, dynamic = 0xFFFF;
    /// The rest of the table: swing times, damage, pet experience, stats,
    /// resistances, attack powers, the power cost runs.
    std::vector<UnitEventRun> runs;
};

/// A field's event, null for one that has none or is raised elsewhere.
[[nodiscard]] inline const char* unitFieldEvent(const UnitEventFields& f, uint16_t key) {
    if (key == 0xFFFF) return nullptr;
    if (key == f.bytes0) return "UNIT_DISPLAYPOWER";
    if (key == f.health) return "UNIT_HEALTH";
    if (key == f.maxHealth) return "UNIT_MAXHEALTH";
    if (key == f.level) return "UNIT_LEVEL";
    if (key == f.faction) return "UNIT_FACTION";
    if (key == f.flags || key == f.flags2) return "UNIT_FLAGS";
    if (key == f.dynamic) return "UNIT_DYNAMIC_FLAGS";
    if (f.power1 != 0xFFFF && key >= f.power1 && key < f.power1 + 7) return power_prediction::kPowerEvents[key - f.power1];
    if (f.maxPower1 != 0xFFFF && key >= f.maxPower1 && key < f.maxPower1 + 7)
        return power_prediction::kMaxPowerEvents[key - f.maxPower1];
    for (const auto& run : f.runs)
        if (run.first != 0xFFFF && key >= run.first && key < run.first + run.count) return run.event;
    return nullptr;
}

/// The watcher a field is under: the field itself, or the first field of a
/// whole run, whose event is raised once for the run.
[[nodiscard]] inline uint16_t unitFieldWatcher(const UnitEventFields& f, uint16_t key) {
    for (const auto& run : f.runs)
        if (run.whole && run.first != 0xFFFF && key >= run.first && key < run.first + run.count) return run.first;
    return key;
}

/// What a unit's reaction and state hang on.
struct UnitSigns {
    uint32_t flags = 0;      ///< UNIT_FIELD_FLAGS
    uint32_t dynamic = 0;    ///< UNIT_DYNAMIC_FLAGS
    uint8_t pvp = 0;         ///< UNIT_FIELD_BYTES_2's second byte
    uint8_t powerType = 0;   ///< UNIT_FIELD_BYTES_0's fourth
};

/// How many of the watchers that hand the unit to 0x0071f8f0(0) (its reaction
/// judged again, reaction_refresh.hpp) a change wakes: its attackability
/// (flags 0x180, 0x0073c330) and its PvP flags (0x00724d90), one each.
[[nodiscard]] inline int unitSignReactionCalls(const UnitSigns& was, const UnitSigns& is) {
    return (((was.flags ^ is.flags) & 0x180u) != 0 ? 1 : 0) + (was.pvp != is.pvp ? 1 : 0);
}

/// The events the watchers raise themselves: UNIT_FACTION as its being tapped
/// (0x4, 0x00740570) changes, UNIT_HEALTH and its power's as it feigns death
/// or stops (0x20).
[[nodiscard]] inline std::vector<const char*> unitSignEvents(const UnitSigns& was, const UnitSigns& is) {
    std::vector<const char*> events;
    if (((was.dynamic ^ is.dynamic) & 0x20u) != 0) {
        events.push_back("UNIT_HEALTH");
        if (is.powerType < 7 && power_prediction::kPowerEvents[is.powerType])
            events.push_back(power_prediction::kPowerEvents[is.powerType]);
    }
    if (((was.dynamic ^ is.dynamic) & 0x4u) != 0) events.push_back("UNIT_FACTION");
    return events;
}

}  // namespace wowee::game
