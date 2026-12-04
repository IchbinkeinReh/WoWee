// lua_api_helpers.hpp - Shared helpers, lookup tables, and utility functions
// used by all lua_*_api.cpp domain files.
// Extracted from lua_engine.cpp as part of §5.1 (Tame LuaEngine).
#pragma once

#include "addons/spell_call.hpp"
#include "addons/header_fold.hpp"
#include "addons/macro_icon_lists.hpp"
#include "addons/optional_unit_arg.hpp"
#include "addons/unit_token.hpp"
#include <array>
#include <functional>
#include <string>
#include <vector>
#include <utility>
#include <optional>
#include <chrono>
#include <cstring>
#include <cctype>
#include <climits>
#include <cmath>
#include <algorithm>

#include "game/reputation_tree.hpp"
#include "game/container_place.hpp"
#include "game/action_drop.hpp"
#include "game/item_text.hpp"
#include "addons/lua_services.hpp"
#include "game/game_handler.hpp"
#include "game/entity.hpp"
#include "game/spell_classification.hpp"
#include "game/update_field_table.hpp"
#include "game/inventory_slots.hpp"
#include "game/reputation_standing.hpp"
#include "core/logger.hpp"
#include "core/app_clock.hpp"
#include "ui/widget_tree.hpp"

namespace wowee::addons {

/// The row FrameXML's quest log shows this quest at, or 0 for none.
///
/// Not the quest's index in the log: the displayed list carries a header per
/// zone, and a collapsed group hides its quests entirely, so quest three of
/// the log can be row five of the display or absent from it. Everything that
/// takes a quest log index goes through the same row list this does, which is
/// the only reason the number means anything on the other side.
int questLogRowForQuest(game::GameHandler* gh, uint32_t questId);

/// The highest-rank known spell with this name, or 0 (lua_spell_api.cpp).
uint32_t highestKnownRankByName(game::GameHandler* gh, const std::string& name);

/// What IsUsableItem / IsUsableSpell / IsUsableAction answer: usable, or
/// usable but short of power (noMana), or neither.
struct UsableState {
    bool usable = false;
    bool noMana = false;
};
/// IsUsableItem's test (0x0051c450, lua_item_query_api.cpp).
UsableState itemUsableState(game::GameHandler* gh, uint32_t itemId);
/// The player's known spell as the action bar and IsUsableSpell test it:
/// 0x0080b5d0, then the power (0x008017e0).
UsableState playerSpellUsableState(game::GameHandler* gh, uint32_t spellId);

/// Put FrameXML's quest log in front of `questId`.
///
/// Asked for by a quest link in chat and by the objective tracker, neither of
/// which has a log of its own to open any more. Without a row the log is
/// opened on whatever it had selected: an approximation of the ask beats
/// nothing happening.
void openInterfaceQuestLog(game::GameHandler& gh, uint32_t questId);

/// Whether this pet belongs to a hunter (0x0071b630) (lua_action_api.cpp).
///
/// Shared across the domain files now, not just within one: the pet bindings ask
/// it, and so do GetUnitHealthModifier/GetUnitPowerModifier, whose answer of
/// exactly one is the hunter leg of 0x0071b8d0 - the same predicate, written out
/// again there rather than reached through happiness.
bool hunterPetOf(game::GameHandler* gh, const game::Unit* pet);

}  // namespace wowee::addons

extern "C" {
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
}

namespace wowee::addons {

/// Rewrites the bars' 144 IsUsableAction answers and says whether any
/// changed since the last time (0x005aa470; lua_action_api.cpp).
bool rescanActionUsability(lua_State* L);
/// The same store's power leg (0x005a8d30): the usable slots' power asked
/// again; whether any flipped (lua_action_api.cpp).
bool rescanActionPower(lua_State* L);
/// What an action slot casts (0x005a8c30): its spell, a pet slot's, an
/// item's use spell, or what a macro shows; 0 for nothing (lua_action_api.cpp).
uint32_t actionSlotSpell(lua_State* L, game::GameHandler* gh, int slot);
/// The item an action slot uses (0x005a8070): its own, or the one its macro
/// shows; 0 for none (lua_action_api.cpp).
uint32_t actionSlotItem(lua_State* L, game::GameHandler* gh, int slot);
/// A spell's reagents (Reagent[8] with a count over 0) - IsConsumableSpell's
/// test - and how many casts the carried ones pay for (0x007ffa30, 0 with
/// none) (lua_item_query_api.cpp).
bool spellHasReagents(game::GameHandler* gh, uint32_t spell);
int32_t spellReagentCasts(game::GameHandler* gh, uint32_t spell);

/// A PowerDisplay.dbc row: ActualType, GlobalStringBaseTag and its colour,
/// three bytes after the strings (0x0065c290's record +4, +8, +0xc..+0xe).
struct PowerDisplayRow { uint32_t actualType = 0; std::string token; uint8_t rgb[3] = {}; };
std::optional<PowerDisplayRow> powerDisplayRow(game::GameHandler* gh, uint32_t id);

// ---- String helper ----
inline void toLowerInPlace(std::string& s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

/// The picture of an amount of money (0x007e7cc0): a pile of coins sized by it.
inline std::string coinIconPath(int64_t copper) {
    const char* icon = copper < 10       ? "INV_Misc_Coin_05"
                       : copper < 100    ? "INV_Misc_Coin_06"
                       : copper < 1000   ? "INV_Misc_Coin_03"
                       : copper < 10000  ? "INV_Misc_Coin_04"
                       : copper < 100000 ? "INV_Misc_Coin_01"
                                         : "INV_Misc_Coin_02";
    return std::string("Interface\\Icons\\") + icon;
}

/// Where an item the player carries or wears is: its bag, 0 the backpack, and its
/// slot in it from 1, or its slot on the character.
struct ItemPlace {
    const game::ItemDef* item = nullptr;
    int bag = 0, slot = 0;
    bool worn = false;
};
std::optional<ItemPlace> placeOfItem(game::GameHandler* gh, uint64_t guid);

/// How many addons have an index (0x005f4ff0); the rest are known by name.
int listedAddonCount(lua_State* L);
/// The item with this GUID the player carries or wears, null for none.
const game::ItemDef* heldItem(game::GameHandler* gh, uint64_t guid);
/// The items that lie in a window, and are locked so (+0x394 bit 0x1, 0x00513740):
/// in the trade and in a letter, put up for auction, the one with its sockets shown
/// and the gems put into them (0x005c4680). The cursor's is not among them.
std::vector<uint64_t> lockedItems(game::GameHandler* gh);
bool itemLocked(game::GameHandler* gh, uint64_t guid);
/// An item object the client holds locked (+0x394 bit 0x1, 0x00706fe0): on
/// the cursor, or in a trade, a letter, an auction or the socketing
/// (lua_action_api.cpp).
bool itemObjectLocked(game::GameHandler* gh, uint64_t guid);
/// The pieces of an item's set that are not known yet.
std::vector<uint32_t> missingSetPieces(game::GameHandler* gh, uint32_t itemId);

/// The gems socketed into one held item, for _WoweePopulateItemTooltip's
/// `inst` (lua_socket_api.cpp): sets `gems` (per socket index: the gem's
/// enchant text, its skill and level requirements and its meta conditions,
/// 0x0061c0b0) and `socketBonusMatched` on the table at the top of the stack.
void pushSocketedGems(lua_State* L, game::GameHandler* gh, uint64_t itemGuid,
                      uint32_t itemId);
/// The same for gems named by their enchant ids - an item link's gem fields.
void pushSocketedGems(lua_State* L, game::GameHandler* gh,
                      const std::array<uint32_t, 3>& enchants, uint32_t itemId);
/// What one held item is beside its template, as a new table for
/// _WoweePopulateItemTooltip's `inst` (lua_engine.cpp): bound, durability,
/// price, charges, its open/read/socket line, its maker, its gems.
void pushTooltipItemInstance(lua_State* L, game::GameHandler* gh, const game::ItemDef& instance,
                             uint32_t itemId);
/// A gem's own line, for the gem's tooltip (lua_socket_api.cpp): sets
/// `gemProperty` - its GemProperties enchantment's text, whether the player
/// has the skill the gem asks for, and the enchantment's conditions - on the
/// table at the top of the stack. Nothing for an item that is not a gem.
void pushGemItemProperty(lua_State* L, game::GameHandler* gh, const game::ItemQueryResponseData& gem);

/// Which interface is loaded, as its manifest's `## Interface:` number - 11200
/// for 1.12, 20400 for 2.4.3, 30300 for 3.3.5a, 40300 for 4.3.4 - or 0 where
/// none said.
///
/// Published by the FrameXML loader before the first file is read, because
/// some of what this client answers has to differ by expansion and the answer
/// is needed while a handler is running. An API whose shape changed between
/// expansions is the case this exists for: answering one interface's shape to
/// another's files is a raise inside a handler, and the half of the handler
/// after it never runs.
///
/// Zero reads as the oldest, which is what the loader does with a manifest
/// that states no version.
inline int interfaceVersion(lua_State* L) {
    lua_getglobal(L, "__WoweeInterfaceVersion");
    const int v = lua_isnumber(L, -1) ? static_cast<int>(lua_tonumber(L, -1)) : 0;
    lua_pop(L, 1);
    return v;
}

// ---- Lua return helpers - used 200+ times as guard/fallback returns ----
/// An argument read as a switch the way the client reads one (0x00815500):
/// nil is off, a boolean itself, a number whether its whole part is not 0, a
/// string by 0x00815400 - "0", "F...", "N...", "off" and "disabled" off,
/// "1"-"9", "T...", "Y...", "on" and "enabled" on - and anything else, an
/// absent argument included, `fallback`.
inline bool luaClientSwitchArg(lua_State* L, int idx, bool fallback) {
    switch (lua_type(L, idx)) {
    case LUA_TNIL:     return false;
    case LUA_TBOOLEAN: return lua_toboolean(L, idx) != 0;
    case LUA_TNUMBER: {
        // _ftol2's low 32 bits only (`neg eax; sbb eax,eax`): 2^32, NaN and
        // anything past the 64-bit range are off.
        const double d = lua_tonumber(L, idx);
        if (!(d > -9223372036854775808.0 && d < 9223372036854775808.0)) return false;
        return static_cast<uint32_t>(static_cast<uint64_t>(static_cast<int64_t>(d))) != 0;
    }
    case LUA_TSTRING: {
        std::string v = lua_tostring(L, idx);
        if (v.empty()) return fallback;
        switch (v[0]) {
        case '0': case 'F': case 'N': case 'f': case 'n': return false;
        case 'T': case 'Y': case 't': case 'y': return true;
        default: break;
        }
        if (v[0] >= '1' && v[0] <= '9') return true;
        toLowerInPlace(v);
        if (v == "off" || v == "disabled") return false;
        if (v == "on" || v == "enabled") return true;
        return fallback;
    }
    default: return fallback;
    }
}

/// A Lua number as the client's handlers take one (lua_tonumber, then
/// 0x0088b9c0, the CRT's _ftol2): truncated toward zero to 64 bits, of which
/// the low 32 are kept; past the 64-bit range (and NaN) the x87 "indefinite"
/// value, whose low half is 0.
inline int32_t luaToClientInt(lua_State* L, int idx) {
    const double d = lua_tonumber(L, idx);
    if (!(d > -9223372036854775808.0 && d < 9223372036854775808.0)) return 0;
    return static_cast<int32_t>(static_cast<uint32_t>(static_cast<uint64_t>(static_cast<int64_t>(d))));
}

inline int luaReturnNil(lua_State* L)  { lua_pushnil(L); return 1; }
/// A number as the client's fistp with the truncating control word makes it
/// a 64-bit integer: toward zero, and the x87 integer indefinite
/// (0x8000000000000000) for what does not fit or is no number.
inline long long luaTruncated(double x) {
    return std::isfinite(x) && std::fabs(x) < 9.2e18 ? static_cast<long long>(x) : LLONG_MIN;
}
/// 1 or nil, the way the client answers many of its yes-or-no questions.
inline void luaPushOneOrNil(lua_State* L, bool yes) {
    if (yes) lua_pushnumber(L, 1);
    else     lua_pushnil(L);
}
inline int luaReturnZero(lua_State* L) { lua_pushnumber(L, 0); return 1; }
inline int luaReturnFalse(lua_State* L){ lua_pushboolean(L, 0); return 1; }
/// The client's "yes" for a question it answers 1 or nil.
inline int luaReturnOne(lua_State* L)  { lua_pushnumber(L, 1); return 1; }

/// IsActionInRange and IsSpellInRange's answer for one spell against one unit:
/// 1 in range, 0 out, and nil where there is no range to speak of - a spell
/// with none, nothing targeted, either side not known to the client. Edge to
/// edge, as the server measures it; see spellclass::withinSpellRange.
/// `casterGuid` is who casts it, the player where it is 0 - the pet for a
/// pet's slot (0x005a9e20 casts it from the pet, 0x005d3390).
inline int pushSpellRangeAnswer(lua_State* L, game::GameHandler* gh,
                                uint32_t spellId, uint64_t targetGuid, uint64_t casterGuid = 0) {
    if (!gh || spellId == 0 || targetGuid == 0) return luaReturnNil(L);
    const auto data = gh->getSpellData(spellId);
    // Self-cast spells have no range and show no indicator.
    if (data.maxRange <= 0.0f) return luaReturnNil(L);
    const auto target = gh->getEntityManager().getEntity(targetGuid);
    const auto player =
        gh->getEntityManager().getEntity(casterGuid != 0 ? casterGuid : gh->getPlayerGuid());
    if (!target || !player) return luaReturnNil(L);
    const float dx = player->getX() - target->getX();
    const float dy = player->getY() - target->getY();
    const float dz = player->getZ() - target->getZ();
    const auto reach = [](const game::Entity& e) {
        const auto* unit = dynamic_cast<const game::Unit*>(&e);
        return unit ? unit->getCombatReach() : 0.0f;
    };
    const bool inRange = game::spellclass::withinSpellRange(
        std::sqrt(dx * dx + dy * dy + dz * dz), data.minRange, data.maxRange,
        reach(*player), reach(*target));
    lua_pushnumber(L, inRange ? 1 : 0);
    return 1;
}

// ---- Lenient numeric argument, for values that came out of a widget ----
//
// FrameXML hands a widget's own output straight to bindings that want a
// number: the auction browse passes BrowseMinLevel:GetText() and
// IsUsableCheckButton:GetChecked() to QueryAuctionItems without touching
// either. luaL_optnumber falls back to its default only for nil and none -
// anything else that will not convert raises instead, and an empty edit box
// gives "", not nil. So an untouched level box did not mean "no minimum": it
// aborted QueryAuctionItems before it sent anything, and the browse tab
// answered every search with no items and no error.
//
// Real WoW's C functions convert what they can and treat the rest as unset,
// which is what lets Blizzard's own code pass raw widget output around.
inline double luaOptNumberText(lua_State* L, int idx, double def) {
    switch (lua_type(L, idx)) {
        case LUA_TNUMBER:  return lua_tonumber(L, idx);
        // lua_isnumber answers for the converted value rather than the stored
        // type, so it is the test for "this string is a number".
        case LUA_TSTRING:  return lua_isnumber(L, idx) ? lua_tonumber(L, idx) : def;
        case LUA_TBOOLEAN: return lua_toboolean(L, idx) ? 1.0 : 0.0;
        default:           return def;  // nil, none, and everything unconvertible
    }
}

// ---- Shared GetTime() epoch ----
//
// The application's clock, not one of its own. Both are steady_clock seconds
// and both fixed their origin on first call, so they differed by however long
// separated those two calls - the app's at startup, this one at the first Lua
// GetTime, which is after the addon system comes up.
//
// That gap landed on every cooldown. GetActionCooldown reports a start time on
// this clock and the widget renderer draws the sweep as
// appTimeSeconds() - start, so the difference was added to every elapsed: a
// sweep ran ahead of itself, and one shorter than the gap was already over
// before it was drawn. Anything else comparing a GetTime value against a
// widget's stored time had the same offset.
inline double luaGetTimeNow() {
    return wowee::core::appTimeSeconds();
}

/// The companion type argument (0x0053b600): "CRITTER" (0) or "MOUNT" (1),
/// in any case; -1 for anything else, which the callers answer with their
/// usage line.
inline int companionTypeArg(lua_State* L, int idx) {
    const char* kind = lua_isstring(L, idx) ? lua_tostring(L, idx) : nullptr;
    if (!kind) return -1;
    const auto same = [](const char* a, const char* b) {
        for (; *a && *b; ++a, ++b)
            if (std::tolower(static_cast<unsigned char>(*a)) != std::tolower(static_cast<unsigned char>(*b)))
                return false;
        return *a == *b;
    };
    if (same(kind, "CRITTER")) return 0;
    if (same(kind, "MOUNT")) return 1;
    return -1;
}

/// The companion index argument as the client reads it (FUN_0084e030): a
/// number, rounded; 0 for anything else, which is the usage line.
inline long companionIndexArg(lua_State* L, int idx) {
    return lua_isnumber(L, idx) ? std::lround(lua_tonumber(L, idx)) : 0;
}

/// The mouse buttons as WoW names them, in the order the state arrays are
/// indexed: 1 left, 2 right, 3 middle, then the extra buttons (0x005eec20).
inline constexpr const char* kMouseButtonNames[] = {"LeftButton", "RightButton", "MiddleButton",
                                                    "Button4", "Button5"};

// ---- Shared WoW class/race/power name tables (indexed by ID, element 0 = unknown) ----
inline constexpr const char* kLuaClasses[] = {
    "","Warrior","Paladin","Hunter","Rogue","Priest",
    "Death Knight","Shaman","Mage","Warlock","","Druid"
};
/// What the cursor is carrying, if anything.
///
/// Shared because two sides need it: the bindings that pick an item up and put
/// it down, and the ones that describe a slot to the interface. A slot whose
/// item is on the cursor is "locked", which is what makes it draw greyed while
/// it is being dragged - and without somewhere common to ask, the binding that
/// answers that question had no way to know.
struct CursorItemSlot {
    int bag = -1;    ///< 0 for the backpack, 1-4 for a worn bag, -1 for none
    int slot = 0;    ///< 1-based within the bag, or the equipment slot
    bool equipped = false;
};
/// Which mouse button the click being dispatched right now belongs to -
/// "LeftButton", "RightButton", or empty between clicks.
///
/// A modified-click binding names a button as well as a modifier:
/// SOCKETITEM is SHIFT-BUTTON2 where CHATLINK is SHIFT-BUTTON1. Answering
/// IsModifiedClick from the modifier alone made every shift-click a socket
/// click as well as a link click, so shift-clicking an item in a bag opened
/// the socketing window.
inline std::string& currentClickButton() {
    static std::string button;
    return button;
}

/// The macro being run right now, as 0x00564db0 keeps it: the macro in
/// 0x00beaf4c, the button it was run with in 0x00beaf48, and in 0x00beaf44 a
/// set of flags each of which one call per run may spend (all set as the
/// outermost macro starts; TargetDirectionEnemy spends 0x20).
///
/// RunMacroText runs a macro that is no saved one, so its id is zero and
/// GetRunningMacro answers nil inside it (0x00564c10 asks the macro's +0x18).
struct RunningMacro {
    bool running = false;
    int index = 0;   ///< the macro's id
    bool hasButton = false;
    std::string button;
    uint32_t onceFlags = 0;
};
inline RunningMacro& runningMacro() {
    static RunningMacro macro;
    return macro;
}

/// One macro run (0x00564db0): what was running before comes back after, the
/// once-per-run flags excepted - the client never restores those.
class RunningMacroScope {
public:
    RunningMacroScope(int index, const char* button) : saved_(runningMacro()) {
        RunningMacro& m = runningMacro();
        if (!m.running) m.onceFlags = 0xffffffffu;
        m.running = true;
        m.index = index;
        m.hasButton = button != nullptr;
        m.button = button ? button : "";
    }
    ~RunningMacroScope() {
        RunningMacro& m = runningMacro();
        m.running = saved_.running;
        m.index = saved_.index;
        m.hasButton = saved_.hasButton;
        m.button = saved_.button;
    }
    RunningMacroScope(const RunningMacroScope&) = delete;
    RunningMacroScope& operator=(const RunningMacroScope&) = delete;

private:
    RunningMacro saved_;
};

/// The id of the macro a Lua argument names, by index or by name (0x00566df0);
/// 0 for none.
uint32_t macroIdArg(lua_State* L, int idx);

/// A key binding is being carried out (0x00beadd8 + 0x12c, which 0x00563150
/// sets around every binding of a key and clears after it).
inline int& bindingRunDepth() {
    static int depth = 0;
    return depth;
}
inline bool bindingRunning() { return bindingRunDepth() > 0; }
class BindingRunScope {
public:
    BindingRunScope() { ++bindingRunDepth(); }
    ~BindingRunScope() { --bindingRunDepth(); }
    BindingRunScope(const BindingRunScope&) = delete;
    BindingRunScope& operator=(const BindingRunScope&) = delete;
};

/// The button a CLICK binding presses, for as long as the press lasts
/// (0x00563150 sets 0x00beaf48 around it): GetRunningMacroButton answers it.
class RunningButtonScope {
public:
    explicit RunningButtonScope(const std::string& button)
        : hadButton_(runningMacro().hasButton), saved_(runningMacro().button) {
        runningMacro().hasButton = true;
        runningMacro().button = button;
    }
    ~RunningButtonScope() {
        runningMacro().hasButton = hadButton_;
        runningMacro().button = saved_;
    }
    RunningButtonScope(const RunningButtonScope&) = delete;
    RunningButtonScope& operator=(const RunningButtonScope&) = delete;

private:
    bool hadButton_;
    std::string saved_;
};

inline CursorItemSlot& cursorItemSlot() {
    static CursorItemSlot held;
    return held;
}

/// The guild bank slot whose item is on the cursor, counted from one, or
/// zeros. The client locks that slot while it is held (0x005137d0) - what
/// GetGuildBankItemInfo answers third - and lets it go when the cursor does
/// (0x00519280), with GUILDBANK_ITEM_LOCK_CHANGED each time.
struct GuildBankCursorSlot { int tab = 0; int slot = 0; };
inline GuildBankCursorSlot& guildBankCursorSlot() {
    static GuildBankCursorSlot held;
    return held;
}

/// The uppercase tokens WoW returns second from UnitClass, and the key every
/// class-indexed table in FrameXML uses - CLASS_ICON_TCOORDS for the class
/// portrait, RAID_CLASS_COLORS for a name's colour. Written out rather than
/// derived from the display names above, because the token for Death Knight
/// has no space in it.
inline constexpr const char* kLuaClassTokens[] = {
    "","WARRIOR","PALADIN","HUNTER","ROGUE","PRIEST",
    "DEATHKNIGHT","SHAMAN","MAGE","WARLOCK","","DRUID"
};
/// The token for a class id, or nullptr when there is not one.
///
/// Every caller wants the same thing and the same refusal, and getting the
/// refusal wrong cost three panels in a day. The rule is that FrameXML guards
/// these - `if ( classFileName ) then RAID_CLASS_COLORS[classFileName]` - so
/// the guard is the caller saying it already handles the value being missing.
/// Anything truthy-but-wrong walks past it and raises a line later, inside a
/// function that looks unrelated:
///
///   * the numeric id took the guild roster down on its first online member,
///   * the string "UNKNOWN" took Blizzard_ArenaUI down at load,
///   * and the empty string would do the same as either, because "" is truthy
///     in Lua as well - which is why this answers a null pointer and not a
///     blank, and why the two unnamed slots in the table below (ids 0 and 10,
///     which WoW does not use) have to be treated as absent rather than
///     returned.
inline const char* luaClassToken(unsigned classId) {
    if (classId >= (sizeof(kLuaClassTokens) / sizeof(kLuaClassTokens[0]))) {
        return nullptr;
    }
    const char* token = kLuaClassTokens[classId];
    return (token && *token) ? token : nullptr;
}

/// Push that token, or nil. The pairing every caller needs, so that the rule
/// above is applied rather than remembered.
inline void luaPushClassToken(lua_State* L, unsigned classId) {
    if (const char* token = luaClassToken(classId)) lua_pushstring(L, token);
    else                                            lua_pushnil(L);
}

inline constexpr const char* kLuaRaces[] = {
    "","Human","Orc","Dwarf","Night Elf","Undead",
    "Tauren","Gnome","Troll","","Blood Elf","Draenei"
};

/// The five loot methods, indexed by the value the group list carries, and the
/// tokens the interface knows them by. unitpopup.lua does
/// `UnitLootMethod[GetLootMethod()].text` - a table keyed by the token, with
/// .text read straight off the result - so a spelling that misses raises rather
/// than losing a label.
///
/// One table for both directions. It was a switch answering id-to-token in the
/// inventory bindings and an if-chain answering token-to-id in the social ones,
/// which is the same fact written twice: they agreed, and nothing but reading
/// both said so.
inline constexpr const char* kLootMethodTokens[] = {
    "freeforall", "roundrobin", "master", "group", "needbeforegreed"
};
inline constexpr uint8_t kNumLootMethods = 5;

/// The wire value for a token, or -1 for one the client does not know.
///
/// Answering free-for-all for a miss - which is what the if-chain this replaces
/// fell through to - is not a no-op: "SetLootMethod('master', Bob)" mistyped as
/// "master LootMethod" became a request to give the whole group free-for-all
/// loot. 0x0052dc20 compares the five names case-blind and raises "Invalid loot
/// method" for anything else, so the miss has to be visible to the caller.
inline int lootMethodFromToken(const std::string& lower) {
    for (uint8_t i = 0; i < kNumLootMethods; ++i)
        if (lower == kLootMethodTokens[i]) return i;
    return -1;
}

/// UnitRace returns the display name first and this *file name* second, and the
/// two differ for four races: the file name never has a space in it, and the
/// Undead one is not the display name at all. It is a file name because that is
/// literally what it is spliced into - DressUpTexturePath builds
/// "Interface\DressUpFrame\DressUpBackground-"..fileName, so "Night Elf" asks
/// for an asset that does not exist and the dressing room draws no background.
/// The -- HACK in dressupframe.lua that rewrites GNOME to Dwarf and TROLL to Orc
/// is the tell: those two are remapped precisely because their backgrounds were
/// never shipped, which fixes the spelling of the ones that were.
inline constexpr const char* kLuaRaceFileNames[] = {
    "","Human","Orc","Dwarf","NightElf","Scourge",
    "Tauren","Gnome","Troll","","BloodElf","Draenei"
};

/// The client's own power list, the one at 0x007fe4b0: the token FrameXML looks
/// up in PowerBarColor for the bar's colour and in _G for its label prefix.
/// Slot 5 is RUNES: a colour missed here still lands, because PowerBarColor
/// carries numeric aliases as a fallback, but _G[""] is nil and the prefix has
/// no such second chance.
///
/// Written once now; the three places that need a power's name - the combat
/// log's energize line, a failed cast naming the power it wanted, and
/// UnitPower's display - each had its own copy. What they are free to disagree
/// about is what past the seventh power answers, and they do: the client hands
/// the combat log an empty string, UnitPower answers MANA, and the cast-failure
/// lookup answers nothing so its caller can tell that the cast named a power
/// the client has no bar for.
inline constexpr const char* kLuaPowerNames[] = {
    "MANA","RAGE","FOCUS","ENERGY","HAPPINESS","RUNES","RUNIC_POWER"
};

/// 0x00af5220: what a power's amounts are shown divided by - rage and runic
/// power travel in tenths, happiness in thousandths, so the same number means
/// a different thing per power. Both readers of a power amount need it (the
/// interface's UnitPower and the combat log's energize line), and past the
/// seventh power neither divides: a power this client has no row for is not
/// shown scaled at all.
inline constexpr uint32_t kPowerDivisors[] = {1, 10, 1, 1, 1000, 1, 10};

/// The 29 inventory types by their tokens (the client's table at 0x00ac7fd8),
/// indexed by the type a row's inventoryType field carries. Slot 0 is the empty
/// string: an item with no slot answers "", which is what the tooltip prints and
/// what IsEquippedItemType's own comparison skips - the type is 0 for a bag, a
/// reagent or trade goods, and matching on "" would name every one of them.
///
/// The localized spelling of each is a GlobalStrings lookup beside the token
/// (interfaceString here), not this table, so this is the one place the English
/// token is written.
///
/// It was written twice: a namespace table in the item-query bindings and a
/// function-local one in the inventory bindings, both 29 entries and in the same
/// order, one feeding GetInventoryItemLink's slot name and the other feeding
/// IsEquippedItemType's matching. They agreed; nothing but reading both said so,
/// and a slot added to one and not the other would have the tooltip name a slot
/// the matcher cannot answer.
inline constexpr const char* kLuaInvTypes[] = {
    "", "INVTYPE_HEAD", "INVTYPE_NECK", "INVTYPE_SHOULDER", "INVTYPE_BODY",
    "INVTYPE_CHEST", "INVTYPE_WAIST", "INVTYPE_LEGS", "INVTYPE_FEET",
    "INVTYPE_WRIST", "INVTYPE_HAND", "INVTYPE_FINGER", "INVTYPE_TRINKET",
    "INVTYPE_WEAPON", "INVTYPE_SHIELD", "INVTYPE_RANGED", "INVTYPE_CLOAK",
    "INVTYPE_2HWEAPON", "INVTYPE_BAG", "INVTYPE_TABARD", "INVTYPE_ROBE",
    "INVTYPE_WEAPONMAINHAND", "INVTYPE_WEAPONOFFHAND", "INVTYPE_HOLDABLE",
    "INVTYPE_AMMO", "INVTYPE_THROWN", "INVTYPE_RANGEDRIGHT", "INVTYPE_QUIVER",
    "INVTYPE_RELIC"
};
inline constexpr uint8_t kNumInvTypes = 29;

// The quality colours live in item_text.hpp and are not restated here. They
// were written out as two tables in this header - one with the alpha, one
// without - and the pair drifted: this one said heirlooms were 00ccff, a later
// expansion's token colour, so an heirloom link from the Lua side came out
// cyan while the same item shift-clicked out of a bag came out gold. Both
// spellings now come from itemQualityColorHex, and the sixteen places that
// built a link around them call itemChatLink instead.

// ---- Retrieve GameHandler pointer stored in Lua registry ----
inline game::GameHandler* getGameHandler(lua_State* L) {
    lua_getfield(L, LUA_REGISTRYINDEX, "wowee_game_handler");
    auto* gh = static_cast<game::GameHandler*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return gh;
}

/// The player's PLAYER_FLAGS dword, or none when there is no player to read.
///
/// The client reaches the same dword from its own player object
/// (`*(object + 0x1008) + 8`), and a whole family of bindings answer a single
/// bit of it - resting, PvP, ghost, taxi benchmark, low-level raid, and the two
/// play-time limits. They are all one question, so they share this one answer:
/// a second copy of it is how these drift, and two copies of this already
/// existed when the third was wanted.
inline std::optional<uint32_t> playerFlagsOf(game::GameHandler* gh) {
    const auto player = gh ? gh->getEntityManager().getEntity(gh->getPlayerGuid()) : nullptr;
    if (!player) return std::nullopt;
    const uint16_t i = game::fieldIndex(game::UF::PLAYER_FLAGS);
    return i != 0xFFFF ? player->getField(i) : 0u;
}

/// 1 when the player's PLAYER_FLAGS carry `bit`, nil otherwise.
///
/// Not false, and not 0: the client's flag-bit bindings push the number 1 when
/// the bit is set and pushnil when it is not - the same answer whether the
/// player is missing or the bit is simply clear (FUN_0051cb30 PartialPlayTime,
/// FUN_0051cba0 NoPlayTime, FUN_0051d5a0 GetAllowLowLevelRaid, FUN_0051d100
/// GetTaxiBenchmarkMode). FrameXML tests these as truthy, so nil and false read
/// the same there; what matters is that a clear bit is not an answer of 0.
inline int pushPlayerFlagBit(lua_State* L, uint32_t bit) {
    const auto flags = playerFlagsOf(getGameHandler(L));
    if (flags && (*flags & bit)) lua_pushnumber(L, 1); else lua_pushnil(L);
    return 1;
}

// ---- Retrieve the widget tree that backs CreateFrame/CreateTexture ----
// Null before the UI is up, which the bindings treat as "record nothing and
// carry on" so an addon loaded early cannot crash on a missing tree.
inline wowee::ui::WidgetTree* getWidgetTree(lua_State* L) {
    lua_getfield(L, LUA_REGISTRYINDEX, "wowee_widget_tree");
    auto* t = static_cast<wowee::ui::WidgetTree*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return t;
}

/// The widget of a frame or region a binding was called on (its first
/// argument), 0 where there is none.
inline uint32_t calledWidget(lua_State* L) {
    if (!lua_istable(L, 1)) return 0;
    lua_getfield(L, 1, "__wid");
    const uint32_t id = static_cast<uint32_t>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    return id;
}

// ---- Retrieve LuaServices pointer stored in Lua registry ----
inline LuaServices* getLuaServices(lua_State* L) {
    lua_getfield(L, LUA_REGISTRYINDEX, "wowee_lua_services");
    auto* svc = static_cast<LuaServices*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return svc;
}

/// The macro and item icon lists (0x00565840), built once from the icon
/// files on the first ask - which in the client is GetNumMacroIcons or
/// GetNumMacroItemIcons; null without the service.
inline const macro_icons::Lists* macroIconLists(lua_State* L) {
    static macro_icons::Lists lists;
    static bool built = false;
    if (built) return &lists;
    auto* svc = getLuaServices(L);
    if (!svc || !svc->listIconTextures) return nullptr;
    lists = macro_icons::build(svc->listIconTextures());
    built = true;
    return &lists;
}

// ---- Unit resolution helpers ----

// Read UNIT_FIELD_TARGET_LO/HI from an entity's update fields to get what it's targeting
inline uint64_t getEntityTargetGuid(game::GameHandler* gh, uint64_t guid) {
    if (guid == 0) return 0;
    // If asking for the player's target, use direct accessor
    if (guid == gh->getPlayerGuid()) return gh->getTargetGuid();
    auto entity = gh->getEntityManager().getEntity(guid);
    if (!entity) return 0;
    const auto& fields = entity->getFields();
    auto loIt = fields.find(game::fieldIndex(game::UF::UNIT_FIELD_TARGET_LO));
    if (loIt == fields.end()) return 0;
    uint64_t targetGuid = loIt->second;
    auto hiIt = fields.find(game::fieldIndex(game::UF::UNIT_FIELD_TARGET_HI));
    if (hiIt != fields.end())
        targetGuid |= (static_cast<uint64_t>(hiIt->second) << 32);
    return targetGuid;
}

/// Whether an object is in view, and whether it is a player - what the
/// vehicle roster's walks ask (0x0074c650, 0x00757470).
inline std::function<bool(uint64_t)> vehicleKnown(game::GameHandler* gh) {
    return [gh](uint64_t g) { return gh->getEntityManager().getEntity(g) != nullptr; };
}
inline std::function<bool(uint64_t)> vehicleIsPlayer(game::GameHandler* gh) {
    return [gh](uint64_t g) {
        auto e = gh->getEntityManager().getEntity(g);
        return e && e->getType() == game::ObjectType::PLAYER;
    };
}

/// The player sits (state 3) in a seat with one of the given Flags
/// (0x005fb560).
inline bool playerVehicleSeatHasFlag(game::GameHandler* gh, uint32_t flag) {
    if (!gh) return false;
    const uint64_t player = gh->getPlayerGuid();
    if (gh->vehicleRoster().seatState(player) != 3) return false;
    const game::vehicle::SeatRecord* seat = gh->vehicleRoster().seatOf(player);
    return seat && (seat->flags & flag) != 0;
}

/// What the unit tokens are read out of (unit_token.hpp).
struct UnitWorld {
    game::GameHandler* gh;

    uint64_t player() const { return gh->getPlayerGuid(); }
    uint64_t target() const { return gh->getTargetGuid(); }
    uint64_t focus() const { return gh->getFocusGuid(); }
    /// What is under the mouse where that is a unit, or a member of the group
    /// out of sight (0x00512a30).
    uint64_t mouseover() const {
        const uint64_t guid = gh->getMouseoverGuid();
        const auto e = guid != 0 ? gh->getEntityManager().getEntity(guid) : nullptr;
        return (e && e->isUnit()) || (!e && guid != player() && petsKnown(guid)) ? guid : 0;
    }
    uint64_t pet() const { return gh->petUnitGuid(); }
    /// The player's vehicle: its transport while it sits (state 3), else none
    /// (0x004f6250).
    uint64_t vehicle() const {
        if (gh->vehicleRoster().seatState(player()) != 3) return 0;
        const auto p = gh->vehicleRoster().passenger(player());
        return p ? p->vehicleGuid : 0;
    }
    /// Whoever the open window belongs to (0x00bd07a8, which every window's
    /// opening sets: 0x0051fce0), and the quest window's own (0x006081b0).
    uint64_t npc() const { return gh->getInteractionObject(); }
    uint64_t questNpc() const { return gh->questNpcGuid(); }
    uint64_t partyPet(int n) const { return gh->partyPetGuid(n); }
    uint64_t raidPet(int n) const { return gh->raidPetGuid(n); }
    uint64_t party(int n) const {
        return gh->isInGroup() ? game::partySlotGuid(gh->getPartyData(), player(), n) : 0;
    }
    uint64_t raid(int n) const { return gh->raidRosterGuid(n); }
    /// The encounter frames', filled by SMSG_UPDATE_INSTANCE_ENCOUNTER_UNIT.
    uint64_t boss(int n) const {
        if (n < 1 || n > static_cast<int>(game::GameHandler::kMaxEncounterSlots)) return 0;
        return gh->getEncounterUnitGuid(static_cast<uint32_t>(n - 1));
    }
    /// The arena's opponents as the client keeps them (0xbe9f48, 0xbe9ef8).
    uint64_t arena(int n) const {
        if (n < 1 || n > static_cast<int>(game::arena::Roster::kSlots)) return 0;
        return gh->arenaRoster().opponent(static_cast<size_t>(n - 1));
    }
    uint64_t arenaPet(int n) const {
        if (n < 1 || n > static_cast<int>(game::arena::Roster::kSlots)) return 0;
        return gh->arenaRoster().pet(static_cast<size_t>(n - 1));
    }
    uint64_t commentator(int) const { return 0; }
    uint64_t targetOf(uint64_t guid) const { return getEntityTargetGuid(gh, guid); }
    /// The player's, and a group member's (0x00512a00).
    bool petsKnown(uint64_t guid) const {
        if (guid == player()) return true;
        const auto& members = gh->getPartyData().members;
        return guid != 0 && std::any_of(members.begin(), members.end(), [guid](const auto& m) { return m.guid == guid; });
    }
    uint64_t petOf(uint64_t guid) const {
        if (guid == player()) return pet();
        const auto& members = gh->getPartyData().members;
        for (size_t i = 0; i < members.size(); ++i)
            if (members[i].guid == guid) {
                if (const uint64_t p = raidPet(static_cast<int>(i + 1))) return p;
                for (int n = 1; n <= 4; ++n)
                    if (party(n) == guid) return partyPet(n);
            }
        return 0;
    }
    /// Who of the player's group, the player first, has the name, else whose
    /// pet (0x0060a630).
    uint64_t named(std::string_view name) const {
        if (name.empty()) return 0;
        const auto is = [name](const std::string& other) {
            if (other.size() != name.size()) return false;
            std::string a(name), b = other;
            toLowerInPlace(a);
            toLowerInPlace(b);
            return a == b;
        };
        const auto nameOf = [this](uint64_t guid) -> std::string {
            const auto e = guid != 0 ? gh->getEntityManager().getEntity(guid) : nullptr;
            return e && e->isUnit() ? static_cast<const game::Unit&>(*e).getName() : std::string();
        };
        if (const auto* ch = gh->getActiveCharacter(); ch && is(ch->name)) return player();
        const auto& members = gh->getPartyData().members;
        for (const auto& m : members)
            if (m.guid != 0 && is(m.name)) return m.guid;
        if (const uint64_t p = pet(); p != 0 && is(nameOf(p))) return p;
        for (size_t i = 0; i < members.size(); ++i)
            if (const uint64_t p = members[i].guid != player() ? petOf(members[i].guid) : 0; p != 0 && is(nameOf(p)))
                return p;
        return 0;
    }
};

/// The unit a token or a name of the group stands for (0x0060abf0): none for
/// what is neither, and the two askedNoUnit tells for a token of nobody and
/// "none".
inline std::optional<uint64_t> unitAsked(game::GameHandler* gh, std::string_view text) {
    if (!gh || text.empty()) return std::nullopt;
    return unit_token::resolve(text, UnitWorld{gh});
}

/// A model frame in view takes the alpha of the display of the unit it shows
/// (0x005975e0: CGUnit +0xe8, CreatureDisplayInfo's of 255).
void takeUnitAlpha(game::GameHandler* gh, ui::Widget& frame);

/// The unit, 0 for none.
inline uint64_t resolveUnitGuid(game::GameHandler* gh, const std::string& uid) {
    const auto unit = unitAsked(gh, uid);
    return unit && !game::unit_target::askedNoUnit(*unit) ? *unit : 0;
}

/// The unit argument of what is done to a unit - a cast, a use, the focus:
/// none or "" is the current target (0x0060abf0 with its third argument 1),
/// and nothing is to be done where it is no unit's.
inline std::optional<uint64_t> unitAskedOrTarget(lua_State* L, game::GameHandler* gh, int index) {
    if (!gh) return std::nullopt;
    return optionalUnitArg(L, index, gh->getTargetGuid(),
                           [gh](const std::string& token) { return unitAsked(gh, token); });
}

/// The same of an item's use, with 0 for no argument - the item goes where it
/// would of itself.
inline std::optional<uint64_t> unitUsedOn(lua_State* L, game::GameHandler* gh, int index) {
    const char* text = lua_tostring(L, index);
    return text && *text ? unitAsked(gh, text) : std::optional<uint64_t>(0);
}

/// The typed-name half of the client's one name resolver: the token table
/// first (0x0060abf0, the resolveUnitGuid above), and failing that a walk of every
/// unit the client currently knows, keeping the *nearest* one the text matches
/// (0x00520190 -> the per-candidate test 0x0051ffe0). TargetUnit, FollowUnit,
/// StartDuel and the promote verbs all go through it; the arguments differ only
/// in the mask and in what the verb does with the answer.
///
/// The rules that come out of that single walk:
///
///  * a match is a *prefix* unless exactMatch is set: the walk compares over
///    strlen(text) with the flag clear and over the whole candidate with it
///    set. FrameXML sets the flag from the verb's second argument, which is
///    how "/targetexact Bob" and every unit-menu entry (which passes the full
///    name) differ from "/tar Bob" - the latter reaches a Bob who stands at
///    all, the former only a Bob and not a Bobby;
///  * a text carrying a '-' is compared against each candidate spelled
///    "Name-Realm" (0x0076e6e0(text,'-') is the test that switches the
///    spelling), the realm being the one the name query answered - the same
///    pair UnitName answers. A candidate whose query has not come back is
///    still compared by its bare name there, which only ever matches a name
///    that itself holds a '-';
///  * the player themselves is scored at 2.5e9 rather than at their distance,
///    so one's own name is never the answer;
///  * the type test is `1 << typeId`-shaped, so mask 8 (bit 3, unit) takes
///    creatures and players alike while mask 0x10 (bit 4) takes players only -
///    which is why FollowUnit asks for players first and only then falls back
///    to any unit, and why a name never picks a doodad up.
///
/// Not modelled: the selectability gate the walk applies per candidate
/// (0x00518e40, whose answer depends on the mode the caller asked for), the
/// distance penalty for a ghost, a corpse-flagged unit or a critter, and the
/// pre-scan over the four remembered guids and the raid list that runs before
/// the walk. None of them changes who a prefix picks when only one unit could
/// match it.
inline uint64_t resolveNamedUnit(game::GameHandler* gh, const std::string& text,
                                 bool exact, bool playersOnly) {
    if (!gh || text.empty()) return 0;
    const auto& entities = gh->getEntityManager().getEntities();
    const auto self = entities.find(gh->getPlayerGuid());
    const float px = self != entities.end() && self->second ? self->second->getX() : 0.0f;
    const float py = self != entities.end() && self->second ? self->second->getY() : 0.0f;
    const float pz = self != entities.end() && self->second ? self->second->getZ() : 0.0f;
    std::string lower = text;
    toLowerInPlace(lower);
    const bool namesARealm = lower.find('-') != std::string::npos;
    uint64_t best = 0;
    float bestDistSq = 0.0f;
    for (const auto& [guid, entity] : entities) {
        if (!entity) continue;
        const auto type = entity->getType();
        if (type != game::ObjectType::UNIT && type != game::ObjectType::PLAYER) continue;
        if (playersOnly && type != game::ObjectType::PLAYER) continue;
        if (guid == gh->getPlayerGuid()) continue;   // scored out of the running
        auto unit = std::static_pointer_cast<game::Unit>(entity);
        std::string name = unit->getName();
        if (name.empty()) continue;
        toLowerInPlace(name);
        if (namesARealm) {
            std::string realm = gh->getCachedPlayerRealm(guid);
            if (!realm.empty()) {
                toLowerInPlace(realm);
                name += "-" + realm;
            }
        }
        if (exact ? name != lower : name.compare(0, lower.size(), lower) != 0) continue;
        const float dx = unit->getX() - px;
        const float dy = unit->getY() - py;
        const float dz = unit->getZ() - pz;
        const float distSq = dx * dx + dy * dy + dz * dz;
        if (best && !(distSq < bestDistSq)) continue;
        best = guid;
        bestDistSq = distSq;
    }
    return best;
}

/// A unit token, or the name of somebody standing nearby.
///
/// Several of the interface's verbs take either - "/wave Bob" and "/follow Bob"
/// hand over whatever was typed after the command, and the same argument may be
/// a unit token. resolveUnitGuid knows only the tokens and answers zero for a
/// name, so a binding built on it alone silently used the current target
/// instead of the person named.
///
/// The name is matched against entities in range, which is the only place a
/// name can be resolved from: nothing here can ask the server who a name
/// belongs to without a query it would then have to wait for. Case-insensitive,
/// because the player typed it.
///
/// This is the whole-name version, and its callers pass whole names; the verbs
/// the client resolves one prefix at a time, picking the nearest, go through
/// resolveNamedUnit above instead.
inline uint64_t resolveUnitOrName(game::GameHandler* gh, const std::string& text) {
    if (!gh || text.empty()) return 0;
    std::string lower = text;
    toLowerInPlace(lower);
    if (const uint64_t byToken = resolveUnitGuid(gh, lower)) return byToken;
    // Units only - a name aimed at a doodad is not what anyone meant, and
    // getName lives on the concrete types rather than on Entity. Items, corpses and
    // dynamic objects are among these too, and have no name to read.
    for (const auto& [guid, entity] : gh->getEntityManager().getEntities()) {
        if (!entity || !entity->isUnit()) continue;
        auto unit = std::static_pointer_cast<game::Unit>(entity);
        std::string name = unit->getName();
        if (name.empty()) continue;
        toLowerInPlace(name);
        if (name == lower) return guid;
    }
    return 0;
}

/// Where the quest's usable item is sitting, if the player is carrying it.
///
/// Some quests hand you an item to use - a horn, a lantern, a disguise - and
/// the watch frame draws a button for it beside the tracked objective. The item
/// is the quest's start item, which arrives in SMSG_QUEST_QUERY_RESPONSE.
///
/// The bags are searched rather than trusted, because the button should
/// disappear along with the item if it is dropped or used up. An itemId of zero
/// means either that the quest has no such item or that it is no longer held,
/// and the caller cannot usefully tell those apart.
struct QuestSpecialItem {
    int bag = -1;          ///< 0 for the backpack, 1-4 for a worn bag, -1 for one worn
    int slot = 0;          ///< 1-based within that bag
    uint32_t itemId = 0;
    uint32_t count = 0;
};

/// The item cache asked with a callback that raises an event (0x0067ca30 with
/// the getter's own function): the item queried, and `event` raised, with
/// `args`, by the answer that found it. One wait per item and event.
inline void askItemForEvent(game::GameHandler* gh, uint32_t itemId, const char* event,
                            std::vector<std::string> args = {}) {
    if (!gh || itemId == 0) return;
    const std::string ev = event;
    gh->askItemThen(itemId, ev, [gh, ev, args](bool found) {
        if (found) gh->fireAddonEvent(ev, args);
    });
}

/// The quest in a row of the quest log as the interface counts them, headings and
/// all; null for a heading or no row.
const game::GameHandler::QuestLogEntry* questOfLogRow(game::GameHandler* gh, int index);
/// The spell using an item casts (0x00510ef0), 0 for none.
uint32_t itemUseSpell(game::GameHandler* gh, uint32_t itemId);
/// An item without a use spell of its template, as one held carries one in an
/// on-use enchantment (0x005a86b0 -> 0x00707c60 / 0x00706f40): the first
/// SpellItemEnchantment Effect 7 with an EffectArg, its spell and the row's
/// Charges. found false when none is held so.
struct ItemEnchantUse {
    bool found = false;
    uint32_t spellId = 0;
    int32_t charges = 0;
};
ItemEnchantUse itemEnchantUse(game::GameHandler* gh, uint32_t itemId);
/// The enchantments of the sockets on screen as they would be with the gems put
/// in so far: theirs, else those already there (0x006301a0).
std::array<uint32_t, 3> socketsAsTheyWouldBe(game::GameHandler* gh);
/// Defined in lua_inventory_api.cpp: what a dressing room was asked to show and did not
/// know, once it does.
void tryOnAskedItems(ui::Widget& w, game::GameHandler* gh);
/// The quest's item the player carries or wears and can use (0x005e0da0).
QuestSpecialItem questSpecialItemAt(game::GameHandler* gh, int questIndex);

/// The thirteen values GetFactionInfo and GetFactionInfoByID both answer with.
///
/// Two bindings ask the same question - one by position in the reputation list,
/// the other by faction id - and only the by-position one was answered in full.
/// The by-id one pushed a name and five nils, which is the shape that goes
/// unnoticed: a caller reading position nine or eleven gets nil, nil is falsy,
/// and the branch it guards silently takes the other path.
/// The tree flags default to "a plain faction row with a standing", which is
/// what GetFactionInfoByID answers: it is asked about one faction by id and
/// has no row, so it has no place in the tree to report.
inline int pushFactionInfo(lua_State* L, game::GameHandler* gh,
                           const game::GameHandler::ReputationEntry& f,
                           bool isHeader = false, bool isCollapsed = false,
                           bool hasRep = true, bool isChild = false) {
    // 0x005d0da0: the two groups that are no faction have a name and nothing else.
    const bool faction = f.factionId < game::reputation_tree::kOther;
    const int32_t value = faction ? gh->getFactionStanding(f.factionId) : 0;
    const auto& band = game::reputationStandingFor(value);
    lua_pushstring(L, f.name.c_str());                                             // 1: name
    lua_pushstring(L, faction ? gh->getFactionDescription(f.factionId).c_str() : "");  // 2: description
    lua_pushnumber(L, faction ? band.id : 0);                                      // 3: standingId
    lua_pushnumber(L, faction ? band.floor : 0);                                   // 4: barMin
    // The bar's top is one past the last value still at this standing, so a
    // faction sitting at the ceiling reads as full rather than as over.
    lua_pushnumber(L, faction ? band.ceiling + 1 : 0);                             // 5: barMax
    lua_pushnumber(L, value);                                                      // 6: barValue
    luaPushOneOrNil(L, (f.flags & game::GameHandler::FACTION_FLAG_AT_WAR) != 0);   // 7: atWarWith
    // Not of one that hates the player, nor where peace is forced.
    luaPushOneOrNil(L, faction && value >= -3000 &&
                           (f.flags & game::GameHandler::FACTION_FLAG_PEACE_FORCED) == 0);  // 8: canToggleAtWar
    // isHeader and hasRep are separate answers: a heading may have a standing too,
    // which is what Alliance is.
    luaPushOneOrNil(L, isHeader);                                                  // 9: isHeader
    luaPushOneOrNil(L, isCollapsed);                                               // 10: isCollapsed
    // A heading's only: for a faction that is no group 0x005d0da0 pushes nil
    // for isHeader, isCollapsed and hasRep alike (0x005d0ec5).
    luaPushOneOrNil(L, isHeader && hasRep);                                        // 11: hasRep
    luaPushOneOrNil(L, faction && f.factionId == gh->getWatchedFactionId());       // 12: isWatched
    luaPushOneOrNil(L, isChild);                                                   // 13: isChild
    return 13;
}

/// Every top-level group opened or closed at once.
inline int allTopFactionHeadersSetCollapsed(lua_State* L, bool collapsed) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const auto rows = gh->getReputationRows();
    for (const auto& row : rows)
        if (row.isHeader && !row.isChild && gh->isFactionCollapsed(row.factionId) != collapsed)
            gh->setFactionCollapsed(row.factionId, collapsed);
    gh->fireAddonEvent("UPDATE_FACTION", {});
    return 0;
}

/// Open or close the group at a drawn-row index. Shared because the two verbs
/// differ only in the boolean, and because the index has to be resolved the
/// same way both times - against the rows, which is what FrameXML counted.
inline int factionHeaderSetCollapsed(lua_State* L, bool collapsed) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const long index = std::lround(lua_tonumber(L, 1));
    const auto& rows = gh->getReputationRows();
    std::vector<bool> headers;
    headers.reserve(rows.size());
    for (const auto& row : rows) headers.push_back(row.isHeader);
    if (factionFold(headers, index) == FoldReach::All) return allTopFactionHeadersSetCollapsed(L, collapsed);
    gh->setFactionCollapsed(rows[static_cast<size_t>(index) - 1].factionId, collapsed);
    gh->fireAddonEvent("UPDATE_FACTION", {});
    return 0;
}

/// The same thirteen for a drawn row, which knows its place in the tree.
inline int pushFactionRow(lua_State* L, game::GameHandler* gh,
                          const game::GameHandler::ReputationRow& row) {
    // The two groups of no faction (0x005d0da0): a name, an empty description,
    // standing 1 of nothing, a heading that is open or closed.
    if (row.factionId == game::reputation_tree::kInactive || row.factionId == game::reputation_tree::kOther) {
        lua_pushstring(L, row.name.c_str());
        lua_pushstring(L, "");
        lua_pushnumber(L, 1);
        for (int i = 0; i < 3; ++i) lua_pushnumber(L, 0);
        lua_pushnil(L);
        lua_pushnil(L);
        lua_pushnumber(L, 1);
        if (gh->isFactionCollapsed(row.factionId)) lua_pushnumber(L, 1);
        else lua_pushnil(L);
        for (int i = 0; i < 3; ++i) lua_pushnil(L);
        return 13;
    }
    game::GameHandler::ReputationEntry e;
    e.factionId = row.factionId;
    e.reputationIndex = row.reputationIndex;
    e.name = row.name;
    e.flags = row.flags;
    return pushFactionInfo(L, gh, e, row.isHeader,
                           row.isHeader && gh->isFactionCollapsed(row.factionId),
                           row.hasRep, row.isChild);
}

/// 0x005d0da0 asked of an id Faction.dbc has no row for: the group of that id
/// where one is drawn (0 FACTION_OTHER, -1 FACTION_INACTIVE), else nil, nil,
/// 1, 0, 0, 0 and seven nils (0x005d0ffe) - thirteen values either way.
/// GetFactionInfo past the rows asks it of 0 (0x005d1150 clears EBX), so
/// with an Other group drawn that is its row.
inline int pushNoFaction(lua_State* L, game::GameHandler* gh, long long id) {
    if (gh && (id == 0 || id == -1)) {
        const uint32_t group = id == 0 ? game::reputation_tree::kOther : game::reputation_tree::kInactive;
        for (const auto& row : gh->getReputationRows())
            if (row.factionId == group) return pushFactionRow(L, gh, row);
    }
    lua_pushnil(L);
    lua_pushnil(L);
    lua_pushnumber(L, 1);
    for (int i = 0; i < 3; ++i) lua_pushnumber(L, 0);
    for (int i = 0; i < 7; ++i) lua_pushnil(L);
    return 13;
}

/// GetFactionInfoByID's answer (0x005d11e0 -> 0x005d0da0): any faction of
/// Faction.dbc, met or not - its name (+0x5c), description (+0x60) and the
/// standing the realm's list holds at its reputation index (0x005d05b0, 0
/// without one), at war and peace forced from that list's flags (0x005d04b0,
/// 0x005d0500). A drawn row answers as GetFactionInfo does for it (heading,
/// open or closed, in a group); one not drawn is no heading and in no group.
inline int pushFactionById(lua_State* L, game::GameHandler* gh, long long id) {
    if (!gh || id <= 0 || id >= static_cast<long long>(game::reputation_tree::kOther))
        return pushNoFaction(L, gh, id);
    const auto factionId = static_cast<uint32_t>(id);
    const std::string& name = gh->getFactionNamePublic(factionId);
    if (name.empty()) return pushNoFaction(L, gh, id);
    for (const auto& row : gh->getReputationRows())
        if (row.factionId == factionId) return pushFactionRow(L, gh, row);
    game::GameHandler::ReputationEntry e;
    e.factionId = factionId;
    e.name = name;
    const uint32_t repListId = gh->getRepListIdByFactionId(factionId);
    const auto& standings = gh->getInitialFactions();
    if (repListId < standings.size()) {
        e.reputationIndex = repListId;
        e.flags = standings[repListId].flags;
    }
    return pushFactionInfo(L, gh, e, false, false, false, false);
}

/// The item behind a row of the currency list, or zero for no such row.
///
/// A currency is an item held in the bags - 3.3.5 has no separate store for
/// them - so its name, icon and tooltip are all the item's. Declared here
/// because the tooltip methods live with the widget code and the list is built
/// with the inventory bindings, and building it twice is how two answers to one
/// question start to disagree.
uint32_t currencyListItemId(lua_State* L, int index);
/// The item of the index-th currency watched beside the bags, in
/// CurrencyTypes.dbc's order (0x005b0340), or 0 for none.
uint32_t backpackCurrencyItemId(lua_State* L, int index);

// Resolve unit IDs (player, target, focus, mouseover, pet, targettarget, etc.) to entity
inline game::Unit* resolveUnit(lua_State* L, const char* unitId) {
    auto* gh = getGameHandler(L);
    if (!gh || !unitId) return nullptr;
    std::string uid(unitId);
    toLowerInPlace(uid);

    uint64_t guid = resolveUnitGuid(gh, uid);
    if (guid == 0) return nullptr;
    auto entity = gh->getEntityManager().getEntity(guid);
    if (!entity) return nullptr;
    return dynamic_cast<game::Unit*>(entity.get());
}

/// A unit's race, whoever the unit is.
///
/// The player's is known outright; anyone else's is byte zero of
/// UNIT_FIELD_BYTES_0, with the name-query cache behind it for a unit whose
/// fields have not arrived. Shared because two bindings need it and a second
/// copy of "where a race comes from" is how they drift.
/// ChrRaces / ChrClasses names as the client answers them (0x00715970,
/// 0x007159e0): `gender` 0 male, 1 female (each falling back to the other),
/// 2 the plain Name. The English name where the file is not to hand.
std::string localizedRaceName(game::GameHandler* gh, uint32_t raceId, int gender);
/// The mouse button of the click the interface was last handed (the
/// UI's +0x1234, which GetMouseButtonClicked reads - 0x0050f950).
std::string& lastClickButton();
std::string localizedClassName(game::GameHandler* gh, uint32_t classId, int gender);
/// A profession's trade link for the player (0x005db060): the spell's skill
/// line, the player's rank in it and a bit per known recipe - "" when the
/// spell's line has none.
std::string tradeSkillLink(game::GameHandler* gh, uint32_t spellId);

inline uint8_t unitRaceOf(game::GameHandler* gh, const std::string& lowerUid) {
    if (!gh) return 0;
    if (lowerUid == "player") return gh->getPlayerRace();
    const uint64_t guid = resolveUnitGuid(gh, lowerUid);
    if (guid == 0) return 0;
    uint8_t raceId = 0;
    if (auto entity = gh->getEntityManager().getEntity(guid)) {
        const uint32_t bytes0 =
            entity->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_0));
        raceId = static_cast<uint8_t>(bytes0 & 0xFF);
    }
    if (raceId == 0) raceId = gh->lookupPlayerRace(guid);
    return raceId;
}

// Finish an armed item-target use on the item in a slot, if one is armed
//
// A sharpening stone, a weapon oil, an enchanting scroll and a disenchant all
// park the use and wait for the player to pick the item it applies to. Every
// button that can name an item has to be able to be that pick, and until now
// the only one that could was this client's own bag window - which is handed
// over, so nothing could finish one at all.
//
// True means the click was the target and is therefore not also a use or a
// pickup. An empty slot is not a target: the click is still eaten, because the
// cursor stays armed and dropping out of targeting on a miss would be worse
// than doing nothing.
inline bool completedItemTarget(lua_State* L, uint64_t targetGuid) {
    auto* gh = getGameHandler(L);
    if (!gh || !gh->isAwaitingItemTarget()) return false;
    if (targetGuid != 0) gh->completeItemUseOnItem(targetGuid);
    return true;
}

// The GUID of the item in a FrameXML container slot: bag 0 is the backpack,
// 1-4 are the worn bags, and both are 1-based on the slot.
/// Whether the repair cursor is up at a vendor.
///
/// Three calls asked and answered this and none of them agreed:
/// ShowRepairCursor and HideRepairCursor were no-ops and InRepairMode was a
/// flat false. So the merchant's repair button never latched - every click
/// took the "not in repair mode" branch and showed the cursor again - and the
/// per-item repair the bags and the paperdoll gate on it was unreachable.
inline bool& repairCursorUp() {
    static bool up = false;
    return up;
}

/// The repair click, when there is one: true when this item was repaired here
/// and the caller should do nothing else with it.
///
/// The vendor being open is required rather than assumed. HideRepairCursor is
/// only called from the button itself, so closing the window while the cursor
/// is up leaves the flag set - and a left-click in the bags afterwards would
/// otherwise try to repair against a vendor that is no longer there.
inline bool repairedHeldItem(game::GameHandler* gh, uint64_t itemGuid) {
    if (!gh || !repairCursorUp() || !itemGuid) return false;
    const uint64_t vendor = gh->getVendorGuid();
    if (!vendor || !gh->isVendorWindowOpen()) return false;
    gh->repairItem(vendor, itemGuid);
    return true;
}

/// The keyring, which FrameXML addresses as a container like any other.
///
/// constants.lua sets KEYRING_CONTAINER = -2, and containerframe.lua builds the
/// keyring frame by asking GetContainerNumSlots(-2) and then walking the slots.
/// Every container binding here branched on 0 for the backpack and 1 to 4 for
/// the worn bags and let everything else fall through to zero, so the keyring
/// opened with no slots at all - while the keys themselves were being tracked
/// the whole time, out of PLAYER_FIELD_KEYRING_SLOT_1.
constexpr int kKeyringContainer = -2;

/// The general bank, which the interface names as a container even though its
/// slots are inventory slots on the wire. bankframe.lua reaches its
/// twenty-eight buttons both ways: the texture and the count come from
/// GetInventoryItemTexture by inventory slot id, and the link, the quest info,
/// the cooldown, the split, the pickup and the right-click all come through
/// the container calls with BANK_CONTAINER.
constexpr int kBankContainer = -1;

/// The seven bank bags, which the interface numbers straight on from the four
/// worn ones: NUM_BAG_SLOTS + 1 through NUM_BAG_SLOTS + NUM_BANKBAGSLOTS, so 5
/// to 11. Each is a container of its own and containerframe.lua opens them
/// exactly as it opens a worn bag.
constexpr int kFirstBankBagContainer = 5;
/// How many there are is the expansion's business: vanilla has six bank bags
/// and 2.0 onward have seven, and a container number past the end is not one.
inline bool isBankBagContainer(int c) {
    return c >= kFirstBankBagContainer &&
           c < kFirstBankBagContainer + game::slots::bankBagCount();
}

/// How many slots a container has, in the interface's numbering.
inline int containerSlotCount(const game::Inventory& inv, int container) {
    if (container == 0) return inv.getBackpackSize();
    if (container >= 1 && container <= 4) return inv.getBagSize(container - 1);
    if (container == kKeyringContainer) return inv.getKeyringSize();
    if (container == kBankContainer) return game::slots::bankGeneralCount();
    if (isBankBagContainer(container))
        return inv.getBankBagSize(container - kFirstBankBagContainer);
    return 0;
}

/// One slot of one container, or nullptr when there is no such slot. `slot` is
/// 1-based, as every container binding receives it from Lua.
inline const game::ItemSlot* containerItemSlot(const game::Inventory& inv,
                                               int container, int slot) {
    if (slot < 1 || slot > containerSlotCount(inv, container)) return nullptr;
    if (container == 0) return &inv.getBackpackSlot(slot - 1);
    if (container >= 1 && container <= 4) return &inv.getBagSlot(container - 1, slot - 1);
    if (container == kKeyringContainer) return &inv.getKeyringSlot(slot - 1);
    if (container == kBankContainer) return &inv.getBankSlot(slot - 1);
    if (isBankBagContainer(container))
        return &inv.getBankBagSlot(container - kFirstBankBagContainer, slot - 1);
    return nullptr;
}

/// One slot named by an *inventory* slot id, the interface's 1-based numbering.
///
/// Equipment is 1 to 23 and everything above it was answered as absent, which
/// covered the paperdoll and nothing else. The bank is addressed this way:
/// bankframe.lua draws its twenty-eight general slots by asking
/// GetInventoryItemTexture("player", BankButtonIDToInvSlotID(id)), and those
/// ids land at 40 and up - so every one of them read empty while
/// inventory_handler filled bankSlots_ from the update fields.
inline const game::ItemSlot* inventorySlotItem(const game::Inventory& inv, int slotId) {
    const int wire = game::slots::toWireSlot(slotId);
    if (slotId >= 1 && slotId <= static_cast<int>(game::EquipSlot::NUM_SLOTS)) {
        return &inv.getEquipSlot(static_cast<game::EquipSlot>(slotId - 1));
    }
    const game::slots::BankLayout bank = game::slots::bankLayout();
    if (wire >= game::slots::kBankGeneralFirst &&
        wire <  game::slots::kBankGeneralFirst + bank.generalCount) {
        return &inv.getBankSlot(wire - game::slots::kBankGeneralFirst);
    }
    // The bag a bank bag *is*, not what is inside it - the seven slots the
    // bank's own bag row draws.
    if (wire >= bank.bagFirst && wire < bank.bagFirst + bank.bagCount) {
        return &inv.getBankBagItem(wire - bank.bagFirst);
    }
    // The key ring (87-118 in 3.3.5): 0x005e7c00, which every
    // GetInventoryItem* function and GameTooltip:SetInventoryItem (0x0062e050)
    // check the slot with, takes 0x56-0x75, and 0x00754390 reads the player's
    // item there. containerframe.lua shows a key's tooltip only through
    // SetInventoryItem("player", KeyRingButtonIDToInvSlotID(id)), so with this
    // missing no key had a tooltip (T480).
    if (wire >= bank.keyringFirst && wire < bank.keyringFirst + inv.getKeyringSize()) {
        return &inv.getKeyringSlot(wire - bank.keyringFirst);
    }
    return nullptr;
}

/// Where a container slot lives on the wire: the container byte and the slot
/// within it.
///
/// The backpack, the keyring and the general bank are all slots of the player's
/// own container, 0xFF, at three different offsets; a worn bag and a bank bag
/// are containers in their own right, numbered by the slot the bag sits in.
/// Written out at each call site this cost two fixes in a day - the keyring
/// asked wornBagContainer for container -3, and the first bank bag came out as
/// container 23.
inline uint8_t containerWireBag(int bag) {
    if (bag == 0 || bag == kKeyringContainer || bag == kBankContainer) return game::slots::kNoContainer;
    if (isBankBagContainer(bag))
        return static_cast<uint8_t>(game::slots::bankBagContainer(bag - kFirstBankBagContainer));
    return static_cast<uint8_t>(game::slots::wornBagContainer(bag - 1));
}

inline uint8_t containerWireSlot(int bag, int slot) {
    if (bag == 0)                  return static_cast<uint8_t>(game::slots::backpackWireSlot(slot - 1));
    if (bag == kKeyringContainer)  return static_cast<uint8_t>(game::slots::keyringWireSlot(slot - 1));
    if (bag == kBankContainer)     return static_cast<uint8_t>(game::slots::bankGeneralWireSlot(slot - 1));
    return static_cast<uint8_t>(slot - 1);
}

/// The spell in a book slot, or zero. One place, because four functions below
/// all begin by asking the same question of the same two arguments.
inline uint32_t spellIdForBookSlot(game::GameHandler* gh, int slot) {
    if (!gh || slot < 1) return 0;
    int idx = slot;
    for (const auto& tab : gh->getSpellBookTabs()) {
        if (idx <= static_cast<int>(tab.spellIds.size())) return tab.spellIds[idx - 1];
        idx -= static_cast<int>(tab.spellIds.size());
    }
    return 0;
}

/// The spell a call means, in either of the two forms the client accepts.
///
/// GetSpellTexture, GetSpellCooldown and GetSpellLink are each overloaded:
/// **one** argument is a spell id or a spell name, **two** are a book *slot*
/// and the book holding it. Only the second form is ever used by the
/// spellbook - SpellBook_GetSpellID hands its buttons a slot, never an id.
///
/// Read as an id regardless, a slot of 1, 2, 3 resolved to whatever spells
/// happen to carry those ids, which is why the spellbook drew a page of
/// unrelated icons. The names beside them were right the whole time, because
/// GetSpellName already took the slot form.
/// The kind 0x0080cce0 hands the taint check (0x005191c0) before it casts
/// `spellId`: 6 - a hardware event is enough - for a trade skill (effect 47,
/// or Attributes 0x20), 2 - refused outright - for anything else, and -1 for
/// the few it casts without asking (effects 0x53, 0x98 and 0xa2, a mount, a
/// companion's summon - 0x008009b0).
int spellCastCheckKind(game::GameHandler* gh, uint32_t spellId);

/// That check, asked for `spellId` (taint::allowed with its kind).
/// 0x007261b0 for a unit, or 0x0051a1d0 alone with none (unit 0): the area
/// the player is in may be flown in - its AreaTable row, the subzone's or
/// else the zone's, flagged 0x400 and not 0x20000000 - and for a player in
/// Northrend (map 571), only with Cold Weather Flying (54197) known.
bool flyableHere(lua_State* L, uint64_t unit);

bool spellCastAllowed(lua_State* L, game::GameHandler* gh, uint32_t spellId);

/// What a macro shows, as GetMacroSpell, GetMacroItem and the action bar's
/// tooltip read it (lua_action_api.cpp, UIMacros.cpp).
struct MacroShownState {
    bool showTooltip = false;  ///< +0x570: the text has a #showtooltip line
    bool dynamic = false;      ///< +0x574: its answer can change
    uint32_t item = 0;         ///< +0x568
    int32_t spell = 0;         ///< +0x564: 0 none applied, -1 named nothing
    bool petSpell = false;     ///< +0x56c
};

/// The macro `macroId`'s state, worked out again where its answer can have
/// changed. False for no such macro.
bool macroShownState(lua_State* L, game::GameHandler* gh, uint32_t macroId, MacroShownState& out);

/// The same for using an item (lua_inventory_api.cpp): equipping it, or the
/// cast of its use spell. `worn` for one already equipped, which is used.
bool itemUseAllowed(lua_State* L, game::GameHandler* gh, uint32_t itemId, bool worn);

/// The spell a spell function's arguments name.
struct SpellArgs {
    bool named = false;   ///< false: no spell of a book, and the function answers nothing
    uint32_t spell = 0;   ///< 0 for an empty place in the book
    bool pet = false;     ///< the pet's book
    int next = 2;         ///< the argument after
};

/// 0x00540670. A place is one of 1024, the book "pet" in any case (0x0076e780)
/// or else the player's.
inline SpellArgs spellArgs(lua_State* L, game::GameHandler* gh, bool takesId = false, bool takesName = true) {
    SpellArgs out;
    if (!gh) return out;
    const bool text2 = lua_isstring(L, 2) != 0;
    const SpellCall call =
        spellCallOf(lua_gettop(L), lua_isnumber(L, 1) != 0, lua_isstring(L, 1) != 0, text2,
                    text2 && lua_type(L, 1) == LUA_TSTRING && unitAsked(gh, lua_tostring(L, 2)).has_value(), takesId, takesName);
    const double number = lua_isnumber(L, 1) ? lua_tonumber(L, 1) : 0.0;
    if (call == SpellCall::None || (call == SpellCall::Slot && !(number >= 1.0 && number < 1025.0))) {
        lua_Debug ar;
        const char* fn = "?";
        if (lua_getstack(L, 0, &ar) && lua_getinfo(L, "n", &ar) && ar.name) fn = ar.name;
        luaL_error(L, "%s(): Invalid spell slot", fn);
        return out;
    }
    switch (call) {
        case SpellCall::Id:
            out.named = true;
            out.spell = static_cast<uint32_t>(static_cast<int64_t>(number));
            break;
        case SpellCall::Slot: {
            const int slot = static_cast<int>(number);
            std::string book = lua_tostring(L, 2);
            toLowerInPlace(book);
            out.named = true;
            out.next = 3;
            out.pet = book == "pet";
            if (out.pet) {
                const auto spells = gh->getPetBookSpells();
                if (slot <= static_cast<int>(spells.size())) out.spell = spells[static_cast<size_t>(slot - 1)];
            } else {
                out.spell = spellIdForBookSlot(gh, slot);
            }
            break;
        }
        case SpellCall::NameRank:
            out.next = 3;
            out.spell = gh->bookSpellByName(lua_tostring(L, 1), lua_tostring(L, 2), &out.pet);
            out.named = out.spell != 0;
            break;
        default:
            out.spell = gh->bookSpellByName(lua_tostring(L, 1), {}, &out.pet);
            out.named = out.spell != 0;
            break;
    }
    return out;
}

inline uint64_t containerSlotGuid(game::GameHandler* gh, int bag, int slot) {
    const auto place = game::containerPlace(bag, slot);
    if (!gh || place.where == game::ContainerPlace::Where::Nowhere) return 0;
    if (place.where == game::ContainerPlace::Where::Backpack) return gh->getBackpackItemGuid(place.slot);
    if (place.where == game::ContainerPlace::Where::Bag) return gh->getBagItemGuid(place.bag, place.slot);
    // The keyring and the bank bags keep their guid on the slot rather than in
    // a side table, so these read it from the inventory directly.
    if (bag == kKeyringContainer || bag == kBankContainer || isBankBagContainer(bag)) {
        const auto* s = containerItemSlot(gh->getInventory(), bag, slot);
        return s ? s->item.guid : 0;
    }
    return 0;
}

/// Start, length and enable of a spell history's answer (0x00807980), as
/// the cooldown queries push them: seconds, seconds, 0 or 1.
inline int pushHistoryCooldown(lua_State* L, const game::spell_history::History::Cooldown& cd) {
    lua_pushnumber(L, static_cast<double>(cd.start) * 0.001);
    lua_pushnumber(L, static_cast<double>(cd.duration) * 0.001);
    lua_pushnumber(L, cd.enabled ? 1 : 0);
    return 3;
}

/// An item's as the item queries answer it (0x00510fc0, 0x005a8e40): with a
/// use spell (trigger 0), its cooldown cast from it (0x00809030). Without
/// one, a worn copy's (0x005a86b0 -> 0x008090c0): the spell of its used
/// enchantment - an engineer's tinker on gloves or a belt - cast from the
/// item, or 0, 0, 1 with none (0x00807980 sets enable before it finds no
/// spell); 0, 0, 0 with no copy worn.
inline int pushItemCooldown(lua_State* L, game::GameHandler* gh, uint32_t itemId) {
    const auto* info = gh ? gh->getItemInfo(itemId) : nullptr;
    // An item not known yet is asked for, and the answer that finds it redraws
    // the cooldowns if its use spell turns out to be on one (0x00809030 hands
    // the item cache 0x0080abe0). It answered 0, 0, 0 and never asked.
    if (gh && itemId != 0 && (!info || !info->valid)) {
        gh->askItemThen(itemId, "item cooldown", [gh, itemId](bool found) {
            if (found && gh->getSpellHandler()) gh->getSpellHandler()->itemCooldownArrived(itemId);
        });
    }
    bool use = false;
    for (size_t k = 0; info && info->valid && k < info->spells.size() && !use; ++k)
        use = info->spells[k].spellId != 0 && info->spells[k].spellTrigger == 0;
    if (use) return pushHistoryCooldown(L, gh->itemCooldown(itemId));
    if (const auto spell = gh ? gh->wornItemEnchantUseSpell(itemId) : std::nullopt)
        return pushHistoryCooldown(L, *spell != 0 ? gh->itemSpellCooldown(*spell, itemId)
                                                   : game::spell_history::History::Cooldown{});
    lua_pushnumber(L, 0);
    lua_pushnumber(L, 0);
    lua_pushnumber(L, 0);
    return 3;
}

/// A slot's own copy, as 0x008090c0 answers for it: the use spell, else
/// the copy's used enchantment (0x00707c60), cast from the item. With
/// neither, GetContainerItemCooldown (0x005d7d90) still asks 0x00807980,
/// which sets enable first - 0, 0, 1 - while GetInventoryItemCooldown
/// (0x005e7e60) asks 0x00707c60 first and answers 0, 0, 0 (`noneIsOff`).
inline int pushItemCopyCooldown(lua_State* L, game::GameHandler* gh, uint32_t itemId, uint64_t guid,
                                bool noneIsOff) {
    const auto* info = gh ? gh->getItemInfo(itemId) : nullptr;
    bool use = false;
    for (size_t k = 0; info && info->valid && k < info->spells.size() && !use; ++k)
        use = info->spells[k].spellId != 0 && info->spells[k].spellTrigger == 0;
    if (gh && use) return pushHistoryCooldown(L, gh->itemCooldown(itemId));
    const uint32_t spell = gh ? gh->itemCopyEnchantUseSpell(itemId, guid) : 0;
    if (spell != 0) return pushHistoryCooldown(L, gh->itemSpellCooldown(spell, itemId));
    lua_pushnumber(L, 0);
    lua_pushnumber(L, 0);
    lua_pushnumber(L, noneIsOff ? 0 : 1);
    return 3;
}

/// The member whose pet this is, while the member is online - the record
/// 0x00513cb0 (0x0052bf80) finds for a pet out of sight: slot taken, status
/// +8 bit 1, the stats' pet guid (+0x160). Found by V in code.
inline const game::GroupMember* findPartyMemberPet(game::GameHandler* gh, uint64_t guid) {
    if (!gh || guid == 0) return nullptr;
    for (const auto& m : gh->getPartyData().members) {
        if (m.guid != 0 && m.isOnline && m.petGuid == guid) return &m;
    }
    return nullptr;
}

/// A group member by guid from the roster alone, stats or no stats.
///
/// Who is in the group and what they are called come with SMSG_GROUP_LIST.
/// UnitExists("party1") and UnitName("party1") read the roster, so an offline
/// or distant member's frame shows, with their name.
inline const game::GroupMember* findRosterMember(game::GameHandler* gh, uint64_t guid) {
    if (!gh || guid == 0) return nullptr;
    for (const auto& m : gh->getPartyData().members) {
        if (m.guid == guid) return &m;
    }
    return nullptr;
}

/// A member's stats out of sight. Every member listed has its stats block,
/// stats packet or not: 0x00513c30 finds the party slot's (0x0052bee0) or the
/// raid row's (0x005727b0) by guid alone, and a new one holds health and
/// power 1 of 1 (0x0052d410) - so it is the roster's member.
inline const game::GroupMember* findPartyMember(game::GameHandler* gh, uint64_t guid) {
    return findRosterMember(gh, guid);
}

/// The talent at a position in the tree, by the tab and index FrameXML counts
/// in. Defined in lua_quest_api.cpp, which is where everything else about
/// talents lives.
///
/// Declared here because the tooltip setters are in lua_engine.cpp and need the
/// same lookup. Copying it there would mean two answers to "which talent is
/// this", and the pair would agree only for as long as nobody touched either -
/// the tab ordering and the row/column sort both have to match exactly or the
/// tooltip describes a different talent from the one under the cursor.
/// The talent at a position in a class's tree. classIdOverride is zero for the
/// player's own class, or the inspected player's when their tree is being drawn.
const game::TalentEntry* talentAt(game::GameHandler* gh, int tabIndex, int talentIndex,
                                  uint8_t classIdOverride = 0);

/// What a talent's tooltip (0x00626e20) says beyond its spells, worked out
/// where the talent API keeps the ranks, the preview and the pet's tree.
/// Rank indices count from 0, -1 for none, as the client's records do.
struct TalentTooltipFacts {
    const game::TalentEntry* talent = nullptr;
    int learnedIdx = -1;    ///< the group record's rank (+0x1c)
    int shownIdx = -1;      ///< its preview rank (+0x20) when previewing, else the above
    int maxIdx = -1;        ///< the last rank with a spell
    /// 0x006224f0, asked where nothing is learned yet: each unmet
    /// prerequisite's rank (one-based) and the spell named for it; the tier's
    /// points and its tab where the tab has too few; a required spell not
    /// known. Any of them leaves the talent not learnable.
    std::vector<std::pair<int, uint32_t>> prereqs;
    int tierPoints = 0;
    std::string tierTab;
    uint32_t requiredSpell = 0;
    bool learnable = true;
    /// 0x00622800's lines: TOOLTIP_TALENT_LEARN, or in a preview
    /// TALENT_TOOLTIP_ADDPREVIEWPOINT and _REMOVEPREVIEWPOINT.
    bool learnHint = false;
    bool addHint = false;
    bool removeHint = false;
    /// 0x005c73d0 asked for `askDelta` points in the active record's
    /// preview: whether it stages anything.
    bool askAllowed = false;
};
/// SetTalent's arguments (0x0062f740), group zero-based. `askDelta` != 0 also
/// answers askAllowed for that many points (AddPreviewTalentPoints).
TalentTooltipFacts talentTooltipFacts(game::GameHandler* gh, int tabIndex, int talentIndex, bool inspect,
                                      bool pet, int group, bool preview, int askDelta = 0);
/// A talent link's (0x0062dae0 -> 0x00626e20): of no record, at the rank it names - the
/// index of the rank's spell, -1 for none.
TalentTooltipFacts talentLinkFacts(game::GameHandler* gh, uint32_t talentId, int rank);

/// The reward spell of the quest page shown (0x00c0d680, which SetQuestRewardSpell
/// 0x006263e0 describes): the reward page's, the detail page's - the displayed
/// spell, else the one cast. 0 for none.
uint32_t questFrameRewardSpell(game::GameHandler* gh);

/// The item id the cursor is carrying, or zero for anything else.
///
/// The cursor state lives in lua_action_api.cpp, where everything that picks
/// something up and puts it down again is. This is the one thing another file
/// needs from it: CursorCanGoInSlot has to know what is being dragged before
/// it can say which paperdoll slot should light up.
uint32_t cursorItemId();

/// Money picked up onto the cursor, in copper, and zero when there is none.
///
/// A drag of money is routed entirely by the interface: the frame it is
/// dropped on reads the amount, puts it wherever it belongs - a mail's money
/// field, a guild bank deposit, an auction bid - and then clears the cursor.
/// So the whole of the client's part is holding the number.
///
/// Declared beside cursorItemId because it is the same cursor: picking money
/// up has to displace an item and ClearCursor has to drop both.
uint64_t cursorMoney();
void setCursorMoney(lua_State* L, uint64_t copper);
/// Guild bank money on the cursor (PickupGuildBankMoney, 0x005a4330).
void setCursorGuildBankMoney(lua_State* L, uint64_t copper);
bool cursorMoneyFromGuildBank();
/// Money on the cursor added to the trade offer (0x00704220): only when the
/// new total is not more than the player has, and then the cursor is put down;
/// otherwise the money stays held. AddTradeMoney and ClickTargetTradeButton
/// both drop it this way. True when it went onto the offer.
bool dropCursorMoneyOnTrade(lua_State* L);
/// A click into the world on a player with an item (from the bags or worn)
/// or the player's money on the cursor (0x005274f0): a trade asked for (what
/// is held goes in as it opens, 0x005870a0), an item onto the open trade with
/// them (0x00586b50; money stays held), or the refusal. False when nothing of
/// that applies (nothing held, not another player).
bool dropCursorOnPlayer(lua_State* L, uint64_t guid);
/// PickupStablePet's cursor (0x00520c60: kind 10, the slot at 0x00bd07ec):
/// -1 for the pet that is out, else the stable slot counted from 0.
void pickupStablePetCursor(lua_State* L, int slot, const std::string& icon);
std::optional<int> cursorStablePet();
/// ClearCursor's own put-down (0x00519280), whatever is held.
void clearCursor(lua_State* L);
/// A spell waiting for its target put down (0x007fd620 -> 0x00809a60), as
/// the guild bank's pickup, split and auto-store do before they take a slot.
void stopSpellTargetingFor(game::GameHandler* gh);
/// The moves waiting on the bind prompt, before a drop is made.
size_t parkedEquipMoves(lua_State* L);
/// After a drop made from the cursor: put the cursor down (0x00519280, as
/// 0x006df890 does once the move is sent) - unless the move was parked for the
/// bind prompt (one more waiting than `parkedBefore`), which returns before
/// that and keeps the item in the hand until EquipPendingItem replays it.
void dropCursorAfterMove(lua_State* L, size_t parkedBefore);
/// TRADE_SHOW's own work before the interface hears it (0x005870a0): the
/// item dropped on the player who was asked to trade goes into the trade.
void onTradeShown(lua_State* L);

/// The paperdoll slot an item on the cursor was picked up from, or zero when it
/// came from a bag or nothing is held. One-based, as FrameXML numbers slots.
int cursorEquipSlot();

/// Whether it holds the ammunition of the character window (its cursor type 9).
bool cursorHoldsAmmo();

/// Whether the cursor is carrying an item that came out of the player's own
/// inventory - a bag slot or a worn slot - rather than off an action bar.
///
/// The two are let go over the world for opposite reasons. An item on a bar is
/// a reference to one, so dropping it there takes it off the bar and the cursor
/// is simply put down; an item out of a bag is the item, and letting it go over
/// the world is how it is destroyed. Only the second raises the delete prompt,
/// and the prompt reads the cursor - so the drag has to end with the item still
/// on it.
bool cursorItemCameFromInventory();

/// The pet's packed action a slot of the bonus bar (0-based) stands for while
/// that bar is the pet's or the vehicle's; nothing for any other slot, 0 for
/// one of them that is empty.
std::optional<uint32_t> petActionAt(game::GameHandler* gh, int slot);

/// What the cursor holds, as a click into the world asks it.
game::action_drop::Held cursorHeld();

/// 0x00524650, a click into the world with an own item held: one that cannot
/// be destroyed is refused, any other is asked about (DELETE_ITEM_CONFIRM).
void askToDeleteCursorItem(lua_State* L);

/// Put a vendor's list entry on the cursor, which is what a left-click in
/// FrameXML's merchant window does. Buying happens when it is dropped.
void pickupMerchantItem(lua_State* L, int index);

/// Pick up part of a stack: the same pickup a whole one does, with the amount
/// riding on the cursor until the drop names a destination.
///
/// What WoW's SplitContainerItem means. Splitting to a slot chosen here instead
/// left the drop with nothing to carry, so part of a stack could never be moved
/// anywhere through the interface.
void pickupSplitFromContainer(lua_State* L, game::GameHandler* gh,
                              int bag, int slot, int count);
/// The part of the stack the cursor holds (0x00bd0770), 0 for the whole.
uint32_t cursorSplitCount();
/// The merchant row the cursor holds (cursor type 5, from one), 0 for none.
int cursorMerchantIndex();
/// An item's put-down sound where the client plays it without the cursor
/// (0x004d0020(1)): its ItemGroupSounds' second, or the wrapped gift's drop.
void playItemPutDownSound(lua_State* L, uint32_t itemId, bool wrapped);


/// The quest at a quest log index, or null when that row is a zone header or
/// the index is off either end.
///
/// A quest log index is a DISPLAY index: the log is grouped under zone headers
/// and the headers are rows too, so index N is not the Nth entry of
/// getQuestLog(). Anything handed an index by FrameXML - including the
/// selected index, which the log sets from a row it drew - has to come through
/// here rather than subscripting the log, or it answers about a different
/// quest than the one asked about.
const game::GameHandler::QuestLogEntry* questAtLogRow(game::GameHandler* gh, int index);

/// Which map a quest wants shown, and on which floor - the pair
/// GetQuestWorldMapAreaID hands FrameXML (0x005e56c0 -> 0x005e2b60).
///
/// Declared here because the answer comes off the quest POI list and the map
/// that list is laid out on, which live with the quest bindings, while the
/// reader is the world map's. A pair of zeroes means "leave the map where it
/// is", which is also what the caller tests: nil is not what it asks for, and
/// `nil ~= 0` is true in Lua.
std::pair<uint32_t, uint32_t> questPoiOpenTarget(lua_State* L, int32_t questId);
/// WorldMapBlobFrame's own methods (QuestPOIFrame, 0x0058e6f0 onwards):
/// the blob settings, the hover test and its answers. Defined with the quest
/// POI list they are built from, registered with the widget methods.
int lua_QuestBlob_EnableSmoothing(lua_State* L);
int lua_QuestBlob_EnableMerging(lua_State* L);
int lua_QuestBlob_SetMergeThreshold(lua_State* L);
int lua_QuestBlob_SetNumSplinePoints(lua_State* L);
int lua_QuestBlob_UpdateMouseOverTooltip(lua_State* L);
int lua_QuestBlob_GetNumTooltips(lua_State* L);
int lua_QuestBlob_GetTooltipIndex(lua_State* L);

/// The recipe a drawn trade skill row stands for, or null for a heading, an
/// index past the end, or no open profession.
///
/// A trade skill index is a DISPLAY index, for the same reason a quest log
/// index is: the list is grouped under subclass headings, the headings are
/// rows too, and the filters - Have Materials, subclass, slot, the search box
/// - decide which recipes are in it at all. So index N is not the Nth entry of
/// getCraftingRecipes(), and subscripting that list answers about a different
/// recipe. The tooltip did exactly that: hovering "Enchant Bracer - Lesser
/// Spirit" described "Enchant Bracer - Minor Deflection", three rows further
/// down, because that is what index 4 is in a list with no heading in it.
const game::trade_skill::Recipe* recipeAtTradeSkillRow(game::GameHandler* gh, int index);

/// The item in the auction house's sell slot, or null - what
/// GetAuctionSellItemInfo describes and SetAuctionSellItem shows.
const game::ItemSlot* auctionSellHeldItem(game::GameHandler* gh);

/// A subclass's name (ItemSubClass.dbc): its verbose one, else the other.
std::string itemSubclassVerboseName(game::GameHandler* gh, uint32_t itemClass, uint32_t subClass);

/// Let the trade skill row list be rebuilt on the next read.
///
/// The list is held still between redraws: the frame reads it many times to
/// draw one selection, and its shape depends on item data that arrives while
/// those reads run, so rebuilding per call changed what an index meant halfway
/// through. Called when the game says the trade skill data moved.
void invalidateTradeSkillRows();

/// The team id at an arena team index, or zero when the index is off the end.
///
/// One-based, as the interface counts: ArenaTeamRoster(1) is the first team.
/// Two files had this, under two names, each with its own off-by-one to get
/// right - and an index convention is the kind of thing that goes wrong once
/// and is then copied.
uint32_t arenaTeamIdAtIndex(game::GameHandler* gh, int index);

} // namespace wowee::addons
