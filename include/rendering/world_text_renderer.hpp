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
    void setText(std::vector<Vertex> triangles, ImTextureData* texture, std::vector<Run> runs = {});
    /// The same, trading buffers: the caller gets the last text's back, its
    /// storage kept for the next frame's instead of allocated anew.
    void swapText(std::vector<Vertex>& triangles, ImTextureData* texture, std::vector<Run>& runs);
    void clear() {
        triangles_.clear();
        runs_.clear();
        texture_ = nullptr;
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

    /// Drawn into the scene's pass, after its geometry, once: the text is
    /// handed over again for every frame it should stand in.
    /// `when`: in the scene's pass the last interface frame's text; in the
    /// water's pass either (worldTextFrameUsable).
    void render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet,
                WorldTextWhen when = WorldTextWhen::BeforeLayout);

    /// The same text drawn over a temporal upscaler's output instead, at the
    /// display's resolution, in the overlay pass. In the scene it would be
    /// drawn small and jittered, and the upscaler, which has no motion for
    /// it, smears it over the frames: a walking unit's name trailed ghosts.
    /// Tested against the scene's depth (`sceneDepth`, read-only, at the
    /// render size) by the fragment shader, through the unjittered
    /// projection - still the depth test the client's world batch has, a
    /// wall in front hides it. Called after the interface has laid this
    /// frame's text out (Renderer::endFrame).
    void renderAfterUpscale(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, VkImageView sceneDepth,
                            VkExtent2D renderSize, VkExtent2D displaySize,
                            const glm::mat4& unjitteredProjection);

private:
    void buildPipeline();
    void buildOverlayPipeline();
    /// The text to draw this frame copied into the frame's vertex buffer;
    /// the font's set and the vertex count, or a count of 0. The scene draws
    /// the text the last interface frame laid out; after the upscaler, at
    /// the frame's end, this frame's interface has laid out its own.
    uint32_t stageText(VkDescriptorSet& fontTexture, WorldTextWhen when);

    static constexpr uint32_t kFrames = 2;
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
    VkBuffer vertexBuffer_[kFrames] = {};
    VmaAllocation vertexAlloc_[kFrames] = {};
    void* vertexMapped_[kFrames] = {};

    std::vector<Vertex> triangles_;
    std::vector<Run> runs_;
    ImTextureData* texture_ = nullptr;
    int textFrame_ = -1;  ///< the interface frame the text was laid out in
};

}  // namespace wowee::rendering
