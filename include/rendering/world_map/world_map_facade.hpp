// world_map_facade.hpp - Public API for the world map system.
// Drop-in replacement for the monolithic WorldMap class (Phase 10 of refactoring plan).
// Facade pattern - hides internal complexity behind the same public interface.
#pragma once

#include "rendering/world_map/world_map_types.hpp"
#include <glm/glm.hpp>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include <memory>
#include <vulkan/vulkan.h>

struct ImDrawList;

namespace wowee {
namespace rendering {
class VkContext;
}
namespace pipeline { class AssetManager; }
namespace rendering {
namespace world_map {

class WorldMapFacade {
public:
    /// Backward-compatible alias for old WorldMap::QuestPoi usage.
    using QuestPoi = QuestPOI;

    WorldMapFacade();
    ~WorldMapFacade();

    bool initialize(VkContext* ctx, pipeline::AssetManager* am);
    void shutdown();

    /// Off-screen composite pass - call BEFORE the main render pass begins.
    void compositePass(VkCommandBuffer cmd);

    /// ImGui overlay - call INSIDE the main render pass (during ImGui frame).
    void render(const glm::vec3& playerRenderPos,
                int screenWidth, int screenHeight,
                float playerYawDeg = 0.0f);

    void setMapName(const std::string& name);
    void setServerExplorationMask(const std::vector<uint32_t>& masks, bool hasData);
    /// The zone the server says the player is in. Used in preference to working
    /// it out from map geometry, which can only guess between overlapping zones.
    void setPlayerZoneId(uint32_t zoneId);
    /// The WMO group the player stands in (MOGP's group id, 0 outdoors), which
    /// with the height picks the floor the map opens on (DungeonMapChunk).
    void setPlayerWmoId(uint32_t wmoId);
    /// The interface draws the player's arrow itself - FrameXML's
    /// PlayerArrowFrame model (CreateWorldMapArrowFrame, 0x00544750) - so
    /// the map in its frame draws none of its own.
    void setInterfaceDrawsPlayerArrow(bool drawn);
    void setPartyDots(std::vector<PartyDot> dots);
    void setTaxiNodes(std::vector<TaxiNode> nodes);
    void setQuestPois(std::vector<QuestPOI> pois);
    /// The quest areas, in the interface's frame of theirs (WorldMapBlobFrame, under the quests'
    /// buttons; with it hidden there are none).
    void drawQuestAreas(ImDrawList* drawList);
    /// WorldMapBlobFrame's textures, alphas and border width for the quest
    /// areas (see QuestPOILayer::setBlobStyle).
    void setQuestBlobStyle(const std::string& fill, uint8_t fillAlpha, const std::string& border,
                           uint8_t borderAlpha, float borderScalar);
    void setCorpsePos(bool hasCorpse, glm::vec3 renderPos);
    /// The spirit healer a release would send the player to.
    void setGraveyardPos(bool hasGraveyard, glm::vec3 renderPos);

    /// Draw the map into this rect instead of a window of its own.
    ///
    /// In pixels from the top-left. The map is an ImGui window that centres
    /// and sizes itself, which is right when this client's interface owns it
    /// and wrong when FrameXML does: there the map belongs inside the frame
    /// FrameXML drew for it, and the title bar belongs to that frame rather
    /// than to a window underneath it. Unset, nothing changes.
    void setFrameRect(float x, float y, float w, float h);
    void clearFrameRect();
    /// Whether a frame rect is set - which, when FrameXML owns the map, is how
    /// the client knows FrameXML has its map panel on screen and wants the map
    /// drawn into it.
    [[nodiscard]] bool hasFrameRect() const;

    [[nodiscard]] bool isOpen() const;
    void close();

    /// A map that is always open, in a window of its own: Escape does not
    /// close it. Escape is read from the global keyboard state, not from the
    /// window the map is in, so closing the game's panels with it would
    /// otherwise close this map too.
    void setPersistent(bool persistent);

    /// Flight-map (taxi selection) mode - opens the map locked to the player's
    /// continent with interactive flight nodes (see TaxiNodeLayer flight-map
    /// rendering). routeProvider maps a destination node id to the hop chain
    /// used to draw the route; onSelect fires with the chosen destination;
    /// onClose fires when the player dismisses the map (Escape / X).
    void openTaxiMap(std::function<std::vector<uint32_t>(uint32_t)> routeProvider,
                     std::function<void(uint32_t)> onSelect,
                     std::function<void()> onClose);
    /// Silent close (no onClose callback) - used when the game state already
    /// closed the flight master window.
    void closeTaxiMap();
    [[nodiscard]] bool isTaxiMapOpen() const;

    // ── What the interface needs to draw the same map itself ─────────
    //
    // The client keeps all of this and drew it only from here. FrameXML's
    // world map asks for the same two things through GetMapOverlayInfo and
    // GetMapLandmarkInfo, and had no way to reach them - the facade's whole
    // public surface was setters.

    /// The overlays for whatever the map is showing, in draw order. Empty at
    /// continent and cosmic level, which have no per-zone art.
    [[nodiscard]] std::vector<OverlayEntry> currentOverlays() const;

    /// The folder this map's art lives in under Interface\WorldMap, which is
    /// also what GetMapInfo answers with. Empty at continent and cosmic level,
    /// where the interface has names of its own for those.
    [[nodiscard]] std::string currentMapFolder() const;
    /// GetMapInfo's height (0x00543cd0) for the shown map: a zone's or the
    /// selected floor's rectangle, a continent's WorldMapContinent grid; 0 at
    /// Azeroth and cosmic level, which have no row.
    [[nodiscard]] uint32_t currentMapInfoHeight() const;

    /// One area POI, already projected into the [0,1] map space the interface
    /// places its pins in.
    struct Landmark {
        std::string name;
        std::string description;
        int32_t icon = 0;
        float x = 0.0f, y = 0.0f;
        /// AreaPOI's flag word, carried through so the interface can ask the
        /// one question about it that is its own: whether the pin is drawn on a
        /// battlefield's minimap too (minimap_blips.hpp, kPoiOnBattleMap).
        uint32_t flags = 0;
    };
    /// The POIs on the shown map. Only those belonging to it, and only those
    /// that project inside it.
    /// `worldState` answers a world state's value, 0 for one not set.
    [[nodiscard]] std::vector<Landmark> currentLandmarks(
        const std::function<uint32_t(uint32_t)>& worldState) const;
    /// A place, in the wire's axes, on the shown map in its [0,1] space, where
    /// it is on it (0x00544140); the points and SMSG_GOSSIP_POI's alike. With its
    /// height, only on the floor the map shows.
    [[nodiscard]] std::optional<glm::vec2> mapPointOf(uint32_t mapId, float wireX, float wireY,
                                                      std::optional<float> height = std::nullopt) const;


    /// The zone under a point on the map being shown, in [0,1] map space, or
    /// -1. Continent view only: a zone's own map has no child zones to name.
    ///
    /// The same ZMP lookup the hover highlight does, and pulled out of it so
    /// the interface can ask about a point rather than about the mouse.
    [[nodiscard]] int zoneAtMapPoint(float u, float v) const;

    /// The name of that zone, or empty.
    [[nodiscard]] std::string zoneNameAtMapPoint(float u, float v) const;
    /// UpdateMapHighlight's answer for a point (0x00545110).
    [[nodiscard]] MapHighlight mapHighlightAt(float u, float v) const;

    /// Drill into the zone under that point, as clicking it would.
    bool clickMapPoint(float u, float v);

    /// Where a world position falls on the map now showing, as 0..1 across the
    /// image. False when it is off this map, which is how the interface's own
    /// markers ask to be hidden.
    ///
    /// The inverse of zoneAtMapPoint, and the thing GetPlayerMapPosition needs:
    /// FrameXML multiplies what that answers by the map frame's width, so a
    /// world coordinate handed over unconverted puts the player arrow thousands
    /// of pixels off the parchment.
    bool mapUVForCanonical(float wowX, float wowY, float wowZ,
                           float& u, float& v) const;

    /// The same of a wire position on a map, moved first as 0x00544140 moves
    /// it (0x00543920, WorldMapTransforms): Eversong and the Ghostlands lie on
    /// map 530 and are shown under the Eastern Kingdoms (T558).
    bool mapUVForWire(uint32_t mapId, float wireX, float wireY, float& u, float& v) const;

    /// The row the quest POI icon list lays its marks out on (0x005e2eb0):
    /// the shown WorldMapArea row - its id, map and left/right edges - or,
    /// for a map with floors, the DungeonMap floor. Not valid at world or
    /// cosmic level, where the client has no such row.
    struct PoiFrame {
        bool valid = false;
        bool zoneLevel = false;     ///< a zone or a floor rather than a continent
        bool dungeon = false;
        uint32_t worldMapAreaId = 0;
        uint32_t mapId = 0;
        uint32_t dungeonFloor = 0;
        float locLeft = 0.0f;
        float locRight = 0.0f;
    };
    [[nodiscard]] PoiFrame currentPoiFrame() const;

    /// Step out one level: zone to continent, continent to world.
    void zoomOutOneLevel();

    // ── Navigating by name, the way the interface's dropdowns do ─────
    //
    // The interface offers a continent list and a zone list and sets the map
    // from a pair of indices into them. Only clicking the map itself reached
    // this before, so the two dropdowns and the zoom-out button drove nothing.

    /// The continents, in the order 3.3.5 indexes them: Kalimdor, Eastern
    /// Kingdoms, Outland, Northrend. Fixed rather than discovered, because the
    /// index is what the interface passes back and addons hard-code it.
    /// Whether the map moved itself since this was last asked, and clears it.
    ///
    /// The interface rebuilds its two dropdowns on WORLD_MAP_UPDATE, and the
    /// only move it cannot predict is the one this class makes on its own -
    /// settling on the player's zone a frame after being asked to. Polled
    /// where the frame rect is read, and answered with the event.
    [[nodiscard]] bool takeViewChanged();

    [[nodiscard]] std::vector<std::string> continentNames() const;

    /// The zones on that continent by their display names, alphabetically.
    /// One-based continent index; empty for anything else.
    [[nodiscard]] std::vector<std::string> zoneNames(int continentIndex) const;

    /// Show a continent, or one zone on it. Both indices one-based, as the
    /// interface counts; zone zero means the continent itself. Continent zero
    /// means the world.
    bool showMap(int continentIndex, int zoneIndex);

    /// What is being shown, in those same one-based indices. Zero for the
    /// world, and zero zone for a continent.
    [[nodiscard]] int currentContinentIndex() const;
    [[nodiscard]] int currentZoneIndex() const;

    /// Whether there is a level above this one to step out to.
    [[nodiscard]] bool canZoomOut() const;

    /// Show the zone the player is standing in. The interface asks for this
    /// every time the map is shown, and used to reach nothing.
    void showPlayerZone();

    /// Make the zone the player stands in the map's at once, shown or not
    /// (SetMapToCurrentZone, 0x00547170): what GetPlayerMapPosition and
    /// GetCurrentMapAreaID answer from. Takes the player's render position;
    /// the map name and zone must already be fed.
    void syncToPlayer(const glm::vec3& playerRenderPos);

    /// The WorldMapArea id of the zone being shown, or zero when the map is
    /// not showing one. This is the id the interface passes back to
    /// showWorldMapArea - not the AreaTable id, and not the physical map the
    /// terrain came from.
    [[nodiscard]] uint32_t currentWorldMapAreaId() const;

    /// Show the zone or continent with that WorldMapArea id. False if the map
    /// data has no such area.
    bool showWorldMapArea(uint32_t worldMapAreaId);

    /// Show the zone with that AreaTable id - what a quest names as its zone.
    /// False when it is not a zone of the map now loaded.
    bool showAreaZone(uint32_t areaTableId);

    // ── The floors of the map being shown ────────────────────────────
    //
    // The world map's level dropdown, its up/down arrows, the minimap's floor
    // indicator and the quest log's "open this map" all drive these three. The
    // levels are one-based, and the two areas whose default floor is the -1
    // carry a surface level above their floors: there their level one is no
    // floor at all, and every answer is one higher than the floor itself.

    /// How many levels the area being shown has, the client's
    /// GetNumDungeonMapLevels (0x00546190). Zero is what hides the dropdown.
    [[nodiscard]] int dungeonLevelCount();

    /// Which of them is showing, or zero for none - 0x00544fc0.
    [[nodiscard]] int currentDungeonLevel();

    /// Choose one, as the dropdown and the arrows do: 0x00547b80 then
    /// 0x00547a70. False when no floor row answers that level, which is also
    /// what the client does - it leaves the floor that was showing alone.
    bool selectDungeonLevel(int level);

    /// Whether the area being shown is one of the two whose floors sit below a
    /// surface level - the same -1 that adds the extra level above. The client
    /// answers DungeonUsesTerrainMap with exactly this (0x00544c40), and the
    /// dropdown counts its floor names from it.
    [[nodiscard]] bool dungeonUsesTerrainMap() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace world_map
} // namespace rendering
} // namespace wowee

// Backward-compatible alias for gradual migration
namespace wowee {
namespace rendering {
using WorldMap = world_map::WorldMapFacade;
} // namespace rendering
} // namespace wowee
