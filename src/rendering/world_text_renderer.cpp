#include "rendering/world_text_renderer.hpp"

#include "core/logger.hpp"
#include "rendering/depth_convention.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/vk_utils.hpp"
#include "rendering/world_text_order.hpp"

#include <imgui.h>

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace wowee::rendering {

namespace {
constexpr const char* kVert = "assets/shaders/world_text.vert.spv";
constexpr const char* kFrag = "assets/shaders/world_text.frag.spv";
constexpr const char* kOverlayVert = "assets/shaders/world_text_overlay.vert.spv";
constexpr const char* kOverlayFrag = "assets/shaders/world_text_overlay.frag.spv";
constexpr const char* kRestoreFrag = "assets/shaders/world_text_restore.frag.spv";
constexpr const char* kRestoreFragMs = "assets/shaders/world_text_restore_ms.frag.spv";

/// world_text_overlay.vert/.frag's push constants.
struct OverlayPush {
    glm::mat4 projection;   // unjittered
    glm::vec4 depthScale;   // render / display size (x, y), depth tolerance (z)
};
// A name lies on its anchor's depth while the scene's depth is of a jittered
// frame and a coarser grid: a hair of slack, relative to the reversed depth,
// so a name is not eaten by the ground it stands over.
constexpr float kDepthTolerance = 0.002f;
}  // namespace

WorldTextRenderer::~WorldTextRenderer() { shutdown(); }

bool WorldTextRenderer::initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout) {
    if (!ctx) return false;
    if (vkCtx_) return true;
    vkCtx_ = ctx;
    perFrameLayout_ = perFrameLayout;
    VkDevice device = vkCtx_->getDevice();

    // The interface's texture sets are made against ImGui's layout - one
    // combined image sampler at binding 0, for the fragment stage - and a
    // layout defined the same way is compatible with them, so the font's own
    // set binds here as it is.
    VkDescriptorSetLayoutBinding sampler{};
    sampler.binding = 0;
    sampler.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    sampler.descriptorCount = 1;
    sampler.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    textureLayout_ = createDescriptorSetLayout(device, {sampler});
    if (textureLayout_ == VK_NULL_HANDLE) {
        shutdown();
        return false;
    }
    pipelineLayout_ = createPipelineLayout(device, {perFrameLayout_, textureLayout_});
    if (pipelineLayout_ == VK_NULL_HANDLE) {
        shutdown();
        return false;
    }
    buildPipeline();
    if (pipeline_ == VK_NULL_HANDLE) {
        shutdown();
        return false;
    }

    // The after-upscale variant. Not fatal: without it the names stay in the
    // scene, as they are without an upscaler.
    VkDescriptorSetLayoutBinding depthBinding = sampler;
    depthLayout_ = createDescriptorSetLayout(device, {depthBinding});
    VkPushConstantRange push{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(OverlayPush)};
    if (depthLayout_) overlayLayout_ = createPipelineLayout(device, {perFrameLayout_, textureLayout_, depthLayout_}, {push});
    // A set a frame after the upscaler, and two for the names given back
    // over the eye's exposure: the depth, which can be another in the same
    // frame, and the frame before the exposure.
    if (depthLayout_) {
        restoreLayout_ =
            createPipelineLayout(device, {perFrameLayout_, textureLayout_, depthLayout_, depthLayout_}, {push});
    }
    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 * kFrames};
    VkDescriptorPoolCreateInfo poolInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = 3 * kFrames;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;
    if (overlayLayout_ && vkCreateDescriptorPool(device, &poolInfo, nullptr, &depthPool_) == VK_SUCCESS) {
        VkDescriptorSetLayout layouts[kFrames];
        for (auto& l : layouts) l = depthLayout_;
        VkDescriptorSetAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = depthPool_;
        ai.descriptorSetCount = kFrames;
        ai.pSetLayouts = layouts;
        if (vkAllocateDescriptorSets(device, &ai, depthSet_) != VK_SUCCESS) {
            for (auto& set : depthSet_) set = VK_NULL_HANDLE;
        }
        if (vkAllocateDescriptorSets(device, &ai, exposureDepthSet_) != VK_SUCCESS) {
            for (auto& set : exposureDepthSet_) set = VK_NULL_HANDLE;
        }
        if (vkAllocateDescriptorSets(device, &ai, frameBeforeSet_) != VK_SUCCESS) {
            for (auto& set : frameBeforeSet_) set = VK_NULL_HANDLE;
        }
    }
    VkSamplerCreateInfo nearest{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    nearest.magFilter = nearest.minFilter = VK_FILTER_NEAREST;
    nearest.addressModeU = nearest.addressModeV = nearest.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    depthSampler_ = vkCtx_->getOrCreateSampler(nearest);
    buildOverlayPipeline();
    for (uint32_t f = 0; f < kFrames; ++f) {
        AllocatedBuffer buf = createBuffer(vkCtx_->getAllocator(), kRegions * kMaxVertices * sizeof(Vertex),
                                           VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VMA_MEMORY_USAGE_CPU_TO_GPU);
        vertexBuffer_[f] = buf.buffer;
        vertexAlloc_[f] = buf.allocation;
        vertexMapped_[f] = buf.info.pMappedData;
        if (!vertexBuffer_[f] || !vertexMapped_[f]) {
            shutdown();
            return false;
        }
    }
    return true;
}

/// Alpha blended, depth tested and written, both sides: a world string batch.
/// The alpha reference of 1 is the fragment shader's discard.
void WorldTextRenderer::buildPipeline() {
    VkDevice device = vkCtx_->getDevice();
    auto shaders = loadShaderPair(device, kVert, kFrag, "world text");
    if (!shaders) return;
    const std::vector<VkVertexInputAttributeDescription> attributes = {
        {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT,
         .offset = static_cast<uint32_t>(offsetof(Vertex, anchor))},
        {.location = 1, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT,
         .offset = static_cast<uint32_t>(offsetof(Vertex, offset))},
        {.location = 2, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT,
         .offset = static_cast<uint32_t>(offsetof(Vertex, uv))},
        {.location = 3, .binding = 0, .format = VK_FORMAT_R8G8B8A8_UNORM,
         .offset = static_cast<uint32_t>(offsetof(Vertex, colour))},
    };
    pipeline_ = PipelineBuilder()
        .setShaders(shaders.vertStage, shaders.fragStage)
        .setVertexInput({tightVertexBinding(sizeof(Vertex))}, attributes)
        .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
        .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
        .setDepthTest(true, true, depth::kNearerOrEqual)
        .setColorBlendAttachment(PipelineBuilder::blendAlpha())
        .setMultisample(targetPass_ ? targetSamples_ : vkCtx_->getMsaaSamples())
        .setLayout(pipelineLayout_)
        .setRenderPass(targetPass_ ? targetPass_ : vkCtx_->getImGuiRenderPass())
        .setDynamicStates(viewportAndScissorDynamic())
        .build(device, vkCtx_->getPipelineCache());
    builtFor_ = targetPass_;
}

/// The same over the upscaler's output: the overlay pass, one sample, no
/// depth attachment - the fragment shader tests against the scene's depth.
void WorldTextRenderer::buildOverlayPipeline() {
    if (!overlayLayout_) return;
    overlayPipeline_ = buildOverlayVariant(kOverlayFrag, overlayLayout_, "world text after upscaling");
    if (restoreLayout_) {
        restorePipeline_ = buildOverlayVariant(kRestoreFrag, restoreLayout_, "world text over the exposure");
        restorePipelineMs_ =
            buildOverlayVariant(kRestoreFragMs, restoreLayout_, "world text over the exposure, multisampled depth");
    }
}

VkPipeline WorldTextRenderer::buildOverlayVariant(const char* fragment, VkPipelineLayout layout, const char* what) {
    VkDevice device = vkCtx_->getDevice();
    auto shaders = loadShaderPair(device, kOverlayVert, fragment, what);
    if (!shaders) return VK_NULL_HANDLE;
    const std::vector<VkVertexInputAttributeDescription> attributes = {
        {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT,
         .offset = static_cast<uint32_t>(offsetof(Vertex, anchor))},
        {.location = 1, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT,
         .offset = static_cast<uint32_t>(offsetof(Vertex, offset))},
        {.location = 2, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT,
         .offset = static_cast<uint32_t>(offsetof(Vertex, uv))},
        {.location = 3, .binding = 0, .format = VK_FORMAT_R8G8B8A8_UNORM,
         .offset = static_cast<uint32_t>(offsetof(Vertex, colour))},
    };
    return PipelineBuilder()
        .setShaders(shaders.vertStage, shaders.fragStage)
        .setVertexInput({tightVertexBinding(sizeof(Vertex))}, attributes)
        .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
        .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
        .setNoDepthTest()
        .setColorBlendAttachment(PipelineBuilder::blendAlpha())
        .setMultisample(VK_SAMPLE_COUNT_1_BIT)
        .setLayout(layout)
        .setRenderPass(vkCtx_->getOverlayClearRenderPass())
        .setDynamicStates(viewportAndScissorDynamic())
        .build(device, vkCtx_->getPipelineCache());
}

void WorldTextRenderer::shutdown() {
    if (!vkCtx_) return;
    VkDevice device = vkCtx_->getDevice();
    for (uint32_t f = 0; f < kFrames; ++f) {
        destroy(vkCtx_->getAllocator(), vertexBuffer_[f], vertexAlloc_[f]);
        vertexMapped_[f] = nullptr;
    }
    destroyPipeline(device, pipeline_, pipelineLayout_);
    destroy(device, restorePipelineMs_);
    destroyPipeline(device, restorePipeline_, restoreLayout_);
    destroyPipeline(device, overlayPipeline_, overlayLayout_);
    destroy(device, depthPool_);  // frees the sets
    for (auto& set : depthSet_) set = VK_NULL_HANDLE;
    for (auto& set : exposureDepthSet_) set = VK_NULL_HANDLE;
    for (auto& set : frameBeforeSet_) set = VK_NULL_HANDLE;
    for (auto& half : drawnAfterLiquid_) half = {};
    depthSampler_ = VK_NULL_HANDLE;  // VkContext's sampler cache owns it
    destroy(device, depthLayout_);
    destroy(device, textureLayout_);
    vkCtx_ = nullptr;
    triangles_.clear();
    runs_.clear();
    texture_ = nullptr;
}

void WorldTextRenderer::recreatePipelines() {
    if (!vkCtx_) return;
    destroy(vkCtx_->getDevice(), pipeline_);
    buildPipeline();
    destroy(vkCtx_->getDevice(), overlayPipeline_);
    destroy(vkCtx_->getDevice(), restorePipeline_);
    destroy(vkCtx_->getDevice(), restorePipelineMs_);
    buildOverlayPipeline();
}

void WorldTextRenderer::setText(std::vector<Vertex> triangles, ImTextureData* texture, std::vector<Run> runs,
                                size_t beforeLiquid) {
    triangles_ = std::move(triangles);
    runs_ = std::move(runs);
    blocks_.clear();
    farthestFirst_.clear();
    texture_ = texture;
    textFrame_ = ImGui::GetFrameCount();
    beforeLiquid_ = beforeLiquid;
    ++textId_;
    drawnBefore_ = drawnAfter_ = false;
}

void WorldTextRenderer::swapText(std::vector<Vertex>& triangles, ImTextureData* texture, std::vector<Run>& runs,
                                 size_t beforeLiquid, std::vector<world_text_order::Block>* blocks) {
    triangles_.swap(triangles);
    runs_.swap(runs);
    if (blocks) {
        blocks_.swap(*blocks);
        farthestFirst_ = world_text_order::farthestFirst(blocks_);
    } else {
        blocks_.clear();
        farthestFirst_.clear();
    }
    texture_ = texture;
    textFrame_ = ImGui::GetFrameCount();
    beforeLiquid_ = beforeLiquid;
    ++textId_;
    drawnBefore_ = drawnAfter_ = false;
}

void WorldTextRenderer::followUnits(const std::function<bool(uint64_t, glm::vec3&)>& drawnAt) {
    for (Run& run : runs_) {
        glm::vec3 now;
        if (run.guid == 0 || !drawnAt(run.guid, now)) continue;
        const glm::vec3 moved = now - run.base;
        if (moved == glm::vec3(0.0f)) continue;
        const size_t end = std::min(run.first + run.count, triangles_.size());
        for (size_t i = run.first; i < end; ++i) triangles_[i].anchor += moved;
        run.base = now;
        // Staged before it moved: stage it again.
        for (auto& regions : stagedId_)
            for (uint64_t& id : regions) id = 0;
    }
}

WorldTextRenderer::Staged WorldTextRenderer::stageText(VkDescriptorSet& fontTexture, WorldTextWhen when,
                                                      WorldTextSide side, uint32_t region) {
    // Text laid out by the interface frame before this one: the interface
    // begins its frame before the world is drawn and lays the names out
    // after, so the scene draws what the last frame laid out. A new frame
    // frees only textures the backend destroyed in the one before, and the
    // last frame's names were laid out on a texture still the atlas's then,
    // so it is alive here - even should the atlas have been repacked since.
    // Drawn after the upscaler, at the frame's end, the text is the one this
    // frame's interface has just laid out - on a texture whose set exists
    // only once the interface has drawn it (none: nothing this frame).
    // In the water's pass either, by where the frame finishes its world
    // (worldTextFrameUsable).
    const bool laidOut = texture_ && worldTextFrameUsable(textFrame_, ImGui::GetFrameCount(), when);
    // NOLINTNEXTLINE(performance-no-int-to-ptr) - ImTextureID carries the set.
    fontTexture = laidOut ? reinterpret_cast<VkDescriptorSet>(texture_->GetTexID()) : VK_NULL_HANDLE;
    if (triangles_.empty() || fontTexture == VK_NULL_HANDLE) return {};
    if (texture_->WantDestroyNextFrame) {
        // Given up by the atlas: the backend destroys it once it has gone
        // unused for as many interface frames as there are swapchain images,
        // two at the least - with the count at one now, at the end of the
        // next frame, while the frame drawn here may still be in flight.
        // Held back to start from zero it outlives every frame drawing it.
        texture_->UnusedFrames = std::min(texture_->UnusedFrames, 2 - static_cast<int>(kFrames));
    }
    const uint32_t frame = vkCtx_->getCurrentFrame() % kFrames;
    if (!vertexMapped_[frame] || region >= kRegions) return {};
    // Whole triangles only, copied once a text into the region: the scene's
    // pass and the water's draw the two halves of one text from it.
    if (stagedId_[frame][region] != textId_) {
        size_t count = std::min(triangles_.size(), kMaxVertices) / 3 * 3;
        Vertex* dst = static_cast<Vertex*>(vertexMapped_[frame]) + region * kMaxVertices;
        if (region == kAfterUpscaleRegion && !blocks_.empty()) {
            // Drawn with nothing between the names to tell which is in
            // front: farthest first, each name whole (world_text_order.hpp).
            // The half under the liquid's sheet stays as it is, ahead.
            const size_t before = std::min(count, beforeLiquid_ / 3 * 3);
            std::memcpy(dst, triangles_.data(), before * sizeof(Vertex));
            count = before + world_text_order::copyInOrder(triangles_.data(), before, triangles_.size(),
                                                           farthestFirst_, dst + before, kMaxVertices - before) /
                                 3 * 3;
        } else {
            std::memcpy(dst, triangles_.data(), count * sizeof(Vertex));
        }
        stagedId_[frame][region] = textId_;
        stagedCount_[frame][region] = static_cast<uint32_t>(count);
    }
    const uint32_t count = stagedCount_[frame][region];
    const uint32_t before = std::min(count, static_cast<uint32_t>(beforeLiquid_ / 3 * 3));
    const uint32_t base = region * static_cast<uint32_t>(kMaxVertices);
    if (side == WorldTextSide::BeforeLiquid) return {base, before};
    return {base + before, count - before};
}

void WorldTextRenderer::render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, WorldTextSide side,
                               WorldTextWhen when) {
    // Each half of a text once: drawn the frame after its layout, or in it.
    bool& drawn = side == WorldTextSide::BeforeLiquid ? drawnBefore_ : drawnAfter_;
    if (drawn) return;
    VkDescriptorSet fontTexture = VK_NULL_HANDLE;
    const Staged staged = pipeline_ ? stageText(fontTexture, when, side, 0) : Staged{};
    if (fontTexture != VK_NULL_HANDLE) drawn = true;
    if (staged.count > 0) {
        const uint32_t frame = vkCtx_->getCurrentFrame() % kFrames;
        if (side == WorldTextSide::AfterLiquid) noteDrawnAfterLiquid(staged.first, staged.count, fontTexture);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
        const VkDescriptorSet sets[2] = {perFrameSet, fontTexture};
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout_, 0, 2, sets, 0, nullptr);
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &vertexBuffer_[frame], &offset);
        vkCmdDraw(cmd, staged.count, 1, staged.first, 0);
    }
    // Not cleared: the other half may still be drawn from it. The interface
    // lays the text out again every frame, and a frame it does not - out of
    // the world - leaves none standing (worldTextFrameUsable).
}

void WorldTextRenderer::renderAfterUpscale(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, VkImageView sceneDepth,
                                           VkExtent2D renderSize, VkExtent2D displaySize,
                                           const glm::mat4& unjitteredProjection) {
    const uint32_t frame = vkCtx_ ? vkCtx_->getCurrentFrame() % kFrames : 0;
    if (drawnAfter_ || !overlayPipeline_ || !depthSet_[frame] || sceneDepth == VK_NULL_HANDLE ||
        displaySize.width == 0 || displaySize.height == 0)
        return;
    VkDescriptorSet fontTexture = VK_NULL_HANDLE;
    const Staged staged = stageText(fontTexture, WorldTextWhen::AfterLayout, WorldTextSide::AfterLiquid, 1);
    if (fontTexture != VK_NULL_HANDLE) drawnAfter_ = true;
    if (staged.count > 0) {
        noteDrawnAfterLiquid(staged.first, staged.count, fontTexture);
        const glm::vec4 depthScale(static_cast<float>(renderSize.width) / static_cast<float>(displaySize.width),
                                   static_cast<float>(renderSize.height) / static_cast<float>(displaySize.height),
                                   kDepthTolerance, 0.0f);
        drawOverlay(cmd, overlayPipeline_, depthSet_[frame], perFrameSet, fontTexture, sceneDepth, depthScale,
                    unjitteredProjection, staged.first, staged.count);
    }
    // The half before the liquid stays for the next frame's scene, under
    // its sheet (Renderer: worldTextPlaceBeforeLiquid).
}

void WorldTextRenderer::noteDrawnAfterLiquid(uint32_t first, uint32_t count, VkDescriptorSet font) {
    const uint32_t frame = vkCtx_->getCurrentFrame() % kFrames;
    drawnAfterLiquid_[frame] = {.first = first, .count = count, .font = font, .frame = ImGui::GetFrameCount()};
}

void WorldTextRenderer::drawOverlay(VkCommandBuffer cmd, VkPipeline pipeline, VkDescriptorSet depthSet,
                                    VkDescriptorSet perFrameSet, VkDescriptorSet font, VkImageView sceneDepth,
                                    const glm::vec4& depthScale, const glm::mat4& unjitteredProjection,
                                    uint32_t first, uint32_t count, VkDescriptorSet frameBeforeSet,
                                    VkImageView frameBefore) {
    const uint32_t frame = vkCtx_->getCurrentFrame() % kFrames;
    const bool restore = frameBeforeSet != VK_NULL_HANDLE && frameBefore != VK_NULL_HANDLE;
    const VkPipelineLayout layout = restore ? restoreLayout_ : overlayLayout_;
    // The frame's own set, written every frame: the one of the frame
    // before may be in flight, and a remade depth target can come back
    // with its old view's handle.
    VkDescriptorImageInfo info{depthSampler_, sceneDepth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = depthSet;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &info;
    vkUpdateDescriptorSets(vkCtx_->getDevice(), 1, &w, 0, nullptr);
    if (restore) {
        VkDescriptorImageInfo before{depthSampler_, frameBefore, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet wb = w;
        wb.dstSet = frameBeforeSet;
        wb.pImageInfo = &before;
        vkUpdateDescriptorSets(vkCtx_->getDevice(), 1, &wb, 0, nullptr);
    }
    OverlayPush push{};
    push.projection = unjitteredProjection;
    push.depthScale = depthScale;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    const VkDescriptorSet sets[4] = {perFrameSet, font, depthSet, frameBeforeSet};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, restore ? 4 : 3, sets, 0, nullptr);
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push),
                       &push);
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &vertexBuffer_[frame], &offset);
    vkCmdDraw(cmd, count, 1, first, 0);
}

void WorldTextRenderer::renderOverExposure(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, VkImageView sceneDepth,
                                           bool multisampled, VkImageView frameBefore, VkExtent2D displaySize,
                                           const glm::mat4& unjitteredProjection) {
    if (!vkCtx_ || sceneDepth == VK_NULL_HANDLE || frameBefore == VK_NULL_HANDLE || displaySize.width == 0 ||
        displaySize.height == 0)
        return;
    const uint32_t frame = vkCtx_->getCurrentFrame() % kFrames;
    const VkPipeline pipeline = multisampled ? restorePipelineMs_ : restorePipeline_;
    const DrawnHalf& half = drawnAfterLiquid_[frame];
    if (pipeline == VK_NULL_HANDLE || !exposureDepthSet_[frame] || !frameBeforeSet_[frame] || half.count == 0 ||
        half.font == VK_NULL_HANDLE || half.frame != ImGui::GetFrameCount())
        return;
    const glm::vec4 depthScale(static_cast<float>(displaySize.width), static_cast<float>(displaySize.height),
                               kDepthTolerance, 1.0f);
    drawOverlay(cmd, pipeline, exposureDepthSet_[frame], perFrameSet, half.font, sceneDepth, depthScale,
                unjitteredProjection, half.first, half.count, frameBeforeSet_[frame], frameBefore);
}

}  // namespace wowee::rendering
