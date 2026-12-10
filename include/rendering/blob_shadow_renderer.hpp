#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <glm/glm.hpp>
#include <vulkan/vulkan.h>
#include <vk_mem_alloc.h>

#include "rendering/blob_shadow.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_texture.hpp"

namespace wowee {
namespace pipeline { class AssetManager; }
namespace rendering {

class TerrainManager;
class WMORenderer;
class M2Renderer;
class WaterRenderer;

/// The client's blob shadows (0x007e49e0 and below): for each unit, the
/// ground's triangles under it - terrain, buildings, doodads - gathered on the
/// CPU and drawn again with Textures\ShadowBlob.blp projected down onto them
/// and the ground multiplied by the result. The circle under the target goes
/// down the same way (0x007e4370), with Textures\UnitSelectTexture.blp added
/// on in its colour.
class BlobShadowRenderer {
public:
    BlobShadowRenderer() = default;
    ~BlobShadowRenderer();

    [[nodiscard]] bool initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout,
                                  pipeline::AssetManager* assets);
    void shutdown();
    void recreatePipelines();

    /// Gather this frame's ground under every caster in view. On the main
    /// thread, before the frame's command buffers are recorded.
    void prepare(uint32_t frameIndex, const std::vector<blob_shadow::Caster>& casters, const glm::mat4& viewProj,
                 const TerrainManager* terrain, const WMORenderer* wmo, const M2Renderer* m2);
    /// Draw what prepare gathered.
    void render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet);

    /// Gather the ground under the target's circle, after prepare and on the
    /// same thread. Nothing when `circle` is empty.
    void prepareSelection(const std::optional<blob_shadow::Projection>& circle, const glm::vec4& color,
                          const glm::mat4& viewProj, const TerrainManager* terrain,
                          const WMORenderer* wmo, const M2Renderer* m2);
    /// Draw the circle prepareSelection gathered. The client draws it once the
    /// world is down (0x004f6f90 from CGWorldFrame::Render).
    void renderSelection(VkCommandBuffer cmd, VkDescriptorSet perFrameSet);
    /// The ring on the player's pet (0x00725bf0), gathered as the target's
    /// circle is and drawn with it by renderSelection.
    void preparePetPulse(const std::optional<blob_shadow::Projection>& circle, const glm::vec4& color,
                         const glm::mat4& viewProj, const TerrainManager* terrain,
                         const WMORenderer* wmo, const M2Renderer* m2);
    /// The ring on a click-to-move's place (0x007275c0), gathered and drawn
    /// as the pet's ring is.
    void prepareMoveMarker(const std::optional<blob_shadow::Projection>& circle, const glm::vec4& color,
                           const glm::mat4& viewProj, const TerrainManager* terrain,
                           const WMORenderer* wmo, const M2Renderer* m2);

    /// Gather the ground under the circle of a spell waiting for a place
    /// (0x004f8a40), `unacceptable` choosing Spell-Shadow-Unacceptable. After
    /// prepare and on the same thread; nothing when `circle` is empty. The
    /// liquids' surfaces in its box are laid with it (the client's second
    /// pass, 0x007e4370 with 0x20000), so it shows over water too (T587).
    void prepareSpellTarget(const std::optional<blob_shadow::Projection>& circle, bool unacceptable,
                            const glm::mat4& viewProj, const TerrainManager* terrain,
                            const WMORenderer* wmo, const M2Renderer* m2,
                            const WaterRenderer* water = nullptr);
    /// Draw it, once the world is down, as the target's circle is. With a
    /// liquid pass set, only the ground's part: its liquids' part goes after
    /// the water (renderSpellTargetLiquid).
    void renderSpellTarget(VkCommandBuffer cmd, VkDescriptorSet perFrameSet);
    /// A vehicle's aim preview's MsslTrgtImpactTexture where its shot lands
    /// (0x006fdfb0 -> 0x007e4370, the gather's flags 0x200122): laid as the
    /// spell's circle is, white at `alpha`, with the texture at `texture`
    /// (loaded the first time). Nothing when `projection` is empty.
    void prepareAimImpact(const std::optional<blob_shadow::Projection>& projection, const std::string& texture,
                          float alpha, const glm::mat4& viewProj, const TerrainManager* terrain,
                          const WMORenderer* wmo, const M2Renderer* m2);
    /// Draw it, with the spell's circle's pipeline.
    void renderAimImpact(VkCommandBuffer cmd, VkDescriptorSet perFrameSet);
    /// The circle's part on the liquids' surfaces, drawn after the water in
    /// the pass set by setLiquidTargetPass (0x004f8a40's second 0x007e4370,
    /// after the liquids): drawn before it, the water sheet covered it (V808).
    void renderSpellTargetLiquid(VkCommandBuffer cmd, VkDescriptorSet perFrameSet);
    /// The pass the water draws in when it leaves the scene pass, or null
    /// when it draws in the scene pass before the circle (both parts then go
    /// in one draw). Call recreateLiquidPipeline when liquidPipelineStale.
    void setLiquidTargetPass(VkRenderPass pass, VkSampleCountFlagBits samples) {
        liquidTargetPass_ = pass;
        liquidTargetSamples_ = samples;
    }
    [[nodiscard]] bool liquidPipelineStale() const {
        return vkCtx_ != nullptr && liquidBuiltFor_ != liquidTargetPass_;
    }
    void recreateLiquidPipeline();

private:
    struct Push {
        glm::vec4 uRow;
        glm::vec4 vRow;
        glm::vec4 hRow;
        glm::vec4 params;
    };
    struct Draw {
        Push push;
        uint32_t firstVertex = 0;
        uint32_t vertexCount = 0;
    };

    bool createPipeline();
    bool createSelectionPipeline();
    bool createSpellTargetPipeline();
    /// The spell circle's pipeline for a pass and sample count.
    VkPipeline buildSpellTargetPipeline(VkRenderPass pass, VkSampleCountFlagBits samples);
    /// One part of the spell circle with a pipeline.
    void drawSpellTarget(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, VkPipeline pipeline,
                         const std::optional<Draw>& draw);
    /// Gather the ground in a projection's box into the frame's buffer. With
    /// `water`, its liquids' surfaces follow the ground's, from vertex
    /// `*liquidFrom` of the draw on.
    std::optional<Draw> gather(const blob_shadow::Projection& projection, const TerrainManager* terrain,
                               const WMORenderer* wmo, const M2Renderer* m2, glm::vec3* dst,
                               const WaterRenderer* water = nullptr, uint32_t* liquidFrom = nullptr);

    VkContext* vkCtx_ = nullptr;
    VkDescriptorSetLayout perFrameLayout_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout textureLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool_ = VK_NULL_HANDLE;
    VkDescriptorSet textureSet_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkTexture blobTexture_;
    // The selection circle: its texture, set and pipeline (blend mode 3).
    VkTexture selectionTexture_;
    VkDescriptorSet selectionSet_ = VK_NULL_HANDLE;
    VkPipeline selectionPipeline_ = VK_NULL_HANDLE;
    std::optional<Draw> selectionDraw_;
    std::optional<Draw> petPulseDraw_;
    std::optional<Draw> moveMarkerDraw_;
    // The spell's circle: its two textures, their sets, and the pipeline
    // (blend mode 2).
    VkTexture spellTargetTextures_[2];
    VkDescriptorSet spellTargetSets_[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkPipeline spellTargetPipeline_ = VK_NULL_HANDLE;
    std::optional<Draw> spellTargetDraw_;
    int spellTargetTexture_ = 0;
    // Its liquids' part when the water draws in a pass of its own.
    VkRenderPass liquidTargetPass_ = VK_NULL_HANDLE;
    VkSampleCountFlagBits liquidTargetSamples_ = VK_SAMPLE_COUNT_1_BIT;
    VkRenderPass liquidBuiltFor_ = VK_NULL_HANDLE;
    VkPipeline spellTargetLiquidPipeline_ = VK_NULL_HANDLE;
    std::optional<Draw> spellTargetLiquidDraw_;
    // A vehicle's aim preview's ground texture: those loaded so far by
    // their names, and this frame's draw.
    pipeline::AssetManager* assets_ = nullptr;
    struct AimImpactTexture {
        VkTexture texture;
        VkDescriptorSet set = VK_NULL_HANDLE;
    };
    std::unordered_map<std::string, std::unique_ptr<AimImpactTexture>> aimImpactTextures_;
    VkDescriptorSet aimImpactSet_ = VK_NULL_HANDLE;
    std::optional<Draw> aimImpactDraw_;
    static constexpr uint32_t kMaxAimImpactTextures = 4;

    static constexpr uint32_t kMaxVertices = 0xC000 * 4;
    std::array<VkBuffer, MAX_FRAMES_IN_FLIGHT> vertexBuffer_{};
    std::array<VmaAllocation, MAX_FRAMES_IN_FLIGHT> vertexAlloc_{};
    std::array<void*, MAX_FRAMES_IN_FLIGHT> vertexMapped_{};
    uint32_t frame_ = 0;
    uint32_t written_ = 0;  ///< vertices in this frame's buffer
    std::vector<Draw> draws_;
    std::vector<glm::vec3> scratch_;
};

}  // namespace rendering
}  // namespace wowee
