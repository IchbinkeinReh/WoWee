// Renderer: FSR 3 frame generation's share of it (frame_generation.hpp) -
// turning it on and off, and under it the frame as the player sees it for
// screenshots and the recording, whose interface is in an image of its own.

#include "rendering/renderer.hpp"

#include "core/logger.hpp"
#include "rendering/post_process_pipeline.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/eye_adaptation_pass.hpp"
#include "rendering/screen_effects.hpp"
#include "rendering/sun_shafts.hpp"
#include "rendering/volumetric_light.hpp"

namespace wowee {
namespace rendering {

void Renderer::setFrameGenerationEnabled(bool enabled) {
    if (!vkCtx) return;
    vkCtx->setFrameGenerationWanted(enabled && FrameGeneration::compiledIn());
}

bool Renderer::frameGenerationEnabled() const { return vkCtx && vkCtx->frameGenerationWanted(); }

std::string Renderer::frameGenerationUnavailableReason(bool german) const {
    if (!FrameGeneration::compiledIn()) return FrameGeneration::buildReason(german);
    return vkCtx ? vkCtx->frameGenerationUnavailableReason(german) : std::string();
}

VkImage Renderer::frameCaptureSource() const {
    if (vkCtx->frameGenerationLive() && vkCtx->frameGenerationCaptureImage() != VK_NULL_HANDLE) {
        return vkCtx->frameGenerationCaptureImage();
    }
    const auto& images = vkCtx->getSwapchainImages();
    return currentImageIndex < images.size() ? images[currentImageIndex] : VK_NULL_HANDLE;
}

void Renderer::composeFrameGenerationCapture() {
    const auto& images = vkCtx->getSwapchainImages();
    const VkImage target = vkCtx->frameGenerationCaptureImage();
    if (currentImageIndex >= images.size() || target == VK_NULL_HANDLE ||
        vkCtx->frameGenerationCaptureFramebuffer() == VK_NULL_HANDLE) {
        return;
    }
    VkDevice device = vkCtx->getDevice();
    FrameGenerationCapture& c = fgCapture_;
    if (c.pipeline == VK_NULL_HANDLE) {
        VkDescriptorSetLayoutBinding binding{};
        binding.binding = 0;
        binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        binding.descriptorCount = 1;
        binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo setInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        setInfo.bindingCount = 1;
        setInfo.pBindings = &binding;
        vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &c.setLayout);
        VkPipelineLayoutCreateInfo layoutInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layoutInfo.setLayoutCount = 1;
        layoutInfo.pSetLayouts = &c.setLayout;
        vkCreatePipelineLayout(device, &layoutInfo, nullptr, &c.layout);
        VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2};
        VkDescriptorPoolCreateInfo poolInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.maxSets = 2;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &poolSize;
        vkCreateDescriptorPool(device, &poolInfo, nullptr, &c.pool);
        VkDescriptorSetLayout layouts[2] = {c.setLayout, c.setLayout};
        VkDescriptorSetAllocateInfo alloc{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        alloc.descriptorPool = c.pool;
        alloc.descriptorSetCount = 2;
        alloc.pSetLayouts = layouts;
        vkAllocateDescriptorSets(device, &alloc, c.sets);

        VkShaderModule vert, frag;
        if (!vert.loadFromFile(device, "assets/shaders/postprocess.vert.spv") ||
            !frag.loadFromFile(device, "assets/shaders/fg_ui_over.frag.spv")) {
            LOG_ERROR("FSR 3 frame generation: the capture's shaders did not load");
            destroyFrameGenerationCapture();
            return;
        }
        // The interface is premultiplied (VkContext::frameGenerationUiPass).
        c.pipeline = PipelineBuilder()
                         .setShaders(vert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                                     frag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
                         .setVertexInput({}, {})
                         .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
                         .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
                         .setNoDepthTest()
                         .setColorBlendAttachment(PipelineBuilder::blendPremultiplied())
                         .setMultisample(VK_SAMPLE_COUNT_1_BIT)
                         .setLayout(c.layout)
                         .setRenderPass(vkCtx->getOverlayRenderPass())
                         .setDynamicStates(viewportAndScissorDynamic())
                         .build(device, vkCtx->getPipelineCache());
        vert.destroy();
        frag.destroy();
        if (c.pipeline == VK_NULL_HANDLE) {
            LOG_ERROR("FSR 3 frame generation: the capture's pipeline could not be made");
            destroyFrameGenerationCapture();
            return;
        }
    }

    const VkExtent2D ext = vkCtx->getSwapchainExtent();
    const VkImage source = images[currentImageIndex];
    const auto barrier = [&](VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags srcAccess,
                             VkAccessFlags dstAccess) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcAccessMask = srcAccess;
        b.dstAccessMask = dstAccess;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        return b;
    };
    // The frame as drawn, copied whole.
    VkImageMemoryBarrier in[2] = {
        barrier(source, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
        barrier(target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                VK_ACCESS_TRANSFER_WRITE_BIT)};
    vkCmdPipelineBarrier(currentCmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, in);
    VkImageCopy region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = region.srcSubresource;
    region.extent = {ext.width, ext.height, 1};
    vkCmdCopyImage(currentCmd, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    VkImageMemoryBarrier out[2] = {
        barrier(source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                VK_ACCESS_TRANSFER_READ_BIT, 0),
        barrier(target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT)};
    vkCmdPipelineBarrier(currentCmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                         nullptr, 0, nullptr, 2, out);

    // The interface over it, in the overlay pass: it leaves the copy in
    // PRESENT_SRC_KHR, where the readers take the swapchain's image from.
    const uint32_t frame = vkCtx->getCurrentFrame();
    VkDescriptorImageInfo image{};
    VkSamplerCreateInfo samplerInfo{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_NEAREST;
    samplerInfo.minFilter = VK_FILTER_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    image.sampler = vkCtx->getOrCreateSampler(samplerInfo);
    image.imageView = vkCtx->frameGenerationUiView();
    image.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = c.sets[frame % 2];
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &image;
    vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);

    VkRenderPassBeginInfo rp{};
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp.renderPass = vkCtx->getOverlayRenderPass();
    rp.framebuffer = vkCtx->frameGenerationCaptureFramebuffer();
    rp.renderArea.extent = ext;
    vkCmdBeginRenderPass(currentCmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vp{};
    vp.width = static_cast<float>(ext.width);
    vp.height = static_cast<float>(ext.height);
    vp.maxDepth = 1.0f;
    vkCmdSetViewport(currentCmd, 0, 1, &vp);
    VkRect2D sc{};
    sc.extent = ext;
    vkCmdSetScissor(currentCmd, 0, 1, &sc);
    vkCmdBindPipeline(currentCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, c.pipeline);
    vkCmdBindDescriptorSets(currentCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, c.layout, 0, 1, &c.sets[frame % 2], 0,
                            nullptr);
    vkCmdDraw(currentCmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(currentCmd);
    vkCtx->gpuMark(currentCmd, "frame generation: frame with its interface, for a capture");
}

void Renderer::destroyFrameGenerationCapture() {
    if (!vkCtx || vkCtx->getDevice() == VK_NULL_HANDLE) return;
    VkDevice device = vkCtx->getDevice();
    FrameGenerationCapture& c = fgCapture_;
    if (c.pipeline) vkDestroyPipeline(device, c.pipeline, nullptr);
    if (c.layout) vkDestroyPipelineLayout(device, c.layout, nullptr);
    if (c.pool) vkDestroyDescriptorPool(device, c.pool, nullptr);
    if (c.setLayout) vkDestroyDescriptorSetLayout(device, c.setLayout, nullptr);
    c = FrameGenerationCapture{};
}

namespace {

void imageBarrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                  VkPipelineStageFlags srcStage, VkAccessFlags srcAccess, VkPipelineStageFlags dstStage,
                  VkAccessFlags dstAccess) {
    VkImageMemoryBarrier b{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

}  // namespace

bool Renderer::keepFrameWithoutNames() {
    const auto& images = vkCtx->getSwapchainImages();
    const auto& overlayFbs = vkCtx->getOverlayFramebuffers();
    const VkImage hudless = vkCtx->frameGenerationHudlessImage();
    if (hudless == VK_NULL_HANDLE || vkCtx->frameGenerationHudlessFramebuffer() == VK_NULL_HANDLE ||
        vkCtx->getOverlayRenderPass() == VK_NULL_HANDLE || currentImageIndex >= images.size() ||
        currentImageIndex >= overlayFbs.size()) {
        return false;
    }
    const VkImage frame = images[currentImageIndex];
    const VkExtent2D ext = vkCtx->getSwapchainExtent();
    // Out of the output pass, which leaves the frame in PRESENT_SRC_KHR.
    vkCmdEndRenderPass(currentCmd);
    imageBarrier(currentCmd, frame, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    // Its last reader is the frame generation the last frame's present
    // recorded on this queue.
    imageBarrier(currentCmd, hudless, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
                 VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy copy{};
    copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.dstSubresource = copy.srcSubresource;
    copy.extent = {ext.width, ext.height, 1};
    vkCmdCopyImage(currentCmd, frame, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, hudless,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    imageBarrier(currentCmd, frame, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    // The overlay pass's layout, as the frame's: the effects take it as such.
    imageBarrier(currentCmd, hudless, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                     VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    vkCtx->gpuMark(currentCmd, "frame without the names kept (frame generation)");

    VkRenderPassBeginInfo rp{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rp.renderPass = vkCtx->getOverlayRenderPass();
    rp.framebuffer = overlayFbs[currentImageIndex];
    rp.renderArea.extent = ext;
    vkCmdBeginRenderPass(currentCmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vp{};
    vp.width = static_cast<float>(ext.width);
    vp.height = static_cast<float>(ext.height);
    vp.maxDepth = 1.0f;
    vkCmdSetViewport(currentCmd, 0, 1, &vp);
    VkRect2D sc{};
    sc.extent = ext;
    vkCmdSetScissor(currentCmd, 0, 1, &sc);
    return true;
}

void Renderer::drawEffectsOverFrameWithoutNames() {
    const VkImage hudless = vkCtx->frameGenerationHudlessImage();
    const VkFramebuffer fb = vkCtx->frameGenerationHudlessFramebuffer();
    if (hudless == VK_NULL_HANDLE || fb == VK_NULL_HANDLE) return;
    const uint32_t frame = vkCtx->getCurrentFrame();
    const VkExtent2D ext = vkCtx->getSwapchainExtent();
    VkRenderPassBeginInfo rp{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rp.renderPass = vkCtx->getOverlayRenderPass();
    rp.framebuffer = fb;
    rp.renderArea.extent = ext;
    VkViewport vp{};
    vp.width = static_cast<float>(ext.width);
    vp.height = static_cast<float>(ext.height);
    vp.maxDepth = 1.0f;
    VkRect2D sc{};
    sc.extent = ext;
    const auto begin = [&]() {
        vkCmdBeginRenderPass(currentCmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdSetViewport(currentCmd, 0, 1, &vp);
        vkCmdSetScissor(currentCmd, 0, 1, &sc);
    };

    // The same passes over it in the same order as over the frame
    // (endFrame), from the same inputs; the screen effects and the eye's
    // exposure redraw from a copy, taken from this image now.
    const bool screenEffects = screenEffects_ && screenEffects_->recopy(currentCmd, frame, hudless);
    begin();
    if (screenEffects) screenEffects_->composite(currentCmd, frame);
    if (sunShafts_) sunShafts_->composite(currentCmd, frame);
    if (volumetricLight_ && !volumetricLight_->debugViewDrawn(frame)) volumetricLight_->composite(currentCmd, frame);
    if (eyeAdaptation_ && eyeAdaptation_->wantsComposite()) {
        vkCmdEndRenderPass(currentCmd);
        EyeAdaptationPass::SceneDepth depth;
        if (postProcessPipeline_ && postProcessPipeline_->getSceneFramebuffer() != VK_NULL_HANDLE) {
            depth.image = postProcessPipeline_->getSceneDepthImage();
            depth.multisampled = postProcessPipeline_->sceneDepthIsMsaa();
            depth.layout = postProcessPipeline_->sceneDepthLayout();
        } else {
            depth.image = vkCtx->getDepthCopySourceImage();
            depth.multisampled = vkCtx->isDepthCopySourceMsaa();
        }
        depth.generation = (vkCtx->swapchainGeneration() << 32) ^
                           (postProcessPipeline_ ? postProcessPipeline_->targetsGeneration() : 0);
        const bool copied = eyeAdaptation_->prepareComposite(currentCmd, frame, hudless, ext, depth);
        begin();
        if (copied) eyeAdaptation_->composite(currentCmd, frame);
    }
    if (volumetricLight_ && volumetricLight_->debugViewDrawn(frame)) volumetricLight_->composite(currentCmd, frame);
    vkCmdEndRenderPass(currentCmd);
    // For the frame generation this frame's present records.
    imageBarrier(currentCmd, hudless, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                 VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
    vkCtx->noteFrameGenerationHudlessDrawn();
    vkCtx->gpuMark(currentCmd, "effects over the frame without the names (frame generation)");
}

}  // namespace rendering
}  // namespace wowee
