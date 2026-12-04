#pragma once

#include "rendering/model_claims.hpp"
#include "rendering/memory_report.hpp"
#include "rendering/collision_facets.hpp"

#include "core/coordinates.hpp"
#include "core/work_batch.hpp"
#include "rendering/terrain_stream_set.hpp"
#include "pipeline/adt_loader.hpp"
#include "pipeline/terrain_mesh.hpp"
#include "pipeline/m2_loader.hpp"
#include "pipeline/wmo_loader.hpp"
#include "pipeline/blp_loader.hpp"
#include "pipeline/detail_doodad_placement.hpp"
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <optional>
#include <thread>
#include <mutex>
#include <atomic>
#include <queue>
#include <list>
#include <vector>
#include <condition_variable>
#include <deque>
#include <glm/glm.hpp>
#include <array>
#include <functional>

namespace wowee {

namespace pipeline { class AssetManager; }
namespace rendering { class TerrainRenderer; class Camera; class WaterRenderer; class M2Renderer; class WMORenderer; }

namespace rendering {

/**
 * Terrain tile coordinates
 */
struct TileCoord {
    int x;
    int y;

    bool operator==(const TileCoord& other) const {
        return x == other.x && y == other.y;
    }

    struct Hash {
        size_t operator()(const TileCoord& coord) const {
            return std::hash<int>()(coord.x) ^ (std::hash<int>()(coord.y) << 1);
        }
    };
};

/**
 * Loaded terrain tile data
 */
/// One chunk's ground clutter, placed as the client places it (0x007d3390)
/// and instanced only while the chunk is within groundEffectDist - the client
/// builds a chunk's detail doodads when it comes in range (0x007d3fe0).
struct DetailChunk {
    float minX = 0.0f, minY = 0.0f, maxX = 0.0f, maxY = 0.0f;  ///< render space
    float minZ = 0.0f, maxZ = 0.0f;  ///< the chunk's heights, for its box (+0x4c)
    struct Doodad {
        uint32_t modelId = 0;
        glm::vec3 position{0.0f};
        float rotation = 0.0f;
        float scale = 1.0f;
        glm::vec4 color{1.0f};   ///< rgb MCCV doubled, a 0 in MCSH shadow
        glm::vec3 normal{0.0f, 0.0f, 1.0f};
    };
    std::vector<Doodad> doodads;
    std::vector<uint32_t> instanceIds;
    bool instanced = false;
};

struct TerrainTile {
    TileCoord coord;
    pipeline::ADTTerrain terrain;  // the chunks' meshes are made again from it when asked (generateChunk)
    bool loaded = false;

    // Tile bounds in world coordinates
    float minX, minY, maxX, maxY;

    // Instance IDs for cleanup on unload
    std::vector<uint32_t> wmoInstanceIds;
    std::vector<uint32_t> wmoUniqueIds;  // For WMO dedup cleanup on unload
    std::vector<uint32_t> m2InstanceIds;
    std::vector<uint32_t> doodadUniqueIds;  // For dedup cleanup on unload
    std::vector<DetailChunk> detailChunks;  // ground clutter, by chunk
};

/**
 * Pre-processed tile data ready for GPU upload (produced by background thread)
 */
struct PendingTile {
    TileCoord coord;
    /// The models it counts on (model_claims.hpp).
    ModelClaims::Hold models;
    pipeline::ADTTerrain terrain;
    pipeline::TerrainMesh mesh;

    // Pre-loaded M2 data
    struct M2Ready {
        uint32_t modelId;
        pipeline::M2Model model;
        std::string path;
    };
    std::vector<M2Ready> m2Models;

    // M2 instance placement data (references modelId from m2Models)
    struct M2Placement {
        uint32_t modelId;
        uint32_t uniqueId;
        glm::vec3 position;
        glm::vec3 rotation;
        float scale;
        uint16_t mddfFlags = 0;  // the MDDF record's flags
    };
    std::vector<M2Placement> m2Placements;
    /// Ground clutter by chunk, and the models it uses (kept resident).
    std::vector<DetailChunk> detailChunks;
    std::vector<uint32_t> detailModelIds;

    // Pre-loaded WMO data
    struct WMOReady {
        uint32_t modelId;
        uint32_t uniqueId;
        pipeline::WMOModel model;
        glm::vec3 position;
        glm::vec3 rotation;
        float scale = 1.0f;
        uint16_t nameSet = 0;  ///< MODF's, for WMOAreaTable
    };
    std::vector<WMOReady> wmoModels;

    // WMO doodad M2 models (M2s placed inside WMOs)
    struct WMODoodadReady {
        uint32_t modelId;
        pipeline::M2Model model;
        glm::vec3 worldPosition;   // For frustum culling
        glm::mat4 modelMatrix;     // Pre-computed world transform
        // A doodad of an interior group, lit by its MODD colour
        // (pipeline::wmo_doodad_light).
        bool interiorLit = false;
        glm::vec3 interiorAmbient{0.0f};
        glm::vec3 interiorDirect{0.0f};
        /// Its building (an index into wmoModels) and its MODD index, so the
        /// building can show it with its rooms alone (WMORenderer::addRoomDoodad).
        size_t wmoIndex = 0;
        uint32_t doodadIndex = 0;
    };
    std::vector<WMODoodadReady> wmoDoodads;

    // Pre-loaded terrain texture BLP data (loaded on background thread to avoid
    // blocking file I/O on the main thread during finalizeTile)
    std::unordered_map<std::string, pipeline::BLPImage> preloadedTextures;

    // Pre-decoded M2 model textures (decoded on background thread)
    std::unordered_map<std::string, pipeline::BLPImage> preloadedM2Textures;

    // Pre-decoded WMO textures (decoded on background thread)
    std::unordered_map<std::string, pipeline::BLPImage> preloadedWMOTextures;
    // CPU-generated normal map pixels for those WMO textures. Keeping this
    // work on terrain workers avoids multi-second main-thread backfill stalls.
    std::unordered_map<std::string, pipeline::BLPImage> preloadedWMONormalMaps;
};

/**
 * Phases for incremental tile finalization (one bounded unit of work per call)
 */
enum class FinalizationPhase {
    TERRAIN,        // Upload terrain mesh + textures + water
    M2_MODELS,      // Upload ONE M2 model per call
    M2_INSTANCES,   // Create all M2 instances (lightweight struct allocation)
    WMO_MODELS,     // Upload ONE WMO model per call
    WMO_INSTANCES,  // Create all WMO instances + load WMO liquids
    WMO_DOODADS,    // Upload ONE WMO doodad M2 per call
    WATER,          // Generate water ambient emitters
    AMBIENT,        // Commit tile
    DONE            // Fully finalized
};

/**
 * In-progress tile finalization state - tracks progress across frames
 */
struct FinalizingTile {
    std::shared_ptr<PendingTile> pending;
    FinalizationPhase phase = FinalizationPhase::TERRAIN;

    // Progress indices within current phase
    size_t m2ModelIndex     = 0;   // Next M2 model to upload
    size_t m2InstanceIndex  = 0;   // Next M2 placement to instantiate
    size_t wmoModelIndex    = 0;   // Next WMO model to upload
    size_t wmoInstanceIndex = 0;   // Next WMO placement to instantiate
    size_t wmoDoodadIndex   = 0;   // Next WMO doodad to upload
    size_t wmoLiquidGroupIndex = 0; // Next liquid group within current WMO instance

    // Incremental terrain upload state (splits TERRAIN phase across frames)
    bool terrainPreloaded = false;  // True after preloaded textures uploaded
    int terrainChunkNext = 0;       // Next chunk index to upload (0-255, row-major)
    bool terrainMeshDone = false;   // True when all chunks uploaded

    // Accumulated results (built up across phases)
    std::vector<uint32_t> m2InstanceIds;
    std::vector<uint32_t> wmoInstanceIds;
    std::vector<uint32_t> tileUniqueIds;
    std::vector<uint32_t> tileWmoUniqueIds;
    std::unordered_set<uint32_t> uploadedM2ModelIds;
    /// By index into pending->wmoModels: the instance made of it, 0 if none.
    std::vector<uint32_t> wmoInstanceByModel;
    /// Building doodads whose building had no instance (logged, V468).
    uint32_t wmoDoodadsWithoutBuilding = 0;
};

/**
 * Terrain manager for multi-tile terrain streaming
 *
 * Handles loading and unloading terrain tiles based on camera position
 */
class TerrainManager {
public:
    TerrainManager();
    ~TerrainManager();

    /**
     * Initialize terrain manager
     * @param assetManager Asset manager for loading files
     * @param terrainRenderer Terrain renderer for GPU upload
     */
    bool initialize(pipeline::AssetManager* assetManager, TerrainRenderer* terrainRenderer);

    /**
     * Update terrain streaming based on camera position
     * @param camera Current camera
     * @param deltaTime Time since last update
     */
    void update(const Camera& camera, float deltaTime);

    /**
     * Set map name
     * @param mapName Map name (e.g., "Azeroth", "Kalimdor")
     */
    void setMapName(const std::string& mapName) { this->mapName = mapName; }
    [[nodiscard]] bool isCustomZone() const { return isCustomZone_; }
    void setCustomZone(bool custom) { isCustomZone_ = custom; }


    /**
     * Enqueue a tile for async loading (returns false if previously failed).
     */
    bool enqueueTile(int x, int y);

    /**
     * Unload a tile
     * @param x Tile X coordinate
     * @param y Tile Y coordinate
     */
    void unloadTile(int x, int y);

    void stopWorkers();  // Stop worker threads without restarting (for shutdown)
    void softReset();  // Clear tile data without stopping worker threads (non-blocking)

    /**
     * Precache a set of tiles (for taxi routes, etc.)
     * @param tiles Vector of (x, y) tile coordinates to preload
     */
    void precacheTiles(const std::vector<std::pair<int, int>>& tiles);

    /**
     * Set streaming parameters
     *
     * What is loaded is the square of tiles within the load reach (yards)
     * of the stream focus, and a loaded tile is kept while it is within the
     * unload reach (terrain_stream_set.hpp): by position alone, the same
     * whichever way the camera looks. The radius setters give the reach in
     * whole tiles.
     */
    void setLoadReach(float yards) { loadReach_ = yards; }
    [[nodiscard]] float getLoadReach() const { return loadReach_; }
    void setUnloadReach(float yards) { unloadReach_ = yards; }
    void setLoadRadius(int radius) { loadReach_ = static_cast<float>(radius) * terrain_stream::kTileSize; }
    void setUnloadRadius(int radius) { unloadReach_ = static_cast<float>(radius) * terrain_stream::kTileSize; }
    /// The point streamed about: the one the camera turns about (the
    /// character, a possessed unit), so turning the camera moves nothing in
    /// or out. None, or one further from the eye than the camera can orbit
    /// (a teleport's loading screen has moved the camera, not yet the
    /// character): the camera's eye.
    void setStreamFocus(const std::optional<glm::vec3>& focus) { streamFocus_ = focus; }
    void setStreamingEnabled(bool enabled) { streamingEnabled = enabled; }
    void setUpdateInterval(float seconds) { updateInterval = seconds; }
    void setGroundClutterDensityScale(float scale) { groundClutterDensityScale_ = glm::clamp(scale, 0.0f, 1.5f); }
    [[nodiscard]] float getGroundClutterDensityScale() const { return groundClutterDensityScale_; }

    /** Density for a ground-effect id, or 0 if it grows nothing or is unknown.
     *
     * The one question grass asks of this table. Exposed rather than handing
     * out the table, so callers cannot start depending on its shape - and so
     * the grass generator can take a plain callback and stay testable without
     * a TerrainManager at all.
     */
    [[nodiscard]] uint32_t getGroundEffectDensity(uint32_t effectId) const;

    /** The detail doodads a ground effect plants, and their weights.
     *
     * Their model names are what says whether a patch of ground is meadow,
     * scrub or scree, so grass derives its whole appearance from them rather
     * than from a table of zones. Doodad ids that resolved to no model are
     * left out, along with their weights.
     */
    void getGroundEffectDoodads(uint32_t effectId, std::vector<std::string>& outModels,
                                std::vector<uint32_t>& outWeights) const;
    void setWaterRenderer(WaterRenderer* renderer) { waterRenderer = renderer; }
    void setM2Renderer(M2Renderer* renderer);
    void setWMORenderer(WMORenderer* renderer) { wmoRenderer = renderer; }

    /**
     * Get terrain height at GL coordinates
     * @param glX GL X position
     * @param glY GL Y position
     * @return Height (GL Z) if terrain loaded at that position, empty otherwise
     */
    /// The terrain's triangles in a world box, for a blob shadow
    /// (0x007a6830, 0x007a6630, 0x007a6260): each quad of a chunk the box
    /// reaches, as the four triangles fanned from its centre that the mesh
    /// draws, holes left out. World-space corners, three to a triangle.
    void gatherBlobShadowGround(const glm::vec3& boxMin, const glm::vec3& boxMax,
                                std::vector<glm::vec3>& out) const;
    /// The ground's faces for the movement sweep (0x007d8840): the same four
    /// triangles a quad, holes left out, facing up, each one the box reaches
    /// (collision_facets.hpp).
    void gatherCollisionFacets(const glm::vec3& boxMin, const glm::vec3& boxMax,
                               std::vector<collision::Facet>& out) const;
    [[nodiscard]] std::optional<float> getHeightAt(float glX, float glY) const;

    /// The floor under the world at a wire position (0x007ad700 with its
    /// second plane): the lower MFBO plane of the loaded tile there,
    /// interpolated over the triangle of its 3 x 3 grid the point is in;
    /// none where no tile is loaded or it has no MFBO.
    [[nodiscard]] std::optional<float> flightFloorAt(float wireX, float wireY) const;
    /// The ceiling of flight there (0x007ad700 with its first plane): the
    /// upper MFBO plane, as flightFloorAt reads the lower.
    [[nodiscard]] std::optional<float> flightCeilingAt(float wireX, float wireY) const;

    /// Whether a point lies in the terrain's baked shadow: the chunk's MCSH
    /// texel under it is set (0x007a06a0). False where the chunk has none.
    [[nodiscard]] bool isInBakedShadowAt(float glX, float glY) const;

    /**
     * True when the MCNK chunk containing this position is cut by terrain holes.
     * getHeightAt interpolates straight across a hole and reports a surface that
     * is not there, so anything reasoning about "below the terrain" has to know
     * the heightfield is fiction here - hole-cut chunks are how cave mouths and
     * below-ground entrances are opened up. Answered per chunk rather than per
     * quad: this only ever gates a safety net, and being coarse in the safe
     * direction beats depending on the hole bit's axis order.
     */
    [[nodiscard]] bool chunkHasHoles(float glX, float glY) const;

    /**
     * True when the single terrain quad under this position is cut away.
     * chunkHasHoles answers for a whole 33x33-yard chunk, which is far too
     * coarse to decide whether the player is standing on ground: a chunk
     * containing one cave mouth would report every yard of it as empty. This
     * is the per-quad question, matched to the quads the mesh builder skips.
     */
    [[nodiscard]] bool isHoleAt(float glX, float glY) const;

    /**
     * Whether the tile covering a world position has finished streaming in.
     *
     * getHeightAt answers nothing both for a hole, which the character should
     * fall through, and for a tile that has not arrived yet, which it should
     * not. Physics cannot tell those apart from the height alone, and on a
     * slow device the second one is what happens at every login: the character
     * enters the world before the ground does and falls until the server kills
     * it.
     */
    [[nodiscard]] bool isTileLoadedAt(float glX, float glY) const;

    /// Whether the tile covering a world position is still to come: not in,
    /// and one the map has. Nothing comes on a map of one building (streaming
    /// off) or where the map has no tile (open sea) - the client's gather
    /// finds nothing there and does not fail (0x007a5a60), and what is there
    /// falls on through.
    [[nodiscard]] bool isTileComingAt(float glX, float glY) const;

    /// The tile at (x, y) - ADT indices, as worldToTile gives them - is in,
    /// or nothing of it is coming: no ADT there (open sea), it failed, or it
    /// was never asked for. What a same-map teleport waits for behind its
    /// loading screen (WorldLoader::relocateOnLoadedMap).
    [[nodiscard]] bool isTileSettled(int x, int y);
    /// isTileSettled for the tile covering a world position.
    [[nodiscard]] bool isTileSettledAt(float glX, float glY);

    /**
     * The render-space (minX, minY, maxX, maxY) of each tile that came or went
     * since the last call, for what caches the ground (the weather's heights):
     * moved into `out`, which is cleared first. A tile that leaves takes its
     * terrain, its liquid and its doodads with it; one that arrives brings
     * them.
     */
    void takeGroundChanges(std::vector<glm::vec4>& out) {
        out.clear();
        out.swap(groundChanges_);
    }

    /**
     * The chunk under a world position, plus the offsets within it that
     * getHeightAt samples and isHoleAt reads a quad from. Shared so those two
     * cannot drift: the first copy of this search that was written by hand
     * omitted the full-scan fallback and answered "no hole" for chunks the
     * index guess missed.
     */
    const pipeline::MapChunk* findChunkAt(float glX, float glY,
                                          float& fracX, float& fracY,
                                          const TerrainTile** outTile = nullptr) const;

    /** The tones a terrain texture is painted in, cached by path.
     *
     * These textures already depict their region's own grass and foliage -
     * Elwynn's greens, Westfall's dry golds - so the grass growing out of one
     * takes its colours from it rather than from a palette of ours. Shadow
     * and highlight are luminance percentiles of the decoded base level, not
     * a mean: a mean of a grass texture is the average of its blades and the
     * earth between them, and grass wants the blades.
     *
     * Wrong answers here are a tint, not a hole, so failures return greys.
     */
    struct TerrainTextureTones {
        glm::vec3 shadow{0.35f};
        glm::vec3 highlight{0.65f};
    };
    [[nodiscard]] TerrainTextureTones getTerrainTextureTones(const std::string& texturePath);

    /** Get the precise MCNK AreaTable ID at a world position. */
    [[nodiscard]] std::optional<uint32_t> getAreaIdAt(float glX, float glY) const;


    /**
     * Get dominant terrain texture name at a GL position.
     * Returns empty if terrain is not loaded at that position.
     */
    [[nodiscard]] std::optional<std::string> getDominantTextureAt(float glX, float glY) const;

    /// The GroundEffectTexture id of the ground at a point, as the client
    /// reads a unit's terrain type (0x007a0530): the chunk's quad there, none
    /// in a hole, its layer by the chunk's 2-bit layer map, that layer's
    /// effect id. Empty where there is no chunk, a hole, or no such layer.
    [[nodiscard]] std::optional<uint32_t> getGroundEffectIdAt(float glX, float glY) const;

    /**
     * Get statistics
     */
    [[nodiscard]] int getLoadedTileCount() const { return static_cast<int>(loadedTiles.size()); }
    /// The memory it holds, by owner, for /mem.
    void memoryReport(std::vector<MemoryEntry>& out) const;
    [[nodiscard]] int getPendingTileCount() const { return static_cast<int>(pendingTiles.size()); }
    [[nodiscard]] int getReadyQueueCount() const { return static_cast<int>(readyQueue.size()); }
    /** Total unfinished tiles (worker threads + ready queue + finalizing) */
    [[nodiscard]] int getRemainingTileCount() const { return static_cast<int>(pendingTiles.size() + readyQueue.size() + finalizingTiles_.size()); }
    [[nodiscard]] TileCoord getCurrentTile() const { return currentTile; }
    /// For scripted runs (__WoweeTestStreamState): the tile streamed about,
    /// and the tiles loaded, queued or being finalized, as "x_y" lists in
    /// index order - so a log line says what the world holds this frame.
    [[nodiscard]] std::string describeStreamState();
    /// Whether tile (x, y)'s ground is in: committed to the loaded tiles.
    [[nodiscard]] bool isTileLoaded(int x, int y) const {
        return loadedTiles.count(TileCoord{.x = x, .y = y}) != 0;
    }

    /** Process one ready tile (for loading screens with per-tile progress updates) */
    /// The loading screen's: finalizes one ready tile whole; 1 if it did.
    /// `between`, when given, runs every ~100 ms of a long tile, its upload
    /// batch submitted first (T460: tiles of 1.1-2.4 s with no frame drawn).
    int processOneReadyTile(const std::function<void()>& between = {});
    /// What the workers did since the last call, for the loading screen's
    /// report: seconds spent preparing tiles (all workers together), and how
    /// often one waited because the ready queue was full - the main thread,
    /// not the workers, holding the tiles back. Read and reset.
    struct WorkerReport {
        double prepareSec = 0.0;
        long long readyFullWaits = 0;
        int workers = 0;
    };
    WorkerReport takeWorkerReport() {
        WorkerReport r;
        r.prepareSec = static_cast<double>(prepareNs_.exchange(0)) * 1e-9;
        r.readyFullWaits = readyFullWaits_.exchange(0);
        r.workers = workerCount;
        return r;
    }

    /** Process a bounded batch of ready tiles with async GPU upload (no sync wait) */
    void processReadyTiles();

    /** Unload a bounded batch of distant tiles queued by streamTiles() (no frame-spike) */
    void processPendingUnloads();

private:
    /// One MFBO plane at a wire position: the nine heights from `first`
    /// (0 the upper plane, 9 the lower).
    [[nodiscard]] std::optional<float> flightPlaneAt(float wireX, float wireY, size_t first) const;

    /**
     * Get tile coordinates from GL world position
     */
    [[nodiscard]] TileCoord worldToTile(float worldX, float worldY) const;

    /**
     * Get world bounds for a tile
     */
    void getTileBounds(const TileCoord& coord, float& minX, float& minY,
                       float& maxX, float& maxY) const;

    /**
     * Build ADT file path
     */
    [[nodiscard]] std::string getADTPath(const TileCoord& coord) const;

    /**
     * Load tiles in radius around current tile
     */
    void streamTiles();

    /**
     * Background thread: prepare tile data (CPU work only, no OpenGL)
     */
    std::shared_ptr<PendingTile> prepareTile(int x, int y);

    /**
     * Reads and parses the M2 models of a tile's WMO doodads, gathered in
     * order into pending.wmoDoodads with empty models, on this worker and
     * any idle one (runParallel). Each model is parsed once; the first
     * doodad to use it carries it, and a doodad whose model is missing or
     * invalid is dropped, as the serial loop did. `paths` names each model
     * id. Returns false if the workers are stopping.
     */
    bool prepareWmoDoodadModels(PendingTile& pending,
                                const std::unordered_map<uint32_t, std::string>& paths);

    /**
     * Runs job(0..count-1) on this thread and on any terrain worker with no
     * tile to prepare, and returns when all have finished. A job must not
     * call runParallel itself.
     */
    void runParallel(size_t count, std::function<void(size_t)> job);

    /**
     * Advance incremental finalization of a tile (one bounded unit of work).
     * Returns true when the tile is fully finalized (phase == DONE).
     */
    bool advanceFinalization(FinalizingTile& ft);

    /**
     * Background worker thread loop
     */
    void workerLoop();

    void ensureGroundEffectTablesLoaded();
    void generateGroundClutterPlacements(std::shared_ptr<PendingTile>& pending,
                                         std::unordered_set<uint32_t>& preparedModelIds);

    pipeline::AssetManager* assetManager = nullptr;
    TerrainRenderer* terrainRenderer = nullptr;
    WaterRenderer* waterRenderer = nullptr;
    M2Renderer* m2Renderer = nullptr;
    WMORenderer* wmoRenderer = nullptr;

    std::string mapName = "Azeroth";
    /// The map's WDT MPHD flag 0x4 (8-bit alpha maps), read once per map:
    /// 1 or 0, -1 with no WDT. See MapChunk::bigAlpha.
    int8_t mapBigAlpha();
    std::mutex mapBigAlphaMutex_;
    std::string mapBigAlphaFor_;
    int8_t mapBigAlpha_ = -1;

    // Loaded tiles (keyed by coordinate)
    std::unordered_map<TileCoord, std::unique_ptr<TerrainTile>, TileCoord::Hash> loadedTiles;

    // Tiles come or gone since takeGroundChanges, render space; held to a
    // bound when nobody takes them.
    std::vector<glm::vec4> groundChanges_;
    void noteGroundChange(float minX, float minY, float maxX, float maxY) {
        if (groundChanges_.size() >= 256) {
            groundChanges_.assign(1, glm::vec4(-1e9f, -1e9f, 1e9f, 1e9f));
            return;
        }
        groundChanges_.emplace_back(minX, minY, maxX, maxY);
    }

    // Tiles that failed to load (don't retry)
    std::unordered_map<TileCoord, bool, TileCoord::Hash> failedTiles;

    // Current tile (where the stream focus is)
    TileCoord currentTile = {.x = -1, .y = -1};
    // The load square the last stream pass was made for; a new one (the
    // focus moved far enough for a tile to enter it) streams again.
    terrain_stream::TileRect lastLoadRect_{};
    bool haveLoadRect_ = false;
    // Where streaming is centred (render x, y) and the square kept loaded.
    glm::vec2 streamCentre_{0.0f};
    bool haveStreamCentre_ = false;
    std::optional<glm::vec3> streamFocus_;
    /// Whether a loaded or arriving tile is still within the unload reach.
    [[nodiscard]] bool withinKeepReach(const TileCoord& coord) const;

    // Streaming parameters
    bool streamingEnabled = true;
    // Yards about the focus loaded, and kept (terrain_stream::loadReach for
    // the far clip, set by the renderer; six and nine tiles until it is).
    float loadReach_ = 6.0f * terrain_stream::kTileSize;
    float unloadReach_ = 9.0f * terrain_stream::kTileSize;
    float updateInterval = 0.033f;  // Check streaming every 33ms (~30 fps)
    float timeSinceLastUpdate = 0.0f;
    float proactiveStreamTimer_ = 0.0f;
    bool isCustomZone_ = false;

    // Collision data for custom zones (loaded from WOC files)
    struct CollisionData {
        struct Triangle { glm::vec3 v0, v1, v2; uint8_t flags; };
        std::vector<Triangle> triangles;
        glm::vec3 boundsMin{1e30f}, boundsMax{-1e30f};
        bool loaded = false;
    };
    std::unordered_map<uint64_t, CollisionData> collisionTiles_;
    [[nodiscard]] uint64_t tileKey(int x, int y) const { return (static_cast<uint64_t>(x) << 32) | static_cast<uint32_t>(y); }

    // Tile size constants (WoW ADT specifications)
    // A tile (ADT) = 16x16 chunks = 533.33 units across
    // A chunk = 8x8 vertex quads = 33.33 units across
    static constexpr float TILE_SIZE = core::coords::TILE_SIZE;
    static constexpr float CHUNK_SIZE = 33.33333f;          // One chunk = 33.33 units

    // Background loading worker pool
    std::vector<std::thread> workerThreads;
    int workerCount = 0;
    // THREAD-SAFE: guards loadQueue, readyQueue, and pendingTiles.
    // Workers wait on queueCV; main thread signals when new tiles are enqueued
    // or when readyQueue drains below terrain_stream::kReadyTiles.
    std::mutex queueMutex;
    std::condition_variable queueCV;
    std::deque<TileCoord> loadQueue;              // THREAD-SAFE: protected by queueMutex
    // Where the workers read from next (terrain_stream::nextToRead): the
    // stream focus and, while travelling, the way it goes. Protected by
    // queueMutex; set by the main thread each update.
    glm::vec2 readCentre_{0.0f};
    glm::vec2 readHeading_{0.0f};
    bool haveReadCentre_ = false;
    // Main thread: where the heading was last measured from.
    glm::vec2 headingFrom_{0.0f};
    bool haveHeadingFrom_ = false;
    glm::vec2 heading_{0.0f};
    std::queue<std::shared_ptr<PendingTile>> readyQueue; // THREAD-SAFE: protected by queueMutex
    // Jobs a worker preparing a tile has opened to the others (runParallel).
    // A worker with no tile to take helps with the front one. Protected by
    // queueMutex.
    std::deque<std::shared_ptr<core::WorkBatch>> helpBatches_;
    // Few prepared tiles wait in readyQueue (terrain_stream::mayPrepare): each
    // can hold 100-500 MB of decoded textures in RAM. Workers wait when it is
    // full, letting the main thread finalize (GPU-upload + free) before more
    // tiles are prepared.
    /// The next tile read into finalizingTiles_, where none is there
    /// (terrain_stream::takesReady); `keepReach` drops those the player has
    /// left behind. Wakes the workers where it made room.
    void takeReadyTile(bool keepReach);
    std::atomic<long long> prepareNs_{0};      // takeWorkerReport
    std::atomic<long long> readyFullWaits_{0};

    // In-RAM tile cache (LRU) to avoid re-reading from disk
    struct CachedTile {
        std::shared_ptr<PendingTile> tile;
        size_t bytes = 0;
        std::list<TileCoord>::iterator lruIt;
    };
    // THREAD-SAFE: protected by tileCacheMutex_.
    std::unordered_map<TileCoord, CachedTile, TileCoord::Hash> tileCache_;
    std::list<TileCoord> tileCacheLru_;
    size_t tileCacheBudgetBytes_ = 8ull * 1024 * 1024 * 1024; // Dynamic, set at init based on RAM
    std::mutex tileCacheMutex_;

    std::shared_ptr<PendingTile> getCachedTile(const TileCoord& coord);
    void logMissingAdtOnce(const std::string& adtPath);
    std::atomic<bool> workerRunning{false};

    // Track tiles currently queued or being processed to avoid duplicates
    std::unordered_map<TileCoord, bool, TileCoord::Hash> pendingTiles; // THREAD-SAFE: protected by queueMutex
    // Tiles a worker has taken and not yet handed to readyQueue. Protected by queueMutex.
    int preparingTiles_ = 0;
    // Whether the workers are waiting on memory, so the wait is reported once
    // per episode rather than once per retry. Protected by queueMutex.
    bool memoryWaitReported_ = false;
    std::unordered_set<std::string> missingAdtWarnings_; // THREAD-SAFE: protected by missingAdtWarningsMutex_
    std::mutex missingAdtWarningsMutex_;

    // Thread-safe set of M2 model IDs already uploaded to GPU
    // (checked by workers to skip redundant file I/O + parsing)
    std::shared_ptr<ModelClaims> modelClaims_ = std::make_shared<ModelClaims>();

    // Cross-tile dedup for WMO doodad preparation on background workers
    // (prevents re-parsing thousands of doodads when same WMO spans multiple tiles)
    std::unordered_set<uint32_t> preparedWmoUniqueIds_;
    std::mutex preparedWmoUniqueIdsMutex_;

    // MAIN-THREAD-ONLY: tiles beyond unloadRadius, queued by streamTiles() and drained a
    // time-budgeted batch at a time by processPendingUnloads() each frame. Unloading them
    // all synchronously in one call (e.g. ~100 tiles right after a taxi landing snaps the
    // radius down) caused multi-second main-thread stalls - live-confirmed via "SLOW
    // terrainManager->update: 1943.71ms" immediately after "Unloaded 103 distant tiles" in
    // a real flight-landing log.
    //
    // This was originally a fixed per-frame *count* cap (8 tiles/frame) rather than a time
    // budget. That prevented the single-frame catastrophic stall but doesn't scale with
    // actual frame cost: streamTiles() discovers newly-out-of-range tiles at a roughly
    // constant real-world rate during a long, fast (taxi) flight, but a count-based drain
    // processes fewer tiles per *second* whenever frame rate drops for any reason - and once
    // the backlog (and therefore loadedTiles_/streamTiles()'s own per-call scan cost) starts
    // growing, frame rate drops further, which throttles the count-based drain further still.
    // Live-reproduced: a long cross-continent taxi flight (the first sustained-large-radius
    // tile churn any test had done) snowballed from ~50ms terrain-update frames early on to
    // 600ms+ later in the same flight. A time budget (matching processReadyTiles()/
    // advanceFinalization()'s existing pattern) scales unload throughput with whatever time
    // is actually available each frame instead of a fixed count, so it can't fall behind
    // real-world churn the way the count cap could.
    std::deque<TileCoord> pendingUnloadQueue_;

    // MAIN-THREAD-ONLY: checked and modified in processReadyTiles() and unloadDistantTiles(),
    // both of which run exclusively on the main thread.
    std::unordered_set<uint32_t> placedDoodadIds;

    // MAIN-THREAD-ONLY: same contract as placedDoodadIds.
    std::unordered_set<uint32_t> placedWmoIds;
    /// The instance made for each placed unique id (wmo_portal_walk::doodadBuilding).
    std::unordered_map<uint32_t, uint32_t> placedWmoInstances_;

    // Tiles currently being incrementally finalized across frames
    std::deque<FinalizingTile> finalizingTiles_;

    using GroundEffectEntry = pipeline::GroundEffectRecord;
    bool groundEffectsLoaded_ = false;
    std::unordered_map<uint32_t, GroundEffectEntry> groundEffectById_; // effectId -> config
    std::unordered_map<uint32_t, std::string> groundDoodadModelById_;  // doodadId -> model path
    std::unordered_map<uint32_t, uint32_t> groundDoodadFlagsById_;     // doodadId -> GroundEffectDoodad flags
    float groundClutterDensityScale_ = 1.0f;
    /// The model sizes 0x007b31e0 files a doodad by, by model path.
    std::mutex detailModelSizesMutex_;
    std::unordered_map<std::string, pipeline::DetailModelSize> detailModelSizes_;
    /// Instances the ground clutter of chunks in range, releases the rest.
    void updateDetailDoodads(const glm::vec3& focus);
    std::unordered_map<std::string, TerrainTextureTones> terrainTextureTones_;
};

} // namespace rendering
} // namespace wowee
