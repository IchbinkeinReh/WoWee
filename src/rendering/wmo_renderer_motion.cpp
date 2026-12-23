// The buildings' part of the motion pass a temporal upscaler reads
// (MotionVectorPass): a ship, a zeppelin or a lift drawn this frame that moved
// since the previous one, again with both frames' transform.

#include "core/logger.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/vk_utils.hpp"
#include "rendering/wmo_renderer.hpp"
#include "rendering/wmo_vertex.hpp"

namespace wowee {
namespace rendering {

void WMORenderer::forgetMotion() { motionTracks_.clear(); }

void WMORenderer::releaseMotion() {
    motionTracks_.clear();
    if (vkCtx_) motionObject_.release(vkCtx_->getDevice());
}

void WMORenderer::recordMotion(const MotionDrawContext& ctx) {
    if (!vkCtx_ || instances.empty()) return;
    // The draw lists are this frame's only if render() made them since the
    // last motion pass.
    if (renderSerial_ == motionSeenSerial_) return;
    motionSeenSerial_ = renderSerial_;
    if (!motionObject_.builtFor(ctx.renderPass)) {
        // Both frames' transform, camera-relative, as push constants.
        if (!motionObject_.ensureLayout(vkCtx_->getDevice(), &ctx.frameLayout, 1, 2 * sizeof(glm::mat4))) return;
        const VkVertexInputBindingDescription binding = perVertexBinding(sizeof(WMOVertex));
        const std::vector<VkVertexInputAttributeDescription> position = {
            {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT,
             .offset = static_cast<uint32_t>(offsetof(WMOVertex, position))},
        };
        if (!motionObject_.build(vkCtx_, ctx.renderPass, "assets/shaders/motion_wmo.vert.spv", binding, position))
            return;
    }

    const uint64_t frame = ctx.frameNumber;
    VkCommandBuffer cmd = ctx.cmd;
    bool bound = false;
    for (const auto& dl : drawLists_) {
        if (dl.instanceIndex >= instances.size() || dl.model == nullptr || dl.visibleGroups.empty()) continue;
        const auto& instance = instances[dl.instanceIndex];
        const glm::mat4 drawn = instance.drawMatrix();
        auto [it, fresh] = motionTracks_.try_emplace(instance.id);
        MotionTrack& track = it->second;
        const bool known = !fresh && !ctx.historyCut && track.frame + 1 == frame;
        const glm::mat4 prev = track.model;
        track.frame = frame;
        track.model = drawn;
        if (!known || prev == drawn) continue;

        if (!bound) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, motionObject_.pipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, motionObject_.layout, 0, 1, &ctx.frameSet, 0,
                                    nullptr);
            bound = true;
        }
        const glm::mat4 push[2] = {motion_history::cameraRelative(drawn, ctx.cameraPos),
                                   motion_history::cameraRelative(prev, ctx.cameraPos)};
        vkCmdPushConstants(cmd, motionObject_.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(push), push);
        const ModelData& model = *dl.model;
        for (uint32_t gi : dl.visibleGroups) {
            if (gi >= model.groups.size()) continue;
            const auto& group = model.groups[gi];
            if ((group.groupFlags & 0x4000000) || group.neverReached) continue;
            if (group.vertexBuffer == VK_NULL_HANDLE || group.indexBuffer == VK_NULL_HANDLE) continue;
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &group.vertexBuffer, &offset);
            vkCmdBindIndexBuffer(cmd, group.indexBuffer, 0, VK_INDEX_TYPE_UINT16);
            for (const auto& mb : group.mergedBatches) {
                if (mb.isTransparent || !mb.materialSet) continue;
                for (const auto& dr : mb.draws) {
                    if (dr.indexCount) vkCmdDrawIndexed(cmd, dr.indexCount, 1, dr.firstIndex, 0, 0);
                }
            }
        }
    }
    if ((frame & 255u) == 0) {
        for (auto mit = motionTracks_.begin(); mit != motionTracks_.end();) {
            mit = (mit->second.frame + 256 < frame) ? motionTracks_.erase(mit) : std::next(mit);
        }
    }
}

}  // namespace rendering
}  // namespace wowee
