#pragma once

/// The strip of a vehicle's aim preview (0x006fdfb0): the path its shot
/// would fly, a triangle strip of the row's MsslTrgtArcTexture in white with
/// each vertex's alpha, blend mode 3 (source alpha and one), depth tested and
/// not written, unlit, without fog and not culled. The strip's arithmetic is
/// game/vehicle_aim_arc.hpp; the ground's texture and the impact models are
/// laid by the renderer with the blob shadow's projector and the M2s.

#include "game/vehicle_aim_arc.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_texture.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <vulkan/vulkan.h>
#include <vk_mem_alloc.h>

namespace wowee {
namespace pipeline { class AssetManager; }
namespace rendering {

class VehicleAimArcRenderer {
public:
    VehicleAimArcRenderer() = default;
    ~VehicleAimArcRenderer();

    [[nodiscard]] bool initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout,
                                  pipeline::AssetManager* assets);
    void shutdown();
    void recreatePipelines();
    /// This frame's strip and its texture, or nothing.
    void setStrip(std::vector<game::vehicle_aim_arc::StripVertex> strip, const std::string& texture);
    void clear() { strip_.clear(); }
    void render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet);

private:
    bool buildPipeline();
    /// The texture's set, loaded the first time it is asked for (0x006fe9b0
    /// loads it when the row is taken), or null where it cannot be.
    VkDescriptorSet textureSet(const std::string& path);

    static constexpr uint32_t kMaxVertices = 2 * 200 + 2;
    static constexpr uint32_t kMaxTextures = 8;

    VkContext* vkCtx_ = nullptr;
    pipeline::AssetManager* assets_ = nullptr;
    VkDescriptorSetLayout perFrameLayout_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout textureLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    struct Texture {
        std::unique_ptr<VkTexture> texture;
        VkDescriptorSet set = VK_NULL_HANDLE;
    };
    std::unordered_map<std::string, Texture> textures_;
    std::array<VkBuffer, MAX_FRAMES_IN_FLIGHT> vertexBuffer_{};
    std::array<VmaAllocation, MAX_FRAMES_IN_FLIGHT> vertexAlloc_{};
    std::array<void*, MAX_FRAMES_IN_FLIGHT> vertexMapped_{};
    std::vector<game::vehicle_aim_arc::StripVertex> strip_;
    std::string texture_;
};

}  // namespace rendering
}  // namespace wowee
