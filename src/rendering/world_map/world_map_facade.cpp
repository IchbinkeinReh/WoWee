// world_map_facade.cpp - Public API for the world map system.
// Composes all extracted components and orchestrates the world map (Phase 10).
#include "rendering/world_map/map_opening.hpp"
#include "rendering/world_map/world_map_facade.hpp"
#include "rendering/world_map/data_repository.hpp"
#include "rendering/world_map/view_state_machine.hpp"
#include "rendering/world_map/composite_renderer.hpp"
#include "rendering/world_map/exploration_state.hpp"
#include "rendering/world_map/zone_metadata.hpp"
#include "rendering/world_map/coordinate_projection.hpp"
#include "rendering/world_map/landmark_rules.hpp"
#include "core/coordinates.hpp"
#include "rendering/world_map/map_resolver.hpp"
#include "rendering/world_map/overlay_renderer.hpp"
#include "rendering/world_map/input_handler.hpp"
#include "rendering/world_map/layers/player_marker_layer.hpp"
#include "rendering/world_map/layers/party_dot_layer.hpp"
#include "rendering/world_map/layers/taxi_node_layer.hpp"
#include "rendering/world_map/layers/poi_marker_layer.hpp"
#include "rendering/world_map/layers/quest_poi_layer.hpp"
#include "rendering/world_map/layers/corpse_marker_layer.hpp"
#include "rendering/world_map/layers/zone_highlight_layer.hpp"
#include "rendering/world_map/layers/coordinate_display.hpp"
#include "rendering/world_map/layers/subzone_tooltip_layer.hpp"
#include "rendering/vk_context.hpp"
#include "pipeline/asset_manager.hpp"
#include "ui/ui_colors.hpp"
#include "game/game_utils.hpp"
#include "core/logger.hpp"
#include <imgui.h>
#include <cmath>
#include <algorithm>

namespace wowee {
namespace rendering {
namespace world_map {

// Find the zone index for the WORLD view background.
// Find the best continent root zone for displaying a map in CONTINENT view.
// Skips synthetic zones (Cosmic, World) and prefers a zone matching mapName.
static int findContinentRootIdx(const std::vector<Zone>& zones,
                                 int cosmicIdx,
                                 int worldIdx,
                                 const std::string& mapName) {
    LOG_INFO("findContinentRootIdx: searching ", zones.size(), " zones, mapName='", mapName, "'");
    // 1) Exact areaName match for the map name (e.g. "Azeroth", "Kalimdor")
    for (int i = 0; i < static_cast<int>(zones.size()); i++) {
        if (i == cosmicIdx || i == worldIdx) continue;
        if (zones[i].areaID == 0 && zones[i].areaName == mapName) {
            LOG_INFO("findContinentRootIdx: matched mapName '", mapName, "' at zone[", i, "]");
            return i;
        }
    }
    // 2) Root continent (parent of leaf continents)
    int firstContinent = -1;
    for (int i = 0; i < static_cast<int>(zones.size()); i++) {
        if (i == cosmicIdx || i == worldIdx) continue;
        if (zones[i].areaID == 0) {
            if (firstContinent < 0) firstContinent = i;
            if (isRootContinent(zones, i)) return i;
        }
    }
    // 3) First continent entry
    return firstContinent;
}

// Find the best zone for the WORLD view (prefers synthetic "World" zone).
// Used only as a fallback when data.worldIdx() is not available.
static int findWorldViewContinentIdx(const std::vector<Zone>& zones,
                                      int cosmicIdx,
                                      const std::string& mapName) {
    LOG_INFO("findWorldViewContinentIdx: searching ", zones.size(), " zones, cosmicIdx=", cosmicIdx, " mapName='", mapName, "'");
    // 1) Exact areaName match for "World" folder
    for (int i = 0; i < static_cast<int>(zones.size()); i++) {
        if (i == cosmicIdx) continue;
        if (zones[i].areaID == 0 && zones[i].areaName == "World") {
            LOG_INFO("findWorldViewContinentIdx: matched 'World' at zone[", i, "]");
            return i;
        }
    }
    // 2) Exact areaName match for the map name (e.g. "Azeroth")
    for (int i = 0; i < static_cast<int>(zones.size()); i++) {
        if (i == cosmicIdx) continue;
        if (zones[i].areaID == 0 && zones[i].areaName == mapName) {
            LOG_INFO("findWorldViewContinentIdx: matched mapName '", mapName, "' at zone[", i, "]");
            return i;
        }
    }
    // 3) Root continent (parent of leaf continents)
    int firstContinent = -1;
    for (int i = 0; i < static_cast<int>(zones.size()); i++) {
        if (i == cosmicIdx) continue;
        if (zones[i].areaID == 0) {
            if (firstContinent < 0) firstContinent = i;
            if (isRootContinent(zones, i)) return i;
        }
    }
    // 4) First continent entry
    return firstContinent;
}

// ── PIMPL Implementation ─────────────────────────────────────

struct WorldMapFacade::Impl {
    VkContext* vkCtx = nullptr;
    pipeline::AssetManager* assetManager = nullptr;
    bool initialized = false;
    bool open = false;
    // Where the map image was drawn last frame, in the ImGui context's own
    // coordinates. Input is read before the window is built, so this is the
    // rect the cursor is tested against.
    bool haveImageRect = false;
    ImVec2 imageMin{0.0f, 0.0f};
    ImVec2 imageMax{0.0f, 0.0f};
    bool persistent = false;   // see setPersistent
    // The zone the server says the player is in (SMSG_INIT_WORLD_STATES). 0 until
    // it has said. Preferred over guessing from WorldMapArea boxes, which overlap
    // their neighbours enough to open the map on a zone the player is merely near.
    uint32_t playerZoneId = 0;
    std::string mapName = "Azeroth";
    std::string physicalMapName = "Azeroth";
    bool virtualMapOverride = false;
    std::string pendingMapName;   // stored by external setMapName while in world/cosmic view
    bool userMapOverride = false; // true when user manually navigated to world/cosmic view
    // Set the map back to where the player is standing, on the next render.
    bool recenterOnPlayer = false;
    // What the interface has set it to since this map was loaded counts
    // (map_opening.hpp).
    bool placed = false;
    bool viewChanged = false;
    // The ImGui frame the map was last drawn in. A gap means it was closed in
    // between, and a map that is opened shows where the player is.
    int lastRenderedFrame = -1;
    // Showing the map an instance is entered from, because the instance has
    // none of its own. The player is not on that map and is not drawn on it.
    bool showingEntrance = false;
    glm::vec3 entrancePos{0.0f};   // render space, while showingEntrance
    glm::vec2 entranceServer{0.0f};  // the same in server X/Y (the ZMP's)
    uint32_t entranceMapId = 0;

    // Which floor of the area being shown is selected, as the client holds it:
    // the id of the DungeonMap row, or -1 for none. One value for the whole
    // map, and every move to another area puts that area's own default back in
    // its place - which is why it is keyed by the area id and reset on the ask
    // rather than from each navigation path.
    int dungeonLevelRowId = -1;
    uint32_t playerWmoId = 0;
    bool interfaceDrawsPlayerArrow = false;
    uint32_t dungeonLevelAreaId = 0;

    DataRepository data;
    ViewStateMachine viewState;
    CompositeRenderer compositor;
    ExplorationState exploration;
    ZoneMetadata zoneMetadata;
    InputHandler input;
    OverlayRenderer overlay;

    // Typed layer pointers for setters (non-owning references into overlay)
    PartyDotLayer* partyDotLayer = nullptr;
    TaxiNodeLayer* taxiNodeLayer = nullptr;
    POIMarkerLayer* poiMarkerLayer = nullptr;
    QuestPOILayer* questPOILayer = nullptr;
    CorpseMarkerLayer* corpseMarkerLayer = nullptr;
    ZoneHighlightLayer* zoneHighlightLayer = nullptr;
    PlayerMarkerLayer* playerMarkerLayer = nullptr;

    // Data set each frame from the UI layer
    std::vector<PartyDot> partyDots;
    std::vector<TaxiNode> taxiNodes;
    std::vector<QuestPOI> questPois;
    std::optional<LayerContext> hostedContext;   // of the last frame drawn in the interface's

    // Flight-map (taxi selection) mode - locks the view to the continent and
    // renders only the map, player marker, and interactive flight nodes.
    bool taxiMode = false;

    // Where a host frame wants the map drawn, in pixels from the top-left.
    // Lives here rather than on the facade because the drawing does.
    bool  hasFrameRect = false;
    float frameRectX = 0.0f, frameRectY = 0.0f;
    float frameRectW = 0.0f, frameRectH = 0.0f;
    std::function<void()> taxiCloseHandler;

    float lastFrameTime = 0.0f;

    void initOverlayLayers();
    void closeMap();
    void reloadMap(const std::string& newMapName);
    void recenter(const glm::vec3& playerRenderPos);
    void switchToMap(const std::string& newMapName);
    void showIndex(int idx, ViewLevel level);
    void applyZoom(const ViewStateMachine::ZoomResult& zr);
    void switchToWorldView();
    void showWorldView();
    void showCosmicView();
    /// The floor selected of a zone: its DungeonMap row, -1 for none.
    int shownFloorRow(const Zone& zone) const {
        return dungeonLevelAreaId == zone.wmaID ? dungeonLevelRowId : zone.defaultDungeonFloorRowId;
    }
    const std::vector<MapContinent>& continents();
    int indexOfArea(uint32_t wmaId) const;
    void renderImGuiOverlay(const glm::vec3& playerRenderPos,
                            int screenWidth, int screenHeight,
                            float playerYawDeg,
                            bool rightClickConsumed);
};

void WorldMapFacade::Impl::closeMap() {
    open = false;
    haveImageRect = false;
    userMapOverride = false;
    // Apply any map name that was deferred while in world/cosmic view.
    if (!pendingMapName.empty()) {
        mapName = pendingMapName;
        pendingMapName.clear();
    }
    // A user-dismissed flight map also closes the flight master window.
    if (taxiMode) {
        taxiMode = false;
        if (taxiNodeLayer) taxiNodeLayer->setTaxiMode(false);
        if (taxiCloseHandler) taxiCloseHandler();
        taxiCloseHandler = nullptr;
    }
}

// Drop everything loaded for the map being shown and load another in its
// place, with nothing selected on it yet.
void WorldMapFacade::Impl::reloadMap(const std::string& newMapName) {
    if (zoneHighlightLayer) zoneHighlightLayer->clearTextures();
    compositor.detachZoneTextures();
    data.clear();
    compositor.invalidateComposite();

    mapName = newMapName;
    data.loadZones(mapName, *assetManager);
    zoneMetadata.initialize();
    viewState.setCosmicEnabled(data.cosmicEnabled());
    viewState.setContinentIdx(-1);
    viewState.setCurrentZoneIdx(-1);
}

// Show one zone or continent of the loaded map: its art first, then the view,
// so the picture and everything drawn over it describe the same place. The
// interface's dropdowns, its zoom-out button and its clicks moved the view
// alone, and the picture stayed on whatever had been composited before.
void WorldMapFacade::Impl::showIndex(int idx, ViewLevel level) {
    if (idx < 0 || idx >= static_cast<int>(data.zones().size())) return;
    compositor.loadZoneTextures(idx, data.zones(), mapName);
    if (level == ViewLevel::ZONE) compositor.loadOverlayTextures(idx, data.zones());
    compositor.requestComposite(idx);
    viewState.setCurrentZoneIdx(idx);
    viewState.setLevel(level);
}

// What a zoom step the view has already taken needs drawn.
void WorldMapFacade::Impl::applyZoom(const ViewStateMachine::ZoomResult& zr) {
    if (!zr.changed) return;
    if (zr.targetIdx >= 0) {
        showIndex(zr.targetIdx, zr.newLevel);
    } else if (zr.newLevel == ViewLevel::WORLD) {
        switchToWorldView();
    } else if (zr.newLevel == ViewLevel::COSMIC && data.cosmicIdx() >= 0) {
        showIndex(data.cosmicIdx(), ViewLevel::COSMIC);
    }
}

void WorldMapFacade::Impl::switchToMap(const std::string& newMapName) {
    if (mapName == newMapName && !data.zones().empty()) return;
    userMapOverride = true;
    pendingMapName.clear();
    reloadMap(newMapName);

    // Find the continent root zone and display it (skip synthetic World/Cosmic)
    int rootIdx = findContinentRootIdx(data.zones(), data.cosmicIdx(), data.worldIdx(), mapName);
    if (rootIdx < 0) rootIdx = 0;
    viewState.setContinentIdx(rootIdx);
    compositor.loadZoneTextures(rootIdx, data.zones(), mapName);
    compositor.requestComposite(rootIdx);
    viewState.setCurrentZoneIdx(rootIdx);
    viewState.setLevel(ViewLevel::CONTINENT);
}

void WorldMapFacade::Impl::switchToWorldView() {
    LOG_INFO("switchToWorldView: mapName='", mapName, "'");

    // Determine whether the current map is an Azeroth continent (EK, Kalimdor,
    // Northrend) or a separate world (Outland).  Azeroth continents go to the
    // world view; other worlds go to the cosmic view.
    bool isAzerothContinent = (mapName == "Azeroth");
    if (!isAzerothContinent) {
        int curMapId = folderToMapId(mapName);
        for (const auto& region : data.azerothRegions()) {
            if (static_cast<int>(region.mapId) == curMapId) {
                isAzerothContinent = true;
                break;
            }
        }
    }

    // Non-Azeroth worlds (e.g. Outland) go to cosmic view.
    if (!isAzerothContinent) showCosmicView();
    else showWorldView();
}

// Every map there is, the one whose row is the cosmic one.
void WorldMapFacade::Impl::showCosmicView() {
    if (data.zones().empty()) reloadMap("Azeroth");
    if (!viewState.cosmicEnabled() || data.cosmicIdx() < 0) {
        showWorldView();
        return;
    }
    userMapOverride = true;
    viewState.enterCosmicView();
    showIndex(data.cosmicIdx(), ViewLevel::COSMIC);
}

// Azeroth's map, with Azeroth loaded.
void WorldMapFacade::Impl::showWorldView() {
    if (mapName != "Azeroth" || data.zones().empty()) reloadMap("Azeroth");
    userMapOverride = true;
    viewState.enterWorldView();

    // Use the dedicated synthetic "World" zone - its tiles (world1-12.blp)
    // are cached independently from zone[0] (Azeroth), avoiding stale-tile
    // conflicts when transitioning between WORLD and CONTINENT views.
    int worldIdx = data.worldIdx();
    LOG_INFO("showWorldView: worldIdx=", worldIdx);
    if (worldIdx >= 0) {
        compositor.loadZoneTextures(worldIdx, data.zones(), mapName);
        if (compositor.hasAnyTile(worldIdx)) {
            compositor.invalidateComposite();
            compositor.requestComposite(worldIdx);
            viewState.setCurrentZoneIdx(worldIdx);
            return;
        }
    }

    // Fallback: try the root continent zone
    int rootIdx = findWorldViewContinentIdx(data.zones(), data.cosmicIdx(), mapName);
    LOG_INFO("showWorldView: fallback rootIdx=", rootIdx);
    if (rootIdx >= 0) {
        compositor.loadZoneTextures(rootIdx, data.zones(), mapName);
        if (compositor.hasAnyTile(rootIdx)) {
            compositor.invalidateComposite();
            compositor.requestComposite(rootIdx);
            viewState.setCurrentZoneIdx(rootIdx);
        }
    }
}

void WorldMapFacade::Impl::initOverlayLayers() {
    // Order matters: later layers draw on top of earlier ones

    // Zone highlights (continent view)
    auto zhLayer = std::make_unique<ZoneHighlightLayer>();
    zhLayer->setMetadata(&zoneMetadata);
    zoneHighlightLayer = zhLayer.get();
    overlay.addLayer(std::move(zhLayer));

    // Player marker
    auto pmLayer = std::make_unique<PlayerMarkerLayer>();
    playerMarkerLayer = pmLayer.get();
    overlay.addLayer(std::move(pmLayer));

    // Party dots
    auto pdLayer = std::make_unique<PartyDotLayer>();
    partyDotLayer = pdLayer.get();
    overlay.addLayer(std::move(pdLayer));

    // Taxi nodes
    auto tnLayer = std::make_unique<TaxiNodeLayer>();
    taxiNodeLayer = tnLayer.get();
    overlay.addLayer(std::move(tnLayer));

    // // POI markers
    // auto poiLayer = std::make_unique<POIMarkerLayer>();
    // poiMarkerLayer = poiLayer.get();
    // overlay.addLayer(std::move(poiLayer));

    // Quest POI markers
    auto qpLayer = std::make_unique<QuestPOILayer>();
    questPOILayer = qpLayer.get();
    // As the interface's own marks are placed (mapUVForWire, mapPointOf):
    // moved by WorldMapTransforms, then onto the shown map's bounds.
    qpLayer->setProjector([this](uint32_t mapId, float canonX, float canonY) -> std::optional<glm::vec2> {
        const auto& zones = data.zones();
        const int idx = viewState.currentZoneIdx();
        if (idx < 0 || idx >= static_cast<int>(zones.size())) return std::nullopt;
        const Zone& zone = zones[static_cast<size_t>(idx)];
        const bool isContinent = (zone.areaID == 0);
        // The wire's axes are the canonical ones the other way round.
        const DataRepository::Place place = data.shownPlace(mapId, canonY, canonX);
        if (isContinent ? place.mapId != zone.displayMapID && place.mapId != zone.mapID
                        : mapId != zone.mapID && place.mapId != zone.mapID)
            return std::nullopt;
        const ZoneBounds bounds = mapBounds(zones, idx, viewState.continentIdx(), shownFloorRow(zone));
        return renderPosToMapUV(glm::vec3(place.x, place.y, 0.0f), bounds, isContinent);
    });
    overlay.addLayer(std::move(qpLayer));

    // Corpse marker
    auto cmLayer = std::make_unique<CorpseMarkerLayer>();
    corpseMarkerLayer = cmLayer.get();
    overlay.addLayer(std::move(cmLayer));

    // Coordinate display
    overlay.addLayer(std::make_unique<CoordinateDisplay>());

    // Subzone tooltip
    overlay.addLayer(std::make_unique<SubzoneTooltipLayer>());
}

// ── WorldMapFacade Public Methods ────────────────────────────

WorldMapFacade::WorldMapFacade() : impl_(std::make_unique<Impl>()) {
    impl_->zoneMetadata.initialize();
    impl_->initOverlayLayers();
}

WorldMapFacade::~WorldMapFacade() {
    shutdown();
}

bool WorldMapFacade::initialize(VkContext* ctx, pipeline::AssetManager* am) {
    impl_->vkCtx = ctx;
    impl_->assetManager = am;
    if (!impl_->compositor.initialize(ctx, am)) return false;
    if (impl_->zoneHighlightLayer)
        impl_->zoneHighlightLayer->initialize(ctx, am);
    if (impl_->playerMarkerLayer)
        impl_->playerMarkerLayer->initialize(ctx, am);
    if (impl_->corpseMarkerLayer)
        impl_->corpseMarkerLayer->initialize(ctx, am);
    if (impl_->questPOILayer)
        impl_->questPOILayer->initialize(ctx, am);
    impl_->initialized = true;
    return true;
}

void WorldMapFacade::shutdown() {
    if (!impl_) return;
    if (impl_->zoneHighlightLayer)
        impl_->zoneHighlightLayer->clearTextures();
    if (impl_->corpseMarkerLayer)
        impl_->corpseMarkerLayer->clearTexture();
    impl_->compositor.shutdown();
    impl_->data.clear();
    impl_->initialized = false;
}

void WorldMapFacade::compositePass(VkCommandBuffer cmd) {
    impl_->compositor.flushStaleTextures();
    impl_->compositor.compositePass(cmd,
                                     impl_->data.zones(),
                                     impl_->exploration.exploredOverlays(),
                                     impl_->exploration.hasServerMask());
}

// Where the player is, made the map's: the zone they stand in, or the
// continent, or the map an instance is entered from. What the first open and
// SetMapToCurrentZone run, and what entering a map runs before the map is ever
// opened - so a closed map answers GetPlayerMapPosition and GetCurrentMapAreaID
// for where the player is, as the client's does.
void WorldMapFacade::Impl::recenter(const glm::vec3& playerRenderPos) {
    auto& d = *this;
    const int physicalMapId = folderToMapId(d.physicalMapName);
    auto displayedPlayerPosition = [&]() {
        if (d.showingEntrance) return glm::vec3(1.0e9f, 1.0e9f, 0.0f);
        return physicalMapId >= 0
            ? d.data.transformRenderPosition(
                  static_cast<uint32_t>(physicalMapId), playerRenderPos)
            : playerRenderPos;
    };
    glm::vec3 displayPlayerRenderPos = displayedPlayerPosition();
    // From the map the player is on. One browsed to says nothing about
    // where they are now, and one shown in place of theirs - a continent
    // that draws their zone, an instance's entrance - only while it still
    // holds them. Kept when it does, because the interface asks for this
    // on every quest log change and reloading two maps each time is a
    // hitch the player can see.
    if (d.virtualMapOverride) {
        bool keep = d.showingEntrance && d.mapName == mapIdToFolder(d.entranceMapId);
        if (!keep && !d.showingEntrance) {
            const int z = findZoneForPlayer(d.data.zones(), displayPlayerRenderPos,
                                            d.playerZoneId);
            keep = z >= 0 &&
                   static_cast<int>(d.data.zones()[z].mapID) != d.data.currentMapId() &&
                   static_cast<int>(d.data.zones()[z].displayMapID) == d.data.currentMapId();
        }
        if (!keep) {
            d.virtualMapOverride = false;
            d.showingEntrance = false;
            d.reloadMap(d.physicalMapName);
        }
    } else if (d.mapName != d.physicalMapName) {
        d.reloadMap(d.physicalMapName);
    }
    if (d.data.zones().empty()) {
        d.data.loadZones(d.mapName, *d.assetManager);
        d.zoneMetadata.initialize();
        d.viewState.setCosmicEnabled(d.data.cosmicEnabled());
    }
    displayPlayerRenderPos = displayedPlayerPosition();

    const auto& entrance = d.data.entrance();
    // In render space, which keeps the server's order.
    const glm::vec3 entrancePos = core::coords::canonicalToRender(
        core::coords::serverToCanonical(glm::vec3(entrance.x, entrance.y, 0.0f)));
    const glm::vec2 entranceServer(entrance.x, entrance.y);
    // The zone shown for the entrance: the continent's ZMP cell under it
    // ("Inside Instance"); with none there, the WorldMapArea row of the
    // player's own zone on that continent ("Normal Map"), else the continent.
    // Not the first zone rectangle holding the point - Uldaman's entrance lies
    // in Loch Modan's rectangle too (T474).
    const auto entranceZone = [&](const glm::vec2& at) {
        const int z = d.data.zmpZoneAtServer(at.x, at.y);
        return z >= 0 ? z : findZoneByAreaId(d.data.zones(), d.playerZoneId);
    };
    const bool hasContinent = std::any_of(
        d.data.zones().begin(), d.data.zones().end(),
        [](const Zone& z) { return z.areaID == 0 && z.wmaID != 0; });
    // On a continent the map opens on the WorldMapArea row of the player's
    // zone, or on the continent when that zone has none there ("Normal Map") -
    // Hyjal, or the Razorfen Downs / Kraul and Scarlet Monastery entrance
    // areas, whose AreaTable rows name the instance's map (T479). Left to the
    // rectangles, a neighbour whose box reached there was shown instead.
    int playerZone = d.showingEntrance ? entranceZone(d.entranceServer)
        : hasContinent ? continentZoneForPlayer(d.data.zones(), displayPlayerRenderPos,
                                                d.playerZoneId)
        : findZoneForPlayer(d.data.zones(), displayPlayerRenderPos, d.playerZoneId);

    // Some zones are stored on a different physical map from the continent
    // shown by the world-map UI. The draenei islands are the important case:
    // terrain/minimap data comes from Expansion01 (map 530), while their
    // WorldMapArea DisplayMapID is Kalimdor (map 1); Eversong Woods and
    // the rest of Quel'Thalas are the same with the Eastern Kingdoms (map
    // 0). Follow that metadata instead of opening Outland merely because
    // the terrain map is 530.
    const char* displayFolder = "";
    if (playerZone >= 0 && !d.showingEntrance) {
        const Zone& zone = d.data.zones()[playerZone];
        if (zone.displayMapID != zone.mapID &&
            static_cast<int>(zone.displayMapID) != d.data.currentMapId()) {
            displayFolder = mapIdToFolder(zone.displayMapID);
        }
    }
    // An instance with no map of its own opens on the zone it is entered
    // from, which is what the client calls "Inside Instance"; one with a
    // map of its own has a zone row and is shown below like any zone.
    if (playerZone < 0 && !hasContinent && !d.showingEntrance) {
        // An instance map whose rectangle is its dungeon floors' rather
        // than its own: its zone row is the map, wherever the player is.
        for (int i = 0; i < static_cast<int>(d.data.zones().size()); ++i) {
            const Zone& z = d.data.zones()[static_cast<size_t>(i)];
            if (z.areaID != 0 && static_cast<int>(z.mapID) == d.data.currentMapId()) {
                playerZone = i;
                break;
            }
        }
    }
    const bool toEntrance = playerZone < 0 && !hasContinent && entrance.valid &&
                            *mapIdToFolder(entrance.mapId) != '\0';
    const uint32_t entranceMapId = entrance.mapId;
    if (toEntrance) displayFolder = mapIdToFolder(entrance.mapId);

    if (*displayFolder && !isUiOnlyMapFolder(displayFolder)) {
        d.virtualMapOverride = true;
        d.reloadMap(displayFolder);
        if (toEntrance) {
            // The entrance read off the instance's own Map.dbc row, which
            // the reload has just replaced - so taken before it.
            d.showingEntrance = true;
            d.entrancePos = entrancePos;
            d.entranceMapId = entranceMapId;
            d.entranceServer = entranceServer;
            playerZone = entranceZone(entranceServer);
            displayPlayerRenderPos = displayedPlayerPosition();
        } else {
            displayPlayerRenderPos = displayedPlayerPosition();
            playerZone = findZoneForPlayer(d.data.zones(), displayPlayerRenderPos,
                                           d.playerZoneId);
        }
        LOG_INFO("World map virtual continent: physical='",
                 d.physicalMapName, "' display='", d.mapName, "'");
    }

    int bestContinent = findBestContinentForPlayer(
        d.data.zones(), d.showingEntrance ? d.entrancePos : displayPlayerRenderPos);
    if (bestContinent >= 0 && bestContinent != d.viewState.continentIdx()) {
        d.viewState.setContinentIdx(bestContinent);
        d.compositor.invalidateComposite();
    }

    // Flight map is always the continent overview - never open at zone level.
    if (!d.taxiMode &&
        playerZone >= 0 && d.viewState.continentIdx() >= 0 &&
        zoneBelongsToContinent(d.data.zones(), playerZone, d.viewState.continentIdx())) {
        d.showIndex(playerZone, ViewLevel::ZONE);
        d.exploration.update(d.data.zones(), displayPlayerRenderPos, playerZone,
                             d.data.exploreFlagByAreaId(), d.playerZoneId);
    } else if (d.viewState.continentIdx() >= 0) {
        d.showIndex(d.viewState.continentIdx(), ViewLevel::CONTINENT);
    } else if (playerZone >= 0) {
        // A map with no continent over it: an instance with a map of its
        // own, which is all there is to show.
        d.showIndex(playerZone, ViewLevel::ZONE);
    }
    // The floor the player is on: the building they stand in and their height
    // pick the DungeonMap row. Where no row answers on a map with floors, the
    // client falls to the terrain map ("NO MAP FOUND (will use terrain)"), not
    // the area's default.
    if (!d.taxiMode && playerZone >= 0 &&
        playerZone < static_cast<int>(d.data.zones().size()) &&
        d.viewState.currentLevel() == ViewLevel::ZONE && d.viewState.currentZoneIdx() == playerZone) {
        const Zone& z = d.data.zones()[static_cast<size_t>(playerZone)];
        if (z.defaultDungeonFloorRowId != -1) {
            const int row = d.playerWmoId != 0
                ? d.data.dungeonMapForChunk(z.mapID, d.playerWmoId, displayPlayerRenderPos.z) : -1;
            d.dungeonLevelAreaId = z.wmaID;
            d.dungeonLevelRowId = row > 0 ? row : -1;
            // Away from its floors, what is drawn by floors alone is shown on
            // the zone it is in.
            const int parent = row < 0 && !z.ownRectangle && z.parentWorldMapID != 0
                                   ? d.indexOfArea(z.parentWorldMapID) : -1;
            if (parent >= 0) d.showIndex(parent, ViewLevel::ZONE);
        }
    }
    // Where the view has become the player's zone as the map is drawn, the
    // interface asked before it did: both dropdowns are rebuilt on
    // WORLD_MAP_UPDATE, and a GetCurrentMapContinent of 0 then empties them.
    d.viewChanged = true;
}

void WorldMapFacade::render(const glm::vec3& playerRenderPos,
                             int screenWidth, int screenHeight,
                             float playerYawDeg) {
    auto& d = *impl_;
    if (!d.initialized || !d.assetManager) return;

    // Update transition animation
    float now = static_cast<float>(ImGui::GetTime());
    float dt = now - d.lastFrameTime;
    d.lastFrameTime = now;
    d.viewState.updateTransition(dt);

    const int physicalMapId = folderToMapId(d.physicalMapName);
    auto displayedPlayerPosition = [&]() {
        // Inside an instance shown on the map it is entered from, the player
        // is nowhere on that map - the client draws no arrow there.
        if (d.showingEntrance) return glm::vec3(1.0e9f, 1.0e9f, 0.0f);
        return physicalMapId >= 0
            ? d.data.transformRenderPosition(
                  static_cast<uint32_t>(physicalMapId), playerRenderPos)
            : playerRenderPos;
    };
    glm::vec3 displayPlayerRenderPos = displayedPlayerPosition();

    // Update exploration state
    if (!d.data.zones().empty()) {
        d.exploration.update(d.data.zones(), displayPlayerRenderPos,
                             d.viewState.currentZoneIdx(),
                             d.data.exploreFlagByAreaId(), d.playerZoneId);
        if (d.exploration.overlaysChanged() && d.viewState.currentZoneIdx() >= 0) {
            d.compositor.invalidateComposite();
            d.compositor.requestComposite(d.viewState.currentZoneIdx());
        }
    }

    // Drawn again after a frame or more without being drawn: the map was
    // closed and is being opened. It opens on where the player is every time,
    // whatever was browsed to before it was closed. Asked here rather than of
    // whoever opens it, because there are three of those - the interface's
    // frame, this client's key and the flight master - and only the interface
    // says so itself.
    const int frame = ImGui::GetFrameCount();
    MapOpening opening;
    opening.nothingLoaded = d.data.zones().empty();
    opening.asked = d.recenterOnPlayer;
    opening.firstTime = !d.open;
    opening.afterGap = d.lastRenderedFrame >= 0 && frame - d.lastRenderedFrame > 1;
    opening.inInterface = d.hasFrameRect && !d.taxiMode;
    opening.placed = d.placed || d.userMapOverride;
    d.lastRenderedFrame = frame;
    d.open = true;
    if (opensOnPlayer(opening)) {
        if (opening.afterGap) d.userMapOverride = false;
        d.recenterOnPlayer = false;
        d.recenter(playerRenderPos);
        d.placed = true;
        displayPlayerRenderPos = displayedPlayerPosition();
    }

    // Process input
    int hoveredZone = d.zoneHighlightLayer ? d.zoneHighlightLayer->hoveredZone() : -1;
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool mouseOverMap = d.haveImageRect && ImGui::IsMousePosValid(&mouse) &&
                              mouse.x >= d.imageMin.x && mouse.x < d.imageMax.x &&
                              mouse.y >= d.imageMin.y && mouse.y < d.imageMax.y;
    InputResult inputResult = d.input.process(d.viewState.currentLevel(),
                                               hoveredZone,
                                               d.viewState.cosmicEnabled(),
                                               mouseOverMap);

    // Flight map is locked to the continent view: node clicks are handled by
    // the taxi layer, so only closing the map is a valid input action here.
    if (d.taxiMode && inputResult.action != InputAction::CLOSE) {
        inputResult.action = InputAction::NONE;
    }
    // In FrameXML's WorldMapFrame the clicks are its WorldMapButton's
    // (ProcessMapClick, ZoomOut, SetMapZoom), as in the client; this map
    // takes none of its own there.
    if (d.hasFrameRect && !d.taxiMode) inputResult.action = InputAction::NONE;

    switch (inputResult.action) {
        case InputAction::CLOSE:
            if (d.persistent) break;
            d.closeMap();
            return;

        case InputAction::ZOOM_IN: {
            int playerZone = findZoneForPlayer(d.data.zones(), displayPlayerRenderPos, d.playerZoneId);
            // For continent→zone, verify the zone belongs to the current continent
            int candidateZone = hoveredZone >= 0 ? hoveredZone : playerZone;
            if (d.viewState.currentLevel() == ViewLevel::CONTINENT &&
                candidateZone >= 0 &&
                !zoneBelongsToContinent(d.data.zones(), candidateZone, d.viewState.continentIdx())) {
                candidateZone = -1;
            }
            // Bug fix: also validate playerZone against the continent so the
            // fallback inside zoomIn() doesn't navigate to the wrong continent.
            int validPlayerZone = playerZone;
            if (d.viewState.currentLevel() == ViewLevel::CONTINENT &&
                validPlayerZone >= 0 &&
                !zoneBelongsToContinent(d.data.zones(), validPlayerZone, d.viewState.continentIdx())) {
                validPlayerZone = -1;
            }
            d.applyZoom(d.viewState.zoomIn(candidateZone, validPlayerZone));
            break;
        }

        case InputAction::ZOOM_OUT:
            d.applyZoom(d.viewState.zoomOut());
            break;

        case InputAction::CLICK_ZONE: {
            int hz = inputResult.targetIdx;
            if (hz >= 0) {
                // Use centralized resolver to handle cross-map zone navigation
                auto zoneResult = resolveZoneClick(hz, d.data.zones(), d.data.currentMapId());
                switch (zoneResult.action) {
                    case MapResolveAction::LOAD_MAP:
                        d.switchToMap(zoneResult.targetMapName);
                        break;
                    case MapResolveAction::ENTER_ZONE:
                        d.compositor.loadZoneTextures(hz, d.data.zones(), d.mapName);
                        d.compositor.loadOverlayTextures(hz, d.data.zones());
                        d.compositor.requestComposite(hz);
                        d.viewState.enterZone(hz);
                        break;
                    default:
                        break;
                }
            }
            break;
        }

        case InputAction::RIGHT_CLICK_BACK: {
            // Only process right-click if we're at zone or continent level
            if (d.viewState.currentLevel() == ViewLevel::ZONE &&
                d.viewState.continentIdx() >= 0) {
                d.compositor.loadZoneTextures(d.viewState.continentIdx(), d.data.zones(), d.mapName);
                d.compositor.requestComposite(d.viewState.continentIdx());
                d.viewState.setCurrentZoneIdx(d.viewState.continentIdx());
                d.viewState.setLevel(ViewLevel::CONTINENT);
            } else if (d.viewState.currentLevel() == ViewLevel::CONTINENT) {
                d.switchToWorldView();
            } else if (d.viewState.currentLevel() == ViewLevel::WORLD &&
                       d.viewState.cosmicEnabled()) {
                d.viewState.enterCosmicView();
                if (d.data.cosmicIdx() >= 0) {
                    d.compositor.loadZoneTextures(d.data.cosmicIdx(), d.data.zones(), d.mapName);
                    d.compositor.requestComposite(d.data.cosmicIdx());
                    d.viewState.setCurrentZoneIdx(d.data.cosmicIdx());
                }
            }
            break;
        }

        default:
            break;
    }

    if (!d.open) return;
    bool rightClickConsumed = (inputResult.action == InputAction::RIGHT_CLICK_BACK);
    d.renderImGuiOverlay(displayPlayerRenderPos, screenWidth, screenHeight,
                         playerYawDeg, rightClickConsumed);
}

void WorldMapFacade::setPersistent(bool persistent) {
    impl_->persistent = persistent;
}

void WorldMapFacade::setMapName(const std::string& name) {
    auto& d = *impl_;
    // While the user has manually navigated to the world/cosmic overview,
    // remember the game's desired map but don't reset the view.
    if (d.userMapOverride) {
        d.pendingMapName = name;
        return;
    }
    // The terrain/minimap continues reporting the physical map (Expansion01)
    // while Azuremyst is intentionally displayed under Kalimdor. Do not undo
    // that virtual-continent selection every frame.
    if (d.virtualMapOverride && name == d.physicalMapName) return;
    d.physicalMapName = name;
    d.virtualMapOverride = false;
    d.showingEntrance = false;
    if (d.mapName == name && !d.data.zones().empty()) return;
    d.mapName = name;

    if (d.zoneHighlightLayer)
        d.zoneHighlightLayer->clearTextures();
    d.compositor.detachZoneTextures();
    d.data.clear();
    d.viewState.setContinentIdx(-1);
    d.viewState.setCurrentZoneIdx(-1);
    d.compositor.invalidateComposite();
    d.viewState.setLevel(ViewLevel::WORLD);
    d.open = false;
    d.placed = false;
}

void WorldMapFacade::setServerExplorationMask(const std::vector<uint32_t>& masks, bool hasData) {
    impl_->exploration.setServerMask(masks, hasData);
}

int WorldMapFacade::zoneAtMapPoint(float u, float v) const {
    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return -1;
    auto& d = *impl_;
    if (!d.data.hasZmpData()) return -1;

    // Only a continent map has zones laid out on it to point at.
    //
    // Without this the lookup ran at every level, projecting the cursor through
    // whichever continent was last open - so the zoomed-out world and cosmic
    // maps answered with zones of a continent that is not on screen. The
    // interface names whatever comes back, so hovering a globe labelled it
    // Hillsbrad Foothills, and clicking went through the same lookup and zoomed
    // into a zone nobody had pointed at.
    const ViewLevel level = d.viewState.currentLevel();
    if (level != ViewLevel::CONTINENT && level != ViewLevel::ZONE) return -1;

    const int continentIdx = d.viewState.continentIdx();
    if (continentIdx < 0) return -1;

    // The point is on the continent map, so it turns into world coordinates
    // through that continent's own projection bounds.
    float left = 0, right = 0, top = 0, bottom = 0;
    if (!getContinentProjectionBounds(d.data.zones(), continentIdx,
                                      left, right, top, bottom)) {
        return -1;
    }
    const float denomU = left - right;
    const float denomV = top - bottom;
    if (std::abs(denomU) < 0.001f || std::abs(denomV) < 0.001f) return -1;

    const float wowX = left - u * denomU;
    const float wowY = top  - v * denomV;

    // World coordinates into the ZMP's own grid, which covers 64 by 64 ADTs
    // with the world's centre at its middle.
    constexpr float kWorldSize = 64.0f * core::coords::TILE_SIZE;
    const float zmpX = 0.5f - wowX / kWorldSize;
    const float zmpY = 0.5f - wowY / kWorldSize;
    if (zmpX < 0.0f || zmpX > 1.0f || zmpY < 0.0f || zmpY > 1.0f) return -1;

    const int col = std::clamp(static_cast<int>(zmpX * 128.0f), 0, 127);
    const int row = std::clamp(static_cast<int>(zmpY * 128.0f), 0, 127);
    const uint32_t areaId = d.data.zmpGrid()[static_cast<size_t>(row) * 128 + col];
    if (areaId == 0) return -1;

    const int zoneIdx = d.data.zoneIndexForAreaId(areaId);
    if (zoneIdx < 0) return -1;
    // A point can land on a zone of a different continent at the edges.
    if (!zoneBelongsToContinent(d.data.zones(), zoneIdx, continentIdx)) return -1;
    return zoneIdx;
}

MapHighlight WorldMapFacade::mapHighlightAt(float u, float v) const {
    MapHighlight out;
    const auto& d = *impl_;
    const ViewLevel level = d.viewState.currentLevel();
    if (level == ViewLevel::ZONE) {
        out.name = zoneNameAtMapPoint(u, v);   // the name alone
        return out;
    }
    if (level == ViewLevel::WORLD) {
        // The first continent rectangle holding the point.
        for (const auto& r : d.data.azerothRegions()) {
            if (u >= r.uvLeft && u < r.uvRight && v > r.uvTop && v <= r.uvBottom) {
                out.name = r.label;
                out.fileName = r.fileName;
                out.texCoordX = r.texCoordX;
                out.texCoordY = r.texCoordY;
                out.textureX = r.textureX;
                out.textureY = r.textureY;
                out.scrollX = r.scrollX;
                out.scrollY = r.scrollY;
                return out;
            }
        }
        return out;
    }
    if (level != ViewLevel::CONTINENT) return out;
    const int zi = zoneAtMapPoint(u, v);
    const int ci = d.viewState.continentIdx();
    const auto& zones = d.data.zones();
    if (zi < 0 || ci < 0 || zi >= static_cast<int>(zones.size()) || ci >= static_cast<int>(zones.size())) return out;
    const Zone& zone = zones[static_cast<size_t>(zi)];
    const Zone& cont = zones[static_cast<size_t>(ci)];
    out.name = zoneNameAtMapPoint(u, v);
    out.fileName = zone.areaName;
    // The highlight is 128 wide and as tall as the zone is for that; its
    // texture the power of two that holds it.
    const float zw = zone.bounds.locLeft - zone.bounds.locRight;
    const float zh = zone.bounds.locTop - zone.bounds.locBottom;
    if (zw == 0.0f || zh == 0.0f) return out;
    const uint32_t tall = static_cast<uint32_t>(std::lround(zh * 128.0f / zw));
    uint32_t tex = tall;
    const uint32_t low = tall & 0xffu;
    if (low != 0) {
        tex = low;
        if ((low & (low - 1)) != 0) {
            for (int bit = 7; bit >= 0; --bit) {
                if (low & (1u << bit)) { tex = 1u << (bit + 1); break; }
            }
        }
        uint32_t probe = tex * 8;
        while (probe < low) { probe = tex * 16; tex *= 2; }
        if (tall > 0x100) tex = tex + 0x100 + (tall & ~0xffu);
    }
    out.texCoordX = 1.0f;
    out.texCoordY = tex != 0 ? static_cast<float>(tall) / static_cast<float>(tex) : 1.0f;
    // Its size and place against the continent's own row.
    const float cw = cont.bounds.locLeft - cont.bounds.locRight;
    const float ch = cont.bounds.locTop - cont.bounds.locBottom;
    if (cw == 0.0f || ch == 0.0f) return out;
    out.textureX = zw / cw;
    out.textureY = zh / ch;
    out.scrollX = (cont.bounds.locLeft - zone.bounds.locLeft) / cw;
    out.scrollY = (cont.bounds.locTop - zone.bounds.locTop) / ch;
    return out;
}

std::string WorldMapFacade::zoneNameAtMapPoint(float u, float v) const {
    // A zone map names the explored part of it under the point: the first
    // explored WorldMapOverlay whose HitRect, in the 1002x668 map frame, holds
    // the point - in the file's order - by its first area's name.
    if (impl_->viewState.currentLevel() == ViewLevel::ZONE) {
        const int zi = impl_->viewState.currentZoneIdx();
        const auto& zones = impl_->data.zones();
        if (zi < 0 || zi >= static_cast<int>(zones.size()) || u < 0.0f || v < 0.0f) return {};
        const float px = u * 1002.0f, py = v * 668.0f;
        const auto explored = impl_->exploration.revealed(zones[static_cast<size_t>(zi)],
                                                          impl_->data.exploreFlagByAreaId());
        const auto& names = impl_->data.areaNameByAreaId();
        const auto& overlays = zones[static_cast<size_t>(zi)].overlays;
        for (int oi = 0; oi < static_cast<int>(overlays.size()); ++oi) {
            const auto& ov = overlays[static_cast<size_t>(oi)];
            if (!explored.count(oi)) continue;
            if (ov.hitRectRight <= ov.hitRectLeft || ov.hitRectBottom <= ov.hitRectTop) continue;
            if (px < ov.hitRectLeft || px > ov.hitRectRight || py < ov.hitRectTop || py > ov.hitRectBottom)
                continue;
            auto it = names.find(ov.areaIDs[0]);
            return it != names.end() ? it->second : std::string();
        }
        return {};
    }
    const int idx = zoneAtMapPoint(u, v);
    const auto& zones = impl_->data.zones();
    if (idx < 0 || idx >= static_cast<int>(zones.size())) return {};
    const uint32_t areaId = zones[static_cast<size_t>(idx)].areaID;
    const auto& names = impl_->data.areaNameByAreaId();
    auto it = names.find(areaId);
    // The DBC's own area name, not the texture folder the zone is keyed by -
    // those differ, and the folder is not what anyone wants to read.
    if (it != names.end()) return it->second;
    return zones[static_cast<size_t>(idx)].areaName;
}

// The WorldMapArea row the view is standing on. A continent view is standing on
// its map's own row, which is the row the client keeps for the map it is
// showing; a zone view is standing on whatever was chosen. World and cosmic
// level have no row, and the client answers those with its floor value at -1
// - no floor count, no level, nothing to choose.
static const Zone* shownAreaRow(const std::vector<Zone>& zones,
                                ViewLevel level, int continentIdx, int zoneIdx) {
    const int idx = level == ViewLevel::CONTINENT ? continentIdx
                  : level == ViewLevel::ZONE      ? zoneIdx : -1;
    if (idx < 0 || idx >= static_cast<int>(zones.size())) return nullptr;
    return &zones[static_cast<size_t>(idx)];
}

bool WorldMapFacade::clickMapPoint(float u, float v) {
    const int idx = zoneAtMapPoint(u, v);
    if (idx < 0) return false;
    impl_->userMapOverride = true;
    impl_->applyZoom(impl_->viewState.zoomIn(idx, /*playerZoneIdx=*/-1));
    return true;
}

void WorldMapFacade::zoomOutOneLevel() {
    // From a floor to the zone its row names, and from a map of no continent to
    // the zone it is in - its row's parent, or the one its first floor names.
    // Any other stays.
    const Zone* area = shownAreaRow(impl_->data.zones(), impl_->viewState.currentLevel(),
                                    impl_->viewState.continentIdx(),
                                    impl_->viewState.currentZoneIdx());
    if (!area) return;
    uint32_t zone = 0;
    if (impl_->dungeonLevelRowId > 0) {
        for (const auto& f : area->dungeonFloors)
            if (static_cast<int32_t>(f.rowId) == impl_->dungeonLevelRowId) zone = f.worldMapAreaId;
    } else if (impl_->viewState.currentLevel() == ViewLevel::ZONE && impl_->viewState.continentIdx() < 0) {
        zone = area->parentWorldMapID;
        for (const auto& f : area->dungeonFloors)
            if (area->parentWorldMapID == 0 && f.floorIndex == 1) zone = f.worldMapAreaId;
    }
    const auto& list = impl_->continents();
    for (size_t c = 0; zone != 0 && c < list.size(); ++c)
        for (size_t z = 0; z < list[c].zones.size(); ++z)
            if (list[c].zones[z].wmaId == zone) {
                showMap(static_cast<int>(c) + 1, static_cast<int>(z) + 1);
                return;
            }
}

std::string WorldMapFacade::currentMapFolder() const {
    // The cosmic map and Azeroth's have no row, and the interface names the two
    // itself.
    const ViewLevel level = impl_->viewState.currentLevel();
    if (level == ViewLevel::COSMIC || level == ViewLevel::WORLD) return {};
    const int idx = impl_->viewState.currentZoneIdx();
    const auto& zones = impl_->data.zones();
    if (idx < 0 || idx >= static_cast<int>(zones.size())) return {};
    return zones[static_cast<size_t>(idx)].areaName;
}

uint32_t WorldMapFacade::currentMapInfoHeight() const {
    const ViewLevel level = impl_->viewState.currentLevel();
    if (level == ViewLevel::COSMIC || level == ViewLevel::WORLD) return 0;
    const int idx = impl_->viewState.currentZoneIdx();
    const auto& zones = impl_->data.zones();
    if (idx < 0 || idx >= static_cast<int>(zones.size())) return 0;
    const Zone& zone = zones[static_cast<size_t>(idx)];
    if (zone.areaID == 0) {
        // A continent: the first WorldMapContinent row of its map, none -> 0.
        for (const auto& grid : impl_->data.continentGrids()) {
            if (grid.mapId != zone.mapID) continue;
            return mapInfoHeight(static_cast<float>(grid.right - grid.left + 1),
                                 static_cast<float>(grid.bottom - grid.top + 1));
        }
        return 0;
    }
    // A zone, or the DungeonMap floor shown of it (+0x10 - +0xc, +0x18 - +0x14
    // = the same left - right, top - bottom as WorldMapArea's).
    const ZoneBounds& b = shownBounds(zone, impl_->shownFloorRow(zone));
    return mapInfoHeight(b.locLeft - b.locRight, b.locTop - b.locBottom);
}

std::vector<OverlayEntry> WorldMapFacade::currentOverlays() const {
    // Azeroth's map and the cosmic one have none, whatever zone was shown
    // before.
    const ViewLevel level = impl_->viewState.currentLevel();
    if (level == ViewLevel::COSMIC || level == ViewLevel::WORLD) return {};
    const int idx = impl_->viewState.currentZoneIdx();
    const auto& zones = impl_->data.zones();
    if (idx < 0 || idx >= static_cast<int>(zones.size())) return {};
    // A continent has no overlay art of its own; its detail is the child
    // zones' maps, which the interface reaches by drilling in.
    if (zones[static_cast<size_t>(idx)].areaID == 0) return {};
    // Only the parts the character has explored - the rest of the zone is
    // FrameXML's fog. Of the zone as it is shown now: the event that has the
    // interface draw them comes with the zone, not with the next picture.
    const auto& all = zones[static_cast<size_t>(idx)].overlays;
    const auto explored = impl_->exploration.revealed(zones[static_cast<size_t>(idx)],
                                                      impl_->data.exploreFlagByAreaId());
    std::vector<OverlayEntry> out;
    for (int i = 0; i < static_cast<int>(all.size()); ++i)
        if (explored.count(i)) out.push_back(all[static_cast<size_t>(i)]);
    return out;
}
bool WorldMapFacade::mapUVForCanonical(float wowX, float wowY, float wowZ,
                                       float& u, float& v) const {
    const int idx = impl_->viewState.currentZoneIdx();
    const auto& zones = impl_->data.zones();
    if (idx < 0 || idx >= static_cast<int>(zones.size())) return false;
    const Zone& zone = zones[static_cast<size_t>(idx)];
    const bool isContinent = (zone.areaID == 0);

    const ZoneBounds bounds =
        mapBounds(zones, idx, impl_->viewState.continentIdx(), impl_->shownFloorRow(zone));
    const glm::vec2 uv = renderPosToMapUV(
        core::coords::canonicalToRender(glm::vec3(wowX, wowY, wowZ)),
        bounds, isContinent);
    if (uv.x < 0.0f || uv.x > 1.0f || uv.y < 0.0f || uv.y > 1.0f) return false;
    u = uv.x;
    v = uv.y;
    return true;
}

bool WorldMapFacade::mapUVForWire(uint32_t mapId, float wireX, float wireY, float& u, float& v) const {
    // The client moves the position before anything else; the canonical axes
    // are the wire's the other way round.
    const DataRepository::Place place = impl_->data.shownPlace(mapId, wireX, wireY);
    return mapUVForCanonical(place.y, place.x, 0.0f, u, v);
}

WorldMapFacade::PoiFrame WorldMapFacade::currentPoiFrame() const {
    PoiFrame frame;
    const ViewLevel level = impl_->viewState.currentLevel();
    if (level != ViewLevel::ZONE && level != ViewLevel::CONTINENT) return frame;
    const int idx = impl_->viewState.currentZoneIdx();
    const auto& zones = impl_->data.zones();
    if (idx < 0 || idx >= static_cast<int>(zones.size())) return frame;
    const Zone& zone = zones[static_cast<size_t>(idx)];
    frame.valid = true;
    frame.zoneLevel = level == ViewLevel::ZONE && zone.areaID != 0;
    frame.dungeon = zone.areaID != 0 && zone.dungeonFloor != 0;
    frame.worldMapAreaId = zone.wmaID;
    frame.mapId = zone.mapID;
    frame.dungeonFloor = zone.dungeonFloor;
    frame.locLeft = zone.bounds.locLeft;
    frame.locRight = zone.bounds.locRight;
    return frame;
}

std::optional<glm::vec2> WorldMapFacade::mapPointOf(uint32_t mapId, float wireX, float wireY,
                                                    std::optional<float> height) const {
    const auto& data = impl_->data;
    const ViewLevel level = impl_->viewState.currentLevel();
    const DataRepository::Place place = data.shownPlace(mapId, wireX, wireY);
    glm::vec2 uv(0.0f);
    if (level == ViewLevel::WORLD) {
        const auto& continents = data.worldContinents();
        const auto it = std::find_if(continents.begin(), continents.end(),
                                     [&place](const auto& c) { return c.mapId == place.mapId; });
        if (it == continents.end()) return std::nullopt;
        const LandmarkPoint p = landmarkOnWorld(it->offsetX, it->offsetY, it->scale, place.x, place.y);
        uv = glm::vec2(p.x, p.y);
    } else {
        const int idx = impl_->viewState.currentZoneIdx();
        const auto& zones = data.zones();
        if (level == ViewLevel::COSMIC || idx < 0 || idx >= static_cast<int>(zones.size())) return std::nullopt;
        const Zone& zone = zones[static_cast<size_t>(idx)];
        const bool isContinent = (zone.areaID == 0);
        if (isContinent ? place.mapId != zone.displayMapID && place.mapId != zone.mapID
                        : mapId != zone.mapID && place.mapId != zone.mapID)
            return std::nullopt;
        // Its floor by the building the player is in and its own height.
        if (!isContinent && height) {
            const int floor =
                impl_->playerWmoId != 0 ? data.dungeonMapForChunk(mapId, impl_->playerWmoId, *height) : -1;
            if (!onShownFloor(impl_->shownFloorRow(zone), floor)) return std::nullopt;
        }
        // The bounds of a zone shown on another continent are moved there with
        // its places. A render position has the wire's axes.
        uv = renderPosToMapUV(glm::vec3(place.x, place.y, 0.0f),
                              isContinent ? zone.bounds : shownBounds(zone, impl_->shownFloorRow(zone)), isContinent);
    }
    // Outside the map it is on some other part of the continent, and a pin
    // clamped to the edge is worse than no pin.
    if (uv.x < 0.0f || uv.x > 1.0f || uv.y < 0.0f || uv.y > 1.0f) return std::nullopt;
    return uv;
}

std::vector<WorldMapFacade::Landmark> WorldMapFacade::currentLandmarks(
    const std::function<uint32_t(uint32_t)>& worldState) const {
    const auto& data = impl_->data;
    const ViewLevel level = impl_->viewState.currentLevel();
    if (level == ViewLevel::COSMIC) return {};
    const int idx = impl_->viewState.currentZoneIdx();
    const auto& zones = data.zones();
    const bool haveZone = idx >= 0 && idx < static_cast<int>(zones.size());
    if (level != ViewLevel::WORLD && !haveZone) return {};
    const LandmarkMap map = level == ViewLevel::WORLD ? LandmarkMap::World
                            : zones[static_cast<size_t>(idx)].areaID == 0 ? LandmarkMap::Continent
                                                                           : LandmarkMap::Zone;

    std::vector<Landmark> out;
    for (const POI& poi : data.poiMarkers()) {
        const bool ownArea = map != LandmarkMap::World && zones[static_cast<size_t>(idx)].areaID == poi.areaId &&
                             zones[static_cast<size_t>(idx)].mapID == poi.mapId;
        if (!landmarkOnMap(poi.flags, map, ownArea)) continue;
        const uint32_t state = poi.worldStateId != 0 && worldState ? worldState(poi.worldStateId) : 0u;
        if (!landmarkStateSet(poi.worldStateId, state)) continue;
        const auto& bits = data.exploreFlagByAreaId();
        const auto bit = bits.find(poi.areaId);
        if (!landmarkKnown(poi.areaId, data.explorationLevel(poi.areaId),
                           bit != bits.end() && impl_->exploration.bitSet(bit->second)))
            continue;
        const glm::vec3 wire = core::coords::canonicalToServer(glm::vec3(poi.wowX, poi.wowY, poi.wowZ));
        const auto uv = mapPointOf(poi.mapId, wire.x, wire.y);
        if (!uv) continue;
        Landmark mark;
        mark.name = poi.name;
        mark.description = poi.description;
        mark.icon = landmarkIcon(poi.flags, map, poi.icons, poi.worldStateId, state);
        mark.flags = poi.flags;
        mark.x = uv->x;
        mark.y = uv->y;
        out.push_back(std::move(mark));
    }
    return out;
}

void WorldMapFacade::setPlayerWmoId(uint32_t wmoId) { impl_->playerWmoId = wmoId; }
void WorldMapFacade::setInterfaceDrawsPlayerArrow(bool drawn) { impl_->interfaceDrawsPlayerArrow = drawn; }

void WorldMapFacade::setPlayerZoneId(uint32_t zoneId) {
    impl_->playerZoneId = zoneId;
}

void WorldMapFacade::setPartyDots(std::vector<PartyDot> dots) {
    impl_->partyDots = std::move(dots);
}

void WorldMapFacade::setTaxiNodes(std::vector<TaxiNode> nodes) {
    impl_->taxiNodes = std::move(nodes);
}

void WorldMapFacade::setQuestPois(std::vector<QuestPOI> pois) {
    impl_->questPois = std::move(pois);
}

void WorldMapFacade::drawQuestAreas(ImDrawList* drawList) {
    if (!impl_->hostedContext || !impl_->hasFrameRect || !impl_->questPOILayer || !drawList) return;
    LayerContext ctx = *impl_->hostedContext;
    ctx.drawList = drawList;
    // The map and the place as they are now.
    ctx.currentZoneIdx = impl_->viewState.currentZoneIdx();
    ctx.continentIdx = impl_->viewState.continentIdx();
    ctx.viewLevel = impl_->viewState.currentLevel();
    ctx.imgMin = ImVec2(impl_->frameRectX, impl_->frameRectY);
    ctx.displayW = impl_->frameRectW;
    ctx.displayH = impl_->frameRectH;
    impl_->questPOILayer->render(ctx);
}

void WorldMapFacade::setQuestBlobStyle(const std::string& fill, uint8_t fillAlpha, const std::string& border,
                                       uint8_t borderAlpha, float borderScalar) {
    if (impl_->questPOILayer) impl_->questPOILayer->setBlobStyle(fill, fillAlpha, border, borderAlpha, borderScalar);
}

void WorldMapFacade::setFrameRect(float x, float y, float w, float h) {
    impl_->frameRectX = x; impl_->frameRectY = y;
    impl_->frameRectW = w; impl_->frameRectH = h;
    impl_->hasFrameRect = true;
}

void WorldMapFacade::clearFrameRect() {
    impl_->hasFrameRect = false;
    impl_->hostedContext.reset();
}
bool WorldMapFacade::hasFrameRect() const { return impl_->hasFrameRect; }

void WorldMapFacade::setCorpsePos(bool hasCorpse, glm::vec3 renderPos) {
    if (impl_->corpseMarkerLayer)
        impl_->corpseMarkerLayer->setCorpse(hasCorpse, renderPos);
}

void WorldMapFacade::setGraveyardPos(bool hasGraveyard, glm::vec3 renderPos) {
    if (impl_->corpseMarkerLayer)
        impl_->corpseMarkerLayer->setGraveyard(hasGraveyard, renderPos);
}

bool WorldMapFacade::isOpen() const { return impl_->open; }
void WorldMapFacade::close() {
    impl_->closeMap();
}

void WorldMapFacade::openTaxiMap(std::function<std::vector<uint32_t>(uint32_t)> routeProvider,
                                 std::function<void(uint32_t)> onSelect,
                                 std::function<void()> onClose) {
    auto& d = *impl_;
    if (d.taxiNodeLayer) {
        d.taxiNodeLayer->setTaxiMode(true);
        d.taxiNodeLayer->setTaxiHandlers(std::move(routeProvider), std::move(onSelect));
    }
    d.taxiCloseHandler = std::move(onClose);
    d.taxiMode = true;
    d.userMapOverride = false;
    // Force the first-open flow on the next render so the view snaps to the
    // player's continent regardless of where the map was last left.
    d.open = false;
    d.placed = false;
}

void WorldMapFacade::closeTaxiMap() {
    auto& d = *impl_;
    if (!d.taxiMode) return;
    d.taxiMode = false;
    d.taxiCloseHandler = nullptr;
    if (d.taxiNodeLayer) d.taxiNodeLayer->setTaxiMode(false);
    d.open = false;
    d.placed = false;
}

bool WorldMapFacade::isTaxiMapOpen() const {
    return impl_->taxiMode;
}

// ── ImGui Overlay ────────────────────────────────────────────

void WorldMapFacade::Impl::renderImGuiOverlay(const glm::vec3& playerRenderPos,
                                                int screenWidth, int screenHeight,
                                                float playerYawDeg,
                                                bool rightClickConsumed) {
    float sw = static_cast<float>(screenWidth);
    float sh = static_cast<float>(screenHeight);

    // Use the visible WoW map area (1002×668) for aspect ratio.
    float mapAspect = static_cast<float>(CompositeRenderer::MAP_W) /
                      static_cast<float>(CompositeRenderer::MAP_H);
    float availW = sw * 0.70f;
    float availH = sh * 0.70f;
    float displayW, displayH;
    if (availW / availH > mapAspect) {
        displayH = availH;
        displayW = availH * mapAspect;
    } else {
        displayW = availW;
        displayH = availW / mapAspect;
    }

    // Floor to pixel boundary
    displayW = std::floor(displayW);
    displayH = std::floor(displayH);

    // Account for the ImGui title bar so the content area matches the map
    float titleBarH = ImGui::GetFrameHeight();
    float windowW = displayW;
    float windowH = displayH + titleBarH;
    float mapX = std::floor((sw - windowW) / 2.0f);
    float mapY = std::floor((sh - windowH) / 2.0f);

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoScrollbar |
                             ImGuiWindowFlags_NoScrollWithMouse |
                             ImGuiWindowFlags_NoFocusOnAppearing;

    // Hosted inside a frame someone else drew: fill exactly that rect, keep no
    // title bar of its own, and follow the frame rather than staying where it
    // was first put - the frame is what moves now.
    // Inside FrameXML's frame the map is FrameXML's to draw - the tiles, the
    // explored overlays, the highlight, the pins and the party, as in the
    // client - and this one draws only what the client draws itself: the
    // player's arrow (PlayerArrowFrame) and the quest areas
    // (WorldMapBlobFrame). It takes no input there.
    const bool hostedDraw = hasFrameRect && !taxiMode;
    if (hasFrameRect) {
        mapX = frameRectX;
        mapY = frameRectY;
        windowW = frameRectW;
        windowH = frameRectH;
        flags |= ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoBackground;
        if (hostedDraw) flags |= ImGuiWindowFlags_NoInputs;
        ImGui::SetNextWindowPos(ImVec2(mapX, mapY), ImGuiCond_Always);
    } else {
        // Map window - styled like the character selection window
        ImGui::SetNextWindowPos(ImVec2(mapX, mapY), ImGuiCond_Once);
    }
    ImGui::SetNextWindowSize(ImVec2(windowW, windowH), ImGuiCond_Always);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

    // Keep ImGui's close state separate so clicking the title-bar X can use
    // the same cleanup path as Escape instead of mutating open directly.
    // The ### suffix keeps one window identity across both titles.
    bool windowOpen = open;
    const char* windowTitle = taxiMode ? "Flight Map###WorldMapWindow"
                                       : "World Map###WorldMapWindow";
    if (ImGui::Begin(windowTitle, &windowOpen, flags)) {
        ImDrawList* drawList = ImGui::GetWindowDrawList();

        // imgMin/imgMax = the content area (after title bar)
        const float contentLocalY = ImGui::GetCursorPosY();
        ImVec2 contentPos = ImGui::GetCursorScreenPos();
        ImVec2 contentSize = ImGui::GetContentRegionAvail();
        ImVec2 imgMin = contentPos;
        ImVec2 imgMax(contentPos.x + contentSize.x, contentPos.y + contentSize.y);
        haveImageRect = true;
        imageMin = imgMin;
        imageMax = imgMax;
        displayW = contentSize.x;
        displayH = contentSize.y;
        // Show only the visible 1002×668 content region of the 1024×768 FBO.
        //
        // Not before the first composite has run. The image is created and
        // never written until then, so opening the map sampled whatever its
        // memory happened to hold for the one frame between the window
        // appearing and the pass that fills it - which is the magenta flash.
        // A zone change is not this case: invalidateComposite() only says the
        // picture is stale, and a stale map for one frame is the right thing
        // to show.
        if (hostedDraw) {
            ImGui::Dummy(ImVec2(displayW, displayH));
        } else if (compositor.everComposited()) {
            ImGui::Image(
                reinterpret_cast<ImTextureID>(compositor.displayDescriptorSet()),
                ImVec2(displayW, displayH),
                ImVec2(0, 0), ImVec2(CompositeRenderer::MAP_U_MAX,
                                     CompositeRenderer::MAP_V_MAX));
        } else {
            // The colour the composite pass clears to, so the first frame is
            // the map's own background rather than a hole.
            ImGui::Dummy(ImVec2(displayW, displayH));
            drawList->AddRectFilled(imgMin, imgMax, IM_COL32(13, 20, 31, 255));
        }

        // Transition fade overlay
        const auto& trans = viewState.transition();
        if (trans.active && !hostedDraw) {
            float alpha = std::max(0.0f, 1.0f - trans.progress);
            if (alpha > 0.01f) {
                uint8_t fadeAlpha = static_cast<uint8_t>(alpha * 180.0f);
                drawList->AddRectFilled(imgMin, imgMax,
                                        IM_COL32(0, 0, 0, fadeAlpha));
            }
        }



        // Build continent index list (expansion-aware filtering, excludes cosmic)
        std::vector<int> continentIndices;
        int cosmicZoneIdx = data.cosmicIdx();
        bool hasLeafContinents = false;
        for (int i = 0; i < static_cast<int>(data.zones().size()); i++) {
            if (i == cosmicZoneIdx) continue;
            if (isLeafContinent(data.zones(), i)) { hasLeafContinents = true; break; }
        }
        for (int i = 0; i < static_cast<int>(data.zones().size()); i++) {
            if (i == cosmicZoneIdx) continue;
            if (data.zones()[i].areaID != 0) continue;
            if (hasLeafContinents) {
                if (isLeafContinent(data.zones(), i)) continentIndices.push_back(i);
            } else if (!isRootContinent(data.zones(), i)) {
                continentIndices.push_back(i);
            }
        }
        if (continentIndices.size() > 1) {
            std::vector<int> filtered;
            filtered.reserve(continentIndices.size());
            for (int idx : continentIndices) {
                if (data.zones()[idx].areaName == mapName) continue;
                filtered.push_back(idx);
            }
            if (!filtered.empty()) continentIndices = std::move(filtered);
        }
        if (continentIndices.empty()) {
            for (int i = 0; i < static_cast<int>(data.zones().size()); i++) {
                if (i == cosmicZoneIdx) continue;
                if (data.zones()[i].areaID == 0) continentIndices.push_back(i);
            }
        }

        // Expansion filtering
        {
            std::vector<int> expFiltered;
            expFiltered.reserve(continentIndices.size());
            for (int ci : continentIndices) {
                uint32_t mapId = data.zones()[ci].displayMapID;
                if (mapId == 530 && game::isPreWotlk() && !game::isActiveExpansion("tbc")) continue;
                if (mapId == 571 && game::isPreWotlk()) continue;
                expFiltered.push_back(ci);
            }
            if (!expFiltered.empty()) continentIndices = std::move(expFiltered);
        }

        // Update layer data pointers
        if (partyDotLayer) partyDotLayer->setDots(partyDots);
        if (taxiNodeLayer) taxiNodeLayer->setNodes(taxiNodes);
        if (poiMarkerLayer) poiMarkerLayer->setMarkers(data.poiMarkers());
        if (questPOILayer) questPOILayer->setPois(questPois);

        // Build layer context
        LayerContext layerCtx;
        layerCtx.drawList = drawList;
        layerCtx.imgMin = imgMin;
        layerCtx.displayW = displayW;
        layerCtx.displayH = displayH;
        layerCtx.playerRenderPos = playerRenderPos;
        layerCtx.playerZoneId = playerZoneId;
        layerCtx.playerYawDeg = playerYawDeg;
        layerCtx.currentZoneIdx = viewState.currentZoneIdx();
        layerCtx.continentIdx = viewState.continentIdx();
        layerCtx.currentMapId = data.currentMapId();
        layerCtx.viewLevel = viewState.currentLevel();
        layerCtx.zones = &data.zones();
        layerCtx.exploredZones = &exploration.exploredZones();
        layerCtx.exploredOverlays = &exploration.exploredOverlays();
        layerCtx.areaNameByAreaId = &data.areaNameByAreaId();
        layerCtx.hostedInFrame = hasFrameRect;
        layerCtx.fboW = CompositeRenderer::FBO_W;
        layerCtx.fboH = CompositeRenderer::FBO_H;

        // ZMP pixel map for continent-view hover
        if (data.hasZmpData()) {
            layerCtx.zmpGrid = &data.zmpGrid();
            layerCtx.hasZmpData = true;
            layerCtx.zmpResolveZoneIdx = [](const void* repo, uint32_t areaId) -> int {
                return static_cast<const DataRepository*>(repo)->zoneIndexForAreaId(areaId);
            };
            layerCtx.zmpRepoPtr = &data;
            layerCtx.zmpZoneBounds = &data.zmpZoneBounds();
        }

        if (hostedDraw) {
            hostedContext = layerCtx;   // for drawQuestAreas
            if (playerMarkerLayer && !interfaceDrawsPlayerArrow) playerMarkerLayer->render(layerCtx);
            ImGui::End();
            if (!windowOpen) closeMap();
            ImGui::PopStyleVar(3);
            return;
        }

        // Flight-map mode: just the map, the player marker, and the
        // interactive flight nodes - no zone navigation chrome.
        if (taxiMode) {
            if (playerMarkerLayer) playerMarkerLayer->render(layerCtx);
            if (taxiNodeLayer) taxiNodeLayer->render(layerCtx);

            // Continent name title
            int curIdx = viewState.currentZoneIdx();
            if (curIdx >= 0 && curIdx < static_cast<int>(data.zones().size())) {
                std::string title = data.zones()[curIdx].areaName;
                if (title == "Azeroth") title = mapDisplayName(0);
                if (!title.empty()) {
                    ImVec2 titleSz = ImGui::CalcTextSize(title.c_str());
                    float tx = imgMin.x + (displayW - titleSz.x) * 0.5f;
                    float ty = imgMin.y + 8.0f;
                    drawList->AddText(ImVec2(tx + 1.0f, ty + 1.0f),
                                      IM_COL32(0, 0, 0, 220), title.c_str());
                    drawList->AddText(ImVec2(tx, ty),
                                      IM_COL32(255, 215, 0, 255), title.c_str());
                }
            }

            const char* taxiHelp = "Click a destination to fly there | Escape to close";
            ImVec2 helpSz = ImGui::CalcTextSize(taxiHelp);
            float hx = imgMin.x + (displayW - helpSz.x) / 2.0f;
            float hy = imgMax.y - helpSz.y - 4.0f;
            ImGui::SetCursorScreenPos(ImVec2(hx, hy));
            ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 0.8f), "%s", taxiHelp);

            ImGui::End();
            if (!windowOpen) closeMap();
            ImGui::PopStyleVar(3);
            return;
        }

        // World-level: Azeroth map with clickable continent regions
        ViewLevel vl = viewState.currentLevel();
        if (vl == ViewLevel::WORLD) {
            bool goCosmic = false;
            if (viewState.cosmicEnabled() && !rightClickConsumed) {
                goCosmic = ImGui::GetIO().MouseClicked[1];
            }

            // "< Cosmic" back button (only if cosmic view is available for this expansion)
            if (viewState.cosmicEnabled()) {
                ImGui::SetCursorPos(ImVec2(8.0f, 8.0f));
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.15f, 0.15f, 0.15f, 0.8f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.3f, 0.3f, 0.1f, 0.9f));
                ImGui::PushStyleColor(ImGuiCol_Text, ui::colors::kBrightGold);
                if (ImGui::Button("< Cosmic")) goCosmic = true;
                ImGui::PopStyleColor(3);
            }

            if (goCosmic) {
                viewState.enterCosmicView();
                if (data.cosmicIdx() >= 0) {
                    compositor.loadZoneTextures(data.cosmicIdx(), data.zones(), mapName);
                    compositor.requestComposite(data.cosmicIdx());
                    viewState.setCurrentZoneIdx(data.cosmicIdx());
                }
            }

            // Title
            ImVec2 titleSz = ImGui::CalcTextSize("World");
            float titleX = imgMin.x + (displayW - titleSz.x) * 0.5f;
            float titleY = imgMin.y - titleSz.y - 8.0f;
            if (titleY > 0.0f) {
                drawList->AddText(ImVec2(titleX + 1.0f, titleY + 1.0f),
                                  IM_COL32(0, 0, 0, 220), "World");
                drawList->AddText(ImVec2(titleX, titleY),
                                  IM_COL32(255, 215, 0, 255), "World");
            }

            // Clickable continent regions on the Azeroth map
            ImVec2 mp2 = ImGui::GetMousePos();
            auto& io = ImGui::GetIO();
            for (const auto& region : data.azerothRegions()) {
                float rx0 = imgMin.x + region.uvLeft * displayW;
                float ry0 = imgMin.y + region.uvTop * displayH;
                float rx1 = imgMin.x + region.uvRight * displayW;
                float ry1 = imgMin.y + region.uvBottom * displayH;

                bool hovered = (mp2.x >= rx0 && mp2.x <= rx1 &&
                                mp2.y >= ry0 && mp2.y <= ry1);

                if (hovered) {
                    // Map region mapId to the highlight texture folder name
                    std::string regionFolder = mapIdToFolder(region.mapId);

                    // Draw highlight texture covering the full map area
                    // The shipped glow is the highlight where there is one.
                    // Drawn under a box as well, the box is a second highlight
                    // in a shape the art does not agree with.
                    ImTextureID hlTex = (zoneHighlightLayer && !regionFolder.empty())
                        ? zoneHighlightLayer->getHighlightTexture(regionFolder)
                        : ImTextureID(0);
                    if (hlTex) {
                        drawList->AddImage(hlTex,
                            ImVec2(imgMin.x, imgMin.y),
                            ImVec2(imgMin.x + displayW, imgMin.y + displayH),
                            ImVec2(0, 0), ImVec2(1, 1),
                            IM_COL32(255, 255, 255, 180));
                    } else {
                        drawList->AddRectFilled(ImVec2(rx0, ry0), ImVec2(rx1, ry1),
                                                IM_COL32(255, 215, 0, 25));
                        drawList->AddRect(ImVec2(rx0, ry0), ImVec2(rx1, ry1),
                                          IM_COL32(255, 215, 0, 100), 0, 0, 1.5f);
                    }

                    ImFont* font = ImGui::GetFont();
                    ImVec2 labelSz = font->CalcTextSizeA(ImGui::GetFontSize(), FLT_MAX, 0.0f,
                                                          region.label.c_str());
                    float lx = (rx0 + rx1 - labelSz.x) * 0.5f;
                    float ly = ry0 - labelSz.y - 4.0f;
                    if (ly < imgMin.y) ly = ry0 + 4.0f;
                    drawList->AddText(ImVec2(lx + 1.0f, ly + 1.0f),
                                      IM_COL32(0, 0, 0, 200), region.label.c_str());
                    drawList->AddText(ImVec2(lx, ly),
                                      IM_COL32(255, 230, 100, 255), region.label.c_str());

                    if (io.MouseClicked[0]) {
                        // Use centralized map resolver to determine navigation action
                        auto resolveResult = resolveWorldRegionClick(
                            region.mapId, data.zones(), data.currentMapId(), data.cosmicIdx());
                        switch (resolveResult.action) {
                            case MapResolveAction::NAVIGATE_CONTINENT:
                                // Same map - just switch to the continent view
                                viewState.setContinentIdx(resolveResult.targetZoneIdx);
                                compositor.loadZoneTextures(resolveResult.targetZoneIdx, data.zones(), mapName);
                                compositor.requestComposite(resolveResult.targetZoneIdx);
                                viewState.setCurrentZoneIdx(resolveResult.targetZoneIdx);
                                viewState.setLevel(ViewLevel::CONTINENT);
                                break;
                            case MapResolveAction::LOAD_MAP:
                                switchToMap(resolveResult.targetMapName);
                                break;
                            default:
                                break;
                        }
                        break;
                    }
                }
            }
        } else if (vl == ViewLevel::CONTINENT && continentIndices.size() > 1) {
            ImGui::SetCursorPos(ImVec2(8.0f, contentLocalY + 8.0f));
            for (size_t i = 0; i < continentIndices.size(); i++) {
                int ci = continentIndices[i];
                if (i > 0) ImGui::SameLine();
                const bool selected = (ci == viewState.continentIdx());
                if (selected) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.35f, 0.25f, 0.05f, 0.9f));
                std::string rawName = data.zones()[ci].areaName.empty() ? "Continent" : data.zones()[ci].areaName;
                if (rawName == "Azeroth") rawName = mapDisplayName(0);
                std::string label = rawName + "##" + std::to_string(ci);
                if (ImGui::Button(label.c_str())) {
                    viewState.setContinentIdx(ci);
                    compositor.loadZoneTextures(ci, data.zones(), mapName);
                    compositor.requestComposite(ci);
                    viewState.setCurrentZoneIdx(ci);
                }
                if (selected) ImGui::PopStyleColor();
            }
        }

        // Render all overlay layers
        overlay.render(layerCtx);

        // Zone view: back to continent + zone name
        if (vl == ViewLevel::ZONE && viewState.continentIdx() >= 0) {
            ImGui::SetCursorPos(ImVec2(8.0f, contentLocalY + 8.0f));
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.15f, 0.15f, 0.15f, 0.8f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.3f, 0.3f, 0.1f, 0.9f));
            ImGui::PushStyleColor(ImGuiCol_Text, ui::colors::kBrightGold);
            if (ImGui::Button("< Back")) {
                compositor.loadZoneTextures(viewState.continentIdx(), data.zones(), mapName);
                compositor.requestComposite(viewState.continentIdx());
                viewState.setCurrentZoneIdx(viewState.continentIdx());
                viewState.setLevel(ViewLevel::CONTINENT);
            }
            ImGui::PopStyleColor(3);

            int curIdx = viewState.currentZoneIdx();
            if (curIdx >= 0 && curIdx < static_cast<int>(data.zones().size())) {
                const char* zoneName = data.zones()[curIdx].areaName.c_str();
                ImVec2 nameSize = ImGui::CalcTextSize(zoneName);
                float nameX = imgMin.x + (displayW - nameSize.x) * 0.5f;
                float nameY = imgMin.y + 8.0f;
                drawList->AddText(ImVec2(nameX + 1.0f, nameY + 1.0f),
                                  IM_COL32(0, 0, 0, 220), zoneName);
                drawList->AddText(ImVec2(nameX, nameY),
                                  IM_COL32(255, 215, 0, 230), zoneName);
            }
        }

        // Continent view: back to world + hovered zone name
        if (vl == ViewLevel::CONTINENT) {
            float localBtnY = contentLocalY +
                              (continentIndices.size() > 1 ? 40.0f : 8.0f);
            ImGui::SetCursorPos(ImVec2(8.0f, localBtnY));
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.15f, 0.15f, 0.15f, 0.8f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.3f, 0.3f, 0.1f, 0.9f));
            ImGui::PushStyleColor(ImGuiCol_Text, ui::colors::kBrightGold);
            if (ImGui::Button("< Azeroth")) {
                switchToWorldView();
            }
            ImGui::PopStyleColor(3);

            // Show hovered zone name above the map
            int hovZone = zoneHighlightLayer ? zoneHighlightLayer->hoveredZone() : -1;
            if (hovZone >= 0 && hovZone < static_cast<int>(data.zones().size())) {
                const std::string& rawName = data.zones()[hovZone].areaName;
                if (!rawName.empty()) {
                    const ZoneMeta* meta = zoneMetadata.find(rawName);
                    std::string hoverLabel = ZoneMetadata::formatHoverLabel(rawName, meta);

                    ImVec2 hoverSz = ImGui::CalcTextSize(hoverLabel.c_str());
                    float hx = imgMin.x + (displayW - hoverSz.x) * 0.5f;
                    float hy = imgMin.y + 8.0f;
                    drawList->AddText(ImVec2(hx + 1.0f, hy + 1.0f),
                                      IM_COL32(0, 0, 0, 220), hoverLabel.c_str());
                    ImU32 hoverColor = IM_COL32(255, 215, 0, 255);
                    if (meta) {
                        switch (meta->faction) {
                            case ZoneFaction::Alliance: hoverColor = IM_COL32(100, 160, 255, 255); break;
                            case ZoneFaction::Horde:    hoverColor = IM_COL32(255, 80, 80, 255); break;
                            default: break;
                        }
                    }
                    drawList->AddText(ImVec2(hx, hy), hoverColor, hoverLabel.c_str());
                }
            }
        }

        // Cosmic view: title + clickable landmass regions
        if (vl == ViewLevel::COSMIC) {
            ImGui::SetCursorPos(ImVec2(8.0f, contentLocalY + 8.0f));
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.15f, 0.15f, 0.15f, 0.8f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.3f, 0.3f, 0.1f, 0.9f));
            ImGui::PushStyleColor(ImGuiCol_Text, ui::colors::kBrightGold);
            if (ImGui::Button("< Azeroth")) {
                switchToWorldView();
            }
            ImGui::PopStyleColor(3);

            ImVec2 titleSz = ImGui::CalcTextSize("Cosmic");
            float titleX = imgMin.x + (displayW - titleSz.x) * 0.5f;
            float titleY = imgMin.y + 8.0f;
            drawList->AddText(ImVec2(titleX + 1.0f, titleY + 1.0f),
                              IM_COL32(0, 0, 0, 220), "Cosmic");
            drawList->AddText(ImVec2(titleX, titleY),
                              IM_COL32(255, 215, 0, 255), "Cosmic");

            ImVec2 mp2 = ImGui::GetMousePos();
            auto& io = ImGui::GetIO();

            for (const auto& entry : data.cosmicMaps()) {
                float rx0 = imgMin.x + entry.uvLeft * displayW;
                float ry0 = imgMin.y + entry.uvTop * displayH;
                float rx1 = imgMin.x + entry.uvRight * displayW;
                float ry1 = imgMin.y + entry.uvBottom * displayH;

                bool hovered = (mp2.x >= rx0 && mp2.x <= rx1 &&
                                mp2.y >= ry0 && mp2.y <= ry1);

                if (hovered) {
                    // Cosmic highlight files: cosmic-{label}-highlight.blp
                    std::string cosmicLabel = entry.label;
                    std::transform(cosmicLabel.begin(), cosmicLabel.end(), cosmicLabel.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    std::string cosmicKey = "cosmic-" + cosmicLabel;
                    std::string cosmicPath = "Interface\\WorldMap\\Cosmic\\cosmic-" + cosmicLabel + "-highlight.blp";

                    // ─── Cosmic Highlight Rendering Logic ───────────────────
                    //
                    // SOURCE TEXTURES:
                    //   cosmic-azeroth-highlight.blp  → 512×512 px (DXT3, has alpha)
                    //   cosmic-outland-highlight.blp  → 512×512 px (DXT3, has alpha)
                    //   The glow is baked into the alpha channel:
                    //     - Azeroth highlight: glow sits in the RIGHT-CENTER of the texture
                    //     - Outland highlight: glow sits in the LEFT-CENTER of the texture
                    //
                    // DISPLAY AREA:
                    //   The map on screen is displayW × displayH pixels.
                    //   displayW/displayH ≈ 1002/668 ≈ 1.5:1 (wider than tall).
                    //   imgMin = top-left corner,  imgMax = bottom-right corner.
                    //
                    // THE PROBLEM:
                    //   512×512 is square, but the display area is 1.5× wider than tall.
                    //   If we stretch the texture to fill the full display area
                    //   (imgMin → imgMax), the circular glow becomes an ellipse
                    //   (horizontally stretched ~50%).
                    //   If we render it as a square (side = displayH), it has the
                    //   correct aspect but only covers 2/3 of the map width.
                    //
                    // CURRENT APPROACH:
                    //   Render as a square (side = displayH), anchored:
                    //     Azeroth → flush to the RIGHT edge of the map (glow lands bottom-right)
                    //     Outland → flush to the LEFT edge of the map  (glow lands top-left)
                    //   This preserves the 1:1 aspect ratio of the glow shape.
                    //
                    // TO ADJUST:
                    //   • Make glow wider:  increase hlW (e.g. displayH * 1.2f)
                    //   • Make glow taller: increase hlH (e.g. displayH * 1.1f)
                    //   • Full stretch (like WoW original): hlW = displayW, hlH = displayH
                    //   • Shift glow position: adjust hlX offset
                    //
                    // Render highlight as a square (side = displayH) to preserve
                    // the 1:1 aspect of the 512×512 glow textures at any resolution.
                    float hlW = displayH;
                    float hlH = displayH;
                    float hlX, hlY;
                    if (cosmicLabel == "azeroth") {
                        hlX = imgMax.x - hlW;   // flush right (glow sits in right-center of texture)
                        hlY = imgMin.y;          // flush top
                    } else {
                        hlX = imgMin.x;          // flush left (glow sits in left-center of texture)
                        hlY = imgMin.y;          // flush top
                    }

                    // The glow the game ships is the highlight. A box drawn
                    // over it as well is a second, squarer highlight that the
                    // art already disagrees with - and it was drawn whether or
                    // not the glow loaded, so the one thing on screen that was
                    // not aligned to the globe was always there.
                    ImTextureID hlTex = zoneHighlightLayer
                        ? zoneHighlightLayer->getHighlightTexture(cosmicKey, cosmicPath)
                        : ImTextureID(0);
                    if (hlTex) {
                        drawList->AddImage(hlTex,
                            ImVec2(hlX, hlY),
                            ImVec2(hlX + hlW, hlY + hlH),
                            ImVec2(0, 0), ImVec2(1, 1),
                            IM_COL32(255, 255, 255, 180));
                    } else {
                        // Nothing shipped to draw, so the region says where it
                        // is the only way left.
                        drawList->AddRectFilled(ImVec2(rx0, ry0), ImVec2(rx1, ry1),
                                                IM_COL32(255, 215, 0, 25));
                        drawList->AddRect(ImVec2(rx0, ry0), ImVec2(rx1, ry1),
                                          IM_COL32(255, 215, 0, 100), 0, 0, 1.5f);
                    }

                    ImFont* font = ImGui::GetFont();
                    ImVec2 labelSz = font->CalcTextSizeA(ImGui::GetFontSize(), FLT_MAX, 0.0f,
                                                          entry.label.c_str());
                    float lx = (rx0 + rx1 - labelSz.x) * 0.5f;
                    float ly = ry0 - labelSz.y - 4.0f;
                    if (ly < imgMin.y) ly = ry0 + 4.0f;
                    drawList->AddText(ImVec2(lx + 1.0f, ly + 1.0f),
                                      IM_COL32(0, 0, 0, 200), entry.label.c_str());
                    drawList->AddText(ImVec2(lx, ly),
                                      IM_COL32(255, 230, 100, 255), entry.label.c_str());

                    if (io.MouseClicked[0]) {
                        if (entry.label == "Outland") {
                            switchToMap("Expansion01");
                        } else {
                            viewState.enterWorldView();
                            int wIdx = data.worldIdx();
                            if (wIdx >= 0) {
                                compositor.loadZoneTextures(wIdx, data.zones(), mapName);
                                compositor.invalidateComposite();
                                compositor.requestComposite(wIdx);
                                viewState.setCurrentZoneIdx(wIdx);
                            }
                        }
                        break;
                    }
                }
            }
        }

        // Help text
        const char* helpText;
        if (vl == ViewLevel::ZONE)
            helpText = "Right-click to zoom out | M or Escape to close";
        else if (vl == ViewLevel::COSMIC)
            helpText = "Scroll in or click to zoom in | M or Escape to close";
        else if (vl == ViewLevel::WORLD && viewState.cosmicEnabled())
            helpText = "Click a continent | Right-click for Cosmic view | M or Escape to close";
        else if (vl == ViewLevel::WORLD)
            helpText = "Click a continent | M or Escape to close";
        else
            helpText = "Click zone to open | Right-click to zoom out | M or Escape to close";

        ImVec2 textSize = ImGui::CalcTextSize(helpText);
        float textX = imgMin.x + (displayW - textSize.x) / 2.0f;
        float textY = imgMax.y - textSize.y - 4.0f;
        ImGui::SetCursorScreenPos(ImVec2(textX, textY));
        ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 0.8f), "%s", helpText);
    }
    ImGui::End();

    if (!windowOpen) {
        closeMap();
    }

    ImGui::PopStyleVar(3);  // WindowPadding + ItemSpacing + WindowBorderSize
}

// ── Navigating by name ─────────────────────────────────────────────────────

const std::vector<MapContinent>& WorldMapFacade::Impl::continents() {
    static const std::vector<MapContinent> kNone;
    return assetManager ? data.continents(*assetManager) : kNone;
}

/// The loaded map's row of a WorldMapArea, or -1.
int WorldMapFacade::Impl::indexOfArea(uint32_t wmaId) const {
    const auto& zones = data.zones();
    for (size_t i = 0; i < zones.size(); ++i)
        if (zones[i].wmaID == wmaId) return static_cast<int>(i);
    return -1;
}

std::vector<std::string> WorldMapFacade::continentNames() const {
    std::vector<std::string> out;
    for (const MapContinent& c : impl_->continents()) out.push_back(c.name);
    return out;
}

std::vector<std::string> WorldMapFacade::zoneNames(int continentIndex) const {
    std::vector<std::string> out;
    const auto& list = impl_->continents();
    if (continentIndex < 1 || continentIndex > static_cast<int>(list.size())) return out;
    for (const auto& zone : list[static_cast<size_t>(continentIndex) - 1].zones) out.push_back(zone.name);
    return out;
}

bool WorldMapFacade::showMap(int continentIndex, int zoneIndex) {
    auto& d = *impl_;
    if (continentIndex < 0) {
        d.showCosmicView();
        return true;
    }
    if (continentIndex == 0) {
        d.showWorldView();
        return true;
    }
    const auto& list = d.continents();
    if (continentIndex > static_cast<int>(list.size())) return false;
    const MapContinent& continent = list[static_cast<size_t>(continentIndex) - 1];
    int contIdx = d.indexOfArea(continent.wmaId);
    if (contIdx < 0) {
        // Another map's: only the shown map's rows are loaded.
        const char* folder = mapIdToFolder(continent.mapId);
        if (!*folder) return false;
        d.switchToMap(folder);
        contIdx = d.indexOfArea(continent.wmaId);
        if (contIdx < 0) return false;
    }
    d.userMapOverride = true;
    d.viewState.setContinentIdx(contIdx);
    // No such zone is the continent.
    const bool named = zoneIndex >= 1 && zoneIndex <= static_cast<int>(continent.zones.size());
    const int zone = named ? d.indexOfArea(continent.zones[static_cast<size_t>(zoneIndex) - 1].wmaId) : -1;
    if (zone >= 0) d.showIndex(zone, ViewLevel::ZONE);
    else d.showIndex(contIdx, ViewLevel::CONTINENT);
    return true;
}

int WorldMapFacade::currentContinentIndex() const {
    const auto& zones = impl_->data.zones();
    const int contIdx = impl_->viewState.continentIdx();
    std::optional<uint32_t> mapId;
    if (contIdx >= 0 && contIdx < static_cast<int>(zones.size())) mapId = zones[static_cast<size_t>(contIdx)].mapID;
    return shownContinent(impl_->viewState.currentLevel(), mapId, impl_->continents());
}

int WorldMapFacade::currentZoneIndex() const {
    const auto& zones = impl_->data.zones();
    const int idx = impl_->viewState.currentZoneIdx();
    const int continent = currentContinentIndex();
    if (impl_->viewState.currentLevel() != ViewLevel::ZONE || continent < 1 || idx < 0 ||
        idx >= static_cast<int>(zones.size()))
        return 0;
    const auto& rows = impl_->continents()[static_cast<size_t>(continent) - 1].zones;
    for (size_t i = 0; i < rows.size(); ++i)
        if (rows[i].wmaId == zones[static_cast<size_t>(idx)].wmaID) return static_cast<int>(i) + 1;
    return 0;
}

bool WorldMapFacade::takeViewChanged() {
    const bool was = impl_->viewChanged;
    impl_->viewChanged = false;
    return was;
}

void WorldMapFacade::showPlayerZone() {
    impl_->userMapOverride = false;
    impl_->recenterOnPlayer = true;
}

void WorldMapFacade::syncToPlayer(const glm::vec3& playerRenderPos) {
    auto& d = *impl_;
    if (!d.initialized || !d.assetManager || d.taxiMode) return;
    d.userMapOverride = false;
    d.recenterOnPlayer = false;
    // Not opened by this: one of the client's own still opens on the player
    // when it is shown, wherever they have gone by then.
    d.recenter(playerRenderPos);
    d.placed = true;
}

uint32_t WorldMapFacade::currentWorldMapAreaId() const {
    // The WorldMapArea row shown: a zone's, or with no zone the continent's own
    // row; zero with no continent (world, cosmic).
    if (impl_->viewState.currentLevel() == ViewLevel::CONTINENT) {
        const int continent = currentContinentIndex();
        const auto& list = impl_->continents();
        if (continent < 1 || continent > static_cast<int>(list.size())) return 0;
        return list[static_cast<size_t>(continent) - 1].wmaId;
    }
    if (impl_->viewState.currentLevel() != ViewLevel::ZONE) return 0;
    const int idx = impl_->viewState.currentZoneIdx();
    const auto& zones = impl_->data.zones();
    if (idx < 0 || idx >= static_cast<int>(zones.size())) return 0;
    if (zones[static_cast<size_t>(idx)].areaID == 0) return 0;
    return zones[static_cast<size_t>(idx)].wmaID;
}

bool WorldMapFacade::showWorldMapArea(uint32_t worldMapAreaId) {
    if (worldMapAreaId == 0) return false;
    // A continent or a zone of one, whichever map is shown.
    const auto& list = impl_->continents();
    for (size_t c = 0; c < list.size(); ++c) {
        if (list[c].wmaId == worldMapAreaId) return showMap(static_cast<int>(c) + 1, 0);
        for (size_t z = 0; z < list[c].zones.size(); ++z)
            if (list[c].zones[z].wmaId == worldMapAreaId)
                return showMap(static_cast<int>(c) + 1, static_cast<int>(z) + 1);
    }
    const auto& zones = impl_->data.zones();
    for (size_t i = 0; i < zones.size(); ++i) {
        if (zones[i].wmaID != worldMapAreaId) continue;
        // A continent is a zone with no area of its own, and entering one as
        // if it were a zone would show its overview at zone level.
        if (zones[i].areaID == 0) {
            impl_->viewState.setContinentIdx(static_cast<int>(i));
            impl_->showIndex(static_cast<int>(i), ViewLevel::CONTINENT);
        } else {
            impl_->showIndex(static_cast<int>(i), ViewLevel::ZONE);
        }
        impl_->userMapOverride = true;
        return true;
    }
    return false;
}

bool WorldMapFacade::showAreaZone(uint32_t areaTableId) {
    if (areaTableId == 0) return false;
    auto& d = *impl_;
    for (size_t i = 0; i < d.data.zones().size(); ++i) {
        if (d.data.zones()[i].areaID != areaTableId) continue;
        // What clicking the zone does, art and all: moving the view alone
        // leaves the last zone's picture on screen under the new zone's pins.
        d.showIndex(static_cast<int>(i), ViewLevel::ZONE);
        d.userMapOverride = true;
        return true;
    }
    return false;
}

int WorldMapFacade::dungeonLevelCount() {
    const auto& zones = impl_->data.zones();
    const Zone* area = shownAreaRow(zones, impl_->viewState.currentLevel(),
                                    impl_->viewState.continentIdx(),
                                    impl_->viewState.currentZoneIdx());
    if (!area) return 0;
    // A zone of a continent, or the continent, is a map of floors only where its row
    // names one, as Dalaran's does: the floor rows of its map are another place's.
    if (area->defaultDungeonFloorRowId < 1 && isContinentArea(impl_->continents(), area->wmaID)) return 0;

    // The distinct floor numbers of every floor row on the area's map, which is
    // the bitmask the client builds - two rows can describe one floor, as both
    // Argent Coliseum maps do.
    std::vector<uint32_t> floors;
    for (const auto& f : area->dungeonFloors) {
        if (f.floorIndex != 0 &&
            std::find(floors.begin(), floors.end(), f.floorIndex) == floors.end()) {
            floors.push_back(f.floorIndex);
        }
    }
    // The areas whose default floor is -1 answer one level more than they have
    // rows, and that level is "no floor" - the level the client hands as zero
    // and stores as -1.
    if (area->defaultDungeonFloorRowId == -1) floors.push_back(0);
    return static_cast<int>(floors.size());
}

int WorldMapFacade::currentDungeonLevel() {
    const auto& zones = impl_->data.zones();
    const Zone* area = shownAreaRow(zones, impl_->viewState.currentLevel(),
                                    impl_->viewState.continentIdx(),
                                    impl_->viewState.currentZoneIdx());
    if (!area) return 0;
    if (area->defaultDungeonFloorRowId < 1 && isContinentArea(impl_->continents(), area->wmaID)) return 0;

    if (impl_->dungeonLevelAreaId != area->wmaID) {
        impl_->dungeonLevelAreaId = area->wmaID;
        impl_->dungeonLevelRowId = area->defaultDungeonFloorRowId;
    }
    const int surface = area->defaultDungeonFloorRowId == -1 ? 1 : 0;
    if (impl_->dungeonLevelRowId <= 0) return surface;   // none selected
    for (const auto& f : area->dungeonFloors) {
        if (static_cast<int32_t>(f.rowId) == impl_->dungeonLevelRowId)
            return static_cast<int>(f.floorIndex) + surface;
    }
    return surface;
}

bool WorldMapFacade::selectDungeonLevel(int level) {
    const auto& zones = impl_->data.zones();
    const Zone* area = shownAreaRow(zones, impl_->viewState.currentLevel(),
                                    impl_->viewState.continentIdx(),
                                    impl_->viewState.currentZoneIdx());
    if (!area) return false;

    // The shift goes the other way here, the same one the client makes on its
    // way in: level one of an area with a surface level is no floor at all.
    const int surface = area->defaultDungeonFloorRowId == -1 ? 1 : 0;
    const int floor = level - surface;
    if (floor < 0 || (surface == 0 && floor == 0)) return false;

    // Keep the current selection in place across a level-0 pick on an area that
    // has not been looked at yet, so the reset below starts from where it was.
    if (impl_->dungeonLevelAreaId != area->wmaID) {
        impl_->dungeonLevelAreaId = area->wmaID;
        impl_->dungeonLevelRowId = area->defaultDungeonFloorRowId;
    }
    if (floor == 0) {
        impl_->dungeonLevelRowId = -1;
        return true;
    }
    // The floor has to be one this map actually has - the client's scan of the
    // rows walks off the end and changes nothing otherwise.
    for (const auto& f : area->dungeonFloors) {
        if (static_cast<int>(f.floorIndex) == floor) {
            impl_->dungeonLevelRowId = static_cast<int>(f.rowId);
            return true;
        }
    }
    return false;
}

bool WorldMapFacade::dungeonUsesTerrainMap() const {
    const Zone* area = shownAreaRow(impl_->data.zones(), impl_->viewState.currentLevel(),
                                    impl_->viewState.continentIdx(),
                                    impl_->viewState.currentZoneIdx());
    return area && area->defaultDungeonFloorRowId == -1;
}

bool WorldMapFacade::canZoomOut() const {
    // Everything but the outermost view has somewhere to go. The button that
    // asks this was disabled at all times, so the only way out of a zone map
    // was the right-click the same handler also answers. But the cosmic map,
    // and a map of no continent that is in no zone.
    const ViewLevel level = impl_->viewState.currentLevel();
    if (level == ViewLevel::COSMIC) return false;
    if (level == ViewLevel::WORLD) return impl_->viewState.cosmicEnabled();
    if (level == ViewLevel::CONTINENT || impl_->viewState.continentIdx() >= 0 || impl_->dungeonLevelRowId > 0)
        return true;
    const Zone* area = shownAreaRow(impl_->data.zones(), level, impl_->viewState.continentIdx(),
                                    impl_->viewState.currentZoneIdx());
    return area && (area->defaultDungeonFloorRowId == -1 || area->parentWorldMapID != 0);
}

} // namespace world_map
} // namespace rendering
} // namespace wowee
