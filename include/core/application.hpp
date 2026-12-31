#pragma once

#include "rendering/pointer_pick.hpp"
#include "rendering/player_animation_seen.hpp"
#include "rendering/memory_growth.hpp"
#include "core/window.hpp"
#include "game/opcodes.hpp"
#include <chrono>
#include "core/gamepad.hpp"
#include "ui/portrait_claims.hpp"
#include "ui/unit_portrait.hpp"
#include "ui/client_ui_press.hpp"

namespace wowee::rendering { class ModelFrameView; }
#include "ui/widget_renderer.hpp"
#include "core/input.hpp"
#include "core/entity_spawner.hpp"
#include "core/appearance_composer.hpp"
#include "core/world_loader.hpp"
#include "game/car_ride.hpp"
#include "game/character.hpp"
#include "game/game_services.hpp"
#include "pipeline/asset_inventory.hpp"
#include "core/data_prompt.hpp"
#include "core/update_check.hpp"
#include "rendering/device_recovery.hpp"
#include "pipeline/blp_loader.hpp"
#include "core/platform.hpp"
#ifndef WOWEE_MOBILE
#include "mcp/options.hpp"
#endif
#include <functional>
#include <memory>
#include <map>
#include <string>
#include <vector>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <array>
#include <optional>
#include <future>
#include <mutex>
#include <thread>
#include <atomic>

namespace wowee {

// Forward declarations
namespace rendering { class Renderer; class VkContext; class LoadingScreen; }
namespace rendering::upper_body { struct Unit; }
namespace game { class Unit; }
namespace ui { class UIManager; class MapWindow; }
namespace auth { class AuthHandler; }
namespace game { class GameHandler; class World; class ExpansionRegistry; struct ExpansionProfile; struct GameHandlerTestAccess; }
namespace pipeline { class AssetManager; class DBCLayout; struct M2Model; struct WMOModel; }
namespace audio { class AudioCoordinator; }
namespace addons { class AddonManager; }
namespace mcp { class Server; }

namespace core {

// Handler forward declarations
class NPCInteractionCallbackHandler;
class AudioCallbackHandler;
class CinematicPlayer;
class EntitySpawnCallbackHandler;
class AnimationCallbackHandler;
class TransportCallbackHandler;
class WorldEntryCallbackHandler;
class UIScreenCallbackHandler;

enum class AppState {
    AUTHENTICATION,
    REALM_SELECTION,
    CHARACTER_CREATION,
    CHARACTER_SELECTION,
    IN_GAME,
    DISCONNECTED,
    /// Nothing extracted yet, so the asset builder is shown instead of a
    /// login nobody can get through. Last rather than first because the log
    /// prints these by number, and inserting one renumbers every old line.
    FIRST_RUN,
    /// No game data and no asset builder in this build (iOS, Android): where
    /// the data has to go, a way to choose another folder where there is a
    /// picker, or a streaming server (ui/data_folder_screen).
    DATA_FOLDER
};

class Application {
    friend class WorldLoader;
    /// tests/game_replay.hpp: installs the expansion registry the game code
    /// asks which protocol it is speaking.
    friend struct game::GameHandlerTestAccess;

public:
    Application();
    ~Application();

    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    bool initialize();
    void run();
    void shutdown();

    /// Tells the interface what the connected pad calls its own buttons, so
    /// the Key Bindings panel reads Square rather than PAD3. Once per pad.
    void namePadKeysForInterface();

    /// Tell the stall watchdog we are alive. Call from long synchronous work that
    /// keeps presenting frames itself (e.g. the world load) so it is not mistaken
    /// for a hung main loop.
    void beatWatchdog();
    /// From the same long work behind the loading screen: the MCP server's
    /// calls that answer then (`state`), with the screen's status line and
    /// progress (null / below 0 keep the last). Nothing without --mcp.
    void pumpMcpWhileLoading(const char* status = nullptr, float progress = -1.0f);
    /// Once per SDL_EVENT_LOW_MEMORY (Renderer::noteSystemLowMemory): the
    /// asset file cache, the Lua garbage (a full collect) and the decoded
    /// sounds go - all of it read again when next needed. Each main-loop frame
    /// and from the world load's own loops, whose frames never reach
    /// Renderer::update. Not from inside a read (the stream pump).
    void releaseMemoryForSystem();
    /// Incremental Lua garbage-collector steps (LUA_GCSTEP) until `until`, for
    /// time the main thread would otherwise sleep away behind the loading
    /// screen. Returns 1 when a collection cycle ended (it stops there), else
    /// 0. Nothing without an interface state.
    int stepLuaGarbageUntil(std::chrono::steady_clock::time_point until);

    // State management
    [[nodiscard]] AppState getState() const { return state; }
    void setState(AppState newState);
    /// The world connection dropped: tear the world down and say so.
    void handleWorldDisconnect();

    // Accessors
    Window* getWindow() { return window.get(); }
    /// The world map on a window of its own, for a second monitor. Null until
    /// the setting first opens it; see updateMapWindow.
    ui::MapWindow* getMapWindow() { return mapWindow_.get(); }
    rendering::Renderer* getRenderer() { return renderer.get(); }
    ui::UIManager* getUIManager() { return uiManager.get(); }
    auth::AuthHandler* getAuthHandler() { return authHandler.get(); }
    game::GameHandler* getGameHandler() { return gameHandler.get(); }
    game::World* getWorld() { return world.get(); }
    pipeline::AssetManager* getAssetManager() { return assetManager.get(); }
    addons::AddonManager* getAddonManager() { return addonManager_.get(); }
    game::ExpansionRegistry* getExpansionRegistry() { return expansionRegistry_.get(); }

    /// What assets were found at startup. Taken once, because it walks the
    /// override tree and no screen should do that while it is being drawn.
    const pipeline::AssetInventory& getAssetInventory() const { return assetInventory_; }
    core::DataPrompt getDataPrompt() const { return dataPrompt_; }

    /// The streaming server kept on the data screen, started now rather than
    /// at the next start ("Use this server"): the server is asked on a thread
    /// of its own, then the archives are opened and the login screen follows
    /// - or getStreamError() says why not. False when this run has opened
    /// game data already; only a restart can change what it reads then.
    bool startStreamingNow();
    enum class StreamStart { Idle, Connecting, Loading };
    StreamStart getStreamStart() const;
    /// Why the last streaming start failed (at startup or from the data
    /// screen); empty when it did not, or none was tried.
    const std::string& getStreamError() const { return streamError_; }
    /// Whether GitHub has a newer release than this build, asked once at
    /// startup. The login screen reads it; nothing else needs to.
    const UpdateCheck& getUpdateCheck() const { return updateCheck_; }
    pipeline::DBCLayout* getDBCLayout() { return dbcLayout_.get(); }
    bool setAssetExpansionOverride(const std::string& id);
    [[nodiscard]] const std::string& getAssetExpansionOverride() const { return assetExpansionOverrideId_; }
    void reloadExpansionData();
    /// The opcode table, update fields, packet parsers and DBC layouts a
    /// protocol profile brings with it. Loaded at startup and on every
    /// expansion change, which used to be two copies.
    void loadExpansionTables(const game::ExpansionProfile& profile); // Reload DBC layouts, opcodes, etc. after expansion change

    // Singleton access
    static Application& getInstance() { return *instance; }

#ifndef WOWEE_MOBILE
    /// --mcp and what goes with it, before run().
    void setMcpOptions(const mcp::Options& options) { mcpOptions_ = options; }
#endif



    // Logout to login screen
    void logoutToLogin();
    /// Out of the world to the character selection, the connection to the world
    /// kept ("charselect").
    void logoutToCharacterSelection();

    // Render bounds lookup (for click targeting / selection) - delegates to EntitySpawner
    bool getRenderBoundsForGuid(uint64_t guid, glm::vec3& outCenter, float& outRadius) const;
    bool getGameObjectPickBounds(uint64_t guid, glm::vec3& outCenter, float& outRadius) const;
    [[nodiscard]] bool gameObjectDrawsNothing(uint64_t guid) const;
    /// EntitySpawner::pickBoundsOf.
    [[nodiscard]] rendering::pointer_pick::PickBounds pickBoundsOf(uint64_t guid, bool gameObject, glm::vec3& outCenter,
                                                                 float& outRadius) const;
    /// The game object a collision face belongs to, by the face's owner
    /// (collision::Facet::owner) and a place on it; 0 for the world's own.
    /// `building`: a map object's face, not a model's.
    [[nodiscard]] uint64_t gameObjectOfFace(bool building, uint32_t owner, const glm::vec3& at) const;
    /// A loading screen is drawn over the world: the entry's, until the world
    /// settles behind it, or a difficulty change's.
    [[nodiscard]] bool loadingScreenUp() const { return settleScreen_ || difficultyLoadingScreen_; }
    /// What held the character's keys in the last frame (T402: a ghost that
    /// neither moved nor turned): each gate by name, empty when none did.
    [[nodiscard]] const std::vector<std::string>& movementHolds() const { return movementHolds_; }
    /// The world is being loaded, or settles behind its loading screen.
    [[nodiscard]] bool worldComing() const;
    /// Where a world ray first meets the triangles a unit's model draws
    /// (CharacterRenderer::rayHitInstance); none for a unit without one.
    [[nodiscard]] rendering::pointer_pick::ObjectHit rayHitGameObject(uint64_t guid, const glm::vec3& origin,
                                                                      const glm::vec3& direction,
                                                                      float maxDistance) const;
    [[nodiscard]] std::optional<float> rayHitUnit(uint64_t guid, const glm::vec3& origin,
                                                  const glm::vec3& direction, float maxDistance) const;
    /// The game object highlight on the mouseover. Guid 0, or anything not a
    /// game object, takes it off whatever had it.
    void setHighlightedGameObject(uint64_t guid);
    bool getRenderPositionForGuid(uint64_t guid, glm::vec3& outPos) const;
    /// Where the client puts a unit's name (EntitySpawner::unitNamePosition).
    std::optional<glm::vec3> getUnitNamePosition(uint64_t guid) const;
    /// The height a unit's name is sized by (EntitySpawner::unitNameModelHeight).
    std::optional<float> getUnitNameModelHeight(uint64_t guid) const;
    /// Where the circle under a unit goes and its radius (EntitySpawner::selectionCircle).
    std::optional<std::pair<glm::vec3, float>> getSelectionCircle(uint64_t guid) const;
    /// A rider kept out of the world until its mount is drawn
    /// (EntitySpawner::isUnitHeldForMount): no name over it either.
    bool isUnitHeldForMount(uint64_t guid) const;

    // Character skin composite state - delegated to AppearanceComposer
    [[nodiscard]] const std::string& getBodySkinPath() const { return appearanceComposer_ ? appearanceComposer_->getBodySkinPath() : emptyString_; }
    [[nodiscard]] const std::vector<std::string>& getUnderwearPaths() const { return appearanceComposer_ ? appearanceComposer_->getUnderwearPaths() : emptyStringVec_; }
    [[nodiscard]] uint32_t getSkinTextureSlotIndex() const { return appearanceComposer_ ? appearanceComposer_->getSkinTextureSlotIndex() : 0; }
    [[nodiscard]] uint32_t getCloakTextureSlotIndex() const { return appearanceComposer_ ? appearanceComposer_->getCloakTextureSlotIndex() : 0; }
    [[nodiscard]] uint32_t getGryphonDisplayId() const { return entitySpawner_ ? entitySpawner_->getGryphonDisplayId() : 0; }
    [[nodiscard]] uint32_t getWyvernDisplayId() const { return entitySpawner_ ? entitySpawner_->getWyvernDisplayId() : 0; }

    // Entity spawner access
    EntitySpawner* getEntitySpawner() { return entitySpawner_.get(); }
    /// The memory's owners the renderer cannot see (the Lua state, the audio
    /// caches, the spawner's), for /mem and logMemory.
    [[nodiscard]] std::vector<rendering::MemoryEntry> memoryExtras(bool collectLuaFirst);
    /// What holds memory at a point of a map change, to the log: every owner
    /// of some size and how much it grew since the first and the last time at
    /// this point. With keepScreen, the renderer's owners are counted on a
    /// helper thread while keepScreen (a loading screen frame) runs every
    /// 50 ms on this one.
    void logMemory(const char* stage, const std::string& what, const std::function<void()>& keepScreen = {});

    // Appearance composer access
    AppearanceComposer* getAppearanceComposer() { return appearanceComposer_.get(); }

    // World loader access
    WorldLoader* getWorldLoader() { return worldLoader_.get(); }

    // Audio coordinator access
    audio::AudioCoordinator* getAudioCoordinator() { return audioCoordinator_.get(); }

private:
    void update(float deltaTime);

    /// Opens or closes the map window to match its setting, and builds its
    /// frame. After the game's own interface frame, before the frame is
    /// submitted: the window draws into the same frame.
    void updateMapWindow();

    /// One frame of being in the world - the largest arm of update()'s state
    /// switch. updateCheckpoint travels by reference because the caller's catch
    /// reports it: an exception here has to say where here was.
    void updateInGame(float deltaTime, const char*& updateCheckpoint);

    /// Everything the server says about how the player moves - speeds, rooting,
    /// gravity, feather fall, water walking - handed to the camera that owns it.
    void applyServerMovementState(float deltaTime);

    /// Keep render instances on top of what the server says. A model is placed
    /// once at spawn and would otherwise stay there while its target circle
    /// follows the entity, which reads as a ring sliding off a still NPC.
    void syncRenderInstancesToEntities(float deltaTime);
    /// What the client reads of the player's own unit for its upper body.
    rendering::upper_body::Unit playerAnimationState(const game::Unit& self) const;
    /// A text emote the player has just sent: its stand state, or its animation
    /// where the client plays it at once.
    void playTextEmoteLocally(uint32_t textEmoteId);
    /// The player's unit onto its instance, and its base animation asked
    /// again where what it reads has changed.
    void syncPlayerAnimation(const game::Unit& self);
    /// The player drawn as its display: its character while
    /// UNIT_FIELD_DISPLAYID is UNIT_FIELD_NATIVEDISPLAYID, else the model that
    /// display names - a form, a morph - swapped in and out as it changes.
    void syncPlayerDisplayModel(const game::Unit& self);
    /// The display the player's instance shows other than its character, 0
    /// for the character.
    uint32_t shownPlayerDisplay_ = 0;
    /// An event of the player's own movement, on its animation.
    void animatePlayerMovement(game::Opcode op, uint32_t flagsBefore, bool launchedBefore);
    /// The player's collision height (+0x854), mounted or not.
    [[nodiscard]] float playerCollisionHeight();
    /// MOVEMENTFLAG_FALLING_FAR: half a second off a ledge, or below where a
    /// jump began.
    [[nodiscard]] bool playerFallsFar() const;
    void render();
    enum class LeaveTo { Login, CharacterSelection };
    void leaveWorld(LeaveTo to);
    void performLeaveWorld(LeaveTo to);
    void processDeferredLeaveWorld();

    /// The camera controller's and the spell visual system's hooks into the
    /// session, and the game handler's into the world - what entering the
    /// world wires up (setState), and a world rebuilt after a lost device
    /// has to have wired again.
    void connectWorldHooks();
    /// Click-to-move's part of it: the camera's steer and cancel, and the
    /// ground under a place.
    void connectClickToMoveHooks();
    void connectSpellVisualHooks();
    /// Every portrait and model view the interface draws, let go of with
    /// their offscreen targets.
    void shutdownPortraits();

    /// VK_ERROR_DEVICE_LOST, seen by the main loop between frames: decides
    /// with deviceRecovery_ whether to rebuild now, wait for a window, or
    /// give up and end the run as it always did.
    void handleDeviceLoss(rendering::VkContext& vk);
    /// Tears down everything made on the lost device and builds it again on
    /// a new one - the context, the renderer, the interface's backend and
    /// textures - then loads the world again where the player stands, with
    /// the entities the session already knows. The connection and the game
    /// state are not touched. A rebuild that does not take is left for the
    /// main loop to try again (true); false when the device will not come
    /// back.
    bool recoverFromDeviceLoss();
    /// Out of memory in the world - std::bad_alloc out of an update or a
    /// frame, or an upload that could not be made (lastUploadFailure): back
    /// to the login screen with the reason on it, as a world entry that runs
    /// out does (WorldLoader::processPendingEntry). `midFrame` for one that
    /// left a frame half recorded, which is then given up (abandonFrame).
    /// False outside the world, where there is nothing to give back.
    bool leaveWorldOutOfMemory(const char* where, const char* what, bool midFrame);
    /// recoverFromDeviceLoss's first half: everything on the GPU but the
    /// context, in the order shutdown() lets go of it.
    void releaseGpuForDeviceRebuild();
    /// One time round the main loop while the device is lost: a quit acted
    /// on, the network session updated, nothing drawn or uploaded, and the
    /// rebuild tried when handleDeviceLoss says.
    void runWhileDeviceLost(rendering::VkContext& vk, float deltaTime);
    rendering::DeviceRecovery deviceRecovery_;
    /// Released by the first rebuild attempt and not yet rebuilt: the
    /// attempts after it go straight to the context.
    bool gpuReleasedForRebuild_ = false;
    std::chrono::steady_clock::time_point deviceRebuildStarted_{};

    /// Take the interface down, because the character it belongs to is leaving.
    ///
    /// The frames hold that character - their bags, their spells, their saved
    /// layout - and whoever logs in next must not find any of it still there.
    /// Beyond the data, the widget tree appends rather than replaces, so an
    /// interface left standing is one the next world entry builds a second
    /// copy on top of: every frame twice over, one sitting exactly on the
    /// other. Clearing addonsLoaded_ without this is what made a second login
    /// in one session come up doubled.
    void unloadInterface();
    /// What the interface hears as the world is taken out from under it, on
    /// logout, on quitting and on ReloadUI alike.
    void fireInterfaceLeaving();
    /// Right after a world entry's PLAYER_ENTERING_WORLD: both minimap levels
    /// from the CVars, then MINIMAP_UPDATE_ZOOM once.
    void takeMinimapZoomOnEntry();
    rendering::MemoryGrowth memoryGrowth_;
    /// Records how long one named stage of a frame took.
    ///
    /// The per-stage timings only ever spoke up above 50ms, which says which
    /// stage stalled and nothing about where a frame's time normally goes. On
    /// a phone the whole budget is 33ms, so every stage was silent and the
    /// client was slow for reasons nothing reported. This keeps a running
    /// average and worst case per stage and prints the breakdown periodically.
    void noteStageTime(const char* stage, float milliseconds);
    void reportStageTimes();

    struct StageStat {
        double totalMs = 0.0;
        float worstMs = 0.0f;
        int frames = 0;
    };
    /// WOWEE_FRAME_PROFILE. The breakdown below is reported at info, which the
    /// log a bug report arrives with does not carry - so the one measurement
    /// that answers "where does the frame go" was never in the logs it was
    /// built for. With the flag set it is reported at warning instead.
    bool frameProfileEnabled_ = false;
    std::map<std::string, StageStat> stageStats_;
    std::chrono::steady_clock::time_point stageStatsSince_{};
    /// What assets were found at startup, so the login screen can say so
    /// rather than every screen finding out separately.
    pipeline::AssetInventory assetInventory_;
    /// Why the data folder screen was opened at startup, if it was.
    core::DataPrompt dataPrompt_ = core::DataPrompt::None;
    /// The game data: the folder (or the streamed archives' mirror) opened,
    /// and everything built on it. At startup, or again from the data screen
    /// once a streaming server has answered - only ever while nothing has
    /// been opened yet.
    void openGameData(const std::string& dataPath, bool atStartup);
    /// The outcome of a streaming start taken in: the mirror made the data
    /// folder, or the error kept for the data screen. True when it started.
    bool applyStreamStart(const std::string& mirror, const std::string& error);
    /// Finishes a start the data screen asked for once its thread is done.
    void pollStreamStart();
    bool streamChosen_ = false;
    std::string streamError_;
    std::thread streamStartThread_;
    std::atomic<bool> streamStartDone_{false};
    bool streamStartLoading_ = false;
    std::string streamStartMirror_;   ///< Written by the thread before done.
    std::string streamStartFailure_;  ///< Likewise.
    UpdateCheck updateCheck_;


    int stageStatFrames_ = 0;

    /// WOWEE_SCREENSHOT: frames drawn before the picture is taken, so the
    /// interface has settled into what it will actually look like.
    static constexpr int kScreenshotFrame = 30;
    int screenshotFrames_ = 0;
    /// WOWEE_RECORD: a recording from start-up, then quit. See runFrame.
    int envRecordFrames_ = 0;
    std::chrono::steady_clock::time_point envRecordStart_{};

    void setupUICallbacks();
    void spawnPlayerCharacter();
    // Re-spawn the in-world player model in place after a live appearance change
    // (barber shop), so the new hair/facial hair shows without a restart.
    void refreshPlayerCharacterModel();
    void buildFactionHostilityMap(uint8_t playerRace);
    void setupTestTransport();  // Test transport boat for development

    static Application* instance;
    Application* previousInstance_ = nullptr;  // the instance before this one (nested test sessions)

#ifndef WOWEE_MOBILE
    /// Null unless the client was started with --mcp.
    mcp::Options mcpOptions_;
    std::unique_ptr<mcp::Server> mcp_;
    /// The loading screen's last status and progress, for pumpMcpWhileLoading.
    std::string mcpLoadingStatus_;
    float mcpLoadingProgress_ = 0.0f;
#endif

    game::GameServices gameServices_;
    /// The low-memory warning releaseMemoryForSystem last acted on.
    double systemLowReleasedAt_ = -1e9;
    /// The pad family the interface's key names were written for.
    core::Gamepad::Kind padKeyNamesFor_ = core::Gamepad::Kind::Unknown;

    std::unique_ptr<Window> window;
    std::unique_ptr<rendering::Renderer> renderer;
    std::unique_ptr<ui::UIManager> uiManager;
    std::unique_ptr<ui::MapWindow> mapWindow_;
    /// The current map's loading screen while a player difficulty change is
    /// under way, drawn instead of the world.
    std::unique_ptr<rendering::LoadingScreen> difficultyLoadingScreen_;
    /// The world entry's loading screen, kept over the world's first frames
    /// until they settle: what those frames do for the first time - the
    /// units' weapons, the tiles still finishing, the first draws of what was
    /// loaded - is then done behind it, as the rest of the load was.
    std::unique_ptr<rendering::LoadingScreen> settleScreen_;
    std::chrono::steady_clock::time_point settleStart_{};
    std::chrono::steady_clock::time_point settleLastFrame_{};
    int settleCalmFrames_ = 0;
    bool settleTiming_ = false;  ///< the clock starts with the first frame in the world
    void beginWorldSettle(std::unique_ptr<rendering::LoadingScreen> screen);
    void stepWorldSettle(std::chrono::steady_clock::time_point frameStart);
    void endWorldSettle(const char* why);
    /// One frame of the settle screen on its own, between two long steps of
    /// the first entry, with a beat of the watchdog.
    void presentWorldSettleScreen();
    /// A failed open is not retried every frame; switching the setting off
    /// and on again tries again.
    bool mapWindowFailed_ = false;
    std::unique_ptr<auth::AuthHandler> authHandler;
    std::unique_ptr<game::GameHandler> gameHandler;
    std::unique_ptr<game::World> world;
    std::unique_ptr<pipeline::AssetManager> assetManager;
    std::unique_ptr<addons::AddonManager> addonManager_;
    // Set by ReloadUI() from inside Lua, acted on between frames - the reload
    // destroys the state that asked for it.
    bool reloadUiPending_ = false;
    /// Draws the widget tree addons build through CreateFrame/CreateTexture.
    /// Holds the texture cache for Interface\ art, so it lives as long as the app.
    ui::WidgetRenderer widgetRenderer_;
    /// Presses that went down over this client's own windows, kept from the
    /// interface behind them until they come up (T630).
    ui::ClientUiPresses clientUiPresses_;
    /// The live head-and-shoulders view the interface's portrait draws.
    ui::UnitPortrait unitPortrait_;
    /// Where the portrait's widget was found last time. Ids are stable, so
    /// this saves a scan of every widget by name on every frame; the name is
    /// still checked, because reloading the interface rebuilds the tree and
    /// the id could then belong to something else.
    uint32_t portraitWidgetId_ = 0;
    /// The FrameXML frame the real minimap is drawn into, when the client
    /// interface owns it. Looked up by name and remembered, the same as the
    /// portrait.
    uint32_t minimapWidgetId_ = 0;
    /// Whether the minimap was the indoor one last frame (see where it is read).
    bool minimapWasIndoors_ = false;
    /// The FrameXML frame the world map is drawn into, when the client
    /// interface owns it. WorldMapDetailFrame rather than WorldMapFrame: the
    /// first is the map area, the second is the panel around it.
    uint32_t worldMapWidgetId_ = 0;
    /// The faces SetPortraitTexture gave a texture, other than the player's
    /// own: a view to each unit claimed (ui/portrait_claims.hpp), drawn once
    /// and kept, and which claim each view's picture is of.
    ui::portrait_claims::Pool facePool_;
    std::vector<std::unique_ptr<ui::UnitPortrait>> faceViews_;
    std::vector<std::string> facePictures_;
    /// The model frames that show a unit or a creature, by widget id: each has
    /// a view of its own, and keeps what it shows while its unit is out of
    /// sight.
    struct UnitFigure {
        std::unique_ptr<ui::UnitPortrait> view;
        ui::UnitLook look;
        uint64_t shown = 0;   ///< the frame it was drawn in last
    };
    std::unordered_map<uint32_t, UnitFigure> unitFigures_;
    uint64_t unitFigureFrame_ = 0;
    void drawUnitModels(ui::WidgetTree& widgets, float screenW, float screenH, float deltaTime);
    /// What a unit looks like now, as it is in the world; nothing where it is
    /// not there.
    ui::UnitLook unitLook(uint64_t guid);
    /// What a creature's display looks like.
    const ui::UnitLook& displayLook(uint32_t displayId);
    std::unordered_map<uint32_t, ui::UnitLook> displayLooks_;
    /// The model frames showing a model file (Model:SetModel), by widget id:
    /// each drawn through its own view (rendering/model_frame_view.hpp).
    std::unordered_map<uint32_t, std::unique_ptr<rendering::ModelFrameView>> modelFrameViews_;
    bool addonsLoaded_ = false;
    std::unique_ptr<game::ExpansionRegistry> expansionRegistry_;
    // Empty means assets follow the active protocol profile. "legacy" selects
    // the root WOW_DATA_PATH manifest; otherwise this is an expansion id.
    std::string assetExpansionOverrideId_;
    std::unique_ptr<pipeline::DBCLayout> dbcLayout_;
    std::unique_ptr<EntitySpawner> entitySpawner_;
    std::unique_ptr<AppearanceComposer> appearanceComposer_;
    std::unique_ptr<WorldLoader> worldLoader_;
    std::unique_ptr<audio::AudioCoordinator> audioCoordinator_;

    // Callback handlers (extracted from setupUICallbacks)
    std::unique_ptr<NPCInteractionCallbackHandler> npcInteractionCallbacks_;
    std::unique_ptr<AudioCallbackHandler> audioCallbacks_;
    std::unique_ptr<CinematicPlayer> cinematicPlayer_;  ///< SMSG_TRIGGER_CINEMATIC (game/cinematic.hpp)
    std::unique_ptr<EntitySpawnCallbackHandler> entitySpawnCallbacks_;
    std::unique_ptr<AnimationCallbackHandler> animationCallbacks_;
    std::unique_ptr<TransportCallbackHandler> transportCallbacks_;
    std::unique_ptr<WorldEntryCallbackHandler> worldEntryCallbacks_;
    std::unique_ptr<UIScreenCallbackHandler> uiScreenCallbacks_;

    // Beat by the main loop each iteration; the watchdog treats a long silence as a
    // hang. Long but healthy work that renders its own frames (world load) must beat
    // it too, or the watchdog mistakes the load for a hang.
    std::atomic<int64_t> watchdogHeartbeatMs_{0};

    AppState state = AppState::AUTHENTICATION;
    bool running = false;
    bool renderingFrame_ = false;
    std::optional<LeaveTo> leaveWorldPending_;
    /// lastUploadFailure's serial as last seen between frames.
    uint64_t uploadFailureSeen_ = 0;
    /// Why the player is back at the login screen, when it was not their idea.
    std::string disconnectNotice_;
    bool playerCharacterSpawned = false;
    bool npcsSpawned = false;
    bool spawnSnapToGround = true;
    float lastFrameTime = 0.0f;

    // Player character info (for model spawning)
    game::Race playerRace_ = game::Race::HUMAN;
    game::Gender playerGender_ = game::Gender::MALE;
    game::Class playerClass_ = game::Class::WARRIOR;
    uint64_t spawnedPlayerGuid_ = 0;
    /// What setHighlightedGameObject last lit: the instance and whether it is
    /// a WMO, so a frame with the same mouseover does no work.
    uint32_t highlightedInstance_ = 0;
    int highlightedKind_ = 0;  ///< 0 none, 1 M2, 2 WMO
    uint32_t spawnedAppearanceBytes_ = 0;
    uint8_t spawnedFacialFeatures_ = 0;

    // Static empty values for null-safe delegation
    static inline const std::string emptyString_;
    static inline const std::vector<std::string> emptyStringVec_;

    float facingSendCooldown_ = 0.0f;        // Rate-limits MSG_MOVE_SET_FACING
    static constexpr float kFacingFromServer = 1000.0f;  // nothing sent yet: as the server set it
    float lastSentCanonicalYaw_ = kFacingFromServer;
    bool idleYawned_ = false;
    // What the player's base animation read last frame (syncPlayerAnimation).
    rendering::PlayerAnimationSeen playerAnimationSeen_;
    uint32_t playerSplineMoves_ = 0;  ///< PlayerAnimationSeen::splineMoves
    /// The player's instance its ammunition was last hung on.
    uint32_t ammoInstanceSeen_ = 0;

    // M2 transport riding: last frame's locked (canonical) render position, used to
    // detect how far the player tried to walk this frame so that delta can be applied
    // on top of the fixed ride offset instead of either fully locking movement or
    // recomputing the offset from an absolute position (see application.cpp's "M2
    // transport riding" block for why the latter is a no-op identity).
    game::car_ride::Lock m2RideLock_;
    glm::vec3 lastWMORideLockedRender_ = glm::vec3(0.0f);
    bool hasWMORideLock_ = false;
    uint64_t lastWMORideTransportGuid_ = 0;
    uint32_t lastWMORideMapId_ = 0xFFFFFFFFu;
    // The ship's facing last frame (ActiveTransport::facing), which the
    // rider turns with.
    float lastWMORideFacing_ = 0.0f;
    // Set when a rider boards or transfers onto a WMO ship whose deck collision hasn't
    // finished loading yet - holds the boarding-time offset (and freezes camera follow)
    // until this exact transport instance's deck floor exists, instead of letting gravity
    // fold into the attachment and drop the rider through the hull.
    bool deckFloorPending_ = false;
    /// movementHolds(), rebuilt by applyServerMovementState each frame, and
    /// what of it was last written to the log (once per change).
    std::vector<std::string> movementHolds_;
    std::vector<std::string> movementHoldsLogged_;
    /// The local player's passenger state last frame, and the camera distance a
    /// seat's zoom put away.
    int localSeatStateLastFrame_ = 0;
    /// The unit the camera's movement drives in the player's stead - a
    /// vehicle it drives - last frame; 0 for the player itself.
    uint64_t drivenUnitLastFrame_ = 0;
    bool drivenPossessedLastFrame_ = false;  ///< the unit driven last frame was possessed, not ridden
    /// The unit a server move spline carried last frame: the player, or the one
    /// moved in its stead; 0 none.
    uint64_t splineCarriedLastFrame_ = 0;
    std::optional<float> seatZoomRemembered_;

    bool wasAutoAttacking_ = false;

    // Quest marker billboard sprites (above NPCs)
    void updateQuestMarkers();     // The marks over questgivers' heads
    /// SpaceDeathUniversal once on falling below the world's floor.
    void updateWorldFloorSound();
    bool aboveWorldFloor_ = true;
    void updateFlightCeiling();
    // The client's flight-ceiling state: the ceiling check is armed on the
    // first flying tick and looked at no sooner than this.
    bool flightCeilingArmed_ = false;
    uint64_t flightCeilingDueMs_ = 0;
    void updateLootSparkles();     // The glitter over corpses with loot
};

} // namespace core
} // namespace wowee
