#include "core/frame_profiler.hpp"
#include "rendering/depth_convention.hpp"
#include "rendering/light_space_cull.hpp"
#include "rendering/collision_geometry.hpp"
#include "rendering/collision_facets.hpp"
#include "rendering/pointer_pick.hpp"
#include "rendering/blob_shadow.hpp"
#include "rendering/placement_transform.hpp"
#include "rendering/spatial_grid.hpp"
#include "rendering/wmo_vertex.hpp"
#include "rendering/shadow_params.hpp"
#include "rendering/wmo_renderer.hpp"
#include "game/outdoors.hpp"
#include "rendering/frame_gpu_ledger.hpp"
#include "rendering/model_memory.hpp"
#include <cstdio>
#include "pipeline/wmo_open_air_room.hpp"
#include "pipeline/wmo_doodad_light.hpp"
#include "rendering/day_night.hpp"
#include "rendering/rt_bvh.hpp"
#include "rendering/rt_point_lights.hpp"
#include "rendering/rt_scene.hpp"
#include "rendering/normal_map.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_texture.hpp"
#include "rendering/vk_buffer.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/vk_utils.hpp"
#include "rendering/vk_frame_data.hpp"
#include "rendering/camera.hpp"
#include "rendering/frustum.hpp"
#include "pipeline/wmo_loader.hpp"
#include "pipeline/asset_manager.hpp"
#include "core/cache_root.hpp"
#include "core/logger.hpp"
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <mutex>
#include <sstream>
#include <string_view>
#include <thread>
#include <unordered_set>

namespace wowee {
namespace rendering {

namespace {
/// Where a WMO surface stops being a floor and becomes a wall, as the absolute
/// z of its normal: cos 49.46 degrees.
///
/// The static pass sorts triangles into floors and walls with it, and the
/// runtime wall check skips anything at or above it because grounding handles
/// those. The two had to agree and said so only in a comment; one definition
/// is what actually holds them together. A drifted pair here means a surface
/// the player can neither walk on nor be stopped by, which reads as falling
/// through a floor or as an invisible wall.
///
/// Not the slope-slide cutoff, which is cos 50 degrees (0.6428) and lives with
/// the sliding code, and not M2's: that classifies floors at 0.35 so steep
/// stairs stay walkable while still blocking, so its two cutoffs deliberately
/// overlap where these do not.
constexpr float kWallMaxAbsNormalZ = 0.65f;
} // namespace

// Thread-local scratch buffers for collision queries (allows concurrent getFloorHeight/checkWallCollision calls)
static thread_local std::vector<size_t> tl_candidateScratch;
static thread_local std::vector<uint32_t> tl_triScratch;

namespace {
/// The groups the client passes over: 0x80, 0x10000 and 0x400000.
constexpr uint32_t kFloorGroupSkip = 0x410080u;
/// The faces the client takes: not 0x02, and colliding (0x08, 0x20) or drawn
/// (0x20, the detail 0x04).
constexpr bool floorFaceTaken(uint8_t mopy) {
    return (mopy & 0x02u) == 0 && (mopy & 0x2Cu) != 0;
}
}  // namespace

static thread_local std::unordered_set<uint32_t> tl_candidateIdScratch;

static void transformAABB(const glm::mat4& modelMatrix,
                          const glm::vec3& localMin,
                          const glm::vec3& localMax,
                          glm::vec3& outMin,
                          glm::vec3& outMax);

WMORenderer::WMORenderer() {
}

WMORenderer::~WMORenderer() {
    shutdown();
}

/// Builds the four main-pass pipelines from an already-loaded shader pair.
///
/// initialize() and recreatePipelines() both need exactly these four, in
/// exactly these states, and each described all four for itself. They only
/// differ in what happens when one fails to build: the first cannot continue,
/// the second is a rebuild after a settings change and leaves the renderer
/// with whatever it managed.
bool WMORenderer::buildMainPassPipelines(VkDevice device,
                                         wowee::rendering::VkShaderModule& vertShader,
                                         wowee::rendering::VkShaderModule& fragShader) {
    // --- Vertex input ---
    const VkVertexInputBindingDescription vertexBinding =
        perVertexBinding(sizeof(WMOVertex));
    const std::vector<VkVertexInputAttributeDescription> vertexAttribs =
        toVkAttributes(kWmoVertexAttributes);

    // --- Build opaque pipeline (base for derivatives - shared state optimization) ---
    VkRenderPass mainPass = vkCtx_->getImGuiRenderPass();

    opaquePipeline_ = PipelineBuilder()
        .setShaders(vertShader.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                    fragShader.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
        .setVertexInput({ vertexBinding }, vertexAttribs)
        .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
        .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
        .setDepthTest(true, true, depth::kNearerOrEqual)
        .setColorBlendAttachment(PipelineBuilder::blendDisabled())
        .setMultisample(vkCtx_->getMsaaSamples())
        .setLayout(pipelineLayout_)
        .setRenderPass(mainPass)
        .setDynamicStates(viewportAndScissorDynamic())
        .setFlags(VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT)
        .build(device, vkCtx_->getPipelineCache());

    if (!opaquePipeline_) {
        core::Logger::getInstance().error("WMORenderer: failed to create opaque pipeline");
        return false;
    }

    // --- Build transparent pipeline (derivative of opaque) ---
    transparentPipeline_ = PipelineBuilder()
        .setShaders(vertShader.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                    fragShader.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
        .setVertexInput({ vertexBinding }, vertexAttribs)
        .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
        .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
        .setDepthTest(true, false, depth::kNearerOrEqual)
        .setColorBlendAttachment(PipelineBuilder::blendAlpha())
        .setMultisample(vkCtx_->getMsaaSamples())
        .setLayout(pipelineLayout_)
        .setRenderPass(mainPass)
        .setDynamicStates(viewportAndScissorDynamic())
        .setFlags(VK_PIPELINE_CREATE_DERIVATIVE_BIT)
        .setBasePipeline(opaquePipeline_)
        .build(device, vkCtx_->getPipelineCache());

    if (!transparentPipeline_) {
        core::Logger::getInstance().warning("WMORenderer: transparent pipeline not available");
    }

    // --- Build wireframe pipeline (derivative of opaque) ---
    wireframePipeline_ = PipelineBuilder()
        .setShaders(vertShader.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                    fragShader.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
        .setVertexInput({ vertexBinding }, vertexAttribs)
        .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
        .setRasterization(VK_POLYGON_MODE_LINE, VK_CULL_MODE_NONE)
        .setDepthTest(true, true, depth::kNearerOrEqual)
        .setColorBlendAttachment(PipelineBuilder::blendDisabled())
        .setMultisample(vkCtx_->getMsaaSamples())
        .setLayout(pipelineLayout_)
        .setRenderPass(mainPass)
        .setDynamicStates(viewportAndScissorDynamic())
        .setFlags(VK_PIPELINE_CREATE_DERIVATIVE_BIT)
        .setBasePipeline(opaquePipeline_)
        .build(device, vkCtx_->getPipelineCache());

    if (!wireframePipeline_) {
        core::Logger::getInstance().warning("WMORenderer: wireframe pipeline not available");
    }

    // The opaque and the blended pipeline with back faces culled: a batch whose
    // material lacks MOMT's two-sided flag 0x4 is drawn so. Front is counter-
    // clockwise in the model's right-handed space, as for the M2s: a window's
    // outside and inside pane lie back to back in one plane (Stratholme's two
    // storey house), and drawn both ways they fought over every pixel.
    const auto buildCulled = [&](VkRenderPass pass, bool blended, bool gbufferOut) {
        PipelineBuilder b;
        b.setShaders(vertShader.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                     fragShader.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
            .setVertexInput({ vertexBinding }, vertexAttribs)
            .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
            .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_BACK_BIT, VK_FRONT_FACE_COUNTER_CLOCKWISE)
            .setDepthTest(true, !blended, depth::kNearerOrEqual)
            .setColorBlendAttachment(blended ? PipelineBuilder::blendAlpha() : PipelineBuilder::blendDisabled())
            .setMultisample(vkCtx_->getMsaaSamples())
            .setLayout(pipelineLayout_)
            .setRenderPass(pass)
            .setDynamicStates(viewportAndScissorDynamic());
        if (gbufferOut) b.setGbufferOutputs();
        return b.build(device, vkCtx_->getPipelineCache());
    };
    opaqueCulledPipeline_ = buildCulled(mainPass, false, false);
    transparentCulledPipeline_ = buildCulled(mainPass, true, false);

    // The opaque and the wireframe pipeline once more for the ray traced
    // lighting's G-buffer pass. The blended batches draw after its trace, in
    // the scene pass, with the transparent pipeline above.
    if (VkRenderPass gbufferPass = vkCtx_->getGbufferRenderPass()) {
        const auto buildGbuffer = [&](VkPolygonMode mode) {
            return PipelineBuilder()
                .setShaders(vertShader.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                            fragShader.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
                .setVertexInput({ vertexBinding }, vertexAttribs)
                .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
                .setRasterization(mode, VK_CULL_MODE_NONE)
                .setDepthTest(true, true, depth::kNearerOrEqual)
                .setColorBlendAttachment(PipelineBuilder::blendDisabled())
                .setGbufferOutputs()
                .setMultisample(vkCtx_->getMsaaSamples())
                .setLayout(pipelineLayout_)
                .setRenderPass(gbufferPass)
                .setDynamicStates(viewportAndScissorDynamic())
                .build(device, vkCtx_->getPipelineCache());
        };
        gbufferOpaquePipeline_ = buildGbuffer(VK_POLYGON_MODE_FILL);
        gbufferWireframePipeline_ = buildGbuffer(VK_POLYGON_MODE_LINE);
        gbufferOpaqueCulledPipeline_ = buildCulled(gbufferPass, false, true);
    }

    return opaquePipeline_ != VK_NULL_HANDLE;
}

bool WMORenderer::initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout,
                              pipeline::AssetManager* assets) {
    if (initialized_) { assetManager = assets; return true; }
    core::Logger::getInstance().info("Initializing WMO renderer (Vulkan)...");

    vkCtx_ = ctx;
    assetManager = assets;

    if (!vkCtx_) {
        core::Logger::getInstance().error("WMORenderer: null VkContext");
        return false;
    }

    const unsigned hc = std::thread::hardware_concurrency();
    const size_t availableCores = (hc > 1u) ? static_cast<size_t>(hc - 1u) : 1ull;
    // WMO culling is lighter than animation; keep defaults conservative to reduce spikes.
    const size_t defaultCullThreads = std::max<size_t>(1, availableCores / 4);
    numCullThreads_ = static_cast<uint32_t>(std::max<size_t>(
        1, envSizeOrDefault("WOWEE_WMO_CULL_THREADS", defaultCullThreads)));
    core::Logger::getInstance().info("WMO cull threads: ", numCullThreads_);

    // Off unless asked for: a building that is not drawn is a worse fault than
    // a building drawn when it did not need to be.
    if (const char* v = std::getenv("WOWEE_WMO_CULL"); v && *v && *v != '0') {
        cullingEnabled_ = true;
        core::Logger::getInstance().info("WMO culling enabled by WOWEE_WMO_CULL");
    }
    // The frustum test is on unless asked off, for comparing against.
    if (const char* v = std::getenv("WOWEE_WMO_FRUSTUM_CULL"); v && *v == '0') {
        frustumCullGroups_ = false;
        core::Logger::getInstance().info("WMO group frustum culling off by WOWEE_WMO_FRUSTUM_CULL=0");
    }

    VkDevice device = vkCtx_->getDevice();

    // --- Create material descriptor set layout (set 1) ---
    // binding 0: sampler2D (diffuse texture)
    // binding 1: uniform buffer (WMOMaterial)
    // binding 2: sampler2D (normal map)
    // binding 3: sampler2D (MOMT texture_2, MapObjEnv's reflection)
    std::vector<VkDescriptorSetLayoutBinding> materialBindings(4);
    materialBindings[0] = {};
    materialBindings[0].binding = 0;
    materialBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    materialBindings[0].descriptorCount = 1;
    materialBindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    materialBindings[1] = {};
    materialBindings[1].binding = 1;
    materialBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    materialBindings[1].descriptorCount = 1;
    materialBindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    materialBindings[2] = {};
    materialBindings[2].binding = 2;
    materialBindings[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    materialBindings[2].descriptorCount = 1;
    materialBindings[2].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    materialBindings[3] = {};
    materialBindings[3].binding = 3;
    materialBindings[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    materialBindings[3].descriptorCount = 1;
    materialBindings[3].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

    materialSetLayout_ = createDescriptorSetLayout(device, materialBindings);
    if (!materialSetLayout_) {
        core::Logger::getInstance().error("WMORenderer: failed to create material set layout");
        return false;
    }

    // --- Create descriptor pool ---
    VkDescriptorPoolSize poolSizes[] = {
        { .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = MAX_MATERIAL_SETS * 3 },  // diffuse, normal, env
        { .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = MAX_MATERIAL_SETS },
    };

    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets = MAX_MATERIAL_SETS;
    poolInfo.poolSizeCount = 2;
    poolInfo.pPoolSizes = poolSizes;

    if (vkCreateDescriptorPool(device, &poolInfo, nullptr, &materialDescPool_) != VK_SUCCESS) {
        core::Logger::getInstance().error("WMORenderer: failed to create descriptor pool");
        return false;
    }

    // --- Create pipeline layout ---
    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    pushRange.offset = 0;
    pushRange.size = sizeof(WMOInstancePush);
    // The group's draw: whether it is in the camera's interior pass, which
    // picks its fog colour (WMOGroupPush).
    VkPushConstantRange groupRange{};
    groupRange.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    groupRange.offset = sizeof(WMOInstancePush);
    groupRange.size = sizeof(WMOGroupPush);

    std::vector<VkDescriptorSetLayout> setLayouts = { perFrameLayout, materialSetLayout_ };
    pipelineLayout_ = createPipelineLayout(device, setLayouts, { pushRange, groupRange });
    if (!pipelineLayout_) {
        core::Logger::getInstance().error("WMORenderer: failed to create pipeline layout");
        return false;
    }

    // --- Load shaders ---
    VkShaderModule vertShader, fragShader;
    if (!vertShader.loadFromFile(device, "assets/shaders/wmo.vert.spv")) {
        core::Logger::getInstance().error("WMORenderer: failed to load vertex shader");
        return false;
    }
    if (!fragShader.loadFromFile(device, "assets/shaders/wmo.frag.spv")) {
        core::Logger::getInstance().error("WMORenderer: failed to load fragment shader");
        return false;
    }

    if (!buildMainPassPipelines(device, vertShader, fragShader)) {
        vertShader.destroy();
        fragShader.destroy();
        return false;
    }

    vertShader.destroy();
    fragShader.destroy();

    // --- Create fallback white texture ---
    whiteTexture_ = std::make_unique<VkTexture>();
    uint8_t whitePixel[4] = {255, 255, 255, 255};
    whiteTexture_->upload(*vkCtx_, whitePixel, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, false);
    whiteTexture_->createSampler(device, VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                                  VK_SAMPLER_ADDRESS_MODE_REPEAT);

    // --- Create flat normal placeholder texture ---
    // (128,128,255,128) = flat normal pointing up (0,0,1), mid-height
    flatNormalTexture_ = std::make_unique<VkTexture>();
    uint8_t flatNormalPixel[4] = {128, 128, 255, 128};
    flatNormalTexture_->upload(*vkCtx_, flatNormalPixel, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, false);
    flatNormalTexture_->createSampler(device, VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                                       VK_SAMPLER_ADDRESS_MODE_REPEAT);
    textureCacheBudgetBytes_ =
        envSizeMBOrDefault("WOWEE_WMO_TEX_CACHE_MB", 8192) * 1024ull * 1024ull;
    modelCacheLimit_ = envSizeMBOrDefault("WOWEE_WMO_MODEL_LIMIT", 4000);
    core::Logger::getInstance().info("WMO texture cache budget: ",
                                     textureCacheBudgetBytes_ / (1024 * 1024), " MB");
    core::Logger::getInstance().info("WMO model cache limit: ", modelCacheLimit_);

    core::Logger::getInstance().info("WMO renderer initialized (Vulkan)");
    initialized_ = true;
    return true;
}

void WMORenderer::shutdown() {
    core::Logger::getInstance().info("Shutting down WMO renderer...");
    // Waits for any normal map still being made; they read the asset manager.
    normalMapJobs_.clear();
    ++textureCacheEpoch_;

    // Without a context there is nothing to free on the GPU and nothing to drain
    // - and nothing to call it on either, which is what this used to try.
    if (!vkCtx_) {
        loadedModels.clear();
        instances.clear();
        spatialGrid.clear();
        instanceIndexById.clear();
        initialized_ = false;
        return;
    }

    VkDevice device = vkCtx_->getDevice();
    VmaAllocator allocator = vkCtx_->getAllocator();

    ::wowee::rendering::deviceWaitIdle(device);
    releaseMotion();

    // Free all GPU resources for loaded models
    for (auto& [id, model] : loadedModels) {
        releaseRtModel(id);
        for (auto& group : model.groups) {
            destroyGroupGPU(group);
        }
    }
    for (auto& [id, model] : loadingModels_) {
        for (auto& group : model.groups) destroyGroupGPU(group);
    }

    // Free cached textures
    for (auto& [path, entry] : textureCache) {
        if (entry.texture) entry.texture->destroy(device, allocator);
        if (entry.normalHeightMap) entry.normalHeightMap->destroy(device, allocator);
    }
    textureCache.clear();
    textureCacheBytes_ = 0;
    textureCacheCounter_ = 0;
    failedTextureCache_.clear();
    failedTextureRetryAt_.clear();
    loggedTextureLoadFails_.clear();
    textureLookupSerial_ = 0;
    textureBudgetRejectWarnings_ = 0;

    // Free white texture and flat normal texture
    if (whiteTexture_) { whiteTexture_->destroy(device, allocator); whiteTexture_.reset(); }
    if (flatNormalTexture_) { flatNormalTexture_->destroy(device, allocator); flatNormalTexture_.reset(); }

    loadedModels.clear();
    loadingModels_.clear();
    instances.clear();
    spatialGrid.clear();
    instanceIndexById.clear();

    // destroyGroupGPU defers its frees, and those lambdas release descriptor
    // sets from the pool destroyed just below. Drain them here, while the pool
    // is still valid and before the pipelines and pools go: no further frames
    // will run to drain the queue, so anything left in it either leaks or is
    // run later against a dead pool.
    vkCtx_->flushDeferredCleanup();

    // Destroy pipelines
    destroy(device, opaquePipeline_);
    destroy(device, transparentPipeline_);
    destroy(device, wireframePipeline_);
    destroy(device, gbufferOpaquePipeline_);
    destroy(device, gbufferWireframePipeline_);
    destroy(device, opaqueCulledPipeline_);
    destroy(device, transparentCulledPipeline_);
    destroy(device, gbufferOpaqueCulledPipeline_);
    destroy(device, pipelineLayout_);
    destroy(device, materialDescPool_);
    destroy(device, materialSetLayout_);

    // Destroy shadow resources
    destroy(device, shadowPipeline_);
    destroy(device, shadowAlphaPipeline_);
    for (auto& pool : shadowTexPool_) destroy(device, pool);
    shadowTexSetCache_.clear();
    destroy(device, shadowPipelineLayout_);
    destroyShadowParamsSet(device, allocator, shadowParams_);

    vkCtx_ = nullptr;
    initialized_ = false;
}

bool WMORenderer::loadModel(const pipeline::WMOModel& model, uint32_t id) {
    // No budget: run to completion, which is what callers outside terrain
    // streaming expect.
    for (;;) {
        const ModelLoadResult r = loadModelIncremental(model, id, 0.0f);
        if (r == ModelLoadResult::InProgress) continue;
        return r == ModelLoadResult::Complete;
    }
}

WMORenderer::ModelLoadResult WMORenderer::loadModelIncremental(
        const pipeline::WMOModel& model, uint32_t id, float budgetMs) {
    if (!model.isValid()) {
        core::Logger::getInstance().error("Cannot load invalid WMO model");
        return ModelLoadResult::Failed;
    }

    // Check if already loaded
    auto existingIt = loadedModels.find(id);
    if (existingIt != loadedModels.end()) {
        // If a model was first loaded while texture resolution failed (or before
        // assets were fully available), it can remain permanently white because
        // merged batches cache texture pointers at load time. Do a one-time reload for
        // models that have texture paths but no resolved non-white textures.
        if (assetManager && !model.textures.empty()) {
            bool hasResolvedTexture = false;
            for (VkTexture* tex : existingIt->second.textures) {
                if (tex != nullptr && tex != whiteTexture_.get()) {
                    hasResolvedTexture = true;
                    break;
                }
            }
            // Track which WMO models have been force-reloaded after resolving only to
            // fallback textures. Cap the set to avoid unbounded memory growth in worlds
            // with many unique WMO groups (e.g. Dalaran has 2000+).
            static constexpr size_t kMaxRetryTracked = 8192;
            static std::unordered_set<uint32_t> retryReloadedModels;
            static bool retryReloadedModelsCapped = false;
            if (retryReloadedModels.size() > kMaxRetryTracked) {
                retryReloadedModels.clear();
                if (!retryReloadedModelsCapped) {
                    core::Logger::getInstance().warning("WMO fallback-retry set exceeded ", kMaxRetryTracked, " entries; reset");
                    retryReloadedModelsCapped = true;
                }
            }
            if (!hasResolvedTexture && retryReloadedModels.insert(id).second) {
                core::Logger::getInstance().warning(
                    "WMO model ", id,
                    " has only fallback textures; forcing one-time reload");
                unloadModel(id);
            } else {
                return ModelLoadResult::Complete;
            }
        } else {
            return ModelLoadResult::Complete;
        }
    }
    if (loadedModels.size() >= modelCacheLimit_) {
        if (modelLimitRejectWarnings_ < 3) {
            core::Logger::getInstance().warning("WMO model cache full (",
                                                loadedModels.size(), "/", modelCacheLimit_,
                                                "), skipping model load: id=", id);
        }
        ++modelLimitRejectWarnings_;
        return ModelLoadResult::Failed;
    }

    core::Logger::getInstance().debug("Loading WMO model ", id, " with ", model.groups.size(), " groups, ",
                                      model.textures.size(), " textures...");

    // The accumulating model lives across calls, so a resumed load picks up its
    // textures, materials and the groups already uploaded.
    ModelData& modelData = loadingModels_[id];
    modelData.id = id;
    modelData.boundingBoxMin = model.boundingBoxMin;
    modelData.boundingBoxMax = model.boundingBoxMax;
    modelData.wmoAmbientColor = model.ambientColor;
    modelData.lights = model.lights;
    modelData.mohdFlags = model.flags;
    {
        glm::vec3 ext = model.boundingBoxMax - model.boundingBoxMin;
        float horiz = std::max(ext.x, ext.y);
        float vert = ext.z;
        modelData.isLowPlatform = (vert < 6.0f && horiz > 20.0f);
    }

    core::Logger::getInstance().debug("  WMO bounds: min=(", model.boundingBoxMin.x, ", ", model.boundingBoxMin.y, ", ", model.boundingBoxMin.z,
                                      ") max=(", model.boundingBoxMax.x, ", ", model.boundingBoxMax.y, ", ", model.boundingBoxMax.z, ")");

    // Batch all GPU uploads (textures, VBs, IBs) into a single command buffer
    // submission with one fence wait, instead of one per upload.
    vkCtx_->beginUploadBatch();

    // Textures and materials are model-level and done once; a resumed call has
    // them already and goes straight to the remaining groups.
    if (!modelData.setupDone) {

    // Load textures for this model
    core::Logger::getInstance().debug("  WMO has ", model.textures.size(), " texture paths, ", model.materials.size(), " materials");
    if (assetManager && !model.textures.empty()) {
        const auto texStart = std::chrono::steady_clock::now();
        for (size_t i = modelData.nextTextureIndex; i < model.textures.size(); i++) {
            if (budgetMs > 0.0f && i > modelData.nextTextureIndex) {
                const float spent = std::chrono::duration<float, std::milli>(
                    std::chrono::steady_clock::now() - texStart).count();
                if (spent >= budgetMs) {
                    modelData.nextTextureIndex = i;
                    vkCtx_->endUploadBatch();
                    return ModelLoadResult::InProgress;  // resume at this texture
                }
            }
            const auto& texPath = model.textures[i];
            core::Logger::getInstance().debug("    Loading texture ", i, ": ", texPath);
            VkTexture* tex = loadTexture(texPath);
            modelData.textures.push_back(tex);
            // Store lowercase texture name for material detection
            std::string lowerPath = texPath;
            std::transform(lowerPath.begin(), lowerPath.end(), lowerPath.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            modelData.textureNames.push_back(lowerPath);
        }
        core::Logger::getInstance().debug("  Loaded ", modelData.textures.size(), " textures for WMO");
    }

    // Store material -> texture index mapping
    // IMPORTANT: mat.texture1 is a byte offset into MOTX, not an array index!
    // We need to convert it using the textureOffsetToIndex map
    core::Logger::getInstance().debug("  textureOffsetToIndex map has ", model.textureOffsetToIndex.size(), " entries");
    // A material's texture is texture_1's name, MOTX plus its offset, as it is
    // - or "createcrappygreentexture.blp" when that name is empty. Nothing
    // falls back to texture_2 or texture_3. MOTX's empty entries are not in
    // textureOffsetToIndex, so an offset missing from it names nothing.
    uint32_t emptyNameTexture = std::numeric_limits<uint32_t>::max();
    for (size_t i = 0; i < model.materials.size(); i++) {
        const auto& mat = model.materials[i];
        if (!model.textureOffsetToIndex.count(mat.texture1) &&
            emptyNameTexture == std::numeric_limits<uint32_t>::max()) {
            emptyNameTexture = static_cast<uint32_t>(modelData.textures.size());
            modelData.textures.push_back(loadTexture(pipeline::wmo_doodad_light::kEmptyTextureName));
            modelData.textureNames.push_back(pipeline::wmo_doodad_light::kEmptyTextureName);
        }
        const uint32_t texIndex = pipeline::wmo_doodad_light::materialTextureIndex(
            model.textureOffsetToIndex, mat.texture1, emptyNameTexture);
        const auto t2It = model.textureOffsetToIndex.find(mat.texture2);
        const uint32_t t2 = t2It != model.textureOffsetToIndex.end()
                                ? t2It->second : std::numeric_limits<uint32_t>::max();

        modelData.materialTextureIndices.push_back(texIndex);
        modelData.materialBlendModes.push_back(mat.blendMode);
        modelData.materialFlags.push_back(mat.flags);
        modelData.materialGroundTypes.push_back(mat.groundType);
        // Making the material's textures: shaders 3, 5 and 6 (Env, EnvMetal,
        // Composite) with no texture_2 name are rewritten to 4, Opaque -
        // unified or not. A non-unified group's table has no entry 6 at all, so
        // a shader-6 material that keeps its texture_2 exists only in unified
        // WMOs.
        const uint32_t shader = pipeline::wmo_doodad_light::materialShader(
            mat.shader, model.textureOffsetToIndex.count(mat.texture2) != 0);
        modelData.materialShaders.push_back(shader);
        modelData.materialSidn.push_back((mat.flags & 0x10u) != 0 ? mat.color1 : 0u);
        // MapObjEnv and MapObjEnvMetal sample texture_2 as their reflection,
        // MapObjComposite as its second layer.
        const bool envProgram = shader == 3 || shader == 5 || shader == 6;
        modelData.materialEnvTextureIndices.push_back(
            envProgram && t2 < model.textures.size() && !model.textures[t2].empty()
                ? t2 : std::numeric_limits<uint32_t>::max());

    }


    modelData.nextTextureIndex = model.textures.size();
    modelData.setupDone = true;
    }  // end one-time setup

    // Reads only the model, so it is rebuilt cheaply on every resumed call
    // rather than kept alive across them.
    // Helper: look up group name from MOGN raw data via MOGI nameOffset

    // Create GPU resources for each group, a bounded number per call. A model
    // with hundreds of groups would otherwise upload them all in one step: the
    // worst measured was 286 groups at 131ms, against an 8ms budget.
    const auto groupStart = std::chrono::steady_clock::now();
    for (size_t gi = modelData.nextGroupIndex; gi < model.groups.size(); gi++) {
        if (budgetMs > 0.0f) {
            const float spent = std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - groupStart).count();
            if (spent >= budgetMs && gi + 1 < model.groups.size()) {
                // Resume AT this group, not after it. Marking it done before
                // deciding whether to stop dropped one group on the floor at
                // every budget break, and a dropped group is a missing piece of
                // the building - the interior floors past a doorway in
                // Stormwind, on a model big enough to break several times.
                modelData.nextGroupIndex = gi;
                vkCtx_->endUploadBatch();
                return ModelLoadResult::InProgress;
            }
        }
        modelData.nextGroupIndex = gi + 1;
        const auto& wmoGroup = model.groups[gi];
        // Skip empty groups
        if (wmoGroup.vertices.empty() || wmoGroup.indices.empty()) {
            continue;
        }

        GroupResources resources;
        resources.groupIndex = static_cast<uint32_t>(gi);
        if (createGroupResources(wmoGroup, resources, wmoGroup.flags, model.flags)) {
            resources.neverReached = pipeline::wmoGroupNeverReached(wmoGroup.flags, wmoGroup.portalCount);
            const bool streets = std::any_of(model.groupInfo.begin(), model.groupInfo.end(),
                                             [](const auto& info) { return (info.flags & 0x2040u) == 0x2040u; });
            resources.farShell = pipeline::wmoGroupFarShell(wmoGroup.flags, wmoGroup.portalCount, streets);
            modelData.groups.push_back(resources);
            modelData.loadedGroups++;
        }
    }

    if (modelData.loadedGroups == 0) {
        core::Logger::getInstance().warning("No valid groups loaded for WMO ", id);
        vkCtx_->endUploadBatch();
        loadingModels_.erase(id);
        return ModelLoadResult::Failed;
    }

    gatherGlows(modelData);

    // Build pre-merged batches for each group (texture-sorted for efficient rendering)
    for (auto& groupRes : modelData.groups) {
        // Use pointer value as key for batching
        struct BatchKey {
            uintptr_t texPtr;
            uintptr_t envPtr;
            bool alphaTest;
            bool transparent;
            bool transition;
            uint32_t surface;
            uint32_t sidn;
            bool culled;
            bool operator==(const BatchKey& o) const {
                return texPtr == o.texPtr && envPtr == o.envPtr && alphaTest == o.alphaTest &&
                       transparent == o.transparent && transition == o.transition &&
                       surface == o.surface && sidn == o.sidn && culled == o.culled;
            }
        };
        struct BatchKeyHash {
            size_t operator()(const BatchKey& k) const {
                return std::hash<uintptr_t>()(k.texPtr) ^
                       (std::hash<uintptr_t>()(k.envPtr) << 1) ^
                       (std::hash<bool>()(k.alphaTest) << 2) ^
                       (std::hash<bool>()(k.transparent) << 3) ^
                       (std::hash<bool>()(k.transition) << 4) ^
                       (std::hash<uint32_t>()(k.surface) << 5) ^
                       (std::hash<uint32_t>()(k.sidn) << 7) ^
                       (std::hash<bool>()(k.culled) << 9);
            }
        };
        std::unordered_map<BatchKey, GroupResources::MergedBatch, BatchKeyHash> batchMap;

        for (const auto& batch : groupRes.batches) {
            VkTexture* tex = whiteTexture_.get();
            bool hasTexture = false;

            if (batch.materialId < modelData.materialTextureIndices.size()) {
                uint32_t texIndex = modelData.materialTextureIndices[batch.materialId];
                if (texIndex < modelData.textures.size()) {
                    tex = modelData.textures[texIndex];
                    hasTexture = (tex != nullptr && tex != whiteTexture_.get());
                    if (!tex) tex = whiteTexture_.get();
                } else {
                    LOG_WARNING("WMO ", id, " batch materialId=", batch.materialId,
                                " texIndex=", texIndex, " >= textures size ",
                                modelData.textures.size(), " - white fallback");
                }
            } else {
                LOG_WARNING("WMO ", id, " batch materialId=", batch.materialId,
                            " >= materialTextureIndices size ",
                            modelData.materialTextureIndices.size(), " - white fallback");
            }

            bool alphaTest = false;
            uint32_t blendMode = 0;
            if (batch.materialId < modelData.materialBlendModes.size()) {
                blendMode = modelData.materialBlendModes[batch.materialId];
                alphaTest = (blendMode == 1);
            }

            uint32_t materialFlags = 0;
            if (batch.materialId < modelData.materialFlags.size()) {
                materialFlags = modelData.materialFlags[batch.materialId];
            }
            const bool unlit = (materialFlags & 0x01) != 0;
            const uint32_t shader = batch.materialId < modelData.materialShaders.size()
                ? modelData.materialShaders[batch.materialId] : 0;

            // The group's draw, the batch's place in MOBA, and from those its
            // passes' lights, fogs and shadows; the pixel program by MOMT's
            // shader.
            namespace wl = pipeline::wmo_doodad_light;
            const wl::GroupDraw draw{ .unified = (modelData.mohdFlags & 0x2u) != 0,
                                      .vertexColors = (groupRes.groupFlags & 0x4u) != 0,
                                      .groupFlags = groupRes.groupFlags };
            const wl::BatchKind kind = batch.transition ? wl::BatchKind::Transition
                                     : batch.interior ? wl::BatchKind::Interior
                                     : wl::BatchKind::Exterior;
            const auto lights = wl::batchLights(draw, kind, materialFlags);
            // Camera here stands for "the group's inside fog": the camera's in
            // the camera's interior pass, the zone's otherwise (gp.interiorPass).
            const auto fogs = wl::batchFogs(draw, kind, materialFlags, true);
            bool texAlpha = false;
            if (hasTexture) {
                for (const auto& [cacheKey, cacheEntry] : textureCache) {
                    if (cacheEntry.texture.get() == tex) { texAlpha = cacheEntry.alphaChannel; break; }
                }
            }
            const wl::SurfaceProgram program = wl::surfaceProgram(shader, blendMode, texAlpha);
            const bool averaged = lights.outsidePass == wl::BatchLight::Averaged ||
                                  lights.insidePass == wl::BatchLight::Averaged;
            const uint32_t surfaceKey =
                static_cast<uint32_t>(lights.outsidePass) | (static_cast<uint32_t>(lights.insidePass) << 2) |
                (static_cast<uint32_t>(fogs.outsidePass) << 4) | (static_cast<uint32_t>(fogs.insidePass) << 6) |
                (lights.outsideShadowed ? 0x100u : 0u) | (lights.insideShadowed ? 0x200u : 0u) |
                (static_cast<uint32_t>(program) << 12) | (blendMode << 16);
            VkTexture* envTex = nullptr;
            if (program == wl::SurfaceProgram::Env || program == wl::SurfaceProgram::EnvMetal ||
                program == wl::SurfaceProgram::Composite) {
                const uint32_t ei = batch.materialId < modelData.materialEnvTextureIndices.size()
                    ? modelData.materialEnvTextureIndices[batch.materialId]
                    : std::numeric_limits<uint32_t>::max();
                if (ei < modelData.textures.size()) envTex = modelData.textures[ei];
            }

            // Windows, lamp glass, clock faces and lava get no treatment of
            // their own: the client draws every batch from its MOMT material,
            // by blend mode and flags, whatever its texture is called.

            BatchKey key{ .texPtr = reinterpret_cast<uintptr_t>(tex),
                          .envPtr = reinterpret_cast<uintptr_t>(envTex),
                          .alphaTest = alphaTest, .transparent = blendMode >= 2,
                          .transition = batch.transition, .surface = surfaceKey,
                          .sidn = batch.materialId < modelData.materialSidn.size()
                                ? modelData.materialSidn[batch.materialId] : 0u,
                          .culled = (materialFlags & 0x04) == 0 };
            auto& mb = batchMap[key];
            if (mb.draws.empty()) {
                mb.texture = tex;
                mb.envTexture = envTex;
                mb.surfaceKey = surfaceKey;
                mb.sidn = key.sidn;
                mb.hasTexture = hasTexture;
                mb.alphaTest = alphaTest;
                mb.unlit = unlit;
                mb.transition = batch.transition;
                mb.unfogged = (materialFlags & 0x02) != 0;
                mb.averaged = averaged;
                mb.culled = key.culled;
                mb.isTransparent = (blendMode >= 2);
                // Look up the normal map from texture cache
                if (hasTexture && tex != whiteTexture_.get()) {
                    for (const auto& [cacheKey, cacheEntry] : textureCache) {
                        if (cacheEntry.texture.get() == tex) {
                            mb.normalHeightMap = cacheEntry.normalHeightMap.get();
                            break;
                        }
                    }
                }
            }
            GroupResources::MergedBatch::DrawRange dr;
            dr.firstIndex = batch.startIndex;
            dr.indexCount = batch.indexCount;
            mb.draws.push_back(dr);
        }

        // Allocate descriptor sets and UBOs for each merged batch
        groupRes.mergedBatches.reserve(batchMap.size());
        bool anyTextured = false;
        for (auto& [key, mb] : batchMap) {
            if (mb.hasTexture) anyTextured = true;

            // Create material UBO
            VmaAllocator allocator = vkCtx_->getAllocator();
            AllocatedBuffer matBuf = createBuffer(allocator, sizeof(WMOMaterialUBO),
                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                VMA_MEMORY_USAGE_CPU_TO_GPU);
            mb.materialUBO = matBuf.buffer;
            mb.materialUBOAlloc = matBuf.allocation;

            // Write material params
            WMOMaterialUBO matData{};
            matData.hasTexture = mb.hasTexture ? 1 : 0;
            matData.alphaTest = mb.alphaTest ? 1 : 0;
            // The passes' lights, fogs and shadows and the pixel program, as
            // packed into the key above.
            matData.outsideLight = static_cast<int32_t>(mb.surfaceKey & 3u);
            matData.insideLight = static_cast<int32_t>((mb.surfaceKey >> 2) & 3u);
            matData.fogs = static_cast<int32_t>((mb.surfaceKey >> 4) & 0xFu);
            matData.shadowed = static_cast<int32_t>((mb.surfaceKey >> 8) & 3u);
            matData.program = static_cast<int32_t>((mb.surfaceKey >> 12) & 0xFu);
            matData.alphaRef = pipeline::wmo_doodad_light::alphaReference(mb.surfaceKey >> 16);
            matData.unifiedPath = (modelData.mohdFlags & 0x2u) ? 1 : 0;
            matData.transition = mb.transition ? 1 : 0;
            // 2 when the colours are as the client left them, 1 as the MOCV has
            // them (MOHD flag 0x8).
            matData.hasVertexColors = (groupRes.groupFlags & 0x4) == 0 ? 0
                                    : (modelData.mohdFlags & 0x8u) ? 1 : 2;
            matData.specularIntensity = 0.5f;
            matData.enableNormalMap = normalMappingEnabled_ ? 1 : 0;
            matData.normalMapStrength = normalMapStrength_;
            matData.wmoAmbientR = modelData.wmoAmbientColor.r;
            matData.wmoAmbientG = modelData.wmoAmbientColor.g;
            matData.wmoAmbientB = modelData.wmoAmbientColor.b;
            // D3DCOLOR: the window light the shader scales by the level.
            matData.sidnR = static_cast<float>((mb.sidn >> 16) & 0xffu) / 255.0f;
            matData.sidnG = static_cast<float>((mb.sidn >> 8) & 0xffu) / 255.0f;
            matData.sidnB = static_cast<float>(mb.sidn & 0xffu) / 255.0f;
            if (matBuf.info.pMappedData) {
                memcpy(matBuf.info.pMappedData, &matData, sizeof(matData));
            }

            // Allocate and write descriptor set (writeMaterialSet).
            mb.materialSet = allocateMaterialSet();
            // The set is dropped rather than written when even the fallback is
            // unsampleable, and the render pass already skips a batch with no
            // set: an unlit wall costs a wall, a null view costs the device.
            if (mb.materialSet && !writeMaterialSet(mb.materialSet, mb)) {
                vkFreeDescriptorSets(vkCtx_->getDevice(), materialDescPool_, 1,
                                     &mb.materialSet);
                mb.materialSet = VK_NULL_HANDLE;
            }

            groupRes.mergedBatches.push_back(std::move(mb));
        }
        groupRes.allUntextured = !anyTextured && !groupRes.mergedBatches.empty();
    }

    vkCtx_->endUploadBatch();

    // Copy portal data for visibility culling
    modelData.portalVertices = model.portalVertices;
    for (const auto& portal : model.portals) {
        PortalData pd;
        pd.startVertex = portal.startVertex;
        pd.vertexCount = portal.vertexCount;
        pd.normal = portal.normal;
        pd.distance = portal.distance;
        modelData.portals.push_back(pd);
    }
    for (const auto& ref : model.portalRefs) {
        PortalRef pr;
        pr.portalIndex = ref.portalIndex;
        pr.groupIndex = ref.groupIndex;
        pr.side = ref.side;
        modelData.portalRefs.push_back(pr);
    }
    // Build per-group portal ref ranges from WMOGroup data
    modelData.groupPortalRefs.resize(model.groups.size(), {0, 0});
    for (size_t gi = 0; gi < model.groups.size(); gi++) {
        modelData.groupPortalRefs[gi] = {model.groups[gi].portalStart, model.groups[gi].portalCount};
    }
    // The indoor minimap's view of the model. MOGI's flags and boxes, which are
    // what the client read, and the group's own header where a model came
    // without them.
    modelData.minimapBase = model.sourcePath.empty()
        ? std::string() : minimap_indoor::wmoBaseName(model.sourcePath);
    {
        const size_t count = std::max(model.groupInfo.size(), model.groups.size());
        modelData.minimapGroups.assign(count, {});
        modelData.minimapLinks.assign(count, {});
        modelData.liquidWalk.assign(count, {});
        modelData.filledLiquid.assign(count, 0);
        modelData.wmoId = model.wmoId;
        modelData.convexVolumePlanes = model.convexVolumePlanes;
        for (size_t gi = 0; gi < count; ++gi) {
            auto& info = modelData.minimapGroups[gi];
            if (gi < model.groupInfo.size()) {
                info.flags = model.groupInfo[gi].flags;
                info.min = model.groupInfo[gi].boundingBoxMin;
                info.max = model.groupInfo[gi].boundingBoxMax;
            } else {
                info.flags = model.groups[gi].flags;
                info.min = model.groups[gi].boundingBoxMin;
                info.max = model.groups[gi].boundingBoxMax;
            }
            auto& walk = modelData.liquidWalk[gi];
            walk.min = info.min;
            walk.max = info.max;
            if (gi >= model.groups.size()) continue;
            info.areaGroupId = model.groups[gi].areaGroupId;
            walk.flags = model.groups[gi].flags;
            walk.loaded = true;
            const auto& g = model.groups[gi];
            const uint32_t liquid = pipeline::wmoGroupLiquidType(g.liquidType, g.flags, model.flags);
            if (!g.vertices.empty() && liquid_place::groupFilled(liquid, g.liquid.xTiles, g.liquid.yTiles)) {
                modelData.filledLiquid[gi] = liquid;
                filledGroupsLoaded_ = true;
            }
            const uint32_t first = model.groups[gi].portalStart;
            const uint32_t end = first + model.groups[gi].portalCount;
            for (uint32_t r = first; r < end && r < model.portalRefs.size(); ++r) {
                modelData.minimapLinks[gi].push_back({model.portalRefs[r].groupIndex, model.portalRefs[r].portalIndex});
                walk.past.push_back(model.portalRefs[r].groupIndex);
            }
        }
        // Each portal's corners, which the client tests against the area.
        modelData.minimapPortals.assign(model.portals.size(), {});
        for (size_t pi = 0; pi < model.portals.size(); ++pi) {
            const auto& portal = model.portals[pi];
            for (uint32_t v = 0; v < portal.vertexCount; ++v) {
                const size_t at = static_cast<size_t>(portal.startVertex) + v;
                if (at < model.portalVertices.size()) modelData.minimapPortals[pi].push_back(model.portalVertices[at]);
            }
        }
    }
    // Which groups list each doodad (MODR), by the group's own number.
    modelData.doodadGroups.assign(model.doodads.size(), {});
    for (size_t gi = 0; gi < model.groups.size(); ++gi) {
        for (uint16_t ref : model.groups[gi].doodadRefs) {
            if (ref < modelData.doodadGroups.size()) modelData.doodadGroups[ref].push_back(static_cast<uint32_t>(gi));
        }
    }
    modelData.portalWalkFlags.resize(model.groups.size());
    for (size_t gi = 0; gi < model.groups.size(); ++gi) {
        modelData.portalWalkFlags[gi] = modelData.minimapGroups[gi].flags |
                                        (model.groups[gi].flags & wmo_portal_walk::kAlways);
    }
    modelData.fogs = model.fogs;
    modelData.groupFogIndices.resize(model.groups.size());
    for (size_t gi = 0; gi < model.groups.size(); gi++) {
        for (int k = 0; k < 4; ++k) {
            modelData.groupFogIndices[gi][k] = static_cast<uint8_t>(model.groups[gi].fogIndices[k]);
        }
    }

    if (!modelData.portals.empty()) {
        core::Logger::getInstance().debug("WMO portals: ", modelData.portals.size(),
                                          " refs: ", modelData.portalRefs.size());
    }

    // Store doodad templates (M2 models placed in WMO) for instancing later
    if (!model.doodadSets.empty() && !model.doodads.empty()) {
        const auto& doodadSet = model.doodadSets[0];  // Use first doodad set
        const std::vector<uint8_t> interiorDoodads = pipeline::wmo_doodad_light::interiorDoodads(model);
        for (uint32_t di = 0; di < doodadSet.count; di++) {
            uint32_t doodadIdx = doodadSet.startIndex + di;
            if (doodadIdx >= model.doodads.size()) break;

            const auto& doodad = model.doodads[doodadIdx];
            auto nameIt = model.doodadNames.find(doodad.nameIndex);
            if (nameIt == model.doodadNames.end()) continue;

            std::string m2Path = nameIt->second;
            if (m2Path.empty()) continue;

            m2Path = pipeline::modelPathToM2(m2Path);

            // Build doodad's local transform (WoW coordinates)
            // WMO doodads use quaternion rotation
            glm::quat fixedRotation(doodad.rotation.w, doodad.rotation.x, doodad.rotation.y, doodad.rotation.z);

            glm::mat4 localTransform(1.0f);
            localTransform = glm::translate(localTransform, doodad.position);
            localTransform *= glm::mat4_cast(fixedRotation);
            localTransform = glm::scale(localTransform, glm::vec3(doodad.scale));

            DoodadTemplate doodadTemplate;
            doodadTemplate.m2Path = m2Path;
            doodadTemplate.localTransform = localTransform;
            if (doodadIdx < interiorDoodads.size() && interiorDoodads[doodadIdx]) {
                const auto light = pipeline::wmo_doodad_light::doodadLight(doodad.color);
                doodadTemplate.interiorLit = true;
                doodadTemplate.interiorAmbient = light.ambient;
                doodadTemplate.interiorDirect = light.direct;
            }
            modelData.doodadTemplates.push_back(doodadTemplate);

        }

        if (!modelData.doodadTemplates.empty()) {
            core::Logger::getInstance().debug("WMO has ", modelData.doodadTemplates.size(), " doodad templates");
        }
    }

    modelData.setupDone = true;

    // Every non-empty source group must have arrived. Uploading them across
    // several calls under a time budget makes it possible to lose one at a
    // resume point without anything else noticing: the model still loads, still
    // renders, and is simply missing pieces of itself.
    size_t expectedGroups = 0;
    for (const auto& g : model.groups) {
        if (!g.vertices.empty() && !g.indices.empty()) expectedGroups++;
    }
    if (modelData.groups.size() != expectedGroups) {
        core::Logger::getInstance().error(
            "WMO ", id, " uploaded ", modelData.groups.size(), " of ", expectedGroups,
            " groups - geometry is missing from this model");
    }

    // Read before the move: the log line below reports what was stored, and
    // modelData no longer owns it afterwards.
    const uint32_t loadedGroupCount = modelData.loadedGroups;
    registerRtModel(id, modelData);
    loadedModels[id] = std::move(modelData);
    loadingModels_.erase(id);
    core::Logger::getInstance().debug("WMO model ", id, " loaded successfully (", loadedGroupCount, " groups)");
    return ModelLoadResult::Complete;
}

bool WMORenderer::isModelLoaded(uint32_t id) const {
    return loadedModels.find(id) != loadedModels.end();
}

bool WMORenderer::instanceHasCollisionGeometry(uint32_t instanceId) const {
    auto it = std::find_if(instances.begin(), instances.end(),
                           [instanceId](const WMOInstance& inst) { return inst.id == instanceId; });
    if (it == instances.end()) return false;
    auto model = loadedModels.find(it->modelId);
    return model != loadedModels.end() && model->second.setupDone &&
           !model->second.groups.empty();
}

void WMORenderer::unloadModel(uint32_t id) {
    // This frame's draw lists point at instances by index and at models:
    // the motion pass at the frame's end must not read them now.
    motionSeenSerial_ = renderSerial_;
    auto it = loadedModels.find(id);
    if (it == loadedModels.end()) {
        return;
    }
    releaseRtModel(id);

    // Free GPU resources - defer because in-flight command buffers may
    // still reference this model's vertex/index buffers and descriptors.
    for (auto& group : it->second.groups) {
        destroyGroupGPU(group, /*defer=*/true);
    }

    loadedModels.erase(it);
    core::Logger::getInstance().info("WMO model ", id, " unloaded");
}

void WMORenderer::cleanupUnusedModels() {
    // Build set of model IDs that are still referenced by instances
    std::unordered_set<uint32_t> usedModelIds;
    for (const auto& instance : instances) {
        usedModelIds.insert(instance.modelId);
    }

    // Find and remove models with no instances
    std::vector<uint32_t> toRemove;
    for (const auto& [id, model] : loadedModels) {
        if (usedModelIds.find(id) == usedModelIds.end()) {
            toRemove.push_back(id);
        }
    }

    // unloadModel() routes every group buffer, material UBO, and descriptor
    // through deferAfterAllFrameFences(). Do not stall the entire device here;
    // periodic cleanup can otherwise introduce a visible hitch every time a
    // streamed WMO leaves the active set.
    for (uint32_t id : toRemove) {
        unloadModel(id);
    }

    if (!toRemove.empty()) {
        core::Logger::getInstance().info("WMO cleanup: removed ", toRemove.size(), " unused models, ", loadedModels.size(), " remaining");
    }
}

uint32_t WMORenderer::createInstance(uint32_t modelId, const glm::vec3& position,
                                     const glm::vec3& rotation, float scale) {
    // Check if model is loaded
    if (loadedModels.find(modelId) == loadedModels.end()) {
        core::Logger::getInstance().error("Cannot create instance of unloaded WMO model ", modelId);
        return 0;
    }

    WMOInstance instance;
    instance.id = nextInstanceId++;
    instance.modelId = modelId;
    instance.position = position;
    instance.rotation = rotation;
    instance.scale = scale;
    instance.updateModelMatrix();
    const ModelData& model = loadedModels[modelId];
    transformAABB(instance.modelMatrix, model.boundingBoxMin, model.boundingBoxMax,
                  instance.worldBoundsMin, instance.worldBoundsMax);

    // Pre-compute world-space group bounds to avoid per-frame transformAABB
    instance.worldGroupBounds.reserve(model.groups.size());
    for (const auto& group : model.groups) {
        glm::vec3 gMin, gMax;
        transformAABB(instance.modelMatrix, group.boundingBoxMin, group.boundingBoxMax, gMin, gMax);
        gMin -= glm::vec3(0.5f);
        gMax += glm::vec3(0.5f);
        instance.worldGroupBounds.emplace_back(gMin, gMax);
    }

    instances.push_back(instance);
    size_t idx = instances.size() - 1;
    instanceIndexById[instance.id] = idx;
    insertBounds(spatialGrid, instance.worldBoundsMin, instance.worldBoundsMax, instance.id);
    noteChangedBounds(instance.worldBoundsMin, instance.worldBoundsMax);
    ++instanceGeneration_;
    core::Logger::getInstance().debug("Created WMO instance ", instance.id, " (model ", modelId, ")");
    return instance.id;
}

/// Recomputes an instance's world bounds from its model matrix.
///
/// Called whenever the matrix changes, which happens two ways: a plain move,
/// and a transport being handed a whole transform by the server. Both used to
/// do this themselves.
///
/// The half-unit of padding on each group's box is deliberate. The bounds are
/// what a collision query tests before it looks at triangles, and a box fitted
/// exactly to its geometry rejects a query that starts on the surface, so a
/// character standing on a floor can fail to find the floor it is standing on.
void WMORenderer::refreshInstanceBounds(WMOInstance& inst) {
    auto modelIt = loadedModels.find(inst.modelId);
    if (modelIt == loadedModels.end()) return;

    const ModelData& model = modelIt->second;
    transformAABB(inst.modelMatrix, model.boundingBoxMin, model.boundingBoxMax,
                  inst.worldBoundsMin, inst.worldBoundsMax);
    inst.worldGroupBounds.clear();
    inst.worldGroupBounds.reserve(model.groups.size());
    for (const auto& group : model.groups) {
        glm::vec3 gMin, gMax;
        transformAABB(inst.modelMatrix, group.boundingBoxMin, group.boundingBoxMax, gMin, gMax);
        gMin -= glm::vec3(0.5f);
        gMax += glm::vec3(0.5f);
        inst.worldGroupBounds.emplace_back(gMin, gMax);
    }
}

void WMORenderer::setInstancePosition(uint32_t instanceId, const glm::vec3& position) {
    auto idxIt = instanceIndexById.find(instanceId);
    if (idxIt == instanceIndexById.end()) return;
    auto& inst = instances[idxIt->second];
    inst.position = position;
    inst.updateModelMatrix();
    const glm::vec3 oldBoundsMin = inst.worldBoundsMin;
    const glm::vec3 oldBoundsMax = inst.worldBoundsMax;
    refreshInstanceBounds(inst);
    // This instance alone, as setInstanceTransform does.
    refileBounds(spatialGrid, oldBoundsMin, oldBoundsMax,
                 inst.worldBoundsMin, inst.worldBoundsMax, instanceId);
}

void WMORenderer::setInstanceIsTransport(uint32_t instanceId, bool isTransport) {
    auto idxIt = instanceIndexById.find(instanceId);
    if (idxIt == instanceIndexById.end()) return;
    instances[idxIt->second].isTransport = isTransport;
}

bool WMORenderer::instanceHasFace(uint32_t instanceId, uint32_t owner, const glm::vec3& at) const {
    const auto found = std::find_if(instances.begin(), instances.end(),
                                    [&](const auto& instance) { return instance.id == instanceId; });
    if (found == instances.end()) return false;
    const auto model = loadedModels.find(found->modelId);
    // As gatherCollisionFacets makes it: the file's number over the group's.
    if (model == loadedModels.end() || ((model->second.wmoId << 12) & ~0xfffu) != (owner & ~0xfffu)) return false;
    constexpr float kEdge = 0.1f;
    return glm::all(glm::greaterThanEqual(at, found->worldBoundsMin - kEdge)) &&
           glm::all(glm::lessThanEqual(at, found->worldBoundsMax + kEdge));
}

std::optional<glm::mat4> WMORenderer::getInstanceModelMatrix(uint32_t instanceId) const {
    auto idxIt = instanceIndexById.find(instanceId);
    if (idxIt == instanceIndexById.end()) return std::nullopt;
    return instances[idxIt->second].modelMatrix;
}

bool WMORenderer::getInstanceWorldBounds(uint32_t instanceId, glm::vec3& outMin, glm::vec3& outMax) const {
    const auto idxIt = instanceIndexById.find(instanceId);
    if (idxIt == instanceIndexById.end() || idxIt->second >= instances.size()) return false;
    outMin = instances[idxIt->second].worldBoundsMin;
    outMax = instances[idxIt->second].worldBoundsMax;
    return true;
}

void WMORenderer::setInstanceHidden(uint32_t instanceId, bool hidden) {
    auto idxIt = instanceIndexById.find(instanceId);
    if (idxIt == instanceIndexById.end()) return;
    instances[idxIt->second].hidden = hidden;
}

void WMORenderer::setInstanceHighlight(uint32_t instanceId, bool on) {
    auto idxIt = instanceIndexById.find(instanceId);
    if (idxIt == instanceIndexById.end()) return;
    instances[idxIt->second].highlighted = on;
}

void WMORenderer::clearInstanceHighlights() {
    for (auto& inst : instances) inst.highlighted = false;
}

void WMORenderer::setInstanceVisualDelta(uint32_t instanceId, const glm::mat4& delta) {
    auto idxIt = instanceIndexById.find(instanceId);
    if (idxIt == instanceIndexById.end()) return;
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++)
            if (!std::isfinite(delta[c][r])) return;
    auto& inst = instances[idxIt->second];
    const bool any = delta != glm::mat4(1.0f);
    if (inst.hasVisualDelta == any && (!any || inst.visualDelta == delta)) return;
    inst.hasVisualDelta = any;
    inst.visualDelta = any ? delta : glm::mat4(1.0f);
    // Its doodads ride with it, drawn only: their own transforms, which
    // their collision reads, stay the hull's.
    if (m2Renderer_) {
        for (const auto& doodad : inst.doodads) {
            if (any) m2Renderer_->setInstanceVisualDelta(doodad.m2InstanceId, delta);
            else m2Renderer_->clearInstanceVisualDelta(doodad.m2InstanceId);
        }
    }
}

void WMORenderer::setInstanceTransform(uint32_t instanceId, const glm::mat4& transform) {
    auto idxIt = instanceIndexById.find(instanceId);
    if (idxIt == instanceIndexById.end()) return;
    auto& inst = instances[idxIt->second];

    // Decompose transform to position/rotation/scale
    inst.position = glm::vec3(transform[3]);

    // Extract rotation (assuming uniform scale)
    glm::mat3 rotationMatrix(transform);
    float scaleX = glm::length(glm::vec3(transform[0]));
    float scaleY = glm::length(glm::vec3(transform[1]));
    float scaleZ = glm::length(glm::vec3(transform[2]));
    inst.scale = scaleX;  // Assume uniform scale

    if (scaleX > 0.0001f) rotationMatrix[0] /= scaleX;
    if (scaleY > 0.0001f) rotationMatrix[1] /= scaleY;
    if (scaleZ > 0.0001f) rotationMatrix[2] /= scaleZ;

    inst.rotation = glm::vec3(0.0f);  // Euler angles not directly used, so zero them

    // Update model matrix and bounds
    inst.modelMatrix = transform;
    inst.invModelMatrix = glm::inverse(transform);

    const glm::vec3 oldBoundsMin = inst.worldBoundsMin;
    const glm::vec3 oldBoundsMax = inst.worldBoundsMax;
    refreshInstanceBounds(inst);

    // Propagate transform to child M2 doodads (chairs, furniture on transports)
    if (m2Renderer_ && !inst.doodads.empty()) {
        for (const auto& doodad : inst.doodads) {
            glm::mat4 worldTransform = inst.modelMatrix * doodad.localTransform;
            m2Renderer_->setInstanceTransform(doodad.m2InstanceId, worldTransform);
        }
    }

    // Only this instance moves in the grid, as the M2 renderer does it. Every
    // transport calls this every frame, and rebuilding the whole index for
    // each - every WMO instance filed again into every cell it covers - was
    // 70 ms a frame in Dalaran, a city of large WMOs on a continent of them.
    refileBounds(spatialGrid, oldBoundsMin, oldBoundsMax,
                 inst.worldBoundsMin, inst.worldBoundsMax, instanceId);
}

void WMORenderer::addDoodadToInstance(uint32_t instanceId, uint32_t m2InstanceId, const glm::mat4& localTransform) {
    auto it = std::find_if(instances.begin(), instances.end(),
                          [instanceId](const WMOInstance& inst) { return inst.id == instanceId; });
    if (it == instances.end()) {
        // Nothing to parent to. The M2 was already created, so silently dropping
        // it here leaves it stranded at the origin, drawn nowhere and owned by
        // no one - invisible in a way that looks exactly like a load failure.
        core::Logger::getInstance().warning(
            "WMO doodad has no parent instance ", instanceId,
            " - M2 instance ", m2InstanceId, " left at the origin");
        return;
    }
    WMOInstance::DoodadInfo doodad;
    doodad.m2InstanceId = m2InstanceId;
    doodad.localTransform = localTransform;
    it->doodads.push_back(doodad);

    // Place it immediately rather than waiting for the parent's next transform
    // push, so it is never drawn at the origin for a frame and never sits there
    // indefinitely if the parent is static.
    if (m2Renderer_) {
        m2Renderer_->setInstanceTransform(m2InstanceId, it->modelMatrix * localTransform);
        // And riding with its hull, if the hull rides the waves.
        if (it->hasVisualDelta) m2Renderer_->setInstanceVisualDelta(m2InstanceId, it->visualDelta);
    }
}

void WMORenderer::addRoomDoodad(uint32_t instanceId, uint32_t m2InstanceId, uint32_t doodadIndex) {
    const auto idx = instanceIndexById.find(instanceId);
    if (idx == instanceIndexById.end() || idx->second >= instances.size()) return;
    WMOInstance& inst = instances[idx->second];
    const auto mdl = loadedModels.find(inst.modelId);
    if (mdl == loadedModels.end() || doodadIndex >= mdl->second.doodadGroups.size()) return;
    // Only a doodad of rooms alone: the outside's are drawn with the outside.
    const auto& groups = mdl->second.doodadGroups[doodadIndex];
    if (groups.empty()) return;
    const auto& flags = mdl->second.portalWalkFlags;
    for (uint32_t g : groups) {
        if (g >= flags.size() || (flags[g] & wmo_portal_walk::kShowsOutside) != 0) return;
    }
    inst.roomDoodads.push_back({m2InstanceId, doodadIndex, false});
}

void WMORenderer::updateRoomDoodads(const Camera& camera) {
    if (!m2Renderer_) return;
    WOWEE_PROFILE_SCOPE("wmo: room doodads", Cpu);
    const glm::mat4 viewProj = camera.getProjectionMatrix() * camera.getViewMatrix();
    const glm::vec3 camPos = camera.getPosition();
    Frustum frustum;
    frustum.extractFromMatrix(viewProj);
    std::vector<CameraRoom> rooms;
    bool roomsKnown = false;
    // Whether any building's face or the ground is under the camera
    // (wmo_portal_walk::insideUnwalkable), asked once when first needed.
    bool belowKnown = false, anythingBelow = false;
    std::vector<uint32_t> starts;
    for (size_t ii = 0; ii < instances.size(); ++ii) {
        WMOInstance& inst = instances[ii];
        if (inst.roomDoodads.empty()) continue;
        const auto mdl = loadedModels.find(inst.modelId);
        const ModelData* model = mdl != loadedModels.end() ? &mdl->second : nullptr;
        std::vector<std::optional<wmo_portal_walk::Rect>> seen;
        // One without portals has no way in to walk: drawn as before.
        bool cull = model && !model->portals.empty();
        // A building out of view has none of its groups drawn.
        if (cull && !inst.hidden && frustum.intersectsAABB(inst.worldBoundsMin, inst.worldBoundsMax)) {
            if (!roomsKnown) {
                rooms = cameraRooms(camPos, viewProj);
                roomsKnown = true;
            }
            starts.clear();
            const CameraRoom* room = nullptr;
            for (const CameraRoom& r : rooms) {
                if (r.instance == ii) room = &r;
            }
            const glm::vec3 localEye = glm::vec3(inst.invModelMatrix * glm::vec4(camPos, 1.0f));
            if (room) {
                // From the camera's rooms.
                starts = room->groups;
            } else {
                // A camera in a room's box and in no box of the outside, with
                // nothing at all under it - no building's face, no ground - is
                // taken for inside somewhere the walk cannot start from: its
                // doodads all drawn, as before, rather than a room emptied
                // around the camera. Over another floor it is outside (V457).
                bool inRoomBox = false, inOutsideBox = false;
                for (const auto& g : model->groups) {
                    if (localEye.x < g.boundingBoxMin.x || localEye.x > g.boundingBoxMax.x ||
                        localEye.y < g.boundingBoxMin.y || localEye.y > g.boundingBoxMax.y ||
                        localEye.z < g.boundingBoxMin.z || localEye.z > g.boundingBoxMax.z)
                        continue;
                    const uint32_t f = g.groupIndex < model->portalWalkFlags.size()
                                           ? model->portalWalkFlags[g.groupIndex] : 0u;
                    ((f & wmo_portal_walk::kExterior) != 0 ? inOutsideBox : inRoomBox) = true;
                }
                if (!belowKnown) {
                    belowKnown = true;
                    anythingBelow = cameraGround_ && *cameraGround_ < camPos.z;
                    for (const FaceBelow& f : facesBelowCamera(camPos, cameraGround_)) {
                        if (f.instance) anythingBelow = true;
                    }
                }
                if (wmo_portal_walk::insideUnwalkable(inRoomBox, inOutsideBox, anythingBelow)) cull = false;
                // From outside: in from each of its outside's groups in view.
                for (size_t gi = 0; gi < model->groups.size(); ++gi) {
                    const uint32_t number = model->groups[gi].groupIndex;
                    if (number >= model->portalWalkFlags.size() ||
                        (model->portalWalkFlags[number] & wmo_portal_walk::kExterior) == 0)
                        continue;
                    if (gi < inst.worldGroupBounds.size() &&
                        !frustum.intersectsAABB(inst.worldGroupBounds[gi].first, inst.worldGroupBounds[gi].second))
                        continue;
                    starts.push_back(number);
                }
            }
            if (cull) seen = wmo_portal_walk::groupsSeen(model->portalWalk(), starts, localEye,
                                               viewProj * inst.modelMatrix);
        }
        // Each room's part of the screen as a frustum, made as first asked.
        std::vector<std::optional<Frustum>> through(seen.size());
        for (auto& rd : inst.roomDoodads) {
            bool shown = !cull;
            if (cull && model && !seen.empty() && rd.doodadIndex < model->doodadGroups.size()) {
                glm::vec3 center(0.0f);
                float radius = 0.0f;
                const bool known = m2Renderer_->instanceCullSphere(rd.m2InstanceId, center, radius);
                shown = wmo_portal_walk::doodadSeen(
                    model->doodadGroups[rd.doodadIndex], model->portalWalkFlags, seen,
                    [&](uint32_t g, const wmo_portal_walk::Rect& r) {
                        if (!known || radius <= 0.0f) return true;
                        auto& f = through[g];
                        if (!f) {
                            f.emplace();
                            f->extractFromMatrix(wmo_portal_walk::throughRect(r, viewProj));
                        }
                        return f->intersectsSphere(center, radius);
                    });
            }
            if (rd.hidden != !shown) {
                rd.hidden = !shown;
                m2Renderer_->setInstanceRoomHidden(rd.m2InstanceId, rd.hidden);
            }
        }
    }
}

size_t WMORenderer::instanceDoodadCount(uint32_t instanceId) const {
    const auto it = instanceIndexById.find(instanceId);
    return it != instanceIndexById.end() && it->second < instances.size() ? instances[it->second].doodads.size() : 0;
}

size_t WMORenderer::setInstanceShipDoodadAnimation(uint32_t instanceId, uint32_t onlyWith,
                                                   uint32_t animationId, int thenAnimationId, size_t from) {
    if (!m2Renderer_) return 0;
    auto it = std::find_if(instances.begin(), instances.end(),
                           [instanceId](const WMOInstance& inst) { return inst.id == instanceId; });
    if (it == instances.end()) return 0;
    for (size_t i = from; i < it->doodads.size(); ++i) {
        const auto& doodad = it->doodads[i];
        if (!m2Renderer_->hasAnimation(doodad.m2InstanceId, onlyWith)) continue;
        if (thenAnimationId >= 0) {
            m2Renderer_->setInstanceAnimationThen(doodad.m2InstanceId, animationId,
                                                  static_cast<uint32_t>(thenAnimationId));
        } else {
            m2Renderer_->setInstanceAnimation(doodad.m2InstanceId, animationId, true);
        }
    }
    return it->doodads.size();
}

uint32_t WMORenderer::firstDoodadWithAnimation(uint32_t instanceId, uint32_t animationId) const {
    if (!m2Renderer_) return 0;
    auto it = std::find_if(instances.begin(), instances.end(),
                           [instanceId](const WMOInstance& inst) { return inst.id == instanceId; });
    if (it == instances.end()) return 0;
    for (const auto& doodad : it->doodads) {
        if (m2Renderer_->hasAnimation(doodad.m2InstanceId, animationId)) return doodad.m2InstanceId;
    }
    return 0;
}

const std::vector<WMORenderer::DoodadTemplate>* WMORenderer::getDoodadTemplates(uint32_t modelId) const {
    auto it = loadedModels.find(modelId);
    if (it != loadedModels.end() && !it->second.doodadTemplates.empty()) {
        return &it->second.doodadTemplates;
    }
    return nullptr;
}

bool WMORenderer::hasInstance(uint32_t instanceId) const {
    return std::find_if(instances.begin(), instances.end(),
                        [instanceId](const WMOInstance& inst) { return inst.id == instanceId; })
           != instances.end();
}

void WMORenderer::removeInstance(uint32_t instanceId) {
    removeInstances(std::vector<uint32_t>{instanceId});
}

void WMORenderer::removeInstances(const std::vector<uint32_t>& instanceIds) {
    if (instanceIds.empty() || instances.empty()) {
        return;
    }
    // This frame's draw lists point at instances by index and at models:
    // the motion pass at the frame's end must not read them now.
    motionSeenSerial_ = renderSerial_;

    std::unordered_set<uint32_t> toRemove(instanceIds.begin(), instanceIds.end());
    // The removed instances leave the grid and take their doodads with them,
    // both in one batch. Refiling all that remain instead cost 12-25 ms a tile:
    // a city WMO reaches into thousands of cells. Removing doodads one at a
    // time re-walked every M2 instance for each.
    std::vector<uint32_t> doodadIds;
    for (const auto& inst : instances) {
        if (toRemove.find(inst.id) == toRemove.end()) {
            continue;
        }
        eraseBounds(spatialGrid, inst.worldBoundsMin, inst.worldBoundsMax, inst.id);
        noteChangedBounds(inst.worldBoundsMin, inst.worldBoundsMax);
        for (const auto& doodad : inst.doodads) {
            doodadIds.push_back(doodad.m2InstanceId);
        }
        // Its room doodads are its tile's M2s; should one outlive it, it is
        // drawn as before rather than left hidden.
        if (m2Renderer_) {
            for (const auto& rd : inst.roomDoodads) {
                if (rd.hidden) m2Renderer_->setInstanceRoomHidden(rd.m2InstanceId, false);
            }
        }
    }
    if (m2Renderer_) {
        m2Renderer_->removeInstances(doodadIds);
    }

    const size_t oldSize = instances.size();
    instances.erase(std::remove_if(instances.begin(), instances.end(),
                   [&toRemove](const WMOInstance& inst) {
                       return toRemove.find(inst.id) != toRemove.end();
                   }),
                   instances.end());

    if (instances.size() != oldSize) {
        ++instanceGeneration_;
        instanceIndexById.clear();
        for (size_t i = 0; i < instances.size(); i++) {
            instanceIndexById[instances[i].id] = i;
        }
        core::Logger::getInstance().debug("Removed ", (oldSize - instances.size()),
                                          " WMO instances (batched)");
    }
}

void WMORenderer::clearInstances() {
    // This frame's draw lists point at instances by index and at models:
    // the motion pass at the frame's end must not read them now.
    motionSeenSerial_ = renderSerial_;
    if (m2Renderer_) {
        for (const auto& inst : instances) {
            for (const auto& doodad : inst.doodads) {
                m2Renderer_->removeInstance(doodad.m2InstanceId);
            }
        }
    }
    for (const auto& inst : instances) noteChangedBounds(inst.worldBoundsMin, inst.worldBoundsMax);
    instances.clear();
    spatialGrid.clear();
    instanceIndexById.clear();
    ++instanceGeneration_;
    core::Logger::getInstance().info("Cleared all WMO instances");
}

void WMORenderer::clearAll() {
    clearInstances();
    // A normal map still being made is for a texture about to go.
    ++textureCacheEpoch_;

    if (vkCtx_) {
        VkDevice device = vkCtx_->getDevice();
        VmaAllocator allocator = vkCtx_->getAllocator();
        ::wowee::rendering::deviceWaitIdle(device);

        // Free GPU resources for loaded models
        for (auto& [id, model] : loadedModels) {
            releaseRtModel(id);
            for (auto& group : model.groups) {
                destroyGroupGPU(group);
            }
        }
        // And a model a tile was still loading across frames (loadModelIncremental
        // keeps it in loadingModels_): its texture pointers name the cache freed
        // below and its batches' sets come from the pool reset below. Kept, the
        // same model's next load resumed it - after a logout and re-entry the
        // first batch written wrote a destroyed texture into a set the pool no
        // longer had, and the driver faulted (T457).
        for (auto& [id, model] : loadingModels_) {
            for (auto& group : model.groups) destroyGroupGPU(group);
        }

        // Free cached textures
        for (auto& [path, entry] : textureCache) {
            if (entry.texture) entry.texture->destroy(device, allocator);
            if (entry.normalHeightMap) entry.normalHeightMap->destroy(device, allocator);
        }

        // Reset descriptor pool so new allocations succeed after reload -
        // once what is still queued to free sets from it has run. A group
        // unloaded with its tile, or a batch's set retired for one with a
        // normal map, waits for the frame fences to free its set; reset
        // under it, that free named a set the pool no longer had (ten
        // "Invalid VkDescriptorSet" from vkFreeDescriptorSets on every
        // far teleport within a map).
        vkCtx_->flushDeferredCleanup();
        if (materialDescPool_) {
            vkResetDescriptorPool(device, materialDescPool_, 0);
        }
    }

    loadedModels.clear();
    loadingModels_.clear();
    textureCache.clear();
    textureCacheBytes_ = 0;
    textureCacheCounter_ = 0;
    failedTextureCache_.clear();
    failedTextureRetryAt_.clear();
    loggedTextureLoadFails_.clear();
    textureLookupSerial_ = 0;
    textureBudgetRejectWarnings_ = 0;

    LOG_INFO("Cleared all WMO models, instances, and texture cache");
}

void WMORenderer::setCollisionFocus(const glm::vec3& worldPos, float radius) {
    collisionFocus.set(worldPos, radius);
}
// setLighting is now a no-op (lighting is in the per-frame UBO)

void WMORenderer::resetQueryStats() {
    queryTimeMs = 0.0;
    queryCallCount = 0;
    currentFrameId++;
}

void WMORenderer::rebuildSpatialIndex() {
    spatialGrid.clear();
    instanceIndexById.clear();
    instanceIndexById.reserve(instances.size());

    for (size_t i = 0; i < instances.size(); i++) {
        const auto& inst = instances[i];
        instanceIndexById[inst.id] = i;

        insertBounds(spatialGrid, inst.worldBoundsMin, inst.worldBoundsMax, inst.id);
    }
}

void WMORenderer::gatherCandidates(const glm::vec3& queryMin, const glm::vec3& queryMax,
                                   std::vector<size_t>& outIndices) const {
    outIndices.clear();

    // Hidden instances are filtered here rather than in each caller: every
    // collision, floor and containment query in this file reaches the world
    // through this one function, and a transport that is on another continent
    // must not be standable on this one.
    gatherIds(spatialGrid, queryMin, queryMax, tl_candidateIdScratch,
              [&](uint32_t id) {
                  auto idxIt = instanceIndexById.find(id);
                  if (idxIt != instanceIndexById.end() && !instances[idxIt->second].hidden) {
                      outIndices.push_back(idxIt->second);
                  }
              });

    // Safety fallback: if the grid misses due streaming/index drift, avoid
    // tunneling by scanning all instances instead of returning no candidates.
    if (outIndices.empty() && !instances.empty()) {
        outIndices.reserve(instances.size());
        for (size_t i = 0; i < instances.size(); i++) {
            if (!instances[i].hidden) outIndices.push_back(i);
        }
    }
}

void WMORenderer::prepareRender() {
    ++currentFrameId;

    // Update material UBOs if settings changed (mapped memory writes - main thread only)
    if (materialSettingsDirty_) {
        materialSettingsDirty_ = false;
        for (auto& [modelId, model] : loadedModels) {
            for (auto& group : model.groups) {
                for (auto& mb : group.mergedBatches) {
                    if (!mb.materialUBO) continue;
                    VmaAllocationInfo allocInfo{};
                    vmaGetAllocationInfo(vkCtx_->getAllocator(), mb.materialUBOAlloc, &allocInfo);
                    if (allocInfo.pMappedData) {
                        auto* ubo = reinterpret_cast<WMOMaterialUBO*>(allocInfo.pMappedData);
                        ubo->enableNormalMap = normalMappingEnabled_ ? 1 : 0;
                        ubo->normalMapStrength = normalMapStrength_;
                    }
                }
            }
        }
    }
}

void WMORenderer::render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, const Camera& camera,
                         const glm::vec3* viewerPos, bool gbuffer) {
    deferredBlends_.clear();
    if (!opaquePipeline_ || instances.empty() || (gbuffer && !gbufferOpaquePipeline_)) {
        lastDrawCalls = 0;
        return;
    }

    lastDrawCalls = 0;

    // Extract frustum planes for proper culling
    glm::mat4 viewProj = camera.getProjectionMatrix() * camera.getViewMatrix();
    Frustum frustum;
    frustum.extractFromMatrix(viewProj);

    lastPortalCulledGroups = 0;
    lastDistanceCulledGroups = 0;
    lastFrustumCulledGroups = 0;

    // ── Phase 1: Visibility culling ──────────────────────────
    // Was loadedModels.count(modelId) per instance - but cullInstance below
    // already does loadedModels.find() and bails on miss, so this pre-filter
    // was a redundant hashmap lookup per instance every frame. Just include
    // every instance; the cull step prunes unloaded ones.
    visibleInstances_.clear();
    visibleInstances_.reserve(instances.size());
    for (size_t i = 0; i < instances.size(); ++i) {
        visibleInstances_.push_back(i);
    }

    glm::vec3 camPos = camera.getPosition();
    const glm::vec3 camForward = camera.getForward();
    // Portal culling seeds from both the camera and the character. Either one
    // alone has a way to be wrong - a third-person camera can end up inside a
    // wall or a broom cupboard, and a character can sit in a loose interior AABB
    // while visually outside - and being wrong here does not mean drawing a
    // little too much, it means the building vanishes. Seeding from both is a
    // superset of either, so it can only ever add groups.
    const glm::vec3 portalViewerPos = viewerPos ? *viewerPos : camPos;
    const std::vector<CameraRoom> rooms =
        testExteriorRule ? cameraRooms(camPos, viewProj) : std::vector<CameraRoom>{};
    lastExteriorCull_.clear();
    bool doPortalCull = portalCulling && cullingEnabled_;
    bool doDistanceCull = distanceCulling && cullingEnabled_;

    auto cullInstance = [&](size_t instIdx, InstanceDrawList& result) {
        // Retire the slot before anything can return. drawLists_ is reused
        // across frames, so a slot that bails out below would otherwise keep
        // last frame's model pointer - and unloading a map clears
        // loadedModels, which frees what that pointer names. The draw loop
        // only tests it against null, so a stale one is followed.
        result.model = nullptr;
        result.visibleGroups.clear();
        result.portalCulled = 0;
        result.distanceCulled = 0;
        result.frustumCulled = 0;
        result.instanceIndex = instIdx;

        if (instIdx >= instances.size()) return;
        const auto& instance = instances[instIdx];
        // Somewhere else entirely - see setInstanceHidden.
        if (instance.hidden) return;
        auto mdlIt = loadedModels.find(instance.modelId);
        if (mdlIt == loadedModels.end()) return;
        const ModelData& model = mdlIt->second;

        result.model = &model;   // cache so the draw-list loop doesn't redo the hash lookup

        // Portal-based visibility - reuse member scratch buffer (avoid per-frame alloc)
        bool usePortalCulling = doPortalCull && !model.portals.empty() && !model.portalRefs.empty();
        const glm::vec3 localRealCam =
            glm::vec3(instance.invModelMatrix * glm::vec4(camPos, 1.0f));
        if (usePortalCulling) {
            // If the camera is outside all groups, skip portal culling entirely.
            // This is what makes it safe for the traversal below to start from
            // the camera: an orbiting third-person camera that has left the
            // building never reaches the walk at all.
            int camGroup = findContainingGroup(model, localRealCam);
            if (camGroup < 0) {
                usePortalCulling = false;
            } else {
                // Entranceways and awnings: the best-fit AABB often claims an
                // interior group while the camera is visually outside (interior
                // boxes spill past the doorway). Only trust portal traversal
                // when the camera group is interior-only - the same rule
                // getVisibleGroupsViaPortals applies to the viewer position.
                constexpr uint32_t WMO_GROUP_FLAG_OUTDOOR = 0x8;
                constexpr uint32_t WMO_GROUP_FLAG_INDOOR = 0x2000;
                const uint32_t gFlags = model.groups[camGroup].groupFlags;
                const bool isIndoor = (gFlags & WMO_GROUP_FLAG_INDOOR) != 0;
                const bool isOutdoor = (gFlags & WMO_GROUP_FLAG_OUTDOOR) != 0;
                if (!isIndoor || isOutdoor) {
                    usePortalCulling = false;
                } else {
                    // Doorway thresholds sit inside both the interior box and
                    // an outdoor street group's box - treat those as outdoors
                    // too (second half of the viewer-side rule).
                    for (size_t gi = 0; gi < model.groups.size(); ++gi) {
                        if (static_cast<int>(gi) == camGroup) continue;
                        const auto& g = model.groups[gi];
                        if (!(g.groupFlags & WMO_GROUP_FLAG_OUTDOOR)) continue;
                        if (localRealCam.x >= g.boundingBoxMin.x && localRealCam.x <= g.boundingBoxMax.x &&
                            localRealCam.y >= g.boundingBoxMin.y && localRealCam.y <= g.boundingBoxMax.y &&
                            localRealCam.z >= g.boundingBoxMin.z && localRealCam.z <= g.boundingBoxMax.z) {
                            usePortalCulling = false;
                            break;
                        }
                    }
                }
            }
        }
        if (usePortalCulling) {
            portalVisibleGroupSet_.clear();
            // Both viewpoints seed the walk. The frustum belongs to the camera,
            // so its group is the principled start - but at a doorway or in a
            // hallway the camera and the character stand in different groups,
            // and seeding from one while testing doors against the other's view
            // is how the interior emptied out. Neither is reliably right on its
            // own, so take both.
            //
            // Ironforge shows this worst because of what rescues everywhere
            // else: exterior groups are seeded unconditionally below, which in a
            // city WMO means the streets and facades stay drawn however the walk
            // goes. Ironforge is interior throughout, that seed contributes
            // almost nothing, and the entire result rests on the traversal.
            const glm::vec3 localViewer =
                glm::vec3(instance.invModelMatrix * glm::vec4(portalViewerPos, 1.0f));
            getVisibleGroupsViaPortals(model, localRealCam, localViewer, frustum,
                                       instance.modelMatrix, portalVisibleGroupSet_);
            // Use the unordered_set directly - was copying into portalVisibleGroups_,
            // sorting it, and binary-searching per group. The set lookup is O(1)
            // per group and skips the per-instance copy + sort.
        }

        // In a room, the exterior groups only through the exits in sight -
        // with or without the culling above, which is off by default. The
        // client draws the outside from inside a building through them alone
        // (wmo_portal_walk.hpp); drawn whole, an exterior shell's faces showed
        // on an interior wall: a roof's planks, lit by the night's blue
        // ambient, beside a shelf in the Goldshire inn's south bedroom.
        const CameraRoom* room = nullptr;
        for (const CameraRoom& r : rooms) {
            if (r.instance == instIdx) room = &r;
        }
        std::string dropped;

        for (size_t gi = 0; gi < model.groups.size(); ++gi) {
            if (usePortalCulling &&
                portalVisibleGroupSet_.find(static_cast<uint32_t>(gi)) == portalVisibleGroupSet_.end()) {
                result.portalCulled++;
                continue;
            }
            if (room && gi < instance.worldGroupBounds.size()) {
                const uint32_t number = model.groups[gi].groupIndex;
                const uint32_t flags = number < model.portalWalkFlags.size() ? model.portalWalkFlags[number] : 0u;
                if ((flags & wmo_portal_walk::kExterior) != 0 && (flags & wmo_portal_walk::kAlways) == 0) {
                    const auto& [gMin, gMax] = instance.worldGroupBounds[gi];
                    if (!room->outside || !room->outsideFrustum.intersectsAABB(gMin, gMax)) {
                        result.portalCulled++;
                        if (testExteriorTrace && frustum.intersectsAABB(gMin, gMax)) dropped += " " + std::to_string(number);
                        continue;
                    }
                }
            }

            // Off screen: a group whose box is wholly outside the camera's
            // frustum draws no pixel. On by default where portal and distance
            // culling are not (cullingEnabled_), because it is the one test
            // with nothing to get wrong: the box is the group's own vertices'
            // (createGroupResources), padded half a yard, and the frustum is
            // the one this pass draws with - the reflection pass's camera for
            // the reflection. Every group of every loaded building used to be
            // recorded and drawn, behind the camera included, which a phone
            // paid for at 12 to 24 ms a frame with few buildings in view.
            // WOWEE_WMO_FRUSTUM_CULL=0 turns it off.
            if (frustumCullGroups_ && gi < instance.worldGroupBounds.size()) {
                const auto& [gMin, gMax] = instance.worldGroupBounds[gi];
                if (!frustum.intersectsAABB(gMin, gMax)) {
                    result.frustumCulled++;
                    continue;
                }
            }

            // Past the far clip: the client's camera has the far clip as its
            // far plane, so nothing of a building lies past it, as nothing of
            // the ground does. A group wholly beyond that plane is not drawn.
            // Drawn regardless, Thunder Bluff's lodges, lift and bridges hung
            // over the horizon from Stonebull Lake, 1200 yards off, with the
            // mesas under them cut at the far clip.
            if (gi < instance.worldGroupBounds.size()) {
                const auto& [gMin, gMax] = instance.worldGroupBounds[gi];
                const glm::vec3 c = (gMin + gMax) * 0.5f - camPos;
                const glm::vec3 h = (gMax - gMin) * 0.5f;
                const float nearestDepth = glm::dot(c, camForward) - glm::dot(h, glm::abs(camForward));
                if (nearestDepth > viewDistance_) {
                    result.distanceCulled++;
                    continue;
                }
            }

            // The distance test used to run whether distanceCulling was set or
            // not - the flag only chose between two distances - so turning that
            // flag off never stopped anything past viewDistance_ disappearing.
            // Now nothing is dropped at all unless culling is asked for.
            if (cullingEnabled_ && gi < instance.worldGroupBounds.size()) {
                const auto& [gMin, gMax] = instance.worldGroupBounds[gi];

                glm::vec3 closestPoint = glm::clamp(camPos, gMin, gMax);
                float distSq = glm::dot(closestPoint - camPos, closestPoint - camPos);
                const float groupViewDistance = doDistanceCull
                    ? std::min(viewDistance_, maxGroupDistance)
                    : viewDistance_;
                if (distSq > groupViewDistance * groupViewDistance) {
                    result.distanceCulled++;
                    continue;
                }
            }

            result.visibleGroups.push_back(static_cast<uint32_t>(gi));
        }
        if (room && testExteriorTrace) {
            std::ostringstream line;
            line << "[" << model.minimapBase << " #" << instance.id << " at " << localRealCam.x << " "
                 << localRealCam.y << " " << localRealCam.z << " in";
            for (uint32_t g : room->groups) line << " " << g;
            line << " outside";
            if (const auto& r = room->outside) line << " " << r->x << " " << r->y << " " << r->z << " " << r->w;
            line << " dropped" << dropped << "]";
            lastExteriorCull_ += line.str();
        }
    };

    // Resize drawLists to match (reuses previous capacity)
    drawLists_.resize(visibleInstances_.size());
    ++renderSerial_;

    // Sequential culling (parallel dispatch overhead > savings for typical instance counts)
    for (size_t j = 0; j < visibleInstances_.size(); ++j) {
        cullInstance(visibleInstances_[j], drawLists_[j]);
    }

    // ── Phase 2: Vulkan draw ────────────────────────────────
    // Select pipeline based on wireframe mode
    VkPipeline activePipeline = (wireframeMode && wireframePipeline_) ? wireframePipeline_ : opaquePipeline_;
    if (gbuffer) {
        activePipeline = (wireframeMode && gbufferWireframePipeline_) ? gbufferWireframePipeline_
                                                                      : gbufferOpaquePipeline_;
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, activePipeline);

    // Bind per-frame descriptor set (set 0)
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout_,
                             0, 1, &perFrameSet, 0, nullptr);

    // The opaque pipeline with back faces culled, for this pass (none in
    // wireframe, which shows every face).
    VkPipeline culledPipeline = VK_NULL_HANDLE;
    if (!wireframeMode) culledPipeline = gbuffer ? gbufferOpaqueCulledPipeline_ : opaqueCulledPipeline_;

    // Track which pipeline is currently bound: 0=opaque, 1=transparent, +2
    // with back faces culled.
    int currentPipelineKind = 0;

    for (const auto& dl : drawLists_) {
        if (dl.instanceIndex >= instances.size() || dl.model == nullptr) continue;
        const auto& instance = instances[dl.instanceIndex];
        const ModelData& model = *dl.model;


        // Push model matrix
        WMOInstancePush push{};
        push.model = instance.drawMatrix();
        vkCmdPushConstants(cmd, pipelineLayout_, VK_SHADER_STAGE_VERTEX_BIT,
                            0, sizeof(WMOInstancePush), &push);

        // Which of its groups are in the camera's interior pass.
        const auto passIt = interiorPass_.find(instance.id);
        const std::vector<uint8_t>* passGroups = passIt != interiorPass_.end() ? &passIt->second : nullptr;

        // Render visible groups
        for (uint32_t gi : dl.visibleGroups) {
            const auto& group = model.groups[gi];

            // Only skip antiportal geometry
            if ((group.groupFlags & 0x4000000) || group.neverReached) continue;

            // Skip groups with invalid GPU resources
            if (group.vertexBuffer == VK_NULL_HANDLE || group.indexBuffer == VK_NULL_HANDLE) continue;

            // The group's fog colour: the camera's in its interior pass, the
            // zone's otherwise.
            WMOGroupPush groupPush{};
            groupPush.interiorPass = (passGroups && gi < passGroups->size() && (*passGroups)[gi]) ? 1 : 0;
            groupPush.highlight = instance.highlighted ? 1 : 0;
            groupPush.interiorGroup =
                pipeline::wmo_doodad_light::isInteriorGroup(group.groupFlags) ? 1 : 0;
            vkCmdPushConstants(cmd, pipelineLayout_, VK_SHADER_STAGE_FRAGMENT_BIT,
                               sizeof(WMOInstancePush), sizeof(WMOGroupPush), &groupPush);

            // Bind vertex + index buffers
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &group.vertexBuffer, &offset);
            vkCmdBindIndexBuffer(cmd, group.indexBuffer, 0, VK_INDEX_TYPE_UINT16);

            // Render each merged batch
            for (const auto& mb : group.mergedBatches) {
                if (!mb.materialSet) continue;

                // Determine which pipeline this batch needs
                int neededPipeline = 0; // opaque
                if (mb.isTransparent && transparentPipeline_) {
                    neededPipeline = 1; // transparent (alpha blend, no depth write)
                    if (gbuffer) {
                        deferredBlends_.push_back({.group = &group, .batch = &mb,
                                                   .instanceIndex = dl.instanceIndex, .push = groupPush});
                        continue;
                    }
                }

                // Culled unless the material is two-sided (MOMT 0x4).
                if (mb.culled && !wireframeMode &&
                    (neededPipeline == 1 ? transparentCulledPipeline_ : culledPipeline) != VK_NULL_HANDLE) {
                    neededPipeline += 2;
                }

                // Switch pipeline if needed (descriptor sets and push constants
                // are preserved across compatible pipeline layout switches)
                if (neededPipeline != currentPipelineKind) {
                    VkPipeline targetPipeline = activePipeline;
                    if (neededPipeline == 1) targetPipeline = transparentPipeline_;
                    if (neededPipeline == 2) targetPipeline = culledPipeline;
                    if (neededPipeline == 3) targetPipeline = transparentCulledPipeline_;
                    if (targetPipeline == VK_NULL_HANDLE) continue;

                    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, targetPipeline);
                    currentPipelineKind = neededPipeline;
                }

                // Bind material descriptor set (set 1)
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout_,
                                         1, 1, &mb.materialSet, 0, nullptr);

                // Issue draw calls for each range in this merged batch
                for (const auto& dr : mb.draws) {
                    if (dr.indexCount == 0) continue;
                    vkCmdDrawIndexed(cmd, dr.indexCount, 1, dr.firstIndex, 0, 0);
                    lastDrawCalls++;
                }
            }
        }

        lastPortalCulledGroups += dl.portalCulled;
        lastDistanceCulledGroups += dl.distanceCulled;
        lastFrustumCulledGroups += dl.frustumCulled;
    }
}

void WMORenderer::renderBlended(VkCommandBuffer cmd, VkDescriptorSet perFrameSet) {
    if (deferredBlends_.empty() || !transparentPipeline_) return;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, transparentPipeline_);
    bool boundCulled = false;
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout_,
                            0, 1, &perFrameSet, 0, nullptr);
    size_t boundInstance = SIZE_MAX;
    const GroupResources* boundGroup = nullptr;
    for (const DeferredBlend& d : deferredBlends_) {
        if (d.instanceIndex >= instances.size()) continue;
        if (d.instanceIndex != boundInstance) {
            const auto& instance = instances[d.instanceIndex];
            WMOInstancePush push{};
            push.model = instance.drawMatrix();
            vkCmdPushConstants(cmd, pipelineLayout_, VK_SHADER_STAGE_VERTEX_BIT,
                               0, sizeof(WMOInstancePush), &push);
            boundInstance = d.instanceIndex;
        }
        vkCmdPushConstants(cmd, pipelineLayout_, VK_SHADER_STAGE_FRAGMENT_BIT,
                           sizeof(WMOInstancePush), sizeof(WMOGroupPush), &d.push);
        if (d.group != boundGroup) {
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &d.group->vertexBuffer, &offset);
            vkCmdBindIndexBuffer(cmd, d.group->indexBuffer, 0, VK_INDEX_TYPE_UINT16);
            boundGroup = d.group;
        }
        // Culled unless the material is two-sided (MOMT 0x4).
        const bool culled = d.batch->culled && transparentCulledPipeline_ != VK_NULL_HANDLE;
        if (culled != boundCulled) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              culled ? transparentCulledPipeline_ : transparentPipeline_);
            boundCulled = culled;
        }
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout_,
                                1, 1, &d.batch->materialSet, 0, nullptr);
        for (const auto& dr : d.batch->draws) {
            if (dr.indexCount == 0) continue;
            vkCmdDrawIndexed(cmd, dr.indexCount, 1, dr.firstIndex, 0, 0);
            lastDrawCalls++;
        }
    }
}

bool WMORenderer::initializeShadow(VkRenderPass shadowRenderPass) {
    if (!vkCtx_ || shadowRenderPass == VK_NULL_HANDLE) return false;
    VkDevice device = vkCtx_->getDevice();

    // The set the shadow pass binds, built the same way for all four renderers.
    if (!createShadowParamsSet(device, vkCtx_->getAllocator(), sizeof(ShadowParamsUBO),
                               whiteTexture_->getImageView(),
                              whiteTexture_->getSampler(), "WMORenderer", shadowParams_)) {
        return false;
    }

    // Create shadow pipeline layout: set 1 = shadowParams_.layout, push constants = 128 bytes
    VkPushConstantRange pc{};
    // The fragment stage reads the alpha-test flags out of the same block.
    pc.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pc.offset = 0;
    pc.size = sizeof(ShadowPush);  // one combined matrix, plus unused slots
    shadowPipelineLayout_ = createPipelineLayout(device, {shadowParams_.layout}, {pc});
    if (!shadowPipelineLayout_) {
        core::Logger::getInstance().error("WMORenderer: failed to create shadow pipeline layout");
        return false;
    }

    // Load shadow shaders
    VkShaderModule vertShader, fragShader;
    if (!vertShader.loadFromFile(device, "assets/shaders/shadow.vert.spv")) {
        core::Logger::getInstance().error("WMORenderer: failed to load shadow vertex shader");
        return false;
    }
    if (!fragShader.loadFromFile(device, "assets/shaders/shadow.frag.spv")) {
        core::Logger::getInstance().error("WMORenderer: failed to load shadow fragment shader");
        return false;
    }

    // The shadow shader is shared with the skinned renderers, so it declares
    // bone inputs this geometry has none of; kWmoShadowVertexAttributes says
    // where they point and why.
    const VkVertexInputBindingDescription vertBind = perVertexBinding(sizeof(WMOVertex));
    const std::vector<VkVertexInputAttributeDescription> vertAttrs =
        toVkAttributes(kWmoShadowVertexAttributes);

    shadowPipeline_ = buildShadowPipeline(
        device, vkCtx_->getPipelineCache(),
        vertShader.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
        noFragmentStage(),  // the solid batches: depth only
        vertBind, vertAttrs, shadowPipelineLayout_, shadowRenderPass,
        vkCtx_->useDynamicRendering());
    // The alpha-keyed batches through shadow.frag's alpha test.
    shadowAlphaPipeline_ = buildShadowPipeline(
        device, vkCtx_->getPipelineCache(),
        vertShader.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
        fragShader.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT),
        vertBind, vertAttrs, shadowPipelineLayout_, shadowRenderPass,
        vkCtx_->useDynamicRendering());
    // One texture-set pool per frame in flight, reset in beginShadowFrame.
    {
        VkDescriptorPoolSize sizes[2]{};
        sizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        sizes[0].descriptorCount = 256;
        sizes[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        sizes[1].descriptorCount = 256;
        VkDescriptorPoolCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = 256;
        ci.poolSizeCount = 2;
        ci.pPoolSizes = sizes;
        for (uint32_t f = 0; f < kShadowTexPoolFrames; ++f) {
            if (vkCreateDescriptorPool(device, &ci, nullptr, &shadowTexPool_[f]) != VK_SUCCESS) {
                core::Logger::getInstance().error("WMORenderer: failed to create shadow texture pool");
                shadowTexPool_[f] = VK_NULL_HANDLE;
            }
        }
    }

    vertShader.destroy();
    fragShader.destroy();

    if (!shadowPipeline_) {
        core::Logger::getInstance().error("WMORenderer: failed to create shadow pipeline");
        return false;
    }
    core::Logger::getInstance().info("WMORenderer shadow pipeline initialized");
    return true;
}

void WMORenderer::beginShadowFrame(uint32_t frameIndex) {
    shadowFrame_ = frameIndex;
    if (vkCtx_ && frameIndex < kShadowTexPoolFrames && shadowTexPool_[frameIndex]) {
        vkResetDescriptorPool(vkCtx_->getDevice(), shadowTexPool_[frameIndex], 0);
    }
    shadowTexSetCache_.clear();
}

VkDescriptorSet WMORenderer::shadowTexSet(VkTexture* tex) {
    if (!tex || !vkCtx_ || shadowFrame_ >= kShadowTexPoolFrames) return VK_NULL_HANDLE;
    VkDescriptorPool pool = shadowTexPool_[shadowFrame_];
    const VkImageView view = tex->getImageView();
    // Not uploaded yet: no set, and the batch waits (a null view is a read of
    // nothing on the GPU; the white set would cast the whole quad).
    if (!pool || view == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    if (auto it = shadowTexSetCache_.find(view); it != shadowTexSetCache_.end()) return it->second;
    VkDescriptorSetAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &shadowParams_.layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(vkCtx_->getDevice(), &ai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkDescriptorImageInfo imgInfo{};
    imgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    imgInfo.imageView = view;
    imgInfo.sampler = tex->getSampler();
    VkDescriptorBufferInfo bufInfo{};
    bufInfo.buffer = shadowParams_.ubo;
    bufInfo.offset = 0;
    bufInfo.range = sizeof(ShadowParamsUBO);
    VkWriteDescriptorSet writes[2]{};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = set;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = &imgInfo;
    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = set;
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[1].pBufferInfo = &bufInfo;
    vkUpdateDescriptorSets(vkCtx_->getDevice(), 2, writes, 0, nullptr);
    shadowTexSetCache_[view] = set;
    return set;
}

void WMORenderer::renderShadow(VkCommandBuffer cmd, const glm::mat4& lightSpaceMatrix,
                               const glm::vec3& shadowCenter, float shadowRadius) {
    if (!shadowPipeline_ || !shadowParams_.set) return;
    if (instances.empty() || loadedModels.empty()) return;

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipelineLayout_,
        0, 1, &shadowParams_.set, 0, nullptr);
    // The alpha-keyed batches are drawn after the solid ones of a group,
    // through the alpha-tested pipeline, and the depth-only one bound again.
    VkPipeline bound = shadowPipeline_;

    // WMO shadow cull uses the ortho half-extent (shadow map coverage) rather than
    // the proximity radius so that distant buildings whose shadows reach the player
    // are still rendered into the shadow map.
    const float wmoCullRadius = std::max(shadowRadius, 180.0f);
    const float wmoCullRadiusSq = wmoCullRadius * wmoCullRadius;

    for (const auto& instance : instances) {
        // A hidden one (a transport off this map) is not drawn, nor shadowed.
        if (instance.hidden) continue;
        // Distance cull using world bounding box - WMO origins can be far from
        // their geometry, so point-based culling misses large buildings.
        glm::vec3 closest = glm::clamp(shadowCenter, instance.worldBoundsMin, instance.worldBoundsMax);
        glm::vec3 diff = closest - shadowCenter;
        if (glm::dot(diff, diff) > wmoCullRadiusSq) continue;
        auto modelIt = loadedModels.find(instance.modelId);
        if (modelIt == loadedModels.end()) continue;
        const ModelData& model = modelIt->second;

        // A building does not move, so the unused slots stay zero; flags x/y
        // (sample, alpha-test) are set for the alpha-keyed batches only.
        ShadowPush push{.lightSpaceModel = lightSpaceMatrix * instance.drawMatrix()};
        vkCmdPushConstants(cmd, shadowPipelineLayout_,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,  // as the layout declares
                           0, sizeof(ShadowPush), &push);
        ShadowPush cutPush = push;
        cutPush.flags = glm::ivec4(1, 1, 0, 0);

        for (size_t gi = 0; gi < model.groups.size(); ++gi) {
            const auto& group = model.groups[gi];
            if (group.vertexBuffer == VK_NULL_HANDLE || group.indexBuffer == VK_NULL_HANDLE) continue;

            // Skip antiportal geometry
            if ((group.groupFlags & 0x4000000) || group.neverReached || group.farShell) continue;

            // Per-group AABB cull against shadow frustum
            if (gi < instance.worldGroupBounds.size()) {
                const auto& [gMin, gMax] = instance.worldGroupBounds[gi];
                glm::vec3 gClosest = glm::clamp(shadowCenter, gMin, gMax);
                glm::vec3 gDiff = gClosest - shadowCenter;
                if (glm::dot(gDiff, gDiff) > wmoCullRadiusSq) continue;
                // And on the cascade's tile at all (light_space_cull.hpp):
                // the distance above has a 180-yard floor, so without this
                // the near cascade drew every building group within 180
                // yards, all but the closest off its few dozen yards of tile.
                // By the group's own box, which is its vertices'; the model's
                // root box is the file's and not trusted for this.
                if (!boxInLightTile(lightSpaceMatrix, gMin, gMax)) continue;
            }

            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &group.vertexBuffer, &offset);
            vkCmdBindIndexBuffer(cmd, group.indexBuffer, 0, VK_INDEX_TYPE_UINT16);

            bool anyCut = false;
            for (const auto& mb : group.mergedBatches) {
                // A blended layer - glass, a light card, a water sheet - is
                // not opaque and casts nothing, as the M2 shadow pass and the
                // ray-traced scene (registerRtModel, blend >= 2) have it. Drawn
                // here, a window or a pane of light threw a solid shadow.
                if (mb.isTransparent) continue;
                if (mb.alphaTest && mb.texture && shadowAlphaPipeline_) {
                    anyCut = true;
                    continue;
                }
                if (bound != shadowPipeline_) {
                    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipeline_);
                    bound = shadowPipeline_;
                }
                for (const auto& dr : mb.draws) {
                    vkCmdDrawIndexed(cmd, dr.indexCount, 1, dr.firstIndex, 0, 0);
                }
            }
            // An alpha-keyed batch (MOMT blend 1) casts its cut-out, not its
            // quad, as the M2 pass's foliage and the ray-traced scene's
            // cutouts do: alpha-tested against its own texture in shadow.frag.
            if (anyCut) {
                for (const auto& mb : group.mergedBatches) {
                    if (mb.isTransparent || !mb.alphaTest || !mb.texture) continue;
                    // Its texture not there yet: no shadow for now, rather
                    // than the solid quad.
                    VkDescriptorSet texSet = shadowTexSet(mb.texture);
                    if (texSet == VK_NULL_HANDLE) continue;
                    if (bound != shadowAlphaPipeline_) {
                        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowAlphaPipeline_);
                        bound = shadowAlphaPipeline_;
                    }
                    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipelineLayout_,
                        0, 1, &texSet, 0, nullptr);
                    vkCmdPushConstants(cmd, shadowPipelineLayout_,
                                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                       0, sizeof(ShadowPush), &cutPush);
                    for (const auto& dr : mb.draws) {
                        vkCmdDrawIndexed(cmd, dr.indexCount, 1, dr.firstIndex, 0, 0);
                    }
                }
                // Back to the shadow set and the plain push for what follows.
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipelineLayout_,
                    0, 1, &shadowParams_.set, 0, nullptr);
                vkCmdPushConstants(cmd, shadowPipelineLayout_,
                                   VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                   0, sizeof(ShadowPush), &push);
            }
        }
    }
}

uint32_t WMORenderer::getTotalTriangleCount() const {
    uint32_t total = 0;
    for (const auto& instance : instances) {
        auto modelIt = loadedModels.find(instance.modelId);
        if (modelIt != loadedModels.end()) {
            total += modelIt->second.getTotalTriangles();
        }
    }
    return total;
}

bool WMORenderer::createGroupResources(const pipeline::WMOGroup& group, GroupResources& resources, uint32_t groupFlags,
                                       uint32_t mohdFlags) {
    if (group.vertices.empty() || group.indices.empty()) {
        return false;
    }

    resources.groupFlags = groupFlags;

    resources.vertexCount = group.vertices.size();
    resources.indexCount = group.indices.size();
    resources.boundingBoxMin = group.boundingBoxMin;
    resources.boundingBoxMax = group.boundingBoxMax;

    std::vector<WMOVertex> vertices;
    vertices.reserve(group.vertices.size());

    // The vertex colours as the client uploads them: the client runs the
    // client's code over a group's MOCV unless MOHD flag 0x8 is set - the
    // transition batches' vertices halved with their alpha kept, which blends
    // those batches' two passes, the rest brightened by their alpha, halved and
    // made opaque.
    const std::vector<glm::vec4> colors = pipeline::wmo_doodad_light::loadedVertexColors(group, mohdFlags);
    for (size_t i = 0; i < group.vertices.size(); ++i) {
        const auto& v = group.vertices[i];
        WMOVertex vd;
        vd.position = v.position;
        vd.normal = v.normal;
        vd.texCoord = v.texCoord;
        vd.color = colors[i];
        vd.tangent = glm::vec4(0.0f);
        vd.texCoord2 = v.texCoord2;
        vd.color2 = v.color2;
        vertices.push_back(vd);
    }

    // Compute tangents using Lengyel's method
    {
        std::vector<glm::vec3> tan1(vertices.size(), glm::vec3(0.0f));
        std::vector<glm::vec3> tan2(vertices.size(), glm::vec3(0.0f));

        const auto& indices = group.indices;
        for (size_t i = 0; i + 2 < indices.size(); i += 3) {
            uint16_t i0 = indices[i], i1 = indices[i + 1], i2 = indices[i + 2];
            if (i0 >= vertices.size() || i1 >= vertices.size() || i2 >= vertices.size()) continue;

            const glm::vec3& p0 = vertices[i0].position;
            const glm::vec3& p1 = vertices[i1].position;
            const glm::vec3& p2 = vertices[i2].position;
            const glm::vec2& uv0 = vertices[i0].texCoord;
            const glm::vec2& uv1 = vertices[i1].texCoord;
            const glm::vec2& uv2 = vertices[i2].texCoord;

            glm::vec3 dp1 = p1 - p0;
            glm::vec3 dp2 = p2 - p0;
            glm::vec2 duv1 = uv1 - uv0;
            glm::vec2 duv2 = uv2 - uv0;

            float det = duv1.x * duv2.y - duv1.y * duv2.x;
            if (std::abs(det) < 1e-8f) continue;  // degenerate UVs
            float r = 1.0f / det;

            glm::vec3 sdir = (dp1 * duv2.y - dp2 * duv1.y) * r;
            glm::vec3 tdir = (dp2 * duv1.x - dp1 * duv2.x) * r;

            tan1[i0] += sdir; tan1[i1] += sdir; tan1[i2] += sdir;
            tan2[i0] += tdir; tan2[i1] += tdir; tan2[i2] += tdir;
        }

        for (size_t i = 0; i < vertices.size(); i++) {
            // Vertex normals from corrupt WMO data could be zero-length or
            // NaN. glm::normalize on either returns NaN that contaminates
            // the entire Gram-Schmidt tangent below; fall back to up-axis.
            glm::vec3 n;
            float normLen = glm::length(vertices[i].normal);
            if (std::isfinite(normLen) && normLen > 1e-6f) {
                n = vertices[i].normal / normLen;
            } else {
                n = glm::vec3(0, 0, 1);
            }
            glm::vec3 t = tan1[i];

            if (glm::dot(t, t) < 1e-8f) {
                // Fallback: generate tangent perpendicular to normal
                glm::vec3 up = (std::abs(n.y) < 0.999f) ? glm::vec3(0, 1, 0) : glm::vec3(1, 0, 0);
                t = glm::normalize(glm::cross(n, up));
            }

            // Gram-Schmidt orthogonalize
            t = glm::normalize(t - n * glm::dot(n, t));
            float w = (glm::dot(glm::cross(n, t), tan2[i]) < 0.0f) ? -1.0f : 1.0f;
            vertices[i].tangent = glm::vec4(t, w);
        }
    }

    // Upload vertex buffer to GPU
    AllocatedBuffer vertBuf = uploadBuffer(*vkCtx_, vertices.data(),
        vertices.size() * sizeof(WMOVertex),
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    resources.vertexBuffer = vertBuf.buffer;
    resources.vertexAlloc = vertBuf.allocation;

    // Upload index buffer to GPU
    AllocatedBuffer idxBuf = uploadBuffer(*vkCtx_, group.indices.data(),
        group.indices.size() * sizeof(uint16_t),
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    resources.indexBuffer = idxBuf.buffer;
    resources.indexAlloc = idxBuf.allocation;

    // Store collision geometry for floor raycasting.
    // Use MOPY per-triangle flags to exclude detail/decorative geometry (flag 0x04)
    // from collision - these are things like gears, railings, etc.
    resources.collisionVertices.reserve(group.vertices.size());
    resources.collisionNormals.reserve(group.vertices.size());
    resources.collisionUVs.reserve(group.vertices.size());
    for (const auto& v : group.vertices) {
        resources.collisionVertices.push_back(v.position);
        resources.collisionNormals.push_back(v.normal);
        resources.collisionUVs.push_back(v.texCoord);
    }
    // An interior group with vertex colours (MOGP 0x4) keeps them for the light
    // of whoever stands on it, as the client has them once loaded - the same
    // colours it draws.
    if (!(groupFlags & pipeline::wmo_doodad_light::kOutsideGroupFlags) && (groupFlags & 0x4u)) {
        resources.collisionColors.reserve(colors.size());
        for (const glm::vec4& c : colors) {
            resources.collisionColors.push_back(glm::u8vec4(glm::round(c * 255.0f)));
        }
    }
    if (!group.triFlags.empty()) {
        // Store all triangles but tag each with MOPY flags for collision filtering
        resources.collisionIndices = group.indices;
        size_t numTris = group.indices.size() / 3;
        resources.triMopyFlags.resize(numTris, 0);
        resources.triMaterials.resize(numTris, 0xFF);
        for (size_t t = 0; t < numTris; t++) {
            resources.triMopyFlags[t] = (t < group.triFlags.size()) ? group.triFlags[t] : 0;
            if (t < group.triMaterials.size()) resources.triMaterials[t] = group.triMaterials[t];
        }
    } else {
        resources.collisionIndices = group.indices;
    }

    // Compute actual bounding box from vertices (WMO header bboxes can be unreliable)
    if (!resources.collisionVertices.empty()) {
        resources.boundingBoxMin = resources.collisionVertices[0];
        resources.boundingBoxMax = resources.collisionVertices[0];
        for (const auto& v : resources.collisionVertices) {
            resources.boundingBoxMin = glm::min(resources.boundingBoxMin, v);
            resources.boundingBoxMax = glm::max(resources.boundingBoxMax, v);
        }
    }

    // Build 2D spatial grid for fast collision triangle lookup
    resources.buildCollisionGrid();

    // What this group offers to stand on, said once per group.
    //
    // Darkshore's bridges are walked through, and they are WMOs rather than
    // doodads - world/wmo/kalimdor/collidabledoodads/darkshore/bridge - so the
    // floor under them is this list. A group that draws and has no triangles
    // here, or whose triangles are all detail, is a floor that cannot be found,
    // and neither shows up as anything but falling.
    {
        size_t hull = 0, renderedSolid = 0, detail = 0;
        for (uint8_t mopy : resources.triMopyFlags) {
            if (mopy & 0x08) ++hull;
            if ((mopy & 0x20) && !(mopy & 0x04)) ++renderedSolid;
            if (mopy & 0x04) ++detail;
        }
        // At warning, because the log carries nothing below it - which is why
        // the first attempt at this said nothing at all.
        //
        // Only a group that offers no floor. Every group saying its counts is
        // thousands of lines and buries the ones that matter; a group with no
        // triangles at all, or none that block, is the whole of what "walked
        // through it" looks like from here.
        const size_t tris = resources.collisionIndices.size() / 3;
        resources.noBlockingTriangles = (tris > 0 && hull == 0 && renderedSolid == 0);
        if (tris == 0 || resources.noBlockingTriangles) {
            LOG_WARNING("WMO group offers no floor: verts=",
                        resources.collisionVertices.size(),
                        " tris=", tris,
                        " hull(0x08)=", hull,
                        " renderedSolid(0x20 not 0x04)=", renderedSolid,
                        " detail(0x04)=", detail,
                        " - nothing here blocks, so anything standing on this "
                        "group falls through it");
        }
    }

    // Create batches
    if (!group.batches.empty()) {
        for (size_t bi = 0; bi < group.batches.size(); ++bi) {
            const auto& batch = group.batches[bi];
            GroupResources::Batch resBatch;
            resBatch.startIndex = batch.startIndex;
            resBatch.indexCount = batch.indexCount;
            resBatch.materialId = batch.materialId;
            // The client draws batch i as a transition batch while i is below
            // MOGP's first count.
            resBatch.transition = bi < group.transBatchCount;
            resBatch.interior = !resBatch.transition &&
                                bi < static_cast<size_t>(group.transBatchCount) + group.intBatchCount;
            resources.batches.push_back(resBatch);
        }
    }

    return true;
}

// renderGroup removed - draw calls are inlined in render()

void WMORenderer::processNormalMapBackfill() {
    if (!vkCtx_ || !assetManager) return;
    using namespace std::chrono_literals;

    // Finished maps: an upload each, two a frame at most.
    std::unordered_map<VkTexture*, const TextureCacheEntry*> filled;
    int uploads = 0;
    for (auto it = normalMapJobs_.begin(); it != normalMapJobs_.end();) {
        if (uploads >= 2 || frameGpuLedger().overUploadCap() ||
            it->result.wait_for(0s) != std::future_status::ready) {
            ++it;
            continue;
        }
        NormalMapJobResult res = it->result.get();
        const std::string key = std::move(it->key);
        const uint64_t epoch = it->epoch;
        it = normalMapJobs_.erase(it);
        if (epoch != textureCacheEpoch_) continue;
        auto ce = textureCache.find(key);
        if (ce == textureCache.end() || !ce->second.texture || ce->second.normalHeightMap) continue;
        if (!res.pixels.isValid()) continue;
        auto tex = std::make_unique<VkTexture>();
        vkCtx_->beginUploadBatch();
        const bool uploaded = tex->upload(*vkCtx_, res.pixels.data.data(),
                                          static_cast<uint32_t>(res.pixels.width),
                                          static_cast<uint32_t>(res.pixels.height),
                                          VK_FORMAT_R8G8B8A8_UNORM, true);
        vkCtx_->endUploadBatch();
        if (!uploaded) continue;
        tex->createSampler(vkCtx_->getDevice(), VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                           VK_SAMPLER_ADDRESS_MODE_REPEAT);
        ++uploads;
        auto& entry = ce->second;
        textureCacheBytes_ += entry.approxBytes;  // the map doubles it, as at load
        entry.approxBytes *= 2;
        entry.normalHeightMap = std::move(tex);
        filled[entry.texture.get()] = &entry;
        ++normalMapBackfilled_;
    }
    if (normalMapBackfilled_ != 0 && normalMapJobs_.empty() && !normalMapBackfillScan_) {
        core::Logger::getInstance().warning("WMO normal maps: made ", normalMapBackfilled_,
                                            " for textures cached without one");
        normalMapBackfilled_ = 0;
    }

    // Every batch drawn with those textures takes its map: a new set, as the
    // old one may still be bound by a frame in flight.
    if (!filled.empty()) {
        VkDevice device = vkCtx_->getDevice();
        std::vector<VkDescriptorSet> retired;
        // The models still being built as well: a batch made before its
        // texture's map arrived is in one of them.
        std::vector<ModelData*> models;
        for (auto& [modelId, model] : loadedModels) models.push_back(&model);
        for (auto& [modelId, model] : loadingModels_) models.push_back(&model);
        for (ModelData* model : models) {
            for (auto& group : model->groups) {
                for (auto& mb : group.mergedBatches) {
                    if (mb.normalHeightMap || !mb.hasTexture) continue;
                    auto f = filled.find(mb.texture);
                    if (f == filled.end()) continue;
                    mb.normalHeightMap = f->second->normalHeightMap.get();
                    VkDescriptorSet fresh = allocateMaterialSet();
                    if (!fresh) continue;
                    if (!writeMaterialSet(fresh, mb)) {
                        vkFreeDescriptorSets(device, materialDescPool_, 1, &fresh);
                        continue;
                    }
                    if (mb.materialSet) retired.push_back(mb.materialSet);
                    mb.materialSet = fresh;
                }
            }
        }
        if (!retired.empty()) {
            VkDescriptorPool pool = materialDescPool_;
            vkCtx_->deferAfterAllFrameFences([device, pool, retired = std::move(retired)]() {
                vkFreeDescriptorSets(device, pool, static_cast<uint32_t>(retired.size()),
                                     retired.data());
            });
        }
    }

    // New work, while the setting wants maps. Two at a time on their own
    // threads: the decode and the Sobel pass are what the render thread
    // could not afford, and the terrain workers do the same for the textures
    // they prepare.
    if (!normalMappingEnabled_ || !normalMapBackfillScan_) return;
    constexpr size_t kMaxJobs = 2;
    if (normalMapJobs_.size() >= kMaxJobs) return;
    bool more = false;
    for (auto& [key, entry] : textureCache) {
        if (entry.normalMapTried || entry.normalHeightMap || !entry.texture) continue;
        if (normalMapJobs_.size() >= kMaxJobs) { more = true; break; }
        entry.normalMapTried = true;
        pipeline::AssetManager* am = assetManager;
        NormalMapJob job;
        job.key = key;
        job.epoch = textureCacheEpoch_;
        job.result = std::async(std::launch::async, [am, key]() {
            NormalMapJobResult r;
            pipeline::BLPImage blp = am->loadTexture(key, true);
            if (!blp.isValid()) return r;
            const std::vector<uint8_t> decoded =
                blp.isBlockCompressed() ? pipeline::BLPLoader::decodeBaseLevel(blp) : blp.data;
            if (decoded.empty()) return r;
            r.pixels = generateNormalMapPixels(decoded.data(),
                                               static_cast<uint32_t>(blp.width),
                                               static_cast<uint32_t>(blp.height));
            return r;
        });
        normalMapJobs_.push_back(std::move(job));
    }
    normalMapBackfillScan_ = more;
}

void WMORenderer::destroyGroupGPU(GroupResources& group, bool defer) {
    if (!vkCtx_) return;
    VkDevice device = vkCtx_->getDevice();
    VmaAllocator allocator = vkCtx_->getAllocator();

    if (!defer) {
        // Immediate destruction (safe after vkDeviceWaitIdle)
        destroy(allocator, group.vertexBuffer, group.vertexAlloc);
        destroy(allocator, group.indexBuffer, group.indexAlloc);
        for (auto& mb : group.mergedBatches) {
            if (mb.materialSet) {
                vkFreeDescriptorSets(device, materialDescPool_, 1, &mb.materialSet);
                mb.materialSet = VK_NULL_HANDLE;
            }
            destroy(allocator, mb.materialUBO, mb.materialUBOAlloc);
        }
    } else {
        // Deferred destruction - previous frame's command buffer may still
        // reference these buffers and descriptor sets.
        ::VkBuffer vb = group.vertexBuffer;
        VmaAllocation vbAlloc = group.vertexAlloc;
        ::VkBuffer ib = group.indexBuffer;
        VmaAllocation ibAlloc = group.indexAlloc;
        group.vertexBuffer = VK_NULL_HANDLE;
        group.indexBuffer = VK_NULL_HANDLE;

        // Snapshot material handles (::VkBuffer = raw Vulkan handle, not RAII wrapper)
        struct MatSnapshot { VkDescriptorSet set; ::VkBuffer ubo; VmaAllocation uboAlloc; };
        std::vector<MatSnapshot> mats;
        mats.reserve(group.mergedBatches.size());
        for (auto& mb : group.mergedBatches) {
            mats.push_back({.set = mb.materialSet, .ubo = mb.materialUBO, .uboAlloc = mb.materialUBOAlloc});
            mb.materialSet = VK_NULL_HANDLE;
            mb.materialUBO = VK_NULL_HANDLE;
        }

        VkDescriptorPool pool = materialDescPool_;
        vkCtx_->deferAfterAllFrameFences([device, allocator, pool, vb, vbAlloc, ib, ibAlloc,
                                      mats = std::move(mats)]() {
            if (vb) vmaDestroyBuffer(allocator, vb, vbAlloc);
            if (ib) vmaDestroyBuffer(allocator, ib, ibAlloc);
            for (auto& m : mats) {
                if (m.set) {
                    VkDescriptorSet s = m.set;
                    vkFreeDescriptorSets(device, pool, 1, &s);
                }
                if (m.ubo) vmaDestroyBuffer(allocator, m.ubo, m.uboAlloc);
            }
        });
    }
}

// The four material bindings of a batch: its texture, its UBO, its normal and
// height map (the flat one while it has none) and its second texture.
//
// Valid, not merely non-null. descriptorInfo() returns the texture's handles as
// they are, so one whose upload or view creation failed writes VK_NULL_HANDLE
// into a live descriptor and declares SHADER_READ_ONLY_OPTIMAL over it -
// undefined behaviour that reaches an NVIDIA driver as a lost device. See #123.
bool WMORenderer::writeMaterialSet(VkDescriptorSet set, const GroupResources::MergedBatch& mb) {
    const auto pick = [](VkTexture* wanted, VkTexture* fallback) -> VkTexture* {
        if (wanted && wanted->isValid()) return wanted;
        return (fallback && fallback->isValid()) ? fallback : nullptr;
    };
    VkTexture* texToUse = pick(mb.texture, whiteTexture_.get());
    VkTexture* nhMap = pick(mb.normalHeightMap, flatNormalTexture_.get());
    VkTexture* envMap = pick(mb.envTexture, whiteTexture_.get());
    if (!set || !texToUse || !nhMap || !envMap) return false;
    VkDescriptorImageInfo imgInfo = texToUse->descriptorInfo();

    VkDescriptorBufferInfo bufInfo{};
    bufInfo.buffer = mb.materialUBO;
    bufInfo.offset = 0;
    bufInfo.range = sizeof(WMOMaterialUBO);

    VkDescriptorImageInfo nhImgInfo = nhMap->descriptorInfo();
    VkDescriptorImageInfo envImgInfo = envMap->descriptorInfo();

    VkWriteDescriptorSet writes[4] = {};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = set;
    writes[0].dstBinding = 0;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].descriptorCount = 1;
    writes[0].pImageInfo = &imgInfo;

    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = set;
    writes[1].dstBinding = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[1].descriptorCount = 1;
    writes[1].pBufferInfo = &bufInfo;

    writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[2].dstSet = set;
    writes[2].dstBinding = 2;
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[2].descriptorCount = 1;
    writes[2].pImageInfo = &nhImgInfo;

    writes[3].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[3].dstSet = set;
    writes[3].dstBinding = 3;
    writes[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[3].descriptorCount = 1;
    writes[3].pImageInfo = &envImgInfo;

    vkUpdateDescriptorSets(vkCtx_->getDevice(), 4, writes, 0, nullptr);
    return true;
}

VkDescriptorSet WMORenderer::allocateMaterialSet() {
    if (!materialDescPool_ || !materialSetLayout_) return VK_NULL_HANDLE;

    VkDescriptorSetAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    allocInfo.descriptorPool = materialDescPool_;
    allocInfo.descriptorSetCount = 1;
    allocInfo.pSetLayouts = &materialSetLayout_;

    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(vkCtx_->getDevice(), &allocInfo, &set) != VK_SUCCESS) {
        core::Logger::getInstance().warning("WMORenderer: failed to allocate material descriptor set");
        return VK_NULL_HANDLE;
    }
    return set;
}

bool WMORenderer::isGroupVisible(const GroupResources& group, const glm::mat4& modelMatrix,
                                 const Camera& camera) const {
    // Proper frustum-AABB intersection test for accurate visibility culling
    // Transform bounding box min/max to world space
    glm::vec3 localMin = group.boundingBoxMin;
    glm::vec3 localMax = group.boundingBoxMax;

    // Transform min and max to world space
    glm::vec4 worldMinH = modelMatrix * glm::vec4(localMin, 1.0f);
    glm::vec4 worldMaxH = modelMatrix * glm::vec4(localMax, 1.0f);
    glm::vec3 worldMin = glm::vec3(worldMinH);
    glm::vec3 worldMax = glm::vec3(worldMaxH);

    // Ensure min/max are correct after transformation (handles non-uniform scaling)
    glm::vec3 boundsMin = glm::min(worldMin, worldMax);
    glm::vec3 boundsMax = glm::max(worldMin, worldMax);

    // Extract frustum planes from view-projection matrix
    Frustum frustum;
    frustum.extractFromMatrix(camera.getViewProjectionMatrix());

    // Test if AABB intersects view frustum
    return frustum.intersectsAABB(boundsMin, boundsMax);
}

int WMORenderer::findContainingGroup(const ModelData& model, const glm::vec3& localPos) const {
    // Find which group's bounding box contains the position
    // Prefer interior groups (smaller volume) when multiple match
    int bestGroup = -1;
    float bestVolume = std::numeric_limits<float>::max();

    for (size_t gi = 0; gi < model.groups.size(); gi++) {
        const auto& group = model.groups[gi];
        if (localPos.x >= group.boundingBoxMin.x && localPos.x <= group.boundingBoxMax.x &&
            localPos.y >= group.boundingBoxMin.y && localPos.y <= group.boundingBoxMax.y &&
            localPos.z >= group.boundingBoxMin.z && localPos.z <= group.boundingBoxMax.z) {
            glm::vec3 size = group.boundingBoxMax - group.boundingBoxMin;
            float volume = size.x * size.y * size.z;
            if (volume < bestVolume) {
                bestVolume = volume;
                bestGroup = static_cast<int>(gi);
            }
        }
    }
    return bestGroup;
}

bool WMORenderer::isPortalVisible(const ModelData& model, uint16_t portalIndex,
                                   [[maybe_unused]] const glm::vec3& cameraLocalPos,
                                   const Frustum& frustum,
                                   const glm::mat4& modelMatrix) const {
    if (portalIndex >= model.portals.size()) return false;

    const auto& portal = model.portals[portalIndex];
    if (portal.vertexCount < 3) return false;
    if (portal.startVertex + portal.vertexCount > model.portalVertices.size()) return false;

    // Get portal polygon center and bounds for frustum test
    glm::vec3 center(0.0f);
    glm::vec3 pMin = model.portalVertices[portal.startVertex];
    glm::vec3 pMax = pMin;
    for (uint32_t i = 0; i < portal.vertexCount; i++) {
        const auto& v = model.portalVertices[portal.startVertex + i];
        center += v;
        pMin = glm::min(pMin, v);
        pMax = glm::max(pMax, v);
    }
    center /= static_cast<float>(portal.vertexCount);

    // Transform all 8 corners to world space to build the correct world AABB.
    // Direct transform of pMin/pMax is wrong for rotated WMOs - the matrix can
    // swap or negate components, inverting min/max and causing frustum test failures.
    const glm::vec3 corners[8] = {
        {pMin.x, pMin.y, pMin.z}, {pMax.x, pMin.y, pMin.z},
        {pMin.x, pMax.y, pMin.z}, {pMax.x, pMax.y, pMin.z},
        {pMin.x, pMin.y, pMax.z}, {pMax.x, pMin.y, pMax.z},
        {pMin.x, pMax.y, pMax.z}, {pMax.x, pMax.y, pMax.z},
    };
    glm::vec3 worldMin( std::numeric_limits<float>::max());
    glm::vec3 worldMax(-std::numeric_limits<float>::max());
    for (const auto& c : corners) {
        glm::vec3 wc = glm::vec3(modelMatrix * glm::vec4(c, 1.0f));
        worldMin = glm::min(worldMin, wc);
        worldMax = glm::max(worldMax, wc);
    }

    // Check if portal AABB intersects frustum (more robust than point test)
    return frustum.intersectsAABB(worldMin, worldMax);
}

void WMORenderer::getVisibleGroupsViaPortals(const ModelData& model,
                                              const glm::vec3& cameraLocalPos,
                                              const glm::vec3& viewerLocalPos,
                                              const Frustum& frustum,
                                              const glm::mat4& modelMatrix,
                                              std::unordered_set<uint32_t>& outVisibleGroups) const {
    constexpr uint32_t WMO_GROUP_FLAG_OUTDOOR = 0x8;
    constexpr uint32_t WMO_GROUP_FLAG_INDOOR = 0x2000;

    // Find camera's containing group
    int cameraGroup = findContainingGroup(model, cameraLocalPos);

    // If camera is outside all groups, fall back to frustum culling only
    if (cameraGroup < 0) {
        // Camera outside WMO - mark all groups as potentially visible
        // (will still be frustum culled in render)
        for (size_t gi = 0; gi < model.groups.size(); gi++) {
            outVisibleGroups.insert(static_cast<uint32_t>(gi));
        }
        return;
    }

    // Outdoor city WMOs (e.g. Stormwind) often have portal graphs that are valid for
    // indoor visibility but too aggressive outdoors, causing direction-dependent popout.
    // Only trust portal traversal when the camera is in an interior-only group.
    if (cameraGroup < static_cast<int>(model.groups.size())) {
        const uint32_t gFlags = model.groups[cameraGroup].groupFlags;
        const bool isIndoor = (gFlags & WMO_GROUP_FLAG_INDOOR) != 0;
        const bool isOutdoor = (gFlags & WMO_GROUP_FLAG_OUTDOOR) != 0;
        if (!isIndoor || isOutdoor) {
            for (size_t gi = 0; gi < model.groups.size(); gi++) {
                outVisibleGroups.insert(static_cast<uint32_t>(gi));
            }
            return;
        }
        // Best-fit group is indoor-only, but the position might also be inside an
        // outdoor group's AABB (e.g., standing on a street near a building whose
        // indoor AABB extends outward).  If any outdoor group also contains the
        // position, treat this as an outdoor location and show all groups.
        for (size_t gi = 0; gi < model.groups.size(); gi++) {
            if (static_cast<int>(gi) == cameraGroup) continue;
            const auto& g = model.groups[gi];
            if (!(g.groupFlags & WMO_GROUP_FLAG_OUTDOOR)) continue;
            if (cameraLocalPos.x >= g.boundingBoxMin.x && cameraLocalPos.x <= g.boundingBoxMax.x &&
                cameraLocalPos.y >= g.boundingBoxMin.y && cameraLocalPos.y <= g.boundingBoxMax.y &&
                cameraLocalPos.z >= g.boundingBoxMin.z && cameraLocalPos.z <= g.boundingBoxMax.z) {
                for (size_t gj = 0; gj < model.groups.size(); gj++) {
                    outVisibleGroups.insert(static_cast<uint32_t>(gj));
                }
                return;
            }
        }
    }

    // If the camera group has no portal refs, it's a dead-end group (utility/transition group).
    // Fall back to showing all groups to avoid the rest of the WMO going invisible.
    if (cameraGroup < static_cast<int>(model.groupPortalRefs.size())) {
        auto [portalStart, portalCount] = model.groupPortalRefs[cameraGroup];
        if (portalCount == 0) {
            for (size_t gi = 0; gi < model.groups.size(); gi++) {
                outVisibleGroups.insert(static_cast<uint32_t>(gi));
            }
            return;
        }
    }

    // Exterior groups are never portal-culled. AABB containment misclassifies
    // doorway/awning thresholds as indoors (interior boxes spill past the
    // door and outdoor boxes don't always overlap them), and a wrong BFS
    // start then hides the whole city. Portal traversal below only decides
    // interior-only groups; streets and facades always draw (distance culling
    // still bounds them).
    const auto isExterior = [&](size_t gi) {
        const uint32_t f = model.groups[gi].groupFlags;
        return !(f & WMO_GROUP_FLAG_INDOOR) || (f & WMO_GROUP_FLAG_OUTDOOR);
    };
    for (size_t gi = 0; gi < model.groups.size(); ++gi) {
        if (isExterior(gi)) outVisibleGroups.insert(static_cast<uint32_t>(gi));
    }

    // BFS through portals from both viewpoints' groups plus every always-visible
    // exterior group, so interiors seen through open doors still draw even when
    // one viewpoint's containing group was misclassified.
    //
    // The character's group is seeded alongside the camera's because in a
    // doorway or a hallway the two are in different rooms. Walking from only one
    // of them, while judging every door against the camera's frustum, is what
    // emptied Ironforge. A second seed can only add groups, never remove any,
    // and drawing a room too many is the failure this should have.
    std::vector<bool> visited(model.groups.size(), false);
    std::vector<uint32_t> queue;
    queue.reserve(model.groups.size());

    auto seed = [&](int gi) {
        if (gi < 0 || gi >= static_cast<int>(model.groups.size())) return;
        if (visited[gi]) return;
        visited[gi] = true;
        queue.push_back(static_cast<uint32_t>(gi));
        outVisibleGroups.insert(static_cast<uint32_t>(gi));
    };
    seed(cameraGroup);
    seed(findContainingGroup(model, viewerLocalPos));

    // Exterior groups were inserted above without being queued; they are portals
    // into the interior too.
    for (uint32_t gi : outVisibleGroups) {
        if (!visited[gi]) {
            visited[gi] = true;
            queue.push_back(gi);
        }
    }

    size_t queueIdx = 0;
    while (queueIdx < queue.size()) {
        uint32_t currentGroup = queue[queueIdx++];

        // Get portal refs for this group
        if (currentGroup >= model.groupPortalRefs.size()) continue;
        auto [portalStart, portalCount] = model.groupPortalRefs[currentGroup];

        for (uint16_t pi = 0; pi < portalCount; pi++) {
            uint16_t refIdx = portalStart + pi;
            if (refIdx >= model.portalRefs.size()) continue;

            const auto& ref = model.portalRefs[refIdx];
            uint32_t targetGroup = ref.groupIndex;

            if (targetGroup >= model.groups.size()) continue;
            if (visited[targetGroup]) continue;

            // Check if portal is visible from camera
            if (isPortalVisible(model, ref.portalIndex, cameraLocalPos, frustum, modelMatrix)) {
                visited[targetGroup] = true;
                outVisibleGroups.insert(targetGroup);
                queue.push_back(targetGroup);
            }
        }
    }
}

void WMORenderer::WMOInstance::updateModelMatrix() {
    // The placement rotation the caller stored as (C, A, B + 180) in radians.
    // Buildings and doodads compose this identically, in placement_transform.hpp,
    // which records how the order was solved against the bounding boxes MODF
    // carries: composing it in both places is how they came to disagree, and
    // how a building on flat ground could look right while a bridge across a
    // ravine did not.
    modelMatrix = placementModelMatrix(position, rotation, scale);

    // Cache inverse for collision detection
    invModelMatrix = glm::inverse(modelMatrix);
}

pipeline::BLPImage WMORenderer::generateNormalMapPixels(
        const uint8_t* pixels, uint32_t width, uint32_t height) {
    pipeline::BLPImage result;
    // Two, where the character renderer asks for five: stone and wood at the
    // distance a wall is seen from, which a stronger gradient only roughens.
    std::vector<uint8_t> output = rendering::generateNormalMap(
        pixels, width, height, /*strength=*/2.0f);
    if (output.empty()) return result;
    result.width = static_cast<int>(width);
    result.height = static_cast<int>(height);
    result.channels = 4;
    result.data = std::move(output);
    return result;
}

std::unique_ptr<VkTexture> WMORenderer::generateNormalMap(
        const uint8_t* pixels, uint32_t width, uint32_t height) {
    if (!vkCtx_) return nullptr;
    auto normalPixels = generateNormalMapPixels(pixels, width, height);
    if (!normalPixels.isValid()) return nullptr;

    // Upload the CPU-generated pixels to the GPU with mipmaps.
    auto tex = std::make_unique<VkTexture>();
    if (!tex->upload(*vkCtx_, normalPixels.data.data(), width, height,
                     VK_FORMAT_R8G8B8A8_UNORM, true)) {
        return nullptr;
    }
    tex->createSampler(vkCtx_->getDevice(), VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                        VK_SAMPLER_ADDRESS_MODE_REPEAT);
    return tex;
}

VkTexture* WMORenderer::loadTexture(const std::string& path) {
    constexpr uint64_t kFailedTextureRetryLookups = 512;
    if (!assetManager || !vkCtx_) {
        return whiteTexture_.get();
    }

    auto normalizeKey = [](std::string key) {
        std::replace(key.begin(), key.end(), '/', '\\');
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return key;
    };
    std::string key = path;
    // Some assets contain stray bytes after a NUL in path chunks.
    size_t nul = key.find('\0');
    if (nul != std::string::npos) key.resize(nul);
    key = normalizeKey(key);
    if (key.rfind(".\\", 0) == 0) key = key.substr(2);
    while (!key.empty() && key.front() == '\\') key.erase(key.begin());
    if (key.empty()) return whiteTexture_.get();

    auto hasKnownExt = [](const std::string& p) {
        if (p.size() < 4) return false;
        std::string ext = p.substr(p.size() - 4);
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return (ext == ".blp" || ext == ".tga" || ext == ".dds");
    };
    auto toBlp = [](std::string p) {
        if (p.size() >= 4) {
            std::string ext = p.substr(p.size() - 4);
            std::transform(ext.begin(), ext.end(), ext.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (ext == ".tga" || ext == ".dds") {
                p = p.substr(0, p.size() - 4) + ".blp";
            }
        }
        return p;
    };

    std::vector<std::string> candidates;
    auto addCandidate = [&](const std::string& raw) {
        std::string c = normalizeKey(raw);
        if (c.rfind(".\\", 0) == 0) c = c.substr(2);
        while (!c.empty() && c.front() == '\\') c.erase(c.begin());
        if (!c.empty()) candidates.push_back(c);
    };

    addCandidate(toBlp(key));
    if (!hasKnownExt(key)) addCandidate(key + ".blp");

    // Common WMO references omit folder prefix; manifest often stores these under textures\...
    std::string keyWithExt = hasKnownExt(key) ? toBlp(key) : (key + ".blp");
    if (key.find('\\') == std::string::npos) {
        addCandidate(std::string("textures\\") + keyWithExt);
    }
    if (key.rfind("texture\\", 0) == 0) {
        addCandidate(std::string("textures\\") + key.substr(8));
    }

    // De-duplicate while preserving order.
    std::vector<std::string> uniqueCandidates;
    uniqueCandidates.reserve(candidates.size());
    std::unordered_set<std::string> seen;
    for (const auto& c : candidates) {
        if (seen.insert(c).second) uniqueCandidates.push_back(c);
    }

    // Cache lookup across all candidate keys
    for (const auto& c : uniqueCandidates) {
        auto it = textureCache.find(c);
        if (it != textureCache.end()) {
            it->second.lastUse = ++textureCacheCounter_;
            return it->second.texture.get();
        }
    }

    const uint64_t lookupSerial = ++textureLookupSerial_;
    std::vector<std::string> attemptedCandidates;
    attemptedCandidates.reserve(uniqueCandidates.size());
    for (const auto& c : uniqueCandidates) {
        auto fit = failedTextureRetryAt_.find(c);
        if (fit != failedTextureRetryAt_.end() && lookupSerial < fit->second) {
            continue;
        }
        attemptedCandidates.push_back(c);
    }
    if (attemptedCandidates.empty()) {
        return whiteTexture_.get();
    }

    // Try loading all candidates until one succeeds
    // Check pre-decoded BLP cache first (populated by background worker threads)
    pipeline::BLPImage blp;
    std::string resolvedKey;
    if (predecodedBLPCache_) {
        for (const auto& c : uniqueCandidates) {
            auto pit = predecodedBLPCache_->find(c);
            if (pit != predecodedBLPCache_->end()) {
                blp = std::move(pit->second);
                predecodedBLPCache_->erase(pit);
                resolvedKey = c;
                break;
            }
        }
    }
    if (!blp.isValid()) {
        for (const auto& c : attemptedCandidates) {
            // Blocks. The diffuse is only ever sampled; the normal map
            // below needs pixels and decodes them from these when it runs.
            blp = assetManager->loadTexture(c, true);
            if (blp.isValid()) {
                resolvedKey = c;
                break;
            }
        }
    }
    if (!blp.isValid()) {
        for (const auto& c : attemptedCandidates) {
            failedTextureCache_.insert(c);
            failedTextureRetryAt_[c] = lookupSerial + kFailedTextureRetryLookups;
        }
        if (loggedTextureLoadFails_.insert(key).second) {
            core::Logger::getInstance().warning("WMO: Failed to load texture: ", path);
        }
        // Do not cache failures as white. MPQ reads can fail transiently
        // during streaming/contention, and caching white here permanently
        // poisons the texture for this session.
        return whiteTexture_.get();
    }

    core::Logger::getInstance().debug("WMO texture: ", path, " size=", blp.width, "x", blp.height);

    size_t approxBytes = blp.approxUploadBytes();
    if (textureCacheBytes_ + approxBytes > textureCacheBudgetBytes_) {
        for (const auto& c : attemptedCandidates) {
            failedTextureCache_.insert(c);
            failedTextureRetryAt_[c] = lookupSerial + kFailedTextureRetryLookups;
        }
        if (textureBudgetRejectWarnings_ < 3) {
            core::Logger::getInstance().warning(
                "WMO texture cache full (", textureCacheBytes_ / (1024 * 1024),
                " MB / ", textureCacheBudgetBytes_ / (1024 * 1024),
                " MB), rejecting texture: ", path);
        }
        ++textureBudgetRejectWarnings_;
        return whiteTexture_.get();
    }

    // Create Vulkan texture
    auto texture = std::make_unique<VkTexture>();
    if (!texture->uploadBLP(*vkCtx_, blp)) {
        core::Logger::getInstance().warning("WMO: Failed to upload texture to GPU: ", path);
        return whiteTexture_.get();
    }
    texture->createSampler(vkCtx_->getDevice(), VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                            VK_SAMPLER_ADDRESS_MODE_REPEAT);

    // Prefer normal map pixels generated by terrain workers. This preserves
    // advanced materials without running the Sobel pass on the render
    // thread. Non-streamed loads retain the synchronous fallback.
    std::unique_ptr<VkTexture> nhMap;
    if (normalMappingEnabled_) {
        if (predecodedNormalMapCache_ && !resolvedKey.empty()) {
            auto normalIt = predecodedNormalMapCache_->find(resolvedKey);
            if (normalIt != predecodedNormalMapCache_->end()) {
                auto& normalPixels = normalIt->second;
                auto uploaded = std::make_unique<VkTexture>();
                if (normalPixels.isValid() &&
                    uploaded->upload(*vkCtx_, normalPixels.data.data(),
                                     static_cast<uint32_t>(normalPixels.width),
                                     static_cast<uint32_t>(normalPixels.height),
                                     VK_FORMAT_R8G8B8A8_UNORM, true)) {
                    uploaded->createSampler(vkCtx_->getDevice(), VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                                            VK_SAMPLER_ADDRESS_MODE_REPEAT);
                    nhMap = std::move(uploaded);
                }
                predecodedNormalMapCache_->erase(normalIt);
            }
        }
        if (!nhMap && !deferNormalMaps_) {
            // Decoded here and thrown away, rather than kept and uploaded.
            // The Sobel pass has always needed pixels; what changes is that
            // the texture itself no longer has to be RGBA8 to provide them.
            const std::vector<uint8_t> decoded =
                blp.isBlockCompressed() ? pipeline::BLPLoader::decodeBaseLevel(blp)
                                        : blp.data;
            if (!decoded.empty()) {
                nhMap = generateNormalMap(decoded.data(), blp.width, blp.height);
            }
        }
        if (nhMap) {
            approxBytes *= 2;  // account for normal map in budget
        }
    }

    // Cache it
    TextureCacheEntry e;
    VkTexture* rawPtr = texture.get();
    e.approxBytes = approxBytes;
    e.lastUse = ++textureCacheCounter_;
    e.texture = std::move(texture);
    e.normalHeightMap = std::move(nhMap);
    // None made here - the setting was off, or streaming deferred it and the
    // worker had not prepared this one: processNormalMapBackfill makes it.
    e.normalMapTried = e.normalHeightMap != nullptr;
    if (!e.normalMapTried) normalMapBackfillScan_ = true;
    e.alphaChannel = blp.alphaDepth != 0;
    textureCacheBytes_ += e.approxBytes;
    if (!resolvedKey.empty()) {
        textureCache[resolvedKey] = std::move(e);
        failedTextureCache_.erase(resolvedKey);
        failedTextureRetryAt_.erase(resolvedKey);
    } else {
        textureCache[key] = std::move(e);
        failedTextureCache_.erase(key);
        failedTextureRetryAt_.erase(key);
    }
    core::Logger::getInstance().debug("WMO: Loaded texture: ", path, " (", blp.width, "x", blp.height, ")");

    return rawPtr;
}

// Ray-AABB intersection (slab method)
// Returns true if the ray intersects the axis-aligned bounding box
/// Where a ray enters and leaves a box, as distances along it. False when it
/// misses. The two are what a query has to search between: for a ray that is
/// not axis-aligned in the space the box is in, the origin's XY says nothing
/// about where the ray actually crosses the box.
static bool rayAABBRange(const glm::vec3& origin, const glm::vec3& dir,
                         const glm::vec3& bmin, const glm::vec3& bmax,
                         float& outMin, float& outMax) {
    float tmin = -1e30f, tmax = 1e30f;
    for (int i = 0; i < 3; i++) {
        if (std::abs(dir[i]) < 1e-8f) {
            if (origin[i] < bmin[i] || origin[i] > bmax[i]) return false;
        } else {
            const float invD = 1.0f / dir[i];
            float t0 = (bmin[i] - origin[i]) * invD;
            float t1 = (bmax[i] - origin[i]) * invD;
            if (t0 > t1) std::swap(t0, t1);
            tmin = std::max(tmin, t0);
            tmax = std::min(tmax, t1);
            if (tmin > tmax) return false;
        }
    }
    if (tmax < 0.0f) return false;
    outMin = std::max(tmin, 0.0f);
    outMax = tmax;
    return true;
}

/// The triangles a ray could hit inside one group, fetched from its grid.
///
/// Between where the ray enters the group's box and where it leaves it, not
/// around the ray's origin. Those are the same place only while the ray is
/// vertical in the group's own space, and a placement with pitch makes it lean
/// - see the note in getFloorHeight. False when the ray misses the box.
///
/// Written out three times before this, once per query, which is two more
/// chances to look in the wrong place.
template <typename Group>
static bool trianglesAlongRay(const Group& group, const glm::vec3& localOrigin,
                              const glm::vec3& localDir, std::vector<uint32_t>& out) {
    float tEnter = 0.0f, tExit = 0.0f;
    if (!rayAABBRange(localOrigin, localDir, group.boundingBoxMin,
                      group.boundingBoxMax, tEnter, tExit)) {
        return false;
    }
    const glm::vec3 enter = localOrigin + localDir * tEnter;
    const glm::vec3 exit = localOrigin + localDir * tExit;
    group.getTrianglesInRange(std::min(enter.x, exit.x) - 1.0f,
                              std::min(enter.y, exit.y) - 1.0f,
                              std::max(enter.x, exit.x) + 1.0f,
                              std::max(enter.y, exit.y) + 1.0f, out);
    return true;
}

std::array<WMORenderer::FaceBelow, 2>
WMORenderer::facesBelowCamera(const glm::vec3& cameraPos, const std::optional<float>& ground) const {
    // A mile down, or to the ground if that comes first.
    float reach = 1760.0f;
    if (ground && *ground < cameraPos.z) reach = std::min(reach, cameraPos.z - *ground);
    std::array<FaceBelow, 2> below;  // the building, the transport
    walkTrianglesAlong(cameraPos, cameraPos.z - reach, kFloorGroupSkip, [](uint8_t) { return true; },
                       [&](const WMOInstance& instance, const ModelData& model, const GroupResources& group, uint32_t,
                           uint8_t, float dist, const glm::vec3&) {
                           if (instance.hidden) return;
                           FaceBelow& b = below[instance.isTransport ? 1 : 0];
                           if (!b.instance || dist < b.distance) b = {&instance, &model, group.groupIndex, dist};
                       });
    return below;
}

std::optional<WMORenderer::GroupRef> WMORenderer::cameraGroupAt(const glm::vec3& cameraPos,
                                                                const std::optional<float>& ground) const {
    for (const FaceBelow& b : facesBelowCamera(cameraPos, ground)) {
        if (!b.instance) continue;
        const glm::vec3 eye(b.instance->invModelMatrix * glm::vec4(cameraPos, 1.0f));
        const auto groups = wmo_portal_walk::cameraGroups(b.model->portalWalk(), eye, b.group, b.distance);
        if (!groups.empty()) return GroupRef{b.instance->id, groups.front()};
    }
    return std::nullopt;
}

std::vector<WMORenderer::CameraBuilding> WMORenderer::cameraBuildings(const glm::vec3& cameraPos) const {
    std::vector<CameraBuilding> out;
    for (const FaceBelow& b : facesBelowCamera(cameraPos, cameraGround_)) {
        if (!b.instance) continue;
        const glm::vec3 eye(b.instance->invModelMatrix * glm::vec4(cameraPos, 1.0f));
        auto groups = wmo_portal_walk::cameraGroups(b.model->portalWalk(), eye, b.group, b.distance);
        if (!groups.empty()) out.push_back({b.instance, b.model, std::move(groups)});
    }
    return out;
}

uint32_t WMORenderer::filledLiquidType(const GroupRef& ref) const {
    const auto at = instanceIndexById.find(ref.instanceId);
    if (at == instanceIndexById.end() || at->second >= instances.size()) return 0;
    const auto it = loadedModels.find(instances[at->second].modelId);
    if (it == loadedModels.end() || ref.group >= it->second.filledLiquid.size()) return 0;
    return it->second.filledLiquid[ref.group];
}

std::vector<WMORenderer::CameraRoom> WMORenderer::cameraRooms(const glm::vec3& cameraPos,
                                                             const glm::mat4& viewProj) const {
    std::vector<CameraRoom> out;
    for (const FaceBelow& b : facesBelowCamera(cameraPos, cameraGround_)) {
        if (!b.instance || b.model->portalRefs.empty()) continue;
        const wmo_portal_walk::Building building = b.model->portalWalk();
        const glm::vec3 eye(b.instance->invModelMatrix * glm::vec4(cameraPos, 1.0f));
        CameraRoom room;
        room.groups = wmo_portal_walk::cameraGroups(building, eye, b.group, b.distance);
        if (room.groups.empty()) continue;
        room.instance = static_cast<size_t>(b.instance - instances.data());
        room.outside = wmo_portal_walk::outsideRect(building, room.groups, eye, viewProj * b.instance->modelMatrix);
        if (room.outside) {
            room.outsideFrustum.extractFromMatrix(wmo_portal_walk::throughRect(*room.outside, viewProj));
        }
        out.push_back(std::move(room));
    }
    return out;
}

static bool rayIntersectsAABB(const glm::vec3& origin, const glm::vec3& dir,
                               const glm::vec3& bmin, const glm::vec3& bmax) {
    float tmin = -1e30f, tmax = 1e30f;
    for (int i = 0; i < 3; i++) {
        if (std::abs(dir[i]) < 1e-8f) {
            // Ray is parallel to this slab - check if origin is inside
            if (origin[i] < bmin[i] || origin[i] > bmax[i]) return false;
        } else {
            float invD = 1.0f / dir[i];
            float t0 = (bmin[i] - origin[i]) * invD;
            float t1 = (bmax[i] - origin[i]) * invD;
            if (t0 > t1) std::swap(t0, t1);
            tmin = std::max(tmin, t0);
            tmax = std::min(tmax, t1);
            if (tmin > tmax) return false;
        }
    }
    return tmax >= 0.0f;  // At least part of the ray is forward
}

static void transformAABB(const glm::mat4& modelMatrix,
                          const glm::vec3& localMin,
                          const glm::vec3& localMax,
                          glm::vec3& outMin,
                          glm::vec3& outMax) {
    const glm::vec3 corners[8] = {
        {localMin.x, localMin.y, localMin.z},
        {localMin.x, localMin.y, localMax.z},
        {localMin.x, localMax.y, localMin.z},
        {localMin.x, localMax.y, localMax.z},
        {localMax.x, localMin.y, localMin.z},
        {localMax.x, localMin.y, localMax.z},
        {localMax.x, localMax.y, localMin.z},
        {localMax.x, localMax.y, localMax.z}
    };

    outMin = glm::vec3(std::numeric_limits<float>::max());
    outMax = glm::vec3(-std::numeric_limits<float>::max());
    for (const glm::vec3& corner : corners) {
        glm::vec3 world = glm::vec3(modelMatrix * glm::vec4(corner, 1.0f));
        outMin = glm::min(outMin, world);
        outMax = glm::max(outMax, world);
    }
}

// closestPointOnTriangle: rendering/collision_geometry.hpp, shared with the
// doodad renderer.

// ---- Per-group 2D collision grid ----

void WMORenderer::GroupResources::buildCollisionGrid() {
    if (collisionVertices.empty() || collisionIndices.size() < 3) {
        gridCellsX = 0;
        gridCellsY = 0;
        cellFloorTriangles.clear();
        cellWallTriangles.clear();
        return;
    }

    gridOrigin = glm::vec2(boundingBoxMin.x, boundingBoxMin.y);
    float extentX = boundingBoxMax.x - boundingBoxMin.x;
    float extentY = boundingBoxMax.y - boundingBoxMin.y;

    gridCellsX = std::max(1, static_cast<int>(std::ceil(extentX / COLLISION_CELL_SIZE)));
    gridCellsY = std::max(1, static_cast<int>(std::ceil(extentY / COLLISION_CELL_SIZE)));

    // Cap grid size to avoid excessive memory for huge groups
    if (gridCellsX > 64) gridCellsX = 64;
    if (gridCellsY > 64) gridCellsY = 64;

    size_t totalCells = static_cast<size_t>(gridCellsX) * static_cast<size_t>(gridCellsY);
    cellFloorTriangles.begin(totalCells);
    cellWallTriangles.begin(totalCells);

    size_t numTriangles = collisionIndices.size() / 3;
    triBounds.resize(numTriangles);
    triNormals.resize(numTriangles);
    triVisited.resize(numTriangles, 0);

    float invCellW = gridCellsX / std::max(0.01f, extentX);
    float invCellH = gridCellsY / std::max(0.01f, extentY);

    // Two passes: each triangle's bounds, normal and cell rectangle first,
    // with how many triangles each cell gets, then the cells filled at their
    // final size. Filled by push_back alone, the three arrays of up to 4096
    // cells grew a reallocation at a time, and that was most of what
    // finalizing a building cost the loading screen - half a second of
    // Dalaran's entry. The cells hold the same triangles in the same order,
    // now in one array per kind (CollisionCellLists).
    struct TriCells {
        int x0, y0, x1, y1;
        bool floor;
    };
    std::vector<TriCells> triCells(numTriangles);
    for (size_t t = 0; t < numTriangles; ++t) {
        const size_t i = t * 3;
        const glm::vec3& v0 = collisionVertices[collisionIndices[i]];
        const glm::vec3& v1 = collisionVertices[collisionIndices[i + 1]];
        const glm::vec3& v2 = collisionVertices[collisionIndices[i + 2]];

        // Triangle XY bounding box
        float triMinX = std::min({v0.x, v1.x, v2.x});
        float triMinY = std::min({v0.y, v1.y, v2.y});
        float triMaxX = std::max({v0.x, v1.x, v2.x});
        float triMaxY = std::max({v0.y, v1.y, v2.y});

        // Per-triangle Z bounds
        float triMinZ = std::min({v0.z, v1.z, v2.z});
        float triMaxZ = std::max({v0.z, v1.z, v2.z});
        triBounds[t] = { .minZ = triMinZ, .maxZ = triMaxZ };

        // Precompute and store unit normal
        glm::vec3 edge1 = v1 - v0;
        glm::vec3 edge2 = v2 - v0;
        glm::vec3 normal = glm::cross(edge1, edge2);
        float normalLen = glm::length(normal);
        if (normalLen > 0.001f) {
            normal /= normalLen;
        } else {
            normal = glm::vec3(0.0f, 0.0f, 1.0f);
        }
        triNormals[t] = normal;

        // Classify floor vs wall by normal; see kWallMaxAbsNormalZ.
        TriCells& c = triCells[t];
        c.floor = std::abs(normal.z) >= kWallMaxAbsNormalZ;
        // Both ends clamped into the grid: a face lying on the box's far side -
        // a wall flat on the group's largest x or y - starts at a cell index
        // one past the last, and with only its far end clamped it was filed in
        // no cell at all, a wall walked through (Shadowfang Keep's hall).
        const CellRange cells = faceCellRange(gridCellsX, gridCellsY, invCellW, invCellH, gridOrigin,
                                              triMinX, triMinY, triMaxX, triMaxY);
        c.x0 = cells.minX;
        c.y0 = cells.minY;
        c.x1 = cells.maxX;
        c.y1 = cells.maxY;
        CollisionCellLists& lists = c.floor ? cellFloorTriangles : cellWallTriangles;
        for (int cy = c.y0; cy <= c.y1; ++cy) {
            for (int cx = c.x0; cx <= c.x1; ++cx) {
                lists.count(static_cast<size_t>(cy * gridCellsX + cx));
            }
        }
    }
    cellFloorTriangles.allocate();
    cellWallTriangles.allocate();
    for (size_t t = 0; t < numTriangles; ++t) {
        const TriCells& c = triCells[t];
        const uint32_t triIdx = static_cast<uint32_t>(t * 3);
        CollisionCellLists& lists = c.floor ? cellFloorTriangles : cellWallTriangles;
        for (int cy = c.y0; cy <= c.y1; ++cy) {
            for (int cx = c.x0; cx <= c.x1; ++cx) {
                lists.add(static_cast<size_t>(cy * gridCellsX + cx), triIdx);
            }
        }
    }
    cellFloorTriangles.end();
    cellWallTriangles.end();
}
/// The triangles of one cell array that a query box reaches.
///
/// Three queries walk this grid, for any triangle, for floors and for walls,
/// and they differed in one token: which of the three per-cell arrays they
/// read. Everything else, the cell rectangle, the reserve estimate, the
/// visited-bit dedup and the single-cell shortcut that skips it, was written
/// out three times.
///
/// The dedup matters because a triangle spanning several cells is filed under
/// each of them, and a caller that tests it twice counts two hits: a raycast
/// then reports an even number of crossings where there was one surface, which
/// is how a solid wall reads as empty air.
void WMORenderer::GroupResources::gatherCellTriangles(
        CellKind kind,
        float minX, float minY, float maxX, float maxY,
        std::vector<uint32_t>& out) const {
    out.clear();
    if (gridCellsX == 0 || gridCellsY == 0 || cellFloorTriangles.cellCount() == 0) return;
    // One cell's list of the kind asked for, in triangle order: both kinds
    // merged for All, which is the one list a cell used to keep.
    const auto visitCell = [&](size_t cell, auto&& visit) {
        if (kind == CellKind::Floor) {
            for (uint32_t tri : cellFloorTriangles.cell(cell)) visit(tri);
        } else if (kind == CellKind::Wall) {
            for (uint32_t tri : cellWallTriangles.cell(cell)) visit(tri);
        } else {
            forEachMerged(cellFloorTriangles.cell(cell), cellWallTriangles.cell(cell), visit);
        }
    };

    const auto range = cellRangeCovering(
        gridCellsX, gridCellsY,
        boundingBoxMax.x - boundingBoxMin.x, boundingBoxMax.y - boundingBoxMin.y,
        glm::vec2(gridOrigin.x, gridOrigin.y), minX, minY, maxX, maxY);
    if (!range) return;

    // About eight triangles a cell, which is what the meshes here average.
    out.reserve(range->count() * 8);

    // One cell cannot hand out the same triangle twice, so the dedup and the
    // bitset clear it needs are pure cost in the commonest case.
    const bool multiCell = (range->minX != range->maxX || range->minY != range->maxY);
    if (multiCell && !triVisited.empty()) {
        // The marks are the thread's own: the group's one bitset, shared,
        // let two threads asking at once - the units' blob shadows gather on
        // the frame workers (T695) - lose or repeat each other's triangles.
        // Each is cleared again after use, so the set stays all zero.
        thread_local std::vector<uint8_t> visited;
        if (visited.size() < triVisited.size()) visited.resize(triVisited.size(), 0);
        for (int cy = range->minY; cy <= range->maxY; ++cy) {
            for (int cx = range->minX; cx <= range->maxX; ++cx) {
                visitCell(static_cast<size_t>(cy * gridCellsX + cx), [&](uint32_t tri) {
                    const uint32_t index = tri / 3;
                    if (!visited[index]) {
                        visited[index] = 1;
                        out.push_back(tri);
                    }
                });
            }
        }
        for (uint32_t tri : out) visited[tri / 3] = 0;
    } else {
        for (int cy = range->minY; cy <= range->maxY; ++cy) {
            for (int cx = range->minX; cx <= range->maxX; ++cx) {
                visitCell(static_cast<size_t>(cy * gridCellsX + cx), [&](uint32_t tri) { out.push_back(tri); });
            }
        }
    }
}

void WMORenderer::GroupResources::getTrianglesInRange(
        float minX, float minY, float maxX, float maxY,
        std::vector<uint32_t>& out) const {
    gatherCellTriangles(CellKind::All, minX, minY, maxX, maxY, out);
}

void WMORenderer::GroupResources::getFloorTrianglesInRange(
        float minX, float minY, float maxX, float maxY,
        std::vector<uint32_t>& out) const {
    gatherCellTriangles(CellKind::Floor, minX, minY, maxX, maxY, out);
}

void WMORenderer::GroupResources::getWallTrianglesInRange(
        float minX, float minY, float maxX, float maxY,
        std::vector<uint32_t>& out) const {
    gatherCellTriangles(CellKind::Wall, minX, minY, maxX, maxY, out);
}

void WMORenderer::gatherBlobShadowGround(const glm::vec3& boxMin, const glm::vec3& boxMax,
                                         std::vector<glm::vec3>& out) const {
    std::vector<size_t> candidates;
    gatherCandidates(boxMin, boxMax, candidates);
    std::vector<uint32_t> tris;
    for (size_t idx : candidates) {
        const auto& instance = instances[idx];
        // Every map object the client walks: the map's buildings and a game
        // object's WMO alike - doors and transports are map objects too, shown
        // and hidden by the game object. Only a hidden one (+0xc 0x20) is
        // passed over.
        if (instance.hidden) continue;
        if (boxMax.x < instance.worldBoundsMin.x || boxMin.x > instance.worldBoundsMax.x ||
            boxMax.y < instance.worldBoundsMin.y || boxMin.y > instance.worldBoundsMax.y ||
            boxMax.z < instance.worldBoundsMin.z || boxMin.z > instance.worldBoundsMax.z) {
            continue;
        }
        auto it = loadedModels.find(instance.modelId);
        if (it == loadedModels.end()) continue;
        const ModelData& model = it->second;

        glm::vec2 lo(std::numeric_limits<float>::max()), hi(std::numeric_limits<float>::lowest());
        for (int c = 0; c < 8; ++c) {
            const glm::vec3 corner((c & 1) ? boxMax.x : boxMin.x, (c & 2) ? boxMax.y : boxMin.y,
                                   (c & 4) ? boxMax.z : boxMin.z);
            const glm::vec3 local(instance.invModelMatrix * glm::vec4(corner, 1.0f));
            lo = glm::min(lo, glm::vec2(local));
            hi = glm::max(hi, glm::vec2(local));
        }
        for (size_t gi = 0; gi < model.groups.size(); ++gi) {
            // A group whose box meets the query's.
            if (gi < instance.worldGroupBounds.size()) {
                const auto& [gMin, gMax] = instance.worldGroupBounds[gi];
                if (boxMax.x < gMin.x || boxMin.x > gMax.x || boxMax.y < gMin.y ||
                    boxMin.y > gMax.y || boxMax.z < gMin.z || boxMin.z > gMax.z) {
                    continue;
                }
            }
            const auto& group = model.groups[gi];
            const auto& verts = group.collisionVertices;
            const auto& indices = group.collisionIndices;
            group.getTrianglesInRange(lo.x, lo.y, hi.x, hi.y, tris);
            for (uint32_t triStart : tris) {
                if (triStart + 2 >= indices.size()) continue;
                // The mask the client makes for these flags is 0x88, and the
                // client keeps a triangle none of whose MOPY flags it shares:
                // 0x80 marks one already taken, 0x08 is left out.
                const uint32_t tri = triStart / 3;
                if (tri < group.triMopyFlags.size() && (group.triMopyFlags[tri] & 0x08) != 0) continue;
                const glm::vec3& a = verts[indices[triStart]];
                const glm::vec3& b = verts[indices[triStart + 1]];
                const glm::vec3& c = verts[indices[triStart + 2]];
                if (!blob_shadow::facesUp(instance.modelMatrix, a, b, c)) continue;
                const glm::vec3 wa(instance.modelMatrix * glm::vec4(a, 1.0f));
                const glm::vec3 wb(instance.modelMatrix * glm::vec4(b, 1.0f));
                const glm::vec3 wc(instance.modelMatrix * glm::vec4(c, 1.0f));
                const glm::vec3 tMin = glm::min(wa, glm::min(wb, wc));
                const glm::vec3 tMax = glm::max(wa, glm::max(wb, wc));
                if (glm::any(glm::lessThan(tMax, boxMin)) || glm::any(glm::greaterThan(tMin, boxMax))) continue;
                out.push_back(wa);
                out.push_back(wb);
                out.push_back(wc);
            }
        }
    }
}

void WMORenderer::gatherCollisionFacets(const glm::vec3& boxMin, const glm::vec3& boxMax,
                                        std::vector<collision::Facet>& out) const {
    // The client stops taking faces at 0x2000 a query.
    constexpr size_t kMaxFaces = 0x2000;
    const size_t first = out.size();
    std::vector<size_t> candidates;
    gatherCandidates(boxMin, boxMax, candidates);
    std::vector<uint32_t> tris;
    for (size_t idx : candidates) {
        const auto& instance = instances[idx];
        // A hidden map object (a game object's, +0xc 0x20) is not there.
        if (instance.hidden) continue;
        if (boxMax.x < instance.worldBoundsMin.x || boxMin.x > instance.worldBoundsMax.x ||
            boxMax.y < instance.worldBoundsMin.y || boxMin.y > instance.worldBoundsMax.y ||
            boxMax.z < instance.worldBoundsMin.z || boxMin.z > instance.worldBoundsMax.z) {
            continue;
        }
        auto it = loadedModels.find(instance.modelId);
        if (it == loadedModels.end()) continue;
        const ModelData& model = it->second;

        glm::vec2 lo(std::numeric_limits<float>::max()), hi(std::numeric_limits<float>::lowest());
        for (int c = 0; c < 8; ++c) {
            const glm::vec3 corner((c & 1) ? boxMax.x : boxMin.x, (c & 2) ? boxMax.y : boxMin.y,
                                   (c & 4) ? boxMax.z : boxMin.z);
            const glm::vec3 local(instance.invModelMatrix * glm::vec4(corner, 1.0f));
            lo = glm::min(lo, glm::vec2(local));
            hi = glm::max(hi, glm::vec2(local));
        }
        for (size_t gi = 0; gi < model.groups.size(); ++gi) {
            if (gi < instance.worldGroupBounds.size()) {
                const auto& [gMin, gMax] = instance.worldGroupBounds[gi];
                if (boxMax.x < gMin.x || boxMin.x > gMax.x || boxMax.y < gMin.y ||
                    boxMin.y > gMax.y || boxMax.z < gMin.z || boxMin.z > gMax.z) {
                    continue;
                }
            }
            const auto& group = model.groups[gi];
            if (!collision::groupCollides(group.groupFlags)) continue;
            const auto& verts = group.collisionVertices;
            const auto& indices = group.collisionIndices;
            group.getTrianglesInRange(lo.x, lo.y, hi.x, hi.y, tris);
            for (uint32_t triStart : tris) {
                if (triStart + 2 >= indices.size()) continue;
                const uint32_t tri = triStart / 3;
                if (tri < group.triMopyFlags.size() &&
                    !collision::buildingFaceCollides(group.triMopyFlags[tri])) {
                    continue;
                }
                const glm::vec3 wa(instance.modelMatrix * glm::vec4(verts[indices[triStart]], 1.0f));
                const glm::vec3 wb(instance.modelMatrix * glm::vec4(verts[indices[triStart + 1]], 1.0f));
                const glm::vec3 wc(instance.modelMatrix * glm::vec4(verts[indices[triStart + 2]], 1.0f));
                const size_t before = out.size();
                collision::appendBuildingTriangle(wa, wb, wc, boxMin, boxMax, out);
                if (out.size() > before) {
                    out.back().kind = collision::Facet::Kind::Building;
                    out.back().owner = (model.wmoId << 12) | (group.groupIndex & 0xfffu);
                    out.back().mopy = tri < group.triMopyFlags.size() ? group.triMopyFlags[tri] : 0;
                }
                if (out.size() - first >= kMaxFaces) return;
            }
        }
    }
}

std::optional<float> WMORenderer::getFloorHeight(float glX, float glY, float glZ, float* outNormalZ, float referenceZ,
                                                 int32_t* outGroundType, bool reportMiss) const {
    const bool byReference = std::isfinite(referenceZ);
    // Per-frame cache disabled: camera and player query the same (x,y) at
    // different Z within a single frame. The allowAbove filter depends on glZ,
    // so caching by (x,y) alone returns wrong floors across Z contexts.

    QueryTimer timer(&queryTimeMs, &queryCallCount);
    std::optional<float> bestFloor;
    float bestNormalZ = 1.0f;
    int32_t bestGroundType = -1;
    bool bestFromLowPlatform = false;
    // For the "no floor where there plainly is one" report at the end.
    bool overlappedInXY = false;
    bool rejectedByZ = false;
    float rejectedZMin = 0.0f, rejectedZMax = 0.0f;

    // A moving transport (elevator, ship hull) IS ordinary collision - you walk
    // up a docked ship's hull and you stand on a lift with no attachment at all
    // (an elevator is neither an M2 nor a client-animated ship, so client-side
    // boarding never fires for it - see GameHandler::updateM2TransportBoarding).
    // Excluding transports outright therefore deletes the only floor those cases
    // have. But an unrestricted transport hit is the Undercity elevator yo-yo: as
    // the lift cycles through a bystander's (x,y) its deck enters the candidate
    // set metres above or below them and the pick flips to it and back.
    // So a transport deck counts only when it is genuinely underfoot, not
    // anywhere along the shaft. referenceZ is the true feet when the caller
    // supplies one (the player's physics query does); otherwise glZ stands in,
    // and that is the probe rather than the feet - the caller raised it by its
    // step-up budget - so back that lift out first.
    constexpr float kTransportProbeLift = 2.0f;
    constexpr float kTransportFloorReach = 3.0f;
    const float transportFloorMinZ =
        (byReference ? referenceZ : glZ - kTransportProbeLift) - kTransportFloorReach;

    // World-space ray: from high above, pointing straight down
    glm::vec3 worldOrigin(glX, glY, glZ + 500.0f);
    glm::vec3 worldDir(0.0f, 0.0f, -1.0f);

    // Lambda to test a single group for floor hits
    auto testGroupFloor = [&](const WMOInstance& instance, const ModelData& model,
                              const GroupResources& group,
                              const glm::vec3& localOrigin, const glm::vec3& localDir) {
        const auto& verts = group.collisionVertices;
        const auto& indices = group.collisionIndices;

        // Use unfiltered triangle list: a vertical ray naturally misses vertical
        // geometry via ray-triangle intersection, so pre-filtering by normal is
        // unnecessary and risks excluding legitimate floor geometry (steep ramps,
        // stair treads with non-trivial normals).
        // Search where the ray actually crosses this group, not where it
        // starts.
        //
        // The ray is straight down in world space and begins five hundred units
        // above the query. Transformed into the model's own space it stays
        // straight only while the model has no pitch and no roll - a yaw keeps
        // a vertical ray vertical, which is why every building placed flat has
        // always worked. Give it pitch and the local ray leans, and five
        // hundred units of lean puts the origin's XY nowhere near the deck it
        // passes through. Searching a metre either side of that origin found
        // nothing, every time, and the log said so: considered, and no triangle
        // hit.
        //
        // Darkshore's bridges are the placements with pitch. They are also the
        // ones you fall through.
        if (!trianglesAlongRay(group, localOrigin, localDir, tl_triScratch)) return;

        for (uint32_t triStart : tl_triScratch) {
            const glm::vec3& v0 = verts[indices[triStart]];
            const glm::vec3& v1 = verts[indices[triStart + 1]];
            const glm::vec3& v2 = verts[indices[triStart + 2]];

            // One test, not two: the intersection is two-sided, so the
            // reversed winding this used to retry gives the same answer.
            const float t = rayTriangleIntersect(localOrigin, localDir, v0, v1, v2);

            if (t > 0.0f) {
                glm::vec3 hitLocal = localOrigin + localDir * t;
                glm::vec3 hitWorld = glm::vec3(instance.modelMatrix * glm::vec4(hitLocal, 1.0f));

                // Accept floors at or below glZ (the caller already elevates
                // glZ by stepUpBudget to handle step-up range).  Among those,
                // pick the highest (closest to feet).
                if (hitWorld.z <= glZ &&
                    (!instance.isTransport || hitWorld.z >= transportFloorMinZ)) {
                    const bool better = !bestFloor
                        ? true
                        : (byReference
                               ? std::abs(hitWorld.z - referenceZ) <
                                     std::abs(*bestFloor - referenceZ)
                               : hitWorld.z > *bestFloor);
                    if (better) {
                        bestFloor = hitWorld.z;
                        bestFromLowPlatform = model.isLowPlatform;
                        // The triangle's material's ground type.
                        bestGroundType = -1;
                        const size_t tri = triStart / 3;
                        if (tri < group.triMaterials.size() &&
                            group.triMaterials[tri] < model.materialGroundTypes.size()) {
                            bestGroundType = static_cast<int32_t>(model.materialGroundTypes[group.triMaterials[tri]]);
                        }

                        // Use precomputed normal, ensure upward, transform to world
                        glm::vec3 localNormal = group.triNormals[triStart / 3];
                        if (localNormal.z < 0.0f) localNormal = -localNormal;
                        glm::vec3 worldNormal = glm::normalize(
                            glm::vec3(instance.modelMatrix * glm::vec4(localNormal, 0.0f)));
                        bestNormalZ = std::abs(worldNormal.z);
                    }
                }
            }
        }
    };

    // Fast path: current active interior group and its neighbors are usually
    // the right answer for player-floor queries while moving in cities/buildings.
    if (activeGroup_.isValid() && activeGroup_.instanceIdx < instances.size()) {
        const auto& instance = instances[activeGroup_.instanceIdx];
        auto it = loadedModels.find(instance.modelId);
        if (it != loadedModels.end() && instance.modelId == activeGroup_.modelId) {
            const ModelData& model = it->second;
            glm::vec3 localOrigin = glm::vec3(instance.invModelMatrix * glm::vec4(worldOrigin, 1.0f));
            glm::vec3 localDir = glm::normalize(glm::vec3(instance.invModelMatrix * glm::vec4(worldDir, 0.0f)));

            auto testGroupIdx = [&](uint32_t gi) {
                if (gi >= model.groups.size()) return;
                if (gi < instance.worldGroupBounds.size()) {
                    const auto& [gMin, gMax] = instance.worldGroupBounds[gi];
                    if (glX < gMin.x || glX > gMax.x ||
                        glY < gMin.y || glY > gMax.y ||
                        glZ - 4.0f > gMax.z) {
                        return;
                    }
                }
                const auto& group = model.groups[gi];
                if (!rayIntersectsAABB(localOrigin, localDir, group.boundingBoxMin, group.boundingBoxMax)) {
                    return;
                }
                testGroupFloor(instance, model, group, localOrigin, localDir);
            };

            if (activeGroup_.groupIdx >= 0) {
                testGroupIdx(static_cast<uint32_t>(activeGroup_.groupIdx));
            }
            for (uint32_t ngi : activeGroup_.neighborGroups) {
                testGroupIdx(ngi);
            }
        }
    }

    // Full scan: test all instances (active group result above is not
    // early-returned because overlapping WMO instances need full coverage).
    glm::vec3 queryMin(glX - 2.0f, glY - 2.0f, glZ - 8.0f);
    glm::vec3 queryMax(glX + 2.0f, glY + 2.0f, glZ + 10.0f);
    gatherCandidates(queryMin, queryMax, tl_candidateScratch);

    for (size_t idx : tl_candidateScratch) {
        const auto& instance = instances[idx];
        if (outsideCollisionFocus(instance)) continue;

        auto it = loadedModels.find(instance.modelId);
        if (it == loadedModels.end()) continue;

        const ModelData& model = it->second;
        float zMarginDown = model.isLowPlatform ? 20.0f : 2.0f;
        float zMarginUp = model.isLowPlatform ? 20.0f : 4.0f;

        // Broad-phase reject in world space to avoid expensive matrix transforms.
        if (bestFloor && instance.worldBoundsMax.z <= (*bestFloor + 0.05f)) {
            continue;
        }
        const bool insideXY = glX >= instance.worldBoundsMin.x && glX <= instance.worldBoundsMax.x &&
                              glY >= instance.worldBoundsMin.y && glY <= instance.worldBoundsMax.y;
        if (!withinWorldBounds(instance, glX, glY, glZ, zMarginDown, zMarginUp)) {
            // Over a building and rejected anyway: the only thing that can do
            // that here is the Z window, and it is worth naming when the answer
            // comes back "no floor" - falling through something you are
            // standing on looks the same whether it was never considered or
            // considered and missed.
            if (insideXY) {
                overlappedInXY = true;
                rejectedByZ = true;
                rejectedZMin = instance.worldBoundsMin.z;
                rejectedZMax = instance.worldBoundsMax.z;
            }
            continue;
        }
        // World-space pre-pass: check which groups' world XY bounds contain
        // the query point. For a vertical ray this eliminates most groups
        // before any local-space math.
        bool anyGroupOverlaps = false;
        for (size_t gi = 0; gi < model.groups.size() && gi < instance.worldGroupBounds.size(); ++gi) {
            const auto& [gMin, gMax] = instance.worldGroupBounds[gi];
            if (glX >= gMin.x && glX <= gMax.x &&
                glY >= gMin.y && glY <= gMax.y &&
                glZ - 4.0f <= gMax.z) {
                anyGroupOverlaps = true;
                // For the report below: a group reaching down under the probe
                // is one whose floor the ray should have met. Inside the
                // building's box alone is not - Orgrimmar's box takes in most
                // of the city's open ground, where the floor is the terrain's
                // and finding no building floor is the right answer.
                if (gMin.z <= glZ) {
                    overlappedInXY = true;
                    break;
                }
            }
        }
        if (!anyGroupOverlaps) continue;

        // Use cached inverse matrix
        glm::vec3 localOrigin = glm::vec3(instance.invModelMatrix * glm::vec4(worldOrigin, 1.0f));
        glm::vec3 localDir = glm::normalize(glm::vec3(instance.invModelMatrix * glm::vec4(worldDir, 0.0f)));

        for (size_t gi = 0; gi < model.groups.size(); ++gi) {
            // World-space group cull - vertical ray at (glX, glY)
            if (gi < instance.worldGroupBounds.size()) {
                const auto& [gMin, gMax] = instance.worldGroupBounds[gi];
                if (glX < gMin.x || glX > gMax.x ||
                    glY < gMin.y || glY > gMax.y ||
                    glZ - 4.0f > gMax.z) {
                    continue;
                }
            }

            const auto& group = model.groups[gi];
            if (!rayIntersectsAABB(localOrigin, localDir, group.boundingBoxMin, group.boundingBoxMax)) {
                continue;
            }

            testGroupFloor(instance, model, group, localOrigin, localDir);
        }
    }

    // Standing over a building and told there is no floor.
    //
    // Falling through something looks the same whether the building was never
    // considered, considered and rejected by the height window, or considered
    // and simply missed by the ray - and those need different fixes.
    //
    // Once per place, not once a second. The floor is queried every frame, so
    // a player standing on a spot with no floor under it wrote the same line
    // with the same three coordinates for as long as they stood there - a
    // second apart, forever - and the second line said nothing the first did
    // not. A place is a couple of units across, and after enough of them the
    // report says so and stops: a run that is finding hundreds has one
    // problem, not hundreds.
    if (!bestFloor && overlappedInXY && reportMiss) {
        struct ReportedPlace { float x, y, z; };
        // Asked from the frame workers too (the units' ground, T695).
        static std::mutex reportedMutex;
        const std::lock_guard<std::mutex> reportedLock(reportedMutex);
        static std::vector<ReportedPlace> reported;
        static bool reportedCap = false;
        constexpr float kSamePlace = 2.0f;
        constexpr size_t kMaxPlaces = 32;
        const bool seenHere = std::any_of(
            reported.begin(), reported.end(), [&](const ReportedPlace& p) {
                const float dx = p.x - glX, dy = p.y - glY, dz = p.z - glZ;
                return dx * dx + dy * dy + dz * dz <= kSamePlace * kSamePlace;
            });
        if (!seenHere && reported.size() >= kMaxPlaces) {
            if (!reportedCap) {
                reportedCap = true;
                LOG_WARNING("No WMO floor: ", kMaxPlaces, " places reported and no more "
                            "will be - this is one problem, not ", kMaxPlaces, " of them");
            }
        } else if (!seenHere) {
            reported.push_back({glX, glY, glZ});
            if (rejectedByZ) {
                LOG_WARNING("No WMO floor at (", glX, ",", glY, ",", glZ,
                            ") - a building covers that spot but its height window "
                            "rejected the query: bounds z=[", rejectedZMin, "..",
                            rejectedZMax, "]");
            } else {
                LOG_WARNING("No WMO floor at (", glX, ",", glY, ",", glZ,
                            ") - a building covers that spot, was considered, and "
                            "no triangle was hit");
            }
        }
    }

    if (bestFloor && outNormalZ) {
        *outNormalZ = bestNormalZ;
    }

    if (outGroundType) *outGroundType = bestFloor ? bestGroundType : -1;
    return bestFloor;
}

bool WMORenderer::getInstanceConvexVolume(uint32_t instanceId, std::vector<glm::vec4>& outPlanes) const {
    outPlanes.clear();
    const auto idxIt = instanceIndexById.find(instanceId);
    if (idxIt == instanceIndexById.end() || idxIt->second >= instances.size()) return false;
    const auto modelIt = loadedModels.find(instances[idxIt->second].modelId);
    if (modelIt == loadedModels.end()) return false;
    outPlanes = modelIt->second.convexVolumePlanes;
    return true;
}

std::optional<float> WMORenderer::getInstanceFloorHeight(uint32_t instanceId,
                                                         float glX, float glY, float glZ,
                                                         float* outNormalZ) const {
    const auto idxIt = instanceIndexById.find(instanceId);
    if (idxIt == instanceIndexById.end() || idxIt->second >= instances.size()) {
        return std::nullopt;
    }

    const auto& instance = instances[idxIt->second];
    const auto modelIt = loadedModels.find(instance.modelId);
    if (modelIt == loadedModels.end()) return std::nullopt;
    const auto& model = modelIt->second;

    if (!withinWorldBounds(instance, glX, glY, glZ, 2.0f, 4.0f)) {
        return std::nullopt;
    }

    const glm::vec3 worldOrigin(glX, glY, glZ + 500.0f);
    const glm::vec3 worldDir(0.0f, 0.0f, -1.0f);
    const glm::vec3 localOrigin(instance.invModelMatrix * glm::vec4(worldOrigin, 1.0f));
    const glm::vec3 localDir = glm::normalize(
        glm::vec3(instance.invModelMatrix * glm::vec4(worldDir, 0.0f)));

    std::optional<float> bestFloor;
    float bestNormalZ = 1.0f;
    for (size_t gi = 0; gi < model.groups.size(); ++gi) {
        if (gi < instance.worldGroupBounds.size()) {
            const auto& [gMin, gMax] = instance.worldGroupBounds[gi];
            if (glX < gMin.x || glX > gMax.x ||
                glY < gMin.y || glY > gMax.y || glZ - 4.0f > gMax.z) {
                continue;
            }
        }

        const auto& group = model.groups[gi];
        if (!rayIntersectsAABB(localOrigin, localDir,
                               group.boundingBoxMin, group.boundingBoxMax)) {
            continue;
        }

        // Between where the ray enters this group and where it leaves, for the
        // reason getFloorHeight gives: a vertical world ray is not vertical in
        // the local space of anything with pitch, and its origin is five
        // hundred units away from what it crosses.
        if (!trianglesAlongRay(group, localOrigin, localDir, tl_triScratch)) continue;
        for (uint32_t triStart : tl_triScratch) {
            const auto& verts = group.collisionVertices;
            const auto& indices = group.collisionIndices;
            const glm::vec3& v0 = verts[indices[triStart]];
            const glm::vec3& v1 = verts[indices[triStart + 1]];
            const glm::vec3& v2 = verts[indices[triStart + 2]];

            const float t = rayTriangleIntersect(localOrigin, localDir, v0, v1, v2);
            if (t <= 0.0f) continue;

            const glm::vec3 hitLocal = localOrigin + localDir * t;
            const glm::vec3 hitWorld(instance.modelMatrix * glm::vec4(hitLocal, 1.0f));
            if (hitWorld.z > glZ || (bestFloor && hitWorld.z <= *bestFloor)) continue;

            bestFloor = hitWorld.z;
            glm::vec3 localNormal = group.triNormals[triStart / 3];
            if (localNormal.z < 0.0f) localNormal = -localNormal;
            const glm::vec3 worldNormal = glm::normalize(
                glm::vec3(instance.modelMatrix * glm::vec4(localNormal, 0.0f)));
            bestNormalZ = std::abs(worldNormal.z);
        }
    }

    if (bestFloor && outNormalZ) *outNormalZ = bestNormalZ;
    return bestFloor;
}

/// Whether solid WMO geometry stands between two points.
///
/// A line of sight test, and deliberately not checkWallCollision: that one
/// models a player cylinder stepping a fraction of a metre, and its group
/// pre-pass only keeps groups near `to` - handed a forty-unit ray from the
/// camera it would never look at the wall in the middle. This walks the whole
/// segment instead, and asks nothing about radius or step height. A sight line
/// is a line.
///
/// Both ends are excluded by a small margin. The far end because a player
/// standing against a wall is in front of it, not behind it, and the near end
/// because a camera clipped into geometry would otherwise call everything
/// blocked.
bool WMORenderer::segmentBlocked(const glm::vec3& from, const glm::vec3& to) const {
    QueryTimer timer(&queryTimeMs, &queryCallCount);

    const glm::vec3 delta = to - from;
    const float dist = glm::length(delta);
    if (dist < 1e-4f) return false;
    const glm::vec3 dir = delta / dist;

    // A metre of slack around the segment: gatherCandidates works in world
    // bounds and a wall's instance box can begin just outside them.
    const glm::vec3 queryMin = glm::min(from, to) - glm::vec3(1.0f);
    const glm::vec3 queryMax = glm::max(from, to) + glm::vec3(1.0f);
    gatherCandidates(queryMin, queryMax, tl_candidateScratch);

    for (size_t idx : tl_candidateScratch) {
        const auto& instance = instances[idx];
        if (outsideCollisionFocus(instance)) continue;
        if (!rayIntersectsAABB(from, dir, instance.worldBoundsMin, instance.worldBoundsMax)) {
            continue;
        }

        auto it = loadedModels.find(instance.modelId);
        if (it == loadedModels.end()) continue;
        const ModelData& model = it->second;

        // Into the instance's own space, where its collision mesh lives. The
        // distance is measured there too: a scaled placement makes local units
        // and world units different lengths, and t comes back in local ones.
        const glm::vec3 localFrom = glm::vec3(instance.invModelMatrix * glm::vec4(from, 1.0f));
        const glm::vec3 localTo   = glm::vec3(instance.invModelMatrix * glm::vec4(to, 1.0f));
        const glm::vec3 localDelta = localTo - localFrom;
        const float localDist = glm::length(localDelta);
        if (localDist < 1e-4f) continue;
        const glm::vec3 localDir = localDelta / localDist;
        const float nearMargin = 0.15f * (localDist / dist);
        const float farMargin  = 0.35f * (localDist / dist);

        for (size_t gi = 0; gi < model.groups.size(); ++gi) {
            if (gi < instance.worldGroupBounds.size()) {
                const auto& [gMin, gMax] = instance.worldGroupBounds[gi];
                if (!rayIntersectsAABB(from, dir, gMin, gMax)) continue;
            }
            const auto& group = model.groups[gi];
            if (!trianglesAlongRay(group, localFrom, localDir, tl_triScratch)) continue;

            const auto& verts = group.collisionVertices;
            const auto& indices = group.collisionIndices;
            for (uint32_t triStart : tl_triScratch) {
                if (triStart + 2 >= indices.size()) continue;
                const glm::vec3& v0 = verts[indices[triStart]];
                const glm::vec3& v1 = verts[indices[triStart + 1]];
                const glm::vec3& v2 = verts[indices[triStart + 2]];
                const float t = rayTriangleIntersect(localFrom, localDir, v0, v1, v2);
                if (t > nearMargin && t < localDist - farMargin) return true;
            }
        }
    }
    return false;
}

std::optional<float> WMORenderer::segmentHit(const glm::vec3& from, const glm::vec3& to,
                                             uint32_t skipFaces, uint32_t* hitInstanceId) const {
    QueryTimer timer(&queryTimeMs, &queryCallCount);
    const glm::vec3 delta = to - from;
    const float dist = glm::length(delta);
    if (dist < 1e-4f) return std::nullopt;
    const glm::vec3 dir = delta / dist;
    gatherCandidates(glm::min(from, to) - glm::vec3(1.0f), glm::max(from, to) + glm::vec3(1.0f),
                     tl_candidateScratch);
    float best = 1.0f;
    bool hit = false;
    for (size_t idx : tl_candidateScratch) {
        const auto& instance = instances[idx];
        if (instance.hidden) continue;
        if (!rayIntersectsAABB(from, dir, instance.worldBoundsMin, instance.worldBoundsMax)) continue;
        auto it = loadedModels.find(instance.modelId);
        if (it == loadedModels.end()) continue;
        const ModelData& model = it->second;
        // The fraction is the same in the instance's own space, where its
        // mesh is: the placement is affine.
        const glm::vec3 localFrom = glm::vec3(instance.invModelMatrix * glm::vec4(from, 1.0f));
        const glm::vec3 localDelta = glm::vec3(instance.invModelMatrix * glm::vec4(to, 1.0f)) - localFrom;
        const float localDist = glm::length(localDelta);
        if (localDist < 1e-4f) continue;
        const glm::vec3 localDir = localDelta / localDist;
        for (size_t gi = 0; gi < model.groups.size(); ++gi) {
            if (gi < instance.worldGroupBounds.size()) {
                const auto& [gMin, gMax] = instance.worldGroupBounds[gi];
                if (!rayIntersectsAABB(from, dir, gMin, gMax)) continue;
            }
            const auto& group = model.groups[gi];
            if (!trianglesAlongRay(group, localFrom, localDir, tl_triScratch)) continue;
            const auto& verts = group.collisionVertices;
            const auto& indices = group.collisionIndices;
            for (uint32_t triStart : tl_triScratch) {
                if (triStart + 2 >= indices.size()) continue;
                // The client makes 0x120111's mask 0x84: a detail face (MOPY
                // 0x04) is not there for it; the weather's 0x220122 makes 0x88,
                // a collision-only face (0x08); the pointer's 0x1000124 0x188,
                // that and a face whose material blends.
                const size_t tri = triStart / 3;
                if (tri < group.triMopyFlags.size()) {
                    const uint8_t material = tri < group.triMaterials.size() ? group.triMaterials[tri] : 0xff;
                    const bool blends = material != 0xff && material < model.materialBlendModes.size() &&
                                        model.materialBlendModes[material] != 0;
                    if (!pointer_pick::buildingFaceHit(skipFaces, group.triMopyFlags[tri], blends)) continue;
                }
                const float t = rayTriangleIntersect(localFrom, localDir, verts[indices[triStart]],
                                                     verts[indices[triStart + 1]], verts[indices[triStart + 2]]);
                if (t > 0.0f && t < best * localDist) {
                    best = t / localDist;
                    hit = true;
                    if (hitInstanceId) *hitInstanceId = instance.id;
                }
            }
        }
    }
    if (!hit) return std::nullopt;
    return best;
}

bool WMORenderer::checkWallCollision(const glm::vec3& from, const glm::vec3& to, glm::vec3& adjustedPos, bool insideWMO) const {
    QueryTimer timer(&queryTimeMs, &queryCallCount);
    adjustedPos = to;
    bool blocked = false;

    glm::vec3 moveDir = to - from;
    float moveDistSq = glm::dot(moveDir, moveDir);
    if (moveDistSq < 1e-6f) return false;

    // Player collision parameters - WoW-style horizontal cylinder
    // Tighter radius when inside for more responsive indoor collision
    const float PLAYER_RADIUS = insideWMO ? 0.45f : 0.50f;
    const float PLAYER_HEIGHT = 2.0f;       // Cylinder height for Z bounds
    const float MAX_STEP_HEIGHT = 1.0f;     // Step-up threshold

    glm::vec3 queryMin = glm::min(from, to) - glm::vec3(8.0f, 8.0f, 5.0f);
    glm::vec3 queryMax = glm::max(from, to) + glm::vec3(8.0f, 8.0f, 5.0f);
    gatherCandidates(queryMin, queryMax, tl_candidateScratch);

    for (size_t idx : tl_candidateScratch) {
        const auto& instance = instances[idx];
        if (outsideCollisionFocus(instance)) continue;

        const float broadMargin = PLAYER_RADIUS + 1.5f;
        if (from.x < instance.worldBoundsMin.x - broadMargin && to.x < instance.worldBoundsMin.x - broadMargin) continue;
        if (from.x > instance.worldBoundsMax.x + broadMargin && to.x > instance.worldBoundsMax.x + broadMargin) continue;
        if (from.y < instance.worldBoundsMin.y - broadMargin && to.y < instance.worldBoundsMin.y - broadMargin) continue;
        if (from.y > instance.worldBoundsMax.y + broadMargin && to.y > instance.worldBoundsMax.y + broadMargin) continue;
        if (from.z > instance.worldBoundsMax.z + PLAYER_HEIGHT && to.z > instance.worldBoundsMax.z + PLAYER_HEIGHT) continue;
        if (from.z + PLAYER_HEIGHT < instance.worldBoundsMin.z && to.z + PLAYER_HEIGHT < instance.worldBoundsMin.z) continue;

        auto it = loadedModels.find(instance.modelId);
        if (it == loadedModels.end()) continue;

        const ModelData& model = it->second;

        // World-space pre-pass: skip instances where no groups are near the movement
        const float wallMargin = PLAYER_RADIUS + 2.0f;
        bool anyGroupNear = false;
        for (size_t gi = 0; gi < model.groups.size() && gi < instance.worldGroupBounds.size(); ++gi) {
            const auto& [gMin, gMax] = instance.worldGroupBounds[gi];
            if (to.x >= gMin.x - wallMargin && to.x <= gMax.x + wallMargin &&
                to.y >= gMin.y - wallMargin && to.y <= gMax.y + wallMargin &&
                to.z + PLAYER_HEIGHT >= gMin.z && to.z <= gMax.z + wallMargin) {
                anyGroupNear = true;
                break;
            }
        }
        if (!anyGroupNear) continue;

        // Transform positions into local space using cached inverse
        glm::vec3 localFrom = glm::vec3(instance.invModelMatrix * glm::vec4(from, 1.0f));
        glm::vec3 localTo = glm::vec3(instance.invModelMatrix * glm::vec4(to, 1.0f));
        float localFeetZ = localTo.z;
        for (size_t gi = 0; gi < model.groups.size(); ++gi) {
            // World-space group cull
            if (gi < instance.worldGroupBounds.size()) {
                const auto& [gMin, gMax] = instance.worldGroupBounds[gi];
                if (to.x < gMin.x - wallMargin || to.x > gMax.x + wallMargin ||
                    to.y < gMin.y - wallMargin || to.y > gMax.y + wallMargin ||
                    to.z > gMax.z + PLAYER_HEIGHT || to.z + PLAYER_HEIGHT < gMin.z) {
                    continue;
                }
            }

            const auto& group = model.groups[gi];
            // Local-space AABB check
            float margin = PLAYER_RADIUS + 2.0f;
            if (localTo.x < group.boundingBoxMin.x - margin || localTo.x > group.boundingBoxMax.x + margin ||
                localTo.y < group.boundingBoxMin.y - margin || localTo.y > group.boundingBoxMax.y + margin ||
                localTo.z < group.boundingBoxMin.z - margin || localTo.z > group.boundingBoxMax.z + margin) {
                continue;
            }

            const auto& verts = group.collisionVertices;
            const auto& indices = group.collisionIndices;

            // Use spatial grid: query range covering the movement segment + player radius
            float rangeMinX = std::min(localFrom.x, localTo.x) - PLAYER_RADIUS - 1.5f;
            float rangeMinY = std::min(localFrom.y, localTo.y) - PLAYER_RADIUS - 1.5f;
            float rangeMaxX = std::max(localFrom.x, localTo.x) + PLAYER_RADIUS + 1.5f;
            float rangeMaxY = std::max(localFrom.y, localTo.y) + PLAYER_RADIUS + 1.5f;
            group.getTrianglesInRange(rangeMinX, rangeMinY, rangeMaxX, rangeMaxY, tl_triScratch);

            for (uint32_t triStart : tl_triScratch) {
                // Use pre-computed Z bounds for fast vertical reject
                const auto& tb = group.triBounds[triStart / 3];

                // Only collide with walls in player's vertical range
                if (tb.maxZ < localFeetZ + 0.3f) continue;
                if (tb.minZ > localFeetZ + PLAYER_HEIGHT) continue;

                // Skip low geometry that can be stepped over
                if (tb.maxZ <= localFeetZ + MAX_STEP_HEIGHT) continue;

                // Skip very short vertical surfaces (stair risers)
                float triHeight = tb.maxZ - tb.minZ;
                if (triHeight < 1.0f && tb.maxZ <= localFeetZ + 1.2f) continue;

                // Use MOPY flags to filter wall collision. Blocking set is the
                // union of both flag conventions seen in the assets:
                //  - explicit collision hulls (0x08), rendered or not - tunnel
                //    walls rely on invisible hulls;
                //  - rendered geometry (0x20) that is not detail (0x04) - the
                //    Deeprun Tram gates carry render flags without 0x08 and
                //    were walk-through when only 0x08 blocked.
                // Detail/decorative (0x04: gears, railings, webs) never blocks.
                uint32_t triIdx = triStart / 3;
                // Detail never blocks - unless it is all the group has.
                //
                // A group whose every triangle is detail has nothing left to
                // stand on or walk into once detail is excluded, and a group
                // that offers no collision at all is not what the flag means:
                // 0x04 marks the gears and railings *among* solid geometry, so
                // that they do not block. Darkshore's bridges are 428 triangles
                // and every one of them is detail, which is why they are walked
                // through.
                if (!group.noBlockingTriangles &&
                    !group.triMopyFlags.empty() && triIdx < group.triMopyFlags.size()) {
                    uint8_t mopy = group.triMopyFlags[triIdx];
                    if (mopy != 0) {
                        const bool collisionHull = (mopy & 0x08) != 0;
                        const bool renderedSolid = (mopy & 0x20) != 0 && !(mopy & 0x04);
                        if (!collisionHull && !renderedSolid) continue;
                    }
                }

                const glm::vec3& v0 = verts[indices[triStart]];
                const glm::vec3& v1 = verts[indices[triStart + 1]];
                const glm::vec3& v2 = verts[indices[triStart + 2]];

                // Use precomputed normal for swept test and push fallback
                glm::vec3 normal = group.triNormals[triStart / 3];
                if (glm::dot(normal, normal) < 0.5f) continue;  // degenerate

                // Recompute plane distances with current (possibly pushed) localTo
                float fromDist = glm::dot(localFrom - v0, normal);
                float toDist = glm::dot(localTo - v0, normal);

                // Swept test: prevent tunneling when crossing a wall between frames
                if ((fromDist > PLAYER_RADIUS && toDist < -PLAYER_RADIUS) ||
                    (fromDist < -PLAYER_RADIUS && toDist > PLAYER_RADIUS)) {
                    float denom = (fromDist - toDist);
                    if (std::abs(denom) > 1e-6f) {
                        float tHit = fromDist / denom;
                        if (tHit >= 0.0f && tHit <= 1.0f) {
                            glm::vec3 hitPoint = localFrom + (localTo - localFrom) * tHit;
                            glm::vec3 hitClosest = closestPointOnTriangle(hitPoint, v0, v1, v2);
                            float hitErrSq = glm::dot(hitClosest - hitPoint, hitClosest - hitPoint);
                            if (hitErrSq <= 0.25f * 0.25f) {
                                float side = fromDist > 0.0f ? 1.0f : -1.0f;
                                glm::vec3 safeLocal = hitPoint + normal * side * (PLAYER_RADIUS + 0.05f);
                                glm::vec3 pushLocal(safeLocal.x - localTo.x, safeLocal.y - localTo.y, 0.0f);
                                // Cap swept pushback so walls don't shove the player violently
                                float pushLenSq = pushLocal.x * pushLocal.x + pushLocal.y * pushLocal.y;
                                const float MAX_SWEPT_PUSH = insideWMO ? 0.45f : 0.25f;
                                if (pushLenSq > MAX_SWEPT_PUSH * MAX_SWEPT_PUSH) {
                                    float scale = MAX_SWEPT_PUSH * glm::inversesqrt(pushLenSq);
                                    pushLocal.x *= scale;
                                    pushLocal.y *= scale;
                                }
                                localTo.x += pushLocal.x;
                                localTo.y += pushLocal.y;
                                glm::vec3 pushWorld = glm::vec3(instance.modelMatrix * glm::vec4(pushLocal, 0.0f));
                                adjustedPos.x += pushWorld.x;
                                adjustedPos.y += pushWorld.y;
                                blocked = true;
                                continue;
                            }
                        }
                    }
                }

                // Horizontal cylinder collision: closest point + horizontal distance
                glm::vec3 closest = closestPointOnTriangle(localTo, v0, v1, v2);
                glm::vec3 delta = localTo - closest;
                float horizDistSq = delta.x * delta.x + delta.y * delta.y;

                if (horizDistSq <= PLAYER_RADIUS * PLAYER_RADIUS) {
                    // Skip floor-like surfaces - grounding handles them, not wall
                    // collision. The same cutoff the static pass sorted by.
                    float absNz = std::abs(normal.z);
                    if (absNz >= kWallMaxAbsNormalZ) continue;

                    const float SKIN = 0.005f;        // small separation so we don't re-collide immediately
                    // Push must cover full penetration to prevent gradual clip-through
                    const float MAX_PUSH = PLAYER_RADIUS;
                    float horizDist = std::sqrt(horizDistSq);
                    float penetration = (PLAYER_RADIUS - horizDist);
                    float pushDist = glm::clamp(penetration + SKIN, 0.0f, MAX_PUSH);
                    glm::vec2 pushDir2;
                    if (horizDistSq > 1e-8f) {
                        pushDir2 = glm::vec2(delta.x, delta.y) * (1.0f / horizDist);
                    } else {
                        glm::vec2 n2(normal.x, normal.y);
                        float n2LenSq = glm::dot(n2, n2);
                        if (n2LenSq < 1e-8f) continue;
                        pushDir2 = n2 * glm::inversesqrt(n2LenSq);
                    }
                    glm::vec3 pushLocal(pushDir2.x * pushDist, pushDir2.y * pushDist, 0.0f);

                    localTo.x += pushLocal.x;
                    localTo.y += pushLocal.y;
                    glm::vec3 pushWorld = glm::vec3(instance.modelMatrix * glm::vec4(pushLocal, 0.0f));
                    adjustedPos.x += pushWorld.x;
                    adjustedPos.y += pushWorld.y;
                    blocked = true;
                }
            }
        }
    }

    return blocked;
}

void WMORenderer::updateActiveGroup(float glX, float glY, float glZ) {
    // If active group is still valid, check if player is still inside it
    if (activeGroup_.isValid() && activeGroup_.instanceIdx < instances.size()) {
        const auto& instance = instances[activeGroup_.instanceIdx];
        if (instance.modelId == activeGroup_.modelId) {
            auto it = loadedModels.find(instance.modelId);
            if (it != loadedModels.end()) {
                const ModelData& model = it->second;
                glm::vec3 localPos = glm::vec3(instance.invModelMatrix * glm::vec4(glX, glY, glZ, 1.0f));

                // Still inside active group?
                if (activeGroup_.groupIdx >= 0 && static_cast<size_t>(activeGroup_.groupIdx) < model.groups.size()) {
                    const auto& group = model.groups[activeGroup_.groupIdx];
                    if (localPos.x >= group.boundingBoxMin.x && localPos.x <= group.boundingBoxMax.x &&
                        localPos.y >= group.boundingBoxMin.y && localPos.y <= group.boundingBoxMax.y &&
                        localPos.z >= group.boundingBoxMin.z && localPos.z <= group.boundingBoxMax.z) {
                        return;  // Still in same group
                    }
                }

                // Check portal-neighbor groups
                for (uint32_t ngi : activeGroup_.neighborGroups) {
                    if (ngi < model.groups.size()) {
                        const auto& group = model.groups[ngi];
                        if (localPos.x >= group.boundingBoxMin.x && localPos.x <= group.boundingBoxMax.x &&
                            localPos.y >= group.boundingBoxMin.y && localPos.y <= group.boundingBoxMax.y &&
                            localPos.z >= group.boundingBoxMin.z && localPos.z <= group.boundingBoxMax.z) {
                            // Moved to a neighbor group - update
                            activeGroup_.groupIdx = static_cast<int32_t>(ngi);
                            // Rebuild neighbors for new group
                            activeGroup_.neighborGroups.clear();
                            if (ngi < model.groupPortalRefs.size()) {
                                auto [portalStart, portalCount] = model.groupPortalRefs[ngi];
                                for (uint16_t pi = 0; pi < portalCount; pi++) {
                                    uint16_t refIdx = portalStart + pi;
                                    if (refIdx < model.portalRefs.size()) {
                                        uint32_t tgt = model.portalRefs[refIdx].groupIndex;
                                        if (tgt < model.groups.size()) {
                                            activeGroup_.neighborGroups.push_back(tgt);
                                        }
                                    }
                                }
                            }
                            return;
                        }
                    }
                }
            }
        }
    }

    // Full scan: find which instance/group contains the player
    activeGroup_.invalidate();

    glm::vec3 queryMin(glX - 0.5f, glY - 0.5f, glZ - 0.5f);
    glm::vec3 queryMax(glX + 0.5f, glY + 0.5f, glZ + 0.5f);
    gatherCandidates(queryMin, queryMax, tl_candidateScratch);

    for (size_t idx : tl_candidateScratch) {
        const auto& instance = instances[idx];
        if (!withinWorldBounds(instance, glX, glY, glZ)) {
            continue;
        }

        auto it = loadedModels.find(instance.modelId);
        if (it == loadedModels.end()) continue;

        const ModelData& model = it->second;
        glm::vec3 localPos = glm::vec3(instance.invModelMatrix * glm::vec4(glX, glY, glZ, 1.0f));

        int gi = findContainingGroup(model, localPos);
        if (gi >= 0) {
            activeGroup_.instanceIdx = static_cast<uint32_t>(idx);
            activeGroup_.modelId = instance.modelId;
            activeGroup_.groupIdx = gi;

            // Build neighbor list from portal refs
            activeGroup_.neighborGroups.clear();
            uint32_t groupIdx = static_cast<uint32_t>(gi);
            if (groupIdx < model.groupPortalRefs.size()) {
                auto [portalStart, portalCount] = model.groupPortalRefs[groupIdx];
                for (uint16_t pi = 0; pi < portalCount; pi++) {
                    uint16_t refIdx = portalStart + pi;
                    if (refIdx < model.portalRefs.size()) {
                        uint32_t tgt = model.portalRefs[refIdx].groupIndex;
                        if (tgt < model.groups.size()) {
                            activeGroup_.neighborGroups.push_back(tgt);
                        }
                    }
                }
            }
            return;
        }
    }
}

/// Whether a collision focus is set and this instance falls outside it.
///
/// Five queries ask this before they look at an instance at all, and each had
/// its own copy. The focus is what keeps a raycast from walking every building
/// in the zone when the caller only cares about what is near the player.
/// MOGP flag 0x2000: the group is indoors. It is what separates a
/// building's inside from the porch and the roof, which are groups of the
/// same model, and so what decides whether the sky is still drawn.
constexpr uint32_t kWMOGroupIndoor = 0x2000;

bool WMORenderer::outsideCollisionFocus(const WMOInstance& instance) const {
    return collisionFocus.excludes(instance.worldBoundsMin,
                                   instance.worldBoundsMax);
}

/// Whether a point is inside an instance's world bounds, with the Z window
/// widened by the margins the caller asks for.
///
/// The X and Y test is the same everywhere; the Z margins are not, and that is
/// why they are arguments rather than a constant. Three different pairs are in
/// use: none for the containment queries, the model-dependent pair the floor
/// query computes, and a fixed 2 down by 4 up. Two call sites spell out
/// numbers that match the two branches of the model-dependent rule, which may
/// mean they were copied from it before it learned about low platforms.
bool WMORenderer::withinWorldBounds(const WMOInstance& instance,
                                    float glX, float glY, float glZ,
                                    float zMarginDown, float zMarginUp) const {
    return glX >= instance.worldBoundsMin.x && glX <= instance.worldBoundsMax.x &&
           glY >= instance.worldBoundsMin.y && glY <= instance.worldBoundsMax.y &&
           glZ >= instance.worldBoundsMin.z - zMarginDown &&
           glZ <= instance.worldBoundsMax.z + zMarginUp;
}

/// Whether a point is inside any of a WMO's groups.
///
/// Asked two ways: of every group, which is what tells the client it is under
/// a roof at all, and of interior groups only, which is what decides whether
/// the sky and the outdoor lighting are drawn. The two differed by one line
/// and each had its own copy of the walk: the candidate gather, the focus
/// filter, the world-bounds reject, the per-group world-bounds pre-check and
/// the transform into model space.
///
/// The pre-check is not redundant with the transform below it. Inverting the
/// model matrix and multiplying is the expensive part, and a building whose
/// own bounds contain the point usually has no *group* that does.
bool WMORenderer::isInsideWMOGroups(float glX, float glY, float glZ,
                                    bool interiorOnly, uint32_t* outModelId) const {
    const glm::vec3 queryMin(glX - 0.5f, glY - 0.5f, glZ - 0.5f);
    const glm::vec3 queryMax(glX + 0.5f, glY + 0.5f, glZ + 0.5f);
    gatherCandidates(queryMin, queryMax, tl_candidateScratch);

    for (size_t idx : tl_candidateScratch) {
        const auto& instance = instances[idx];
        if (outsideCollisionFocus(instance)) continue;
        if (!withinWorldBounds(instance, glX, glY, glZ)) continue;

        auto it = loadedModels.find(instance.modelId);
        if (it == loadedModels.end()) continue;
        const ModelData& model = it->second;

        bool anyGroupContains = false;
        for (size_t gi = 0; gi < model.groups.size() && gi < instance.worldGroupBounds.size(); ++gi) {
            const auto& [gMin, gMax] = instance.worldGroupBounds[gi];
            if (glX >= gMin.x && glX <= gMax.x &&
                glY >= gMin.y && glY <= gMax.y &&
                glZ >= gMin.z && glZ <= gMax.z) {
                anyGroupContains = true;
                break;
            }
        }
        if (!anyGroupContains) continue;

        const glm::vec3 localPos =
            glm::vec3(instance.invModelMatrix * glm::vec4(glX, glY, glZ, 1.0f));
        for (const auto& group : model.groups) {
            if (interiorOnly && !(group.groupFlags & kWMOGroupIndoor)) continue;
            if (localPos.x >= group.boundingBoxMin.x && localPos.x <= group.boundingBoxMax.x &&
                localPos.y >= group.boundingBoxMin.y && localPos.y <= group.boundingBoxMax.y &&
                localPos.z >= group.boundingBoxMin.z && localPos.z <= group.boundingBoxMax.z) {
                if (outModelId) *outModelId = instance.modelId;
                return true;
            }
        }
    }
    return false;
}

WMORenderer::Links WMORenderer::linksAlong(const glm::vec3& start, float endZ) const {
    // floorAlong's faces and groups, the group each nearest one belongs to kept
    // rather than its light.
    Links out;
    walkTrianglesAlong(start, endZ, kFloorGroupSkip, [](uint8_t mopy) { return floorFaceTaken(mopy); },
                       [&](const WMOInstance& instance, const ModelData&, const GroupResources& group,
                           uint32_t, uint8_t mopy, float dist, const glm::vec3&) {
                           if (instance.hidden) return;
                           const GroupAlong hit{{instance.id, group.groupIndex}, dist};
                           if ((mopy & 0x28u) != 0 && (!out.collides || dist < out.collides->dist))
                               out.collides = hit;
                           if ((mopy & 0x24u) != 0 && (!out.drawn || dist < out.drawn->dist))
                               out.drawn = hit;
                       }, /*startInBox=*/true);
    return out;
}

std::string WMORenderer::describeFacesAlong(const glm::vec3& start, float endZ) const {
    struct Hit { float dist; uint32_t wmoId, group, flags; uint8_t mopy; };
    std::vector<Hit> hits;
    walkTrianglesAlong(start, endZ, 0u, [](uint8_t) { return true; },
                       [&](const WMOInstance& instance, const ModelData& model, const GroupResources& group,
                           uint32_t, uint8_t mopy, float dist, const glm::vec3&) {
                           if (instance.hidden) return;
                           hits.push_back({dist, model.wmoId, group.groupIndex, group.groupFlags, mopy});
                       });
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.dist < b.dist; });
    std::ostringstream s;
    for (size_t i = 0; i < hits.size() && i < 4; ++i) {
        if (i) s << ",";
        s << hits[i].wmoId << "/" << hits[i].group << "/0x" << std::hex << hits[i].flags << "/0x"
          << static_cast<unsigned>(hits[i].mopy) << std::dec << "@" << (endZ < start.z ? start.z - hits[i].dist : start.z + hits[i].dist);
    }
    return hits.empty() ? std::string("-") : s.str();
}

std::optional<WMORenderer::GroupAlong> WMORenderer::areaGroupAlong(const glm::vec3& start, float endZ) const {
    std::optional<GroupAlong> out;
    walkTrianglesAlong(start, endZ, 0u, [](uint8_t mopy) { return (mopy & 0x04u) == 0; },
                       [&](const WMOInstance& instance, const ModelData&, const GroupResources& group,
                           uint32_t, uint8_t, float dist, const glm::vec3&) {
                           if (instance.hidden || instance.isTransport) return;
                           if (!out || dist < out->dist) out = GroupAlong{{instance.id, group.groupIndex}, dist};
                       });
    return out;
}

std::optional<WMORenderer::GroupArea> WMORenderer::groupArea(const GroupRef& ref) const {
    const auto at = instanceIndexById.find(ref.instanceId);
    if (at == instanceIndexById.end() || at->second >= instances.size()) return std::nullopt;
    const WMOInstance& instance = instances[at->second];
    const auto it = loadedModels.find(instance.modelId);
    if (it == loadedModels.end() || ref.group >= it->second.minimapGroups.size()) return std::nullopt;
    const auto& info = it->second.minimapGroups[ref.group];
    GroupArea area;
    area.wmoId = it->second.wmoId;
    area.nameSet = instance.nameSet;
    area.areaGroupId = info.areaGroupId;
    area.flags = info.flags;
    area.dynamic = instance.isTransport;
    return area;
}

WMORenderer::LiquidSources WMORenderer::liquidSourcesAt(const glm::vec3& pos,
                                                        const std::vector<GroupRef>& links) const {
    namespace za = audio::zone_ambience;
    LiquidSources out;
    uint32_t openDepth = za::kNoOpenDepth;
    // From each group the player is linked to, in the player's place in its
    // building.
    for (const GroupRef& link : links) {
        const auto at = instanceIndexById.find(link.instanceId);
        if (at == instanceIndexById.end() || at->second >= instances.size()) continue;
        const WMOInstance& instance = instances[at->second];
        const auto it = loadedModels.find(instance.modelId);
        if (it == loadedModels.end()) continue;
        const glm::vec3 local(instance.invModelMatrix * glm::vec4(pos, 1.0f));
        za::walkLiquidGroups(it->second.liquidWalk, link.group, link.group, 0, local, openDepth,
                             [&](uint32_t group) {
                                 // Each time it is met, in order: each is
                                 // searched then.
                                 out.groups.push_back(GroupRef{instance.id, group});
                             });
    }
    out.ground = za::groundLiquidAsked(!links.empty(), openDepth);
    return out;
}

std::optional<minimap_indoor::Scene>
WMORenderer::indoorMinimapAt(const glm::vec3& pos, float radius, const std::vector<GroupRef>& links) const {
    namespace mi = minimap_indoor;
    // The player's group is the first of the groups the player is linked to
    // that is not a moving building's open to the sky: the group of the floor
    // under the feet, not the smallest box about them. Dalaran's streets are
    // inside the boxes of a dozen shops, and taking the smallest drew a shop's
    // pictures, or none, in the middle of the city.
    const WMOInstance* bestInstance = nullptr;
    const ModelData* bestModel = nullptr;
    uint32_t bestGroup = 0;
    for (const GroupRef& link : links) {
        const auto at = instanceIndexById.find(link.instanceId);
        if (at == instanceIndexById.end() || at->second >= instances.size()) continue;
        const WMOInstance& instance = instances[at->second];
        const auto it = loadedModels.find(instance.modelId);
        if (it == loadedModels.end() || link.group >= it->second.minimapGroups.size()) continue;
        if (instance.isTransport && !mi::isInteriorGroup(it->second.minimapGroups[link.group].flags)) continue;
        bestInstance = &instance;
        bestModel = &it->second;
        bestGroup = link.group;
        break;
    }
    if (!bestInstance || bestModel->minimapBase.empty()) return std::nullopt;
    const glm::vec3 bestLocal = glm::vec3(bestInstance->invModelMatrix * glm::vec4(pos, 1.0f));

    // Indoors as the client asks its area tables.
    const mi::GroupInfo& playerGroup = bestModel->minimapGroups[bestGroup];
    const mi::AreaRow* groupRow = mi::areaRow(areaRows_, bestModel->wmoId, bestInstance->nameSet,
                                              playerGroup.areaGroupId);
    const mi::AreaRow* rootRow = mi::areaRow(areaRows_, bestModel->wmoId, bestInstance->nameSet, -1);
    const uint32_t* groupFlags = groupRow ? &groupRow->flags : nullptr;
    const uint32_t* rootFlags = rootRow ? &rootRow->flags : nullptr;
    if (!mi::isIndoors(playerGroup.flags, groupFlags, rootFlags)) return std::nullopt;

    mi::Scene scene;
    scene.wmoBase = bestModel->minimapBase;
    scene.modelMatrix = bestInstance->modelMatrix;
    scene.instanceId = bestInstance->id;
    scene.playerGroup = bestGroup;
    scene.playerLocalZ = bestLocal.z;
    scene.area = mi::area(glm::vec2(pos), radius);

    // The area into the WMO's coordinates, as the box of its corners, its
    // height from half the radius under the player to the player.
    glm::vec3 lo(std::numeric_limits<float>::max());
    glm::vec3 hi(-std::numeric_limits<float>::max());
    for (int c = 0; c < 8; ++c) {
        const glm::vec3 corner((c & 1) ? scene.area.max.x : scene.area.min.x,
                               (c & 2) ? scene.area.max.y : scene.area.min.y,
                               (c & 4) ? pos.z : pos.z - radius * 0.5f);
        const glm::vec3 local(bestInstance->invModelMatrix * glm::vec4(corner, 1.0f));
        lo = glm::min(lo, local);
        hi = glm::max(hi, local);
    }
    scene.localMin = glm::vec2(lo);
    scene.localMax = glm::vec2(hi);

    if (mi::buildingPictures(playerGroup.flags, rootFlags)) {
        // The building's own pictures over its whole box.
        scene.groups.push_back({mi::buildingPictureGroup(bestModel->minimapGroups.size()),
                                bestModel->boundingBoxMin, bestModel->boundingBoxMax});
        return scene;
    }
    const mi::WalkModel walk{&bestModel->minimapGroups, &bestModel->minimapLinks,
                             &bestModel->minimapPortals};
    for (uint32_t gi : mi::connectedGroups(walk, bestGroup, lo, hi, mi::isInteriorGroup(playerGroup.flags))) {
        const auto& g = bestModel->minimapGroups[gi];
        scene.groups.push_back({gi, g.min, g.max});
    }
    return scene;
}

std::optional<WMORenderer::IndoorArea> WMORenderer::indoorAreaAt(const glm::vec3& pos) const {
    std::vector<size_t> candidates;
    gatherCandidates(pos - glm::vec3(0.5f), pos + glm::vec3(0.5f), candidates);
    std::optional<IndoorArea> best;
    float bestVolume = std::numeric_limits<float>::max();
    bool bestInterior = false;
    for (size_t idx : candidates) {
        const auto& instance = instances[idx];
        if (instance.hidden || instance.isTransport) continue;
        if (!withinWorldBounds(instance, pos.x, pos.y, pos.z)) continue;
        auto it = loadedModels.find(instance.modelId);
        if (it == loadedModels.end()) continue;
        const glm::vec3 local = glm::vec3(instance.invModelMatrix * glm::vec4(pos, 1.0f));
        const auto& groups = it->second.minimapGroups;
        for (uint32_t gi = 0; gi < groups.size(); ++gi) {
            const auto& g = groups[gi];
            if (local.x < g.min.x || local.y < g.min.y || local.z < g.min.z ||
                local.x > g.max.x || local.y > g.max.y || local.z > g.max.z) {
                continue;
            }
            const glm::vec3 e = g.max - g.min;
            const float volume = e.x * e.y * e.z;
            if (volume < bestVolume) {
                bestVolume = volume;
                best = IndoorArea{instance.id, gi};
                bestInterior = minimap_indoor::isInteriorGroup(g.flags);
            }
        }
    }
    if (!best || !bestInterior) return std::nullopt;
    return best;
}

void WMORenderer::setInstanceNameSet(uint32_t instanceId, uint32_t nameSet) {
    auto it = instanceIndexById.find(instanceId);
    if (it != instanceIndexById.end() && it->second < instances.size()) instances[it->second].nameSet = nameSet;
}

bool WMORenderer::isInsideWMO(float glX, float glY, float glZ, uint32_t* outModelId) const {
    QueryTimer timer(&queryTimeMs, &queryCallCount);
    return isInsideWMOGroups(glX, glY, glZ, /*interiorOnly=*/false, outModelId);
}

bool WMORenderer::isInsideInteriorWMO(float glX, float glY, float glZ) const {
    return isInsideWMOGroups(glX, glY, glZ, /*interiorOnly=*/true, nullptr);
}

template <typename FaceFilter, typename OnHit>
void WMORenderer::walkTrianglesAlong(const glm::vec3& start, float endZ, uint32_t groupSkip,
                                     FaceFilter&& takesFace, OnHit&& onHit, bool startInBox) const {
    // The triangles met going straight from `start` to `endZ`, across every WMO
    // there, each with how far along the line it was met. Groups with any of
    // `groupSkip` are passed over, and faces `takesFace` turns down are not
    // tested. With `startInBox`, the client's own choice of groups as well: an
    // interior group, or any of a moving building, only while `start` lies in
    // its MOGI box (game::outdoors::groupAskedAlong).
    const float reach = std::abs(start.z - endZ);
    if (reach <= 0.0f) return;
    const float sign = endZ < start.z ? -1.0f : 1.0f;
    std::vector<size_t> candidates;
    gatherCandidates(glm::vec3(start.x - 0.5f, start.y - 0.5f, std::min(start.z, endZ)),
                     glm::vec3(start.x + 0.5f, start.y + 0.5f, std::max(start.z, endZ)), candidates);
    std::vector<uint32_t> tris;
    for (size_t idx : candidates) {
        const auto& instance = instances[idx];
        auto it = loadedModels.find(instance.modelId);
        if (it == loadedModels.end()) continue;
        const ModelData& model = it->second;
        const glm::vec3 localOrigin = glm::vec3(instance.invModelMatrix * glm::vec4(start, 1.0f));
        const glm::vec3 localDir =
            glm::normalize(glm::vec3(instance.invModelMatrix * glm::vec4(0.0f, 0.0f, sign, 0.0f)));
        for (const auto& group : model.groups) {
            if (group.groupFlags & groupSkip) continue;
            if (startInBox) {
                const bool info = group.groupIndex < model.minimapGroups.size();
                const uint32_t flags = info ? model.minimapGroups[group.groupIndex].flags : group.groupFlags;
                const glm::vec3 lo = info ? model.minimapGroups[group.groupIndex].min : group.boundingBoxMin;
                const glm::vec3 hi = info ? model.minimapGroups[group.groupIndex].max : group.boundingBoxMax;
                const bool inBox = glm::all(glm::greaterThanEqual(localOrigin, lo)) &&
                                   glm::all(glm::lessThanEqual(localOrigin, hi));
                if (!game::outdoors::groupAskedAlong(flags, instance.isTransport, inBox)) continue;
            }
            if (!trianglesAlongRay(group, localOrigin, localDir, tris)) continue;
            const auto& verts = group.collisionVertices;
            const auto& indices = group.collisionIndices;
            for (uint32_t triStart : tris) {
                const size_t tri = triStart / 3;
                const uint8_t mopy = tri < group.triMopyFlags.size() ? group.triMopyFlags[tri] : 0x20u;
                if (!takesFace(mopy)) continue;
                const glm::vec3& v0 = verts[indices[triStart]];
                const glm::vec3& v1 = verts[indices[triStart + 1]];
                const glm::vec3& v2 = verts[indices[triStart + 2]];
                const float t = rayTriangleIntersect(localOrigin, localDir, v0, v1, v2);
                if (t <= 0.0f) continue;
                const glm::vec3 hitLocal = localOrigin + localDir * t;
                const glm::vec3 hitWorld = glm::vec3(instance.modelMatrix * glm::vec4(hitLocal, 1.0f));
                const float dist = (hitWorld.z - start.z) * sign;
                if (dist < 0.0f || dist >= reach) continue;
                onHit(instance, model, group, triStart, mopy, dist, hitLocal);
            }
        }
    }
}

void WMORenderer::exteriorGroupsHolding(const glm::vec3& world, std::vector<GroupRef>& out) const {
    std::vector<size_t> candidates;
    gatherCandidates(world, world, candidates);
    for (size_t idx : candidates) {
        const auto& instance = instances[idx];
        if (instance.hidden) continue;
        if (glm::any(glm::lessThan(world, instance.worldBoundsMin)) ||
            glm::any(glm::greaterThan(world, instance.worldBoundsMax))) {
            continue;
        }
        auto it = loadedModels.find(instance.modelId);
        if (it == loadedModels.end()) continue;
        const glm::vec3 local(instance.invModelMatrix * glm::vec4(world, 1.0f));
        for (const auto& group : it->second.groups) {
            if ((group.groupFlags & 0x2000u) != 0) continue;
            if (glm::any(glm::lessThan(local, group.boundingBoxMin)) ||
                glm::any(glm::greaterThan(local, group.boundingBoxMax))) {
                continue;
            }
            out.push_back(GroupRef{instance.id, group.groupIndex});
        }
    }
}

std::optional<WMORenderer::ObjectFloor> WMORenderer::floorAlong(const glm::vec3& start, float endZ) const {
    // The first WMO triangles met going straight from `start` to `endZ`, across
    // every WMO there.
    const float reach = std::abs(start.z - endZ);
    if (reach <= 0.0f) return std::nullopt;
    const float sign = endZ < start.z ? -1.0f : 1.0f;
    // Two answers, as the client keeps them: the nearest triangle that collides
    // (MOPY 0x20 or 0x08), which says there is a floor and where, and the
    // nearest one that is drawn (0x20, or the detail 0x04), which the light
    // comes from. A collision-only face is never drawn and its vertex colours
    // are no light: the Undercity lift shafts carry invisible collision faces
    // of flat grey (127 once loaded, doubled to white), and lighting a platform
    // from them flashed it white each time its ray met one mid-ride. Neither
    // takes a face flagged 0x02. A group without MOPY counts as drawn. The
    // client passes over groups with 0x80, 0x10000 or 0x400000.
    struct Hit {
        float dist;
        const ModelData* model = nullptr;
        const GroupResources* group = nullptr;
        uint32_t tri = 0;
        glm::vec3 local{0.0f};
    };
    Hit collides{reach};
    Hit drawn{reach};
    walkTrianglesAlong(start, endZ, kFloorGroupSkip, [](uint8_t mopy) { return floorFaceTaken(mopy); },
                       [&](const WMOInstance&, const ModelData& model, const GroupResources& group,
                           uint32_t triStart, uint8_t mopy, float dist, const glm::vec3& hitLocal) {
                           const Hit hit{dist, &model, &group, triStart, hitLocal};
                           if ((mopy & 0x28u) != 0 && dist < collides.dist) collides = hit;
                           if ((mopy & 0x24u) != 0 && dist < drawn.dist) drawn = hit;
                       }, /*startInBox=*/true);
    if (!collides.group && !drawn.group) return std::nullopt;
    ObjectFloor found;
    found.z = start.z + (collides.group ? collides.dist : drawn.dist) * sign;
    // An object whose floor is an exterior group's takes the zone's light, as
    // does one on a group with no vertex colours.
    if (collides.group && (collides.group->groupFlags & 0x8u)) return found;
    // With no drawn face along the way the colliding one stands in, as no face:
    // the client then gives the WMO's ambient colour.
    const Hit& lit = drawn.group ? drawn : collides;
    if (lit.group->collisionColors.empty()) return found;
    pipeline::wmo_doodad_light::FloorLight out;
    if (!drawn.group) {
        out.light = pipeline::wmo_doodad_light::unitLight(
            glm::ivec3(glm::round(glm::clamp(lit.model->wmoAmbientColor, 0.0f, 1.0f) * 255.0f)));
        found.light = out;
        return found;
    }

    // The vertex colours at the feet, by barycentric weight.
    const auto& indices = lit.group->collisionIndices;
    const uint16_t i0 = indices[lit.tri];
    const uint16_t i1 = indices[lit.tri + 1];
    const uint16_t i2 = indices[lit.tri + 2];
    const glm::vec3& a = lit.group->collisionVertices[i0];
    const glm::vec3& b = lit.group->collisionVertices[i1];
    const glm::vec3& c = lit.group->collisionVertices[i2];
    const glm::vec2 ab(b - a), ac(c - a), ap(lit.local - a);
    const float den = ab.x * ac.y - ab.y * ac.x;
    float wb = 0.0f, wc = 0.0f;
    if (std::abs(den) > 1e-8f) {
        wb = glm::clamp((ap.x * ac.y - ap.y * ac.x) / den, 0.0f, 1.0f);
        wc = glm::clamp((ab.x * ap.y - ab.y * ap.x) / den, 0.0f, 1.0f - wb);
    }
    const float wa = 1.0f - wb - wc;
    const auto& cols = lit.group->collisionColors;
    const glm::vec4 mocv = glm::vec4(cols[i0]) * wa + glm::vec4(cols[i1]) * wb + glm::vec4(cols[i2]) * wc;
    const glm::ivec3 floor = pipeline::wmo_doodad_light::unitFloorColor(
        glm::vec3(mocv), lit.model->mohdFlags, glm::vec4(lit.model->wmoAmbientColor, 1.0f));
    out.light = pipeline::wmo_doodad_light::unitLight(floor);
    // On a transition face (MOPY 0x1) the alpha there takes the light toward
    // the outside's.
    const size_t tri = lit.tri / 3;
    if (tri < lit.group->triMopyFlags.size() && (lit.group->triMopyFlags[tri] & 0x1u)) {
        out.towardOutside = static_cast<int>(mocv.a);
    }
    found.light = out;
    return found;
}

void WMORenderer::updateInteriorPass(const glm::vec3& cameraPos, const Frustum* frustum) {
    std::unordered_map<uint32_t, std::vector<uint8_t>> pass;
    std::vector<std::pair<glm::vec3, glm::vec3>> bounds;
    // The groups the camera is in (the interior pass walks from each): the client's
    // list of them, as interiorFogAt reads it too.
    for (const CameraBuilding& at : cameraBuildings(cameraPos)) {
        const WMOInstance& instance = *at.instance;
        const ModelData& model = *at.model;
        const std::vector<uint32_t>& cameraGroups = at.groups;
        const glm::vec3 local = glm::vec3(instance.invModelMatrix * glm::vec4(cameraPos, 1.0f));
        std::vector<uint32_t> flags(model.groups.size());
        for (size_t gi = 0; gi < model.groups.size(); ++gi) flags[gi] = model.groups[gi].groupFlags;

        // Through a portal only when the camera can see it.
        std::vector<std::vector<uint32_t>> neighbours(model.groups.size());
        for (size_t gi = 0; gi < model.groups.size() && gi < model.groupPortalRefs.size(); ++gi) {
            const auto [start, count] = model.groupPortalRefs[gi];
            for (uint32_t r = start; r < static_cast<uint32_t>(start) + count && r < model.portalRefs.size(); ++r) {
                const PortalRef& ref = model.portalRefs[r];
                if (frustum && !isPortalVisible(model, ref.portalIndex, local, *frustum, instance.modelMatrix)) {
                    continue;
                }
                neighbours[gi].push_back(ref.groupIndex);
            }
        }
        auto groups = pipeline::wmo_doodad_light::interiorPassGroups(flags, neighbours, cameraGroups);
        bool any = false;
        for (size_t gi = 0; gi < groups.size(); ++gi) {
            if (!groups[gi]) continue;
            any = true;
            if (gi < instance.worldGroupBounds.size()) bounds.push_back(instance.worldGroupBounds[gi]);
        }
        if (any) pass[instance.id] = std::move(groups);
    }
    if (pass != interiorPass_) {
        interiorPass_ = std::move(pass);
        ++interiorPassGeneration_;
    }
    interiorPassBounds_ = std::move(bounds);
    interiorPassUnionMin_ = glm::vec3(std::numeric_limits<float>::max());
    interiorPassUnionMax_ = glm::vec3(-std::numeric_limits<float>::max());
    for (const auto& [lo, hi] : interiorPassBounds_) {
        interiorPassUnionMin_ = glm::min(interiorPassUnionMin_, lo);
        interiorPassUnionMax_ = glm::max(interiorPassUnionMax_, hi);
    }
}

bool WMORenderer::inInteriorPass(const glm::vec3& pos) const {
    if (glm::any(glm::lessThan(pos, interiorPassUnionMin_)) ||
        glm::any(glm::greaterThan(pos, interiorPassUnionMax_))) return false;
    for (const auto& [lo, hi] : interiorPassBounds_) {
        if (glm::all(glm::greaterThanEqual(pos, lo)) && glm::all(glm::lessThanEqual(pos, hi))) return true;
    }
    return false;
}

bool WMORenderer::groupInInteriorPass(uint32_t instanceId, uint32_t group) const {
    const auto it = interiorPass_.find(instanceId);
    return it != interiorPass_.end() && group < it->second.size() && it->second[group] != 0;
}

std::optional<WMORenderer::InteriorFog> WMORenderer::interiorFogAt(const glm::vec3& pos) const {
    // Group flags the client treats as outside: 0x8 exterior, 0x40
    // exterior-lit.
    constexpr uint32_t kOutsideFlags = 0x8 | 0x40;
    constexpr uint32_t kExteriorFlag = 0x8;

    // The camera's groups, the client's list of them, not every
    // group whose box holds the camera: a room's box reaches past its walls,
    // and the Stockade's jail room (BigJailRoom01) holds the Stormwind canal
    // beside it, so a camera under water there took the room's fog.
    for (const CameraBuilding& at : cameraBuildings(pos)) {
        const WMOInstance& instance = *at.instance;
        const ModelData& model = *at.model;
        // A building whose MFOG holds only the default fog has no fog of its
        // own: the client returns at once when the model's fog count (+0x194,
        // beside the fog array at +0x158) is one, and the zone's light keeps
        // the fog. The Alterac foothills' yeti caves (md_mountaincave_medium_e)
        // carry a lone cream default fog, and taken as theirs it filled the
        // dark teal cave with a bright haze.
        if (model.fogs.size() <= 1) continue;

        const glm::vec3 local = glm::vec3(instance.invModelMatrix * glm::vec4(pos, 1.0f));
        int groupIndex = -1;
        for (uint32_t gi : at.groups) {
            if (gi < model.groups.size() && (model.groups[gi].groupFlags & kOutsideFlags) == 0) {
                groupIndex = static_cast<int>(gi);
                break;
            }
        }
        if (groupIndex < 0) continue;

        // Fog 0, then the group's spheres around the camera, farthest first.
        // Both of a record's fogs, air and liquid, go through the same blend.
        // The flags are fog 0's, or the nearest sphere's once one is applied -
        // it is applied last.
        InteriorFog out;
        const pipeline::WMOFog& base = model.fogs[0];
        out.end = base.endDist;
        out.startScalar = base.startFactor;
        out.color = glm::vec3(base.color1);
        out.liquidEnd = base.endDist2;
        out.liquidStartScalar = base.startFactor2;
        out.liquidColor = glm::vec3(base.color2);
        out.flags = base.flags;
        if (static_cast<size_t>(groupIndex) < model.groupFogIndices.size()) {
            struct Near { const pipeline::WMOFog* fog; float dist; };
            std::vector<Near> nearFogs;
            for (uint8_t fi : model.groupFogIndices[groupIndex]) {
                if (fi == 0 || fi >= model.fogs.size()) continue;
                const pipeline::WMOFog& f = model.fogs[fi];
                if (f.flags & 0x1) continue;
                const float d = glm::length(f.position - local);
                if (d < f.largeRadius) nearFogs.push_back({&f, d});
            }
            std::sort(nearFogs.begin(), nearFogs.end(), [](const Near& a, const Near& b) { return a.dist > b.dist; });
            for (const Near& n : nearFogs) {
                const float w = daynight::wmoFogSphereWeight(n.dist, n.fog->smallRadius, n.fog->largeRadius);
                out.end = glm::mix(out.end, n.fog->endDist, w);
                out.startScalar = glm::mix(out.startScalar, n.fog->startFactor, w);
                out.color = glm::mix(out.color, glm::vec3(n.fog->color1), w);
                out.liquidEnd = glm::mix(out.liquidEnd, n.fog->endDist2, w);
                out.liquidStartScalar = glm::mix(out.liquidStartScalar, n.fog->startFactor2, w);
                out.liquidColor = glm::mix(out.liquidColor, glm::vec3(n.fog->color2), w);
                out.flags = n.fog->flags;
            }
        }

        // How far in: through the portals, centre to centre, to the nearest
        // exterior group.
        const auto portalCentre = [&](uint16_t portalIndex) {
            glm::vec3 c(0.0f);
            if (portalIndex >= model.portals.size()) return c;
            const PortalData& p = model.portals[portalIndex];
            uint32_t n = 0;
            for (uint32_t v = p.startVertex; v < static_cast<uint32_t>(p.startVertex) + p.vertexCount &&
                                             v < model.portalVertices.size(); ++v, ++n) {
                c += model.portalVertices[v];
            }
            return n ? c / static_cast<float>(n) : c;
        };
        struct Step { int group; glm::vec3 at; float dist; int depth; };
        std::vector<Step> open{{groupIndex, local, 0.0f, 0}};
        float best = std::numeric_limits<float>::max();
        while (!open.empty()) {
            const Step s = open.back();
            open.pop_back();
            if (s.dist >= best || s.depth > 6 ||
                static_cast<size_t>(s.group) >= model.groupPortalRefs.size()) continue;
            const auto [start, count] = model.groupPortalRefs[s.group];
            for (uint32_t r = start; r < static_cast<uint32_t>(start) + count && r < model.portalRefs.size(); ++r) {
                const PortalRef& ref = model.portalRefs[r];
                const glm::vec3 c = portalCentre(ref.portalIndex);
                const float d = s.dist + glm::length(c - s.at);
                if (ref.groupIndex >= model.groups.size()) continue;
                if (model.groups[ref.groupIndex].groupFlags & kExteriorFlag) {
                    best = std::min(best, d);
                } else if (ref.groupIndex != s.group) {
                    open.push_back({ref.groupIndex, c, d, s.depth + 1});
                }
            }
        }
        // No way out found: as far in as the blend goes.
        out.distanceInside = best == std::numeric_limits<float>::max() ? 25.0f : best;
        return out;
    }
    return std::nullopt;
}

float WMORenderer::raycastBoundingBoxes(const glm::vec3& origin, const glm::vec3& direction,
                                        float maxDistance) const {
    QueryTimer timer(&queryTimeMs, &queryCallCount);
    float closestHit = maxDistance;
    // The camera is a solid sphere and every solid surface stops it: floors and
    // ceilings as much as walls. This used to consider the wall list alone,
    // which is pre-filtered to |normal.z| <= 0.65, and then narrowed that to
    // 0.20 again on the way past - so a storey's floor, a vaulted ceiling and
    // anything more than a few degrees off vertical simply was not there, and
    // pitching the camera down through the floor of an upper room or up through
    // a roof met nothing at all.
    //
    // Nothing replaces the normal test. The floor underfoot is only crossed by
    // this ray when the camera is actually being pushed down through it, which
    // is the case where it has to stop.
    //
    // Ignore whatever the pivot is standing in, though: the ray starts inside
    // the player, so a surface within a hand's width would otherwise jam the
    // camera at the minimum.
    constexpr float MIN_HIT_DISTANCE = 0.20f;
    // Only surfaces the ray is very nearly parallel to are dropped. This was
    // 0.25, which is a 75-degree cone: a wall approached at a shallow angle -
    // exactly when the camera is sliding along it and about to pass through -
    // failed the test and was not collided with at all.
    constexpr float MIN_SURFACE_ALIGNMENT = 0.05f;

    glm::vec3 rayEnd = origin + direction * maxDistance;
    glm::vec3 queryMin = glm::min(origin, rayEnd) - glm::vec3(1.0f);
    glm::vec3 queryMax = glm::max(origin, rayEnd) + glm::vec3(1.0f);
    gatherCandidates(queryMin, queryMax, tl_candidateScratch);

    for (size_t idx : tl_candidateScratch) {
        const auto& instance = instances[idx];
        if (instance.hidden) continue;
        if (outsideCollisionFocus(instance)) continue;

        glm::vec3 center = (instance.worldBoundsMin + instance.worldBoundsMax) * 0.5f;
        glm::vec3 halfExtent = instance.worldBoundsMax - center;
        float radiusSq = glm::dot(halfExtent, halfExtent);
        glm::vec3 toCenter = center - origin;
        float distSq = glm::dot(toCenter, toCenter);
        float maxR = maxDistance + std::sqrt(radiusSq) + 1.0f;
        if (distSq > maxR * maxR) {
            continue;
        }

        glm::vec3 worldMin = instance.worldBoundsMin - glm::vec3(0.5f);
        glm::vec3 worldMax = instance.worldBoundsMax + glm::vec3(0.5f);
        if (!rayIntersectsAABB(origin, direction, worldMin, worldMax)) {
            continue;
        }

        auto it = loadedModels.find(instance.modelId);
        if (it == loadedModels.end()) continue;

        const ModelData& model = it->second;

        // Use cached inverse matrix
        glm::vec3 localOrigin = glm::vec3(instance.invModelMatrix * glm::vec4(origin, 1.0f));
        glm::vec3 localDir = glm::normalize(glm::vec3(instance.invModelMatrix * glm::vec4(direction, 0.0f)));

        for (size_t gi = 0; gi < model.groups.size(); ++gi) {
            // World-space group cull - skip groups whose world AABB doesn't intersect the ray
            if (gi < instance.worldGroupBounds.size()) {
                const auto& [gMin, gMax] = instance.worldGroupBounds[gi];
                if (!rayIntersectsAABB(origin, direction, gMin, gMax)) {
                    continue;
                }
            }

            const auto& group = model.groups[gi];
            // Local-space AABB cull
            if (!rayIntersectsAABB(localOrigin, localDir, group.boundingBoxMin, group.boundingBoxMax)) {
                continue;
            }

            // Narrow-phase: triangle raycast using spatial grid (wall-only).
            const auto& verts = group.collisionVertices;
            const auto& indices = group.collisionIndices;

            // Compute local-space ray endpoint and query grid for XY range
            glm::vec3 localEnd = localOrigin + localDir * (closestHit / glm::length(
                glm::vec3(instance.modelMatrix * glm::vec4(localDir, 0.0f))));
            float rMinX = std::min(localOrigin.x, localEnd.x) - 1.0f;
            float rMinY = std::min(localOrigin.y, localEnd.y) - 1.0f;
            float rMaxX = std::max(localOrigin.x, localEnd.x) + 1.0f;
            float rMaxY = std::max(localOrigin.y, localEnd.y) + 1.0f;
            group.getTrianglesInRange(rMinX, rMinY, rMaxX, rMaxY, tl_triScratch);

            for (uint32_t triStart : tl_triScratch) {
                // The camera's trace flags make the mask 0x82: a face flagged
                // MOPY 0x02, no camera collision, is not there for it - arches,
                // awnings and foliage cards the designers opened to the camera,
                // which stopped the zoom with nothing to see in the way.
                const uint32_t tri = triStart / 3;
                if (tri < group.triMopyFlags.size() && (group.triMopyFlags[tri] & 0x02) != 0) continue;
                const glm::vec3& v0 = verts[indices[triStart]];
                const glm::vec3& v1 = verts[indices[triStart + 1]];
                const glm::vec3& v2 = verts[indices[triStart + 2]];
                glm::vec3 triNormal = group.triNormals[tri];
                if (glm::dot(triNormal, triNormal) < 0.5f) continue;  // degenerate
                // Ignore near-grazing intersections that tend to come from ramps/arches
                // and cause camera pull-in even when no meaningful wall is behind the player.
                if (std::abs(glm::dot(triNormal, localDir)) < MIN_SURFACE_ALIGNMENT) {
                    continue;
                }

                float t = rayTriangleIntersect(localOrigin, localDir, v0, v1, v2);
                if (t <= 0.0f) {
                    // Two-sided collision.
                    t = rayTriangleIntersect(localOrigin, localDir, v0, v2, v1);
                }
                if (t <= 0.0f) continue;

                glm::vec3 localHit = localOrigin + localDir * t;
                glm::vec3 worldHit = glm::vec3(instance.modelMatrix * glm::vec4(localHit, 1.0f));
                // Deliberately no height band around the pivot here.
                //
                // There was one - hits more than 0.90 below or 0.80 above the
                // pivot were dropped - and it is what let the camera through
                // walls. The camera orbits and pitches, so the far end of this
                // ray is normally metres above or below the pivot: at any
                // appreciable pitch every hit near the camera fell outside that
                // 1.7-yard slice and the wall was not there at all. The band was
                // aimed at floor and ramp geometry underfoot, which the normal
                // test above already excludes, so it was rejecting only the
                // walls it was supposed to be finding.
                float worldDist = glm::length(worldHit - origin);
                if (worldDist < MIN_HIT_DISTANCE) continue;
                if (worldDist < closestHit && worldDist <= maxDistance) {
                    closestHit = worldDist;
                }
            }
        }
    }

    return closestHit;
}

void WMORenderer::gatherCameraTriangles(const glm::vec3& boxMin, const glm::vec3& boxMax,
                                        std::vector<glm::vec3>& out) const {
    gatherCandidates(boxMin, boxMax, tl_candidateScratch);
    for (size_t idx : tl_candidateScratch) {
        const auto& instance = instances[idx];
        if (instance.hidden) continue;
        if (outsideCollisionFocus(instance)) continue;
        if (boxMax.x < instance.worldBoundsMin.x || boxMin.x > instance.worldBoundsMax.x ||
            boxMax.y < instance.worldBoundsMin.y || boxMin.y > instance.worldBoundsMax.y ||
            boxMax.z < instance.worldBoundsMin.z || boxMin.z > instance.worldBoundsMax.z) {
            continue;
        }
        auto it = loadedModels.find(instance.modelId);
        if (it == loadedModels.end()) continue;
        const ModelData& model = it->second;

        glm::vec3 lo(std::numeric_limits<float>::max()), hi(std::numeric_limits<float>::lowest());
        for (int c = 0; c < 8; ++c) {
            const glm::vec3 corner((c & 1) ? boxMax.x : boxMin.x, (c & 2) ? boxMax.y : boxMin.y,
                                   (c & 4) ? boxMax.z : boxMin.z);
            const glm::vec3 local(instance.invModelMatrix * glm::vec4(corner, 1.0f));
            lo = glm::min(lo, local);
            hi = glm::max(hi, local);
        }
        for (size_t gi = 0; gi < model.groups.size(); ++gi) {
            if (gi < instance.worldGroupBounds.size()) {
                const auto& [gMin, gMax] = instance.worldGroupBounds[gi];
                if (boxMax.x < gMin.x || boxMin.x > gMax.x || boxMax.y < gMin.y ||
                    boxMin.y > gMax.y || boxMax.z < gMin.z || boxMin.z > gMax.z) {
                    continue;
                }
            }
            const auto& group = model.groups[gi];
            // The client passes over a group flagged 0x80 (its +0x30), as the
            // floor walk does (kFloorGroupSkip).
            if (group.groupFlags & 0x80u) continue;
            const auto& verts = group.collisionVertices;
            const auto& indices = group.collisionIndices;
            group.getTrianglesInRange(lo.x, lo.y, hi.x, hi.y, tl_triScratch);
            for (uint32_t triStart : tl_triScratch) {
                if (triStart + 2 >= indices.size()) continue;
                const uint32_t tri = triStart / 3;
                // The camera's mask 0x82, as raycastBoundingBoxes.
                if (tri < group.triMopyFlags.size() && (group.triMopyFlags[tri] & 0x02) != 0) continue;
                if (tri < group.triNormals.size()) {
                    const glm::vec3& n = group.triNormals[tri];
                    if (glm::dot(n, n) < 0.5f) continue;  // degenerate
                }
                const glm::vec3& a = verts[indices[triStart]];
                const glm::vec3& b = verts[indices[triStart + 1]];
                const glm::vec3& c = verts[indices[triStart + 2]];
                if (std::max({a.z, b.z, c.z}) < lo.z || std::min({a.z, b.z, c.z}) > hi.z) continue;
                out.emplace_back(instance.modelMatrix * glm::vec4(a, 1.0f));
                out.emplace_back(instance.modelMatrix * glm::vec4(b, 1.0f));
                out.emplace_back(instance.modelMatrix * glm::vec4(c, 1.0f));
            }
        }
    }
}

std::string WMORenderer::describeRay(const glm::vec3& origin, const glm::vec3& direction, float maxDistance) const {
    struct Hit { float dist; uint32_t wmoId, group, mopy, mat; std::string tex; float align; };
    std::vector<Hit> hits;
    const glm::vec3 rayEnd = origin + direction * maxDistance;
    std::vector<size_t> cands;
    gatherCandidates(glm::min(origin, rayEnd) - glm::vec3(1.0f), glm::max(origin, rayEnd) + glm::vec3(1.0f), cands);
    for (size_t idx : cands) {
        const auto& instance = instances[idx];
        if (instance.hidden) continue;
        auto it = loadedModels.find(instance.modelId);
        if (it == loadedModels.end()) continue;
        const ModelData& model = it->second;
        const glm::vec3 lo(instance.invModelMatrix * glm::vec4(origin, 1.0f));
        const glm::vec3 le(instance.invModelMatrix * glm::vec4(rayEnd, 1.0f));
        const float llen = glm::length(le - lo);
        if (llen < 1e-5f) continue;
        const glm::vec3 ld = (le - lo) / llen;
        for (const auto& group : model.groups) {
            const auto& verts = group.collisionVertices;
            const auto& indices = group.collisionIndices;
            for (size_t ts = 0; ts + 2 < indices.size(); ts += 3) {
                const glm::vec3& v0 = verts[indices[ts]];
                const glm::vec3& v1 = verts[indices[ts + 1]];
                const glm::vec3& v2 = verts[indices[ts + 2]];
                float t = rayTriangleIntersect(lo, ld, v0, v1, v2);
                if (t <= 0.0f) t = rayTriangleIntersect(lo, ld, v0, v2, v1);
                if (t <= 0.0f || t > llen) continue;
                const size_t tri = ts / 3;
                Hit h;
                h.dist = t * maxDistance / llen;
                h.wmoId = model.wmoId;
                h.group = group.groupIndex;
                h.mopy = tri < group.triMopyFlags.size() ? group.triMopyFlags[tri] : 0xffff;
                h.mat = tri < group.triMaterials.size() ? group.triMaterials[tri] : 0xffff;
                if (h.mat < model.materialTextureIndices.size()) {
                    const uint32_t ti = model.materialTextureIndices[h.mat];
                    if (ti < model.textureNames.size()) h.tex = model.textureNames[ti];
                }
                const glm::vec3 n = tri < group.triNormals.size() ? group.triNormals[tri] : glm::vec3(0.0f);
                h.align = glm::dot(n, ld);
                hits.push_back(std::move(h));
            }
        }
    }
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.dist < b.dist; });
    std::ostringstream s;
    for (size_t i = 0; i < hits.size() && i < 6; ++i) {
        if (i) s << " | ";
        s << hits[i].dist << ":" << hits[i].wmoId << "/" << hits[i].group << "/0x" << std::hex << hits[i].mopy
          << std::dec << "/m" << hits[i].mat << "/" << hits[i].tex << "/a" << hits[i].align;
    }
    return hits.empty() ? std::string("-") : s.str();
}

std::string WMORenderer::describeQuad(const glm::vec3& qa, const glm::vec3& qb, const glm::vec3& qc,
                                      const glm::vec3& qd) const {
    const glm::vec3 lo = glm::min(glm::min(qa, qb), glm::min(qc, qd)) - glm::vec3(0.05f);
    const glm::vec3 hi = glm::max(glm::max(qa, qb), glm::max(qc, qd)) + glm::vec3(0.05f);
    std::vector<size_t> cands;
    gatherCandidates(lo, hi, cands);
    // A segment against a triangle, both sides.
    const auto crosses = [](const glm::vec3& p, const glm::vec3& q, const glm::vec3& a, const glm::vec3& b,
                            const glm::vec3& c) {
        const glm::vec3 d = q - p;
        const float len = glm::length(d);
        if (len < 1e-6f) return false;
        float t = rayTriangleIntersect(p, d / len, a, b, c);
        if (t <= 0.0f) t = rayTriangleIntersect(p, d / len, a, c, b);
        return t > 0.0f && t <= len;
    };
    std::ostringstream s;
    int n = 0;
    for (size_t idx : cands) {
        const auto& instance = instances[idx];
        if (instance.hidden) continue;
        auto it = loadedModels.find(instance.modelId);
        if (it == loadedModels.end()) continue;
        const ModelData& model = it->second;
        for (const auto& group : model.groups) {
            const auto& verts = group.collisionVertices;
            const auto& indices = group.collisionIndices;
            for (size_t ts = 0; ts + 2 < indices.size(); ts += 3) {
                const glm::vec3 a(instance.modelMatrix * glm::vec4(verts[indices[ts]], 1.0f));
                const glm::vec3 b(instance.modelMatrix * glm::vec4(verts[indices[ts + 1]], 1.0f));
                const glm::vec3 c(instance.modelMatrix * glm::vec4(verts[indices[ts + 2]], 1.0f));
                if (glm::max(glm::max(a, b), c).x < lo.x || glm::min(glm::min(a, b), c).x > hi.x ||
                    glm::max(glm::max(a, b), c).y < lo.y || glm::min(glm::min(a, b), c).y > hi.y ||
                    glm::max(glm::max(a, b), c).z < lo.z || glm::min(glm::min(a, b), c).z > hi.z) {
                    continue;
                }
                const bool hit = crosses(qa, qb, a, b, c) || crosses(qb, qc, a, b, c) || crosses(qc, qd, a, b, c) ||
                                 crosses(qd, qa, a, b, c) || crosses(qa, qc, a, b, c) || crosses(qb, qd, a, b, c) ||
                                 crosses(a, b, qa, qb, qc) || crosses(b, c, qa, qb, qc) || crosses(c, a, qa, qb, qc) ||
                                 crosses(a, b, qa, qc, qd) || crosses(b, c, qa, qc, qd) || crosses(c, a, qa, qc, qd);
                if (!hit) continue;
                const size_t tri = ts / 3;
                const uint32_t mopy = tri < group.triMopyFlags.size() ? group.triMopyFlags[tri] : 0xffff;
                const uint32_t mat = tri < group.triMaterials.size() ? group.triMaterials[tri] : 0xffff;
                std::string tex;
                if (mat < model.materialTextureIndices.size()) {
                    const uint32_t ti = model.materialTextureIndices[mat];
                    if (ti < model.textureNames.size()) tex = model.textureNames[ti];
                }
                if (n++ < 8) {
                    s << (n > 1 ? " | " : "") << model.wmoId << "/" << group.groupIndex << "/0x" << std::hex << mopy
                      << std::dec << "/gf0x" << std::hex << group.groupFlags << std::dec << "/" << tex << " (" << a.x
                      << "," << a.y << "," << a.z << ")(" << b.x << "," << b.y << "," << b.z << ")(" << c.x << ","
                      << c.y << "," << c.z << ")";
                }
            }
        }
    }
    if (n == 0) return "-";
    return std::to_string(n) + ": " + s.str();
}

// Occlusion queries stubbed out in Vulkan (were disabled by default anyway)

void WMORenderer::recreatePipelines() {
    if (!vkCtx_) return;
    VkDevice device = vkCtx_->getDevice();

    // Destroy old main-pass pipelines (NOT shadow, NOT pipeline layout)
    destroy(device, opaquePipeline_);
    destroy(device, transparentPipeline_);
    destroy(device, wireframePipeline_);
    destroy(device, gbufferOpaquePipeline_);
    destroy(device, gbufferWireframePipeline_);
    destroy(device, opaqueCulledPipeline_);
    destroy(device, transparentCulledPipeline_);
    destroy(device, gbufferOpaqueCulledPipeline_);

    // --- Load shaders ---
    VkShaderModule vertShader, fragShader;
    if (!vertShader.loadFromFile(device, "assets/shaders/wmo.vert.spv") ||
        !fragShader.loadFromFile(device, "assets/shaders/wmo.frag.spv")) {
        core::Logger::getInstance().error("WMORenderer::recreatePipelines: failed to load shaders");
        return;
    }

    buildMainPassPipelines(device, vertShader, fragShader);

    vertShader.destroy();
    fragShader.destroy();

    core::Logger::getInstance().info("WMORenderer: pipelines recreated");
}

void WMORenderer::collectGrassClearings(float minX, float minY, float maxX, float maxY,
                                        std::vector<pipeline::GrassClearingSource>& out) const {
    // How far past a wall the clearing runs, and how far past that the grass
    // takes to stand back up. A building presses harder on its surroundings
    // than a cart does, so these are wider than the M2 numbers.
    constexpr float kClearing = 1.5f;
    constexpr float kEase = 9.0f;
    const float reach = kClearing + kEase;

    for (const auto& inst : instances) {
        if (inst.worldBoundsMax.x + reach < minX || inst.worldBoundsMin.x - reach > maxX ||
            inst.worldBoundsMax.y + reach < minY || inst.worldBoundsMin.y - reach > maxY) {
            continue;
        }
        // Per-group boxes where they exist; the outer bounds only as the
        // fallback. The outer box of a large WMO swallows its courtyards and
        // half its village, and that is where grass belongs.
        if (!inst.worldGroupBounds.empty()) {
            for (const auto& [mn, mx] : inst.worldGroupBounds) {
                if (mx.x + reach < minX || mn.x - reach > maxX ||
                    mx.y + reach < minY || mn.y - reach > maxY) {
                    continue;
                }
                out.push_back({mn.x, mn.y, mx.x, mx.y, kClearing, kEase});
            }
        } else {
            out.push_back({inst.worldBoundsMin.x, inst.worldBoundsMin.y,
                           inst.worldBoundsMax.x, inst.worldBoundsMax.y, kClearing, kEase});
        }
    }
}

} // namespace rendering
} // namespace wowee

namespace wowee {
namespace rendering {

void WMORenderer::gatherGlows(ModelData& modelData) {
    modelData.glows.clear();
    modelData.bakedGlows.clear();
    modelData.windowGlows.clear();
    for (const auto& group : modelData.groups) {
        if (group.allUntextured || group.neverReached || group.farShell || group.collisionVertices.empty()) continue;
        // An interior group's glow is in its baked colours already: its
        // lights only cast their shadows there (PointLight::baked), as an
        // interior doodad's do. Nothing is left out for being inside.
        const bool interior = (group.groupFlags & pipeline::wmo_doodad_light::kOutsideGroupFlags) == 0;
        rt_lights::GlowBuilder glows;
        rt_lights::GlowBuilder windows;
        for (const auto& batch : group.batches) {
            const uint32_t mat = batch.materialId;
            const uint32_t blend = mat < modelData.materialBlendModes.size() ? modelData.materialBlendModes[mat] : 0;
            const bool unlit = mat < modelData.materialFlags.size() && (modelData.materialFlags[mat] & 0x01u) != 0;
            const uint32_t sidn = mat < modelData.materialSidn.size() ? modelData.materialSidn[mat] : 0u;
            glm::vec3 texel(1.0f);
            float coverage = 1.0f;
            if (mat < modelData.materialTextureIndices.size()) {
                const uint32_t ti = modelData.materialTextureIndices[mat];
                if (ti < modelData.textures.size() && modelData.textures[ti]) {
                    texel = modelData.textures[ti]->averageColor();
                    coverage = modelData.textures[ti]->alphaCoverage();
                }
            }
            // A window (MOMT 0x10) glows by its sidnColor times the light's
            // window level - at night, not at noon (collectRtLights scales it,
            // wmo_sidn.hpp). Any other batch by its material alone
            // (rt_lights::batchGlowColor): an added one, or an unlit one
            // bright enough to read as a source - a lit sign, a glowing trim.
            std::optional<glm::vec3> color;
            if (sidn != 0) {
                const glm::vec3 sidnColor(((sidn >> 16) & 0xff) / 255.0f, ((sidn >> 8) & 0xff) / 255.0f,
                                          (sidn & 0xff) / 255.0f);
                color = sidnColor * texel;
            } else {
                // MOMT's blend 3 is the add; 4 and up modulate.
                const uint16_t asM2 = blend == 3 ? 3 : (blend >= 4 ? 5 : static_cast<uint16_t>(blend));
                color = rt_lights::batchGlowColor(asM2, unlit, false, 1.0f, texel, coverage, glm::vec3(1.0f));
            }
            if (!color) continue;
            rt_lights::GlowBuilder& into = sidn != 0 ? windows : glows;
            const uint32_t end = std::min<uint32_t>(batch.startIndex + batch.indexCount,
                                                    static_cast<uint32_t>(group.collisionIndices.size()));
            for (uint32_t i = batch.startIndex; i + 2 < end; i += 3) {
                const uint16_t a = group.collisionIndices[i], b = group.collisionIndices[i + 1],
                               c = group.collisionIndices[i + 2];
                if (a >= group.collisionVertices.size() || b >= group.collisionVertices.size() ||
                    c >= group.collisionVertices.size()) {
                    continue;
                }
                // Wound so its face normal is the side it shows (its vertex
                // normals'), which the light stands off toward (glowStandOff).
                const glm::vec3& pa = group.collisionVertices[a];
                const glm::vec3& pb = group.collisionVertices[b];
                const glm::vec3& pc = group.collisionVertices[c];
                glm::vec3 shown(0.0f);
                if (a < group.collisionNormals.size() && b < group.collisionNormals.size() &&
                    c < group.collisionNormals.size()) {
                    shown = group.collisionNormals[a] + group.collisionNormals[b] + group.collisionNormals[c];
                }
                if (glm::dot(glm::cross(pb - pa, pc - pa), shown) < 0.0f) {
                    into.addTriangle(pa, pc, pb, *color, 0, false);
                } else {
                    into.addTriangle(pa, pb, pc, *color, 0, false);
                }
            }
        }
        for (const auto& patch : glows.finish()) {
            // Where the building carries a light of its own (MOLT) beside the
            // glow, that light is the glow's: a second would light it twice.
            bool lit = false;
            for (const auto& l : modelData.lights) {
                if (l.type == 0 && glm::length(l.position - patch.centre) < 3.0f + std::sqrt(patch.area)) {
                    lit = true;
                    break;
                }
            }
            if (lit) continue;
            (interior ? modelData.bakedGlows : modelData.glows).push_back(patch);
        }
        for (auto patch : windows.finish()) {
            // An interior group's window is shadows only, as its other glows.
            if (interior) patch.animatedBatch = 1u;
            modelData.windowGlows.push_back(patch);
        }
    }
}

void WMORenderer::onRtActive(bool on) {
    if (!rtScene_) return;
    if (!on) {
        std::vector<uint32_t> ids;
        for (const auto& [id, mesh] : rtModelMeshes_) ids.push_back(id);
        for (uint32_t id : ids) releaseRtModel(id);
        for (auto& [id, rec] : rtInstances_) rtScene_->removeInstance(rec.rtId);
        rtInstances_.clear();
        return;
    }
    for (const auto& [id, model] : loadedModels) registerRtModel(id, model);
}

void WMORenderer::registerRtModel(uint32_t modelId, const ModelData& model) {
    // Only while tracing; switched on, every loaded model is registered then.
    if (!rtScene_ || !rtScene_->isActive() || rtModelMeshes_.count(modelId)) return;
    RtScene::MeshSource src;
    // Its floors and walls divide one space from another: a point light they
    // stop gives nothing beyond them (RtScene::kRayStructure).
    src.flags = RtScene::kMeshBuilding;
    for (const auto& group : model.groups) {
        // Groups the renderer never draws would cast shadows the player cannot
        // see the source of.
        if (group.allUntextured || group.neverReached || group.farShell || (group.groupFlags & 0x4000000u)) continue;
        if (group.collisionVertices.empty()) continue;
        const uint32_t base = static_cast<uint32_t>(src.positions.size());
        src.positions.insert(src.positions.end(), group.collisionVertices.begin(),
                             group.collisionVertices.end());
        // Faces for the probes' inside test; a group without its normals
        // gets zero ones, which give its triangles no front.
        if (group.collisionNormals.size() == group.collisionVertices.size()) {
            src.normals.insert(src.normals.end(), group.collisionNormals.begin(),
                               group.collisionNormals.end());
        } else {
            src.normals.resize(src.positions.size(), glm::vec3(0.0f));
        }
        if (group.collisionUVs.size() == group.collisionVertices.size()) {
            src.uvs.insert(src.uvs.end(), group.collisionUVs.begin(), group.collisionUVs.end());
        } else {
            src.uvs.resize(src.positions.size(), glm::vec2(0.0f));
        }
        std::optional<pipeline::RoofColumns> openAirRoom;
        if (pipeline::isOpenAirRoom(group.groupFlags))
            openAirRoom.emplace(group.collisionVertices, group.collisionIndices);
        for (const auto& batch : group.batches) {
            const uint32_t mat = batch.materialId;
            const uint32_t blend = mat < model.materialBlendModes.size() ? model.materialBlendModes[mat] : 0;
            if (blend >= 2) continue;  // blended: glass, light cards, water sheets
            glm::vec3 albedo(0.5f);
            float opacity = 1.0f;
            uint32_t mask = RtScene::kInvalid;
            uint32_t detail = RtScene::kInvalid;
            if (mat < model.materialTextureIndices.size()) {
                const uint32_t ti = model.materialTextureIndices[mat];
                if (ti < model.textures.size() && model.textures[ti]) {
                    albedo = model.textures[ti]->averageColor();
                    if (model.textures[ti]->rtDetail()) detail = rtScene_->addDetail(*model.textures[ti]->rtDetail());
                    if (blend == 1) {
                        // An alpha key - a railing, a lattice, ivy: cut out as
                        // it is drawn.
                        opacity = model.textures[ti]->alphaCoverage();
                        if (opacity < 1.0f && model.textures[ti]->alphaMask()) {
                            mask = rtScene_->addAlphaMask(*model.textures[ti]->alphaMask());
                        }
                    }
                }
            }
            const float surface = packRtSurface(albedo, opacity);
            // MOMT 0x4: unculled, two-sided - no front to be behind.
            const uint32_t matFlags = mat < model.materialFlags.size() ? model.materialFlags[mat] : 0;
            const uint8_t oneSided = (matFlags & 0x4u) ? 0 : 1;
            const uint32_t end = std::min<uint32_t>(batch.startIndex + batch.indexCount,
                                                    static_cast<uint32_t>(group.collisionIndices.size()));
            // A room's painted light goes with its faces: nothing traced
            // holds it - most of a room's colour is no lamp's - and without
            // it the probes found a closed room black, and a unit in it,
            // which the tracing lights by the probes, with it.
            namespace wl = pipeline::wmo_doodad_light;
            const wl::GroupDraw draw{ .unified = (model.mohdFlags & 0x2u) != 0,
                                      .vertexColors = (group.groupFlags & 0x4u) != 0,
                                      .groupFlags = group.groupFlags };
            const wl::BatchKind kind = batch.transition ? wl::BatchKind::Transition
                                     : batch.interior ? wl::BatchKind::Interior
                                     : wl::BatchKind::Exterior;
            const bool painted = group.collisionColors.size() == group.collisionVertices.size();
            for (uint32_t i = batch.startIndex; i + 2 < end; i += 3) {
                uint32_t room = 0;
                if (painted) {
                    std::array<glm::vec3, 3> mocv;
                    for (uint32_t k = 0; k < 3; ++k) {
                        mocv[k] = glm::vec3(group.collisionColors[group.collisionIndices[i + k]]);
                    }
                    if (const auto c = wl::roomLight(draw, kind, matFlags, mocv, model.mohdFlags,
                                                     glm::vec4(model.wmoAmbientColor, 1.0f))) {
                        room = packRtRoomLight(static_cast<uint32_t>(c->r), static_cast<uint32_t>(c->g),
                                               static_cast<uint32_t>(c->b));
                    }
                }
                if (room == 0 && openAirRoom) {
                    const uint32_t i0 = group.collisionIndices[i], i1 = group.collisionIndices[i + 1],
                                   i2 = group.collisionIndices[i + 2];
                    const glm::vec3 normal = group.collisionNormals.size() == group.collisionVertices.size()
                                                 ? group.collisionNormals[i0]
                                                 : glm::vec3(0.0f);
                    if (openAirRoom->inside(group.collisionVertices[i0], group.collisionVertices[i1],
                                            group.collisionVertices[i2], normal))
                        room = kRtFaceOpenAir;
                }
                src.roomLight.push_back(room);
                src.indices.push_back(base + group.collisionIndices[i]);
                src.indices.push_back(base + group.collisionIndices[i + 1]);
                src.indices.push_back(base + group.collisionIndices[i + 2]);
                src.surfaces.push_back(surface);
                src.oneSided.push_back(oneSided);
                src.masks.push_back(mask);
                src.details.push_back(detail);
            }
        }
    }
    const RtScene::MeshId mesh = rtScene_->addMesh(std::move(src));
    if (mesh != RtScene::kInvalid) rtModelMeshes_[modelId] = mesh;
}

void WMORenderer::releaseRtModel(uint32_t modelId) {
    if (!rtScene_) return;
    for (auto it = rtInstances_.begin(); it != rtInstances_.end();) {
        if (it->second.modelId == modelId) {
            rtScene_->removeInstance(it->second.rtId);
            it = rtInstances_.erase(it);
        } else {
            ++it;
        }
    }
    auto mesh = rtModelMeshes_.find(modelId);
    if (mesh == rtModelMeshes_.end()) return;
    rtScene_->removeMesh(mesh->second);
    rtModelMeshes_.erase(mesh);
}

void WMORenderer::syncRtScene() {
    if (!rtScene_ || !rtScene_->isActive()) return;
    const uint64_t gen = ++rtSyncGeneration_;
    for (const auto& inst : instances) {
        if (inst.hidden) continue;
        auto mesh = rtModelMeshes_.find(inst.modelId);
        if (mesh == rtModelMeshes_.end()) continue;
        auto rec = rtInstances_.find(inst.id);
        // As it is drawn: a ship riding the waves (setInstanceVisualDelta).
        const glm::mat4 drawn = inst.drawMatrix();
        if (rec == rtInstances_.end()) {
            // A ship or a lift moves every frame: the dynamic top level's,
            // so the static one is not rebuilt for it.
            const uint32_t rtId = inst.isTransport ? rtScene_->addDynamicInstance(mesh->second, drawn)
                                                   : rtScene_->addInstance(mesh->second, drawn);
            if (rtId != RtScene::kInvalid) {
                rtInstances_.emplace(inst.id, RtInstanceRecord{rtId, inst.modelId, drawn, gen});
            }
            continue;
        }
        if (rec->second.matrix != drawn) {
            if (RtScene::isDynamic(rec->second.rtId)) {
                rtScene_->setInstanceTransform(rec->second.rtId, drawn);
            } else {
                // Moved without being a transport; from now on it is one.
                const uint32_t rtId = rtScene_->addDynamicInstance(mesh->second, drawn);
                if (rtId != RtScene::kInvalid) {
                    rtScene_->removeInstance(rec->second.rtId);
                    rec->second.rtId = rtId;
                } else {
                    rtScene_->setInstanceTransform(rec->second.rtId, drawn);
                }
            }
            rec->second.matrix = drawn;
        }
        rec->second.seen = gen;
    }
    for (auto it = rtInstances_.begin(); it != rtInstances_.end();) {
        if (it->second.seen != gen) {
            rtScene_->removeInstance(it->second.rtId);
            it = rtInstances_.erase(it);
        } else {
            ++it;
        }
    }
}

std::optional<rt_light_storey::Storey> WMORenderer::lightStorey(const glm::vec3& world) const {
    std::optional<rt_light_storey::Storey> out;
    std::vector<rt_light_storey::GroupMesh> meshes;
    for (const auto& inst : instances) {
        if (inst.hidden) continue;
        if (glm::any(glm::lessThan(world, inst.worldBoundsMin)) ||
            glm::any(glm::greaterThan(world, inst.worldBoundsMax))) {
            continue;
        }
        auto model = loadedModels.find(inst.modelId);
        if (model == loadedModels.end()) continue;
        meshes.clear();
        for (const auto& group : model->second.groups) {
            if (group.collisionVertices.empty()) continue;
            rt_light_storey::GroupMesh mesh;
            mesh.vertices = &group.collisionVertices;
            mesh.indices = &group.collisionIndices;
            // The box from the vertices (createGroupResources).
            mesh.hasBounds = true;
            mesh.boundsMin = group.boundingBoxMin;
            mesh.boundsMax = group.boundingBoxMax;
            meshes.push_back(mesh);
        }
        const glm::vec3 local = glm::vec3(inst.invModelMatrix * glm::vec4(world, 1.0f));
        const auto storey = rt_light_storey::storeyAt(local, meshes);
        if (!storey) continue;
        const auto worldZ = [&](float z) {
            return (inst.modelMatrix * glm::vec4(local.x, local.y, z, 1.0f)).z;
        };
        rt_light_storey::Storey s{worldZ(storey->floorZ), std::isfinite(storey->ceilingZ)
                                                              ? worldZ(storey->ceilingZ)
                                                              : std::numeric_limits<float>::infinity()};
        if (!out) {
            out = s;
        } else {
            out->floorZ = std::max(out->floorZ, s.floorZ);
            out->ceilingZ = std::min(out->ceilingZ, s.ceilingZ);
        }
    }
    return out;
}

void WMORenderer::collectRtLights(const glm::vec3& eye, float range,
                                  std::vector<rt_lights::PointLight>& out) const {
    for (const auto& inst : instances) {
        if (inst.hidden) continue;
        // Nearest point of the instance's box: a city is one instance and
        // the camera is usually inside it.
        const glm::vec3 nearest = glm::clamp(eye, inst.worldBoundsMin, inst.worldBoundsMax);
        if (glm::dot(nearest - eye, nearest - eye) > range * range) continue;
        auto model = loadedModels.find(inst.modelId);
        if (model == loadedModels.end()) continue;
        for (const auto& light : model->second.lights) {
            auto l = rt_lights::placeWmoLight(light.position, glm::vec3(light.color), light.intensity,
                                              light.attenuationStart, light.attenuationEnd, light.type,
                                              inst.modelMatrix);
            if (l) out.push_back(*l);
        }
        const float scale2 = glm::dot(glm::vec3(inst.modelMatrix[0]), glm::vec3(inst.modelMatrix[0]));
        auto place = [&](const rt_lights::GlowPatch& patch, const glm::vec3& color, bool baked) {
            const glm::vec3 position = glm::vec3(inst.modelMatrix * glm::vec4(rt_lights::glowStandOff(patch), 1.0f));
            const float scale = std::sqrt(scale2);
            if (glm::length(position - eye) - rt_lights::kGlowMaxReach * std::sqrt(std::max(scale, 1.0f)) > range) return;
            rt_lights::PointLight l =
                rt_lights::glowLight(position, color, patch.area * scale2, rt_lights::Source::Emissive, scale);
            l.baked = baked;
            out.push_back(l);
        };
        for (const auto& patch : model->second.glows) place(patch, patch.color, false);
        for (const auto& patch : model->second.bakedGlows) place(patch, patch.color, true);
        // The windows by the light's window level (wmo_sidn.hpp): dark by day.
        if (rtWindowLevel_ > 0.0f) {
            for (const auto& patch : model->second.windowGlows) {
                place(patch, patch.color * rtWindowLevel_, patch.animatedBatch == 1u);
            }
        }
    }
}

} // namespace rendering
} // namespace wowee

namespace wowee {
namespace rendering {

void WMORenderer::memoryReport(std::vector<MemoryEntry>& out) const {
    VmaAllocator alloc = vkCtx_ ? vkCtx_->getAllocator() : VK_NULL_HANDLE;
    uint64_t gpu = 0, collision = 0, other = 0, ubo = 0;
    size_t groups = 0, ubos = 0;
    for (const auto& [id, m] : loadedModels) {
        (void)id;
        groups += m.groups.size();
        other += vectorBytes(m.groups) + vectorBytes(m.lights) + vectorBytes(m.glows) +
                 vectorBytes(m.bakedGlows) + vectorBytes(m.windowGlows) + vectorBytes(m.doodadTemplates) +
                 vectorBytes(m.textures) + vectorBytes(m.textureNames) + vectorBytes(m.portals) +
                 vectorBytes(m.portalVertices) + vectorBytes(m.portalRefs) + vectorBytes(m.fogs);
        for (const auto& g : m.groups) {
            gpu += allocationBytes(alloc, g.vertexAlloc) + allocationBytes(alloc, g.indexAlloc);
            other += vectorBytes(g.batches) + vectorBytes(g.mergedBatches);
            for (const auto& mb : g.mergedBatches) {
                if (mb.materialUBOAlloc) {
                    ubo += allocationBytes(alloc, mb.materialUBOAlloc);
                    ++ubos;
                }
            }
            collision += vectorBytes(g.collisionVertices) + vectorBytes(g.collisionNormals) +
                         vectorBytes(g.collisionUVs) + vectorBytes(g.collisionIndices) +
                         vectorBytes(g.collisionColors) + vectorBytes(g.triBounds) +
                         vectorBytes(g.triNormals) + vectorBytes(g.triMopyFlags) +
                         vectorBytes(g.triMaterials) + vectorBytes(g.triVisited) +
                         g.cellFloorTriangles.bytes() + g.cellWallTriangles.bytes();
        }
    }
    uint64_t inst = vectorBytes(instances);
    for (const auto& i : instances) inst += vectorBytes(i.worldGroupBounds) + vectorBytes(i.doodads);
    char name[192];
    std::snprintf(name, sizeof(name), "Building models (%zu, %zu groups): geometry", loadedModels.size(), groups);
    out.push_back({name, gpu, 0});
    std::snprintf(name, sizeof(name), "Building material buffers (%zu, host-visible)", ubos);
    out.push_back({name, ubo, 0});
    out.push_back({"Building models: collision", 0, collision});
    out.push_back({"Building models: batches and the rest", 0, other});
    std::snprintf(name, sizeof(name), "Building instances (%zu)", instances.size());
    out.push_back({name, 0, inst});
    std::snprintf(name, sizeof(name), "Building textures (%zu)", textureCache.size());
    out.push_back({name, static_cast<uint64_t>(textureCacheBytes_), 0});
}

}  // namespace rendering
}  // namespace wowee
