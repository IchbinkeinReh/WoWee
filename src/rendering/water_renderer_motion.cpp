// The liquids' share of the reactive mask a temporal upscaler reads
// (MotionVectorPass): where a liquid is in front of the scene, the upscaler
// leans on this frame rather than move its history along vectors the water's
// moving texture, reflections and refraction do not have.

#include <algorithm>

#include "core/logger.hpp"
#include "rendering/depth_convention.hpp"
#include "rendering/frustum.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/vk_utils.hpp"
#include "rendering/water_renderer.hpp"

namespace wowee {
namespace rendering {

namespace {
// The two meshes a surface may have, both with the position first: the
// client's liquid vertex (ClientLiquidVertex, 32 bytes) and the traced
// water's (kWaterVertexFloats, nine floats).
constexpr uint32_t kClientVertexStride = 32;
constexpr uint32_t kTracedVertexStride = 9 * sizeof(float);
}  // namespace

void WaterRenderer::releaseReactive() {
    if (!vkCtx) return;
    VkDevice device = vkCtx->getDevice();
    destroy(device, reactiveClientPipeline_);
    destroy(device, reactiveTracedPipeline_);
    reactivePass_ = VK_NULL_HANDLE;
}

void WaterRenderer::recordReactive(const MotionDrawContext& ctx) {
    if (!vkCtx || !renderingEnabled || surfaces.empty() || !clientPipelineLayout_ || !ctx.perFrameSet) return;
    VkDevice device = vkCtx->getDevice();
    if (reactivePass_ != ctx.renderPass) {
        releaseReactive();
        VkShaderModule vert, frag;
        if (!vert.loadFromFile(device, "assets/shaders/motion_liquid.vert.spv") ||
            !frag.loadFromFile(device, "assets/shaders/motion_liquid_reactive.frag.spv")) {
            LOG_ERROR("Water reactive mask: shaders could not be loaded");
            return;
        }
        const auto build = [&](uint32_t stride) {
            const VkVertexInputBindingDescription binding = perVertexBinding(stride);
            const std::vector<VkVertexInputAttributeDescription> attrs = {
                {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 0}};
            return PipelineBuilder()
                .setShaders(vert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT), frag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
                .setVertexInput({binding}, attrs)
                .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
                .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
                .setDepthTest(true, false, depth::kNearerOrEqual)
                .setColorBlendAttachments(motionReactiveBlends())
                .setMultisample(VK_SAMPLE_COUNT_1_BIT)
                .setLayout(clientPipelineLayout_)
                .setRenderPass(ctx.renderPass)
                .setDynamicStates(viewportAndScissorDynamic())
                .build(device, vkCtx->getPipelineCache());
        };
        reactiveClientPipeline_ = build(kClientVertexStride);
        reactiveTracedPipeline_ = build(kTracedVertexStride);
        reactivePass_ = ctx.renderPass;
    }
    if (!reactiveClientPipeline_ || !reactiveTracedPipeline_) return;

    Frustum frustum;
    frustum.extractFromMatrix(ctx.viewProj);
    VkCommandBuffer cmd = ctx.cmd;
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, clientPipelineLayout_, 0, 1, &ctx.perFrameSet, 0,
                            nullptr);
    VkPipeline bound = VK_NULL_HANDLE;
    for (const auto& surface : surfaces) {
        if (!surface.indexBuffer || surface.indexCount <= 0) continue;
        const bool client = surface.clientVertexBuffer != VK_NULL_HANDLE;
        const ::VkBuffer vb = client ? surface.clientVertexBuffer : surface.vertexBuffer;
        if (!vb) continue;
        const glm::vec3 extentX = surface.stepX * static_cast<float>(surface.width);
        const glm::vec3 extentY = surface.stepY * static_cast<float>(surface.height);
        const glm::vec3 c0 = surface.origin;
        const glm::vec3 c1 = surface.origin + extentX;
        const glm::vec3 c2 = surface.origin + extentY;
        const glm::vec3 c3 = surface.origin + extentX + extentY;
        const glm::vec3 lo(std::min({c0.x, c1.x, c2.x, c3.x}), std::min({c0.y, c1.y, c2.y, c3.y}),
                           surface.minHeight - 2.0f);
        const glm::vec3 hi(std::max({c0.x, c1.x, c2.x, c3.x}), std::max({c0.y, c1.y, c2.y, c3.y}),
                           surface.maxHeight + 2.0f);
        if (!frustum.intersectsAABB(lo, hi)) continue;
        VkPipeline want = client ? reactiveClientPipeline_ : reactiveTracedPipeline_;
        if (want != bound) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, want);
            bound = want;
        }
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &offset);
        vkCmdBindIndexBuffer(cmd, surface.indexBuffer, 0, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cmd, static_cast<uint32_t>(surface.indexCount), 1, 0, 0, 0);
    }
}

}  // namespace rendering
}  // namespace wowee
