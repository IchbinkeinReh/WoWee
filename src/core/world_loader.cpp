// WorldLoader - terrain streaming, map transitions, world preloading
// Extracted from Application as part of god-class decomposition (Section 3.3)

#include "core/world_loader.hpp"
#include "core/transport_entry_wait.hpp"
#include "core/config_paths.hpp"
#include "core/application.hpp"
#include "core/world_entry_callback_handler.hpp"
#include "rendering/loading_tip.hpp"
#include "rendering/animation/animation_ids.hpp"
#include "core/entity_spawner.hpp"
#include "core/appearance_composer.hpp"
#include "core/window.hpp"
#include "core/coordinates.hpp"
#include "core/load_stage.hpp"
#include "core/logger.hpp"
#include "rendering/renderer.hpp"
#include "rendering/animation_controller.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/camera.hpp"
#include "rendering/camera_controller.hpp"
#include "rendering/camera_entry.hpp"
#include "rendering/movement_limits.hpp"
#include "rendering/terrain_manager.hpp"
#include "rendering/character_renderer.hpp"
#include "rendering/wmo_renderer.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/quest_giver_markers.hpp"
#include "rendering/footprint_renderer.hpp"
#include "rendering/loading_screen.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/water_renderer.hpp"
#include "rendering/wmo_liquid_load.hpp"
#include "game/movement_handler.hpp"
#include "game/world_packets.hpp"
#include "addons/addon_manager.hpp"
#include "addons/lua_api_registrations.hpp"
#include "audio/audio_coordinator.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_layout.hpp"
#include "pipeline/m2_loader.hpp"
#include "pipeline/wmo_loader.hpp"
#include "pipeline/wmo_doodad_light.hpp"
#include "pipeline/wmo_group_path.hpp"
#include "pipeline/wdt_loader.hpp"
#include "pipeline/stream_wait.hpp"
#include "core/platform.hpp"
#include "game/game_handler.hpp"
#include "game/inventory_handler.hpp"
#include "game/transport_manager.hpp"
#include "game/world.hpp"

#include <cstdlib>
#include <new>
#include <SDL3/SDL.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <cctype>
#include <utility>
#include <functional>
#include <glm/gtc/quaternion.hpp>

namespace wowee {
namespace core {

namespace {

} // namespace

WorldLoader::WorldLoader(Application& app,
                         rendering::Renderer* renderer,
                         pipeline::AssetManager* assetManager,
                         game::GameHandler* gameHandler,
                         EntitySpawner* entitySpawner,
                         AppearanceComposer* appearanceComposer,
                         Window* window,
                         game::World* world,
                         addons::AddonManager* addonManager)
    : app_(app)
    , renderer_(renderer)
    , assetManager_(assetManager)
    , gameHandler_(gameHandler)
    , entitySpawner_(entitySpawner)
    , appearanceComposer_(appearanceComposer)
    , window_(window)
    , world_(world)
    , addonManager_(addonManager)
{}

WorldLoader::~WorldLoader() {
    cancelWorldPreload();
}

const char* WorldLoader::mapDisplayName(uint32_t mapId) {
    // Friendly display names for the loading screen
    switch (mapId) {
        case 0: return "Eastern Kingdoms";
        case 1: return "Kalimdor";
        case 13: return "Test";
        case 34: return "The Stockade";
        case 169: return "Emerald Dream";
        case 530: return "Outland";
        case 571: return "Northrend";
        default: return nullptr;
    }
}

const char* WorldLoader::mapIdToName(uint32_t mapId) {
    // Fallback when Map.dbc is unavailable. Names must match WDT directory names
    // (case-insensitive - AssetManager lowercases all paths).
    switch (mapId) {
        // Continents
        case 0: return "Azeroth";
        case 1: return "Kalimdor";
        case 530: return "Expansion01";
        case 571: return "Northrend";
        // Classic dungeons/raids
        case 30: return "PVPZone01";
        case 33: return "Shadowfang";
        case 34: return "StormwindJail";
        case 36: return "DeadminesInstance";
        case 43: return "WailingCaverns";
        case 47: return "RazserfenKraulInstance";
        case 48: return "Blackfathom";
        case 70: return "Uldaman";
        case 90: return "GnomeragonInstance";
        case 109: return "SunkenTemple";
        case 129: return "RazorfenDowns";
        case 189: return "MonasteryInstances";
        case 209: return "TanarisInstance";
        case 229: return "BlackRockSpire";
        case 230: return "BlackrockDepths";
        case 249: return "OnyxiaLairInstance";
        case 289: return "ScholomanceInstance";
        case 309: return "Zul'Gurub";
        case 329: return "Stratholme";
        case 349: return "Mauradon";
        case 369: return "DeeprunTram";
        case 389: return "OrgrimmarInstance";
        case 409: return "MoltenCore";
        case 429: return "DireMaul";
        case 469: return "BlackwingLair";
        case 489: return "PVPZone03";
        case 509: return "AhnQiraj";
        case 529: return "PVPZone04";
        case 531: return "AhnQirajTemple";
        case 533: return "Stratholme Raid";
        // TBC
        case 532: return "Karazahn";
        case 534: return "HyjalPast";
        case 540: return "HellfireMilitary";
        case 542: return "HellfireDemon";
        case 543: return "HellfireRampart";
        case 544: return "HellfireRaid";
        case 545: return "CoilfangPumping";
        case 546: return "CoilfangMarsh";
        case 547: return "CoilfangDraenei";
        case 548: return "CoilfangRaid";
        case 550: return "TempestKeepRaid";
        case 552: return "TempestKeepArcane";
        case 553: return "TempestKeepAtrium";
        case 554: return "TempestKeepFactory";
        case 555: return "AuchindounShadow";
        case 556: return "AuchindounDraenei";
        case 557: return "AuchindounEthereal";
        case 558: return "AuchindounDemon";
        case 560: return "HillsbradPast";
        case 564: return "BlackTemple";
        case 565: return "GruulsLair";
        case 566: return "PVPZone05";
        case 568: return "ZulAman";
        case 580: return "SunwellPlateau";
        case 585: return "Sunwell5ManFix";
        // WotLK
        case 574: return "Valgarde70";
        case 575: return "UtgardePinnacle";
        case 576: return "Nexus70";
        case 578: return "Nexus80";
        case 595: return "StratholmeCOT";
        case 599: return "Ulduar70";
        case 600: return "Ulduar80";
        case 601: return "DrakTheronKeep";
        case 602: return "GunDrak";
        case 603: return "UlduarRaid";
        case 608: return "DalaranPrison";
        case 615: return "ChamberOfAspectsBlack";
        case 617: return "DeathKnightStart";
        case 619: return "Azjol_Uppercity";
        case 624: return "WintergraspRaid";
        case 631: return "IcecrownCitadel";
        case 632: return "IcecrownCitadel5Man";
        case 649: return "ArgentTournamentRaid";
        case 650: return "ArgentTournamentDungeon";
        case 658: return "QuarryOfTears";
        case 668: return "HallsOfReflection";
        case 724: return "ChamberOfAspectsRed";
        default: return "";
    }
}
void WorldLoader::processPendingEntry() {
    if (!pendingWorldEntry_ || loadingWorld_) return;
    auto entry = *pendingWorldEntry_;
    pendingWorldEntry_.reset();
    if (entry.relocate && entry.mapId == loadedMapId_) {
        relocateOnLoadedMap(entry.mapId, entry.x, entry.y, entry.z);
        // The area is in: the teleport is answered now (0x006ed0f0 sends
        // MSG_MOVE_TELEPORT_ACK after 0x006ecf80 -> 0x0074b620 returns), and
        // the keys held by now move the player again after it.
        releaseTeleportAck();
        if (auto* cc = renderer_ ? renderer_->getCameraController() : nullptr) cc->restartHeldMoves();
        return;
    }
    // Whatever held it, the world this load brings is the place.
    struct AckAfterLoad {
        WorldLoader& loader;
        ~AckAfterLoad() { loader.releaseTeleportAck(); }
    } ackAfterLoad{*this};
    LOG_DEBUG("Processing deferred world entry: map ", entry.mapId);
    if (app_.worldEntryCallbacks_) {
        app_.worldEntryCallbacks_->setWorldEntryMovementGraceTimer(2.0f);
        app_.worldEntryCallbacks_->setTaxiLandingClampTimer(0.0f);
        app_.worldEntryCallbacks_->setLastTaxiFlight(false);
    }
    // Clear camera movement inputs before loading terrain
    if (renderer_ && renderer_->getCameraController()) {
        renderer_->getCameraController()->clearMovementInputs();
        renderer_->getCameraController()->suppressMovementFor(1.0f);
        renderer_->getCameraController()->suspendGravityFor(10.0f);
    }
    try {
        loadOnlineWorldTerrain(entry.mapId, entry.x, entry.y, entry.z);
    } catch (const std::bad_alloc& e) {
        // Out of memory part way into the world (a phone's budget): back to
        // the login screen with the reason on it, not a crash. The logout
        // takes down whatever of the world was built.
        loadingWorld_ = false;
        LOG_ERROR("World entry: out of memory loading map ", entry.mapId, " (", e.what(),
                  "); back to the login screen");
        app_.disconnectNotice_ = "Not enough memory to load the world.";
        app_.logoutToLogin();
    }
}

void WorldLoader::releaseTeleportAck() {
    if (!gameHandler_) return;
    if (auto* mh = gameHandler_->getMovementHandler()) {
        mh->releaseTeleportAck();
        mh->releaseWorldportAck();
    }
}

void WorldLoader::reloadAfterDeviceLoss(uint32_t mapId, float x, float y, float z) {
    if (!pendingWorldEntry_) setPendingEntry(mapId, x, y, z);
    // Nothing of the old world is left to keep: a load from nothing, as the
    // first one after login is.
    resetLoadedMap();
    respawnKnownEntitiesOnLoad_ = true;
    // The player's own equipment, put on the new model as at a map change.
    if (gameHandler_) gameHandler_->resetEquipmentDirtyTracking();
    processPendingEntry();
    respawnKnownEntitiesOnLoad_ = false;
}

// Read the map's WDT, then load either its root WMO or its terrain tiles, and
// precompute what the player will stand on.
//
// The longest step of a world load by far, which is why it carries the loading
// screen with it: several of the stages inside take long enough that the window
// would stop answering between them.
void WorldLoader::LoadingUi::pump() const {
    if (!ok || !screen || !window) return;
    screen->render();
    window->swapBuffers();
}

namespace {
/// The bar while the renderers are made (the first world entry): each pipeline a step, the
/// bar nearing the end of its part, at most twenty frames a second.
class RendererBar {
public:
    RendererBar(const std::function<void(const char*, float)>& show, rendering::LoadingScreen* screen,
                float from, float to)
        : screen_(screen) {
        if (screen_) screen_->setMayRebuild(false);
        // Counted on every thread: the renderers' pipelines are made beside
        // the loading screen, which this thread draws while it waits.
        rendering::setPipelineBuiltHook([&show, from, to, first = rendering::pipelinesBuilt(),
                                         last = std::chrono::steady_clock::now()]() mutable {
            const uint64_t made = rendering::pipelinesBuilt() - first;
            const auto now = std::chrono::steady_clock::now();
            if (now - last < std::chrono::milliseconds(50)) return;
            const float part = static_cast<float>(made) / static_cast<float>(made + 60);
            show("Preparing renderers...", from + (to - from) * part);
            last = std::chrono::steady_clock::now();
        });
    }
    ~RendererBar() {
        rendering::setPipelineBuiltHook(nullptr);
        if (screen_) screen_->setMayRebuild(true);
    }
    RendererBar(const RendererBar&) = delete;
    RendererBar& operator=(const RendererBar&) = delete;

private:
    rendering::LoadingScreen* screen_;
};
}  // namespace

void WorldLoader::loadMapGeometry(uint32_t mapId, const std::string& mapName,
                                  const glm::vec3& spawnCanonical,
                                  const glm::vec3& spawnRender,
                                  const LoadingUi& ui) {
    const auto& showProgress = ui.showProgress;
    // The tile loader below drives the screen itself rather than through pump(),
    // because it also writes the per-tile status line.
    auto* loadingScreen = ui.screen;
    const bool loadingScreenOk = ui.ok;
    // Check WDT to detect WMO-only maps (dungeons, raids, BGs)
    bool isWMOOnlyMap = false;
    pipeline::WDTInfo wdtInfo;
    {
        std::string wdtPath = "World\\Maps\\" + mapName + "\\" + mapName + ".wdt";
        LOG_DEBUG("Reading WDT: ", wdtPath);
        std::vector<uint8_t> wdtData = assetManager_->readFile(wdtPath);
        if (!wdtData.empty()) {
            wdtInfo = pipeline::parseWDT(wdtData);
            isWMOOnlyMap = wdtInfo.isWMOOnly() && !wdtInfo.rootWMOPath.empty();
            LOG_DEBUG("WDT result: isWMOOnly=", isWMOOnlyMap, " rootWMO='", wdtInfo.rootWMOPath, "'");
        } else {
            LOG_WARNING("No WDT file found at ", wdtPath);
        }
    }

    bool terrainOk = false;

    if (isWMOOnlyMap) {
        // ---- WMO-only map (dungeon/raid/BG): load root WMO directly ----
        LOG_DEBUG("WMO-only map detected - loading root WMO: ", wdtInfo.rootWMOPath);
        showProgress("Loading instance geometry...", 0.25f);

        // Initialize renderers if they don't exist yet (first login to a WMO-only map).
        // On map change, renderers already exist from the previous map.
        if (!renderer_->getWMORenderer() || !renderer_->getTerrainManager()) {
            RendererBar bar(showProgress, loadingScreen, 0.25f, 0.34f);
            renderer_->initializeRenderers(assetManager_, mapName);
        }

        // Every sub-renderer, not the two this used to name: the minimap looks
        // its tiles up by map, and left on the last one it found none - a
        // dungeon with no dungeon on its minimap.
        renderer_->setActiveMapName(mapName);
        // The area such a map is in, whatever is under the feet (0x0077fa00):
        // the Deeprun Tram is the Deeprun Tram from end to end.
        {
            const auto area = mapAreaById_.find(mapId);
            renderer_->setGlobalWmoMapArea(area != mapAreaById_.end() ? area->second : 0);
        }
        if (renderer_->getTerrainManager()) {
            renderer_->getTerrainManager()->setStreamingEnabled(false);
        }

        // Spawn player character now that renderers are initialized
        if (!app_.playerCharacterSpawned) {
            app_.spawnPlayerCharacter();
            if (appearanceComposer_) appearanceComposer_->loadEquippedWeapons();
        }

        // Load the root WMO
        auto* wmoRenderer = renderer_->getWMORenderer();
        LOG_DEBUG("WMO-only: wmoRenderer=", (wmoRenderer ? "valid" : "NULL"));
        if (wmoRenderer) {
            LOG_DEBUG("WMO-only: reading root WMO file: ", wdtInfo.rootWMOPath);
            std::vector<uint8_t> wmoData = assetManager_->readFile(wdtInfo.rootWMOPath);
            LOG_DEBUG("WMO-only: root WMO data size=", wmoData.size());
            if (!wmoData.empty()) {
                pipeline::WMOModel wmoModel = pipeline::WMOLoader::load(wmoData);
                LOG_DEBUG("WMO-only: parsed WMO model, nGroups=", wmoModel.nGroups);

                if (wmoModel.nGroups > 0) {
                    showProgress("Loading instance groups...", 0.35f);
                    uint32_t loadedGroups = 0;
                    for (uint32_t gi = 0; gi < wmoModel.nGroups; gi++) {
                        for (const std::string& groupPath :
                             pipeline::wmoGroupCandidates(wdtInfo.rootWMOPath, gi)) {
                            std::vector<uint8_t> groupData =
                                assetManager_->readFile(groupPath);
                            if (groupData.empty()) continue;
                            pipeline::WMOLoader::loadGroup(groupData, wmoModel, gi);
                            loadedGroups++;
                            break;
                        }

                        // Update loading progress
                        if (wmoModel.nGroups > 1) {
                            float groupProgress = 0.35f + 0.30f * static_cast<float>(gi + 1) / wmoModel.nGroups;
                            char buf[128];
                            snprintf(buf, sizeof(buf), "Loading instance groups... %u / %u", gi + 1, wmoModel.nGroups);
                            showProgress(buf, groupProgress);
                        }
                    }

                    LOG_INFO("Loaded ", loadedGroups, " / ", wmoModel.nGroups, " WMO groups for instance");
                }
                // The name its minimap pictures are filed under.
                wmoModel.sourcePath = wdtInfo.rootWMOPath;

                // WMO-only maps: MODF uses same format as ADT MODF.
                // Apply the same rotation conversion that outdoor WMOs get
                // (including the implicit +180° Z yaw), but skip the ZEROPOINT
                // position offset for zero-position instances (server sends
                // coordinates relative to the WMO, not relative to map corner).
                glm::vec3 wmoPos(0.0f);
                glm::vec3 wmoRot(
                    -wdtInfo.rotation[2] * core::coords::PI / 180.0f,
                    -wdtInfo.rotation[0] * core::coords::PI / 180.0f,
                    (wdtInfo.rotation[1] + 180.0f) * core::coords::PI / 180.0f
                );
                if (wdtInfo.position[0] != 0.0f || wdtInfo.position[1] != 0.0f || wdtInfo.position[2] != 0.0f) {
                    wmoPos = core::coords::adtToWorld(
                        wdtInfo.position[0], wdtInfo.position[1], wdtInfo.position[2]);
                }

                showProgress("Uploading instance geometry...", 0.70f);
                uint32_t wmoModelId = 900000 + mapId;  // Unique ID range for instance WMOs
                if (wmoRenderer->loadModel(wmoModel, wmoModelId)) {
                    uint32_t instanceId = wmoRenderer->createInstance(wmoModelId, wmoPos, wmoRot, 1.0f);
                    if (instanceId > 0) {
                        LOG_DEBUG("Instance WMO loaded: modelId=", wmoModelId,
                                " instanceId=", instanceId);
                        LOG_DEBUG("  MOHD bbox local: (",
                                   wmoModel.boundingBoxMin.x, ", ", wmoModel.boundingBoxMin.y, ", ", wmoModel.boundingBoxMin.z,
                                   ") to (", wmoModel.boundingBoxMax.x, ", ", wmoModel.boundingBoxMax.y, ", ", wmoModel.boundingBoxMax.z, ")");
                        LOG_DEBUG("  WMO pos: (", wmoPos.x, ", ", wmoPos.y, ", ", wmoPos.z,
                                   ") rot: (", wmoRot.x, ", ", wmoRot.y, ", ", wmoRot.z, ")");
                        LOG_DEBUG("  Player render pos: (", spawnRender.x, ", ", spawnRender.y, ", ", spawnRender.z, ")");
                        LOG_DEBUG("  Player canonical: (", spawnCanonical.x, ", ", spawnCanonical.y, ", ", spawnCanonical.z, ")");
                        // Show player position in WMO local space
                        {
                            glm::mat4 instMat(1.0f);
                            instMat = glm::translate(instMat, wmoPos);
                            instMat = glm::rotate(instMat, wmoRot.z, glm::vec3(0,0,1));
                            instMat = glm::rotate(instMat, wmoRot.y, glm::vec3(0,1,0));
                            instMat = glm::rotate(instMat, wmoRot.x, glm::vec3(1,0,0));
                            glm::mat4 invMat = glm::inverse(instMat);
                            glm::vec3 localPlayer = glm::vec3(invMat * glm::vec4(spawnRender, 1.0f));
                            LOG_DEBUG("  Player in WMO local: (", localPlayer.x, ", ", localPlayer.y, ", ", localPlayer.z, ")");
                            bool inside = localPlayer.x >= wmoModel.boundingBoxMin.x && localPlayer.x <= wmoModel.boundingBoxMax.x &&
                                          localPlayer.y >= wmoModel.boundingBoxMin.y && localPlayer.y <= wmoModel.boundingBoxMax.y &&
                                          localPlayer.z >= wmoModel.boundingBoxMin.z && localPlayer.z <= wmoModel.boundingBoxMax.z;
                            LOG_DEBUG("  Player inside MOHD bbox: ", inside ? "YES" : "NO");
                        }

                        // Its groups' liquids, as a tile's building gets them
                        // (0x00793d20 draws a group's liquid with the group,
                        // whoever placed it): Molten Core's lava was never
                        // made (U17). The map change's softReset clears them.
                        if (auto* water = renderer_->getWaterRenderer()) {
                            glm::mat4 liquidMatrix(1.0f);
                            liquidMatrix = glm::translate(liquidMatrix, wmoPos);
                            liquidMatrix = glm::rotate(liquidMatrix, wmoRot.z, glm::vec3(0, 0, 1));
                            liquidMatrix = glm::rotate(liquidMatrix, wmoRot.y, glm::vec3(0, 1, 0));
                            liquidMatrix = glm::rotate(liquidMatrix, wmoRot.x, glm::vec3(1, 0, 0));
                            size_t liquids = 0;
                            rendering::wmo_liquid_load::placeGroupLiquids(
                                wmoModel, 0, wmoModel.groups.size(),
                                [&](const pipeline::WMOLiquid& liquid, uint32_t momtColor, uint32_t group) {
                                    water->loadFromWMO(liquid, liquidMatrix, instanceId, momtColor, group);
                                    ++liquids;
                                });
                            LOG_INFO("Instance WMO liquids: ", liquids, " groups");
                        }

                        // Load doodads from the specified doodad set
                        auto* m2Renderer = renderer_->getM2Renderer();
                        if (m2Renderer && !wmoModel.doodadSets.empty() && !wmoModel.doodads.empty()) {
                            uint32_t setIdx = std::min(static_cast<uint32_t>(wdtInfo.doodadSet),
                                                       static_cast<uint32_t>(wmoModel.doodadSets.size() - 1));
                            const auto& doodadSet = wmoModel.doodadSets[setIdx];

                            showProgress("Loading instance doodads...", 0.75f);
                            glm::mat4 wmoMatrix(1.0f);
                            wmoMatrix = glm::translate(wmoMatrix, wmoPos);
                            wmoMatrix = glm::rotate(wmoMatrix, wmoRot.z, glm::vec3(0, 0, 1));
                            wmoMatrix = glm::rotate(wmoMatrix, wmoRot.y, glm::vec3(0, 1, 0));
                            wmoMatrix = glm::rotate(wmoMatrix, wmoRot.x, glm::vec3(1, 0, 0));

                            uint32_t loadedDoodads = 0;
                            const std::vector<uint8_t> interiorDoodads =
                                pipeline::wmo_doodad_light::interiorDoodads(wmoModel);
                            for (uint32_t di = 0; di < doodadSet.count; di++) {
                                uint32_t doodadIdx = doodadSet.startIndex + di;
                                if (doodadIdx >= wmoModel.doodads.size()) break;

                                const auto& doodad = wmoModel.doodads[doodadIdx];
                                auto nameIt = wmoModel.doodadNames.find(doodad.nameIndex);
                                if (nameIt == wmoModel.doodadNames.end()) continue;

                                std::string m2Path = nameIt->second;
                                if (m2Path.empty()) continue;

                                m2Path = pipeline::modelPathToM2(m2Path);

                                std::vector<uint8_t> m2Data = assetManager_->readFile(m2Path);
                                if (m2Data.empty()) continue;

                                pipeline::M2Model m2Model = pipeline::M2Loader::load(m2Data);
                                m2Model.name = m2Path;

                                std::string skinPath = pipeline::skinPathForM2(m2Path);
                                std::vector<uint8_t> skinData = assetManager_->readFile(skinPath);
                                if (!skinData.empty() && m2Model.version >= 264) {
                                    pipeline::M2Loader::loadSkin(skinData, m2Model);
                                }
                                if (!m2Model.hasWorldContent()) continue;

                                glm::quat fixedRotation(doodad.rotation.w, doodad.rotation.x,
                                                        doodad.rotation.y, doodad.rotation.z);
                                glm::mat4 doodadLocal(1.0f);
                                doodadLocal = glm::translate(doodadLocal, doodad.position);
                                doodadLocal *= glm::mat4_cast(fixedRotation);
                                doodadLocal = glm::scale(doodadLocal, glm::vec3(doodad.scale));

                                glm::mat4 worldMatrix = wmoMatrix * doodadLocal;
                                glm::vec3 worldPos = glm::vec3(worldMatrix[3]);

                                uint32_t doodadModelId = static_cast<uint32_t>(std::hash<std::string>{}(m2Path));
                                if (!m2Renderer->loadModel(std::move(m2Model), doodadModelId)) continue;
                                uint32_t doodadInstId = m2Renderer->createInstanceWithMatrix(doodadModelId, worldMatrix, worldPos);
                                if (doodadInstId) {
                                    // A map doodad's events (0x007bef40 ->
                                    // 0x007bd5a0).
                                    m2Renderer->setInstanceEventOwner(
                                        doodadInstId, rendering::m2_event::Owner::Doodad, 0);
                                    // An interior group's doodad is lit by its
                                    // own colour (0x007bf740, 0x007c1150).
                                    if (doodadIdx < interiorDoodads.size() && interiorDoodads[doodadIdx]) {
                                        const auto light =
                                            pipeline::wmo_doodad_light::doodadLight(doodad.color);
                                        m2Renderer->setInstanceInteriorLight(doodadInstId, light.ambient,
                                                                             light.direct);
                                    }
                                    // Drawn with its rooms (U14).
                                    wmoRenderer->addRoomDoodad(instanceId, doodadInstId, doodadIdx);
                                }
                                loadedDoodads++;
                            }
                            LOG_INFO("Loaded ", loadedDoodads, " instance WMO doodads");
                        }
                    } else {
                        LOG_WARNING("Failed to create instance WMO instance");
                    }
                } else {
                    LOG_WARNING("Failed to load instance WMO model");
                }
            } else {
                LOG_WARNING("Failed to read root WMO file: ", wdtInfo.rootWMOPath);
            }

        }

        // Snap player to WMO floor so they don't fall through on first frame
        if (wmoRenderer && renderer_) {
            glm::vec3 playerPos = renderer_->getCharacterPosition();
            // getFloorHeight deliberately rejects probes far above a WMO's bounds.
            // Keep this within its step-up window; a +50 probe made low-ceiling
            // instances such as The Stockade fail their otherwise valid floor hit.
            auto floor = wmoRenderer->getFloorHeight(playerPos.x, playerPos.y, playerPos.z + 5.0f);
            if (floor) {
                playerPos.z = *floor + 0.1f;  // Small offset above floor
                renderer_->getCharacterPosition() = playerPos;
                if (gameHandler_) {
                    glm::vec3 canonical = core::coords::renderToCanonical(playerPos);
                    gameHandler_->setPosition(canonical.x, canonical.y, canonical.z);
                }
                LOG_INFO("Snapped player to instance WMO floor: z=", *floor);
            } else {
                // Fires routinely for this map's floor-query path (correlates with the
                // warmup ground-check below also failing to find a floor here) without
                // visible player impact so far - the server-provided spawn position
                // already lands correctly. Demoted from WARNING; if this map ever does
                // let a player fall through, this and the warmup hard-cap message are
                // the first places to look.
                LOG_DEBUG("Could not find WMO floor at player spawn (",
                           playerPos.x, ", ", playerPos.y, ", ", playerPos.z, ")");
            }
        }

        // Diagnostic: verify WMO renderer state after instance loading
        LOG_DEBUG("=== INSTANCE WMO LOAD COMPLETE ===");
        LOG_DEBUG("  wmoRenderer models loaded: ", wmoRenderer->getLoadedModelCount());
        LOG_DEBUG("  wmoRenderer instances: ", wmoRenderer->getInstanceCount());

        terrainOk = true;  // Mark as OK so post-load setup runs
    } else {
        // ---- Normal ADT-based map ----
        renderer_->setGlobalWmoMapArea(0);
        // Compute ADT tile from canonical coordinates
        auto [tileX, tileY] = core::coords::canonicalToTile(spawnCanonical.x, spawnCanonical.y);
        std::string adtPath = "World\\Maps\\" + mapName + "\\" + mapName + "_" +
                              std::to_string(tileX) + "_" + std::to_string(tileY) + ".adt";
        LOG_INFO("Loading ADT tile [", tileX, ",", tileY, "] from canonical (",
                 spawnCanonical.x, ", ", spawnCanonical.y, ", ", spawnCanonical.z, ")");

        // Load the initial terrain tile
        {
            core::LoadStageScope stage("world load: renderers");
            RendererBar bar(showProgress, loadingScreen, 0.20f, 0.35f);
            terrainOk = renderer_->loadTestTerrain(assetManager_, adtPath);
        }
        if (!terrainOk) {
            LOG_WARNING("Could not load terrain for online world - atmospheric rendering only");
        } else {
            LOG_INFO("Online world terrain loading initiated");
        }

        // Every sub-renderer. initializeRenderers does this too, and it runs
        // once - so on a map change what it set stayed on the first map.
        renderer_->setActiveMapName(mapName);

        // Character renderer is created inside loadTestTerrain(), so spawn the
        // player model now that the renderer actually exists.
        if (!app_.playerCharacterSpawned) {
            core::LoadStageScope stage("world load: player model");
            app_.spawnPlayerCharacter();
            if (appearanceComposer_) appearanceComposer_->loadEquippedWeapons();
        }

        showProgress("Streaming terrain tiles...", 0.35f);
        core::LoadStageScope streamStage("world load: terrain tiles (stream wait)");

        // Wait for surrounding terrain tiles to stream in
        if (terrainOk && renderer_->getTerrainManager() && renderer_->getCamera()) {
            auto* terrainMgr = renderer_->getTerrainManager();
            auto* camera = renderer_->getCamera();

            // What the far clip reaches about the spawn, whichever way the
            // camera will look (terrain_stream_set.hpp) - the rest streams
            // in-game as the player moves.
            renderer_->enterMap(mapId);
            terrainMgr->setLoadReach(renderer_->getTerrainLoadReach());
            terrainMgr->setUnloadReach(renderer_->getTerrainUnloadReach());

            // Trigger tile streaming for surrounding area
            (void)terrainMgr->takeWorkerReport();  // counted from here
            terrainMgr->update(*camera, 1.0f);

            auto startTime = std::chrono::high_resolution_clock::now();
            auto lastProgressTime = startTime;
            const float maxWaitSeconds = 60.0f;
            const float stallSeconds = 10.0f;
            int initialRemaining = terrainMgr->getRemainingTileCount();
            if (initialRemaining < 1) initialRemaining = 1;
            int lastRemaining = initialRemaining;
            // What the wait costs, said once it is over: how long, and how
            // much of it the main thread spent finalizing tiles.
            double finalizeSec = 0.0;
            int finalizedTiles = 0;
            int waitFrames = 0;
            int luaCyclesLeft = 2;  // the first may have begun before this load

            // Wait until all pending + ready-queue tiles are finalized
            while (terrainMgr->getRemainingTileCount() > 0) {
                ++waitFrames;
                // This loop presents its own frames but never reaches showProgress,
                // so it must beat the watchdog itself or the whole tile stream reads
                // as a hung main loop.
                app_.beatWatchdog();
                app_.pumpMcpWhileLoading();
                app_.releaseMemoryForSystem();
                SDL_Event event;
                while (SDL_PollEvent(&event)) {
                    if (event.type == SDL_EVENT_QUIT) {
                        window_->setShouldClose(true);
                        loadingScreen->shutdown();
                        return;
                    }
                    if (event.type == SDL_EVENT_WINDOW_RESIZED) {
                        int w = event.window.data1;
                        int h = event.window.data2;
                        window_->setSize(w, h);
                        // Vulkan viewport set in command buffer
                        if (renderer_->getCamera()) {
                            renderer_->getCamera()->setAspectRatio(static_cast<float>(w) / h);
                        }
                    }
                }

                // Trigger new streaming - enqueue tiles for background workers
                terrainMgr->update(*camera, 0.016f);

                // Process ONE tile per iteration so the progress bar updates
                // smoothly between tiles instead of stalling on large batches.
                // (Several a frame in one upload batch was tried and measured:
                // the frames saved went into a longer upload wait per batch.)
                {
                    const auto finStart = std::chrono::steady_clock::now();
                    core::LoadStageScope finalizeStage("world load: terrain tile finalize");
                    // A long tile draws the screen as it goes (T460: 1.1-2.4 s
                    // tiles with no frame), with the bar and text it had.
                    finalizedTiles += terrainMgr->processOneReadyTile([&] {
                        app_.beatWatchdog();
                        if (gameHandler_) gameHandler_->loadingKeepAlive(/*starting=*/false);
                        if (!loadingScreenOk) return;
                        loadingScreen->render();
                        window_->swapBuffers();
                    });
                    finalizeSec += std::chrono::duration<double>(std::chrono::steady_clock::now() - finStart).count();
                }

                int remaining = terrainMgr->getRemainingTileCount();
                int loaded = terrainMgr->getLoadedTileCount();
                int total = loaded + remaining;
                if (total < 1) total = 1;
                float tileProgress = static_cast<float>(loaded) / static_cast<float>(total);
                float progress = 0.35f + tileProgress * 0.50f;

                auto now = std::chrono::high_resolution_clock::now();
                float elapsedSec = std::chrono::duration<float>(now - startTime).count();

                char buf[192];
                if (loaded > 0 && remaining > 0) {
                    float tilesPerSec = static_cast<float>(loaded) / std::max(elapsedSec, 0.1f);
                    float etaSec = static_cast<float>(remaining) / std::max(tilesPerSec, 0.1f);
                    snprintf(buf, sizeof(buf), "Loading terrain... %d / %d tiles (%.0f tiles/s, ~%.0fs remaining)",
                             loaded, total, tilesPerSec, etaSec);
                } else {
                    snprintf(buf, sizeof(buf), "Loading terrain... %d / %d tiles",
                             loaded, total);
                }

                if (gameHandler_) gameHandler_->loadingKeepAlive(/*starting=*/false);
                if (loadingScreenOk) {
                    loadingScreen->setStatus(buf);
                    loadingScreen->setProgress(progress);
                    loadingScreen->render();
                    window_->swapBuffers();
                }

                if (remaining != lastRemaining) {
                    lastRemaining = remaining;
                    lastProgressTime = now;
                }

                auto elapsed = std::chrono::high_resolution_clock::now() - startTime;
                if (std::chrono::duration<float>(elapsed).count() > maxWaitSeconds) {
                    LOG_WARNING("Online terrain streaming timeout after ", maxWaitSeconds, "s");
                    break;
                }
                auto stalledFor = std::chrono::high_resolution_clock::now() - lastProgressTime;
                if (std::chrono::duration<float>(stalledFor).count() > stallSeconds) {
                    LOG_WARNING("Online terrain streaming stalled for ", stallSeconds,
                                "s (remaining=", lastRemaining, "), continuing without full preload");
                    break;
                }

                // Don't sleep if there are more tiles to finalize - keep processing
                if (remaining > 0 && terrainMgr->getReadyQueueCount() == 0) {
                    // The sleep's own time first goes to the interface's Lua
                    // garbage (memory_round2 5): on a map change ~100 MB of it
                    // waits for the incremental collector. Steps only, up to
                    // 2 ms before the sleep would end, until two cycles ended
                    // in this load - nothing here when a tile is ready.
                    const auto sleepEnd = std::chrono::steady_clock::now() + std::chrono::milliseconds(16);
                    if (luaCyclesLeft > 0)
                        luaCyclesLeft -= app_.stepLuaGarbageUntil(sleepEnd - std::chrono::milliseconds(2));
                    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                        sleepEnd - std::chrono::steady_clock::now()).count();
                    if (left > 0) SDL_Delay(static_cast<uint32_t>(left));
                }
            }

            LOG_INFO("Online terrain streaming complete: ", terrainMgr->getLoadedTileCount(), " tiles loaded; ",
                     2 - luaCyclesLeft, " Lua GC cycle(s) ended in its idle time");
            // And the workers' side: what preparing the tiles cost them, and
            // how often they waited on a full ready queue. Many such waits
            // say the main thread's finalizing is what holds the entry back.
            const auto workers = terrainMgr->takeWorkerReport();
            LOG_WARNING("Terrain wait: ",
                        std::chrono::duration<double>(std::chrono::high_resolution_clock::now() - startTime).count(),
                        " s, ", finalizedTiles, " tiles finalized in ", finalizeSec, " s over ", waitFrames,
                        " loading-screen frames; ", workers.workers, " workers prepared tiles in ",
                        workers.prepareSec, " s together and waited ", workers.readyFullWaits,
                        " times on a full ready queue");

            // The load reach is kept to the far clip's from here on
            // (Application's per-frame streaming settings).

            // No floor grid is computed here. One was, over every building on
            // the map from ten yards above its top - which is outside the
            // height window getFloorHeight answers in (a building is looked at
            // from at most four yards above its bounds), so all 796874 samples
            // over Kalimdor came back empty, each building under the start
            // logged "No WMO floor" 32 times, and nothing ever read the grid.
            // The client has no such pass: its height query (0x007c2a70) is
            // a segment cast down from the unit when it is asked.
        }
    }
}

void WorldLoader::loadOnlineWorldTerrain(uint32_t mapId, float x, float y, float z) {
    if (!renderer_ || !assetManager_ || !assetManager_->isInitialized()) {
        LOG_WARNING("Cannot load online terrain: renderer or assets not ready");
        return;
    }

    // Guard against re-entrant calls. The worldEntryCallback defers new
    // entries while this flag is set; we process them at the end.
    loadingWorld_ = true;
    const auto entryStart = std::chrono::steady_clock::now();
    pendingWorldEntry_.reset();
    // Named in the stall lines (core/load_stage.hpp); none once it returns.
    core::LoadStageScope stageScope("world load: loading screen");

    // --- Loading screen for online mode ---
    auto loadingScreenOwned = std::make_unique<rendering::LoadingScreen>();
    rendering::LoadingScreen& loadingScreen = *loadingScreenOwned;
    loadingScreen.setVkContext(window_->getVkContext());
    loadingScreen.setSDLWindow(window_->getSDLWindow());
    if (gameHandler_) {
        if (const auto crossing = gameHandler_->takeLoadingScreenCrossing())
            loadingScreen.setTransportCrossing(
                crossing->taxiPathId, crossing->fromMapId,
                crossing->leftFromWire
                    ? std::optional<rendering::loading_screen_route::Point>(
                          rendering::loading_screen_route::Point{crossing->leftFromWire->x, crossing->leftFromWire->y})
                    : std::nullopt);
    }
    bool loadingScreenOk = loadingScreen.initialize(assetManager_, mapId);
    // 0x004d9c00: the next of the game's tips, where it is the way into the world.
    if (gameHandler_ && gameHandler_->takeLoadingTip() && addons::storedCVarValue("showGameTips", "1") != "0") {
        if (const auto tips = assetManager_->loadDBCOptional("GameTips.dbc")) {
            const int row = rendering::loading_tip::row(std::atoi(addons::storedCVarValue("gameTip", "0").c_str()),
                                                        static_cast<int>(tips->getRecordCount()));
            if (row >= 0) {
                loadingScreen.setTip(tips->getString(static_cast<uint32_t>(row), 1));
                addons::setStoredCVar("gameTip", std::to_string(row + 1));
            }
        }
    }
    // 0x0040a990: the loading screen starts the keep-alive's thirty seconds.
    if (gameHandler_) gameHandler_->loadingKeepAlive(/*starting=*/true);

    auto showProgress = [&](const char* msg, float progress) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT) {
                window_->setShouldClose(true);
                loadingScreen.shutdown();
                return;
            }
            if (event.type == SDL_EVENT_WINDOW_RESIZED) {
                int w = event.window.data1;
                int h = event.window.data2;
                window_->setSize(w, h);
                // Vulkan viewport set in command buffer
                if (renderer_ && renderer_->getCamera()) {
                    renderer_->getCamera()->setAspectRatio(static_cast<float>(w) / h);
                }
            }
        }
        // The world load blocks the main loop for over a second while presenting its
        // own frames. Beat the watchdog so it does not read a healthy load as a hang
        // and force-release the player's mouse capture.
        app_.beatWatchdog();
        app_.pumpMcpWhileLoading(msg, progress);
        // A phone's low-memory warning is acted on here too (memory_round2 4).
        app_.releaseMemoryForSystem();
        // 0x0040a920 -> 0x00408520: each progress step, a keep-alive once the
        // thirty seconds are up.
        if (gameHandler_) gameHandler_->loadingKeepAlive(/*starting=*/false);
        if (!loadingScreenOk) return;
        loadingScreen.setStatus(msg);
        loadingScreen.setProgress(progress);
        loadingScreen.render();
        window_->swapBuffers();
    };

    // Everything a slow step needs to keep the screen alive.
    LoadingUi loadingUi;
    loadingUi.screen = &loadingScreen;
    loadingUi.window = window_;
    loadingUi.ok = loadingScreenOk;
    loadingUi.showProgress = showProgress;

#ifdef WOWEE_MOBILE
    // With the streamed data a read on this thread may wait a second or more
    // for the server (ChunkCache::ensure); on a phone that was a frozen,
    // unanswering app. While it waits the screen goes on as between the
    // steps here: events, the watchdog, the keep-alive and a frame - not
    // inside an upload batch, whose command buffer is being recorded. A quit
    // only marks the window; the step that waited ends the load as before.
    pipeline::stream_wait::PumpWhileWaiting pumpWhileStreaming([&] {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT) window_->setShouldClose(true);
            if (event.type == SDL_EVENT_WINDOW_RESIZED) {
                const int w = event.window.data1;
                const int h = event.window.data2;
                window_->setSize(w, h);
                if (renderer_ && renderer_->getCamera() && h > 0)
                    renderer_->getCamera()->setAspectRatio(static_cast<float>(w) / static_cast<float>(h));
            }
        }
        app_.beatWatchdog();
        if (gameHandler_) gameHandler_->loadingKeepAlive(/*starting=*/false);
        auto* vk = window_->getVkContext();
        if (!loadingScreenOk || window_->shouldClose() || (vk && vk->isInUploadBatch()) ||
            !pipeline::stream_wait::loadingScreenUp())
            return;
        loadingScreen.render();
        window_->swapBuffers();
    });
#endif

    showProgress("Entering world...", 0.0f);
    // A phone's first entry: the DBC pre-load its SMSG_LOGIN_VERIFY_WORLD
    // left for here, where the screen goes on while it reads.
    if (gameHandler_) {
        core::LoadStageScope stage("world load: DBC pre-load");
        gameHandler_->runPendingDbcPreload();
    }
    core::setLoadStage("world load: old map cleanup");

    // --- Clean up previous map's state on map change ---
    // (Same cleanup as logout, but preserves player identity and renderer objects.)
    LOG_DEBUG("loadOnlineWorldTerrain: mapId=", mapId, " loadedMapId_=", loadedMapId_);
    bool hasRendererData = renderer_ && (renderer_->getWMORenderer() || renderer_->getM2Renderer());
    if (loadedMapId_ != 0xFFFFFFFF || hasRendererData) {
        LOG_WARNING("Map change: cleaning up old map ", loadedMapId_, " before loading map ", mapId);
        // What the old map came to, and what is left of it once it is gone:
        // the memory log of every map change, behind the loading screen.
        const std::string changeName = std::to_string(static_cast<int32_t>(loadedMapId_)) + " -> " + std::to_string(mapId);
        // Counted beside the loading screen, which is drawn while it counts
        // (T458: 1.5-6 s with no frame while it was counted here).
        const auto keepScreen = [&showProgress] { showProgress("Entering world...", 0.0f); };
        app_.logMemory("before", "map " + changeName + ", before the old one is cleared", keepScreen);
        // The screen drawn again between the cleanup's steps, as 0x0040a920
        // draws per progress step (T458: 5-6 s spans with no frame here).
        showProgress("Entering world...", 0.0f);
        // A world rebuilt on the same map (a far move was, before such moves
        // were taken as the client takes them, relocateOnLoadedMap) is to
        // the server nothing that left: what it shows the whole map - Undercity's
        // lifts and their gates are static transports it sends once - is
        // still known to the client and never sent again. Dropped with the
        // old world's instances and transports below, the lifts were gone
        // after any teleport away and back until the next real map change.
        // The known entities are spawned again into the rebuilt world, as
        // after a lost device.
        //
        // The first entry after a logout comes here too, the renderers being
        // there from the last session: the server sends what it shows the
        // whole map as soon as the character is in, ahead of this load, and
        // the queues and transports dropped below took the lifts with them -
        // Undercity's were gone after any relog until the client restarted.
        // What this session knows was all sent for this entry.
        if (loadedMapId_ == mapId || loadedMapId_ == 0xFFFFFFFF) respawnKnownEntitiesOnLoad_ = true;

        // Clear pending queues first (these don't touch GPU resources)
        entitySpawner_->clearAllQueues();

        // Transport GUIDs are reused across maps (for example, Undercity elevator
        // GUIDs become Deeprun tram GUIDs). The renderer instances are map-local,
        // so the logical transport/path state must be map-local too; otherwise a
        // newly spawned SubwayCar is rebound to the old elevator path.
        //
        // Only on another map, though. On the same map - a far move rebuilt as
        // a map change, or the first entry after a logout, whose transports
        // were all sent for this entry - the server has taken nothing away:
        // the transports stay on their routes and clocks and are bound to the
        // models spawned for them again.
        if (gameHandler_) {
            if (auto* tm = gameHandler_->getTransportManager()) {
                if (loadedMapId_ == mapId || loadedMapId_ == 0xFFFFFFFF) {
                    // And the player stays on the transport the move left
                    // them on: the server takes a ship's passengers along
                    // when it moves the ship to another part of its route
                    // on the same map (MSG_MOVE_TELEPORT with the transport
                    // in it - the Grom'gol zeppelin from Tirisfal to
                    // Stranglethorn), and that move is rebuilt as this.
                    // Let go here, the rider stood in the air after the
                    // loading screen and fell into the sea.
                    tm->releaseRenderInstances("world rebuilt on the same map");
                } else {
                    gameHandler_->clearPlayerTransport();
                    const std::string reason = "map change " + std::to_string(loadedMapId_) + " -> " +
                                               std::to_string(mapId) + " (SMSG_NEW_WORLD)";
                    tm->clearTransports(reason.c_str());
                }
            }
        }

        if (renderer_) {
            // Clear all world geometry from old map (including textures/models).
            // WMO clearAll and M2 clear both call vkDeviceWaitIdle internally,
            // ensuring no GPU command buffers reference old resources.
            if (auto* wmo = renderer_->getWMORenderer()) {
                wmo->clearAll();
            }
            if (auto* m2 = renderer_->getM2Renderer()) {
                m2->clear();
            }
            showProgress("Entering world...", 0.0f);

            // Full clear of character renderer: removes all instances, models,
            // textures, and resets descriptor pools. This prevents stale GPU
            // resources from accumulating across map changes (old creature
            // models, bone buffers, texture descriptor sets) which can cause
            // VK_ERROR_DEVICE_LOST on some drivers.
            if (auto* cr = renderer_->getCharacterRenderer()) {
                cr->clear();
                renderer_->setCharacterFollow(0);
            }
            // Reset equipment dirty tracking so composited textures are rebuilt
            // after spawnPlayerCharacter() recreates the character instance.
            if (gameHandler_) {
                gameHandler_->resetEquipmentDirtyTracking();
            }

            if (auto* terrain = renderer_->getTerrainManager()) {
                terrain->softReset();
                terrain->setStreamingEnabled(true);  // Re-enable in case previous map disabled it
            }
            if (auto* questMarkers = renderer_->getQuestGiverMarkers()) {
                questMarkers->clear();
            }
            if (auto* footprints = renderer_->getFootprintRenderer()) {
                footprints->clear();
            }
            if (auto* ac = renderer_->getAnimationController()) ac->clearMount();
        }

        // Clear application-level instance tracking (after renderer cleanup)
        entitySpawner_->resetAllState();

        // Force player character re-spawn on new map
        app_.playerCharacterSpawned = false;
        showProgress("Entering world...", 0.0f);
        app_.logMemory("cleared", "map " + changeName + ", the old one cleared", keepScreen);
        showProgress("Entering world...", 0.0f);
    }

    // Resolve map folder name from Map.dbc (authoritative for world/instance maps).
    // This is required for instances like DeeprunTram (map 369) that are not Azeroth/Kalimdor.
    core::setLoadStage("world load: Map.dbc");
    if (!mapNameCacheLoaded_ && assetManager_ && assetManager_->isInitialized()) {
        mapNameCacheLoaded_ = true;
        if (auto mapDbc = assetManager_->loadDBC("Map.dbc"); mapDbc && mapDbc->isLoaded()) {
            mapNameById_.reserve(mapDbc->getRecordCount());
            const auto* mapL = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("Map") : nullptr;
            const uint32_t areaCol = mapL ? mapL->tryField("AreaTableID") : 0xFFFFFFFFu;
            for (uint32_t i = 0; i < mapDbc->getRecordCount(); i++) {
                uint32_t id = mapDbc->getUInt32(i, mapL ? (*mapL)["ID"] : 0);
                if (areaCol < mapDbc->getFieldCount()) {
                    if (const uint32_t area = mapDbc->getUInt32(i, areaCol); area != 0) mapAreaById_[id] = area;
                }
                std::string internalName = mapDbc->getString(i, mapL ? (*mapL)["InternalName"] : 1);
                if (!internalName.empty() && mapNameById_.find(id) == mapNameById_.end()) {
                    mapNameById_[id] = std::move(internalName);
                }
            }
            LOG_INFO("Loaded Map.dbc map-name cache: ", mapNameById_.size(), " entries");
        } else {
            LOG_WARNING("Map.dbc not available; using fallback map-id mapping");
        }
    }

    std::string mapName;
    if (auto it = mapNameById_.find(mapId); it != mapNameById_.end()) {
        mapName = it->second;
    } else {
        mapName = mapIdToName(mapId);
    }
    if (mapName.empty()) {
        LOG_WARNING("Unknown mapId ", mapId, " (no Map.dbc entry); falling back to Azeroth");
        mapName = "Azeroth";
    }
    LOG_INFO("Loading online world terrain for map '", mapName, "' (ID ", mapId, ")");

    // Cancel any stale preload (if it was for a different map, the file cache
    // still retains whatever was loaded - it doesn't hurt).
    core::setLoadStage("world load: world preload cancel");
    if (worldPreload_) {
        if (worldPreload_->mapId == mapId) {
            LOG_INFO("World preload: cache-warm hit for map '", mapName, "'");
        } else {
            LOG_INFO("World preload: map mismatch (preloaded ", worldPreload_->mapName,
                     ", entering ", mapName, ")");
        }
    }
    cancelWorldPreload();

    // Save this world info for next session's early preload
    core::setLoadStage("world load: last world info save");
    saveLastWorldInfo(mapId, mapName, x, y);
    core::setLoadStage("world load: camera / map name to the renderers");

    // Convert server coordinates to canonical WoW coordinates
    // Server sends: X=West (canonical.Y), Y=North (canonical.X), Z=Up
    glm::vec3 spawnCanonical = core::coords::serverToCanonical(glm::vec3(x, y, z));
    glm::vec3 spawnRender = core::coords::canonicalToRender(spawnCanonical);

    // Set camera position and facing from server orientation
    float spawnYawDeg = 0.0f;
    if (gameHandler_) {
        float canonicalYaw = gameHandler_->getMovementInfo().orientation;
        spawnYawDeg = core::coords::canonicalToCharacterYawDeg(canonicalYaw);
    }
    // How the player has the camera, before it is put to the new place below.
    rendering::CameraStand keptCamera;
    if (renderer_->getCameraController()) {
        const auto view = renderer_->getCameraController()->currentViewPose();
        keptCamera = {.distance = view.distance, .pitchDown = view.pitch};
        renderer_->getCameraController()->setOnlineMode(true);
        renderer_->getCameraController()->setDefaultSpawn(spawnRender, spawnYawDeg, -15.0f);
        renderer_->getCameraController()->reset();
    }
    renderer_->setCharacterYaw(spawnYawDeg);

    // Every sub-renderer.
    renderer_->setActiveMapName(mapName);

    // NOTE: TransportManager renderer connection moved to after initializeRenderers (later in this function)

    // Connect WMORenderer to M2Renderer (for hierarchical transforms: doodads following WMO parents)
    if (renderer_->getWMORenderer() && renderer_->getM2Renderer()) {
        renderer_->getWMORenderer()->setM2Renderer(renderer_->getM2Renderer());
        LOG_INFO("WMORenderer connected to M2Renderer for hierarchical doodad transforms");
    }

    showProgress("Loading character model...", 0.05f);

    // Build faction hostility map for this character's race
    core::setLoadStage("world load: faction hostility map");
    if (gameHandler_) {
        const game::Character* activeChar = gameHandler_->getActiveCharacter();
        if (activeChar) {
            app_.buildFactionHostilityMap(static_cast<uint8_t>(activeChar->race));
        }
    }

    // Spawn player model for online mode (skip if already spawned, e.g. teleport)
    if (gameHandler_) {
        const game::Character* activeChar = gameHandler_->getActiveCharacter();
        if (activeChar) {
            const uint64_t activeGuid = gameHandler_->getActiveCharacterGuid();
            const bool appearanceChanged =
                (activeGuid != app_.spawnedPlayerGuid_) ||
                (activeChar->appearanceBytes != app_.spawnedAppearanceBytes_) ||
                (activeChar->facialFeatures != app_.spawnedFacialFeatures_) ||
                (activeChar->race != app_.playerRace_) ||
                (activeChar->gender != app_.playerGender_) ||
                (activeChar->characterClass != app_.playerClass_);

            if (!app_.playerCharacterSpawned || appearanceChanged) {
                if (appearanceChanged) {
                    LOG_INFO("Respawning player model for new/changed character: guid=0x",
                             std::hex, activeGuid, std::dec);
                }
                // Remove old instance so we don't keep stale visuals.
                if (renderer_ && renderer_->getCharacterRenderer()) {
                    uint32_t oldInst = renderer_->getCharacterInstanceId();
                    if (oldInst > 0) {
                        renderer_->setCharacterFollow(0);
                        if (auto* ac = renderer_->getAnimationController()) ac->clearMount();
                        renderer_->getCharacterRenderer()->removeInstance(oldInst);
                    }
                }
                app_.playerCharacterSpawned = false;
                app_.spawnedPlayerGuid_ = 0;
                app_.spawnedAppearanceBytes_ = 0;
                app_.spawnedFacialFeatures_ = 0;

                app_.playerRace_ = activeChar->race;
                app_.playerGender_ = activeChar->gender;
                app_.playerClass_ = activeChar->characterClass;
                app_.spawnSnapToGround = false;
                core::setLoadStage("world load: player model");
                if (appearanceComposer_) appearanceComposer_->loadEquippedWeapons(); // will no-op until instance exists
                app_.spawnPlayerCharacter();
            }
            renderer_->getCharacterPosition() = spawnRender;
            LOG_INFO("Online player at render pos (", spawnRender.x, ", ", spawnRender.y, ", ", spawnRender.z, ")");
        } else {
            LOG_WARNING("No active character found for player model spawning");
        }
    }

    showProgress("Loading terrain...", 0.20f);
    core::setLoadStage("world load: map geometry");

    // The map's geometry, and the loading screen it takes with it.
    loadMapGeometry(mapId, mapName, spawnCanonical, spawnRender, loadingUi);

    // Snap player to loaded terrain so they don't spawn underground
    if (renderer_->getCameraController()) {
        renderer_->getCameraController()->reset();
        // And the game handler where the player now is. Through the load it
        // kept the place the player left on the last map (the frames drawn
        // behind the loading screen sync the character's old position), and
        // the first packet sent here - MSG_MOVE_START_SWIM for a player put
        // into water - went out from there: from Mulgore's lake, on the
        // Undercity's map.
        if (gameHandler_) {
            const glm::vec3 placed = core::coords::renderToCanonical(renderer_->getCharacterPosition());
            gameHandler_->setPosition(placed.x, placed.y, placed.z);
        }
        // From another map it stands as it did; at the login where the player
        // left it last time (0x005ff3e0), or the client's own defaults for
        // its default camera style (5.55 yards, 10 degrees down: the table at
        // 0x00ad1ba8, row 2). The CVar counts pitch down as positive; this
        // camera counts it up.
        const bool mapChange = app_.addonsLoaded_;
        const auto stand = rendering::cameraStandOnEntry(mapChange, keptCamera, [] {
            return rendering::CameraStand{
                .distance = std::strtof(addons::storedCVarValue("cameraSavedDistance", "5.55").c_str(), nullptr),
                .pitchDown = std::strtof(addons::storedCVarValue("cameraSavedPitch", "10.0").c_str(), nullptr)};
        });
        renderer_->getCameraController()->restoreSaved(stand.distance, -stand.pitchDown);
        if (!mapChange) {
            renderer_->getCameraController()->restoreSavedVehicleDistance(
                std::strtof(addons::storedCVarValue("cameraSavedVehicleDistance", "-1.0").c_str(), nullptr));
        }
    }
    renderer_->setCharacterYaw(spawnYawDeg);
    // Drawn facing that way from the start, not shuffled round from the last world.
    renderer_->snapCharacterBodyYaw();

    // Test transport disabled - real transports come from server via UPDATEFLAG_TRANSPORT
    showProgress("Finalizing world...", 0.94f);
    // setupTestTransport();

    // Connect TransportManager to renderers (must happen AFTER initializeRenderers)
    if (gameHandler_ && gameHandler_->getTransportManager()) {
        auto* tm = gameHandler_->getTransportManager();
        if (renderer_->getWMORenderer()) tm->setWMORenderer(renderer_->getWMORenderer());
        if (renderer_->getM2Renderer()) tm->setM2Renderer(renderer_->getM2Renderer());
        LOG_DEBUG("TransportManager connected: wmoR=", (renderer_->getWMORenderer() ? "yes" : "NULL"),
                   " m2R=", (renderer_->getM2Renderer() ? "yes" : "NULL"));
    }

    // Set up NPC animation callbacks (for online creatures)
    showProgress("Preparing creatures...", 0.97f);
    if (gameHandler_ && renderer_ && renderer_->getCharacterRenderer()) {
        auto* cr = renderer_->getCharacterRenderer();
        auto* spawner = entitySpawner_;

        // Its death line only when seen dying (GameHandler::setUnitDiedCallback).
        gameHandler_->setUnitDiedCallback([spawner](uint64_t guid) { spawner->playUnitDeathSound(guid); });
        gameHandler_->setNpcDeathCallback([cr, spawner](uint64_t guid) {
            spawner->markCreatureDead(guid);
            uint32_t instanceId = spawner->getCreatureInstanceId(guid);
            if (instanceId == 0) instanceId = spawner->getPlayerInstanceId(guid);
            // 0x0073af80: Drown or DeathStart (falling back to Death).
            if (instanceId != 0 && cr) {
                cr->playAnimation(instanceId, spawner->dyingAnimation(guid, instanceId), false);
            }
        });

        gameHandler_->setNpcRespawnCallback([cr, spawner](uint64_t guid) {
            spawner->unmarkCreatureDead(guid);
            uint32_t instanceId = spawner->getCreatureInstanceId(guid);
            if (instanceId == 0) instanceId = spawner->getPlayerInstanceId(guid);
            if (instanceId != 0 && cr) {
                cr->playAnimation(instanceId, rendering::anim::STAND, true);
            }
        });

    }

    // A world rebuilt after a lost device: the entities the session knows were
    // dropped with their render instances, and the server will not send them
    // again. Handed to the spawner here, once the renderers they go into
    // exist, so the warmup below drains them behind the loading screen.
    if (std::exchange(respawnKnownEntitiesOnLoad_, false) && gameHandler_) {
        gameHandler_->respawnKnownEntities();
    }

    // The world is loaded: the server is told (MovementHandler::holdWorldportAck)
    // and puts the player and the units about into it.
    if (gameHandler_) {
        if (auto* mh = gameHandler_->getMovementHandler()) mh->releaseWorldportAck();
    }

    // Keep the loading screen visible until all spawn/equipment/gameobject queues
    // are fully drained. This ensures the player sees a fully populated world
    // (character clothed, NPCs placed, game objects loaded) when the screen drops.
    core::setLoadStage("world load: warmup");
    {
        const float kMinWarmupSeconds = 2.0f;   // minimum time to drain network packets
        const float kMaxWarmupSeconds = 25.0f;  // hard cap to avoid infinite stall
        // The floor is waited for longer than the rest. Entering with work
        // still queued costs a few pop-ins; entering with no floor leaves
        // the character hanging in the air over Dalaran, or under Undercity,
        // until it streams in - which is what the loading screen is for.
        const float kMaxGroundWaitSeconds = 90.0f;
        const auto warmupStart = std::chrono::high_resolution_clock::now();
        // NPCs dressed on the spot while the loading screen is up (see
        // EntitySpawner::setDressPrefetchBypass), however the warmup ends.
        struct DressBypass {
            EntitySpawner* spawner;
            explicit DressBypass(EntitySpawner* s) : spawner(s) { if (spawner) spawner->setDressPrefetchBypass(true); }
            ~DressBypass() { if (spawner) spawner->setDressPrefetchBypass(false); }
        } dressBypass(entitySpawner_);
        // Track consecutive idle iterations (all queues empty) to detect convergence
        int idleIterations = 0;
        const int kIdleThreshold = 5;  // require 5 consecutive empty loops (~80ms)
        // Throttle for the "ground not ready" debug log below - must be a fresh local
        // (not static), since a static here would retain its value across separate
        // warmup calls (e.g. different map loads) and could suppress logging on a
        // later call for a long time after an earlier call ran close to the hard cap.
        float lastGroundNotReadyLogTime = -1000.0f;
        // Where the warmup's time goes, stage by stage, logged once a second
        // with what is still queued: the loading screen's own profile.
        using WarmupClock = std::chrono::steady_clock;
        enum WarmupStage { kStageNet, kStageWorld, kStageSpawn, kStageMaps, kStageRender, kStageGround,
                           kStageSleep, kStageCount };
        static constexpr const char* kStageNames[kStageCount] = {
            "network", "world", "spawns", "normal maps", "renderer", "ground", "screen + sleep"};
        double stageMs[kStageCount] = {};
        auto stageStart = WarmupClock::now();
        const auto endStage = [&](WarmupStage stage) {
            const auto t = WarmupClock::now();
            stageMs[stage] += std::chrono::duration<double, std::milli>(t - stageStart).count();
            stageStart = t;
        };
        float lastWarmupLogTime = 0.0f;
        bool areaLoadedLogged = false;
        bool transportWaitLogged = false;
        int warmupIterations = 0;
        const auto logWarmup = [&](float elapsed, const char* what) {
            std::string stages;
            for (int i = 0; i < kStageCount; ++i) {
                if (!stages.empty()) stages += ", ";
                stages += std::string(kStageNames[i]) + " " + std::to_string(static_cast<int>(stageMs[i])) + "ms";
            }
            LOG_INFO("Warmup ", what, " ", elapsed, "s, ", warmupIterations, " passes (", stages, "); spawns: ",
                     entitySpawner_->takeStageTimes(), "; queued: ", entitySpawner_->pendingWorkSummary());
        };

        while (true) {
            ++warmupIterations;
            stageStart = WarmupClock::now();
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                if (event.type == SDL_EVENT_QUIT) {
                    window_->setShouldClose(true);
                    if (loadingScreenOk) loadingScreen.shutdown();
                    return;
                }
                if (event.type == SDL_EVENT_WINDOW_RESIZED) {
                    int w = event.window.data1;
                    int h = event.window.data2;
                    window_->setSize(w, h);
                    if (renderer_ && renderer_->getCamera()) {
                        renderer_->getCamera()->setAspectRatio(static_cast<float>(w) / h);
                    }
                }
            }

            // Drain network and process deferred spawn/composite queues while hidden.
            // By the clock: a pass takes far longer than a sixtieth, and the
            // frame after the load is given the rest of it, not all.
            if (gameHandler_) {
                gameHandler_->setUnitClock(std::chrono::steady_clock::now());
                gameHandler_->update(1.0f / 60.0f);
            }
            endStage(kStageNet);

            // If a new world entry was deferred during packet processing,
            // stop warming up this map - we'll load the new one after cleanup.
            if (pendingWorldEntry_) {
                LOG_DEBUG("loadOnlineWorldTerrain(map ", mapId,
                            ") - deferred world entry pending, stopping warmup");
                break;
            }

            if (world_) world_->update(1.0f / 60.0f);
            endStage(kStageWorld);

            // Process all spawn/equipment/transport queues during warmup -
            // as many passes as fit in 20 ms. One pass is held to a few
            // spawns and a 2 ms budget so play does not stutter, which is
            // pointless behind a loading screen: in Dalaran, hundreds of
            // players at three a pass and a pass every 38 ms kept the screen
            // up for twelve seconds.
            //
            // 50 ms of them a pass, not 20: the rest of a pass - the
            // renderer's update, the loading screen's frame - cost about as
            // much again, and with 20 the queues had less than half of the
            // warmup. Dalaran's 240 NPCs took 15 seconds that way.
            {
                const auto spawnStart = std::chrono::steady_clock::now();
                do {
                    entitySpawner_->update();
                } while (entitySpawner_->hasWorkPending() &&
                         std::chrono::steady_clock::now() - spawnStart < std::chrono::milliseconds(50));
            }
            // The units' weapons too: in play two are dressed a frame, each
            // loading its models, and a city's worth took the first seconds in
            // the world with them (single frames of 280 ms).
            entitySpawner_->updateUnitWeapons(16);
            endStage(kStageSpawn);
            if (auto* cr = renderer_ ? renderer_->getCharacterRenderer() : nullptr) {
                cr->processPendingNormalMaps(4);
            }
            app_.updateQuestMarkers();
            endStage(kStageMaps);

            // Update renderer (terrain streaming, animations)
            if (renderer_) {
                renderer_->update(1.0f / 60.0f);
            }
            endStage(kStageRender);

            const auto now = std::chrono::high_resolution_clock::now();
            const float elapsed = std::chrono::duration<float>(now - warmupStart).count();

            // Check if all queues are drained
            bool queuesEmpty = !entitySpawner_->hasWorkPending();

            if (queuesEmpty) {
                idleIterations++;
            } else {
                idleIterations = 0;
            }

            // Don't exit warmup until the ground under the player exists.
            // In cities like Stormwind, players stand on WMO floors, not terrain.
            // Check BOTH terrain AND WMO floor - require at least one to be valid.
            bool groundReady = false;
            // A passenger's ground is the transport: a zeppelin or a ship
            // carries the player across the map change, and the spawn is a
            // place on its deck in the air or over the sea, where no
            // terrain, building or doodad will ever answer. Waiting for one
            // held the Thundercaller's passengers behind the loading screen
            // for the whole ninety-second cap on every map change (106 s on
            // 2026-11-08). The transport is the floor once the player is
            // back on it (completePlayerTransportWorldTransfer).
            //
            // Not before it is: until the transport is known on this map the
            // player is still tied to the old map's guid, and the place this
            // load was asked for is the offset on the deck taken as a world
            // position - the map's origin. Let in then, the world ran with
            // the rider at the origin (off the transport, the old one not
            // being here) until the transport's create came and put them
            // back on it (Borean Tundra, 2026-11-16: 0.55 s at 0,0,-5.8
            // after a 6.4 s load). The original has no rider in the world
            // before the server's create puts it on the transport; the screen
            // stays up for it here, for as long as the server takes.
            const auto transportGround = core::transportEntryGround(
                gameHandler_ && gameHandler_->isOnTransport(),
                gameHandler_ && gameHandler_->hasPendingPlayerTransportWorldTransfer(), elapsed);
            if (transportGround.groundReady) groundReady = true;
            const bool awaitTransport = transportGround.awaitTransport;
            if (awaitTransport && !transportWaitLogged) {
                transportWaitLogged = true;
                LOG_WARNING("Warmup: waiting for the transport that carries the player onto this map");
            }
            if (renderer_ && !groundReady && !awaitTransport) {
                // spawnRender already went server -> canonical -> render above.
                // Applying canonicalToRender directly to the server tuple here
                // swapped X/Y a second time, so WMO-only instances checked for a
                // floor at the wrong location and eventually released at hard cap.
                float rx = spawnRender.x, ry = spawnRender.y, rz = spawnRender.z;

                groundReady = floorUnder(spawnRender);
                // The map's area around the spawn loaded: the client drops its
                // loading screen once the area about the new position has been
                // read in (SMSG_NEW_WORLD -> 0x00403b70 -> 0x00781430 ->
                // 0x007bfce0 -> 0x007b6b00, which loads the chunks and objects
                // around 0xcd7778 until none are pending and calls the
                // progress back with 1.0), and asks nothing of the height:
                // a teleport into the air enters the world in the air and
                // falls. Waiting here for a floor near the server's height
                // held a teleport above empty ground behind the loading
                // screen for the whole ninety-second cap.
                if (!groundReady) {
                    if (auto* tm = renderer_->getTerrainManager(); tm && tm->getRemainingTileCount() == 0) {
                        groundReady = true;
                        if (!areaLoadedLogged) {
                            areaLoadedLogged = true;
                            LOG_INFO("Warmup: the area around the spawn is loaded (", tm->getLoadedTileCount(),
                                     " tiles) after ", elapsed, "s");
                        }
                    }
                }
                // After 5s with enough tiles loaded, accept terrain as ready even if
                // the height sample doesn't match spawn Z exactly. This handles cases
                // where getHeightAt returns a slightly different value than the server's
                // spawn Z (e.g. terrain LOD, MCNK chunk boundaries, or spawn inside a
                // building where floor height differs from terrain below).
                //
                // Not where the terrain is nowhere near the spawn height: that
                // is a character standing on a building - Dalaran floats far
                // above its terrain, Undercity lies under it - and the floor
                // it stands on is a WMO still streaming in. Accepting the
                // tiles there let the loading screen go with nothing under it.
                if (!groundReady && elapsed >= 5.0f) {
                    auto* tm = renderer_->getTerrainManager();
                    const auto terrainHere = tm ? tm->getHeightAt(rx, ry) : std::nullopt;
                    const bool onStructure = terrainHere.has_value() && std::abs(*terrainHere - rz) > 40.0f;
                    if (tm && !onStructure) {
                        if (tm->getLoadedTileCount() >= 4) {
                            groundReady = true;
                            LOG_DEBUG("Warmup: using tile-count fallback (", tm->getLoadedTileCount(), " tiles) after ", elapsed, "s");
                        }
                    }
                }

                // Routine during a normal load window, not exceptional by itself - only
                // the hard-cap-with-ground-still-not-ready case below is worth WARNING.
                // The old throttle condition (elapsed*2 % 3 == 0) looked like "once every
                // ~1.5s" but int-truncation actually held it true for a continuous 0.5s
                // window every 1.5s, so it fired on nearly every frame in that window -
                // explains the burst-then-gap pattern seen live. Use a real elapsed-time
                // gate instead.
                if (!groundReady && elapsed > 5.0f && elapsed - lastGroundNotReadyLogTime >= 1.5f) {
                    lastGroundNotReadyLogTime = elapsed;
                    LOG_DEBUG("Warmup: ground not ready at spawn (", rx, ",", ry, ",", rz,
                                ") after ", elapsed, "s");
                }
            }

            endStage(kStageGround);
            if (elapsed - lastWarmupLogTime >= 1.0f) {
                lastWarmupLogTime = elapsed;
                logWarmup(elapsed, groundReady ? "at (ground ready)" : "at (no ground yet)");
            }

            // Exit when: (min time passed AND queues drained AND ground ready) OR hard cap
            // And the player in it (the screen ends with the player's object,
            // 0x006e7f50 -> 0x00409550).
            const bool playerIn =
                !gameHandler_ || gameHandler_->getEntityManager().getEntity(gameHandler_->getPlayerGuid()) != nullptr;
            bool readyToExit =
                (elapsed >= kMinWarmupSeconds && idleIterations >= kIdleThreshold && groundReady && playerIn);
            // Past the queue cap with the floor there, go; without it, wait
            // for the floor up to its own cap.
            const bool capped = groundReady ? elapsed >= kMaxWarmupSeconds
                                            : elapsed >= kMaxGroundWaitSeconds;
            if (readyToExit || capped) {
                // The grass around the player, grown in full before the
                // screen goes rather than patch by patch after it.
                if (groundReady && renderer_) renderer_->prepareGrassBeforeEntry();
                LOG_INFO("Warmup done after ", elapsed, "s: ground ", groundReady ? "ready" : "NOT ready",
                         ", queues ", queuesEmpty ? "drained" : "pending");
                logWarmup(elapsed, "done at");
                if (capped && !groundReady) {
                    LOG_WARNING("Warmup hit hard cap (", kMaxGroundWaitSeconds, "s), ground NOT ready - may fall through world");
                } else if (capped) {
                    LOG_WARNING("Warmup hit hard cap (", kMaxWarmupSeconds, "s), entering world with pending work");
                }
                break;
            }

            const float t = std::clamp(elapsed / kMaxWarmupSeconds, 0.0f, 1.0f);
            showProgress("Finalizing world sync...", 0.97f + t * 0.025f);
            // Asleep only with nothing to do: with work queued the next pass
            // is the better use of the time (the network is drained each pass
            // either way).
            if (queuesEmpty) SDL_Delay(16);
            endStage(kStageSleep);
        }
    }

    // The ray tracing's scene, built while the loading screen is still up:
    // left to the first frames, every mesh in view was built a share a frame
    // and the first seconds in the world crawled.
    // Still on the transport through a same-map rebuild (the Grom'gol
    // zeppelin's leg change): the rider stands where the offset on the deck
    // puts them now, not where the teleport did. The route went on through
    // the load - some seventeen seconds, near five hundred yards - and from
    // the teleport's place the rider fell, the hull out of reach, and the
    // first step off "the ground" let go of the zeppelin (0x004f4460: the
    // passenger's world place is the transport's matrix times the offset).
    if (gameHandler_ && gameHandler_->isOnTransport()) gameHandler_->markTransportArrival();

    // The loading screen drawn between the scene's chunks (V650).
    renderer_->warmUpRayTracing([&showProgress] { showProgress("Finalizing world sync...", 0.995f); });

    // No pan around the player on the way in: the client enters the world with
    // the camera behind the character, where it stays until the player moves
    // it. A 140-degree orbit over three seconds here turned the camera around
    // the player on every login and loading screen, holding the movement keys
    // while it did.

    showProgress("Entering world...", 1.0f);

    // Ensure all GPU resources (textures, buffers, pipelines) created during
    // world load are fully flushed before the first render frame. Without this,
    // vkCmdBeginRenderPass can crash on NVIDIA 590.x when resources from async
    // uploads haven't completed their queue operations.
    // Checked: a device already lost during the load used to pass through
    // here silently and be reported by the first frame's own submit instead,
    // which put the blame one stage too late.
    if (renderer_ && renderer_->getVkContext()) {
        renderer_->getVkContext()->waitIdle("world entry flush");
    }

    // The loading screen's end (0x006e7f50 -> 0x00409550): the music and
    // ambience the old world left playing stop at once, and the new zone
    // starts its own. Before the screen lets the world's sound go, so what
    // waited for its end starts and the old world's does not.
    if (auto* ac = renderer_->getAudioCoordinator()) ac->leaveWorld();
    // Not taken down yet: it stays over the world's first frames until they
    // settle (Application::beginWorldSettle), so what those frames do the
    // first time - the units' weapons, the last tiles, the first draws of
    // everything - is done behind it rather than in front of the player.
    // It keeps the world's sound held until then too.
    if (loadingScreenOk) {
        loadingScreen.setProgress(1.0f);
        app_.beginWorldSettle(std::move(loadingScreenOwned));
    } else {
        loadingScreen.shutdown();
    }
    LOG_WARNING("World entry: map ", mapId, " loaded in ",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - entryStart).count(), " s");
    // It is the one loading screen: a difficulty change's ends here too.
    app_.difficultyLoadingScreen_.reset();

    // The pipelines of the first world are all made by now: the pipeline
    // cache is written once here, not only at a clean shutdown - which a
    // phone's app never gets, so each start there compiled everything cold.
    static bool pipelineCacheSaved = false;
    if (!pipelineCacheSaved && renderer_ && renderer_->getVkContext()) {
        pipelineCacheSaved = true;
        renderer_->getVkContext()->savePipelineCache();
    }

    // Track which map we actually loaded (used by same-map teleport check).
    loadedMapId_ = mapId;

    // Clear loading flag and process any deferred world entry.
    // A deferred entry occurs when SMSG_NEW_WORLD arrived during our warmup
    // (e.g., an area trigger in a dungeon immediately teleporting the player out).
    loadingWorld_ = false;
    if (pendingWorldEntry_) {
        auto entry = *pendingWorldEntry_;
        pendingWorldEntry_.reset();
        LOG_DEBUG("Processing deferred world entry: map ", entry.mapId);
        if (app_.worldEntryCallbacks_) {
            app_.worldEntryCallbacks_->setWorldEntryMovementGraceTimer(2.0f);
            app_.worldEntryCallbacks_->setTaxiLandingClampTimer(0.0f);
            app_.worldEntryCallbacks_->setLastTaxiFlight(false);
        }
        // Recursive call - sets loadedMapId_ and IN_GAME state for the final map.
        loadOnlineWorldTerrain(entry.mapId, entry.x, entry.y, entry.z);
        return;  // The recursive call handles setState(IN_GAME).
    }

    // Only enter IN_GAME when this is the final map (no deferred entry pending).
    app_.setState(AppState::IN_GAME);

    // 0x00528010, with every entry: on a map whose Map.dbc InstanceType (+8)
    // is 3, a battleground, or 4, an arena, PLAYER_ENTERING_BATTLEGROUND -
    // the battleground frame's chat filter is installed by it. Said at the
    // login's verify only, it went to no interface and never on a transfer.
    const auto sayBattlegroundEntry = [this]() {
        if (!gameHandler_ || !addonManager_) return;
        const int type = gameHandler_->currentMapInstanceType();
        if (type == 3 || type == 4) addonManager_->fireEvent("PLAYER_ENTERING_BATTLEGROUND");
    };

    // After the entry list's PLAYER_ENTERING_WORLD, 0x006e7f50 asks the
    // player's health (0x00520f70): below one PLAYER_DEAD (the interface's
    // DEATH dialog; the cursor put down, 0x00519280(1, 1)), else PLAYER_ALIVE
    // - a ghost too. It runs for every new active player, the login's and
    // each other map's (SMSG_NEW_WORLD builds the player anew).
    const auto sayPlayerLife = [this](bool decideTimer) {
        if (!addonManager_ || !gameHandler_ || gameHandler_->getPlayerGuid() == 0) return;
        const auto self = gameHandler_->getEntityManager().getEntity(gameHandler_->getPlayerGuid());
        const uint16_t healthIndex = game::fieldIndex(game::UF::UNIT_FIELD_HEALTH);
        if (!self || healthIndex == 0xFFFF) return;
        if (static_cast<int32_t>(self->getField(healthIndex)) < 1) {
            if (decideTimer) gameHandler_->decideReleaseTimer();
            addonManager_->fireEvent("PLAYER_DEAD");
        } else {
            addonManager_->fireEvent("PLAYER_ALIVE");
        }
    };

    // Load addons once per session on first world entry
    if (addonManager_ && !app_.addonsLoaded_) {
        // FrameXML, the AddOns and the login's events to them: the first
        // entry's longest main-thread step (V915 (c)).
        core::LoadStageScope interfaceStage("world load: interface (FrameXML / AddOns, login events)");
        // Set character name for per-character SavedVariables
        if (gameHandler_) {
            const std::string& charName = gameHandler_->lookupName(gameHandler_->getPlayerGuid());
            if (!charName.empty()) {
                addonManager_->setCharacterName(charName);
            } else {
                // Fallback: find name from character list
                for (const auto& c : gameHandler_->getCharacters()) {
                    if (c.guid == gameHandler_->getPlayerGuid()) {
                        addonManager_->setCharacterName(c.name);
                        break;
                    }
                }
            }
        }
        if (gameHandler_) addonManager_->setClientIdentity(gameHandler_->getAccountName(), gameHandler_->getRealmName());
        addonManager_->loadAllAddons();
        app_.addonsLoaded_ = true;
        addonManager_->fireEvent("VARIABLES_LOADED");
        // Then the keys and the macros (0x005643b0, 0x00567fd0).
        addonManager_->readBindingsAndMacros();
        // After VARIABLES_LOADED, which is when the chat window
        // settings are available to be read. Every chat frame
        // answers this by applying its saved font, colour, size
        // and docked state; without it they keep the defaults
        // they were built with however much was saved.
        addonManager_->fireEvent("UPDATE_CHAT_WINDOWS");
        // And after it every chat colour, from the chat cache (0x00508320).
        addonManager_->readChatCache();
        // The player's creation said its guild (0x006e8280 -> 0x006df7a0(0):
        // TABARD_CANSAVE_CHANGED, then PLAYER_GUILD_UPDATE for its tokens)
        // to an interface 12340 already has at that point, ahead of
        // PLAYER_LOGIN; here the creation came before the interface, so it
        // is said again now (V794 (b)).
        // Before it, from the unit's own creation (0x0073fcc0 -> 0x0072e3a0
        // -> 0x006d66e0), PVPQUEUE_ANYWHERE_UPDATE_AVAILABLE (0x26f) - lost
        // to nobody here as well, after the spell book's SPELLS_CHANGED
        // (0x0053ca70(0, 0, 0)). After the guild, the active player's setup
        // 0x006e7f50 (ahead of PLAYER_LOGIN in 0x00528010) builds the book
        // again (0x0053ca70(1, 0, 1): SPELLS_CHANGED), sorts the companions
        // (0x0053cec0: COMPANION_UPDATE with no argument, only with some
        // held) and sets every action slot (ACTIONBAR_SLOT_CHANGED 0). In a
        // form (0x00721ca0: a form whose SpellShapeshiftForm row lacks flag
        // 1) it then rescans what can be cast (0x0053cf10:
        // UPDATE_SHAPESHIFT_USABLE - the stance states start unset -,
        // SPELL_UPDATE_USABLE), redraws the bars (0x0053b480:
        // ACTIONBAR_UPDATE_STATE, CURRENT_SPELL_CAST_CHANGED), takes the
        // form's bonus bar (0x005abac0, 0x005a83c0 from offset 0:
        // UPDATE_BONUS_ACTIONBAR for a form that has one) and says
        // UPDATE_SHAPESHIFT_FORM (0x179).
        if (gameHandler_ && gameHandler_->getPlayerGuid() != 0) {
            addonManager_->fireEvent("SPELLS_CHANGED");
            addonManager_->fireEvent("PVPQUEUE_ANYWHERE_UPDATE_AVAILABLE");
            addonManager_->fireEvent("TABARD_CANSAVE_CHANGED");
            for (const auto& token : gameHandler_->unitTokensForGuid(gameHandler_->getPlayerGuid()))
                addonManager_->fireEvent("PLAYER_GUILD_UPDATE", {token});
            // The login's SMSG_INIT_WORLD_STATES comes after the player's
            // creation and before the world entry list: its
            // UPDATE_WORLD_STATES, lost to no interface, said now - once per
            // world state packet that raised one, as 12340 hears them - and
            // with them, in the order they came, the login's contact list's
            // calendar pairs and list events (0x006b7dd0, V840).
            gameHandler_->sayWorldStatesUnheard();
            addonManager_->fireEvent("SPELLS_CHANGED");
            if (!gameHandler_->getCompanions(true).empty() || !gameHandler_->getCompanions(false).empty())
                addonManager_->fireEvent("COMPANION_UPDATE");
            addonManager_->fireEvent("ACTIONBAR_SLOT_CHANGED", {"0"});
            const uint8_t form = gameHandler_->getShapeshiftFormId();
            const auto* formRow = form != 0 ? gameHandler_->shapeshiftFormRow(form) : nullptr;
            if (form != 0 && (!formRow || (formRow->flags & 0x1u) == 0)) {
                // 0x0053cf10 starts with the bars' usability (0x005aa470).
                addonManager_->fireEvent(game::GameHandler::kNoticeActionUsability);
                addonManager_->fireEvent("UPDATE_SHAPESHIFT_USABLE");
                addonManager_->fireEvent("SPELL_UPDATE_USABLE");
                addonManager_->fireEvent("ACTIONBAR_UPDATE_STATE");
                addonManager_->fireEvent("CURRENT_SPELL_CAST_CHANGED");
                for (const char* event : game::bonusBarOffsetEvents(0, gameHandler_->getBonusActionBarOffset()))
                    addonManager_->fireEvent(event);
                addonManager_->fireEvent("UPDATE_SHAPESHIFT_FORM");
            }
        }
        addonManager_->fireEvent("PLAYER_LOGIN");
        addonManager_->fireEvent("PLAYER_ENTERING_WORLD");
        // Right after it the entry list sets up the map's minimap
        // (0x005831c0 -> 0x007f6730): both levels from the CVars and
        // MINIMAP_UPDATE_ZOOM.
        app_.takeMinimapZoomOnEntry();
        // Then 0x005b0660: the currency list rebuilt (0x005b0030) and
        // CURRENCY_DISPLAY_UPDATE (605). The login's own, said by
        // handleLoginVerifyWorld, went to no interface here, so the main bar
        // never ran TokenFrame_Update and the character frame's currency tab
        // stayed hidden after a login with currencies held (T606).
        addonManager_->fireEvent("CURRENCY_DISPLAY_UPDATE");
        // What it told is taken as told: the next bag change says it again
        // only when a currency moved (0x005d9790), not for the first loot.
        if (gameHandler_) {
            if (auto* inventory = gameHandler_->getInventoryHandler()) inventory->takeCurrencySignature();
        }
        // Further down the list the vehicle frame's events (0x00757180), and
        // near its end a fight the player is in (0x98).
        if (gameHandler_) gameHandler_->sayVehicleOnEntry();
        if (gameHandler_) gameHandler_->sayFightOnEntry();
        sayBattlegroundEntry();
        // Then the player's life (0x00520f70). The login's own PLAYER_DEAD
        // went to nobody here, so a character logged out as a corpse came
        // back with no release dialog. The release countdown is decided
        // first, as handleLoginVerifyWorld does: the dialog reads it.
        sayPlayerLife(true);
        // What the login said about reputation, said again to an interface that
        // was not there to hear it. The client is already listening when
        // SMSG_INITIALIZE_FACTIONS (0x005d2e30) and the player's watched-faction
        // field (watch on +0x10e8) raise UPDATE_FACTION, and that event is the
        // only thing that runs ReputationWatchBar_Update: without it a level 80
        // kept the empty experience bar the XML starts with, never the max-level
        // bar, and a watched faction's bar stayed hidden until it next moved.
        addonManager_->fireEvent("UPDATE_FACTION");
        // Now that something is listening: the queue status this entry asked
        // for before the interface existed (see GameHandler::setInterfaceLoaded).
        if (gameHandler_) gameHandler_->setInterfaceLoaded(true);
    } else if (addonManager_ && app_.addonsLoaded_) {
        // Subsequent world entries (e.g. teleport, instance entry)
        addonManager_->fireEvent("PLAYER_ENTERING_WORLD");
        app_.takeMinimapZoomOnEntry();  // 0x005831c0 -> 0x007f6730
        if (gameHandler_) gameHandler_->sayVehicleOnEntry();  // 0x00757180
        if (gameHandler_) gameHandler_->sayFightOnEntry();
        sayBattlegroundEntry();
        // Then the player's life (0x00520f70), as at the login: alive
        // PLAYER_ALIVE, a corpse carried to another map PLAYER_DEAD with the
        // countdown its death decided.
        sayPlayerLife(false);
        // A transfer resends SMSG_INITIALIZE_FACTIONS ahead of the player
        // object, so its UPDATE_FACTION found UnitLevel("player") at 0 and put
        // the experience bar back over the max-level bar. The client's own
        // watch on the watched-faction field fires again when the player
        // object is built anew with its level (+0x10e8, see EntityController);
        // this is that, now that the player is here.
        addonManager_->fireEvent("UPDATE_FACTION");
        // The world loaded (0x006e7f50): the entry list 0x00528010, unless
        // the new player object has run it already (T497).
        if (gameHandler_) gameHandler_->runWorldEntryList();
    }
    // The cinematic that came while the world loaded (0x006e8190 ->
    // 0x00528af0).
    if (gameHandler_) gameHandler_->startDeferredCinematic();
}

bool WorldLoader::floorUnder(const glm::vec3& at) const {
    if (!renderer_) return false;
    const float rx = at.x, ry = at.y, rz = at.z;

    // Asked where the player will stand. Only the camera sets the
    // collision focus, and it has not run here, so the focus is
    // wherever the last map left it; the queries below are about
    // the spawn.
    if (auto* wmo = renderer_->getWMORenderer()) {
        wmo->setCollisionFocus(glm::vec3(rx, ry, rz), 120.0f);
    }
    if (auto* m2 = renderer_->getM2Renderer()) {
        m2->setCollisionFocus(glm::vec3(rx, ry, rz), 120.0f);
    }
    // Check WMO floor FIRST (cities like Stormwind stand on WMO floors).
    // Terrain exists below WMOs but at the wrong height.
    // From just above the feet, as the player's own physics asks,
    // and only then from higher: a probe five yards up starts
    // above whatever overhangs the spot - an arch, a balcony -
    // and in Dalaran it answered with a floor two hundred yards
    // down, so the loading screen waited out its cap for a floor
    // the player was already standing on.
    if (auto* wmo = renderer_->getWMORenderer()) {
        for (const float lift : {1.0f, 5.0f}) {
            auto wmoH = wmo->getFloorHeight(rx, ry, rz + lift);
            if (wmoH.has_value() && std::abs(*wmoH - rz) < 15.0f) return true;
        }
    }
    // Or a doodad's, which the player's physics stands on as well.
    if (auto* m2 = renderer_->getM2Renderer()) {
        auto m2H = m2->getFloorHeight(rx, ry, rz + 1.0f);
        if (m2H.has_value() && std::abs(*m2H - rz) < 15.0f) return true;
    }
    // Check terrain - but only if it's close to spawn Z (within 15 units).
    // Terrain far below a WMO city doesn't count as ground.
    if (auto* tm = renderer_->getTerrainManager()) {
        // Not far under the feet: that is the ground under a
        // building still streaming in (Darnassus' terrain
        // 12.5 yards under the temple terrace), which the
        // player would then stand on.
        auto tH = tm->getHeightAt(rx, ry);
        if (tH.has_value() && *tH < rz + 15.0f &&
            *tH >= rz - rendering::movement::kTeleportFloorReachDown) {
            return true;
        }
    }
    return false;
}

// The client's far teleport on its own map (MSG_MOVE_TELEPORT(_ACK), the
// mover's event 0x2c in 0x006ed0f0 -> 0x006ecf80, acknowledged with 0xc7 once
// it returns). Past 150 yards (0x006ecf80 hands 0x0074b620 22500 < d^2) it
// takes the new place behind the loading screen (0x00781500 with 1): the
// map's own picture and bar (0x0040ab70 with the map's screen, 0x00adfbc4),
// the areas it holds let go (0x007bd9f0 -> 0x007c3730) and those about the
// new place read in, four passes each waiting until no file read is pending
// (0x007b6b00 with 0x00adfbc8 set -> 0x004bae10), then the screen's end
// (0x00409550). It all happens inside the packet's handler: no frame runs,
// nothing moves, and the ground is there when the player is next updated.
// Nothing else of the world is touched - no PLAYER_LEAVING_WORLD, no
// PLAYER_ENTERING_WORLD, no units dropped - and the zone's events come from
// the next ticks (0x006d7bb0), as for any other move.
//
// Here the area is the tile under the new place and the eight about it: what
// the tiles bring - ground, buildings, doodads, water - is in once they are,
// and the rest of the load radius streams in after, as it does while walking.
void WorldLoader::relocateOnLoadedMap(uint32_t mapId, float x, float y, float z) {
    auto* terrainMgr = renderer_ ? renderer_->getTerrainManager() : nullptr;
    auto* camera = renderer_ ? renderer_->getCamera() : nullptr;
    if (!terrainMgr || !camera || !window_) return;

    loadingWorld_ = true;
    const auto start = std::chrono::steady_clock::now();
    const glm::vec3 dest =
        core::coords::canonicalToRender(core::coords::serverToCanonical(glm::vec3(x, y, z)));

    auto screenOwned = std::make_unique<rendering::LoadingScreen>();
    rendering::LoadingScreen& screen = *screenOwned;
    screen.setVkContext(window_->getVkContext());
    screen.setSDLWindow(window_->getSDLWindow());
    // A passenger carried along a one-map route (the Grom'gol zeppelin's leg
    // change, 0x007134a0 -> 0x0040ae30): the crossing's screen.
    if (gameHandler_) {
        if (const auto crossing = gameHandler_->takeLoadingScreenCrossing())
            screen.setTransportCrossing(
                crossing->taxiPathId, crossing->fromMapId,
                crossing->leftFromWire
                    ? std::optional<rendering::loading_screen_route::Point>(
                          rendering::loading_screen_route::Point{crossing->leftFromWire->x, crossing->leftFromWire->y})
                    : std::nullopt);
    }
    const bool screenOk = screen.initialize(assetManager_, mapId);
    // 0x0040a990: the loading screen starts the keep-alive's thirty seconds.
    if (gameHandler_) gameHandler_->loadingKeepAlive(/*starting=*/true);

    // Ring first, the tile under the feet last: each goes to the front of the
    // queue, so the workers take the centre first.
    const auto [tileX, tileY] = core::coords::worldToTile(dest.x, dest.y);
    std::vector<std::pair<int, int>> area;
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx)
            if (dx != 0 || dy != 0) area.emplace_back(tileX + dx, tileY + dy);
    area.emplace_back(tileX, tileY);
    terrainMgr->precacheTiles(area);
    (void)terrainMgr->takeWorkerReport();

    constexpr float kMaxSeconds = 60.0f;
    constexpr float kStallSeconds = 15.0f;
    auto lastChange = start;
    int lastSettled = -1;
    int settled = 0;
    int finalized = 0;
    int frames = 0;
    bool quit = false;
    while (true) {
        ++frames;
        app_.beatWatchdog();
        app_.pumpMcpWhileLoading();
        app_.releaseMemoryForSystem();
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT) {
                window_->setShouldClose(true);
                quit = true;
            } else if (event.type == SDL_EVENT_WINDOW_RESIZED) {
                const int w = event.window.data1;
                const int h = event.window.data2;
                window_->setSize(w, h);
                if (h > 0) camera->setAspectRatio(static_cast<float>(w) / h);
            }
        }
        if (quit) break;
        // 0x0040a920 -> 0x00408520: a keep-alive once the thirty seconds are up.
        if (gameHandler_) gameHandler_->loadingKeepAlive(/*starting=*/false);

        // Streams about the camera, which the teleport already put there, and
        // queues the old place's tiles for unloading.
        terrainMgr->update(*camera, 0.016f);
        // A long tile draws the screen as it goes (as the map load's loop,
        // T460), with the bar it had.
        finalized += terrainMgr->processOneReadyTile([&] {
            app_.beatWatchdog();
            if (gameHandler_) gameHandler_->loadingKeepAlive(/*starting=*/false);
            if (!screenOk) return;
            screen.render();
            window_->swapBuffers();
        });

        settled = 0;
        for (const auto& [tx, ty] : area)
            if (terrainMgr->isTileSettled(tx, ty)) ++settled;
        const auto now = std::chrono::steady_clock::now();
        if (settled != lastSettled) {
            lastSettled = settled;
            lastChange = now;
        }
        if (settled == static_cast<int>(area.size())) break;
        if (std::chrono::duration<float>(now - start).count() > kMaxSeconds) {
            LOG_WARNING("Same-map teleport: area still loading after ", kMaxSeconds, " s (", settled, "/",
                        area.size(), " tiles)");
            break;
        }
        if (std::chrono::duration<float>(now - lastChange).count() > kStallSeconds) {
            LOG_WARNING("Same-map teleport: area loading stalled for ", kStallSeconds, " s (", settled, "/",
                        area.size(), " tiles)");
            break;
        }
        if (screenOk) {
            screen.setProgress(static_cast<float>(settled) / static_cast<float>(area.size()));
            screen.render();
            window_->swapBuffers();
        }
        if (terrainMgr->getReadyQueueCount() == 0) SDL_Delay(4);
    }

    const bool onTransport = gameHandler_ && gameHandler_->isOnTransport();
    const bool floor = onTransport || floorUnder(dest);
    // A passenger stands where the offset on the deck puts them now: the
    // route went on while the area loaded (0x004f4460).
    if (onTransport) gameHandler_->markTransportArrival();

    if (!quit) {
        // What the tiles uploaded, flushed before the first frame draws it
        // (as after any world load).
        if (renderer_->getVkContext()) renderer_->getVkContext()->waitIdle("same-map teleport flush");
        if (screenOk) {
            screen.setProgress(1.0f);
            screen.render();
            window_->swapBuffers();
        }
    }
    // The loading screen's end (0x00409550): the music and ambience of the
    // place left stop, and the new place's start on the next ticks.
    if (auto* ac = renderer_->getAudioCoordinator()) ac->leaveWorld();
    screen.shutdown();
    loadingWorld_ = false;

    const auto workers = terrainMgr->takeWorkerReport();
    LOG_WARNING("Same-map teleport: map ", mapId, " area loaded in ",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), " s (", settled,
                "/", area.size(), " tiles about [", tileX, ",", tileY, "], ", finalized, " finalized over ", frames,
                " loading-screen frames, workers ", workers.prepareSec, " s; floor under the player: ",
                floor ? "yes" : "no", ")");
}

void WorldLoader::startWorldPreload(uint32_t mapId, const std::string& mapName,
                                     float serverX, float serverY) {
    cancelWorldPreload();
    if (!assetManager_ || !assetManager_->isInitialized() || mapName.empty()) return;

    glm::vec3 canonical = core::coords::serverToCanonical(glm::vec3(serverX, serverY, 0.0f));
    auto [tileX, tileY] = core::coords::canonicalToTile(canonical.x, canonical.y);

    worldPreload_ = std::make_unique<WorldPreload>();
    worldPreload_->mapId = mapId;
    worldPreload_->mapName = mapName;
    worldPreload_->centerTileX = tileX;
    worldPreload_->centerTileY = tileY;

    LOG_INFO("World preload: starting for map '", mapName, "' tile [", tileX, ",", tileY, "]");

    // Build list of tiles to preload (radius 1 = 3x3 = 9 tiles, matching load screen)
    struct TileJob { int x, y; };
    auto jobs = std::make_shared<std::vector<TileJob>>();
    // Center tile first (most important)
    jobs->push_back({tileX, tileY});
    for (int dx = -1; dx <= 1; dx++) {
        for (int dy = -1; dy <= 1; dy++) {
            if (dx == 0 && dy == 0) continue;
            int tx = tileX + dx, ty = tileY + dy;
            if (tx < 0 || tx > 63 || ty < 0 || ty > 63) continue;
            jobs->push_back({tx, ty});
        }
    }

    // Spawn worker threads (one per tile for maximum parallelism)
    auto cancelFlag = &worldPreload_->cancel;
    auto* am = assetManager_;
    std::string mn = mapName;

    int numWorkers = std::min(static_cast<int>(jobs->size()), 4);
    auto nextJob = std::make_shared<std::atomic<int>>(0);

    for (int w = 0; w < numWorkers; w++) {
        worldPreload_->workers.emplace_back([am, mn, jobs, nextJob, cancelFlag]() {
            while (!cancelFlag->load(std::memory_order_relaxed)) {
                int idx = nextJob->fetch_add(1, std::memory_order_relaxed);
                if (idx >= static_cast<int>(jobs->size())) break;

                int tx = (*jobs)[idx].x;
                int ty = (*jobs)[idx].y;

                // Read ADT file (warms file cache)
                std::string adtPath = "World\\Maps\\" + mn + "\\" + mn + "_" +
                                      std::to_string(tx) + "_" + std::to_string(ty) + ".adt";
                // Discarded on purpose: the read is for the cache it warms.
                (void)am->readFile(adtPath);
                if (cancelFlag->load(std::memory_order_relaxed)) break;

                // Read obj0 variant
                std::string objPath = "World\\Maps\\" + mn + "\\" + mn + "_" +
                                      std::to_string(tx) + "_" + std::to_string(ty) + "_obj0.adt";
                (void)am->readFile(objPath);
            }
            LOG_DEBUG("World preload worker finished");
        });
    }
}

void WorldLoader::cancelWorldPreload() {
    if (!worldPreload_) return;
    worldPreload_->cancel.store(true, std::memory_order_relaxed);
    for (auto& t : worldPreload_->workers) {
        if (t.joinable()) t.join();
    }
    LOG_INFO("World preload: cancelled (map=", worldPreload_->mapName,
             " tile=[", worldPreload_->centerTileX, ",", worldPreload_->centerTileY, "])");
    worldPreload_.reset();
}

void WorldLoader::saveLastWorldInfo(uint32_t mapId, const std::string& mapName,
                                     float serverX, float serverY) {
    // The config folder, as settings.cfg: on iOS only the container's
    // Library and Documents can be written, and $HOME/.wowee threw here.
    const std::string dir = core::getConfigRoot();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::ofstream f(dir + "/last_world.cfg");
    if (f) {
        f << mapId << "\n" << mapName << "\n" << serverX << "\n" << serverY << "\n";
    }
}

WorldLoader::LastWorldInfo WorldLoader::loadLastWorldInfo() const {
    const std::string dir = core::getConfigRoot();
    LastWorldInfo info;
    std::ifstream f(dir + "/last_world.cfg");
    if (!f) return info;
    std::string line;
    try {
        if (std::getline(f, line)) info.mapId = static_cast<uint32_t>(std::stoul(line));
        if (std::getline(f, line)) info.mapName = line;
        if (std::getline(f, line)) info.x = std::stof(line);
        if (std::getline(f, line)) info.y = std::stof(line);
    } catch (...) {
        LOG_WARNING("Malformed last_world.cfg, ignoring saved position");
        return info;
    }
    info.valid = !info.mapName.empty();
    return info;
}

} // namespace core
} // namespace wowee
