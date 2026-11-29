#pragma once

#include "game/entity.hpp"
#include "game/game_handler.hpp"
#include "game/quest_handler.hpp"
#include "game/update_field_table.hpp"

namespace wowee {
namespace game {

/// What 12340 does on the player after its reactions changed - forced
/// reactions (0x005d15d0) or a faction's at-war flag (0x005d0850) - through
/// 0x0071f8f0(0): every unit is judged again, UNIT_FACTION (0x31) goes out
/// for the player's tokens, CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY (0x417)
/// asks the quest givers' marks again (0x006dc5a0), and UNIT_FACTION goes out
/// for every other unit whose charm (else critter) guid is not the player
/// (0x00718e50). Nothing without the player's object.
inline void reactionsChanged(GameHandler& gh) {
    gh.refreshUnitHostility();
    const uint64_t self = gh.getPlayerGuid();
    auto& entities = gh.getEntityManager();
    if (self == 0 || !entities.getEntity(self)) return;
    for (const auto& token : gh.unitTokensForGuid(self)) gh.fireAddonEvent("UNIT_FACTION", {token});
    if (auto* quests = gh.getQuestHandler()) quests->queryAllQuestGiverStatuses();
    const uint16_t charm = fieldIndex(UF::UNIT_FIELD_CHARM);
    const uint16_t critter = fieldIndex(UF::UNIT_FIELD_CRITTER);
    const auto guidAt = [](const Entity& e, uint16_t index) -> uint64_t {
        if (index == 0xFFFF) return 0;
        return static_cast<uint64_t>(e.getField(index)) |
               (static_cast<uint64_t>(e.getField(static_cast<uint16_t>(index + 1))) << 32);
    };
    std::vector<uint64_t> others;
    for (const auto& [guid, entity] : entities.getEntities()) {
        if (!entity || !entity->isUnit() || guid == self) continue;
        uint64_t by = guidAt(*entity, charm);
        if (by == 0) by = guidAt(*entity, critter);
        if (by != self) others.push_back(guid);
    }
    for (const uint64_t guid : others)
        for (const auto& token : gh.unitTokensForGuid(guid)) gh.fireAddonEvent("UNIT_FACTION", {token});
}

}  // namespace game
}  // namespace wowee
