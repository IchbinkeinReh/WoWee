#pragma once
/**
 * handler_types.hpp - Shared struct definitions used by GameHandler and domain handlers.
 *
 * These types were previously duplicated across GameHandler, SpellHandler, SocialHandler,
 * ChatHandler, QuestHandler, and InventoryHandler.  Now they live here at namespace scope,
 * and each class provides a `using` alias for backward compatibility
 * (e.g. GameHandler::TalentEntry  ==  game::TalentEntry).
 */

#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace wowee {
namespace game {

// ---- Talent DBC data ----

struct TalentEntry {
    uint32_t talentId = 0;
    uint32_t tabId = 0;
    uint8_t row = 0;
    uint8_t column = 0;
    uint32_t rankSpells[5] = {};
    uint32_t prereqTalent[3] = {};
    uint8_t prereqRank[3] = {};
    uint8_t maxRank = 0;
    /// Talent.dbc Flags: 0x1 is GetTalentInfo's isExceptional (0x005c7800).
    uint32_t flags = 0;
    /// Talent.dbc RequiredSpellId (+0x50): a spell the talent asks to be
    /// known first (0x006224f0's ITEM_REQ_SKILL). 0 = none.
    uint32_t requiredSpell = 0;
};

struct TalentTabEntry {
    uint32_t tabId = 0;
    std::string name;
    uint32_t classMask = 0;
    /// The pet talent types it is the tree of (bit = CreatureFamily's
    /// PetTalentType); zero for a class's tab.
    uint32_t petTalentMask = 0;
    uint8_t orderIndex = 0;
    std::string backgroundFile;
    /// SpellIcon.dbc row (field 18), the tab's icon (0x005c6150 +0x8).
    uint32_t spellIconId = 0;
};

// ---- Spell / cast state ----

// Spell targeting classification for animation selection.
// Derived from the spell packet's targetGuid field - NOT the player's UI target.
//   DIRECTED - spell targets a specific unit (Frostbolt, Heal, Shadow Bolt)
//   OMNI     - self-cast / no explicit target (Arcane Explosion, buffs)
//   AREA     - ground-targeted AoE (Blizzard, Rain of Fire, Flamestrike)
enum class SpellCastType : uint8_t {
    DIRECTED = 0,  // Has a specific unit target
    OMNI     = 1,  // Self / no target
    AREA     = 2,  // Ground-targeted AoE
};

struct UnitCastState {
    bool          casting         = false;
    bool          isChannel       = false;
    uint32_t      spellId         = 0;
    float         timeRemaining   = 0.0f;
    float         timeTotal       = 0.0f;
    SpellCastType castType        = SpellCastType::OMNI;
    /// The cast's target object (+0xa70, 0x0072ab60): a unit or a game
    /// object, 0 without.
    uint64_t      targetGuid      = 0;
};

// How a unit's cast last ended, where a cast bar has to tell: a failure or an
// interrupt clears the cast (0x00726200), a channel update to 0 ends the
// channel where it stands (0x00726280). A cast that finished says nothing - a
// plate runs its own bar to the end. `serial` counts the endings.
struct UnitCastEnd {
    uint32_t serial        = 0;
    bool     channelZeroed = false;
};

// ---- Equipment sets (WotLK) ----

struct EquipmentSetInfo {
    uint64_t setGuid = 0;
    uint32_t setId = 0;
    std::string name;
    std::string iconName;
};

// ---- Inspection ----

/// One slot of MSG_INSPECT_ARENA_TEAMS (0x005e7b00 keeps them at 0x00c241c0,
/// a slot apiece): the team's id and rating and season, then the inspected
/// player's own games and rating on it. The name, size and banner are the
/// team's query answer (SocialHandler::arenaTeamQuery).
struct InspectArenaTeam {
    uint32_t    teamId            = 0;
    uint32_t    rating            = 0;
    uint32_t    seasonGames       = 0;
    uint32_t    seasonWins        = 0;
    uint32_t    playerSeasonGames = 0;
    uint32_t    personalRating    = 0;
};

/// SMSG_ARENA_TEAM_QUERY_RESPONSE: what the client caches for a team id
/// (+0x04 name, +0x64 size, +0x68.. the banner).
struct ArenaTeamQueryData {
    std::string name;
    uint32_t    size        = 0;
    uint32_t    background  = 0;   ///< 0xAARRGGBB
    uint32_t    emblem      = 0;
    uint32_t    emblemColor = 0;
    uint32_t    border      = 0;
    uint32_t    borderColor = 0;
};

struct InspectResult {
    uint64_t    guid           = 0;
    std::string playerName;
    uint32_t    totalTalents   = 0;
    uint32_t    unspentTalents = 0;
    bool        hasTalentData  = false;
    bool        hasTalentTreePoints = false;
    std::array<uint32_t, 3> talentTreePoints{};
    uint8_t     talentGroups   = 0;
    uint8_t     activeTalentGroup = 0;
    std::array<uint32_t, 19> itemEntries{};
    std::array<uint16_t, 19> enchantIds{};
    /// By slot, a teamId of 0 for none sent.
    std::array<InspectArenaTeam, 4> arenaTeams{};
    /// The inspected player's own talents, as talent id -> rank, one list per
    /// talent group - the same two lists SpellHandler keeps for the player.
    /// The inspect talent tab draws from these; without them it fell back to
    /// the viewer's own tree and attributed it to the target.
    ///
    /// Only the target's active group used to be kept, which was the whole of
    /// the second list going missing: the packet carries a list for every group
    /// the target has, and GetTalentTabInfo, GetTalentInfo and GetTalentPrereqs
    /// all take the group they want as an argument (0x005c57d0 reads it), so
    /// browsing the target's other spec asked for that list by number and got
    /// the active one's ranks drawn under the other tree's tabs.
    std::array<std::unordered_map<uint32_t, uint8_t>, 2> talentRanksByGroup{};
    uint8_t classId = 0;

    /// The honour tab, which arrives separately: MSG_INSPECT_HONOR_STATS is
    /// asked for by the tab when it opens and answered with its own packet.
    /// `hasHonorData` is what tells "not asked yet" from "asked and all zero",
    /// which is the difference between requesting again and drawing zeros.
    bool     hasHonorData = false;
    uint32_t honorTodayKills = 0;
    uint32_t honorYesterdayKills = 0;
    uint32_t honorTodayContribution = 0;
    uint32_t honorYesterdayContribution = 0;
    uint32_t honorLifetimeKills = 0;
    uint8_t  honorRank = 0;
};

/// An event argument that should arrive in Lua as nil rather than as text.
///
/// Every argument crosses this boundary as a string, and Lua has exactly two
/// false values - nil and false. Neither can be spelled as a string: "0" is a
/// number and true, "" is a string and true. So an event with a *false*
/// argument in front of a true one had no way to be fired correctly at all.
///
/// A start-of-heading byte, because it cannot appear in a name, a guid or any
/// game text that also crosses here.
inline constexpr const char* kEventNil = "\x01";

/// A boolean event argument: present when true, nil when false.
inline const char* eventBool(bool value) { return value ? "1" : kEventNil; }

/// One member of a chat channel, as SMSG_CHANNEL_LIST describes them.
struct ChannelMember {
    uint64_t guid = 0;
    std::string name;
    bool owner = false;
    bool moderator = false;
    bool muted = false;
    /// Whether a name was found for that guid at all. The client sorts a
    /// channel's roster by the names it resolves rather than by the order the
    /// roster arrived (0x004fb0f0), and a row it could not resolve sorts after
    /// every named one rather than among them.
    bool nameKnown = true;
};

// ---- Who ----

struct WhoEntry {
    std::string name;
    std::string guildName;
    uint32_t level    = 0;
    uint32_t classId  = 0;
    uint32_t raceId   = 0;
    uint32_t zoneId   = 0;
    uint8_t  gender   = 0;  ///< 0 male, 1 female (WotLK sends it; older ones do not)
};

// ---- Battleground ----

struct BgQueueSlot {
    uint32_t queueSlot = 0;
    /// The slot's record as the status brought it (BattlefieldStatusData::header).
    uint64_t header = 0;
    uint32_t bgTypeId = 0;
    uint8_t arenaType = 0;
    uint32_t statusId = 0;
    uint32_t inviteTimeout = 80;
    uint32_t avgWaitTimeSec = 0;
    uint32_t timeInQueueSec = 0;
    /// The two as the status packet carries them, in milliseconds (record
    /// +0x2c, and +0x30 = the clock less the time waited); both zero unless
    /// the slot is queued (0x0054ae40).
    uint32_t avgWaitTimeMs = 0;
    uint32_t timeInQueueMs = 0;
    // The level range comes with the status, so a queued battleground can say
    // what it is without the available-battleground list having arrived - that
    // list only turns up at a battlemaster, and the interface asks for the range
    // every time it draws the queue.
    uint32_t minLevel = 0;
    uint32_t maxLevel = 0;
    // Both are in the status packet too. The instance number is what makes the
    // queue read "Warsong Gulch 2" rather than "Warsong Gulch", and rated is
    // what tells a rated arena from a casual one.
    uint32_t instanceId = 0;
    bool     isRated = false;
    std::chrono::steady_clock::time_point inviteReceivedTime{};
    // When timeInQueueSec was last told. The server says it about once a
    // minute; the time waited counts on from here in between.
    std::chrono::steady_clock::time_point queueTimeReceivedAt{};
    std::string bgName;
};

struct AvailableBgInfo {
    uint32_t bgTypeId         = 0;
    bool     isRegistered     = false;
    bool     isHoliday        = false;
    uint32_t minLevel         = 0;
    uint32_t maxLevel         = 0;
    std::vector<uint32_t> instanceIds;
};

struct BgPlayerScore {
    uint64_t    guid            = 0;
    std::string name;
    uint8_t     team            = 0;
    uint32_t    killingBlows    = 0;
    uint32_t    deaths          = 0;
    uint32_t    honorableKills  = 0;
    uint32_t    bonusHonor      = 0;
    /// Both are on the wire and both were being skipped, which is why the
    /// scoreboard showed two columns of zeros.
    uint32_t    damageDone      = 0;
    uint32_t    healingDone     = 0;
    /// Whether the team above came from the packet. Arenas carry a team byte
    /// and battlegrounds do not, so a battleground row has no faction to give
    /// and saying so is better than answering zero as though it meant Horde.
    bool        hasTeam         = false;
    /// The objective values, in the order the battleground writes them. The
    /// names are not on the wire - this used to read one before each value and
    /// took every value after the first from the wrong offset.
    std::vector<std::pair<std::string, uint32_t>> bgStats;
};

/// One arena team's line of MSG_PVP_LOG_DATA: three words, raw, as
/// GetBattlefieldTeamInfo returns them (0x0054a180) - the cores write rating
/// lost, rating gained and the matchmaker rating.
struct ArenaTeamScore {
    std::string teamName;
    uint32_t    rating           = 0;
    uint32_t    newRating        = 0;
    uint32_t    matchmakerRating = 0;
};

struct BgScoreboardData {
    std::vector<BgPlayerScore> players;
    bool hasWinner = false;
    uint8_t winner = 0;
    bool isArena   = false;
    ArenaTeamScore arenaTeams[2];
    /// Rows whose names are still being asked for (0x00bea590): while any
    /// are, the board is neither sorted nor announced (0x0054aa30,
    /// 0x0054cee0).
    uint32_t namesPending = 0;
};

struct BgPlayerPosition {
    uint64_t guid  = 0;
    float    wowX  = 0.0f;
    float    wowY  = 0.0f;
    int      group = 0;
};

// ---- Guild event log (MSG_GUILD_EVENT_LOG_QUERY) ----
//
// Layout verified against AzerothCore's GuildEventLogQueryResults::Write
// (GuildPackets.cpp:146) rather than guessed: uint8 count, then per entry a
// type byte, the acting player's guid, a second guid only when the type is
// neither join nor leave, a rank byte only for promote and demote, and a date
// that is seconds *ago* rather than absolute.
struct GuildEventLogEntry {
    uint8_t  type = 0;
    uint64_t playerGuid = 0;
    uint64_t otherGuid = 0;      // 0 when the type carries none
    uint8_t  newRank = 0;        // only meaningful for promote/demote
    uint32_t secondsAgo = 0;
};

/// One line of a guild bank tab's log, or of the money tab's.
///
/// Types are AzerothCore's GuildBankEventLogTypes: 1 deposit item, 2 withdraw
/// item, 3 move item, 4 deposit money, 5 withdraw money, 6 repair, 7 move item
/// between tabs, 9 buy a tab. Which fields carry anything depends on which.
struct GuildBankLogEntry {
    uint8_t  type = 0;
    uint64_t playerGuid = 0;
    uint32_t itemId = 0;      ///< item types only
    uint32_t count = 0;       ///< stack size for items, copper for money
    uint8_t  otherTab = 0;    ///< a move's destination
    uint32_t secondsAgo = 0;
    /// When it arrived (time()), so its age is reckoned at the call: 12340
    /// keeps the line's time as now less its age and the log functions take
    /// time() less that (0x005a4e50).
    int64_t  receivedAt = 0;
};

// ---- Guild petition ----

struct PetitionSignature {
    uint64_t playerGuid = 0;
    std::string playerName;
};

/// A petition as SMSG_PETITION_QUERY_RESPONSE has told of it (0x0067ef70's cache).
struct Petition {
    uint64_t ownerGuid = 0;
    std::string name;
    bool isArena = false;
};

struct PetitionInfo {
    uint64_t petitionGuid = 0;   ///< the charter
    uint32_t petitionId = 0;
    uint64_t ownerGuid = 0;
    std::string guildName;
    uint32_t signatureCount = 0;
    /// How many signatures the charter needs. Only SMSG_PETITION_QUERY_RESPONSE
    /// says, so this is the fallback until that reply lands - nine is retail's
    /// guild figure, and AzerothCore's is a config the reply carries.
    uint32_t signaturesRequired = 9;
    /// Guild or arena, from the query reply. The signature frame writes a
    /// different heading and a different confirmation for each, and calling
    /// every charter a guild charter mislabels all three arena ones.
    bool isArena = false;
    /// The record's last word (+0x13bc): 0 guild, 1 arena, anything else
    /// "other" (0x005cece0); CanSignPetition and OfferPetition test it too.
    uint32_t charterType = 0;
    /// The record's second word (+0x1114): GetPetitionInfo's maxSignatures,
    /// and the count CanSignPetition stops at (0x005cf040).
    uint32_t signaturesMax = 9;
    /// The record's body text (+0x110), GetPetitionInfo's third answer.
    std::string bodyText;
    /// The record's level bounds (+0x1130 / +0x1134): OfferPetition refuses a
    /// target below / above them when they are set (0x005cf220).
    int32_t minLevel = 0;
    int32_t maxLevel = 0;
    std::vector<PetitionSignature> signatures;
    bool showUI = false;
    /// SMSG_PETITION_QUERY_RESPONSE has answered for this charter. The client
    /// raises PETITION_SHOW only once it has, and once every signer's name is
    /// known (0x005cebf0, 0x005cec20).
    bool queried = false;
    /// Signers' names asked for and not yet answered, found or not: the
    /// client counts down on every answer (0x005cebf0).
    uint32_t namesPending = 0;
    /// SignPetition went for this charter (0x005cf140 sets 0x00c22b34); a
    /// charter closed unsigned is declined (0x005ceef0).
    bool signedHere = false;
};

/// One dungeon of an LFG role check: its id, and the type packed into the top
/// byte of the entry SMSG_LFG_ROLE_CHECK_UPDATE sends.
struct LfgRoleCheckDungeon {
    uint32_t dungeonId = 0;
    uint8_t typeId = 0;
};

/// One member of an LFG role check, as SMSG_LFG_ROLE_CHECK_UPDATE lists them:
/// whether they have chosen yet, the roles chosen (1 leader, 2 tank, 4
/// healer, 8 damage) and their level.
struct LfgRoleCheckMember {
    uint64_t guid = 0;
    bool chosen = false;
    uint32_t roles = 0;
    uint8_t level = 0;
};

// ---- Ready check ----

struct ReadyCheckResult {
    std::string name;
    bool ready = false;
};

// ---- Chat ----

struct ChatAutoJoin {
    bool general = true;
    bool trade = true;
    bool localDefense = true;
    bool lfg = true;
    bool local = true;
};

// ---- Quest / gossip ----

struct GossipPoi {
    float    x     = 0.0f;
    float    y     = 0.0f;
    uint32_t icon  = 0;
    uint32_t data  = 0;   ///< SMSG_GOSSIP_POI's importance (0x007f4870's +4)
    uint32_t flags = 0;   ///< SMSG_GOSSIP_POI's flags (0x2: drawn within the reach)
    /// When it came, steady-clock milliseconds: the minimap keeps a gossip
    /// point eight minutes (0x007f4870's 0x1e0 seconds).
    uint64_t receivedMs = 0;
    // SMSG_QUEST_POI objective index. -2 means this is a normal
    // SMSG_GOSSIP_POI; -1 identifies the quest endpoint/turn-in POI.
    int32_t  questObjectiveIndex = -2;
    uint32_t mapId = 0;   ///< a quest point's map
    std::string name;
    /// The outline the server sent, canonical, in order. x and y above are its
    /// centre; this is the shape the map shades when the quest is selected -
    /// DrawQuestBlob in FrameXML. Empty for a gossip point, which is a place
    /// rather than an area.
    std::vector<std::pair<float, float>> area;
};
/// A place of this quest's; a gossip's point has its importance where that has the quest.
[[nodiscard]] inline bool isOfQuest(const GossipPoi& p, uint32_t questId) {
    return p.questObjectiveIndex != -2 && p.data == questId;
}

// ---- Instance lockouts ----

/// What a random dungeon pays out the first time it is run each day.
struct LfgRewardItem {
    uint32_t itemId = 0;
    uint32_t displayInfoId = 0;
    uint32_t count = 0;
};
struct LfgReward {
    uint32_t dungeonId = 0;     // the entry's low 24 bits
    uint32_t entry = 0;         // as sent, the type in the high byte (0x00559840 key)
    bool done = false;          // already claimed today
    uint32_t money = 0;
    uint32_t experience = 0;
    uint32_t moneyVar = 0;      // record +0x1c (case 0x36f of 0x0055bdc0)
    uint32_t experienceVar = 0; // record +0x20
    std::vector<LfgRewardItem> items;
};

/// One row of the dungeon-ready dialog: who the proposal is offering, and
/// whether they have answered it yet.
///
/// The server sends no names or levels here - only what each player is for and
/// what they have said - so those stay empty rather than being invented.
struct LfgProposalMember {
    uint32_t role = 0;      // LFG role mask, same bits SetLFGRoles sends
    bool isSelf = false;
    bool inDungeon = false;
    bool sameGroup = false;
    bool answered = false;
    bool accepted = false;
};

/// A mount or a critter the player knows, as the character sheet's pet tab
/// lists them. Both are spells; what separates them is what the spell does.
struct Companion {
    uint32_t spellId = 0;
    uint32_t creatureId = 0;   // EffectMiscValue - the creature summoned or ridden
    std::string name;
    bool isMount = false;
};

/// One row of LFGDungeons.dbc, as the dungeon finder needs it.
///
/// Field indices were read off the file rather than assumed: 195 records of 49
/// fields, checked against values that can be recognised - Wailing Caverns on
/// map 43, Ragefire Chasm faction 0 where everything else is -1, Karazhan in
/// the Burning Crusade raid group. The layout table only ever named ID and
/// Name, which is why the picker had nothing to list.
/// What a finished dungeon-finder run paid out, from SMSG_LFG_PLAYER_REWARD.
///
/// Kept because the alert frame reads it back rather than being handed it:
/// LFG_COMPLETION_REWARD carries no arguments, and
/// DungeonCompletionAlertFrame_ShowAlert then asks GetLFGCompletionReward for
/// all nine values and GetLFGCompletionRewardItem for each item.
struct LfgCompletionReward {
    struct Item {
        uint32_t itemId = 0;
        uint32_t displayId = 0;
        uint32_t count = 0;
    };
    uint32_t randomDungeonId = 0;  ///< the "Random ..." entry that was queued for
    uint32_t dungeonId = 0;        ///< the dungeon actually finished
    bool done = false;
    uint32_t money = 0;            ///< copper
    uint32_t xp = 0;
    /// 0x00acdc24 / 0x00acdc30 / 0x00acdc34: the strangers in the group and
    /// the money and experience paid per stranger, which
    /// GetLFGCompletionReward hands the toast (0x00557e40).
    uint32_t strangers = 0;
    uint32_t varMoney = 0;
    uint32_t varXp = 0;
    std::vector<Item> items;
    bool valid = false;
};

struct LfgDungeon {
    uint32_t id = 0;
    std::string name;
    /// The flag column between difficulty and type (field 25). Three values in
    /// this file: nought on the raid and zone rows, three on the dungeon,
    /// heroic and random rows, and fifteen on the four holiday rows. Bit 2 of it
    /// is what the client tests to decide a dungeon has one boss rather than a
    /// list of them (0x00554170:3487 and 3505), and the rows carrying it are
    /// exactly the groupId 11 four - the same set as `isHoliday` below.
    uint32_t flags = 0;
    uint32_t minLevel = 0;
    uint32_t maxLevel = 0;
    uint32_t recLevel = 0;      // target level
    uint32_t minRecLevel = 0;
    uint32_t maxRecLevel = 0;
    uint32_t mapId = 0;
    uint32_t difficulty = 0;
    uint32_t typeId = 0;        // 1 dungeon, 2 raid, 4 zone, 5 heroic, 6 random
    int32_t  faction = -1;      // -1 both, 0 Horde, 1 Alliance
    std::string texture;
    uint32_t expansion = 0;
    uint32_t orderIndex = 0;
    uint32_t groupId = 0;       // 0 means it belongs under no header
    std::string description;    // the blurb the random/holiday panel prints
    bool isHoliday = false;     // group 11, the four seasonal bosses
};

/// What LFGDungeons.dbc calls each kind of row.
enum class LfgTypeId : uint32_t {
    Dungeon = 1,
    Raid    = 2,
    Zone    = 4,
    Heroic  = 5,
    Random  = 6,
};

struct InstanceLockout {
    uint32_t mapId       = 0;
    uint32_t difficulty  = 0;
    uint64_t resetTime   = 0;      ///< when it resets, Unix seconds
    uint64_t instanceId  = 0;
    bool     locked      = false;
    bool     extended    = false;
};

// ---- LFG ----

enum class LfgState : uint8_t {
    None           = 0,
    RoleCheck      = 1,
    Queued         = 2,
    Proposal       = 3,
    Boot           = 4,
    InDungeon      = 5,
    FinishedDungeon= 6,
    RaidBrowser    = 7,
};

// ---- Arena teams ----

struct ArenaTeamStats {
    uint32_t teamId       = 0;
    uint32_t rating       = 0;
    uint32_t weekGames    = 0;
    uint32_t weekWins     = 0;
    uint32_t seasonGames  = 0;
    uint32_t seasonWins   = 0;
    uint32_t rank         = 0;
    std::string teamName;
    uint32_t teamType     = 0;
};

struct ArenaTeamMember {
    uint64_t    guid            = 0;
    std::string name;
    bool        online          = false;
    /// The three the roster carries between the name and the record. They were
    /// on the wire all along and read as part of the games played.
    bool        isCaptain       = false;
    uint8_t     level           = 0;
    uint8_t     classId         = 0;
    uint32_t    weekGames       = 0;
    uint32_t    weekWins        = 0;
    uint32_t    seasonGames     = 0;
    uint32_t    seasonWins      = 0;
    uint32_t    personalRating  = 0;
    /// The two floats the roster carries per member when its header byte is
    /// set (GetArenaTeamGdfInfo, 0x005a3260: the member's +0x5c and +0x60),
    /// zero when the server sends none.
    float       gdfValue1       = 0.0f;
    float       gdfValue2       = 0.0f;
};

struct ArenaTeamRoster {
    uint32_t teamId = 0;
    std::vector<ArenaTeamMember> members;
};

// ---- Group loot roll ----

struct LootRollEntry {
    /// What the interface calls this roll, and what it passes back to
    /// RollOnLoot. Its own number rather than the loot slot: a dungeon rolls
    /// several items at once and two of them can sit in the same slot of
    /// different corpses, so the slot does not tell one roll from another.
    int      rollId        = 0;
    uint64_t objectGuid    = 0;
    uint32_t slot          = 0;
    uint32_t itemId        = 0;
    std::string itemName;
    /// What the item rolled (+0x20, +0x24).
    int32_t  randomPropertyId = 0;
    uint32_t randomSuffix  = 0;
    uint8_t  itemQuality   = 0;
    uint32_t rollCountdownMs = 60000;
    uint8_t  voteMask      = 0xFF;
    /// The stack rolled for (+0x28).
    uint32_t itemCount     = 1;
    /// Why need, greed and disenchant are not offered (+0x52..+0x54, set by
    /// 0x006fa7a0 once the item is known): LOOT_ROLL_INELIGIBLE_REASON%d.
    uint8_t  reasonNeed = 0, reasonGreed = 0, reasonDisenchant = 0;
    std::chrono::steady_clock::time_point rollStartedAt{};
    /// START_LOOT_ROLL has been raised for it (0x006fb2c0 counts these).
    bool started = false;
    /// Waiting for a frame: four rolls are up already (+0x41).
    bool queued = false;
    /// The player's choice went out (+0x42, 0x006fbc70): its window is down,
    /// but the roll is kept - the Lua getters still answer for it - until
    /// the realm says who won or that all passed (0x006fb470).
    bool answered = false;

    struct PlayerRollResult {
        std::string playerName;
        uint8_t rollNum  = 0;
        uint8_t rollType = 0;
    };
    std::vector<PlayerRollResult> playerRolls;
};

} // namespace game
} // namespace wowee
