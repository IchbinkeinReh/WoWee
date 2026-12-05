// lua_lfg_api.cpp - the dungeon finder.
//
// Split out rather than added to a neighbour because it is a whole panel's
// worth of surface: lfdframe.lua, lfgframe.lua and lfrframe.lua between them
// called forty-one globals and not one of them was bound. The LFD micro button
// sits on the main bar, which is handed over by default, so clicking it raised
// on the first line of LFDParentFrame's OnShow.
//
// What is real here and what is not:
//
//   * The dungeon list is real, read from LFGDungeons.dbc through
//     GameHandler::getLfgDungeons(). Names, levels, groups, difficulty and
//     faction all come from the file.
//   * The queue is real - joining, leaving, roles and the queued list go
//     through the LFG verbs this client has had all along.
//   * Locks and rewards are real, off SMSG_LFG_PLAYER_INFO.
//   * The boot vote is real, including who is being voted on and whether this
//     player has answered - the victim arrives as a guid, not a name.
//   * The role check knows which dungeons it is for and how many are
//     answering it.
//   * The deserter and cooldown marks are what they are in the client: one aura
//     looked for on that unit, by spell id, with nothing else consulted.
//   * The proposal's per-member detail and party backfill are NOT modelled. They
//     answer empty, and each says why where it is bound. The raid browser's search
//     is modelled — the rows, how they pair up, how they sort, the bosses they count
//     and the class column — and the block above the bindings says what of it still
//     answers nothing, and why.
//
// That list is worth keeping honest. It read "locks, rewards, the boot vote's
// detail ... are NOT modelled" for some time after all three had been written,
// and a note like this is what the next pass reads instead of the code.
//
// An empty answer is chosen deliberately over a plausible one. Every caller
// here guards, and a fabricated reward or lock reads as fact.
#include "addons/lua_api_helpers.hpp"
#include "addons/cvar_ids.hpp"
#include "addons/lua_api_registrations.hpp"
#include "addons/lua_taint.hpp"
#include "addons/lua_engine.hpp"
#include "game/game_utils.hpp"
#include "game/lfg_roles.hpp"
#include "game/interface_text.hpp"
#include "core/app_clock.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_loader.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace wowee::addons {

namespace {

/// The lock-info asks' throttle (0x005569d0): the count goes up on every ask;
/// past two, an ask within ten seconds of the stamp is refused, a later one
/// resets count and stamp and goes.
bool lfdLockAskAllowed(int& count, double& stamp) {
    if (++count <= 2) return true;
    const double now = core::appTimeSeconds();
    if (now - stamp < 10.0) return false;
    stamp = now;
    count = 0;
    return true;
}

/// FrameXML numbers a category header with the negative of its group id, and
/// keeps headers and dungeons in one key space - LFGIsIDHeader is `id < 0`,
/// while LFGListUpdateHeaderEnabledAndLockedStates indexes the same lists by
/// the groupID it read out of the info table. So the groupID reported for a
/// dungeon has to be the header's id, not the raw number from the DBC.
int headerIdFor(uint32_t groupId) { return -static_cast<int>(groupId); }

/// A category's name: its LfgDungeonGroup.dbc row (0x005536a0 and the list
/// builder read the same table), in the client's own locale.
const char* groupName(game::GameHandler* gh, uint32_t groupId) {
    return gh ? gh->lfgGroupName(groupId).c_str() : "";
}

/// How many the group is built for (T607): the MaxPlayers of the
/// MapDifficulty.dbc row for the dungeon's map and difficulty (0x00634950,
/// +0x14), as 0x005553f0 and 0x00554e60 push it - nil where the file has no
/// such row (a random dungeon's map). Molten Core is 40, Zul'Gurub 20, the
/// Black Temple 25; this made every raid outside group 9 a ten.
std::optional<uint32_t> maxPlayersFor(game::GameHandler* gh, const game::LfgDungeon& d) {
    auto* am = gh ? gh->services().assetManager : nullptr;
    if (!am || !am->isInitialized()) return std::nullopt;
    auto md = am->loadDBCOptional("MapDifficulty.dbc");
    // Fields: 1 MapID, 2 Difficulty, 21 MaxPlayers.
    if (!md || !md->isLoaded() || md->getFieldCount() <= 21) return std::nullopt;
    for (uint32_t i = 0; i < md->getRecordCount(); ++i) {
        if (md->getUInt32(i, 1) == d.mapId && md->getUInt32(i, 2) == d.difficulty) return md->getUInt32(i, 21);
    }
    return std::nullopt;
}

void pushMaxPlayers(lua_State* L, const std::optional<uint32_t>& n) {
    if (n) lua_pushinteger(L, static_cast<lua_Integer>(*n));
    else lua_pushnil(L);
}

/// The dungeon the raid browser's rows belong to: the list held with its type
/// masked off, as its row of LFGDungeons. That row's map id and difficulty are the
/// pair the client hands the encounter table for both the boss counts a row shows
/// and the boss its tooltip names (0x00555fd0:4915, 0x00553c30:3235 and 3258), and
/// no count and no boss comes out without it.
const game::LfgDungeon* browserDungeon(game::GameHandler* gh) {
    const uint32_t id = gh->getLfgSearchListId() & 0xffffffu;
    if (id == 0) return nullptr;
    for (const auto& d : gh->getLfgDungeons()) {
        if (d.id == id) return &d;
    }
    return nullptr;
}

/// One row of LFGDungeons.dbc by its id - the lookup the client's store does for
/// the same three names, which bounds the id before it indexes its pointer array
/// (0x00554380:3546-3549 reading 0x00ad4050/0x00ad404c/0x00ad4060). Null when the
/// file has no such row, which is also what an id of nought means.
const game::LfgDungeon* lfgDungeonById(game::GameHandler* gh, uint32_t id) {
    if (gh == nullptr || id == 0) return nullptr;
    for (const auto& d : gh->getLfgDungeons()) {
        if (d.id == id) return &d;
    }
    return nullptr;
}

/// The random-dungeon reward record SMSG_LFG_PLAYER_INFO left under a key -
/// the entry as sent, the type in its high byte (0x00557480 / 0x005574c0 walk
/// the records comparing record +8 with it). Null when there is none.
const game::LfgReward* lfgRewardByEntry(game::GameHandler* gh, uint32_t entry) {
    if (gh == nullptr) return nullptr;
    for (const auto& r : gh->getLfgRewards()) {
        if (r.entry == entry) return &r;
    }
    return nullptr;
}

/// A catalogue row's values as GetLFGDungeonInfo answers them (0x005553f0),
/// pushed; how many, none for an id without a row.
int pushLfgDungeonInfo(lua_State* L, game::GameHandler* gh, uint32_t id) {
    const game::LfgDungeon* found = lfgDungeonById(gh, id);
    if (!found) return 0;
    const game::LfgDungeon& d = *found;
    lua_pushstring(L, d.name.c_str());
    lua_pushinteger(L, static_cast<lua_Integer>(d.typeId));
    const auto lv = gh->lfgDungeonLevels(d);
    lua_pushinteger(L, static_cast<lua_Integer>(lv.minLevel));
    lua_pushinteger(L, static_cast<lua_Integer>(lv.maxLevel));
    lua_pushinteger(L, static_cast<lua_Integer>(d.recLevel));
    lua_pushinteger(L, static_cast<lua_Integer>(lv.minRecLevel));
    lua_pushinteger(L, static_cast<lua_Integer>(lv.maxRecLevel));
    lua_pushinteger(L, static_cast<lua_Integer>(d.expansion));
    lua_pushinteger(L, headerIdFor(d.groupId));
    lua_pushstring(L, d.texture.c_str());
    lua_pushinteger(L, static_cast<lua_Integer>(d.difficulty));
    pushMaxPlayers(L, maxPlayersFor(gh, d));
    // Fourteen, not twelve. LFG_RETURN_VALUES names the first dozen and
    // stops, but LFDQueueFrameRandom_UpdateFrame reads two more off the
    // end - and it is the last of them that decides whether a dungeon
    // is drawn as a holiday at all, so without it the seasonal bosses
    // were listed as ordinary random dungeons with the wrong artwork.
    lua_pushstring(L, d.description.c_str());   // 13: description
    lua_pushboolean(L, d.isHoliday ? 1 : 0);    // 14: isHoliday
    return 14;
}

/// CanPartyLFGBackfill's one gate, which three bindings read the same way
/// (0x00553170, 0x005556d0 and 0x0055a0c0 all spell the same four tests):
///
///   * the party's member count in 1..3 - 0xbd1998, which is
///     realGroupPartyCount(). The roster handler counts it out of the member
///     list while filling the four party slots, and the same walk skips the
///     player's own entry by guid (0x006d8bbb compares against 0x004d3790,
///     which answers the local player's guid) and skips anyone whose subgroup
///     byte differs from the header’s (0x006d8bd5). The server’s roster is
///     already written without the player in it, so the first skip changes nothing
///     here, and in a party everyone shares subgroup nought, so the second
///     does not either. A full five answers four and is refused; a solo queue
///     answers nought and is refused too, which is right - a queue of one is
///     filled by the finder itself.
///   * a finder dungeon on the party, 0xbd19a4;
///   * bit 1 of the state byte the same roster's five bytes begin with clear
///     (0xbd1989), the realm's word that the queue has not been filled out
///     already.
///
/// The entry is answered, not nought, because the two readers both want it and
/// the third is this notice's own button.
uint32_t partyBackfillEntry(game::GameHandler* gh) {
    if (gh == nullptr) return 0;
    const uint32_t others = gh->realGroupPartyCount();
    if (others == 0 || others > 3) return 0;
    const auto& party = gh->getPartyData();
    if (party.lfgDungeonEntry == 0) return 0;
    if ((party.lfgState & 2) != 0) return 0;
    return party.lfgDungeonEntry;
}

/// UnitHasLFGDeserter and UnitHasLFGRandomCooldown, which are the same question
/// asked of two different spells. The client looks the unit up and then asks one
/// thing of it: does its aura list hold 0x11581 = 71041 ("Deserter") or
/// 0x116a0 = 71328 ("Random Dungeon Cooldown") - 0x00555840 and 0x00555760,
/// LFGInfo.cpp:0x10b4 and 0x1083. For the local player the ask goes to its own
/// aura block (0x007282a0), and for anybody else to the array of spell ids
/// behind 0x00513c30, at most 0x40 of them. Nothing else about the unit enters
/// it: no level, no queue state, no server verb.
template <uint32_t spellId>
int lua_UnitHasLfgDebuff(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return luaReturnFalse(L);
    std::string uid = luaL_optstring(L, 1, "player");
    toLowerInPlace(uid);
    const std::vector<game::AuraSlot>* auras = nullptr;
    if (uid == "player")      auras = &gh->getPlayerAuras();
    else if (uid == "target") auras = &gh->getTargetAuras();
    else if (const uint64_t guid = resolveUnitGuid(gh, uid); guid != 0)
        auras = gh->getUnitAuras(guid);
    else
        return 0;   // 0x00555840 / 0x00555760: a unit naming nobody answers nothing
    if (!auras) return luaReturnFalse(L);
    for (const auto& aura : *auras) {
        if (aura.spellId == spellId) { lua_pushboolean(L, 1); return 1; }
    }
    return luaReturnFalse(L);
}

/// Which headers are folded up and which dungeons are ticked: the character's
/// CVars (0x00555f30, 0x00555f80).
constexpr const char* kCollapsedHeaders = "lfdCollapsedHeaders";
constexpr const char* kSelectedDungeons = "lfdSelectedDungeons";

void putCVarId(const char* cvar, uint32_t id, bool in) {
    setStoredCVar(cvar, cvarWithId(storedCVarValue(cvar, ""), id, in));
}

/// The roles the player has offered.
uint8_t offeredRoles(game::GameHandler* gh) {
    return gh ? gh->getLfgOfferedRoles() : 0;
}

/// Whether a row of LFGDungeons is in the dungeon side's list (0x00558350): flag
/// 0x2, neither a random dungeon (type 6) nor a holiday (flag 0x4) - or in the raid
/// side's (0x00558520): a raid.
bool lfgListed(const game::LfgDungeon& d, bool dungeonSide) {
    return dungeonSide ? ((d.flags & 0x2u) != 0 && d.typeId != 6 && (d.flags & 0x4u) == 0)
                       : d.typeId == static_cast<uint32_t>(game::LfgTypeId::Raid);
}

/// Build the ordered id list one side of the panel shows: a header, then the
/// dungeons under it, then the next header.
void pushChoiceOrder(lua_State* L, game::GameHandler* gh, bool dungeonSide) {
    lua_newtable(L);
    if (!gh) return;
    // The two lists as the client builds them: the rows (lfgListed), and on the
    // dungeon side (0x00558350) a header for every LfgDungeonGroup whose TypeID
    // is set, on the raid side (0x00558520) for every group. A header is the
    // group's id negated.
    struct Entry { int id; uint32_t group; const game::LfgDungeon* d; };
    std::vector<Entry> rows;
    for (const auto& d : gh->getLfgDungeons()) {
        if (lfgListed(d, dungeonSide)) rows.push_back({static_cast<int>(d.id), d.groupId, &d});
    }
    for (const auto& [id, g] : gh->lfgGroups()) {
        if (dungeonSide && g.typeId == 0) continue;
        rows.push_back({headerIdFor(id), id, nullptr});
    }
    // And sorted as 0x005536a0 sorts them: by the group's OrderIndex, a
    // header before its own group's rows, then the dungeon's OrderIndex, then
    // the middle of its level range for this account's expansion, then name.
    std::sort(rows.begin(), rows.end(), [gh](const Entry& a, const Entry& b) {
        if (a.group != b.group) {
            const uint32_t ga = gh->lfgGroupOrder(a.group), gb = gh->lfgGroupOrder(b.group);
            if (ga != gb) return ga < gb;
        }
        if ((a.d == nullptr) != (b.d == nullptr)) return a.d == nullptr;
        if (!a.d || !b.d) return a.id < b.id;
        if (a.d->orderIndex != b.d->orderIndex) return a.d->orderIndex < b.d->orderIndex;
        const auto la = gh->lfgDungeonLevels(*a.d), lb = gh->lfgDungeonLevels(*b.d);
        const int ma = static_cast<int>(la.minLevel + la.maxLevel) / 2;
        const int mb = static_cast<int>(lb.minLevel + lb.maxLevel) / 2;
        if (ma != mb) return ma < mb;
        return std::lexicographical_compare(
            a.d->name.begin(), a.d->name.end(), b.d->name.begin(), b.d->name.end(),
            [](unsigned char x, unsigned char y) { return std::tolower(x) < std::tolower(y); });
    });
    int n = 0;
    for (const Entry& e : rows) {
        lua_pushinteger(L, e.id);
        lua_rawseti(L, -2, ++n);
    }
}

/// One row of the info table: the twelve values LFG_RETURN_VALUES names, in
/// its order. Getting this order wrong is invisible - every read is by index
/// through that table - so it is written out here field by field.
void pushInfoRow(lua_State* L, const char* name, int typeId, int minLevel,
                 int maxLevel, int recLevel, int minRecLevel, int maxRecLevel,
                 int expansion, int groupId, const char* texture,
                 int difficulty, std::optional<uint32_t> maxPlayers) {
    lua_newtable(L);
    auto set = [&](int idx, auto push) { push(); lua_rawseti(L, -2, idx); };
    set(1,  [&]{ lua_pushstring(L, name); });
    set(2,  [&]{ lua_pushinteger(L, typeId); });
    set(3,  [&]{ lua_pushinteger(L, minLevel); });
    set(4,  [&]{ lua_pushinteger(L, maxLevel); });
    set(5,  [&]{ lua_pushinteger(L, recLevel); });
    set(6,  [&]{ lua_pushinteger(L, minRecLevel); });
    set(7,  [&]{ lua_pushinteger(L, maxRecLevel); });
    set(8,  [&]{ lua_pushinteger(L, expansion); });
    set(9,  [&]{ lua_pushinteger(L, groupId); });
    set(10, [&]{ lua_pushstring(L, texture); });
    set(11, [&]{ lua_pushinteger(L, difficulty); });
    set(12, [&]{ pushMaxPlayers(L, maxPlayers); });
}

}  // namespace

void registerLfgLuaAPI(lua_State* L) {
    static const std::pair<const char*, lua_CFunction> api[] = {

    // GetLFGTypes() (0x00552dd0): the seven LFG_TYPE_* strings, NONE to
    // RANDOM_DUNGEON, as the interface names them.
    {"GetLFGTypes", [](lua_State* L) -> int {
        static constexpr const char* kTypes[7] = {
            "LFG_TYPE_NONE", "LFG_TYPE_DUNGEON", "LFG_TYPE_RAID", "LFG_TYPE_QUEST",
            "LFG_TYPE_ZONE", "LFG_TYPE_HEROIC_DUNGEON", "LFG_TYPE_RANDOM_DUNGEON"};
        for (const char* key : kTypes) {
            lua_getglobal(L, key);
            if (!lua_isstring(L, -1)) {
                lua_pop(L, 1);
                lua_pushstring(L, key);
            }
        }
        return 7;
    }},

    // ---- The catalogue ----

    // GetLFDChoiceInfo(t) / GetLFRChoiceInfo - every listable row keyed by id,
    // headers included. FrameXML calls this once and keeps the result: "this
    // will never change (without a patch)".
    {"GetLFDChoiceInfo", [](lua_State* L) -> int {
        if (!lua_isnoneornil(L, 1) && !lua_istable(L, 1)) return luaL_error(L, "Usage: GetLFDChoiceInfo([table])");   // 0x005551e0
        auto* gh = getGameHandler(L);
        lua_newtable(L);
        if (!gh) return 1;
        std::vector<uint32_t> groupsSeen;
        for (const auto& d : gh->getLfgDungeons()) {
            if (d.groupId == 0) continue;
            if (std::find(groupsSeen.begin(), groupsSeen.end(), d.groupId) == groupsSeen.end()) {
                groupsSeen.push_back(d.groupId);
                // The header's own row. Its groupID is itself, which is how
                // LFDList_SetHeaderCollapsed matches children to the header
                // that was clicked.
                pushInfoRow(L, groupName(gh, d.groupId), 0, 0, 0, 0, 0, 0,
                            static_cast<int>(d.expansion), headerIdFor(d.groupId),
                            "", 0, 0);
                lua_rawseti(L, -2, headerIdFor(d.groupId));
            }
            const auto lv = gh->lfgDungeonLevels(d);
            pushInfoRow(L, d.name.c_str(), static_cast<int>(d.typeId),
                        static_cast<int>(lv.minLevel), static_cast<int>(lv.maxLevel),
                        static_cast<int>(d.recLevel), static_cast<int>(lv.minRecLevel),
                        static_cast<int>(lv.maxRecLevel), static_cast<int>(d.expansion),
                        headerIdFor(d.groupId), d.texture.c_str(),
                        static_cast<int>(d.difficulty), maxPlayersFor(gh, d));
            lua_rawseti(L, -2, static_cast<lua_Integer>(d.id));
        }
        // A header for every group the order lists, rows or no rows.
        for (const auto& [id, g] : gh->lfgGroups()) {
            if (std::find(groupsSeen.begin(), groupsSeen.end(), id) != groupsSeen.end()) continue;
            pushInfoRow(L, g.name.c_str(), 0, 0, 0, 0, 0, 0, 0, headerIdFor(id), "", 0, 0);
            lua_rawseti(L, -2, headerIdFor(id));
        }
        return 1;
    }},

    {"GetLFDChoiceOrder", [](lua_State* L) -> int {
        if (!lua_isnoneornil(L, 1) && !lua_istable(L, 1)) return luaL_error(L, "Usage: GetLFDChoiceOrder([table])");   // 0x00554be0
        pushChoiceOrder(L, getGameHandler(L), /*dungeonSide=*/true);
        return 1;
    }},
    {"GetLFRChoiceOrder", [](lua_State* L) -> int {
        if (!lua_isnoneornil(L, 1) && !lua_istable(L, 1)) return luaL_error(L, "Usage: GetLFRChoiceOrder([table])");   // 0x00554d20
        pushChoiceOrder(L, getGameHandler(L), /*dungeonSide=*/false);
        return 1;
    }},

    // ---- The three state tables the panel keeps ----
    //
    // Returned as tables keyed by id. FrameXML maintains them itself after the
    // first read; these are the starting values.

    {"GetLFDChoiceEnabledState", [](lua_State* L) -> int {
        if (!lua_isnoneornil(L, 1) && !lua_istable(L, 1)) return luaL_error(L, "Usage: GetLFDChoiceEnabledState([table])");   // 0x005567e0
        lua_newtable(L);
        auto* gh = getGameHandler(L);
        if (!gh) return 1;
        const std::string selected = storedCVarValue(kSelectedDungeons, "");
        for (const auto& d : gh->getLfgDungeons()) {
            if (!(lfgListed(d, true) || lfgListed(d, false)) || !cvarHasId(selected, d.id)) continue;
            lua_pushboolean(L, 1);
            lua_rawseti(L, -2, static_cast<int>(d.id));
        }
        return 1;
    }},
    {"GetLFDChoiceCollapseState", [](lua_State* L) -> int {
        if (!lua_isnoneornil(L, 1) && !lua_istable(L, 1)) return luaL_error(L, "Usage: GetLFDChoiceCollapseState([table])");   // 0x005564d0
        lua_newtable(L);
        auto* gh = getGameHandler(L);
        if (!gh) return 1;
        // A header's own, a dungeon's that of its group.
        const std::string collapsed = storedCVarValue(kCollapsedHeaders, "");
        const auto put = [L, &collapsed](int id, uint32_t group) {
            lua_pushboolean(L, cvarHasId(collapsed, group) ? 1 : 0);
            lua_rawseti(L, -2, id);
        };
        for (const auto& [id, g] : gh->lfgGroups()) put(headerIdFor(id), id);
        for (const auto& d : gh->getLfgDungeons())
            if (lfgListed(d, true) || lfgListed(d, false)) put(static_cast<int>(d.id), d.groupId);
        return 1;
    }},
    // Which dungeons this character or the party may not queue for, and why:
    // the party's locks first - not a raid's - then the player's own, each
    // dungeon's reason by its id (0x005576b0).
    {"GetLFDChoiceLockedState", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        lua_newtable(L);
        if (!gh) return 1;
        constexpr uint32_t kRaidType = 2;
        if (gh->hasLfgPartyLocks()) {
            for (const auto& member : gh->getLfgPartyLocks()) {
                for (const auto& [entry, status] : member.locks) {
                    if ((entry >> 24) == kRaidType) continue;
                    lua_pushnumber(L, static_cast<double>(status));
                    lua_rawseti(L, -2, static_cast<lua_Integer>(entry & 0x00FFFFFFu));
                }
            }
        }
        if (gh->hasLfgPlayerLocks()) {
            for (const auto& [dungeonId, status] : gh->getLfgLocks()) {
                lua_pushnumber(L, static_cast<double>(status));
                lua_rawseti(L, -2, static_cast<lua_Integer>(dungeonId));
            }
        }
        return 1;
    }},
    // GetLFDLockPlayerCount() - the player, and each party member whose locks
    // the server has sent: none before the player's own have arrived, one
    // until the party's have (0x00557890).
    {"GetLFDLockPlayerCount", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        lua_Integer count = 0;
        if (gh && gh->hasLfgPlayerLocks())
            count = gh->hasLfgPartyLocks()
                        ? static_cast<lua_Integer>(gh->getLfgPartyLocks().size()) + 1 : 1;
        lua_pushinteger(L, count);
        return 1;
    }},
    // GetLFDLockInfo(dungeonID, index) -> playerName, lockedReason
    //
    // Index 1 is the player, 2 on the party members in the order the server
    // listed them (0x00557930). The name is the name cache's, or UNKNOWN -
    // which it always is for the player, whose lock set carries no guid. The
    // reason is the lock status, indexing LFG_INSTANCE_INVALID_CODES, and 0
    // for a dungeon that is not locked: the interface tests `lockedReason ~=
    // 0`, so nil there formatted a reason for every unlocked dungeon.
    {"GetLFDLockInfo", [](lua_State* L) -> int {
        if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
            return luaL_error(L, "Usage: GetLFDLockInfo(dungeonID, playerIndex)");   // 0x00557930
        auto* gh = getGameHandler(L);
        const lua_Integer dungeonId = luaL_optinteger(L, 1, 0);
        const lua_Integer index = luaL_optinteger(L, 2, 0);
        if (!gh || dungeonId < 0) return 0;
        const auto unknown = []() { return wowee::game::interfaceString("UNKNOWN", "Unknown"); };
        uint32_t reason = 0;
        if (index == 1) {
            if (!gh->hasLfgPlayerLocks()) return 0;
            const auto& locks = gh->getLfgLocks();
            auto it = locks.find(static_cast<uint32_t>(dungeonId));
            if (it != locks.end()) reason = it->second;
            lua_pushstring(L, unknown().c_str());
        } else {
            if (!gh->hasLfgPartyLocks() || index < 2) return 0;
            const auto& party = gh->getLfgPartyLocks();
            if (static_cast<size_t>(index - 1) > party.size()) return 0;
            const auto& member = party[static_cast<size_t>(index - 2)];
            for (const auto& [entry, status] : member.locks) {
                if ((entry & 0x00FFFFFFu) != static_cast<uint32_t>(dungeonId)) continue;
                reason = status;
                break;
            }
            const std::string& name = gh->lookupName(member.guid);
            lua_pushstring(L, name.empty() ? unknown().c_str() : name.c_str());
        }
        lua_pushnumber(L, static_cast<double>(reason));
        return 2;
    }},

    {"SetLFGDungeonEnabled", [](lua_State* L) -> int {
        if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetLFGDungeonEnabled(dungeonID, isEnabled)");   // 0x00556b60
        const int id = static_cast<int>(luaL_optinteger(L, 1, 0));
        if (id > 0) putCVarId(kSelectedDungeons, static_cast<uint32_t>(id), luaClientSwitchArg(L, 2, true));  // (L,2,1)
        return 0;
    }},
    {"SetLFGHeaderCollapsed", [](lua_State* L) -> int {
        if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetLFGHeaderCollapsed(headerID, isCollapsed)");   // 0x00556ad0
        const int id = static_cast<int>(luaL_optinteger(L, 1, 0));
        auto* gh = getGameHandler(L);
        if (!gh || id >= 0) return 0;
        const uint32_t group = static_cast<uint32_t>(-id);
        for (const auto& [known, g] : gh->lfgGroups())
            if (known == group) {
                putCVarId(kCollapsedHeaders, group, luaClientSwitchArg(L, 2, false));
                break;
            }
        return 0;
    }},
    // ClearLFGDungeon(type, id) (0x00559500 -> 0x005593a0): one slot taken out
    // of the local join record - a type the client knows (under 7) and an id
    // LFGDungeons.dbc has.
    {"ClearLFGDungeon", [](lua_State* L) -> int {
        if (!lua_isnumber(L, 1) && !lua_isnumber(L, 2)) {
            return luaL_error(L, "Usage: ClearLFGDungeon(type, id)");
        }
        const int64_t type = std::llround(lua_tonumber(L, 1));
        const int64_t id = std::llround(lua_tonumber(L, 2));
        auto* gh = getGameHandler(L);
        if (!gh || type < 0 || type >= 7) return 0;
        for (const auto& d : gh->getLfgDungeons()) {
            if (static_cast<int64_t>(d.id) != id) continue;
            gh->lfgRemoveSlot((static_cast<uint32_t>(id) & 0x00FFFFFFu) |
                              (static_cast<uint32_t>(type) << 24));
            break;
        }
        return 0;
    }},
    // ClearAllLFGDungeons() (0x005595d0 -> 0x00559340).
    {"ClearAllLFGDungeons", [](lua_State* L) -> int {
        if (auto* gh = getGameHandler(L)) gh->lfgClearSlots();
        return 0;
    }},
    // SetLFGDungeon(id) (0x00559f50 -> 0x00559b70): the dungeon's slot - its
    // LFGDungeons type in the top byte - added to the local join record.
    // FrameXML calls it once per dungeon ticked, after ClearAllLFGDungeons.
    {"SetLFGDungeon", [](lua_State* L) -> int {
        if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetLFGDungeon(type)");
        auto* gh = getGameHandler(L);
        if (!gh) return 0;
        const uint32_t id = static_cast<uint32_t>(std::llround(lua_tonumber(L, 1)));
        for (const auto& d : gh->getLfgDungeons()) {
            if (d.id != id) continue;
            gh->lfgAddSlot((d.typeId << 24) | (id & 0x00FFFFFFu));
            break;
        }
        return 0;
    }},

    // ---- Roles ----

    // GetLFGRoles() → leader, tank, healer, damage: the four role bits as
    // SetLFGRoles kept them.
    {"GetLFGRoles", [](lua_State* L) -> int {
        const uint8_t roles = offeredRoles(getGameHandler(L));
        lua_pushboolean(L, (roles & 0x01) ? 1 : 0);   // leader (0x00552e10)
        lua_pushboolean(L, (roles & 0x02) ? 1 : 0);   // tank
        lua_pushboolean(L, (roles & 0x04) ? 1 : 0);   // healer
        lua_pushboolean(L, (roles & 0x08) ? 1 : 0);   // damage
        return 4;
    }},
    {"SetLFGRoles", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        if (!gh) return 0;
        // 0x00553d60: leader, tank, healer, damage as bits 1, 2, 4, 8.
        uint8_t roles = 0;
        if (luaClientSwitchArg(L, 1, false)) roles |= 0x01;
        if (luaClientSwitchArg(L, 2, false)) roles |= 0x02;
        if (luaClientSwitchArg(L, 3, false)) roles |= 0x04;
        if (luaClientSwitchArg(L, 4, false)) roles |= 0x08;
        gh->lfgSetRoles(roles);
        return 0;
    }},
    // Which roles this character may offer. Every class can deal damage; tank
    // and healer are gated by class rather than by spec, because this client
    // does not read the active tree here and offering too much is a queue that
    // is declined rather than a lie the player cannot see.
    {"GetAvailableRoles", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        const uint8_t cls = gh ? gh->getPlayerClass() : 0;
        // WARRIOR 1, PALADIN 2, PRIEST 5, SHAMAN 7, DRUID 11, DEATH KNIGHT 6
        const uint8_t roles = game::lfgClassRoles(cls);
        lua_pushboolean(L, (roles & 0x02) != 0);
        lua_pushboolean(L, (roles & 0x04) != 0);
        lua_pushboolean(L, (roles & 0x08) != 0);
        return 3;
    }},
    // CompleteLFGRoleCheck(accept) (0x00553e20): the role check answered -
    // CMSG_LFG_SET_ROLES with the roles kept, or none when declined - true
    // when it went, false refused for want of a role.
    {"CompleteLFGRoleCheck", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        if (!gh) return 0;
        const int r = gh->lfgCompleteRoleCheck(luaClientSwitchArg(L, 1, false));
        if (r < 0) return 0;
        lua_pushboolean(L, r);
        return 1;
    }},
    // GetLFGRoleUpdateSlot(index) → dungeonType, dungeonID
    //
    // The dungeons a role check is being run for. The popup names the one when
    // there is one and lists them in a tooltip when there are several; with
    // nothing to answer, every check read as "multiple dungeons".
    {"GetLFGRoleUpdateSlot", [](lua_State* L) -> int {
        if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetLFGRoleUpdateSlot(index)");   // 0x00554690
        auto* gh = getGameHandler(L);
        const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
        // Nothing at all past the slots (0x00554690).
        if (!gh || index < 1) return 0;
        const auto& dungeons = gh->getLfgRoleCheckDungeons();
        if (index > static_cast<int>(dungeons.size())) return 0;
        const auto& d = dungeons[static_cast<size_t>(index) - 1];
        lua_pushnumber(L, d.typeId);
        lua_pushnumber(L, d.dungeonId);
        return 2;
    }},

    // ---- The queue ----

    // JoinLFG() (0x00557660): the local join record sent, as SetLFGDungeon
    // built it - refused without a slot or a role.
    {"JoinLFG", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        if (gh) gh->lfgJoinLocal(offeredRoles(gh));
        return 0;
    }},
    // GetLFGInfoLocal() (0x00552e90) → joined, noPartialClear, achievements,
    // comment, slotCount, and the three needs. The two flags and the needs
    // are never set by anything in the client and stay as they start.
    {"GetLFGInfoLocal", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        const auto* join = gh ? gh->getLfgLocalJoin() : nullptr;
        lua_pushboolean(L, join && join->joined);
        lua_pushboolean(L, 0);
        lua_pushboolean(L, 0);
        lua_pushstring(L, join ? join->comment.c_str() : "");
        lua_pushnumber(L, join ? static_cast<double>(join->slots.size()) : 0.0);
        for (int i = 0; i < 3; ++i) lua_pushnumber(L, 0);
        return 8;
    }},
    // GetLastQueueStatusIndex() (0x00559ff0 -> 0x00559c40) → where, among the
    // queued slots, the one 0x00beaa0c names sits, counted from one; nil when
    // it is not there. Nothing in 12340 writes 0x00beaa0c (the queue status
    // keeps its dungeon at 0x00beaa28), so what is looked for is a zero slot.
    {"GetLastQueueStatusIndex", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        const auto* queued = gh ? gh->getLfgQueuedSlots() : nullptr;
        constexpr uint32_t kLastQueueStatusSlot = 0;
        if (queued) {
            for (size_t i = 0; i < queued->size(); ++i) {
                if ((*queued)[i] != kLastQueueStatusSlot) continue;
                lua_pushnumber(L, static_cast<double>(i + 1));
                return 1;
            }
        }
        lua_pushnil(L);
        return 1;
    }},
    // The two buttons on the dungeon-ready dialog, and the same pair on the
    // minimap's queue menu. Neither was bound, so a pop that did appear could
    // not be answered - and it did not appear either, because LFG_PROPOSAL_SHOW
    // was not fired.
    //
    // Both answer through 0x00554450. Only AcceptProposal (0x005545e0) asks
    // the taint check first (0x005191c0 kind 9: insecure code only inside a
    // hardware event); RejectProposal (0x00554600) is push 0 / call
    // 0x00554450 and nothing else.
    {"AcceptProposal", [](lua_State* L) -> int {
        if (!taint::allowed(L, 9)) return 0;
        auto* gh = getGameHandler(L);
        if (gh && gh->getLfgProposalId() != 0) {
            gh->lfgAcceptProposal(gh->getLfgProposalId(), true);
        }
        return 0;
    }},
    {"RejectProposal", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        if (gh && gh->getLfgProposalId() != 0) {
            gh->lfgAcceptProposal(gh->getLfgProposalId(), false);
        }
        return 0;
    }},

    // GetLFGQueuedList([table]) (0x00557520) → the queued dungeons as keys,
    // each true: the party's in a group, the player's otherwise. A table
    // passed in is emptied and filled rather than a new one made.
    {"GetLFGQueuedList", [](lua_State* L) -> int {
        if (lua_type(L, 1) != LUA_TTABLE && lua_gettop(L) > 0 && !lua_isnil(L, 1)) {
            return luaL_error(L, "Usage: GetLFDQueuedList([table])");
        }
        if (lua_type(L, 1) == LUA_TTABLE) {
            lua_settop(L, 1);
            lua_pushnil(L);
            while (lua_next(L, 1) != 0) {
                lua_pop(L, 1);
                lua_pushvalue(L, -1);
                lua_pushnil(L);
                lua_rawset(L, 1);
            }
        } else {
            lua_settop(L, 0);
            lua_newtable(L);
        }
        auto* gh = getGameHandler(L);
        if (const auto* queued = gh ? gh->getLfgQueuedSlots() : nullptr) {
            for (const uint32_t slot : *queued) {
                lua_pushnumber(L, slot & 0x00FFFFFFu);
                lua_pushboolean(L, 1);
                lua_rawset(L, -3);
            }
        }
        return 1;
    }},
    // Whether a row can be queued for at all. Nothing is locked here - see
    // GetLFDChoiceLockedState - so the answer is yes and the server decides.
    // IsLFGDungeonJoinable(dungeonID) (0x0055a040 -> 0x00559c90): nothing for a
    // dungeon LFGDungeons has no row for; else false where the player's own
    // lock list locks it, or - for any dungeon but type 2 - any party member's
    // does, and true otherwise.
    {"IsLFGDungeonJoinable", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: IsLFGDungeonJoinable(dungeonID)");   // 0x0055a040
            auto* gh = getGameHandler(L);
            const auto id = static_cast<uint32_t>(lua_tointeger(L, 1)) & 0x00FFFFFFu;
            const game::LfgDungeon* d = gh ? lfgDungeonById(gh, id) : nullptr;
            if (!d) return 0;
            bool joinable = true;
            if (gh->hasLfgPlayerLocks()) {
                const auto& locks = gh->getLfgLocks();
                if (auto it = locks.find(id); it != locks.end() && it->second != 0) joinable = false;
            }
            if (joinable && d->typeId != 2 && gh->hasLfgPartyLocks()) {
                for (const auto& member : gh->getLfgPartyLocks())
                    for (const auto& [entry, status] : member.locks)
                        if ((entry & 0x00FFFFFFu) == id && status != 0) joinable = false;
            }
            lua_pushboolean(L, joinable ? 1 : 0);
            return 1;
        }},
    // GetLFGQueueStats() → hasData, leaderNeeds, tankNeeds, healerNeeds,
    //   dpsNeeds, instanceType, instanceName, averageWait, tankWait,
    //   healerWait, damageWait, myWait, queuedTime
    //
    // 0x00553f90: nothing at all unless the server's record for the player's
    // side says joined (+0) and queued (+2) and a queue status has named a
    // dungeon (0x00beaa28). The waits pass as the server sent them (-1
    // included); a dungeon without an LFGDungeons row answers its eight
    // values nil. queuedTime is the moment fixed when the status came.
    {"GetLFGQueueStats", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        const game::LfgUpdateBody* rec = gh ? gh->getLfgServerRecord() : nullptr;
        if (!rec || !rec->extraInfo || !rec->queued || gh->getLfgQueueStatusDungeon() == 0)
            return 0;
        const uint32_t dungeonId = gh->getLfgQueueStatusDungeon();
        const game::LfgDungeon* d = nullptr;
        for (const auto& e : gh->getLfgDungeons()) {
            if (e.id == dungeonId) { d = &e; break; }
        }
        lua_pushboolean(L, 1);                                   // 1: hasData
        lua_pushnumber(L, 0);                                    // 2: leaderNeeds
        lua_pushnumber(L, gh->getLfgNeedTank());                 // 3: tankNeeds
        lua_pushnumber(L, gh->getLfgNeedHealer());               // 4: healerNeeds
        lua_pushnumber(L, gh->getLfgNeedDps());                  // 5: dpsNeeds
        if (!d) {
            for (int i = 0; i < 8; ++i) lua_pushnil(L);
            return 13;
        }
        lua_pushnumber(L, d->typeId);                            // 6: instanceType
        lua_pushstring(L, d->name.c_str());                      // 7: instanceName
        lua_pushnumber(L, gh->getLfgAvgWaitSec());               // 8: averageWait
        lua_pushnumber(L, gh->getLfgWaitTank());                 // 9: tankWait
        lua_pushnumber(L, gh->getLfgWaitHealer());               // 10: healerWait
        lua_pushnumber(L, gh->getLfgWaitDps());                  // 11: damageWait
        lua_pushnumber(L, gh->getLfgMyWaitSec());                // 12: myWait
        lua_pushnumber(L, gh->getLfgQueuedSince());              // 13: queuedTime
        return 13;
    }},

    // ---- Detail this client does not keep ----
    //
    // Each of these is a real feature answered empty, not a feature that does
    // not exist. Named separately so a later pass can see what is left.

    // GetLFGProposalMember(index) → isLeader, role, level, responded,
    //                                accepted, name, class
    //
    // The proposal does carry its group - role, whether it is you, whether the
    // player has answered and what they said - once the header is read at the
    // right offsets. What it does not carry is names, levels or classes: the
    // server sends none, so those stay nil rather than being invented, and the
    // dialog draws a role icon and a tick per row, which is what it is for.
    {"GetLFGProposalMember", [](lua_State* L) -> int {
        if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetLFGProposalMember(index)");   // 0x00553000
        auto* gh = getGameHandler(L);
        const int index = static_cast<int>(luaL_optinteger(L, 1, 0));
        // Nothing at all without a held proposal or for an index outside the
        // five rows (0x00553000: `return 0`); a row the realm left empty reads
        // as the zeroed row it is in the client's table.
        if (!gh || gh->getLfgProposalId() == 0 || index < 1 || index > 5) return 0;
        const auto& members = gh->getLfgProposalMembers();
        static const game::LfgProposalMember kEmptyRow{};
        const auto& m = index <= static_cast<int>(members.size())
                            ? members[static_cast<size_t>(index) - 1] : kEmptyRow;
        // The group leader of the offered party, which is not a separate field:
        // it is bit 0 of the very mask the next value's name comes from
        // (0x00553000:2519 pushes `roles & 1`, then tests 2/4/8 for the token).
        lua_pushboolean(L, (m.role & 0x01) ? 1 : 0);  // 1: isLeader
        // The same tokens GetTexCoordsForRole indexes by. The mask is the one
        // SetLFGRoles sends: 2 tank, 4 healer, 8 damage.
        lua_pushstring(L, (m.role & 0x02) ? "TANK"
                        : (m.role & 0x04) ? "HEALER"
                        : (m.role & 0x08) ? "DAMAGER"
                                          : "UNKNOWN");   // 2: role
        // Nought rather than nil, which is what the client answers here
        // (0x00553000:2527) while leaving the two strings nil: the packet has no
        // level either, but this one is read as a number by its callers.
        lua_pushnumber(L, 0);                        // 3: level - not sent
        lua_pushboolean(L, m.answered ? 1 : 0);      // 4: responded
        lua_pushboolean(L, m.accepted ? 1 : 0);      // 5: accepted
        lua_pushnil(L);                              // 6: name - not sent
        lua_pushnil(L);                              // 7: class - not sent
        return 7;
    }},
    // GetLFGProposalEncounter(index) (0x00554440 -> 0x00554380) - one boss of
    // the dungeon being offered, by its position in DungeonEncounter.dbc. The
    // client takes the proposal's own slot dword (0x00bea980), masks its type
    // byte off to get the LFGDungeons row, reads that row's map and difficulty
    // (record +0x1c and +0x20, the pair the raid browser hands the same table),
    // and counts that many bosses down out of the encounter table - the walk
    // lfgEncounterAt already makes, and the third value the mask bit test at
    // 0x005538b0:3062 does. With no proposal, or with a dungeon the DBC has no
    // row for, it runs the identical walk with map, difficulty and index all
    // nought (0x00554380:3553), which matches no row and answers three nils;
    // that call is reproduced rather than short-circuited so the answer stays
    // the client's own even if the table ever names map nought.
    //
    // The number is required - the client raises "Usage:
    // GetLFGProposalEncounter(index)" without it (0x00554380:3533) - and a
    // non-number is what the arg check accepts and the number read turns into
    // nought, which is the walk past the end of the list.
    //
    // The loop this feeds is lfdframe.lua:647-666, and it bounds itself: the
    // count comes from select(8, GetLFGProposal()), the twelfth value is the
    // holiday flag, and the handler returns at once when the count is nought or
    // the flag is set.  So while the eighth was hardcoded this call was dead
    // rather than wrong - a zero count and a nil name agree with each other -
    // and only the pair being off together made the proposal's tooltip list no
    // bosses at all while the raid browser's (SearchLFGGetEncounterResults, over
    // there) listed them fine.  Nothing else has to arrive first for it to run:
    // there is no separate boss-count name anywhere, neither in the interface nor
    // in the binary - GetLFGBosses is not even a string in the executable - and
    // the count is one of the values above, derived from the same two tables.
    {"GetLFGProposalEncounter", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        if (!gh || !lua_isnumber(L, 1))
            return luaL_error(L, "Usage: GetLFGProposalEncounter(index)");
        const lua_Integer index = static_cast<lua_Integer>(lua_tonumber(L, 1));
        const game::LfgDungeon* dungeon
            = lfgDungeonById(gh, gh->getLfgProposalDungeonId());
        const uint32_t mapId   = dungeon ? dungeon->mapId        : 0;
        const uint32_t diff    = dungeon ? dungeon->difficulty   : 0;
        const uint32_t mask    = dungeon ? gh->getLfgProposalEncountersDone() : 0;
        // index - 1 as the client passes it, an int counting down: nought or
        // less counts past the end and answers nothing.
        const uint32_t which   = dungeon ? static_cast<uint32_t>(index - 1) : 0u;
        const auto* boss = game::lfgEncounterAt(gh->getDungeonEncounters(),
                                                mapId, diff, which);
        if (!boss) {
            lua_pushnil(L); lua_pushnil(L); lua_pushnil(L);
            return 3;
        }
        lua_pushstring(L, boss->name.c_str());                   // 1: name
        // Nil, which is the client's own answer: the spell-icon column of the
        // DungeonEncounter.dbc on disk is zero in every row, so its lookup
        // resolves to nothing (0x005538b0:3050-3059, over in the note above
        // SearchLFGGetEncounterResults).
        lua_pushnil(L);                                        // 2: texture
        lua_pushboolean(L, game::lfgEncounterDone(mask, *boss) ? 1 : 0);   // 3: isKilled
        return 3;
    }},
    // GetLFGBootProposal() → inProgress, didVote, myVote, targetName,
    //                          totalVotes, bootVotes, timeLeft, reason
    //
    // Answered nil under a note saying the target's name and the reason were
    // not parsed. The reason was parsed all along, and the name is the victim
    // guid the same handler reads - the packet carries no name, which is why
    // looking for one found nothing. The three flags in front of the guid were
    // read and dropped; without them the dialog cannot tell a vote it has
    // already answered from one it has not.
    {"GetLFGBootProposal", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        // 0x00554a60: false alone while no vote runs.
        if (!gh || !gh->isLfgBootInProgress()) {
            lua_pushboolean(L, 0);
            return 1;
        }
        lua_pushboolean(L, 1);
        lua_pushboolean(L, gh->hasLfgBootVoted() ? 1 : 0);
        lua_pushboolean(L, gh->getLfgBootMyVote() ? 1 : 0);
        // The victim's name as the name cache answers it at the call
        // (0x0067d770 with no callback), nil while it is not known.
        const std::string target = gh->lookupName(gh->getLfgBootVictimGuid());
        if (target.empty()) lua_pushnil(L);
        else lua_pushstring(L, target.c_str());
        lua_pushnumber(L, gh->getLfgBootTotal());
        lua_pushnumber(L, gh->getLfgBootVotes());
        lua_pushnumber(L, gh->getLfgBootTimeLeft());
        lua_pushstring(L, gh->getLfgBootReason().c_str());
        return 8;
    }},
    // GetLFGDungeonRewards(dungeonID) → doneToday, moneyBase, moneyVar,
    //                                    experienceBase, experienceVar, numRewards
    //
    // Numbers, not nil, and that matters more than the values:
    // LFDDungeonReadyDialog_UpdateRewards does
    // `moneyBase + moneyVar * numRandoms` on the line after asking, so a nil
    // raises - and it runs from the same branch of the ready dialog that draws
    // the rest, which is the branch a fresh pop opens in.
    //
    // 0x00557aa0: nothing at all for an id LFGDungeons has no row for; else
    // the record keyed id | row type << 24 (0x00557480) - done, money (+0x14),
    // var money (+0x1c), xp (+0x18), var xp (+0x20), each a signed int
    // (fild), and the item count; without a record false and five noughts.
    {"GetLFGDungeonRewards", [](lua_State* L) -> int {
        if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetLFGDungeonRewards(dungeonID)");   // 0x00557aa0
        auto* gh = getGameHandler(L);
        const uint32_t dungeonId = static_cast<uint32_t>(luaL_optinteger(L, 1, 0));
        const game::LfgDungeon* row = lfgDungeonById(gh, dungeonId);
        if (!row) return 0;
        const game::LfgReward* r = lfgRewardByEntry(
            gh, (dungeonId & 0x00FFFFFFu) | (row->typeId << 24));
        const auto asInt = [](uint32_t v) { return static_cast<double>(static_cast<int32_t>(v)); };
        lua_pushboolean(L, r && r->done ? 1 : 0);                    // doneToday
        lua_pushnumber(L, r ? asInt(r->money) : 0);                  // moneyBase
        lua_pushnumber(L, r ? asInt(r->moneyVar) : 0);               // moneyVar
        lua_pushnumber(L, r ? asInt(r->experience) : 0);             // experienceBase
        lua_pushnumber(L, r ? asInt(r->experienceVar) : 0);          // experienceVar
        lua_pushnumber(L, r ? static_cast<double>(r->items.size()) : 0);  // numRewards
        return 6;
    }},
    // GetLFGDungeonRewardInfo(dungeonID, index) → name, texturePath, quantity
    //
    // The caller guards the texture with "we may be waiting on the item data
    // to come from the server", which is exactly this client's position before
    // an item query answers.
    // The four the dungeon finder calls and nothing answered.
    //
    // Two of them run on their own: LFDDungeonReadyPopup asks for both lock
    // infos in its OnShow, and suppressing that popup does not stop its
    // handlers - a hidden frame still runs them - so with LFG_PROPOSAL_SHOW
    // fired, forming a group raised on a nil global whether or not this
    // element had been handed over.
    // SearchLFGSort("type") - 0x0055d2b0, an OnClick on one of the browse panel's
    // seven column headers (lfrframe.xml:697-805 gives each its `sortType` word).
    // "group" swaps which of the two arrays of rows is walked first and sorts nothing
    // (0x0055d2b0:10645, 10709-10711); any other word moves that key to the front of
    // the seven, and reverses it if it was already front (:10684-10705). With no word
    // at all the client answers `Usage: SearchLFGSort("type")` and changes nothing
    // (:10638-10642), which is what happens here too.
    {"SearchLFGSort", [](lua_State* L) -> int {
        if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: SearchLFGSort(\"type\")");
        auto* gh = getGameHandler(L);
        if (!gh) return 0;
        gh->sortLfgBrowser(lua_tostring(L, 1));
        return 0;
    }},
    // LeaveLFG() (0x00554160 -> 0x00553ab0).
    {"LeaveLFG", [](lua_State* L) -> int {
        if (auto* gh = getGameHandler(L)) gh->lfgLeaveLocal();
        return 0;
    }},
    // 0x005569d0 / 0x00556a50: each its own counter and stamp (0x00acdd60 /
    // 0x00beabb8, 0x00acdd64 / 0x00beabbc) - more than two asks within ten
    // seconds of the last reset are held back; true when the request went.
    {"RequestLFDPlayerLockInfo", [](lua_State* L) -> int {
        static int count = 0;
        static double stamp = 0.0;
        if (!lfdLockAskAllowed(count, stamp)) { lua_pushboolean(L, 0); return 1; }
        if (auto* gh = getGameHandler(L)) gh->requestLfgPlayerLockInfo();
        lua_pushboolean(L, 1);
        return 1;
    }},
    {"RequestLFDPartyLockInfo", [](lua_State* L) -> int {
        static int count = 0;
        static double stamp = 0.0;
        if (!lfdLockAskAllowed(count, stamp)) { lua_pushboolean(L, 0); return 1; }
        if (auto* gh = getGameHandler(L)) gh->requestLfgPartyLockInfo();
        lua_pushboolean(L, 1);
        return 1;
    }},
    // GetLFGDungeonRewardLink(dungeonID, index) → the item link for a reward,
    // which shift-clicking a reward icon puts in chat. Same row
    // GetLFGDungeonRewardInfo below reads, said as a link.
    // 0x00557d60 looks the record up as a RANDOM dungeon's whatever the id
    // (id | 0x6000000, no LFGDungeons row asked) and answers nothing at all
    // for no item there or one the cache does not hold.
    {"GetLFGDungeonRewardLink", [](lua_State* L) -> int {
        if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2)) return luaL_error(L, "Usage: GetLFGDungeonRewardLink(dungeonID, lootIndex)");   // 0x00557d60
        auto* gh = getGameHandler(L);
        const uint32_t dungeonId = static_cast<uint32_t>(luaL_optinteger(L, 1, 0));
        const int index = static_cast<int>(luaL_optinteger(L, 2, 0));
        const game::LfgReward* e = lfgRewardByEntry(gh, (dungeonId & 0x00FFFFFFu) | 0x06000000u);
        if (!e || index < 1 || index > static_cast<int>(e->items.size())) return 0;
        const auto& item = e->items[static_cast<size_t>(index) - 1];
        // 0x0067ca30 with no callback: the cache is read, nothing is asked.
        const auto* info = gh->getItemInfo(item.itemId);
        if (!info || !info->valid) return 0;
        lua_pushstring(L, game::buildItemLink(item.itemId, info->quality,
                                              info->name, gh->getPlayerLevel()).c_str());
        return 1;
    }},
    // 0x00557be0: nothing at all for an id LFGDungeons has no row for, for a
    // row that is neither type 6 (random) nor flagged 4 (the holiday rows),
    // or for an index with no item in the record keyed id | row type << 24
    // (0x005574c0).
    {"GetLFGDungeonRewardInfo", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        const uint32_t dungeonId = static_cast<uint32_t>(luaL_optinteger(L, 1, 0));
        const int index = static_cast<int>(luaL_optinteger(L, 2, 0));
        const game::LfgDungeon* row = lfgDungeonById(gh, dungeonId);
        if (!row || (row->typeId != 6 && (row->flags & 4u) == 0)) return 0;
        const game::LfgReward* e = lfgRewardByEntry(
            gh, (dungeonId & 0x00FFFFFFu) | (row->typeId << 24));
        if (!e || index < 1 || index > static_cast<int>(e->items.size())) return 0;
        const auto& item = e->items[static_cast<size_t>(index) - 1];
        const auto* info = gh->getItemInfo(item.itemId);
        // An item not known yet answers an empty name and is asked for;
        // the answer that finds it raises LFG_UPDATE_RANDOM_INFO, so the
        // reward list fills itself in (0x00557be0 with 0x00552950).
        if (!info || !info->valid) askItemForEvent(gh, item.itemId, "LFG_UPDATE_RANDOM_INFO");
        lua_pushstring(L, info && info->valid ? info->name.c_str() : "");
        const std::string icon = gh->getItemIconPath(item.displayInfoId);
        if (icon.empty()) lua_pushnil(L); else lua_pushstring(L, icon.c_str());
        lua_pushnumber(L, item.count);
        return 3;
    }},
    // The random dungeon the picker opens on. The first one offered that is
    // not locked, which is what "best choice" means with nothing better to
    // rank by; nil rather than zero when there is none, because the caller
    // tests it and falls back to the specific-dungeon list.
    {"GetRandomDungeonBestChoice", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        if (!gh) return luaReturnNil(L);
        // 0x00559ea0: of the random dungeons the realm offered, the unlocked
        // one 0x00559da0 ranks best - the highest expansion, then the highest
        // middle of the target range, then the highest minimum level, each
        // range taken for this account's expansion (0x006349f0). A later row
        // wins a tie only by being strictly better, so the first stays.
        const auto& locks = gh->getLfgLocks();
        const game::LfgDungeon* best = nullptr;
        for (const auto& r : gh->getLfgRewards()) {
            auto it = locks.find(r.dungeonId);
            if (it != locks.end() && it->second != 0) continue;
            const game::LfgDungeon* d = lfgDungeonById(gh, r.dungeonId & 0xffffffu);
            if (!d || d->typeId != 6) continue;
            if (best) {
                if (d->expansion != best->expansion) {
                    if (d->expansion < best->expansion) continue;
                } else {
                    const auto ld = gh->lfgDungeonLevels(*d), lb = gh->lfgDungeonLevels(*best);
                    const int md = static_cast<int>(ld.minRecLevel + ld.maxRecLevel) / 2;
                    const int mb = static_cast<int>(lb.minRecLevel + lb.maxRecLevel) / 2;
                    if (md != mb) {
                        if (md < mb) continue;
                    } else if (!(lb.minLevel < ld.minLevel)) {
                        continue;
                    }
                }
            }
            best = d;
        }
        if (!best) return 0;   // 0x00553120: no values without a choice
        lua_pushinteger(L, static_cast<lua_Integer>(best->id));
        return 1;
    }},
    // The random dungeon's own row, which the picker shows above the list.
    // GetNumRandomDungeons() (0x005553b0) - how many random dungeons the realm
    // offers: the length of SMSG_LFG_PLAYER_INFO's list (0xbeaa74), not the
    // catalogue's random rows.
    {"GetNumRandomDungeons", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        lua_pushinteger(L, gh ? static_cast<lua_Integer>(gh->getLfgRewards().size()) : 0);
        return 1;
    }},
    // GetLFGRandomDungeonInfo(index) (0x005555d0) → id, then the fourteen
    // values GetLFGDungeonInfo gives for it (0x005553f0). The index names an
    // entry of the realm's list, in its order; the id is that entry's low 24
    // bits. An id with no catalogue row is the id alone; past the list,
    // nothing.
    {"GetLFGRandomDungeonInfo", [](lua_State* L) -> int {
        if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetLFGRandomDungeonInfo(index)");   // 0x005555d0
        auto* gh = getGameHandler(L);
        const lua_Integer index = static_cast<lua_Integer>(lua_tonumber(L, 1));
        if (!gh) return 0;
        const auto& list = gh->getLfgRewards();
        if (index < 1 || static_cast<size_t>(index) > list.size()) return 0;
        const uint32_t id = list[static_cast<size_t>(index - 1)].dungeonId & 0xFFFFFFu;
        lua_pushinteger(L, static_cast<lua_Integer>(id));
        return 1 + pushLfgDungeonInfo(L, gh, id);
    }},
    // GetLFGDungeonInfo(id) - the same values as a row of the info table,
    // asked one at a time (0x00555590 -> 0x005553f0).
    {"GetLFGDungeonInfo", [](lua_State* L) -> int {
        if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetLFGDungeonInfo(dungeonID)");   // 0x00555590
        auto* gh = getGameHandler(L);
        const uint32_t id = static_cast<uint32_t>(luaL_optinteger(L, 1, 0));
        if (!gh || id == 0) return luaReturnNil(L);
        const int n = pushLfgDungeonInfo(L, gh, id);
        return n > 0 ? n : luaReturnNil(L);
    }},
    // GetInstanceLockTimeRemainingEncounter(encounterIndex) → name, texture, isKilled
    //
    // The boss list the bind-or-leave dialog draws over its own text. What the
    // note here used to say - that the saved-instance list has no encounter
    // breakdown in it - is true of the listing of the *other* instances a
    // character is locked to, and beside the point: this is the instance the
    // character is standing in, whose bosses come from the very table the queue
    // proposal's list and the raid browser's tooltip walk, joined on the
    // realm-told map and difficulty pair instead of an offered dungeon's.
    // 0x00516410 hands 0x005538b0 0x00bd088c and 0x00bd0894, which are what
    // GetInstanceInfo and GetDungeonDifficulty answer from (a difficulty of
    // SMSG_INSTANCE_DIFFICULTY's own, from nought).
    //
    // Answering nils was not a blank list either: InstanceLock_OnEnter
    // (lfrframe.lua:684-700) walks `for i = 1, encountersTotal` the moment the
    // mask names one boss down, and calls
    // `GameTooltip:AddDoubleLine(nil, BOSS_ALIVE, …)` on the name that never
    // came back - the handler the dialog itself registers, so hovering it
    // raised a Lua error rather than saying nothing.
    //
    // 0x00513b90 hands out (milliseconds left, mask, previously-saved) and
    // zeroes all three once the countdown has run out, and past that the client
    // still walks the table, with map 0, difficulty 0, index 0 and an empty
    // mask - a row the table has none of, which is the three nils either way.
    // WoWee's prompt state lapses on the same countdown
    // (social_handler.cpp:6038-6045), so one test says both.
    {"GetInstanceLockTimeRemainingEncounter", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        // The client's check is of the argument *count*, and every caller in the
        // interface passes a loop counter; the miss is its own string.
        if (!gh || !lua_isnumber(L, 1))
            return luaL_error(L, "Usage: GetInstanceLockTimeRemainingEncounter(encounterIndex)");
        const lua_Integer index = static_cast<lua_Integer>(lua_tonumber(L, 1));
        float secondsLeft = 0.0f;
        bool previouslySaved = false;
        uint32_t completedMask = 0;
        const bool prompt = gh->getInstanceLockPrompt(secondsLeft, previouslySaved, completedMask);
        // index - 1 as the client passes it: nought or less counts down past the
        // end of the instance's rows and answers nothing.
        const auto* boss = prompt
            ? game::lfgEncounterAt(gh->getDungeonEncounters(), gh->getCurrentMapId(),
                                   gh->getInstanceDifficulty(),
                                   static_cast<uint32_t>(index - 1))
            : nullptr;
        if (!boss) {
            lua_pushnil(L); lua_pushnil(L); lua_pushnil(L);
            return 3;
        }
        lua_pushstring(L, boss->name.c_str());   // 1: name, in the file's own order
        // Nil, which is the client's own answer: the spell-icon column of the
        // DungeonEncounter.dbc on disk is zero in every row, so its store lookup
        // resolves to nothing (0x005538b0:3050-3059).
        lua_pushnil(L);                          // 2: texture
        lua_pushboolean(L, game::lfgEncounterDone(completedMask, *boss) ? 1 : 0);   // 3: isKilled
        return 3;
    }},
    // The countdown on the bind-or-leave dialog, read every frame by its
    // OnUpdate. A zero closes the dialog, which is what should happen when
    // there is nothing pending.
    //
    // Four values, and the last two are derived rather than sent (0x00516340 →
    // 0x00553830): one walk of the encounter table over this instance's map and
    // difficulty counts the total, and among just those rows the ones whose bit
    // the mask names count as done. The packet says which bosses are done, as a
    // mask, and never how many there are, so neither number has a source of its
    // own. Counting the mask's set bits, as this did, counts bosses the table
    // does not name as done: the pair decides which rows belong to the instance
    // at all, and where none do the client answers nought bosses killed while a
    // population count of the mask answers as many as the realm ticked.
    {"GetInstanceLockTimeRemaining", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        float secondsLeft = 0.0f;
        bool previouslySaved = false;
        uint32_t completedMask = 0;
        const bool prompt = gh && gh->getInstanceLockPrompt(secondsLeft, previouslySaved, completedMask);
        // The pair is matched exactly, as 0x00553830 matches it: both fields of
        // the row against both of the instance's, with no "difficulty 0 means
        // every difficulty" fallback - and the file does not need one. Trial of
        // the Crusader, map 649, carries its five bosses at each of 0, 1, 2 and
        // 3; an instance filed under 0 and 1 alone - Naxxramas at 533, fifteen
        // rows at each - is one the client answers no bosses at for a
        // difficulty its own file never lists it at.
        //
        // The walk also runs with no prompt pending: past the expiry
        // 0x00516340 zeroes the countdown, the mask and the saved flag and still
        // asks for the pair, so a dialog that outlives its own countdown keeps
        // this map's boss count and loses only the killed half of it, which is
        // the empty mask doing that rather than a second branch.
        const auto counts = gh
            ? game::countLfgEncounters(gh->getDungeonEncounters(), gh->getCurrentMapId(),
                                       gh->getInstanceDifficulty(), prompt ? completedMask : 0u)
            : game::LfgEncounterCounts{};
        // Whole seconds: the client divides its milliseconds by 1000 as
        // integers. WoWee's countdown is a frame-decayed float, and the dialog
        // takes SecondsToTime(ceil(lockTimeleft)) of what it is handed
        // (staticpopup.lua:2452,2467), so a fraction displays as the second up.
        lua_pushnumber(L, static_cast<double>(static_cast<uint32_t>(secondsLeft)));
        lua_pushboolean(L, previouslySaved ? 1 : 0);
        // Both as numbers, which is what the client pushes them as (0x0084e2a0):
        // the OnUpdate hands them straight to string.format's BOSSES_KILLED.
        lua_pushnumber(L, static_cast<double>(counts.total));
        lua_pushnumber(L, static_cast<double>(counts.complete));
        return 4;
    }},
    // Accept and be saved to the instance, or decline and go to the graveyard.
    // The server does neither until one of the two arrives.
    {"RespondInstanceLock", [](lua_State* L) -> int {
        // 0 and "0" are no (0x00613ed0).
        if (auto* gh = getGameHandler(L)) gh->respondInstanceLock(luaClientSwitchArg(L, 1, false));
        return 0;
    }},
    // Whether a unit is sitting out a deserter or a random-dungeon cooldown.
    //
    // Both are one aura (lua_UnitHasLfgDebuff above). They used to answer no
    // outright, which looked safe - "answering yes would grey out a queue the
    // server would have allowed" - but nothing these two answer greys anything
    // out. The only caller is lfdframe.lua:951-1031, over `party1`..`party4`:
    // the queue frame's own list names each member and writes READY under the
    // name in green, or DESERTER or ON COOLDOWN in red, and shows that list over
    // the random-difficulty frame too when somebody is desertering. Whether a
    // queue may start is the realm's to say, and it says the same whatever this
    // answers here.
    {"UnitHasLFGDeserter",       lua_UnitHasLfgDebuff<71041>},
    {"UnitHasLFGRandomCooldown", lua_UnitHasLfgDebuff<71328>},
    // The “continue examining” notice a queued party is offered:
    // CanPartyLFGBackfill (0x00553170) asks one gate, and GetPartyLFGBackfillInfo
    // (0x005556d0) answers the same gate with three values off that dungeon's row
    // of LFGDungeons.dbc. lfdframe.lua:124-135 puts the row's name into the queue
    // frame's own banner, and lfgframe.lua:79-85 uses the same answer to decide
    // whether the realm's offer dialog is still wanted.
    //
    // All three of the gate's parts were already being read but one. The roster
    // handler 0x006d8870 takes the party's queue block inside its `groupType & 8`
    // branch as one byte and a dword (0x006d88d1, 0x006d88e2): the dword is kept
    // here as lfgDungeonEntry, the count this wants is the same handler's member
    // tally kept as realGroupPartyCount (partyBackfillEntry above), and the byte
    // - which this client used to read and drop - is now kept as lfgState.
    //
    // The name, id and type are one row read through the entry's low twenty-four
    // bits. The pointer the client indexes sits 0x40 into the record — its +0x1c
    // and +0x20 are the map and difficulty this file reads as fields 23 and 24 —
    // so what it calls [1] and [10] are the record's 17 and 26: the name, and the
    // type kept here as typeId. An id with no row is answered from the entry's two
    // halves, which is where that type is packed anyway; the client dereferences a
    // null row there and dies inside its own store.
    //
    // Answering false was not inert. `not CanPartyLFGBackfill()` is what hides
    // LFG_OFFER_CONTINUE on every PARTY_MEMBERS_CHANGED, and the realm offers
    // that dialog on its own through SMSG_LFG_OFFER_CONTINUE, which this client
    // already handles - so every roster of a party took the offer down with it.
    {"CanPartyLFGBackfill", [](lua_State* L) -> int {
        lua_pushboolean(L, partyBackfillEntry(getGameHandler(L)) != 0);
        return 1;
    }},
    {"GetPartyLFGBackfillInfo", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        const uint32_t entry = partyBackfillEntry(gh);
        if (entry == 0) return 0;
        const game::LfgDungeon* d = lfgDungeonById(gh, entry & 0xffffffu);
        // name, row id, type. The name has to be a string: the banner
        // concatenates it into a colour code, and nil there is a Lua error.
        lua_pushstring(L, d ? d->name.c_str() : "");
        lua_pushnumber(L, d ? static_cast<double>(d->id)
                            : static_cast<double>(entry & 0xffffffu));
        lua_pushnumber(L, d ? static_cast<double>(d->typeId)
                            : static_cast<double>(entry >> 24));
        return 3;
    }},
    // PartyLFGStartBackfill (0x0055a0c0), LFG_OFFER_CONTINUE's accept
    // (staticpopup.lua:2809): no roles in lfgSelectedRoles (0x00bd0a28 +0x30,
    // leader bit aside) -> ERR_LFG_NO_ROLES_SELECTED (0x2bd); else in a party
    // of 1-3 others with a dungeon entry and the LFG state's bit 2 clear (the
    // entry GetPartyLFGBackfillInfo shows) the local record is emptied, the
    // entry put in and CMSG_LFG_JOIN sent (0x00559340, 0x00559b70,
    // 0x005572d0) - answered true; otherwise nothing (T513).
    {"PartyLFGStartBackfill", [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        if (!gh) return 0;
        const uint8_t roles = offeredRoles(gh);
        if ((roles & 0xfeu) == 0) {
            gh->playGameErrorSound("ERR_LFG_NO_ROLES_SELECTED");
            gh->addUIError(game::interfaceString("ERR_LFG_NO_ROLES_SELECTED", "You must select at least one role."));
            return 0;
        }
        const uint32_t entry = partyBackfillEntry(gh);
        if (entry == 0) return 0;
        gh->lfgStartBackfill(entry, roles);
        lua_pushboolean(L, 1);
        return 1;
    }},
    // A note shown beside the queue. Nothing carries it.
    // SetLFGComment([text]) (0x00553f50 -> 0x005539a0): kept for the next
    // join, and sent at once while joined.
    {"SetLFGComment", [](lua_State* L) -> int {
        const char* text = lua_isstring(L, 1) ? lua_tostring(L, 1) : nullptr;
        if (auto* gh = getGameHandler(L)) gh->lfgSetComment(text ? text : "");
        return 0;
    }},

    // ---- The raid browser ----
    //
    // A separate system from the queue: it searches for groups already forming
    // rather than building one. None of it is implemented, and the counts answer
    // zero so every loop over results runs zero times. What is answered here is
    // shaped to the client's own answers rather than to "nothing", because a
    // placeholder that answers the wrong *kind* of nothing switches the interface
    // off somewhere else:
    //
    //   SearchLFGGetNumResults    two numbers (this client's returns both the
    //                             shown count and the total, and lfrframe.lua
    //                             names both: `numResults, totalResults`).
    //   SearchLFGGetJoinedID      the joined id, or nothing while none is joined
    //                             - see the binding itself for why zero will not
    //                             do.
    //
    // The requests and the rows are both read now: this client sends
    // CMSG_SEARCH_LFG_JOIN (0x35E) and CMSG_SEARCH_LFG_LEAVE (0x35F) at
    // 0x00558ed0 and 0x00558f90, each with the joined id packed as type<<24|id,
    // and SMSG_UPDATE_LFG_LIST is parsed into rows by parseLfgList (0x0055b770).
    // Those rows are then paired the way 0x00553530 resolves an index — a player
    // record plus the listing attached to it, whose other listings are its
    // members (buildLfgBrowserRows) — and what a pair answers is the field the
    // client's own getter pushes from that record, 0x00555fd0 for the fourteen
    // below. Where that getter falls back, this falls back the same way:
    //
    //   SearchLFGGetNumResults    the rows shown (both arrays' sizes, +0x6c and
    //                             +0x7c of the shown copy, member-less group
    //                             records included), then the total: the sum of
    //                             the two uint32s the list packet carries after
    //                             its block counts (0x00beaaa4/0x00beaaa0, copied
    //                             to 0x00beab2c/0x00beab28 by 0x0055b1a0). Both
    //                             are zero while no list is held, which is the
    //                             client's own guard on 0x00beab20 (0x00553ba0).
    //   SearchLFGGetResults       fourteen of the thirty-eight this getter pushes
    //                             (0x005529e0 adds 28 values that lfrframe.lua:539
    //                             never asks for), at the row index the UI passes
    //                             down (it counts from one). Name, level, comment,
    //                             partyMembers and status come out of the packet:
    //                             the name from the listing's own guid, falling
    //                             back to "UNKNOWN" as that getter does
    //                             (0x00819d40), the comment from the group record
    //                             when the row has one and from the listing
    //                             otherwise (+0x24 against +0x91), partyMembers as
    //                             the client counts it — one under the members held,
    //                             the row's own listing excluded (0x005534c0).
    //                             areaName stays "UNKNOWN": 0x0065c290 is the generic
    //                             store getter, and the call that fetches this record
    //                             lost both its store and its key in the decompile
    //                             (:4865, :4901). What its records hold can be read off
    //                             how they are used — a name at +0x10 that the "class"
    //                             sort key collates (:4628), a male and a female form
    //                             at +0x14 and +0x18 that 0x007159e0 picks between by
    //                             gender, and a string at +0x1c pushed as this
    //                             getter's eighth value — which adds up to a class
    //                             table record, so the local lfrframe.lua:539 calls
    //                             `areaName` is named for a value this client's getter
    //                             does not answer an area with. It is never read, so
    //                             the fallback costs nothing visible and nothing is
    //                             claimed about which store it is. The class column is
    //                             not that store's: it comes from the row's guid, and
    //                             see the two notes in the binding for what a row with
    //                             no name known answers. The two boss counts are the rows
    //                             DungeonEncounter.dbc holds for the joined
    //                             dungeon's instance — the client walks that table
    //                             by the map id and difficulty its own LFGDungeons
    //                             row carries, and counts among them the bits the
    //                             row's mask holds (0x00553830, fed at
    //                             0x00555fd0:4907-4916). The last four are false: 0x005529e0
    //                             pushes four booleans then 24 numbers, every one
    //                             of those pushes lost its arguments in the
    //                             decompile, and which record field answers
    //                             isLeader / isTank / isHealer / isDamage is not
    //                             established.
    //                             A group record with no listing attached is a
    //                             row the count includes; 0x00555fd0 returns no
    //                             values for it, and so does this.
    //   SearchLFGGetPartyResults  the six lfrframe.lua:628 names, in that getter's
    //                             order (name, level, relationship, className,
    //                             areaName, comment — the two name fields swap
    //                             against the row getter), from the member's own
    //                             listing. The relationship is what the contact
    //                             list answers by guid, "ignored" ahead of "friend"
    //                             as 0x006b52e0 and 0x006b3920 are tried in that
    //                             order, and nothing for a stranger: the tooltip
    //                             shows only members whose relationship is a
    //                             string. A member no name is known for gets the
    //                             client's own answer for that case — nil, an empty
    //                             string, three nils (0x00556280:5010-5016).
    //   SearchLFGGetEncounterResults the boss's name, nothing for its texture and
    //                             whether it is done — see the binding. Nothing for
    //                             the texture is what the client itself answers: the
    //                             spell icon column of the copy on disk is zero in
    //                             every row, so its store lookup answers nothing
    //                             (0x005538b0:3050-3059), and lfrframe.lua:669 keeps
    //                             three names but reads two of them.
    {"SearchLFGGetNumResults",     [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        // 0x00553ba0 pushes both as unsigned doubles.
        lua_pushnumber(L, gh ? static_cast<double>(gh->getLfgBrowserRowCount()) : 0.0);
        lua_pushnumber(L, gh ? static_cast<double>(gh->getLfgBrowserTotal()) : 0.0);
        return 2;
    }},
    {"SearchLFGGetResults",        [](lua_State* L) -> int {
        if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SearchLFGGetResults(index)");   // 0x00555fd0
        auto* gh = getGameHandler(L);
        const lua_Integer index = lua_isnumber(L, 1) ? lua_tointeger(L, 1) : 0;
        const game::LfgBrowserRow* pair = (gh && index > 0)
            ? gh->getLfgBrowserRow(static_cast<uint32_t>(index - 1)) : nullptr;
        if (!pair) return 0;   // as the getter returns for an index out of its range
        const auto* listing = gh->getLfgListRow(pair->listing);
        if (!listing) return 0;
        const auto* group = pair->player == game::kLfgNoRow
            ? nullptr : gh->getLfgListRow(pair->player);
        // The bosses counted are the joined dungeon's instance's, against the
        // row's own mask - the group record's when the row has one and the
        // listing's otherwise, which is the choice at 0x00555fd0:4907-4912.
        const game::LfgDungeon* dungeon = browserDungeon(gh);
        const uint32_t mask = group ? group->encounterMask : listing->encounterMask;
        const game::LfgEncounterCounts bosses = dungeon
            ? game::countLfgEncounters(gh->getDungeonEncounters(), dungeon->mapId,
                                       dungeon->difficulty, mask)
            : game::LfgEncounterCounts{};
        std::string name = gh->lookupName(listing->guid);
        const bool nameKnown = !name.empty();
        if (name.empty()) name = "UNKNOWN";
        lua_pushstring(L, name.c_str());                             // name
        lua_pushinteger(L, listing->level);                          // level
        lua_pushstring(L, "UNKNOWN");                                // areaName
        // The class is not in the list at all. The getter resolves the row's guid
        // through the name cache and reads the class and the gender off the record
        // that answer brought — +0x148 and +0x144 past the name pointer the lookup
        // hands back (0x00555fd0:4873 through 0x0072aab0, and the same read behind the
        // "class" sort key at 0x00555a70:4618-4630). A row whose name is not known
        // therefore has no class either, and the two fall back differently: the class
        // column gets the client's "UNKNOWN" (0x00819d40 at :4874) and the token gets
        // nothing at all (0x0084e280 at :4902), which is the guard lfrframe.lua:553
        // is written around. Where a class is known the name is the store record's,
        // which the client picks between a male and a female form by that gender
        // (0x007159e0: +0x18 then +0x14, falling back to +0x10); this answers the one
        // class name it has, as UnitClass does.
        const uint8_t classId = nameKnown ? gh->lookupPlayerClass(listing->guid) : 0;
        const char* token = luaClassToken(classId);
        if (token) lua_pushstring(L, localizedClassName(gh, classId, 2).c_str());
        else       lua_pushstring(L, "UNKNOWN");                     // className
        lua_pushstring(L, (group ? group->comment : listing->comment).c_str());
        lua_pushinteger(L, static_cast<lua_Integer>(pair->members.size()));  // partyMembers
        lua_pushboolean(L, listing->listed ? 1 : 0);                 // status
        if (token) lua_pushstring(L, token); else lua_pushnil(L);     // class
        lua_pushinteger(L, bosses.total);                            // encountersTotal
        lua_pushinteger(L, bosses.complete);                         // encountersComplete
        lua_pushboolean(L, 0);                                       // isLeader
        lua_pushboolean(L, 0);                                       // isTank
        lua_pushboolean(L, 0);                                       // isHealer
        lua_pushboolean(L, 0);                                       // isDamage
        return 14;
    }},
    // 0x00556280 wants both of its numbers and answers nothing without them,
    // member rows from member[1] up (0x00553490 skips the row's own listing).
    {"SearchLFGGetPartyResults",   [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        if (!gh || !lua_isnumber(L, 1) || !lua_isnumber(L, 2)) return 0;
        const lua_Integer index = lua_tointeger(L, 1);
        const lua_Integer which = lua_tointeger(L, 2);
        const game::LfgBrowserRow* pair = index > 0
            ? gh->getLfgBrowserRow(static_cast<uint32_t>(index - 1)) : nullptr;
        const game::LfgListRow* member =
            (pair && which > 0 && which <= static_cast<lua_Integer>(pair->members.size()))
            ? gh->getLfgListRow(pair->members[static_cast<uint32_t>(which - 1)]) : nullptr;
        std::string name = member ? gh->lookupName(member->guid) : std::string();
        if (name.empty()) {
            lua_pushnil(L);
            lua_pushstring(L, "");
            lua_pushnil(L);
            lua_pushnil(L);
            lua_pushnil(L);
            return 5;
        }
        const char* relationship = nullptr;
        for (const auto& c : gh->getContacts())
            if (c.guid == member->guid) {
                if (c.isIgnored()) relationship = "ignored";
                else if (c.isFriend()) relationship = "friend";
                break;
            }
        lua_pushstring(L, name.c_str());
        lua_pushinteger(L, member->level);
        if (relationship) lua_pushstring(L, relationship); else lua_pushnil(L);
        // The member's class comes from the same place the row's does — the record its
        // guid resolves to, +0x148 — and its fallback is the empty string the client
        // answers with here (DAT_009e14ff at 0x00556280:4990), not the "UNKNOWN" the
        // row getter uses. Not a name the panel shows for a member: lfrframe.lua:628
        // keeps six values and reads the name, the level, the relationship and the
        // comment.
        const uint8_t memberClass = gh->lookupPlayerClass(member->guid);
        if (luaClassToken(memberClass)) lua_pushstring(L, localizedClassName(gh, memberClass, 2).c_str());
        else                            lua_pushstring(L, "");       // className
        lua_pushstring(L, "UNKNOWN");                                // areaName
        lua_pushstring(L, member->comment.c_str());
        return 6;
    }},
    // SearchLFGGetEncounterResults(index, encounterIndex) - 0x00553c30, which
    // wants both numbers and answers nothing at all when the joined list's dungeon
    // has no row of LFGDungeons to read a map and difficulty off (3229-3237). The
    // boss asked for is the encounterIndex-th of that instance in the order the
    // table stores them, and whether it is done comes from the same mask the row's
    // two counts were counted with. Past the end of either - no such row, or no
    // such boss - the client pushes three nils (0x005538b0:3069-3071); its own loop
    // is bounded by encountersTotal, the count of this same walk, so lfrframe.lua
    // never reaches the nil name it would SetText.
    {"SearchLFGGetEncounterResults", [](lua_State* L) -> int {
        if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
            return luaL_error(L, "Usage: SearchLFGGetEncounterResults(index, encounterIndex)");   // 0x00553c30
        auto* gh = getGameHandler(L);
        if (!gh || !lua_isnumber(L, 1) || !lua_isnumber(L, 2)) return 0;
        const game::LfgDungeon* dungeon = browserDungeon(gh);
        if (!dungeon) return 0;
        const lua_Integer index = lua_tointeger(L, 1);
        const lua_Integer which = lua_tointeger(L, 2);
        const game::LfgBrowserRow* pair = index > 0
            ? gh->getLfgBrowserRow(static_cast<uint32_t>(index - 1)) : nullptr;
        const auto* listing = pair ? gh->getLfgListRow(pair->listing) : nullptr;
        if (!listing) {
            lua_pushnil(L); lua_pushnil(L); lua_pushnil(L);
            return 3;
        }
        const auto* group = pair->player == game::kLfgNoRow
            ? nullptr : gh->getLfgListRow(pair->player);
        const uint32_t mask = group ? group->encounterMask : listing->encounterMask;
        const auto* boss = which > 0
            ? game::lfgEncounterAt(gh->getDungeonEncounters(), dungeon->mapId,
                                   dungeon->difficulty, static_cast<uint32_t>(which - 1))
            : nullptr;
        if (!boss) {
            lua_pushnil(L); lua_pushnil(L); lua_pushnil(L);
            return 3;
        }
        lua_pushstring(L, boss->name.c_str());
        lua_pushnil(L);                                        // texture: see the row note
        lua_pushboolean(L, game::lfgEncounterDone(mask, *boss) ? 1 : 0);
        return 3;
    }},
    // The joined id, low twenty-four bits only, and nothing at all when no list
    // is joined - this client pushes it only when that id is non-zero
    // (0x005529a0 reading 0x00beaa14), and the browser's dropdown does
    // `SearchLFGGetJoinedID() or "none"`, so a zero would be a number true in
    // Lua and the dropdown would select a value matching no button.
    {"SearchLFGGetJoinedID",       [](lua_State* L) -> int {
        auto* gh = getGameHandler(L);
        const uint32_t id = gh ? gh->getLfgJoinedListId() & 0x00FFFFFFu : 0;
        if (id == 0) return 0;
        lua_pushinteger(L, id);
        return 1;
    }},
    // The two requests, checked the way 0x00559400 checks them: two numbers, a
    // type under the seven this client knows, and an id that names an
    // LFGDungeonData row (its FUN_0065c290 refuses one that does not). Both ask
    // the taint check (kind 9) - and a refused one does nothing at all.
    {"SearchLFGJoin",              [](lua_State* L) -> int {
        if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
            return luaL_error(L, "Usage: SearchLFGJoin(typeID, lfgID)");
        if (!taint::allowed(L, 9)) return 0;
        const uint32_t typeId = static_cast<uint32_t>(lua_tointeger(L, 1));
        const uint32_t lfgId  = static_cast<uint32_t>(lua_tointeger(L, 2));
        auto* gh = getGameHandler(L);
        if (!gh || typeId >= 7) return 0;
        bool knownRow = false;
        for (const auto& d : gh->getLfgDungeons())
            if (d.id == (lfgId & 0x00FFFFFFu)) { knownRow = true; break; }
        if (!knownRow) return 0;
        gh->lfgSearchJoin(typeId, lfgId);
        return 0;
    }},
    {"SearchLFGLeave",             [](lua_State* L) -> int {
        if (!taint::allowed(L, 9)) return 0;
        if (auto* gh = getGameHandler(L)) gh->lfgSearchLeave();
        return 0;
    }},
    };

    for (const auto& [name, func] : api) {
        lua_pushcfunction(L, func);
        lua_setglobal(L, name);
    }
}

}  // namespace wowee::addons
