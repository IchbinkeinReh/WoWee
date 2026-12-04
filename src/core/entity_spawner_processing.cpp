#include "core/entity_spawner.hpp"
#include "core/character_component.hpp"

#include <set>
#include "rendering/m2_model_classifier.hpp"
#include "game/transport_path_repository.hpp"
#include "core/coordinates.hpp"
#include "addons/lua_api_registrations.hpp"
#include "game/spell_visual_choice.hpp"
#include "core/logger.hpp"
#include "rendering/renderer.hpp"
#include "rendering/spell_visual_system.hpp"
#include "rendering/camera_controller.hpp"
#include "rendering/animation_controller.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/character_renderer.hpp"
#include "rendering/wmo_renderer.hpp"
#include "rendering/m2_renderer.hpp"
#include "audio/npc_voice_manager.hpp"
#include "pipeline/m2_loader.hpp"
#include "pipeline/wmo_loader.hpp"
#include "pipeline/wmo_group_path.hpp"
#include "rendering/animation/animation_ids.hpp"
#include "rendering/mount_seat.hpp"
#include "pipeline/dbc_loader.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_layout.hpp"
#include "pipeline/char_sections.hpp"
#include "pipeline/m2_asset_loader.hpp"
#include "pipeline/item_textures.hpp"
#include "game/game_handler.hpp"
#include "core/go_state_player.hpp"
#include "game/go_interaction_anim.hpp"
#include "game/game_services.hpp"
#include "game/game_object_type.hpp"
#include "game/game_utils.hpp"
#include "game/transport_manager.hpp"

#include <cmath>
#include <algorithm>
#include <optional>
#include <cctype>
#include <sstream>
#include <cstring>
#include <limits>
#include <iterator>

namespace wowee {
namespace core {

void EntitySpawner::processAsyncCreatureResults(bool unlimited) {
    // Check completed async model loads and finalize on main thread (GPU upload + instance creation).
    // Limit GPU model uploads per tick to avoid long main-thread stalls that can starve socket updates.
    // Even in unlimited mode (load screen), keep a small cap and budget to prevent multi-second stalls.
    static constexpr int kMaxModelUploadsPerTick = 1;
    static constexpr int kMaxModelUploadsPerTickWarmup = 1;
    static constexpr float kFinalizeBudgetMs = 2.0f;
    static constexpr float kFinalizeBudgetWarmupMs = 2.0f;
    const int maxUploadsThisTick = unlimited ? kMaxModelUploadsPerTickWarmup : kMaxModelUploadsPerTick;
    const float budgetMs = unlimited ? kFinalizeBudgetWarmupMs : kFinalizeBudgetMs;
    const auto tickStart = std::chrono::steady_clock::now();
    int modelUploads = 0;

    for (auto it = asyncCreatureLoads_.begin(); it != asyncCreatureLoads_.end(); ) {
        if (std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - tickStart).count() >= budgetMs) {
            break;
        }

        if (!it->future.valid() ||
            it->future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }

        auto result = it->future.get();
        it = asyncCreatureLoads_.erase(it);
        asyncCreatureDisplayLoads_.erase(result.displayId);

        auto requested = requestedCreatureDisplayIds_.find(result.guid);
        if (requested == requestedCreatureDisplayIds_.end() ||
            requested->second != result.displayId) {
            // A VALUES update changed the display while this model was loading.
            // The replacement request is already queued; never instantiate stale
            // geometry (notably the lumberjack's log-carrying model while chopping).
            // Release the pending marker unless a replacement queue entry still
            // holds it - a stranded marker blocks the resync sweep forever.
            erasePendingGuidIfUnqueued(result.guid);
            continue;
        }

        // Failures and cache hits need no GPU work - process them even when the
        // upload budget is exhausted. Previously the budget check was above this
        // point, blocking ALL ready futures (including zero-cost ones) after a
        // single upload, which throttled creature spawn throughput during world load.
        if (result.permanent_failure) {
            nonRenderableCreatureDisplayIds_.insert(result.displayId);
            creaturePermanentFailureGuids_.insert(result.guid);
            pendingCreatureSpawnGuids_.erase(result.guid);
            creatureSpawnRetryDeadlines_.erase(result.guid);
            continue;
        }
        if (!result.valid || !result.model) {
            pendingCreatureSpawnGuids_.erase(result.guid);
            creatureSpawnRetryDeadlines_.erase(result.guid);
            continue;
        }

        // Another async result may have already uploaded this displayId while this
        // task was still running; in that case, skip duplicate GPU upload.
        if (displayIdModelCache_.find(result.displayId) != displayIdModelCache_.end()) {
            pendingCreatureSpawnGuids_.erase(result.guid);
            creatureSpawnRetryDeadlines_.erase(result.guid);
            if (!creatureInstances_.count(result.guid) &&
                !creaturePermanentFailureGuids_.count(result.guid)) {
                PendingCreatureSpawn s{};
                s.guid = result.guid;
                s.displayId = result.displayId;
                s.x = result.x;
                s.y = result.y;
                s.z = result.z;
                s.orientation = result.orientation;
                s.scale = result.scale;
                pendingCreatureSpawns_.push_back(s);
                pendingCreatureSpawnGuids_.insert(result.guid);
            }
            continue;
        }

        // Only actual GPU uploads count toward the per-tick budget.
        if (modelUploads >= maxUploadsThisTick) {
            // Re-queue this result - it needs a GPU upload but we're at budget.
            // Push a new pending spawn so it's retried next frame.
            pendingCreatureSpawnGuids_.erase(result.guid);
            creatureSpawnRetryDeadlines_.erase(result.guid);
            PendingCreatureSpawn s{};
            s.guid = result.guid;
            s.displayId = result.displayId;
            s.x = result.x; s.y = result.y; s.z = result.z;
            s.orientation = result.orientation;
            s.scale = result.scale;
            pendingCreatureSpawns_.push_back(s);
            pendingCreatureSpawnGuids_.insert(result.guid);
            continue;
        }

        // Model parsed on background thread - upload to GPU on main thread.
        auto* charRenderer = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
        if (!charRenderer) {
            pendingCreatureSpawnGuids_.erase(result.guid);
            continue;
        }

        // Count upload attempts toward the frame budget even if upload fails.
        // Otherwise repeated failures can consume an unbounded amount of frame time.
        modelUploads++;

        // Upload model to GPU (must happen on main thread)
        // Use pre-decoded BLP cache to skip main-thread texture decode
        auto uploadStart = std::chrono::steady_clock::now();
        charRenderer->setPredecodedBLPCache(&result.predecodedTextures);
        // One parsed model per file (the worker's parse is the full one: M2,
        // .skin, every .anim) - another display of the same file keeps it.
        if (!charRenderer->loadModel(rendering::CharacterRenderer::shareModel(
                                         getModelPathForDisplayId(result.displayId), std::move(result.model)),
                                     result.modelId)) {
            charRenderer->setPredecodedBLPCache(nullptr);
            nonRenderableCreatureDisplayIds_.insert(result.displayId);
            creaturePermanentFailureGuids_.insert(result.guid);
            pendingCreatureSpawnGuids_.erase(result.guid);
            creatureSpawnRetryDeadlines_.erase(result.guid);
            continue;
        }
        charRenderer->setPredecodedBLPCache(nullptr);
        {
            auto uploadEnd = std::chrono::steady_clock::now();
            float uploadMs = std::chrono::duration<float, std::milli>(uploadEnd - uploadStart).count();
            if (uploadMs > 100.0f) {
                LOG_WARNING("charRenderer->loadModel took ", uploadMs, "ms displayId=", result.displayId,
                            " preDecoded=", result.predecodedTextures.size());
            }
        }
        // Save remaining pre-decoded textures (display skins) for spawnOnlineCreature.
        // Not once the display's skins are applied: applyCreatureDisplayTextures,
        // the only reader, runs once per display, so they would wait for ever.
        if (!result.predecodedTextures.empty() && !displayIdTexturesApplied_.count(result.displayId)) {
            displayIdPredecodedTextures_[result.displayId] = std::move(result.predecodedTextures);
        }
        displayIdModelCache_[result.displayId] = result.modelId;
        charRenderer->setModelEvictable(result.modelId, true);
        pendingCreatureSpawnGuids_.erase(result.guid);
        creatureSpawnRetryDeadlines_.erase(result.guid);

        // Re-queue as a normal pending spawn - model is now cached, so sync spawn is fast
        // (only creates instance + applies textures, no file I/O).
        if (!creatureInstances_.count(result.guid) &&
            !creaturePermanentFailureGuids_.count(result.guid)) {
            PendingCreatureSpawn s{};
            s.guid = result.guid;
            s.displayId = result.displayId;
            s.x = result.x;
            s.y = result.y;
            s.z = result.z;
            s.orientation = result.orientation;
            s.scale = result.scale;
            pendingCreatureSpawns_.push_back(s);
            pendingCreatureSpawnGuids_.insert(result.guid);
        }
    }
}

void EntitySpawner::processAsyncNpcCompositeResults(bool unlimited) {
    // Every texture this loop loads or composites goes through immediateSubmit,
    // which submits and then blocks on a fence - unless a batch is open, in
    // which case it records and returns. loadModel and processPendingNormalMaps
    // already open one; this path did not, so each texture was a full GPU
    // round-trip and one NPC's skin was dozens of them back to back.
    //
    // That is what the 2 ms budget could not catch: it gates whether a new item
    // starts and cannot interrupt one already running. The stage was measured at
    // 406-675 ms against a 2 ms budget, and the device was lost inside one of
    // these waits.
    auto* batchCtx = renderer_ ? renderer_->getVkContext() : nullptr;
    if (batchCtx) batchCtx->beginUploadBatch();
    struct BatchGuard {
        rendering::VkContext* ctx;
        ~BatchGuard() { if (ctx) ctx->endUploadBatchSync(); }
    } batchGuard{batchCtx};

    auto* charRenderer = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    if (!charRenderer) return;

    // Budget: 2ms per frame to avoid stalling when many NPCs complete skin compositing
    // simultaneously. In unlimited mode (load screen), process everything without cap.
    static constexpr float kCompositeBudgetMs = 2.0f;
    auto startTime = std::chrono::steady_clock::now();

    for (auto it = asyncNpcCompositeLoads_.begin(); it != asyncNpcCompositeLoads_.end(); ) {
        if (!unlimited) {
            float elapsed = std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - startTime).count();
            if (elapsed >= kCompositeBudgetMs) break;
        }
        if (!it->future.valid() ||
            it->future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        auto result = it->future.get();
        it = asyncNpcCompositeLoads_.erase(it);

        const auto& info = result.info;

        // Set pre-decoded cache so texture loads skip synchronous BLP decode
        charRenderer->setPredecodedBLPCache(&result.predecodedTextures);

        // --- Apply skin to type-1 slots ---
        rendering::VkTexture* skinTex = nullptr;

        if (info.hasBakedSkin) {
            // Baked skin: load from pre-decoded cache
            skinTex = charRenderer->loadTexture(info.bakedSkinPath);
        }

        if (info.hasComposite) {
            // Composite with face/underwear/equipment regions on top of base skin
            rendering::VkTexture* compositeTex = nullptr;
            for (const auto& [path, lower] : info.faceLayers) charRenderer->setFaceRegionLayer(path, lower);
            if (!info.regionLayers.empty()) {
                compositeTex = charRenderer->compositeWithRegions(info.basePath,
                    info.overlayPaths, info.regionLayers);
            } else if (!info.overlayPaths.empty()) {
                std::vector<std::string> skinLayers;
                skinLayers.push_back(info.basePath);
                for (const auto& op : info.overlayPaths) skinLayers.push_back(op);
                compositeTex = charRenderer->compositeTextures(skinLayers);
            }
            if (compositeTex) skinTex = compositeTex;
        } else if (info.hasSimpleSkin) {
            // Simple skin: just base texture, no compositing
            auto* baseTex = charRenderer->loadTexture(info.basePath);
            if (baseTex) skinTex = baseTex;
        }

        if (skinTex) {
            for (uint32_t slot : info.skinTextureSlots) {
                charRenderer->setModelTexture(info.modelId, slot, skinTex);
            }
        }

        // --- Apply hair texture to type-6 slots ---
        if (!info.hairTexturePath.empty()) {
            rendering::VkTexture* hairTex = charRenderer->loadTexture(info.hairTexturePath);
            rendering::VkTexture* whTex = charRenderer->loadTexture("");
            if (hairTex && hairTex != whTex) {
                for (uint32_t slot : info.hairTextureSlots) {
                    charRenderer->setModelTexture(info.modelId, slot, hairTex);
                }
            }
        } else if (info.useBakedForHair && skinTex) {
            // Bald NPC: use skin/baked texture for scalp cap
            for (uint32_t slot : info.hairTextureSlots) {
                charRenderer->setModelTexture(info.modelId, slot, skinTex);
            }
        }

        charRenderer->setPredecodedBLPCache(nullptr);
    }
}

void EntitySpawner::processCreatureSpawnQueue(bool unlimited) {
    auto startTime = std::chrono::steady_clock::now();
    // Budget: max 2ms per frame for creature spawning to prevent stutter.
    // In unlimited mode (load screen), process everything without budget cap.
    static constexpr float kSpawnBudgetMs = 2.0f;
    // Behind the loading screen (dressPrefetchBypass_) a pass may take
    // longer and spawn more: the warmup calls this back to back, and each
    // call also runs every other queue of update() around it.
    const bool loadingScreen = dressPrefetchBypass_;
    const float spawnBudgetMs = loadingScreen ? 8.0f : kSpawnBudgetMs;
    const int maxSpawnsThisCall = loadingScreen ? 16 : MAX_SPAWNS_PER_FRAME;

    // First, finalize any async model loads that completed on background threads.
    processAsyncCreatureResults(unlimited);
    {
        auto now = std::chrono::steady_clock::now();
        float asyncMs = std::chrono::duration<float, std::milli>(now - startTime).count();
        if (asyncMs > 100.0f) {
            LOG_WARNING("processAsyncCreatureResults took ", asyncMs, "ms");
        }
    }

    if (pendingCreatureSpawns_.empty()) return;
    if (!creatureLookupsBuilt_) {
        buildCreatureDisplayLookups();
        if (!creatureLookupsBuilt_) return;
    }

    int processed = 0;
    int asyncLaunched = 0;
    size_t rotationsLeft = pendingCreatureSpawns_.size();
    while (!pendingCreatureSpawns_.empty() &&
           (unlimited || processed < maxSpawnsThisCall) &&
           rotationsLeft > 0) {
        // Check time budget every iteration (including first - async results may
        // have already consumed the budget via GPU model uploads).
        if (!unlimited) {
            auto now = std::chrono::steady_clock::now();
            float elapsedMs = std::chrono::duration<float, std::milli>(now - startTime).count();
            if (elapsedMs >= spawnBudgetMs) break;
        }

        PendingCreatureSpawn s = pendingCreatureSpawns_.front();
        pendingCreatureSpawns_.pop_front();

        auto requested = requestedCreatureDisplayIds_.find(s.guid);
        if (requested == requestedCreatureDisplayIds_.end() ||
            requested->second != s.displayId) {
            // Stale entry superseded by a newer display request for this guid.
            erasePendingGuidIfUnqueued(s.guid);
            continue;
        }

        if (nonRenderableCreatureDisplayIds_.count(s.displayId)) {
            pendingCreatureSpawnGuids_.erase(s.guid);
            creatureSpawnRetryDeadlines_.erase(s.guid);
            processed++;
            rotationsLeft = pendingCreatureSpawns_.size();
            continue;
        }

        const bool needsNewModel = (displayIdModelCache_.find(s.displayId) == displayIdModelCache_.end());

        // For new models: launch async load on background thread instead of blocking.
        if (needsNewModel) {
            // Keep exactly one background load per displayId. Additional spawns for
            // the same displayId stay queued and will spawn once cache is populated.
            if (asyncCreatureDisplayLoads_.count(s.displayId)) {
                pendingCreatureSpawns_.push_back(s);
                rotationsLeft--;
                continue;
            }

            const int maxAsync = (unlimited || loadingScreen) ? (MAX_ASYNC_CREATURE_LOADS * 4)
                                                              : MAX_ASYNC_CREATURE_LOADS;
            if (static_cast<int>(asyncCreatureLoads_.size()) + asyncLaunched >= maxAsync) {
                // Too many in-flight - defer to next frame
                pendingCreatureSpawns_.push_back(s);
                rotationsLeft--;
                continue;
            }

            std::string m2Path = getModelPathForDisplayId(s.displayId);
            if (m2Path.empty()) {
                nonRenderableCreatureDisplayIds_.insert(s.displayId);
                creaturePermanentFailureGuids_.insert(s.guid);
                pendingCreatureSpawnGuids_.erase(s.guid);
                creatureSpawnRetryDeadlines_.erase(s.guid);
                processed++;
                rotationsLeft = pendingCreatureSpawns_.size();
                continue;
            }

            // Check for invisible stalkers
            {
                std::string lowerPath = m2Path;
                std::transform(lowerPath.begin(), lowerPath.end(), lowerPath.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (rendering::isHelperCreatureModel(lowerPath)) {
                    nonRenderableCreatureDisplayIds_.insert(s.displayId);
                    creaturePermanentFailureGuids_.insert(s.guid);
                    pendingCreatureSpawnGuids_.erase(s.guid);
                    processed++;
                    rotationsLeft = pendingCreatureSpawns_.size();
                    continue;
                }
            }

            // Launch async M2 load - file I/O and parsing happen off the main thread.
            uint32_t modelId = nextCreatureModelId_++;
            auto* am = assetManager_;

            // Collect display skin texture paths for background pre-decode
            std::vector<std::string> displaySkinPaths;
            size_t directSkinCount = 0;
            // With texture compression on, CharacterRenderer::loadTexture
            // uploads a file's own BC blocks and threw a worker's decoded
            // pixels away (reading the file again on this thread). The worker
            // reads the blocks itself for what is uploaded directly - never a
            // magenta-keyed path or a composite input, which need pixels.
            const bool workerBlocks = [this] {
                auto* cr = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
                return cr && cr->textureCompressionActive();
            }();
            {
                auto itDD = displayDataMap_.find(s.displayId);
                if (itDD != displayDataMap_.end()) {
                    std::string modelDir;
                    size_t lastSlash = m2Path.find_last_of("\\/");
                    if (lastSlash != std::string::npos) modelDir = m2Path.substr(0, lastSlash + 1);

                    auto resolveForAsync = [&](const std::string& skinField) {
                        if (skinField.empty()) return;
                        std::string raw = skinField;
                        std::replace(raw.begin(), raw.end(), '/', '\\');
                        while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front()))) raw.erase(raw.begin());
                        while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back()))) raw.pop_back();
                        if (raw.empty()) return;
                        bool hasExt = raw.size() >= 4 && raw.substr(raw.size()-4) == ".blp";
                        bool hasDir = raw.find('\\') != std::string::npos;
                        std::vector<std::string> candidates;
                        if (hasDir) {
                            candidates.push_back(raw);
                            if (!hasExt) candidates.push_back(raw + ".blp");
                        } else {
                            candidates.push_back(modelDir + raw);
                            if (!hasExt) candidates.push_back(modelDir + raw + ".blp");
                            candidates.push_back(raw);
                            if (!hasExt) candidates.push_back(raw + ".blp");
                        }
                        for (const auto& c : candidates) {
                            if (am->fileExists(c)) { displaySkinPaths.push_back(c); return; }
                        }
                    };
                    resolveForAsync(itDD->second.skin1);
                    resolveForAsync(itDD->second.skin2);
                    resolveForAsync(itDD->second.skin3);
                    // Those three go up as they are; what follows (the humanoid
                    // bake, CharSections, equipment regions) is composited.
                    directSkinCount = displaySkinPaths.size();

                    // Pre-decode humanoid NPC textures (bake, skin, face, underwear, hair, equipment)
                    if (itDD->second.extraDisplayId != 0) {
                        auto itHE = humanoidExtraMap_.find(itDD->second.extraDisplayId);
                        if (itHE != humanoidExtraMap_.end()) {
                            const auto& he = itHE->second;
                            // Baked texture
                            if (!he.bakeName.empty()) {
                                displaySkinPaths.push_back("Textures\\BakedNpcTextures\\" + he.bakeName);
                            }
                            // CharSections, through the one reader in
                            // pipeline/char_sections.hpp. This was a fifth
                            // hand-written copy of that scan, and a prefetch
                            // that names different paths than the spawn will
                            // ask for is a prefetch that does nothing - it
                            // never collected the skin row's second texture,
                            // so the head detail sheet was always decoded on
                            // the main thread at spawn time.
                            auto csDbc = am->loadDBC("CharSections.dbc");
                            if (csDbc) {
                                const auto* csL = pipeline::getActiveDBCLayout()
                                    ? pipeline::getActiveDBCLayout()->getLayout("CharSections") : nullptr;
                                const auto csF = pipeline::detectCharSectionsFields(csDbc.get(), csL);
                                pipeline::CharacterAppearance who;
                                who.raceId = he.raceId;
                                who.sexId = he.sexId;
                                who.skinId = he.skinId;
                                who.faceId = he.faceId;
                                who.hairStyleId = he.hairStyleId;
                                who.hairColorId = he.hairColorId;
                                who.facialHairId = he.facialHairId;
                                // With the same existence check the spawn uses:
                                // the underwear rows name art that was never
                                // shipped - every Broken male torso among it -
                                // and without the check this prefetched a file
                                // the spawn never asks for, and warned that it
                                // was missing.
                                const auto sections = pipeline::resolveCharacterSections(
                                    csDbc.get(), csF, who,
                                    [](const std::string& path, void* ctx) {
                                        return static_cast<pipeline::AssetManager*>(ctx)->fileExists(path);
                                    },
                                    am);
                                for (const std::string* path : {&sections.bodySkin, &sections.skinExtra,
                                                                &sections.faceLower, &sections.faceUpper,
                                                                &sections.facialLower, &sections.facialUpper,
                                                                &sections.scalpLower, &sections.scalpUpper,
                                                                &sections.hair}) {
                                    if (path->empty()) continue;
                                    // The hair row keeps its name whether or
                                    // not the file exists; every Tauren row
                                    // names one no 3.3.5a archive has, and the
                                    // spawn no longer asks for those (see
                                    // applyHumanoidInstanceOverrides).
                                    if (path == &sections.hair && !am->fileExists(*path)) continue;
                                    displaySkinPaths.push_back(*path);
                                }
                                for (const auto& uw : sections.underwear) displaySkinPaths.push_back(uw);
                            }
                            // Equipment region textures: the character
                            // component's (0x004f2880), CreatureDisplayInfoExtra's
                            // shirt to tabard as its items 2 to 9.
                            auto idiDbc = am->loadDBC("ItemDisplayInfo.dbc");
                            if (idiDbc) {
                                std::vector<core::ComponentItem> componentItems;
                                for (int eqSlot = 2; eqSlot <= 9; ++eqSlot) {
                                    const uint32_t did = he.equipDisplayId[eqSlot];
                                    if (did != 0) componentItems.push_back({core::componentItemForNpcSlot(eqSlot), did});
                                }
                                for (auto& layer : core::characterComponentLayers(*am, *idiDbc, componentItems,
                                                                                  he.sexId == 1, std::nullopt)) {
                                    displaySkinPaths.push_back(std::move(layer.second));
                                }
                            }
                        }
                    }
                }
            }

            AsyncCreatureLoad load;
            load.future = std::async(std::launch::async,
                [am, m2Path, modelId, s, skinPaths = std::move(displaySkinPaths), directSkinCount,
                 workerBlocks]() -> PreparedCreatureModel {
                    PreparedCreatureModel result;
                    result.guid = s.guid;
                    result.displayId = s.displayId;
                    result.modelId = modelId;
                    result.x = s.x;
                    result.y = s.y;
                    result.z = s.z;
                    result.orientation = s.orientation;
                    result.scale = s.scale;

                    auto m2Data = am->readFile(m2Path);
                    if (m2Data.empty()) {
                        result.permanent_failure = true;
                        return result;
                    }

                    auto model = std::make_shared<pipeline::M2Model>(pipeline::M2Loader::load(m2Data));
                    if (model->name.empty()) model->name = m2Path;
                    // Emitters alone are a model (hasDrawableContent): the
                    // marshes' gas clouds have no vertex.
                    if (!model->hasContent()) {
                        LOG_WARNING("Creature model parsed to nothing: displayId=",
                                    s.displayId, " ", m2Path, " (", m2Data.size(), " bytes)");
                        result.permanent_failure = true;
                        return result;
                    }
                    // What was actually read off disk for this display, and how
                    // big it is. A path that resolves to the model wanted and a
                    // model that is drawn are two different claims, and only the
                    // second one is what is on screen.
                    {
                        std::string lower = m2Path;
                        std::transform(lower.begin(), lower.end(), lower.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        // Every humanoid NPC in the world announced itself
                        // here, which is thirty-nine lines a session saying a
                        // model loaded correctly. At debug: the log carries
                        // warnings and above, and what belongs there is what
                        // went wrong.
                        if (lower.rfind("character\\", 0) == 0) {
                            LOG_DEBUG("Humanoid NPC model loaded: displayId=", s.displayId,
                                      " ", m2Path, " vertices=", model->vertices.size(),
                                      " bones=", model->bones.size(),
                                      " submeshes=", model->batches.size());
                        }
                    }

                    // Load skin file
                    if (model->version >= 264) {
                        std::string skinPath = pipeline::skinPathForM2(m2Path);
                        auto skinData = am->readFile(skinPath);
                        if (!skinData.empty()) {
                            pipeline::M2Loader::loadSkin(skinData, *model);
                        }
                    }

                    // This runs on a background thread, so every external
                    // sequence can be loaded.
                    pipeline::loadExternalAnimations(*am, m2Path, m2Data, *model);

                    // Pre-decode model textures on background thread
                    for (const auto& tex : model->textures) {
                        if (tex.filename.empty()) continue;
                        std::string texKey = tex.filename;
                        std::replace(texKey.begin(), texKey.end(), '/', '\\');
                        std::transform(texKey.begin(), texKey.end(), texKey.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (result.predecodedTextures.find(texKey) != result.predecodedTextures.end()) continue;
                        auto blp = am->loadTexture(
                            texKey, workerBlocks && !rendering::CharacterRenderer::takesMagentaKey(texKey));
                        if (blp.isValid()) {
                            result.predecodedTextures[texKey] = std::move(blp);
                        }
                    }

                    // Pre-decode display skin textures (skin1/skin2/skin3 from CreatureDisplayInfo)
                    for (size_t i = 0; i < skinPaths.size(); ++i) {
                        std::string key = skinPaths[i];
                        std::replace(key.begin(), key.end(), '/', '\\');
                        std::transform(key.begin(), key.end(), key.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (result.predecodedTextures.count(key)) continue;
                        const bool blocks = workerBlocks && i < directSkinCount &&
                                            !rendering::CharacterRenderer::takesMagentaKey(key);
                        auto blp = am->loadTexture(key, blocks);
                        if (blp.isValid()) {
                            result.predecodedTextures[key] = std::move(blp);
                        }
                    }

                    result.model = std::move(model);
                    result.valid = true;
                    return result;
                });
            asyncCreatureLoads_.push_back(std::move(load));
            asyncCreatureDisplayLoads_.insert(s.displayId);
            asyncLaunched++;
            // Don't erase from pendingCreatureSpawnGuids_ - the async result handler will do it
            rotationsLeft = pendingCreatureSpawns_.size();
            processed++;
            continue;
        }

        // Guard the invariant spawnOnlineCreature relies on: it will not load a model
        // itself, so a cache miss here must go back through the async path rather than
        // silently dropping the creature.
        if (displayIdModelCache_.find(s.displayId) == displayIdModelCache_.end()) {
            pendingCreatureSpawns_.push_back(s);
            rotationsLeft--;
            continue;
        }

        // What it wears is prepared off the main thread first; until then it
        // waits its turn again rather than spawning without it.
        if (!creatureDressPrepared(s.displayId)) {
            pendingCreatureSpawns_.push_back(s);
            rotationsLeft--;
            continue;
        }

        // Cached model - spawn is fast (no file I/O, just instance creation + texture setup)
        {
            auto spawnStart = std::chrono::steady_clock::now();
            spawnOnlineCreature(s.guid, s.displayId, s.x, s.y, s.z, s.orientation, s.scale);
            auto spawnEnd = std::chrono::steady_clock::now();
            float spawnMs = std::chrono::duration<float, std::milli>(spawnEnd - spawnStart).count();
            if (spawnMs > 100.0f) {
                LOG_WARNING("spawnOnlineCreature took ", spawnMs, "ms displayId=", s.displayId);
            }
        }
        pendingCreatureSpawnGuids_.erase(s.guid);

        // If spawn still failed, retry for a bounded wall-clock window. A frame
        // count made the timeout vary wildly with refresh rate and load stalls.
        if (!creatureInstances_.count(s.guid)) {
            if (creaturePermanentFailureGuids_.erase(s.guid) > 0) {
                creatureSpawnRetryDeadlines_.erase(s.guid);
                processed++;
                continue;
            }
            const auto now = std::chrono::steady_clock::now();
            const auto deadlineIt = creatureSpawnRetryDeadlines_.try_emplace(
                s.guid, now + CREATURE_SPAWN_RETRY_WINDOW).first;
            if (now < deadlineIt->second) {
                pendingCreatureSpawns_.push_back(s);
                pendingCreatureSpawnGuids_.insert(s.guid);
            } else {
                creatureSpawnRetryDeadlines_.erase(s.guid);
                const int used = ++creatureSpawnRetryWindowsUsed_[s.guid];
                if (used < MAX_CREATURE_SPAWN_RETRY_WINDOWS) {
                    // Another window rather than an abandonment. Nothing asks
                    // again once this queue lets go: the server does not
                    // re-send an object already in range, so the creature was
                    // simply missing from then on.
                    LOG_WARNING("Creature spawn still failing after retry window ",
                                used, " of ", MAX_CREATURE_SPAWN_RETRY_WINDOWS,
                                ": guid=0x", std::hex, s.guid, std::dec,
                                " displayId=", s.displayId, " - retrying");
                    pendingCreatureSpawns_.push_back(s);
                    pendingCreatureSpawnGuids_.insert(s.guid);
                } else {
                    creatureSpawnRetryWindowsUsed_.erase(s.guid);
                    LOG_WARNING("Dropping creature spawn after ",
                                MAX_CREATURE_SPAWN_RETRY_WINDOWS,
                                " retry windows: guid=0x",
                                std::hex, s.guid, std::dec,
                                " displayId=", s.displayId);
                }
            }
        } else {
            creatureSpawnRetryDeadlines_.erase(s.guid);
            creatureSpawnRetryWindowsUsed_.erase(s.guid);
        }
        rotationsLeft = pendingCreatureSpawns_.size();
        processed++;
    }
}

void EntitySpawner::processAsyncPlayerModelResults() {
    for (auto it = asyncPlayerModelLoads_.begin(); it != asyncPlayerModelLoads_.end(); ) {
        if (!it->second.valid() ||
            it->second.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        PreparedPlayerModel result = it->second.get();
        it = asyncPlayerModelLoads_.erase(it);

        auto* charRenderer = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
        if (!charRenderer) continue;
        if (!result.valid || !result.model) {
            LOG_WARNING("Player model failed to load: ", result.m2Path);
            failedPlayerModelKeys_.insert(result.cacheKey);
            continue;
        }

        // The upload is the one part that has to be here. The model is complete
        // before the renderer sees it, so no animation worker ever samples a
        // track that is still being filled in.
        const uint32_t modelId = nextPlayerModelId_++;
        // The same file as a humanoid NPC's display: one parsed model for both.
        if (!charRenderer->loadModel(rendering::CharacterRenderer::shareModel(result.m2Path, std::move(result.model)),
                                     modelId)) {
            LOG_WARNING("Player model failed to upload: ", result.m2Path);
            failedPlayerModelKeys_.insert(result.cacheKey);
            continue;
        }
        playerModelCache_[result.cacheKey] = modelId;
        // One upload a tick: it is the costly half, and the rest can wait for
        // the next frame.
        break;
    }
}

void EntitySpawner::processPlayerSpawnQueue() {
    processAsyncPlayerModelResults();
    if (pendingPlayerSpawns_.empty()) return;
    if (!assetManager_ || !assetManager_->isInitialized()) return;

    int processed = 0;
    // Each queued player is looked at once a tick at most: one still waiting on
    // its model goes to the back, and must not be met again in the same pass.
    size_t remaining = pendingPlayerSpawns_.size();
    while (remaining-- > 0 && !pendingPlayerSpawns_.empty() && processed < MAX_SPAWNS_PER_FRAME) {
        PendingPlayerSpawn s = pendingPlayerSpawns_.front();
        pendingPlayerSpawns_.pop_front();
        pendingPlayerSpawnGuids_.erase(s.guid);

        // Skip if already spawned (could have been spawned by a previous update this frame)
        if (playerInstances_.count(s.guid)) {
            processed++;
            continue;
        }

        const uint32_t cacheKey = playerModelCacheKey(s.raceId, s.genderId);
        if (readyPlayerModelId(cacheKey) == 0) {
            // A model that could not be read will not be read on a second try.
            if (failedPlayerModelKeys_.count(cacheKey)) {
                pendingOnlinePlayerEquipment_.erase(s.guid);
                continue;
            }
            if (!asyncPlayerModelLoads_.count(cacheKey)) {
                const std::string m2Path = game::getPlayerModelPath(
                    static_cast<game::Race>(s.raceId),
                    s.genderId == 1 ? game::Gender::FEMALE : game::Gender::MALE);
                if (m2Path.empty()) {
                    LOG_WARNING("Unknown race/gender for player guid 0x", std::hex, s.guid, std::dec,
                                " race=", static_cast<int>(s.raceId),
                                " gender=", static_cast<int>(s.genderId));
                    failedPlayerModelKeys_.insert(cacheKey);
                    pendingOnlinePlayerEquipment_.erase(s.guid);
                    continue;
                }
                if (static_cast<int>(asyncPlayerModelLoads_.size()) < MAX_ASYNC_PLAYER_MODEL_LOADS) {
                    auto* am = assetManager_;
                    asyncPlayerModelLoads_.emplace(cacheKey, std::async(std::launch::async,
                        [am, m2Path, cacheKey]() -> PreparedPlayerModel {
                            PreparedPlayerModel result;
                            result.cacheKey = cacheKey;
                            result.m2Path = m2Path;
                            auto model = std::make_shared<pipeline::M2Model>();
                            // Every sequence, not the handful a standing player
                            // needs: on a character model the attacks, casts,
                            // emotes and jump all live in .anim files, and a
                            // sequence without its file plays the bind pose.
                            if (pipeline::loadM2WithAllAnimations(*am, m2Path, *model)) {
                                result.model = std::move(model);
                                result.valid = true;
                            }
                            return result;
                        }));
                }
            }
            pendingPlayerSpawns_.push_back(s);
            pendingPlayerSpawnGuids_.insert(s.guid);
            continue;
        }

        spawnOnlinePlayer(s.guid, s.raceId, s.genderId, s.appearanceBytes, s.facialFeatures, s.x, s.y, s.z, s.orientation);
        // Apply any equipment updates that arrived before the player was spawned.
        auto pit = pendingOnlinePlayerEquipment_.find(s.guid);
        if (pit != pendingOnlinePlayerEquipment_.end()) {
            deferredEquipmentQueue_.emplace_back(s.guid, pit->second);
            pendingOnlinePlayerEquipment_.erase(pit);
        }
        processed++;
    }
}

std::vector<std::string> EntitySpawner::resolveEquipmentTexturePaths(uint64_t guid,
    const std::array<uint32_t, 19>& displayInfoIds,
    const std::array<uint8_t, 19>& /*inventoryTypes*/) const {
    std::vector<std::string> paths;

    auto it = onlinePlayerAppearance_.find(guid);
    if (it == onlinePlayerAppearance_.end()) return paths;
    const OnlinePlayerAppearanceState& st = it->second;

    // Add base skin + underwear paths
    if (!st.bodySkinPath.empty()) paths.push_back(st.bodySkinPath);
    for (const auto& up : st.underwearPaths) {
        if (!up.empty()) paths.push_back(up);
    }

    // Resolve equipment region texture paths (as setOnlinePlayerEquipment
    // layers them, 0x004f2880).
    auto displayInfoDbc = assetManager_->loadDBC("ItemDisplayInfo.dbc");
    if (!displayInfoDbc) return paths;
    std::vector<core::ComponentItem> componentItems;
    for (int s = 0; s < 19; s++) {
        if (displayInfoIds[s] != 0) componentItems.push_back({core::componentItemIndex(s), displayInfoIds[s]});
    }
    for (auto& layer : core::characterComponentLayers(*assetManager_, *displayInfoDbc, componentItems,
                                                      st.genderId == 1, std::nullopt)) {
        paths.push_back(std::move(layer.second));
    }
    return paths;
}

void EntitySpawner::processAsyncEquipmentResults() {
    for (auto it = asyncEquipmentLoads_.begin(); it != asyncEquipmentLoads_.end(); ) {
        if (!it->future.valid() ||
            it->future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        auto result = it->future.get();
        it = asyncEquipmentLoads_.erase(it);

        auto* charRenderer = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
        if (!charRenderer) continue;

        // Set pre-decoded cache so compositeWithRegions skips synchronous BLP decode
        charRenderer->setPredecodedBLPCache(&result.predecodedTextures);
        setOnlinePlayerEquipment(result.guid, result.displayInfoIds, result.inventoryTypes);
        charRenderer->setPredecodedBLPCache(nullptr);
    }
}

void EntitySpawner::processDeferredEquipmentQueue() {
    // First, finalize any completed async pre-decodes
    processAsyncEquipmentResults();

    if (deferredEquipmentQueue_.empty()) return;
    // Limit in-flight async equipment loads
    if (asyncEquipmentLoads_.size() >= 2) return;

    auto [guid, equipData] = deferredEquipmentQueue_.front();
    deferredEquipmentQueue_.erase(deferredEquipmentQueue_.begin());

    // Resolve all texture paths that compositeWithRegions will need
    auto texturePaths = resolveEquipmentTexturePaths(guid, equipData.first, equipData.second);

    if (texturePaths.empty()) {
        // No textures to pre-decode - just apply directly (fast path)
        LOG_WARNING("Equipment fast path for guid=0x", std::hex, guid, std::dec,
                    " (no textures to pre-decode)");
        setOnlinePlayerEquipment(guid, equipData.first, equipData.second);
        return;
    }
    LOG_DEBUG("Equipment async pre-decode for guid=0x", std::hex, guid, std::dec,
                " textures=", texturePaths.size());

    // Launch background BLP pre-decode
    auto* am = assetManager_;
    auto displayInfoIds = equipData.first;
    auto inventoryTypes = equipData.second;
    AsyncEquipmentLoad load;
    load.future = std::async(std::launch::async,
        [am, guid, displayInfoIds, inventoryTypes, paths = std::move(texturePaths)]() -> PreparedEquipmentUpdate {
            PreparedEquipmentUpdate result;
            result.guid = guid;
            result.displayInfoIds = displayInfoIds;
            result.inventoryTypes = inventoryTypes;
            for (const auto& path : paths) {
                std::string key = path;
                std::replace(key.begin(), key.end(), '/', '\\');
                std::transform(key.begin(), key.end(), key.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (result.predecodedTextures.count(key)) continue;
                auto blp = am->loadTexture(key);
                if (blp.isValid()) {
                    result.predecodedTextures[key] = std::move(blp);
                }
            }
            return result;
        });
    asyncEquipmentLoads_.push_back(std::move(load));
}

void EntitySpawner::processAsyncGameObjectResults() {
    for (auto it = asyncGameObjectLoads_.begin(); it != asyncGameObjectLoads_.end(); ) {
        if (!it->future.valid() ||
            it->future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }

        auto result = it->future.get();
        it = asyncGameObjectLoads_.erase(it);

        if (!result.valid || !result.isWmo || !result.wmoModel) {
            // Fallback: spawn via sync path (likely an M2 or failed WMO)
            spawnOnlineGameObject(result.guid, result.entry, result.displayId,
                                 result.x, result.y, result.z, result.orientation, result.scale);
            continue;
        }

        // WMO parsed on background thread - do GPU upload + instance creation on main thread
        auto* wmoRenderer = renderer_ ? renderer_->getWMORenderer() : nullptr;
        if (!wmoRenderer) continue;

        uint32_t modelId = 0;
        auto itCache = gameObjectDisplayIdWmoCache_.find(result.displayId);
        if (itCache == gameObjectDisplayIdWmoCache_.end()) {
            // Not uploaded yet: hand it to the incremental uploader rather than
            // pushing the whole model through here, which stalled the frame for
            // as long as 40ms on a transport. The spawn finishes in
            // finishWmoSpawn once every texture and group is up.
            PendingWmoUpload pending;
            pending.result = std::move(result);
            pending.modelId = nextGameObjectWmoModelId_++;
            pendingWmoUploads_.push_back(std::move(pending));
            continue;
        }
        modelId = itCache->second;

    finishWmoSpawn(result, modelId);
    }
}

// Creates the render instance and the transport/doodad follow-ups once a model
// is fully uploaded. Split out so both the cached path and the incremental
// uploader end the same way.
void EntitySpawner::finishWmoSpawn(const PreparedGameObjectWMO& result, uint32_t modelId) {
    auto* wmoRenderer = renderer_ ? renderer_->getWMORenderer() : nullptr;
    if (!wmoRenderer) return;

    // A destructible building's template, or its state, may have come while
    // its model was read: another look, again; else as the synchronous path.
    DestructibleLook look;
    const bool destructible = destructibleLook(result.guid, result.entry, look);
    if (destructible && look.display != 0 && look.display != result.displayId) {
        queueGameObjectSpawn(result.guid, result.entry, look.display, result.x, result.y, result.z,
                             result.orientation, result.scale);
        return;
    }
    if (destructible) noteDestructible(result.guid, look);

    glm::vec3 renderPos = core::coords::canonicalToRender(
        glm::vec3(result.x, result.y, result.z));
    // Drawn by its rotation, as the synchronous path draws it (0x00712ee0).
    uint32_t instanceId = wmoRenderer->createInstance(
        modelId, renderPos, gameObjectPlacement(result.guid, result.orientation), result.scale);
    if (instanceId == 0) return;

    gameObjectInstances_[result.guid] = {.modelId = modelId, .instanceId = instanceId, .isWmo = true,
                                         .scale = result.scale};
    if (destructible) spawnDestructibleDoodads(result.guid, result.modelPath);

    // The synchronous WMO path notifies TransportManager after creating the
    // render instance. Do the same here: unique/uncached transport WMOs (notably
    // the Kraken icebreaker) otherwise become visible but remain unregistered
    // and stationary forever.
    if (gameHandler_ && gameHandler_->isTransportGuid(result.guid)) {
        gameHandler_->notifyTransportSpawned(
            result.guid, result.entry, result.displayId,
            result.x, result.y, result.z, result.orientation);
    }

    queueWmoDoodads(result.guid, modelId, instanceId, glm::vec3(result.x, result.y, result.z), result.orientation,
                    result.modelPath);
}

// A game object's building has its doodad set 0 as any other (0x007bf740): the
// gunships' lamps and cannons, a tower's furniture. A destructible one's are its
// look's (spawnDestructibleDoodads).
void EntitySpawner::queueWmoDoodads(uint64_t guid, uint32_t modelId, uint32_t instanceId, const glm::vec3& at,
                                    float orientation, const std::string& modelPath) {
    auto* wmoRenderer = renderer_ ? renderer_->getWMORenderer() : nullptr;
    const auto* templates = wmoRenderer ? wmoRenderer->getDoodadTemplates(modelId) : nullptr;
    if (!templates || templates->empty() || destructibleRuns_.count(guid)) return;
    std::string lowerPath = modelPath;
    std::transform(lowerPath.begin(), lowerPath.end(), lowerPath.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    PendingTransportDoodadBatch batch;
    batch.guid = guid;
    batch.modelId = modelId;
    batch.instanceId = instanceId;
    batch.x = at.x;
    batch.y = at.y;
    batch.z = at.z;
    batch.orientation = orientation;
    batch.doodadBudget = templates->size();
    batch.transport = (gameHandler_ && gameHandler_->isTransportGuid(guid)) ||
                      lowerPath.find("transport") != std::string::npos;
    pendingTransportDoodadBatches_.push_back(batch);
}

// Uploads one pending model per frame under a budget, finishing its spawn when
// the last texture and group are in.
void EntitySpawner::processPendingWmoUploads() {
    if (pendingWmoUploads_.empty()) return;
    auto* wmoRenderer = renderer_ ? renderer_->getWMORenderer() : nullptr;
    if (!wmoRenderer) { pendingWmoUploads_.clear(); return; }

    constexpr float kUploadBudgetMs = 6.0f;
    // The player's own transport before the others.
    if (gameHandler_ && gameHandler_->hasPendingPlayerTransportWorldTransfer()) {
        const auto own = std::find_if(pendingWmoUploads_.begin(), pendingWmoUploads_.end(), [this](const auto& p) {
            return gameHandler_->awaitsTransport(p.result.guid, p.result.entry);
        });
        if (own != pendingWmoUploads_.end()) std::rotate(pendingWmoUploads_.begin(), own, std::next(own));
    }
    auto& pending = pendingWmoUploads_.front();

    wmoRenderer->setPredecodedBLPCache(&pending.result.predecodedTextures);
    const auto status = wmoRenderer->loadModelIncremental(
        *pending.result.wmoModel, pending.modelId, kUploadBudgetMs);
    wmoRenderer->setPredecodedBLPCache(nullptr);

    if (status == rendering::WMORenderer::ModelLoadResult::InProgress) return;

    if (status == rendering::WMORenderer::ModelLoadResult::Complete) {
        gameObjectDisplayIdWmoCache_[pending.result.displayId] = pending.modelId;
        finishWmoSpawn(pending.result, pending.modelId);
    } else {
        LOG_WARNING("Failed to load async gameobject WMO: ", pending.result.modelPath);
    }
    pendingWmoUploads_.erase(pendingWmoUploads_.begin());
}

void EntitySpawner::processAsyncGameObjectM2Results() {
    if (asyncGameObjectM2Loads_.empty()) return;
    // The GPU half of a prepared model is its upload, a millisecond or two;
    // at least one a call, then as many as fit in the budget.
    constexpr float kUploadBudgetMs = 2.0f;
    const auto start = std::chrono::steady_clock::now();
    bool uploadedOne = false;
    for (auto it = asyncGameObjectM2Loads_.begin(); it != asyncGameObjectM2Loads_.end(); ) {
        if (uploadedOne && std::chrono::duration<float, std::milli>(
                               std::chrono::steady_clock::now() - start).count() >= kUploadBudgetMs) {
            break;
        }
        if (!it->future.valid() ||
            it->future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        PreparedGameObjectM2 prepared = it->future.get();
        asyncGameObjectM2Displays_.erase(it->displayId);
        it = asyncGameObjectM2Loads_.erase(it);
        // The spawns that asked for it are still queued; with the model in the
        // cache they take the synchronous path, which is now only an instance.
        uploadGameObjectM2(prepared);
        uploadedOne = true;
    }
}

bool EntitySpawner::gameObjectShownByDifficulty(uint32_t entry) const {
    if (!gameHandler_) return true;
    const auto* info = gameHandler_->getCachedGameObjectInfo(entry);
    if (!info || !info->hasData || info->type != 31) return true;
    return gameHandler_->difficultyObjectShown(info->data[0], info->data[1]);
}

void EntitySpawner::updateDifficultyGameObjects() {
    if (!gameHandler_) return;
    const uint64_t key = gameHandler_->difficultyObjectsKey();
    if (key == difficultyObjectsKey_ && !difficultyObjectsDirty_) return;
    difficultyObjectsKey_ = key;
    difficultyObjectsDirty_ = false;
    // Shown now: back into the queue.
    for (auto it = difficultyHeldGameObjects_.begin(); it != difficultyHeldGameObjects_.end();) {
        if (gameObjectShownByDifficulty(it->second.entry)) {
            pendingGameObjectSpawns_.push_back(it->second);
            it = difficultyHeldGameObjects_.erase(it);
        } else {
            ++it;
        }
    }
    // Hidden now: the model goes, the record stays.
    std::vector<uint64_t> hide;
    for (const auto& [guid, rec] : gameObjectSpawnRecords_) {
        if (gameObjectInstances_.count(guid) && !gameObjectShownByDifficulty(rec.entry)) hide.push_back(guid);
    }
    for (uint64_t guid : hide) {
        const PendingGameObjectSpawn rec = gameObjectSpawnRecords_[guid];
        despawnGameObject(guid);
        difficultyHeldGameObjects_[guid] = rec;
        gameObjectSpawnRecords_[guid] = rec;
        LOG_INFO("GO ", guid, " (entry ", rec.entry, ") hidden at this difficulty");
    }
}

void EntitySpawner::processGameObjectSpawnQueue() {
    updateDifficultyGameObjects();
    // Finalize any completed async WMO loads first
    processAsyncGameObjectResults();
    // And the M2s prepared on workers.
    processAsyncGameObjectM2Results();
    // Then advance one in-progress upload, which may finish a spawn.
    processPendingWmoUploads();

    if (pendingGameObjectSpawns_.empty()) return;

    static int goQueueLogCounter = 0;
    if (++goQueueLogCounter % 60 == 1) {
        LOG_DEBUG("GO queue: ", pendingGameObjectSpawns_.size(), " pending, ",
                 gameObjectInstances_.size(), " spawned, ",
                 gameObjectDisplayIdFailedCache_.size(), " failed");
    }

    // Process spawns: cached WMOs and M2s go sync (cheap), uncached WMOs go async
    auto startTime = std::chrono::steady_clock::now();
    static constexpr float kBudgetMs = 2.0f;
    static constexpr int kMaxAsyncLoads = 2;
    // Models prepared at once on workers: more behind the loading screen,
    // where nothing competes with them.
    const size_t maxAsyncM2Loads = dressPrefetchBypass_ ? 12 : 4;
    // The player's own transport before the others: it is the ground it
    // stands on.
    if (gameHandler_ && gameHandler_->hasPendingPlayerTransportWorldTransfer()) {
        const auto own = std::find_if(
            pendingGameObjectSpawns_.begin(), pendingGameObjectSpawns_.end(),
            [this](const auto& p) { return gameHandler_->awaitsTransport(p.guid, p.entry); });
        if (own != pendingGameObjectSpawns_.end())
            std::rotate(pendingGameObjectSpawns_.begin(), own, std::next(own));
    }
    // A spawn waiting for its model goes to the back of the queue, so the
    // ones behind it are not held up; each may be passed over once a call.
    size_t rotationsLeft = pendingGameObjectSpawns_.size();

    while (!pendingGameObjectSpawns_.empty()) {
        float elapsedMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - startTime).count();
        if (elapsedMs >= kBudgetMs) break;

        auto& s = pendingGameObjectSpawns_.front();
        // A destructible building's model is its state's look's.
        if (DestructibleLook look; destructibleLook(s.guid, s.entry, look) && look.display != 0)
            s.displayId = look.display;
        gameObjectSpawnRecords_[s.guid] = s;
        // A DUNGEON_DIFFICULTY object for another difficulty: held back.
        if (!gameObjectShownByDifficulty(s.entry)) {
            difficultyHeldGameObjects_[s.guid] = s;
            pendingGameObjectSpawns_.pop_front();
            continue;
        }

        // Check if this is an uncached WMO that needs async loading
        std::string modelPath;
        if (gameObjectLookupsBuilt_) {
            // Check transport overrides first
            if (gameHandler_ && gameHandler_->isTransportGuid(s.guid)) {
                modelPath = transportModelPath(s.entry, s.displayId);
            }
            if (modelPath.empty())
                modelPath = getGameObjectModelPathForDisplayId(s.displayId);
        }

        std::string lowerPath = modelPath;
        std::transform(lowerPath.begin(), lowerPath.end(), lowerPath.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        bool isWmo = lowerPath.size() >= 4 && lowerPath.substr(lowerPath.size() - 4) == ".wmo";
        bool isCached = isWmo && gameObjectDisplayIdWmoCache_.count(s.displayId);

        if (isWmo && !isCached && !modelPath.empty() &&
            (static_cast<int>(asyncGameObjectLoads_.size()) < kMaxAsyncLoads ||
             (gameHandler_ && gameHandler_->awaitsTransport(s.guid, s.entry)))) {
            // Launch async WMO load - file I/O + parse on background thread
            auto* am = assetManager_;
            PendingGameObjectSpawn capture = s;
            std::string capturePath = modelPath;
            AsyncGameObjectLoad load;
            load.spawn = s;
            load.future = std::async(std::launch::async,
                [am, capture, capturePath]() -> PreparedGameObjectWMO {
                    ground_coming::debugDelay();
                    PreparedGameObjectWMO result;
                    result.guid = capture.guid;
                    result.entry = capture.entry;
                    result.displayId = capture.displayId;
                    result.x = capture.x;
                    result.y = capture.y;
                    result.z = capture.z;
                    result.orientation = capture.orientation;
                    result.scale = capture.scale;
                    result.modelPath = capturePath;
                    result.isWmo = true;

                    auto wmoData = am->readFile(capturePath);
                    if (wmoData.empty()) return result;

                    auto wmo = std::make_shared<pipeline::WMOModel>(
                        pipeline::WMOLoader::load(wmoData));

                    // Load groups
                    if (wmo->nGroups > 0) {
                        for (uint32_t gi = 0; gi < wmo->nGroups; gi++) {
                            for (const std::string& groupPath :
                                 pipeline::wmoGroupCandidates(capturePath, gi)) {
                                auto groupData = am->readFile(groupPath);
                                if (groupData.empty()) continue;
                                pipeline::WMOLoader::loadGroup(groupData, *wmo, gi);
                                break;
                            }
                        }
                    }

                    // Pre-decode WMO textures on background thread
                    for (const auto& texPath : wmo->textures) {
                        if (texPath.empty()) continue;
                        std::string texKey = texPath;
                        size_t nul = texKey.find('\0');
                        if (nul != std::string::npos) texKey.resize(nul);
                        std::replace(texKey.begin(), texKey.end(), '/', '\\');
                        std::transform(texKey.begin(), texKey.end(), texKey.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (texKey.empty()) continue;
                        // Convert to .blp extension
                        if (texKey.size() >= 4) {
                            std::string ext = texKey.substr(texKey.size() - 4);
                            if (ext == ".tga" || ext == ".dds") {
                                texKey = texKey.substr(0, texKey.size() - 4) + ".blp";
                            }
                        }
                        if (result.predecodedTextures.find(texKey) != result.predecodedTextures.end()) continue;
                        auto blp = am->loadTexture(texKey);
                        if (blp.isValid()) {
                            result.predecodedTextures[texKey] = std::move(blp);
                        }
                    }

                    result.wmoModel = wmo;
                    result.valid = true;
                    return result;
                });
            asyncGameObjectLoads_.push_back(std::move(load));
            pendingGameObjectSpawns_.erase(pendingGameObjectSpawns_.begin());
            continue;
        }

        // An uncached WMO that could not get an async slot must wait for one.
        // Falling through to the synchronous path here meant decoding its
        // textures on the main thread: measured at 35-51ms for a transport,
        // against this loop's 2ms budget. The async path pre-decodes them on a
        // worker, so waiting a frame for a free slot is far cheaper than doing
        // the work here. Only reachable when several uncached WMOs arrive at
        // once - a zone with a few ships in view does exactly that.
        if (isWmo && !isCached && !modelPath.empty()) {
            break;  // retry next frame, keeping queue order
        }

        // An M2 not loaded yet: read, parsed and decoded on a worker, the
        // spawn waiting at the back of the queue until the model is in.
        if (!isWmo && !modelPath.empty() && !gameObjectDisplayIdModelCache_.count(s.displayId) &&
            !gameObjectDisplayIdFailedCache_.count(s.displayId) && assetManager_) {
            if (!asyncGameObjectM2Displays_.count(s.displayId) &&
                asyncGameObjectM2Loads_.size() < maxAsyncM2Loads) {
                AsyncGameObjectM2Load load;
                load.displayId = s.displayId;
                load.future = std::async(std::launch::async,
                    [am = assetManager_, displayId = s.displayId, path = modelPath]() {
                        ground_coming::debugDelay();
                        return prepareGameObjectM2(*am, displayId, path);
                    });
                asyncGameObjectM2Loads_.push_back(std::move(load));
                asyncGameObjectM2Displays_.insert(s.displayId);
            }
            if (rotationsLeft == 0) break;
            --rotationsLeft;
            PendingGameObjectSpawn waiting = s;
            pendingGameObjectSpawns_.pop_front();
            pendingGameObjectSpawns_.push_back(waiting);
            continue;
        }

        // Cached WMO or M2 - spawn synchronously (cheap)
        spawnOnlineGameObject(s.guid, s.entry, s.displayId, s.x, s.y, s.z, s.orientation, s.scale);
        pendingGameObjectSpawns_.erase(pendingGameObjectSpawns_.begin());
    }
}

void EntitySpawner::processPendingTransportRegistrations() {
    if (pendingTransportRegistrations_.empty()) return;
    if (!gameHandler_ || !renderer_) return;

    auto* transportManager = gameHandler_->getTransportManager();
    if (!transportManager) return;

    auto startTime = std::chrono::steady_clock::now();
    static constexpr int kMaxRegistrationsPerFrame = 2;
    static constexpr float kRegistrationBudgetMs = 2.0f;
    int processed = 0;

    for (auto it = pendingTransportRegistrations_.begin();
         it != pendingTransportRegistrations_.end() && processed < kMaxRegistrationsPerFrame;) {
        float elapsedMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - startTime).count();
        if (elapsedMs >= kRegistrationBudgetMs) break;

        const PendingTransportRegistration pending = *it;
        auto goIt = gameObjectInstances_.find(pending.guid);
        if (goIt == gameObjectInstances_.end()) {
            // GO model spawns are budgeted per frame and often land AFTER the
            // transport registration is queued. Erasing on the first miss
            // silently raced the spawn queue and left transports (Deeprun
            // Tram cars) permanently unregistered. Retry until the instance
            // exists. Not given up on: a model that is slow to come is no
            // reason for the client to drop a transport the server sent -
            // only the server's removal takes the registration away
            // (despawnGameObject). Said once, after about thirty seconds.
            if (it->retryFrames < 1800) {
                ++it->retryFrames;
            } else if (it->retryFrames == 1800) {
                ++it->retryFrames;
                LOG_WARNING("TRANSPORT KEEP guid=0x", std::hex, pending.guid, std::dec,
                            " entry=", pending.entry, " displayId=", pending.displayId,
                            " reason=registration still waiting for its model after ~30s (kept, retrying)");
            }
            ++it;
            continue;
        }

        if (transportManager->getTransport(pending.guid)) {
            transportManager->rebindTransportInstance(
                pending.guid, goIt->second.instanceId, !goIt->second.isWmo, pending.displayId);
            transportManager->updateServerTransport(
                pending.guid, glm::vec3(pending.x, pending.y, pending.z), pending.orientation);
            it = pendingTransportRegistrations_.erase(it);
            continue;
        }

        const uint32_t wmoInstanceId = goIt->second.instanceId;
        LOG_DEBUG("Registering server transport: GUID=0x", std::hex, pending.guid, std::dec,
                 " entry=", pending.entry, " displayId=", pending.displayId, " wmoInstance=", wmoInstanceId,
                 " pos=(", pending.x, ", ", pending.y, ", ", pending.z, ")");

        // TransportAnimation.dbc is indexed by GameObject entry.
        uint32_t pathId = pending.entry;
        const bool preferServerData = gameHandler_->hasServerTransportUpdate(pending.guid);

        bool clientAnim = transportManager->isClientSideAnimation();
        LOG_DEBUG("Transport spawn callback: clientAnimation=", clientAnim,
                 " guid=0x", std::hex, pending.guid, std::dec,
                 " entry=", pending.entry, " pathId=", pathId,
                 " preferServer=", preferServerData);

        glm::vec3 canonicalSpawnPos(pending.x, pending.y, pending.z);
        // Elevators were in this list too - 807 and 808 are Gnomeregan's
        // lifts, 2454 the Searing Gorge scaffold cars, 1587 a GO named
        // "Elevator" - and being taken for a ship means the stricter
        // "must travel 25 units" check rejects their short vertical path.
        const bool shipOrZeppelinDisplay =
            game::isVehicleTransportDisplay(pending.displayId);
        bool hasUsablePath = transportManager->hasPathForEntry(pending.entry);
        if (shipOrZeppelinDisplay) {
            hasUsablePath = transportManager->hasUsableMovingPathForEntry(pending.entry, 25.0f);
        }

        LOG_DEBUG("Transport path check: entry=", pending.entry, " hasUsablePath=", hasUsablePath,
                 " preferServerData=", preferServerData, " shipOrZepDisplay=", shipOrZeppelinDisplay);

        if (preferServerData) {
            if (!hasUsablePath) {
                std::vector<glm::vec3> path = { canonicalSpawnPos };
                transportManager->loadPathFromNodes(pathId, path, false, 0.0f);
                LOG_DEBUG("Server-first strict registration: stationary fallback for GUID 0x",
                         std::hex, pending.guid, std::dec, " entry=", pending.entry);
            } else {
                LOG_DEBUG("Server-first transport registration: using entry DBC path for entry ", pending.entry);
            }
        } else if (!hasUsablePath) {
            bool allowZOnly = (pending.displayId == 455 || pending.displayId == 462);
            uint32_t inferredPath = transportManager->inferDbcPathForSpawn(
                canonicalSpawnPos, 1200.0f, allowZOnly);
            if (inferredPath != 0) {
                pathId = inferredPath;
                LOG_WARNING("Using inferred transport path ", pathId, " for entry ", pending.entry);
            } else {
                uint32_t remappedPath = transportManager->pickFallbackMovingPath(pending.entry, pending.displayId);
                if (remappedPath != 0) {
                    pathId = remappedPath;
                    LOG_WARNING("Using remapped fallback transport path ", pathId,
                             " for entry ", pending.entry, " displayId=", pending.displayId,
                             " (usableEntryPath=", transportManager->hasPathForEntry(pending.entry), ")");
                } else {
                    // DEBUG, not WARNING: TaxiPath-driven ships (Auberdine/Stormwind boats,
                    // etc.) legitimately have no TransportAnimation.dbc entry and hit this
                    // spawn-time fallback, then receive their real route via
                    // assignTaxiPathToTransport and sail normally - so this fired for boats
                    // that move fine and was misleading noise when scanning the log.
                    LOG_DEBUG("No TransportAnimation.dbc path for entry ", pending.entry,
                              " - transport will be stationary until a route is assigned");
                    std::vector<glm::vec3> path = { canonicalSpawnPos };
                    transportManager->loadPathFromNodes(pathId, path, false, 0.0f);
                }
            }
        } else {
            LOG_DEBUG("Using real transport path from TransportAnimation.dbc for entry ", pending.entry);
        }

        const bool isM2Transport = !goIt->second.isWmo;

        transportManager->registerTransport(pending.guid,
                                            wmoInstanceId,
                                            pathId,
                                            canonicalSpawnPos,
                                            pending.entry,
                                            pending.displayId,
                                            isM2Transport,
                                            pending.orientation);

        transportManager->updateServerTransport(
            pending.guid, glm::vec3(pending.x, pending.y, pending.z), pending.orientation);

        auto moveIt = pendingTransportMoves_.find(pending.guid);
        if (moveIt != pendingTransportMoves_.end()) {
            const PendingTransportMove latestMove = moveIt->second;
            transportManager->updateServerTransport(
                pending.guid, glm::vec3(latestMove.x, latestMove.y, latestMove.z), latestMove.orientation);
            LOG_DEBUG("Replayed queued transport move for GUID=0x", std::hex, pending.guid, std::dec,
                     " pos=(", latestMove.x, ", ", latestMove.y, ", ", latestMove.z,
                     ") orientation=", latestMove.orientation);
            pendingTransportMoves_.erase(moveIt);
        }

        // MO_TRANSPORT (type 15) boats route via their taxi path (data[0] ->
        // TaxiPathNode.dbc), which is a world-coordinate path and thus independent of
        // where the boat spawned. Assign it whenever the GO template is already cached
        // - not only for origin-spawned transports. Boats spawn at their dock (a
        // non-origin position), so the old origin gate here meant the cached path was
        // never applied and the boat fell back to an unrelated route. If the template
        // isn't cached yet, the GO-query response hook assigns it when it arrives.
        {
            auto goData = gameHandler_->getCachedGameObjectInfo(pending.entry);
            if (goData && goData->type == 15 && goData->hasData && goData->data[0] != 0) {
                uint32_t taxiPathId = goData->data[0];
                const uint32_t mapId = gameHandler_->getCurrentMapId();
                if (transportManager->hasTaxiPathForMap(taxiPathId, mapId)) {
                    // moveSpeed and accelRate, data1 and data2 (0x00711b50).
                    transportManager->assignTaxiPathToTransport(pending.entry, taxiPathId, mapId,
                                                                static_cast<float>(goData->data[1]),
                                                                static_cast<float>(goData->data[2]));
                    LOG_DEBUG("Assigned cached TaxiPathNode path for MO_TRANSPORT entry=", pending.entry,
                             " taxiPathId=", taxiPathId, " map=", mapId);
                }
            } else if (shipOrZeppelinDisplay && !goData) {
                // A zeppelin and a continent ship have no TransportAnimation.dbc
                // route; the GO template's taxiPathId is the only one there is.
                // Spawning before the query answers is normal and the hook picks
                // it up - but if the answer never comes, the transport is left
                // docked with nothing anywhere saying why. Said once per entry.
                static std::set<uint32_t> saidNoTemplate;
                if (saidNoTemplate.insert(pending.entry).second) {
                    LOG_WARNING("Transport entry=", pending.entry, " displayId=", pending.displayId,
                                " spawned before its GameObject template arrived - it stays docked"
                                " until the query answers with a taxiPathId");
                }
            }
        }

        if (auto* tr = transportManager->getTransport(pending.guid); tr) {
            if (pending.displayId == 3831u) {
                LOG_DEBUG("Deeprun tram registration complete: guid=0x", std::hex, pending.guid, std::dec,
                            " entry=", pending.entry,
                            " displayId=", pending.displayId,
                            " pathId=", tr->pathId,
                            " isM2=", tr->isM2,
                            " mode=", (tr->useClientAnimation ? "client" : "server"),
                            " serverUpdates=", tr->serverUpdateCount);
            } else {
                LOG_DEBUG("Transport registered: guid=0x", std::hex, pending.guid, std::dec,
                         " entry=", pending.entry, " displayId=", pending.displayId,
                         " pathId=", tr->pathId,
                         " mode=", (tr->useClientAnimation ? "client" : "server"),
                         " serverUpdates=", tr->serverUpdateCount);
            }

            glm::vec3 restoredWorldPosition(0.0f);
            const float facingBefore = gameHandler_->getMovementInfo().orientation;
            if (gameHandler_->completePlayerTransportWorldTransfer(
                    pending.guid, restoredWorldPosition)) {
                const glm::vec3 renderPosition =
                    core::coords::canonicalToRender(restoredWorldPosition);
                renderer_->getCharacterPosition() = renderPosition;
                // As it faces on the deck, which has turned with the hull.
                if (const float facing = gameHandler_->getMovementInfo().orientation; facing != facingBefore) {
                    const float yawDeg = core::coords::canonicalToCharacterYawDeg(facing);
                    const float turnDeg = glm::degrees(core::coords::normalizeAngleRad(
                        glm::radians(yawDeg - renderer_->getCharacterYaw())));
                    if (auto* camera = renderer_->getCameraController()) {
                        camera->turnWithVehicle(turnDeg);
                        camera->setFacingYaw(yawDeg);
                    }
                    renderer_->setCharacterYaw(yawDeg);
                    renderer_->snapCharacterBodyYaw();
                }
                if (auto* camera = renderer_->getCameraController()) {
                    camera->teleportTo(renderPosition, true);
                    camera->clearMovementInputs();
                    camera->suspendGravityFor(2.0f);
                    if (auto* followTarget = camera->getFollowTargetMutable()) {
                        *followTarget = renderPosition;
                    }
                }
            }
        } else {
            LOG_DEBUG("Transport registered: guid=0x", std::hex, pending.guid, std::dec,
                     " entry=", pending.entry, " displayId=", pending.displayId,
                     " (TransportManager instance missing)");
        }

        ++processed;
        it = pendingTransportRegistrations_.erase(it);
    }
}

void EntitySpawner::processPendingTransportDoodads() {
    if (pendingTransportDoodadBatches_.empty()) return;
    if (!renderer_ || !assetManager_) return;

    auto* wmoRenderer = renderer_->getWMORenderer();
    auto* m2Renderer = renderer_->getM2Renderer();
    if (!wmoRenderer || !m2Renderer) return;

    auto startTime = std::chrono::steady_clock::now();
    static constexpr float kDoodadBudgetMs = 4.0f;

    // Batch all GPU uploads into a single async command buffer submission so that
    // N doodads with multiple textures each don't each block on vkQueueSubmit +
    // vkWaitForFences. Without batching, 30+ doodads × several textures = hundreds
    // of sync GPU submits → the 490ms stall that preceded the VK_ERROR_DEVICE_LOST.
    auto* vkCtx = renderer_->getVkContext();
    if (vkCtx) vkCtx->beginUploadBatch();

    size_t budgetLeft = MAX_TRANSPORT_DOODADS_PER_FRAME;
    for (auto it = pendingTransportDoodadBatches_.begin();
         it != pendingTransportDoodadBatches_.end() && budgetLeft > 0;) {
        // Time budget check
        float elapsedMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - startTime).count();
        if (elapsedMs >= kDoodadBudgetMs) break;
        auto goIt = gameObjectInstances_.find(it->guid);
        if (goIt == gameObjectInstances_.end() || !goIt->second.isWmo ||
            goIt->second.instanceId != it->instanceId || goIt->second.modelId != it->modelId) {
            it = pendingTransportDoodadBatches_.erase(it);
            continue;
        }

        const auto* doodadTemplates = wmoRenderer->getDoodadTemplates(it->modelId);
        if (!doodadTemplates || doodadTemplates->empty()) {
            it = pendingTransportDoodadBatches_.erase(it);
            continue;
        }

        const size_t maxIndex = std::min(it->doodadBudget, doodadTemplates->size());
        while (it->nextIndex < maxIndex && budgetLeft > 0) {
            // Per-doodad time budget (each does synchronous file I/O + parse + GPU upload)
            float innerMs = std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - startTime).count();
            if (innerMs >= kDoodadBudgetMs) { budgetLeft = 0; break; }

            const auto& doodadTemplate = (*doodadTemplates)[it->nextIndex];
            it->nextIndex++;
            budgetLeft--;

            // Every failure below used to be a silent continue, so a transport
            // that lost a doodad lost it without a trace - the ship rendered,
            // minus its sails or its paddlewheel, and nothing said why. A v264
            // model carries no indices of its own, so a .skin that does not
            // resolve leaves isValid() false and drops the piece; that is the
            // one worth naming loudly.
            uint32_t doodadModelId = static_cast<uint32_t>(std::hash<std::string>{}(doodadTemplate.m2Path));
            if (!m2Renderer->hasModel(doodadModelId)) {
                auto m2Data = assetManager_->readFile(doodadTemplate.m2Path);
                if (m2Data.empty()) {
                    LOG_WARNING("Transport doodad missing: ", doodadTemplate.m2Path);
                    continue;
                }

                pipeline::M2Model m2Model = pipeline::M2Loader::load(m2Data);
                if (m2Model.name.empty()) m2Model.name = doodadTemplate.m2Path;
                std::string skinPath = pipeline::skinPathForM2(doodadTemplate.m2Path);
                std::vector<uint8_t> skinData = assetManager_->readFile(skinPath);
                if (!skinData.empty() && m2Model.version >= 264) {
                    pipeline::M2Loader::loadSkin(skinData, m2Model);
                } else if (skinData.empty() && m2Model.version >= 264) {
                    LOG_WARNING("Transport doodad ", doodadTemplate.m2Path, " is version ",
                                m2Model.version, " and its skin '", skinPath,
                                "' did not resolve - it has no indices and will be skipped");
                }
                if (!m2Model.hasDrawableContent()) {
                    LOG_WARNING("Transport doodad unusable: ", doodadTemplate.m2Path,
                                " version=", m2Model.version,
                                " verts=", m2Model.vertices.size(),
                                " indices=", m2Model.indices.size());
                    continue;
                }

                if (!m2Renderer->loadModel(std::move(m2Model), doodadModelId)) {
                    LOG_WARNING("Transport doodad failed to upload: ", doodadTemplate.m2Path);
                    continue;
                }
            }
            // Created at the origin and moved into place by the parent WMO's
            // transform, so its position here is a placeholder and must not be
            // deduplicated against - otherwise the second ship of a class is
            // handed the first ship's sails rather than getting its own, and
            // the thirteen barrels in a hold collapse into one barrel.
            uint32_t m2InstanceId = m2Renderer->createInstance(
                doodadModelId, glm::vec3(0.0f), glm::vec3(0.0f), 1.0f,
                /*allowPositionDedup=*/false);
            if (m2InstanceId == 0) {
                LOG_WARNING("Transport doodad got no instance: ", doodadTemplate.m2Path);
                continue;
            }
            // A moving hull's are not collided with; a building's are.
            m2Renderer->setSkipCollision(m2InstanceId, it->transport);
            // The WMO's doodads are map doodads (0x007bf740 -> 0x007bef40,
            // which registers 0x007bd5a0 for their events).
            m2Renderer->setInstanceEventOwner(m2InstanceId, rendering::m2_event::Owner::Doodad, 0);
            // Its owner, whose ObjectEffect state its $EWT/$EAC/$EMV/$EDC set.
            doodadOwnerGo_[m2InstanceId] = it->guid;
            if (doodadTemplate.interiorLit) {
                m2Renderer->setInstanceInteriorLight(m2InstanceId, doodadTemplate.interiorAmbient,
                                                     doodadTemplate.interiorDirect);
            }
            // Ship WMO children use the dedicated transport animation states:
            // 162=ShipStart, 163=ShipMoving, 164=ShipStop. Leaving them on the
            // first sequence freezes the icebreaker paddle (its sequence 0 is
            // static) and can leave the Bravery's sail rig in its furled pose.
            if (it->transport) m2Renderer->setInstanceAnimation(m2InstanceId, rendering::anim::SHIP_MOVING, true);
            std::string doodadPathLower = doodadTemplate.m2Path;
            std::transform(doodadPathLower.begin(), doodadPathLower.end(), doodadPathLower.begin(),
                [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            bool logMachinery = false;
            if (doodadPathLower.find("transportship_sails") != std::string::npos ||
                doodadPathLower.find("icebreaker_paddlewheel") != std::string::npos) {
                logMachinery = true;
            }

            wmoRenderer->addDoodadToInstance(it->instanceId, m2InstanceId, doodadTemplate.localTransform);
            if (logMachinery) {
                // Report where it actually ended up. "Spawned" only ever meant the
                // model parsed; it said nothing about whether the thing landed on
                // the ship or at the world origin.
                glm::vec3 where(0.0f);
                float radius = 0.0f;
                const bool haveBounds = m2Renderer->getInstanceBounds(m2InstanceId, where, radius);
                LOG_WARNING("Transport machinery spawned: ", doodadTemplate.m2Path,
                            " instance=", m2InstanceId,
                            " wmoInstance=", it->instanceId,
                            " hasShipMoving=", m2Renderer->hasAnimation(m2InstanceId, rendering::anim::SHIP_MOVING),
                            " bounds=", haveBounds,
                            " worldPos=(", where.x, ",", where.y, ",", where.z, ")",
                            " radius=", radius);
            }
            it->spawnedDoodads++;
        }

        if (it->nextIndex >= maxIndex) {
            if (it->spawnedDoodads > 0 && it->transport) {
                LOG_DEBUG("Spawned ", it->spawnedDoodads,
                         " transport doodads for WMO instance ", it->instanceId);
                glm::vec3 renderPos = core::coords::canonicalToRender(glm::vec3(it->x, it->y, it->z));
                glm::mat4 wmoTransform(1.0f);
                wmoTransform = glm::translate(wmoTransform, renderPos);
                // At its facing, as TransportManager draws the hull.
                wmoTransform = glm::rotate(wmoTransform, core::coords::canonicalToServerYaw(it->orientation),
                                           glm::vec3(0, 0, 1));
                wmoRenderer->setInstanceTransform(it->instanceId, wmoTransform);
            }
            it = pendingTransportDoodadBatches_.erase(it);
        } else {
            ++it;
        }
    }

    // Finalize the upload batch - submit all GPU copies in one shot (async, no wait).
    if (vkCtx) vkCtx->endUploadBatch();
}

void EntitySpawner::processPendingMount() {
    if (pendingMountDisplayId_ == 0) return;
    uint32_t mountDisplayId = pendingMountDisplayId_;
    pendingMountDisplayId_ = 0;
    // On it already - a mount transition handed the player over before the
    // server said so (0x00740450 does nothing for the same display) - or
    // on another, which goes first.
    if (mountInstanceId_ != 0) {
        if (mountDisplayId_ == mountDisplayId) return;
        // The old mount let go (0x00740450 -> 0x0073d940): its sound.
        playDismountSound(0, true);
        removeMountParticleTwin(mountInstanceId_);
        if (renderer_ && renderer_->getCharacterRenderer())
            renderer_->getCharacterRenderer()->removeInstance(mountInstanceId_);
        mountInstanceId_ = 0;
    }
    LOG_INFO("processPendingMount: loading displayId ", mountDisplayId);

    if (!renderer_ || !renderer_->getCharacterRenderer() || !assetManager_) return;
    auto* charRenderer = renderer_->getCharacterRenderer();

    std::string m2Path = getModelPathForDisplayId(mountDisplayId);
    if (m2Path.empty()) {
        LOG_WARNING("No model path for mount displayId ", mountDisplayId);
        return;
    }

    // Check model cache
    uint32_t modelId = 0;
    auto cacheIt = displayIdModelCache_.find(mountDisplayId);
    if (cacheIt != displayIdModelCache_.end()) {
        modelId = cacheIt->second;
        // A mount is loaded on the main thread: kept, not unloaded when idle.
        if (auto* cr = renderer_ ? renderer_->getCharacterRenderer() : nullptr) cr->setModelEvictable(modelId, false);
    } else {
        modelId = nextCreatureModelId_++;

        // Another display of the same file has it parsed whole already
        // (CharacterRenderer::shareModel): that one, not a second parse.
        auto shared = rendering::CharacterRenderer::sharedModel(m2Path);
        if (shared && !shared->hasContent()) {
            LOG_WARNING("Failed to parse mount M2: ", m2Path);
            return;
        }
        if (!shared) {
            auto m2Data = assetManager_->readFile(m2Path);
            if (m2Data.empty()) {
                LOG_WARNING("Failed to read mount M2: ", m2Path);
                return;
            }

            pipeline::M2Model model = pipeline::M2Loader::load(m2Data);
            if (model.name.empty()) model.name = m2Path;
            if (!model.hasContent()) {
                LOG_WARNING("Failed to parse mount M2: ", m2Path);
                return;
            }

            // Load skin file (only for WotLK M2s - vanilla has embedded skin)
            if (model.version >= 264) {
                std::string skinPath = pipeline::skinPathForM2(m2Path);
                auto skinData = assetManager_->readFile(skinPath);
                if (!skinData.empty()) {
                    pipeline::M2Loader::loadSkin(skinData, model);
                } else {
                    LOG_WARNING("Missing skin file for WotLK mount M2: ", skinPath);
                }
            }

            // Every external .anim, not just Stand/Walk/Run: a mount also
            // jumps, backs up, swims and rears, and those sequences sampled
            // the bind pose. A mount model has a few dozen at most, loaded once
            // per display; and the model is shared with every display of the
            // file (shareModel), which must not hold a trimmed copy.
            pipeline::loadExternalAnimations(*assetManager_, m2Path, m2Data, model);
            shared = rendering::CharacterRenderer::shareModel(
                m2Path, std::make_shared<const pipeline::M2Model>(std::move(model)));
        }

        if (!charRenderer->loadModel(std::move(shared), modelId)) {
            LOG_WARNING("Failed to load mount model: ", m2Path);
            return;
        }

        displayIdModelCache_[mountDisplayId] = modelId;
    }

    // Apply creature skin textures from CreatureDisplayInfo.dbc.
    // Re-apply even for cached models so transient failures can self-heal.
    std::string modelDir;
    size_t lastSlash = m2Path.find_last_of("\\/");
    if (lastSlash != std::string::npos) {
        modelDir = m2Path.substr(0, lastSlash + 1);
    }

    auto itDisplayData = displayDataMap_.find(mountDisplayId);
    bool haveDisplayData = false;
    CreatureDisplayData dispData{};
    if (itDisplayData != displayDataMap_.end()) {
        dispData = itDisplayData->second;
        haveDisplayData = true;
    } else {
        // Some taxi mount display IDs are sparse; recover skins by matching model path.
        std::string lowerMountPath = m2Path;
        std::transform(lowerMountPath.begin(), lowerMountPath.end(), lowerMountPath.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        int bestScore = -1;
        for (const auto& [dispId, data] : displayDataMap_) {
            auto pit = modelIdToPath_.find(data.modelId);
            if (pit == modelIdToPath_.end()) continue;
            std::string p = pit->second;
            std::transform(p.begin(), p.end(), p.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (p != lowerMountPath) continue;
            int score = 0;
            if (!data.skin1.empty()) {
                std::string p1 = modelDir + data.skin1 + ".blp";
                score += assetManager_->fileExists(p1) ? 30 : 3;
            }
            if (!data.skin2.empty()) {
                std::string p2 = modelDir + data.skin2 + ".blp";
                score += assetManager_->fileExists(p2) ? 20 : 2;
            }
            if (!data.skin3.empty()) {
                std::string p3 = modelDir + data.skin3 + ".blp";
                score += assetManager_->fileExists(p3) ? 10 : 1;
            }
            if (score > bestScore) {
                bestScore = score;
                dispData = data;
                haveDisplayData = true;
            }
        }
        if (haveDisplayData) {
            LOG_INFO("Recovered mount display data by model path for displayId=", mountDisplayId,
                     " skin1='", dispData.skin1, "' skin2='", dispData.skin2,
                     "' skin3='", dispData.skin3, "'");
        }
    }
    if (haveDisplayData) {
        // If this displayId has no skins, try to find another displayId for the same model with skins.
        if (dispData.skin1.empty() && dispData.skin2.empty() && dispData.skin3.empty()) {
            uint32_t sourceModelId = dispData.modelId;
            int bestScore = -1;
            for (const auto& [dispId, data] : displayDataMap_) {
                if (data.modelId != sourceModelId) continue;
                int score = 0;
                if (!data.skin1.empty()) {
                    std::string p = modelDir + data.skin1 + ".blp";
                    score += assetManager_->fileExists(p) ? 30 : 3;
                }
                if (!data.skin2.empty()) {
                    std::string p = modelDir + data.skin2 + ".blp";
                    score += assetManager_->fileExists(p) ? 20 : 2;
                }
                if (!data.skin3.empty()) {
                    std::string p = modelDir + data.skin3 + ".blp";
                    score += assetManager_->fileExists(p) ? 10 : 1;
                }
                if (score > bestScore) {
                    bestScore = score;
                    dispData = data;
                }
            }
            LOG_INFO("Mount skin fallback for displayId=", mountDisplayId,
                     " modelId=", sourceModelId, " skin1='", dispData.skin1,
                     "' skin2='", dispData.skin2, "' skin3='", dispData.skin3, "'");
        }
        const auto* md = charRenderer->getModelData(modelId);
        if (md) {
            LOG_INFO("Mount model textures: ", md->textures.size(), " slots, skin1='", dispData.skin1,
                     "' skin2='", dispData.skin2, "' skin3='", dispData.skin3, "'");
            for (size_t ti = 0; ti < md->textures.size(); ti++) {
                LOG_INFO("  tex[", ti, "] type=", md->textures[ti].type,
                         " filename='", md->textures[ti].filename, "'");
            }

            int replaced = 0;
            for (size_t ti = 0; ti < md->textures.size(); ti++) {
                const auto& tex = md->textures[ti];
                std::string texPath;
                if (tex.type == 11 && !dispData.skin1.empty()) {
                    texPath = modelDir + dispData.skin1 + ".blp";
                } else if (tex.type == 12 && !dispData.skin2.empty()) {
                    texPath = modelDir + dispData.skin2 + ".blp";
                } else if (tex.type == 13 && !dispData.skin3.empty()) {
                    texPath = modelDir + dispData.skin3 + ".blp";
                }
                if (!texPath.empty()) {
                    rendering::VkTexture* skinTex = charRenderer->loadTexture(texPath);
                    if (skinTex) {
                        charRenderer->setModelTexture(modelId, static_cast<uint32_t>(ti), skinTex);
                        LOG_INFO("  Applied skin texture slot ", ti, ": ", texPath);
                        replaced++;
                    } else {
                        LOG_WARNING("  Failed to load skin texture slot ", ti, ": ", texPath);
                    }
                }
            }

            // Force skin textures onto type-0 (hardcoded) slots that have no filename
            if (replaced == 0) {
                for (size_t ti = 0; ti < md->textures.size(); ti++) {
                    const auto& tex = md->textures[ti];
                    if (tex.type == 0 && tex.filename.empty()) {
                        // Empty hardcoded slot - try skin1 then skin2
                        std::string texPath;
                        if (!dispData.skin1.empty() && replaced == 0) {
                            texPath = modelDir + dispData.skin1 + ".blp";
                        } else if (!dispData.skin2.empty()) {
                            texPath = modelDir + dispData.skin2 + ".blp";
                        }
                        if (!texPath.empty()) {
                            rendering::VkTexture* skinTex = charRenderer->loadTexture(texPath);
                            if (skinTex) {
                                charRenderer->setModelTexture(modelId, static_cast<uint32_t>(ti), skinTex);
                                LOG_INFO("  Forced skin on empty hardcoded slot ", ti, ": ", texPath);
                                replaced++;
                            }
                        }
                    }
                }
            }

            // If still no textures, try hardcoded model texture filenames
            if (replaced == 0) {
                for (size_t ti = 0; ti < md->textures.size(); ti++) {
                    if (!md->textures[ti].filename.empty()) {
                        rendering::VkTexture* texId = charRenderer->loadTexture(md->textures[ti].filename);
                        if (texId) {
                            charRenderer->setModelTexture(modelId, static_cast<uint32_t>(ti), texId);
                            LOG_INFO("  Used model embedded texture slot ", ti, ": ", md->textures[ti].filename);
                            replaced++;
                        }
                    }
                }
            }

            // Final fallback for gryphon/wyvern: try well-known skin texture names
            if (replaced == 0 && !md->textures.empty()) {
                std::string lowerMountPath = m2Path;
                std::transform(lowerMountPath.begin(), lowerMountPath.end(), lowerMountPath.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (lowerMountPath.find("gryphon") != std::string::npos) {
                    const char* gryphonSkins[] = {
                        "Creature\\Gryphon\\Gryphon_Skin.blp",
                        "Creature\\Gryphon\\Gryphon_Skin01.blp",
                        "Creature\\Gryphon\\GRYPHON_SKIN01.BLP",
                        nullptr
                    };
                    for (const char** p = gryphonSkins; *p; ++p) {
                        rendering::VkTexture* texId = charRenderer->loadTexture(*p);
                        if (texId) {
                            charRenderer->setModelTexture(modelId, 0, texId);
                            LOG_INFO("  Forced gryphon skin fallback: ", *p);
                            replaced++;
                            break;
                        }
                    }
                } else if (lowerMountPath.find("wyvern") != std::string::npos) {
                    const char* wyvernSkins[] = {
                        "Creature\\Wyvern\\Wyvern_Skin.blp",
                        "Creature\\Wyvern\\Wyvern_Skin01.blp",
                        nullptr
                    };
                    for (const char** p = wyvernSkins; *p; ++p) {
                        rendering::VkTexture* texId = charRenderer->loadTexture(*p);
                        if (texId) {
                            charRenderer->setModelTexture(modelId, 0, texId);
                            LOG_INFO("  Forced wyvern skin fallback: ", *p);
                            replaced++;
                            break;
                        }
                    }
                }
            }
            LOG_INFO("Mount texture setup: ", replaced, " textures applied");
        }
    }

    mountModelId_ = modelId;

    // Create mount instance at player position, the player's size times the
    // mount display's (0x0071c0e0, +0x990 from 0x0073d5d0).
    glm::vec3 mountPos = renderer_->getCharacterPosition();
    float yawRad = glm::radians(renderer_->getCharacterYaw());
    const float mountScale = rendering::mount_seat::mountModelScale(
        gameHandler_ ? unitModelScale(gameHandler_->getPlayerGuid()) : 1.0f, creatureDisplayScale(mountDisplayId));
    uint32_t instanceId = charRenderer->createInstance(modelId, mountPos,
        glm::vec3(0.0f, 0.0f, yawRad), mountScale);

    if (instanceId == 0) {
        LOG_WARNING("Failed to create mount instance");
        return;
    }

    mountInstanceId_ = instanceId;
    mountDisplayId_ = mountDisplayId;
    spawnMountParticleTwin(mountDisplayId, modelId, instanceId);
    // Its own mount drawn now: a mount transition's ends (0x0073d5d0).
    if (auto* svs = renderer_->getSpellVisualSystem(); svs && gameHandler_)
        svs->onUnitMounted(gameHandler_->getPlayerGuid());

    // Compute height offset - place player above mount's back.
    //
    // The seat is not something to derive: the artist placed it, as attachment
    // 0 ("MountMain"), and every rideable model carries one. Take it when it is
    // there. This is also what the camera is offset by, so a mount whose seat
    // is nowhere near its silhouette gets a sane camera too.
    const auto* modelData = charRenderer->getModelData(modelId);
    float heightOffset = 1.8f;
    bool haveSeatPoint = false;
    // The seat as the camera measures it (0x00604e00): attachment 0 as it
    // stands in the model, whatever its height; none, no seat.
    std::optional<float> cameraSeatZ;
    if (modelData) {
        for (const auto& att : modelData->attachments) {
            if (att.id == 0) {
                cameraSeatZ = att.position.z;
                heightOffset = att.position.z;
                haveSeatPoint = (heightOffset > 0.1f);
                if (haveSeatPoint) {
                    LOG_INFO("Mount seat attachment: z=", heightOffset);
                } else {
                    heightOffset = 1.8f;
                }
                break;
            }
        }
    }

    // No attachment: fall back to a guess from tight bounds of the actual
    // vertices (M2 header bounds can be inaccurate).
    //
    // The guess is a fraction of the tallest vertex, which assumes the tallest
    // part of the model is roughly over the seat - true of a horse, false of
    // anything with a mast, a stack or handlebars. The motorcycle's tallest
    // vertex is 5.11 against a seat at 0.76, so the rider sat four yards over
    // the bike. It is only ever reached now when the model names no seat.
    if (!haveSeatPoint && modelData && !modelData->vertices.empty()) {
        float minZ =  std::numeric_limits<float>::max();
        float maxZ = -std::numeric_limits<float>::max();
        for (const auto& v : modelData->vertices) {
            if (v.position.z < minZ) minZ = v.position.z;
            if (v.position.z > maxZ) maxZ = v.position.z;
        }
        float extentZ = maxZ - minZ;
        LOG_INFO("Mount tight bounds: minZ=", minZ, " maxZ=", maxZ, " extentZ=", extentZ);
        if (extentZ > 0.5f) {
            // Saddle point is roughly 75% up the model, measured from model origin
            heightOffset = maxZ * 0.8f;
            if (heightOffset < 1.0f) heightOffset = extentZ * 0.75f;
            if (heightOffset < 1.0f) heightOffset = 1.8f;
        }
    }

    mountSeatZ_ = heightOffset;
    mountCameraSeatZ_ = cameraSeatZ;
    mountModelPath_ = m2Path;
    scaleOwnMount();

    // For taxi mounts, start with flying animation; for ground mounts, start with stand
    bool isTaxi = gameHandler_ && gameHandler_->isOnTaxiFlight();
    uint32_t startAnim = rendering::anim::STAND;
    if (isTaxi) {
        // Try WotLK fly anims first, then Vanilla-friendly fallbacks
        using namespace rendering::anim;
        uint32_t taxiCandidates[] = {FLY_FORWARD, FLY_IDLE, FLY_RUN, FLY_SPELL, FLY_RISE, SPELL_KNEEL_LOOP, FLY_CUSTOM_SPELL_10, DEAD, RUN};
        for (uint32_t anim : taxiCandidates) {
            if (charRenderer->hasAnimation(instanceId, anim)) {
                startAnim = anim;
                break;
            }
        }
        // If none found, startAnim stays 0 (Stand/hover) which is fine for flying creatures
    }
    charRenderer->playAnimation(instanceId, startAnim, true);

    LOG_INFO("processPendingMount: DONE displayId=", mountDisplayId, " model=", m2Path, " seat=", mountSeatZ_);
}

void EntitySpawner::scaleOwnMount() {
    auto* charRenderer = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    if (!charRenderer || mountInstanceId_ == 0) return;
    const float mountScale = rendering::mount_seat::mountModelScale(
        gameHandler_ ? unitModelScale(gameHandler_->getPlayerGuid()) : 1.0f, creatureDisplayScale(mountDisplayId_));
    charRenderer->setInstanceScale(mountInstanceId_, mountScale);
    // The seat by the mount's size.
    const float seat = rendering::mount_seat::seatHeight(mountSeatZ_, mountScale);
    if (auto* ac = renderer_->getAnimationController())
        ac->setMounted(mountInstanceId_, mountDisplayId_, seat, mountModelPath_);
    // The camera's height on it (0x00604e00): the seat at the mount's size,
    // under the player's mounted collision height (0x006d7720).
    if (auto* cc = renderer_->getCameraController()) {
        rendering::CameraController::MountPivot mp;
        mp.mountInstance = mountInstanceId_;
        mp.mountScale = mountScale;
        mp.seatZ = mountCameraSeatZ_;
        mp.collisionHeight = playerMountedCollisionHeight(mountDisplayId_);
        LOG_WARNING("Camera mount: display ", mountDisplayId_, " seat ", mp.seatZ ? *mp.seatZ : -1.0f, " x ", mountScale,
                    ", mounted collision height ", mp.collisionHeight);
        cc->setMountPivot(mp);
    }
}

uint32_t EntitySpawner::createDisplayInstance(uint32_t displayId, const glm::vec3& renderPos, float renderYaw,
                                              float scale) {
    if (!renderer_ || !renderer_->getCharacterRenderer() || !assetManager_) return 0;
    auto* cr = renderer_->getCharacterRenderer();
    const std::string modelPath = getModelPathForDisplayId(displayId);
    if (modelPath.empty()) return 0;
    uint32_t modelId = 0;
    if (auto cached = displayIdModelCache_.find(displayId);
        cached != displayIdModelCache_.end() && cr->getModelData(cached->second)) {
        modelId = cached->second;
    } else {
        // The file parsed whole for another display already (shareModel).
        auto shared = rendering::CharacterRenderer::sharedModel(modelPath);
        if (!shared) {
            auto m2Data = assetManager_->readFile(modelPath);
            if (m2Data.empty()) return 0;
            pipeline::M2Model model = pipeline::M2Loader::load(m2Data);
            if (model.name.empty()) model.name = modelPath;
            if (!model.hasContent() && !model.hasUnitContent()) return 0;
            if (model.version >= 264) {
                auto skinData = assetManager_->readFile(pipeline::skinPathForM2(modelPath));
                if (!skinData.empty()) pipeline::M2Loader::loadSkin(skinData, model);
            }
            if (!model.hasUnitContent()) return 0;
            pipeline::loadExternalAnimations(*assetManager_, modelPath, m2Data, model);
            shared = rendering::CharacterRenderer::shareModel(
                modelPath, std::make_shared<const pipeline::M2Model>(std::move(model)));
        }
        modelId = nextCreatureModelId_++;
        if (!cr->loadModel(std::move(shared), modelId)) return 0;
        displayIdModelCache_[displayId] = modelId;
    }
    // Kept while the player wears it.
    cr->setModelEvictable(modelId, false);
    if (!displayIdTexturesApplied_.count(displayId)) {
        if (auto data = displayDataMap_.find(displayId); data != displayDataMap_.end())
            applyCreatureDisplayTextures(displayId, modelId, data->second);
    }
    const uint32_t instanceId = cr->createInstance(modelId, renderPos, glm::vec3(0.0f, 0.0f, renderYaw),
                                                   scale * creatureDisplayScale(displayId));
    if (instanceId == 0) return 0;
    cr->setInstanceDisplayAlpha(instanceId, displayAlpha(displayId));
    applyHumanoidInstanceOverrides(instanceId, modelId, displayId);
    normalizeHumanoidClothingGeosets(instanceId, modelId, displayId);
    return instanceId;
}

void EntitySpawner::playBloodSpurt(uint64_t victimGuid, uint64_t attackerGuid, bool crushing,
                                    uint32_t renderInstanceId) {
    if (!gameHandler_ || !assetManager_ || !renderer_ || renderInstanceId == 0) return;
    auto* svs = renderer_->getSpellVisualSystem();
    if (!svs) return;
    // CreatureDisplayInfo BloodLevel (column 11), else its CreatureModelData's
    // BloodID (column 5), else the first UnitBloodLevels row (0x0072d940);
    // that row's entry for violenceLevel names the UnitBlood row (0x00719ff0).
    struct Tables {
        std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> displays;  // display -> {model, level}
        std::unordered_map<uint32_t, uint32_t> models;                          // model -> level
        std::unordered_map<uint32_t, std::array<uint32_t, 3>> levels;           // level -> blood per violence
        uint32_t firstLevel = 0;
        std::unordered_map<uint32_t, std::array<uint32_t, 4>> bloods;           // blood -> front x2, back x2
    };
    static Tables t;
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        if (auto d = assetManager_->loadDBC("CreatureDisplayInfo.dbc"); d && d->isLoaded() && d->getFieldCount() > 11)
            for (uint32_t i = 0; i < d->getRecordCount(); ++i)
                t.displays[d->getUInt32(i, 0)] = {d->getUInt32(i, 1), d->getUInt32(i, 11)};
        if (auto d = assetManager_->loadDBC("CreatureModelData.dbc"); d && d->isLoaded() && d->getFieldCount() > 5)
            for (uint32_t i = 0; i < d->getRecordCount(); ++i) t.models[d->getUInt32(i, 0)] = d->getUInt32(i, 5);
        if (auto d = assetManager_->loadDBC("UnitBloodLevels.dbc"); d && d->isLoaded() && d->getFieldCount() >= 4)
            for (uint32_t i = 0; i < d->getRecordCount(); ++i) {
                const uint32_t id = d->getUInt32(i, 0);
                if (i == 0) t.firstLevel = id;
                t.levels[id] = {d->getUInt32(i, 1), d->getUInt32(i, 2), d->getUInt32(i, 3)};
            }
        if (auto d = assetManager_->loadDBC("UnitBlood.dbc"); d && d->isLoaded() && d->getFieldCount() >= 5)
            for (uint32_t i = 0; i < d->getRecordCount(); ++i)
                t.bloods[d->getUInt32(i, 0)] = {d->getUInt32(i, 1), d->getUInt32(i, 2), d->getUInt32(i, 3),
                                                d->getUInt32(i, 4)};
    }
    auto victim = gameHandler_->getEntityManager().getEntity(victimGuid);
    if (!victim || !victim->isUnit()) return;
    const uint16_t di = game::fieldIndex(game::UF::UNIT_FIELD_DISPLAYID);
    const uint32_t display = di == 0xFFFF ? 0 : victim->getField(di);
    uint32_t level = 0;
    if (const auto it = t.displays.find(display); it != t.displays.end()) {
        level = it->second.second;
        if (!t.levels.count(level)) {
            const auto model = t.models.find(it->second.first);
            level = model != t.models.end() ? model->second : 0;
        }
    }
    if (!t.levels.count(level)) level = t.firstLevel;
    const auto row = t.levels.find(level);
    if (row == t.levels.end()) return;
    // violenceLevel as the client clamps it (0x007f39b0).
    const int violence = std::clamp(game::spell_visual::violenceLevel(addons::storedCVarValue(
                                        "violenceLevel", std::to_string(game::spell_visual::kViolenceLevelLimit))),
                                    0, 2);
    const auto blood = t.bloods.find(row->second[static_cast<size_t>(violence)]);
    if (blood == t.bloods.end()) return;
    // ChestBloodFront (15) where the attacker is ahead of the victim's
    // facing, ChestBloodBack (16) where behind it.
    int32_t attachment = 15;
    if (auto attacker = gameHandler_->getEntityManager().getEntity(attackerGuid)) {
        const glm::vec3 to = core::coords::canonicalToServer(glm::vec3(
            attacker->getX() - victim->getX(), attacker->getY() - victim->getY(), 0.0f));
        const float yaw = core::coords::canonicalToServerYaw(victim->getOrientation());
        if (to.x * std::cos(yaw) + to.y * std::sin(yaw) < 0.0f) attachment = 16;
    }
    const size_t slot = (attachment == 15 ? 0u : 2u) + (crushing ? 1u : 0u);
    svs->playEffectModelOnUnit(blood->second[slot], renderInstanceId, attachment);
}

bool EntitySpawner::loadRemoteMountModel(uint32_t displayId, uint32_t& modelId,
                                         std::string& modelPath, float& riderHeight) {
    modelId = 0;
    riderHeight = 1.8f;
    if (!renderer_ || !renderer_->getCharacterRenderer() || !assetManager_) return false;
    auto* cr = renderer_->getCharacterRenderer();

    modelPath = getModelPathForDisplayId(displayId);
    if (modelPath.empty()) {
        LOG_WARNING("Remote player mount has no model path: displayId=", displayId);
        return false;
    }

    auto cached = displayIdModelCache_.find(displayId);
    if (cached != displayIdModelCache_.end() && cr->getModelData(cached->second)) {
        modelId = cached->second;
        cr->setModelEvictable(modelId, false);  // a mount: kept (see above)
    } else {
        // The file parsed whole for another display already (shareModel).
        auto shared = rendering::CharacterRenderer::sharedModel(modelPath);
        if (shared && (!shared->hasContent() || !shared->hasDrawableContent())) return false;
        if (!shared) {
            auto m2Data = assetManager_->readFile(modelPath);
            if (m2Data.empty()) return false;
            pipeline::M2Model model = pipeline::M2Loader::load(m2Data);
            if (model.name.empty()) model.name = modelPath;
            if (!model.hasContent()) return false;

            if (model.version >= 264 && modelPath.size() >= 3) {
                std::string skinPath = pipeline::skinPathForM2(modelPath);
                auto skinData = assetManager_->readFile(skinPath);
                if (!skinData.empty()) pipeline::M2Loader::loadSkin(skinData, model);
            }
            if (!model.hasDrawableContent()) return false;

            // Every external .anim, as above: the model is shared with every
            // display of the file, and a mount does more than stand, run and fly.
            pipeline::loadExternalAnimations(*assetManager_, modelPath, m2Data, model);
            shared = rendering::CharacterRenderer::shareModel(
                modelPath, std::make_shared<const pipeline::M2Model>(std::move(model)));
        }

        modelId = nextCreatureModelId_++;
        if (!cr->loadModel(std::move(shared), modelId)) return false;
        displayIdModelCache_[displayId] = modelId;

        // CreatureDisplayInfo supplies the replaceable mount skins. Mount model
        // IDs are cached per display ID, so applying them to the model is safe.
        auto displayIt = displayDataMap_.find(displayId);
        if (displayIt != displayDataMap_.end()) {
            CreatureDisplayData skin = displayIt->second;
            if (skin.skin1.empty() && skin.skin2.empty() && skin.skin3.empty()) {
                for (const auto& [candidateId, candidate] : displayDataMap_) {
                    (void)candidateId;
                    if (candidate.modelId == skin.modelId &&
                        (!candidate.skin1.empty() || !candidate.skin2.empty() || !candidate.skin3.empty())) {
                        skin = candidate;
                        break;
                    }
                }
            }
            const size_t slash = modelPath.find_last_of("\\/");
            const std::string dir = slash == std::string::npos ? "" : modelPath.substr(0, slash + 1);
            if (const auto* md = cr->getModelData(modelId)) {
                for (size_t ti = 0; ti < md->textures.size(); ++ti) {
                    std::string name;
                    if (md->textures[ti].type == 11) name = skin.skin1;
                    else if (md->textures[ti].type == 12) name = skin.skin2;
                    else if (md->textures[ti].type == 13) name = skin.skin3;
                    if (name.empty()) continue;
                    if (auto* texture = cr->loadTexture(dir + name + ".blp")) {
                        cr->setModelTexture(modelId, static_cast<uint32_t>(ti), texture);
                    }
                }
            }
        }
    }

    // The seat the artist placed, attachment 0 ("MountMain"), where the
    // client hangs the rider (0x0073d5d0); the guess below only for a model
    // that names none.
    if (const auto* md = cr->getModelData(modelId)) {
        for (const auto& att : md->attachments) {
            if (att.id == 0 && att.position.z > 0.1f) {
                riderHeight = att.position.z;
                return true;
            }
        }
    }
    if (const auto* md = cr->getModelData(modelId); md && !md->vertices.empty()) {
        float minZ = std::numeric_limits<float>::max();
        float maxZ = -std::numeric_limits<float>::max();
        for (const auto& vertex : md->vertices) {
            minZ = std::min(minZ, vertex.position.z);
            maxZ = std::max(maxZ, vertex.position.z);
        }
        const float extent = maxZ - minZ;
        if (extent > 0.5f) {
            riderHeight = maxZ * 0.8f;
            if (riderHeight < 1.0f) riderHeight = extent * 0.75f;
            if (riderHeight < 1.0f) riderHeight = 1.8f;
        }
    }
    return modelId != 0;
}

void EntitySpawner::processPendingRemotePlayerMounts() {
    if (pendingRemotePlayerMounts_.empty() || !renderer_) return;
    if (!renderer_->getCharacterRenderer()) return;

    // Mount model loading can touch disk and upload GPU resources. Process at
    // most one transition per frame, consistent with the other spawn queues -
    // a rider kept out of the world for its mount first (rider_mount_wait).
    for (const bool heldOnly : {true, false}) {
        for (auto it = pendingRemotePlayerMounts_.begin();
             it != pendingRemotePlayerMounts_.end(); ++it) {
            if (heldOnly && !riderMountWaits_.count(it->first)) continue;
            if (!applyRemotePlayerMount(it->first, it->second)) continue;  // initial fields can precede rendering
            pendingRemotePlayerMounts_.erase(it);
            return;
        }
    }
}

bool EntitySpawner::applyRemotePlayerMount(uint64_t guid, uint32_t displayId) {
    auto* cr = renderer_ ? renderer_->getCharacterRenderer() : nullptr;
    if (!cr) return true;
    if (displayId == 0) {
        // Its mount let go (0x00740450 -> 0x0073d940): the sound first.
        if (remotePlayerMounts_.count(guid) != 0) playDismountSound(guid, false);
        removeRemotePlayerMount(guid);
        return true;
    }
    // A player's or a creature's: the client mounts every unit the same way
    // (0x00740450 -> 0x0073d5d0).
    uint32_t riderInstance = 0;
    if (auto playerIt = playerInstances_.find(guid); playerIt != playerInstances_.end()) {
        riderInstance = playerIt->second;
    } else if (auto creatureIt = creatureInstances_.find(guid); creatureIt != creatureInstances_.end()) {
        riderInstance = creatureIt->second;
    }
    if (riderInstance == 0) return false;

    auto current = remotePlayerMounts_.find(guid);
    if (current != remotePlayerMounts_.end() && current->second.displayId == displayId) return true;

    // The new mount's model first: the old one stays under the rider until
    // it is there (rider_mount_wait), and where it cannot be, too.
    uint32_t modelId = 0;
    float riderHeight = 0.0f;
    std::string modelPath;
    if (!loadRemoteMountModel(displayId, modelId, modelPath, riderHeight)) {
        LOG_WARNING("Failed to load remote player mount: guid=0x", std::hex, guid,
                    std::dec, " displayId=", displayId);
        return true;
    }
    // Another mount for one it rides: the old one let go, with its sound.
    if (current != remotePlayerMounts_.end()) playDismountSound(guid, false);
    removeRemotePlayerMount(guid);
    glm::vec3 pos(0.0f);
    cr->getInstancePosition(riderInstance, pos);
    // The unit's size times the mount display's (0x0071c0e0, +0x990 from
    // 0x0073d5d0); the rider keeps its own.
    float unitScale = 1.0f;
    if (auto it = creatureAppliedScale_.find(guid); it != creatureAppliedScale_.end()) unitScale = it->second;
    const float mountScale =
        rendering::mount_seat::mountModelScale(unitScale, creatureDisplayScale(displayId));
    const float seatZ = riderHeight;
    riderHeight = rendering::mount_seat::seatHeight(seatZ, mountScale);
    uint32_t mountInstance = cr->createInstance(modelId, pos, glm::vec3(0.0f), mountScale);
    if (mountInstance != 0) {
        // What it plays is asked as the sync puts it under its rider
        // (CharacterRenderer::setRiderMount, 0x0073d5d0).
        cr->playAnimation(mountInstance, rendering::anim::STAND, true);
        cr->playAnimation(riderInstance, riderPose(guid, riderInstance), true);
        spawnMountParticleTwin(displayId, modelId, mountInstance);
        remotePlayerMounts_[guid] = {.displayId = displayId, .modelId = modelId,
                                     .instanceId = mountInstance, .riderHeight = riderHeight,
                                     .seatZ = seatZ, .scale = mountScale};
        // Its own mount drawn now: a mount transition's ends (0x0073d5d0).
        if (auto* svs = renderer_->getSpellVisualSystem()) svs->onUnitMounted(guid);
        LOG_INFO("Unit mounted: guid=0x", std::hex, guid, std::dec,
                 " displayId=", displayId, " riderHeight=", riderHeight,
                 " model=", modelPath);
    }
    return true;
}

void EntitySpawner::erasePendingGuidIfUnqueued(uint64_t guid) {
    for (const auto& pending : pendingCreatureSpawns_) {
        if (pending.guid == guid) return;
    }
    pendingCreatureSpawnGuids_.erase(guid);
}

void EntitySpawner::despawnCreature(uint64_t guid) {
    // If this guid is a PLAYER, it will be tracked in playerInstances_.
    // Route to the correct despawn path so we don't leak instances.
    if (playerInstances_.count(guid)) {
        despawnPlayer(guid);
        return;
    }

    pendingCreatureSpawnGuids_.erase(guid);
    requestedCreatureDisplayIds_.erase(guid);
    creatureActiveEmotes_.erase(guid);
    creatureSpawnRetryDeadlines_.erase(guid);
    // Cleared with the rest, so the map does not grow and a creature that
    // comes back into range starts with its full allowance again.
    creatureSpawnRetryWindowsUsed_.erase(guid);
    creaturePermanentFailureGuids_.erase(guid);
    deadCreatureGuids_.erase(guid);
    pendingRemotePlayerMounts_.erase(guid);
    riderMountWaits_.erase(guid);
    removeRemotePlayerMount(guid);

    auto it = creatureInstances_.find(guid);
    if (it == creatureInstances_.end()) return;

    if (renderer_ && renderer_->getCharacterRenderer()) {
        renderer_->getCharacterRenderer()->removeInstance(it->second);
    }
    npcHeadItems_.erase(it->second);

    creatureInstances_.erase(it);
    creatureAppliedScale_.erase(guid);
    removeCreatureParticleTwin(guid);
    creatureModelIds_.erase(guid);
    creatureDisplayIds_.erase(guid);
    creatureRenderPosCache_.erase(guid);
    unitGroundNormals_.erase(guid);
    unitWeaponsShown_.erase(guid);
    creatureWasMoving_.erase(guid);
    unitBodies_.erase(guid);
    creatureWasSwimming_.erase(guid);
    creatureWasFlying_.erase(guid);
    creatureWasWalking_.erase(guid);
    creatureSwimmingState_.erase(guid);
    creatureWalkingState_.erase(guid);
    creatureFlyingState_.erase(guid);

    LOG_DEBUG("Despawned creature: guid=0x", std::hex, guid, std::dec);
}


namespace {

// The 3.3.5a client's game object animation, from CGGameObject_C's state
// handlers (12340: FUN_0070d690 picks the state, FUN_0070d1e0 the animation,
// FUN_0070d7e0 moves on when one ends). It applies to every type alike.
//
// Internal states, indexing the animation table at 0x00ada938.
enum GoAnimState : uint8_t {
    kGoSpawn = 0, kGoClosed = 1, kGoOpen = 2, kGoOpened = 3,
    kGoClose = 4, kGoDestroy = 5, kGoDestroyed = 6, kGoRebuild = 7,
};

static_assert(game::go_interaction::stateForChange(0, 1) == kGoClose &&
              game::go_interaction::stateForChange(1, 0) == kGoOpen);

// 0x0070d510: a transition that reverses one still playing - Open and
// Close, Destroy and Rebuild - is to start where that one got to, read
// before the new one replaces it. Only while GAMEOBJECT_DYNAMIC's high half
// holds no progress of the server's (0xffff), which wowee does not read.
std::optional<uint16_t> goReversalProgress(const rendering::M2Renderer& m2, uint32_t instanceId,
                                           uint8_t from, uint8_t to) {
    if (!game::go_interaction::reversesTransition(from, to)) return std::nullopt;
    const auto playback = m2.getInstanceAnimPlayback(instanceId);
    if (!playback) return std::nullopt;
    // Counted from the start, also where it plays backwards (0x00826b00).
    const float played = playback->speed < 0.0f ? playback->durationMs - playback->timeMs : playback->timeMs;
    return game::go_interaction::reversedStartProgress(played, playback->durationMs, playback->speed);
}

// 0x0070d1e0: the new sequence started at that progress of its own length.
void startGoAnimationPartWay(rendering::M2Renderer& m2, uint32_t instanceId, std::optional<uint16_t> progress) {
    const auto playback = progress ? m2.getInstanceAnimPlayback(instanceId) : std::nullopt;
    if (!playback) return;
    const auto duration = static_cast<uint32_t>(std::max(playback->durationMs, 0.0f));
    const auto at = static_cast<float>(game::go_interaction::progressStartTime(*progress, duration));
    m2.setInstanceAnimTime(instanceId, playback->speed < 0.0f ? playback->durationMs - at : at);
}

} // namespace

void EntitySpawner::applyGameObjectState(uint64_t guid, uint8_t goState) {
    auto it = gameObjectInstances_.find(guid);
    if (it == gameObjectInstances_.end()) {
        // The model is built after the create block is read, and a door that
        // is already open when it comes into view has its state in that block.
        gameObjectPendingState_[guid] = goState;
        return;
    }
    // The same field carries the art kit; a change re-dresses the model
    // (0x00713ed0 -> 0x00713da0), and an unchanged one costs a compare.
    applyGameObjectArtKit(guid);
    // A WMO has no animation sequences to hold a pose with.
    if (it->second.isWmo) return;
    auto* m2 = renderer_ ? renderer_->getM2Renderer() : nullptr;
    if (!m2) return;

    const uint32_t instanceId = it->second.instanceId;
    gameObjectPendingState_.erase(guid);
    // Ships, zeppelins and lifts move by the transport system's clock, and
    // the client drives them from their own type classes rather than this.
    if (gameHandler_ && gameHandler_->isTransportGuid(guid)) return;

    // The first state an object is seen in is taken as a change from that
    // state to itself, which lands on its resting pose (CLOSED, OPENED,
    // DESTROYED) - what the client does once a spawn animation ends. On a
    // model load the client instead starts an open object's OPEN transition
    // part-way, at a progress value the server sends in GAMEOBJECT_DYNAMIC;
    // that is not read here, and the end of the transition is where it goes.
    auto prevIt = gameObjectServerState_.find(guid);
    // 0x00711050: the same state said again is nothing.
    const bool first = prevIt == gameObjectServerState_.end();
    if (!first && prevIt->second == goState) return;
    const uint8_t from = first ? goState : prevIt->second;
    gameObjectServerState_[guid] = goState;
    const auto state = static_cast<GoAnimState>(game::go_interaction::stateForChange(from, goState));

    // Whether an open pose should also stop blocking.
    //
    // An M2's collision is a static list of triangles and does not follow the
    // bones, so a door that swings open keeps its collision in the shut
    // position and the doorway stays as solid as it ever was. That is what
    // "the lift door did not open" was from the player's side: the log has
    // them blocked by UNDEADELEVATORDOOR with nothing else in the way. Only
    // for the types that are actually a way through - a chest with its lid up
    // is still a chest to walk into.
    //
    // By its own field's type, not the template's: the template is not there
    // the first time an entry is met, and the state said again is nothing, so
    // the open doors of an instance stayed shut for the whole first visit.
    // And by the state it plays: one that closes is in the way as that has
    // played (enterGameObjectAnimState), not from its first frame.
    uint32_t goType = game::kGameObjectTypeUnknown;
    if (gameHandler_) {
        if (auto entity = gameHandler_->getEntityManager().getEntity(guid);
            entity && entity->getType() == game::ObjectType::GAMEOBJECT) {
            const uint32_t entry = std::static_pointer_cast<game::GameObject>(entity)->getEntry();
            goType = game::gameObjectTypeOf(*entity, gameHandler_->getCachedGameObjectInfo(entry));
        }
    }
    if (const auto collides = game::stateCollides(goType, goState, state)) {
        m2->setSkipCollision(instanceId, !*collides);
        // Said for the first few, because a door that never opens and a door
        // the server never tells us to open look identical from in front of
        // it. A lift door is meant to cycle at each level; if these lines
        // never appear while the car arrives, nothing is driving them and the
        // client would have to derive it from the car's own route phase.
        static int saidDoor = 0;
        if (saidDoor < 16) {
            ++saidDoor;
            LOG_WARNING("Door state: guid=0x", std::hex, guid, std::dec,
                        " type=", goType, " state=", static_cast<int>(goState),
                        (*collides ? " (shut)" : " (open)"));
        }
    }

    const auto animStateIt = gameObjectAnimState_.find(guid);
    const auto progress = animStateIt != gameObjectAnimState_.end()
        ? goReversalProgress(*m2, instanceId, animStateIt->second, state) : std::nullopt;
    gameObjectAnimState_[guid] = state;
    gameObjectCustomAnimEnd_.erase(guid);
    gameObjectTransitionEnd_.erase(guid);

    const auto has = [&](uint32_t anim) { return m2->hasAnimation(instanceId, anim); };
    const uint32_t anim = game::go_interaction::stateAnimation(state, has).anim;

    // Kept from before, and not the client's rule: Undercity's lift doors are
    // one bone and one sequence, id 0, 3333ms, and that sequence is the
    // opening. Held at its end the door stands open; letting it loop swung it
    // open and shut forever, and its first frame is shut.
    if (goState == 0 && !has(anim)) {
        if (const auto only = m2->soleSequenceId(instanceId)) {
            m2->setInstanceAnimationHeld(instanceId, *only, first);
            return;
        }
    }

    playGameObjectState(*m2, instanceId, state);
    startGoAnimationPartWay(*m2, instanceId, progress);
    noteGameObjectTransitionEnd(guid, instanceId, state, anim);
}

void EntitySpawner::applyGameObjectInteraction(uint64_t guid, bool open) {
    namespace gi = game::go_interaction;
    auto it = gameObjectInstances_.find(guid);
    const bool modelLoading = it == gameObjectInstances_.end();
    if ((!modelLoading && it->second.isWmo) || !gameHandler_) return;
    auto* m2 = renderer_ ? renderer_->getM2Renderer() : nullptr;
    if (!m2) return;
    auto entity = gameHandler_->getEntityManager().getEntity(guid);
    if (!entity || entity->getType() != game::ObjectType::GAMEOBJECT) return;
    const uint32_t entry = std::static_pointer_cast<game::GameObject>(entity)->getEntry();
    const auto* info = gameHandler_->getCachedGameObjectInfo(entry);
    const uint32_t goType = game::gameObjectTypeOf(*entity, info);
    if (goType == game::kGameObjectTypeUnknown) return;
    // The template's data fields, none while it is not cached (+0x1a4).
    const uint32_t* data = info && info->hasData ? info->data : nullptr;

    if (modelLoading) {
        // 0x0070fe10 and 0x0070c9f0 ask for the model before anything. A
        // custom animation is noted for it (0x0070bde0, +0x208) and played as
        // it arrives (0x00713f50). Type 9's Open and Close note their state
        // (0x0070d510, +0x10), but the model's arrival enters the server
        // state's pose over it (slot 0x94, 0x0070d600), so nothing is kept.
        if (open) {
            const gi::Step step = gi::onOpen(goType, data);
            if (step.action == gi::Action::PlayCustom) gameObjectPendingCustomAnim_[guid] = step.state;
        }
        return;
    }

    const uint32_t instanceId = it->second.instanceId;
    const auto has = [&](uint32_t anim) { return m2->hasAnimation(instanceId, anim); };
    auto curIt = gameObjectAnimState_.find(guid);
    const uint8_t current = curIt != gameObjectAnimState_.end() ? curIt->second : static_cast<uint8_t>(kGoClosed);

    const gi::Step step = open ? gi::onOpen(goType, data) : gi::onClose(goType, data, current);
    switch (step.action) {
        case gi::Action::None:
            return;
        case gi::Action::Enter:
            break;
        case gi::Action::EnterIfModelHas:
        case gi::Action::PlayCustom:
            // 0x0070c480: the state's own animation, 0x00ada938[state].
            if (step.state >= std::size(gi::kStateAnimation) || !has(gi::kStateAnimation[step.state])) return;
            break;
        case gi::Action::EnterUnlessShowingOpen: {
            // 0x0070fe10: Open, or AnimationData's fallback for it, against
            // what the model shows now (0x008267e0).
            if (m2->currentAnimationId(instanceId) == m2->shownAnimationId(instanceId, rendering::anim::OPEN)) return;
            break;
        }
    }
    enterGameObjectAnimState(guid, instanceId, step.state);
}

void EntitySpawner::playGameObjectCustomAnim(uint64_t guid, uint8_t state) {
    namespace gi = game::go_interaction;
    if (!gameHandler_) return;
    auto entity = gameHandler_->getEntityManager().getEntity(guid);
    if (!entity || entity->getType() != game::ObjectType::GAMEOBJECT) return;
    auto it = gameObjectInstances_.find(guid);
    if (it == gameObjectInstances_.end()) {
        // 0x0070bde0 / 0x0070bef0: the model still loading, it is noted
        // (+0x208), whatever the type, for 0x00713f50 to play.
        gameObjectPendingCustomAnim_[guid] = state;
        return;
    }
    gameObjectPendingCustomAnim_.erase(guid);   // +0x208 = 0
    auto* m2 = renderer_ ? renderer_->getM2Renderer() : nullptr;
    if (it->second.isWmo || !m2) return;
    // Slot 0x4c: 0x0070c480 for most types - if the model has the state's
    // animation (0x00ada938[state]) - and nothing for the rest.
    const uint16_t bytes1 = game::fieldIndex(game::UF::GAMEOBJECT_BYTES_1);
    if (bytes1 == 0xFFFF) return;
    const uint32_t goType = (entity->getField(bytes1) >> 8) & 0xFFu;
    if (!gi::playsCustomAnimation(goType)) return;
    const uint32_t instanceId = it->second.instanceId;
    if (state >= std::size(gi::kStateAnimation) || !m2->hasAnimation(instanceId, gi::kStateAnimation[state])) return;
    enterGameObjectAnimState(guid, instanceId, state);
}

void EntitySpawner::enterGameObjectAnimState(uint64_t guid, uint32_t instanceId, uint8_t state) {
    namespace gi = game::go_interaction;
    auto* m2 = renderer_ ? renderer_->getM2Renderer() : nullptr;
    if (!m2) return;
    // 0x0070d510: a state it is already in is not entered again.
    auto curIt = gameObjectAnimState_.find(guid);
    if (curIt != gameObjectAnimState_.end() && curIt->second == state) return;
    const auto progress = curIt != gameObjectAnimState_.end()
        ? goReversalProgress(*m2, instanceId, curIt->second, state) : std::nullopt;
    gameObjectAnimState_[guid] = state;
    gameObjectCustomAnimEnd_.erase(guid);
    gameObjectTransitionEnd_.erase(guid);
    // A door's entry (0x0070d8d0) has it collide only in Closed (+0x20c).
    if (gameHandler_) {
        const uint16_t bytes1 = game::fieldIndex(game::UF::GAMEOBJECT_BYTES_1);
        auto entity = gameHandler_->getEntityManager().getEntity(guid);
        if (entity && bytes1 != 0xFFFF) {
            const uint32_t goType = (entity->getField(bytes1) >> 8) & 0xFFu;
            if (const auto collides = gi::collidesAfterEntering(goType, state))
                m2->setSkipCollision(instanceId, !*collides);
        }
    }

    if (state >= gi::kStateCustom0) {
        const uint32_t anim = gi::kStateAnimation[state];
        if (state == gi::kStateDespawn) {
            // Started as any state is (0x0070d1e0 -> 0x00832ab0), and nothing
            // ends it (0x0070d7e0 has no case): the model goes on as the M2
            // plays a sequence on - held at its end with flag 0x1 (0x00831fc0,
            // +0x4a), round again otherwise (0x00832260).
            if (m2->sequencePlaysOnce(instanceId, anim)) {
                m2->setInstanceAnimationHeld(instanceId, anim, false);
            } else {
                m2->setInstanceAnimation(instanceId, anim, true);
            }
        } else {
            // A custom animation plays once, and the object then takes its
            // server state's pose again (0x0070d7e0, states 8..0xb, by slot
            // 0x30).
            m2->setInstanceAnimation(instanceId, anim, false);
        }
        const auto ms = static_cast<int64_t>(m2->getInstanceAnimDuration(instanceId));
        gameObjectCustomAnimEnd_[guid] =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max<int64_t>(ms, 0));
        return;
    }
    playGameObjectState(*m2, instanceId, state);
    startGoAnimationPartWay(*m2, instanceId, progress);
    const auto has = [&](uint32_t anim) { return m2->hasAnimation(instanceId, anim); };
    noteGameObjectTransitionEnd(guid, instanceId, state, gi::stateAnimation(state, has).anim);
}

void EntitySpawner::applyPendingGameObjectCustomAnim(uint64_t guid) {
    auto pending = gameObjectPendingCustomAnim_.find(guid);
    if (pending == gameObjectPendingCustomAnim_.end()) return;
    const uint8_t state = pending->second;
    gameObjectPendingCustomAnim_.erase(pending);
    auto it = gameObjectInstances_.find(guid);
    auto* m2 = renderer_ ? renderer_->getM2Renderer() : nullptr;
    if (it == gameObjectInstances_.end() || it->second.isWmo || !m2) return;
    // 0x00713f50: after the server state's pose, the noted animation by slot
    // 0x4c (0x0070c480) - if the type's slot plays one and the model has it.
    auto entity = gameHandler_ ? gameHandler_->getEntityManager().getEntity(guid) : nullptr;
    const uint16_t bytes1 = game::fieldIndex(game::UF::GAMEOBJECT_BYTES_1);
    if (!entity || bytes1 == 0xFFFF) return;
    namespace gi = game::go_interaction;
    if (!gi::playsCustomAnimation((entity->getField(bytes1) >> 8) & 0xFFu)) return;
    if (state >= std::size(gi::kStateAnimation) || !m2->hasAnimation(it->second.instanceId, gi::kStateAnimation[state]))
        return;
    enterGameObjectAnimState(guid, it->second.instanceId, state);
}

void EntitySpawner::updateGameObjectCustomAnims() {
    const auto now = std::chrono::steady_clock::now();
    std::vector<uint64_t> ended;
    // A transition that has played leads to its pose (0x0070d7e0).
    for (const auto& [guid, end] : gameObjectTransitionEnd_) {
        if (now >= end) ended.push_back(guid);
    }
    for (uint64_t guid : ended) {
        gameObjectTransitionEnd_.erase(guid);
        const auto inst = gameObjectInstances_.find(guid);
        const auto state = gameObjectAnimState_.find(guid);
        if (inst == gameObjectInstances_.end() || inst->second.isWmo || state == gameObjectAnimState_.end()) continue;
        if (const auto next = game::go_interaction::stateAfter(state->second))
            enterGameObjectAnimState(guid, inst->second.instanceId, *next);
    }
    ended.clear();
    for (const auto& [guid, end] : gameObjectCustomAnimEnd_) {
        if (now >= end) ended.push_back(guid);
    }
    for (uint64_t guid : ended) {
        gameObjectCustomAnimEnd_.erase(guid);
        // 0x0070d7e0: not with +0xbc 0x100000 - it was taken away, and goes
        // as the hold the animation had is let go (0x004d77e0).
        if (gameObjectDestroyPending_.count(guid)) {
            despawnGameObject(guid, "server destroy or out-of-range (after its animation)");
            continue;
        }
        // Despawn has no case there: the model is left as it is.
        auto anim = gameObjectAnimState_.find(guid);
        if (anim == gameObjectAnimState_.end() ||
            !game::go_interaction::customAnimEndRestoresPose(anim->second)) {
            continue;
        }
        // From the server's state to itself: its resting pose (0x0070d690
        // with +0x204 both times).
        if (auto st = gameObjectServerState_.find(guid); st != gameObjectServerState_.end()) {
            const uint8_t state = st->second;
            gameObjectServerState_.erase(st);
            applyGameObjectState(guid, state);
        }
    }
}

bool EntitySpawner::gameObjectAnimationHolds(uint64_t guid) const {
    auto it = gameObjectInstances_.find(guid);
    auto st = gameObjectAnimState_.find(guid);
    if (it == gameObjectInstances_.end() || it->second.isWmo || st == gameObjectAnimState_.end()) return false;
    const uint8_t state = st->second;
    if (!game::go_interaction::stateHoldsObject(state)) return false;
    if (state >= game::go_interaction::kStateCustom0) {
        auto end = gameObjectCustomAnimEnd_.find(guid);
        return end != gameObjectCustomAnimEnd_.end() && std::chrono::steady_clock::now() < end->second;
    }
    // A transition holds until it has played (+0x18).
    auto end = gameObjectTransitionEnd_.find(guid);
    return end != gameObjectTransitionEnd_.end() && std::chrono::steady_clock::now() < end->second;
}

void EntitySpawner::noteGameObjectTransitionEnd(uint64_t guid, uint32_t instanceId, uint8_t state,
                                                uint32_t anim) {
    gameObjectTransitionEnd_.erase(guid);
    if (!game::go_interaction::stateAfter(state)) return;
    auto* m2 = renderer_ ? renderer_->getM2Renderer() : nullptr;
    if (!m2) return;
    // 0x0070d1e0: what is left of the sequence from where it starts, at its
    // speed; a speed of 0 ends it at once.
    float ms = 0.0f;
    if (m2->hasAnimation(instanceId, m2->shownAnimationId(instanceId, anim))) {
        if (const auto playback = m2->getInstanceAnimPlayback(instanceId))
            ms = sequenceLeftMs(playback->timeMs, playback->durationMs, playback->speed);
    }
    gameObjectTransitionEnd_[guid] =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<int64_t>(ms));
}

void EntitySpawner::destroyGameObject(uint64_t guid) {
    if (gameObjectAnimationHolds(guid)) {
        gameObjectDestroyPending_.insert(guid);
        return;
    }
    despawnGameObject(guid, "server destroy or out-of-range");
}

void EntitySpawner::updateGameObjectDestroyPending() {
    if (gameObjectDestroyPending_.empty()) return;
    std::vector<uint64_t> done;
    for (uint64_t guid : gameObjectDestroyPending_) {
        if (!gameObjectAnimationHolds(guid)) done.push_back(guid);
    }
    for (uint64_t guid : done) despawnGameObject(guid, "server destroy or out-of-range (after its animation)");
}

void EntitySpawner::onGameObjectInfoReceived(uint32_t entry) {
    // A template arriving can make a spawned type-31 object one to hide.
    difficultyObjectsDirty_ = true;
    // The client animates game objects by their state (see
    // applyGameObjectState) and, as the interaction object, by their type
    // (applyGameObjectInteraction, which asks for the template then); the
    // template arriving does not change that. A destructible building drawn
    // before it came is drawn again in its state's look.
    if (!gameHandler_) return;
    const auto* info = gameHandler_->getCachedGameObjectInfo(entry);
    if (!info || info->type != 33) return;
    std::vector<uint64_t> redo;
    for (const auto& [guid, inst] : gameObjectInstances_) {
        if (destructibleStates_.count(guid)) continue;
        auto e = gameHandler_->getEntityManager().getEntity(guid);
        if (e && e->getType() == game::ObjectType::GAMEOBJECT &&
            static_cast<const game::GameObject&>(*e).getEntry() == entry)
            redo.push_back(guid);
    }
    for (uint64_t guid : redo) {
        auto e = gameHandler_->getEntityManager().getEntity(guid);
        const auto& go = static_cast<const game::GameObject&>(*e);
        const float scale = gameObjectInstances_[guid].scale;
        despawnGameObject(guid);
        queueGameObjectSpawn(guid, entry, go.getDisplayId(), go.getX(), go.getY(), go.getZ(), go.getOrientation(),
                             scale);
    }
}

void EntitySpawner::despawnGameObject(uint64_t guid, const char* serverRemovalReason) {
    if (serverRemovalReason) {
        gameObjectSpawnRecords_.erase(guid);
        difficultyHeldGameObjects_.erase(guid);
    }
    gameObjectPendingCustomAnim_.erase(guid);
    gameObjectDestroyPending_.erase(guid);
    pendingTransportDoodadBatches_.erase(
        std::remove_if(pendingTransportDoodadBatches_.begin(), pendingTransportDoodadBatches_.end(),
                       [guid](const PendingTransportDoodadBatch& b) { return b.guid == guid; }),
        pendingTransportDoodadBatches_.end());

    clearGameObjectArtKit(guid);
    clearDestructible(guid);

    auto* transportManager = gameHandler_ ? gameHandler_->getTransportManager() : nullptr;
    // Taken away by the server: a registration still waiting for its model
    // goes too, and so does the transport, whether or not a model was ever
    // drawn for it - the server's word is all that removes one. Asked first,
    // before the model, so a transport whose model never spawned is not left
    // moving with nothing to say it was taken.
    if (serverRemovalReason) {
        pendingTransportRegistrations_.erase(
            std::remove_if(pendingTransportRegistrations_.begin(), pendingTransportRegistrations_.end(),
                           [guid](const PendingTransportRegistration& r) { return r.guid == guid; }),
            pendingTransportRegistrations_.end());
        pendingTransportMoves_.erase(guid);
    }
    auto it = gameObjectInstances_.find(guid);
    if (it == gameObjectInstances_.end()) {
        if (serverRemovalReason && transportManager) transportManager->removeTransport(guid, serverRemovalReason);
        return;
    }

    // A pre-WotLK server's despawn of a Deeprun tram car is not believed: its
    // visibility is judged from the car's static spawn point, not where the
    // car is. Only the server's despawn - a model the client drops for itself
    // is dropped.
    if (serverRemovalReason && transportManager && gameHandler_ && gameHandler_->isTransportGuid(guid)) {
        if (auto* transport = transportManager->getTransport(guid)) {
            const bool isDeeprunTram =
                game::TransportManager::isDeeprunTramTransport(*transport);
            if (transport->isM2 && isDeeprunTram && game::isPreWotlk()) {
                LOG_INFO("TRANSPORT KEEP guid=0x", std::hex, guid, std::dec,
                         " entry=", transport->entry,
                         " reason=pre-WotLK Deeprun tram despawn (", serverRemovalReason, ") ignored",
                         " instance=", it->second.instanceId);
                return;
            }
        }
    }

    if (renderer_) {
        if (it->second.isWmo) {
            if (auto* wmoRenderer = renderer_->getWMORenderer()) {
                wmoRenderer->removeInstance(it->second.instanceId);
            }
        } else {
            if (auto* m2Renderer = renderer_->getM2Renderer()) {
                m2Renderer->removeInstance(it->second.instanceId);
            }
        }
    }

    // A transport the server took goes with its hull: the manager would move
    // what is left of it - its machinery, its passengers' frame - along a
    // route it is no longer on. One whose model the client dropped for itself
    // stays, unbound, moving on the server's clock until a model is spawned
    // for it again (processPendingTransportRegistrations rebinds it).
    if (transportManager && transportManager->getTransport(guid)) {
        if (serverRemovalReason) {
            transportManager->removeTransport(guid, serverRemovalReason);
        } else {
            transportManager->unbindRenderInstance(guid, "client dropped the model (despawnGameObject without a server removal)");
        }
    }
    gameObjectInstances_.erase(it);
    gameObjectServerState_.erase(guid);
    gameObjectAnimState_.erase(guid);
    gameObjectCustomAnimEnd_.erase(guid);
    gameObjectTransitionEnd_.erase(guid);

    LOG_DEBUG("Despawned gameobject: guid=0x", std::hex, guid, std::dec);
}

bool EntitySpawner::loadWeaponM2(const std::string& m2Path, pipeline::M2Model& outModel) {
    // pipeline/m2_asset_loader.hpp. This copy did not name the model after its
    // path, so a weapon loaded here was a model nothing downstream could
    // identify.
    return pipeline::loadM2WithSkin(*assetManager_, m2Path, outModel);
}


} // namespace core
} // namespace wowee
