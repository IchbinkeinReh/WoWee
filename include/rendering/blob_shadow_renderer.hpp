#pragma once

#include <array>
#include <cstdint>
#include <optional>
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
    /// Draw it, once the world is down, as the target's circle is.
    void renderSpellTarget(VkCommandBuffer cmd, VkDescriptorSet perFrameSet);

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
    /// Gather the ground in a projection's box into the frame's buffer.
    std::optional<Draw> gather(const blob_shadow::Projection& projection, const TerrainManager* terrain,
                               const WMORenderer* wmo, const M2Renderer* m2, glm::vec3* dst,
                               const WaterRenderer* water = nullptr);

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
