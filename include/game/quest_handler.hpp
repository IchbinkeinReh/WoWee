#pragma once

#include "game/daily_quests.hpp"
#include "game/quest_log_rows.hpp"
#include "game/quest_progress.hpp"
#include "game/world_packets.hpp"
#include "game/opcode_table.hpp"
#include "game/handler_types.hpp"
#include "game/quest_poi_icons.hpp"
#include "game/npc_text.hpp"
#include "network/packet.hpp"
#include <array>
#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wowee {
namespace game {

class GameHandler;
enum class QuestGiverStatus : uint8_t;

class QuestHandler {
public:
    using PacketHandler = std::function<void(network::Packet&)>;
    using DispatchTable = std::unordered_map<LogicalOpcode, PacketHandler>;

    explicit QuestHandler(GameHandler& owner);

    void registerOpcodes(DispatchTable& table);

    // --- Public API (delegated from GameHandler) ---

    // NPC Gossip
    void selectGossipOption(uint32_t optionId, const std::string& code = "");
    void selectGossipQuest(uint32_t questId);
    void acceptQuest();
    /// `announce` fires QUEST_FINISHED, which is what closes FrameXML's
    /// quest frame. False when the interface is the one closing it.
    void declineQuest(bool announce = true);
    /// DeclineQuest (0x0058d5c0 -> 0x0058ce00), from a quest's page, its progress or its reward: back
    /// to the giver's list, where it has one - the page stays until that comes -, else closed.
    void leaveQuestPage();
    /// Clear the open detail page and tell the interface it is done, so the
    /// quest frame closes. Accepting a quest dismisses the page the same as
    /// declining it does - the interface only closes on QUEST_FINISHED, and
    /// the accept path used to reset the state without firing it, so this
    /// client's own window shut and FrameXML's stayed open.
    void dismissQuestDetails(bool announce = true);
    void closeGossip();
    /// The quest frame's greeting list let go as any quest page is
    /// (0x0058ca70): the giver cleared and QUEST_FINISHED, which hides
    /// QuestFrame - also for a giver held with no page up (after
    /// GetQuestReward). Nothing where no giver is held.
    void closeQuestGreeting();
    /// Lets the giver (0x00c0d648) go and says QUEST_FINISHED (0x121) if one
    /// was held (0x0058ca70(0, ...)).
    void releaseQuestGiver();
    void offerQuestFromItem(uint64_t itemGuid, uint32_t questId);

    [[nodiscard]] bool isGossipWindowOpen() const { return gossipWindowOpen_; }
    /// The unit whose gossip is held (0x00c016f0), 0 for none.
    [[nodiscard]] uint64_t gossipUnit() const { return gossipHeld_; }
    [[nodiscard]] const GossipMessageData& getCurrentGossip() const { return currentGossip_; }
    /// The gossip tables as GetNumGossipOptions / GetGossipOptions /
    /// GetGossipAvailableQuests / GetGossipActiveQuests / GetGossipText read
    /// them (0x0058a920 / 0x0058a9e0 / 0x0058a5d0... / 0x0058a900): written by
    /// every SMSG_GOSSIP_MESSAGE (0x0058b1b0), the options and quests emptied
    /// when an option is chosen (0x0058af10 -> 0x0058a7b0) and on leaving the
    /// world (0x0058ab20); the window's close, SMSG_GOSSIP_COMPLETE and a quest
    /// giver's list leave them.
    [[nodiscard]] const GossipMessageData& gossipTables() const { return gossipTables_; }
    /// GetGossipText's buffer (0x00c00ef0): the text the last gossip window
    /// shown was written with - tokens and language applied - kept after the
    /// window closes and never emptied.
    [[nodiscard]] const std::string& gossipText() const { return gossipText_; }
    /// What a quest giver says over its list of quests, from
    /// SMSG_QUESTGIVER_QUEST_LIST. Empty when the window came from gossip
    /// instead, which carries its text as an npc-text id rather than inline.
    [[nodiscard]] const std::string& getQuestGreeting() const { return questGreeting_; }
    /// The quest window's texts, kept after it closes (QuestFrameTexts).
    [[nodiscard]] const QuestFrameTexts& questFrameTexts() const { return questFrameTexts_; }
    /// The quest window's item slots and numbers, kept after it closes.
    [[nodiscard]] const QuestFrameRewards& questFrameRewards() const { return questFrameRewards_; }
    /// The quest giver's list (QUEST_GREETING) is the window open.
    [[nodiscard]] bool isQuestGreetingOpen() const { return gossipWindowOpen_ && gossipIsQuestGreeting_; }

    // Quest details
    /// Whether a quest giver's detail page is up. True from the moment the
    /// packet lands.
    ///
    /// It used to stay false for a hundred milliseconds after the details
    /// arrived, to give the item queries fired alongside them time to come
    /// back. That delay belonged to *this* client's own window, which draws
    /// reward icons and wants their names first - but it gated every reader,
    /// and the interface asks the instant it is told.
    ///
    /// What that cost: QUEST_DETAIL fires as the packet is handled, FrameXML
    /// runs QuestInfo_Display, and QuestInfo_ShowRewards asks how many rewards
    /// there are. For a hundred milliseconds the answer was none - so it hid
    /// the rewards block and returned nil, and a nil return is what tells
    /// QuestInfo_Display not to reparent it. The delay then expired, something
    /// called QuestInfo_ShowRewards directly, and it filled the block in and
    /// showed it - still parented to UIParent, still at the position its XML
    /// gave it. The reward list appeared in the middle of the screen, outside
    /// the quest frame, and closing the frame did not take it away because it
    /// was never inside it.
    [[nodiscard]] bool isQuestDetailsOpen() const { return questDetailsOpen_; }

    /// Whether the item queries sent when the details arrived have had time to
    /// answer. Only this client's own quest window asks: it draws the reward
    /// icons itself and they are blank until the names land. The interface
    /// does not, because FrameXML redraws when the item info event arrives.
    [[nodiscard]] bool questDetailsItemInfoReady() const {
        return questDetailsOpenTime_ == std::chrono::steady_clock::time_point{} ||
               std::chrono::steady_clock::now() >= questDetailsOpenTime_;
    }
    [[nodiscard]] const QuestDetailsData& getQuestDetails() const { return currentQuestDetails_; }
    /// The flags of the quest the quest frame last showed (DAT_00c0d6b4):
    /// details, progress and reward each set them (0x0058dd50, 0x0058ba80).
    [[nodiscard]] uint32_t getQuestFrameFlags() const { return questFrameFlags_; }

    // Gossip / quest map POI markers (aliased from handler_types.hpp)
    using GossipPoi = game::GossipPoi;
    [[nodiscard]] const std::vector<GossipPoi>& getGossipPois() const { return gossipPois_; }
    [[nodiscard]] const GossipPoi* gossipPoint() const;
    void dropGossipPoint();
    /// The gossip point let go once its 480 s have run out, the map's areas
    /// drawn again (0x007f5ba0 -> 0x0050f490, WORLD_MAP_UPDATE).
    void lapseGossipPoint();
    /// The gossip's point goes with the map; the quests' places, each with its own map, stay.
    void clearGossipPois() {
        std::erase_if(gossipPois_, [](const GossipPoi& p) { return p.questObjectiveIndex == -2; });
    }
    /// All of them, with the character (0x005e70d0).
    void clearPois() {
        gossipPois_.clear();
        questPoiIcons_.clear();
    }
    /// The console's UpdatePOI (0x005e7170 -> 0x005e70d0): every quest's
    /// points of interest dropped and asked for again, the whole log in one
    /// CMSG_QUEST_POI_QUERY (0x005e6940).
    void refreshQuestPois();
    /// 0x005e6940's POI half, once a frame when owed: skipped while quests of
    /// the last run are still awaited from the cache (0x00c23af4; 0x005de8f0
    /// runs it again when the last arrives). Otherwise the log's quests in slot
    /// order that are cached and have no POI table entry (0x005e28b0) go in
    /// one CMSG_QUEST_POI_QUERY, and the uncached ones are awaited (T491).
    void flushQuestPoiQueries();
    /// 0x005e6940(1) now (the flush above with the rebuild owed); a log
    /// without the WotLK slot layout only re-asks the clock.
    void runQuestLogRebuild();
    /// The client's 25-entry quest POI icon list, filled from
    /// SMSG_QUEST_POI_QUERY_RESPONSE (0x005e7370) for every map.
    [[nodiscard]] QuestPoiIconList& questPoiIcons() { return questPoiIcons_; }

    // Quest turn-in
    [[nodiscard]] bool isQuestRequestItemsOpen() const { return questRequestItemsOpen_; }
    [[nodiscard]] const QuestRequestItemsData& getQuestRequestItems() const { return currentQuestRequestItems_; }
    void completeQuest();
    void closeQuestRequestItems(bool announce = true);

    [[nodiscard]] bool isQuestOfferRewardOpen() const { return questOfferRewardOpen_; }
    [[nodiscard]] const QuestOfferRewardData& getQuestOfferReward() const { return currentQuestOfferReward_; }
    void chooseQuestReward(uint32_t rewardIndex);
    /// The realm refused the quest step (QUEST_INVALID, QUEST_FAILED): the quest
    /// frame is let go as 0x0058ca70(0, ...) does - QUEST_FINISHED.
    void endQuestFrameByRealm();
    /// Declining or closing a player's quest page: MSG_QUEST_PUSH_RESULT 3 to
    /// the sharer (0x0058ca70 with its third argument).
    void tellQuestSharerDeclined();
    void closeQuestOfferReward(bool announce = true);

    // Quest log
    struct QuestLogEntry {
        uint32_t questId = 0;
        std::string title;
        std::string objectives;
        /// What the quest giver says, drawn above the objectives in the log.
        std::string description;
        /// Shown once every objective is done, in place of the objective list.
        std::string completionText;
        /// The quest's EndText, the fourth string of its query response: the
        /// line an exploration or event objective is written as ("Erkundet den
        /// Kral"). Empty for most quests. It is the record's 512-byte buffer at
        /// +0x1a24 - between the two 3000-byte texts (objectives, details) and
        /// the completed line - which the objective list opens with
        /// (quest_objectives.hpp).
        std::string endText;
        /// The spell the quest offers as a reward, or zero.
        uint32_t rewardSpellId = 0;
        uint32_t rewardSpellCastId = 0;
        uint32_t rewardXPId = 0;  // QuestXP.dbc column; reward XP = that column at this quest's level
        uint32_t rewardHonor = 0;
        /// The quest's honour multiplier, kept because the client's honour answer
        /// is the addition plus that number converted by 0.1 (0x005e4b70) - see
        /// game/quest_rewards.hpp.
        float rewardHonorMultiplier = 0.0f;
        uint32_t rewardTalents = 0;
        uint32_t rewardArenaPoints = 0;
        uint32_t rewardTitleId = 0;  // CharTitles.dbc id of an awarded title, 0 = none
        struct FactionReward { uint32_t factionId = 0; int32_t valueId = 0; int32_t override = 0; };
        std::array<FactionReward, 5> factionRewards{};
        /// RewardReputationMask: bit i keeps factionRewards[i] from spilling over.
        uint32_t reputationMask = 0;
        int32_t level = 0;   // quest level from query response; 0 = unknown, -1 = player-scaling
        int32_t minLevel = 0;   // MinLevel, the WotLK query's fourth dword (cache record +0xc)
        // ZoneOrSort from query response: >0 = AreaTable zone id, <0 = QuestSort.dbc
        // category (negated), 0 = unknown
        int32_t zoneOrSort = 0;
        bool complete = false;
        /// A timed quest that ran out, or one the server failed. Read from the
        /// bit beside `complete` in the same quest-slot field.
        bool failed = false;
        /// The quest log row's own failed mark (0x00c237bc): set by the client
        /// when GetQuestTimers finds the timer run out (0x005e6240 ->
        /// 0x005e57e0) or SMSG_QUESTUPDATE_FAILEDTIMER names it (0x005e5840),
        /// never for a complete quest. IsCurrentQuestFailed and
        /// GetQuestLogTitle read it beside the state bit.
        bool timerFailed = false;
        [[nodiscard]] bool failedInLog() const { return failed || timerFailed; }
        std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> killCounts;
        std::unordered_map<uint32_t, uint32_t> itemCounts;
        std::unordered_map<uint32_t, uint32_t> requiredItemCounts;
        struct KillObjective {
            int32_t npcOrGoId = 0;
            uint32_t required = 0;
        };
        std::array<KillObjective, 4> killObjectives{};
        struct ItemObjective {
            uint32_t itemId = 0;
            uint32_t required = 0;
        };
        std::array<ItemObjective, 6> itemObjectives{};
        // The quest's start item - "SrcItemId" on the wire - which is the
        // usable item some quests hand you and the watch frame draws a button
        // for. Zero when the quest has none, which is most of them.
        uint32_t sourceItemId = 0;
        /// The kill records' source items (ReqSourceId, the cache's +0x1c74):
        /// what a quest hands over for an objective, not an objective itself.
        /// The reference does read them as inventory, though - the item-drop
        /// pair and the leaderboard's intermediate-item line both count how many
        /// the player carries - which is what the counts beside them are for.
        std::array<uint32_t, 4> objectiveSourceItems{};
        /// How many of each source item is wanted (ReqSourceCount, the cache's
        /// +0x1c84). Carried alongside rather than paired up, because the
        /// reference's arrays are parallel in the record too.
        std::array<uint32_t, 4> objectiveSourceCounts{};
        /// ObjectiveText1-4: the name the log gives a kill or object slot
        /// instead of its target's (GetQuestLogLeaderBoard, 0x005e1460).
        std::array<std::string, 4> objectiveTexts{};
        /// Flags, PlayersSlain and the reputation objectives' factions, as
        /// QuestQueryRewardsData carries them.
        uint32_t questFlags = 0;
        uint32_t playersSlain = 0;
        uint32_t repObjectiveFaction = 0;
        uint32_t repObjectiveFaction2 = 0;
        /// The reputation the first objective faction asks for (RequiredMinRepValue).
        int32_t repObjectiveValue = 0;
        int32_t  rewardMoney = 0;
        /// The same money at the level cap, the word beside it on the wire. The
        /// reward panel pays this instead when the player's level is not below
        /// PLAYER_FIELD_MAX_LEVEL and it is at least as large as the reward amount
        /// (0x005e48f0) - the floor that gives a grey quest a payout at the cap.
        /// Zero where the layout was never counted (classic, TBC).
        int32_t  rewardMoneyMaxLevel = 0;
        std::array<QuestRewardItem, 4> rewardItems{};
        std::array<QuestRewardItem, 6> rewardChoiceItems{};
    };
    [[nodiscard]] const std::vector<QuestLogEntry>& getQuestLog() const { return questLog_; }
    /// Mutable access for the headless harness to seed a quest with text the
    /// server would otherwise supply, so the quest-log flow can be driven and
    /// drawn without a running realm. Not used on the live path.
    std::vector<QuestLogEntry>& questLogRef() { return questLog_; }

    /// GetQuestItemInfo asked for an item whose record is still out: its answer
    /// raises QUEST_ITEM_UPDATE (0x0058d190 hands its lookup 0x0058b8f0 to call
    /// back). Nobody else's answer does - the frame takes the event as a reason
    /// to draw its rewards again, with none of them chosen.
    void awaitQuestItem(uint32_t itemId) { questItemsAwaited_.insert(itemId); }
    /// GetQuestLogRewardInfo/GetQuestLogChoiceInfo asked for an item still
    /// out: its answer raises QUEST_LOG_UPDATE (their lookup's callback
    /// 0x005dea40 -> 0x00615020(0x125)), so the log draws its rewards again.
    void awaitLogRewardItem(uint32_t itemId) { logRewardItemsAwaited_.insert(itemId); }
    void questItemAnswered(uint32_t itemId);
    /// The log as the interface counts it, headers and all (quest_log_rows.hpp).
    [[nodiscard]] QuestLogRows<QuestLogEntry> questLogRows() const;
    /// The headers folded away, by zoneOrSort.
    std::set<int32_t>& collapsedQuestGroups() { return collapsedQuestGroups_; }
    /// A quest's place there, from one, or zero if it is not in the log: what
    /// QUEST_WATCH_UPDATE and QUEST_ACCEPTED name it by (0x005deeb0).
    [[nodiscard]] int questLogIndexOf(uint32_t questId) const { return questLogRows().indexOf(questId); }
    // Seconds left on every timed quest, paired with its quest id, in quest log
    // order. The last field of each PLAYER_QUEST_LOG slot is when the quest
    // fails, as a Unix timestamp; zero means the quest is not timed.
    [[nodiscard]] std::vector<std::pair<uint32_t, uint32_t>> getQuestTimers() const;
    // 0x005e6240's first half: each timed quest (no failed bit, not marked)
    // whose timer has run out and that is not complete is marked failed
    // (timerFailed), ERR_QUEST_FAILED_S names it, and QUEST_LOG_UPDATE
    // follows once if any was. GetQuestTimers calls this before it reads.
    void expireQuestTimers();
    // 0x005e4320: the seconds left on one PLAYER_QUEST_LOG slot's timer, less
    // one and never under zero; none where the slot has no timer or its state
    // says failed (bit 2).
    [[nodiscard]] std::optional<uint32_t> questSlotTimeLeft(int slot) const;
    // Server-side quest log capacity: 20 slots in Vanilla/Turtle, 25 from TBC on
    [[nodiscard]] int maxQuestLogSlots() const;
    // QuestSort.dbc name ("Seasonal", class/profession sorts, ...) for negative
    // ZoneOrSort values; empty if unknown
    const std::string& getQuestSortName(uint32_t sortId);
    /// The quest's QuestInfo name, its tag ("Elite", "Group", ...), empty
    /// for none or a quest not queried (0x005e0070).
    const std::string& questTagName(uint32_t questId);
    /// /mem: the quest answers kept (queriedQuests_), and an estimate of
    /// their bytes (node, record, strings).
    [[nodiscard]] size_t queriedQuestCount() const { return queriedQuests_.size(); }
    [[nodiscard]] uint64_t queriedQuestBytes() const;
    /// What the quest cache (0x0067de90) holds for a quest whose query has
    /// answered, as a log entry without progress; null for one never answered.
    [[nodiscard]] const QuestLogEntry* questCacheRecord(uint32_t questId) const {
        const auto it = queriedQuests_.find(questId);
        return it != queriedQuests_.end() && it->second.record.questId != 0 ? &it->second.record
                                                                              : nullptr;
    }
    /// The quest's suggested group size, 0 for none (0x005ded30).
    uint32_t questSuggestedPlayers(uint32_t questId) const {
        const auto it = queriedQuests_.find(questId);
        return it != queriedQuests_.end() ? it->second.suggestedPlayers : 0u;
    }

    /// The table's number for a quest: QuestXP.dbc read at a level row, in the
    /// column its XP-difficulty index selects. Zero when the level or index is
    /// unknown (index 0 is genuinely no XP), so the reward panel simply omits the
    /// line, as it does for a quest that gives none. This is the raw row value -
    /// the level damping, the rounding and the level-cap gate that decide what the
    /// panel finally prints are in game/quest_rewards.hpp, because they are the same
    /// rules the client's own binding runs (0x005e0420 then 0x005e49b0).
    uint32_t getQuestRewardXP(int32_t level, uint32_t xpDifficulty);

    /// The reputation a quest reward shows for one faction entry: the override
    /// in hundredths when set, otherwise QuestFactionReward.dbc read at the
    /// value index (row 1 for a gain, row 2 for a loss), the same as
    /// AzerothCore's Player::RewardReputation display value.
    int32_t getQuestRewardReputation(int32_t valueId, int32_t override);

    /// One reputation slot of a quest reward: faction, value index, override.
    struct RewardFactionSlot { uint32_t factionId = 0; int32_t valueId = 0; int32_t override = 0; };
    /// 0x0058d050: works the reward panel's reputation lines out of five
    /// slots and the no-spill mask, against the standings of this moment, and
    /// keeps them (0x00c0173c count, 0x00c01840 factions, 0x00c01818 amounts)
    /// until the next call. Called for a details or reward page (0x0058dd50)
    /// and by ProcessQuestLogRewardFactions (0x005df8a0).
    void processRewardFactions(const std::array<RewardFactionSlot, 5>& slots, uint32_t mask);
    /// The kept lines: (faction id, amount in hundredths), at most ten.
    [[nodiscard]] const std::vector<std::pair<uint32_t, int32_t>>& rewardFactionLines() const {
        return rewardFactionLines_;
    }
    /// SelectQuestLogEntry (0x005dffa0): the selection is the quest's id
    /// (0x00c23ad8), that of the quest in the row - a header's leaves it as it
    /// is, and a row off either end clears it. What happens to the list after
    /// that (0x005e6940) does not touch it.
    void selectQuestLogRow(int index);
    [[nodiscard]] uint32_t selectedQuestId() const { return selectedQuestId_; }
    /// The selected quest's place in the list as it is now, from one; 0 for
    /// none and for one no longer in it (0x005debd0).
    [[nodiscard]] int getSelectedQuestLogIndex() const {
        return selectedQuestId_ != 0 ? questLogIndexOf(selectedQuestId_) : 0;
    }
    /// The selected quest: its entry in the log, or what the quest cache has
    /// of it (0x0067de90). Null for none.
    [[nodiscard]] const QuestLogEntry* selectedQuest() const;
    void abandonQuest(uint32_t questId);
    void shareQuestWithParty(uint32_t questId);
    bool requestQuestQuery(uint32_t questId, bool force = false);
    // Tracker membership deliberately lives on GameHandler, not here: it is
    // what the HUD, the Lua watch bindings and the saved character config all
    // read, and this handler's own quest code reaches it via
    // owner_.setQuestTracked(). A second copy here would answer only to
    // whoever wrote it.
    [[nodiscard]] bool isQuestQueryPending(uint32_t questId) const {
        return pendingQuestQueryIds_.count(questId) > 0;
    }
    void clearQuestQueryPending(uint32_t questId) { pendingQuestQueryIds_.erase(questId); }

    // Quest giver status (! and ? markers)
    [[nodiscard]] QuestGiverStatus getQuestGiverStatus(uint64_t guid) const;
    [[nodiscard]] const std::unordered_map<uint64_t, QuestGiverStatus>& getNpcQuestStatuses() const { return npcQuestStatus_; }
    /// The daily quests done, of the player's fields (0x0058db30), and the line
    /// said as they change.
    [[nodiscard]] int dailyQuestsDone() const;
    void dailyQuestsChanged();

    // Shared quest
    [[nodiscard]] bool hasPendingSharedQuest() const { return pendingSharedQuest_; }
    [[nodiscard]] uint32_t getSharedQuestId() const { return sharedQuestId_; }
    [[nodiscard]] const std::string& getSharedQuestTitle() const { return sharedQuestTitle_; }
    [[nodiscard]] const std::string& getSharedQuestSharerName() const { return sharedQuestSharerName_; }
    void acceptSharedQuest();
    void declineSharedQuest();

    // --- Internal helpers called from GameHandler ---
    [[nodiscard]] bool hasQuestInLog(uint32_t questId) const;
    [[nodiscard]] int findQuestLogSlotIndexFromServer(uint32_t questId) const;
    /// Progress kept for objectives the quest turns out not to have, dropped.
    void keepQuestProgressWithin(QuestLogEntry& q);
    /// The names and icons the log draws a quest with, asked for.
    void queryQuestNames(const QuestLogEntry& q);
    void addQuestToLocalLogIfMissing(uint32_t questId, const std::string& title, const std::string& objectives);
    bool resyncQuestLogFromServerSlots(bool forceQueryMetadata);
    void applyQuestStateFromFields(const FlatFieldMap& fields);
    /// The log's quests from the slots, when the slots changed (slotQuestIds_).
    void syncQuestLogMembershipFromSlots(const FlatFieldMap& fields, uint16_t ufQuestStart, uint8_t qStride);
    void applyPackedKillCountsFromFields(QuestLogEntry& quest);
    // Reconcile collect-item objective progress against the player's actual
    // bag contents. In 3.3.5a the server does not push item objective counts
    // (unlike kill credit, which arrives packed in the quest-log update
    // fields) - the authentic client derives them by counting matching item
    // IDs in the bags. Called after every inventory rebuild. `carriedCounts`
    // maps itemId -> total quantity currently held across backpack + bags.
    void reconcileItemObjectivesFromInventory(
        const std::unordered_map<uint32_t, uint32_t>& carriedCounts);
    void clearPendingQuestAccept(uint32_t questId);
    void triggerQuestAcceptResync(uint32_t questId, const char* reason);

    // Pending quest accept timeout state (used by GameHandler::update)
    std::unordered_map<uint32_t, float>& pendingQuestAcceptTimeoutsRef() { return pendingQuestAcceptTimeouts_; }
    std::unordered_map<uint32_t, uint64_t>& pendingQuestAcceptNpcGuidsRef() { return pendingQuestAcceptNpcGuids_; }
    // (login quest resync state lives in GameHandler, which drives its timing)

    // Direct state access for vendor/gossip interaction in GameHandler
    bool& gossipWindowOpenRef() { return gossipWindowOpen_; }
    GossipMessageData& currentGossipRef() { return currentGossip_; }
    std::unordered_map<uint64_t, QuestGiverStatus>& npcQuestStatusRef() { return npcQuestStatus_; }

    /// Everything this handler holds about the character that is leaving.
    ///
    /// The reset path used to clear GameHandler's same-named members, which
    /// are dead: every reader forwards here. So a character switch left the
    /// previous character's quest log and quest-giver marks in place until the
    /// server happened to overwrite them.
    /// Tell the interface a quest moved - see the definition for why the
    /// three events go together.
    void announceQuestLogChanged(uint32_t questId, bool watchUpdate = true);
    /// A quest put in a log slot - a new one, or a failed one taken again
    /// (0x006df370): announced once the quest is known, else when its query
    /// answers (0x006df2b0).
    void noteQuestAdded(uint32_t questId);
    /// ERR_QUEST_ACCEPTED_S in chat with its sound, the group quest's and
    /// the fourth quest's tutorials, then QUEST_ACCEPTED with the log index.
    void announceQuestAdded(uint32_t questId);
    void announceQuestItemPushed(uint32_t itemId, uint32_t count, uint32_t totalCount,
                                 const std::string& itemName);
    /// What SMSG_QUESTGIVER_QUEST_COMPLETE carried (0x006d1110), kept for
    /// 0x006d0e10 until the quest cache holds the quest.
    struct TurnIn {
        bool rewards = false;     // the WotLK fields were there
        uint32_t xp = 0, money = 0;
        bool extra = false;       // honour, talents, arena points were there
        int32_t honor = 0, talents = 0, arena = 0;
        uint32_t chosenItemId = 0;   // 0x00c0d66c
    };
    /// 0x006d0e10: the turn-in told from the quest cache record - the
    /// completed line, its sound, the reward lines and items, then the page
    /// closed (0x0058ca70) or kept for the next quest of the chain.
    void announceTurnIn(uint32_t questId, const TurnIn& turnIn);

    void clearQuestStateForCharacterSwitch() {
        poiLogRebuildWanted_ = false;
        poiAwaitedQuests_.clear();
        slotQuestIds_.fill(0);
        slotQuestStates_.fill(0);
        slotsSeen_ = false;
        questSlotWatch_.clear();
        questItemsAwaited_.clear();
        logRewardItemsAwaited_.clear();
        pendingQuestAddedNotices_.clear();
        pendingTurnIns_.clear();
        questLog_.clear();
        selectedQuestId_ = 0;  // 0x005e71a0
        pendingQuestQueryIds_.clear();
        npcQuestStatus_.clear();
        questFrameTexts_ = QuestFrameTexts{};
        questGiverHeld_ = 0;  // 0x0058b940, nothing said
        gossipTables_.options.clear();  // 0x0058ab20 -> 0x0058a7b0
        gossipTables_.quests.clear();
        // 0x0058b940: the slots (0x0058b7d0) and the money to get; the reward
        // money and experience globals stay.
        questFrameRewards_.rewards.clear();
        questFrameRewards_.choices.clear();
        questFrameRewards_.required.clear();
        questFrameRewards_.moneyToGet = 0;
    }

    /// 0x006d50c0: every quest giver's status asked at once, a bare
    /// CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY.
    void queryAllQuestGiverStatuses();
    /// 0x005e1250: an item object of the player's made (0x0070aa40), gone
    /// (0x0070afc0) or with a new stack count (0x00707720). When a quest of
    /// the log wants that item (its record's six item words, +0x1c44),
    /// QUEST_LOG_UPDATE and every quest giver's status asked again - once,
    /// for the first such quest.
    void questItemMoved(uint32_t itemEntry);

private:

    // --- Packet handlers ---
    void handleGossipMessage(network::Packet& packet);
    void handleQuestgiverQuestList(network::Packet& packet);
    void classifyGossipQuests(bool updateQuestLog);
    void handleGossipComplete(network::Packet& packet);
    void handleNpcTextUpdate(network::Packet& packet);
    void handleQuestPoiQueryResponse(network::Packet& packet);
    void handleQuestDetails(network::Packet& packet);
    void handleQuestRequestItems(network::Packet& packet);
    void handleQuestOfferReward(network::Packet& packet);
    void handleQuestConfirmAccept(network::Packet& packet);

    GameHandler& owner_;

    // --- State ---
    // Gossip
    uint64_t gossipPointDropped_ = 0;
    bool gossipWindowOpen_ = false;
    /// The unit whose gossip is held (0x00c016f0), from SMSG_GOSSIP_MESSAGE
    /// to the GOSSIP_CLOSED that lets it go; 0 when none is.
    uint64_t gossipHeld_ = 0;
    void endGossip();
    /// GOSSIP_SHOW held back until the greeting's text has arrived.
    bool gossipShowAwaitingText_ = false;
    /// The gossip window is the quest giver's greeting list (0x0058c5a0),
    /// which counts as an open quest window.
    bool gossipIsQuestGreeting_ = false;
    GossipMessageData currentGossip_;
    GossipMessageData gossipTables_;
    std::string questGreeting_;
    QuestFrameTexts questFrameTexts_;
    /// The quest frame's giver (0x00c0d648), stored with every quest page and
    /// the giver's list (0x0058c5a0) and let go by 0x0058ca70(0) / AcceptQuest
    /// - which raise QUEST_FINISHED only when one is held. It stays held after
    /// GetQuestReward until the turn-in (or a close) lets it go.
    uint64_t questGiverHeld_ = 0;
    QuestFrameRewards questFrameRewards_;
    /// 0x0058dd50's part of it, for the details and the reward packet alike.
    void writeQuestFrameRewards(const std::vector<QuestRewardItem>& rewards,
                                const std::vector<QuestRewardItem>& choices,
                                int32_t money, uint32_t xp, uint32_t honor,
                                uint32_t talents, uint32_t arenaPoints,
                                uint32_t spell, uint32_t spellCast, uint32_t title);
    std::vector<GossipPoi> gossipPois_;
    QuestPoiIconList questPoiIcons_;

    // Quest details
    bool questDetailsOpen_ = false;
    bool questPageLeft_ = false;   ///< 0x00c0d6ac: the giver has been asked for its list again
    /// The page left closes for what the giver shows instead.
    void closeLeftQuestPage();
    std::chrono::steady_clock::time_point questDetailsOpenTime_{};
    QuestDetailsData currentQuestDetails_;
    uint32_t questFrameFlags_ = 0;

    // Quest turn-in
    bool questRequestItemsOpen_ = false;
    /// CompleteQuest sent from the progress page shown (0xc0d6ac): no
    /// second request until a new page comes.
    bool questRewardRequested_ = false;
    QuestRequestItemsData currentQuestRequestItems_;
    uint32_t pendingTurnInQuestId_ = 0;
    /// The reward item GetQuestReward chose, said at the turn-in (0xc0d66c).
    uint32_t chosenRewardItemId_ = 0;
    // QuestSort.dbc names, loaded lazily
    std::unordered_map<uint32_t, std::string> questSortNames_;
    bool questSortDbcLoaded_ = false;
    std::unordered_map<uint32_t, std::string> questInfoNames_;
    bool questInfoDbcLoaded_ = false;
    // QuestXP.dbc, keyed by level; each row is the ten difficulty columns.
    std::unordered_map<int32_t, std::array<uint32_t, 10>> questXpByLevel_;
    bool questXpDbcLoaded_ = false;
    // QuestFactionReward.dbc, keyed by row id (1 = gains, 2 = losses); each row
    // is the ten value columns the reputation index reads.
    std::unordered_map<int32_t, std::array<int32_t, 10>> questFactionRew_;
    bool questFactionRewDbcLoaded_ = false;

    std::unordered_map<uint32_t, float> pendingQuestAcceptTimeouts_;
    /// The quest each of the 25 log slots held at the last player update
    /// (PLAYER_QUEST_LOG_START, 0 empty): a change is a quest taken or
    /// dropped, by whatever means, and the log follows it
    /// (applyQuestStateFromFields).
    std::array<uint32_t, 25> slotQuestIds_{};
    /// Each slot's state word at the last update, and whether the slots were
    /// seen at all - the first sight of them (the player's create) is only
    /// noted, as the client's watchers are not called for it.
    std::array<uint32_t, 25> slotQuestStates_{};
    bool slotsSeen_ = false;
    QuestSlotWatch questSlotWatch_;
    std::unordered_set<uint32_t> questItemsAwaited_;
    std::unordered_set<uint32_t> logRewardItemsAwaited_;
    std::set<int32_t> collapsedQuestGroups_;
    /// What SMSG_QUEST_QUERY_RESPONSE told of a quest: its QuestInfo type
    /// (+0x14) and title.
    struct QueriedQuest {
        uint32_t type = 0;
        /// SuggestedPlayers (+0x18 of the client's record).
        uint32_t suggestedPlayers = 0;
        std::string title;
        /// The rest of the query answer, laid out as a log entry with no
        /// progress in it: what a quest link's tooltip is built from
        /// (0x00622960 reads the quest cache 0x0067de90, not the log).
        QuestLogEntry record;
    };
    std::unordered_map<uint32_t, QueriedQuest> queriedQuests_;
    std::unordered_set<uint32_t> pendingQuestAddedNotices_;
    /// Turn-ins of quests the cache did not hold yet (0x0067de90 with
    /// 0x006d0e10 to call back); told when the query answers, dropped without
    /// a record.
    std::unordered_map<uint32_t, TurnIn> pendingTurnIns_;
    /// DAT_00c9eb08: quests added this session while tutorial 0x14 waits.
    uint32_t questsAddedCount_ = 0;
    std::unordered_map<uint32_t, uint64_t> pendingQuestAcceptNpcGuids_;
    /// The details' title and objectives of an accept waiting for its log
    /// slot: the quest enters the log only when the slot field comes (T582).
    std::unordered_map<uint32_t, std::pair<std::string, std::string>> pendingQuestAcceptTexts_;
    bool questOfferRewardOpen_ = false;
    QuestOfferRewardData currentQuestOfferReward_;
    /// processRewardFactions' result (0x00c0173c / 0x00c01840 / 0x00c01818).
    std::vector<std::pair<uint32_t, int32_t>> rewardFactionLines_;

    // Quest log
    std::vector<QuestLogEntry> questLog_;
    uint32_t selectedQuestId_ = 0;
    std::unordered_set<uint32_t> pendingQuestQueryIds_;
    /// The quest log changed, or the last quest the rebuild waited for came
    /// into the cache: the POI half of 0x005e6940 is owed (T491).
    bool poiLogRebuildWanted_ = false;
    /// The log quests the last rebuild found missing from the cache
    /// (0x00c23af4 counts them); while any is awaited a rebuild is skipped.
    std::unordered_set<uint32_t> poiAwaitedQuests_;

    // Quest giver status per NPC
    std::unordered_map<uint64_t, QuestGiverStatus> npcQuestStatus_;
    DailyQuestLine dailyQuestLine_;

    // NPC gossip text cache (textId → its eight options)
    std::unordered_map<uint32_t, npc_text::NpcText> npcTextCache_;
    /// The greeting option last chosen (0x0058ac30), as written to 0x00c00ef0.
    std::string gossipText_;
    /// 0x0058ac30: false when the text has no option to show - the window
    /// is then let go (0x0058a550(0)) and not shown.
    bool chooseGossipText();
    /// GOSSIP_SHOW for the window's text, or its close when there is none.
    void showGossipWithText();
    /// 0x0071a260 on a quest giver that is a unit (and, without
    /// `playersToo`, not a player).
    void queueGiverEmotes(uint64_t guid, const std::vector<DialogEmote>& emotes, bool playersToo);

    // Shared quest state
    bool        pendingSharedQuest_       = false;
    uint32_t    sharedQuestId_            = 0;
    std::string sharedQuestTitle_;
    std::string sharedQuestSharerName_;
    uint64_t    sharedQuestSharerGuid_    = 0;
};

} // namespace game
} // namespace wowee
