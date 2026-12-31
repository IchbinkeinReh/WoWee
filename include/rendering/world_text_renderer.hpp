#pragma once

/// Text standing in the world: the names over heads.
///
/// The client writes a unit's name into a CGxStringBatch made with its world
/// flag, and a world batch is drawn with the depth test and the depth write on
/// and an alpha reference of 1 (render states 0xd). The name is part of the
/// scene: a wall in front of it hides it, pixel by pixel, the same as it hides
/// the unit.
///
/// The glyphs come laid out by the interface's font code, in pixels; each
/// vertex is kept as its anchor in the world and its offset in the plane
/// that faces the camera through that anchor, so the words stand where the
/// unit is when the world is drawn and are tested against its depth.

#include "rendering/world_text_order.hpp"
#include "rendering/world_text_place.hpp"

#include <glm/glm.hpp>
#include <vulkan/vulkan.h>
#include <vk_mem_alloc.h>

#include <cstdint>
#include <functional>
#include <vector>

struct ImTextureData;

namespace wowee::rendering {

class VkContext;

class WorldTextRenderer {
public:
    /// One corner of a glyph's quad.
    struct Vertex {
        glm::vec3 anchor;  ///< the point the text stands on, render space
        glm::vec2 offset;  ///< yards right and up in the plane facing the camera
        glm::vec2 uv;      ///< in the font texture
        uint32_t colour;   ///< RGBA, 8 bits each (ImU32)
    };

    WorldTextRenderer() = default;
    ~WorldTextRenderer();
    WorldTextRenderer(const WorldTextRenderer&) = delete;
    WorldTextRenderer& operator=(const WorldTextRenderer&) = delete;

    [[nodiscard]] bool initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout);
    void shutdown();
    void recreatePipelines();

    /// The pass the scene's text is drawn in: the water's continuation
    /// (single-sampled with MSAA) where the water leaves the scene's pass,
    /// null for the scene's own. The water reads a copy of the scene taken
    /// when its pass ends, and names drawn in it were mirrored by the traced
    /// water seen from below, upside down; drawn just before the water in
    /// its own pass they stay under its sheet as before and out of the copy.
    /// recreatePipelines when pipelineStale.
    void setTargetPass(VkRenderPass pass, VkSampleCountFlagBits samples) {
        targetPass_ = pass;
        targetSamples_ = samples;
    }
    [[nodiscard]] bool pipelineStale() const { return vkCtx_ != nullptr && builtFor_ != targetPass_; }
    /// Whether render() belongs in the water's pass (the pipeline was built for it).
    [[nodiscard]] bool drawsInWaterPass() const { return pipeline_ != VK_NULL_HANDLE && builtFor_ != VK_NULL_HANDLE; }

    /// The text there is now, as triangles, and the font texture their
    /// glyphs were laid out on. Replaces what was there.
    ///
    /// The texture, not the atlas: the interface's atlas is repacked into a
    /// new texture when it fills, every glyph moved, and the triangles hold
    /// the old packing's coordinates. Drawn from the atlas's texture of the
    /// moment, they read garbage for the frame. The texture's descriptor is
    /// read when the text is drawn - one made this frame has none until the
    /// interface has drawn.
    /// One unit's name among the triangles: whose it is, where the unit was
    /// drawn when it was laid out, and which vertices are its.
    struct Run {
        uint64_t guid = 0;
        glm::vec3 base{0.0f};
        size_t first = 0;
        size_t count = 0;
    };
    /// `beforeLiquid`: how many of the triangles' vertices, from the first,
    /// are the names drawn before the liquid (WorldTextSide); the rest go
    /// after it.
    void setText(std::vector<Vertex> triangles, ImTextureData* texture, std::vector<Run> runs = {},
                 size_t beforeLiquid = 0);
    /// The same, trading buffers: the caller gets the last text's back, its
    /// storage kept for the next frame's instead of allocated anew.
    /// `blocks`: each name's vertices and its distance from the camera, for
    /// the order they are drawn in where nothing between them decides it
    /// (world_text_order.hpp); traded too.
    void swapText(std::vector<Vertex>& triangles, ImTextureData* texture, std::vector<Run>& runs,
                  size_t beforeLiquid = 0, std::vector<world_text_order::Block>* blocks = nullptr);
    void clear() {
        triangles_.clear();
        runs_.clear();
        blocks_.clear();
        farthestFirst_.clear();
        texture_ = nullptr;
        beforeLiquid_ = 0;
    }

    /// Each name moved with its unit to where the unit is drawn this frame.
    ///
    /// The names are laid out by the interface after the world is drawn, so
    /// the scene draws the last frame's: on a zeppelin under way, thirty
    /// yards a second, every name over its deck hung a frame's travel behind
    /// the unit it belongs to. `drawnAt` gives a unit's position now (false
    /// for one not drawn); a name's anchors move by how far it has gone since
    /// the layout. Called before the world is drawn.
    void followUnits(const std::function<bool(uint64_t, glm::vec3&)>& drawnAt);

    /// One half of the text (`side`) drawn into the scene's pass or the
    /// water's, once: each half of a text is drawn at most once, the text
    /// handed over again for every frame it should stand in.
    /// `when`: in the scene's pass the last interface frame's text; in the
    /// water's pass either (worldTextFrameUsable).
    void render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, WorldTextSide side,
                WorldTextWhen when = WorldTextWhen::BeforeLayout);

    /// The half after the liquid drawn over a temporal upscaler's output instead, at the
    /// display's resolution, in the overlay pass. In the scene it would be
    /// drawn small and jittered, and the upscaler, which has no motion for
    /// it, smears it over the frames: a walking unit's name trailed ghosts.
    /// Tested against the scene's depth (`sceneDepth`, read-only, at the
    /// render size) by the fragment shader, through the unjittered
    /// projection - still the depth test the client's world batch has, a
    /// wall in front hides it. Called after the interface has laid this
    /// frame's text out (Renderer::endFrame). The half before the liquid is
    /// left for the next frame's scene, under its sheet.
    void renderAfterUpscale(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, VkImageView sceneDepth,
                            VkExtent2D renderSize, VkExtent2D displaySize,
                            const glm::mat4& unjitteredProjection);

    /// The pixels of the half after the liquid drawn this frame given back
    /// over the eye adaptation's exposure from `frameBefore`, the frame as it
    /// was before it (EyeAdaptationPass::frameBeforeView), in the overlay
    /// pass: drawn from the same vertices, each pixel takes the frame before
    /// by the text's coverage. So the names come out as they are without the
    /// exposure - their fixed colours, with the glow and whatever else is
    /// drawn over the world over them, as with ray tracing off - whichever way
    /// the exposure goes; at the outline's soft outer edge the two frames are
    /// blended. Tested against the scene's depth as after the upscaler
    /// (`multisampled`: its first sample), in which the names drawn into the
    /// scene stand themselves, so a wall or a nearer name hides the same
    /// pixels as before. Nothing when no half after the liquid was drawn this
    /// frame.
    void renderOverExposure(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, VkImageView sceneDepth,
                            bool multisampled, VkImageView frameBefore, VkExtent2D displaySize,
                            const glm::mat4& unjitteredProjection);

private:
    void buildPipeline();
    void buildOverlayPipeline();
    [[nodiscard]] VkPipeline buildOverlayVariant(const char* fragment, VkPipelineLayout layout, const char* what);
    /// Where the half after the liquid was drawn from this frame.
    struct DrawnHalf {
        uint32_t first = 0;
        uint32_t count = 0;
        VkDescriptorSet font = VK_NULL_HANDLE;
        int frame = -1;  ///< the interface frame it was drawn in
    };
    void noteDrawnAfterLiquid(uint32_t first, uint32_t count, VkDescriptorSet font);
    void drawOverlay(VkCommandBuffer cmd, VkPipeline pipeline, VkDescriptorSet depthSet, VkDescriptorSet perFrameSet,
                     VkDescriptorSet font, VkImageView sceneDepth, const glm::vec4& depthScale,
                     const glm::mat4& unjitteredProjection, uint32_t first, uint32_t count,
                     VkDescriptorSet frameBeforeSet = VK_NULL_HANDLE, VkImageView frameBefore = VK_NULL_HANDLE);
    /// The text to draw this frame copied into the frame's vertex buffer,
    /// into `region` (0 the scene's and the water's passes, 1 after the
    /// upscaler: both can draw in one frame, from different texts), once a
    /// text; the font's set and the vertices of `side`, first and count (a
    /// count of 0: nothing). The scene draws the text the last interface
    /// frame laid out; after the upscaler, at the frame's end, this frame's
    /// interface has laid out its own.
    struct Staged {
        uint32_t first = 0;
        uint32_t count = 0;
    };
    Staged stageText(VkDescriptorSet& fontTexture, WorldTextWhen when, WorldTextSide side, uint32_t region);

    static constexpr uint32_t kFrames = 2;
    static constexpr uint32_t kRegions = 2;
    /// The region the names drawn over the upscaler's output (and given back
    /// over the exposure there) are staged in, farthest first.
    static constexpr uint32_t kAfterUpscaleRegion = 1;
    static constexpr size_t kMaxVertices = 96 * 1024;

    VkContext* vkCtx_ = nullptr;
    VkDescriptorSetLayout perFrameLayout_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout textureLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkRenderPass targetPass_ = VK_NULL_HANDLE;  ///< null: the scene's pass
    VkSampleCountFlagBits targetSamples_ = VK_SAMPLE_COUNT_1_BIT;
    VkRenderPass builtFor_ = VK_NULL_HANDLE;
    // The after-upscale variant: the scene's depth as a texture (set 2) and
    // the unjittered projection with the depth's scale as push constants.
    VkDescriptorSetLayout depthLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool depthPool_ = VK_NULL_HANDLE;
    VkDescriptorSet depthSet_[kFrames] = {};
    VkSampler depthSampler_ = VK_NULL_HANDLE;
    VkPipelineLayout overlayLayout_ = VK_NULL_HANDLE;
    VkPipeline overlayPipeline_ = VK_NULL_HANDLE;
    /// The names given back over the exposure (renderOverExposure): the
    /// frame before it at set 3; over a single or a multisampled depth; the
    /// sets their depth and the frame are bound with.
    VkPipelineLayout restoreLayout_ = VK_NULL_HANDLE;
    VkPipeline restorePipeline_ = VK_NULL_HANDLE;
    VkPipeline restorePipelineMs_ = VK_NULL_HANDLE;
    VkDescriptorSet exposureDepthSet_[kFrames] = {};
    VkDescriptorSet frameBeforeSet_[kFrames] = {};
    DrawnHalf drawnAfterLiquid_[kFrames] = {};
    VkBuffer vertexBuffer_[kFrames] = {};
    VmaAllocation vertexAlloc_[kFrames] = {};
    void* vertexMapped_[kFrames] = {};

    std::vector<Vertex> triangles_;
    std::vector<Run> runs_;
    std::vector<world_text_order::Block> blocks_;
    std::vector<world_text_order::Block> farthestFirst_;
    ImTextureData* texture_ = nullptr;
    int textFrame_ = -1;  ///< the interface frame the text was laid out in
    size_t beforeLiquid_ = 0;  ///< vertices, from the first, before the liquid
    uint64_t textId_ = 0;      ///< counts the texts handed over
    bool drawnBefore_ = false;  ///< this text's half before the liquid drawn
    bool drawnAfter_ = false;   ///< and its half after it
    /// The text (textId_) each frame's region holds, and its vertex count.
    uint64_t stagedId_[kFrames][kRegions] = {};
    uint32_t stagedCount_[kFrames][kRegions] = {};
};

}  // namespace wowee::rendering
