#pragma once

#include "game/entity.hpp"
#include "game/game_handler.hpp"
#include "game/quest_handler.hpp"
#include "game/update_field_table.hpp"

namespace wowee {
namespace game {

/// Whom a unit answers to for its reaction: its UNIT_FIELD_CHARMEDBY, else
/// its UNIT_FIELD_CREATEDBY (+0x18 / +0x28 of the unit's fields, as
/// 0x00718e50 and 0x00718f00 read them).
inline uint64_t reactionHolderOf(const Entity& e) {
    const auto guidAt = [&](UF field) -> uint64_t {
        const uint16_t index = fieldIndex(field);
        if (index == 0xFFFF) return 0;
        return static_cast<uint64_t>(e.getField(index)) |
               (static_cast<uint64_t>(e.getField(static_cast<uint16_t>(index + 1))) << 32);
    };
    const uint64_t by = guidAt(UF::UNIT_FIELD_CHARMEDBY);
    return by != 0 ? by : guidAt(UF::UNIT_FIELD_CREATEDBY);
}

/// 0x0071f8f0(dependents) on a unit whose reaction may have changed:
/// UNIT_FACTION (0x31) for its tokens. For the player then the quest givers'
/// marks are asked again (0x006dc5a0, CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY)
/// and UNIT_FACTION goes out for every other unit not answering to the player
/// (0x00718e50). For any other unit, with `dependents`, UNIT_FACTION also goes
/// out for each unit answering to it whose UNIT_FIELD_FLAGS lack 0x100
/// (0x00718f00). Nothing without the unit's object (it is a method of it).
inline void unitReactionChanged(GameHandler& gh, uint64_t guid, bool dependents) {
    auto& entities = gh.getEntityManager();
    if (guid == 0 || !entities.getEntity(guid)) return;
    for (const auto& token : gh.unitTokensForGuid(guid)) gh.fireAddonEvent("UNIT_FACTION", {token});
    const uint64_t self = gh.getPlayerGuid();
    const uint16_t flagsAt = fieldIndex(UF::UNIT_FIELD_FLAGS);
    std::vector<uint64_t> others;
    if (guid != self) {
        if (!dependents) return;
        for (const auto& [other, entity] : entities.getEntities()) {
            if (!entity || !entity->isUnit() || reactionHolderOf(*entity) != guid) continue;
            if (flagsAt != 0xFFFF && (entity->getField(flagsAt) & 0x100u) != 0) continue;
            others.push_back(other);
        }
    } else {
        if (auto* quests = gh.getQuestHandler()) quests->queryAllQuestGiverStatuses();
        for (const auto& [other, entity] : entities.getEntities()) {
            if (!entity || !entity->isUnit() || other == self) continue;
            if (reactionHolderOf(*entity) != self) others.push_back(other);
        }
    }
    for (const uint64_t other : others)
        for (const auto& token : gh.unitTokensForGuid(other)) gh.fireAddonEvent("UNIT_FACTION", {token});
}

/// What 12340 does on the player after its reactions changed - forced
/// reactions (0x005d15d0) or a faction's at-war flag (0x005d0850) - through
/// 0x0071f8f0(0): every unit is judged again, then unitReactionChanged on the
/// player. Nothing but the judging without the player's object.
inline void reactionsChanged(GameHandler& gh) {
    gh.refreshUnitHostility();
    unitReactionChanged(gh, gh.getPlayerGuid(), false);
}

}  // namespace game
}  // namespace wowee
