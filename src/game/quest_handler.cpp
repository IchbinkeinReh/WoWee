#include "game/gossip_quest_status.hpp"
#include <chrono>
#include "ui/framexml_takeover.hpp"
#include "game/item_text.hpp"
#include "game/quest_handler.hpp"
#include "game/chat_handler.hpp"
#include "game/text_tokens.hpp"
#include "game/quest_query_layout.hpp"
#include "game/game_handler.hpp"
#include "game/game_utils.hpp"
#include "game/entity.hpp"
#include "game/update_field_table.hpp"
#include "game/quest_progress.hpp"
#include "game/quest_rewards.hpp"
#include "game/npc_text.hpp"
#include <random>
#include "game/packet_parsers.hpp"
#include "network/world_socket.hpp"
#include "network/wire_format.hpp"
#include "rendering/renderer.hpp"
#include "audio/audio_coordinator.hpp"
#include "audio/ui_sound_manager.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_layout.hpp"
#include "pipeline/dbc_loader.hpp"
#include "core/application.hpp"
#include "core/logger.hpp"
#include "game/interface_text.hpp"
#include "core/memory_estimate.hpp"
#include <algorithm>
#include <bit>
#include <cstring>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <limits>
#include <set>
#include <sstream>
#include <unordered_map>
#include <utility>

namespace wowee {
namespace game {

namespace {

/// A quest's EndText - the fourth string of SMSG_QUEST_QUERY_RESPONSE, which
/// the original keeps in its quest cache at +0x1a24 (where 0x007f70e0 reads it
/// in) - by quest id. It is what 0x006d8030 names an objective by when
/// SMSG_QUESTUPDATE_COMPLETE finishes it. Kept here because QuestLogEntry has
/// no field for it: completionText is a choice between it and the fifth.
std::unordered_map<uint32_t, std::string>& questEndTexts() {
    static std::unordered_map<uint32_t, std::string> texts;
    return texts;
}

/// NextQuestInChain of each quest the realm described (the quest cache's
/// +0x2c): a turn-in of one with a next quest leaves the quest frame up for
/// that quest's details (0x006d0e10 -> 0x0058ca70).
std::unordered_map<uint32_t, uint32_t>& questNextInChain() {
    static std::unordered_map<uint32_t, uint32_t> next;
    return next;
}

/// The on-screen line for one kill or use credit (questCreditLine): the slot's
/// text is that of the objective the entry is, a game object's with its high bit.
std::string questKillCreditText(const GameHandler& owner, const QuestHandler::QuestLogEntry& quest, uint32_t rawEntry,
                                uint32_t count, uint32_t required) {
    const bool isObject = (rawEntry & 0x80000000u) != 0;
    const uint32_t entry = rawEntry & 0x7FFFFFFFu;
    const int32_t wanted = isObject ? -static_cast<int32_t>(entry) : static_cast<int32_t>(entry);
    std::string objectiveText;
    for (size_t i = 0; i < quest.killObjectives.size() && objectiveText.empty(); ++i)
        if (quest.killObjectives[i].npcOrGoId == wanted) objectiveText = quest.objectiveTexts[i];
    std::string name;
    if (isObject) {
        if (const auto* info = owner.getCachedGameObjectInfo(entry)) name = info->name;
    } else {
        name = owner.getCachedCreatureName(entry);
    }
    return questCreditLine(objectiveText, name, isObject, count, required, &interfaceString);
}

/// The on-screen line SMSG_QUESTUPDATE_COMPLETE gives (0x006d8030, case
/// 0x198): the quest's EndText in ERR_QUEST_OBJECTIVE_COMPLETE_S, or
/// ERR_QUEST_UNKNOWN_COMPLETE where it has none.
std::string questObjectiveCompleteText(uint32_t questId) {
    const auto& texts = questEndTexts();
    auto it = texts.find(questId);
    if (it != texts.end() && !it->second.empty()) {
        return interfaceFormat("ERR_QUEST_OBJECTIVE_COMPLETE_S", "%s (Complete)", {it->second});
    }
    return interfaceString("ERR_QUEST_UNKNOWN_COMPLETE", "Objective Complete.");
}

/// A quest's title in one of the ERR_QUEST_* chat lines that name it.
std::string questTitleText(const char* key, const char* enUS, const std::string& title) {
    return interfaceFormat(key, enUS, {title});
}

}  // namespace

QuestGiverStatus QuestHandler::getQuestGiverStatus(uint64_t guid) const {
    auto it = npcQuestStatus_.find(guid);
    return (it != npcQuestStatus_.end()) ? it->second : QuestGiverStatus::NONE;
}

void QuestHandler::questItemAnswered(uint32_t itemId) {
    const bool window = questItemsAwaited_.erase(itemId) > 0;
    const bool log = logRewardItemsAwaited_.erase(itemId) > 0;
    if (!owner_.addonEventCallbackRef()) return;
    if (window) owner_.addonEventCallbackRef()("QUEST_ITEM_UPDATE", {});
    if (log) owner_.addonEventCallbackRef()("QUEST_LOG_UPDATE", {});
}

QuestLogRows<QuestHandler::QuestLogEntry> QuestHandler::questLogRows() const {
    const auto titleOf = [this](int32_t group) {
        if (group > 0) return owner_.getWhoAreaName(static_cast<uint32_t>(group));
        if (group < 0) return std::string(owner_.getQuestSortName(static_cast<uint32_t>(-group)));
        return std::string(kQuestLogNoHeader);
    };
    // A slot whose quest record has not come stays out (0x005e6940), so it is
    // never listed at the end under the no-header row.
    const auto listed = [this](const QuestLogEntry& q) { return questCacheRecord(q.questId) != nullptr; };
    return wowee::game::questLogRows(questLog_, collapsedQuestGroups_, titleOf,
                                     static_cast<int32_t>(owner_.getPlayerLevel()), listed);
}

void QuestHandler::selectQuestLogRow(int index) {
    const auto rows = questLogRows();
    if (index < 1 || static_cast<size_t>(index) > rows.rows.size()) {
        selectedQuestId_ = 0;
    } else if (const QuestLogEntry* q = rows.rows[static_cast<size_t>(index) - 1].quest) {
        selectedQuestId_ = q->questId;
    }
}

const QuestHandler::QuestLogEntry* QuestHandler::selectedQuest() const {
    if (selectedQuestId_ == 0) return nullptr;
    for (const QuestLogEntry& q : questLog_) {
        if (q.questId == selectedQuestId_) return &q;
    }
    return questCacheRecord(selectedQuestId_);
}

void QuestHandler::reconcileItemObjectivesFromInventory(
    const std::unordered_map<uint32_t, uint32_t>& carriedCounts) {
    bool changedAny = false;
    for (auto& quest : questLog_) {
        if (quest.complete) continue;
        for (const auto& obj : quest.itemObjectives) {
            if (obj.itemId == 0 || obj.required == 0) continue;
            // Keep the derived required-count map in sync.
            quest.requiredItemCounts[obj.itemId] = obj.required;

            auto cit = carriedCounts.find(obj.itemId);
            const uint32_t held = (cit != carriedCounts.end()) ? cit->second : 0;
            const uint32_t newCount = std::min(held, obj.required);
            uint32_t& tracked = quest.itemCounts[obj.itemId];
            if (tracked == newCount) continue;

            tracked = newCount;
            changedAny = true;

            // Push the per-objective progress to the on-screen tracker.
            std::string itemLabel = "item #" + std::to_string(obj.itemId);
            if (const ItemQueryResponseData* info = owner_.getItemInfo(obj.itemId)) {
                if (!info->name.empty()) itemLabel = info->name;
            } else {
                // Name not cached yet - request it so the next refresh labels
                // the objective properly.
                owner_.queryItemInfo(obj.itemId, 0);
            }
            if (owner_.questProgressCallbackRef())
                owner_.questProgressCallbackRef()(quest.title, itemLabel, newCount, obj.required);
        }
    }

    // No QUEST_WATCH_UPDATE here: 12340 raises it for an item objective only
    // from the item push (0x006d7c30, see announceQuestItemPushed), not when
    // the bags' count changes otherwise - a login, a sale, a destroyed stack
    // auto-watched every such quest.
    if (changedAny && owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("QUEST_LOG_UPDATE", {});
        if (!isActiveExpansion("wotlk"))  // 3.3.5: the quest log fields' watcher alone (0x0060c280)
            owner_.addonEventCallbackRef()("UNIT_QUEST_LOG_CHANGED", {"player"});
    }
}

/// SMSG_ITEM_PUSH_RESULT's quest line (0x006d7de0 -> 0x006d7c30): the first
/// quest in the log asking for this item, while the count before the push was
/// short of the requirement, shows ERR_QUEST_ADD_ITEM_SII with the new count
/// held to it. The client registers no SMSG_QUESTUPDATE_ADD_ITEM handler; this
/// is where the line comes from.
void QuestHandler::announceQuestItemPushed(uint32_t itemId, uint32_t count,
                                           uint32_t totalCount, const std::string& itemName) {
    for (const auto& quest : questLog_) {
        // 0x006d7de0 passes over a failed quest (0x005dee60).
        if (quest.failed) continue;
        for (const auto& obj : quest.itemObjectives) {
            if (obj.itemId != itemId || obj.required == 0) continue;
            const int64_t before = int64_t(totalCount) - int64_t(count);
            if (before < int64_t(obj.required)) {
                if (!itemName.empty()) {
                    owner_.addUIInfoMessage(interfaceFormat("ERR_QUEST_ADD_ITEM_SII", "%1$s: %2$d/%3$d",
                        {itemName, std::to_string(std::min(totalCount, obj.required)),
                         std::to_string(obj.required)}));
                }
                // Then the quest's log index (0x005deeb0) as QUEST_WATCH_UPDATE
                // (event 0x1e5), which the interface auto-watches from.
                const int index = questLogIndexOf(quest.questId);
                if (index > 0 && owner_.addonEventCallbackRef())
                    owner_.addonEventCallbackRef()("QUEST_WATCH_UPDATE", {std::to_string(index)});
            }
            return;
        }
    }
}

/// Say that a quest moved, to everything that draws one.
///
/// The quest log this client keeps and the quest log the interface draws are
/// two different things, and only an event joins them. Marking a quest
/// complete and telling nobody is why an objective the server credited -
/// searching the Altar of Zul, and every other explore objective - appeared
/// only after a relog: the state was right the whole time, and nothing had
/// asked the tracker to look at it again.
///
/// The same three every other quest-progress path fires, by the same rules:
/// the watch update carries the quest's position in the log, because that is
/// what the interface auto-watches from.
/// `watchUpdate` false leaves QUEST_WATCH_UPDATE out: 12340 raises it (event
/// 0x1e5) only for a credit and for an objective completed with the quest's
/// EndText (0x006d8030 cases 0x46f, 0x198, 0x199; items 0x006d7c30) - not for
/// a failed or timed-out quest (0x196, 0x197), a completion without EndText,
/// nor a quest joining the log.
void QuestHandler::announceQuestLogChanged(uint32_t questId, bool watchUpdate) {
    if (!owner_.addonEventCallbackRef()) return;
    const int index = watchUpdate ? questLogIndexOf(questId) : 0;
    if (index > 0) {
        owner_.addonEventCallbackRef()("QUEST_WATCH_UPDATE", {std::to_string(index)});
    }
    owner_.addonEventCallbackRef()("QUEST_LOG_UPDATE", {});
    if (!isActiveExpansion("wotlk"))  // 3.3.5: the quest log fields' watcher alone (0x0060c280)
            owner_.addonEventCallbackRef()("UNIT_QUEST_LOG_CHANGED", {"player"});
}

int QuestHandler::dailyQuestsDone() const {
    const uint16_t first = fieldIndex(UF::PLAYER_FIELD_DAILY_QUESTS_1);
    const auto player = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
    if (first == 0xFFFF || !player) return 0;
    int done = 0;
    for (int i = 0; i < kDailyQuests; ++i)
        if (player->getField(static_cast<uint16_t>(first + i)) != 0) ++done;
    return done;
}

void QuestHandler::dailyQuestsChanged() {
    const auto left = dailyQuestLine_.changed(dailyQuestsDone());
    if (!left) return;
    owner_.addSystemChatMessage(
        *left == 0 ? interfaceString("NO_DAILY_QUESTS_REMAINING", "You cannot complete any more daily quests today.")
                   : interfaceFormat("DAILY_QUESTS_REMAINING", "You may complete %d more daily |4quest:quests; today.",
                                     {std::to_string(*left)}));
}

void QuestHandler::queryAllQuestGiverStatuses() {
    if (!owner_.getSocket() || wireOpcode(Opcode::CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY) == 0xFFFF) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY));
    owner_.getSocket()->send(packet);
}

void QuestHandler::questItemMoved(uint32_t itemEntry) {
    if (itemEntry == 0) return;
    for (const auto& q : questLog_) {
        if (q.questId == 0) continue;
        const bool wants = std::any_of(q.itemObjectives.begin(), q.itemObjectives.end(),
                                       [&](const QuestLogEntry::ItemObjective& o) { return o.itemId == itemEntry; });
        if (!wants) continue;
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("QUEST_LOG_UPDATE", {});
        // The status ask only with the player's object (0x004d4db0).
        if (owner_.getEntityManager().getEntity(owner_.getPlayerGuid())) queryAllQuestGiverStatuses();
        return;
    }
}

static bool isPlaceholderQuestTitle(const std::string& s) {
    return s.rfind("Quest #", 0) == 0;
}

// Expand WoW text tokens ($b line breaks etc.) in quest strings; titles are
// single-line so their line breaks collapse to spaces instead
static std::string normalizeQuestText(std::string s, bool singleLine) {
    s = normalizeWowTextTokens(std::move(s));
    if (singleLine) {
        std::string out;
        out.reserve(s.size());
        bool lastSpace = false;
        for (char ch : s) {
            if (ch == '\n' || ch == '\r' || ch == ' ') {
                if (!lastSpace && !out.empty()) out.push_back(' ');
                lastSpace = true;
            } else {
                out.push_back(ch);
                lastSpace = false;
            }
        }
        while (!out.empty() && out.back() == ' ') out.pop_back();
        s = std::move(out);
    }
    return s;
}

/// The quest's strings out of its query answer, with the log's line breaks in.
/// Where they are is the layout's; none is looked at to decide what it is.
static QuestQueryTexts questQueryTexts(const std::vector<uint8_t>& data, uint8_t questLogStride) {
    QuestQueryTexts texts = readQuestQueryTexts(data, questLogStride);
    texts.title = normalizeQuestText(std::move(texts.title), true);
    texts.objectives = normalizeQuestText(std::move(texts.objectives), false);
    texts.description = normalizeQuestText(std::move(texts.description), false);
    texts.endText = normalizeQuestText(std::move(texts.endText), true);
    texts.completedText = normalizeQuestText(std::move(texts.completedText), false);
    return texts;
}

struct QuestQueryObjectives {
    struct Kill {
        int32_t npcOrGoId;
        uint32_t required;
        /// The item that record hands over, and how many of it are wanted. The
        /// reference keeps the two as parallel four-dword arrays in its quest
        /// record (+0x1c74 and +0x1c84) and reads them as inventory: the
        /// special-item finder 0x005e0da0, the leaderboard's intermediate-item
        /// line 0x005e1460, and the item-drop pair 0x005e20a0.
        uint32_t sourceItem = 0;
        uint32_t sourceCount = 0;
    };
    struct Item { uint32_t itemId; uint32_t required; };
    std::array<Kill, 4> kills{};
    std::array<Item, 6> items{};
    /// ObjectiveText1-4, after the records: what the log names each kill or
    /// object slot by, where the quest gives one (the cache's +0x1c94).
    std::array<std::string, 4> texts{};
    bool valid = false;
};

// The objective records as SMSG_QUEST_QUERY_RESPONSE lays them out, every
// field a little-endian 32-bit word - so no padding, and a memcpy reads them
// on the little-endian hosts this builds for.
static_assert(std::endian::native == std::endian::little);

/// Wrath: one of the four creature/object records.
struct WotlkKillObjectiveRecord {
    uint32_t npcOrGoId;      ///< high bit set: a game object
    uint32_t required;
    uint32_t itemDrop;       ///< ItemDrop + its count: not inventory objectives
    uint32_t itemDropCount;
};
static_assert(sizeof(WotlkKillObjectiveRecord) == 16);

/// Wrath: one of the six required-item records, after the four above.
struct WotlkItemObjectiveRecord {
    uint32_t itemId;
    uint32_t required;
};
static_assert(sizeof(WotlkItemObjectiveRecord) == 8);

/// Classic/TBC: a creature/object and a required item, interleaved.
struct ClassicObjectiveRecord {
    uint32_t npcOrGoId;
    uint32_t killsRequired;
    uint32_t itemId;
    uint32_t itemsRequired;
};
static_assert(sizeof(ClassicObjectiveRecord) == 16);

/// The record at `pos`; the caller has checked that it fits.
template <class Record>
static Record objectiveRecordAt(const std::vector<uint8_t>& data, size_t pos) {
    Record record;
    std::memcpy(&record, &data[pos], sizeof(record));
    return record;
}

static int32_t decodeQuestNpcOrGo(uint32_t raw) {
    if ((raw & 0x80000000u) != 0)
        return -static_cast<int32_t>(raw & 0x7FFFFFFFu);
    return static_cast<int32_t>(raw);
}

static bool plausibleQuestObjective(int32_t id, uint32_t required) {
    const uint32_t magnitude = id < 0 ? static_cast<uint32_t>(-static_cast<int64_t>(id))
                                      : static_cast<uint32_t>(id);
    return magnitude <= 0x00FFFFFFu && required <= 0x0000FFFFu;
}

static QuestQueryObjectives tryParseQuestObjectivesAt(const std::vector<uint8_t>& data,
                                                       size_t startPos, int nStrings,
                                                       bool wotlkLayout) {
    QuestQueryObjectives out;
    size_t pos = startPos;

    for (int si = 0; si < nStrings; ++si) {
        while (pos < data.size() && data[pos] != 0) ++pos;
        if (pos >= data.size()) return out;
        ++pos;
    }

    if (wotlkLayout) {
        // Wrath: four {npc/go, count, sourceItem, sourceCount} records,
        // followed by six {requiredItem, count} records.
        for (int i = 0; i < 4; ++i) {
            if (pos + sizeof(WotlkKillObjectiveRecord) > data.size()) return out;
            const auto kill = objectiveRecordAt<WotlkKillObjectiveRecord>(data, pos);
            pos += sizeof(kill);
            out.kills[i].npcOrGoId = decodeQuestNpcOrGo(kill.npcOrGoId);
            out.kills[i].required  = kill.required;
            out.kills[i].sourceItem = kill.itemDrop;
            out.kills[i].sourceCount = kill.itemDropCount;
            if (!plausibleQuestObjective(out.kills[i].npcOrGoId, out.kills[i].required))
                return {};
        }
        for (int i = 0; i < 6; ++i) {
            if (pos + sizeof(WotlkItemObjectiveRecord) > data.size()) return out;
            const auto item = objectiveRecordAt<WotlkItemObjectiveRecord>(data, pos);
            pos += sizeof(item);
            out.items[i].itemId   = item.itemId;
            out.items[i].required = item.required;
            if (!plausibleQuestObjective(static_cast<int32_t>(out.items[i].itemId),
                                         out.items[i].required))
                return {};
        }
    } else {
        // Classic/TBC: four interleaved {npc/go, count, requiredItem, count} records.
        for (int i = 0; i < 4; ++i) {
            if (pos + sizeof(ClassicObjectiveRecord) > data.size()) return out;
            const auto record = objectiveRecordAt<ClassicObjectiveRecord>(data, pos);
            pos += sizeof(record);
            out.kills[i].npcOrGoId = decodeQuestNpcOrGo(record.npcOrGoId);
            out.kills[i].required  = record.killsRequired;
            out.items[i].itemId    = record.itemId;
            out.items[i].required  = record.itemsRequired;
            if (!plausibleQuestObjective(out.kills[i].npcOrGoId, out.kills[i].required) ||
                !plausibleQuestObjective(static_cast<int32_t>(out.items[i].itemId),
                                         out.items[i].required))
                return {};
        }
    }

    // ObjectiveText1-4, four strings after the records in every expansion's
    // layout. Missing ones are left empty rather than failing the parse.
    for (int i = 0; i < 4; ++i) {
        const size_t start = pos;
        while (pos < data.size() && data[pos] != 0) ++pos;
        if (pos >= data.size()) break;
        out.texts[i].assign(reinterpret_cast<const char*>(&data[start]), pos - start);
        ++pos;
    }

    out.valid = true;
    return out;
}

static QuestQueryObjectives extractQuestQueryObjectives(const std::vector<uint8_t>& data,
                                                         uint8_t questLogStride) {
    return tryParseQuestObjectivesAt(data, questQueryStringsOffset(questLogStride),
                                     questQueryStringCount(questLogStride), questLogStride >= 5);
}

// Quest log reward extraction lives in QuestQueryRewardsParser
// (world_packets_world.cpp) so the per-expansion offsets are unit-testable.

// ---------------------------------------------------------------------------
// Constructor
// ---------------------------------------------------------------------------

QuestHandler::QuestHandler(GameHandler& owner)
    : owner_(owner) {}

// ---------------------------------------------------------------------------
// Opcode registrations
// ---------------------------------------------------------------------------

void QuestHandler::registerOpcodes(DispatchTable& table) {

    // ---- SMSG_GOSSIP_MESSAGE ----
    table[Opcode::SMSG_GOSSIP_MESSAGE] = [this](network::Packet& packet) { handleGossipMessage(packet); };

    // ---- SMSG_QUESTGIVER_QUEST_LIST ----
    table[Opcode::SMSG_QUESTGIVER_QUEST_LIST] = [this](network::Packet& packet) { handleQuestgiverQuestList(packet); };

    // ---- SMSG_GOSSIP_COMPLETE ----
    table[Opcode::SMSG_GOSSIP_COMPLETE] = [this](network::Packet& packet) { handleGossipComplete(packet); };

    // ---- SMSG_NPC_TEXT_UPDATE ----
    table[Opcode::SMSG_NPC_TEXT_UPDATE] = [this](network::Packet& packet) { handleNpcTextUpdate(packet); };

    // ---- SMSG_GOSSIP_POI ----
    table[Opcode::SMSG_GOSSIP_POI] = [this](network::Packet& packet) {
        // The place comes as the wire has it; every reader of gossipPois_
        // takes it canonical, as the quest points beside it are.
        GossipPoiData read;
        if (!GossipPoiParser::parse(packet, read)) return;
        const float poiX = read.canonicalX;
        const float poiY = read.canonicalY;
        const uint32_t icon = read.icon;
        GossipPoi poi; poi.x = poiX; poi.y = poiY; poi.icon = icon; poi.data = read.importance;
        poi.name = std::move(read.name);
        poi.flags = read.flags;
        poi.receivedMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
        // One gossip point (0x0058a870 -> 0x007f4870 with slot 1): a new one
        // takes the place of the last, for 480 s.
        std::erase_if(gossipPois_, [](const GossipPoi& p) { return p.questObjectiveIndex == -2; });
        if (gossipPois_.size() >= 200) gossipPois_.erase(gossipPois_.begin());
        gossipPois_.push_back(std::move(poi));
        LOG_DEBUG("SMSG_GOSSIP_POI: x=", poiX, " y=", poiY, " icon=", icon);
        // 0x007f4870 then draws the map's areas again for its view
        // (0x00546310), which says WORLD_MAP_UPDATE.
        owner_.fireAddonEvent("WORLD_MAP_UPDATE", {});
    };

    // ---- SMSG_QUESTGIVER_QUEST_DETAILS ----
    table[Opcode::SMSG_QUESTGIVER_QUEST_DETAILS] = [this](network::Packet& packet) { handleQuestDetails(packet); };

    // ---- SMSG_QUESTLOG_FULL ----
    table[Opcode::SMSG_QUESTLOG_FULL] = [this](network::Packet& /*packet*/) {
        // ERR_QUEST_LOG_FULL on screen and nowhere else (0x006d7f10, case
        // 0x195). This was an English line of its own, in chat as well.
        owner_.addUIError(interfaceString("ERR_QUEST_LOG_FULL", "Your quest log is full."));
        owner_.playGameErrorSound("ERR_QUEST_LOG_FULL");
        // The refused accepts wait no more. Nothing to take out of the log:
        // an accept puts nothing there before its slot comes (T582).
        pendingQuestAcceptTimeouts_.clear();
        pendingQuestAcceptNpcGuids_.clear();
        pendingQuestAcceptTexts_.clear();
    };

    // ---- SMSG_QUESTGIVER_REQUEST_ITEMS ----
    table[Opcode::SMSG_QUESTGIVER_REQUEST_ITEMS] = [this](network::Packet& packet) { handleQuestRequestItems(packet); };

    // ---- SMSG_QUESTGIVER_OFFER_REWARD ----
    table[Opcode::SMSG_QUESTGIVER_OFFER_REWARD] = [this](network::Packet& packet) { handleQuestOfferReward(packet); };

    // ---- SMSG_QUEST_CONFIRM_ACCEPT ----
    table[Opcode::SMSG_QUEST_CONFIRM_ACCEPT] = [this](network::Packet& packet) { handleQuestConfirmAccept(packet); };

    // ---- SMSG_QUEST_POI_QUERY_RESPONSE ----
    table[Opcode::SMSG_QUEST_POI_QUERY_RESPONSE] = [this](network::Packet& packet) { handleQuestPoiQueryResponse(packet); };

    // ---- SMSG_QUESTGIVER_STATUS ----
    table[Opcode::SMSG_QUESTGIVER_STATUS] = [this](network::Packet& packet) {
        if (packet.hasRemaining(9)) {
            uint64_t npcGuid = packet.readUInt64();
            uint8_t status = owner_.getPacketParsers()->readQuestGiverStatus(packet);
            LOG_INFO("SMSG_QUESTGIVER_STATUS: npcGuid=0x", std::hex, npcGuid, std::dec,
                     " status=", static_cast<int>(status));
            // 0x006d11c0 -> 0x00744400: kept on the object, so only for one
            // in sight; one that comes into sight asks again, and its status
            // goes with it (entity_controller).
            if (owner_.getEntityManager().getEntity(npcGuid))
                npcQuestStatus_[npcGuid] = static_cast<QuestGiverStatus>(status);
        }
    };

    // ---- SMSG_QUESTGIVER_STATUS_MULTIPLE ----
    table[Opcode::SMSG_QUESTGIVER_STATUS_MULTIPLE] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(4)) return;
        uint32_t count = packet.readUInt32();
        for (uint32_t i = 0; i < count; ++i) {
            if (!packet.hasRemaining(9)) break;
            uint64_t npcGuid = packet.readUInt64();
            uint8_t status = owner_.getPacketParsers()->readQuestGiverStatus(packet);
            // 0x006d1230: each on its object in sight, as the single one.
            if (owner_.getEntityManager().getEntity(npcGuid))
                npcQuestStatus_[npcGuid] = static_cast<QuestGiverStatus>(status);
        }
    };

    // ---- SMSG_QUESTUPDATE_FAILED ----
    table[Opcode::SMSG_QUESTUPDATE_FAILED] = [this](network::Packet& packet) {
        if (packet.hasRemaining(4)) {
            uint32_t questId = packet.readUInt32();
            std::string questTitle;
            bool already = false;
            for (const auto& q : questLog_)
                if (q.questId == questId) { questTitle = q.title; already = q.failedInLog(); break; }
            // ERR_QUEST_FAILED_S with the title, in chat (0x006d8030, case
            // 0x196); nothing for a quest whose title is not known, nor for
            // one already failed - by its row's mark (0x005dee60) or its
            // slot's failed bit. This was English: '"X" failed!'.
            if (!questTitle.empty() && !already) {
                owner_.addSystemChatMessage(questTitleText("ERR_QUEST_FAILED_S", "%s failed.", questTitle));
                owner_.playGameErrorSound("ERR_QUEST_FAILED_S");
            }
            // Same omission as the complete handler had: a line of chat is not
            // a redraw, and a failed quest goes on looking fine in the log.
            announceQuestLogChanged(questId, false);
        }
    };

    // ---- SMSG_QUESTUPDATE_FAILEDTIMER ----
    table[Opcode::SMSG_QUESTUPDATE_FAILEDTIMER] = [this](network::Packet& packet) {
        if (packet.hasRemaining(4)) {
            uint32_t questId = packet.readUInt32();
            std::string questTitle;
            bool already = false;
            for (auto& q : questLog_) {
                if (q.questId != questId) continue;
                questTitle = q.title;
                already = q.failedInLog();
                // 0x005e5840: the row is marked failed unless it is complete,
                // and then every quest giver's status asked again (0x006d50c0).
                if (!q.complete) {
                    q.timerFailed = true;
                    queryAllQuestGiverStatuses();
                }
                break;
            }
            // The same ERR_QUEST_FAILED_S as a failed quest: case 0x197 of
            // 0x006d8030 marks the row and falls into 0x196, which says
            // nothing of a quest that was failed before. This was English:
            // '"X" has timed out.'.
            if (!questTitle.empty() && !already) {
                owner_.addSystemChatMessage(questTitleText("ERR_QUEST_FAILED_S", "%s failed.", questTitle));
                owner_.playGameErrorSound("ERR_QUEST_FAILED_S");
            }
            announceQuestLogChanged(questId, false);
        }
    };

    // ---- SMSG_QUESTGIVER_QUEST_FAILED ----
    table[Opcode::SMSG_QUESTGIVER_QUEST_FAILED] = [this](network::Packet& packet) {
        // uint32 questId + uint32 reason
        if (packet.hasRemaining(8)) {
            uint32_t questId = packet.readUInt32();
            uint32_t reason = packet.readUInt32();
            std::string questTitle;
            for (const auto& q : questLog_)
                if (q.questId == questId && !q.title.empty()) { questTitle = q.title; break; }
            // As 0x006cda70 words it, by the inventory result the server
            // gives as the reason: a full bag (4, 0x10, 0x32) is
            // ERR_QUEST_FAILED_BAG_FULL_S in chat and ERR_INV_FULL on screen,
            // a duplicate (0x11) ERR_QUEST_FAILED_MAX_COUNT_S, the daily cap
            // (0x4a) ERR_QUEST_FAILED_TOO_MANY_DAILY_QUESTS_I with 25, and
            // anything else ERR_QUEST_FAILED_S. Nothing for a quest whose
            // title is not known. This printed its own English reasons.
            if (!questTitle.empty()) {
                if (reason == 0x4a) {
                    owner_.addSystemChatMessage(interfaceFormat("ERR_QUEST_FAILED_TOO_MANY_DAILY_QUESTS_I",
                        "You have already completed %d daily quests today", {"25"}));
                    owner_.playGameErrorSound("ERR_QUEST_FAILED_TOO_MANY_DAILY_QUESTS_I");
                } else if (reason == 4 || reason == 0x10 || reason == 0x32) {
                    owner_.addSystemChatMessage(questTitleText("ERR_QUEST_FAILED_BAG_FULL_S",
                                                               "%s failed: Inventory is full.", questTitle));
                    owner_.playGameErrorSound("ERR_QUEST_FAILED_BAG_FULL_S");
                    owner_.addUIError(interfaceString("ERR_INV_FULL", "Inventory is full."));
                    owner_.playGameErrorSound("ERR_INV_FULL");
                } else if (reason == 0x11) {
                    owner_.addSystemChatMessage(questTitleText("ERR_QUEST_FAILED_MAX_COUNT_S",
                                                               "%s failed: Duplicate item found.", questTitle));
                    owner_.playGameErrorSound("ERR_QUEST_FAILED_MAX_COUNT_S");
                } else {
                    owner_.addSystemChatMessage(questTitleText("ERR_QUEST_FAILED_S", "%s failed.", questTitle));
                    owner_.playGameErrorSound("ERR_QUEST_FAILED_S");
                }
            }
            // 0x006cda70 ends with 0x0058ca70(0, quest, 0): the quest frame
            // is let go (QUEST_FINISHED).
            endQuestFrameByRealm();
        }
    };

    // ---- SMSG_QUESTGIVER_QUEST_INVALID ----
    table[Opcode::SMSG_QUESTGIVER_QUEST_INVALID] = [this](network::Packet& packet) {
        if (packet.hasRemaining(4)) {
            uint32_t failReason = packet.readUInt32();
            const char* reasonStr = "Unknown";
            switch (failReason) {
                case 0: reasonStr = "Don't have quest"; break;
                case 1: reasonStr = "Quest level too low"; break;
                case 4: reasonStr = "Insufficient money"; break;
                case 5: reasonStr = "Inventory full"; break;
                case 13: reasonStr = "Already on that quest"; break;
                case 18: reasonStr = "Already completed quest"; break;
                case 19: reasonStr = "Can't take any more quests"; break;
            }
            LOG_WARNING("Quest invalid: reason=", failReason, " (", reasonStr, ")");
            if (!pendingQuestAcceptTimeouts_.empty()) {
                std::vector<uint32_t> pendingQuestIds;
                pendingQuestIds.reserve(pendingQuestAcceptTimeouts_.size());
                for (const auto& pending : pendingQuestAcceptTimeouts_) {
                    pendingQuestIds.push_back(pending.first);
                }
                for (uint32_t questId : pendingQuestIds) {
                    if (failReason == 13) {
                        std::string fallbackTitle = "Quest #" + std::to_string(questId);
                        std::string fallbackObjectives;
                        if (currentQuestDetails_.questId == questId) {
                            if (!currentQuestDetails_.title.empty()) fallbackTitle = currentQuestDetails_.title;
                            fallbackObjectives = currentQuestDetails_.objectives;
                        }
                        addQuestToLocalLogIfMissing(questId, fallbackTitle, fallbackObjectives);
                        triggerQuestAcceptResync(questId, "already-on-quest");
                    } else if (failReason == 18) {
                        triggerQuestAcceptResync(questId, "already-completed");
                    }
                    clearPendingQuestAccept(questId);
                }
            }
            // The reason in chat as 0x006cd7c0 picks it - every reason,
            // "already on" and "already done" included. This was English
            // ("Quest unavailable: ...") and left those two out.
            const char* key = "ERR_QUEST_NEED_PREREQS";
            const char* enUS = "You don't meet the requirements for that quest.";
            switch (failReason) {
                case 1:    key = "ERR_QUEST_FAILED_LOW_LEVEL"; enUS = "You are not high enough level for that quest."; break;
                case 6:    key = "ERR_QUEST_FAILED_WRONG_RACE"; enUS = "That quest is not available to your race."; break;
                case 7:    key = "ERR_QUEST_ALREADY_DONE"; enUS = "You have completed that quest."; break;
                case 0x0c: key = "ERR_QUEST_ONLY_ONE_TIMED"; enUS = "You can only be on one timed quest at a time."; break;
                case 0x0d:
                case 0x12: key = "ERR_QUEST_ALREADY_ON"; enUS = "You are already on that quest."; break;
                case 0x10: key = "ERR_QUEST_FAILED_EXPANSION"; enUS = "This quest requires an expansion enabled account."; break;
                case 0x15: key = "ERR_QUEST_FAILED_MISSING_ITEMS"; enUS = "You don't have the required items with you. Check storage."; break;
                case 0x17: key = "ERR_QUEST_FAILED_NOT_ENOUGH_MONEY"; enUS = "You don't have enough money for that quest."; break;
                case 0x1a: key = nullptr; break;
                case 0x1b: key = "ERR_QUEST_FAILED_CAIS"; enUS = "You cannot complete quests once you have reached tired time."; break;
                case 0x1d: key = "ERR_QUEST_ALREADY_DONE_DAILY"; enUS = "You have completed that daily quest today."; break;
                default: break;
            }
            owner_.addSystemChatMessage(key
                ? interfaceString(key, enUS)
                : interfaceFormat("ERR_QUEST_FAILED_TOO_MANY_DAILY_QUESTS_I",
                                  "You have already completed %d daily quests today", {"25"}));
            owner_.playGameErrorSound(key ? key : "ERR_QUEST_FAILED_TOO_MANY_DAILY_QUESTS_I");
            // 0x006cd7c0 ends with 0x0058ca70(0, 0, 0): the quest frame is let
            // go. This left it up with an empty page and dead buttons.
            endQuestFrameByRealm();
        }
    };

    // ---- SMSG_QUESTGIVER_QUEST_COMPLETE ----
    table[Opcode::SMSG_QUESTGIVER_QUEST_COMPLETE] = [this](network::Packet& packet) {
        if (packet.hasRemaining(4)) {
            uint32_t questId = packet.readUInt32();
            LOG_INFO("Quest completed: questId=", questId);
            if (pendingTurnInQuestId_ == questId) {
                pendingTurnInQuestId_ = 0;
            }
            // 0x006d1110 reads the id, then the experience, money, honour,
            // talent and arena points the WotLK packet carries, and asks the
            // quest cache (0x0067de90) with 0x006d0e10 to call back: at once
            // for a quest it holds, else once the query answers - and nothing
            // at all when it answers without a record.
            TurnIn turnIn;
            if (!isClassicLikeExpansion() && !isActiveExpansion("tbc") && packet.hasRemaining(8)) {
                turnIn.rewards = true;
                turnIn.xp = packet.readUInt32();
                turnIn.money = packet.readUInt32();
                if (packet.hasRemaining(12)) {
                    turnIn.extra = true;
                    turnIn.honor = static_cast<int32_t>(packet.readUInt32());
                    turnIn.talents = static_cast<int32_t>(packet.readUInt32());
                    turnIn.arena = static_cast<int32_t>(packet.readUInt32());
                }
            }
            turnIn.chosenItemId = chosenRewardItemId_;
            chosenRewardItemId_ = 0;
            if (questCacheRecord(questId)) {
                announceTurnIn(questId, turnIn);
            } else {
                pendingTurnIns_[questId] = turnIn;
                requestQuestQuery(questId, false);
            }
            for (auto it = questLog_.begin(); it != questLog_.end(); ++it) {
                if (it->questId == questId) {
                    // Fire toast callback before erasing
                    if (owner_.questCompleteCallbackRef()) {
                        owner_.questCompleteCallbackRef()(questId, it->title);
                    }
                    questLog_.erase(it);
                    owner_.setQuestTracked(questId, false);
                    LOG_INFO("  Removed quest ", questId, " from quest log");
                    // QUEST_FINISHED (289), no arguments - "QUEST_TURNED_IN" is
                    // not a name this client has, and the questId it carried
                    // went to nobody. QuestFrame_OnEvent answers the real name
                    // by hiding the quest frame (questframe.lua:13, :18), which
                    // is the whole of what this announces; the client raises it
                    // at 00580000.c:9690 and :9816, as the turn-in state is
                    // cleared once the quest is out of the log.
                    break;
                }
            }
        }
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("QUEST_LOG_UPDATE", {});
            if (!isActiveExpansion("wotlk"))  // 3.3.5: the quest log fields' watcher alone (0x0060c280)
            owner_.addonEventCallbackRef()("UNIT_QUEST_LOG_CHANGED", {"player"});
        }
    };

    // ---- SMSG_QUESTUPDATE_ADD_KILL ----
    table[Opcode::SMSG_QUESTUPDATE_ADD_KILL] = [this](network::Packet& packet) {
        size_t rem = packet.getRemainingSize();
        if (rem >= 12) {
            uint32_t questId = packet.readUInt32();
            clearPendingQuestAccept(questId);
            const uint32_t rawEntry = packet.readUInt32();
            uint32_t entry = normalizeQuestObjectiveEntry(rawEntry);
            uint32_t count = packet.readUInt32();
            uint32_t reqCount = 0;
            if (packet.hasRemaining(4)) {
                reqCount = packet.readUInt32();
            }

            LOG_INFO("Quest kill update: questId=", questId, " entry=", entry,
                     " count=", count, "/", reqCount);

            for (auto& quest : questLog_) {
                if (quest.questId == questId) {
                    if (reqCount == 0) {
                        auto it = quest.killCounts.find(entry);
                        if (it != quest.killCounts.end()) reqCount = it->second.second;
                    }
                    // Fall back to killObjectives (parsed from SMSG_QUEST_QUERY_RESPONSE).
                    if (reqCount == 0) {
                        for (const auto& obj : quest.killObjectives) {
                            if (obj.npcOrGoId == 0 || obj.required == 0) continue;
                            uint32_t objEntry = static_cast<uint32_t>(
                                obj.npcOrGoId > 0 ? obj.npcOrGoId : -obj.npcOrGoId);
                            if (objEntry == entry) {
                                reqCount = obj.required;
                                break;
                            }
                        }
                    }
                    // Some quests (e.g. escort/event quests) report kill credit updates without
                    // a corresponding objective count in SMSG_QUEST_QUERY_RESPONSE. Fall back to
                    // current count so the progress display shows "N/N" instead of "N/0".
                    if (reqCount == 0) reqCount = count;
                    count = std::min(count, reqCount);
                    quest.killCounts[entry] = {count, reqCount};

                    std::string creatureName = owner_.getCachedCreatureName(entry);
                    // On screen in yellow, as UI_INFO_MESSAGE (0x006d8030,
                    // case 0x199). This was an English chat line, "Title:
                    // Name 3/10".
                    // Nothing for one that has failed (0x005dee60).
                    if (quest.failed) break;
                    const std::string progressMsg = questKillCreditText(owner_, quest, rawEntry, count, reqCount);
                    if (!progressMsg.empty()) owner_.addUIInfoMessage(progressMsg);

                    if (owner_.questProgressCallbackRef()) {
                        owner_.questProgressCallbackRef()(quest.title, creatureName, count, reqCount);
                    }
                    if (owner_.addonEventCallbackRef()) {
                        // The log index, headers counted, not the quest id:
                        // QuestLog_OnEvent hands arg1 straight to
                        // GetNumQuestLeaderBoards and AddQuestWatch.
                        owner_.addonEventCallbackRef()("QUEST_WATCH_UPDATE",
                            {std::to_string(questLogIndexOf(questId))});
                        owner_.addonEventCallbackRef()("QUEST_LOG_UPDATE", {});
                        if (!isActiveExpansion("wotlk"))  // 3.3.5: the quest log fields' watcher alone (0x0060c280)
            owner_.addonEventCallbackRef()("UNIT_QUEST_LOG_CHANGED", {"player"});
                    }

                    LOG_INFO("Updated kill count for quest ", questId, ": ",
                             count, "/", reqCount);
                    break;
                }
            }
        } else if (rem >= 4) {
            // Swapped mapping fallback: treat as QUESTUPDATE_COMPLETE packet.
            uint32_t questId = packet.readUInt32();
            clearPendingQuestAccept(questId);
            LOG_INFO("Quest objectives completed (compat via ADD_KILL): questId=", questId);
            for (auto& quest : questLog_) {
                if (quest.questId == questId) {
                    quest.complete = true;
                    // As SMSG_QUESTUPDATE_COMPLETE words it, below.
                    owner_.addUIInfoMessage(questObjectiveCompleteText(questId));
                    break;
                }
            }
        }
    };

    // ---- SMSG_QUESTUPDATE_COMPLETE ----
    table[Opcode::SMSG_QUESTUPDATE_COMPLETE] = [this](network::Packet& packet) {
        size_t rem = packet.getRemainingSize();
        if (rem >= 12) {
            uint32_t questId = packet.readUInt32();
            clearPendingQuestAccept(questId);
            const uint32_t rawEntry = packet.readUInt32();
            uint32_t entry = normalizeQuestObjectiveEntry(rawEntry);
            uint32_t count = packet.readUInt32();
            uint32_t reqCount = 0;
            if (packet.hasRemaining(4)) reqCount = packet.readUInt32();
            if (reqCount == 0) reqCount = count;
            count = std::min(count, reqCount);
            LOG_INFO("Quest kill update (compat via COMPLETE): questId=", questId,
                     " entry=", entry, " count=", count, "/", reqCount);
            for (auto& quest : questLog_) {
                if (quest.questId == questId) {
                    quest.killCounts[entry] = {count, reqCount};
                    // A kill credit by its layout, so worded as one (see
                    // SMSG_QUESTUPDATE_ADD_KILL). This was "Title: 3/10" in
                    // chat.
                    const std::string progressMsg = questKillCreditText(owner_, quest, rawEntry, count, reqCount);
                    if (!progressMsg.empty()) owner_.addUIInfoMessage(progressMsg);
                    announceQuestLogChanged(questId);
                    break;
                }
            }
        } else if (rem >= 4) {
            uint32_t questId = packet.readUInt32();
            clearPendingQuestAccept(questId);
            // Visible at the default log level. This is the answer to "I did
            // the thing and nothing happened": it separates a server that
            // never credited from a server that did and an interface that did
            // not show it, and there is no other way to tell those apart from
            // outside. One line per objective completed, which is rare.
            LOG_WARNING("Quest objectives completed: questId=", questId);

            for (auto& quest : questLog_) {
                if (quest.questId == questId) {
                    quest.complete = true;
                    // ERR_QUEST_OBJECTIVE_COMPLETE_S with the quest's EndText,
                    // or ERR_QUEST_UNKNOWN_COMPLETE, on screen in yellow
                    // (0x006d8030, case 0x198). This was "Quest Complete:
                    // Title" in chat.
                    // Nothing on screen for a failed one (case 0x198 asks the
                    // log slot's failed bit first).
                    if (!quest.failed) owner_.addUIInfoMessage(questObjectiveCompleteText(questId));
                    LOG_INFO("Marked quest ", questId, " as complete");
                    // The watch update only with the EndText line.
                    const auto end = questEndTexts().find(questId);
                    announceQuestLogChanged(questId, !quest.failed && end != questEndTexts().end() &&
                                                         !end->second.empty());
                    break;
                }
            }
        }
    };

    // ---- SMSG_QUEST_FORCE_REMOVE ----
    table[Opcode::SMSG_QUEST_FORCE_REMOVE] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(4)) {
            LOG_WARNING("SMSG_QUEST_FORCE_REMOVE too short");
            return;
        }
        // A quest the server dropped from the log (uint32 questId). Resting is
        // not read from here: it comes from PLAYER_FLAGS_RESTING.
        uint32_t questId = packet.readUInt32();
        clearPendingQuestAccept(questId);
        pendingQuestQueryIds_.erase(questId);
        if (questId == 0) {
            return;
        }

        // 0x006d8370 says ERR_QUEST_FORCE_REMOVED_S (0x2d1) with the title
        // the quest cache holds (0x0067de90, no callback: nothing for a quest
        // never queried) and does nothing else. The log row goes with the
        // realm's PLAYER_QUEST_LOG slot update (syncQuestLogMembershipFromSlots,
        // which also unwatches it and raises QUEST_LOG_UPDATE); the open quest
        // windows stay as they are. This dropped the row, closed the windows
        // and raised the log events itself.
        if (const QuestLogEntry* cached = questCacheRecord(questId); cached && !cached->title.empty()) {
            owner_.addSystemChatMessage(questTitleText("ERR_QUEST_FORCE_REMOVED_S",
                "The quest %s has been removed from your quest log", cached->title));
            owner_.playGameErrorSound("ERR_QUEST_FORCE_REMOVED_S");
        }
    };

    // ---- SMSG_QUEST_QUERY_RESPONSE ----
    table[Opcode::SMSG_QUEST_QUERY_RESPONSE] = [this](network::Packet& packet) {
        if (packet.getSize() < 8) {
            LOG_WARNING("SMSG_QUEST_QUERY_RESPONSE: packet too small (", packet.getSize(), " bytes)");
            return;
        }

        uint32_t questId = packet.readUInt32();
        packet.readUInt32(); // questMethod

        const uint8_t questLogStride = owner_.getPacketParsers()
                                           ? owner_.getPacketParsers()->questLogStride() : 5;

        // questLevel is the third field (after questId + questMethod) in every
        // expansion's SMSG_QUEST_QUERY_RESPONSE; -1 = player-scaling (WotLK)
        constexpr size_t kQuestLevelOffset = 8;
        int32_t questLevel = 0;
        if (packet.getData().size() >= kQuestLevelOffset + 4) {
            questLevel = static_cast<int32_t>(network::wire::loadLE32(packet.getData(), kQuestLevelOffset));
            if (questLevel < -1 || questLevel > 255) questLevel = 0; // sanity: wrong layout
        }

        // MinLevel, WotLK only: the dword after questLevel (0x005e49b0 reads it
        // at the cache record's +0xc).
        int32_t questMinLevel = 0;
        if (questLogStride >= 5 && packet.getData().size() >= 16)
            questMinLevel = static_cast<int32_t>(network::wire::loadLE32(packet.getData(), 12));

        // ZoneOrSort follows questLevel: offset 12 in Classic/TBC, 16 in WotLK
        // (which inserted MinLevel before it). >0 = AreaTable zone id, <0 =
        // QuestSort.dbc category. Used to group the quest log by zone.
        int32_t zoneOrSort = 0;
        {
            const size_t zosOffset = (questLogStride >= 5) ? 16 : 12;
            if (packet.getData().size() >= zosOffset + 4) {
                zoneOrSort = static_cast<int32_t>(network::wire::loadLE32(packet.getData(), zosOffset));
                if (zoneOrSort < -100000 || zoneOrSort > 100000) zoneOrSort = 0; // sanity
            }
        }

        // NextQuestInChain, the twelfth dword on WotLK (Quest::BuildQuestData,
        // quest_query_layout.hpp; the cache record's +0x2c).
        uint32_t nextQuestInChain = 0;
        if (questLogStride >= 5 && packet.getData().size() >= 12 * 4)
            nextQuestInChain = network::wire::loadLE32(packet.getData(), 11 * 4);
        const QuestQueryTexts texts = questQueryTexts(packet.getData(), questLogStride);
        const QuestQueryObjectives objs = extractQuestQueryObjectives(packet.getData(), questLogStride);
        // Named here because a blank log panel is either a short answer or an
        // empty string, and only this says which.
        LOG_DEBUG("Quest text parse: id=", questId, " stride=", static_cast<int>(questLogStride),
                  " valid=", texts.valid, " title=\"", texts.title, "\" objectives=",
                  texts.objectives.size(), "ch description=", texts.description.size(),
                  "ch objParse valid=", objs.valid);
        const QuestQueryRewardsData rwds = QuestQueryRewardsParser::parse(packet.getData(), questLogStride);
        // questcache.wdb (0x0067e0e0): the whole answer, its id first, as the
        // original's file holds it.
        if (texts.valid) owner_.keepWdbAnswer(WdbKind::Quest, packet, 0, packet.getSize(), questId, true);
        if (!texts.endText.empty()) questEndTexts()[questId] = texts.endText;
        questNextInChain()[questId] = nextQuestInChain;
        const auto put = [&](QuestLogEntry& q) {
            if (questLevel != 0) q.level = questLevel;
            q.minLevel = questMinLevel;
            if (zoneOrSort != 0) q.zoneOrSort = zoneOrSort;
            applyQuestQueryTexts(q, texts);
            if (objs.valid) {
                for (int i = 0; i < 4; ++i) {
                    q.killObjectives[i].npcOrGoId = objs.kills[i].npcOrGoId;
                    q.killObjectives[i].required  = objs.kills[i].required;
                    q.objectiveSourceItems[i] = objs.kills[i].sourceItem;
                    q.objectiveSourceCounts[i] = objs.kills[i].sourceCount;
                    q.objectiveTexts[i] = objs.texts[i];
                }
                for (int i = 0; i < 6; ++i) {
                    q.itemObjectives[i].itemId   = objs.items[i].itemId;
                    q.itemObjectives[i].required = objs.items[i].required;
                }
            }
            if (!rwds.valid) return;
            q.rewardMoney = rwds.rewardMoney;
            q.rewardMoneyMaxLevel = rwds.rewardMoneyMaxLevel;
            if (rwds.rewardSpellId != 0) q.rewardSpellId = rwds.rewardSpellId;
            if (rwds.rewardSpellCastId != 0) q.rewardSpellCastId = rwds.rewardSpellCastId;
            if (rwds.xpId != 0) q.rewardXPId = rwds.xpId;
            q.rewardHonor = rwds.rewardHonor;
            q.rewardHonorMultiplier = rwds.rewardHonorMultiplier;
            q.rewardTalents = rwds.bonusTalents;
            q.rewardArenaPoints = rwds.arenaPoints;
            if (rwds.rewardTitleId != 0) q.rewardTitleId = rwds.rewardTitleId;
            for (size_t i = 0; i < 5; ++i) {
                q.factionRewards[i].factionId = rwds.factionId[i];
                q.factionRewards[i].valueId   = rwds.factionValueId[i];
                q.factionRewards[i].override  = rwds.factionValueOverride[i];
            }
            q.reputationMask = rwds.reputationMask;
            q.sourceItemId = rwds.sourceItemId;
            q.questFlags = rwds.questFlags;
            q.playersSlain = rwds.playersSlain;
            q.repObjectiveFaction = rwds.repObjectiveFaction;
            q.repObjectiveFaction2 = rwds.repObjectiveFaction2;
            q.repObjectiveValue = rwds.repObjectiveValue;
            for (int i = 0; i < 4; ++i) {
                q.rewardItems[i].itemId = rwds.itemId[i];
                q.rewardItems[i].count  = (rwds.itemId[i] != 0) ? rwds.itemCount[i] : 0;
            }
            for (int i = 0; i < 6; ++i) {
                q.rewardChoiceItems[i].itemId = rwds.choiceItemId[i];
                q.rewardChoiceItems[i].count  = (rwds.choiceItemId[i] != 0) ? rwds.choiceItemCount[i] : 0;
            }
        };
        {
            // QuestInfo (+0x14, the sixth word in WotLK's layout).
            QueriedQuest& known = queriedQuests_[questId];
            if (questLogStride >= 5 && packet.getData().size() >= 24)
                known.type = network::wire::loadLE32(packet.getData(), 20);
            if (questLogStride >= 5 && packet.getData().size() >= 28)
                known.suggestedPlayers = network::wire::loadLE32(packet.getData(), 24);
            if (!texts.title.empty()) known.title = texts.title;
            // The cache record (0x0067de90): what a quest link's tooltip reads
            // (0x00622960) whether or not the quest is in the log, and what the
            // log's own is when the quest is taken again.
            known.record.questId = questId;
            put(known.record);
        }

        for (auto& q : questLog_) {
            if (q.questId != questId) continue;

            put(q);
            if (objs.valid) keepQuestProgressWithin(q);
            applyPackedKillCountsFromFields(q);
            queryQuestNames(q);

            // The response arrives a beat after the log panel already drew,
            // so the title, objectives and description it just filled in reach
            // a quest the detail pane rendered while they were still blank.
            // QuestLog_UpdateQuestDetails runs on QUEST_LOG_UPDATE for the
            // selected quest, so firing it here repaints the pane with the text
            // that just landed - without it a queried quest keeps its empty
            // description until the log is closed and reopened, which is the
            // "only after a relog" shape reported for the description panel.
            if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("QUEST_LOG_UPDATE", {});
            break;
        }
        // 0x005de8f0: one the rebuild waited for; the last of them runs it again.
        if (poiAwaitedQuests_.erase(questId) != 0 && poiAwaitedQuests_.empty() && questCacheRecord(questId))
            poiLogRebuildWanted_ = true;

        pendingQuestQueryIds_.erase(questId);
        // The quest cache's callbacks (0x0067de90): an open quest link's
        // tooltip is drawn again (0x0061de20).
        if (owner_.addonEventCallbackRef() && questCacheRecord(questId))
            owner_.addonEventCallbackRef()("WOWEE_QUEST_QUERY_RECEIVED", {std::to_string(questId)});
        // 0x006df2b0: the quest added before it was known, now that it is.
        if (pendingQuestAddedNotices_.erase(questId) != 0) announceQuestAdded(questId);
        // 0x006d0e10: a turn-in that waited for the quest, told now - or, the
        // query answered without a record, dropped unsaid.
        if (const auto waiting = pendingTurnIns_.find(questId); waiting != pendingTurnIns_.end()) {
            const TurnIn turnIn = waiting->second;
            pendingTurnIns_.erase(waiting);
            if (questCacheRecord(questId)) announceTurnIn(questId, turnIn);
        }
    };

    // ---- SMSG_QUESTUPDATE_ADD_PVP_KILL ----
    table[Opcode::SMSG_QUESTUPDATE_ADD_PVP_KILL] = [this](network::Packet& packet) {
        if (packet.hasRemaining(12)) {
            uint32_t questId = packet.readUInt32();
            uint32_t count   = packet.readUInt32();
            uint32_t reqCount = packet.readUInt32();

            constexpr uint32_t PVP_KILL_ENTRY = 0u;
            for (auto& quest : questLog_) {
                if (quest.questId != questId) continue;

                if (reqCount == 0) {
                    auto it = quest.killCounts.find(PVP_KILL_ENTRY);
                    if (it != quest.killCounts.end()) reqCount = it->second.second;
                }
                if (reqCount == 0) {
                    for (const auto& obj : quest.killObjectives) {
                        if (obj.npcOrGoId == 0 && obj.required > 0) {
                            reqCount = obj.required;
                            break;
                        }
                    }
                }
                if (reqCount == 0) reqCount = count;
                count = std::min(count, reqCount);
                quest.killCounts[PVP_KILL_ENTRY] = {count, reqCount};

                // ERR_QUEST_ADD_PLAYER_KILL_SII on screen in yellow, of the
                // number the quest asks for, and the watch frame's event
                // (0x006d8030, case 0x46f); nothing for one that has failed.
                if (quest.failed) break;
                if (quest.playersSlain != 0) reqCount = quest.playersSlain;
                owner_.addUIInfoMessage(interfaceFormat("ERR_QUEST_ADD_PLAYER_KILL_SII",
                    "Players slain: %d/%d", {std::to_string(count), std::to_string(reqCount)}));
                announceQuestLogChanged(questId);
                break;
            }
        }
    };

    // ---- Completed quests response (moved from GameHandler) ----
    // 0x005b5190: the list replaced by the one sent - a count and that many
    // quest ids - then QUEST_QUERY_COMPLETE (0x296).
    table[Opcode::SMSG_QUERY_QUESTS_COMPLETED_RESPONSE] = [this](network::Packet& packet) {
        if (packet.hasRemaining(4)) {
            uint32_t count = packet.readUInt32();
            if (count <= packet.getRemainingSize() / 4) {
                auto& completed = owner_.completedQuestsRef();
                completed.clear();
                for (uint32_t i = 0; i < count; ++i) completed.insert(packet.readUInt32());
                LOG_DEBUG("SMSG_QUERY_QUESTS_COMPLETED_RESPONSE: ", count, " completed quests");
                owner_.fireAddonEvent("QUEST_QUERY_COMPLETE", {});
            }
        }
        packet.skipAll();
    };
}

// ---------------------------------------------------------------------------
// Public API methods
// ---------------------------------------------------------------------------

void QuestHandler::selectGossipOption(uint32_t optionId, const std::string& code) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || !gossipWindowOpen_) return;
    LOG_INFO("selectGossipOption: optionId=", optionId,
             " npcGuid=0x", std::hex, currentGossip_.npcGuid, std::dec,
             " menuId=", currentGossip_.menuId,
             " numOptions=", currentGossip_.options.size());
    // The code goes on the wire only for an option the server flagged coded -
    // it reads the string conditionally, on GossipOptionCoded, so sending one
    // for an ordinary option leaves a trailing string it never consumes.
    auto packet = GossipSelectOptionPacket::build(currentGossip_.npcGuid,
                                                  currentGossip_.menuId, optionId, code);
    owner_.getSocket()->send(packet);

    // 0x0058af10 sends only this: the window the option leads to - a vendor,
    // a bank, a flight map, a battlemaster's list, a tabard designer, the
    // innkeeper's bind confirmation (SMSG_BINDER_CONFIRM) - is the server's
    // answer to it. Then the options and quests go (0x0058a7b0).
    currentGossip_.options.clear();
    currentGossip_.quests.clear();
    gossipTables_.options.clear();
    gossipTables_.quests.clear();
}

void QuestHandler::selectGossipQuest(uint32_t questId) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || !gossipWindowOpen_) return;

    const QuestLogEntry* activeQuest = nullptr;
    for (const auto& q : questLog_) {
        if (q.questId == questId) {
            activeQuest = &q;
            break;
        }
    }

    // Validate against server-auth quest slot fields
    auto questInServerLogSlots = [&](uint32_t qid) -> bool {
        if (qid == 0 || owner_.lastPlayerFieldsRef().empty()) return false;
        const uint16_t ufQuestStart = fieldIndex(UF::PLAYER_QUEST_LOG_START);
        const uint8_t qStride = owner_.getPacketParsers() ? owner_.getPacketParsers()->questLogStride() : 5;
        const uint16_t ufQuestEnd = ufQuestStart + 25 * qStride;
        for (const auto& [key, val] : owner_.lastPlayerFieldsRef()) {
            if (key < ufQuestStart || key >= ufQuestEnd) continue;
            if ((key - ufQuestStart) % qStride != 0) continue;
            if (val == qid) return true;
        }
        return false;
    };
    const bool questInServerLog = questInServerLogSlots(questId);
    if (questInServerLog && !activeQuest) {
        addQuestToLocalLogIfMissing(questId, "Quest #" + std::to_string(questId), "");
        requestQuestQuery(questId, false);
        for (const auto& q : questLog_) {
            if (q.questId == questId) {
                activeQuest = &q;
                break;
            }
        }
    }
    const bool activeQuestConfirmedByServer = questInServerLog;
    const bool shouldStartProgressFlow = activeQuestConfirmedByServer;
    if (shouldStartProgressFlow) {
        pendingTurnInQuestId_ = questId;
        auto packet = QuestgiverCompleteQuestPacket::build(currentGossip_.npcGuid, questId);
        owner_.getSocket()->send(packet);
    } else {
        pendingTurnInQuestId_ = 0;
        auto packet = owner_.getPacketParsers()
            ? owner_.getPacketParsers()->buildQueryQuestPacket(currentGossip_.npcGuid, questId)
            : QuestgiverQueryQuestPacket::build(currentGossip_.npcGuid, questId);
        owner_.getSocket()->send(packet);
    }

    gossipWindowOpen_ = false;
}

bool QuestHandler::requestQuestQuery(uint32_t questId, bool force) {
    if (questId == 0 || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return false;
    if (!force && pendingQuestQueryIds_.count(questId)) return false;

    // questcache.wdb: a quest kept from an earlier run answers it.
    if (owner_.answerFromWdb(WdbKind::Quest, questId)) {
        pendingQuestQueryIds_.insert(questId);
        return true;
    }
    network::Packet pkt(wireOpcode(Opcode::CMSG_QUEST_QUERY));
    pkt.writeUInt32(questId);
    owner_.getSocket()->send(pkt);
    pendingQuestQueryIds_.insert(questId);
    return true;
}

void QuestHandler::flushQuestPoiQueries() {
    if (!poiLogRebuildWanted_) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (!owner_.getPacketParsers() || owner_.getPacketParsers()->questLogStride() != 5) {
        poiLogRebuildWanted_ = false;
        return;
    }
    std::vector<uint32_t> inLog;
    for (const uint32_t id : slotQuestIds_)
        if (id != 0) inLog.push_back(id);
    if (inLog.empty())
        for (const auto& q : questLog_)
            if (q.questId != 0) inLog.push_back(q.questId);
    poiLogRebuildWanted_ = false;
    if (!poiAwaitedQuests_.empty()) return;
    std::vector<uint32_t> ask;
    // The walk marks a cached quest whose timer has run out (slot word 4),
    // where the server has not failed it (state 0x2) and the log does not
    // call it complete - silently, every giver asked again (0x005e6940 ->
    // 0x005e57e0 -> 0x006d50c0).
    const auto& fields = owner_.lastPlayerFieldsRef();
    const uint16_t ufQuestStart = fieldIndex(UF::PLAYER_QUEST_LOG_START);
    const auto now = static_cast<int64_t>(std::time(nullptr));
    const auto slotWord = [&](size_t slot, uint16_t word) -> uint32_t {
        if (ufQuestStart == 0xFFFF) return 0;
        const auto it = fields.find(static_cast<uint16_t>(ufQuestStart + slot * 5 + word));
        return it != fields.end() ? it->second : 0u;
    };
    for (const uint32_t id : inLog) {
        if (!questCacheRecord(id)) {
            // 0x0067de90 with 0x005de8f0 to call: a quest without a record
            // gets one waiting and is asked for (0x00668e50), one already
            // asked only gains the callback (T570: it was never asked, and
            // the set held every later rebuild back).
            poiAwaitedQuests_.insert(id);
            requestQuestQuery(id);
            continue;
        }
        for (size_t slot = 0; slot < slotQuestIds_.size(); ++slot) {
            if (slotQuestIds_[slot] != id) continue;
            const int64_t timer = slotWord(slot, 4);
            if (timer == 0 || timer > now || (slotWord(slot, 1) & 0x2u) != 0) break;
            for (auto& q : questLog_) {
                // The rebuild's rows are new, so a row marked before is
                // marked - and the givers asked - again.
                if (q.questId != id || q.complete) continue;
                q.timerFailed = true;
                queryAllQuestGiverStatuses();
            }
            break;
        }
        if (!questPoiIcons_.contains(static_cast<int32_t>(id)) &&
            std::find(ask.begin(), ask.end(), id) == ask.end())
            ask.push_back(id);
    }
    const uint16_t wire = wireOpcode(Opcode::CMSG_QUEST_POI_QUERY);
    if (wire != 0xFFFF && !ask.empty()) {
        if (ask.size() > 25) ask.resize(25);
        network::Packet pkt(wire);
        pkt.writeUInt32(static_cast<uint32_t>(ask.size()));
        for (const uint32_t id : ask) pkt.writeUInt32(id);
        owner_.getSocket()->send(pkt);
    }
    // The rebuild's end: the clock asked again once due (DAT_00c23af8).
    owner_.reAskServerTimeIfDue();
}

void QuestHandler::runQuestLogRebuild() {
    if (owner_.getPacketParsers() && owner_.getPacketParsers()->questLogStride() == 5) {
        poiLogRebuildWanted_ = true;
        flushQuestPoiQueries();
        return;
    }
    owner_.reAskServerTimeIfDue();
}

void QuestHandler::acceptQuest() {
    if (!questDetailsOpen_ || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    const uint32_t questId = currentQuestDetails_.questId;
    if (questId == 0) return;
    uint64_t npcGuid = currentQuestDetails_.npcGuid;
    if (pendingQuestAcceptTimeouts_.count(questId) != 0) {
        LOG_DEBUG("Ignoring duplicate quest accept while pending: questId=", questId);
        triggerQuestAcceptResync(questId, "duplicate-accept");
        dismissQuestDetails();
        return;
    }
    const bool inLocalLog = hasQuestInLog(questId);
    const int serverSlot = findQuestLogSlotIndexFromServer(questId);
    if (serverSlot >= 0) {
        LOG_INFO("Quest already in server quest log: questId=", questId,
                 " slot=", serverSlot, " inLocalLog=", inLocalLog);
        // Ensure it's in our local log even if server already has it
        addQuestToLocalLogIfMissing(questId, currentQuestDetails_.title, currentQuestDetails_.objectives);
        requestQuestQuery(questId, false);
        dismissQuestDetails();
        return;
    }
    if (inLocalLog) {
        LOG_WARNING("Quest accept local/server mismatch, allowing re-accept: questId=", questId);
        std::erase_if(questLog_, [&](const QuestLogEntry& q) { return q.questId == questId; });
    }

    // No check of the log's room here: AcceptQuest (0x0058cd20) always sends
    // the accept and lets the frame go (QUEST_FINISHED); a full log is the
    // realm's SMSG_QUESTLOG_FULL to say (ERR_QUEST_LOG_FULL, rolled back
    // there). Refused here, the detail frame stayed open with nothing sent.
    // 0x0058cd20 -> 0x006d4ca0: addressed to the details' second guid (the
    // one 0x0058c5a0 keeps at 0xc0d650, a sharer) where there is one, else
    // to the giver.
    const uint64_t acceptTo = currentQuestDetails_.informUnit != 0 ? currentQuestDetails_.informUnit : npcGuid;
    network::Packet packet = owner_.getPacketParsers()
        ? owner_.getPacketParsers()->buildAcceptQuestPacket(acceptTo, questId)
        : QuestgiverAcceptQuestPacket::build(acceptTo, questId);
    owner_.getSocket()->send(packet);
    pendingQuestAcceptTimeouts_[questId] = 5.0f;
    pendingQuestAcceptNpcGuids_[questId] = npcGuid;

    // Not into the log yet: 12340's log is the PLAYER_QUEST_LOG fields, so the
    // quest shows when its slot comes, in its place, and an accept the realm
    // refuses (a full log) never shows at all. An entry put in here showed a
    // 26th quest for a frame and sat at the end of the list until the slot
    // came (T582). The details' texts are kept for that moment.
    pendingQuestAcceptTexts_[questId] = {currentQuestDetails_.title, currentQuestDetails_.objectives};

    // No watch of its own: AcceptQuest (0x0058cd20 -> 0x006d4ca0) only sends.
    // The watch is FrameXML's - QuestLogFrame's QUEST_ACCEPTED handler calls
    // AddQuestWatch when AUTO_QUEST_WATCH is "1" (announceQuestAdded raises
    // the event once the quest is in the log).

    dismissQuestDetails();
}

void QuestHandler::dismissQuestDetails(bool announce) {
    questDetailsOpen_ = false;
    questPageLeft_ = false;
    questDetailsOpenTime_ = std::chrono::steady_clock::time_point{};
    currentQuestDetails_ = QuestDetailsData{};
    // The interface's quest frame opens on QUEST_DETAIL and closes on this and
    // nothing else, so an accept that only reset the state left FrameXML's
    // window open over the world while this client's own window - which reads
    // isQuestDetailsOpen directly - closed.
    //
    // Not when the interface is the one closing it. QuestFrame_OnHide calls
    // CloseQuest, and answering that with the event that hides QuestFrame is
    // an echo: the panel is told to close by its own closing. It is absorbed
    // today only because OnHide is deferred a frame, and it is the reason
    // OnHide cannot simply be made synchronous.
    if (announce) releaseQuestGiver();
}

void QuestHandler::releaseQuestGiver() {
    // 0x0058ca70(0, ...) and AcceptQuest (0x0058cd20): the giver let go, and
    // QUEST_FINISHED only when one was held - never for a page with none.
    if (std::exchange(questGiverHeld_, 0) == 0) return;
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("QUEST_FINISHED", {});
}

void QuestHandler::declineQuest(bool announce) {
    // Declining and dismissing leave the client in the same state and always
    // did, character for character.
    dismissQuestDetails(announce);
}

void QuestHandler::leaveQuestPage() {
    const bool details = questDetailsOpen_;
    if (!details && !questRequestItemsOpen_ && !questOfferRewardOpen_) return;
    if (questPageLeft_ || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    const uint64_t giver = details                 ? currentQuestDetails_.npcGuid
                           : questRequestItemsOpen_ ? currentQuestRequestItems_.npcGuid
                                                    : currentQuestOfferReward_.npcGuid;
    const auto close = [&] {
        if (questDetailsOpen_) dismissQuestDetails(true);
        else if (questRequestItemsOpen_) closeQuestRequestItems(true);
        else closeQuestOfferReward(true);
    };
    const auto object = owner_.getEntityManager().getEntity(giver);
    const bool unit = object && object->getType() == ObjectType::UNIT;
    const bool gossips = unit && (static_cast<const Unit&>(*object).getNpcFlags() & 0x1u) != 0;
    // 0x00c0d664: the page's own byte - details' activateAccept, progress'
    // closeOnCancel, reward's autoFinish. With it set the page is only closed
    // (a non-gossip giver or a game object is not asked again); the cores set
    // it on nearly every page, so declining at a giver without gossip closes.
    const bool pageCloses = details                 ? currentQuestDetails_.autoLaunched != 0
                            : questRequestItemsOpen_ ? currentQuestRequestItems_.closeOnCancel != 0
                                                     : currentQuestOfferReward_.autoFinish != 0;
    // An item or a player, a page that closes, or nothing that could be asked.
    if (!gossips && (!object || pageCloses || object->getType() == ObjectType::PLAYER ||
                     object->getType() == ObjectType::ITEM || object->getType() == ObjectType::CONTAINER ||
                     (details && currentQuestDetails_.informUnit != 0))) {
        // 0x0058ce00 -> 0x0058ca70(0, quest, 1): a player's quest is answered.
        tellQuestSharerDeclined();
        close();
        return;
    }
    if (unit) {
        owner_.getSocket()->send(gossips ? GossipHelloPacket::build(giver) : QuestgiverHelloPacket::build(giver));
    } else if (object->getType() == ObjectType::GAMEOBJECT) {
        owner_.interactWithGameObject(giver);
    } else {
        close();
        return;
    }
    questPageLeft_ = true;
}

void QuestHandler::closeLeftQuestPage() {
    if (!std::exchange(questPageLeft_, false)) return;
    if (questDetailsOpen_) dismissQuestDetails(true);
    if (questRequestItemsOpen_) closeQuestRequestItems(true);
    if (questOfferRewardOpen_) closeQuestOfferReward(true);
}

const GossipPoi* QuestHandler::gossipPoint() const {
    const uint64_t nowMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    for (auto it = gossipPois_.rbegin(); it != gossipPois_.rend(); ++it) {
        if (it->questObjectiveIndex != -2) continue;
        if (nowMs - it->receivedMs >= 480000u || it->receivedMs == gossipPointDropped_) return nullptr;
        return &*it;
    }
    return nullptr;
}

void QuestHandler::dropGossipPoint() {
    // Reached (within 10 yards): let go, and the map's areas drawn again
    // (0x007f5ba0 -> 0x00546310, WORLD_MAP_UPDATE).
    const GossipPoi* p = gossipPoint();
    if (!p) return;
    gossipPointDropped_ = p->receivedMs;
    owner_.fireAddonEvent("WORLD_MAP_UPDATE", {});
}

void QuestHandler::lapseGossipPoint() {
    const uint64_t nowMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    for (auto it = gossipPois_.rbegin(); it != gossipPois_.rend(); ++it) {
        if (it->questObjectiveIndex != -2) continue;
        if (it->receivedMs == gossipPointDropped_ || nowMs - it->receivedMs < 480000u) return;
        gossipPointDropped_ = it->receivedMs;
        owner_.fireAddonEvent("WORLD_MAP_UPDATE", {});
        return;
    }
}

void QuestHandler::closeGossip() {
    gossipWindowOpen_ = false;
    endGossip();
    currentGossip_ = GossipMessageData{};
    questGreeting_.clear();
}

void QuestHandler::closeQuestGreeting() {
    if (isQuestGreetingOpen()) {
        closeGossip();
        gossipIsQuestGreeting_ = false;
    }
    // Also a giver held with no page up - after GetQuestReward, until the
    // turn-in: CloseQuest (0x0058dd30) lets it go then too.
    releaseQuestGiver();
}

// 0x0058a550: GOSSIP_CLOSED (0x11c) where a gossip is let go, and not where
// none is held - the window closing on the event calls CloseGossip itself
// (GossipFrame_OnHide).
void QuestHandler::endGossip() {
    if (std::exchange(gossipHeld_, 0) == 0) return;
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("GOSSIP_CLOSED", {});
}

void QuestHandler::offerQuestFromItem(uint64_t itemGuid, uint32_t questId) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (itemGuid == 0 || questId == 0) {
        // Nothing said: there is no such line in the interface.
        return;
    }
    // Send CMSG_QUESTGIVER_QUERY_QUEST with the item GUID as the "questgiver."
    // The server responds with SMSG_QUESTGIVER_QUEST_DETAILS which handleQuestDetails()
    // picks up and opens the Accept/Decline dialog.
    auto queryPkt = owner_.getPacketParsers()
        ? owner_.getPacketParsers()->buildQueryQuestPacket(itemGuid, questId)
        : QuestgiverQueryQuestPacket::build(itemGuid, questId);
    owner_.getSocket()->send(queryPkt);
    LOG_INFO("offerQuestFromItem: itemGuid=0x", std::hex, itemGuid, std::dec,
             " questId=", questId);
}

void QuestHandler::completeQuest() {
    // 0x0058cf40: only from the progress page, and once (0xc0d6ac).
    if (!questRequestItemsOpen_ || questRewardRequested_ || owner_.getState() != WorldState::IN_WORLD ||
        !owner_.getSocket())
        return;
    pendingTurnInQuestId_ = currentQuestRequestItems_.questId;

    LOG_DEBUG("completeQuest: questId=", currentQuestRequestItems_.questId,
              " completable=", currentQuestRequestItems_.isCompletable());

    // CompleteQuest on the progress page (0x0058cf40): tutorial 0x21, then
    // CMSG_QUESTGIVER_REQUEST_REWARD (0x006d4dd0). The reward page is the
    // server's answer to it.
    owner_.triggerTutorial(0x21);
    auto packet = QuestgiverRequestRewardPacket::build(
        currentQuestRequestItems_.npcGuid, currentQuestRequestItems_.questId);
    owner_.getSocket()->send(packet);
    // The page stays up with its data (title, items, links) until the
    // realm's answer replaces it or the frame closes (T384).
    questRewardRequested_ = true;
}

void QuestHandler::closeQuestRequestItems(bool announce) {
    questRequestItemsOpen_ = false;
    currentQuestRequestItems_ = QuestRequestItemsData{};
    // What closes the quest frame. It opens on QUEST_DETAIL, QUEST_PROGRESS or
    // QUEST_COMPLETE and hides on this, so without it the window would open and
    // stay open over whatever came next - unless the interface is the one
    // closing it, in which case see dismissQuestDetails.
    if (announce) releaseQuestGiver();
}

void QuestHandler::chooseQuestReward(uint32_t rewardIndex) {
    if (!questOfferRewardOpen_ || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    uint64_t npcGuid = currentQuestOfferReward_.npcGuid;
    LOG_INFO("Completing quest: questId=", currentQuestOfferReward_.questId,
             " npcGuid=", npcGuid, " rewardIndex=", rewardIndex);
    // GetQuestReward (0x0058cfa0): tutorial 0x21, then the choice.
    owner_.triggerTutorial(0x21);
    // The item chosen, kept for the turn-in's line (0xc0d66c).
    chosenRewardItemId_ = 0;
    for (const auto& r : currentQuestOfferReward_.choiceRewards)
        if (r.choiceSlot == rewardIndex) { chosenRewardItemId_ = r.itemId; break; }
    auto packet = QuestgiverChooseRewardPacket::build(
        npcGuid, currentQuestOfferReward_.questId, rewardIndex);
    owner_.getSocket()->send(packet);
    pendingTurnInQuestId_ = 0;
    // Not announced: GetQuestReward (0x0058cfa0) sends the choice, marks it
    // made (0xc0d6ac) and raises nothing. The realm's QUEST_COMPLETE closes
    // the frame (QUEST_FINISHED) - or, with a next quest in the chain, leaves
    // it up for that quest's details (0x006d0e10). Announced here as well,
    // QUEST_FINISHED came twice per turn-in and a chain's frame closed and
    // opened again between its quests.
    closeQuestOfferReward(false);
}

void QuestHandler::tellQuestSharerDeclined() {
    // 0x0058ca70 with its third argument set: where the quest page is a
    // player's (type mask 0x10), MSG_QUEST_PUSH_RESULT to the one who shared
    // it - else the player - with the quest and 3 (declined). Declining or
    // closing a shared quest told the sharer nothing.
    const bool details = questDetailsOpen_;
    if (!details && !questRequestItemsOpen_ && !questOfferRewardOpen_) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    const uint64_t giver = details                 ? currentQuestDetails_.npcGuid
                           : questRequestItemsOpen_ ? currentQuestRequestItems_.npcGuid
                                                    : currentQuestOfferReward_.npcGuid;
    const uint32_t questId = details                 ? currentQuestDetails_.questId
                             : questRequestItemsOpen_ ? currentQuestRequestItems_.questId
                                                      : currentQuestOfferReward_.questId;
    const auto object = giver ? owner_.getEntityManager().getEntity(giver) : nullptr;
    if (!object || object->getType() != ObjectType::PLAYER) return;
    const uint64_t sharer = details ? currentQuestDetails_.informUnit : 0;
    network::Packet packet(wireOpcode(Opcode::MSG_QUEST_PUSH_RESULT));
    packet.writeUInt64(sharer ? sharer : giver);
    packet.writeUInt32(questId);
    packet.writeUInt8(3);
    owner_.getSocket()->send(packet);
}

void QuestHandler::endQuestFrameByRealm() {
    // 0x0058ca70 with nothing to follow: only where the giver is held (a
    // page shown, the list, or a reward chosen and not yet turned in).
    if (questGiverHeld_ == 0) return;
    if (isQuestGreetingOpen()) {
        closeGossip();
        gossipIsQuestGreeting_ = false;
    }
    questDetailsOpen_ = false;
    questRequestItemsOpen_ = false;
    questOfferRewardOpen_ = false;
    pendingTurnInQuestId_ = 0;
    releaseQuestGiver();
}

void QuestHandler::closeQuestOfferReward(bool announce) {
    questOfferRewardOpen_ = false;
    currentQuestOfferReward_ = QuestOfferRewardData{};
    if (announce) releaseQuestGiver();
}

void QuestHandler::abandonQuest(uint32_t questId) {
    clearPendingQuestAccept(questId);
    int localIndex = -1;
    for (size_t i = 0; i < questLog_.size(); ++i) {
        if (questLog_[i].questId == questId) {
            localIndex = static_cast<int>(i);
            break;
        }
    }

    int slotIndex = findQuestLogSlotIndexFromServer(questId);
    if (slotIndex < 0 && localIndex >= 0) {
        slotIndex = localIndex;
        LOG_WARNING("Abandon quest using local slot fallback: questId=", questId, " slot=", slotIndex);
    }

    if (slotIndex >= 0 && slotIndex < 25) {
        if (owner_.getState() == WorldState::IN_WORLD && owner_.getSocket()) {
            network::Packet pkt(wireOpcode(Opcode::CMSG_QUESTLOG_REMOVE_QUEST));
            pkt.writeUInt8(static_cast<uint8_t>(slotIndex));
            owner_.getSocket()->send(pkt);
        }
    } else {
        LOG_WARNING("Abandon quest failed: no quest-log slot found for questId=", questId);
    }

    if (localIndex >= 0) {
        questLog_.erase(questLog_.begin() + static_cast<ptrdiff_t>(localIndex));
        // The same two as the force-removal packet above; no third name for a
        // quest that is gone.
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("QUEST_LOG_UPDATE", {});
            if (!isActiveExpansion("wotlk"))  // 3.3.5: the quest log fields' watcher alone (0x0060c280)
            owner_.addonEventCallbackRef()("UNIT_QUEST_LOG_CHANGED", {"player"});
        }
    }

    // Every giver's mark asked again at once (0x005e57e0 -> 0x006d50c0).
    queryAllQuestGiverStatuses();

    // Remove any quest POI minimap markers for this quest.
    gossipPois_.erase(
        std::remove_if(gossipPois_.begin(), gossipPois_.end(),
            [questId](const GossipPoi& p) { return isOfQuest(p, questId); }),
        gossipPois_.end());
}

void QuestHandler::shareQuestWithParty(uint32_t questId) {
    // Silent, as QuestLogPushQuest (0x005e4ed0) is: it sends or does nothing,
    // and what the player hears back is MSG_QUEST_PUSH_RESULT's
    // ERR_QUEST_PUSH_*_S. This printed English lines of its own - "Sharing
    // quest: X", "Quest shared.", and two refusals.
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (!owner_.isInGroup()) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_PUSHQUESTTOPARTY));
    pkt.writeUInt32(questId);
    owner_.getSocket()->send(pkt);
}

// ConfirmAcceptQuest (0x0058c910): CMSG_QUEST_CONFIRM_ACCEPT with the quest id
// the last SMSG_QUEST_CONFIRM_ACCEPT stored (0x00c0d6a8, 0 before any) - no
// test of a pending share (T511).
void QuestHandler::acceptSharedQuest() {
    if (!owner_.getSocket()) return;
    pendingSharedQuest_ = false;
    network::Packet pkt(wireOpcode(Opcode::CMSG_QUEST_CONFIRM_ACCEPT));
    pkt.writeUInt32(sharedQuestId_);
    owner_.getSocket()->send(pkt);
    // No watch of its own either (0x0058c910 only sends); FrameXML's
    // QUEST_ACCEPTED handler watches it when it reaches the log.
    // No line: ConfirmAcceptQuest (0x0058c910) only sends. The quest's own
    // ERR_QUEST_ACCEPTED_S comes when it reaches the log.
}

void QuestHandler::declineSharedQuest() {
    pendingSharedQuest_ = false;
    // No response packet needed - just dismiss the UI
}

// ---------------------------------------------------------------------------
// Internal helpers
// ---------------------------------------------------------------------------

int QuestHandler::maxQuestLogSlots() const {
    return isClassicLikeExpansion() ? 20 : 25;
}

const std::string& QuestHandler::getQuestSortName(uint32_t sortId) {
    static const std::string kEmpty;
    if (!questSortDbcLoaded_) {
        questSortDbcLoaded_ = true;
        auto* am = owner_.services().assetManager;
        if (am && am->isInitialized()) {
            auto dbc = am->loadDBC("QuestSort.dbc");
            // ID(0) + Name locstring whose English text sits at field 1
            if (dbc && dbc->isLoaded() && dbc->getFieldCount() >= 2) {
                for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                    uint32_t id = dbc->getUInt32(i, 0);
                    std::string name = dbc->getString(i, 1);
                    if (id != 0 && !name.empty())
                        questSortNames_[id] = std::move(name);
                }
                LOG_INFO("Loaded ", questSortNames_.size(), " quest sort names");
            }
        }
    }
    auto it = questSortNames_.find(sortId);
    return it != questSortNames_.end() ? it->second : kEmpty;
}

const std::string& QuestHandler::questTagName(uint32_t questId) {
    static const std::string kEmpty;
    const auto known = queriedQuests_.find(questId);
    if (known == queriedQuests_.end() || known->second.type == 0) return kEmpty;
    if (!questInfoDbcLoaded_) {
        questInfoDbcLoaded_ = true;
        auto* am = owner_.services().assetManager;
        if (am && am->isInitialized()) {
            // QuestInfo.dbc: ID, then the name's locstring.
            auto dbc = am->loadDBC("QuestInfo.dbc");
            if (dbc && dbc->isLoaded() && dbc->getFieldCount() >= 2) {
                for (uint32_t i = 0; i < dbc->getRecordCount(); ++i)
                    questInfoNames_[dbc->getUInt32(i, 0)] = dbc->getString(i, 1);
            }
        }
    }
    const auto it = questInfoNames_.find(known->second.type);
    return it != questInfoNames_.end() ? it->second : kEmpty;
}

uint32_t QuestHandler::getQuestRewardXP(int32_t level, uint32_t xpDifficulty) {
    // xpDifficulty is AzerothCore's RewardXPDifficulty, indexing the ten Exp
    // columns directly (Exp[d] = column d = row[d] here). Index 0's column is
    // zero at every level, and an unparsed layout leaves the index at 0 too, so
    // both correctly answer no reward XP. Valid difficulty indices are 0..9.
    if (level <= 0 || xpDifficulty > 9) return 0;
    if (!questXpDbcLoaded_) {
        questXpDbcLoaded_ = true;
        auto* am = owner_.services().assetManager;
        if (am && am->isInitialized()) {
            auto dbc = am->loadDBC("QuestXP.dbc");
            // Field 0 is the level; fields 1..10 are the ten difficulty columns.
            if (dbc && dbc->isLoaded() && dbc->getFieldCount() >= 11) {
                for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                    const int32_t lvl = static_cast<int32_t>(dbc->getUInt32(i, 0));
                    std::array<uint32_t, 10> row{};
                    for (uint32_t c = 0; c < 10; ++c) row[c] = dbc->getUInt32(i, c + 1);
                    questXpByLevel_[lvl] = row;
                }
                LOG_INFO("Loaded ", questXpByLevel_.size(), " quest XP levels");
            }
        }
    }
    auto it = questXpByLevel_.find(level);
    if (it == questXpByLevel_.end()) return 0;
    // The same column AzerothCore's Quest::XPValue reads: Exp[xpDifficulty].
    return it->second[xpDifficulty];
}

int32_t QuestHandler::getQuestRewardReputation(int32_t valueId, int32_t override) {
    // Returned in hundredths, the unit GetQuestLogRewardFactionInfo answers in
    // and questinfo.lua divides back down by 100. The override is already in
    // hundredths and wins when set - most WotLK quests use it. Otherwise the
    // dbc: row 1 for a gain, row 2 for a loss, column at the absolute value
    // index, a whole reputation scaled up to hundredths. Matches the display
    // value in Player::RewardReputation.
    if (override != 0) return override;
    if (valueId == 0) return 0;
    if (!questFactionRewDbcLoaded_) {
        questFactionRewDbcLoaded_ = true;
        auto* am = owner_.services().assetManager;
        if (am && am->isInitialized()) {
            auto dbc = am->loadDBC("QuestFactionReward.dbc");
            if (dbc && dbc->isLoaded() && dbc->getFieldCount() >= 11) {
                for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                    const int32_t id = static_cast<int32_t>(dbc->getUInt32(i, 0));
                    std::array<int32_t, 10> row{};
                    for (uint32_t c = 0; c < 10; ++c)
                        row[c] = static_cast<int32_t>(dbc->getUInt32(i, c + 1));
                    questFactionRew_[id] = row;
                }
            }
        }
    }
    const int32_t rowId = (valueId < 0) ? 2 : 1;
    const uint32_t field = static_cast<uint32_t>(std::abs(valueId));
    if (field > 9) return 0;
    auto it = questFactionRew_.find(rowId);
    if (it == questFactionRew_.end()) return 0;
    return it->second[field] * 100;
}

// The reputation lines of the reward panel, as 0x0058d050 works them out.
//
// Each of the five slots names a faction and a QuestFactionReward value index;
// the slot counts only when that index's entry is not zero, and its amount is
// then the override when one is set, else the entry in hundredths. 0x0058c790
// adds the line, clamped to a rank where a cap is given, and - unless the
// mask has the slot's bit - spills it over: to the faction's parent at its
// second rate and under its second cap, and to each of its children at the
// child's first rate and under the child's first cap, each of those spilling
// on in turn, never back to the faction it came from. A line that would leave
// the standing where it is, and any past the tenth, is not added. The standing
// the caps are weighed against is the player's whole one in reputation points,
// against bounds counted in hundredths - the client's own mix of units.
namespace {
struct FactionSpill { uint32_t parent = 0; float rate[2] = {0, 0}; int32_t cap[2] = {-1, -1}; };

const std::unordered_map<uint32_t, FactionSpill>& factionSpills(GameHandler& gh, std::vector<uint32_t>& order) {
    static std::unordered_map<uint32_t, FactionSpill> spills;
    static std::vector<uint32_t> rows;
    static bool loaded = false;
    if (!loaded) {
        auto* am = gh.services().assetManager;
        if (am && am->isInitialized()) {
            loaded = true;
            auto dbc = am->loadDBC("Faction.dbc");
            const auto* layouts = pipeline::getActiveDBCLayout();
            const auto* l = layouts ? layouts->getLayout("Faction") : nullptr;
            const uint32_t parentF = l ? l->tryField("ParentFactionID") : 0xFFFFFFFFu;
            if (dbc && dbc->isLoaded() && parentF != 0xFFFFFFFFu) {
                const uint32_t idF = (*l)["ID"];
                const uint32_t rate0 = l->tryField("ParentFactionMod0"), rate1 = l->tryField("ParentFactionMod1");
                const uint32_t cap0 = l->tryField("ParentFactionCap0"), cap1 = l->tryField("ParentFactionCap1");
                for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
                    FactionSpill f;
                    f.parent = dbc->getUInt32(i, parentF);
                    f.rate[0] = dbc->getFloat(i, rate0);
                    f.rate[1] = dbc->getFloat(i, rate1);
                    f.cap[0] = static_cast<int32_t>(dbc->getUInt32(i, cap0));
                    f.cap[1] = static_cast<int32_t>(dbc->getUInt32(i, cap1));
                    const uint32_t id = dbc->getUInt32(i, idF);
                    spills[id] = f;
                    rows.push_back(id);
                }
            }
        }
    }
    order = rows;
    return spills;
}

/// The lowest standing of each rank and the one past Exalted (0x00a2d2fc).
constexpr int32_t kRankFloor[9] = {-42000, -6000, -3000, 0, 3000, 9000, 21000, 42000, 43000};

void addRewardLine(const GameHandler& gh, const std::unordered_map<uint32_t, FactionSpill>& spills,
                   const std::vector<uint32_t>& order, uint32_t factionId, int32_t amount,
                   int32_t gainCap, int32_t lossCap, uint32_t from, bool noSpill,
                   std::vector<std::pair<uint32_t, int32_t>>& lines) {
    const auto it = spills.find(factionId);
    if (it == spills.end()) return;
    const int32_t standing = gh.getFactionStanding(factionId);
    int32_t after = standing + amount;
    if (amount < 1) {
        if (lossCap >= 0 && lossCap < 9) {
            const int32_t floor = kRankFloor[lossCap] * 100;
            if (after <= std::min(standing, floor)) {
                after = floor;
                if (standing < floor) return;
            }
        }
    } else if (gainCap >= 0 && gainCap < 8) {
        const int32_t ceiling = kRankFloor[gainCap + 1] * 100 - 100;
        if (std::max(standing, ceiling) <= after) {
            after = ceiling;
            if (ceiling < standing) return;
        }
    }
    if (after == standing || lines.size() >= 10) return;
    lines.emplace_back(factionId, amount);
    if (noSpill) return;
    const FactionSpill& f = it->second;
    if (f.parent != 0 && f.parent != from) {
        const auto up = static_cast<int32_t>(std::lrint(static_cast<float>(amount) * f.rate[1]));
        if (up != 0) addRewardLine(gh, spills, order, f.parent, up, f.cap[1], -1, factionId, false, lines);
    }
    // The children, last first, as 0x006f6020's list is walked.
    for (auto c = order.rbegin(); c != order.rend(); ++c) {
        const auto ci = spills.find(*c);
        if (ci == spills.end() || ci->second.parent != factionId || *c == from) continue;
        const auto down = static_cast<int32_t>(std::lrint(static_cast<float>(amount) * ci->second.rate[0]));
        if (down != 0) addRewardLine(gh, spills, order, *c, down, ci->second.cap[0], -1, factionId, false, lines);
    }
}
}  // namespace

void QuestHandler::processRewardFactions(const std::array<RewardFactionSlot, 5>& slots, uint32_t mask) {
    // 0x0058d050 empties the count and both arrays first.
    rewardFactionLines_.clear();
    std::vector<uint32_t> order;
    const auto& spills = factionSpills(owner_, order);
    for (size_t i = 0; i < slots.size(); ++i) {
        const auto& slot = slots[i];
        if (slot.factionId == 0 || std::abs(slot.valueId) >= 10) continue;
        const int32_t entry = getQuestRewardReputation(slot.valueId, 0);
        if (entry == 0) continue;
        const int32_t amount = slot.override != 0 ? slot.override : entry;
        addRewardLine(owner_, spills, order, slot.factionId, amount, -1, -1, 0,
                      (mask & (1u << i)) != 0, rewardFactionLines_);
    }
}

bool QuestHandler::hasQuestInLog(uint32_t questId) const {
    for (const auto& q : questLog_) {
        if (q.questId == questId) return true;
    }
    return false;
}

std::vector<std::pair<uint32_t, uint32_t>> QuestHandler::getQuestTimers() const {
    std::vector<std::pair<uint32_t, uint32_t>> timers;
    if (owner_.lastPlayerFieldsRef().empty()) return timers;

    const uint16_t ufQuestStart = fieldIndex(UF::PLAYER_QUEST_LOG_START);
    const uint8_t qStride = owner_.getPacketParsers() ? owner_.getPacketParsers()->questLogStride() : 5;
    if (qStride == 0) return timers;
    const auto now = static_cast<uint64_t>(std::time(nullptr));
    const uint16_t maxSlots = static_cast<uint16_t>(maxQuestLogSlots());

    // Walked in quest log order rather than slot order: the timer frame numbers
    // its rows the way the log lists the quests, and the two disagree once a
    // quest has been turned in and its slot reused.
    for (const auto& q : questLog_) {
        if (q.questId == 0) continue;
        for (uint16_t slot = 0; slot < maxSlots; ++slot) {
            const uint16_t idField = ufQuestStart + slot * qStride;
            auto idIt = owner_.lastPlayerFieldsRef().find(idField);
            if (idIt == owner_.lastPlayerFieldsRef().end() || idIt->second != q.questId) continue;

            // The expiry is the last field of the slot in every expansion:
            // Classic packs state and counts together and so uses three, TBC
            // four, WotLK five.
            const uint16_t timeField = static_cast<uint16_t>(idField + qStride - 1);
            auto tIt = owner_.lastPlayerFieldsRef().find(timeField);
            if (tIt == owner_.lastPlayerFieldsRef().end() || tIt->second == 0) break;
            // 0x005e4320, 0x005e6240: none of one that has failed, by the
            // slot's state bit or the row's own mark.
            if (q.failedInLog()) break;
            const auto expiry = static_cast<uint64_t>(tIt->second);
            // 0x005e6240 / 0x005e4fb0: the expiry less the time now less one,
            // and a timer that has run out (under zero) is not listed - it
            // was listed as zero, so the frame kept a row at 0:00.
            if (expiry <= now) break;
            timers.emplace_back(q.questId, static_cast<uint32_t>(expiry - now - 1));
            break;
        }
    }
    return timers;
}

void QuestHandler::expireQuestTimers() {
    const auto& fields = owner_.lastPlayerFieldsRef();
    if (fields.empty()) return;
    const uint16_t ufQuestStart = fieldIndex(UF::PLAYER_QUEST_LOG_START);
    const uint8_t qStride = owner_.getPacketParsers() ? owner_.getPacketParsers()->questLogStride() : 5;
    if (qStride == 0 || ufQuestStart == 0xFFFF) return;
    const auto now = static_cast<uint64_t>(std::time(nullptr));
    const uint16_t maxSlots = static_cast<uint16_t>(maxQuestLogSlots());
    bool marked = false;
    for (auto& q : questLog_) {
        if (q.questId == 0 || q.failedInLog()) continue;
        for (uint16_t slot = 0; slot < maxSlots; ++slot) {
            const uint16_t idField = ufQuestStart + slot * qStride;
            auto idIt = fields.find(idField);
            if (idIt == fields.end() || idIt->second != q.questId) continue;
            auto tIt = fields.find(static_cast<uint16_t>(idField + qStride - 1));
            // 0x005e6240: (expiry - now - 1) < 0, and 0x005e57e0 marks only a
            // quest 0x005e0ea0 does not call complete.
            if (tIt != fields.end() && tIt->second != 0 && static_cast<uint64_t>(tIt->second) <= now &&
                !q.complete) {
                q.timerFailed = true;
                marked = true;
                // 0x005e57e0 asks every quest giver's status again as it marks.
                queryAllQuestGiverStatuses();
                // ERR_QUEST_FAILED_S (0x94) with the quest's name from the
                // quest cache (0x0067de90); nothing while it is not known.
                if (!q.title.empty()) {
                    owner_.addSystemChatMessage(questTitleText("ERR_QUEST_FAILED_S", "%s failed.", q.title));
                    owner_.playGameErrorSound("ERR_QUEST_FAILED_S");
                }
            }
            break;
        }
    }
    // 0x00615020(0x125) once after the walk.
    if (marked && owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("QUEST_LOG_UPDATE", {});
}

std::optional<uint32_t> QuestHandler::questSlotTimeLeft(int slot) const {
    const auto& fields = owner_.lastPlayerFieldsRef();
    const uint8_t qStride = owner_.getPacketParsers() ? owner_.getPacketParsers()->questLogStride() : 5;
    if (slot < 0 || slot >= maxQuestLogSlots() || qStride < 3 || fields.empty()) return std::nullopt;
    const uint16_t idField = static_cast<uint16_t>(fieldIndex(UF::PLAYER_QUEST_LOG_START) + slot * qStride);
    const auto field = [&](uint16_t f) {
        const auto it = fields.find(f);
        return it != fields.end() ? it->second : 0u;
    };
    const uint32_t expiry = field(static_cast<uint16_t>(idField + qStride - 1));
    if (expiry == 0 || (field(static_cast<uint16_t>(idField + 1)) & 2u) != 0) return std::nullopt;
    const auto now = static_cast<int64_t>(std::time(nullptr));
    const int64_t left = static_cast<int64_t>(expiry) - now - 1;
    return static_cast<uint32_t>(left > 0 ? left : 0);
}

int QuestHandler::findQuestLogSlotIndexFromServer(uint32_t questId) const {
    if (questId == 0 || owner_.lastPlayerFieldsRef().empty()) return -1;
    const uint16_t ufQuestStart = fieldIndex(UF::PLAYER_QUEST_LOG_START);
    const uint8_t qStride = owner_.getPacketParsers() ? owner_.getPacketParsers()->questLogStride() : 5;
    const uint16_t maxSlots = static_cast<uint16_t>(maxQuestLogSlots());
    for (uint16_t slot = 0; slot < maxSlots; ++slot) {
        const uint16_t idField = ufQuestStart + slot * qStride;
        auto it = owner_.lastPlayerFieldsRef().find(idField);
        if (it != owner_.lastPlayerFieldsRef().end() && it->second == questId) {
            return static_cast<int>(slot);
        }
    }
    return -1;
}

void QuestHandler::keepQuestProgressWithin(QuestLogEntry& q) {
    // Progress of what is not an objective of the quest goes; that of what is
    // stays.
    std::unordered_set<uint32_t> kills;
    std::unordered_set<uint32_t> items;
    for (const auto& kill : q.killObjectives) {
        if (kill.npcOrGoId != 0 && kill.required != 0)
            kills.insert(static_cast<uint32_t>(std::abs(kill.npcOrGoId)));
    }
    for (const auto& item : q.itemObjectives) {
        if (item.itemId != 0 && item.required != 0) items.insert(item.itemId);
    }
    std::erase_if(q.killCounts, [&](const auto& value) { return kills.count(value.first) == 0; });
    std::erase_if(q.itemCounts, [&](const auto& value) { return items.count(value.first) == 0; });
    std::erase_if(q.requiredItemCounts, [&](const auto& value) { return items.count(value.first) == 0; });
}

void QuestHandler::queryQuestNames(const QuestLogEntry& q) {
    for (const auto& kill : q.killObjectives) {
        if (kill.npcOrGoId == 0 || kill.required == 0) continue;
        if (kill.npcOrGoId > 0) owner_.queryCreatureInfo(static_cast<uint32_t>(kill.npcOrGoId), 0);
        else owner_.queryGameObjectInfo(static_cast<uint32_t>(-kill.npcOrGoId), 0);
    }
    for (const auto& item : q.itemObjectives) {
        if (item.itemId != 0 && item.required != 0) owner_.queryItemInfo(item.itemId, 0);
    }
    // The watch frame needs its name and icon to draw a button.
    if (q.sourceItemId != 0) owner_.queryItemInfo(q.sourceItemId, 0);
    for (const auto& item : q.rewardItems) {
        if (item.itemId != 0) owner_.queryItemInfo(item.itemId, 0);
    }
    for (const auto& item : q.rewardChoiceItems) {
        if (item.itemId != 0) owner_.queryItemInfo(item.itemId, 0);
    }
}

void QuestHandler::addQuestToLocalLogIfMissing(uint32_t questId, const std::string& title, const std::string& objectives) {
    if (questId == 0 || hasQuestInLog(questId)) return;
    QuestLogEntry entry;
    // One known already is what its record says at once: the log reads the
    // cache (0x0067de90), and nothing is asked of the server again.
    const auto known = queriedQuests_.find(questId);
    const bool fromRecord = known != queriedQuests_.end() && known->second.record.questId == questId;
    if (fromRecord) entry = known->second.record;
    entry.questId = questId;
    if (!fromRecord || entry.title.empty()) {
        // An accepted quest whose slot has come: the details' texts it was
        // offered with, rather than a stand-in.
        const auto offered = pendingQuestAcceptTexts_.find(questId);
        const bool standIn = title.empty() || title == "Quest #" + std::to_string(questId);
        const bool useOffered = standIn && offered != pendingQuestAcceptTexts_.end() && !offered->second.first.empty();
        const std::string& useTitle = useOffered ? offered->second.first : title;
        const std::string& useObjectives = useOffered ? offered->second.second : objectives;
        entry.title = useTitle.empty() ? ("Quest #" + std::to_string(questId))
                                       : normalizeQuestText(useTitle, true);
        entry.objectives = normalizeQuestText(useObjectives, false);
    }
    if (fromRecord) {
        applyPackedKillCountsFromFields(entry);
        queryQuestNames(entry);
    }
    questLog_.push_back(std::move(entry));
    if (owner_.addonEventCallbackRef()) {
        // QUEST_ACCEPTED is announceQuestAdded's, with the log index.
        owner_.addonEventCallbackRef()("QUEST_LOG_UPDATE", {});
        if (!isActiveExpansion("wotlk"))  // 3.3.5: the quest log fields' watcher alone (0x0060c280)
            owner_.addonEventCallbackRef()("UNIT_QUEST_LOG_CHANGED", {"player"});
    }
}

bool QuestHandler::resyncQuestLogFromServerSlots(bool forceQueryMetadata) {
    if (owner_.lastPlayerFieldsRef().empty()) return false;

    const uint16_t ufQuestStart = fieldIndex(UF::PLAYER_QUEST_LOG_START);
    // Unmapped for this build's field table. applyQuestStateFromFields checks
    // this and this did not, so the slot arithmetic below ran from 0xFFFF and
    // every lookup missed - which reaches the same erase with an empty set.
    if (ufQuestStart == 0xFFFF) return false;
    const uint8_t qStride = owner_.getPacketParsers() ? owner_.getPacketParsers()->questLogStride() : 5;

    // Whether the quest area of the player's fields has arrived at all, which
    // is a different question from whether any player field has.
    //
    // This used to answer "done" on the first frame the field map was
    // non-empty, and the erase below then measured the local log against an
    // empty set and emptied it - a partial update block carrying a health or a
    // position change was enough. The resync runs once, so there was no second
    // chance: the quest log stayed empty for the session and the tracker with
    // it.
    //
    // Any key inside the quest slot range counts, including a zero one: a slot
    // written as zero is the server saying that slot is empty, which is real
    // information. Only the absence of every one of them means the block has
    // not come yet.
    const uint32_t questAreaEnd = static_cast<uint32_t>(ufQuestStart) + 25u * qStride;
    bool sawQuestArea = false;
    for (const auto& [key, value] : owner_.lastPlayerFieldsRef()) {
        (void)value;
        if (key >= ufQuestStart && key < questAreaEnd) { sawQuestArea = true; break; }
    }
    if (!sawQuestArea) return false;

    std::unordered_map<uint32_t, bool> serverQuestComplete;
    std::unordered_map<uint32_t, bool> serverQuestFailed;
    serverQuestComplete.reserve(25);
    serverQuestFailed.reserve(25);
    for (uint16_t slot = 0; slot < 25; ++slot) {
        const uint16_t idField    = ufQuestStart + slot * qStride;
        const uint16_t stateField = ufQuestStart + slot * qStride + 1;
        auto it = owner_.lastPlayerFieldsRef().find(idField);
        if (it == owner_.lastPlayerFieldsRef().end()) continue;
        uint32_t questId = it->second;
        if (questId == 0) continue;

        bool complete = false;
        bool failed = false;
        if (qStride >= 2) {
            auto stateIt = owner_.lastPlayerFieldsRef().find(stateField);
            if (stateIt != owner_.lastPlayerFieldsRef().end()) {
                complete = isQuestSlotComplete(qStride, stateIt->second);
                // The bit beside it, in the field already in hand.
                failed = isQuestSlotFailed(qStride, stateIt->second);
            }
        }
        serverQuestComplete[questId] = complete;
        serverQuestFailed[questId] = failed;
    }

    std::unordered_set<uint32_t> serverQuestIds;
    serverQuestIds.reserve(serverQuestComplete.size());
    for (const auto& [qid, _] : serverQuestComplete) serverQuestIds.insert(qid);

    const size_t localBefore = questLog_.size();
    std::erase_if(questLog_, [&](const QuestLogEntry& q) {
        return q.questId == 0 || serverQuestIds.count(q.questId) == 0;
    });
    const size_t removed = localBefore - questLog_.size();

    size_t added = 0;
    for (uint32_t questId : serverQuestIds) {
        if (hasQuestInLog(questId)) continue;
        addQuestToLocalLogIfMissing(questId, "Quest #" + std::to_string(questId), "");
        ++added;
    }

    size_t marked = 0;
    for (auto& quest : questLog_) {
        auto it = serverQuestComplete.find(quest.questId);
        if (it == serverQuestComplete.end()) continue;
        // Assigned, as the failed bit below: the slot is the server's answer,
        // and a quest stops being complete when it says so - a quest item
        // lost, or the quest dropped and taken again. Latched, the gossip and
        // greeting lists showed such a quest as ready to hand in.
        // (A layout with no state field says nothing either way. Absent from
        // the fields, the state is zero: the server sends no zero fields.)
        if (qStride >= 2 && it->second != quest.complete) {
            quest.complete = it->second;
            if (it->second) ++marked;
            LOG_DEBUG("Quest ", quest.questId, " complete=", it->second, " from update fields");
        }
        // Assigned rather than latched: a quest that stops being failed -
        // the server clears the bit when a timer is restarted - has to stop
        // reading as failed, and only the server knows when that happens.
        auto fit = serverQuestFailed.find(quest.questId);
        const bool nowFailed = (fit != serverQuestFailed.end()) && fit->second;
        if (nowFailed != quest.failed) {
            quest.failed = nowFailed;
            LOG_DEBUG("Quest ", quest.questId, " failed=", nowFailed,
                      " from update fields");
        }
    }

    if (forceQueryMetadata) {
        for (uint32_t questId : serverQuestIds) {
            requestQuestQuery(questId, false);
        }
    }

    LOG_INFO("Quest log resync from server slots: server=", serverQuestIds.size(),
             " localBefore=", localBefore, " removed=", removed, " added=", added,
             " markedComplete=", marked);
    return true;
}

void QuestHandler::applyQuestStateFromFields(const FlatFieldMap& fields) {
    const uint16_t ufQuestStart = fieldIndex(UF::PLAYER_QUEST_LOG_START);
    if (ufQuestStart == 0xFFFF) return;

    const uint8_t qStride = owner_.getPacketParsers() ? owner_.getPacketParsers()->questLogStride() : 5;

    if (qStride < 2) {
        syncQuestLogMembershipFromSlots(fields, ufQuestStart, qStride);
        return;
    }

    for (uint16_t slot = 0; slot < 25; ++slot) {
        const uint16_t idField    = ufQuestStart + slot * qStride;
        const uint16_t stateField = idField + 1;
        auto idIt = fields.find(idField);
        if (idIt == fields.end()) continue;
        uint32_t questId = idIt->second;
        if (questId == 0) continue;

        // In the log now, the accept is answered. Add quest to local log only
        // if we have a pending accept for it.
        //
        // Answered whether or not it is in the local log already, which it is:
        // accepting puts it there. Only where it was not did the slot's
        // arrival call the time-out off, so five seconds after every accept
        // the giver was asked for the quest again, and the server answered
        // that it had been begun.
        if (pendingQuestAcceptTimeouts_.count(questId) != 0) {
            if (!hasQuestInLog(questId)) {
                addQuestToLocalLogIfMissing(questId, "Quest #" + std::to_string(questId), "");
                requestQuestQuery(questId, false);
            }
            clearPendingQuestAccept(questId);
        }

        // VALUES updates are authoritative quest progress too. Some servers do
        // not emit (or clients may miss) a separate ADD_KILL notification for
        // every counter change, so refresh the tracker from the quest slot.
        for (auto& quest : questLog_) {
            if (quest.questId == questId) {
                applyPackedKillCountsFromFields(quest);
                break;
            }
        }

        auto stateIt = fields.find(stateField);
        if (stateIt == fields.end()) continue;
        // The slot's state says complete or not, whichever it is: not only
        // on the way to complete (see resyncQuestLogFromServerSlots).
        const bool serverComplete = isQuestSlotComplete(qStride, stateIt->second);
        for (auto& quest : questLog_) {
            if (quest.questId != questId) continue;
            quest.failed = isQuestSlotFailed(qStride, stateIt->second);
            // The log rebuild (0x005e6940) marks a row afresh from its timer:
            // a timer the server set again in the future is not run out.
            if (quest.timerFailed) {
                const auto tIt = fields.find(static_cast<uint16_t>(idField + qStride - 1));
                if (tIt != fields.end() && static_cast<int64_t>(tIt->second) > static_cast<int64_t>(std::time(nullptr)))
                    quest.timerFailed = false;
            }
            if (quest.complete != serverComplete) {
                quest.complete = serverComplete;
                LOG_INFO("Quest ", questId, " complete=", serverComplete,
                         " from VALUES update field state");
            }
            break;
        }
    }
    // After the slots' own pass, which takes a quest it was waiting to
    // accept into the log itself, and asks its giver again.
    syncQuestLogMembershipFromSlots(fields, ufQuestStart, qStride);
    // Last: what the interface asks for on it is the log as it is now.
    if (questSlotWatch_.update(fields, ufQuestStart, qStride) && owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("QUEST_LOG_UPDATE", {});
        if (!isActiveExpansion("wotlk"))  // 3.3.5: the quest log fields' watcher alone (0x0060c280)
            owner_.addonEventCallbackRef()("UNIT_QUEST_LOG_CHANGED", {"player"});
    }
}

void QuestHandler::syncQuestLogMembershipFromSlots(const FlatFieldMap& fields, uint16_t ufQuestStart,
                                                   uint8_t qStride) {
    // Which quests the slots hold. The client's quest log is these fields -
    // it reads the slots whenever it draws the log - so a quest the server
    // puts in a slot or takes out of one is in the log or out of it at once,
    // whatever did it: a quest-giver, a GM's .quest add or .quest remove, a
    // quest the server drops on its own. Here the log was built from the
    // slots once, at login, and otherwise only from the packets of an
    // accept, an abandon and a turn-in, so a quest added or removed any
    // other way showed only after a relog. A slot that changes resyncs the
    // log from all of them (resyncQuestLogFromServerSlots).
    std::array<uint32_t, 25> ids{};
    std::array<uint32_t, 25> states{};
    for (uint16_t slot = 0; slot < 25; ++slot) {
        const auto it = fields.find(static_cast<uint16_t>(ufQuestStart + slot * qStride));
        if (it != fields.end()) ids[slot] = it->second;
        if (qStride >= 2) {
            const auto st = fields.find(static_cast<uint16_t>(ufQuestStart + slot * qStride + 1));
            if (st != fields.end()) states[slot] = st->second;
        }
    }
    // 0x006df370, per slot: a quest that is new there, or one that was
    // failed and is not any more.
    std::vector<uint32_t> added;
    if (slotsSeen_) {
        for (size_t slot = 0; slot < ids.size(); ++slot) {
            if (ids[slot] == 0) continue;
            if (ids[slot] != slotQuestIds_[slot] ||
                (!isQuestSlotFailed(qStride, states[slot]) && isQuestSlotFailed(qStride, slotQuestStates_[slot])))
                added.push_back(ids[slot]);
        }
    }
    slotsSeen_ = true;
    slotQuestStates_ = states;
    if (ids != slotQuestIds_) {
        slotQuestIds_ = ids;
        poiLogRebuildWanted_ = true;   // 0x006df370 -> 0x005e6940(1)
        std::unordered_set<uint32_t> before;
        for (const auto& q : questLog_) before.insert(q.questId);
        if (resyncQuestLogFromServerSlots(false)) {
            std::unordered_set<uint32_t> after;
            for (const auto& q : questLog_) {
                after.insert(q.questId);
                // Its title and objectives, for one the log has not had.
                if (before.count(q.questId) == 0) requestQuestQuery(q.questId, false);
            }
            // One that has left the log is watched no more (0x005e6940 goes
            // through the watch list with 0x005dea60).
            for (uint32_t id : before) {
                if (after.count(id) == 0) owner_.setQuestTracked(id, false);
            }
            for (uint32_t id : after) {
                if (before.count(id) == 0) announceQuestLogChanged(id, false);
            }
        }
    }
    for (uint32_t questId : added) noteQuestAdded(questId);
}

void QuestHandler::announceTurnIn(uint32_t questId, const TurnIn& turnIn) {
    const QuestLogEntry* record = questCacheRecord(questId);
    if (!record) return;
    // ERR_QUEST_COMPLETE_S with the record's title (+0xb4) and the sound.
    std::string title;
    if (const auto known = queriedQuests_.find(questId); known != queriedQuests_.end()) title = known->second.title;
    if (title.empty()) title = record->title;
    owner_.addSystemChatMessage(questTitleText("ERR_QUEST_COMPLETE_S", "%s completed.", title));
    if (auto* ac = owner_.services().audioCoordinator) {
        if (auto* sfx = ac->getUiSoundManager()) sfx->playByName("igQuestListComplete");
    }
    // ERR_QUEST_REWARD_EXP_I and ERR_QUEST_REWARD_MONEY_S, then the honour
    // (sent ten times over), talent point and arena point lines in their own
    // chat types.
    if (turnIn.rewards) {
        if (turnIn.xp != 0) {
            owner_.addSystemChatMessage(interfaceFormat("ERR_QUEST_REWARD_EXP_I",
                "Experience gained: %d.", {std::to_string(turnIn.xp)}));
        }
        if (static_cast<int32_t>(turnIn.money) > 0) {
            const std::string coins = interface_text::moneyText(turnIn.money,
                [](const char* k, const char* e) { return interfaceString(k, e); });
            owner_.addSystemChatMessage(interfaceFormat("ERR_QUEST_REWARD_MONEY_S",
                "Received %s.", {coins}));
        }
    }
    if (turnIn.extra) {
        if (turnIn.honor > 0) {
            owner_.addLocalChatLine(ChatType::COMBAT_HONOR_GAIN,
                interfaceFormat("COMBATLOG_HONORAWARD", "You have been awarded %d honor points.",
                                {std::to_string(turnIn.honor / 10)}));
            owner_.fireAddonEventValues("COMBAT_TEXT_UPDATE",   // 0x0074d4f0(0x2b, ...)
                                        {combat_log::Arg::str("HONOR_GAINED"), combat_log::Arg::num(turnIn.honor / 10)});
        }
        if (turnIn.talents > 0) {
            owner_.addLocalChatLine(ChatType::MONEY,
                interfaceFormat("LEVEL_UP_CHAR_POINTS", "You have gained %d talent points.",
                                {std::to_string(turnIn.talents)}));
        }
        if (turnIn.arena > 0) {
            owner_.addLocalChatLine(ChatType::ARENA_POINTS,
                interfaceFormat("COMBATLOG_ARENAPOINTSAWARD", "You have been awarded %d arena points.",
                                {std::to_string(turnIn.arena)}));
            owner_.fireAddonEventValues("COMBAT_TEXT_UPDATE",   // 0x0074d4f0(0x2f, ...)
                                        {combat_log::Arg::str("ARENA_POINTS_GAINED"), combat_log::Arg::num(turnIn.arena)});
        }
    }
    // Then the items: each fixed reward of the record (+0x54, counts +0x64),
    // and the one chosen, in that order.
    for (const auto& r : record->rewardItems)
        if (r.itemId != 0) owner_.announceQuestRewardItem(r.itemId, r.count);
    if (turnIn.chosenItemId != 0) owner_.announceQuestRewardItem(turnIn.chosenItemId, 0);
    // QUEST_FINISHED, only for a quest with no next one in its chain:
    // 0x0058ca70(next != 0, ...) keeps the frame up for the next quest's
    // details - and, as every 0x0058ca70(0), only with the giver still held
    // (a frame closed after GetQuestReward, or a turn-in with no giver, says
    // nothing here).
    const auto next = questNextInChain().find(questId);
    if (next == questNextInChain().end() || next->second == 0) releaseQuestGiver();
}

void QuestHandler::noteQuestAdded(uint32_t questId) {
    // 0x0067de90 with 0x006df2b0 to call back: at once for a quest already
    // known, else once its query answers.
    if (queriedQuests_.count(questId) != 0) {
        announceQuestAdded(questId);
        return;
    }
    pendingQuestAddedNotices_.insert(questId);
    requestQuestQuery(questId, false);
}

void QuestHandler::announceQuestAdded(uint32_t questId) {
    const auto it = queriedQuests_.find(questId);
    if (it == queriedQuests_.end()) return;
    // 0x005216f0(0x92): ERR_QUEST_ACCEPTED_S, a system line, with QUESTADDED.
    std::string title = it->second.title;
    if (title.empty()) {
        for (const auto& q : questLog_) {
            if (q.questId == questId) title = q.title;
        }
    }
    owner_.addSystemChatMessage(interfaceFormat("ERR_QUEST_ACCEPTED_S", "Quest accepted: %s", {title}));
    owner_.playGameErrorSound("ERR_QUEST_ACCEPTED_S");
    // A group quest (QuestInfo 1): 0x28 and 0x26. The fourth quest while
    // 0x14 is not flagged: 0x14.
    if (it->second.type == 1) {
        owner_.triggerTutorial(0x28);
        owner_.triggerTutorial(0x26);
    }
    if (!owner_.tutorials().flagged(0x14) && ++questsAddedCount_ > 3) owner_.triggerTutorial(0x14);
    // QUEST_ACCEPTED (0x270) with the quest's log index (0x005deeb0).
    if (owner_.addonEventCallbackRef()) {
        const int index = questLogIndexOf(questId);
        owner_.addonEventCallbackRef()("QUEST_ACCEPTED", {std::to_string(index > 0 ? index : 0)});
    }
}

void QuestHandler::applyPackedKillCountsFromFields(QuestLogEntry& quest) {
    if (owner_.lastPlayerFieldsRef().empty()) return;

    const uint16_t ufQuestStart = fieldIndex(UF::PLAYER_QUEST_LOG_START);
    if (ufQuestStart == 0xFFFF) return;

    const uint8_t qStride = owner_.getPacketParsers() ? owner_.getPacketParsers()->questLogStride() : 5;
    if (qStride < 3) return;

    int slot = findQuestLogSlotIndexFromServer(quest.questId);
    if (slot < 0) return;

    const uint16_t countField1 = ufQuestStart + static_cast<uint16_t>(slot) * qStride
                               + questObjectiveCountFieldOffset(qStride);
    const uint16_t countField2 = (qStride >= 5)
                                     ? static_cast<uint16_t>(countField1 + 1)
                                     : static_cast<uint16_t>(0xFFFF);

    // A field the realm never sent is a zero one: an update block leaves out
    // zero fields, so a quest with its first two counters at 0 has no first
    // count field at all - stopping there lost a third counter of 3 (T578,
    // quest 871 read 0/3 after login). 12340 reads the slot's words as they
    // stand (zero where never set).
    auto f1It = owner_.lastPlayerFieldsRef().find(countField1);
    const uint32_t packed1 = f1It != owner_.lastPlayerFieldsRef().end() ? f1It->second : 0u;

    uint32_t packed2 = 0;
    if (countField2 != 0xFFFF) {
        auto f2It = owner_.lastPlayerFieldsRef().find(countField2);
        if (f2It != owner_.lastPlayerFieldsRef().end()) packed2 = f2It->second;
    }

    const auto counts = decodeQuestObjectiveCounts(qStride, packed1, packed2);

    // Apply kill objective counts (indices 0-3).
    for (int i = 0; i < 4; ++i) {
        const auto& obj = quest.killObjectives[i];
        if (obj.npcOrGoId == 0 || obj.required == 0) continue;
        const uint32_t entryKey = static_cast<uint32_t>(
            obj.npcOrGoId > 0 ? obj.npcOrGoId : -obj.npcOrGoId);
        if (counts[i] == 0 && quest.killCounts.count(entryKey)) continue;
        const uint32_t current = std::min(counts[i], obj.required);
        quest.killCounts[entryKey] = {current, obj.required};
        LOG_DEBUG("Quest ", quest.questId, " objective[", i, "]: npcOrGo=",
                  obj.npcOrGoId, " count=", current, "/", obj.required);
    }

    // Item collection progress is not stored in PLAYER_QUEST_LOG counters;
    // those fields contain the four creature/GO counters in every expansion.
    for (int i = 0; i < 6; ++i) {
        const auto& obj = quest.itemObjectives[i];
        if (obj.itemId == 0 || obj.required == 0) continue;
        quest.requiredItemCounts.emplace(obj.itemId, obj.required);
    }
}

void QuestHandler::clearPendingQuestAccept(uint32_t questId) {
    pendingQuestAcceptTimeouts_.erase(questId);
    pendingQuestAcceptNpcGuids_.erase(questId);
    pendingQuestAcceptTexts_.erase(questId);
}

void QuestHandler::triggerQuestAcceptResync(uint32_t questId, const char* reason) {
    if (questId == 0 || !owner_.getSocket() || owner_.getState() != WorldState::IN_WORLD) return;

    // The quest's text only. The giver is not asked again: the client sends an
    // accept once and waits for the log's slot, and asking a giver opens its
    // window, or is answered that the quest is begun (ERR_QUEST_ALREADY_ON).
    LOG_INFO("Quest accept resync: questId=", questId, " reason=", reason ? reason : "unknown");
    requestQuestQuery(questId, true);
}

// ---------------------------------------------------------------------------
// Packet handlers
// ---------------------------------------------------------------------------

void QuestHandler::handleGossipMessage(network::Packet& packet) {
    const uint64_t gossipBefore = gossipWindowOpen_ ? currentGossip_.npcGuid : 0;
    bool ok = owner_.getPacketParsers() ? owner_.getPacketParsers()->parseGossipMessage(packet, currentGossip_)
                                    : GossipMessageParser::parse(packet, currentGossip_);
    if (!ok) return;
    gossipTables_ = currentGossip_;  // 0x0058b1b0, whatever the window does next
    closeLeftQuestPage();   // 0x0051fce0 -> 0x00512e60: what it was left for
    if (questDetailsOpen_) return; // Don't reopen gossip while viewing quest
    gossipWindowOpen_ = true;
    gossipHeld_ = currentGossip_.npcGuid;
    gossipIsQuestGreeting_ = false;
    // 0x0058a550: a gossip window with another object sets it.
    if (currentGossip_.npcGuid != gossipBefore) owner_.setInteractionObject(currentGossip_.npcGuid, go_interaction::Window::Gossip);
    // Gossip carries its text as an npc-text id, not inline, so any greeting
    // left over from a quest list belongs to a different window.
    questGreeting_.clear();

    // Asked for before the window is announced rather than after it.
    //
    // This client's own gossip window read the greeting again on every frame
    // it drew, so it collected the reply whenever it landed and the order here
    // could not matter. An interface driven by events reads it once, when it
    // is told the window opened - so announcing first meant it always read an
    // empty cache and drew the NPC dialog blank, and the text arriving a
    // moment later had nobody left to tell.
    //
    // Moving it earlier is enough on any NPC talked to twice, where the text
    // is already cached and the query is not sent at all. The first visit
    // still needs the arrival to say so, which handleNpcTextUpdate now does.
    //
    // And the window is announced once, when the text is there. It was
    // announced here and again when the text came: the interface answers
    // GOSSIP_SHOW for a lone service option (an auctioneer's, a banker's) by
    // choosing it, so a first visit chose it twice, the house opened twice,
    // and the second opening closed the first's window behind it.
    gossipShowAwaitingText_ = false;
    if (currentGossip_.titleTextId > 0 && !npcTextCache_.count(currentGossip_.titleTextId)) {
        uint32_t wireOp = wireOpcode(Opcode::CMSG_NPC_TEXT_QUERY);
        // npccache.wdb: a text kept from an earlier run answers it.
        if (owner_.getSocket() && owner_.answerFromWdb(WdbKind::NpcText, currentGossip_.titleTextId)) {
            gossipShowAwaitingText_ = true;
        } else if (wireOp != 0xFFFF && owner_.getSocket()) {
            network::Packet qPkt(static_cast<uint16_t>(wireOp));
            qPkt.writeUInt32(currentGossip_.titleTextId);
            qPkt.writeUInt64(currentGossip_.npcGuid);
            owner_.getSocket()->send(qPkt);
            gossipShowAwaitingText_ = true;
        }
    }

    if (!gossipShowAwaitingText_) showGossipWithText();
    owner_.closeVendor(); // Close vendor if gossip opens

    // Classify gossip quests and update quest log + overhead NPC markers.
    classifyGossipQuests(true);

}

void QuestHandler::handleQuestgiverQuestList(network::Packet& packet) {
    if (!packet.hasRemaining(8)) return;

    GossipMessageData data;
    data.npcGuid = packet.readUInt64();
    data.menuId = 0;
    data.titleTextId = 0;

    // What the quest giver says above its list. Read and discarded before, so
    // GetGreetingText had nothing to answer with and the greeting panel was
    // blank over a list that was otherwise correct.
    questGreeting_ = normalizeWowTextTokens(packet.readString());
    questFrameTexts_ = QuestFrameTexts{};  // 0x0058c5a0 kind 0 -> 0x0058b720
    // ...which then writes the list's text, kept after the window closes -
    // run through 0x00579590 first, as every quest text: $N, $C, $R, $G...
    // are the player's (T465).
    questFrameTexts_.greeting = questGreeting_.empty() ? " " : resolveTextTokens(questGreeting_, owner_);
    questFrameTexts_.giver = data.npcGuid;  // 0x00c0d648
    questGiverHeld_ = data.npcGuid;
    // The giver's (delay, emote) pair (0x006d0240 -> 0x0071a260).
    std::vector<DialogEmote> listEmotes;
    if (packet.hasRemaining(8)) {
        DialogEmote e;
        e.delayMs = packet.readUInt32();
        e.emote = packet.readUInt32();
        listEmotes.push_back(e);
    }

    // questCount is uint8 in all WoW versions for SMSG_QUESTGIVER_QUEST_LIST.
    uint32_t questCount = 0;
    if (packet.hasRemaining(1)) {
        questCount = packet.readUInt8();
    }

    const bool hasQuestFlagsField = !isClassicLikeExpansion() && !isActiveExpansion("tbc");

    data.quests.reserve(questCount);
    for (uint32_t i = 0; i < questCount; ++i) {
        if (!packet.hasRemaining(12)) break;
        GossipQuestItem q;
        q.questId = packet.readUInt32();
        q.questIcon = packet.readUInt32();
        q.questLevel = static_cast<int32_t>(packet.readUInt32());

        if (hasQuestFlagsField && packet.hasRemaining(5)) {
            q.questFlags = packet.readUInt32();
            q.isRepeatable = packet.readUInt8();
        } else {
            q.questFlags = 0;
            q.isRepeatable = 0;
        }
        q.title = normalizeWowTextTokens(packet.readString());
        if (q.questId != 0) {
            data.quests.push_back(std::move(q));
        }
    }

    // The greeting's own two tables (0x006d0240 -> 0x0058ba00 / 0x0058b990),
    // which outlive the window and any gossip after it.
    questFrameTexts_.greetingQuests = data.quests;
    closeLeftQuestPage();
    currentGossip_ = std::move(data);
    gossipWindowOpen_ = true;
    gossipIsQuestGreeting_ = true;
    // The quest frame's greeting (0x0058c5a0 with 0), which wowee keeps as
    // its gossip window.
    owner_.setQuestInteractionObject(currentGossip_.npcGuid, go_interaction::Window::Gossip);
    // QUEST_GREETING, not GOSSIP_SHOW. This is SMSG_QUESTGIVER_QUEST_LIST - a
    // quest giver listing what it has, which the greeting frame answers.
    // GOSSIP_SHOW belongs to SMSG_GOSSIP_MESSAGE and opens the gossip frame
    // instead, so firing it here put the wrong panel over the list. Both would
    // be worse: each frame shows itself on its own event, so sending both shows
    // two.
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("QUEST_GREETING", {});
    owner_.closeVendor();

    classifyGossipQuests(false);
    // The giver's emote (0x006d0240 -> 0x0071a260).
    queueGiverEmotes(currentGossip_.npcGuid, listEmotes, true);

    LOG_INFO("Questgiver quest list: npc=0x", std::hex, currentGossip_.npcGuid, std::dec,
             " quests=", currentGossip_.quests.size());
}

// Shared quest-icon classification for gossip windows. Derives NPC quest status
// from icon values so overhead markers stay aligned with what the NPC offers.
// updateQuestLog: if true, also patches quest log completion state (gossip handler
// does this because it has the freshest data; quest-list handler skips it because
// completion updates arrive via separate packets).
void QuestHandler::classifyGossipQuests(bool updateQuestLog) {
    // What each icon says, and what it cannot (gossip_quest_status.hpp).
    using namespace gossip_quest;
    auto isCompletable = [](uint32_t icon) { return iconIsCompletable(icon); };
    auto isIncomplete  = [](uint32_t icon) { return iconIsIncomplete(icon); };
    auto isAvailable   = [](uint32_t icon) { return iconIsAvailable(icon); };

    bool hasAvailable = false, hasReward = false, hasIncomplete = false;
    for (const auto& q : currentGossip_.quests) {
        bool completable = isCompletable(q.questIcon);
        bool incomplete  = isIncomplete(q.questIcon);
        bool available   = isAvailable(q.questIcon);
        hasAvailable |= available;
        hasReward |= completable;
        hasIncomplete |= incomplete;

        if (updateQuestLog) {
            for (auto& entry : questLog_) {
                if (entry.questId == q.questId) {
                    // Only an icon that says "done" is news: 4 comes for a
                    // finished quest and an unfinished one alike, and taking
                    // it as "not complete" cleared the slot's complete bit,
                    // so the list then showed every turn-in as unfinished.
                    entry.complete = logCompleteAfterList(q.questIcon, entry.complete);
                    entry.title = normalizeQuestText(q.title, true);
                    if (q.questLevel > 0 && entry.level <= 0) entry.level = q.questLevel;
                    break;
                }
            }
        }
    }
    if (currentGossip_.npcGuid != 0) {
        QuestGiverStatus status = QuestGiverStatus::NONE;
        if (hasReward) status = QuestGiverStatus::REWARD;
        else if (hasAvailable) status = QuestGiverStatus::AVAILABLE;
        else if (hasIncomplete) status = QuestGiverStatus::INCOMPLETE;

        // The overhead mark, but only where the server has not already said.
        //
        // SMSG_QUESTGIVER_STATUS carries a DIALOG_STATUS worked out for exactly
        // this question, and the client re-asks for it whenever a quest is
        // taken, advanced or handed in. What is derived here comes from the
        // per-quest icons in the list, which cannot say as much: the other
        // reader of that same field in this client - GetNumGossipAvailableQuests
        // - treats 4 as "active" and everything else as available, and a quest
        // that is finished and one that is not both arrive as active. Nothing
        // in the icons distinguishes them, so no list here can produce REWARD.
        //
        // Overwriting with that turned a turn-in's gold ? grey, or replaced it
        // with the ! of whatever else the NPC was offering - and it happened
        // only once the player had opened the window, which is why the mark
        // looked right until it was looked at.
        //
        // So this fills a gap rather than replacing an answer. Nothing and
        // NONE are both gaps; a real status is not.
        if (status != QuestGiverStatus::NONE) {
            const auto known = npcQuestStatus_.find(currentGossip_.npcGuid);
            if (known == npcQuestStatus_.end() ||
                known->second == QuestGiverStatus::NONE) {
                npcQuestStatus_[currentGossip_.npcGuid] = status;
            } else if (known->second != status) {
                // Once per questgiver, and only on a disagreement. The icon
                // values are the part still in doubt - two places in this
                // client read them differently - so this prints the ones that
                // actually arrived beside the status the server sent for the
                // same NPC. A run with no such line is a run where the two
                // agreed.
                static std::set<uint64_t> said;
                if (said.insert(currentGossip_.npcGuid).second) {
                    std::string icons;
                    for (const auto& q : currentGossip_.quests) {
                        if (!icons.empty()) icons += ",";
                        icons += std::to_string(q.questIcon);
                    }
                    LOG_WARNING("Questgiver 0x", std::hex, currentGossip_.npcGuid,
                                std::dec, ": server status ",
                                static_cast<int>(known->second),
                                ", quest icons (", icons, ") read as ",
                                static_cast<int>(status),
                                " - the server's is kept");
                }
            }
        }
    }
}

void QuestHandler::handleGossipComplete(network::Packet& packet) {
    (void)packet;

    // The creature's farewell is the interaction object's, said as it is let
    // go with the window (0x0058a550 -> 0x00518d50 -> 0x00720860).
    gossipWindowOpen_ = false;
    endGossip();
    currentGossip_ = GossipMessageData{};
    questGreeting_.clear();
}

void QuestHandler::handleNpcTextUpdate(network::Packet& packet) {
    if (!packet.hasRemaining(4)) return;
    const size_t recordStart = packet.getReadPos();
    uint32_t textId = packet.readUInt32();
    // 8 options, each probability(4) + male text + female text + lang(4) +
    // 3 x (emote delay, emote)(24) - all eight kept, both genders and their
    // weights, for 0x0058ac30 to choose from each time the window opens.
    npc_text::NpcText text;
    int whole = 0;
    for (int i = 0; i < 8; ++i, ++whole) {
        if (!packet.hasRemaining(4)) break;
        auto& option = text.options[i];
        option.probability = packet.readFloat();
        if (!packet.hasData()) break;
        option.text[0] = packet.readString();
        if (!packet.hasData()) break;
        option.text[1] = packet.readString();
        if (!packet.hasRemaining(28)) break; // lang(4) + 6×emote(4) = 28
        option.language = packet.readUInt32();
        for (auto& e : option.emotes) {
            e.delayMs = packet.readUInt32();
            e.emote = packet.readUInt32();
        }
    }
    // npccache.wdb (0x0067d470): the text kept as it came, all eight options.
    if (whole == 8) owner_.keepWdbAnswer(WdbKind::NpcText, packet, recordStart, packet.getReadPos(), textId, true);
    npcTextCache_[textId] = std::move(text);
    LOG_DEBUG("NPC text update: id=", textId);

    // The window is open and was waiting on exactly this text: now it is
    // announced (handleGossipMessage held GOSSIP_SHOW back for it), once, so
    // the greeting is drawn on a first visit as on every later one.
    if (gossipWindowOpen_ && gossipShowAwaitingText_ && currentGossip_.titleTextId == textId) {
        gossipShowAwaitingText_ = false;
        showGossipWithText();
    }
}

void QuestHandler::showGossipWithText() {
    // 0x0058ac30, once the text is cached: with no player object or no object
    // for the gossip's guid (0x004d4db0(DAT_00c016f0, 1)) it returns there -
    // no text chosen, no GOSSIP_SHOW, the gossip left as the message set it.
    if (!owner_.getEntityManager().getEntity(owner_.getPlayerGuid()) ||
        !owner_.getEntityManager().getEntity(currentGossip_.npcGuid)) {
        return;
    }
    if (chooseGossipText()) {
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("GOSSIP_SHOW", {});
        return;
    }
    // "Missing gossip text!": 0x0058a550(0) - the gossip let go, GOSSIP_CLOSED,
    // and no GOSSIP_SHOW; the tables stay as the message wrote them.
    closeGossip();
}

// 0x0058ac30, each time the gossip window is shown: one of the greeting's
// eight options at random by their probabilities, in the female text for a
// female unit (UNIT_FIELD_BYTES_0 byte 2 == 1) and the male one for any
// other unit; anything that is not a unit takes the male text unless the
// first option has none. No option with text is "Missing gossip text!" and
// no window (false). The chosen text is written to 0x00c00ef0 once, here:
// its tokens first (0x00579590), then the option's language (0x00505930) -
// and nothing empties that buffer, so GetGossipText still answers it after
// the window has closed.
bool QuestHandler::chooseGossipText() {
    const auto it = npcTextCache_.find(currentGossip_.titleTextId);
    // Not cached: WoWee shows the window without a text (12340 waits on the
    // npc cache's answer, which the server always gives).
    if (it == npcTextCache_.end()) return true;
    const auto entity = owner_.getEntityManager().getEntity(currentGossip_.npcGuid);
    const bool isUnit = entity && entity->isUnit();
    uint8_t gender = 0;
    if (isUnit) {
        const uint16_t bytes0 = fieldIndex(UF::UNIT_FIELD_BYTES_0);
        if (bytes0 != 0xFFFF) gender = static_cast<uint8_t>((entity->getField(bytes0) >> 16) & 0xFFu);
    }
    const int col = npc_text::column(it->second, isUnit, gender);
    static std::mt19937 rng(std::random_device{}());
    std::uniform_real_distribution<float> roll(0.0f, 1.0f);
    const int chosen = npc_text::choose(it->second, col, roll(rng));
    if (chosen < 0) {
        LOG_WARNING("Missing gossip text! (", currentGossip_.titleTextId, ")");
        return false;
    }
    const auto& option = it->second.options[static_cast<size_t>(chosen)];
    // The option's emotes, played by the unit spoken to (0x0058ac30 ->
    // 0x007207c0 -> 0x0071a260).
    if (isUnit) owner_.queueDialogEmotes(currentGossip_.npcGuid, npc_text::optionEmotes(option));
    std::string text = resolveTextTokens(option.text[static_cast<size_t>(col)], owner_);
    if (auto* chat = owner_.getChatHandler()) text = chat->gossipInLanguage(option.language, text);
    gossipText_ = std::move(text);
    return true;
}

void QuestHandler::queueGiverEmotes(uint64_t guid, const std::vector<DialogEmote>& emotes, bool playersToo) {
    // 0x0071a260 on the giver, where it is a unit (Player_C.cpp asks for
    // type 8) - and, for a quest's details, not a player sharing it.
    const auto giver = owner_.getEntityManager().getEntity(guid);
    if (!giver || !giver->isUnit()) return;
    if (!playersToo && giver->getType() == ObjectType::PLAYER) return;
    owner_.queueDialogEmotes(guid, emotes);
}

void QuestHandler::refreshQuestPois() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    std::vector<uint32_t> quests;
    for (const auto& q : questLog_) {
        if (q.questId == 0) continue;
        gossipPois_.erase(std::remove_if(gossipPois_.begin(), gossipPois_.end(),
                                         [&](const GossipPoi& p) { return isOfQuest(p, q.questId); }),
                          gossipPois_.end());
        if (quests.size() < 25) quests.push_back(q.questId);
    }
    questPoiIcons_.clear();
    // The console's UpdatePOI (0x005e7170 -> 0x005e70d0): the 25 icons
    // emptied, then the log rebuild 0x005e6940(1) - which asks only for the
    // cached quests, in slot order, and nothing while a quest record is
    // still awaited.
    if (owner_.getPacketParsers() && owner_.getPacketParsers()->questLogStride() == 5) {
        poiLogRebuildWanted_ = true;
        flushQuestPoiQueries();
        return;
    }
    const uint16_t wire = wireOpcode(Opcode::CMSG_QUEST_POI_QUERY);
    if (wire == 0xFFFF || quests.empty()) return;
    network::Packet pkt(wire);
    pkt.writeUInt32(static_cast<uint32_t>(quests.size()));
    for (const uint32_t id : quests) pkt.writeUInt32(id);
    owner_.getSocket()->send(pkt);
}

void QuestHandler::handleQuestPoiQueryResponse(network::Packet& packet) {
    // WotLK 3.3.5a SMSG_QUEST_POI_QUERY_RESPONSE format:
    //   uint32 questCount
    //   per quest:
    //     uint32 questId
    //     uint32 poiCount
    //     per poi:
    //       uint32 poiId
    //       int32  objIndex      (-1 = no specific objective)
    //       uint32 mapId
    //       uint32 areaId
    //       uint32 floorId
    //       uint32 unk1
    //       uint32 unk2
    //       uint32 pointCount
    //       per point: int32 x, int32 y
    if (!packet.hasRemaining(4)) return;
    const uint32_t questCount = packet.readUInt32();
    for (uint32_t qi = 0; qi < questCount; ++qi) {
        if (!packet.hasRemaining(8)) return;
        const uint32_t questId  = packet.readUInt32();
        const uint32_t poiCount = packet.readUInt32();

        // Remove any previously added POI markers for this quest
        gossipPois_.erase(
            std::remove_if(gossipPois_.begin(), gossipPois_.end(),
                [questId](const GossipPoi& p) { return isOfQuest(p, questId); }),
            gossipPois_.end());

        // Every area, whatever its map, for the client's icon list (0x005e7370).
        std::vector<QuestPoiArea> iconAreas;
        bool complete = true;

        // Find the quest title for the marker label.
        std::string questTitle;
        for (const auto& q : questLog_) {
            if (q.questId == questId) { questTitle = q.title; break; }
        }

        for (uint32_t pi = 0; pi < poiCount; ++pi) {
            if (!packet.hasRemaining(32)) { complete = false; break; }
            QuestPoiArea area;
            area.poiId = packet.readUInt32();
            const int32_t objIndex = static_cast<int32_t>(packet.readUInt32());
            const uint32_t mapId    = packet.readUInt32();
            area.objectiveIndex = objIndex;
            area.mapId = mapId;
            area.worldMapAreaId = packet.readUInt32();
            area.floor = packet.readUInt32();
            area.priority = static_cast<int32_t>(packet.readUInt32());
            area.flags = packet.readUInt32();
            const uint32_t pointCount = packet.readUInt32();
            if (packet.getRemainingSize() < static_cast<size_t>(pointCount) * 8) {
                complete = false;
                break;
            }
            float sumX = 0.0f, sumY = 0.0f;
            std::vector<std::pair<float, float>> outline;
            outline.reserve(pointCount);
            area.points.reserve(pointCount);
            for (uint32_t pt = 0; pt < pointCount; ++pt) {
                const int32_t px = static_cast<int32_t>(packet.readUInt32());
                const int32_t py = static_cast<int32_t>(packet.readUInt32());
                area.points.emplace_back(px, py);
                sumX += static_cast<float>(px);
                sumY += static_cast<float>(py);
                // Canonical, the same swap the centroid below makes.
                outline.emplace_back(static_cast<float>(py), static_cast<float>(px));
            }
            iconAreas.push_back(std::move(area));
            if (pointCount == 0) continue;
            // Every one is kept with its map (0x005e7370); what shows them asks for its own.
            GossipPoi poi;
            poi.mapId = mapId;
            // QuestPOIPoint uses the opposite axis order from the canonical
            // world coordinates used by movement and the map renderer. Store
            // it canonically here so canonicalToRender() does not place every
            // objective far outside its zone bounds.
            poi.x    = sumY / static_cast<float>(pointCount);
            poi.y    = sumX / static_cast<float>(pointCount);
            poi.icon = 6;  // generic quest POI icon
            poi.data = questId;
            poi.questObjectiveIndex = objIndex;
            poi.name = questTitle.empty() ? "Quest objective" : questTitle;
            // Three points is the least that encloses anything. Fewer is a
            // line or a dot, which the centroid already says.
            if (outline.size() >= 3) poi.area = std::move(outline);
            LOG_DEBUG("Quest POI: questId=", questId, " mapId=", mapId,
                      " centroid=(", poi.x, ",", poi.y, ") title=", poi.name);
            // Twenty-five quests' of every map.
            if (gossipPois_.size() >= 1000) gossipPois_.erase(gossipPois_.begin());
            gossipPois_.push_back(std::move(poi));
        }
        if (!complete) break;
        questPoiIcons_.receive(static_cast<int32_t>(questId), std::move(iconAreas),
                               [this](int32_t id) {
                                   return id > 0 && hasQuestInLog(static_cast<uint32_t>(id));
                               });
    }
    // The tracker draws its POI marks from this and had no way to know the
    // points had arrived - the query is answered well after the row is drawn.
    //
    // Fired for the tracker, not the map: this client owns the world map and
    // its POI layer, but the quest tracker is a separate frame and
    // QuestPOIGetIconInfo already answers it.
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("QUEST_POI_UPDATE", {});
    }
}

void QuestHandler::handleQuestDetails(network::Packet& packet) {
    QuestDetailsData data;
    bool ok = owner_.getPacketParsers() ? owner_.getPacketParsers()->parseQuestDetails(packet, data)
                                    : QuestDetailsParser::parse(packet, data);
    if (!ok) {
        LOG_WARNING("Failed to parse SMSG_QUESTGIVER_QUEST_DETAILS");
        return;
    }
    // A quest a player shares while a quest window is already open - the
    // greeting list, details, progress or reward (0x00c0d648, set by
    // 0x0058c5a0) - is not shown: the sharer (or the giver) is told the
    // player is busy, MSG_QUEST_PUSH_RESULT with the quest and 4, and the
    // open window stays (0x006d0460).
    const bool questFrameOpen = questDetailsOpen_ || questRequestItemsOpen_ || questOfferRewardOpen_ ||
                                (gossipWindowOpen_ && gossipIsQuestGreeting_);
    if (questFrameOpen && data.npcGuid != 0) {
        const auto giver = owner_.getEntityManager().getEntity(data.npcGuid);
        if (giver && giver->getType() == ObjectType::PLAYER) {
            const uint16_t wireOp = wireOpcode(Opcode::MSG_QUEST_PUSH_RESULT);
            if (wireOp != 0xFFFF && owner_.getSocket()) {
                network::Packet reply(wireOp);
                reply.writeUInt64(data.informUnit != 0 ? data.informUnit : data.npcGuid);
                reply.writeUInt32(data.questId);
                reply.writeUInt8(4);
                owner_.getSocket()->send(reply);
            }
            return;
        }
    }
    currentQuestDetails_ = data;
    questFrameFlags_ = data.questFlags;
    questFrameTexts_.giver = data.npcGuid;  // 0x00c0d648 (0x0058c5a0)
    questGiverHeld_ = data.npcGuid;
    questFrameTexts_.title = data.title.empty() ? " " : data.title;
    questFrameTexts_.quest =data.details.empty() ? " " : data.details;
    questFrameTexts_.objective = data.objectives;
    writeQuestFrameRewards(data.rewardItems, data.rewardChoiceItems, data.rewardMoney, data.rewardXp,
                           data.rewardHonor, data.rewardTalents, data.rewardArenaPoints, data.rewardSpellId,
                           data.rewardSpellCastId, data.rewardTitleId);
    {
        // 0x0058dd50: the page's own slots and mask, then 0x0058d050.
        std::array<RewardFactionSlot, 5> slots{};
        for (size_t i = 0; i < slots.size(); ++i)
            slots[i] = {data.factionRewards[i].factionId, data.factionRewards[i].valueId,
                        data.factionRewards[i].override};
        processRewardFactions(slots, data.reputationMask);
    }
    for (auto& q : questLog_) {
        if (q.questId != data.questId) continue;
        if (!data.title.empty() && (isPlaceholderQuestTitle(q.title) || data.title.size() >= q.title.size())) {
            q.title = normalizeQuestText(data.title, true);
        }
        if (!data.objectives.empty() && (q.objectives.empty() || data.objectives.size() > q.objectives.size())) {
            q.objectives = normalizeQuestText(data.objectives, false);
        }
        break;
    }
    // Pre-fetch item info for all reward items
    for (const auto& item : data.rewardChoiceItems) owner_.queryItemInfo(item.itemId, 0);
    for (const auto& item : data.rewardItems)       owner_.queryItemInfo(item.itemId, 0);
    // Open now, and let this client's own window wait for the item names.
    //
    // These two used to be one thing: the window was held shut for a hundred
    // milliseconds so the queries above could answer, and "open" was what the
    // interface's bindings read as well. See isQuestDetailsOpen.
    questDetailsOpen_ = true;
    questPageLeft_ = false;
    questDetailsOpenTime_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    gossipWindowOpen_ = false;
    owner_.setQuestInteractionObject(currentQuestDetails_.npcGuid);
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("QUEST_DETAIL", {});
    // 0x006d0460: the giver's emotes, unless a player shares the quest.
    queueGiverEmotes(data.npcGuid, data.emotes, false);
}

void QuestHandler::writeQuestFrameRewards(const std::vector<QuestRewardItem>& rewards,
                                          const std::vector<QuestRewardItem>& choices,
                                          int32_t money, uint32_t xp, uint32_t honor,
                                          uint32_t talents, uint32_t arenaPoints,
                                          uint32_t spell, uint32_t spellCast, uint32_t title) {
    auto& f = questFrameRewards_;
    // 0x0058dd50 -> 0x0058b7d0: every slot, required ones included, cleared.
    f.rewards.clear();
    f.choices.clear();
    f.required.clear();
    for (const auto& item : rewards)
        if (item.itemId != 0 && f.rewards.size() < 6) f.rewards.push_back(item);
    for (const auto& item : choices)
        if (item.itemId != 0 && f.choices.size() < 6) f.choices.push_back(item);
    // The money word: negative is money to get and no reward.
    f.rewardMoney = static_cast<uint32_t>(questDialogMoney(money));
    f.moneyToGet = money < 0 ? static_cast<uint32_t>(-static_cast<int64_t>(money)) : 0u;
    // Experience only below PLAYER_FIELD_MAX_LEVEL, else 0.
    f.xp = questDialogXp(xp, owner_.getPlayerLevel(), owner_.getPlayerMaxLevel());
    f.honor = honor;  // the parser already took the wire's tenths off
    f.talents = talents;
    f.arenaPoints = arenaPoints;
    f.spell = spell;
    f.spellCast = spellCast;
    f.title = title;
}

void QuestHandler::handleQuestRequestItems(network::Packet& packet) {
    QuestRequestItemsData data;
    if (!QuestRequestItemsParser::parse(packet, data)) {
        LOG_WARNING("Failed to parse SMSG_QUESTGIVER_REQUEST_ITEMS");
        return;
    }
    clearPendingQuestAccept(data.questId);

    currentQuestRequestItems_ = data;
    questFrameFlags_ = data.questFlags;
    questFrameTexts_.giver = data.npcGuid;  // 0x00c0d648 (0x0058c5a0)
    questGiverHeld_ = data.npcGuid;
    questFrameTexts_.title = data.title.empty() ? " " : data.title;
    questFrameTexts_.progress =data.completionText.empty() ? " " : data.completionText;
    // 0x0058ba80: the required items and the money to get; the reward slots
    // of the last details or reward packet stay.
    questFrameRewards_.required.clear();
    for (const auto& item : data.requiredItems)
        if (item.itemId != 0 && questFrameRewards_.required.size() < 6)
            questFrameRewards_.required.push_back(item);
    questFrameRewards_.moneyToGet = data.requiredMoney;
    questRequestItemsOpen_ = true;
    questRewardRequested_ = false;
    questPageLeft_ = false;
    gossipWindowOpen_ = false;
    questDetailsOpen_ = false;
    questDetailsOpenTime_ = std::chrono::steady_clock::time_point{};
    owner_.setQuestInteractionObject(data.npcGuid);

    // The panel shown when a quest is handed back before it is finished, or
    // when it asks for something in return. Its siblings QUEST_DETAIL and
    // QUEST_COMPLETE were both fired and this one was not, so the original
    // interface had the text for this step and no event to draw it on.
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("QUEST_PROGRESS", {});
    // 0x006d08f0: the giver's emote.
    queueGiverEmotes(data.npcGuid, data.emotes, true);

    // Query item names for required items
    for (const auto& item : data.requiredItems) {
        owner_.queryItemInfo(item.itemId, 0);
    }

    // Server-authoritative turn-in requirements
    for (auto& q : questLog_) {
        if (q.questId != data.questId) continue;
        q.complete = data.isCompletable();
        q.requiredItemCounts.clear();

        std::ostringstream oss;
        if (!data.completionText.empty()) {
            oss << data.completionText;
            if (!data.requiredItems.empty() || data.requiredMoney > 0) oss << "\n\n";
        }
        if (!data.requiredItems.empty()) {
            oss << "Required items:";
            for (const auto& item : data.requiredItems) {
                std::string itemLabel = "Item " + std::to_string(item.itemId);
                if (const auto* info = owner_.getItemInfo(item.itemId)) {
                    if (!info->name.empty()) itemLabel = info->name;
                }
                q.requiredItemCounts[item.itemId] = item.count;
                oss << "\n- " << itemLabel << " x" << item.count;
            }
        }
        if (data.requiredMoney > 0) {
            if (!data.requiredItems.empty()) oss << "\n";
            oss << "\nRequired money: " << formatCopperAmount(data.requiredMoney);
        }
        q.objectives = oss.str();
        break;
    }
}

void QuestHandler::handleQuestOfferReward(network::Packet& packet) {
    QuestOfferRewardData data;
    if (!QuestOfferRewardParser::parse(packet, data)) {
        LOG_WARNING("Failed to parse SMSG_QUESTGIVER_OFFER_REWARD");
        return;
    }
    clearPendingQuestAccept(data.questId);
    LOG_INFO("Quest offer reward: questId=", data.questId, " title=\"", data.title, "\"");
    if (pendingTurnInQuestId_ == data.questId) {
        pendingTurnInQuestId_ = 0;
    }
    currentQuestOfferReward_ = data;
    questFrameFlags_ = data.questFlags;
    questFrameTexts_.giver = data.npcGuid;  // 0x00c0d648 (0x0058c5a0)
    questGiverHeld_ = data.npcGuid;
    questFrameTexts_.title = data.title.empty() ? " " : data.title;
    questFrameTexts_.reward =data.rewardText.empty() ? " " : data.rewardText;
    writeQuestFrameRewards(data.fixedRewards, data.choiceRewards, data.rewardMoney, data.rewardXp,
                           data.rewardHonor, data.rewardTalents, data.rewardArenaPoints, data.rewardSpellId,
                           data.rewardSpellCastId, data.rewardTitleId);
    {
        // 0x0058dd50: the page's own slots and mask, then 0x0058d050.
        std::array<RewardFactionSlot, 5> slots{};
        for (size_t i = 0; i < slots.size(); ++i)
            slots[i] = {data.factionRewards[i].factionId, data.factionRewards[i].valueId,
                        data.factionRewards[i].override};
        processRewardFactions(slots, data.reputationMask);
    }
    questOfferRewardOpen_ = true;
    questPageLeft_ = false;
    questRequestItemsOpen_ = false;
    gossipWindowOpen_ = false;
    questDetailsOpen_ = false;
    questDetailsOpenTime_ = std::chrono::steady_clock::time_point{};
    owner_.setQuestInteractionObject(data.npcGuid);
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("QUEST_COMPLETE", {});
    // 0x006d0ab0: the giver's emotes.
    queueGiverEmotes(data.npcGuid, data.emotes, true);

    // Query item names for reward items
    for (const auto& item : data.choiceRewards)
        owner_.queryItemInfo(item.itemId, 0);
    for (const auto& item : data.fixedRewards)
        owner_.queryItemInfo(item.itemId, 0);
}

void QuestHandler::handleQuestConfirmAccept(network::Packet& packet) {
    size_t rem = packet.getRemainingSize();
    if (rem < 4) return;

    sharedQuestId_    = packet.readUInt32();
    sharedQuestTitle_ = packet.readString();
    if (packet.hasRemaining(8)) {
        sharedQuestSharerGuid_ = packet.readUInt64();
    }

    sharedQuestSharerName_.clear();
    auto entity = owner_.getEntityManager().getEntity(sharedQuestSharerGuid_);
    if (auto* unit = dynamic_cast<Unit*>(entity.get())) {
        sharedQuestSharerName_ = unit->getName();
    }
    if (sharedQuestSharerName_.empty()) {
        auto nit = owner_.getPlayerNameCache().find(sharedQuestSharerGuid_);
        if (nit != owner_.getPlayerNameCache().end())
            sharedQuestSharerName_ = nit->second;
    }
    pendingSharedQuest_ = true;
    // 0x0058bc50 keeps the quest (0x00c0d6a8) for ConfirmAcceptQuest, then
    // asks the name cache (0x0067d770) with no callback: a sharer whose name
    // is not known yet raises nothing, and nothing later does either. This
    // answered with the guid in hex as the name.
    if (sharedQuestSharerName_.empty()) {
        LOG_INFO("SMSG_QUEST_CONFIRM_ACCEPT: questId=", sharedQuestId_,
                 " sharer's name unknown - no QUEST_ACCEPT_CONFIRM (0x0058bc50)");
        return;
    }
    // No chat line: 0x006cbc50 -> 0x0058bc50 only raises QUEST_ACCEPT_CONFIRM,
    // whose popup says who and what. This printed an English line as well.
    // Who and what, in that order: uiparent.lua hands both straight to
    // StaticPopup_Show, whose text is "%s is starting %s". It picks between
    // two popups on whether the log is full, and answers the yes with
    // ConfirmAcceptQuest.
    owner_.fireAddonEvent("QUEST_ACCEPT_CONFIRM",
                          {sharedQuestSharerName_, sharedQuestTitle_});
    LOG_INFO("SMSG_QUEST_CONFIRM_ACCEPT: questId=", sharedQuestId_,
             " title=", sharedQuestTitle_, " sharer=", sharedQuestSharerName_);
}

uint64_t QuestHandler::queriedQuestBytes() const {
    namespace me = core::memory_estimate;
    uint64_t bytes = me::hashHeap(queriedQuests_);
    for (const auto& [id, q] : queriedQuests_) {
        const QuestLogEntry& r = q.record;
        bytes += me::stringHeap(q.title) + me::stringHeap(r.title) + me::stringHeap(r.objectives) +
                 me::stringHeap(r.description) + me::stringHeap(r.completionText) + me::stringHeap(r.endText);
        for (const std::string& s : r.objectiveTexts) bytes += me::stringHeap(s);
        bytes += me::hashHeap(r.killCounts) + me::hashHeap(r.itemCounts) + me::hashHeap(r.requiredItemCounts);
    }
    return bytes;
}

} // namespace game
} // namespace wowee
