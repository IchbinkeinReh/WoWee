// lua_api_registrations.hpp - Forward declarations for per-domain Lua API
// registration functions.  Called from LuaEngine::registerCoreAPI().
// Extracted from lua_engine.cpp as part of §5.1 (Tame LuaEngine).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct lua_State;

namespace wowee::game { class GameHandler; }

namespace wowee::addons {

/// A quest's open objectives as the map reads them (0x005e2950): a bit per
/// objective still to do, 0xffffffff once complete, 0 when not in the log.
uint32_t questObjectiveMask(game::GameHandler* gh, uint32_t questId);

void registerUnitLuaAPI(lua_State* L);
void registerSpellLuaAPI(lua_State* L);
void registerInventoryLuaAPI(lua_State* L);
void registerQuestLuaAPI(lua_State* L);
void registerLfgLuaAPI(lua_State* L);
void registerSocketLuaAPI(lua_State* L);
void registerSocialLuaAPI(lua_State* L);
void registerSystemLuaAPI(lua_State* L);
/// The answers from subsystems this client does not have (lua_absent_api).
void registerAbsentLuaAPI(lua_State* L);
/// What is asked of an item or a spell without using it (lua_item_query_api).
void registerItemQueryLuaAPI(lua_State* L);
/// The arena commentator's functions (lua_commentator_api).
void registerCommentatorLuaAPI(lua_State* L);
/// CloseTabardCreation (lua_tabard_api).
void registerTabardLuaAPI(lua_State* L);
/// The TabardModel frame's methods onto the table on top of the stack - the
/// metatable every frame shares, so applied with the frame methods.
void addTabardModelMethods(lua_State* L);

/// Re-apply every CVar restored from disk, now that the services behind them
/// exist. See applyCVarSideEffects.
void applyStoredCVarSideEffects(lua_State* L);
/// Whether that is under way.
bool replayingStoredCVars();

/// Re-apply the sound switches from the cvar store.
///
/// The settings panel owns those switches now, and writing a setting writes
/// the cvar behind it - but nothing was re-reading them, so the switch moved
/// and the sound did not change until something else called SetCVar.
void applySoundCVarSideEffects(lua_State* L);

/// One CVar's saved value, read straight from the file.
///
/// For the settings that have to be known before the Lua state exists - the
/// shadow map's size is chosen when the per-frame resources are built, which
/// is long before the interface loads. Returns the fallback when the file has
/// no such key, so a fresh install gets the default rather than nothing.
std::string storedCVarValue(const std::string& key, const std::string& fallback);

/// Money in coins' icons (0x007e7e10), through the interface's global strings.
std::string coinTextureText(lua_State* L, int32_t amount, int height);

/// Tell the CVar store that a setting it drives has been changed elsewhere.
///
/// Six settings are driven by a Blizzard control through kClientCVars, and
/// three of those also have a control in this client's own settings window.
/// The store is applied over the settings file at start-up - it is the record
/// of what the player last set - so a change made in this client's window and
/// saved to settings.cfg was undone at the next start by a CVar nobody had
/// touched since.
///
/// Does nothing for a setting no CVar drives, and writes only when the value
/// actually moves: the settings window applies on every frame of a slider drag,
/// and saving the store means writing a file.
void noteClientSettingChanged(const std::string& settingKey, const std::string& value);

/// Put a value in the CVar store and on disk, without the CVAR_UPDATE the
/// interface's own SetCVar announces.
///
/// For the things the player sets by using the interface rather than by
/// setting a setting - the minimap's zoom is the first - which have to be
/// there again on the next start. The store is written on every change for the
/// reason its own file says: a value that survives only a clean exit is not one
/// a player can rely on, and this client is exited every way there is.
void setStoredCVar(const std::string& key, const std::string& value);
/// As the client ends: the account's CVars the MCP server's doing has changed, as they were
/// (mcp/settings_ledger.hpp).
void putBackCVars();

/// The CVars kept on the realm (config-cache.wtf, account data 0 and 1):
/// those set here whose registration keeps them with the account, or with
/// the character, as SET lines - and the same text taken back.
std::string accountConfigText(bool perCharacter);
void applyAccountConfigText(lua_State* L, bool perCharacter, const std::string& text);
/// The character that begins has the CVars kept in `path` (character_config.hpp),
/// its own from here on; without such a file those there are, or their defaults.
/// Whether there was one.
bool beginCharacterConfig(lua_State* L, const std::string& path, bool keepWithout);

/// The key bindings kept on the realm (bindings-cache.wtf, account data 2):
/// a "bind KEY COMMAND" line for each key, and the same text taken back.
std::string accountBindingsText(bool perCharacter);
void applyAccountBindingsText(lua_State* L, bool perCharacter, const std::string& text);
/// The keys a character begins with, once the interface is there; the file its
/// own set is kept in, "" for none.
void beginBindings(lua_State* L, const std::string& characterPath);
void registerActionLuaAPI(lua_State* L);

/// Whether the modifiers a modified click action is bound to are held now
/// (IsModifiedClick's answer, for the client's own code - 0x00513700 asks it
/// of AUTOLOOTTOGGLE). False with no interface loaded.
bool modifiedClickHeld(const std::string& action);
/// The state modifiedClickHeld asks, set when the action API is registered
/// and cleared before the state closes.
void setModifiedClickState(lua_State* L);

/// One line of the CVar listing the client's own console command prints
/// (`FUN_00769100("cvarlist", 0x00767220, 5, "List cvars")`).
///
/// The three values are the three the client keeps on its CVar object, at +0x28,
/// +0x40 and +0x4c: what GetCVar answers now, the value the CVar was registered
/// with, and the value it held when the session started. An empty
/// An empty `defaultValue` or `resetValue` is the client's null: that half of the
/// line is not printed at all. The rows have that test applied already, since
/// the client prints a half only where it differs from the current value and
/// compares case-sensitively doing it (0x0076e760).
struct CVarConsoleRow {
    std::string name;
    std::string value;
    std::string defaultValue;
    std::string resetValue;
};

/// Every CVar there is to list: the names the client registers, the ones the
/// interface's RegisterCVar made, and every name holding a value - each answered
/// the way GetCVar answers it, so the listing cannot disagree with a panel.
std::vector<CVarConsoleRow> cVarConsoleRows(lua_State* L);

/// Whether a CVar of that name exists, spelled any way. Case-insensitive, as the
/// client's lookup (0x0055f4d0) is.
bool cVarConsoleHas(const std::string& name);

/// /cvar_reset and /cvar_default (0x00767840, 0x007678f0), one name at a time.
///
/// Each takes the other's target when it has none of its own: the reset reads the
/// startup value and falls back to the registered default, the default the other
/// way round (0x00766990 and 0x00766a20 read +0x4c/+0x40 in the opposite order),
/// and neither writes when the current answer already matches - which the client
/// compares case-insensitively (0x0076e780, the A-Z fold, and not the
/// case-sensitive compare the listing above uses).
///
/// Neither announces CVAR_UPDATE. The client's reset path assigns the CVar's own
/// string and re-parses it (0x0047cf80); the only site in the binary that raises
/// CVAR_UPDATE - script event 298, whose name is registered at 0x00c25358 - is
/// the three-argument SetCVar binding, and it fires the event with its *third*
/// argument. So a reset leaves an open options panel showing where it was until
/// the interface is reloaded, and this client does the same.
void resetStoredCVar(lua_State* L, const std::string& name);
void restoreCVarDefault(lua_State* L, const std::string& name);

/// `/set <name> <value>` (0x007681f0), the console's write for a name given to it
/// rather than chosen from a list.
///
/// A name it cannot look up is not refused: the client registers it as a CVar
/// with no flags (0x00767fc0, the same call RegisterCVar makes) and assigns the
/// value, so from then on the name is in `cvarlist` and answers GetCVar. That is
/// why this one has no "No such cvar" answer at all - unlike the two above, which
/// look the name up first and complain when the lookup fails.
///
/// Same skip rules as those two: a read-only CVar is left alone, and a value the
/// CVar already answers is not written (case-insensitively). Neither the `+0x68`
/// callback's veto nor the flag-bit-2 route through the engine's own setter has a
/// counterpart here; see the note above about CVAR_UPDATE for why nothing is
/// announced either.
void setCVarFromConsole(lua_State* L, const std::string& name, const std::string& value);

/// The guildShowOffline CVar's setter (0x00512730 -> 0x005ca870): the roster
/// shows or hides those offline, on a change only (lua_social_api).
void guildShowOfflineCVarSet(lua_State* L, bool show);

/// Whether this client performs a binding command itself, without the
/// interface.
///
/// A key answered by both is answered twice, and most bindings toggle
/// something - so twice means the panel opens and shuts again on one press and
/// the key reads as dead. Consulted before running a binding.
bool clientActsOnBinding(const std::string& command);
/// Whether the client reads this key for the command itself, so that its
/// script is not run on it as well (binding_lookup.hpp).
bool clientReadsBindingKey(const std::string& command, const std::string& key);

/// Whether the client's cursor has been turned off by a TOGGLEMOUSE binding
/// (0x00562d60): once the account's key bindings have been read, a key bound
/// to TOGGLEMOUSE clears the input control's cursor bit (+0x58 0x2) and the
/// cursor goes (0x005fa890). Nothing sets the bit again; no script runs for
/// the command, which Bindings.xml does not define.
bool cursorTurnedOffByBinding();

/// The ImGui key the client listens on for a binding command, when it is one
/// of the panels KeybindingManager answers; 0 (ImGuiKey_None) otherwise.
///
/// A controller button bound to one of those has to press that key, since the
/// manager asks ImGui rather than the binding table.
int clientImGuiKeyForBinding(const std::string& command);

} // namespace wowee::addons
