#pragma once

#include "rendering/liquid_query.hpp"
#include "rendering/swim_wave.hpp"

struct ImDrawList;
#include "rendering/wave_surface.hpp"
#include "rendering/world_text_place.hpp"
#include "audio/sound_listener.hpp"
#include "rendering/water_unit_share.hpp"
#include "rendering/rt_normal_blend.hpp"
#include "rendering/rt_memory_guard.hpp"
#include "core/platform.hpp"
#include "rendering/memory_report.hpp"
#include <optional>
#include "rendering/rt_rays.hpp"
#include "rendering/day_night.hpp"
#include "rendering/time_warp.hpp"
#include "rendering/lightning_flash.hpp"
#include "rendering/blob_shadow.hpp"
#include "game/vehicle_aim_arc.hpp"
#include "rendering/shadow_unit_tile.hpp"
#include "rendering/animation/body_yaw.hpp"
#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <cstdint>
#include <vector>
#include <future>
#include <optional>
#include <atomic>
#include <thread>
#include <cstddef>
#include <unordered_map>
#include <unordered_set>
#include <glm/glm.hpp>
#include <vulkan/vulkan.h>
#include <vk_mem_alloc.h>
#include "rendering/pass_ablation.hpp"
#include "rendering/vk_frame_data.hpp"
#include "rendering/vk_utils.hpp"
#include "rendering/sky_system.hpp"
#include "rendering/screen_effect_state.hpp"
#include "rendering/minimap_indoor.hpp"
#include "game/outdoors.hpp"
#include "game/zone_area.hpp"
#include "audio/zone_ambience.hpp"
#include "core/screen_recorder.hpp"
#include "pipeline/custom_zone_discovery.hpp"

#include "pipeline/grass_biomes.hpp"
#include "pipeline/grass_clearing.hpp"
#include "pipeline/grass_population.hpp"
#include "pipeline/grass_profile.hpp"

namespace wowee {
namespace core { class Window; }
namespace rendering { class VkContext; }
namespace game { class World; class ZoneManager; class GameHandler; }
namespace audio { class AudioCoordinator; }
namespace pipeline { class AssetManager; }

namespace rendering {

class Camera;
class CameraController;
class TerrainRenderer;
class TerrainManager;
class HorizonRenderer;
class PerformanceHUD;
class WaterRenderer;
class Skybox;
class Celestial;
class StarField;
class Clouds;
class LensFlare;
class WaterMotesRenderer;
class Weather;
class Lightning;
class LightingManager;
class SwimEffects;
class MountDust;
class FishingLineRenderer;
class VehicleAimArcRenderer;
class WorldTextRenderer;
class LevelUpEffect;
class CharacterRenderer;
class WMORenderer;
class M2Renderer;
class Minimap;
namespace world_map { class WorldMapFacade; }
using WorldMap = world_map::WorldMapFacade;
class QuestGiverMarkers;
class FootprintRenderer;
class BlobShadowRenderer;
class CharacterPreview;
class SpellVisualSystem;
class M2EventSounds;
class PostProcessPipeline;
class AnimationController;
class LevelUpEffect;
class SwimEffects;
class RenderGraph;
class OverlaySystem;
class HiZSystem;
class GrassRenderer;
class VolumetricFog;
class RtScene;
class RtLighting;
class LootSparkles;
class SunShafts;
class VolumetricLight;
class EyeAdaptationPass;
class ScreenEffects;
class ScreenCapture;

class Renderer {
public:
    Renderer();
    ~Renderer();

    bool initialize(core::Window* window);
    void shutdown();

    void beginFrame();
    void endFrame();
    /// Ends a frame given up part way - out of memory in one of its stages -
    /// without recording any more of it: the workers are joined and an empty
    /// frame is submitted in its place (VkContext::endAbandonedFrame).
    void abandonFrame();

    /// Recorded after the interface is drawn and before the frame is submitted,
    /// into the frame's own command buffer. A second window draws here - see
    /// AuxSwapchain - so the frame's one fence covers it. Empty clears it.
    /// Poses the units' particle twins (EntitySpawner::poseParticleTwins),
    /// called each frame once the units are animated, before the twins'
    /// particles step (M2Renderer::stepPosedParticles).
    void setParticleTwinPoser(std::function<void()> poser) { particleTwinPoser_ = std::move(poser); }
    /// The object the sound listener stands at each frame, in render space, or
    /// nothing for the listener at the camera.
    using SoundListenerAnchorQuery = std::function<std::optional<audio::sound_listener::Anchor>()>;
    void setSoundListenerAnchorQuery(SoundListenerAnchorQuery query) { soundListenerAnchor_ = std::move(query); }
    void setAfterInterfaceRecorder(std::function<void(VkCommandBuffer)> recorder) {
        afterInterface_ = std::move(recorder);
    }

    /// Records the world. On the parallel path this only starts it: the doodad
    /// worker is still recording when this returns, and finishRenderWorld is
    /// what waits for it and puts the world into the frame. The interface's
    /// CPU work goes in between, which is the point - it used to sit idle here
    /// for the whole of the doodads' recording.
    void renderWorld(game::World* world, game::GameHandler* gameHandler = nullptr);
    /// The sky's parameters for this frame, for either recording path.
    [[nodiscard]] rendering::SkyParams frameSkyParams(game::GameHandler* gameHandler, float timeOfDay,
                                                      bool useOriginalSkybox, bool drawSkyModels) const;
    /// Joins the world's recording and executes it into the frame, then the
    /// passes that follow the scene. Does nothing when there is nothing
    /// pending, so endFrame calls it too in case the caller did not.
    void finishRenderWorld();
    /// Grow the grass around the player all at once, behind the loading
    /// screen. In play a window is built a few milliseconds a frame, and on
    /// entering the world that showed as the field filling in patch by patch.
    void prepareGrassBeforeEntry();
    /// Waits for the doodad worker and the shadow worker, if either is still
    /// recording, without putting anything into the frame. Anything that is
    /// about to change the model or character renderers' state calls this
    /// first; the getters below do it for every caller. Only the main thread
    /// waits - see joinM2Worker's definition for why another thread does not.
    void syncWorldRecording() const {
        if (m2WorkerInFlight_.load(std::memory_order_acquire)) joinM2Worker();
        syncShadowRecording();
    }
    /// Waits for the shadow worker alone. It reads the terrain and the WMO
    /// renderers as well as the two the doodad worker reads, so their getters
    /// wait on it - and only on it, so a caller after a building does not end
    /// the doodads' overlap with the interface too.
    void syncShadowRecording() const {
        if (shadowWorkerInFlight_.load(std::memory_order_acquire)) joinShadowWorker();
    }

    /**
     * Update renderer (camera, etc.)
     */
    void update(float deltaTime);

    /**
     * Load test terrain for debugging
     * @param assetManager Asset manager to load terrain data
     * @param adtPath Path to ADT file (e.g., "World\\Maps\\Azeroth\\Azeroth_32_49.adt")
     */
    bool loadTestTerrain(pipeline::AssetManager* assetManager, const std::string& adtPath);

    /**
     * Initialize all sub-renderers (WMO, M2, Character, terrain, water, minimap, etc.)
     * without loading any ADT tile.  Used by WMO-only maps (dungeons/raids/BGs).
     */
    bool initializeRenderers(pipeline::AssetManager* assetManager, const std::string& mapName);
    /// The map every sub-renderer is looking at.
    ///
    /// initializeRenderers set this on all four when it built them, and it
    /// builds them once - so on every later map change the two the loader
    /// remembered by hand moved and the two it did not stayed on the map the
    /// session started in. The minimap was one of those: in a dungeon it went
    /// on asking for the tiles of wherever the player had logged in, and got
    /// none, which is a minimap with no dungeon on it.
    void setActiveMapName(const std::string& name);

    /**
     * Enable/disable terrain rendering
     */
    void setTerrainEnabled(bool enabled) { terrainEnabled = enabled; }

    /**
     * Enable/disable wireframe mode
     */
    void setWireframeMode(bool enabled);



    /**
     * Render performance HUD
     */
    void renderHUD();

    Camera* getCamera() { return camera.get(); }
    /// A cinematic camera's view (game/cinematic.hpp): put over the camera
    /// controller's every frame while set, the movement keys held with it;
    /// none gives the camera back to the controller.
    struct CinematicView {
        glm::vec3 position{0.0f};
        glm::vec3 forward{1.0f, 0.0f, 0.0f};
        glm::vec3 up{0.0f, 0.0f, 1.0f};
    };
    void setCinematicView(const std::optional<CinematicView>& view);
    /// Waits like the renderers' getters below: the doodad worker reads the
    /// camera, and the controller is what moves it.
    CameraController* getCameraController() { syncWorldRecording(); return cameraController.get(); }
    /// The camera controller without waiting for the world's workers:
    /// neither the doodad worker nor the shadow worker reads the controller -
    /// they take the Camera and the renderers - and its state is written
    /// only on the main thread (CameraController::update and the setters).
    /// For the interface's per-frame reads and its zoom limit.
    CameraController* cameraControllerNoSync() { return cameraController.get(); }
    /// These three wait for the shadow worker, which draws the ground and the
    /// buildings into the shadow map while the interface runs. The manager
    /// is what streams the ground in and out of the renderer.
    TerrainRenderer* getTerrainRenderer() const { syncShadowRecording(); return terrainRenderer.get(); }
    TerrainManager* getTerrainManager() const { syncShadowRecording(); return terrainManager.get(); }
    PerformanceHUD* getPerformanceHUD() { return performanceHUD.get(); }
    WaterRenderer* getWaterRenderer() const { return waterRenderer.get(); }
    Skybox* getSkybox() const { return skySystem ? skySystem->getSkybox() : nullptr; }
    Celestial* getCelestial() const { return skySystem ? skySystem->getCelestial() : nullptr; }
    StarField* getStarField() const { return skySystem ? skySystem->getStarField() : nullptr; }
    Clouds* getClouds() const { return skySystem ? skySystem->getClouds() : nullptr; }
    LensFlare* getLensFlare() const { return skySystem ? skySystem->getLensFlare() : nullptr; }
    Weather* getWeather() const { return weather.get(); }
    Lightning* getLightning() const { return lightning.get(); }
    /// For scripted runs (__WoweeTestLightning): a strike started now (pinAt
    /// < -1.5), the reference strike held pinAt seconds after its start
    /// (pinAt >= 0), or let go (otherwise).
    void testLightning(float pinAt);
    /// For scripted runs (__WoweeTestWaterProbe): WaterRenderer::testWaterProbe
    /// along the line from (x, y) toward (dx, dy), render coordinates, at the
    /// shader's clock, with the trails and rings within `radius` of the
    /// character.
    [[nodiscard]] std::string testWaterProbe(float x, float y, float dx, float dy, float radius) const;
    /// The lightning flash this frame's lighting took, 0-1.
    [[nodiscard]] float lightningFlash() const { return lightningFlashValue_; }
    CharacterRenderer* getCharacterRenderer() const { syncWorldRecording(); return characterRenderer.get(); }
    WMORenderer* getWMORenderer() const { syncShadowRecording(); return wmoRenderer.get(); }
    M2Renderer* getM2Renderer() const { syncWorldRecording(); return m2Renderer.get(); }
    /// The same two, for reading only, and so without waiting for the doodad
    /// worker. Its recording reads these renderers and writes nothing a const
    /// query reads back - the instance tables, positions and bounds all
    /// change on the main thread - so asking where a unit is can overlap it.
    /// Picking and the target's selection circle ask that every frame, and
    /// through the waiting getters they ended the overlap where they did.
    const CharacterRenderer* queryCharacterRenderer() const { return characterRenderer.get(); }
    const M2Renderer* queryM2Renderer() const { return m2Renderer.get(); }
    /// The buildings, for reading only, past the shadow worker for the same
    /// reason: the nameplates and the chat bubbles ask through walls every
    /// frame, and the shadow pass writes nothing a collision query reads.
    const WMORenderer* queryWMORenderer() const { return wmoRenderer.get(); }
    /// What liquid_query asks, for reading only and past the workers the same way. The
    /// AreaTable row a unit with its feet there is in, as its world object's links say:
    /// its building group's, else its building's; outside, the map's that is one building,
    /// an exterior group's, or the ground's.
    [[nodiscard]] uint32_t areaOfUnitAt(const glm::vec3& feet);
    [[nodiscard]] liquid_query::World liquidWorld() const {
        return {waterRenderer.get(), wmoRenderer.get(), terrainManager.get()};
    }
    Minimap* getMinimap() const { return minimap.get(); }
    /// T603: the minimap's map recorded at this point of the interface's draw
    /// list - the Minimap frame's place in its strata and level - instead of
    /// under the whole interface. Only where the map draws in the overlay pass.
    void drawMinimapInInterface(ImDrawList* list);
    WorldMap* getWorldMap() const { return worldMap.get(); }
    /// The world map set to the player's zone now, open or not
    /// (SetMapToCurrentZone).
    void syncWorldMapToPlayer();
    QuestGiverMarkers* getQuestGiverMarkers() const { syncWorldRecording(); return questGiverMarkers_.get(); }
    FootprintRenderer* getFootprintRenderer() const { return footprintRenderer.get(); }
    FishingLineRenderer* getFishingLineRenderer() const { return fishingLines_.get(); }
    /// The names over heads, drawn in the scene.
    WorldTextRenderer* getWorldTextRenderer() const { return worldText_.get(); }
    /// Whether a unit's name goes before the liquid, under its sheet, and
    /// with how much of itself (nameByLiquid): its model's bounding sphere
    /// (`centre`, `radius`) wholly below the liquid over it with the camera
    /// out of the liquid (worldTextBeforeLiquid), the name standing at
    /// `anchor`.
    [[nodiscard]] NameByLiquid nameByLiquidAt(const glm::vec3& centre, float radius, const glm::vec3& anchor) const;
    /// Where a name standing at `anchor` is drawn: under the traced water,
    /// over the picture its refraction shows of the point, just in front of
    /// the surface (WaterRenderer::tracedSeenAnchor); `anchor` elsewhere, and
    /// with the camera in the liquid.
    [[nodiscard]] glm::vec3 nameAnchorSeen(const glm::vec3& anchor) const;
    SkySystem* getSkySystem() const { return skySystem.get(); }
    const std::string& getCurrentZoneName() const;
    uint32_t getCurrentZoneId() const;
    uint32_t getPlayerAreaWmoId() const { return playerAreaWmoId_; }
    /// The area under the player, asked of AreaTable rather than resolved to a
    /// zone first - the world PvP flag is on the subzone. See ZoneManager.
    bool isOnOutdoorPvpObjective() const;
    bool isPlayerIndoors() const { return playerIndoors_; }
    /// The texts the interface names the player's place by (game::zone_area),
    /// none until there is a place to name.
    const game::zone_area::Texts* getZoneTexts() const { return zoneTextsKnown_ ? &zoneTexts_ : nullptr; }
    /// Out of the world, as leaving it clears the client's texts:
    /// the next area is a new one. A new login, after a character switch,
    /// does this too, the frames between perhaps never seeing the world left.
    void forgetZoneTexts() {
        zoneTextsKnown_ = false;
        zoneTexts_ = {};
        zoneUpdateZone_ = zoneUpdateArea_ = 0xFFFFFFFFu;
    }
    /// The area of a map that is one building (its WDT places a single WMO),
    /// from Map.dbc's AreaTableID; 0 on any other map, or one that names none.
    void setGlobalWmoMapArea(uint32_t areaId) { globalWmoMapArea_ = areaId; }
    /// What the client reads of where the player stands (updatePlayerArea).
    const game::outdoors::Place& getPlayerPlace() const { return playerPlace_; }
    /// Which building group that place is (the 'Player place' log line's):
    /// the WMO id, its placed instance and the group's index; zeros on the
    /// ground.
    struct PlayerPlaceGroup {
        uint32_t wmoId = 0;
        uint32_t instanceId = 0;
        uint32_t group = 0;
    };
    const PlayerPlaceGroup& getPlayerPlaceGroup() const { return playerPlaceGroup_; }
    VkContext* getVkContext() const { return vkCtx; }
    VkDescriptorSetLayout getPerFrameSetLayout() const { return perFrameSetLayout; }
    /// What a per-frame set allocated elsewhere binds at binding 2: a fog
    /// volume of clear air, for a set whose block leaves the fog off.
    VkImageView getNeutralFogVolumeView() const;
    /// What a per-frame set allocated elsewhere binds at 3 and 4.
    VkImageView getNeutralRtLightingView() const;
    /// The geometry the ray traced lighting sees; renderers register with it.
    RtScene* getRtScene() const { return rtScene_.get(); }
    VkRenderPass getShadowRenderPass() const { return shadowRenderPass; }

    // Third-person character follow
    void setCharacterFollow(uint32_t instanceId);
    glm::vec3& getCharacterPosition() { return characterPosition; }
    uint32_t getCharacterInstanceId() const { return characterInstanceId; }
    /// Whether the player's instance is the model of its display rather than
    /// its character (a form or a morph): nothing of the character's - its
    /// gear, its weapons, its skin - goes on it.
    void setCharacterShownAsDisplay(bool shown) { characterShownAsDisplay_ = shown; }
    bool characterShownAsDisplay() const { return characterShownAsDisplay_; }
    /// The player's movement facing, in degrees: what the server is told and
    /// what the map arrows point along. Not where the body is drawn - see
    /// getCharacterBodyYaw.
    float getCharacterYaw() const { return characterYaw; }
    void setCharacterYaw(float yawDeg) { characterYaw = yawDeg; }
    /// Where the player's own model stands while the camera's character is
    /// a unit it possesses (the keys move that one): its place in render
    /// space and its facing in degrees. Its model is held there, not moved
    /// with the camera's character.
    struct HeldCharacter {
        glm::vec3 position{0.0f};
        float yawDeg = 0.0f;
    };
    void setHeldCharacter(std::optional<HeldCharacter> held) { heldCharacter_ = held; }
    [[nodiscard]] const std::optional<HeldCharacter>& heldCharacter() const { return heldCharacter_; }
    /// The transport under the player turned by `degrees`: the body turns with
    /// the deck as the facing does, so the turn is not read as a turn on the
    /// spot.
    void turnCharacterBody(float degrees) {
        characterBody_.body = body_yaw::wrap(characterBody_.body + glm::radians(degrees));
    }
    /// The yaw the player's body is drawn at, in degrees (the client's +0xa94):
    /// behind the facing while the spine and head look round, to the side
    /// strafing. For what is placed by the drawn model.
    float getCharacterBodyYaw() const { return glm::degrees(characterBody_.body); }
    /// Draw the body at the facing at once, with nothing to catch up: a new
    /// world, where there is no turn to have been part way through.
    void snapCharacterBodyYaw() { characterBodyInstance_ = 0; }

    /// Writes the next frame drawn to outputPath, by its extension: .jpg at
    /// jpegQuality (1-100), .tga (32-bit, uncompressed), anything else PNG.
    /// The copy is taken inside that frame (requestFrameRead); the conversion
    /// and compression run on a worker. `taken`, when given, is told whether
    /// the copy was had, at the end of that frame. False where there is no
    /// renderer to ask.
    bool captureScreenshot(const std::string& outputPath, int jpegQuality = 90,
                           std::function<void(bool taken)> taken = {});

    /// The next frame drawn, four bytes a pixel, blue first, handed to `done`
    /// at the end of that frame, on the thread that draws. It is copied in
    /// the frame's own command buffer, after the interface and before the
    /// present, while the swapchain image is the frame's: read after the
    /// present, as it was, the image had gone back to the presentation engine
    /// and the validation layer said so. Several asked for in one frame share
    /// the one copy.
    using FrameReadDone = std::function<void(bool ok, const std::vector<uint8_t>& bgra, uint32_t width,
                                             uint32_t height)>;
    void requestFrameRead(FrameReadDone done) { frameReadRequests_.push_back(std::move(done)); }
    [[nodiscard]] bool frameReadPending() const {
        return !frameReadRequests_.empty() || !frameReadInFlight_.empty();
    }

    /// Start writing the screen, interface included, and what the client
    /// plays to a video file. False, with the reason in error, when it cannot.
    bool startRecording(const std::string& path, std::string& error);
    /// Finish the file and close it.
    core::ScreenRecorder::Stats stopRecording();
    [[nodiscard]] bool isRecording() const;
    /// Why a recording stopped by itself - the disk filled, the encoder gave
    /// up - once, for the interface to say; empty otherwise. The file is
    /// finished properly all the same.
    std::string takeRecordingFailure();

    // Spell visual effects (SMSG_PLAY_SPELL_VISUAL / SMSG_PLAY_SPELL_IMPACT)
    // Delegates to SpellVisualSystem (owned by Renderer)
    SpellVisualSystem* getSpellVisualSystem() const { syncWorldRecording(); return spellVisualSystem_.get(); }
    /// What plays the models' sound events; made the first time it is asked for.
    M2EventSounds& getM2EventSounds();

    // Combat visual state (compound: resets AnimationController + SpellVisualSystem)
    void resetCombatVisualState();
    /// The loops the models' events started ($DSL, a looping kit) stop at once,
    /// as the world goes. Nothing updates them once the world is left, so their
    /// owners going cannot end them then.
    void stopModelEventSounds();

    // Sub-system accessors (§4.2)
    AnimationController* getAnimationController() const { return animationController_.get(); }
    LevelUpEffect* getLevelUpEffect() const { syncWorldRecording(); return levelUpEffect.get(); }
    LootSparkles* getLootSparkles() const { syncWorldRecording(); return lootSparkles_.get(); }
    SwimEffects* getSwimEffects() const { syncWorldRecording(); return swimEffects.get(); }
    /// Another unit in the water this frame while the traced water is
    /// drawn (its sprite ripples are not): it disturbs the surface as the
    /// character does there - a trail of froth and the rings of its hands and
    /// body (update). `instanceId` its model's, 0 for none.
    void unitInRtWater(uint64_t guid, uint32_t instanceId, const glm::vec3& feet, float waterZ, bool moving,
                       bool swimming) {
        rtWaterUnits_.push_back({guid, instanceId, feet, waterZ, moving, swimming});
    }

    /// Another unit this frame, for riding the traced water's waves ("Ride
    /// the waves", updateWaveRide): swimming, it rides the waves at `feet`;
    /// aboard the transport `transportGuid` (0 none), it rides with that ship
    /// if the ship rides them. `mountInstanceId` its mount's model, 0 none.
    /// Drawn only: the unit's position is left as the game has it.
    void rideWavesUnit(uint64_t guid, uint32_t instanceId, uint32_t mountInstanceId, const glm::vec3& feet,
                       bool swimming, uint64_t transportGuid);
    /// What the camera was moved by this frame to ride the waves with what it
    /// follows (updateWaveRide). The underwater checks take it off: they
    /// decide on the flat surface as ever, from where the camera would be.
    [[nodiscard]] const glm::vec3& getCameraRideOffset() const { return cameraRideOffset_; }

    // Selection circle for targeted entity
    /// The target's circle: the unit and its selection colour. Where it stands
    /// and its radius (selection_circle::radius) are asked when the circle is
    /// laid down (update), of the frame its model is drawn at in that frame
    /// (setSelectionCirclePlace). Handed over as a place by the interface,
    /// which is drawn after the world, the circle stood where the unit had been
    /// the frame before: on a flying zeppelin a part of a yard behind it, by
    /// however long that frame took - a circle wobbling under a vendor on the
    /// deck.
    void setSelectionCircleTarget(uint64_t guid, const glm::vec4& color);
    void clearSelectionCircle();
    /// The ring on the player's pet (selection_circle::petPulse), `elapsedMs`
    /// into its second; cleared with a zero guid.
    void setPetPulse(uint64_t guid, int elapsedMs) { petPulseGuid_ = guid; petPulseMs_ = elapsedMs; }
    /// The ring on a click-to-move's place: where (render space) and its radius
    /// this frame; nothing for none.
    void setMoveMarker(std::optional<std::pair<glm::vec3, float>> marker) { moveMarker_ = marker; }
    /// The unit's place and the circle's radius, or none while it is not
    /// drawn (Application::getSelectionCircle).
    using SelectionCirclePlace = std::function<std::optional<std::pair<glm::vec3, float>>(uint64_t)>;
    void setSelectionCirclePlace(SelectionCirclePlace place) { selectionCirclePlace_ = std::move(place); }

    /// The circle of a spell waiting for a place: where, its radius, and
    /// whether the place is out of the spell's reach.
    void setSpellTargetCircle(const glm::vec3& pos, float radius, bool unacceptable);
    void clearSpellTargetCircle();
    /// The active mover's aim preview this frame, or none: its strip, the
    /// ground's texture and the two impact models where the shot lands.
    void setVehicleAimPreview(std::optional<game::vehicle_aim_arc::Preview> preview);
    /// The camera turned by a held mouse button.
    [[nodiscard]] bool cameraMouseSteering() const;
    /// How far along a ray from the camera (renderer coordinates, `dir` of
    /// length 1) the first thing of the world that is seen there is: the
    /// terrain, a building's opaque face, a doodad's opaque triangle, with
    /// `liquid` a liquid's surface. Whatever is farther is hidden from the
    /// pointer.
    [[nodiscard]] std::optional<float> pointerBlockedAt(const glm::vec3& origin, const glm::vec3& dir,
                                                        float maxDistance, bool liquid,
                                                        uint32_t* wmoInstanceId = nullptr) const;
    /// The place on the ground the pointer is at, renderer coordinates: what it
    /// is blocked at, or before that the first surface of the trace 0x100151 -
    /// the terrain, a building's collision, the models'. wmoInstanceId, where
    /// given, is the building the place is on, 0 for none.
    [[nodiscard]] std::optional<glm::vec3> pickGround(const glm::vec3& origin, const glm::vec3& dir,
                                                      float maxDistance, bool liquid,
                                                      uint32_t* wmoInstanceId = nullptr) const;
    /// How far from `from` to `to` (0..1) the first surface is, either side:
    /// the world's intersect with 0x120111 - the terrain, the buildings and the
    /// doodads' collision. Renderer coordinates.
    [[nodiscard]] std::optional<float> intersectSegment(const glm::vec3& from, const glm::vec3& to) const;

    // CPU timing stats (milliseconds, last frame).
    double getLastUpdateMs() const { return lastUpdateMs; }
    double getLastRenderMs() const { return lastRenderMs; }
    double getLastCameraUpdateMs() const { return lastCameraUpdateMs; }
    double getLastTerrainRenderMs() const { return lastTerrainRenderMs; }
    double getLastWMORenderMs() const { return lastWMORenderMs; }
    double getLastM2RenderMs() const { return lastM2RenderMs; }
    // Audio coordinator - owned by Application, set via setAudioCoordinator().
    void setAudioCoordinator(audio::AudioCoordinator* ac) { audioCoordinator_ = ac; }
    audio::AudioCoordinator* getAudioCoordinator() { return audioCoordinator_; }
    game::ZoneManager* getZoneManager() { return zoneManager.get(); }
    LightingManager* getLightingManager() { return lightingManager.get(); }

    const std::vector<pipeline::CustomZoneInfo>& getCustomZones() const { return customZones_; }

private:
    std::function<void(VkCommandBuffer)> afterInterface_;
    std::function<void()> particleTwinPoser_;
    SoundListenerAnchorQuery soundListenerAnchor_;

    // True when water is drawn in the scene continuation pass rather than in
    // the scene pass itself (see renderWorld).
    bool waterDrawsInContinuePass() const;
    void captureSceneForWater();
    void cutSceneForWater();
    /// The scene's pass this frame keeps its colour for cutSceneForWater.
    bool sceneCutPending_ = false;

    /// Brightness and the minimap, in that order, at the end of
    /// the scene pass. The threaded and single-threaded paths both finish this
    /// way and differ only in which command buffer they are recording into.
    /// The waterline's meniscus while the eye crosses a surface (no sheet
    /// under water). One implementation, called from both the parallel and
    /// the fallback recording paths, which had carried different ones.
    void renderUnderwaterOverlay(VkCommandBuffer cmd);
    void renderPostSceneOverlays(VkCommandBuffer cmd);
    void renderMinimapOverlay(VkCommandBuffer cmd);

    /// Point the swim spray at whichever pass the water ends up drawing in, so
    /// it can be recorded after the water rather than under it. Must run before
    /// the spray's pipelines are built, and again whenever they are rebuilt.
    void syncSwimEffectsTargetPass();
    /// syncSwimEffectsTargetPass, then rebuild the spray or the minimap if the
    /// answer moved either of them. Runs from beginFrame every frame, once the
    /// post-process target for the frame is settled; free when nothing moved.
    void refreshSwimEffectsPass();

    /// True when the spray's pipelines were built for the water continuation
    /// pass. Draw sites test this rather than waterDrawsInContinuePass() so a
    /// mid-run mode change cannot record a pipeline into an incompatible pass.
    bool swimEffectsDrawWithWater_ = false;
    /// Whether the minimap follows water out of the scene pass, for the same
    /// reason the spray does - see syncSwimEffectsTargetPass.
    bool minimapDrawsWithWater_ = false;
    bool minimapDrawsInOverlay_ = false;  // in the pass after the water's capture
    /// The interface's draw list holds the minimap this frame (T603): it is
    /// not drawn under the interface as well.
    bool minimapQueuedInInterface_ = false;
    /// Whether the sun's and the White Lady's glare follows water out of the
    /// scene pass: the client draws it after all of the world, water too.
    bool glareDrawsWithWater_ = false;

    void runDeferredWorldInitStep(float deltaTime);

    core::Window* window = nullptr;
    std::unique_ptr<Camera> camera;
    std::unique_ptr<CameraController> cameraController;
    std::unique_ptr<TerrainRenderer> terrainRenderer;
    /// How much of the line from the eye to the sun is blocked, smoothed.
    ///
    /// Sampled once a frame in update() and eased, because the raw answer is a
    /// yes or a no and a hill edge crossing it would snap the flare on and off.
    float sunOcclusion_ = 0.0f;
    /// The same for what is drawn over the sun on the screen (glare, flare,
    /// shafts): hidden while its query has no answer (SkyBodyOcclusion).
    float sunScreenOcclusion_ = 0.0f;
    /// How much of the sun's disc the world left in view, by the occlusion
    /// query (Celestial::readVisibility); negative when it said nothing.
    float sunQueryVisibility_ = -1.0f;
    /// The same toward the White Lady, for her glare.
    float moonScreenOcclusion_ = 0.0f;
    float moonQueryVisibility_ = -1.0f;
    /// The two as they are eased and remembered (daynight::stepSkyBodyOcclusion).
    daynight::SkyBodyOcclusion sunOcclusionState_;
    daynight::SkyBodyOcclusion moonOcclusionState_;

    /// The line toward `dir`, asked of the terrain, the buildings and where the
    /// camera is. The client asks a hardware occlusion query. `why`, when
    /// given, is told which test decided it (WOWEE_GLARE_DIAG).
    [[nodiscard]] float sampleSunOcclusion(const glm::vec3& dir, std::string* why = nullptr) const;
    /// WOWEE_GLARE_DIAG: seconds until the next log of the sun's occlusion.
    float glareDiagTimer_ = 0.0f;

    std::unique_ptr<TerrainManager> terrainManager;
    std::unique_ptr<PerformanceHUD> performanceHUD;
    std::unique_ptr<WaterRenderer> waterRenderer;
    std::unique_ptr<Skybox> skybox;
    std::unique_ptr<Celestial> celestial;
    std::unique_ptr<StarField> starField;
    std::unique_ptr<Clouds> clouds;
    std::unique_ptr<LensFlare> lensFlare;
    std::unique_ptr<Weather> weather;
    std::unique_ptr<WaterMotesRenderer> waterMotes_;
    std::unique_ptr<Lightning> lightning;
    std::unique_ptr<LightingManager> lightingManager;
    std::unique_ptr<SkySystem> skySystem;  // Coordinator for sky rendering
    // The.wdl horizon past the far clip, drawn with the sky.
    std::unique_ptr<HorizonRenderer> horizon_;
    float horizonScale_ = 4.0f;  // horizonFarclipScale, 3..6
    std::unique_ptr<SwimEffects> swimEffects;
    std::unique_ptr<MountDust> mountDust;
    std::unique_ptr<LevelUpEffect> levelUpEffect;
    std::unique_ptr<LootSparkles> lootSparkles_;
    std::unique_ptr<FishingLineRenderer> fishingLines_;
    std::unique_ptr<WorldTextRenderer> worldText_;
    std::unique_ptr<CharacterRenderer> characterRenderer;
    std::unique_ptr<WMORenderer> wmoRenderer;
    std::unique_ptr<M2Renderer> m2Renderer;
    std::unique_ptr<M2Renderer> skyboxModelRenderer_;
    /// The last zone a terrain chunk actually named. Many chunks carry an area
    /// id of zero, and a tile being loaded carries none at all, so the lookup
    /// answers "do not know" often - and answering from somewhere else instead
    /// made the zone flip at chunk boundaries while walking. Mutable because
    /// getCurrentZoneId() is const and this is a cache of what it last learnt.
    mutable uint32_t lastResolvedZoneId_ = 0;
    /// The map that answer belongs to, so it is dropped on a
    /// continent change rather than held across one.
    mutable uint32_t lastResolvedZoneMapId_ = 0xFFFFFFFFu;

    /// The client's sky models that are up, one instance each, faded
    /// by the weight LightingManager gives them. See updateSkyboxLayers.
    struct SkyLayerInstance {
        std::string path;
        uint32_t instanceId = 0;
    };
    std::vector<SkyLayerInstance> skyLayers_;
    /// The light's sky model has an instance to draw.
    [[nodiscard]] bool skyLayerDrawn(const std::string& lightPath) const;
    /// Sky models already uploaded, by path, so one that fades out and back in
    /// is not read off disk again.
    std::unordered_map<std::string, uint32_t> loadedSkyModels_;
    /// Sky paths that did not resolve to a usable model, so a failing path is
    /// not read off disk again on every frame it is wanted.
    std::unordered_set<std::string> failedSkyboxPaths_;
    /// The client's stars (Environments\\Stars\\stars.mdl), a sky model of
    /// their own. The client draws them first, under the dome, the sun, the
    /// moons and the clouds, where the LightSkybox models go on top of all of
    /// it - so they have a renderer of their own rather than a slot in
    /// skyboxModelRenderer_.
    std::unique_ptr<M2Renderer> starsModelRenderer_;
    uint32_t starsInstanceId_ = 0;
    bool starsModelTried_ = false;
    /// How much of the stars shows this frame, 0 when the client would not
    /// draw them (daynight::starsAlpha).
    float starsAlpha_ = 0.0f;
    std::unique_ptr<Minimap> minimap;
    std::unique_ptr<WorldMap> worldMap;
    std::unique_ptr<QuestGiverMarkers> questGiverMarkers_;
    std::unique_ptr<FootprintRenderer> footprintRenderer;
    std::unique_ptr<BlobShadowRenderer> blobShadowRenderer;
    std::vector<blob_shadow::Caster> blobCasters_;
    struct SelectionCircle {
        glm::vec3 position{0.0f};
        float radius = 0.0f;
        glm::vec4 color{0.0f};
    };
    std::optional<SelectionCircle> selectionCircle_;
    uint64_t selectionTarget_ = 0;
    uint64_t petPulseGuid_ = 0;
    int petPulseMs_ = 0;
    std::optional<std::pair<glm::vec3, float>> moveMarker_;
    glm::vec4 selectionColor_{0.0f};
    SelectionCirclePlace selectionCirclePlace_;
    struct SpellTargetCircle {
        glm::vec3 position{0.0f};
        float radius = 0.0f;
        bool unacceptable = false;
    };
    std::optional<SpellTargetCircle> spellTargetCircle_;
    std::optional<game::vehicle_aim_arc::Preview> aimPreview_;
    /// The sky draws its own sun and moons this frame (not under a sky model
    /// that hides them); the volumetric light's sun and moon only then (T670).
    bool skyBodiesShown_ = true;
    std::unique_ptr<VehicleAimArcRenderer> aimArc_;
    std::array<uint32_t, 2> aimImpactInstances_{};
    std::array<std::string, 2> aimImpactInstancePaths_;
    std::unordered_map<std::string, bool> aimImpactModelExists_;
    /// The impact models stood, moved or taken away for aimPreview_.
    void updateAimImpactModels();
    audio::AudioCoordinator* audioCoordinator_ = nullptr;  // Owned by Application
    std::unique_ptr<AnimationController> animationController_;  // §4.2
    std::unique_ptr<game::ZoneManager> zoneManager;
    // Shadow mapping (Vulkan)
    /// The side of one cascade's tile of the shadow atlas, as it is built now.
    /// With one cascade the atlas is this square and nothing else, which is
    /// the single map this renderer always had.
    ///
    /// It starts at the quality level's size, chosen before the per-frame
    /// resources are built. The shadow resolution setting can raise it from
    /// there mid-session: setShadowResolutionScale asks, and the next frame
    /// starts by rebuilding the atlas (applyPendingShadowMapSize). The cascade
    /// count is changed the same way. Only the images, their views and
    /// framebuffers are rebuilt, after the device is idle - the render pass,
    /// the sampler and the casters' pipelines do not depend on the size, the
    /// viewports are set when the pass is recorded, and the shaders read the
    /// tiles and their texel sizes from the per-frame block each frame.
    uint32_t SHADOW_MAP_SIZE = 4096;
    /// Cascades: concentric squares centred on the player, each its own tile
    /// of one depth atlas. One is the single map as it always was, two (the
    /// default) put a fine tile over the ground the camera is near, three
    /// split that once more. See computeLightSpaceMatrix and shadow_csm.glsli.
    static constexpr int kMaxShadowCascades = 3;
    /// How many cascades the atlas is built for now.
    int shadowCascadeCount_ = 2;
    /// What the shadow cascades setting last asked for, built or not.
    int shadowCascadesWanted_ = 2;
    /// The resolution setting's step, kept so a cascade change can work the
    /// tile out again from it.
    int shadowResolutionStep_ = 0;
    /// A cascade count asked for and not built yet; 0 when nothing is
    /// waiting. Goes with pendingShadowMapSize_.
    int pendingShadowCascades_ = 0;
    /// The atlas the tiles are laid out in: N by N for one cascade, 2N by N
    /// for two and 2N by 2N for three, the fourth quarter unused.
    /// The tiles lie in one row when the device takes an atlas that wide, and
    /// two across otherwise. Three in a row leave no quarter of the atlas
    /// empty: at 8192 a tile that quarter was 256 MB cleared every frame for
    /// nothing, 0.6 ms of a 2070's bandwidth, and held twice over.
    bool shadowAtlasInRow(int cascades, uint32_t tile) const {
        return static_cast<uint64_t>(tile) * static_cast<uint32_t>(cascades) <= shadowAtlasMaxWidth_;
    }
    uint32_t shadowCascadeBlockWidth(int cascades, uint32_t tile) const {
        if (shadowAtlasInRow(cascades, tile)) return tile * static_cast<uint32_t>(cascades);
        return cascades > 1 ? tile * 2 : tile;
    }
    uint32_t shadowCascadeBlockHeight(int cascades, uint32_t tile) const {
        if (shadowAtlasInRow(cascades, tile)) return tile;
        return cascades > 2 ? tile * 2 : tile;
    }
    /// The units' tile (shadow_unit_tile.hpp) beside the cascades' block, with
    /// shadowUnitSide_ for its side: where it goes and the atlas both make.
    shadow_unit_tile::Placement shadowUnitPlacement(int cascades, uint32_t tile) const {
        return shadow_unit_tile::place(shadowCascadeBlockWidth(cascades, tile),
                                       shadowCascadeBlockHeight(cascades, tile), tile, cascades,
                                       shadowAtlasInRow(cascades, tile), shadowUnitSide_,
                                       shadowAtlasMaxWidth_, shadowAtlasMaxHeight_);
    }
    uint32_t shadowAtlasWidth(int cascades, uint32_t tile) const {
        return shadowUnitPlacement(cascades, tile).atlasW;
    }
    uint32_t shadowAtlasHeight(int cascades, uint32_t tile) const {
        return shadowUnitPlacement(cascades, tile).atlasH;
    }
    /// The units' tile's side for this many cascades of this tile at the
    /// shadow distance now: 0 where the finest cascade is fine enough alone.
    uint32_t shadowUnitSideFor(int cascades, uint32_t tile) const;
    /// The units' tile's side the atlas is built (or about to be built) with;
    /// 0 for none.
    uint32_t shadowUnitSide_ = 0;
    /// The widest atlas the device draws into: image, framebuffer and
    /// viewport limits, read at initialisation.
    uint32_t shadowAtlasMaxWidth_ = 4096;
    /// And the tallest.
    uint32_t shadowAtlasMaxHeight_ = 4096;
    /// The largest tile allowed with two or more cascades: an 8192 tile is
    /// already a 16384 by 8192 atlas, 512 MB, twice over for the frames in
    /// flight.
    static constexpr uint32_t kMaxCascadeTileSize = 8192;
    /// One cascade as this frame draws and reads it.
    struct ShadowCascade {
        glm::mat4 lightSpace{0.0f};  ///< world to the cascade's clip space, what the casters draw with
        glm::mat4 atlas{0.0f};       ///< world to atlas UV and depth, what the shaders read with
        glm::vec3 center{0.0f};      ///< texel-snapped, as the casters cull around it
        float halfExtent = 0.0f;     ///< yards from the centre to a side
        float texelWorld = 0.0f;     ///< one texel of its tile, in yards
        VkRect2D tile{};             ///< where it is drawn in the atlas
    };
    ShadowCascade shadowCascades_[kMaxShadowCascades];
    /// How many of shadowCascades_ this frame filled; 0 before the player has
    /// a position, when the shadow pass is skipped.
    int activeShadowCascades_ = 0;
    /// The units' own tile this frame (shadow_unit_tile.hpp): the cascades'
    /// light, kHalfExtent about the player. Read only while
    /// shadowUnitTileActive_.
    ShadowCascade shadowUnitTile_{};
    bool shadowUnitTileActive_ = false;
    /// Works out the tile for the wanted cascade count and resolution step
    /// and leaves it for the next frame to build.
    void requestShadowAtlas();
    /// The quality level's side, and the smallest the resolution setting
    /// offers: its steps are this, twice, four and eight times it.
    uint32_t shadowMapBaseSize_ = 4096;
    /// setTextureMagnification's mode, handed to the shaders in viewPos.w.
    int textureMagnification_ = 1;
    /// setLowCostShading; see there.
#ifdef WOWEE_MOBILE
    bool lowCostShading_ = true;
#else
    bool lowCostShading_ = false;
#endif
    /// A side asked for and not built yet; 0 when nothing is waiting.
    uint32_t pendingShadowMapSize_ = 0;
    /// The largest side the resolution setting goes to. Each doubling is four
    /// times the memory: at 16384 a map is 1 GB, two in flight are 2 GB,
    /// and past that is more than a player choosing "sharper" expects to pay.
    static constexpr uint32_t kMaxShadowMapSize = 16384;
    void setShadowMapSize(uint32_t side) {
        // Powers of two between 512 and 4096: the quality slider has five
        // steps and these are they.
        shadowMapBaseSize_ = std::clamp(side, 512u, 4096u);
        SHADOW_MAP_SIZE = shadowMapBaseSize_;
    }
    /// The largest tile side for this many cascades: kMaxShadowMapSize for
    /// one and kMaxCascadeTileSize for more, or less where the device cannot
    /// make or draw into an atlas that large.
    uint32_t maxShadowMapSize(int cascades) const;
    /// The per-frame-slot atlases, views and framebuffers, for
    /// shadowCascadeCount_ tiles of SHADOW_MAP_SIZE. shadowRenderPass has to
    /// exist first. On failure what was made is left for
    /// destroyShadowMapImages.
    bool createShadowMapImages();
    void destroyShadowMapImages();
    /// Binding 1 of every per-frame set, and the fog's own, after the views
    /// have been made again.
    void writeShadowMapBindings();
    /// Rebuilds the atlas at pendingShadowMapSize_ and pendingShadowCascades_.
    /// Between frames only.
    void applyPendingShadowMapSize();
    // The shadow atlas, one for both frames in flight (user memory item (4)).
    // Frame N's write waits for frame N-1's reads: the shadow pass's first
    // barrier has the readers' stages (fragment, compute) as its source, and a
    // barrier orders against everything submitted before it on the one queue.
    VkImage shadowDepthImage = VK_NULL_HANDLE;
    VmaAllocation shadowDepthAlloc = VK_NULL_HANDLE;
    VkImageView shadowDepthView = VK_NULL_HANDLE;
    VkSampler shadowSampler = VK_NULL_HANDLE;
    VkRenderPass shadowRenderPass = VK_NULL_HANDLE;
    VkFramebuffer shadowFramebuffer = VK_NULL_HANDLE;
    VkImageLayout shadowDepthLayout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    /// The atlas was made 1x1 because dynamic shadows were off (memory item
    /// (4)): nothing samples its content then - every reader checks
    /// shadowParams.x, and the ray traced lighting casts the units itself
    /// (unitMapRadius 0) - but it stays bound, so it has to exist.
    bool shadowAtlasMinimal_ = false;
    /// The outer cascade's clip-space matrix, zero before the player has a
    /// position; the cascades themselves are in shadowCascades_.
    glm::mat4 lightSpaceMatrix = glm::mat4(1.0f);
    /// The outer cascade's centre.
    glm::vec3 shadowCenter = glm::vec3(0.0f);
    bool shadowCenterInitialized = false;
    bool shadowsEnabled = false;
    float shadowDistance_ = 300.0f;  // Shadow frustum half-extent (default: 300 units)
    float viewDistance_ = 1277.0f;
    /// The far clip the world is drawn to: the setting held to this map's limit
    /// (daynight::clientFarClip), and the map it was worked out for, so a map
    /// change reapplies it.
    float farClip_ = 1200.0f;
    uint32_t farClipMapId_ = 0;
    /// The last SMSG_WEATHER handed to the weather (GameHandler::getWeatherSerial).
    uint32_t weatherSerialSeen_ = 0;
    /// The camera in an interior WMO group this frame: only the rain's rings
    /// on water (rain_ripple) are left out; the weather itself is drawn, kept
    /// out of buildings and caves by its drops' ground (see update).
    bool weatherIndoors_ = false;
    /// Weather::lightValue as this frame's lighting took it.
    float weatherLight_ = 0.0f;
    /// A thunderstorm's strikes (lightning_flash.hpp), the flash this frame's
    /// lighting took (0 indoors), and its share of the per-frame ambient.
    lightning_flash::Scheduler lightningFlash_;
    float lightningFlashValue_ = 0.0f;
    glm::vec3 lightningAmbientFrame_{0.0f};
    void applyFarClip(uint32_t mapId);
    bool sharpStars_ = false;
    struct WmoSurfaceDetail {
        bool normalMaps = false;
        float strength = 0.8f;
    } wmoSurfaceDetail_;
    float groundClutterDensity_ = 1.0f;   ///< setGroundClutterDensity
    float groundClutterDistance_ = -1.0f; ///< setGroundClutterDistance; below 0 not set
    float diagTerrainFurthest_ = -1.0f;
    float diagM2Furthest_ = -1.0f;


public:
    // Character preview registration (for off-screen composite pass)
    void registerPreview(CharacterPreview* preview);
    void unregisterPreview(CharacterPreview* preview);
    /// A UI model frame's view (model_frame_view.hpp), drawn with the
    /// previews outside the scene's passes.
    void registerModelFrame(class ModelFrameView* view);
    void unregisterModelFrame(class ModelFrameView* view);

    /// Whether the lighting reads the shadow map. Off, as the client's
    /// extShadowQuality 0 is, the casters are still drawn - skipping them is
    /// the path that lost the device - and only the shaders stop applying it.
    /// A change remakes the atlas between frames: full size on, 1x1 off.
    void setShadowsEnabled(bool enabled) {
        if (enabled == shadowsEnabled) return;
        shadowsEnabled = enabled;
        requestShadowAtlas();
    }
    bool areShadowsEnabled() const { return shadowsEnabled; }
    /// Rebuilds the atlas next frame where the distance gives the units a
    /// tile of their own, or takes it away (shadowUnitSideFor).
    void setShadowDistance(float dist);
    float getShadowDistance() const { return shadowDistance_; }
    /// The shadow map's side as a step above the quality level's: 0 is that
    /// size, 1 twice it and 2 four times it, held to maxShadowMapSize().
    /// Applied at the start of the next frame. With cascades the step is the
    /// side of each cascade's tile, held to kMaxCascadeTileSize.
    void setShadowResolutionScale(int step);
    /// The way sunlight travels for the shadow map and the mist's shafts:
    /// from the sun as the sky draws it while it is up, the light's own
    /// direction otherwise.
    [[nodiscard]] glm::vec3 sunTravelDirection() const;
    /// How many shadow cascades, 1 to kMaxShadowCascades. Rebuilds the atlas
    /// at the start of the next frame, as the resolution does.
    void setShadowCascadeCount(int count);
    int getShadowCascadeCount() const { return shadowCascadeCount_; }
    /// How a magnified texture is filtered: 0 bilinear (the client's),
    /// 1 cubic B-spline. See texture_filter.glsli.
    void setTextureMagnification(int mode) { textureMagnification_ = std::clamp(mode, 0, 1); }
    /// The cheaper per-pixel paths: magnified textures bilinear whatever the
    /// close-up filtering setting (the B-spline is four more fetches a layer),
    /// and the sun's shadow filtered with four taps rather than nine
    /// (shadow_csm.glsli). The settings panel turns it on with the Low preset;
    /// on Android it is always on, whatever is asked. High and Ultra on a
    /// desktop never take it.
    void setLowCostShading(bool on);
    /// Starts a pass ablation run (pass_ablation.hpp) as WOWEE_PASS_ABLATION
    /// does at start-up, for a device with no environment to set: /perf
    /// ablate. A tiler's timestamps put the whole scene pass on its first
    /// mark - terrain - so this is what measures a pass there. False while
    /// one is already running.
    bool startPassAblation();
    /// The last finished run's table; empty before one has finished.
    [[nodiscard]] const std::string& passAblationReport() const { return passAblationReportText_; }
    [[nodiscard]] bool lowCostShading() const { return lowCostShading_; }
    /// The graphics preset as the settings panel names it, for qualitySummary.
    void setGraphicsPresetLabel(std::string label) { graphicsPresetLabel_ = std::move(label); }
    /// The settings in force, as one line (quality_summary.hpp): the preset,
    /// the resolution the world is drawn at against the screen's, the
    /// upscaler, MSAA, FXAA, shadows, view distance and low-cost shading.
    /// /perf shows it over its table, and the ablation report starts with it.
    [[nodiscard]] std::string qualitySummary() const;
    /// The memory report /mem prints: the process, the Vulkan heaps, and
    /// the ray tracing's owners. One line each.
    /// The /mem report. `extra`: owners the renderer cannot see (the Lua
    /// state, the audio caches), listed with the world's.
    [[nodiscard]] std::vector<std::string> memoryReport(const std::vector<MemoryEntry>& extra = {}) const;
    /// The same as entries: the process, its heaps, Vulkan's, every owner.
    [[nodiscard]] std::vector<MemoryEntry> memoryOwners(const std::vector<MemoryEntry>& extra = {}) const;
    [[nodiscard]] std::vector<MemoryEntry> memoryOfWorld(const std::vector<MemoryEntry>& extra) const;
    [[nodiscard]] std::vector<MemoryEntry> memoryOfRt() const;
    /// The render targets, for /mem: the scene's depth / MSAA / depth resolve,
    /// the swapchain (its images are the driver's: an estimate from extent and
    /// format), the post-process passes' targets, the screen passes' targets
    /// and the shadow atlas. Main thread only (a resize remakes them).
    void renderTargetMemory(std::vector<MemoryEntry>& out) const;
    /// The memory in use and to spare now (rt_memory_guard.hpp). Overridden
    /// for testing by WOWEE_FAKE_GPU_FREE_MB (the graphics budget left),
    /// WOWEE_FAKE_AVAIL_MB (the system's available RAM) and WOWEE_FAKE_UNIFIED.
    [[nodiscard]] rt_memory::Snapshot memorySnapshot() const;
    /// What the ray tracing holds now, GPU and CPU, in bytes.
    [[nodiscard]] uint64_t rtHeldBytes() const;
    [[nodiscard]] bool rtTracingActive() const;
    /// The ray tracing refused, switched off or offered to be, for want of
    /// memory - once: the screen shows it, and saves the setting off when it
    /// was switched off.
    std::optional<rt_memory::Refusal> takeRtMemoryRefusal() {
        auto r = rtRefusal_;
        rtRefusal_.reset();
        return r;
    }
    /// The system said it is short of memory (SDL_EVENT_LOW_MEMORY: Android's
    /// onLowMemory, and onTrimMemory at its critical levels; iOS's memory
    /// warning). The next update frees what loads again on its own: the asset
    /// file cache and the creature models nothing draws.
    void noteSystemLowMemory();
    /// When the last such warning came (seconds on the renderer's clock; far
    /// in the past when none did). Application::releaseMemoryForSystem frees
    /// the rest once per warning, the world load included.
    [[nodiscard]] double systemLowMemoryAt() const { return systemLowAt_.load(); }
    uint32_t getShadowMapSize() const { return SHADOW_MAP_SIZE; }
    void setViewDistance(float distance);
    float getViewDistance() const { return viewDistance_; }
    /// A map entered: the far clip it allows, before its ground is streamed in.
    /// Taken by the first frame drawn in it alone, the load asked the last
    /// map's: Northrend came in to Kalimdor's 791 yards and the rest after the
    /// loading screen, and Kalimdor to Northrend's.
    void enterMap(uint32_t mapId) {
        if (mapId != farClipMapId_) applyFarClip(mapId);
    }
    /// What the world is actually drawn to on this map: the view distance held
    /// to 791 yards before map 530 and 1583 from it.
    float getFarClip() const { return farClip_; }
    /// The .wdl horizon (nullptr before the renderer is up).
    const HorizonRenderer* getHorizon() const { return horizon_.get(); }
    /// Draw the client's own point stars in place of the sky model's baked
    /// star layer, which is a 256x256 compressed texture stretched across the
    /// whole dome. See Renderer::setSharpStars.
    /// WOWEE_VIEW_DIAG=1: one line naming how far terrain and doodads each
    /// actually drew, so the two can be compared rather than reasoned about.
    void logViewDistanceDiag();
    void setSharpStars(bool enabled);
    bool areSharpStars() const { return sharpStars_; }
    /// The buildings' surface bumps (normal maps).
    /// Kept here and handed to the WMO renderer whenever one is made, so the
    /// first world load builds its buildings with the saved setting: the game
    /// screen that used to apply it does not run until that load is over.
    void setWmoSurfaceDetail(bool normalMaps, float strength);
    /// The ground clutter settings (Graphics: Ground clutter, its distance).
    /// Held here as well as given to the terrain manager and the M2 renderer,
    /// which are made with the first world: set before it - from settings.cfg
    /// at startup - they reach the tiles the login loads, not only the ones
    /// that stream in after the game screen first draws.
    void setGroundClutterDensity(float scale);
    void setGroundClutterDistance(float yards);
    /// Fog lit by the sun through the shadow map and by nearby torches: 0 is
    /// off, 1-3 the volume's resolution. Applied at the start of the next
    /// frame. See VolumetricFog.
    void setVolumetricFogQuality(int quality);
    /// Light seen in the air: the sun's and the moon's shafts through
    /// openings and the glow round lamps, fires and lava. 0 off, 1 low, 2
    /// high (volumetric_light::Quality). See VolumetricLight.
    void setVolumetricLightQuality(int quality);
    /// Rays per lamp of the volumetric light, 1-5 (Detail, "VL lamp rays";
    /// volumetric_light::withLampRays).
    void setVolumetricLightLampRays(int rays);
    /// Whether the debug view "Volumetric light only" (Debug Graphics, "Show
    /// instead of the picture", kVolumetricLightOnlyView) is on screen: the
    /// volumetric light alone over black, ten times as bright
    /// (volumetric_light::debugViewColor), the interface and minimap as they
    /// are. Nothing while the volumetric light is off. The names over heads
    /// are world text: while the view is shown they are left out, or their
    /// depth ended the light's rays and they stood black in it.
    [[nodiscard]] bool volumetricLightDebugViewShown() const;
    /// Ray traced lighting: 0 off, 1 sun shadows, 2 + ambient occlusion,
    /// 3 + multi-bounce diffuse from a probe volume. See RtLighting.
    void setRtLightingMode(int mode);
    /// The ray tracing's pipelines and scene, ready before the loading screen
    /// lets go (RtLighting::warmUp).
    /// `betweenChunks` runs between the scene upload's chunks (RtScene::uploadAllPending).
    void warmUpRayTracing(const std::function<void()>& betweenChunks = {});
    /// Why the ray traced lighting cannot run on this device at the current
    /// sample count, in the words the settings show; empty when it can. The
    /// mode asked for is then held at off (setRtLightingMode).
    [[nodiscard]] std::string rtUnavailableReason(bool german = false) const;
    /// The trace's size per axis as a fraction of the scene's, 0.1 to 1
    /// (RtLighting::setTraceScale); WOWEE_RT_FULLRES=0/1 holds it at 0.5 / 1
    /// whatever this says.
    void setRtTraceScale(float scale);
    /// The lamps' wider wrap (Ray Tracing, "Softer lamp light"; rt_lamp_wrap.hpp).
    void setRtSoftLamps(bool softer) { rtSoftLamps_ = softer; }
    void setRtRealisticFalloff(bool on) { rtRealisticFalloff_ = on; }
    /// Debug Graphics (a WoWee-only view): the left half of the picture with
    /// the ray tracing, the right half as without it.
    void setRtSplitView(bool split) { rtSplitView_ = split; }
    /// Point lights shadowed by their own model's faces turned toward them
    /// (a WoWee-only option; rt_trace's rtFixtureFacesOnly).
    void setRtPointSelfShadow(bool on) { rtPointSelfShadow_ = on; }
    void setRtUnitSelfShadow(bool on) { rtUnitSelfShadow_ = on; }
    /// Debug Glow: the glow pulse's and the fire flicker's strength, percent.
    void setRtPulseStrengths(int glowPulsePercent, int fireFlickerPercent, int modelFlickerPercent,
                             int glowAnimationPercent);
    /// Ray Tracing, "Point lights per particle light" (rt_particle_lights.hpp).
    void setRtParticleLights(int n);
    /// The Ray Tracing page's "Minimum brightness (%)" (rt_min_brightness.hpp).
    void setRtMinBrightness(int percent) { rtMinBrightnessPercent_ = percent; }
    /// The Ray Tracing page's "RT light distance (%)" (rt_light_reach.hpp).
    void setRtLightReach(int percent) { rtLightReachPercent_ = percent; }
    /// The Ray Tracing page's two "Normal blend" angles (rt_normal_blend.hpp).
    void setRtNormalBlend(int keepDegrees, int faceDegrees) {
        rtNormalKeepDeg_ = keepDegrees;
        rtNormalFaceDeg_ = faceDegrees;
    }
    /// How far the eye may brighten a dark view (percent over one) and how
    /// long it takes to adapt to the dark (seconds); eye_adaptation::paramsFor.
    /// The sensitivity narrows the neutral band (percent, 0 as it is).
    void setEyeAdaptation(int brighteningPercent, float seconds, int sensitivityPercent = 0);
    /// Rays a pixel of each kind (Ray Tracing settings; RtLighting::FrameInputs::rays).
    void setRtRaysPerPixel(const RtRaysPerPixel& rays) { rtRays_ = rays; }
    /// The lighting's adjustable strengths (Settings > Debug Graphics). The
    /// defaults match the settings' (settings_schema.cpp), in fractions of
    /// their percent; 1 is each part as it comes. The ray traced ones act only where
    /// the ray tracing has a result; the rest act with it off too.
    struct LightingTune {
        // Light.
        float ambient = 1.0f;           ///< the zone's ambient light, the base every surface starts from
        float sun = 1.0f;               ///< the sun's (or moon's) direct light
        float bakedLight = 1.0f;        ///< interiors' vertex colours, doodads' and units' floor colours
        float pointLights = 1.0f;       ///< ray traced: the torches', lamps' and fires' light
        float bounce = 0.5f;            ///< ray traced: the probes' bounced light (Full mode)
        /// Ray traced, per kind of point light (rt_lights::Source): its
        /// colour, and its falloff window's start and end.
        float sourceIntensity[7] = {1.0f, 1.0f, 1.0f, 0.3f, 1.0f, 0.3f, 1.1f};
        float sourceReach[7] = {1.5f, 1.5f, 1.5f, 1.0f, 1.0f, 1.0f, 1.5f};
        /// Ray traced, inside: a baked colour (an interior's vertex colours, a
        /// doodad's MODD colour, a unit's floor colour) shows at
        /// interiorBase + (1 - interiorBase) x lit, lit the point lights'
        /// shadowed light there over interiorFullAt, at most 1
        /// (rt_gbuffer.glsli rtInteriorShade). 1 leaves the bake as painted.
        float interiorBase = 0.2f;
        float interiorFullAt = 1.0f;
        /// Ray traced: the most light the point lights, glows and lava
        /// together add to a place, its brightest channel, the hue kept
        /// (rt_gbuffer.glsli rtCapLight). 0: no limit.
        float maxLight = 1.0f;  // Debug Lights default 100%
        /// Ray traced: how many point lights a frame keeps at most, the most
        /// important of a crowded view's (rt_lights::lightLimit).
        int lightCountLimit = 512;  // rt_lights::kDefaultLightLimit
        // Shadows.
        float shadowStrength = 0.7f;   ///< ray traced: how much of the light a shadow takes
        float tracedSunShadow = 1.0f;   ///< ray traced: how much of the traced sun shadows shows
        float mapSunShadow = 1.0f;      ///< the shadow map's sun shadows (with or without ray tracing)
        float pointShadow = 0.7f;       ///< ray traced: the point lights' shadows
        float bakedLampShadow = 1.0f;   ///< ray traced: how much of a baked colour a lamp's shadow takes
        float occlusion = 1.0f;         ///< ray traced: ambient occlusion
        float bakedTerrainShadow = 1.0f;  ///< how much of the terrain's painted shadow (MCSH) shows
        float blobShadow = 1.0f;        ///< the round shadows under units (shadows off, ray tracing off)
        // The volumetric light (volumetric_light::tunedScatter): the sun's,
        // the moon's and the lamps' scatter, 1 the base, 2 by default as
        // the Debug Glow sliders (user 2026-11-27), the lamps 5.
        float volumetricSun = 2.0f;
        float volumetricMoon = 2.0f;
        float volumetricLights = 5.0f;
        // How many frames the volumetric light's history averages over,
        // 1-60 (volumetric_light::historyWeight; Debug Glow dbgvlhistory).
        int volumetricHistoryFrames = 20;
    };
    void setLightingTune(const LightingTune& tune) { lightingTune_ = tune; }
    const LightingTune& lightingTune() const { return lightingTune_; }
    /// What the surfaces show instead of themselves, for looking at the ray
    /// traced lighting's parts (rt_lighting.glsli, rt_apply.glsli): 0 nothing,
    /// 1-4 the probe volume's, 5 the traced sun, 6 the point lights, 7 the
    /// traced occlusion, 8 the length of the traced history, 9 how well each
    /// pixel found its own surface in the trace. WOWEE_GI_DEBUG, when set, wins.
    /// kVolumetricLightOnlyView is no traced view: it shows the volumetric
    /// light alone (volumetricLightDebugViewShown) and the surfaces as they are.
    void setRtDebugView(int view) {
        volumetricLightDebugView_ = view == kVolumetricLightOnlyView;
        rtDebugView_ = volumetricLightDebugView_ ? 0 : view;
    }
    /// The view of the lights' kinds (rt_light_kinds.hpp): whether it is
    /// shown, and this frame's traced lights - where each is and what gave
    /// it (rt_lights::Source) - for the interface's dots and legend.
    struct RtLightMarker {
        glm::vec3 position{0.0f};
        uint8_t source = 0;
    };
    [[nodiscard]] bool rtLightKindViewShown() const { return rtLightKindView_; }
    [[nodiscard]] const std::vector<RtLightMarker>& rtLightMarkers() const { return rtLightMarkers_; }
    /// The traced point lights near the camera as the last frame had them
    /// (U24: the MCP server's rt_lights): each as gathered - its kind, its
    /// source, where, its final strength and reach, a fire's visible flame
    /// share - and what the budget made of it: kept as it is at a rank,
    /// merged into its source's one light at a rank (U21), or dropped (-1).
    struct RtLightDiagEntry {
        glm::vec3 position{0.0f};
        glm::vec3 color{0.0f};
        float attenuationStart = 0.0f;
        float attenuationEnd = 0.0f;
        float flameShare = -1.0f;
        float cardPulse = 1.0f;
        uint32_t group = 0;
        uint8_t source = 0;
        int rank = -1;
        bool merged = false;
        /// Why selectLights left it out before any budget
        /// (rt_lights::LightDrop), 0 where it did not.
        uint8_t drop = 0;
    };
    struct RtLightDiag {
        uint64_t frame = 0;
        glm::vec3 eye{0.0f};
        float range = 0.0f;   ///< the lights' distance (Ray Tracing page)
        float radius = 0.0f;  ///< what of them is listed
        size_t gathered = 0;  ///< before the budget
        size_t kept = 0;
        size_t limit = 0;
        std::vector<RtLightDiagEntry> lights;  ///< within the radius, nearest first
        /// Per source group: lights keepOneLightPerPlace folded into another
        /// light standing in the same place (only where it did).
        std::unordered_map<uint32_t, uint16_t> placeJoined;
    };
    /// The listed lights' ranks among the kept and their order, nearest
    /// first, are worked out here, when asked, from the frame's lists.
    struct VlLampOffer {
        float score = 0.0f;
        float peak = 0.0f;
        float distance = 0.0f;
        bool taken = false;
    };
    struct VlLampDiag {
        bool fromRt = false;
        size_t offered = 0;
        size_t glowing = 0;
        const VolumetricLight* light = nullptr;
        const std::vector<VlLampOffer>* offers = nullptr;
    };
    [[nodiscard]] VlLampDiag volumetricLampDiag() const {
        return {vlDiagFromRt_, vlDiagOffered_, vlDiagGlowing_, volumetricLight_.get(), &vlDiagOffers_};
    }
    [[nodiscard]] const RtLightDiag& rtLightDiag() const {
        finishRtLightDiag();
        return rtLightDiag_;
    }
    /// The eye adaptation's exposure this frame (1 where it is off) and the
    /// log2 luminance the eye is adapted to.
    [[nodiscard]] float eyeExposure() const;
    [[nodiscard]] float eyeAdaptedLog2() const;
    /// The share of the eye's measured view lava or slime fills, as last
    /// measured and as its floor follows it (eye_self_lit.hpp).
    [[nodiscard]] float eyeSelfLitShare() const;
    [[nodiscard]] float eyeSelfLitShareEased() const;
    /// The time of day the world is lit at, in hours (0-24), instead of the
    /// server's; negative for the server's own (Settings > Debug Graphics,
    /// WOWEE_GAME_TIME). Only what is drawn: the server's clock is left alone.
    void setGameTimeOverride(float hours) { gameTimeOverride_ = hours; }
    /// The Debug Time override in hours, or below 0 with none (/gps).
    [[nodiscard]] float getGameTimeOverride() const { return gameTimeOverride_; }
    /// /timewarp: the drawn time of day runs through `args.days` in-game
    /// days in `args.seconds` of real time, from the time drawn now; then
    /// its own clock again. Only what is drawn. Returns the hour it starts at.
    float startTimeWarp(const time_warp::Args& args);
    /// Whether a /timewarp is running.
    [[nodiscard]] bool timeWarpRunning() const { return timeWarp_.has_value(); }
    /// A multiplier on how thick that air is; 1 is the default mist.
    void setVolumetricFogDensity(float density) { volumetricFogDensity_ = glm::clamp(density, 0.0f, 3.0f); }
    /// Rays streaming from the sun across the finished picture. See SunShafts.
    void setSunShaftsEnabled(bool enabled) { sunShaftsEnabled_ = enabled; }
    /// The client's full-screen glow, ffxGlow (on by default where shaders
    /// are supported). See ScreenEffects.
    void setScreenGlowEnabled(bool enabled) { screenGlowEnabled_ = enabled; }
    /// No ScreenEffect row: the glow, no light slot, no sounds (on a worldport
    /// and the world's teardown). The player's row is chosen again when there
    /// is a player to choose it for, its fades started over.
    void resetScreenEffect() {
        screenEffectState_.select(nullptr);
        screenEffectLightOverride_ = -1;
        screenEffectAmbience_ = 0;
        screenEffectZoneMusic_ = 0;
    }
    /// Yards about the stream focus whose tiles are loaded for the far
    /// clip, and kept (rendering/terrain_stream_set.hpp).
    float getTerrainLoadReach() const;
    float getTerrainUnloadReach() const;
    /// Which .wdl horizon tiles have their ground in (HorizonRenderer::render).
    std::function<bool(int, int)> horizonGroundIn() const;
    void setMsaaSamples(VkSampleCountFlagBits samples);

    // Post-process pipeline API - delegates to PostProcessPipeline (§4.3)
    PostProcessPipeline* getPostProcessPipeline() const;
    void setTemporalUpscalingEnabled(bool enabled);
    /// FSR 3 frame generation (frame_generation.hpp): AMD's swap chain from
    /// the next frame on. It needs the temporal path's depth and motion
    /// vectors, which the settings panel turns on with it - without an
    /// upscaler at the display's size (TemporalUpscaler::None).
    void setFrameGenerationEnabled(bool enabled);
    [[nodiscard]] bool frameGenerationEnabled() const;
    /// Why it cannot run here; empty where it can.
    [[nodiscard]] std::string frameGenerationUnavailableReason(bool german = false) const;

    /// Off (the default): the client's own liquid (WaterRenderer's client
    /// path). On: this client's procedural water, with its reflection pass and
    /// refraction copy. The client's 'specular' option: water drawn as
    /// psLiquidWater rather than NoSpec, the terrain's "_s.blp" textures and
    /// highlight. As in the client it takes effect "on restart": the value is
    /// latched when the terrain and water renderers are made, and a later
    /// change waits for the next start.
    void setClientSpecular(bool on) { pendingClientSpecular_ = on; }
    [[nodiscard]] bool clientSpecular() const { return clientSpecular_; }

    /// The Texture compression setting: character textures loaded from here
    /// on in block formats (CharacterRenderer::setTextureCompression).
    void setTextureCompression(bool on);
    /// Why the setting can do nothing on this device - it samples no BC
    /// formats, as most phones' GPUs do not - or empty where it can.
    [[nodiscard]] std::string textureCompressionUnavailableReason(bool german = false) const;

private:
    bool textureCompression_ = false;
    void applyMsaaChange();
    bool updateSkyboxLayers();
    uint32_t loadSkyboxModel(const std::string& path);
    /// Reads, parses and uploads one sky model into `target`; 0 on failure.
    uint32_t uploadSkyModel(M2Renderer& target, const std::string& path);
    /// The stars model at the eye, faded by the client's star clock.
    void updateStarsModel(float deltaTime);
    VkSampleCountFlagBits pendingMsaaSamples_ = VK_SAMPLE_COUNT_1_BIT;
    bool msaaChangePending_ = false;
    /// The VkContext swapchain generation the swapchain-sized resources were
    /// last built for. A rebuild made outside beginFrame - the loading screen
    /// does its own, and a resume rebuilds the surface under everything -
    /// moves the context's count past this and beginFrame rebuilds them too.
    uint64_t swapchainResourcesGeneration_ = 0;
    void rebuildSwapchainSizedResources();
    /// What the frame's shadow pass draws, worked out on the main thread in
    /// beginFrame: the image and its layout, the cascades, the renderers, and
    /// the prologue it is recorded into (VkContext::getFramePrologue). The
    /// recording itself happens later - on a worker launched by renderWorld,
    /// or on the main thread in endFrame when nothing launched one.
    struct ShadowPlan {
        bool pending = false;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        uint32_t frame = 0;
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
        VkRenderPass renderPass = VK_NULL_HANDLE;
        VkImageLayout oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkExtent2D atlas{};
        bool dynamicRendering = false;
        int cascadeCount = 0;
        ShadowCascade cascades[kMaxShadowCascades]{};
        /// The units' tile, drawn after the cascades when there is one.
        bool unitTileActive = false;
        ShadowCascade unitTile{};
        /// kMaxShadowCascades + 2 timestamp indices, one per cascade and the
        /// units' tile in the
        /// order they are drawn and the pass end last, reserved in beginFrame
        /// right after the frame's first mark, which is where the prologue
        /// executes. kNoGpuMark when nothing is timed.
        uint32_t marks = UINT32_MAX;
        TerrainRenderer* terrain = nullptr;
        WMORenderer* wmo = nullptr;
        M2Renderer* m2 = nullptr;
        CharacterRenderer* characters = nullptr;
    };
    ShadowPlan shadowPlan_;
    /// Fills shadowPlan_ for this frame, or leaves it empty when the pass does
    /// not draw. Main thread, in beginFrame.
    void planShadowPass();
    /// Starts recording shadowPlan_ on a frame worker. renderWorld, once the
    /// world's preparation is done.
    void launchShadowWorker();
    /// Records shadowPlan_ on the main thread if no worker took it. endFrame.
    void flushShadowPass();
    /// The pass itself, into plan.cmd. Any one thread at a time.
    void recordShadowPass(const ShadowPlan& plan, bool onWorker);
    mutable std::future<void> shadowFuture_;
    mutable std::atomic<bool> shadowWorkerInFlight_{false};
    void joinShadowWorker() const;
    /// Whether this slot's map is readable once the frame's shadow pass has
    /// run: drawn this frame, or - with shadows off - cleared once and left in
    /// the layout its readers expect. The volumetric fog samples that map, so
    /// it runs by this answer. Valid after computeLightSpaceMatrix.
    [[nodiscard]] bool shadowMapReadyThisFrame() const;
    /// Whether this frame draws and samples the sun's shadow map: the Dynamic
    /// shadows setting; what it holds is sunMapCasters' (T655).
    [[nodiscard]] bool sunShadowMapUsed() const;
    /// The traced scene's units, once a frame, before the shadow pass reads
    /// which of them the trace poses (CharacterRenderer::syncRtScene).
    void syncRtUnits();
    uint64_t rtUnitFrame_ = 0;
    glm::mat4 computeLightSpaceMatrix();

    std::vector<pipeline::CustomZoneInfo> customZones_;
    pipeline::AssetManager* cachedAssetManager = nullptr;

    // Spell visual effects - owned SpellVisualSystem (extracted from Renderer §4.4)
    std::unique_ptr<SpellVisualSystem> spellVisualSystem_;
    // The sounds the M2 models' events play (game objects', spell effects').
    std::unique_ptr<M2EventSounds> m2EventSounds_;

    /// The names over heads go over the upscaler's output, not into the
    /// scene, while the scene passes through a temporal upscaler.
    [[nodiscard]] bool namesDrawnAfterUpscale() const;
    /// What decides where the names over heads go now, and where their half
    /// after the liquid (worldTextPlace) and their half before it
    /// (worldTextPlaceBeforeLiquid) go this frame - decided by renderWorld,
    /// read at every place that draws them.
    [[nodiscard]] WorldTextFrame worldTextFrameNow() const;
    WorldTextPlace worldTextPlace_ = WorldTextPlace::None;
    WorldTextPlace worldTextPlaceBeforeLiquid_ = WorldTextPlace::None;
    // Post-process pipeline - owns the FXAA and temporal upscaling state (extracted §4.3)
    std::unique_ptr<PostProcessPipeline> postProcessPipeline_;

    bool playerIndoors_ = false;  ///< Where the player stands (updatePlayerArea), as IsIndoors has it
    bool deferredWorldInitEnabled_ = true;
    bool deferredWorldInitPending_ = false;
    uint8_t deferredWorldInitStage_ = 0;
    float deferredWorldInitCooldown_ = 0.0f;
    /// The deferred step that loads the textures below; the steps before it
    /// are audio.
    static constexpr uint8_t kDeferredWorldTexturesStage = 5;
    /// The sky's textures, the footprints and the blob shadows, which the
    /// world's first load gives the renderer once per run.
    void loadDeferredWorldTextures();
    /// Set by shutdown() when a world had been loaded: a rebuild after a lost
    /// device has to load those again with the next world.
    bool worldGpuAssetsReloadPending_ = false;
    /// Between initialize() and shutdown(): there is something to release.
    bool needsShutdown_ = false;

    // Third-person character state
    glm::vec3 characterPosition = glm::vec3(0.0f);
    uint32_t characterInstanceId = 0;
    bool characterShownAsDisplay_ = false;
    float characterYaw = 0.0f;
    std::optional<HeldCharacter> heldCharacter_;
    // The drawn body's yaw behind the facing (body_yaw::update), and the
    // instance it was last turned for: another instance starts at the facing.
    body_yaw::State characterBody_;
    /// The player's swimming or flying tilt, radians nose up (swim_pitch.hpp).
    float characterSwimPitch_ = 0.0f;
    /// The player's bank in flight (swim_pitch::stepRoll), and the body yaw
    /// it was last measured against.
    float characterRoll_ = 0.0f;
    float characterRollYaw_ = 0.0f;
    uint32_t characterBodyInstance_ = 0;

    // Where the player was, for shaders that react to them moving through the
    // world. playerWakePos_ chases characterPosition with a fixed time
    // constant; the lag is what gives brushed-past grass its springback.
    glm::vec3 playerWakePos_ = glm::vec3(0.0f);
    glm::vec3 prevPlayerPos_ = glm::vec3(0.0f);
    float playerSpeed_ = 0.0f;
    bool playerMotionTracked_ = false;



    // Selection circle + overlay rendering (owned by OverlaySystem)
    std::unique_ptr<OverlaySystem> overlaySystem_;



    // Vulkan frame state
    VkContext* vkCtx = nullptr;
    VkCommandBuffer currentCmd = VK_NULL_HANDLE;
    uint32_t currentImageIndex = 0;

    // Per-frame UBO + descriptors (set 0)
    static constexpr uint32_t MAX_FRAMES = 2;
    VkDescriptorSetLayout perFrameSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool sceneDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet perFrameDescSets[MAX_FRAMES] = {};
    VkBuffer perFrameUBOs[MAX_FRAMES] = {};
    VmaAllocation perFrameUBOAllocs[MAX_FRAMES] = {};
    void* perFrameUBOMapped[MAX_FRAMES] = {};
    GPUPerFrameData currentFrameData{};
    float globalTime = 0.0f;

    // Per-frame reflection UBO (mirrors camera for planar reflections)

    bool createPerFrameResources();
    void destroyPerFrameResources();
    void updatePerFrameUBO();
    void setupWater1xPass();

    // ── Multithreaded secondary command buffer recording ──
    // Indices into secondaryCmds_ arrays
    static constexpr uint32_t SEC_SKY       = 0;  // sky (main thread)
    static constexpr uint32_t SEC_TERRAIN   = 1;  // terrain (worker 0)
    static constexpr uint32_t SEC_WMO       = 2;  // WMO (worker 1)
    static constexpr uint32_t SEC_SELECTION = 3;  // selection circle (main thread)
    static constexpr uint32_t SEC_CHARS     = 4;  // characters (worker 2)
    static constexpr uint32_t SEC_M2        = 5;  // M2 + particles + glow (worker 3)
    static constexpr uint32_t SEC_POST      = 6;  // water + weather + effects (worker 4)
    static constexpr uint32_t SEC_IMGUI     = 7;  // ImGui (main thread, non-FSR only)
    // With the ray traced lighting the blended halves of the WMO and the
    // models go after its trace, each in a buffer of its own recorded by the
    // same worker as its opaque half (renderWorld).
    static constexpr uint32_t SEC_WMO_BLEND = 8;  // WMO blended batches (worker 1)
    static constexpr uint32_t SEC_M2_BLEND  = 9;  // M2 blended + particles + ribbons (worker 3)
    static constexpr uint32_t SEC_GROUND    = 10; // blob shadows, under the water's copy of the scene
    // The characters' opaque pass in two halves on two workers: it was the
    // longest recording renderWorld waits for. Executed right after SEC_CHARS.
    static constexpr uint32_t SEC_CHARS2    = 11; // characters, second half (worker 5)
    static constexpr uint32_t NUM_SECONDARIES = 12;
    static constexpr uint32_t NUM_WORKERS = 6;

    /// The doodads' blended batches and, among them, the characters' own, by
    /// distance. withCharacters: whether the characters draw at all. After
    /// m2Renderer->renderOpaque, on the same buffer or another.
    void renderM2Blended(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, bool withCharacters);

    // Per-worker command pools (thread-safe: one pool per thread)
    VkCommandPool workerCmdPools_[NUM_WORKERS] = {};
    // Main-thread command pool for its secondary buffers
    VkCommandPool mainSecondaryCmdPool_ = VK_NULL_HANDLE;
    // Pre-allocated secondary command buffers [secondaryIndex][frameInFlight]
    VkCommandBuffer secondaryCmds_[NUM_SECONDARIES][MAX_FRAMES] = {};

    bool parallelRecordingEnabled_ = false;  // set true after pools/buffers created

    // What renderWorld leaves for finishRenderWorld. The doodad worker is the
    // one recording still running when renderWorld returns - every other
    // worker is joined there, and only it runs past the interface (see
    // renderWorld for why the others are not let).
    //
    // Mutable because the getters that hand out the model and character
    // renderers are const and wait on it.
    mutable std::future<double> m2Future_;
    mutable std::atomic<bool> m2WorkerInFlight_{false};
    std::thread::id mainThreadId_{};
    void joinM2Worker() const;
    struct PendingWorld {
        bool pending = false;
        bool parallel = false;      // recorded into secondaries, not inline
        bool deferred = false;      // the opaque phase in the G-buffer pass (leaveGbufferPhase)
        bool queueTerrain = false;
        bool queueWmo = false;
        bool queueM2 = false;
        bool skipSky = false;
        uint32_t frameIdx = 0;
        VkDescriptorSet perFrameSet = VK_NULL_HANDLE;
        uint32_t overlaysMark = UINT32_MAX;  // the fallback's, recorded in finish
        double prepWmoMs = 0.0, prepM2Ms = 0.0, prepCharMs = 0.0;
        double launchMs = 0.0;      // renderWorld's own time, for lastRenderMs
    } pendingWorld_;
    // WOWEE_PASS_ABLATION: switches one world pass off at a time and reports
    // what the frame did without it. See pass_ablation.hpp for why the GPU's
    // own timestamps cannot answer that on this platform.
    std::unique_ptr<PassAblation> passAblation_;
    bool passAblationReported_ = false;
    std::string passAblationReportText_;
    std::string graphicsPresetLabel_;
    /// The last summary logged and when it was last looked at (beginFrame).
    std::string lastQualitySummary_;
    std::chrono::steady_clock::time_point lastQualitySummaryCheck_{};
    bool worldDrawnLastFrame_ = false;
    std::chrono::steady_clock::time_point lastFrameStart_{};
    float lastDeltaTime_ = 0.0f;           // cached for post-process pipeline
    std::optional<CinematicView> cinematicView_;  ///< setCinematicView
    bool createSecondaryCommandResources();
    void destroySecondaryCommandResources();
    /// gbufferPhase: for the ray traced lighting's G-buffer pass, not the
    /// scene pass.
    VkCommandBuffer beginSecondary(uint32_t secondaryIndex, bool gbufferPhase = false);
    void setSecondaryViewportScissor(VkCommandBuffer cmd);

    // Cached render pass state for secondary buffer inheritance
    VkRenderPass activeRenderPass_ = VK_NULL_HANDLE;
    VkFramebuffer activeFramebuffer_ = VK_NULL_HANDLE;
    VkExtent2D activeRenderExtent_ = {.width = 0, .height = 0};

    // The ray traced lighting's frame (docs/deferred_rt_design.md): the scene
    // begins in the G-buffer pass, the opaque phase draws there, and
    // leaveGbufferPhase traces, applies and resumes the scene pass for the
    // blended phase. Decided in beginFrame.
    bool rtDeferredThisFrame_ = false;
    bool gbufferPhaseOpen_ = false;
    VkFramebuffer gbufferFramebuffer_ = VK_NULL_HANDLE;
    // The scene's colour attachment 0 and its depth, which the trace reads
    // and the apply pass draws into.
    VkImage rtSceneDepth_ = VK_NULL_HANDLE;
    VkImageView rtSceneColour_ = VK_NULL_HANDLE;
    /// Close the G-buffer pass, trace and apply when the world was drawn, and
    /// begin the scene pass again for what is drawn after. Once a frame; a
    /// no-op outside the G-buffer phase.
    void leaveGbufferPhase();

    // Active character previews for off-screen rendering
    std::vector<CharacterPreview*> activePreviews_;
    std::vector<class ModelFrameView*> activeModelFrames_;

    bool terrainEnabled = true;
    bool terrainLoaded = false;

    /// extShadowQuality as read at start-up (0-4); below 2 the terrain's baked
    /// shadow dims a world object's direct light.
    int extShadowQuality_ = 0;

    // Render Graph - declarative pass ordering with automatic barriers
    std::unique_ptr<RenderGraph> renderGraph_;
    void buildFrameGraph(game::GameHandler* gameHandler);

    // HiZ occlusion culling - builds depth pyramid each frame
    std::unique_ptr<HiZSystem> hizSystem_;

    // Volumetric fog: a froxel volume built after the shadow pass and read by
    // every world shader through set 0 binding 2.
    std::unique_ptr<VolumetricFog> volumetricFog_;
    // Ray traced lighting. Created with the per-frame resources and destroyed
    // after every renderer that registers geometry with the scene.
    std::unique_ptr<RtScene> rtScene_;
    std::unique_ptr<RtLighting> rtLighting_;
    /// The mode last asked for, kept while the device holds it off - under
    /// MSAA, say - so it comes back when the reason goes.
    int rtRequestedMode_ = 0;
    /// The reason last logged for holding it off, so it is said once.
    std::string rtHeldOffLogged_;
    LightingTune lightingTune_{};
    bool rtSoftLamps_ = false;
    bool rtRealisticFalloff_ = false;  // every point light by the inverse square (rtLightFalloff)
    bool rtSplitView_ = false;
    bool rtPointSelfShadow_ = false;
    bool rtUnitSelfShadow_ = false;
    bool rtWater_ = true;  ///< "Ray traced water" (water_rt.glsli)
    float rtWaveAmp_ = 1.0f;
    bool rtSwimWaves_ = true;
    bool rtRoomSun_ = true;
    std::vector<swim_wave::Wave> swimWaves_;
    std::array<swim_wave::Limb, 3> swimLimbs_{};
    /// This frame's other units in the traced water (unitInRtWater), and
    /// what is kept of each between frames: its limbs' last places and
    /// where it last stood, for the way it goes. Forgotten five seconds
    /// after it was last in the water.
    struct RtWaterUnit {
        uint64_t guid = 0;
        uint32_t instanceId = 0;
        glm::vec3 feet{0.0f};
        float waterZ = 0.0f;
        bool moving = false;
        bool swimming = false;
    };
    std::vector<RtWaterUnit> rtWaterUnits_;
    struct RtWaterUnitState {
        std::array<swim_wave::Limb, 3> limbs{};
        glm::vec2 last{0.0f};
        bool hasLast = false;
        glm::vec2 travelDir{0.0f, 1.0f};
        float seen = 0.0f;
        water_share::UnitShare share;  ///< this frame's (water_unit_share.hpp)
        float yards = 0.0f;            ///< from the character
        size_t ringsMade = 0, ringsOverShare = 0, ringsDropped = 0;  ///< since the last WOWEE_RIPPLE_DIAG line
    };
    std::unordered_map<uint64_t, RtWaterUnitState> rtWaterUnitStates_;
    float rtWaterUnitClock_ = 0.0f;
    float rtWaterDiagClock_ = 0.0f;
    size_t rtWaterUnitsPeak_ = 0;
    float rtWaveFreq_ = 1.0f;
    bool physicsWaves_ = false;
    float weatherWaveStrength_ = 1.0f;
    /// The rain and storm the water answers, eased so the sea builds up and
    /// calms over some seconds rather than at once.
    float waterRain_ = 0.0f;
    float waterStorm_ = 0.0f;
    /// The physics waves' wind's place on the ladder of winds, eased toward
    /// the weather's (wave_spectrum::easeRung); its wind scale is handed on.
    float waterWindRung_ = 0.0f;
    // The hand-made waves' own clock: the seconds of globalTime each run at
    // the weather's pace (wave_spectrum::WeatherWaves::speedScale), summed.
    // Their phase is the pace times the clock; the pace times globalTime raced
    // the crests while the weather eased (see where it is kept).
    double waterWaveClock_ = 0.0;
    float physicsWind_ = 7.0f;
    bool waterTessellation_ = true;
    float waterTessDensity_ = 1.0f;
    bool shoreWaves_ = true;
    // Riding the traced water's waves (wave_surface.hpp): the setting, and
    // each rider's eased pose. Drawn only, through the renderers' own ride
    // (CharacterRenderer::setInstanceWaveRide, the WMO and M2 renderers'
    // setInstanceVisualDelta) and the camera's offset; no position the game
    // keeps is touched.
    bool rideWaves_ = true;
    struct UnitWaveRide {
        uint32_t instanceId = 0;
        uint32_t mountInstanceId = 0;
        glm::vec3 feet{0.0f};
        bool swimming = false;
        uint64_t transportGuid = 0;
        bool seen = false;
        wave_surface::RidePose pose;
    };
    std::unordered_map<uint64_t, UnitWaveRide> unitWaveRides_;
    struct BoatWaveRide {
        uint32_t instanceId = 0;
        bool isM2 = false;
        bool seen = false;
        bool riding = false;
        glm::mat4 delta{1.0f};
        wave_surface::RidePose pose;
    };
    std::unordered_map<uint64_t, BoatWaveRide> boatWaveRides_;
    wave_surface::RidePose playerWaveRide_;
    uint32_t playerRideInstance_ = 0;
    uint32_t playerRideMount_ = 0;
    glm::vec3 cameraRideOffset_{0.0f};
    void updateWaveRide(float deltaTime);
    void clearWaveRide();
    void setUnitRide(uint32_t instanceId, uint32_t mountInstanceId, bool riding, float heave, const glm::vec2& slopes,
                     const glm::mat4& world);
    bool rtListenerAdded_ = false;
    // The memory guard (rt_memory_guard.hpp): run each frame before the ray
    // tracing's prepare, and before the loading screen's warm-up.
    void rtMemoryGuard();
    void refuseRt(const rt_memory::Refusal& r);
    std::optional<rt_memory::Refusal> rtRefusal_;
    uint64_t allocFailureSeen_ = 0;
    double rtLastRamCheck_ = 0.0;
    double rtOfferAgainAt_ = 0.0;
    std::atomic<double> systemLowAt_{-1e9};  // set from the event watcher, maybe off the main thread
    double systemLowFreedAt_ = -1e9;         // the warning update() last acted on
    // The idle texture trim waits 60 s after a map change (update()).
    uint32_t textureTrimMapId_ = 0xFFFFFFFFu;
    std::chrono::steady_clock::time_point textureTrimMapSince_{};
public:
    /// The Debug Graphics views of the ray traced water: its reflection
    /// alone, and what comes up through it alone.
    static constexpr int kRtWaterReflectionView = 15;
    static constexpr int kRtWaterRefractionView = 16;
    // The reflection as the scene's triangles give it, the frame's colour
    // not taken where the hit is on screen: what is traced, and textured.
    static constexpr int kRtWaterTracedOnlyView = 17;
    /// The volumetric light alone over black, ten times as bright (the last
    /// entry of "Show instead of the picture"; for the session only).
    static constexpr int kVolumetricLightOnlyView = 18;
    // What comes up through the water as the scene's triangles give it, the
    // frame's colour not taken where the hit is on screen: beside view 16,
    // where the frame's colour stands for the traced one and where not.
    static constexpr int kRtWaterRefractionTracedOnlyView = 19;
    void setRtWater(bool on) { rtWater_ = on; }
    /// The swimmer's small waves on the traced water (swim_wave.hpp).
    void setRtSwimWaves(bool on) { rtSwimWaves_ = on; }
    /// Graphics, "Interactive water": the traced water's bow waves and
    /// wakes (water.frag's kelvinWake).
    void setInteractiveWater(bool on);
    void setRtRoomSun(bool on) { rtRoomSun_ = on; }
    /// Its waves' height and frequency, 1 the default of each.
    void setRtWaterWaves(float amplitude, float frequency) {
        rtWaveAmp_ = amplitude;
        rtWaveFreq_ = frequency;
    }
    /// How much rain and storms roughen the water, 1 the default
    /// (wave_spectrum::weatherWaves), 0 not at all.
    void setWeatherWaveStrength(float strength) { weatherWaveStrength_ = strength; }
    /// Physics waves (wave_spectrum.hpp) and their wind, in m/s.
    void setPhysicsWaves(bool on, float windSpeed) {
        physicsWaves_ = on;
        physicsWind_ = windSpeed;
    }
    /// Tessellated water (WaterRenderer): the traced water's grid cut finer
    /// near the camera, so short waves, rings and wakes move its surface.
    /// No effect on a device without tessellation shaders.
    void setWaterTessellation(bool on) { waterTessellation_ = on; }
    /// The "Water tessellation" slider: how finely, 1 the default
    /// (water_tess::densityFromPercent).
    void setWaterTessDensity(float density) { waterTessDensity_ = density; }
    /// The shore waves and their surf on the traced water (shallow_water.hpp).
    void setShoreWaves(bool on) { shoreWaves_ = on; }
    /// Swimmers, boats and the camera ride the traced water's waves, drawn
    /// only (wave_surface.hpp, updateWaveRide).
    void setRideWaves(bool on) { rideWaves_ = on; }
private:
    int rtMinBrightnessPercent_ = 0;
    int rtLightReachPercent_ = 100;
    int rtNormalKeepDeg_ = kNormalBlendKeepDefault;
    int rtNormalFaceDeg_ = kNormalBlendFaceDefault;
    int eyeBrighteningPercent_ = 30;
    float eyeAdaptSeconds_ = 2.5f;
    int eyeSensitivityPercent_ = 0;
    RtRaysPerPixel rtRays_{};
    int rtDebugView_ = 0;
    bool rtLightKindView_ = false;
    std::vector<RtLightMarker> rtLightMarkers_;
    mutable RtLightDiag rtLightDiag_;
    // What the budget kept this frame (place, source group), for the ranks;
    // whether they and the order are worked out yet (finishRtLightDiag).
    std::vector<std::pair<glm::vec3, uint32_t>> rtLightDiagKept_;
    /// The source groups of the frame's lights before and after
    /// keepOneLightPerPlace, for placeJoined - counted when asked, not each
    /// frame.
    std::vector<uint32_t> rtLightGroupsBefore_;
    std::vector<uint32_t> rtLightGroupsAfter_;
    mutable bool rtLightDiagRanked_ = true;
    void finishRtLightDiag() const;
    float gameTimeOverride_ = -1.0f;
    std::optional<time_warp::Warp> timeWarp_;
    std::chrono::steady_clock::time_point timeWarpStart_{};
    /// Screenshots being converted and written on a worker (captureScreenshot);
    /// waited for at shutdown so none is cut off half written.
    std::vector<std::future<void>> screenshotWrites_;
    // requestFrameRead: waiting for a frame, and copied in the one just
    // recorded (its staging buffer), answered once that frame is submitted.
    std::vector<FrameReadDone> frameReadRequests_;
    std::vector<FrameReadDone> frameReadInFlight_;
    ::VkBuffer frameReadBuffer_ = VK_NULL_HANDLE;
    VmaAllocation frameReadAlloc_ = VK_NULL_HANDLE;
    VkExtent2D frameReadExtent_{};
    void recordFrameRead();
    void finishFrameRead();
    void dropFrameRead();
    void writeScreenshot(std::vector<uint8_t> pixels, uint32_t w, uint32_t h, const std::string& outputPath,
                         int jpegQuality);
    void writeRtLightingBindings();
    VkExtent2D sceneRenderExtent() const;
    void recordRtLighting();
    float volumetricFogDensity_ = 1.0f;
    /// Whether this frame builds the volume, decided where the per-frame block
    /// is written so the block's switch and the dispatch cannot disagree.
    bool volumetricThisFrame_ = false;
    /// The ground the mist lies on, chased toward the ground under the player.
    float fogLayerBase_ = 0.0f;
    bool fogLayerBaseValid_ = false;
    /// The extinction the volume is built with, chased toward what the zone,
    /// the weather and the hour ask for so walking indoors does not switch it.
    float fogExtinction_ = -1.0f;
    void renderVolumetricFog();
    void writeFogVolumeBindings();
    float volumetricFogExtinction() const;

    // Screen recording: the GPU side reads frames back, the recorder encodes.
    std::unique_ptr<ScreenCapture> screenCapture_;
    /// Under frame generation the interface is drawn into an image of its own
    /// (VkContext::frameGenerationUi): what a screenshot or the recording
    /// reads is the frame with it laid over, made here when one is due.
    struct FrameGenerationCapture {
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        VkDescriptorSet sets[2] = {};
    } fgCapture_;
    /// The image a frame read or the recording takes this frame: the
    /// swapchain's, or under frame generation the composed one.
    VkImage frameCaptureSource() const;
    void composeFrameGenerationCapture();
    /// Under frame generation, in the post-processing's output pass before
    /// the names over heads: the frame copied to the frame generation's
    /// HUD-less image, the overlay pass begun again over the frame for the
    /// names. False (the pass left as it was) where there is no such image.
    bool keepFrameWithoutNames();
    /// After the interface: the screen effects, shafts, volumetric light and
    /// the eye's exposure drawn over the HUD-less image as over the frame,
    /// and the image handed to the swap chain.
    void drawEffectsOverFrameWithoutNames();
    void destroyFrameGenerationCapture();
    std::unique_ptr<core::ScreenRecorder> recorder_;
    std::string recordingFailure_;
    void collectRecordedFrame();
    void recordScreenCapture();

    // Screen-space sun shafts, built from the finished frame at the end of
    // endFrame and added in the overlay pass ahead of the interface.
    std::unique_ptr<SunShafts> sunShafts_;
    // The eye's adaptation under the ray traced lighting, measured where the
    // shafts take their copy and applied in the overlay pass.
    std::unique_ptr<EyeAdaptationPass> eyeAdaptation_;
    bool sunShaftsEnabled_ = false;  // opt-in: the client has none
    bool pendingClientSpecular_ = false;  // the 'specular' setting as last set
    bool clientSpecular_ = false;         // ...as latched at the first world load
    /// renderWorld ran this frame. The shafts are built from the world's
    /// picture, and a login screen or a loading screen is not one.
    bool worldDrawnThisFrame_ = false;
    void recordSunShafts();
    // The volumetric light: built where the shafts are, screened over the
    // picture right after them. See VolumetricLight.
    std::unique_ptr<VolumetricLight> volumetricLight_;
    int volumetricLightQuality_ = 0;  // opt-in: the client has none
    int volumetricLightLampRays_ = 1;  // volumetric_light::kDefaultLampRays
    bool volumetricLightDebugView_ = false;  // the session's, never saved
    // The volumetric light's last lamp lists, for the MCP server's rt_lights:
    // whether they came from the trace, how many it offered, how many glow.
    bool vlDiagFromRt_ = false;
    size_t vlDiagOffered_ = 0;
    size_t vlDiagGlowing_ = 0;
    // Each glowing lamp's rank score (glowInView), its glow seen through its
    // middle unshadowed (strength x lamp scatter x glowFalloff across it),
    // its distance, and whether the march took it - only while the MCP
    // server runs.
    std::vector<VlLampOffer> vlDiagOffers_;
    void recordVolumetricLight();
    void recordEyeAdaptation();
    /// Frames until the lava and slime near the camera are gathered again
    /// for the eye (EyeAdaptationPass::setSelfLitPatches).
    uint32_t eyeSelfLitRefresh_ = 0;

    /// The character previews' off-screen passes (character select, the
    /// paperdoll, portraits), recorded once the scene's passes are closed.
    void recordPreviewComposites();

    // The client's full-screen effects (ffxGlow, ffxDeath, ffxNetherWorld,
    // ffxSpecial), built from the finished frame like the shafts and drawn in
    // the overlay pass under them; ScreenEffect.dbc's row picks which.
    std::unique_ptr<ScreenEffects> screenEffects_;
    bool screenGlowEnabled_ = true;
    void recordScreenEffects();
    /// The row for the player this frame, its effect's state moved on by
    /// `deltaTime`.
    void updateScreenEffect(float deltaTime);
    void loadScreenEffectRows();
    std::unordered_map<uint32_t, screen_effect::Row> screenEffectRows_;
    bool screenEffectRowsLoaded_ = false;
    screen_effect::State screenEffectState_;
    int screenEffectLightOverride_ = -1;  ///< the row's Light slot, -1 for none
    uint32_t screenEffectAmbience_ = 0;   ///< the row's SoundAmbience, 0 for none
    uint32_t screenEffectZoneMusic_ = 0;  ///< the row's ZoneMusic, 0 for none
    float screenEffectDrunk_ = 0.0f;
    bool screenEffectHavePlayer_ = false;
    bool cameraInLiquid_ = false;         ///< For the glow's wave

    /// WMOAreaTable's rows by building, name set and group: the flags that
    /// decide where the minimap is the indoor one, and the area and the name a
    /// building's group gives the place. Read once.
    minimap_indoor::AreaRows wmoAreaRows_;
    bool wmoAreaRowsLoaded_ = false;
    void loadWmoAreaRows();

    /// Where the player is, worked out once a frame (updatePlayerArea): the
    /// building groups the player is linked to, the area of the first of them
    /// (none where it names none), and the texts.
    std::vector<minimap_indoor::GroupRef> playerLinks_;
    /// When the player's place was first known while the minimap holds an
    /// entry's indoor state (minimap_zoom::releaseEntryHold), below 0 before.
    double minimapHoldPlaceSince_ = -1.0;
    uint32_t playerLinkedArea_ = 0;
    /// The WMO group id (MOGP's, WMOAreaTable's WMOGroupID) the area ray under
    /// the player met, 0 outdoors.
    uint32_t playerAreaWmoId_ = 0;
    /// Where the ambience is for, none until first known.
    std::optional<audio::zone_ambience::Place> ambiencePlace_;
    /// The liquid the camera is in for the ambience, 0 for none.
    uint32_t cameraLiquidType_ = 0;
    bool playerLinkIndoors_ = false;
    game::outdoors::Place playerPlace_;
    PlayerPlaceGroup playerPlaceGroup_;
    uint64_t playerPlaceLogKey_ = ~0ull;  ///< the last place logged (updatePlayerArea)
    game::zone_area::Texts zoneTexts_;
    bool zoneTextsKnown_ = false;
    uint32_t globalWmoMapArea_ = 0;
    uint32_t zoneTextsMapId_ = 0xFFFFFFFFu;
    /// The zone and subzone CMSG_ZONEUPDATE last went for, none until the
    /// first; out of the world they go back to none.
    uint32_t zoneUpdateZone_ = 0xFFFFFFFFu;
    uint32_t zoneUpdateArea_ = 0xFFFFFFFFu;
    void updatePlayerArea();

    // GPU-driven grass: compute cull with atomic compaction feeding an
    // indirect draw, over a population generated from terrain suitability.
    std::unique_ptr<GrassRenderer> grassRenderer_;
    // Where the live population was generated for. Rebuilt when the player
    // leaves it; the generator's lattice is world-anchored, so a rebuild
    // reproduces every blade that is still in range rather than reshuffling.
    glm::vec3 grassWindowCenter_{0.0f};
    bool grassWindowValid_ = false;
    double grassSliceBudgetMs_ = 6.0;  ///< a frame's share of a grass build; see updateGrassPopulation
    // The window being generated, a bounded number of lattice cells per
    // frame. Small windows still finish inside one; the ones the distance
    // slider allows take as many frames as they take, and upload when done.
    pipeline::GrassPopulationBuilder grassBuilder_;
    glm::vec3 grassBuildCenter_{0.0f};
    // Clearings around placed WMOs and props for the window being built,
    // gathered once per rebuild from the renderers that own the instances.
    pipeline::GrassClearingField grassClearing_;
    void updateGrassPopulation();
public:
    /** Grass density and height, as fractions of the generator's defaults.
     * Set from the settings panel; either changing rebuilds the field. */
    void setGrassScales(float density, float height);
    /** How far out grass draws, in yards. Density thins with distance past
     * the near field, so range costs blades logarithmically, not by area. */
    void setGrassDistance(float yards);
    /** Turn grass on or off. Off is the default: it is new, it costs
     * generation time on the main thread, and turning it off has to release
     * what it was holding rather than merely stop drawing. */
    void setGrassEnabled(bool enabled);
    [[nodiscard]] bool isGrassEnabled() const { return grassEnabled_; }
private:
    bool grassEnabled_ = false;
    float grassDensityScale_ = 1.0f;
    float grassHeightScale_ = 1.0f;
    float grassDistance_ = 150.0f;
    // (biome, effectId) -> index into the profile table, built as effects are
    // met. Grass profiles are a blend of five categories crossed with the
    // biome overrides, so distinct ones stay far fewer than the hundreds of
    // ground effects that map onto them.
    std::unordered_map<uint64_t, uint32_t> grassProfileIndex_;
    std::vector<pipeline::GrassProfile> grassProfiles_;
    uint32_t grassProfileFor(uint32_t effectId, uint32_t areaId);
    // The per-zone look table from assets/grass_biomes.json, loaded on first
    // use, and a memo of which biome each area resolved to - resolution walks
    // AreaTable parentage and runs per blade sample without it.
    pipeline::GrassBiomeSet grassBiomes_;
    bool grassBiomesLoaded_ = false;
    std::unordered_map<uint32_t, uint32_t> grassBiomeForArea_;
    // Session totals, reported once at shutdown. The log is bounded and the
    // per-rebuild lines rotate out of it whenever the player stands still for
    // a minute, so the tail is the only place a "check the log" can rely on.
    uint32_t grassRebuilds_ = 0;
    size_t grassLastCount_ = 0;
    double grassWorstGenerateMs_ = 0.0;

    // CPU timing stats (last frame/update).
    double lastUpdateMs = 0.0;
    double lastRenderMs = 0.0;
    double lastCameraUpdateMs = 0.0;
    double lastTerrainRenderMs = 0.0;
    double lastWMORenderMs = 0.0;
    double lastM2RenderMs = 0.0;
};

} // namespace rendering
} // namespace wowee
