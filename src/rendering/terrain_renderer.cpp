#include "rendering/terrain_vertex.hpp"
#include "rendering/depth_convention.hpp"
#include "rendering/shadow_params.hpp"
#include "rendering/terrain_renderer.hpp"
#include "rendering/model_memory.hpp"
#include <cctype>
#include <cstdio>
#include "rendering/rt_scene.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_texture.hpp"
#include "rendering/vk_buffer.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/vk_utils.hpp"
#include "rendering/vk_frame_data.hpp"
#include "rendering/frustum.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/blp_loader.hpp"
#include "pipeline/wdl_loader.hpp"
#include "core/logger.hpp"
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <unordered_set>
#include <limits>
#include <cstring>

namespace wowee {
namespace rendering {

// Matches set 1 binding 7 in terrain.frag.glsl
struct TerrainParamsUBO {
    int32_t layerCount;
    int32_t hasLayer1;
    int32_t hasLayer2;
    int32_t hasLayer3;
    int32_t layerFlags[4];  // ivec4: MCLY flags of layers 0..3
    int32_t weightedLayers; // MPHD 0x4: Terrain1's weighted variants
    int32_t envLayer;       // layer 0 from the env cube at the reflection
    int32_t pad[2];
};

TerrainRenderer::TerrainRenderer() = default;

TerrainRenderer::~TerrainRenderer() {
    shutdown();
}

/// Builds the fill pipeline and its wireframe derivative from a loaded shader
/// pair.
///
/// initialize() and recreatePipelines() both need exactly these two in exactly
/// these states, and each described both for itself. Answers whether the fill
/// pipeline built; the wireframe is a debug view, so its absence is a warning
/// rather than a failure. Destroying the shader modules is left to the caller,
/// which loaded them.
bool TerrainRenderer::buildMainPassPipelines(VkDevice device,
                                             wowee::rendering::VkShaderModule& vertShader,
                                             wowee::rendering::VkShaderModule& fragShader) {
    VkVertexInputBindingDescription vertexBinding{};
    vertexBinding = perVertexBinding(sizeof(TerrainGpuVertex));
    const std::vector<VkVertexInputAttributeDescription> vertexAttribs =
        toVkAttributes(kTerrainVertexAttributes);

    // --- Build fill pipeline (base for derivatives - shared state optimization) ---
    // Each one twice where the device has the ray traced lighting's G-buffer
    // pass: for the scene pass, and for that pass (gbuffer).
    VkRenderPass mainPass = vkCtx->getImGuiRenderPass();
    VkRenderPass gbufferPass = vkCtx->getGbufferRenderPass();
    const auto build = [&](VkPolygonMode mode, bool gbuffer, VkPipelineCreateFlags flags, VkPipeline base) {
        PipelineBuilder b;
        b.setShaders(vertShader.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                     fragShader.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
            .setVertexInput({ vertexBinding }, vertexAttribs)
            .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
            .setRasterization(mode, VK_CULL_MODE_NONE)
            .setDepthTest(true, true, depth::kNearerOrEqual)
            .setColorBlendAttachment(PipelineBuilder::blendDisabled())
            .setMultisample(vkCtx->getMsaaSamples())
            .setLayout(pipelineLayout)
            .setRenderPass(gbuffer ? gbufferPass : mainPass)
            .setDynamicStates(viewportAndScissorDynamic())
            .setFlags(flags)
            .setBasePipeline(base);
        if (gbuffer) b.setGbufferOutputs();
        return b.build(device, vkCtx->getPipelineCache());
    };

    pipeline = build(VK_POLYGON_MODE_FILL, false, VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT, VK_NULL_HANDLE);
    if (!pipeline) {
        LOG_ERROR("TerrainRenderer: failed to create fill pipeline");
        return false;
    }
    if (gbufferPass) gbufferPipeline_ = build(VK_POLYGON_MODE_FILL, true, 0, VK_NULL_HANDLE);

    // --- Build wireframe pipeline (derivative of fill) ---
    // VK_POLYGON_MODE_LINE needs fillModeNonSolid, which plenty of mobile GPUs
    // do not have. Asking anyway is a validation error and a null pipeline;
    // drawing falls back to the filled one either way.
    if (!vkCtx->isWireframeSupported()) {
        LOG_WARNING("TerrainRenderer: wireframe views need fillModeNonSolid, "
                    "which this device does not support");
        return true;
    }

    wireframePipeline = build(VK_POLYGON_MODE_LINE, false, VK_PIPELINE_CREATE_DERIVATIVE_BIT, pipeline);
    if (gbufferPass) gbufferWireframe_ = build(VK_POLYGON_MODE_LINE, true, 0, VK_NULL_HANDLE);

    if (!wireframePipeline) {
        LOG_WARNING("TerrainRenderer: wireframe pipeline not available");
    }

    return true;
}

bool TerrainRenderer::initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout,
                                  pipeline::AssetManager* assets) {
    vkCtx = ctx;
    assetManager = assets;

    if (!vkCtx || !assetManager) {
        LOG_ERROR("TerrainRenderer: null context or asset manager");
        return false;
    }

    LOG_INFO("Initializing terrain renderer (Vulkan)");
    VkDevice device = vkCtx->getDevice();

    // --- Create material descriptor set layout (set 1) ---
    // bindings 0-6: combined image samplers (base + 3 layer, then the packed
    // alpha maps and baked shadow at 4; 5 and 6 are no longer read)
    // binding 7: uniform buffer (TerrainParams)
    // binding 8: combined image sampler (was the baked shadow, now in 4's alpha)
    // binding 9: samplerCube (layer 0 of an env chunk)
    std::vector<VkDescriptorSetLayoutBinding> materialBindings(10);
    for (uint32_t i = 0; i < 7; i++) {
        materialBindings[i] = {};
        materialBindings[i].binding = i;
        materialBindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        materialBindings[i].descriptorCount = 1;
        materialBindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    materialBindings[7] = {};
    materialBindings[7].binding = 7;
    materialBindings[7].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    materialBindings[7].descriptorCount = 1;
    materialBindings[7].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    materialBindings[8] = {};
    materialBindings[8].binding = 8;
    materialBindings[8].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    materialBindings[8].descriptorCount = 1;
    materialBindings[8].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    materialBindings[9] = materialBindings[8];
    materialBindings[9].binding = 9;

    materialSetLayout = createDescriptorSetLayout(device, materialBindings);
    if (!materialSetLayout) {
        LOG_ERROR("TerrainRenderer: failed to create material set layout");
        return false;
    }

    // --- Create descriptor pool ---
    VkDescriptorPoolSize poolSizes[] = {
        { .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = MAX_MATERIAL_SETS * 9 },
        { .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = MAX_MATERIAL_SETS },
    };

    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets = MAX_MATERIAL_SETS;
    poolInfo.poolSizeCount = 2;
    poolInfo.pPoolSizes = poolSizes;

    if (vkCreateDescriptorPool(device, &poolInfo, nullptr, &materialDescPool) != VK_SUCCESS) {
        LOG_ERROR("TerrainRenderer: failed to create descriptor pool");
        return false;
    }

    // --- Create pipeline layout ---
    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    pushRange.offset = 0;
    pushRange.size = sizeof(GPUPushConstants);

    std::vector<VkDescriptorSetLayout> setLayouts = { perFrameLayout, materialSetLayout };
    pipelineLayout = createPipelineLayout(device, setLayouts, { pushRange });
    if (!pipelineLayout) {
        LOG_ERROR("TerrainRenderer: failed to create pipeline layout");
        return false;
    }

    // --- Load shaders ---
    VkShaderModule vertShader, fragShader;
    if (!vertShader.loadFromFile(device, "assets/shaders/terrain.vert.spv")) {
        LOG_ERROR("TerrainRenderer: failed to load vertex shader");
        return false;
    }
    if (!fragShader.loadFromFile(device, "assets/shaders/terrain.frag.spv")) {
        LOG_ERROR("TerrainRenderer: failed to load fragment shader");
        return false;
    }

    // --- Vertex input ---
    if (!buildMainPassPipelines(device, vertShader, fragShader)) {
        vertShader.destroy();
        fragShader.destroy();
        return false;
    }

    vertShader.destroy();
    fragShader.destroy();

    // --- Create fallback textures ---
    whiteTexture = std::make_unique<VkTexture>();
    uint8_t whitePixel[4] = {255, 255, 255, 255};
    whiteTexture->upload(*vkCtx, whitePixel, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, false);
    whiteTexture->createSampler(device, VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                                 VK_SAMPLER_ADDRESS_MODE_REPEAT);

    opaqueAlphaTexture = std::make_unique<VkTexture>();
    uint8_t opaqueAlpha = 255;
    opaqueAlphaTexture->upload(*vkCtx, &opaqueAlpha, 1, 1, VK_FORMAT_R8_UNORM, false);
    opaqueAlphaTexture->createSampler(device, VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                                       VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    {
        // The env layer's cube, and a blank one for chunks without.
        VkSamplerCreateInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        si.magFilter = VK_FILTER_LINEAR;
        si.minFilter = VK_FILTER_LINEAR;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkCreateSampler(device, &si, nullptr, &cubeSampler_) != VK_SUCCESS) return false;
        if (!uploadCubeTexture(*vkCtx, whitePixel, 1, 1, blankCube_)) return false;
    }
    textureCacheBudgetBytes_ =
        envSizeMBOrDefault("WOWEE_TERRAIN_TEX_CACHE_MB", 4096) * 1024ull * 1024ull;
    LOG_INFO("Terrain texture cache budget: ", textureCacheBudgetBytes_ / (1024 * 1024), " MB");

    // Allocate mega vertex/index buffers and indirect draw buffer.
    // All terrain chunks share these buffers, eliminating per-chunk VB/IB rebinds.
    {
        VmaAllocator allocator = vkCtx->getAllocator();

        // Mega vertex buffer, in device memory: each chunk's vertices are
        // copied in through a staging buffer in the frame's upload batch
        // (uploadChunk). Host-visible device memory (the BAR heap, a few
        // hundred MB at most) held all 88 MB of it, read by every draw, and
        // went over that heap's budget (/mem heap 2).
        VkBufferCreateInfo vbCI{};
        vbCI.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        vbCI.size = static_cast<VkDeviceSize>(MEGA_VB_MAX_VERTS) * sizeof(TerrainGpuVertex);
        vbCI.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo vbAllocCI{};
        vbAllocCI.usage = VMA_MEMORY_USAGE_GPU_ONLY;
        if (vmaCreateBuffer(allocator, &vbCI, &vbAllocCI,
                &megaVB_, &megaVBAlloc_, nullptr) != VK_SUCCESS) {
            megaVB_ = VK_NULL_HANDLE;
            megaVBAlloc_ = VK_NULL_HANDLE;
            LOG_WARNING("TerrainRenderer: mega VB allocation failed, per-chunk fallback");
        }

        // Mega index buffer, the same way.
        VkBufferCreateInfo ibCI{};
        ibCI.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        ibCI.size = static_cast<VkDeviceSize>(MEGA_IB_MAX_INDICES) * sizeof(uint16_t);
        ibCI.usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo ibAllocCI{};
        ibAllocCI.usage = VMA_MEMORY_USAGE_GPU_ONLY;
        if (vmaCreateBuffer(allocator, &ibCI, &ibAllocCI,
                &megaIB_, &megaIBAlloc_, nullptr) != VK_SUCCESS) {
            megaIB_ = VK_NULL_HANDLE;
            megaIBAlloc_ = VK_NULL_HANDLE;
            LOG_WARNING("TerrainRenderer: mega IB allocation failed, per-chunk fallback");
        }

        // The shadow pass's draw commands, one buffer per frame in flight,
        // room in each for every shadow cascade's.
        static_assert(kIndirectFrames == MAX_FRAMES_IN_FLIGHT,
                      "one indirect buffer per frame in flight");
        VkBufferCreateInfo indCI{};
        indCI.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        indCI.size = kIndirectCapacity * sizeof(VkDrawIndexedIndirectCommand);
        indCI.usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
        VmaAllocationCreateInfo indAllocCI{};
        indAllocCI.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        indAllocCI.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        for (uint32_t f = 0; f < kIndirectFrames; ++f) {
            VmaAllocationInfo indInfo{};
            if (createVmaBuffer(allocator, &indCI, &indAllocCI,
                    &indirectBuffer_[f], &indirectAlloc_[f], &indInfo) == VK_SUCCESS) {
                indirectMapped_[f] = indInfo.pMappedData;
            } else {
                LOG_WARNING("TerrainRenderer: indirect buffer allocation failed; "
                            "the shadow pass draws chunk by chunk");
            }
        }

        LOG_INFO("Terrain mega buffers: VB=", vbCI.size / (1024*1024), "MB IB=",
                 ibCI.size / (1024*1024), "MB indirect=",
                 indCI.size / 1024, "KB");
    }

    LOG_INFO("Terrain renderer initialized (Vulkan)");
    return true;
}

void TerrainRenderer::recreatePipelines() {
    if (!vkCtx) return;
    VkDevice device = vkCtx->getDevice();

    // Destroy old pipelines (keep layouts)
    destroy(device, pipeline);
    destroy(device, wireframePipeline);
    destroy(device, gbufferPipeline_);
    destroy(device, gbufferWireframe_);

    // Load shaders
    VkShaderModule vertShader, fragShader;
    if (!vertShader.loadFromFile(device, "assets/shaders/terrain.vert.spv")) {
        LOG_ERROR("TerrainRenderer::recreatePipelines: failed to load vertex shader");
        return;
    }
    if (!fragShader.loadFromFile(device, "assets/shaders/terrain.frag.spv")) {
        LOG_ERROR("TerrainRenderer::recreatePipelines: failed to load fragment shader");
        vertShader.destroy();
        return;
    }

    buildMainPassPipelines(device, vertShader, fragShader);

    vertShader.destroy();
    fragShader.destroy();
}

void TerrainRenderer::shutdown() {
    LOG_INFO("Shutting down terrain renderer");

    if (!vkCtx) return;
    VkDevice device = vkCtx->getDevice();
    VmaAllocator allocator = vkCtx->getAllocator();

    ::wowee::rendering::deviceWaitIdle(device);

    clear();
    // clear() defers chunk destruction, and no further frames will run to drain
    // the queue - so run it now, while the descriptor pools those lambdas free
    // sets from are still alive. Without this every resident chunk's vertex and
    // index buffers outlived the device: twenty thousand of each.
    vkCtx->flushDeferredCleanup();

    for (auto& [path, entry] : textureCache) {
        if (entry.texture) entry.texture->destroy(device, allocator);
    }
    textureCache.clear();
    blendTextureKeys_.clear();
    textureCacheBytes_ = 0;
    textureCacheCounter_ = 0;
    failedTextureCache_.clear();
    loggedTextureLoadFails_.clear();

    if (whiteTexture) { whiteTexture->destroy(device, allocator); whiteTexture.reset(); }
    if (opaqueAlphaTexture) { opaqueAlphaTexture->destroy(device, allocator); opaqueAlphaTexture.reset(); }
    if (greenTexture_) { greenTexture_->destroy(device, allocator); greenTexture_.reset(); }
    for (auto& [key, cube] : cubeCache_) destroyCubeTexture(*vkCtx, cube);
    cubeCache_.clear();
    destroyCubeTexture(*vkCtx, blankCube_);
    if (cubeSampler_) { vkDestroySampler(device, cubeSampler_, nullptr); cubeSampler_ = VK_NULL_HANDLE; }

    destroy(device, pipeline);
    destroy(device, wireframePipeline);
    destroy(device, gbufferPipeline_);
    destroy(device, gbufferWireframe_);
    destroy(device, pipelineLayout);
    destroy(device, materialDescPool);
    destroy(device, materialSetLayout);

    // Shadow pipeline cleanup
    destroy(device, shadowPipeline_);
    destroy(device, shadowPipelineLayout_);
    destroyShadowParamsSet(device, allocator, shadowParams_);

    // Destroy mega buffers and indirect draw buffer
    if (megaVB_) { vmaDestroyBuffer(allocator, megaVB_, megaVBAlloc_); megaVB_ = VK_NULL_HANDLE; megaVBAlloc_ = VK_NULL_HANDLE; }
    if (megaIB_) { vmaDestroyBuffer(allocator, megaIB_, megaIBAlloc_); megaIB_ = VK_NULL_HANDLE; megaIBAlloc_ = VK_NULL_HANDLE; }
    for (uint32_t f = 0; f < kIndirectFrames; ++f) {
        if (indirectBuffer_[f]) {
            vmaDestroyBuffer(allocator, indirectBuffer_[f], indirectAlloc_[f]);
            indirectBuffer_[f] = VK_NULL_HANDLE;
            indirectAlloc_[f] = VK_NULL_HANDLE;
            indirectMapped_[f] = nullptr;
        }
    }
    // A fresh slot list for the next buffers; frees still queued go to the old.
    megaSlots_ = std::make_shared<TerrainMegaSlots>(kMegaSlots);

    vkCtx = nullptr;
}

bool TerrainRenderer::loadTerrain(const pipeline::TerrainMesh& mesh,
                                   const std::vector<std::string>& texturePaths,
                                   int tileX, int tileY) {
    if (mesh.validChunkCount == 0) {
        LOG_WARNING("loadTerrain[", tileX, ",", tileY, "]: mesh has 0 valid chunks (", texturePaths.size(), " textures)");
        return false;
    }
    LOG_DEBUG("Loading terrain mesh: ", mesh.validChunkCount, " chunks");

    evictProtectFrom_ = textureCacheCounter_ + 1;
    vkCtx->beginUploadBatch();

    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 16; x++) {
            const auto& chunk = mesh.getChunk(x, y);
            if (!chunk.isValid()) continue;

            TerrainChunkGPU gpuChunk = uploadChunk(chunk);
            if (!gpuChunk.isValid()) {
                LOG_WARNING("Failed to upload chunk [", x, ",", y, "]");
                continue;
            }

            calculateBoundingSphere(gpuChunk, chunk);

            // Load textures for this chunk
            bindChunkTextures(gpuChunk, chunk, texturePaths, tileX, tileY, x, y);

            gpuChunk.tileX = tileX;
            gpuChunk.tileY = tileY;
            gpuChunk.chunkX = x;
            gpuChunk.chunkY = y;

            // Create per-chunk params UBO
            // A failed allocation here is pressure rather than corruption, but
            // this path has no way to come back for the chunk, so it skips it.
            if (!createChunkParamsUBO(gpuChunk)) {
                LOG_WARNING("Terrain chunk UBO allocation failed - skipping chunk");
                destroyChunkGPU(gpuChunk);
                continue;
            }

            gpuChunk.materialSet = allocateMaterialSet();
            if (!gpuChunk.materialSet) {
                destroyChunkGPU(gpuChunk);
                continue;
            }
            if (!writeMaterialDescriptors(gpuChunk.materialSet, gpuChunk)) {
                destroyChunkGPU(gpuChunk);
                continue;
            }

            registerRtChunk(gpuChunk, chunk);
            chunks.push_back(std::move(gpuChunk));
        }
    }

    megaCopiesVisible();
    vkCtx->endUploadBatch();

    LOG_DEBUG("Loaded ", chunks.size(), " terrain chunks to GPU");
    return !chunks.empty();
}

bool TerrainRenderer::loadTerrainIncremental(const pipeline::TerrainMesh& mesh,
                                              const std::vector<std::string>& texturePaths,
                                              int tileX, int tileY,
                                              int& chunkIndex, int maxChunksPerCall) {
    // Batch all GPU uploads (VBs, IBs, textures) into a single command buffer
    // submission with one fence wait, instead of one per buffer/texture.
    // Nothing this call is handed can be evicted under it: the chunk being
    // built is not in `chunks` yet, so the in-use scan cannot see its textures.
    evictProtectFrom_ = textureCacheCounter_ + 1;

    vkCtx->beginUploadBatch();

    int uploaded = 0;
    while (chunkIndex < 256 && uploaded < maxChunksPerCall) {
        int cy = chunkIndex / 16;
        int cx = chunkIndex % 16;
        chunkIndex++;

        const auto& chunk = mesh.getChunk(cx, cy);
        if (!chunk.isValid()) continue;

        TerrainChunkGPU gpuChunk = uploadChunk(chunk);
        if (!gpuChunk.isValid()) continue;

        calculateBoundingSphere(gpuChunk, chunk);

        bindChunkTextures(gpuChunk, chunk, texturePaths, tileX, tileY, cx, cy);

        gpuChunk.tileX = tileX;
        gpuChunk.tileY = tileY;
        gpuChunk.chunkX = cx;
        gpuChunk.chunkY = cy;

        if (!createChunkParamsUBO(gpuChunk)) {
            LOG_WARNING("Terrain[", tileX, ",", tileY, "] chunk UBO allocation failed"
                        " - retrying next frame");
            destroyChunkGPU(gpuChunk);
            chunkIndex--;
            break;
        }

        gpuChunk.materialSet = allocateMaterialSet();
        if (!gpuChunk.materialSet) {
            destroyChunkGPU(gpuChunk);
            // Give the chunk back rather than dropping it. Both failures above
            // are pressure, not corruption: the descriptor pool is shared by
            // every resident tile and its sets come back only through
            // deferAfterAllFrameFences, so a tile arriving while an unloaded
            // one is still in flight can find the pool momentarily full. A
            // dropped chunk was never retried - the tile counted as loaded
            // with a hole in it, and the hole stayed for the rest of the
            // session. Stepping the index back and leaving means the caller
            // sees "not finished" and comes back once the frees have landed.
            chunkIndex--;
            break;
        }
        if (!writeMaterialDescriptors(gpuChunk.materialSet, gpuChunk)) {
            // Not the retry above: that one is descriptor-pool pressure, which
            // passes. This is the fallback textures being unsampleable, which
            // does not, so the chunk is dropped rather than asked for again.
            destroyChunkGPU(gpuChunk);
            continue;
        }

        registerRtChunk(gpuChunk, chunk);
        chunks.push_back(std::move(gpuChunk));
        uploaded++;
    }

    megaCopiesVisible();
    vkCtx->endUploadBatch();

    return chunkIndex >= 256;
}

void TerrainRenderer::bindChunkTextures(TerrainChunkGPU& gpuChunk,
                                        const pipeline::ChunkMesh& chunk,
                                        const std::vector<std::string>& texturePaths,
                                        int tileX, int tileY, int chunkX, int chunkY) {
    if (chunk.layers.empty()) {
        gpuChunk.baseTexture = whiteTexture.get();
        return;
    }

    for (size_t i = 0; i < chunk.layers.size() && i < 4; ++i) gpuChunk.layerFlags[i] = chunk.layers[i].flags;
    gpuChunk.weightedLayers = chunk.weightedLayers;

    // With the 'specular' option the client loads each tileset texture as its
    // "_s.blp", the highlight's mask in its alpha (0x007d6980; a cube keeps
    // its own). A file that is not there is the loader's green stand-in.
    const auto layerTexture = [&](const std::string& path) -> VkTexture* {
        if (!specular_) return loadTexture(path);
        VkTexture* t = loadTexture(specularTexturePath(path));
        return t == whiteTexture.get() ? greenTexture() : t;
    };

    // An env chunk (0x007b9250 sets its flag 4 for a layer with MCLY 0x400)
    // draws layer 0 from a cube at the reflection; the texture is a cube when
    // it is a six-wide strip (0x004b95b0).
    bool envChunk = false;
    for (size_t i = 0; i < chunk.layers.size() && i < 4; ++i)
        if (chunk.layers[i].flags & 0x400u) envChunk = true;

    uint32_t baseTexId = chunk.layers[0].textureId;
    if (envChunk && baseTexId < texturePaths.size()) gpuChunk.envCube = loadCube(texturePaths[baseTexId]);
    if (baseTexId < texturePaths.size()) {
        gpuChunk.baseTexture = gpuChunk.envCube ? loadTexture(texturePaths[baseTexId])
                                                : layerTexture(texturePaths[baseTexId]);
    } else {
        LOG_WARNING("Terrain[", tileX, ",", tileY, "] chunk[", chunkX, ",", chunkY,
                    "] base textureId ", baseTexId, " >= texturePaths size ",
                    texturePaths.size(), " - white fallback");
        gpuChunk.baseTexture = whiteTexture.get();
    }

    // Layer 0 is the base, so the three blended layers are 1..3.
    for (size_t i = 1; i < chunk.layers.size() && i < 4; i++) {
        const auto& layer = chunk.layers[i];
        int li = static_cast<int>(i) - 1;

        VkTexture* layerTex = whiteTexture.get();
        if (layer.textureId < texturePaths.size()) {
            layerTex = layerTexture(texturePaths[layer.textureId]);
        } else {
            LOG_WARNING("Terrain[", tileX, ",", tileY, "] chunk[", chunkX, ",", chunkY,
                        "] layer[", i, "] textureId ", layer.textureId,
                        " >= texturePaths size ", texturePaths.size(),
                        " - white fallback");
        }
        gpuChunk.layerTextures[li] = layerTex;
        gpuChunk.layerCount = static_cast<int>(i);
    }

    // The three layers' alpha maps and the baked shadow (MCSH), each 64x64
    // over the chunk and read at the same coordinate, packed into the
    // channels of one texture: one fetch a pixel where there were four, and
    // the same values, filtered the same way. A layer with no alpha map
    // covers everything under it (255), and so does a channel no layer uses
    // - the shader reads only the layers the chunk has. No MCSH is fully lit.
    const std::vector<uint8_t>* channels[4] = {nullptr, nullptr, nullptr, nullptr};
    bool anyChannel = false;
    for (size_t i = 1; i < chunk.layers.size() && i < 4; ++i) {
        if (!chunk.layers[i].alphaData.empty()) { channels[i - 1] = &chunk.layers[i].alphaData; anyChannel = true; }
    }
    if (!chunk.shadowMap.empty()) { channels[3] = &chunk.shadowMap; anyChannel = true; }
    gpuChunk.alphaTextures[0] = anyChannel ? createBlendTexture(channels) : nullptr;
    gpuChunk.alphaTextures[1] = gpuChunk.alphaTextures[2] = nullptr;
    gpuChunk.shadowTexture = nullptr;
}

bool TerrainRenderer::createChunkParamsUBO(TerrainChunkGPU& gpuChunk) {
    TerrainParamsUBO params{};
    params.layerCount = gpuChunk.layerCount;
    params.hasLayer1 = gpuChunk.layerCount >= 1 ? 1 : 0;
    params.hasLayer2 = gpuChunk.layerCount >= 2 ? 1 : 0;
    params.hasLayer3 = gpuChunk.layerCount >= 3 ? 1 : 0;
    for (int i = 0; i < 4; ++i) params.layerFlags[i] = static_cast<int32_t>(gpuChunk.layerFlags[i]);
    params.weightedLayers = gpuChunk.weightedLayers ? 1 : 0;
    params.envLayer = gpuChunk.envCube ? 1 : 0;

    VkBufferCreateInfo bufCI{};
    bufCI.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufCI.size = sizeof(TerrainParamsUBO);
    bufCI.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;

    VmaAllocationCreateInfo allocCI{};
    allocCI.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    allocCI.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;

    VmaAllocationInfo mapInfo{};
    // Check the return value - a null UBO handle would leave the GPU reading
    // from an invalid descriptor, crashing the driver under memory pressure
    // rather than losing one chunk.
    if (createVmaBuffer(vkCtx->getAllocator(), &bufCI, &allocCI,
                        &gpuChunk.paramsUBO, &gpuChunk.paramsAlloc, &mapInfo) != VK_SUCCESS) {
        return false;
    }
    if (mapInfo.pMappedData) {
        std::memcpy(mapInfo.pMappedData, &params, sizeof(params));
    }
    return true;
}

TerrainChunkGPU TerrainRenderer::uploadChunk(const pipeline::ChunkMesh& chunk) {
    TerrainChunkGPU gpuChunk;

    gpuChunk.worldX = chunk.worldX;
    gpuChunk.worldY = chunk.worldY;
    gpuChunk.worldZ = chunk.worldZ;
    gpuChunk.indexCount = static_cast<uint32_t>(chunk.indices.size());
    gpuChunk.vertexCount = static_cast<uint32_t>(chunk.vertices.size());

    uint32_t vertCount = static_cast<uint32_t>(chunk.vertices.size());
    uint32_t idxCount = static_cast<uint32_t>(chunk.indices.size());
    // The GPU's copy is packed (TerrainGpuVertex, 16-bit indices); see
    // terrain_vertex.hpp for what the vertex program makes again from it.
    // 16-bit indices reach 65536 vertices - a chunk has 145.
    if (vertCount > 65536u) {
        LOG_ERROR("Terrain chunk with ", vertCount, " vertices - more than 16-bit indices reach; not drawn");
        gpuChunk.indexCount = 0;
        gpuChunk.vertexCount = 0;
        return gpuChunk;
    }
    gpuVertexScratch_.resize(vertCount);
    for (uint32_t i = 0; i < vertCount; ++i) {
        gpuVertexScratch_[i] = packTerrainGpuVertex(chunk.vertices[i], i);
    }
    gpuIndexScratch_.resize(idxCount);
    for (uint32_t i = 0; i < idxCount; ++i) {
        gpuIndexScratch_[i] = static_cast<uint16_t>(chunk.indices[i]);
    }
    // Into a slot of the mega buffers, staged in the frame's upload batch so
    // the range is filled by the time a draw that names it runs. Only a chunk
    // with no slot (none free, a copy that could not be staged) gets buffers
    // of its own, which the draws then bind instead.
    if (megaVB_ && megaIB_ && vertCount > 0 && idxCount > 0 && vertCount <= kMegaSlotVerts &&
        idxCount <= kMegaSlotIndices) {
        const int32_t slot = takeMegaSlot();
        const uint32_t baseVertex = slot >= 0 ? static_cast<uint32_t>(slot) * kMegaSlotVerts : 0;
        const uint32_t firstIndex = slot >= 0 ? static_cast<uint32_t>(slot) * kMegaSlotIndices : 0;
        if (slot >= 0 &&
            uploadIntoBuffer(*vkCtx, gpuVertexScratch_.data(),
                             VkDeviceSize(vertCount) * sizeof(TerrainGpuVertex), megaVB_,
                             VkDeviceSize(baseVertex) * sizeof(TerrainGpuVertex)) &&
            uploadIntoBuffer(*vkCtx, gpuIndexScratch_.data(), VkDeviceSize(idxCount) * sizeof(uint16_t), megaIB_,
                             VkDeviceSize(firstIndex) * sizeof(uint16_t))) {
            gpuChunk.megaSlot = slot;
            gpuChunk.megaBaseVertex = static_cast<int32_t>(baseVertex);
            gpuChunk.megaFirstIndex = firstIndex;
            megaCopiesPending_ = true;
            return gpuChunk;
        }
        // Nothing was drawn from it: back at once.
        if (slot >= 0) giveMegaSlot(*megaSlots_, slot);
    }

    VkDeviceSize vbSize = VkDeviceSize(vertCount) * sizeof(TerrainGpuVertex);
    AllocatedBuffer vb = uploadBuffer(*vkCtx, gpuVertexScratch_.data(), vbSize,
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    gpuChunk.vertexBuffer = vb.buffer;
    gpuChunk.vertexAlloc = vb.allocation;

    VkDeviceSize ibSize = VkDeviceSize(idxCount) * sizeof(uint16_t);
    AllocatedBuffer ib = uploadBuffer(*vkCtx, gpuIndexScratch_.data(), ibSize,
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    gpuChunk.indexBuffer = ib.buffer;
    gpuChunk.indexAlloc = ib.allocation;

    return gpuChunk;
}

int32_t TerrainRenderer::takeMegaSlot() {
    bool refused = false;
    const int32_t slot = megaSlots_->take(&refused);
    if (refused) {
        // A slot on the free list still held: two live chunks would have
        // drawn from one slot. Skipped; said once, with the count in /mem.
        static bool said = false;
        if (!said) {
            said = true;
            LOG_ERROR("Terrain mega buffers: a slot on the free list was still held - skipped (double take)");
        }
        assert(!"terrain mega slot taken twice");
    }
    return slot;
}

void TerrainRenderer::giveMegaSlot(TerrainMegaSlots& slots, int32_t slot) {
    if (slot >= 0 && slots.give(static_cast<uint32_t>(slot))) return;
    // Given back twice (or never taken): refused, so it cannot reach two chunks.
    static bool said = false;
    if (!said) {
        said = true;
        LOG_ERROR("Terrain mega buffers: slot ", slot, " given back while not held - refused (double free)");
    }
    assert(!"terrain mega slot given back twice");
}

void TerrainRenderer::megaCopiesVisible() {
    if (!megaCopiesPending_ || !vkCtx) return;
    megaCopiesPending_ = false;
    // The copies into the mega buffers made available to the vertex input of
    // every later command on the queue - the frame's draws come after this
    // batch in submission order, which a barrier's second scope reaches.
    vkCtx->immediateSubmit([](VkCommandBuffer cmd) {
        VkMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, 1,
                             &barrier, 0, nullptr, 0, nullptr);
    });
}

bool TerrainRenderer::evictTexturesFor(size_t needBytes) {
    if (textureCacheBytes_ + needBytes <= textureCacheBudgetBytes_) return true;
    if (!vkCtx) return false;

    // What the live chunks are holding. These are raw pointers into the cache
    // and each chunk's material descriptor set names the image directly, so
    // freeing one out from under a chunk is a use-after-free on the GPU.
    std::unordered_set<const VkTexture*> inUse;
    inUse.reserve(chunks.size() * 4);
    for (const auto& c : chunks) {
        if (c.baseTexture) inUse.insert(c.baseTexture);
        for (VkTexture* t : c.layerTextures) if (t) inUse.insert(t);
        for (VkTexture* t : c.alphaTextures) if (t) inUse.insert(t);
        if (c.shadowTexture) inUse.insert(c.shadowTexture);
    }

    std::vector<std::pair<uint64_t, std::string>> candidates;
    candidates.reserve(textureCache.size());
    for (const auto& [key, entry] : textureCache) {
        if (entry.lastUse >= evictProtectFrom_) continue;
        if (inUse.count(entry.texture.get()) != 0) continue;
        candidates.emplace_back(entry.lastUse, key);
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    std::vector<VkTexture*> retired;
    size_t freedBytes = 0;
    for (const auto& [lastUse, key] : candidates) {
        if (textureCacheBytes_ + needBytes <= textureCacheBudgetBytes_) break;
        auto it = textureCache.find(key);
        if (it == textureCache.end()) continue;
        textureCacheBytes_ -= it->second.approxBytes;
        freedBytes += it->second.approxBytes;
        blendTextureKeys_.erase(it->second.texture.get());
        retired.push_back(it->second.texture.release());
        textureCache.erase(it);
    }

    if (!retired.empty()) {
        VkDevice device = vkCtx->getDevice();
        VmaAllocator allocator = vkCtx->getAllocator();
        vkCtx->deferAfterAllFrameFences([device, allocator, retired]() {
            for (VkTexture* tex : retired) {
                tex->destroy(device, allocator);
                delete tex;
            }
        });
        // The first one at warning, because until now this never happened: the
        // cache only grew, and the ground going white on a distant continent
        // was the first anyone heard of it. After that it is routine.
        static bool saidFirstEviction = false;
        if (!saidFirstEviction) {
            saidFirstEviction = true;
            LOG_WARNING("Terrain texture cache reached its ",
                        textureCacheBudgetBytes_ / (1024 * 1024),
                        " MB budget and is now evicting - freed ", retired.size(),
                        " textures, ", freedBytes / (1024 * 1024), " MB");
        }
        LOG_DEBUG("Terrain texture cache: evicted ", retired.size(), " textures (",
                  freedBytes / (1024 * 1024), " MB), now ",
                  textureCacheBytes_ / (1024 * 1024), " MB of ",
                  textureCacheBudgetBytes_ / (1024 * 1024), " MB");
    }

    return textureCacheBytes_ + needBytes <= textureCacheBudgetBytes_;
}

void TerrainRenderer::trimIdleTextures() {
    if (textureCache.empty() || !vkCtx) return;
    using Clock = std::chrono::steady_clock;
    constexpr auto kIdle = std::chrono::minutes(5);
    constexpr auto kWalkEvery = std::chrono::seconds(60);
    constexpr size_t kMaxPerTick = 8;
    constexpr size_t kMaxBytesPerTick = 16ull << 20;
    const auto now = Clock::now();
    // A tileset texture, no chunk's blend map (those go with their chunk),
    // and nothing handed to a chunk still being built.
    auto eligible = [&](const TextureCacheEntry& e) {
        return e.texture && e.workerFed && e.lastUse < evictProtectFrom_ &&
               blendTextureKeys_.count(e.texture.get()) == 0 && now - e.lastUsedAt >= kIdle;
    };

    if (idleTrimCandidates_.empty()) {
        if (idleTrimWalkAt_ != Clock::time_point{} && now - idleTrimWalkAt_ < kWalkEvery) return;
        idleTrimWalkAt_ = now;
        bool due = false;
        for (const auto& [key, entry] : textureCache) {
            if (eligible(entry)) {
                due = true;
                break;
            }
        }
        if (!due) return;
        // What the live chunks hold (as evictTexturesFor).
        std::unordered_set<const VkTexture*> inUse;
        inUse.reserve(chunks.size() * 4);
        for (const auto& c : chunks) {
            if (c.baseTexture) inUse.insert(c.baseTexture);
            for (VkTexture* t : c.layerTextures) if (t) inUse.insert(t);
            for (VkTexture* t : c.alphaTextures) if (t) inUse.insert(t);
            if (c.shadowTexture) inUse.insert(c.shadowTexture);
        }
        std::vector<std::pair<Clock::time_point, std::string>> found;
        for (auto& [key, entry] : textureCache) {
            if (!entry.texture) continue;
            // Still named by a chunk counts as used: the five minutes start
            // when the last chunk naming it has gone.
            if (inUse.count(entry.texture.get()) != 0) {
                entry.lastUsedAt = now;
                continue;
            }
            if (eligible(entry)) found.emplace_back(entry.lastUsedAt, key);
        }
        std::sort(found.begin(), found.end(),
                  [](const auto& a, const auto& b) { return a.first > b.first; });
        idleTrimCandidates_.reserve(found.size());
        for (auto& [at, key] : found) idleTrimCandidates_.push_back(std::move(key));
        if (idleTrimCandidates_.empty()) return;
    }

    std::vector<VkTexture*> retired;
    size_t freed = 0;
    while (!idleTrimCandidates_.empty() && retired.size() < kMaxPerTick && freed < kMaxBytesPerTick) {
        const std::string key = std::move(idleTrimCandidates_.back());
        idleTrimCandidates_.pop_back();
        auto it = textureCache.find(key);
        // A chunk that took it since the walk did so through loadTexture,
        // which set lastUsedAt.
        if (it == textureCache.end() || !eligible(it->second)) continue;
        freed += it->second.approxBytes;
        textureCacheBytes_ -= std::min(textureCacheBytes_, it->second.approxBytes);
        idleTrimEvictedBytes_ += it->second.approxBytes;
        retired.push_back(it->second.texture.release());
        textureCache.erase(it);
        if (idleTrimmedKeys_.size() >= 65536) idleTrimmedKeys_.clear();
        idleTrimmedKeys_.insert(key);
    }
    if (retired.empty()) return;
    idleTrimEvicted_ += retired.size();
    VkDevice device = vkCtx->getDevice();
    VmaAllocator allocator = vkCtx->getAllocator();
    vkCtx->deferAfterAllFrameFences([device, allocator, retired]() {
        for (VkTexture* tex : retired) {
            tex->destroy(device, allocator);
            delete tex;
        }
    });
    LOG_DEBUG("Terrain texture trim: let go of ", retired.size(), " idle texture(s), ", freed >> 20, " MB; ",
              idleTrimCandidates_.size(), " more waiting");
}

VkTexture* TerrainRenderer::greenTexture() {
    if (!greenTexture_) {
        greenTexture_ = std::make_unique<VkTexture>();
        const uint8_t green[4] = {0x00, 0xff, 0x00, 0xff};
        if (!greenTexture_->upload(*vkCtx, green, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, false)) return whiteTexture.get();
        greenTexture_->createSampler(vkCtx->getDevice(), VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                                     VK_SAMPLER_ADDRESS_MODE_REPEAT);
    }
    return greenTexture_.get();
}

const CubeTexture* TerrainRenderer::loadCube(const std::string& path) {
    std::string key = path;
    std::replace(key.begin(), key.end(), '/', '\\');
    std::transform(key.begin(), key.end(), key.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (auto it = cubeCache_.find(key); it != cubeCache_.end()) return it->second.valid() ? &it->second : nullptr;
    CubeTexture& cube = cubeCache_[key];
    pipeline::BLPImage blp = assetManager->loadTexture(key, false);
    if (!blp.isValid() || !isCubeStrip(static_cast<uint32_t>(blp.width), static_cast<uint32_t>(blp.height)) ||
        blp.data.size() < static_cast<size_t>(blp.width) * blp.height * 4) {
        return nullptr;
    }
    if (!uploadCubeTexture(*vkCtx, blp.data.data(), static_cast<uint32_t>(blp.width),
                           static_cast<uint32_t>(blp.height), cube)) {
        return nullptr;
    }
    return &cube;
}

VkTexture* TerrainRenderer::loadTexture(const std::string& path) {
    auto normalizeKey = [](std::string key) {
        std::replace(key.begin(), key.end(), '/', '\\');
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return key;
    };
    std::string key = normalizeKey(path);

    auto it = textureCache.find(key);
    if (it != textureCache.end()) {
        it->second.lastUse = ++textureCacheCounter_;
        it->second.lastUsedAt = std::chrono::steady_clock::now();
        return it->second.texture.get();
    }
    // A read here is on the main thread: one the idle trim let go of must
    // never come back this way (the tile worker preloads what a tile names).
    if (!idleTrimmedKeys_.empty() && idleTrimmedKeys_.erase(key) != 0) {
        ++idleTrimMainThreadRereads_;
        LOG_WARNING("Terrain texture trim: ", path, " read again on the main thread after it was trimmed");
    }
    // Terrain tileset textures are sampled and never read back, so they go
    // up as blocks with the file's own mip levels.
    pipeline::BLPImage blp = assetManager->loadTexture(key, true);
    if (!blp.isValid()) {
        // Return white fallback but don't cache the failure - allow retry
        // on next tile load in case the asset becomes available.
        if (loggedTextureLoadFails_.insert(key).second) {
            LOG_WARNING("Failed to load texture: ", path);
        }
        return whiteTexture.get();
    }

    const size_t approxBytes = blp.approxUploadBytes();
    if (!evictTexturesFor(approxBytes)) {
        // Everything in the cache is under a live chunk, so there is nothing
        // to give back. White ground is what this looks like, and it used to
        // be permanent: the cache only ever grew, so the first tile to fill it
        // condemned every tile after it, and the complaint stopped after three
        // lines. Said once per texture now, because it is no longer a state
        // the client cannot leave.
        if (loggedTextureLoadFails_.insert("budget:" + key).second) {
            LOG_WARNING("Terrain texture cache full (", textureCacheBytes_ / (1024 * 1024),
                        " MB / ", textureCacheBudgetBytes_ / (1024 * 1024),
                        " MB) and nothing in it is evictable - white ground for: ", path);
        }
        return whiteTexture.get();
    }

    auto tex = std::make_unique<VkTexture>();
    if (!tex->uploadBLP(*vkCtx, blp)) {
        LOG_WARNING("Failed to upload texture to GPU: ", path);
        return whiteTexture.get();
    }
    tex->createSampler(vkCtx->getDevice(), VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                        VK_SAMPLER_ADDRESS_MODE_REPEAT);

    VkTexture* raw = tex.get();
    TextureCacheEntry e;
    e.texture = std::move(tex);
    e.approxBytes = approxBytes;
    e.lastUse = ++textureCacheCounter_;
    e.lastUsedAt = std::chrono::steady_clock::now();
    e.workerFed = false;  // read just now on the main thread
    textureCacheBytes_ += e.approxBytes;
    textureCache[key] = std::move(e);

    return raw;
}

void TerrainRenderer::uploadPreloadedTextures(
    const std::unordered_map<std::string, pipeline::BLPImage>& textures) {
    auto normalizeKey = [](std::string key) {
        std::replace(key.begin(), key.end(), '/', '\\');
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return key;
    };
    // Batch all texture uploads into a single command buffer submission
    evictProtectFrom_ = textureCacheCounter_ + 1;
    vkCtx->beginUploadBatch();

    for (const auto& [path, blp] : textures) {
        std::string key = normalizeKey(path);
        if (textureCache.find(key) != textureCache.end()) continue;
        if (!blp.isValid()) continue;

        // This path added to the cache without consulting the budget at all,
        // so the preload for one tile could carry it past the limit and the
        // next loadTexture would find no room.
        if (!evictTexturesFor(blp.approxUploadBytes())) continue;

        auto tex = std::make_unique<VkTexture>();
        if (!tex->uploadBLP(*vkCtx, blp)) continue;
        tex->createSampler(vkCtx->getDevice(), VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                            VK_SAMPLER_ADDRESS_MODE_REPEAT);

        TextureCacheEntry e;
        e.texture = std::move(tex);
        e.approxBytes = blp.approxUploadBytes();
        e.lastUse = ++textureCacheCounter_;
        e.lastUsedAt = std::chrono::steady_clock::now();
        textureCacheBytes_ += e.approxBytes;
        textureCache[key] = std::move(e);
        idleTrimmedKeys_.erase(key);
    }

    vkCtx->endUploadBatch();
}

VkTexture* TerrainRenderer::createBlendTexture(const std::vector<uint8_t>* const channels[4]) {
    // RGBA: layer 1, 2 and 3's alpha, then the baked shadow. A short map is
    // padded with 255, as each single-channel one was.
    constexpr size_t kTexels = 64 * 64;
    std::vector<uint8_t> packed(kTexels * 4, 255);
    for (int c = 0; c < 4; ++c) {
        if (!channels[c]) continue;
        const std::vector<uint8_t>& src = *channels[c];
        const size_t n = std::min(src.size(), kTexels);
        for (size_t t = 0; t < n; ++t) packed[t * 4 + static_cast<size_t>(c)] = src[t];
    }

    // Four bits a channel where that holds every value exactly (user memory
    // item (7)): a map without big alpha is 4-bit, widened by 17
    // (adt_alpha.cpp), the shadow is 0 or 255 and the padding 255 - all
    // n x 17, which UNORM4 reads back as n / 15, the same number. A big-alpha
    // map's eight bits keep RGBA8.
    //
    // Only where the device samples B4G4R4A4 with linear filtering: Metal has
    // a 4-bit format on Apple GPUs alone, and MoltenVK on an Intel or AMD Mac
    // hands it to Metal as an invalid pixel format, which aborts in
    // vkCreateImage. Those keep RGBA8.
    static VkPhysicalDevice checkedDevice = VK_NULL_HANDLE;
    static bool fourBitSupported = false;
    if (checkedDevice != vkCtx->getPhysicalDevice()) {
        checkedDevice = vkCtx->getPhysicalDevice();
        VkFormatProperties props{};
        vkGetPhysicalDeviceFormatProperties(checkedDevice, VK_FORMAT_B4G4R4A4_UNORM_PACK16, &props);
        constexpr VkFormatFeatureFlags kNeeded =
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        fourBitSupported = (props.optimalTilingFeatures & kNeeded) == kNeeded;
    }
    const bool fourBits = fourBitSupported &&
        std::all_of(packed.begin(), packed.end(), [](uint8_t v) { return v % 17 == 0; });
    std::vector<uint8_t> narrow;
    if (fourBits) {
        // B4G4R4A4_UNORM_PACK16: B in bits 12-15, G 8-11, R 4-7, A 0-3.
        narrow.resize(kTexels * 2);
        for (size_t t = 0; t < kTexels; ++t) {
            const uint16_t r = packed[t * 4] / 17, g = packed[t * 4 + 1] / 17;
            const uint16_t b = packed[t * 4 + 2] / 17, a = packed[t * 4 + 3] / 17;
            const uint16_t texel = static_cast<uint16_t>((b << 12) | (g << 8) | (r << 4) | a);
            narrow[t * 2] = static_cast<uint8_t>(texel & 0xFF);
            narrow[t * 2 + 1] = static_cast<uint8_t>(texel >> 8);
        }
    }
    const size_t bytes = fourBits ? kTexels * 2 : kTexels * 4;

    auto tex = std::make_unique<VkTexture>();
    if (!tex->upload(*vkCtx, fourBits ? narrow.data() : packed.data(), 64, 64,
                     fourBits ? VK_FORMAT_B4G4R4A4_UNORM_PACK16 : VK_FORMAT_R8G8B8A8_UNORM, false)) {
        return nullptr;
    }
    tex->createSampler(vkCtx->getDevice(), VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);

    VkTexture* raw = tex.get();
    // One per chunk layer, under a key nothing ever looks up again, so these
    // are dead the moment their chunk is unloaded - and nothing freed them.
    // ownedAlphaTextures was meant to, and was never filled. Eviction is what
    // collects them now, which is why they are counted against the budget
    // rather than added to it in silence.
    //
    // Not refused when the cache is full, unlike a tileset texture: 4KB is
    // never what filled it, and a chunk without its alpha map draws its top
    // layer over everything below.
    evictTexturesFor(bytes);
    static uint64_t alphaCounter = 0;
    std::string key = "__alpha_" + std::to_string(++alphaCounter);
    blendTextureKeys_[raw] = key;
    TextureCacheEntry e;
    e.texture = std::move(tex);
    e.approxBytes = bytes;
    e.lastUse = ++textureCacheCounter_;
    e.lastUsedAt = std::chrono::steady_clock::now();
    e.workerFed = false;  // the chunk's own; it goes with the chunk
    textureCacheBytes_ += e.approxBytes;
    textureCache[key] = std::move(e);

    return raw;
}

VkDescriptorSet TerrainRenderer::allocateMaterialSet() {
    VkDescriptorSetAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    allocInfo.descriptorPool = materialDescPool;
    allocInfo.descriptorSetCount = 1;
    allocInfo.pSetLayouts = &materialSetLayout;

    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(vkCtx->getDevice(), &allocInfo, &set) != VK_SUCCESS) {
        static uint64_t failCount = 0;
        ++failCount;
        if (failCount <= 8 || (failCount % 256) == 0) {
            LOG_WARNING("TerrainRenderer: failed to allocate material descriptor set (count=", failCount, ")");
        }
        return VK_NULL_HANDLE;
    }
    return set;
}

bool TerrainRenderer::writeMaterialDescriptors(VkDescriptorSet set, const TerrainChunkGPU& chunk) {
    VkTexture* white = whiteTexture.get();
    VkTexture* opaque = opaqueAlphaTexture.get();

    // Valid, not merely non-null. descriptorInfo() returns the texture's
    // handles as they are, so one whose upload or view creation failed writes
    // VK_NULL_HANDLE into a live descriptor and declares
    // SHADER_READ_ONLY_OPTIMAL over it. Sampling that is undefined behaviour
    // and reaches an NVIDIA driver as a graphics engine exception and a lost
    // device rather than as anything this client can catch. See #123.
    //
    // A chunk texture failing is ordinary - it is what the cache does under
    // memory pressure - and the 1x1 fallbacks are what that case is for.
    const auto sampleable = [](VkTexture* t) { return t && t->isValid(); };
    const auto pick = [&](VkTexture* wanted, VkTexture* fallback) {
        return sampleable(wanted) ? wanted : fallback;
    };
    if (!sampleable(white) || !sampleable(opaque)) {
        // The fallbacks themselves are gone, so there is nothing safe to write.
        // The caller drops the chunk: a hole in the ground costs a view of one
        // tile, and a null image view costs the device.
        static bool told = false;
        if (!told) {
            told = true;
            LOG_ERROR("TerrainRenderer: the 1x1 fallback textures are not "
                      "sampleable, so no chunk can be drawn");
        }
        return false;
    }

    VkDescriptorImageInfo imageInfos[8];
    imageInfos[0] = pick(chunk.baseTexture, white)->descriptorInfo();
    for (int i = 0; i < 3; i++) {
        imageInfos[1 + i] = pick(chunk.layerTextures[i], white)->descriptorInfo();
    }
    // Binding 4, the packed alpha maps and baked shadow (createBlendTexture):
    // where there is none, the 1x1 white - every layer opaque, fully lit.
    // Bindings 5, 6 and 8 are no longer read; they keep a valid image.
    imageInfos[4] = pick(chunk.alphaTextures[0], white)->descriptorInfo();
    imageInfos[5] = opaque->descriptorInfo();
    imageInfos[6] = opaque->descriptorInfo();
    imageInfos[7] = opaque->descriptorInfo();

    VkDescriptorBufferInfo bufInfo{};
    bufInfo.buffer = chunk.paramsUBO;
    bufInfo.offset = 0;
    bufInfo.range = sizeof(TerrainParamsUBO);

    // Binding 9: the env cube, or a blank one.
    const VkDescriptorImageInfo cubeInfo{
        .sampler = cubeSampler_,
        .imageView = (chunk.envCube && chunk.envCube->valid()) ? chunk.envCube->view : blankCube_.view,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};

    VkWriteDescriptorSet writes[10] = {};
    for (int i = 0; i < 7; i++) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = static_cast<uint32_t>(i);
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &imageInfos[i];
    }
    writes[8].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[8].dstSet = set;
    writes[8].dstBinding = 8;
    writes[8].descriptorCount = 1;
    writes[8].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[8].pImageInfo = &imageInfos[7];
    writes[7].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[7].dstSet = set;
    writes[7].dstBinding = 7;
    writes[7].descriptorCount = 1;
    writes[7].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[7].pBufferInfo = &bufInfo;

    writes[9].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[9].dstSet = set;
    writes[9].dstBinding = 9;
    writes[9].descriptorCount = 1;
    writes[9].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[9].pImageInfo = &cubeInfo;

    vkUpdateDescriptorSets(vkCtx->getDevice(), 10, writes, 0, nullptr);
    return true;
}

void TerrainRenderer::render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, const Camera& camera,
                             bool gbuffer) {
    if (chunks.empty() || !pipeline || (gbuffer && !gbufferPipeline_)) {
        static int emptyLog = 0;
        if (++emptyLog <= 3)
            LOG_WARNING("TerrainRenderer::render: chunks=", chunks.size(), " pipeline=", (pipeline != VK_NULL_HANDLE));
        return;
    }

    // One-time diagnostic: log chunk nearest to camera
    static bool loggedDiag = false;
    if (!loggedDiag && !chunks.empty()) {
        loggedDiag = true;
        glm::vec3 cam = camera.getPosition();
        // Find chunk nearest to camera
        const TerrainChunkGPU* nearest = nullptr;
        float nearestDist = std::numeric_limits<float>::max();
        for (const auto& ch : chunks) {
            float dx = ch.boundingSphereCenter.x - cam.x;
            float dy = ch.boundingSphereCenter.y - cam.y;
            float dz = ch.boundingSphereCenter.z - cam.z;
            float d = dx*dx + dy*dy + dz*dz;
            if (d < nearestDist) { nearestDist = d; nearest = &ch; }
        }
        if (nearest) {
            float d2d = std::sqrt((nearest->boundingSphereCenter.x-cam.x)*(nearest->boundingSphereCenter.x-cam.x) +
                                  (nearest->boundingSphereCenter.y-cam.y)*(nearest->boundingSphereCenter.y-cam.y));
            LOG_INFO("Terrain diag: chunks=", chunks.size(),
                     " cam=(", cam.x, ",", cam.y, ",", cam.z, ")",
                     " nearest_center=(", nearest->boundingSphereCenter.x, ",", nearest->boundingSphereCenter.y, ",", nearest->boundingSphereCenter.z, ")",
                     " dist2d=", d2d, " dist3d=", std::sqrt(nearestDist),
                     " radius=", nearest->boundingSphereRadius,
                     " matSet=", (nearest->materialSet != VK_NULL_HANDLE ? "ok" : "NULL"));
        }
    }

    VkPipeline activePipeline = (wireframe && wireframePipeline) ? wireframePipeline : pipeline;
    if (gbuffer) activePipeline = (wireframe && gbufferWireframe_) ? gbufferWireframe_ : gbufferPipeline_;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, activePipeline);

    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout,
                             0, 1, &perFrameSet, 0, nullptr);

    GPUPushConstants push{};
    push.model = glm::mat4(1.0f);
    vkCmdPushConstants(cmd, pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT,
                        0, sizeof(GPUPushConstants), &push);

    Frustum frustum;
    if (frustumCullingEnabled) {
        glm::mat4 viewProj = camera.getProjectionMatrix() * camera.getViewMatrix();
        frustum.extractFromMatrix(viewProj);
    }

    glm::vec3 camPos = camera.getPosition();

    renderedChunks = 0;
    culledChunks = 0;
    furthestDrawnSq_ = 0.0f;

    // Use mega VB + IB when available.
    // Bind mega buffers once, then use direct draws with base vertex/index offsets.
    const bool useMegaBuffers = (megaVB_ && megaIB_);
    bool megaBuffersBound = false;
    if (useMegaBuffers) {
        VkDeviceSize megaOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &megaVB_, &megaOffset);
        vkCmdBindIndexBuffer(cmd, megaIB_, 0, VK_INDEX_TYPE_UINT16);
        megaBuffersBound = true;
    }

    for (const auto& chunk : chunks) {
        if (!chunk.isValid() || !chunk.materialSet) continue;

        // The client's test: the chunk's box against a cube of the far clip
        // about the camera (0x00780860 builds it, 0x007b6110 tests each
        // chunk), not its centre's distance. What of it lies past the far
        // clip the vertex program clips at the far clip's depth, as the
        // client's far plane does (far_clip.glsli), so the ground reaches
        // as far as the buildings standing on it at every edge of the view.
        // Where the cube's side comes in front of the far clip (a diagonal
        // view, a wide one) the horizon stands in for what it leaves out
        // (pipeline::wdl::tileDraw), which counts on this very test.
        float dx = chunk.boundingSphereCenter.x - camPos.x;
        float dy = chunk.boundingSphereCenter.y - camPos.y;
        float distSq = dx * dx + dy * dy;
        if (!pipeline::wdl::groundChunkInReach(dx, dy, chunk.boundingSphereRadius, maxViewDistance_)) {
            culledChunks++;
            continue;
        }

        if (frustumCullingEnabled && !isChunkVisible(chunk, frustum)) {
            culledChunks++;
            continue;
        }

        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout,
                                 1, 1, &chunk.materialSet, 0, nullptr);

        if (useMegaBuffers && chunk.megaBaseVertex >= 0) {
            // Rebound if a fallback chunk bound its own buffers since. The mega
            // buffers are bound once before the loop, and a chunk without a
            // place in them binds its own - which stays bound for whatever comes
            // next. A chunk after that one then drew its mega offsets against a
            // single chunk's buffer: firstIndex 6,290,784 into 3,072 bytes,
            // which is what took the GPU down.
            if (!megaBuffersBound) {
                VkDeviceSize megaOffset = 0;
                vkCmdBindVertexBuffers(cmd, 0, 1, &megaVB_, &megaOffset);
                vkCmdBindIndexBuffer(cmd, megaIB_, 0, VK_INDEX_TYPE_UINT16);
                megaBuffersBound = true;
            }
            vkCmdDrawIndexed(cmd, chunk.indexCount, 1,
                             chunk.megaFirstIndex, chunk.megaBaseVertex, 0);
        } else {
            // Fallback: per-chunk VB/IB bind + direct draw
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &chunk.vertexBuffer, &offset);
            vkCmdBindIndexBuffer(cmd, chunk.indexBuffer, 0, VK_INDEX_TYPE_UINT16);
            vkCmdDrawIndexed(cmd, chunk.indexCount, 1, 0, 0, 0);
            megaBuffersBound = false;
        }
        renderedChunks++;
        if (distSq > furthestDrawnSq_) furthestDrawnSq_ = distSq;
    }

}

bool TerrainRenderer::initializeShadow(VkRenderPass shadowRenderPass) {
    if (!vkCtx || shadowRenderPass == VK_NULL_HANDLE) return false;
    if (shadowPipeline_ != VK_NULL_HANDLE) return true;  // already initialised
    VkDevice device = vkCtx->getDevice();
    VmaAllocator allocator = vkCtx->getAllocator();

    if (!createShadowParamsSet(device, allocator, sizeof(ShadowParamsUBO),
                               whiteTexture->getImageView(),
                               whiteTexture->getSampler(), "TerrainRenderer",
                               shadowParams_)) {
        return false;
    }

    // Pipeline layout: set 0 = shadowParams_.layout, push 128 bytes (lightSpaceMatrix + model)
    VkPushConstantRange pc{};
    // The fragment stage reads the alpha-test flags out of the same block.
    pc.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pc.offset = 0;
    pc.size = sizeof(ShadowPush);  // one combined matrix, plus the sway slot
    shadowPipelineLayout_ = createPipelineLayout(device, {shadowParams_.layout}, {pc});
    if (!shadowPipelineLayout_) {
        LOG_ERROR("TerrainRenderer: failed to create shadow pipeline layout");
        return false;
    }

    VkShaderModule vertShader, fragShader;
    if (!vertShader.loadFromFile(device, "assets/shaders/shadow.vert.spv")) {
        LOG_ERROR("TerrainRenderer: failed to load shadow vertex shader");
        return false;
    }
    if (!fragShader.loadFromFile(device, "assets/shaders/shadow.frag.spv")) {
        LOG_ERROR("TerrainRenderer: failed to load shadow fragment shader");
        vertShader.destroy();
        return false;
    }

    // The shadow shader is shared with the skinned renderers, so it declares
    // bone inputs terrain has none of; kTerrainShadowVertexAttributes says
    // where they point and why.
    const VkVertexInputBindingDescription vertBind =
        perVertexBinding(sizeof(TerrainGpuVertex));
    const std::vector<VkVertexInputAttributeDescription> vertAttrs =
        toVkAttributes(kTerrainShadowVertexAttributes);

    shadowPipeline_ = buildShadowPipeline(
        device, vkCtx->getPipelineCache(),
        vertShader.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
        noFragmentStage(),  // never alpha-tested: depth only
        vertBind, vertAttrs, shadowPipelineLayout_, shadowRenderPass,
        vkCtx->useDynamicRendering());

    vertShader.destroy();
    fragShader.destroy();

    if (!shadowPipeline_) {
        LOG_ERROR("TerrainRenderer: failed to create shadow pipeline");
        return false;
    }
    LOG_INFO("TerrainRenderer shadow pipeline initialized");
    return true;
}

void TerrainRenderer::beginShadowFrame(uint32_t /*frameIndex*/) {
    // How many chunks cast, said when it moves by a quarter: the count is the
    // cost of this pass, and the cull that decides it is not obvious. The
    // frame before's, every cascade together, so it is one frame's count
    // against another's rather than one cascade's against the next.
    const uint32_t drawn = shadowChunksThisFrame_;
    if (drawn > shadowChunksReported_ + shadowChunksReported_ / 4 + 16 ||
        drawn + shadowChunksReported_ / 4 + 16 < shadowChunksReported_) {
        LOG_WARNING("Terrain shadow pass: ", drawn, " chunk draws over the cascades, of ",
                    chunks.size(), " chunks");
        shadowChunksReported_ = drawn;
    }
    shadowChunksThisFrame_ = 0;
    // The frame slot's fence has been waited on, so its buffer is free again.
    indirectUsed_ = 0;
}

void TerrainRenderer::renderShadow(VkCommandBuffer cmd, const glm::mat4& lightSpaceMatrix,
                                    const glm::vec3& shadowCenter, float shadowRadius) {
    if (!shadowPipeline_ || !shadowParams_.set) return;
    if (chunks.empty()) return;

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipelineLayout_,
        0, 1, &shadowParams_.set, 0, nullptr);

    // Identity model matrix - terrain vertices are already in world space
    // Terrain is already in world space, so the model matrix it used to push
    // was the identity: the combined matrix is the light-space one.
    ShadowPush push{.lightSpaceModel = lightSpaceMatrix};
    vkCmdPushConstants(cmd, shadowPipelineLayout_,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,  // as the layout declares
                       0, sizeof(ShadowPush), &push);

    // Bind mega buffers once for shadow pass (same as opaque)
    const bool useMegaShadow = (megaVB_ && megaIB_);
    bool megaShadowBound = false;
    if (useMegaShadow) {
        VkDeviceSize megaOffset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &megaVB_, &megaOffset);
        vkCmdBindIndexBuffer(cmd, megaIB_, 0, VK_INDEX_TYPE_UINT16);
        megaShadowBound = true;
    }

    // Culled against the map's own footprint, not a sphere round the player.
    // The map is a box reaching hundreds of yards toward the sun, and a ridge
    // that far off in that direction is exactly what shades the ground and the
    // air round the player - the sphere left it out, so the sun lit the mist
    // straight through it. A chunk is kept if its centre lands on the map
    // across the light, at any depth along it; the orthographic scale of the
    // matrix is what turns the chunk's radius into the same units.
    //
    // Bounded in depth as well. Beyond the player, on the side away from the
    // sun, terrain shades nothing the camera is near - and left in, a low sun
    // turned the footprint into a strip the length of the loaded world, and
    // the shadow pass drew thousands of chunks a frame.
    const glm::vec4 centreLs = lightSpaceMatrix * glm::vec4(shadowCenter, 1.0f);
    const float scaleZ = glm::length(glm::vec3(lightSpaceMatrix[0][2], lightSpaceMatrix[1][2],
                                               lightSpaceMatrix[2][2]));
    const float scaleX = glm::length(glm::vec3(lightSpaceMatrix[0][0], lightSpaceMatrix[1][0],
                                               lightSpaceMatrix[2][0]));
    const float scaleY = glm::length(glm::vec3(lightSpaceMatrix[0][1], lightSpaceMatrix[1][1],
                                               lightSpaceMatrix[2][1]));

    // Every chunk in the mega buffers shares the pipeline, the buffers and the
    // one push constant, so nothing changes between their draws: they are
    // written into this frame's indirect buffer and issued as one draw after
    // the loop, where they used to be a draw call each - thousands of them
    // with the sun low. A chunk outside the mega buffers, or a device without
    // multi-draw, draws on its own as before.
    //
    // This cascade's draws go after the ones the cascades before it queued
    // this frame (beginShadowFrame starts the buffer over), which those
    // cascades' indirect draws still have to read.
    const uint32_t frame = vkCtx->getCurrentFrame();
    const uint32_t queueBase = std::min(indirectUsed_, kIndirectCapacity);
    const uint32_t queueRoom = std::min(MAX_INDIRECT_DRAWS, kIndirectCapacity - queueBase);
    auto* queuedDraws = (useMegaShadow && vkCtx->isMultiDrawIndirectSupported() &&
                         frame < kIndirectFrames && indirectMapped_[frame] && queueRoom > 0)
        ? static_cast<VkDrawIndexedIndirectCommand*>(indirectMapped_[frame]) + queueBase
        : nullptr;
    uint32_t queuedCount = 0;

    uint32_t shadowChunksDrawn = 0;
    for (const auto& chunk : chunks) {
        if (!chunk.isValid()) continue;

        const glm::vec4 ls = lightSpaceMatrix * glm::vec4(chunk.boundingSphereCenter, 1.0f);
        if (std::abs(ls.x) > 1.0f + chunk.boundingSphereRadius * scaleX ||
            std::abs(ls.y) > 1.0f + chunk.boundingSphereRadius * scaleY) {
            continue;
        }
        // Depth grows away from the light in either depth convention.
        if (ls.z > centreLs.z + (shadowRadius + chunk.boundingSphereRadius) * scaleZ) continue;
        ++shadowChunksDrawn;

        if (queuedDraws && chunk.megaBaseVertex >= 0 && queuedCount < queueRoom) {
            queuedDraws[queuedCount++] = VkDrawIndexedIndirectCommand{
                .indexCount = chunk.indexCount,
                .instanceCount = 1,
                .firstIndex = chunk.megaFirstIndex,
                .vertexOffset = chunk.megaBaseVertex,
                .firstInstance = 0};
            continue;
        }

        if (useMegaShadow && chunk.megaBaseVertex >= 0) {
            // Rebound after a fallback chunk, for the reason given in the main
            // pass above: the mega offsets are meaningless against the buffer a
            // single chunk left bound.
            if (!megaShadowBound) {
                VkDeviceSize megaOffset = 0;
                vkCmdBindVertexBuffers(cmd, 0, 1, &megaVB_, &megaOffset);
                vkCmdBindIndexBuffer(cmd, megaIB_, 0, VK_INDEX_TYPE_UINT16);
                megaShadowBound = true;
            }
            vkCmdDrawIndexed(cmd, chunk.indexCount, 1, chunk.megaFirstIndex, chunk.megaBaseVertex, 0);
        } else {
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &chunk.vertexBuffer, &offset);
            vkCmdBindIndexBuffer(cmd, chunk.indexBuffer, 0, VK_INDEX_TYPE_UINT16);
            vkCmdDrawIndexed(cmd, chunk.indexCount, 1, 0, 0, 0);
            megaShadowBound = false;
        }
    }

    if (queuedCount > 0) {
        constexpr VkDeviceSize stride = sizeof(VkDrawIndexedIndirectCommand);
        // A no-op on coherent memory, which CPU_TO_GPU nearly always is.
        vmaFlushAllocation(vkCtx->getAllocator(), indirectAlloc_[frame], queueBase * stride,
                           queuedCount * stride);
        indirectUsed_ = queueBase + queuedCount;
        // A fallback chunk above may have left its own buffers bound.
        if (!megaShadowBound) {
            VkDeviceSize megaOffset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &megaVB_, &megaOffset);
            vkCmdBindIndexBuffer(cmd, megaIB_, 0, VK_INDEX_TYPE_UINT16);
        }
        // In pieces no larger than the device takes in one call; with
        // multi-draw that is at least 2^16, so in practice this is one draw.
        const uint32_t perCall = std::max(vkCtx->getMaxDrawIndirectCount(), 1u);
        for (uint32_t first = 0; first < queuedCount; first += perCall) {
            vkCmdDrawIndexedIndirect(cmd, indirectBuffer_[frame], (queueBase + first) * stride,
                                     std::min(perCall, queuedCount - first),
                                     static_cast<uint32_t>(stride));
        }
    }
    shadowChunksThisFrame_ += shadowChunksDrawn;
}

void TerrainRenderer::removeTile(int tileX, int tileY) {
    // Destroyed in place, then compacted in one pass: erasing the 256 chunks of
    // a tile one at a time slid every later chunk down 256 times.
    auto onTile = [tileX, tileY](const TerrainChunkGPU& c) { return c.tileX == tileX && c.tileY == tileY; };
    for (auto& chunk : chunks) {
        if (onTile(chunk)) destroyChunkGPU(chunk);
    }
    const size_t before = chunks.size();
    chunks.erase(std::remove_if(chunks.begin(), chunks.end(), onTile), chunks.end());
    const size_t removed = before - chunks.size();
    if (removed > 0) {
        LOG_DEBUG("Removed ", removed, " terrain chunks for tile [", tileX, ",", tileY, "]");
    }
}

void TerrainRenderer::clear() {
    if (!vkCtx) return;

    for (auto& chunk : chunks) {
        destroyChunkGPU(chunk);
    }
    chunks.clear();
    renderedChunks = 0;
    // No chunk is holding anything now, so nothing needs protecting from the
    // next upload's point of view either.
    evictProtectFrom_ = 0;
}

void TerrainRenderer::onRtActive(bool on) {
    if (!rtScene_) return;
    for (auto& c : chunks) {
        if (!on) {
            if (c.rtMesh != RtScene::kInvalid) {
                rtScene_->removeInstance(c.rtInstance);
                rtScene_->removeMesh(c.rtMesh);
            }
            c.rtMesh = RtScene::kInvalid;
            c.rtInstance = RtScene::kInvalid;
            continue;
        }
        if (c.rtMesh != RtScene::kInvalid || c.chunkX < 0 || !rtChunkSource_) continue;
        // Made again for each chunk and let go of once registered: the
        // scene keeps its own copy.
        pipeline::ChunkMesh mesh;
        if (rtChunkSource_(c.tileX, c.tileY, c.chunkX, c.chunkY, mesh)) registerRtChunk(c, mesh);
    }
}

void TerrainRenderer::registerRtChunk(TerrainChunkGPU& gpuChunk, const pipeline::ChunkMesh& chunk) {
    // Only while tracing: switched on, every resident chunk is registered
    // then (onRtActive), from the tile's mesh, which is what this reads.
    if (!rtScene_ || !rtScene_->isActive()) return;
    RtScene::MeshSource src;
    src.positions.reserve(chunk.vertices.size());
    for (const auto& v : chunk.vertices) {
        src.positions.emplace_back(v.position[0], v.position[1], v.position[2]);
    }
    src.indices.assign(chunk.indices.begin(), chunk.indices.end());

    // One colour for the chunk: the base layer's, with each layer over it in
    // proportion to how much of the chunk its alpha map covers.
    glm::vec3 albedo = gpuChunk.baseTexture ? gpuChunk.baseTexture->averageColor() : glm::vec3(0.5f);
    for (int i = 0; i < 3 && i + 1 < static_cast<int>(chunk.layers.size()); ++i) {
        const VkTexture* tex = gpuChunk.layerTextures[i];
        const auto& alpha = chunk.layers[i + 1].alphaData;
        if (!tex || alpha.empty()) continue;
        uint64_t sum = 0;
        for (uint8_t a : alpha) sum += a;
        const float cover = static_cast<float>(sum) / (255.0f * static_cast<float>(alpha.size()));
        albedo = glm::mix(albedo, tex->averageColor(), cover);
    }
    src.surfaces.push_back(packRtSurface(albedo, 1.0f));
    src.flags = RtScene::kMeshTerrain;

    // The layers as a traced hit blends them (rt_trace_detail.glsli): each
    // layer's texture, its alpha map, and where the chunk lies - the one
    // colour above is what is left where a texture has no pyramid.
    {
        RtScene::TerrainLayers layers;
        auto detailOf = [this](const VkTexture* tex) {
            return tex && tex != whiteTexture.get() && tex->rtDetail() ? rtScene_->addDetail(*tex->rtDetail())
                                                                        : RtScene::kInvalid;
        };
        layers.details[0] = gpuChunk.envCube ? RtScene::kInvalid : detailOf(gpuChunk.baseTexture);
        for (int i = 0; i < 3; ++i) {
            if (i + 1 > gpuChunk.layerCount) break;
            layers.details[i + 1] = detailOf(gpuChunk.layerTextures[i]);
            layers.hasLayer[i] = true;
            if (size_t(i + 1) < chunk.layers.size() && !chunk.layers[size_t(i + 1)].alphaData.empty()) {
                layers.alpha[i] = &chunk.layers[size_t(i + 1)].alphaData;
            }
        }
        layers.weighted = gpuChunk.weightedLayers;
        layers.maxX = -1e30f;
        layers.maxY = -1e30f;
        for (const auto& p : src.positions) {
            layers.maxX = std::max(layers.maxX, p.x);
            layers.maxY = std::max(layers.maxY, p.y);
        }
        layers.size = (core::coords::TILE_SIZE / 16.0f);
        layers.texScale = pipeline::kTerrainTextureRepeatsPerChunk / (core::coords::TILE_SIZE / 16.0f);
        // The vertex colour terrain.frag multiplies the light by, at the
        // outer vertices: placed on the grid by where each one is.
        {
            layers.shading.assign(81, glm::vec3(1.0f));
            bool tinted = false;
            const float step = layers.size / 8.0f;
            for (const auto& v : chunk.vertices) {
                const float fu = (layers.maxY - v.position[1]) / step;
                const float fv = (layers.maxX - v.position[0]) / step;
                const int u = static_cast<int>(std::lround(fu));
                const int w = static_cast<int>(std::lround(fv));
                if (u < 0 || u > 8 || w < 0 || w > 8) continue;
                if (std::abs(fu - u) > 0.1f || std::abs(fv - w) > 0.1f) continue;  // an inner vertex
                const glm::vec3 c(v.shading[0], v.shading[1], v.shading[2]);
                layers.shading[size_t(w) * 9 + size_t(u)] = c;
                tinted = tinted || c != glm::vec3(1.0f);
            }
            if (!tinted) layers.shading.clear();  // none: the record says so
        }
        if (layers.details[0] != RtScene::kInvalid || gpuChunk.layerCount > 0) {
            src.terrainLayers = RtScene::terrainRecord(layers);
        }
    }

    gpuChunk.rtMesh = rtScene_->addMesh(std::move(src));
    // Terrain vertices are already in world space.
    gpuChunk.rtInstance = rtScene_->addInstance(gpuChunk.rtMesh, glm::mat4(1.0f));
}

void TerrainRenderer::destroyChunkGPU(TerrainChunkGPU& chunk) {
    if (!vkCtx) return;

    if (rtScene_ && chunk.rtMesh != RtScene::kInvalid) {
        rtScene_->removeInstance(chunk.rtInstance);
        rtScene_->removeMesh(chunk.rtMesh);
        chunk.rtInstance = chunk.rtMesh = RtScene::kInvalid;
    }

    VkDevice device = vkCtx->getDevice();
    VmaAllocator allocator = vkCtx->getAllocator();

    // These resources may still be referenced by in-flight command buffers from
    // previous frames. Defer actual destruction until this frame slot is safe.
    ::VkBuffer vertexBuffer = chunk.vertexBuffer;
    VmaAllocation vertexAlloc = chunk.vertexAlloc;
    ::VkBuffer indexBuffer = chunk.indexBuffer;
    VmaAllocation indexAlloc = chunk.indexAlloc;
    ::VkBuffer paramsUBO = chunk.paramsUBO;
    VmaAllocation paramsAlloc = chunk.paramsAlloc;
    VkDescriptorPool pool = materialDescPool;
    VkDescriptorSet materialSet = chunk.materialSet;

    // The chunk's blend texture is its own (createBlendTexture makes one per
    // chunk under a key nothing looks up), so it goes with the chunk. Left to
    // the eviction pass it stayed until the cache reached its 4 GB budget:
    // 16 KB a chunk, 256 chunks a tile, and every tile ever loaded - over a
    // few zone changes, gigabytes. With host image copy those images sit in
    // system memory, so it was the process's own memory that climbed.
    VkTexture* blend = nullptr;
    if (VkTexture* t = chunk.alphaTextures[0]) {
        if (auto k = blendTextureKeys_.find(t); k != blendTextureKeys_.end()) {
            if (auto it = textureCache.find(k->second); it != textureCache.end() && it->second.texture.get() == t) {
                textureCacheBytes_ -= it->second.approxBytes;
                blend = it->second.texture.release();
                textureCache.erase(it);
            }
            blendTextureKeys_.erase(k);
        }
    }

    // Its mega-buffer slot is free again once no frame in flight reads it.
    const int32_t megaSlot = chunk.megaSlot;
    std::shared_ptr<TerrainMegaSlots> megaSlots = megaSlot >= 0 ? megaSlots_ : nullptr;
    chunk.megaSlot = -1;
    chunk.megaBaseVertex = -1;
    chunk.vertexBuffer = VK_NULL_HANDLE;
    chunk.vertexAlloc = VK_NULL_HANDLE;
    chunk.indexBuffer = VK_NULL_HANDLE;
    chunk.indexAlloc = VK_NULL_HANDLE;
    chunk.paramsUBO = VK_NULL_HANDLE;
    chunk.paramsAlloc = VK_NULL_HANDLE;
    chunk.materialSet = VK_NULL_HANDLE;
    chunk.baseTexture = nullptr;
    for (VkTexture*& t : chunk.layerTextures) t = nullptr;
    for (VkTexture*& t : chunk.alphaTextures) t = nullptr;
    chunk.shadowTexture = nullptr;

    vkCtx->deferAfterAllFrameFences([device, allocator, vertexBuffer, vertexAlloc, indexBuffer, indexAlloc,
                                     paramsUBO, paramsAlloc, pool, materialSet, blend, megaSlot,
                                     megaSlots = std::move(megaSlots)]() {
        if (megaSlots) giveMegaSlot(*megaSlots, megaSlot);
        if (blend) {
            blend->destroy(device, allocator);
            delete blend;
        }
        if (vertexBuffer) {
            AllocatedBuffer ab{}; ab.buffer = vertexBuffer; ab.allocation = vertexAlloc;
            destroyBuffer(allocator, ab);
        }
        if (indexBuffer) {
            AllocatedBuffer ab{}; ab.buffer = indexBuffer; ab.allocation = indexAlloc;
            destroyBuffer(allocator, ab);
        }
        if (paramsUBO) {
            AllocatedBuffer ab{}; ab.buffer = paramsUBO; ab.allocation = paramsAlloc;
            destroyBuffer(allocator, ab);
        }
        if (materialSet && pool) {
            VkDescriptorSet set = materialSet;
            vkFreeDescriptorSets(device, pool, 1, &set);
        }
    });
}

int TerrainRenderer::getTriangleCount() const {
    int total = 0;
    for (const auto& chunk : chunks) {
        total += chunk.indexCount / 3;
    }
    return total;
}

bool TerrainRenderer::isChunkVisible(const TerrainChunkGPU& chunk, const Frustum& frustum) {
    return frustum.intersectsSphere(chunk.boundingSphereCenter, chunk.boundingSphereRadius);
}

void TerrainRenderer::calculateBoundingSphere(TerrainChunkGPU& gpuChunk,
                                                const pipeline::ChunkMesh& meshChunk) {
    if (meshChunk.vertices.empty()) {
        gpuChunk.boundingSphereRadius = 0.0f;
        gpuChunk.boundingSphereCenter = glm::vec3(0.0f);
        return;
    }

    glm::vec3 min(std::numeric_limits<float>::max());
    glm::vec3 max(std::numeric_limits<float>::lowest());

    for (const auto& vertex : meshChunk.vertices) {
        glm::vec3 pos(vertex.position[0], vertex.position[1], vertex.position[2]);
        min = glm::min(min, pos);
        max = glm::max(max, pos);
    }

    gpuChunk.boundingSphereCenter = (min + max) * 0.5f;

    float maxDistSq = 0.0f;
    for (const auto& vertex : meshChunk.vertices) {
        glm::vec3 pos(vertex.position[0], vertex.position[1], vertex.position[2]);
        glm::vec3 diff = pos - gpuChunk.boundingSphereCenter;
        float distSq = glm::dot(diff, diff);
        maxDistSq = std::max(maxDistSq, distSq);
    }

    gpuChunk.boundingSphereRadius = std::sqrt(maxDistSq);
}

} // namespace rendering
} // namespace wowee

namespace wowee {
namespace rendering {

void TerrainRenderer::memoryReport(std::vector<MemoryEntry>& out) const {
    VmaAllocator alloc = vkCtx ? vkCtx->getAllocator() : VK_NULL_HANDLE;
    uint64_t gpu = 0;
    size_t inSlots = 0;
    for (const auto& c : chunks) {
        gpu += allocationBytes(alloc, c.vertexAlloc) + allocationBytes(alloc, c.indexAlloc) +
               allocationBytes(alloc, c.paramsAlloc);
        if (c.megaSlot >= 0) ++inSlots;
    }
    char name[192];
    std::snprintf(name, sizeof(name), "Terrain chunks (%zu, %zu with buffers of their own): geometry", chunks.size(),
                  chunks.size() - inSlots);
    out.push_back({name, gpu, vectorBytes(chunks)});
    // Held counts the slots of chunks still waiting for the frame fences too;
    // refused are double takes / double frees, which must stay 0.
    std::snprintf(name, sizeof(name),
                  "Terrain mega buffers (%zu chunks in slots, %u of %u slots held, %u free, %u refused)", inSlots,
                  static_cast<unsigned>(megaSlots_->heldCount()), static_cast<unsigned>(kMegaSlots),
                  static_cast<unsigned>(megaSlots_->freeCount()), static_cast<unsigned>(megaSlots_->refusals()));
    out.push_back({name, allocationBytes(alloc, megaVBAlloc_) + allocationBytes(alloc, megaIBAlloc_), 0});
    std::snprintf(name, sizeof(name), "Terrain textures (%zu)", textureCache.size());
    out.push_back({name, static_cast<uint64_t>(textureCacheBytes_), 0});
    std::snprintf(name, sizeof(name),
                  "Terrain textures evicted (idle 5+ min) %llu, %.1f MB in all, read again on the main thread %llu",
                  static_cast<unsigned long long>(idleTrimEvicted_), idleTrimEvictedBytes_ / (1024.0 * 1024.0),
                  static_cast<unsigned long long>(idleTrimMainThreadRereads_));
    out.push_back({name, 0, 0});
}

}  // namespace rendering
}  // namespace wowee
