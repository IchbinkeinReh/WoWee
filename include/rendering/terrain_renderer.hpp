#pragma once

#include "rendering/memory_report.hpp"
#include "rendering/terrain_mega_slots.hpp"

#include <atomic>
#include <chrono>
#include <cmath>

#include "rendering/vk_shader.hpp"
#include "rendering/shadow_params.hpp"

#include "pipeline/terrain_mesh.hpp"
#include "rendering/terrain_vertex.hpp"
#include <functional>
#include "pipeline/blp_loader.hpp"
#include "rendering/camera.hpp"
#include "rendering/cube_texture.hpp"
#include <vulkan/vulkan.h>
#include <vk_mem_alloc.h>
#include <glm/glm.hpp>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <vector>
#include <algorithm>

namespace wowee {

// Forward declarations
namespace pipeline { class AssetManager; }

namespace rendering {

class VkContext;
class VkTexture;
class Frustum;
class RtScene;

/**
 * GPU-side terrain chunk data (Vulkan)
 */
struct TerrainChunkGPU {
    ::VkBuffer vertexBuffer = VK_NULL_HANDLE;
    VmaAllocation vertexAlloc = VK_NULL_HANDLE;
    ::VkBuffer indexBuffer = VK_NULL_HANDLE;
    VmaAllocation indexAlloc = VK_NULL_HANDLE;
    uint32_t indexCount = 0;

    // Material descriptor set (set 1: 7 samplers + params UBO)
    VkDescriptorSet materialSet = VK_NULL_HANDLE;

    // Per-chunk params UBO (hasLayer1/2/3)
    ::VkBuffer paramsUBO = VK_NULL_HANDLE;
    VmaAllocation paramsAlloc = VK_NULL_HANDLE;

    // Texture handles (owned by cache, NOT destroyed per-chunk)
    VkTexture* baseTexture = nullptr;
    VkTexture* layerTextures[3] = {nullptr, nullptr, nullptr};
    /// [0]: the packed blend texture - layer 1-3 alpha in rgb, the baked
    /// shadow (MCSH, 255 lit) in a; null for none. [1], [2] and shadowTexture
    /// stay null, kept so the cache's in-use scan reads one shape.
    VkTexture* alphaTextures[3] = {nullptr, nullptr, nullptr};
    VkTexture* shadowTexture = nullptr;
    int layerCount = 0;
    uint32_t layerFlags[4] = {0, 0, 0, 0};  // MCLY flags: 0x40 scrolls, 0x80 unlit
    bool weightedLayers = false;            // ChunkMesh::weightedLayers
    /// Layer 0 drawn as a cube map at the reflection (Terrain0_env and the
    /// Terrain1 env variants): a layer has MCLY 0x400 (0x007b9250) and layer
    /// 0's texture is a cube (cube_texture.hpp). Owned by the cube cache.
    const CubeTexture* envCube = nullptr;

    // World position for culling
    float worldX = 0.0f;
    float worldY = 0.0f;
    float worldZ = 0.0f;

    // Owning tile coordinates (for per-tile removal)
    int tileX = -1, tileY = -1;
    // Its place in the tile, by which its mesh is found again (onRtActive).
    int chunkX = -1, chunkY = -1;

    // Bounding sphere for frustum culling
    float boundingSphereRadius = 0.0f;
    glm::vec3 boundingSphereCenter = glm::vec3(0.0f);

    // Offsets into mega buffers for indirect drawing (-1 = not in mega buffer)
    int32_t megaBaseVertex = -1;
    uint32_t megaFirstIndex = 0;
    /// Its slot in the mega buffers (-1: none - it has its own VB / IB).
    int32_t megaSlot = -1;
    uint32_t vertexCount = 0;

    // The chunk as the ray traced lighting sees it (RtScene ids, or ~0u).
    uint32_t rtMesh = ~0u;
    uint32_t rtInstance = ~0u;

    /// Its mesh is on the GPU: in a mega-buffer slot, or in buffers of its own.
    [[nodiscard]] bool isValid() const {
        return megaSlot >= 0 || (vertexBuffer != VK_NULL_HANDLE && indexBuffer != VK_NULL_HANDLE);
    }
};

/**
 * Terrain renderer (Vulkan)
 */
class TerrainRenderer {
public:
    TerrainRenderer();
    ~TerrainRenderer();

    /**
     * Initialize terrain renderer
     * @param ctx Vulkan context
     * @param perFrameLayout Descriptor set layout for set 0 (per-frame UBO)
     * @param assetManager Asset manager for loading textures
     */
    bool initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout,
                    pipeline::AssetManager* assetManager);

    void shutdown();

    bool loadTerrain(const pipeline::TerrainMesh& mesh,
                     const std::vector<std::string>& texturePaths,
                     int tileX = -1, int tileY = -1);


    /// Upload a batch of terrain chunks incrementally. Returns true when all chunks done.
    /// chunkIndex is updated to the next chunk to process (0-255 row-major).
    bool loadTerrainIncremental(const pipeline::TerrainMesh& mesh,
                                const std::vector<std::string>& texturePaths,
                                int tileX, int tileY,
                                int& chunkIndex, int maxChunksPerCall = 16);

    void removeTile(int tileX, int tileY);

    void uploadPreloadedTextures(const std::unordered_map<std::string, pipeline::BLPImage>& textures);

    /**
     * Render terrain
     * @param cmd Command buffer to record into
     * @param perFrameSet Per-frame descriptor set (set 0)
     * @param camera Camera for frustum culling
     */
    /// gbuffer: drawn in the ray traced lighting's G-buffer pass, with the
    /// pipelines built for it (VkContext::getGbufferRenderPass).
    void render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, const Camera& camera,
                bool gbuffer = false);

    /**
     * Initialize terrain shadow pipeline (must be called after initialize()).
     * @param shadowRenderPass  Depth-only render pass used for the shadow map.
     */
    bool initializeShadow(VkRenderPass shadowRenderPass);

    /**
     * Render terrain into the shadow depth map.
     * @param cmd               Command buffer (inside shadow render pass).
     * @param lightSpaceMatrix  Orthographic light-space transform.
     * @param shadowCenter      World-space centre of shadow coverage.
     * @param shadowRadius      Cull radius around shadowCenter.
     */
    void renderShadow(VkCommandBuffer cmd, const glm::mat4& lightSpaceMatrix,
                      const glm::vec3& shadowCenter, float shadowRadius);

    /**
     * Once a frame, before the first renderShadow: starts this frame's
     * indirect buffer from the top. renderShadow is then called once per
     * shadow cascade and each call appends to it.
     */
    void beginShadowFrame(uint32_t frameIndex);

    [[nodiscard]] bool hasShadowPipeline() const { return shadowPipeline_ != VK_NULL_HANDLE; }

    void clear();

    void recreatePipelines();
    /// The fill pipeline and its wireframe derivative, which
    /// initialize() and recreatePipelines() both need.
    bool buildMainPassPipelines(VkDevice device,
                                wowee::rendering::VkShaderModule& vertShader,
                                wowee::rendering::VkShaderModule& fragShader);

    void setWireframe(bool enabled) { wireframe = enabled; }
    void setFrustumCulling(bool enabled) { frustumCullingEnabled = enabled; }
    void setFogEnabled(bool enabled) { fogEnabled = enabled; }
    /// The client's 'specular' option (off by default): tileset textures are
    /// loaded as their "_s.blp" versions, whose alpha the highlight is
    /// masked by (0x007d6980). Takes effect for chunks loaded after it.
    void setSpecular(bool on) { specular_.store(on); }
    /// Read by the terrain workers, which read a tile's "_s.blp" files ahead.
    [[nodiscard]] bool specular() const { return specular_.load(); }
    /// A tileset texture's "_s.blp" (its extension replaced).
    [[nodiscard]] static std::string specularTexturePath(const std::string& path) {
        const size_t dot = path.find_last_of('.');
        return (dot == std::string::npos ? path : path.substr(0, dot)) + "_s.blp";
    }
    [[nodiscard]] bool isFogEnabled() const { return fogEnabled; }
    void setViewDistance(float distance) { maxViewDistance_ = std::clamp(distance, 183.33333f, 1583.3334f); }

    void setShadowMap(VkDescriptorImageInfo /*depthInfo*/, const glm::mat4& /*lightSpaceMat*/) {}
    void clearShadowMap() {}

    [[nodiscard]] int getChunkCount() const { return static_cast<int>(chunks.size()); }
    /// The memory it holds, by owner, for /mem.
    void memoryReport(std::vector<MemoryEntry>& out) const;
    [[nodiscard]] int getRenderedChunkCount() const { return renderedChunks; }
    /// How far the furthest chunk drawn this frame was, for the diagnostic that
    /// compares it against the doodads. See Renderer::logViewDistanceDiag.
    [[nodiscard]] float getFurthestDrawnDistance() const { return std::sqrt(furthestDrawnSq_); }
    [[nodiscard]] int getCulledChunkCount() const { return culledChunks; }
    [[nodiscard]] int getTriangleCount() const;
    [[nodiscard]] VkContext* getVkContext() const { return vkCtx; }

    /// Where chunks register their geometry for the ray traced lighting.
    void setRtScene(RtScene* scene) { rtScene_ = scene; }
    /// A resident chunk's mesh (TerrainManager's tiles, made again from the
    /// kept ADT), for registering it with the ray traced scene again: into
    /// `out`, false where there is none.
    using RtChunkSource =
        std::function<bool(int tileX, int tileY, int chunkX, int chunkY, pipeline::ChunkMesh& out)>;
    void setRtChunkSource(RtChunkSource source) { rtChunkSource_ = std::move(source); }
    /// The ray tracing switched on: every resident chunk registered again,
    /// from the tiles' meshes; off: every one let go of (RtScene keeps none).
    void onRtActive(bool on);

    /// The idle texture trim (user 2026-12-05): drops at most a few tileset
    /// textures no loaded chunk names, that no chunk took in five or more
    /// minutes and that came from a tile worker's preload (never read on the
    /// main thread). The caller decides when it may run. Destroyed after the
    /// frame fences.
    void trimIdleTextures();

private:
    TerrainChunkGPU uploadChunk(const pipeline::ChunkMesh& chunk);
    VkTexture* loadTexture(const std::string& path);
    /// The chunk's three alpha maps and its baked shadow in one RGBA8 64x64,
    /// a channel each; a null channel is 255. Null if the upload fails.
    VkTexture* createBlendTexture(const std::vector<uint8_t>* const channels[4]);
    bool isChunkVisible(const TerrainChunkGPU& chunk, const Frustum& frustum);
    void calculateBoundingSphere(TerrainChunkGPU& chunk, const pipeline::ChunkMesh& meshChunk);
    VkDescriptorSet allocateMaterialSet();
    /// False when there is nothing sampleable to write, in which case the
    /// caller must drop the chunk: a descriptor set that was allocated and
    /// never written is as undefined to bind as one holding a null view.
    bool writeMaterialDescriptors(VkDescriptorSet set, const TerrainChunkGPU& chunk);
    void destroyChunkGPU(TerrainChunkGPU& chunk);

    /// Point a chunk's base, layer and alpha textures at the loaded ones.
    ///
    /// Both load paths do this identically; chunkX and chunkY only name the
    /// chunk in the warnings. A layer whose textureId is past the end of the
    /// tile's texture list falls back to white rather than going unbound.
    void bindChunkTextures(TerrainChunkGPU& gpuChunk,
                           const pipeline::ChunkMesh& chunk,
                           const std::vector<std::string>& texturePaths,
                           int tileX, int tileY, int chunkX, int chunkY);

    /// Allocate and fill a chunk's params UBO. False means the allocation
    /// failed, and the two callers answer that differently: the one-shot load
    /// skips the chunk, the incremental one hands it back to be retried.
    bool createChunkParamsUBO(TerrainChunkGPU& gpuChunk);

    VkContext* vkCtx = nullptr;
    RtScene* rtScene_ = nullptr;
    void registerRtChunk(TerrainChunkGPU& gpuChunk, const pipeline::ChunkMesh& chunk);
    RtChunkSource rtChunkSource_;
    pipeline::AssetManager* assetManager = nullptr;

    // Main pipelines
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipeline wireframePipeline = VK_NULL_HANDLE;
    VkPipeline gbufferPipeline_ = VK_NULL_HANDLE;
    VkPipeline gbufferWireframe_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout materialSetLayout = VK_NULL_HANDLE;

    // Shadow pipeline
    VkPipeline shadowPipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout shadowPipelineLayout_ = VK_NULL_HANDLE;
    /// The set the shadow pass binds. Five separate members before,
    /// built and torn down here and in three other renderers.
    ShadowParamsSet shadowParams_;

    // Descriptor pool for material sets. One set per terrain chunk, 256 chunks
    // to a tile, so this is a tile budget: 65536 covered 256 tiles, and tiles
    // are held to the *unload* radius, not the load radius - 8 loading and 11
    // unloading is 23×23 = 529 resident. Every tile past the 256th arrived
    // with no descriptor set and, before the retry in loadTerrainIncremental,
    // was dropped for good: terrain that simply was not there, in whichever
    // direction the player had travelled furthest.
    VkDescriptorPool materialDescPool = VK_NULL_HANDLE;
    static constexpr uint32_t MAX_MATERIAL_SETS = 160 * 1024;  // 640 tiles

    // Loaded terrain chunks
    std::vector<TerrainChunkGPU> chunks;

    // Texture cache (path -> VkTexture)
    struct TextureCacheEntry {
        std::unique_ptr<VkTexture> texture;
        size_t approxBytes = 0;
        uint64_t lastUse = 0;
        /// When a chunk last took it (or it came in); a chunk can only take
        /// one through loadTexture, which sets this.
        std::chrono::steady_clock::time_point lastUsedAt{};
        /// Came from a tile worker's preload, and no chunk ever had to read
        /// it on the main thread (loadTexture's miss). Only such a texture is
        /// trimmed: the next tile that names it has it preloaded again.
        bool workerFed = true;
    };
    std::unordered_map<std::string, TextureCacheEntry> textureCache;
    // The idle trim (trimIdleTextures): keys unreferenced at the last walk,
    // when that walk was, and what the trim has let go of.
    std::vector<std::string> idleTrimCandidates_;
    std::chrono::steady_clock::time_point idleTrimWalkAt_{};
    uint64_t idleTrimEvicted_ = 0;
    uint64_t idleTrimEvictedBytes_ = 0;
    std::unordered_set<std::string> idleTrimmedKeys_;
    uint64_t idleTrimMainThreadRereads_ = 0;
    size_t textureCacheBytes_ = 0;
    uint64_t textureCacheCounter_ = 0;
    size_t textureCacheBudgetBytes_ = 4096ull * 1024 * 1024;
    std::unordered_set<std::string> failedTextureCache_;
    std::unordered_set<std::string> loggedTextureLoadFails_;
    /// Each chunk's blend texture (createBlendTexture) and its cache key. The
    /// texture is the chunk's alone, so it goes when the chunk does
    /// (destroyChunkGPU) rather than waiting for the cache to fill.
    std::unordered_map<const VkTexture*, std::string> blendTextureKeys_;
    /// Cache entries handed out at or after this counter are never evicted.
    ///
    /// A chunk under construction is not in `chunks` yet, so the scan for what
    /// is in use cannot see the textures it has already been given. Raised to
    /// the counter at the start of every upload call, which puts everything
    /// this tile has taken out of reach until the chunk holding it lands.
    uint64_t evictProtectFrom_ = 0;

    /// Free least-recently-used cached textures until `needBytes` fits.
    ///
    /// Returns whether there is now room. Only textures no live chunk points
    /// at are freed, and they go through the frame fences rather than being
    /// destroyed on the spot: a chunk's material descriptor set names the
    /// image, so one still being drawn from must outlive the frame that
    /// referenced it.
    bool evictTexturesFor(size_t needBytes);

    /// Cube maps by texture key (env layers), kept for the session.
    std::unordered_map<std::string, CubeTexture> cubeCache_;
    CubeTexture blankCube_;          // bound where a chunk has no env layer
    VkSampler cubeSampler_ = VK_NULL_HANDLE;
    std::atomic<bool> specular_{false};
    const CubeTexture* loadCube(const std::string& path);
    /// The texture loader's stand-in for a file it cannot open (0x004b9550
    /// with 0xac3354): one opaque green texel.
    std::unique_ptr<VkTexture> greenTexture_;
    VkTexture* greenTexture();

    // Fallback textures
    std::unique_ptr<VkTexture> whiteTexture;
    std::unique_ptr<VkTexture> opaqueAlphaTexture;

    // Rendering state
    bool wireframe = false;
    bool frustumCullingEnabled = true;
    bool fogEnabled = true;
    float maxViewDistance_ = 1200.0f;
    int renderedChunks = 0;
    float furthestDrawnSq_ = 0.0f;
    int culledChunks = 0;

    // Mega vertex/index buffers for indirect drawing
    // All terrain chunks share a single VB + IB, eliminating per-chunk rebinds.
    // The shadow pass writes its draws into indirectBuffer_ and issues them as
    // one indirect draw; see renderShadow.
    VkBuffer megaVB_ = VK_NULL_HANDLE;
    VmaAllocation megaVBAlloc_ = VK_NULL_HANDLE;
    VkBuffer megaIB_ = VK_NULL_HANDLE;
    VmaAllocation megaIBAlloc_ = VK_NULL_HANDLE;
    /// Copies into the mega buffers recorded since the last barrier.
    bool megaCopiesPending_ = false;
    /// The barrier that makes those copies visible to the draws after them.
    void megaCopiesVisible();
    // The mega buffers are fixed slots, one chunk each: a chunk's mesh is
    // always 145 vertices and at most 768 indices (terrain_mesh.cpp). A slot
    // freed with its chunk is used again once no frame in flight can still
    // read it; the ranges were only ever appended before, and after ~32 tiles
    // every later chunk drew from its own buffers with the mega ones full of
    // tiles long gone.
    static constexpr uint32_t kMegaSlotVerts = 145;
    static constexpr uint32_t kMegaSlotIndices = 768;
    // The buffers hold TerrainGpuVertex (28 bytes, terrain_vertex.hpp) and
    // 16-bit indices, which a chunk's 145 vertices fit with room to spare;
    // each draw names its slot's first vertex as its vertexOffset.
    /// uploadChunk's packed copy of a chunk, kept so it is not allocated
    /// again for every chunk (main thread only, as the uploads are).
    std::vector<TerrainGpuVertex> gpuVertexScratch_;
    std::vector<uint16_t> gpuIndexScratch_;
    static constexpr uint32_t kMegaSlots = 8192;  // 32 tiles of 256 chunks
    static constexpr uint32_t MEGA_VB_MAX_VERTS = kMegaSlots * kMegaSlotVerts;
    static constexpr uint32_t MEGA_IB_MAX_INDICES = kMegaSlots * kMegaSlotIndices;
    /// Shared with the deferred frees that give slots back.
    std::shared_ptr<TerrainMegaSlots> megaSlots_ = std::make_shared<TerrainMegaSlots>(kMegaSlots);
    /// A free slot, or -1; a double take is said (and asserted in debug).
    int32_t takeMegaSlot();
    /// Gives a slot back; a double free is said (and asserted in debug).
    static void giveMegaSlot(TerrainMegaSlots& slots, int32_t slot);

    // One per frame in flight (VkContext's MAX_FRAMES_IN_FLIGHT, checked where
    // they are made): the GPU may still be reading the previous frame's
    // commands while this frame writes its own.
    static constexpr uint32_t kIndirectFrames = 2;
    VkBuffer indirectBuffer_[kIndirectFrames] = {};
    VmaAllocation indirectAlloc_[kIndirectFrames] = {};
    void* indirectMapped_[kIndirectFrames] = {};
    /// Indirect draws one cascade can queue.
    static constexpr uint32_t MAX_INDIRECT_DRAWS = 8192;
    /// The buffer holds every cascade of a frame, each after the one before:
    /// a cascade's draws are read when the GPU runs them, after the later
    /// cascades have been recorded, so none may start again from the top.
    static constexpr uint32_t kIndirectCascades = 3;  // Renderer::kMaxShadowCascades
    static constexpr uint32_t kIndirectCapacity = MAX_INDIRECT_DRAWS * kIndirectCascades;
    /// How much of this frame's buffer the cascades so far have used.
    uint32_t indirectUsed_ = 0;
    /// Chunks cast into this frame's cascades so far, and into the last
    /// frame's, for the log line in beginShadowFrame.
    uint32_t shadowChunksThisFrame_ = 0;
    uint32_t shadowChunksReported_ = 0;
};

} // namespace rendering
} // namespace wowee
