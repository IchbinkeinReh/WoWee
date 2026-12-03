#pragma once

#include "addons/lua_engine.hpp"
#include "addons/toc_parser.hpp"
#include "game/world_packets.hpp"
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace wowee::addons {

class AddonManager {
public:
    AddonManager();
    ~AddonManager();

    bool initialize(game::GameHandler* gameHandler, const LuaServices& services = {});
    void scanAddons(const std::string& addonsPath);
    void loadAllAddons();
    /// The keys (UPDATE_BINDINGS) and the macros (UPDATE_MACROS, once for the
    /// account's and once for the character's) as the client's interface load
    /// takes them: right after VARIABLES_LOADED, before the chat cache
    /// (0x0052a980: 0x005643b0, 0x00566140, 0x00567fd0).
    void readBindingsAndMacros();
    /// The character's chat cache read in and its colours told to the
    /// interface (0x00508320): after the addons and VARIABLES_LOADED, right
    /// after UPDATE_CHAT_WINDOWS, as the client's interface load runs it last
    /// (0x0052a980 -> 0x00509780).
    void readChatCache();
    /// Parse an XML file, build what it declares, and follow its includes and
    /// scripts. depth guards against a file that includes itself.
    bool loadXmlFile(const std::string& path, int depth);
    /// Load the original interface from its own manifest, in the order it
    /// states. Opt-in through WOWEE_LOAD_FRAMEXML; see loadAllAddons.
    /// Register this client's own settings as a category in FrameXML's
    /// Interface Options, built from the schema. Runs after FrameXML, because
    /// InterfaceOptions_AddCategory is FrameXML's.
    void registerWoweeOptionsPanel();
    /// Move the coin amounts off the coins they are drawn against.
    void giveCoinAmountsClearance();

    bool loadFrameXml(const std::string& frameXmlDir);
    /// Where FrameXML lives, remembered at scan time so the loader can find it.
    void setFrameXmlDir(const std::string& dir) { frameXmlDir_ = dir; }
    bool runScript(const std::string& code);
    /// Run one line of interface Lua, for a keybinding whose window FrameXML
    /// now owns. Errors are logged rather than thrown: a bad line here should
    /// cost the keypress, not the frame.
    void runInterfaceCommand(const std::string& lua);
    /// The same, for a command whose answer decides what happens next.
    bool interfaceCommandBoolean(const std::string& expression);


    void fireEvent(const std::string& event, const std::vector<std::string>& args = {});
    /// An event whose arguments keep their Lua types. COMBAT_TEXT_UPDATE's do:
    /// its payload is compared by the interface (`arg3 > 0`), and Lua 5.1
    /// raises on a string meeting a number there rather than coercing, so the
    /// amounts have to go out as the numbers the client's %d pushed.
    void fireEventValues(const std::string& event, const std::vector<game::combat_log::Arg>& args);
    /// A combat log entry announced: COMBAT_LOG_EVENT when a filter took it,
    /// then COMBAT_LOG_EVENT_UNFILTERED (0x0074f910).
    void fireCombatLogEvent(const std::vector<game::combat_log::Arg>& args, bool filtered);
    void update(float deltaTime);
    void shutdown();
    /// Every stored CVar acted on again, as loadAllAddons does once the
    /// interface is up: for the camera, model renderers and minimap that a
    /// renderer rebuilt after a lost Vulkan device made afresh.
    void reapplyStoredCVars();

    [[nodiscard]] const std::vector<TocFile>& getAddons() const { return addons_; }
    /// The player's own, those on demand too, in the order of their list (0x005f7910).
    [[nodiscard]] std::vector<const TocFile*> listedAddons() const;
    /// The addons that wait to be asked for. Half the interface's own panels
    /// are here - the talent tree, the achievements, the macro editor - and
    /// each is loaded whole or not at all, so one of them raising during load
    /// costs its entire panel rather than degrading it.
    [[nodiscard]] const std::vector<TocFile>& getLoadOnDemandAddons() const { return lodAddons_; }

    /// Load a load-on-demand addon by name. Names are matched without regard to
    /// case, because the interface asks for "Blizzard_TalentUI" and the
    /// directory on a case-sensitive filesystem is blizzard_talentui.
    bool loadAddOnByName(const std::string& name, std::string& reason);
    [[nodiscard]] bool isAddOnLoadedByName(const std::string& name) const;
    [[nodiscard]] bool isAddOnFinishedByName(const std::string& name) const;
    /// Why LoadAddOn would not load it, "" where it would (addon_load.hpp).
    [[nodiscard]] std::string addOnRefusal(const std::string& name);
    LuaEngine* getLuaEngine() { return &luaEngine_; }
    [[nodiscard]] bool isInitialized() const { return luaEngine_.isInitialized(); }

    // Per-addon enable/disable. Disabled addons are skipped by loadAllAddons;
    // changes take effect on the next load (world enter or /reload).
    //
    // A change is held in memory until the interface is torn down, as the
    // client's EnableAddOn and DisableAddOn are: AddOns.txt is written by
    // 0x005f76a0, which only the world UI's teardown (0x00528f00) calls, and
    // ResetDisabledAddOns (0x005f91e0) reads it back over the pending list.
    [[nodiscard]] bool isAddonEnabled(const std::string& addonName) const;
    /// Banned by the server's SMSG_ADDON_INFO (D5).
    [[nodiscard]] bool isAddonBanned(const std::string& addonName) const;
    /// The addons for CMSG_AUTH_SESSION's addon block (0x005f5440).
    [[nodiscard]] std::vector<game::AuthSessionPacket::Addon> authSessionAddons() const;
    /// Write each url SMSG_ADDON_INFO sent beside its addon (0x005f79a0).
    void saveAddonUrls() const;
    void setAddonEnabled(const std::string& addonName, bool enabled);
    /// Write the pending enable state now.
    void saveAddonEnabledState() const { saveEnabledState(); }
    /// Throw away unsaved changes by reading the saved state back.
    void resetAddonEnabledState();
    // True once any addon has been loaded this session (so the UI can note that a
    // toggle only applies after the next reload).
    [[nodiscard]] bool addonsLoaded() const { return addonsLoaded_; }

    void saveAllSavedVariables();
    void setCharacterName(const std::string& name) { characterName_ = name; }
    /// The account and realm the original client's WTF files are named by,
    /// for its AddOns.txt (drop-in mode; readClientAddOnsTxt).
    void setClientIdentity(const std::string& account, const std::string& realm);
    /// Whether this addon came from the original client's Interface\AddOns
    /// (drop-in mode: the player's own addons).
    [[nodiscard]] bool isClientAddon(const std::string& basePath) const;
    /// Where this character's chat colour table is kept, the COLORS section
    /// of the client's chat-cache.txt. Empty before a character is known.
    [[nodiscard]] std::string chatCachePath() const;
    [[nodiscard]] std::string layoutCachePath() const;
    [[nodiscard]] std::string characterBindingsPath() const;
    /// Where the globals RegisterForSave and RegisterForSavePerCharacter name
    /// are kept: the account's SavedVariables.lua and the character's.
    [[nodiscard]] std::string blizzardSavedVariablesPath(bool perCharacter) const;

    /// Take the interface down, leaving a live but empty Lua state.
    ///
    /// The interface belongs to the character that was playing: it is built by
    /// running FrameXML's files, and running them again over a state that
    /// already holds them builds every frame a second time - the widget tree
    /// appends rather than replaces, so both copies draw. That is what a
    /// logout followed by another login without quitting did. Whoever clears
    /// the "addons are loaded" flag has to call this, or the next world entry
    /// loads a second interface on top of the first.
    ///
    /// Saved variables are written on the way out, as they are on a reload.
    bool unloadAll();

    /// Re-initialize the Lua VM and reload all addons (used by /reload).
    bool reload();

private:
    LuaEngine luaEngine_;
    std::vector<TocFile> addons_;
    /// Declared LoadOnDemand: known, listed, and not run until asked for.
    std::vector<TocFile> lodAddons_;
    /// Loaded, and those of them whose files have all run (+0x18, +0x19).
    std::set<std::string> loadedAddons_, finishedAddons_;
    game::GameHandler* gameHandler_ = nullptr;
    LuaServices luaServices_;
    std::string addonsPath_;

    /// Every global the load-on-demand addons on disk define, read out of their
    /// own files. This is the source of truth for which names must answer as
    /// absent before their addon loads; the literal list in the Lua bootstrap
    /// is a floor for an install with no addons extracted.
    [[nodiscard]] std::vector<std::string> deferredAddonGlobals() const;

    bool loadAddon(const TocFile& addon);
    struct LoadWorld;
    /// The .toc of an addon, in any case of its name.
    [[nodiscard]] const TocFile* findAddon(const std::string& name) const;
    [[nodiscard]] std::string savedVariablesPath(const TocFile& addon, bool perCharacter) const;
    std::string characterName_;

    // addonName -> enabled. Absent means enabled (default on).
    std::unordered_map<std::string, bool> addonEnabled_;
    // Drop-in mode: the original client's Interface\AddOns (empty otherwise),
    // and its AddOns.txt for this character, read only (readClientAddOnsTxt).
    std::string clientAddonsRoot_;
    std::string clientAccount_;
    std::string clientRealm_;
    std::unordered_map<std::string, bool> clientEnabled_;
    void readClientAddOnsTxt();
    /// What an addon saved elsewhere into AddOnsSaved (client_saved_variables.hpp): drop-in mode,
    /// the original's WTF of one of the player's own addons; else from beside the addon.
    void copySavedVariables(const TocFile& addon);
    bool loggedNoWtfAccount_ = false;
    std::string frameXmlDir_;
    /// The same directory as it is actually spelled on disk.
    ///
    /// The caller says ".../interface/FrameXML" and this install has
    /// ".../interface/framexml". loadFrameXml resolves that to open it, and
    /// the resolved spelling was thrown away with the local it was kept in -
    /// so every later use of the member was a path that does not exist, on any
    /// filesystem that cares about case.
    std::string frameXmlResolvedDir_;
    /// Why the last loadXmlFile returned false, so a caller loading many files
    /// can report the reasons together instead of leaving them scattered.
    std::string lastXmlError_;
    bool addonsLoaded_ = false;
    static std::string enabledStatePath();
    void loadEnabledState();
    void saveEnabledState() const;
};

} // namespace wowee::addons
