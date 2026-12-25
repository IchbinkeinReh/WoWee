// The doodads' part of the motion pass a temporal upscaler reads
// (MotionVectorPass): what moved, drawn again with both frames' transform and
// bones, and the particles' share of the reactive mask.

#include <cstring>

#include "core/logger.hpp"
#include "rendering/depth_convention.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/vk_utils.hpp"

namespace wowee {
namespace rendering {

namespace {

// An entry: camera-relative model, previous model, then the meta matrix whose
// first column carries (bone base, previous bones' index, bone count, skinned)
// as integer bits (motion_m2.vert.glsl).
constexpr uint32_t kEntryMatrices = 3;

glm::mat4 metaOf(int32_t boneBase, int32_t prevBones, int32_t boneCount, int32_t skinned) {
    glm::mat4 m(0.0f);
    const int32_t v[4] = {boneBase, prevBones, boneCount, skinned};
    std::memcpy(&m[0][0], v, sizeof(v));
    return m;
}

}  // namespace

void M2Renderer::forgetMotion() {
    for (M2Instance& inst : instances) inst.motion = {};
    motionDraws_.clear();
    motionDraws_.shrink_to_fit();
    motionBonesDue_.clear();
    motionBonesDue_.shrink_to_fit();
    motionRing_.releaseBuffers();
}

void M2Renderer::releaseMotion() {
    for (M2Instance& inst : instances) inst.motion = {};
    motionDraws_.clear();
    motionBonesDue_.clear();
    if (!vkCtx_) return;
    VkDevice device = vkCtx_->getDevice();
    motionObject_.release(device);
    destroy(device, particleReactivePipeline_);
    motionRing_.shutdown();
}

bool M2Renderer::buildMotionPipelines(const MotionDrawContext& ctx) {
    if (motionObject_.builtFor(ctx.renderPass)) return true;
    VkDevice device = vkCtx_->getDevice();
    destroy(device, particleReactivePipeline_);
    if (!motionRing_.layout() && !motionRing_.initialize(vkCtx_, VK_SHADER_STAGE_VERTEX_BIT)) return false;
    // The frame, the frame slot's bones, the ring of both frames' matrices;
    // the entry's index pushed.
    const VkDescriptorSetLayout sets[3] = {ctx.frameLayout, boneSetLayout_, motionRing_.layout()};
    if (!motionObject_.ensureLayout(device, sets, 3, sizeof(int32_t))) return false;
    // The doodad's vertex: 72 bytes, position at 0, bone weights at 40,
    // bone indices (as floats) at 56 - the opaque pipeline's (m2_renderer.cpp).
    VkVertexInputBindingDescription binding{0, 18 * sizeof(float), VK_VERTEX_INPUT_RATE_VERTEX};
    const std::vector<VkVertexInputAttributeDescription> skinned = {
        {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 0},
        {.location = 3, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 10 * sizeof(float)},
        {.location = 4, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 14 * sizeof(float)},
    };
    if (!motionObject_.build(vkCtx_, ctx.renderPass, "assets/shaders/motion_m2.vert.spv", binding, skinned))
        return false;

    // The particles' mask, with their own vertex shader and layout.
    VkShaderModule pVert, pFrag;
    if (particlePipelineLayout_ && pVert.loadFromFile(device, "assets/shaders/m2_particle.vert.spv") &&
        pFrag.loadFromFile(device, "assets/shaders/motion_particle_reactive.frag.spv")) {
        VkVertexInputBindingDescription pBind{0, kParticleVertexFloats * sizeof(float), VK_VERTEX_INPUT_RATE_INSTANCE};
        const std::vector<VkVertexInputAttributeDescription> pAttrs = particleVertexAttributes();
        particleReactivePipeline_ = PipelineBuilder()
                                        .setShaders(pVert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                                                    pFrag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
                                        .setVertexInput({pBind}, pAttrs)
                                        .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP)
                                        .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
                                        .setDepthTest(true, false, depth::kNearerOrEqual)
                                        .setColorBlendAttachments(motionReactiveBlends())
                                        .setMultisample(VK_SAMPLE_COUNT_1_BIT)
                                        .setLayout(particlePipelineLayout_)
                                        .setRenderPass(ctx.renderPass)
                                        .setDynamicStates(viewportAndScissorDynamic())
                                        .build(device, vkCtx_->getPipelineCache());
    }
    return true;
}

void M2Renderer::recordMotion(const MotionDrawContext& ctx) {
    if (!initialized_ || !vkCtx_ || skyMode_) return;
    if (!buildMotionPipelines(ctx)) return;
    const uint64_t frame = ctx.frameNumber;
    const uint32_t slot = ctx.frameSlot;

    // What moved since the previous frame, among what this frame drew opaque.
    // Most did not: for those this is a compare and the transform kept.
    motionDraws_.clear();
    motionBonesDue_.clear();
    uint32_t matrices = 0;
    // And the faded instances the transparent pass draws whole, blended by
    // their fade (drawnFaded): their opaque layers write depth there as here.
    motionVisible_.assign(sortedVisible_.begin(), sortedVisible_.end());
    for (const auto& e : transparentVisible_) {
        if (e.index < instances.size() && drawnFaded(instances[e.index], e.distSq)) motionVisible_.push_back(e);
    }
    for (const auto& e : motionVisible_) {
        if (e.index >= instances.size()) continue;
        M2Instance& inst = instances[e.index];
        if (!inst.cachedModel) continue;
        const M2ModelGPU& model = *inst.cachedModel;
        if (!model.vertexBuffer || !model.indexBuffer) continue;
        if (skipGroundDetail_ && model.isGroundDetail) continue;
        const glm::mat4 drawn = inst.drawMatrix();
        const bool skinned = model.hasAnimation && !model.disableAnimation && !inst.boneMatrices.empty() &&
                             inst.megaBoneOffset != 0 && megaBoneSet_[slot] != VK_NULL_HANDLE;
        M2Instance::MotionTrack& track = inst.motion;
        const bool fresh = track.frame == 0;
        const bool known = !fresh && !ctx.historyCut && track.frame + 1 == frame;
        const bool bonesStale = track.bonesStep != inst.posedStep || track.bones.size() != inst.boneMatrices.size();
        const bool posed = skinned && (fresh || bonesStale);
        if (known && (posed || track.model != drawn)) {
            MotionDraw d;
            d.index = e.index;
            d.prevModel = track.model;
            d.prevBonesTracked = posed && track.bones.size() == inst.boneMatrices.size();
            motionDraws_.push_back(d);
            matrices += kEntryMatrices + (skinned ? static_cast<uint32_t>(inst.boneMatrices.size()) : 0u);
        }
        // Kept for the next frame. The previous bones are copied out before
        // they are replaced, below, once the entries are written.
        track.frame = frame;
        track.model = drawn;
        if (!inst.boneMatrices.empty() && bonesStale) motionBonesDue_.push_back(e.index);
    }

    // The entries, then this frame's transform and bones into the tracks.
    glm::mat4* data = matrices ? motionRing_.reserve(slot, matrices) : nullptr;
    uint32_t cursor = 0;
    std::vector<int32_t>& entries = motionEntries_;
    entries.clear();
    for (const MotionDraw& d : motionDraws_) {
        M2Instance& inst = instances[d.index];
        const M2ModelGPU& model = *inst.cachedModel;
        const bool skinned = model.hasAnimation && !model.disableAnimation && !inst.boneMatrices.empty() &&
                             inst.megaBoneOffset != 0 && megaBoneSet_[slot] != VK_NULL_HANDLE;
        const uint32_t boneCount = skinned ? static_cast<uint32_t>(inst.boneMatrices.size()) : 0u;
        const M2Instance::MotionTrack& track = inst.motion;
        if (data) {
            const int32_t entry = static_cast<int32_t>(cursor);
            data[cursor + 0] = motion_history::cameraRelative(inst.drawMatrix(), ctx.cameraPos);
            data[cursor + 1] = motion_history::cameraRelative(d.prevModel, ctx.cameraPos);
            data[cursor + 2] = metaOf(static_cast<int32_t>(inst.megaBoneOffset), static_cast<int32_t>(cursor + 3),
                                      static_cast<int32_t>(boneCount), skinned ? 1 : 0);
            if (boneCount) {
                const std::vector<glm::mat4>& prev = d.prevBonesTracked ? track.bones : inst.boneMatrices;
                std::memcpy(&data[cursor + 3], prev.data(), boneCount * sizeof(glm::mat4));
            }
            cursor += kEntryMatrices + boneCount;
            entries.push_back(entry);
        } else {
            entries.push_back(-1);
        }
    }
    // The tracks of everything posed anew this frame take its bones now.
    for (const uint32_t index : motionBonesDue_) {
        M2Instance& inst = instances[index];
        M2Instance::MotionTrack& track = inst.motion;
        if (track.bonesStep != inst.posedStep || track.bones.size() != inst.boneMatrices.size()) {
            track.bones = inst.boneMatrices;
            track.bonesStep = inst.posedStep;
        }
    }
    // The bones of instances not seen for a while are given back.
    if ((frame & 255u) == 0) {
        for (M2Instance& inst : instances) {
            if (inst.motion.frame + 256 < frame && !inst.motion.bones.empty()) {
                inst.motion.bones = {};
                inst.motion.bonesStep = 0;
            }
        }
    }

    VkCommandBuffer cmd = ctx.cmd;
    if (!motionDraws_.empty() && data && motionObject_.pipeline) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, motionObject_.pipeline);
        VkDescriptorSet bones = megaBoneSet_[slot];
        const VkDescriptorSet ring = motionRing_.set(slot);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, motionObject_.layout, 0, 1, &ctx.frameSet, 0, nullptr);
        if (bones) vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, motionObject_.layout, 1, 1, &bones, 0, nullptr);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, motionObject_.layout, 2, 1, &ring, 0, nullptr);
        const M2ModelGPU* bound = nullptr;
        for (size_t i = 0; i < motionDraws_.size(); ++i) {
            if (entries[i] < 0) continue;
            const M2Instance& inst = instances[motionDraws_[i].index];
            const M2ModelGPU& model = *inst.cachedModel;
            // A skinned entry needs the bone set; without it the entry says unskinned.
            if (&model != bound) {
                VkDeviceSize offset = 0;
                vkCmdBindVertexBuffers(cmd, 0, 1, &model.vertexBuffer, &offset);
                vkCmdBindIndexBuffer(cmd, model.indexBuffer, 0, VK_INDEX_TYPE_UINT16);
                bound = &model;
            }
            vkCmdPushConstants(cmd, motionObject_.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(int32_t), &entries[i]);
            for (const auto& batch : model.batches) {
                // The opaque pass's batches (renderOpaque); the shader keeps
                // only what the depth buffer shows of them.
                if (batch.indexCount == 0 || batch.batchOpacity < 0.01f || batch.blendMode >= 2) continue;
                vkCmdDrawIndexed(cmd, batch.indexCount, 1, batch.indexStart, 0, 0);
            }
        }
    }

    // The particles' share of the reactive mask, this frame's runs.
    if (particleReactivePipeline_ && ctx.perFrameSet && particleRunsStep_ == boneStepCount_ &&
        !particleRuns_.empty()) {
        const uint32_t vbSlot = vkCtx_->getCurrentFrame() % kDynamicVBSlots;
        if (m2ParticleVB_[vbSlot]) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, particleReactivePipeline_);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, particlePipelineLayout_, 0, 1,
                                    &ctx.perFrameSet, 0, nullptr);
            VkDeviceSize vbOffset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &m2ParticleVB_[vbSlot], &vbOffset);
            VkDescriptorSet boundSet = VK_NULL_HANDLE;
            for (const ParticleRun& run : particleRuns_) {
                if (run.count == 0 || !run.group || !run.group->preAllocSet) continue;
                const ParticleGroup& group = *run.group;
                if (group.preAllocSet != boundSet) {
                    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, particlePipelineLayout_, 1, 1,
                                            &group.preAllocSet, 0, nullptr);
                    boundSet = group.preAllocSet;
                }
                struct { float tileX, tileY; int alphaKey; int lit; int fogMode; } pc = {
                    .tileX = static_cast<float>(group.tilesX), .tileY = static_cast<float>(group.tilesY),
                    .alphaKey = group.blendType == 1 ? 1 : 0, .lit = group.lit, .fogMode = group.fogMode};
                vkCmdPushConstants(cmd, particlePipelineLayout_,
                                   VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
                vkCmdDraw(cmd, 4, run.count, 0, run.first);
            }
        }
    }
}

}  // namespace rendering
}  // namespace wowee
