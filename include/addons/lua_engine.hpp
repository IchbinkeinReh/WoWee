#pragma once

#include "ui/framexml_emitter.hpp"
#include "addons/lua_services.hpp"
#include "game/combat_log.hpp"
#include "ui/chat/chat_bubble_view.hpp"
#include "ui/nameplate_view.hpp"
#include "ui/world_mouse.hpp"
#include "ui/text_changes.hpp"
#include "ui/widget_tree.hpp"
#include <map>
#include <functional>
#include <unordered_map>
#include <array>
#include <string>
#include <utility>
#include <set>
#include <vector>

struct lua_State;

namespace wowee::game { class GameHandler; }

namespace wowee::addons {

struct TocFile;  // forward declaration

class LuaEngine {
    bool chatBubblesUp_ = false;
    bool namePlatesUp_ = false;   ///< any were shown the frame before
public:
    LuaEngine();
    ~LuaEngine();

    /// Drop one-shot interface sounds while the interface is building itself.
    ///
    /// The real client is silent here because it is behind a loading screen;
    /// ours has audio running, so the dropdown initializers that end in
    /// PlaySound("igMainMenuOpen") were audible - seven of them at once. See
    /// AddonManager::loadAllAddons.
    static void setUiSoundsSuppressed(bool suppressed) { uiSoundsSuppressed_ = suppressed; }
    static bool uiSoundsSuppressed() { return uiSoundsSuppressed_; }


    LuaEngine(const LuaEngine&) = delete;
    LuaEngine& operator=(const LuaEngine&) = delete;

    bool initialize();
    /// What is in _G now is the client's, in place of what the interface will make: the interface's
    /// own frames take its names (publishObject).
    void noteGlobalsBefore();
    void shutdown();

    /// Runs a macro's commands as the interface does (0x00564db0): each line is
    /// EXECUTE_CHAT_LINE, and FrameXML's MacroEditBox sends it as one typed into
    /// the chat. False where nothing listens for it.
    bool runMacro(const std::string& text);
    /// While an addon's files run (0x00818e50): each gets the addon's name and a
    /// table of the addon's own. FrameXML's get nothing.
    class AddonFiles {
    public:
        AddonFiles(LuaEngine& engine, const std::string& name);
        ~AddonFiles();
        AddonFiles(const AddonFiles&) = delete;
        AddonFiles& operator=(const AddonFiles&) = delete;

    private:
        LuaEngine& engine_;
        std::string outerName_;
        int outerTable_;
    };
    bool executeFile(const std::string& path);
    bool executeString(const std::string& code);
    /// An XML file's elements, in their order, each for itself as the client builds them: one
    /// that fails ends nothing but itself. `onFile` is given the files where they are named.
    /// Whether all of it was built; lastError is the first that was not.
    bool buildElements(const ui::EmitResult& emitted, const std::string& fileName,
                       const std::function<void(const ui::EmitResult::FileAt&)>& onFile);
    /// The chat bubbles there are (chat_bubble_lua.hpp); `unitsPerDdc`: how many units of a
    /// 768th of the screen's height there are to the client's one (DDC, 0x0047bf90).
    void showChatBubbles(float unitsPerDdc, const std::vector<ui::ChatBubbleView>& bubbles);
    /// The nameplates there are (nameplate_lua.hpp).
    void showNamePlates(float unitsPerDdc, const std::vector<ui::NamePlateView>& plates);

    /// Run typed text the way RunScript does (0x00819210): tainted by
    /// `taint`, with a failure handed to the interface's error handler.
    void runScriptAs(const std::string& code, int taint);

    /// Run a Lua expression and answer whether it came out true.
    ///
    /// executeString cannot say anything back, and some decisions belong to
    /// the interface: whether Escape closed one of its panels is FrameXML's
    /// answer to give, not something this client can work out from outside.
    bool evaluateBoolean(const std::string& expression);

    /// Run a chunk for the one value it returns, which `read` is given the
    /// stack index of. The host's own question, run as nobody's code: it
    /// neither taints nor is tainted, and an error in it is the caller's and
    /// not the interface's. Two seconds at most. `traced`: the error with the
    /// stack it was raised on, as a frame script's has it.
    bool query(const std::string& code, const std::function<void(lua_State*, int)>& read, std::string& error,
               bool traced = false);

    /// Error from the last executeFile/executeString that returned false.
    /// Lets a caller loading many files report them together rather than
    /// leaving the reasons scattered through the log.
    [[nodiscard]] const std::string& lastError() const { return lastError_; }

    void setGameHandler(game::GameHandler* handler);
    void setLuaServices(const LuaServices& services);

    // Fire a WoW event to all registered Lua handlers.
    void fireEvent(const std::string& eventName,
                   const std::vector<std::string>& args = {});
    /// The same, with arguments that keep their Lua types: a combat log
    /// entry's numbers stay numbers and its nils stay nil (0x0074e290).
    void fireEventValues(const std::string& eventName,
                         const std::vector<game::combat_log::Arg>& args);

    // Try to dispatch a slash command via SlashCmdList. Returns true if handled.
    bool dispatchSlashCommand(const std::string& command, const std::string& args);

    // Call OnUpdate scripts on all frames that have one.
    void dispatchOnUpdate(float elapsed);
    /// Run the OnTextChanged handlers owed by the edit boxes shown
    /// (ui/text_changes.hpp); one more owed; and one box's now.
    void drainPendingTextChanged();
    void noteTextChanged(uint32_t wid, bool userInput);
    void settleTextChanged(uint32_t wid);
    /// The focused box's text one line on or back in its history.
    void walkEditHistory(bool on);
    /// Run the OnAnimFinished handlers owed by frames shown to animate.
    void drainPendingAnimFinished();
    /// Age message-frame lines and drop the expired ones.
    void expireMessages(float elapsed);
    /// layout-local.txt's text for the frames the player placed (0x005234a0).
    [[nodiscard]] std::string layoutCacheText() const;
    /// Put those frames back where layout-local.txt says (0x005183a0).
    void applyLayoutCache(const std::string& text);

    /// Feed the mouse to the widget tree: hover changes fire OnEnter/OnLeave,
    /// and a press and release on the same frame is a click. Coordinates are
    /// WoW's, origin bottom-left.
    /// Feeds the widget tree the cursor and which buttons are held.
    ///
    /// Right-click is not a nicety here: it is how WoW opens nearly every
    /// context menu, so a tree that only sees the left button can be looked at
    /// but not used.
    struct MouseButtons {
        bool left = false;
        bool right = false;
        bool middle = false;
        /// The side buttons, BUTTON4 and BUTTON5 to the client (0x0055e340:
        /// button masks 0x8 and 0x10).
        bool button4 = false;
        bool button5 = false;
    };
    /// Window pixels from the top-left, as ImGui reports them, plus the
    /// window height - converted here rather than by the caller, so the
    /// tree's coordinate space has one entrance.
    void dispatchMouse(float x, float y, float screenH, MouseButtons buttons);

    /// The right button went down with no frame holding the mouse: whether
    /// the cursor let something go for it, in which case the press is spent
    /// and nothing else hears it (0x0051fa50, ahead of every frame and of the
    /// world).
    [[nodiscard]] bool rightPressPutsCursorDown();

    /// A left click into the world with something on the cursor (0x004f7880):
    /// true when that was all the click did. `onObject`: it is on a unit or
    /// an object.
    [[nodiscard]] bool worldLeftClickTakenByCursor(bool onObject);

    /// A left click into the world on `guid` with an item or the player's
    /// money on the cursor (0x005274f0): a trade with that player asked for,
    /// or an item put on the open one. The click still goes on to the unit.
    void worldClickDropsCursorOnPlayer(uint64_t guid);

    /// Whether the interface is holding a press: a button went down on a frame
    /// and has not come up, or a frame is being dragged or moved.
    ///
    /// This is the capture test, and the caller is expected to keep feeding the
    /// mouse while it answers true even when the cursor has wandered somewhere
    /// this client's own interface would otherwise claim. dispatchMouse is the
    /// only thing that advances any of the state above - the release path, and
    /// with it OnDragStop and OnReceiveDrag, runs nowhere else. Stopping the
    /// dispatch part way through a drag therefore does not pause it, it strands
    /// it: the button is still down as far as the tree is concerned, the drag
    /// never ends, and the drop lands wherever the cursor happens to be when
    /// the mouse is finally heard from again.
    [[nodiscard]] bool holdsMousePress() const;

    /// Take the cursor away from the interface: whatever it was over is told
    /// OnLeave and nothing is left highlighted.
    ///
    /// For when the mouse has gone somewhere this client's own interface claims
    /// and dispatchMouse is not going to run. Hover is only ever changed in
    /// there, so without this a frame the cursor merely slid off keeps its
    /// highlight and its tooltip for as long as the cursor stays away - the
    /// tree's last word on the subject is that the cursor is still on it.
    void releaseMouseHover();

    /// The wheel, to the frame under the cursor that asked for it.
    ///
    /// Returns true when a frame took it, so the caller knows not to also zoom
    /// the camera - scrolling a quest log and pulling the camera in at the same
    /// time is what happens otherwise. delta is WoW's: positive is up.
    bool dispatchMouseWheel(float x, float y, float delta);

    /// How many notches a unit of wheel travel is worth in the interface's
    /// scrolling windows. 1 is a notch per click of a wheel; a trackpad's many
    /// small deltas add up to the same. The Interface page's scroll speed.
    void setWheelSensitivity(float notchesPerUnit) {
        wheelSensitivity_ = notchesPerUnit > 0.0f ? notchesPerUnit : 1.0f;
    }

    /// Tells a scroll frame when the room its child has to move changed.
    ///
    /// A scroll bar sizes and enables itself from OnScrollRangeChanged, so a
    /// range that becomes true without being announced leaves the bar disabled
    /// beside a frame that can scroll perfectly well. The change is noticed
    /// here, once a frame, because it follows from layout rather than from
    /// anything the interface called.
    void updateScrollRanges();

    /// Fires OnShow and OnHide for anything that appeared or went away.
    ///
    /// FrameXML declares 295 OnShow handlers and 189 OnHide, and they are
    /// where a panel fills itself in: QuestLog_OnShow is what puts quests in
    /// the quest log. None of them had ever run, so every panel opened with
    /// whatever it was built with and nothing since.
    ///
    /// Noticed after layout rather than fired from Show, because hiding a
    /// frame hides everything under it and none of those were told.
    void updateVisibility();
    /// A frame the interface has shown or hidden: the OnShow and OnHide of all
    /// that comes up or goes with it run now, as the client runs them inside
    /// Show() and Hide() (0x004918f0, 0x00491830).
    void frameShown(uint32_t id);
    /// A script of a frame's, without an argument.
    void runFrameScript(uint32_t wid, const char* script) { callFrameScript(wid, script); }
    void frameHidden(uint32_t id);

    /// OnSizeChanged of what has another size than it was told last.
    void updateSizeChanges();

    /// Says once, a little after loading, how many frames are listening for
    /// the events a unit frame lives on.
    ///
    /// A bar that never moves has two possible causes and they need opposite
    /// fixes: the event is not arriving, or nothing registered for it. This
    /// separates them without anyone having to ask for a trace first, because
    /// the question comes up every time and the answer is one number.
    void reportEventListenersOnce();

    /// Log what the interface itself can see, for the takeover check.
    void runInterfaceProbe();

private:
    bool eventListenersReported_ = false;
    int  eventReportFrames_ = 0;
    /// The one dispatch both fireEvent and fireEventValues go through:
    /// `pushArgs` puts `nargs` arguments after the event's name.
    void fireEventWith(const std::string& eventName, int nargs,
                       const std::function<void(lua_State*)>& pushArgs, const std::string& traceArg);
public:

    /// Typed text, one UTF-8 chunk as the platform reports it.
    void dispatchText(const char* utf8);
    /// A key that is not text: backspace, the arrows, enter, escape.
    /// Shift extends the selection with the caret keys.
    void dispatchKey(int sdlKeycode, bool ctrlHeld, bool shiftHeld = false);
    /// The caret of an edit box to where a press at (x, y), in the tree's units, is in its
    /// text, its selection gone (0x00967cd0, 0x00964790); and as the press is held and the
    /// pointer moves, what is between the press and there selected (0x00965660).
    void pressInEditBox(uint32_t wid, float x, float y);
    void dragInEditBox(float x, float y);
    /// A key for a frame rather than an edit box. Returns true when a frame
    /// took it, so the caller knows not to also treat it as a movement key or
    /// a binding - which is the whole reason a dialog can be typed into. A
    /// repeat is the frame's that holds the key and runs nothing.
    bool dispatchFrameKey(int sdlKeycode, bool down, bool repeat = false);
    /// A shift, control or alt key that reached the world frame - no edit box
    /// and no keyboard frame took it (0x004f6ae0 / 0x004f6b70: keys 0-5,
    /// MODIFIER_STATE_CHANGED with 1 / 0). Its release says 0 only when the
    /// press was the world frame's (0x00494490). Not a modifier: nothing.
    void worldFrameModifierKey(int sdlKeycode, bool down);
    /// 'LSHIFT' .. 'RALT' for the six modifier keys (0x004f5fb0), else null.
    [[nodiscard]] static const char* modifierKeyName(int sdlKeycode);

    /// A typed character, for a frame that asked for the keyboard and is not an
    /// edit box. OnChar is where a dialog reads digits: StackSplitFrame's own
    /// OnKeyDown deliberately ignores them and its OnChar is what builds the
    /// number up, so without this a stack could only be split with the arrows.
    void dispatchFrameChar(const char* utf8);

    /// Run whatever FrameXML has bound to this key, if anything. True if a
    /// binding ran.
    ///
    /// The interface ships 273 binding scripts and, until this existed, no key
    /// press could reach any of them: keys went to a focused edit box or to a
    /// frame listening for them, and nowhere else. The caller must not offer a
    /// key this client answers itself - see KeybindingManager::answersKey -
    /// because most bindings toggle something and two answers to one press
    /// cancel out.
    ///
    /// A held key's auto-repeat runs nothing again - the press ran the binding
    /// once - but is still claimed when the key holds a binding, so it reaches
    /// nothing further either.
    /// Key codes for the mouse's side buttons, outside SDL's keycode range,
    /// so a binding to BUTTON4 / BUTTON5 goes through the same dispatch as a
    /// key (wowKeyName names them).
    static constexpr int kBindingKeyButton3 = 0x7F000003;
    static constexpr int kBindingKeyButton4 = 0x7F000004;
    static constexpr int kBindingKeyButton5 = 0x7F000005;
    bool dispatchBindingKey(int sdlKeycode, bool shift, bool ctrl, bool alt,
                            bool down, bool repeat = false);

    /// The command this key holds, or empty. Whether the client would run it is
    /// a separate question - see clientActsOnBinding - and keeping the two
    /// apart is what lets a declined key be told from an unbound one.
    std::string bindingCommandFor(int sdlKeycode, bool shift, bool ctrl,
                                  bool alt, std::string* matched = nullptr);
    /// The command a key holds, by WoW's name for it - "SHIFT-1", "PAD3" - or
    /// empty.
    std::string bindingCommandForKey(const std::string& key, std::string* matched = nullptr);
    /// A turn of the wheel, by its binding name: pressed and let go. False
    /// where nothing, or the camera's zoom, is bound to it.
    bool dispatchWheelBinding(bool up, bool shift, bool ctrl, bool alt);

    /// A controller button, by its binding name.
    ///
    /// Given to the key binding panel while it is waiting for a key, which is
    /// the only way a button can be bound: the panel learns keys from
    /// OnKeyDown. Otherwise looked up as a binding - run here when the
    /// interface performs the command, handed back when the client does.
    struct PadKeyOutcome {
        bool taken = false;   ///< the panel captured it, or a binding script ran
        std::string command;  ///< a command the client performs itself, else empty
    };
    PadKeyOutcome dispatchPadKey(const char* padKey);
    /// Whether an edit box currently has focus, so the client knows not to
    /// treat the same keystrokes as movement.
    ///
    /// A true answer sends the keystroke to the interface and nowhere else, so
    /// a stale one costs the player every key they press. The box that holds
    /// focus has to still be on screen: hiding one now releases it, and this
    /// asks as well, because a box can leave without ever being hidden - a
    /// panel destroyed with focus inside it, or one that went invisible
    /// through a parent before the frame that would have noticed ran.
    [[nodiscard]] bool editBoxHasFocus() const;
    /// Whether a frame takes the characters typed, with its OnChar.
    [[nodiscard]] bool frameListensForChars() { return topKeyboardFrame("OnChar") != 0; }
    /// Whether it leaves the arrow keys to the game (ignoreArrows, without
    /// Alt), and whether a key is one of them (0x00967760).
    [[nodiscard]] bool editBoxLeavesArrows(bool altHeld) const;
    [[nodiscard]] bool keyIsTheGames(int sdlKeycode, uint16_t mods) const;
    void setEditFocus(uint32_t wid);
    /// The edit box taking keystrokes, or zero (GetCurrentKeyBoardFocus).
    [[nodiscard]] uint32_t editFocus() const { return focusedWid_; }

    /// The globals Blizzard's scripts registered with RegisterForSave (0) and
    /// RegisterForSavePerCharacter (1) - the client's two lists at 0x00bd0a78,
    /// written to the account's and the character's SavedVariables.lua and
    /// emptied as they are (0x00527130).
    std::vector<std::string>& registeredForSave(bool perCharacter) {
        return registeredForSave_[perCharacter ? 1 : 0];
    }

    // SavedVariables: load globals from file, save globals to file
    bool loadSavedVariables(const std::string& path);
    bool saveSavedVariables(const std::string& path, const std::vector<std::string>& varNames);

    // Store addon info in registry for GetAddOnInfo/GetNumAddOns
    /// The addons there are: the first `listed` by their index too, the rest by name alone.
    void setAddonList(const std::vector<TocFile>& addons, size_t listed);

    /// The widget tree CreateFrame and CreateTexture build into. Owned here so
    /// its lifetime matches the Lua state that holds handles into it.
    ui::WidgetTree& widgets() { return widgets_; }
    /// The world mouseover changed (0x0051f790): the old one's tooltip
    /// fades, and a unit's, a game object's or a corpse's is shown.
    enum class MouseoverKind { None, Unit, GameObject, Corpse };
    void worldMouseoverChanged(uint64_t oldGuid, uint64_t newGuid, MouseoverKind kind);
    /// Each frame with the mouseover unchanged: a corpse whose owner's name,
    /// or a unit whose own name, was not yet known gets its tooltip once the
    /// name arrives (T597 for the unit).
    void retryCorpseTooltip(uint64_t mouseover);
    /// The unit a protected frame under the pointer stands for, made the
    /// mouseover as a unit in the world would be (0x004fa040): the frame's
    /// SecureButton_GetModifiedUnit, run secure and kept only if it stayed
    /// secure. Zero when the pointer is not on a protected frame or the
    /// frame names no unit that exists.
    uint64_t protectedFocusUnitGuid();
    /// The minimap's hover (0x0057c720): GameTooltip at the cursor against
    /// Minimap with the text, or hidden where the text is empty.
    void showMinimapTooltip(const std::string& text);

    lua_State* getState() { return L_; }
    /// A global string of the interface's - GlobalStrings.lua's, which is
    /// where the client's FrameScript_GetText (0x00819d40) looks its text
    /// up. Empty when there is no such string or no interface.
    [[nodiscard]] std::string globalText(const char* name) const;
    [[nodiscard]] bool isInitialized() const { return L_ != nullptr; }
    /// Counts the states this engine has made: a reload makes a new one, so
    /// what was read out of the last (a globalText, say) can be told stale.
    [[nodiscard]] uint32_t stateGeneration() const { return stateGeneration_; }

    /// Abort a chunk that runs longer than this many milliseconds, naming the
    /// Lua source and line it was on. Zero disables it.
    ///
    /// A runaway script otherwise freezes the client outright - the load runs
    /// on the main thread, so the window stops responding and the server drops
    /// the connection for want of a heartbeat. A C++ backtrace only says which
    /// binding it was inside; this says which line of Lua kept calling it.
    void setChunkTimeoutMs(unsigned long long ms) { chunkTimeoutMs_ = ms; }

    // Optional callback for Lua errors (displayed as UI errors to the player)
    /// Open this client's own settings window.
    ///
    /// The micro menu's game-menu button calls ToggleGameMenu, and the frame
    /// that answers it is suppressed - so the button did nothing at all. This
    /// client has settings of its own and that is what the button should
    /// reach, which is a decision about which interface owns the panel rather
    /// than a gap in the other one.
    using OpenSettingsCallback = std::function<void()>;
    void setOpenSettingsCallback(OpenSettingsCallback cb) {
        openSettingsCallback_ = std::move(cb);
    }
    [[nodiscard]] const OpenSettingsCallback& openSettingsCallbackRef() const {
        return openSettingsCallback_;
    }

    using LuaErrorCallback = std::function<void(const std::string&)>;
    void setLuaErrorCallback(LuaErrorCallback cb) { luaErrorCallback_ = std::move(cb); }

    /// Record a Lua error and keep it where a player can find it afterwards.
    ///
    /// Errors have always gone to the log with a traceback, and the log has to
    /// be captured to be read - which means asking someone to re-run the game
    /// down a pipe to answer "why does this panel do nothing". They go to
    /// ~/.wowee/lua_errors.txt as well now, deduplicated with a count, beside
    /// the missing-API report that is written the same way and for the same
    /// reason.
    void noteLuaError(const std::string& message);
    void writeLuaErrorReport() const;

    /// An item's lock taken over without an announcement - the cursor's
    /// lock becoming a move's that waits for the realm (0x006df890) - so the
    /// next look at the locks (noteItemLocks) does not report it as new.
    void adoptItemLock(uint64_t guid);

private:
    lua_State* L_ = nullptr;
    uint32_t stateGeneration_ = 0;
    ui::WidgetTree widgets_;
    uint64_t corpseTooltipWaiting_ = 0;
    uint64_t unitTooltipWaiting_ = 0;
    game::GameHandler* gameHandler_ = nullptr;
    LuaServices luaServices_;
    LuaErrorCallback luaErrorCallback_;
    /// Distinct Lua errors this session and how often each fired. A handler
    /// that raises on every frame is one entry, not forty thousand.
    std::map<std::string, uint64_t> luaErrors_;
    OpenSettingsCallback openSettingsCallback_;
    /// How many events are being dispatched inside one another right now.
    /// Guards against two handlers triggering each other without end.
    int eventDepth_ = 0;
    /// The action bars' 144 usability answers rewritten (0x005aa470), and
    /// ACTIONBAR_UPDATE_USABLE raised when one moved; only in the world.
    void rewriteActionUsability();
    /// One element: `body`, from `offset` on of what the emitter wrote, behind `before`. The
    /// scripts in it that do not compile are reported and left unset.
    bool executeElement(const std::string& before, const std::string& body, const std::string& name,
                        std::size_t offset, const std::vector<ui::EmitResult::Script>& scripts);
    /// The error on top of the stack, reported and popped.
    void reportChunkError();
    std::string lastError_;
    unsigned long long chunkTimeoutMs_ = 0;

    /// Runs a bootstrap Lua chunk and says so when it fails.
    ///
    /// Seventeen of these ran with their result thrown away, so a syntax error
    /// in any one silently removed every method that chunk defined - and the
    /// only symptom was a method quietly answering as though unimplemented.
    void bootstrap(const char* code);

    /// ITEM_LOCK_CHANGED for each item put into a window or taken out of it since
    /// the last look (0x00706fe0, 0x00707020).
    void noteItemLocks();
    std::vector<uint64_t> lockedItems_;

    /// The frame a typed key belongs to: the topmost with one of these scripts
    /// (ui::topKeyboardFrame) - see dispatchFrameKey. 0 for none.
    [[nodiscard]] uint32_t topKeyboardFrame(const char* script, const char* orScript = nullptr);
    /// The frame that took each key now down (0x004943c0, CSimpleTop +0x80).
    std::unordered_map<int, uint32_t> frameKeysHeld_;
    /// The modifier keys whose press the world frame took (one bit each).
    uint8_t worldModifiersHeld_ = 0;
    /// Runs a binding command's script. False when it has none, or it failed.
    bool runBindingScript(const std::string& command, bool down);

    void callFrameScript(uint32_t wid, const char* script, const char* arg = nullptr);
    /// A click of a button (0x0096fd70; a check button's 0x009623c0 turns it
    /// over first): PreClick, OnClick and PostClick, with the mouse button and
    /// whether it is the press - none where the button is disabled or in a
    /// click already.
public:
    void clickButton(uint32_t wid, const char* button, bool down);
    /// A CLICK binding's key on a button, down and up (0x00563150), and
    /// whether the button is registered for that.
    void pressByBinding(uint32_t wid, const char* button, bool down, bool takes);
    /// A frame made, and one that has handlers about to be built and built,
    /// its OnLoad run (0x00490410): what is made in view is shown, and its
    /// OnShow runs once it is built. The frames the interface is loaded with
    /// are told by updateVisibility, once it is all there.
    void frameMade(uint32_t wid) { widgets_.noteMade(wid); }
    void frameLoading(uint32_t wid);
    void frameBuilt(uint32_t wid);
    /// A key pressed with no edit box to have it: the box in view, the topmost
    /// one, that takes the keyboard by itself (0x009658d0).
    void takeKeyboard();
    /// A frame whose attributes anybody may change until the next update.
    void noteAttributesAllowed(uint32_t wid);
    /// GameTooltip is to be filled anew, with the next update, where it shows
    /// the unit (0x00512ab0).
    void unitTooltipChanged(uint64_t guid) { changedTooltipUnits_.insert(guid); }
    /// An edit box made.
    void noteEditBox(uint32_t wid) { editBoxes_.push_back(wid); }
private:
    void refreshUnitTooltip();
    /// A multi-line edit box takes the height of its text.
    void fitEditBox(uint32_t wid);
    std::string addonName_;   ///< whose files run, and its table in the registry
    int addonTable_ = -2;
    std::set<uint64_t> changedTooltipUnits_;
    std::vector<uint32_t> editBoxes_;
    std::vector<uint32_t> attributesAllowed_;
    bool toldOnce_ = false;
    /// Whether a button is registered for the press, or the release, of a
    /// mouse button: the left one's release where nothing is.
    bool frameTakesClick(uint32_t wid, const char* button, bool down);
    /// A button let go: its click while it is pushed, where it takes that, or
    /// its double click in place of one, and it is not pushed any more
    /// (0x0096fb60).
    void releaseButton(uint32_t wid, const char* button, bool takes);
    void tellVisibility(uint32_t id, bool up, bool shown = true);
    /// The same, with a number. A handler that compares its argument against
    /// zero cannot be handed a numeric string.
    void callFrameScriptNumber(uint32_t wid, const char* script, double arg);
    void callFrameScript4Numbers(uint32_t wid, const char* script,
                                 double a, double b, double c, double d);
    /// Announce where the caret is, which is what sets cursorOffset on the
    /// interface's scrolling edit boxes.
    void fireCursorChanged(uint32_t wid);
    /// An edit box's text changed: the caret first and then
    /// OnTextChanged(userInput), as 0x00967020 tells both.
    void fireTextChanged(uint32_t wid, bool userInput);
    ui::TextChanges textChanges_;
    /// OnEnter and OnLeave: whether the mouse moved (00480000.c 12120).
    void callFrameScriptMotion(uint32_t wid, const char* script, bool motion);
    /// OnHyperlinkEnter and OnHyperlinkLeave: the link and its text.
    void callFrameScript2(uint32_t wid, const char* script, const char* a, const char* b);
    void callFrameScriptNumbers(uint32_t wid, const char* script, double a, double b);
    /// Three string arguments, which OnHyperlinkClick takes: the link, its
    /// text, and the mouse button.
    void callFrameScript3(uint32_t wid, const char* script, const char* a,
                          const char* b, const char* c);
    /// Whether a frame declares a script. Used to find which ancestor of a
    /// clicked link actually wants to hear about it.
    bool frameHasScript(uint32_t wid, const char* script);
    /// OnColorSelect, whose three arguments the handler names r, g and b.
    void callFrameScriptColor(uint32_t wid, const char* script, const float rgb[3]);

    /// Push a frame's script and its self argument, ready for the arguments.
    ///
    /// Answers the traceback handler's stack index, or 0 when there is nothing
    /// to call - in which case the stack is already back where it started. On
    /// success the stack holds five values and the caller must finish with
    /// finishFrameScript, whatever it pushes in between.
    int beginFrameScript(uint32_t wid, const char* script);

    /// Call what beginFrameScript set up, report a failure, and unwind.
    ///
    /// `nargs` counts self. The unwind is four, not three - the traceback
    /// handler is still below the call - and getting that number wrong is a
    /// stack leak that shows up somewhere else entirely, which is why the five
    /// callers no longer each hold their own copy of it.
    void finishFrameScript(uint32_t wid, const char* script, int handlerIdx, int nargs);
    /// Which part of a colour picker the held mouse button is dragging: the
    /// wheel, the value bar, or nothing. Decided on the press and kept for the
    /// whole drag, so sliding from one onto the other does not switch which is
    /// being moved.
    uint32_t pickerPart_ = 0;
    /// The edit box a held press selects in, 0 for none.
    uint32_t editDragWid_ = 0;
    bool frameAcceptsClick(uint32_t wid, const char* button);
    /// The nearest frame at or above `wid` registered for this button, or `wid`
    /// itself when none is. A click lands on the topmost frame taking the
    /// mouse, which is not always the one meant to answer it.
    /// The frame at or above this one that takes a drop, or zero.
    uint32_t dropOwnerOf(uint32_t wid);
    uint32_t clickOwnerOf(uint32_t wid, const char* button);
    /// The frame a press of button `index` on `wid` drags: the nearest at or
    /// above it registered for a drag on that button, or zero. A slider or an
    /// edit box on the way ends the walk with zero (`stopped` says so): the
    /// press is theirs.
    uint32_t dragOwnerOf(uint32_t wid, int index, bool* stopped = nullptr);

    /// Whether the last dispatched mouse position landed on any FrameXML
    /// widget. Dropping a carried item on the world rather than on a frame is
    /// how an item is destroyed, so the caller has to be able to tell the two
    /// apart - and only the widget tree knows.
public:
    [[nodiscard]] bool mouseOverFrameXml() const { return lastMouseHit_ != 0; }
    /// A pointer less steady than a mouse - a headset's controller - wants a
    /// press to travel further before it is a drag, and a second click more
    /// time to be a double. The defaults are WoW's (4 units, 0.3 s).
    void setPointerTolerance(float dragThreshold, double doubleClickSeconds) {
        dragThreshold_ = dragThreshold;
        doubleClickSeconds_ = doubleClickSeconds;
    }
    /// Whether a left press at this point, in window pixels from the top-left
    /// against the last dispatch's window height, lands on a frame that would
    /// be dragged by it (dragOwnerOf of the frame the press goes to).
    [[nodiscard]] bool pointTakesLeftDrag(float x, float y);
    /// The next left press drags from the first dispatch it is held in, with
    /// no travel asked of it - a touch held still and then moved (see
    /// ui::frameXmlArmDrag). Spent by that press: by its drag, or by its
    /// release if it was no drag after all.
    void armLeftDrag() { leftDragArmed_ = true; }
    [[nodiscard]] bool leftDragArmed() const { return leftDragArmed_; }
private:
    bool leftDragArmed_ = false;
    uint32_t lastMouseHit_ = 0;
    /// Where the cursor last was, in interface units. Static so a widget
    /// method can reach it without a handle on the engine.
    static inline float sLastMouseX_ = 0.0f;
    static inline float sLastMouseY_ = 0.0f;
    /// The window height the last dispatch was measured against, kept so a
    /// point can be put into tree space between dispatches.
    static inline float sLastScreenH_ = 0.0f;
public:
    static float lastMouseX() { return sLastMouseX_; }
    static float lastMouseY() { return sLastMouseY_; }

    /// Names an unloaded load-on-demand addon will define, which must read as
    /// absent until it does. FrameXML decides whether to load a panel by asking
    /// for it - `if ( not AchievementFrame ) then AchievementFrame_LoadUI()` -
    /// and the missing-API fallback answering those with a truthy no-op makes
    /// every one of those guards read as "already loaded".
    void declareDeferredGlobals(const std::vector<std::string>& names);
private:

    uint32_t hoverWid_ = 0;
    /// The link under the mouse: the frame that hears of it, the link and its text.
    struct HoverLink {
        uint32_t owner = 0;
        std::string link, text;
        friend bool operator==(const HoverLink&, const HoverLink&) = default;
    };
    HoverLink hoverLink_;
    /// The link at a place, if it is what the mouse is on there, and the frame that
    /// has one of the scripts of it.
    [[nodiscard]] HoverLink linkUnder(float x, float y, uint32_t hit, const char* script, const char* orScript = nullptr);
    /// How long after a click a second one is a double click: 300 ms
    /// (0x0096fb60), unless setPointerTolerance says otherwise.
    double   doubleClickSeconds_ = 0.3;
    /// How far a press travels before it is a drag, in interface units: 4,
    /// as WoW draws the line, unless setPointerTolerance says otherwise.
    float    dragThreshold_ = 4.0f;

    /// The edit box taking keystrokes, or zero. One at a time, which is
    /// what focus means.
    uint32_t focusedWid_ = 0;
    std::array<std::vector<std::string>, 2> registeredForSave_;
    /// Keys held down on a SPELL, ITEM, MACRO or CLICK binding, or on one
    /// whose script runs on the release too (runOnUp), by key code,
    /// with the command they were pressed on. The release is that binding's
    /// whatever the modifiers are by then, as 0x004f6b70 keeps the modifiers a
    /// key went down with for its release.
    std::unordered_map<int, std::string> heldDirectBindings_;
    /// Whether letting go of a key on the command does anything.
    bool actsOnRelease(const std::string& command);
    /// The command the key itself holds, no modifier left off.
    std::string bindingCommandForExactKey(const std::string& key);
    /// Per button, because a press and its release belong together: sliding off
    /// a button between them is how a player changes their mind, and holding
    /// one button while clicking another must not confuse the first.
    static constexpr int kMouseButtons = 5;
    uint32_t pressedWid_[kMouseButtons] = {};
    bool buttonDown_[kMouseButtons] = {};
    ui::WorldPresses<kMouseButtons> worldPresses_;
    /// Where each button went down, so a drag can be told from a click by how
    /// far the cursor has travelled since. Without a threshold every click is a
    /// one-pixel drag and nothing would ever reach OnClick.
    float pressX_[kMouseButtons] = {};
    float pressY_[kMouseButtons] = {};
    /// The frame whose OnDragStart has run and not yet been stopped, and the
    /// button that started it. The frame is not always the one the press landed
    /// on - a drag belongs to the nearest ancestor registered for it - so the
    /// release is matched by button rather than by frame.
    /// Rate limit for the no-drag-owner line, which would otherwise be said
    /// on every frame the button is held.
    double lastNoDragOwnerSaid_ = 0.0;
    uint32_t draggingWid_ = 0;
    int draggingButton_ = -1;
    /// Last cursor position, which is what a moving frame is moved by.
    float cursorX_ = 0.0f, cursorY_ = 0.0f;
    bool haveCursor_ = false;

    /// Make unknown globals answer with a no-op instead of erroring, so a large
    /// body of Lua can be brought up and the names it actually needs collected
    /// from a run. Installed unconditionally, at the end of initialize().
    void installMissingApiFallback();
    /// Log the names collected, once, at shutdown.
    void reportMissingApi() const;



    void registerCoreAPI();
    void registerEventAPI();

private:
    // The wheel, gathered into whole notches; see dispatchMouseWheel.
    float wheelSensitivity_ = 1.0f;
    float wheelCarry_ = 0.0f;
    // The scroll bar a wheel frame's notches were seen to move, and how far
    // one notch moved it - signed, so it carries which way is up.
    struct WheelBinding { uint32_t slider = 0; float perNotch = 0.0f; };
    std::unordered_map<uint32_t, WheelBinding> wheelBindings_;
    // The scroll bar easing toward where the wheel sent it. lastSet is the
    // value this last gave it, so a move from anywhere else is noticed.
    struct WheelGlide { uint32_t slider = 0; float target = 0.0f; float lastSet = 0.0f; };
    WheelGlide wheelGlide_;
    bool glideWheel(uint32_t wheelFrame, float notches);
    void advanceWheelGlide(float elapsed);
    void setSliderValue(uint32_t wid, float value);

    static bool uiSoundsSuppressed_;
};

} // namespace wowee::addons
