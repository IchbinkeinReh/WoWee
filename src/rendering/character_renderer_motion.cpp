// The units' part of the motion pass a temporal upscaler reads
// (MotionVectorPass): every unit drawn opaque this frame whose transform or
// pose changed, drawn again with both frames' transform and bones.

#include <cstring>

#include "core/frame_profiler.hpp"
#include "core/logger.hpp"
#include "rendering/character_renderer.hpp"
#include "rendering/frustum.hpp"
#include "rendering/m2_section_visibility.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/vk_utils.hpp"

namespace wowee {
namespace rendering {

namespace {

// The unit's vertex (CharVertexGPU, character_renderer.cpp, which asserts
// these): position at 0, bone weights as bytes at 12, bone indices at 16.
constexpr uint32_t kCharVertexStride = 64;
constexpr uint32_t kCharWeightsOffset = 12;
constexpr uint32_t kCharIndicesOffset = 16;

// An entry: camera-relative model, previous model, then the meta matrix whose
// first column carries (previous bones' index, their count) as integer bits
// (motion_character.vert.glsl), then the previous bones.
constexpr uint32_t kEntryMatrices = 3;

bool drawnFaded(float opacity, float kitAlpha, float cameraAlpha) {
    return opacity * kitAlpha * cameraAlpha < 0.999f;
}

}  // namespace

void CharacterRenderer::forgetMotion() {
    motionTracks_.clear();
    motionRing_.releaseBuffers();
}

void CharacterRenderer::releaseMotion() {
    motionTracks_.clear();
    if (!vkCtx_) return;
    motionObject_.release(vkCtx_->getDevice());
    motionRing_.shutdown();
}

void CharacterRenderer::recordMotion(const MotionDrawContext& ctx) {
    if (!vkCtx_ || instances.empty() || !boneSetLayout_) return;
    if (!motionObject_.builtFor(ctx.renderPass)) {
        if (!motionRing_.layout() && !motionRing_.initialize(vkCtx_, VK_SHADER_STAGE_VERTEX_BIT)) return;
        // The frame, this instance's bones, the ring of both frames' matrices;
        // the entry's index pushed.
        const VkDescriptorSetLayout sets[3] = {ctx.frameLayout, boneSetLayout_, motionRing_.layout()};
        if (!motionObject_.ensureLayout(vkCtx_->getDevice(), sets, 3, sizeof(int32_t))) return;
        VkVertexInputBindingDescription binding{0, kCharVertexStride, VK_VERTEX_INPUT_RATE_VERTEX};
        const std::vector<VkVertexInputAttributeDescription> skinned = {
            {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 0},
            {.location = 1, .binding = 0, .format = VK_FORMAT_R8G8B8A8_UNORM, .offset = kCharWeightsOffset},
            {.location = 2, .binding = 0, .format = VK_FORMAT_R8G8B8A8_UINT, .offset = kCharIndicesOffset},
        };
        if (!motionObject_.build(vkCtx_, ctx.renderPass, "assets/shaders/motion_character.vert.spv", binding, skinned))
            return;
    }

    const uint64_t frame = ctx.frameNumber;
    const int ring = static_cast<int>(boneFrame_ % CharacterInstance::kBoneRing);
    const glm::vec3 camPos(ctx.cameraPos);
    Frustum frustum;
    frustum.extractFromMatrix(ctx.viewProj);
    const float renderRadiusSq = drawRadiusSq();

    struct Draw {
        MotionTrack* track;
        CharacterInstance* inst;
        glm::mat4 model;
        glm::mat4 prevModel;
        bool prevBonesTracked;
    };
    std::vector<Draw> draws;
    // The tracks whose bones differ from this frame's pose, and so take it
    // once the entries have read them. Map entries stay put while others are
    // added, so the pointers hold.
    std::vector<std::pair<MotionTrack*, const CharacterInstance*>> bonesDue;
    uint32_t matrices = 0;
    {
    WOWEE_PROFILE_SCOPE("motion vectors: units, select", Cpu);
    for (auto& [id, instance] : instances) {
        // What the opaque pass drew this frame: a candidate, not see-through,
        // its bones written into this frame's buffer.
        // The cheap tests first: a unit whose bones this frame did not write
        // was drawn by nothing, and most of a city's are out of view.
        const int numBones = std::min(static_cast<int>(instance.boneMatrices.size()), MAX_BONES);
        if (numBones <= 0 || !instance.boneSet[ring] || instance.boneWritten[ring] != boneFrame_) continue;
        if (drawnFaded(instance.opacity, instance.kitAlpha, instance.cameraAlpha)) continue;
        if (!isDrawCandidate(instance, camPos, frustum, renderRadiusSq)) continue;
        const glm::mat4 model = instance.hasOverrideModelMatrix ? instance.overrideModelMatrix : getModelMatrix(instance);
        auto [it, fresh] = motionTracks_.try_emplace(id);
        MotionTrack& track = it->second;
        const bool known = !fresh && !ctx.historyCut && track.frame + 1 == frame;
        const size_t bytes = static_cast<size_t>(numBones) * sizeof(glm::mat4);
        const bool sameBones = track.bones.size() == static_cast<size_t>(numBones) &&
                               std::memcmp(track.bones.data(), instance.boneMatrices.data(), bytes) == 0;
        if (known && (track.model != model || !sameBones)) {
            draws.push_back({&track, &instance, model, track.model, track.bones.size() == static_cast<size_t>(numBones)});
            matrices += kEntryMatrices + static_cast<uint32_t>(numBones);
        }
        track.frame = frame;
        track.model = model;
        if (!sameBones) bonesDue.emplace_back(&track, &instance);
    }
    }

    glm::mat4* data = matrices ? motionRing_.reserve(ctx.frameSlot, matrices) : nullptr;
    VkCommandBuffer cmd = ctx.cmd;
    if (data) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, motionObject_.pipeline);
        const VkDescriptorSet ringSet = motionRing_.set(ctx.frameSlot);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, motionObject_.layout, 0, 1, &ctx.frameSet, 0, nullptr);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, motionObject_.layout, 2, 1, &ringSet, 0, nullptr);
    }
    uint32_t cursor = 0;
    for (const Draw& d : draws) {
        if (!data) break;
        CharacterInstance& instance = *d.inst;
        const int numBones = std::min(static_cast<int>(instance.boneMatrices.size()), MAX_BONES);
        const MotionTrack& track = *d.track;
        const int32_t entry = static_cast<int32_t>(cursor);
        data[cursor + 0] = motion_history::cameraRelative(d.model, ctx.cameraPos);
        data[cursor + 1] = motion_history::cameraRelative(d.prevModel, ctx.cameraPos);
        glm::mat4 meta(0.0f);
        const int32_t m[4] = {static_cast<int32_t>(cursor + kEntryMatrices), numBones, 0, 0};
        std::memcpy(&meta[0][0], m, sizeof(m));
        data[cursor + 2] = meta;
        const glm::mat4* prev = d.prevBonesTracked ? track.bones.data() : instance.boneMatrices.data();
        std::memcpy(&data[cursor + kEntryMatrices], prev, static_cast<size_t>(numBones) * sizeof(glm::mat4));
        cursor += kEntryMatrices + static_cast<uint32_t>(numBones);

        const M2ModelGPU& gpuModel = *instance.cachedModel;
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, motionObject_.layout, 1, 1, &instance.boneSet[ring], 0,
                                nullptr);
        vkCmdPushConstants(cmd, motionObject_.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(entry), &entry);
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &gpuModel.vertexBuffer, &offset);
        vkCmdBindIndexBuffer(cmd, gpuModel.indexBuffer, 0, VK_INDEX_TYPE_UINT16);
        const auto& model = gpuModel.data();
        if (model.batches.empty()) {
            vkCmdDrawIndexed(cmd, gpuModel.indexCount, 1, 0, 0, 0);
            continue;
        }
        // The opaque pass's batches (renderPass): its sections, no blended
        // layer; the shader keeps only what the depth buffer shows of them.
        bool filter = !instance.activeGeosets.empty();
        if (filter) {
            bool any = false;
            for (const auto& batch : model.batches) {
                if (instance.activeGeosets.count(batch.submeshId)) { any = true; break; }
            }
            filter = any;
        }
        // Batches that follow each other in the index buffer go as one draw:
        // the pass writes only motion, so their materials make no difference.
        uint32_t runStart = 0, runCount = 0;
        for (const auto& batch : model.batches) {
            const uint16_t blend =
                batch.materialIndex < model.materials.size() ? model.materials[batch.materialIndex].blendMode : 0;
            if (blend >= 2 || batch.indexCount == 0) continue;
            if (filter) {
                if (!instance.activeGeosets.count(batch.submeshId)) continue;
            } else if (m2UnfilteredSectionHidden(gpuModel.dressedByCharacterComponent, batch.submeshId)) {
                continue;
            }
            if (runCount > 0 && runStart + runCount == batch.indexStart) {
                runCount += batch.indexCount;
                continue;
            }
            if (runCount > 0) vkCmdDrawIndexed(cmd, runCount, 1, runStart, 0, 0);
            runStart = batch.indexStart;
            runCount = batch.indexCount;
        }
        if (runCount > 0) vkCmdDrawIndexed(cmd, runCount, 1, runStart, 0, 0);
    }

    // This frame's poses into the tracks, for the next frame.
    // Those whose pose did not change already hold it.
    WOWEE_PROFILE_SCOPE("motion vectors: units, keep poses", Cpu);
    for (auto& [track, instance] : bonesDue) {
        const int numBones = std::min(static_cast<int>(instance->boneMatrices.size()), MAX_BONES);
        track->bones.assign(instance->boneMatrices.begin(), instance->boneMatrices.begin() + numBones);
    }
    if ((frame & 255u) == 0) {
        for (auto it = motionTracks_.begin(); it != motionTracks_.end();) {
            it = (it->second.frame + 256 < frame) ? motionTracks_.erase(it) : std::next(it);
        }
    }
}

}  // namespace rendering
}  // namespace wowee
