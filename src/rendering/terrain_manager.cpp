#include "rendering/terrain_manager.hpp"
#include "rendering/blob_shadow.hpp"
#include "rendering/frame_gpu_ledger.hpp"
#include "rendering/collision_facets.hpp"
#include "rendering/model_memory.hpp"
#include <new>
#include <cstdio>
#include "pipeline/detail_doodad_shade.hpp"
#include "rendering/m2_view_distance.hpp"
#include "pipeline/wmo_doodad_light.hpp"

#include <vector>

#include "pipeline/adt_alpha.hpp"
#include "pipeline/wdt_loader.hpp"
#include "pipeline/grass_profile.hpp"
#include "rendering/terrain_renderer.hpp"
#include "rendering/wmo_portal_walk.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/water_renderer.hpp"
#include "rendering/wmo_liquid_load.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/m2_model_classifier.hpp"
#include "rendering/doodad_model_plan.hpp"
#include "rendering/wmo_renderer.hpp"
#include "rendering/camera.hpp"
#include "core/background_release.hpp"
#include "core/coordinates.hpp"
#include "pipeline/wowee_terrain_loader.hpp"
#include "pipeline/wowee_model.hpp"
#include "pipeline/wowee_building.hpp"
#include "pipeline/wowee_collision.hpp"
#include "core/memory_monitor.hpp"
#include "core/thread_priority.hpp"
#include "core/profiler.hpp"
#include "core/frame_profiler.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/data_stream.hpp"
#include "pipeline/adt_loader.hpp"
#include "pipeline/m2_loader.hpp"
#include "pipeline/wmo_loader.hpp"
#include "pipeline/wmo_group_path.hpp"
#include "pipeline/terrain_mesh.hpp"
#include "core/logger.hpp"
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtx/euler_angles.hpp>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <functional>
#include <unordered_set>

#ifdef __linux__
#include <sched.h>
#include <pthread.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <array>
#include <cstring>

#endif

namespace wowee {
namespace rendering {

namespace {
/// The euler triple a placement's three degrees become, in render axes.
///
/// MDDF and MODF store the rotation identically and this was written out twice,
/// once for each; it is one function. Both are composed Z, Y, X, in
/// placement_transform.hpp.
glm::vec3 placementEuler(const float rotation[3]) {
    // Solved against Blizzard's own numbers rather than judged by eye. MODF
    // records, beside every building placement, the world-space bounding box
    // its tools computed for it - so a candidate convention can be scored by
    // whether it reproduces that box. Over the 1469 placements in 3.3.5's ADTs
    // carrying more than three degrees of pitch or roll, this triple composed
    // Z, Y, X reproduces every one of them to zero error, and the next best
    // candidate is out by a median of 4.3 yards.
    //
    // The note that stood here said the mapping was not where the error was,
    // and that a heightmap the bridges were judged against was the thing left
    // to suspect. It was the mapping. What hid it is that the signs and the
    // order are wrong together and right together: composed Z, Y, X these
    // components are positive, composed X, Y, Z the first two had to be
    // negated to keep flat ground looking right. Turning one dial at a time -
    // six orders, then the sign of each component - never reaches a pair that
    // only works as a pair, and every single-dial result looks worse than what
    // it replaced.
    //
    // That is also why a factor of four once looked like the closest thing to
    // an answer: with the order wrong, no constant can be right, and fitting
    // one to a single bridge produces a number that is wrong differently for
    // every other roll.
    constexpr float kDeg = core::coords::PI / 180.0f;
    return glm::vec3(rotation[2] * kDeg,
                     rotation[0] * kDeg,
                     (rotation[1] + 180.0f) * kDeg);
}


// Alpha map format constants live with the loader now - see
// pipeline/adt_alpha.hpp - because two copies of the decoder had grown and the
// grass terrain adapter would have made a third.
using pipeline::ALPHA_MAP_SIZE;

// Random float normalization: mask to 16-bit then divide by max value to get [0..1]

// Placement transform constants
constexpr float kInv1024  = 1.0f / 1024.0f;

int computeTerrainWorkerCount() {
    const char* raw = std::getenv("WOWEE_TERRAIN_WORKERS");
    if (raw && *raw) {
        char* end = nullptr;
        unsigned long long forced = std::strtoull(raw, &end, 10);
        if (end != raw && forced > 0) {
            return static_cast<int>(forced);
        }
    }

    unsigned hc = std::thread::hardware_concurrency();
    if (hc > 0) {
        // Keep terrain workers conservative by default. Over-subscribing loader
        // threads can starve main-thread networking/render updates on large-core CPUs.
        const unsigned reserved = (hc >= 16u) ? 4u : ((hc >= 8u) ? 2u : 1u);
        const unsigned maxDefaultWorkers = 8u;
        const unsigned targetWorkers = std::max(4u, std::min(maxDefaultWorkers, hc - reserved));
        return static_cast<int>(targetWorkers);
    }
    return 4;  // Fallback
}

using pipeline::decodeLayerAlpha;

std::string toLowerCopy(std::string v) {
    std::transform(v.begin(), v.end(), v.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return v;
}

} // namespace

TerrainManager::TerrainManager() {
}

TerrainManager::~TerrainManager() {
    stopWorkers();
}

void TerrainManager::setM2Renderer(M2Renderer* renderer) {
    m2Renderer = renderer;
    if (renderer) renderer->setModelLetGo([claims = modelClaims_](uint32_t id) { return claims->letGo(id); });
}

bool TerrainManager::initialize(pipeline::AssetManager* assets, TerrainRenderer* renderer) {
    assetManager = assets;
    terrainRenderer = renderer;
    // A resident chunk's mesh, for the ray traced scene to register again:
    // a committed tile's, made again from its kept ADT (the built mesh is
    // not kept for this alone), or one still finalizing (uploaded, not yet
    // moved into loadedTiles), whose mesh is still at hand. On the main
    // thread, as the tiles are changed.
    if (terrainRenderer) {
        terrainRenderer->setRtChunkSource([this](int tx, int ty, int cx, int cy, pipeline::ChunkMesh& out) {
            if (cx < 0 || cx >= 16 || cy < 0 || cy >= 16) return false;
            if (auto it = loadedTiles.find(TileCoord{tx, ty}); it != loadedTiles.end() && it->second) {
                out = pipeline::TerrainMeshGenerator::generateChunk(it->second->terrain, cx, cy);
                if (out.isValid()) return true;
            }
            for (const auto& ft : finalizingTiles_) {
                if (ft.pending && ft.pending->coord.x == tx && ft.pending->coord.y == ty) {
                    const auto& chunk = ft.pending->mesh.getChunk(cx, cy);
                    if (chunk.isValid()) {
                        out = chunk;
                        return true;
                    }
                }
            }
            return false;
        });
    }

    if (!assetManager) {
        LOG_ERROR("Asset manager is null");
        return false;
    }

    if (!terrainRenderer) {
        LOG_ERROR("Terrain renderer is null");
        return false;
    }

    // Set dynamic tile cache budget.
    // Keep this lower so decompressed MPQ file cache can stay very aggressive.
    auto& memMonitor = core::MemoryMonitor::getInstance();
    tileCacheBudgetBytes_ = memMonitor.getRecommendedCacheBudget() / 4;
    LOG_INFO("Terrain tile cache budget: ", tileCacheBudgetBytes_ / (1024 * 1024), " MB (dynamic)");

    // Start background worker pool (dynamic: scales with available cores)
    // Keep defaults moderate; env override can increase if streaming is bottlenecked.
    workerRunning.store(true);
    workerCount = computeTerrainWorkerCount();
    workerThreads.reserve(workerCount);
    for (int i = 0; i < workerCount; i++) {
        workerThreads.emplace_back(&TerrainManager::workerLoop, this);
    }

    LOG_INFO("Terrain manager initialized (async loading enabled)");
    LOG_INFO("  Map: ", mapName);
    LOG_INFO("  Load reach: ", loadReach_, " yd");
    LOG_INFO("  Unload reach: ", unloadReach_, " yd");
    LOG_INFO("  Workers: ", workerCount);

    return true;
}

void TerrainManager::update(const Camera& camera, float deltaTime) {
    ZoneScopedN("TerrainManager::update");
    WOWEE_PROFILE_SCOPE("terrain streaming", Cpu);
    if (!streamingEnabled || !assetManager || !terrainRenderer) {
        return;
    }

    // Phase timing: this call stalls for ~180ms when tiles arrive, and the
    // caller only sees one number. Both processReadyTiles and
    // processPendingUnloads claim to be time-budgeted internally, so knowing
    // which phase actually runs long says whether a budget is being exceeded or
    // whether the cost is in streamTiles enumerating the world.
    using clock = std::chrono::steady_clock;
    const auto tStart = clock::now();
    auto elapsedMs = [](clock::time_point a, clock::time_point b) {
        return std::chrono::duration<float, std::milli>(b - a).count();
    };
    float reconcileMs = 0.0f, readyMs = 0.0f, unloadMs = 0.0f, streamMs = 0.0f;
    // Reports the breakdown on the way out of any long call, whichever return
    // path is taken.
    struct PhaseReport {
        clock::time_point start;
        const float *reconcile, *ready, *unload, *stream;
        ~PhaseReport() {
            const float total = std::chrono::duration<float, std::milli>(
                clock::now() - start).count();
            if (total > 50.0f) {
                LOG_WARNING("SLOW terrain update ", total, "ms: reconcile=", *reconcile,
                            " readyTiles=", *ready, " unloads=", *unload,
                            " streamTiles=", *stream);
            }
        }
    } report{.start = tStart, .reconcile = &reconcileMs, .ready = &readyMs, .unload = &unloadMs, .stream = &streamMs};

    // Reconcile the "already uploaded" cache against models the renderer reaped
    // for being instanceless. Without this, a model freed after leaving an area
    // stays marked uploaded, so the next tile prep skips its load and pushes an
    // empty placeholder - doodads (e.g. Stormwind tunnel torches) then fail to
    // spawn on revisit with "M2 model has no renderable content".
    if (m2Renderer) {
        std::vector<uint32_t> reaped = m2Renderer->drainReapedModelIds();
        if (!reaped.empty()) modelClaims_->forget(reaped);
    }

    // Streamed about the focus the camera turns about, else the eye: the
    // camera's yaw and pitch move nothing in or out (terrain_stream_set.hpp).
    // A focus further from the eye than the camera can orbit is stale - a
    // teleport's loading screen moves the camera before the character - and
    // the eye is used.
    const glm::vec3 eye = camera.getPosition();
    glm::vec3 focus = eye;
    if (streamFocus_ && glm::length(glm::vec2(streamFocus_->x - eye.x, streamFocus_->y - eye.y)) <=
                            terrain_stream::kMaxEyeOffset + 10.0f) {
        focus = *streamFocus_;
    }
    streamCentre_ = glm::vec2(focus.x, focus.y);
    haveStreamCentre_ = true;
    // The way the focus goes, measured every few yards; a jump is a
    // teleport, after which there is no way yet. Only streamed (the data
    // from a server) does it change the order tiles are read in: from disk
    // it is the client's, nearest first.
    {
        const glm::vec2 at(focus.x, focus.y);
        if (!haveHeadingFrom_) {
            headingFrom_ = at;
            haveHeadingFrom_ = true;
        }
        const float moved = glm::length(at - headingFrom_);
        if (moved > terrain_stream::kHeadingJump) {
            heading_ = glm::vec2(0.0f);
            headingFrom_ = at;
        } else if (moved >= terrain_stream::kHeadingStep) {
            heading_ = (at - headingFrom_) / moved;
            headingFrom_ = at;
        }
        const bool streamed = pipeline::DataStream::instance().active();
        std::lock_guard<std::mutex> lock(queueMutex);
        readCentre_ = at;
        readHeading_ = streamed ? heading_ : glm::vec2(0.0f);
        haveReadCentre_ = true;
    }

    // Always process ready tiles each frame (GPU uploads from background thread)
    // Time-budgeted internally to prevent frame spikes.
    const auto tReconcile = clock::now();
    reconcileMs = elapsedMs(tStart, tReconcile);
    processReadyTiles();
    readyMs = elapsedMs(tReconcile, clock::now());

    // Always drain a bounded batch of pending unloads each frame - same
    // frame-spike rationale as processReadyTiles() above.
    const auto tUnloadStart = clock::now();
    processPendingUnloads();
    unloadMs = elapsedMs(tUnloadStart, clock::now());

    // The ground clutter of the chunks in range.
    updateDetailDoodads(focus);

    timeSinceLastUpdate += deltaTime;

    // Only update streaming periodically (not every frame)
    if (timeSinceLastUpdate < updateInterval) {
        return;
    }

    timeSinceLastUpdate = 0.0f;

    TileCoord newTile = worldToTile(focus.x, focus.y);

    // Check if we've moved to a different tile
    if (newTile.x != currentTile.x || newTile.y != currentTile.y) {
        LOG_DEBUG("Stream focus moved to tile [", newTile.x, ",", newTile.y, "]");
        currentTile = newTile;
    }

    // Stream when a tile comes into (or leaves) the load square.
    const terrain_stream::TileRect loadRect = terrain_stream::tilesWithin(focus.x, focus.y, loadReach_);
    if (!haveLoadRect_ || !(loadRect == lastLoadRect_)) {
        LOG_DEBUG("Streaming: focus=(", focus.x, ",", focus.y, ",", focus.z,
                 ") tile=[", newTile.x, ",", newTile.y,
                 "] loaded=", loadedTiles.size());
        const auto tStream = clock::now();
        streamTiles();
        streamMs = elapsedMs(tStream, clock::now());
        lastLoadRect_ = loadRect;
        haveLoadRect_ = true;
    } else {
        // Proactive loading: when workers are idle, periodically re-check for
        // unloaded tiles within range. Throttled to avoid hitching right after
        // world load when many tiles finalize simultaneously.
        proactiveStreamTimer_ += deltaTime;
        if (proactiveStreamTimer_ >= 2.0f) {
            proactiveStreamTimer_ = 0.0f;
            bool workersIdle;
            {
                std::lock_guard<std::mutex> lock(queueMutex);
                workersIdle = loadQueue.empty();
            }
            if (workersIdle) {
                const auto tStream = clock::now();
                streamTiles();
                streamMs = elapsedMs(tStream, clock::now());
            }
        }
    }
}

bool TerrainManager::enqueueTile(int x, int y) {
    TileCoord coord = {.x = x, .y = y};
    if (loadedTiles.find(coord) != loadedTiles.end()) {
        return true;
    }
    if (pendingTiles.find(coord) != pendingTiles.end()) {
        return true;
    }
    if (failedTiles.find(coord) != failedTiles.end()) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(queueMutex);
        loadQueue.push_back(coord);
        pendingTiles[coord] = true;
    }
    queueCV.notify_all();
    return true;
}

std::shared_ptr<PendingTile> TerrainManager::prepareTile(int x, int y) {
    TileCoord coord = {.x = x, .y = y};
    if (auto cached = getCachedTile(coord)) {
        LOG_DEBUG("Using cached tile [", x, ",", y, "]");
        return cached;
    }

    LOG_DEBUG("Preparing tile [", x, ",", y, "] (CPU work)");
    using Clock = std::chrono::steady_clock;
    const auto msSince = [](Clock::time_point t) {
        return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
    };
    const auto tStart = Clock::now();

    // Early-exit check - worker should bail fast during shutdown
    if (!workerRunning.load()) return nullptr;

    // Try Wowee Open Terrain format first (custom zones)
    std::string wotBase = "custom_zones/" + mapName + "/" + mapName + "_" +
                          std::to_string(coord.x) + "_" + std::to_string(coord.y);
    auto terrainPtr = std::make_unique<pipeline::ADTTerrain>();
    bool loadedFromWot = false;

    if (pipeline::WoweeTerrainLoader::exists(wotBase)) {
        if (pipeline::WoweeTerrainLoader::load(wotBase, *terrainPtr)) {
            loadedFromWot = true;
            LOG_INFO("Loaded custom zone terrain: ", wotBase);
            // Load collision mesh if available
            if (pipeline::WoweeCollisionBuilder::exists(wotBase)) {
                auto woc = pipeline::WoweeCollisionBuilder::load(wotBase + ".woc");
                if (woc.isValid()) {
                    CollisionData cd;
                    cd.triangles.reserve(woc.triangles.size());
                    for (const auto& t : woc.triangles)
                        cd.triangles.push_back({.v0 = t.v0, .v1 = t.v1, .v2 = t.v2, .flags = t.flags});
                    cd.boundsMin = woc.bounds.min;
                    cd.boundsMax = woc.bounds.max;
                    cd.loaded = true;
                    collisionTiles_[tileKey(coord.x, coord.y)] = std::move(cd);
                    LOG_INFO("Loaded WOC collision: ", woc.triangles.size(), " triangles");
                }
            }
        }
    }

    // Also check output directory (editor exports here)
    if (!loadedFromWot) {
        std::string outputBase = "output/" + mapName + "/" + mapName + "_" +
                                 std::to_string(coord.x) + "_" + std::to_string(coord.y);
        if (pipeline::WoweeTerrainLoader::exists(outputBase)) {
            if (pipeline::WoweeTerrainLoader::load(outputBase, *terrainPtr)) {
                loadedFromWot = true;
                LOG_INFO("Loaded editor output terrain: ", outputBase);
                if (pipeline::WoweeCollisionBuilder::exists(outputBase)) {
                    auto woc = pipeline::WoweeCollisionBuilder::load(outputBase + ".woc");
                    if (woc.isValid()) {
                        CollisionData cd;
                        cd.triangles.reserve(woc.triangles.size());
                        for (const auto& t : woc.triangles)
                            cd.triangles.push_back({.v0 = t.v0, .v1 = t.v1, .v2 = t.v2, .flags = t.flags});
                        cd.boundsMin = woc.bounds.min;
                        cd.boundsMax = woc.bounds.max;
                        cd.loaded = true;
                        collisionTiles_[tileKey(coord.x, coord.y)] = std::move(cd);
                        LOG_INFO("Loaded WOC collision: ", woc.triangles.size(), " triangles");
                    }
                }
            }
        }
    }

    // Try WHM/WOT sidecar from the asset tree (asset_extract --emit-terrain
    // writes one alongside the ADT). This lets the runtime use the open
    // format without copying anything into custom_zones/.
    if (!loadedFromWot) {
        std::string adtPath = getADTPath(coord);
        std::string adtFsPath = assetManager->resolveFile(adtPath);
        if (!adtFsPath.empty() && adtFsPath.size() >= 4) {
            std::string sidecarBase = adtFsPath.substr(0, adtFsPath.size() - 4);
            if (pipeline::WoweeTerrainLoader::exists(sidecarBase) &&
                pipeline::WoweeTerrainLoader::load(sidecarBase, *terrainPtr)) {
                loadedFromWot = true;
                LOG_INFO("Loaded asset-tree WHM/WOT sidecar: ", sidecarBase);
                if (pipeline::WoweeCollisionBuilder::exists(sidecarBase)) {
                    auto woc = pipeline::WoweeCollisionBuilder::load(sidecarBase + ".woc");
                    if (woc.isValid()) {
                        CollisionData cd;
                        cd.triangles.reserve(woc.triangles.size());
                        for (const auto& t : woc.triangles)
                            cd.triangles.push_back({.v0 = t.v0, .v1 = t.v1, .v2 = t.v2, .flags = t.flags});
                        cd.boundsMin = woc.bounds.min;
                        cd.boundsMax = woc.bounds.max;
                        cd.loaded = true;
                        collisionTiles_[tileKey(coord.x, coord.y)] = std::move(cd);
                        LOG_INFO("Loaded sidecar WOC collision: ",
                                 woc.triangles.size(), " triangles");
                    }
                }
            }
        }
    }

    // Fall back to ADT format
    if (!loadedFromWot) {
        std::string adtPath = getADTPath(coord);
        auto adtData = assetManager->readFile(adtPath);

        if (adtData.empty()) {
            logMissingAdtOnce(adtPath);
            return nullptr;
        }

        *terrainPtr = pipeline::ADTLoader::load(adtData);
        if (!terrainPtr->isLoaded()) {
            LOG_ERROR("Failed to parse ADT terrain: ", adtPath);
            return nullptr;
        }
        // Every alpha map of the map is decoded by its WDT's flag.
        const int8_t bigAlpha = mapBigAlpha();
        for (auto& chunk : terrainPtr->chunks) chunk.bigAlpha = bigAlpha;
    }

    if (!workerRunning.load()) return nullptr;

    // WotLK split ADTs can store placements in *_obj0.adt.
    // Only needed for ADT-loaded tiles, not for WOT custom zones.
    if (!loadedFromWot) {
    std::string objPath = "World\\Maps\\" + mapName + "\\" + mapName + "_" +
                          std::to_string(coord.x) + "_" + std::to_string(coord.y) + "_obj0.adt";
    auto objData = assetManager->readFile(objPath);
    if (!objData.empty()) {
        auto objTerrain = std::make_unique<pipeline::ADTTerrain>(pipeline::ADTLoader::load(objData));
        if (objTerrain->isLoaded()) {
            const uint32_t doodadNameBase = static_cast<uint32_t>(terrainPtr->doodadNames.size());
            const uint32_t wmoNameBase = static_cast<uint32_t>(terrainPtr->wmoNames.size());

            terrainPtr->doodadNames.insert(terrainPtr->doodadNames.end(),
                                       objTerrain->doodadNames.begin(), objTerrain->doodadNames.end());
            terrainPtr->wmoNames.insert(terrainPtr->wmoNames.end(),
                                    objTerrain->wmoNames.begin(), objTerrain->wmoNames.end());

            std::unordered_set<uint32_t> existingDoodadUniqueIds;
            existingDoodadUniqueIds.reserve(terrainPtr->doodadPlacements.size());
            for (const auto& p : terrainPtr->doodadPlacements) {
                if (p.uniqueId != 0) existingDoodadUniqueIds.insert(p.uniqueId);
            }

            size_t mergedDoodads = 0;
            for (auto placement : objTerrain->doodadPlacements) {
                if (placement.nameId >= objTerrain->doodadNames.size()) continue;
                placement.nameId += doodadNameBase;
                if (placement.uniqueId != 0 && !existingDoodadUniqueIds.insert(placement.uniqueId).second) {
                    continue;
                }
                terrainPtr->doodadPlacements.push_back(placement);
                mergedDoodads++;
            }

            std::unordered_set<uint32_t> existingWmoUniqueIds;
            existingWmoUniqueIds.reserve(terrainPtr->wmoPlacements.size());
            for (const auto& p : terrainPtr->wmoPlacements) {
                if (p.uniqueId != 0) existingWmoUniqueIds.insert(p.uniqueId);
            }

            size_t mergedWmos = 0;
            for (auto placement : objTerrain->wmoPlacements) {
                if (placement.nameId >= objTerrain->wmoNames.size()) continue;
                placement.nameId += wmoNameBase;
                if (placement.uniqueId != 0 && !existingWmoUniqueIds.insert(placement.uniqueId).second) {
                    continue;
                }
                terrainPtr->wmoPlacements.push_back(placement);
                mergedWmos++;
            }

            if (mergedDoodads > 0 || mergedWmos > 0) {
                LOG_DEBUG("Merged obj0 tile [", x, ",", y, "]: +", mergedDoodads,
                          " doodads, +", mergedWmos, " WMOs");
            }
        }
    }
    } // end if (!loadedFromWot) obj0 merge

    // Set tile coordinates so mesh knows where to position this tile in world
    terrainPtr->coord.x = x;
    terrainPtr->coord.y = y;

    // The stock Azeroth ADT leaves two terrain-hole cells exposed along the
    // exterior edge of the Westfall lumbermill. The client hides the
    // mask beneath the building footprint, but our WMO floor ends just short
    // of it, producing a small textureless strip between the inn/prison camp
    // and lumber yard. Repair only this confirmed exterior seam; other ADT
    // holes remain intact for caves and below-ground WMO entrances.
    if (toLowerCopy(mapName) == "azeroth" && x == 29 && y == 51) {
        auto& lumbermillChunk = terrainPtr->chunks[15 * 16 + 14];
        if (lumbermillChunk.indexX == 14 && lumbermillChunk.indexY == 15 &&
            lumbermillChunk.holes == 0x0044) {
            lumbermillChunk.holes = 0;
            LOG_INFO("Repaired Westfall lumbermill terrain seam in tile [29,51]");
        }
    }

    // Generate mesh
    pipeline::TerrainMesh mesh = pipeline::TerrainMeshGenerator::generate(*terrainPtr);
    if (mesh.validChunkCount == 0) {
        LOG_ERROR("Failed to generate terrain mesh for tile [", x, ",", y, "]");
        return nullptr;
    }

    if (!workerRunning.load()) return nullptr;

    auto pending = std::make_shared<PendingTile>();
    pending->coord = coord;
    pending->models = ModelClaims::Hold(modelClaims_);
    pending->terrain = std::move(*terrainPtr);
    pending->mesh = std::move(mesh);

    std::unordered_set<uint32_t> preparedModelIds;
    auto ensureModelPrepared = [&](const std::string& m2Path,
                                   uint32_t modelId,
                                   int& skippedFileNotFound,
                                   int& skippedInvalid,
                                   int& skippedSkinNotFound) -> bool {
        if (preparedModelIds.find(modelId) != preparedModelIds.end()) return true;

        // Skip file I/O + parsing for models already uploaded to GPU from previous tiles
        if (pending->models.take(modelId)) {
            preparedModelIds.insert(modelId);
            return true;
        }

        // Check for WOM open format first (custom zone models)
        // Try open WOM format first via shared helper. Per-zone prefixes are
        // checked before the global fallback so a zone export overrides a
        // generic custom asset of the same name.
        {
            std::vector<std::string> extraPrefixes = {
                "output/" + mapName + "/models/",
                "custom_zones/" + mapName + "/models/",
            };
            // Asset extractor's --emit-wom writes WOM sidecars next to the
            // M2 in the asset tree (e.g. <data>/world/maps/foo/foo.wom).
            // Add the data path as a prefix so the runtime picks them up
            // without needing to copy them into custom_zones/.
            if (assetManager && !assetManager->getDataPath().empty()) {
                extraPrefixes.push_back(assetManager->getDataPath() + "/");
            }
            auto wom = pipeline::WoweeModelLoader::tryLoadByGamePath(m2Path, extraPrefixes);
            if (wom.isValid()) {
                auto m2Model = pipeline::WoweeModelLoader::toM2(wom);
                m2Model.name = m2Path;
                pending->m2Models.push_back({.modelId = modelId, .model = std::move(m2Model), .path = {}});
                preparedModelIds.insert(modelId);
                LOG_INFO("Loaded WOM model: ", m2Path, " (v", wom.version,
                         ", ", wom.batches.size(), " batches)");
                return true;
            }
        }

        std::vector<uint8_t> m2Data = assetManager->readFile(m2Path);
        if (m2Data.empty()) {
            skippedFileNotFound++;
            return false;
        }

        pipeline::M2Model m2Model = pipeline::M2Loader::load(m2Data);
        // The asset path carries foliage semantics; embedded names frequently
        // do not. Always classify ADT doodads using the path.
        m2Model.name = m2Path;
        std::string skinPath = pipeline::skinPathForM2(m2Path);
        std::vector<uint8_t> skinData = assetManager->readFileOptional(skinPath);
        if (!skinData.empty() && m2Model.version >= 264) {
            pipeline::M2Loader::loadSkin(skinData, m2Model);
        } else if (skinData.empty() && m2Model.version >= 264) {
            skippedSkinNotFound++;
        }

        if (!m2Model.hasWorldContent()) {
            skippedInvalid++;
            LOG_DEBUG("M2 model invalid (no verts/indices, no emitters): ", m2Path);
            return false;
        }

        // Pre-decode M2 model textures on background thread
        for (const auto& tex : m2Model.textures) {
            if (tex.filename.empty()) continue;
            std::string texKey = tex.filename;
            std::replace(texKey.begin(), texKey.end(), '/', '\\');
            std::transform(texKey.begin(), texKey.end(), texKey.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (pending->preloadedM2Textures.find(texKey) != pending->preloadedM2Textures.end()) continue;
            auto blp = assetManager->loadTexture(texKey, true);
            if (blp.isValid()) {
                pending->preloadedM2Textures[texKey] = std::move(blp);
            }
        }

        PendingTile::M2Ready ready;
        ready.modelId = modelId;
        ready.model = std::move(m2Model);
        ready.path = m2Path;
        pending->m2Models.push_back(std::move(ready));
        preparedModelIds.insert(modelId);
        return true;
    };

    // Pre-load M2 doodads (CPU: read files, parse models)
    const auto tGroundDone = Clock::now();
    int skippedNameId = 0, skippedFileNotFound = 0, skippedInvalid = 0, skippedSkinNotFound = 0;
    for (const auto& placement : pending->terrain.doodadPlacements) {
        if (!workerRunning.load()) return nullptr;
        if (placement.nameId >= pending->terrain.doodadNames.size()) {
            skippedNameId++;
            continue;
        }

        std::string m2Path = pending->terrain.doodadNames[placement.nameId];
        // .mdx and .mdl both mean the .m2 that shipped. This site knew only
        // .mdx, so an ADT doodad named with .mdl was looked up as ".mdl", found
        // nothing, and did not appear.
        m2Path = pipeline::modelPathToM2(m2Path);

        uint32_t modelId = static_cast<uint32_t>(std::hash<std::string>{}(m2Path));
        if (!ensureModelPrepared(m2Path, modelId, skippedFileNotFound, skippedInvalid, skippedSkinNotFound)) {
            continue;
        }

        float wowX = placement.position[0];
        float wowY = placement.position[1];
        float wowZ = placement.position[2];
        glm::vec3 glPos = core::coords::adtToWorld(wowX, wowY, wowZ);

        PendingTile::M2Placement p;
        p.modelId = modelId;
        p.uniqueId = placement.uniqueId;
        p.position = glPos;
        p.rotation = placementEuler(placement.rotation);
        p.scale = placement.scale * kInv1024;
        p.mddfFlags = placement.flags;
        pending->m2Placements.push_back(p);
    }

    if (skippedNameId > 0 || skippedFileNotFound > 0 || skippedInvalid > 0 || skippedSkinNotFound > 0) {
        LOG_DEBUG("Tile [", x, ",", y, "] doodad issues: ",
                  skippedNameId, " bad nameId, ",
                  skippedFileNotFound, " file not found, ",
                  skippedInvalid, " invalid model, ",
                  skippedSkinNotFound, " skin not found");
    }

    // Procedural ground clutter from terrain layer effectId -> GroundEffectTexture/Doodad DBCs.
    ensureGroundEffectTablesLoaded();
    generateGroundClutterPlacements(pending, preparedModelIds);

    if (!workerRunning.load()) return nullptr;

    const auto tM2Done = Clock::now();

    // Pre-load WMOs (CPU: read files, parse models and groups)
    // Each WMO doodad's model id -> its path, for prepareWmoDoodadModels.
    std::unordered_map<uint32_t, std::string> wmoDoodadPaths;
    // The textures of the WMOs this tile places, each once, in first use.
    std::vector<std::string> wmoTextureKeys;
    std::unordered_set<std::string> wmoTextureSeen;
    if (!pending->terrain.wmoPlacements.empty()) {
        for (const auto& placement : pending->terrain.wmoPlacements) {
            if (!workerRunning.load()) return nullptr;
            if (placement.nameId >= pending->terrain.wmoNames.size()) continue;

            const std::string& wmoPath = pending->terrain.wmoNames[placement.nameId];

            // Check for WOB open format first (custom zone buildings)
            bool wobLoaded = false;
            pipeline::WMOModel wmoModel;
            {
                // Per-zone overrides win over global custom_zones/ overrides.
                std::vector<std::string> extraPrefixes = {
                    "output/" + mapName + "/buildings/",
                    "custom_zones/" + mapName + "/buildings/",
                };
                // asset_extract --emit-wob writes WOB next to the WMO in
                // the asset tree; add the data path so the runtime picks
                // them up there too.
                if (assetManager && !assetManager->getDataPath().empty()) {
                    extraPrefixes.push_back(assetManager->getDataPath() + "/");
                }
                auto wob = pipeline::WoweeBuildingLoader::tryLoadByGamePath(
                    wmoPath, extraPrefixes);
                if (wob.isValid() &&
                    pipeline::WoweeBuildingLoader::toWMOModel(wob, wmoModel)) {
                    LOG_INFO("Loaded WOB building: ", wmoPath);
                    wobLoaded = true;
                }
            }

            if (!wobLoaded) {
                std::vector<uint8_t> wmoData = assetManager->readFile(wmoPath);
                if (wmoData.empty()) continue;

                wmoModel = pipeline::WMOLoader::load(wmoData);
                if (wmoModel.nGroups > 0) {
                    for (uint32_t gi = 0; gi < wmoModel.nGroups; gi++) {
                        for (const std::string& groupPath :
                             pipeline::wmoGroupCandidates(wmoPath, gi)) {
                            std::vector<uint8_t> groupData =
                                assetManager->readFile(groupPath);
                            if (groupData.empty()) continue;
                            pipeline::WMOLoader::loadGroup(groupData, wmoModel, gi);
                            break;
                        }
                    }
                }
            }

            if (!wmoModel.groups.empty()) {
                wmoModel.sourcePath = wmoPath;
                glm::vec3 pos = core::coords::adtToWorld(placement.position[0],
                                                       placement.position[1],
                                                       placement.position[2]);

                glm::vec3 rot = placementEuler(placement.rotation);

                // Pre-load WMO doodads (M2 models inside WMO)
                if (!workerRunning.load()) return nullptr;

                // Skip WMO doodads if this placement was already prepared by another tile's worker.
                // This prevents 15+ copies of Stormwind's ~6000 doodads from being parsed
                // simultaneously, which was the primary cause of OOM during world load.
                bool wmoAlreadyPrepared = false;
                if (placement.uniqueId != 0) {
                    std::lock_guard<std::mutex> lock(preparedWmoUniqueIdsMutex_);
                    wmoAlreadyPrepared = !preparedWmoUniqueIds_.insert(placement.uniqueId).second;
                }

                if (!wmoAlreadyPrepared && !wmoModel.doodadSets.empty() && !wmoModel.doodads.empty()) {
                    glm::mat4 wmoMatrix(1.0f);
                    wmoMatrix = glm::translate(wmoMatrix, pos);
                    wmoMatrix = glm::rotate(wmoMatrix, rot.z, glm::vec3(0, 0, 1));
                    wmoMatrix = glm::rotate(wmoMatrix, rot.y, glm::vec3(0, 1, 0));
                    wmoMatrix = glm::rotate(wmoMatrix, rot.x, glm::vec3(1, 0, 0));

                    // Load doodads from set 0 (global) + placement-specific set
                    std::vector<uint32_t> setsToLoad = {0};
                    if (placement.doodadSet > 0 && placement.doodadSet < wmoModel.doodadSets.size()) {
                        setsToLoad.push_back(placement.doodadSet);
                    }
                    std::unordered_set<uint32_t> loadedDoodadIndices;
                    const std::vector<uint8_t> interiorDoodads =
                        pipeline::wmo_doodad_light::interiorDoodads(wmoModel);
                    for (uint32_t setIdx : setsToLoad) {
                        const auto& doodadSet = wmoModel.doodadSets[setIdx];
                    for (uint32_t di = 0; di < doodadSet.count; di++) {
                        uint32_t doodadIdx = doodadSet.startIndex + di;
                        if (doodadIdx >= wmoModel.doodads.size()) break;
                        if (!loadedDoodadIndices.insert(doodadIdx).second) continue;

                        const auto& doodad = wmoModel.doodads[doodadIdx];
                        auto nameIt = wmoModel.doodadNames.find(doodad.nameIndex);
                        if (nameIt == wmoModel.doodadNames.end()) continue;

                        std::string m2Path = nameIt->second;
                        if (m2Path.empty()) continue;

                        m2Path = pipeline::modelPathToM2(m2Path);

                        uint32_t doodadModelId = static_cast<uint32_t>(std::hash<std::string>{}(m2Path));
                        // The model is read and parsed after the loop, with
                        // every other doodad model of the tile, in parallel
                        // (prepareWmoDoodadModels); the doodad waits here
                        // with an empty model.
                        wmoDoodadPaths.emplace(doodadModelId, m2Path);

                        // Build doodad's local transform (WoW coordinates)
                        // WMO doodads use quaternion rotation
                        glm::quat fixedRotation(doodad.rotation.w, doodad.rotation.x, doodad.rotation.y, doodad.rotation.z);

                        glm::mat4 doodadLocal(1.0f);
                        doodadLocal = glm::translate(doodadLocal, doodad.position);
                        doodadLocal *= glm::mat4_cast(fixedRotation);
                        doodadLocal = glm::scale(doodadLocal, glm::vec3(doodad.scale));

                        // Full world transform = WMO world transform * doodad local transform
                        glm::mat4 worldMatrix = wmoMatrix * doodadLocal;

                        // Extract world position for frustum culling
                        glm::vec3 worldPos = glm::vec3(worldMatrix[3]);

                        PendingTile::WMODoodadReady doodadReady;
                        doodadReady.modelId = doodadModelId;
                        doodadReady.worldPosition = worldPos;
                        doodadReady.modelMatrix = worldMatrix;
                        doodadReady.wmoIndex = pending->wmoModels.size();  // pushed after the loop
                        doodadReady.doodadIndex = doodadIdx;
                        if (doodadIdx < interiorDoodads.size() && interiorDoodads[doodadIdx]) {
                            const auto light = pipeline::wmo_doodad_light::doodadLight(doodad.color);
                            doodadReady.interiorLit = true;
                            doodadReady.interiorAmbient = light.ambient;
                            doodadReady.interiorDirect = light.direct;
                        }
                        pending->wmoDoodads.push_back(std::move(doodadReady));
                    }
                    }
                }

                // Pre-decode WMO textures on background thread - for the tile
                // that places this WMO, not every tile it reaches into. A city
                // is one placement listed by each tile it covers, and each of
                // them decoded all its textures and built their normal maps
                // again, only for finalization to skip the placement as
                // already made: 78 of the 84 s the workers spent on WMOs
                // entering Dalaran. Should the placing tile go before it is
                // finalized, another tile's copy makes the model and its
                // textures load the ordinary way.
                //
                // Only named here: they are loaded after the loop, in
                // parallel, before the tile's doodad models.
                static const decltype(wmoModel.textures) kNoTextures;
                for (const auto& texPath : wmoAlreadyPrepared ? kNoTextures : wmoModel.textures) {
                    if (texPath.empty()) continue;
                    std::string texKey = texPath;
                    // Truncate at NUL (WMO paths can have stray bytes)
                    size_t nul = texKey.find('\0');
                    if (nul != std::string::npos) texKey.resize(nul);
                    std::replace(texKey.begin(), texKey.end(), '/', '\\');
                    std::transform(texKey.begin(), texKey.end(), texKey.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    if (texKey.empty()) continue;
                    // Try .blp variant
                    std::string blpKey = texKey;
                    if (blpKey.size() >= 4) {
                        std::string ext = blpKey.substr(blpKey.size() - 4);
                        if (ext == ".tga" || ext == ".dds") {
                            blpKey = blpKey.substr(0, blpKey.size() - 4) + ".blp";
                        }
                    }
                    if (wmoTextureSeen.insert(blpKey).second) wmoTextureKeys.push_back(std::move(blpKey));
                }

                PendingTile::WMOReady ready;
                // Cache WMO model uploads by path; placement dedup uses uniqueId separately.
                ready.modelId = static_cast<uint32_t>(std::hash<std::string>{}(wmoPath));
                if (ready.modelId == 0) ready.modelId = 1;
                ready.uniqueId = placement.uniqueId;
                ready.nameSet = placement.nameSet;
                ready.model = std::move(wmoModel);
                ready.position = pos;
                ready.rotation = rot;
                ready.scale = placement.scale > 0
                    ? static_cast<float>(placement.scale) / 1024.0f : 1.0f;
                pending->wmoModels.push_back(std::move(ready));
            }
        }
    }

    if (!workerRunning.load()) return nullptr;

    const auto tWmoDone = Clock::now();

    // The WMO textures named above, each loaded and given its normal map on
    // this worker and any idle one. Blocks for the upload; the normal map
    // decodes a copy here on the worker thread and lets it go, which is
    // where that cost already was.
    //
    // Only while normal mapping is on (off by default): the upload uses the
    // maps only then (WMORenderer::loadTexture), and a texture uploaded
    // without one is made one by the renderer's backfill once it is switched
    // on. Prepared anyway, each texture was decoded to RGBA and Sobel-filtered
    // for nothing, its map held until the tile was finalized.
    const bool wantNormalMaps = wmoRenderer && wmoRenderer->isNormalMappingEnabled();
    {
        struct LoadedTexture {
            pipeline::BLPImage blp;
            pipeline::BLPImage normal;
        };
        std::vector<LoadedTexture> loaded(wmoTextureKeys.size());
        runParallel(wmoTextureKeys.size(), [&](size_t i) {
            if (!workerRunning.load()) return;
            auto blp = assetManager->loadTexture(wmoTextureKeys[i], true);
            if (!blp.isValid()) return;
            LoadedTexture& out = loaded[i];
            if (wantNormalMaps) {
                const std::vector<uint8_t> decoded =
                    blp.isBlockCompressed()
                        ? pipeline::BLPLoader::decodeBaseLevel(blp)
                        : blp.data;
                if (!decoded.empty()) {
                    out.normal = WMORenderer::generateNormalMapPixels(
                        decoded.data(), static_cast<uint32_t>(blp.width),
                        static_cast<uint32_t>(blp.height));
                }
            }
            out.blp = std::move(blp);
        });
        if (!workerRunning.load()) return nullptr;
        for (size_t i = 0; i < wmoTextureKeys.size(); ++i) {
            LoadedTexture& t = loaded[i];
            if (!t.blp.isValid()) continue;
            const std::string& key = wmoTextureKeys[i];
            if (t.normal.isValid()) {
                pending->preloadedWMONormalMaps[key] = std::move(t.normal);
            }
            pending->preloadedWMOTextures[key] = std::move(t.blp);
        }
    }
    const auto tWmoTexturesDone = Clock::now();

    const size_t gatheredWmoDoodads = pending->wmoDoodads.size();
    if (!prepareWmoDoodadModels(*pending, wmoDoodadPaths)) return nullptr;
    const auto tDoodadsDone = Clock::now();

    // Pre-load terrain texture BLP data on background thread so finalizeTile
    // doesn't block the main thread with file I/O.
    for (const auto& texPath : pending->terrain.textures) {
        if (pending->preloadedTextures.find(texPath) != pending->preloadedTextures.end()) continue;
        // Terrain tilesets and M2 skins stay in their blocks - both are only
        // sampled, and M2's transparency now comes from the blocks too. The
        // normal-map source below still decodes: it reads the pixels.
        pending->preloadedTextures[texPath] = assetManager->loadTexture(texPath, true);
    }
    // With the 'specular' option the chunks draw each tileset texture's
    // "_s.blp" (TerrainRenderer::bindChunkTextures). Read here as well: on
    // the main thread at finalize a streamed one was a wait for the server.
    if (terrainRenderer && terrainRenderer->specular()) {
        for (const auto& texPath : pending->terrain.textures) {
            const std::string specPath = TerrainRenderer::specularTexturePath(texPath);
            if (pending->preloadedTextures.count(specPath)) continue;
            pending->preloadedTextures[specPath] = assetManager->loadTexture(specPath, true);
        }
    }

    // Where a slow tile's time went; the worker logs the total.
    const double totalMs = msSince(tStart);
    if (totalMs > 1000.0) {
        const auto between = [](Clock::time_point a, Clock::time_point b) {
            return static_cast<int>(std::chrono::duration<double, std::milli>(b - a).count());
        };
        LOG_INFO("Terrain tile [", x, ",", y, "] prepare: ground ", between(tStart, tGroundDone),
                 "ms, M2 doodads ", between(tGroundDone, tM2Done),
                 "ms, WMOs ", between(tM2Done, tWmoDone),
                 "ms, WMO textures ", between(tWmoDone, tWmoTexturesDone), "ms (",
                 wmoTextureKeys.size(), "), WMO doodad models ",
                 between(tWmoTexturesDone, tDoodadsDone), "ms (",
                 pending->wmoDoodads.size(), " of ", gatheredWmoDoodads, " doodads, ",
                 wmoDoodadPaths.size(), " models), terrain textures ",
                 between(tDoodadsDone, Clock::now()), "ms");
    }

    LOG_DEBUG("Prepared tile [", x, ",", y, "]: ",
             pending->m2Models.size(), " M2 models, ",
             pending->m2Placements.size(), " M2 placements, ",
             pending->wmoModels.size(), " WMOs, ",
             pending->wmoDoodads.size(), " WMO doodads, ",
             pending->preloadedTextures.size(), " textures");

    return pending;
}

bool TerrainManager::prepareWmoDoodadModels(
        PendingTile& pending, const std::unordered_map<uint32_t, std::string>& paths) {
    namespace plan = doodad_model_plan;
    auto& doodads = pending.wmoDoodads;
    if (doodads.empty()) return true;

    std::vector<uint32_t> ids;
    ids.reserve(doodads.size());
    for (const auto& d : doodads) ids.push_back(d.modelId);

    // A model an earlier tile uploaded is not read again.
    std::vector<uint32_t> toParse = plan::modelsToParse(ids, [&pending](uint32_t id) { return pending.models.take(id); });

    struct Parsed {
        bool ok = false;
        pipeline::M2Model model;
        std::vector<std::pair<std::string, pipeline::BLPImage>> textures;
    };
    std::vector<Parsed> parsed(toParse.size());

    // A texture two models share is decoded once, by whichever claims it
    // first; one the tile's ADT doodads already decoded is not decoded again.
    std::mutex textureMutex;
    std::unordered_set<std::string> claimedTextures;
    for (const auto& [key, blp] : pending.preloadedM2Textures) claimedTextures.insert(key);

    runParallel(toParse.size(), [&](size_t i) {
        if (!workerRunning.load()) return;
        const std::string& m2Path = paths.at(toParse[i]);
        std::vector<uint8_t> m2Data = assetManager->readFile(m2Path);
        if (m2Data.empty()) return;

        pipeline::M2Model m2Model = pipeline::M2Loader::load(m2Data);
        m2Model.name = m2Path;
        std::vector<uint8_t> skinData = assetManager->readFile(pipeline::skinPathForM2(m2Path));
        if (!skinData.empty() && m2Model.version >= 264) {
            pipeline::M2Loader::loadSkin(skinData, m2Model);
        }
        if (!m2Model.hasWorldContent()) return;

        // Pre-decode doodad M2 textures on background thread
        Parsed& out = parsed[i];
        for (const auto& tex : m2Model.textures) {
            if (tex.filename.empty()) continue;
            std::string texKey = tex.filename;
            std::replace(texKey.begin(), texKey.end(), '/', '\\');
            std::transform(texKey.begin(), texKey.end(), texKey.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            {
                std::lock_guard<std::mutex> lock(textureMutex);
                if (!claimedTextures.insert(texKey).second) continue;
            }
            auto blp = assetManager->loadTexture(texKey, true);
            if (blp.isValid()) out.textures.emplace_back(std::move(texKey), std::move(blp));
        }
        out.model = std::move(m2Model);
        out.ok = true;
    });
    if (!workerRunning.load()) return false;

    // Filled in in order: the result is the serial loop's, whichever thread
    // parsed what.
    std::unordered_map<uint32_t, bool> outcome;
    std::unordered_map<uint32_t, size_t> parsedIndex;
    outcome.reserve(toParse.size());
    parsedIndex.reserve(toParse.size());
    for (size_t i = 0; i < toParse.size(); ++i) {
        outcome.emplace(toParse[i], parsed[i].ok);
        parsedIndex.emplace(toParse[i], i);
        for (auto& [key, blp] : parsed[i].textures) {
            pending.preloadedM2Textures.emplace(std::move(key), std::move(blp));
        }
    }
    const std::vector<plan::Carry> carry = plan::assign(ids, outcome);
    size_t kept = 0;
    for (size_t j = 0; j < doodads.size(); ++j) {
        if (carry[j] == plan::Carry::Drop) continue;
        if (carry[j] == plan::Carry::Model) {
            doodads[j].model = std::move(parsed[parsedIndex.at(ids[j])].model);
        }
        if (kept != j) doodads[kept] = std::move(doodads[j]);
        ++kept;
    }
    doodads.resize(kept);
    return true;
}

void TerrainManager::runParallel(size_t count, std::function<void(size_t)> job) {
    if (count == 0) return;
    auto batch = std::make_shared<core::WorkBatch>(count, std::move(job));
    const bool shared = count > 1 && workerCount > 1;
    if (shared) {
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            helpBatches_.push_back(batch);
        }
        queueCV.notify_all();
    }
    batch->runAvailable();
    if (shared) {
        std::lock_guard<std::mutex> lock(queueMutex);
        auto it = std::find(helpBatches_.begin(), helpBatches_.end(), batch);
        if (it != helpBatches_.end()) helpBatches_.erase(it);
    }
    // The jobs reference the caller's locals: none may still be running
    // when this returns.
    batch->wait();
}

void TerrainManager::logMissingAdtOnce(const std::string& adtPath) {
    std::string normalized = adtPath;
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    std::lock_guard<std::mutex> lock(missingAdtWarningsMutex_);
    if (missingAdtWarnings_.insert(normalized).second) {
        LOG_WARNING("Failed to load ADT file: ", adtPath);
    }
}

bool TerrainManager::advanceFinalization(FinalizingTile& ft) {
    auto& pending = ft.pending;
    int x = pending->coord.x;
    int y = pending->coord.y;
    TileCoord coord = pending->coord;

    switch (ft.phase) {

    case FinalizationPhase::TERRAIN: {
        // Check if tile was already loaded or failed
        if (loadedTiles.find(coord) != loadedTiles.end() || failedTiles.find(coord) != failedTiles.end()) {
            {
                std::lock_guard<std::mutex> lock(queueMutex);
                pendingTiles.erase(coord);
            }
            ft.phase = FinalizationPhase::DONE;
            return true;
        }

        // Upload pre-loaded textures (once)
        if (!ft.terrainPreloaded) {
            LOG_DEBUG("Finalizing tile [", x, ",", y, "] (incremental)");
            if (!pending->preloadedTextures.empty()) {
                terrainRenderer->uploadPreloadedTextures(pending->preloadedTextures);
            }
            ft.terrainPreloaded = true;
            // Yield after preload to give time budget a chance to interrupt
            return false;
        }

        // Upload terrain chunks incrementally (16 per call to spread across frames)
        if (!ft.terrainMeshDone) {
            if (pending->mesh.validChunkCount == 0) {
                LOG_ERROR("Failed to upload terrain to GPU for tile [", x, ",", y, "]");
                failedTiles[coord] = true;
                {
                    std::lock_guard<std::mutex> lock(queueMutex);
                    pendingTiles.erase(coord);
                }
                ft.phase = FinalizationPhase::DONE;
                return true;
            }
            bool allDone = terrainRenderer->loadTerrainIncremental(
                pending->mesh, pending->terrain.textures, x, y,
                ft.terrainChunkNext, 16);
            if (!allDone) {
                return false; // More chunks remain - yield to time budget
            }
            ft.terrainMeshDone = true;
        }

        // Load water after all terrain chunks are uploaded
        if (waterRenderer) {
            size_t beforeSurfaces = waterRenderer->getSurfaceCount();
            waterRenderer->loadFromTerrain(pending->terrain, true, x, y);
            size_t afterSurfaces = waterRenderer->getSurfaceCount();
            if (afterSurfaces > beforeSurfaces) {
                LOG_INFO("Water: tile [", x, ",", y, "] added ", afterSurfaces - beforeSurfaces,
                         " surfaces (total: ", afterSurfaces, ")");
            }
        } else {
            LOG_WARNING("Water: waterRenderer is null during tile [", x, ",", y, "] finalization!");
        }

        // Ensure M2 renderer has asset manager
        if (m2Renderer && assetManager) {
            if (!m2Renderer->initialize(nullptr, VK_NULL_HANDLE, assetManager))
                LOG_WARNING("M2Renderer terrain re-init failed");
        }

        ft.phase = FinalizationPhase::M2_MODELS;
        return false;
    }

    case FinalizationPhase::M2_MODELS: {
        // Upload multiple M2 models per call (batched GPU uploads).
        // When no more tiles are queued for background parsing, increase the
        // per-frame budget so idle workers don't waste time waiting for the
        // main thread to trickle-upload models.
        if (m2Renderer && ft.m2ModelIndex < pending->m2Models.size()) {
            // Set pre-decoded BLP cache so loadTexture() skips main-thread BLP decode
            m2Renderer->setPredecodedBLPCache(&pending->preloadedM2Textures);
            bool workersIdle;
            {
                std::lock_guard<std::mutex> lk(queueMutex);
                workersIdle = loadQueue.empty() && readyQueue.empty();
            }
            const size_t kModelsPerStep = workersIdle ? 6 : 4;
            size_t uploaded = 0;
            while (ft.m2ModelIndex < pending->m2Models.size() && uploaded < kModelsPerStep) {
                auto& m2Ready = pending->m2Models[ft.m2ModelIndex];
                // Given over: the parse is let go now, not when the tile is
                // done (its instances name the model by id).
                if (m2Renderer->loadModel(std::move(m2Ready.model), m2Ready.modelId)) {
                    ft.uploadedM2ModelIds.insert(m2Ready.modelId);
                    // Track uploaded model IDs so background threads can skip re-reading
                    modelClaims_->uploaded(m2Ready.modelId);
                }
                ft.m2ModelIndex++;
                uploaded++;
            }
            m2Renderer->setPredecodedBLPCache(nullptr);
            // Stay in this phase until all models uploaded
            if (ft.m2ModelIndex < pending->m2Models.size()) {
                return false;
            }
        }
        if (!ft.uploadedM2ModelIds.empty()) {
            LOG_DEBUG("  Uploaded ", ft.uploadedM2ModelIds.size(), " M2 models for tile [", x, ",", y, "]");
        }
        ft.phase = FinalizationPhase::M2_INSTANCES;
        return false;
    }

    case FinalizationPhase::M2_INSTANCES: {
        // Create M2 instances incrementally to avoid main-thread stalls.
        // createInstance includes an O(n) bone-sibling scan that becomes expensive
        // on dense tiles with many placements and a large existing instance list.
        if (m2Renderer && ft.m2InstanceIndex < pending->m2Placements.size()) {
            // A fixed count was overshooting: 32 instances measured at 19ms
            // against this phase's 8ms budget, because createInstance carries an
            // O(n) bone-sibling scan whose cost grows with the instances already
            // present. Bound by time instead, which holds regardless of how
            // heavy each one turns out to be.
            constexpr size_t kInstancesPerStep = 32;
            constexpr float kInstanceBudgetMs = 4.0f;
            const auto instanceStart = std::chrono::steady_clock::now();
            size_t created = 0;
            while (ft.m2InstanceIndex < pending->m2Placements.size() && created < kInstancesPerStep) {
                if (created > 0 && std::chrono::duration<float, std::milli>(
                        std::chrono::steady_clock::now() - instanceStart).count() >= kInstanceBudgetMs) {
                    break;
                }
                const auto& p = pending->m2Placements[ft.m2InstanceIndex++];
                if (p.uniqueId != 0 && placedDoodadIds.count(p.uniqueId)) {
                    continue;
                }
                if (!m2Renderer->hasModel(p.modelId)) {
                    continue;
                }
                uint32_t instId = m2Renderer->createInstance(p.modelId, p.position, p.rotation, p.scale);
                if (instId) {
                    // MDDF 0x1: no distance culls it.
                    if (p.mddfFlags & kMddfNoDistanceCull)
                        m2Renderer->setInstanceNoDistanceCull(instId, true);
                    // Its model's events go to the doodad.
                    m2Renderer->setInstanceEventOwner(instId, m2_event::Owner::Doodad, 0);
                    ft.m2InstanceIds.push_back(instId);
                    if (p.uniqueId != 0) {
                        placedDoodadIds.insert(p.uniqueId);
                        ft.tileUniqueIds.push_back(p.uniqueId);
                    }
                    created++;
                }
            }
            if (ft.m2InstanceIndex < pending->m2Placements.size()) {
                return false; // More instances to create - yield
            }
            LOG_DEBUG("  Loaded doodads for tile [", x, ",", y, "]: ",
                     ft.m2InstanceIds.size(), " instances (", ft.uploadedM2ModelIds.size(), " new models)");
        }
        ft.phase = FinalizationPhase::WMO_MODELS;
        return false;
    }

    case FinalizationPhase::WMO_MODELS: {
        // Upload multiple WMO models per call (batched GPU uploads)
        if (wmoRenderer && assetManager) {
            if (!wmoRenderer->initialize(nullptr, VK_NULL_HANDLE, assetManager))
                LOG_WARNING("WMORenderer terrain re-init failed");
            // Diffuse decode and normal map generation were completed by the
            // terrain worker. The main thread only uploads those prepared pixels.
            wmoRenderer->setPredecodedBLPCache(&pending->preloadedWMOTextures);
            wmoRenderer->setPredecodedNormalMapCache(&pending->preloadedWMONormalMaps);
            wmoRenderer->setDeferNormalMaps(true);

            // One model per step, and a large model spread across several
            // steps: a 286-group WMO took 131ms to upload in one go, against
            // this phase's 8ms budget. Uploading two per step when the workers
            // were idle only doubled that worst case.
            constexpr float kWmoGroupBudgetMs = 6.0f;
            while (ft.wmoModelIndex < pending->wmoModels.size()) {
                auto& wmoReady = pending->wmoModels[ft.wmoModelIndex];
                if (wmoReady.uniqueId != 0 && placedWmoIds.count(wmoReady.uniqueId)) {
                    ft.wmoModelIndex++;
                    continue;
                }
                const auto result = wmoRenderer->loadModelIncremental(
                    wmoReady.model, wmoReady.modelId, kWmoGroupBudgetMs);
                if (result == WMORenderer::ModelLoadResult::InProgress) {
                    break;  // same model resumes on the next call
                }
                ft.wmoModelIndex++;  // Complete or Failed - either way, move on
                break;               // one model per step
            }
            wmoRenderer->setDeferNormalMaps(false);
            wmoRenderer->setPredecodedBLPCache(nullptr);
            wmoRenderer->setPredecodedNormalMapCache(nullptr);
            if (ft.wmoModelIndex < pending->wmoModels.size()) return false;
        }
        ft.phase = FinalizationPhase::WMO_INSTANCES;
        return false;
    }

    case FinalizationPhase::WMO_INSTANCES: {
        // Create WMO instances incrementally to avoid stalls on tiles with many WMOs.
        // Liquid group loading is also budgeted (max 4 per call) to prevent stalls
        // on WMOs with many liquid groups (e.g. Stormwind canals).
        if (wmoRenderer && ft.wmoInstanceIndex < pending->wmoModels.size()) {
            constexpr size_t kWmoInstancesPerStep = 4;
            constexpr size_t kLiquidGroupsPerStep = 4;
            size_t created = 0;
            size_t liquidGroupsLoaded = 0;
            while (ft.wmoInstanceIndex < pending->wmoModels.size() && created < kWmoInstancesPerStep) {
                auto& wmoReady = pending->wmoModels[ft.wmoInstanceIndex];
                // Skip duplicates and unloaded models. Only on a first visit:
                // a WMO this step placed itself is in placedWmoIds already,
                // and coming back for its next liquid groups it read as a
                // duplicate - so a building with more than four liquid groups
                // kept its first four. Undercity's canal slime (groups 52 on)
                // was never loaded.
                if (ft.wmoLiquidGroupIndex == 0 && wmoReady.uniqueId != 0 &&
                    placedWmoIds.count(wmoReady.uniqueId)) {
                    ft.wmoInstanceIndex++;
                    continue;
                }
                if (!wmoRenderer->isModelLoaded(wmoReady.modelId)) {
                    ft.wmoInstanceIndex++;
                    ft.wmoLiquidGroupIndex = 0;
                    continue;
                }
                // Create the instance on first visit (liquidGroupIndex == 0)
                if (ft.wmoLiquidGroupIndex == 0) {
                    uint32_t wmoInstId = wmoRenderer->createInstance(
                        wmoReady.modelId, wmoReady.position, wmoReady.rotation, wmoReady.scale);
                    if (!wmoInstId) {
                        ft.wmoInstanceIndex++;
                        continue;
                    }
                    ft.wmoInstanceIds.push_back(wmoInstId);
                    if (ft.wmoInstanceByModel.size() < pending->wmoModels.size())
                        ft.wmoInstanceByModel.resize(pending->wmoModels.size(), 0);
                    ft.wmoInstanceByModel[ft.wmoInstanceIndex] = wmoInstId;
                    wmoRenderer->setInstanceNameSet(wmoInstId, wmoReady.nameSet);
                    if (wmoReady.uniqueId != 0) {
                        placedWmoIds.insert(wmoReady.uniqueId);
                        placedWmoInstances_[wmoReady.uniqueId] = wmoInstId;
                        ft.tileWmoUniqueIds.push_back(wmoReady.uniqueId);
                    }
                }
                // Load WMO liquids incrementally (canals, pools, etc.)
                if (waterRenderer) {
                    uint32_t wmoInstId = ft.wmoInstanceIds.back();
                    glm::mat4 modelMatrix = glm::mat4(1.0f);
                    modelMatrix = glm::translate(modelMatrix, wmoReady.position);
                    modelMatrix = glm::rotate(modelMatrix, wmoReady.rotation.z, glm::vec3(0.0f, 0.0f, 1.0f));
                    modelMatrix = glm::rotate(modelMatrix, wmoReady.rotation.y, glm::vec3(0.0f, 1.0f, 0.0f));
                    modelMatrix = glm::rotate(modelMatrix, wmoReady.rotation.x, glm::vec3(1.0f, 0.0f, 0.0f));
                    const auto& groups = wmoReady.model.groups;
                    ft.wmoLiquidGroupIndex = wmo_liquid_load::placeGroupLiquids(
                        wmoReady.model, ft.wmoLiquidGroupIndex, kLiquidGroupsPerStep - liquidGroupsLoaded,
                        [&](const pipeline::WMOLiquid& liquid, uint32_t momtColor, uint32_t group) {
                            waterRenderer->loadFromWMO(liquid, modelMatrix, wmoInstId, momtColor, group);
                            liquidGroupsLoaded++;
                        });
                    // More liquid groups remain on this WMO - yield
                    if (ft.wmoLiquidGroupIndex < groups.size()) {
                        return false;
                    }
                }
                ft.wmoInstanceIndex++;
                ft.wmoLiquidGroupIndex = 0;
                created++;
            }
            if (ft.wmoInstanceIndex < pending->wmoModels.size()) {
                return false; // More WMO instances to create - yield
            }
            LOG_DEBUG("  Loaded WMOs for tile [", x, ",", y, "]: ", ft.wmoInstanceIds.size(), " instances");
        }
        ft.phase = FinalizationPhase::WMO_DOODADS;
        return false;
    }

    case FinalizationPhase::WMO_DOODADS: {
        // Upload multiple WMO doodad M2s per call (batched GPU uploads)
        if (m2Renderer && ft.wmoDoodadIndex < pending->wmoDoodads.size()) {
            // Set pre-decoded BLP cache for doodad M2 textures
            m2Renderer->setPredecodedBLPCache(&pending->preloadedM2Textures);
            constexpr size_t kDoodadsPerStep = 4;
            size_t uploaded = 0;
            while (ft.wmoDoodadIndex < pending->wmoDoodads.size() && uploaded < kDoodadsPerStep) {
                auto& doodad = pending->wmoDoodads[ft.wmoDoodadIndex];
                if (!m2Renderer->loadModel(std::move(doodad.model), doodad.modelId)) {
                    ft.wmoDoodadIndex++;
                    uploaded++;
                    continue;
                }
                modelClaims_->uploaded(doodad.modelId);
                uint32_t wmoDoodadInstId = m2Renderer->createInstanceWithMatrix(
                    doodad.modelId, doodad.modelMatrix, doodad.worldPosition);
                if (wmoDoodadInstId) {
                    // A building's doodad blocks by its collision mesh like any
                    // other: the client gathers the faces of the doodads in the
                    // area it moves through, whoever placed them. They were
                    // left out of the wall test, so the Goldshire inn's beds
                    // and tables were walked into. A WMO's doodad is a map
                    // doodad too.
                    m2Renderer->setInstanceEventOwner(wmoDoodadInstId, m2_event::Owner::Doodad, 0);
                    if (doodad.interiorLit) {
                        m2Renderer->setInstanceInteriorLight(wmoDoodadInstId, doodad.interiorAmbient,
                                                             doodad.interiorDirect);
                    }
                    // Drawn with its rooms (U14).
                    // Of the building placed for its unique id, whichever
                    // tile placed it (V468).
                    if (wmoRenderer && doodad.wmoIndex < pending->wmoModels.size()) {
                        const uint32_t building = wmo_portal_walk::doodadBuilding(
                            doodad.wmoIndex < ft.wmoInstanceByModel.size() ? ft.wmoInstanceByModel[doodad.wmoIndex] : 0u,
                            pending->wmoModels[doodad.wmoIndex].uniqueId, placedWmoInstances_);
                        if (building != 0)
                            wmoRenderer->addRoomDoodad(building, wmoDoodadInstId, doodad.doodadIndex);
                        else
                            ++ft.wmoDoodadsWithoutBuilding;
                    }
                    ft.m2InstanceIds.push_back(wmoDoodadInstId);
                }
                ft.wmoDoodadIndex++;
                uploaded++;
            }
            m2Renderer->setPredecodedBLPCache(nullptr);
            if (ft.wmoDoodadIndex < pending->wmoDoodads.size()) return false;
            if (ft.wmoDoodadsWithoutBuilding != 0)
                LOG_WARNING("Tile [", x, ",", y, "]: ", ft.wmoDoodadsWithoutBuilding,
                            " building doodads without their building (drawn from everywhere)");
        }
        ft.phase = FinalizationPhase::WATER;
        return false;
    }

    case FinalizationPhase::WATER: {
        // Terrain water was already loaded in TERRAIN phase. Its sound is the
        // nearest liquid cell's, asked for as the player moves
        // (AmbientSoundManager::updateLiquid), not emitters placed per tile.
        ft.phase = FinalizationPhase::AMBIENT;
        return false;
    }

    case FinalizationPhase::AMBIENT: {
        // Commit tile to loadedTiles
        auto tile = std::make_unique<TerrainTile>();
        tile->coord = coord;
        tile->terrain = std::move(pending->terrain);
        // The built mesh is uploaded and goes with `pending`: the ray traced
        // scene makes a chunk's again from the ADT kept above when it asks.
        tile->loaded = true;
        tile->m2InstanceIds = std::move(ft.m2InstanceIds);
        tile->wmoInstanceIds = std::move(ft.wmoInstanceIds);
        tile->wmoUniqueIds = std::move(ft.tileWmoUniqueIds);
        tile->doodadUniqueIds = std::move(ft.tileUniqueIds);
        // Ground clutter is instanced by chunk as the camera comes in range
        // (updateDetailDoodads); its few models stay resident meanwhile.
        tile->detailChunks = std::move(pending->detailChunks);
        if (m2Renderer) {
            for (uint32_t id : pending->detailModelIds) {
                if (m2Renderer->hasModel(id)) m2Renderer->setModelPinned(id, true);
            }
        }
        getTileBounds(coord, tile->minX, tile->minY, tile->maxX, tile->maxY);
        noteGroundChange(tile->minX, tile->minY, tile->maxX, tile->maxY);
        loadedTiles[coord] = std::move(tile);
        // NOTE: Don't cache pending here - std::move above empties terrain/mesh,
        // so the cached tile would have 0 valid chunks on reuse.  Tiles are
        // re-parsed from ADT files (file-cache hit) when they re-enter range.

        // Now safe to remove from pendingTiles (tile is in loadedTiles)
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            pendingTiles.erase(coord);
        }

        LOG_DEBUG("  Finalized tile [", x, ",", y, "]");

        ft.phase = FinalizationPhase::DONE;
        return true;
    }

    case FinalizationPhase::DONE:
        return true;
    }
    return true;
}

void TerrainManager::workerLoop() {
    // Leave placement to the OS scheduler. Artificially reserving CPU 0 made
    // this worker policy depend on the old main-thread pin and reduced the
    // scheduler's ability to balance streaming with render workers.
    core::setThisThreadRole(core::ThreadRole::Background);
    LOG_INFO("Terrain worker thread started");

    while (workerRunning.load()) {
        TileCoord coord;
        bool hasWork = false;

        {
            std::unique_lock<std::mutex> lock(queueMutex);
            queueCV.wait(lock, [this]() {
                return !loadQueue.empty() || !helpBatches_.empty() || !workerRunning.load();
            });

            if (!workerRunning.load()) {
                break;
            }

            // Another worker's tile first: it is already under way, and the
            // world may be waiting on it (Dalaran's tile parses thousands of
            // doodads). Help with its jobs until none are left to claim.
            while (!helpBatches_.empty() && helpBatches_.front()->exhausted()) {
                helpBatches_.pop_front();
            }
            if (!helpBatches_.empty()) {
                std::shared_ptr<core::WorkBatch> help = helpBatches_.front();
                lock.unlock();
                help->runAvailable();
                continue;
            }
            if (loadQueue.empty()) continue;

            // --- Memory-aware throttling ---
            // Back-pressure: if the ready queue is deep (finalization can't
            // keep up), or the system is running low on RAM, sleep instead
            // of pulling more tiles.  Each prepared tile can hold hundreds
            // of MB of decoded textures; limiting concurrency here prevents
            // WoWee from consuming all system memory during world load.
            //
            // Low memory narrows loading to one tile at a time; it never stops
            // it. Waiting only helps while a tile is in flight whose
            // finalization will free something. With none, nothing this client
            // does will raise the number, and a phone - where Android keeps
            // little memory free by design - sat at under 15% with every
            // worker asleep and no terrain at all.
            const auto& memMon = core::MemoryMonitor::getInstance();
            const bool severe = memMon.isSevereMemoryPressure();
            const bool pressure = severe || memMon.isMemoryPressure();
            const bool inFlight = preparingTiles_ > 0 || !readyQueue.empty();
            if (pressure && inFlight) {
                if (!memoryWaitReported_) {
                    memoryWaitReported_ = true;
                    LOG_WARNING("Terrain streaming slowed to one tile at a time: ",
                                memMon.getAvailableRAM() / (1024 * 1024), " MB of ",
                                memMon.getTotalRAM() / (1024 * 1024), " MB available");
                }
                lock.unlock();
                std::this_thread::sleep_for(std::chrono::milliseconds(severe ? 200 : 50));
                continue;
            }
            if (!pressure) memoryWaitReported_ = false;
            if (!terrain_stream::mayPrepare(readyQueue.size())) {
                // Finalization is behind - wait for the main thread to take
                // one (takeReadyTile).
                ++readyFullWaits_;
                queueCV.wait_for(lock, std::chrono::milliseconds(50), [this]() {
                    return terrain_stream::mayPrepare(readyQueue.size()) || !helpBatches_.empty() ||
                           !workerRunning.load();
                });
                continue;
            }

            if (!loadQueue.empty()) {
                // The nearest to the focus, ahead of the travel first
                // (terrain_stream::nextToRead), not the oldest asked for:
                // the focus has moved on since the far ones were queued.
                size_t pick = 0;
                if (haveReadCentre_) {
                    pick = terrain_stream::nextToRead(
                        loadQueue.size(),
                        [this](size_t i) { return std::pair<int, int>(loadQueue[i].x, loadQueue[i].y); },
                        readCentre_.x, readCentre_.y, readHeading_.x, readHeading_.y);
                }
                coord = loadQueue[pick];
                loadQueue.erase(loadQueue.begin() + static_cast<std::ptrdiff_t>(pick));
                hasWork = true;
                ++preparingTiles_;
            }
        }

        if (hasWork) {
            const auto prepStart = std::chrono::steady_clock::now();
            std::shared_ptr<PendingTile> pending;
            try {
                pending = prepareTile(coord.x, coord.y);
            } catch (const std::bad_alloc&) {
                // Out of memory on this thread (a phone's budget, a texture
                // that would not fit): the tile fails as one that could not
                // be read, rather than taking the process with it - nothing
                // catches on a worker, so this was std::terminate.
                LOG_ERROR("Terrain tile [", coord.x, ",", coord.y, "]: out of memory preparing it; skipped");
                pending.reset();
            }
            const double prepMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - prepStart).count();
            prepareNs_ += static_cast<long long>(prepMs * 1e6);
            if (prepMs > 1000.0) {
                LOG_INFO("Terrain tile [", coord.x, ",", coord.y, "] took ", static_cast<int>(prepMs),
                         "ms to prepare", pending ? "" : " (failed)",
                         pending ? (": " + std::to_string(pending->m2Models.size()) + " M2 models, " +
                                    std::to_string(pending->wmoModels.size()) + " WMOs, " +
                                    std::to_string(pending->wmoDoodads.size()) + " WMO doodads, " +
                                    std::to_string(pending->preloadedTextures.size()) + " textures")
                                 : std::string());
            }

            std::lock_guard<std::mutex> lock(queueMutex);
            --preparingTiles_;
            if (pending) {
                readyQueue.push(pending);
            } else {
                // Mark as failed so we don't re-enqueue
                // We'll set failedTiles on the main thread in processReadyTiles
                // For now, just remove from pending tracking
                pendingTiles.erase(coord);
            }
        }
    }

    LOG_INFO("Terrain worker thread stopped");
}

void TerrainManager::processReadyTiles() {
    ZoneScopedN("TerrainManager::processReadyTiles");
    WOWEE_PROFILE_SCOPE("terrain: finalize ready tiles", Cpu);
    // Nothing is uploaded to a lost device. What the workers have ready stays
    // queued, and goes with this manager when the device is rebuilt and the
    // world loaded again (Application::recoverFromDeviceLoss).
    if (VkContext* vk = terrainRenderer ? terrainRenderer->getVkContext() : nullptr;
        vk && vk->isDeviceLost()) {
        return;
    }
    // Kept in pendingTiles meanwhile, so streamTiles() won't re-enqueue them.
    takeReadyTile(/*keepReach=*/true);

    VkContext* vkCtx = terrainRenderer ? terrainRenderer->getVkContext() : nullptr;

    // Reclaim completed async uploads from previous frames (non-blocking)
    if (vkCtx) vkCtx->pollUploadBatches();

    // Nothing to finalize - done.
    if (finalizingTiles_.empty()) return;

    // Async upload batch: record GPU copies into a command buffer, submit with
    // a fence, but DON'T wait.  The fence is polled on subsequent frames.
    // This eliminates the main-thread stall from vkWaitForFences entirely.
    //
    // Time-budgeted: yield after 8ms to prevent main-loop stalls. Each
    // advanceFinalization step is designed to be small, but texture uploads
    // and M2 model loads can occasionally spike. The budget ensures we
    // spread heavy tiles across multiple frames instead of blocking.
    const auto budgetStart = std::chrono::steady_clock::now();
    const float budgetMs = 8.0f;

    if (vkCtx) vkCtx->beginUploadBatch();

    // The budget is checked between steps, so it bounds how many run - not how
    // long one takes. Most phases handle a single model per call, but TERRAIN
    // uploads a whole tile's chunks and textures, and the INSTANCES phases build
    // every instance at once, so one step can overrun the whole budget on its
    // own. Name the phase when it does, rather than leaving one opaque number.
    auto phaseName = [](FinalizationPhase p) {
        switch (p) {
            case FinalizationPhase::TERRAIN:       return "TERRAIN";
            case FinalizationPhase::M2_MODELS:     return "M2_MODELS";
            case FinalizationPhase::M2_INSTANCES:  return "M2_INSTANCES";
            case FinalizationPhase::WMO_MODELS:    return "WMO_MODELS";
            case FinalizationPhase::WMO_INSTANCES: return "WMO_INSTANCES";
            case FinalizationPhase::WMO_DOODADS:   return "WMO_DOODADS";
            case FinalizationPhase::WATER:         return "WATER";
            case FinalizationPhase::AMBIENT:       return "AMBIENT";
            case FinalizationPhase::DONE:          return "DONE";
        }
        return "?";
    };

    while (!finalizingTiles_.empty()) {
        auto& ft = finalizingTiles_.front();
        const auto phaseBefore = ft.phase;
        const auto stepStart = std::chrono::steady_clock::now();
        bool done = advanceFinalization(ft);
        const float stepMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - stepStart).count();
        // Reported the first time a phase overruns, and after that only when
        // it overruns worse than it ever has. Every tile streamed in runs
        // every phase, so a phase that is over budget is over budget for as
        // long as the player keeps walking - seventeen lines in a minute here,
        // saying the same thing about the same phase. What is worth a line is
        // a new worst case.
        if (stepMs > budgetMs) {
            static std::unordered_map<int, float> worstByPhase;
            const int phaseKey = static_cast<int>(phaseBefore);
            auto it = worstByPhase.find(phaseKey);
            if (it == worstByPhase.end() || stepMs > it->second) {
                worstByPhase[phaseKey] = stepMs;
                LOG_WARNING("Terrain finalize step overran: ", phaseName(phaseBefore),
                            " took ", stepMs, "ms (budget ", budgetMs, "ms) tile=[",
                            ft.pending ? ft.pending->coord.x : -1, ",",
                            ft.pending ? ft.pending->coord.y : -1,
                            "] - said again only if it gets worse");
            }
        }
        if (done) {
            finalizingTiles_.pop_front();
            takeReadyTile(/*keepReach=*/true);
        }
        float elapsed = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - budgetStart).count();
        if (elapsed >= budgetMs) break;
        // The time budget bounds the CPU, not what the GPU is handed: on a
        // phone a frame stops starting steps once it has staged its share of
        // uploads (frame_gpu_ledger.hpp, U25), so a city's textures and mips
        // reach the GPU over several frames rather than in one batch.
        if (rendering::frameGpuLedger().overUploadCap()) break;
    }

    if (vkCtx) vkCtx->endUploadBatch();  // Async - submits but doesn't wait
}

void TerrainManager::processPendingUnloads() {
    ZoneScopedN("TerrainManager::processPendingUnloads");
    WOWEE_PROFILE_SCOPE("terrain: unload tiles", Cpu);
    if (pendingUnloadQueue_.empty()) return;

    // Time-budgeted rather than count-capped (see pendingUnloadQueue_'s comment) so
    // throughput scales with whatever time is actually available this frame instead
    // of a fixed tile count that can't keep pace when frame rate drops or the queue
    // is unusually large (e.g. after a long, fast taxi flight).
    const auto budgetStart = std::chrono::steady_clock::now();
    const float budgetMs = 8.0f;

    size_t unloaded = 0;
    while (!pendingUnloadQueue_.empty()) {
        TileCoord coord = pendingUnloadQueue_.front();
        pendingUnloadQueue_.pop_front();

        // Skip stale entries: the player may have reversed course since this
        // tile was queued, bringing it back within range. Unloading it now
        // would pop visible terrain out from under them.
        if (withinKeepReach(coord)) continue;

        unloadTile(coord.x, coord.y);
        unloaded++;

        const float elapsed = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - budgetStart).count();
        if (elapsed >= budgetMs) break;
    }

    if (unloaded > 0) {
        LOG_DEBUG("Unloaded ", unloaded, " distant tiles (", pendingUnloadQueue_.size(),
                 " queued), ", loadedTiles.size(), " remain (models kept in VRAM)");
    }
}

void TerrainManager::takeReadyTile(bool keepReach) {
    bool room = false;
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        while (terrain_stream::takesReady(finalizingTiles_.size()) && !readyQueue.empty()) {
            auto pending = readyQueue.front();
            readyQueue.pop();
            room = true;
            if (!pending) continue;
            // Read for a place the player has since left: finalizing it would
            // upload a tile only to queue its unload. Forgotten instead, and
            // read again should the player come back.
            if (keepReach && !withinKeepReach(pending->coord)) {
                pendingTiles.erase(pending->coord);
                continue;
            }
            FinalizingTile ft;
            ft.pending = std::move(pending);
            finalizingTiles_.push_back(std::move(ft));
        }
    }
    if (room) queueCV.notify_all();
}

int TerrainManager::processOneReadyTile(const std::function<void()>& between) {
    takeReadyTile(/*keepReach=*/false);
    // Finalize ONE tile completely, then return so caller can update the screen
    if (!finalizingTiles_.empty()) {
        VkContext* vkCtx = terrainRenderer ? terrainRenderer->getVkContext() : nullptr;
        if (vkCtx) vkCtx->beginUploadBatch();

        auto& ft = finalizingTiles_.front();
        const auto finStart = std::chrono::steady_clock::now();
        auto lastDrawn = finStart;
        while (!advanceFinalization(ft)) {
            if (!between) continue;
            const auto now = std::chrono::steady_clock::now();
            if (now - lastDrawn < std::chrono::milliseconds(100)) continue;
            // What the steps so far recorded is submitted and waited on
            // before the screen draws, and a new batch opened after it: the
            // caller's frame records nothing into this thread's batch.
            if (vkCtx) vkCtx->endUploadBatchSync();
            between();
            if (vkCtx) vkCtx->beginUploadBatch();
            lastDrawn = std::chrono::steady_clock::now();
        }
        const double finMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - finStart).count();
        if (finMs > 200.0 && ft.pending) {
            LOG_INFO("Terrain tile [", ft.pending->coord.x, ",", ft.pending->coord.y, "] took ",
                     static_cast<int>(finMs), "ms to finalize");
        }
        finalizingTiles_.pop_front();

        if (vkCtx) vkCtx->endUploadBatchSync();  // Sync - load screen needs data ready
        return 1;
    }
    return 0;
}

std::shared_ptr<PendingTile> TerrainManager::getCachedTile(const TileCoord& coord) {
    std::lock_guard<std::mutex> lock(tileCacheMutex_);
    auto it = tileCache_.find(coord);
    if (it == tileCache_.end()) return nullptr;
    tileCacheLru_.erase(it->second.lruIt);
    tileCacheLru_.push_front(coord);
    it->second.lruIt = tileCacheLru_.begin();
    return it->second.tile;
}
void TerrainManager::unloadTile(int x, int y) {
    TileCoord coord = {.x = x, .y = y};

    // Also remove from pending if it was queued but not yet loaded
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        pendingTiles.erase(coord);
    }

    // Remove from finalizingTiles_ if it's being incrementally finalized.
    // Water may have already been loaded in TERRAIN phase, so clean it up.
    for (auto fit = finalizingTiles_.begin(); fit != finalizingTiles_.end(); ++fit) {
        if (fit->pending && fit->pending->coord == coord) {
            // If terrain chunks were already uploaded, free their descriptor sets
            if (fit->terrainMeshDone && terrainRenderer) {
                terrainRenderer->removeTile(x, y);
            }
            // If past TERRAIN phase, water was already loaded - remove it
            if (fit->phase != FinalizationPhase::TERRAIN && waterRenderer) {
                waterRenderer->removeTile(x, y);
            }
            // Clean up any M2/WMO instances that were already created
            if (m2Renderer && !fit->m2InstanceIds.empty()) {
                m2Renderer->removeInstances(fit->m2InstanceIds);
            }
            if (wmoRenderer && !fit->wmoInstanceIds.empty()) {
                if (waterRenderer) waterRenderer->removeWMOs(fit->wmoInstanceIds);
                wmoRenderer->removeInstances(fit->wmoInstanceIds);
            }
            for (uint32_t uid : fit->tileUniqueIds) placedDoodadIds.erase(uid);
            for (uint32_t uid : fit->tileWmoUniqueIds) {
                placedWmoIds.erase(uid);
                placedWmoInstances_.erase(uid);
                std::lock_guard<std::mutex> lock(preparedWmoUniqueIdsMutex_);
                preparedWmoUniqueIds_.erase(uid);
            }
            finalizingTiles_.erase(fit);
            return;
        }
    }

    auto it = loadedTiles.find(coord);
    if (it == loadedTiles.end()) {
        return;
    }

    LOG_INFO("Unloading terrain tile [", x, ",", y, "]");

    const auto& tile = it->second;

    // Remove doodad unique IDs from dedup set
    for (uint32_t uid : tile->doodadUniqueIds) {
        placedDoodadIds.erase(uid);
    }
    for (uint32_t uid : tile->wmoUniqueIds) {
        placedWmoIds.erase(uid);
        placedWmoInstances_.erase(uid);
        std::lock_guard<std::mutex> lock(preparedWmoUniqueIdsMutex_);
        preparedWmoUniqueIds_.erase(uid);
    }

    // Remove M2 doodad instances
    // One call for the doodads and every chunk's ground clutter: each call
    // re-walks every M2 instance, and once per chunk was up to 257 calls.
    if (m2Renderer) {
        std::vector<uint32_t> m2Ids = tile->m2InstanceIds;
        for (auto& dc : tile->detailChunks) {
            m2Ids.insert(m2Ids.end(), dc.instanceIds.begin(), dc.instanceIds.end());
        }
        m2Renderer->removeInstances(m2Ids);
        LOG_DEBUG("  Removed ", m2Ids.size(), " M2 instances");
    }

    // Remove WMO instances and their liquids
    if (wmoRenderer) {
        // Remove the WMO liquids associated with these instances
        if (waterRenderer) {
            waterRenderer->removeWMOs(tile->wmoInstanceIds);
        }
        wmoRenderer->removeInstances(tile->wmoInstanceIds);
        LOG_DEBUG("  Removed ", tile->wmoInstanceIds.size(), " WMO instances");
    }

    // Remove terrain chunks for this tile
    if (terrainRenderer) {
        terrainRenderer->removeTile(x, y);
    }

    // Remove water surfaces for this tile
    if (waterRenderer) {
        waterRenderer->removeTile(x, y);
    }

    noteGroundChange(tile->minX, tile->minY, tile->maxX, tile->maxY);
    loadedTiles.erase(it);
}

void TerrainManager::stopWorkers() {
    if (!workerRunning.load()) {
        LOG_DEBUG("stopWorkers: already stopped");
        return;
    }
    LOG_DEBUG("stopWorkers: signaling ", workerThreads.size(), " workers to stop...");
    workerRunning.store(false);
    queueCV.notify_all();

    // Workers check workerRunning at each I/O point in prepareTile() and bail
    // out quickly.  Use plain join() which is safe with std::thread - no
    // pthread_timedjoin_np (which silently joins the pthread but leaves the
    // std::thread object thinking it's still joinable → std::terminate on dtor).
    for (size_t i = 0; i < workerThreads.size(); i++) {
        if (workerThreads[i].joinable()) {
            LOG_DEBUG("stopWorkers: joining worker ", i, "...");
            workerThreads[i].join();
        }
    }
    workerThreads.clear();
    LOG_DEBUG("stopWorkers: done");
}

void TerrainManager::softReset() {
    using Clock = std::chrono::steady_clock;
    const auto resetStart = Clock::now();
    // The old map's tiles - prepared, cached, finalizing and loaded - are CPU
    // data alone once their GPU parts are gone: meshes, decoded textures,
    // parsed models, gigabytes in a city's cache. Freed here they held the
    // loading screen about a second (V650); they go to the release worker.
    struct OldTiles {
        std::vector<std::shared_ptr<PendingTile>> prepared;
        decltype(tileCache_) cached;
        decltype(loadedTiles) loaded;
    };
    OldTiles old;
    // Clear queues (workers may still be running - they'll find empty queues)
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        loadQueue.clear();
        while (!readyQueue.empty()) {
            old.prepared.push_back(std::move(readyQueue.front()));
            readyQueue.pop();
        }
    }
    pendingTiles.clear();
    for (auto& ft : finalizingTiles_) {
        if (ft.pending) old.prepared.push_back(std::move(ft.pending));
    }
    finalizingTiles_.clear();
    placedDoodadIds.clear();
    placedWmoIds.clear();
    placedWmoInstances_.clear();
    modelClaims_->clear();
    {
        std::lock_guard<std::mutex> lock(preparedWmoUniqueIdsMutex_);
        preparedWmoUniqueIds_.clear();
    }

    // Clear tile cache - keys are (x,y) without map name, so stale entries from
    // a different map with overlapping coordinates would produce wrong geometry.
    {
        std::lock_guard<std::mutex> lock(tileCacheMutex_);
        old.cached = std::move(tileCache_);
        tileCache_.clear();
        tileCacheLru_.clear();
    }

    LOG_INFO("Soft-resetting terrain (clearing tiles + water + cache, workers stay alive)");
    for (const auto& [tc, t] : loadedTiles) noteGroundChange(t->minX, t->minY, t->maxX, t->maxY);
    old.loaded = std::move(loadedTiles);
    loadedTiles.clear();
    failedTiles.clear();
    const size_t oldTileCount = old.prepared.size() + old.cached.size() + old.loaded.size();
    core::releaseInBackground(std::move(old));

    currentTile = {.x = -1, .y = -1};
    haveLoadRect_ = false;
    haveStreamCentre_ = false;

    if (terrainRenderer) {
        terrainRenderer->clear();
    }
    if (waterRenderer) {
        waterRenderer->clear();
    }
    LOG_INFO("Terrain soft reset took ",
             std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - resetStart).count(), " ms (",
             oldTileCount, " tiles' CPU data freed on the release worker)");
}

std::string TerrainManager::describeStreamState() {
    auto list = [](std::vector<TileCoord> v) {
        std::sort(v.begin(), v.end(), [](const TileCoord& a, const TileCoord& b) {
            return a.y != b.y ? a.y < b.y : a.x < b.x;
        });
        std::string s = std::to_string(v.size()) + "[";
        for (size_t i = 0; i < v.size(); ++i) {
            if (i) s += ' ';
            s += std::to_string(v[i].x) + "_" + std::to_string(v[i].y);
        }
        return s + "]";
    };
    std::vector<TileCoord> loaded, pending, finalizing;
    loaded.reserve(loadedTiles.size());
    for (const auto& [c, t] : loadedTiles) loaded.push_back(c);
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        for (const auto& [c, b] : pendingTiles) {
            if (!loadedTiles.count(c)) pending.push_back(c);
        }
    }
    for (const auto& ft : finalizingTiles_) finalizing.push_back(ft.pending ? ft.pending->coord : TileCoord{-1, -1});
    return "cur=" + std::to_string(currentTile.x) + "_" + std::to_string(currentTile.y) +
           " loaded=" + list(std::move(loaded)) + " pending=" + list(std::move(pending)) +
           " finalizing=" + list(std::move(finalizing)) + " unloadQueue=" +
           std::to_string(pendingUnloadQueue_.size());
}

TileCoord TerrainManager::worldToTile(float glX, float glY) const {
    auto [tileX, tileY] = core::coords::worldToTile(glX, glY);
    return {.x = tileX, .y = tileY};
}

void TerrainManager::getTileBounds(const TileCoord& coord, float& minX, float& minY,
                                    float& maxX, float& maxY) const {
    // The tile's extent in render space, which is not the axis its own index
    // counts along: worldToTile takes the tile's X index from renderY and its
    // Y index from renderX - see core/coordinates.hpp, where the pair is
    // written the same way round. So the render-X edge comes from coord.y.
    //
    // These were named for one axis and computed from the other. Everything
    // that reads them guesses a chunk index and then checks the guess against
    // the chunk's own position, so the fault showed as the guess missing and
    // the search widening - never as a wrong answer, until getAreaIdAt asked
    // the same question without checking.
    const float maxRenderX = (32 - coord.y) * TILE_SIZE;
    const float maxRenderY = (32 - coord.x) * TILE_SIZE;

    minX = maxRenderX - TILE_SIZE;
    minY = maxRenderY - TILE_SIZE;
    maxX = maxRenderX;
    maxY = maxRenderY;
}

std::string TerrainManager::getADTPath(const TileCoord& coord) const {
    // Format: World\Maps\{MapName}\{MapName}_{X}_{Y}.adt
    return "World\\Maps\\" + mapName + "\\" + mapName + "_" +
           std::to_string(coord.x) + "_" + std::to_string(coord.y) + ".adt";
}

void TerrainManager::ensureGroundEffectTablesLoaded() {
    if (groundEffectsLoaded_ || !assetManager) return;
    groundEffectsLoaded_ = true;

    auto groundEffectTex = assetManager->loadDBC("GroundEffectTexture.dbc");
    auto groundEffectDoodad = assetManager->loadDBC("GroundEffectDoodad.dbc");
    if (!groundEffectTex || !groundEffectDoodad) {
        LOG_WARNING("Ground clutter DBCs missing; skipping procedural ground effects");
        return;
    }

    // GroundEffectTexture: id + 4 doodad IDs + 4 weights + density + sound
    for (uint32_t i = 0; i < groundEffectTex->getRecordCount(); ++i) {
        uint32_t effectId = groundEffectTex->getUInt32(i, 0);
        if (effectId == 0) continue;

        GroundEffectEntry e;
        e.doodadIds[0] = groundEffectTex->getUInt32(i, 1);
        e.doodadIds[1] = groundEffectTex->getUInt32(i, 2);
        e.doodadIds[2] = groundEffectTex->getUInt32(i, 3);
        e.doodadIds[3] = groundEffectTex->getUInt32(i, 4);
        e.weights[0] = groundEffectTex->getUInt32(i, 5);
        e.weights[1] = groundEffectTex->getUInt32(i, 6);
        e.weights[2] = groundEffectTex->getUInt32(i, 7);
        e.weights[3] = groundEffectTex->getUInt32(i, 8);
        e.density = groundEffectTex->getUInt32(i, 9);
        groundEffectById_[effectId] = e;
    }

    // GroundEffectDoodad: id + modelName(offset) + flags
    for (uint32_t i = 0; i < groundEffectDoodad->getRecordCount(); ++i) {
        uint32_t doodadId = groundEffectDoodad->getUInt32(i, 0);
        std::string modelName = groundEffectDoodad->getString(i, 1);
        if (doodadId == 0 || modelName.empty()) continue;
        if (groundEffectDoodad->getFieldCount() > 2) groundDoodadFlagsById_[doodadId] = groundEffectDoodad->getUInt32(i, 2);

        // The table names models .mdl (the older rows) or .mdx (Outland's and
        // Northrend's, 374 of its 580); the client's model loader takes either
        // and reads the .m2. Only .mdl was mapped here, so every .mdx tuft -
        // Crystalsong's tall grass among them - was a file that does not exist
        // and grew nothing.
        std::string lower = toLowerCopy(modelName);
        if (lower.size() > 4 && (lower.ends_with(".mdl") || lower.ends_with(".mdx"))) {
            lower = lower.substr(0, lower.size() - 4) + ".m2";
        }
        if (lower.find('\\') != std::string::npos || lower.find('/') != std::string::npos) {
            groundDoodadModelById_[doodadId] = lower;
        } else {
            groundDoodadModelById_[doodadId] = "World\\NoDXT\\Detail\\" + lower;
        }
    }

    LOG_INFO("Ground clutter tables loaded: ", groundEffectById_.size(),
             " effects, ", groundDoodadModelById_.size(), " doodad models");
}

void TerrainManager::generateGroundClutterPlacements(std::shared_ptr<PendingTile>& pending,
                                                     std::unordered_set<uint32_t>& preparedModelIds) {
    if (!pending || groundEffectById_.empty() || groundDoodadModelById_.empty()) return;

    // The client's groundEffectDensity: how many cells of a chunk it picks.
    // Zero is this client's "off".
    const uint32_t cellPicks = pipeline::detailCellPicks(groundClutterDensityScale_);
    if (cellPicks == 0) return;

    size_t modelMissing = 0;
    // Loads a doodad's model for upload once, and notes the size the client
    // files it by. Null when the model will not load: the client puts nothing
    // in its place.
    auto prepareModel = [&](const std::string& m2Path, uint32_t modelId) -> const pipeline::DetailModelSize* {
        {
            std::lock_guard<std::mutex> lock(detailModelSizesMutex_);
            auto it = detailModelSizes_.find(m2Path);
            if (it != detailModelSizes_.end() && preparedModelIds.count(modelId)) return &it->second;
        }
        std::vector<uint8_t> m2Data = assetManager->readFile(m2Path);
        if (m2Data.empty()) {
            modelMissing++;
            return nullptr;
        }
        pipeline::M2Model m2Model = pipeline::M2Loader::load(m2Data);
        m2Model.name = m2Path;
        std::string skinPath = pipeline::skinPathForM2(m2Path);
        std::vector<uint8_t> skinData = assetManager->readFileOptional(skinPath);
        if (!skinData.empty() && m2Model.version >= 264) {
            pipeline::M2Loader::loadSkin(skinData, m2Model);
        }
        if (!m2Model.isValid()) {
            modelMissing++;
            return nullptr;
        }
        pipeline::DetailModelSize size;
        // The texture made from the model's first; the counts its skin holds.
        size.texture = m2Model.textures.empty() ? std::string() : toLowerCopy(m2Model.textures[0].filename);
        if (m2Model.version < 264) {
            // Pre-3.0 data has its skin inside the model; no 3.3.5a path.
            size.vertices = static_cast<uint32_t>(m2Model.vertices.size());
            size.indices = static_cast<uint32_t>(m2Model.indices.size());
        } else if (!pipeline::detailSkinCounts(skinData, size.vertices, size.indices)) {
            modelMissing++;
            return nullptr;
        }
        if (!preparedModelIds.count(modelId)) {
            PendingTile::M2Ready ready;
            ready.modelId = modelId;
            ready.model = std::move(m2Model);
            ready.path = m2Path;
            pending->m2Models.push_back(std::move(ready));
            preparedModelIds.insert(modelId);
        }
        std::lock_guard<std::mutex> lock(detailModelSizesMutex_);
        auto& slot = detailModelSizes_[m2Path];
        slot = size;
        return &slot;
    };

    const auto effectFor = [this](uint32_t effectId) -> const pipeline::GroundEffectRecord* {
        const auto it = groundEffectById_.find(effectId);
        return it == groundEffectById_.end() ? nullptr : &it->second;
    };

    constexpr float unitSize = CHUNK_SIZE / 8.0f;
    std::unordered_map<uint32_t, uint32_t> modelIdByDoodad;
    std::unordered_map<uint32_t, const pipeline::DetailModelSize*> sizeByDoodad;
    std::unordered_set<uint32_t> tileModelIds;
    size_t added = 0;

    pending->detailChunks.assign(256, DetailChunk{});
    for (int cy = 0; cy < 16; ++cy) {
        for (int cx = 0; cx < 16; ++cx) {
            const auto& chunk = pending->terrain.getChunk(cx, cy);
            DetailChunk& dc = pending->detailChunks[static_cast<size_t>(cy * 16 + cx)];
            if (!chunk.hasHeightMap()) continue;
            // The chunk's rectangle, from its corner (chunkSurfacePoint).
            dc.maxX = chunk.position[0];
            dc.maxY = chunk.position[1];
            dc.minX = dc.maxX - CHUNK_SIZE;
            dc.minY = dc.maxY - CHUNK_SIZE;
            const auto [lo, hi] = std::minmax_element(chunk.heightMap.heights.begin(),
                                                      chunk.heightMap.heights.end());
            dc.minZ = chunk.position[2] + *lo;
            dc.maxZ = chunk.position[2] + *hi;

            // The chunk's +0x34/+0x38: its index across the map.
            const uint32_t globalCol = static_cast<uint32_t>(pending->coord.x * 16 + cx);
            const uint32_t globalRow = static_cast<uint32_t>(pending->coord.y * 16 + cy);
            const auto placed = pipeline::placeDetailDoodads(chunk, globalCol, globalRow, cellPicks,
                                                             effectFor, unitSize);
            if (placed.empty()) continue;

            const auto sizeOf = [&](uint32_t doodadId) -> const pipeline::DetailModelSize* {
                auto known = sizeByDoodad.find(doodadId);
                if (known != sizeByDoodad.end()) return known->second;
                const pipeline::DetailModelSize* size = nullptr;
                auto path = groundDoodadModelById_.find(doodadId);
                if (path != groundDoodadModelById_.end()) {
                    const uint32_t modelId = static_cast<uint32_t>(std::hash<std::string>{}(path->second));
                    size = prepareModel(path->second, modelId);
                    if (size) modelIdByDoodad[doodadId] = modelId;
                }
                sizeByDoodad[doodadId] = size;
                return size;
            };
            const auto keep = pipeline::applyDetailBatchLimits(placed, cellPicks, sizeOf);

            for (size_t k = 0; k < placed.size(); ++k) {
                if (!keep[k]) continue;
                const auto& p = placed[k];
                const uint32_t modelId = modelIdByDoodad[p.doodadId];
                const glm::vec3 surfacePoint = pipeline::TerrainMeshGenerator::chunkSurfacePoint(
                    chunk.position, chunk.heightMap, p.fracX, p.fracY, unitSize);
                DetailChunk::Doodad d;
                d.modelId = modelId;
                d.position = surfacePoint;
                d.rotation = p.rotation;
                d.scale = p.scale;
                // The colour, shadow and normal DetailDoodad.bls lights it by;
                // GroundEffectDoodad flag 0x2 asks for no colour.
                auto flagsIt = groundDoodadFlagsById_.find(p.doodadId);
                const bool colored = flagsIt == groundDoodadFlagsById_.end() || (flagsIt->second & 0x2) == 0;
                const auto shade = pipeline::detailDoodadShade(chunk, p.fracX, p.fracY, unitSize, colored);
                d.color = glm::vec4(shade.color, shade.lit);
                d.normal = shade.normal;
                dc.doodads.push_back(d);
                tileModelIds.insert(modelId);
                added++;
            }
        }
    }
    pending->detailModelIds.assign(tileModelIds.begin(), tileModelIds.end());

    LOG_DEBUG("Ground clutter tile [", pending->coord.x, ",", pending->coord.y,
              "]: ", added, " doodads at ", cellPicks, " cells a chunk, ",
              modelMissing, " models missing");
}

void TerrainManager::updateDetailDoodads(const glm::vec3& focus) {
    if (!m2Renderer) return;
    // groundEffectDist (0 to 140 yards). The client builds a chunk's ground
    // clutter once its +0x88 is in range: the view depth of its box's corner
    // nearest along the view - so which way the camera looks decides what is
    // built: behind the camera every chunk's depth is in range, ahead one whose
    // nearest corner is past the range's depth is not built until the camera
    // turns from it. Here a chunk is built once its box is within a few yards
    // past the range on the ground, whichever way the camera looks - all that
    // was built before (in view depth range and that close) and the rest of the
    // circle - and what is drawn of them is still decided each frame by the
    // view depth (M2Renderer's clutter cull and DetailDoodad's fade). Released
    // a few yards further out, so standing on the line does not rebuild it.
    float range = m2Renderer->groundDetailDistance();
    if (range <= 0.0f) range = 140.0f;
    const float buildRange = range + 16.0f;
    const float releaseRange = buildRange + 8.0f;
    constexpr float kBudgetMs = 2.0f;
    const auto start = std::chrono::steady_clock::now();
    bool outOfTime = false;

    auto distanceTo = [&](float minX, float minY, float maxX, float maxY) {
        const float dx = std::max({minX - focus.x, 0.0f, focus.x - maxX});
        const float dy = std::max({minY - focus.y, 0.0f, focus.y - maxY});
        return std::sqrt(dx * dx + dy * dy);
    };

    // Released chunks go in one removal at the end: each call re-walks every M2
    // instance, and after a teleport hundreds of chunks leave in one frame.
    std::vector<uint32_t> releasedIds;

    for (auto& [coord, tile] : loadedTiles) {
        if (!tile || tile->detailChunks.empty()) continue;
        const bool tileNear = distanceTo(tile->minX, tile->minY, tile->maxX, tile->maxY) <= buildRange;
        for (auto& dc : tile->detailChunks) {
            if (!tileNear && !dc.instanced) continue;
            const float d = distanceTo(dc.minX, dc.minY, dc.maxX, dc.maxY);
            if (dc.instanced && d > releaseRange) {
                releasedIds.insert(releasedIds.end(), dc.instanceIds.begin(), dc.instanceIds.end());
                dc.instanceIds.clear();
                dc.instanced = false;
            } else if (!dc.instanced && d <= buildRange && !outOfTime) {
                dc.instanceIds.reserve(dc.doodads.size());
                for (const auto& doodad : dc.doodads) {
                    if (!m2Renderer->hasModel(doodad.modelId)) continue;
                    // The angle about z as MDDF's yaw is.
                    const uint32_t id = m2Renderer->createInstance(
                        doodad.modelId, doodad.position, glm::vec3(0.0f, 0.0f, doodad.rotation), doodad.scale);
                    if (!id) continue;
                    m2Renderer->setInstanceDetailShade(id, doodad.color, doodad.normal);
                    dc.instanceIds.push_back(id);
                }
                // Drawn by the chunk from here on (M2Renderer::registerDetailChunk).
                m2Renderer->registerDetailChunk(dc.instanceIds);
                dc.instanced = true;
                outOfTime = std::chrono::duration<float, std::milli>(
                    std::chrono::steady_clock::now() - start).count() >= kBudgetMs;
            }
        }
    }
    m2Renderer->removeInstances(releasedIds);
}

TerrainManager::TerrainTextureTones
TerrainManager::getTerrainTextureTones(const std::string& texturePath) {
    const auto it = terrainTextureTones_.find(texturePath);
    if (it != terrainTextureTones_.end()) return it->second;

    TerrainTextureTones tones;  // greys, which tint nothing much either way
    if (assetManager) {
        // On the main thread: a texture still coming from the streaming
        // server gives the greys this once and is asked for again.
        bool pending = false;
        const pipeline::BLPImage blp = assetManager->loadTextureNoWait(texturePath, false, pending);
        if (pending) return tones;
        if (blp.isValid() && !blp.data.empty()) {
            // Every sixteenth pixel, sorted by luminance. Percentiles rather
            // than a mean because a grass texture is blades over earth, and
            // the mean is the two averaged into neither.
            struct Sample { float luma; uint8_t r, g, b; };
            std::vector<Sample> samples;
            samples.reserve(blp.data.size() / 64 + 1);
            for (size_t i = 0; i + 3 < blp.data.size(); i += 64) {
                const uint8_t r = blp.data[i];
                const uint8_t g = blp.data[i + 1];
                const uint8_t b = blp.data[i + 2];
                samples.push_back({0.299f * static_cast<float>(r) +
                                       0.587f * static_cast<float>(g) +
                                       0.114f * static_cast<float>(b),
                                   r, g, b});
            }
            if (samples.size() >= 8) {
                std::sort(samples.begin(), samples.end(),
                          [](const Sample& a, const Sample& b) { return a.luma < b.luma; });
                auto at = [&](float pct) {
                    const auto idx = static_cast<size_t>(
                        static_cast<float>(samples.size() - 1) * pct);
                    const Sample& sm = samples[idx];
                    return glm::vec3(static_cast<float>(sm.r), static_cast<float>(sm.g),
                                     static_cast<float>(sm.b)) / 255.0f;
                };
                tones.shadow = at(0.25f);
                tones.highlight = at(0.85f);
            }
        }
    }
    terrainTextureTones_[texturePath] = tones;
    return tones;
}

void TerrainManager::getGroundEffectDoodads(uint32_t effectId,
                                            std::vector<std::string>& outModels,
                                            std::vector<uint32_t>& outWeights) const {
    outModels.clear();
    outWeights.clear();
    const auto it = groundEffectById_.find(effectId);
    if (it == groundEffectById_.end()) return;

    for (size_t i = 0; i < it->second.doodadIds.size(); ++i) {
        const uint32_t doodadId = it->second.doodadIds[i];
        if (doodadId == 0) continue;
        const auto model = groundDoodadModelById_.find(doodadId);
        if (model == groundDoodadModelById_.end()) continue;
        outModels.push_back(model->second);
        outWeights.push_back(it->second.weights[i]);
    }
}

uint32_t TerrainManager::getGroundEffectDensity(uint32_t effectId) const {
    if (effectId == 0) return 0;
    const auto it = groundEffectById_.find(effectId);
    return (it == groundEffectById_.end()) ? 0 : it->second.density;
}

const pipeline::MapChunk* TerrainManager::findChunkAt(float glX, float glY,
                                                      float& fracX, float& fracY,
                                                      const TerrainTile** outTile) const {
    // Terrain mesh vertices use chunk.position directly (WoW coordinates) and
    // the terrain is rendered without a model transform, so the camera's own
    // coordinates index it unchanged. A chunk spans
    //   X: [position[0] - 8 * unitSize, position[0]]
    //   Y: [position[1] - 8 * unitSize, position[1]]
    // and the two fractions handed back are the offsets within it, in the same
    // order the mesh builder walks its grid: fracY down the 17-stride rows,
    // fracX across.
    //
    // One finder for everyone who needs "which chunk is under this point".
    // isHoleAt used to carry its own copy and the copy was missing the full
    // scan below, so a chunk the guess did not land on read as no-hole rather
    // than as look-harder - which is every hole whose tile is indexed a little
    // differently from the guess. That is the whole reason the Gadgetzan
    // stairwell still reported hole=0 with 0x1000 sitting in its MCNK header.
    const float unitSize = CHUNK_SIZE / 8.0f;

    auto inChunk = [&](const TerrainTile* tile, int cx, int cy) -> const pipeline::MapChunk* {
        if (!tile || cx < 0 || cx >= 16 || cy < 0 || cy >= 16) return nullptr;
        const auto& chunk = tile->terrain.getChunk(cx, cy);
        if (!chunk.hasHeightMap()) return nullptr;

        if (!pipeline::TerrainMeshGenerator::chunkFractionsAt(chunk.position, glX, glY,
                                                              unitSize, fracX, fracY)) {
            return nullptr;
        }
        return &chunk;
    };

    auto inTile = [&](const TerrainTile* tile) -> const pipeline::MapChunk* {
        if (!tile || !tile->loaded) return nullptr;
        // Recorded per attempt rather than per hit: whichever tile the found
        // chunk came from was necessarily the last one tried.
        if (outTile) *outTile = tile;

        // Fast path: infer the likely chunk index and probe a 3x3 neighbourhood.
        const int guessCy = glm::clamp(
            static_cast<int>(std::floor((tile->maxX - glX) / CHUNK_SIZE)), 0, 15);
        const int guessCx = glm::clamp(
            static_cast<int>(std::floor((tile->maxY - glY) / CHUNK_SIZE)), 0, 15);
        for (int dy = -1; dy <= 1; dy++) {
            for (int dx = -1; dx <= 1; dx++) {
                if (auto* c = inChunk(tile, guessCx + dx, guessCy + dy)) return c;
            }
        }

        // Fallback full scan for robustness at seams/unusual coords.
        for (int cy = 0; cy < 16; cy++) {
            for (int cx = 0; cx < 16; cx++) {
                if (auto* c = inChunk(tile, cx, cy)) return c;
            }
        }
        return nullptr;
    };

    // Fast path: the expected containing tile first.
    const TileCoord tc = worldToTile(glX, glY);
    auto it = loadedTiles.find(tc);
    if (it != loadedTiles.end()) {
        if (auto* c = inTile(it->second.get())) return c;
    }

    // Fallback: every loaded tile (handles seam/edge coordinate ambiguity).
    for (const auto& [coord, tile] : loadedTiles) {
        if (coord == tc) continue;
        if (auto* c = inTile(tile.get())) return c;
    }
    if (outTile) *outTile = nullptr;
    return nullptr;
}

void TerrainManager::gatherBlobShadowGround(const glm::vec3& boxMin, const glm::vec3& boxMax,
                                            std::vector<glm::vec3>& out) const {
    // The quads lie on one grid across the map, an eighth of a chunk each,
    // counted from the map's corner; each is drawn as four triangles fanned
    // from its centre vertex, and a hole drops the whole quad. One chunk
    // lookup a quad, its five vertices read from that chunk's own heights:
    // the camera asks for this every frame, at its farthest some hundred
    // quads, and six lookups a quad were some 40 us of the main thread.
    const float unit = CHUNK_SIZE / 8.0f;
    const float origin = core::coords::ZEROPOINT;
    const int kMin = static_cast<int>(std::floor((origin - boxMax.x) / unit));
    const int kMax = static_cast<int>(std::floor((origin - boxMin.x) / unit));
    const int lMin = static_cast<int>(std::floor((origin - boxMax.y) / unit));
    const int lMax = static_cast<int>(std::floor((origin - boxMin.y) / unit));
    if (kMax - kMin > 64 || lMax - lMin > 64) return;
    for (int k = kMin; k <= kMax; ++k) {
        const float cx = origin - (static_cast<float>(k) + 0.5f) * unit;
        for (int l = lMin; l <= lMax; ++l) {
            const float cy = origin - (static_cast<float>(l) + 0.5f) * unit;
            float fracX = 0.0f, fracY = 0.0f;
            const pipeline::MapChunk* chunk = findChunkAt(cx, cy, fracX, fracY);
            if (!chunk) continue;
            const int qx = glm::clamp(static_cast<int>(std::floor(fracX)), 0, 7);
            const int qy = glm::clamp(static_cast<int>(std::floor(fracY)), 0, 7);
            if (chunk->holes != 0 && chunk->isHole(qy, qx)) continue;
            auto at = [&](float fx, float fy) {
                return pipeline::TerrainMeshGenerator::chunkSurfacePoint(chunk->position, chunk->heightMap, fx, fy,
                                                                         unit);
            };
            const float x0 = static_cast<float>(qx), y0 = static_cast<float>(qy);
            const glm::vec3 c = at(x0 + 0.5f, y0 + 0.5f);
            const glm::vec3 p[4] = {at(x0, y0), at(x0 + 1.0f, y0), at(x0 + 1.0f, y0 + 1.0f), at(x0, y0 + 1.0f)};
            for (int e = 0; e < 4; ++e) {
                const glm::vec3& a = p[e];
                const glm::vec3& b = p[(e + 1) & 3];
                const float zLo = std::min(c.z, std::min(a.z, b.z));
                const float zHi = std::max(c.z, std::max(a.z, b.z));
                if (zHi < boxMin.z || zLo > boxMax.z) continue;
                out.push_back(c);
                out.push_back(a);
                out.push_back(b);
            }
        }
    }
}

void TerrainManager::gatherCollisionFacets(const glm::vec3& boxMin, const glm::vec3& boxMax,
                                           std::vector<collision::Facet>& out) const {
    // The quads the box reaches, on the one grid across the map, as
    // gatherBlobShadowGround finds them; the corners and the centre read
    // from the chunk's own heights, so the faces are the ones drawn.
    const float unit = CHUNK_SIZE / 8.0f;
    const float origin = core::coords::ZEROPOINT;
    const int kMin = static_cast<int>(std::floor((origin - boxMax.x) / unit));
    const int kMax = static_cast<int>(std::floor((origin - boxMin.x) / unit));
    const int lMin = static_cast<int>(std::floor((origin - boxMax.y) / unit));
    const int lMax = static_cast<int>(std::floor((origin - boxMin.y) / unit));
    if (kMax - kMin > 64 || lMax - lMin > 64) return;
    for (int k = kMin; k <= kMax; ++k) {
        const float cx = origin - (static_cast<float>(k) + 0.5f) * unit;
        for (int l = lMin; l <= lMax; ++l) {
            const float cy = origin - (static_cast<float>(l) + 0.5f) * unit;
            float fracX = 0.0f, fracY = 0.0f;
            const pipeline::MapChunk* chunk = findChunkAt(cx, cy, fracX, fracY);
            if (!chunk) continue;
            const int qx = glm::clamp(static_cast<int>(std::floor(fracX)), 0, 7);
            const int qy = glm::clamp(static_cast<int>(std::floor(fracY)), 0, 7);
            // The hole bit of a quad is (row>>1)*4 + (col>>1).
            if (chunk->holes != 0 && chunk->isHole(qy, qx)) continue;
            auto at = [&](float fx, float fy) {
                return pipeline::TerrainMeshGenerator::chunkSurfacePoint(
                    chunk->position, chunk->heightMap, fx, fy, unit);
            };
            const float x0 = static_cast<float>(qx), y0 = static_cast<float>(qy);
            const glm::vec3 c = at(x0 + 0.5f, y0 + 0.5f);
            const glm::vec3 p[4] = {at(x0, y0), at(x0 + 1.0f, y0), at(x0 + 1.0f, y0 + 1.0f),
                                    at(x0, y0 + 1.0f)};
            const size_t before = out.size();
            collision::appendTerrainQuad(c, p, boxMin, boxMax, out);
            for (size_t i = before; i < out.size(); ++i) out[i].kind = collision::Facet::Kind::Ground;
        }
    }
}

std::optional<float> TerrainManager::getHeightAt(float glX, float glY) const {
    float fracX = 0.0f, fracY = 0.0f;
    const pipeline::MapChunk* chunk = findChunkAt(glX, glY, fracX, fracY);
    if (!chunk) return std::nullopt;

    // The one sampler, shared with the mesh builder and the clutter scatterer.
    //
    // This was a second bilinear interpolation of the four outer corners, which
    // is not the surface that gets drawn: the mesh fans four triangles from each
    // quad's centre vertex, and MCVT puts that vertex wherever the artist needed
    // it. The two answers differed by whatever the centre was offset by, so the
    // floor came out below the visible ground and the player sank into a slope.
    const glm::vec3 surface = pipeline::TerrainMeshGenerator::chunkSurfacePoint(
        chunk->position, chunk->heightMap, fracX, fracY, CHUNK_SIZE / 8.0f);
    return surface.z;
}

std::optional<float> TerrainManager::flightFloorAt(float wireX, float wireY) const {
    return flightPlaneAt(wireX, wireY, 9);
}

std::optional<float> TerrainManager::flightCeilingAt(float wireX, float wireY) const {
    return flightPlaneAt(wireX, wireY, 0);
}

std::optional<float> TerrainManager::flightPlaneAt(float wireX, float wireY, size_t first) const {
    constexpr float kTile = core::coords::TILE_SIZE;
    constexpr float kHalf = kTile * 0.5f;
    // The tile: its file Y from the wire X, its file X from the wire Y.
    const int fileY = static_cast<int>(std::floor(32.0f - wireX / kTile));
    const int fileX = static_cast<int>(std::floor(32.0f - wireY / kTile));
    if (fileX < 0 || fileX > 63 || fileY < 0 || fileY > 63) return std::nullopt;
    const auto it = loadedTiles.find(TileCoord{.x = fileX, .y = fileY});
    if (it == loadedTiles.end() || !it->second || !it->second->terrain.flightBounds) return std::nullopt;
    const auto& planes = *it->second->terrain.flightBounds;
    // From the tile's top corner, both axes running negative; vertex r*3+c
    // sits r half-tiles down in X and c down in Y.
    const float dx = wireX - (core::coords::ZEROPOINT - static_cast<float>(fileY) * kTile);
    const float dy = wireY - (core::coords::ZEROPOINT - static_cast<float>(fileX) * kTile);
    const auto vertex = [&](int k) {
        return glm::vec3(-kHalf * static_cast<float>(k / 3), -kHalf * static_cast<float>(k % 3),
                         static_cast<float>(planes[first + static_cast<size_t>(k)]));
    };
    // The eight triangles fanned about the centre.
    static constexpr int kTris[8][3] = {{3, 0, 4}, {0, 1, 4}, {1, 2, 4}, {2, 5, 4},
                                        {5, 8, 4}, {8, 7, 4}, {7, 6, 4}, {6, 3, 4}};
    for (const auto& t : kTris) {
        const glm::vec3 a = vertex(t[0]), b = vertex(t[1]), c = vertex(t[2]);
        const float det = (b.y - c.y) * (a.x - c.x) + (c.x - b.x) * (a.y - c.y);
        if (std::abs(det) < 1e-6f) continue;
        const float wa = ((b.y - c.y) * (dx - c.x) + (c.x - b.x) * (dy - c.y)) / det;
        const float wb = ((c.y - a.y) * (dx - c.x) + (a.x - c.x) * (dy - c.y)) / det;
        const float wc = 1.0f - wa - wb;
        if (wa < -1e-4f || wb < -1e-4f || wc < -1e-4f) continue;
        return wa * a.z + wb * b.z + wc * c.z;
    }
    return std::nullopt;
}

bool TerrainManager::isInBakedShadowAt(float glX, float glY) const {
    float fracX = 0.0f, fracY = 0.0f;
    const pipeline::MapChunk* chunk = findChunkAt(glX, glY, fracX, fracY);
    if (!chunk || !chunk->hasShadowMap()) return false;
    // 64 texels across the chunk's 8 quads, laid out as the heights and the
    // alpha maps are, so read by the same fractions getHeightAt samples.
    const int row = glm::clamp(static_cast<int>(fracY * 8.0f), 0, 63);
    const int col = glm::clamp(static_cast<int>(fracX * 8.0f), 0, 63);
    return chunk->shadowedAt(col, row);
}

bool TerrainManager::isTileLoadedAt(float glX, float glY) const {
    return loadedTiles.find(worldToTile(glX, glY)) != loadedTiles.end();
}

bool TerrainManager::isTileComingAt(float glX, float glY) const {
    const TileCoord coord = worldToTile(glX, glY);
    return terrain_stream::tileComing(streamingEnabled, loadedTiles.find(coord) != loadedTiles.end(),
                                      failedTiles.find(coord) != failedTiles.end());
}

bool TerrainManager::isTileSettledAt(float glX, float glY) {
    const TileCoord coord = worldToTile(glX, glY);
    return isTileSettled(coord.x, coord.y);
}

bool TerrainManager::isTileSettled(int x, int y) {
    const TileCoord coord = {.x = x, .y = y};
    if (loadedTiles.find(coord) != loadedTiles.end()) return true;
    std::lock_guard<std::mutex> lock(queueMutex);
    // pendingTiles holds a tile from its enqueueing to the end of its
    // finalization, and loses it as well where a worker could not read it.
    return pendingTiles.find(coord) == pendingTiles.end();
}

bool TerrainManager::isHoleAt(float glX, float glY) const {
    float fracX = 0.0f, fracY = 0.0f;
    const pipeline::MapChunk* chunk = findChunkAt(glX, glY, fracX, fracY);
    if (!chunk || chunk->holes == 0) return false;

    // The quad, in the order the mesh builder passes to isHole: it walks
    // `for y { for x { if (chunk.isHole(y, x)) continue; ... } }` over vertices
    // at `y * 17 + x`, which is the grid getHeightAt samples as
    // `heights[gy * 17 + gx]`. Reading the quad from the same two fractions is
    // what keeps the surface stood on and the surface drawn agreeing about
    // which quads are there.
    const int qy = glm::clamp(static_cast<int>(std::floor(fracY)), 0, 7);
    const int qx = glm::clamp(static_cast<int>(std::floor(fracX)), 0, 7);
    return chunk->isHole(qy, qx);
}

bool TerrainManager::chunkHasHoles(float glX, float glY) const {
    // Through the one finder, which was the third copy of "which chunk is
    // under this point" in this file. This one took its index from the tile's
    // corner and read it out of the array without checking the chunk it landed
    // on - the same shape as the area lookup, and wrong in the same way at a
    // tile's edge.
    float fracX = 0.0f, fracY = 0.0f;
    const pipeline::MapChunk* chunk = findChunkAt(glX, glY, fracX, fracY);
    return chunk != nullptr && chunk->holes != 0;
}

std::optional<uint32_t> TerrainManager::getAreaIdAt(float glX, float glY) const {
    // Through the one finder, as the height and the holes go.
    //
    // This had its own copy of "which chunk is under this point": an index
    // worked out from the tile's corner and read straight out of the array,
    // with nothing comparing the chunk it landed on against the point it was
    // asked about. The other two check, and a check is what turns a wrong
    // index into the right chunk - so the ground under the player was read
    // correctly while the area under the same feet came from a chunk some way
    // off, and near a tile's edge that chunk belongs to another zone.
    //
    // Which is what the zone flickering in Duskwood was: the border moved as
    // the player walked, the zone name announced itself, and the dark-zone
    // override - which pins Duskwood's hour - came and went with it.
    float fracX = 0.0f, fracY = 0.0f;
    const pipeline::MapChunk* chunk = findChunkAt(glX, glY, fracX, fracY);
    if (!chunk || chunk->areaId == 0) return std::nullopt;
    return chunk->areaId;
}

std::optional<std::string> TerrainManager::getDominantTextureAt(float glX, float glY) const {
    // Through the one finder, which was the last copy of "which chunk is under
    // this point" in this file: a bounds test against the chunk's own
    // position, the two fractions, a guess and a widening search - findChunkAt
    // to the line, written again inside two lambdas.
    float fracX = 0.0f, fracY = 0.0f;
    const TerrainTile* tile = nullptr;
    const pipeline::MapChunk* chunk = findChunkAt(glX, glY, fracX, fracY, &tile);
    if (!chunk || !tile || chunk->layers.empty()) return std::nullopt;

    const int alphaIndex =
        static_cast<int>(pipeline::alphaTexelIndex(fracX / 8.0f, fracY / 8.0f));

    // What each layer is worth at that texel. The base is whatever the layers
    // above it leave, which is how the renderer's own blend reads them.
    std::vector<uint8_t> alphaScratch;
    int weights[4] = {0, 0, 0, 0};
    const size_t numLayers = std::min(chunk->layers.size(), static_cast<size_t>(4));
    int accum = 0;
    for (size_t layerIdx = 1; layerIdx < numLayers; ++layerIdx) {
        int alpha = 0;
        if (decodeLayerAlpha(*chunk, layerIdx, alphaScratch) &&
            alphaIndex < static_cast<int>(alphaScratch.size())) {
            alpha = alphaScratch[alphaIndex];
        }
        weights[layerIdx] = alpha;
        accum += alpha;
    }
    weights[0] = glm::clamp(255 - accum, 0, 255);

    size_t bestLayer = 0;
    int bestWeight = weights[0];
    for (size_t i = 1; i < numLayers; ++i) {
        if (weights[i] > bestWeight) {
            bestWeight = weights[i];
            bestLayer = i;
        }
    }

    const uint32_t texId = chunk->layers[bestLayer].textureId;
    if (texId >= tile->terrain.textures.size()) return std::nullopt;
    return tile->terrain.textures[texId];
}

std::optional<uint32_t> TerrainManager::getGroundEffectIdAt(float glX, float glY) const {
    float fracX = 0.0f, fracY = 0.0f;
    const pipeline::MapChunk* chunk = findChunkAt(glX, glY, fracX, fracY);
    if (!chunk) return std::nullopt;
    // The quad, as the doodads and the holes read it (fracY its row).
    const int qy = glm::clamp(static_cast<int>(std::floor(fracY)), 0, 7);
    const int qx = glm::clamp(static_cast<int>(std::floor(fracX)), 0, 7);
    if (chunk->isHole(qy, qx)) return std::nullopt;
    const uint32_t layer = chunk->effectLayerFor(qy, qx);
    if (layer >= chunk->layers.size()) return std::nullopt;
    return chunk->layers[layer].effectId;
}

bool TerrainManager::withinKeepReach(const TileCoord& coord) const {
    if (!haveStreamCentre_) return true;
    return terrain_stream::tilesWithin(streamCentre_.x, streamCentre_.y, unloadReach_).contains(coord.x, coord.y);
}

void TerrainManager::streamTiles() {
    auto shouldSkipMissingAdt = [this](const TileCoord& coord) -> bool {
        if (!assetManager) return false;
        if (failedTiles.find(coord) != failedTiles.end()) return true;
        const std::string adtPath = getADTPath(coord);
        if (!assetManager->fileExists(adtPath)) {
            // Mark permanently failed so future stream/precache passes do not retry.
            failedTiles[coord] = true;
            return true;
        }
        return false;
    };

    if (!haveStreamCentre_) return;
    const float cx = streamCentre_.x, cy = streamCentre_.y;

    // The square of tiles within the load reach of the focus, nearest first -
    // so the closest tiles load first, which matters on a taxi where tiles come
    // into reach faster than they load. Nothing in it asks which way the camera
    // looks.
    {
        std::lock_guard<std::mutex> lock(queueMutex);

        std::vector<TileCoord> newTiles;
        for (const auto& [tileX, tileY] : terrain_stream::loadOrder(cx, cy, loadReach_)) {
            TileCoord coord = {.x = tileX, .y = tileY};

            // Skip if already loaded, pending, or failed
            if (loadedTiles.find(coord) != loadedTiles.end()) continue;
            if (pendingTiles.find(coord) != pendingTiles.end()) continue;
            if (failedTiles.find(coord) != failedTiles.end()) continue;
            if (shouldSkipMissingAdt(coord)) continue;

            newTiles.push_back(coord);
            pendingTiles[coord] = true;
        }

        // Insert at front so new close tiles preempt any distant tiles already queued
        for (auto it = newTiles.rbegin(); it != newTiles.rend(); ++it) {
            loadQueue.push_front(*it);
        }
    }

    // Notify workers that there's work
    queueCV.notify_all();

    // Unload tiles past the unload reach (a tile past the load square).
    // Queue them rather than unloading synchronously here - processPendingUnloads()
    // drains a time-budgeted batch per frame instead (see pendingUnloadQueue_'s comment).
    std::unordered_set<TileCoord, TileCoord::Hash> alreadyQueued(
        pendingUnloadQueue_.begin(), pendingUnloadQueue_.end());
    size_t queuedNow = 0;

    for (const auto& pair : loadedTiles) {
        const TileCoord& coord = pair.first;
        if (!withinKeepReach(coord) && !alreadyQueued.count(coord)) {
            pendingUnloadQueue_.push_back(coord);
            queuedNow++;
        }
    }

    if (queuedNow > 0) {
        LOG_DEBUG("Queued ", queuedNow, " distant tiles for unload (",
                 pendingUnloadQueue_.size(), " total pending)");
    }
}

void TerrainManager::precacheTiles(const std::vector<std::pair<int, int>>& tiles) {
    std::lock_guard<std::mutex> lock(queueMutex);

    for (const auto& [x, y] : tiles) {
        if (x < 0 || x > 63 || y < 0 || y > 63) continue;

        TileCoord coord = {.x = x, .y = y};

        // Skip if already loaded, pending, or failed
        if (loadedTiles.find(coord) != loadedTiles.end()) continue;
        if (pendingTiles.find(coord) != pendingTiles.end()) continue;
        if (failedTiles.find(coord) != failedTiles.end()) continue;
        if (assetManager && !assetManager->fileExists(getADTPath(coord))) {
            failedTiles[coord] = true;
            continue;
        }

        // Precache work is prioritized so taxi-route tiles are prepared before
        // opportunistic radius streaming tiles.
        loadQueue.push_front(coord);
        pendingTiles[coord] = true;
    }
    // Read about the place these are for (callers name it last, nearest
    // last), not about where the focus was: a teleport precaches before the
    // next update moves the focus there.
    if (!tiles.empty()) {
        const auto& [x, y] = tiles.back();
        readCentre_ = glm::vec2((31.5f - static_cast<float>(y)) * terrain_stream::kTileSize,
                                (31.5f - static_cast<float>(x)) * terrain_stream::kTileSize);
        readHeading_ = glm::vec2(0.0f);
        haveReadCentre_ = true;
    }

    // Notify workers to start loading
    queueCV.notify_all();
}

int8_t TerrainManager::mapBigAlpha() {
    std::lock_guard<std::mutex> lock(mapBigAlphaMutex_);
    if (mapBigAlphaFor_ == mapName) return mapBigAlpha_;
    mapBigAlphaFor_ = mapName;
    mapBigAlpha_ = -1;
    if (!assetManager) return mapBigAlpha_;
    const auto wdtData = assetManager->readFile("World\\Maps\\" + mapName + "\\" + mapName + ".wdt");
    if (!wdtData.empty()) {
        // MPHD's flags, read as the client loads a WDT.
        mapBigAlpha_ = (pipeline::parseWDT(wdtData).mphdFlags & 0x4) ? 1 : 0;
    }
    return mapBigAlpha_;
}

} // namespace rendering
} // namespace wowee

namespace wowee {
namespace rendering {

void TerrainManager::memoryReport(std::vector<MemoryEntry>& out) const {
    uint64_t adt = 0, rest = 0;
    for (const auto& [coord, tile] : loadedTiles) {
        (void)coord;
        if (!tile) continue;
        adt += adtBytes(tile->terrain);
        rest += vectorBytes(tile->wmoInstanceIds) + vectorBytes(tile->wmoUniqueIds) +
                vectorBytes(tile->m2InstanceIds) + vectorBytes(tile->doodadUniqueIds) +
                vectorBytes(tile->detailChunks);
    }
    for (const auto& [key, c] : collisionTiles_) {
        (void)key;
        rest += vectorBytes(c.triangles);
    }
    char name[192];
    std::snprintf(name, sizeof(name), "Terrain tiles (%zu): parsed ADT kept", loadedTiles.size());
    out.push_back({name, 0, adt});
    out.push_back({"Terrain tiles: the rest", 0, rest});
}

}  // namespace rendering
}  // namespace wowee
