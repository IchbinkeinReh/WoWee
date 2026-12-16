#pragma once

#include "game/entity.hpp"
#include "game/game_handler.hpp"
#include "game/quest_handler.hpp"
#include "game/update_field_table.hpp"

namespace wowee {
namespace game {

/// Whom a unit answers to for its reaction: its UNIT_FIELD_CHARMEDBY, else its
/// UNIT_FIELD_CREATEDBY.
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

/// UNIT_FACTION (0x31) for its tokens. For the player then the quest givers'
/// marks are asked again (CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY) and
/// UNIT_FACTION goes out for every other unit not answering to the player. For
/// any other unit, with `dependents`, UNIT_FACTION also goes out for each unit
/// answering to it whose UNIT_FIELD_FLAGS lack 0x100. Nothing without the
/// unit's object (it is a method of it).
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

/// What the client does on the player after its reactions changed - forced reactions
/// or a faction's at-war flag -: every unit is judged again, then
/// unitReactionChanged on the player. Nothing but the judging without the
/// player's object.
inline void reactionsChanged(GameHandler& gh) {
    gh.refreshUnitHostility();
    unitReactionChanged(gh, gh.getPlayerGuid(), false);
}

}  // namespace game
}  // namespace wowee
