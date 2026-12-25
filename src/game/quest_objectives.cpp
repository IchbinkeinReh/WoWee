#include "game/quest_objectives.hpp"

#include "game/quest_progress.hpp"
#include "game/interface_text.hpp"
#include "game/reputation_standing.hpp"

#include "ui/chat/chat_utils.hpp"

#include <algorithm>
#include <cstdlib>

namespace wowee {
namespace game {

namespace {

/// What a kill objective is about, by name: a creature for a positive id, a
/// game object for a negative one. Empty while the query is out; this asks
/// again, because a log built from a saved character can reach an objective
/// whose query was never sent.
std::string targetName(GameHandler& gh, int32_t npcOrGoId) {
    const uint32_t entry = static_cast<uint32_t>(std::abs(npcOrGoId));
    if (npcOrGoId > 0) {
        std::string name = gh.getCachedCreatureName(entry);
        if (name.empty()) gh.queryCreatureInfo(entry, 0);
        return name;
    }
    const auto* info = gh.getCachedGameObjectInfo(entry);
    if (!info || info->name.empty()) {
        gh.queryGameObjectInfo(entry, 0);
        return {};
    }
    return info->name;
}

/// One kill or object slot, written as the log writes it. Split out because the
/// world-map pin's reader asks for the same line by slot rather than by row.
QuestObjective killObjectiveLine(GameHandler& gh, const GameHandler::QuestLogEntry& q, size_t slot) {
    const auto& kill = q.killObjectives[slot];
    const uint32_t key = static_cast<uint32_t>(std::abs(kill.npcOrGoId));
    uint32_t current = 0;
    if (auto it = q.killCounts.find(key); it != q.killCounts.end()) current = it->second.first;
    const bool isObject = kill.npcOrGoId < 0;
    QuestObjective line;
    line.text = questObjectiveLine(q.objectiveTexts[slot], targetName(gh, kill.npcOrGoId), isObject,
                                   current, kill.required, interfaceString);
    line.type = isObject ? "object" : "monster";
    line.finished = current >= kill.required;
    return line;
}

QuestObjective itemObjectiveLine(GameHandler& gh, const GameHandler::QuestLogEntry& q, size_t slot) {
    const auto& item = q.itemObjectives[slot];
    // Off the inventory, up to what is wanted - of a quest that is complete as
    // well, which the counts kept for the progress lines are not filled for.
    const uint32_t current = std::min(gh.countItemInBags(item.itemId), item.required);
    // By name; the number stands in while the item query is out, and the
    // answer lands with a QUEST_LOG_UPDATE behind it.
    std::string name;
    const auto* info = gh.getItemInfo(item.itemId);
    if (info && !info->name.empty()) {
        name = info->name;
    } else {
        gh.queryItemInfo(item.itemId, 0);
    }
    QuestObjective line;
    line.text = questItemObjectiveLine(name, current, item.required, interfaceString);
    line.type = "item";
    line.finished = current >= item.required;
    return line;
}

}  // namespace

bool questMet(const GameHandler& gh, const GameHandler::QuestLogEntry& q, bool needsRequirement) {
    // The slot's failed bit or the row's own mark; no record, level 0 here.
    if (q.failedInLog() || q.level == 0) return false;
    const bool explore = (q.questFlags & 6u) != 0;
    if (needsRequirement && questRequiresNothing(q)) return false;
    // Nothing to count: the slot's complete bit.
    if (explore && !q.complete) return false;
    if (q.repObjectiveFaction != 0 && gh.getFactionStanding(q.repObjectiveFaction) < q.repObjectiveValue)
        return false;
    if (q.repObjectiveFaction2 != 0 && gh.getFactionStanding(q.repObjectiveFaction2) > q.repObjectiveValue2)
        return false;
    // A negative money field is money to hand over.
    if (q.rewardMoney < 0 &&
        gh.getMoneyCopper() < static_cast<uint64_t>(-static_cast<int64_t>(q.rewardMoney)))
        return false;
    for (const auto& kill : q.killObjectives) {
        if (kill.npcOrGoId == 0) continue;
        const auto it = q.killCounts.find(static_cast<uint32_t>(std::abs(kill.npcOrGoId)));
        if ((it != q.killCounts.end() ? it->second.first : 0u) < kill.required) return false;
    }
    for (const auto& item : q.itemObjectives) {
        if (item.itemId == 0 || item.required == 0) continue;
        const auto it = q.itemCounts.find(item.itemId);
        const uint32_t held = it != q.itemCounts.end() ? it->second : gh.countItemInBags(item.itemId);
        if (held < item.required) return false;
    }
    // The players slain, against the slot's first counter.
    if (q.playersSlain != 0) {
        const auto it = q.killCounts.find(0u);
        if ((it != q.killCounts.end() ? it->second.first : 0u) < q.playersSlain) return false;
    }
    return true;
}

bool questObjectiveSlotLine(GameHandler& gh, const GameHandler::QuestLogEntry& q, int slot,
                            QuestObjective& out) {
    // The paragraph branch, which every negative number lands in as well.
    if (slot < 0 || slot == 16 || slot == 17) {
        if (q.endText.empty()) return false;
        out.text = q.endText;
        out.type = "event";
        out.finished = q.complete;
        return true;
    }
    if (slot < 4) {
        // The client hands its builder the id the slot names and that builder
        // then looks the id up from the first slot on, taking the first match: a
        // quest repeating an id answers the repeat from the earlier slot, and an
        // empty slot - id zero - matches the first empty one, which is why the
        // answer is a line with no name in it rather than nothing at all.
        const size_t wanted = static_cast<size_t>(slot);
        size_t chosen = wanted;
        for (size_t i = 0; i < q.killObjectives.size() && i < wanted; ++i) {
            if (q.killObjectives[i].npcOrGoId != q.killObjectives[wanted].npcOrGoId) continue;
            chosen = i;
            break;
        }
        out = killObjectiveLine(gh, q, chosen);
        return true;
    }
    if (slot < 16) {
        // Slots 4-9 name the six required items; 10-13 the items the quest hands
        // over; and 14-15 run one array past those into their counts, so the
        // number looked up there is a wanted count standing in as an item id. All
        // of them go through one search: the id has to name one of the six
        // required items, and the slot holding the quest's own item is skipped
        // unless more than one of it is wanted - which is why a handed-over item
        // answers nothing unless it happens also to be asked for.
        const uint32_t wanted =
            slot < 10 ? q.itemObjectives[slot - 4].itemId
                      : (slot < 14 ? q.objectiveSourceItems[slot - 10]
                                   : q.objectiveSourceCounts[slot - 14]);
        for (size_t i = 0; i < q.itemObjectives.size(); ++i) {
            const auto& item = q.itemObjectives[i];
            if (item.itemId != wanted) continue;
            if (!isListedItemObjective(q, item)) continue;
            out = itemObjectiveLine(gh, q, i);
            return true;
        }
        return false;
    }
    // 18 and up. This reader has no players-slain and no reputation line: those
    // exist only in the log's list.
    return false;
}

std::vector<QuestObjective> questObjectives(GameHandler& gh,
                                            const GameHandler::QuestLogEntry& q) {
    std::vector<QuestObjective> out;
    // The list opens with the quest's EndText - an exploration or event
    // objective's own wording ("Erkundet den Kral"), empty for most quests - kept
    // in the record as a 512-byte buffer at +0x1a24, after the two 3000-byte
    // texts. It is not the objectives paragraph: answering that here put the
    // whole paragraph at the top of every quest's objective list. The walk
    // answers it as its first row, under the kind "event", and calls it finished
    // off the quest slot's own done bit rather than off any count.
    if (!q.endText.empty()) {
        QuestObjective line;
        line.text = q.endText;
        line.type = "event";
        line.finished = q.complete;
        out.push_back(std::move(line));
    }
    for (size_t slot = 0; slot < q.killObjectives.size(); ++slot) {
        if (!isQuestObjective(q.killObjectives[slot].npcOrGoId, q.killObjectives[slot].required))
            continue;
        out.push_back(killObjectiveLine(gh, q, slot));
    }
    for (size_t slot = 0; slot < q.itemObjectives.size(); ++slot) {
        if (!isListedItemObjective(q, q.itemObjectives[slot])) continue;
        out.push_back(itemObjectiveLine(gh, q, slot));
    }
    // Then one line for each item the quest hands over for an objective - the
    // kill records' source items (objectiveSourceItems, the cache's +0x1c74),
    // worded QUEST_INTERMEDIATE_ITEMS_NEEDED: the name and how many are carried,
    // "Warmark Page: (2)". Only while the quest is not met - the walk gates its
    // four-slot loop(index, 1) answering 0, the client working out for itself
    // whether every objective is satisfied, where this reads the bit the realm
    // sets for the same thing.
    //
    // The count does not know these lines at all, and that is the client's
    // own arithmetic rather than a gap to close; see the note in
    // game/quest_objectives.hpp. A quest with source items and a reputation
    // objective therefore loses its last line to the interface's loop, which is
    // what the client on the other end of the wire does too.
    if (!questMet(gh, q, true)) {
        for (const uint32_t item : q.objectiveSourceItems) {
            if (item < 1) continue;
            // Carried rather than tracked: the client asks the inventory for
            // the number, and the line is finished as soon as one of them is in
            // the bags.
            const uint32_t held = gh.countItemInBags(item);
            std::string name;
            const auto* info = gh.getItemInfo(item);
            if (info && !info->name.empty()) {
                name = info->name;
            } else {
                gh.queryItemInfo(item, 0);
                name = questUnknownName();
            }
            QuestObjective line;
            line.text = interfaceFormat("QUEST_INTERMEDIATE_ITEMS_NEEDED", "%s: (%d)",
                                        {name, std::to_string(held)});
            line.type = "item";
            line.finished = held > 0;
            out.push_back(std::move(line));
        }
    }
    // Then the players slain, or else the reputation.
    if (q.playersSlain > 0) {
        uint32_t current = 0;
        if (auto it = q.killCounts.find(0u); it != q.killCounts.end()) current = it->second.first;
        QuestObjective line;
        line.text = questPlayersKilledLine(current, q.playersSlain, interfaceString);
        line.type = "player";
        line.finished = current >= q.playersSlain;
        out.push_back(std::move(line));
    } else if (q.repObjectiveFaction != 0) {
        const int32_t have = gh.getFactionStanding(q.repObjectiveFaction);
        auto label = [](int32_t value) {
            const int id = reputationStandingFor(value).id;
            const std::string key = "FACTION_STANDING_LABEL" + std::to_string(id);
            return interfaceString(key.c_str(), reputationStandingFor(value).name);
        };
        QuestObjective line;
        line.text = questFactionLine(gh.getFactionNamePublic(q.repObjectiveFaction), label(have),
                                     label(q.repObjectiveValue), interfaceString);
        line.type = "reputation";
        line.finished = have >= q.repObjectiveValue;
        out.push_back(std::move(line));
    } else if (out.empty() && questMet(gh, q, true)) {
        // The last: met with nothing to list, the sentence.
        QuestObjective line;
        line.text = ui::chat_utils::replaceGenderPlaceholders(q.objectives, gh);
        line.type = "log";
        line.finished = true;
        out.push_back(std::move(line));
    }
    return out;
}

std::vector<std::string> questTooltipRequirementLines(GameHandler& gh,
                                                      const GameHandler::QuestLogEntry& quest,
                                                      bool completeInLog) {
    // The count first, then each line.
    QuestTooltipLookup look;
    look.targetName = [&gh](int32_t id) { return targetName(gh, id); };
    look.itemName = [&gh](uint32_t id) {
        const auto* info = gh.getItemInfo(id);
        if (info && !info->name.empty()) return info->name;
        gh.queryItemInfo(id, 0);
        return std::string();
    };
    look.carried = [&gh](uint32_t id) { return static_cast<uint32_t>(gh.countItemInBags(id)); };
    look.factionName = [&gh](uint32_t id) { return gh.getFactionNamePublic(id); };
    look.standingLabel = [](int32_t value) {
        const auto standing = reputationStandingFor(value);
        const std::string key = "FACTION_STANDING_LABEL" + std::to_string(standing.id);
        return interfaceString(key.c_str(), standing.name);
    };
    look.text = interfaceString;
    std::vector<std::string> out;
    const int count = questTooltipRequirementCount(quest, completeInLog);
    for (int i = 0; i < count; ++i) {
        std::string line = questTooltipRequirementLine(quest, i, completeInLog, look);
        if (!line.empty()) out.push_back(std::move(line));
    }
    return out;
}

}  // namespace game
}  // namespace wowee
