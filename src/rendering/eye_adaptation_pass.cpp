#include "rendering/eye_adaptation_pass.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"
#include "core/logger.hpp"
#include "core/profiler.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace wowee {
namespace rendering {

namespace {

/// The part of the screen measured, as fractions of it: the middle, where
/// the world is - clear of the unit frames and the minimap above, the chat
/// and the action bars below.
constexpr float kRegionLeft = 0.2f, kRegionRight = 0.8f;
constexpr float kRegionTop = 0.1f, kRegionBottom = 0.75f;

/// Below this the exposure is taken as one and nothing is drawn.
constexpr float kNeutral = 0.004f;

/// The clip mask: one channel is all it needs, but a four-channel half float
/// is the storage format every device has.
constexpr VkFormat kMaskFormat = VK_FORMAT_R16G16B16A16_SFLOAT;

struct MaskPush {
    int32_t frameWidth;
    int32_t frameHeight;
    int32_t cell;
    /// 0: the clip mask from the frame; 1: the mask blurred (eye_highlight_mask.comp.glsl).
    int32_t mode;
    /// 1: binding 2 is the scene's depth, only its sky counts; 0: none, every pixel counts.
    int32_t depth;
};

struct CompositePush {
    float exposure;
    float cell;
};

/// eye_depth_probe.comp.glsl's.
struct ProbePush {
    float region[4];
    int32_t grid[2];
};

bool isBgra(VkFormat format) {
    return format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB;
}

bool isEightBit(VkFormat format) {
    return isBgra(format) || format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_R8G8B8A8_SRGB;
}

}  // namespace

EyeAdaptationPass::~EyeAdaptationPass() {
    shutdown();
}

bool EyeAdaptationPass::initialize(VkContext* ctx) {
    if (!ctx) return false;
    ctx_ = ctx;
    VkDevice device = ctx_->getDevice();

    // The small copy is the swapchain's own format, so its bytes are the
    // picture's as displayed whatever the encoding, and the CPU knows how to
    // read four bytes a pixel.
    const VkFormat format = ctx_->getSwapchainFormat();
    VkFormatProperties props{};
    vkGetPhysicalDeviceFormatProperties(ctx_->getPhysicalDevice(), format, &props);
    const VkFormatFeatureFlags needed =
        VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
    if (!isEightBit(format) || (props.optimalTilingFeatures & needed) != needed) {
        LOG_WARNING("EyeAdaptation: the swapchain's format cannot be copied down and read here"
                    " - no eye adaptation");
        return false;
    }
    bgra_ = isBgra(format);

    for (uint32_t i = 0; i < MAX_FRAMES; i++) {
        // Sampled too, though only ever blitted and copied: the target comes
        // with a view, and a view of an image with no usage a view serves is
        // invalid (VUID-VkImageViewCreateInfo-image-04441).
        if (!createScreenTarget(*ctx_, small_[i], {.width = kWidth, .height = kHeight}, format,
                                VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                    VK_IMAGE_USAGE_SAMPLED_BIT)) {
            LOG_WARNING("EyeAdaptation: could not allocate its copy - no eye adaptation");
            return false;
        }
        VkBufferCreateInfo bufCI{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bufCI.size = VkDeviceSize(kWidth) * kHeight * 4;
        bufCI.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bufCI.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VmaAllocationCreateInfo allocCI{};
        allocCI.usage = VMA_MEMORY_USAGE_GPU_TO_CPU;
        // Memory of its own size: 8 KB in VMA's first block of the host
        // heap held a 32 MB block (256 MB / 8) for these two alone.
        allocCI.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        if (vmaCreateBuffer(ctx_->getAllocator(), &bufCI, &allocCI, &readback_[i].buffer,
                            &readback_[i].allocation, &readback_[i].info) != VK_SUCCESS ||
            readback_[i].info.pMappedData == nullptr) {
            LOG_WARNING("EyeAdaptation: could not allocate its readback - no eye adaptation");
            return false;
        }
        // The depth at the same points, written by a compute pass straight
        // into memory the CPU reads (eye_depth_probe.comp.glsl).
        VkBufferCreateInfo depthCI = bufCI;
        depthCI.size = VkDeviceSize(kWidth) * kHeight * sizeof(float);
        depthCI.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        if (vmaCreateBuffer(ctx_->getAllocator(), &depthCI, &allocCI, &depthReadback_[i].buffer,
                            &depthReadback_[i].allocation, &depthReadback_[i].info) != VK_SUCCESS ||
            depthReadback_[i].info.pMappedData == nullptr) {
            LOG_WARNING("EyeAdaptation: could not allocate its depth readback - no eye adaptation");
            return false;
        }
    }

    // The clip mask is stored by a compute pass and filtered by the
    // composite; a device without either keeps the plain multiply's place
    // empty rather than lose the session.
    VkFormatProperties maskProps{};
    vkGetPhysicalDeviceFormatProperties(ctx_->getPhysicalDevice(), kMaskFormat, &maskProps);
    const VkFormatFeatureFlags maskNeeded =
        VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((maskProps.optimalTilingFeatures & maskNeeded) != maskNeeded) {
        LOG_WARNING("EyeAdaptation: the clip mask cannot be stored and filtered here - no eye adaptation");
        return false;
    }

    // The frame's copy is read texel for texel; the mask filtered.
    VkSamplerCreateInfo sampCI{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampCI.magFilter = VK_FILTER_NEAREST;
    sampCI.minFilter = VK_FILTER_NEAREST;
    sampCI.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampCI.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampCI.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampCI.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_ = ctx_->getOrCreateSampler(sampCI);
    sampCI.magFilter = VK_FILTER_LINEAR;
    sampCI.minFilter = VK_FILTER_LINEAR;
    linearSampler_ = ctx_->getOrCreateSampler(sampCI);

    VkDescriptorSetLayoutBinding frameIn{.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                         .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT};
    VkDescriptorSetLayoutBinding maskIn{.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                        .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT};
    compositeSetLayout_ = createDescriptorSetLayout(device, {frameIn, maskIn});
    VkDescriptorSetLayoutBinding maskFrame{.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                           .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutBinding maskOut{.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                         .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    // The scene's depth, which tells the sky (eye_highlight_mask.comp.glsl).
    VkDescriptorSetLayoutBinding maskDepth{.binding = 2, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                           .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    maskSetLayout_ = createDescriptorSetLayout(device, {maskFrame, maskOut, maskDepth});
    // The depth probe: the depth in, the measured points' depths out.
    VkDescriptorSetLayoutBinding probeDepth{.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                            .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutBinding probeOut{.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                          .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    probeSetLayout_ = createDescriptorSetLayout(device, {probeDepth, probeOut});
    VkDescriptorPoolSize poolSizes[3] = {
        // A slot's composite reads the frame and the blurred mask, its mask
        // pass the frame and the depth, its blur pass the mask and (bound,
        // unread) the depth, its depth probe the depth; the two mask passes
        // each write one image, the probe one buffer.
        {.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = MAX_FRAMES * (2 + 2 + 2 + 1)},
        {.type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = MAX_FRAMES * (1 + 1)},
        {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = MAX_FRAMES},
    };
    VkDescriptorPoolCreateInfo poolCI{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolCI.maxSets = MAX_FRAMES * 4;
    poolCI.poolSizeCount = 3;
    poolCI.pPoolSizes = poolSizes;
    if (sampler_ == VK_NULL_HANDLE || linearSampler_ == VK_NULL_HANDLE || compositeSetLayout_ == VK_NULL_HANDLE ||
        maskSetLayout_ == VK_NULL_HANDLE || probeSetLayout_ == VK_NULL_HANDLE || vkCreateDescriptorPool(device, &poolCI, nullptr, &descPool_) != VK_SUCCESS) {
        LOG_WARNING("EyeAdaptation: could not make the composite's descriptors - no eye adaptation");
        return false;
    }
    for (uint32_t i = 0; i < MAX_FRAMES; i++) {
        VkDescriptorSetAllocateInfo alloc{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        alloc.descriptorPool = descPool_;
        alloc.descriptorSetCount = 1;
        alloc.pSetLayouts = &compositeSetLayout_;
        if (vkAllocateDescriptorSets(device, &alloc, &compositeSets_[i]) != VK_SUCCESS) return false;
        alloc.pSetLayouts = &maskSetLayout_;
        if (vkAllocateDescriptorSets(device, &alloc, &maskSets_[i]) != VK_SUCCESS) return false;
        if (vkAllocateDescriptorSets(device, &alloc, &blurSets_[i]) != VK_SUCCESS) return false;
        alloc.pSetLayouts = &probeSetLayout_;
        if (vkAllocateDescriptorSets(device, &alloc, &probeSets_[i]) != VK_SUCCESS) return false;
        // The output buffer is the slot's for good; the depth is written when
        // it is first known (recordProbe).
        VkDescriptorBufferInfo out{.buffer = depthReadback_[i].buffer, .offset = 0, .range = VK_WHOLE_SIZE};
        VkWriteDescriptorSet w{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = probeSets_[i];
        w.dstBinding = 1;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &out;
        vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
    }

    const VkPushConstantRange maskPush{.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .offset = 0,
                                       .size = sizeof(MaskPush)};
    maskLayout_ = createPipelineLayout(device, {maskSetLayout_}, {maskPush});
    if (maskLayout_ == VK_NULL_HANDLE) return false;
    const auto maskPipeline = [&](const char* path, VkPipeline& out) {
        VkShaderModule module;
        if (!module.loadFromFile(device, path)) {
            LOG_ERROR("EyeAdaptation: failed to load the clip mask shader ", path);
            return false;
        }
        VkComputePipelineCreateInfo cpCI{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpCI.stage = module.stageInfo(VK_SHADER_STAGE_COMPUTE_BIT);
        cpCI.layout = maskLayout_;
        const bool ok =
            vkCreateComputePipelines(device, ctx_->getPipelineCache(), 1, &cpCI, nullptr, &out) == VK_SUCCESS;
        module.destroy();
        if (!ok) LOG_ERROR("EyeAdaptation: failed to create the clip mask pipeline ", path);
        return ok;
    };
    if (!maskPipeline("assets/shaders/eye_highlight_mask.comp.spv", maskPipeline_) ||
        !maskPipeline("assets/shaders/eye_highlight_mask_ms.comp.spv", maskPipelineMs_)) {
        return false;
    }
    // The depth probe. Without it lava and slime seen from outside are
    // measured as everything else is (eye_self_lit.hpp); the eye still works.
    const VkPushConstantRange probePush{.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .offset = 0,
                                        .size = sizeof(ProbePush)};
    probeLayout_ = createPipelineLayout(device, {probeSetLayout_}, {probePush});
    if (probeLayout_ != VK_NULL_HANDLE) {
        const auto probePipeline = [&](const char* path, VkPipeline& out) {
            VkShaderModule module;
            if (!module.loadFromFile(device, path)) {
                LOG_WARNING("EyeAdaptation: failed to load the depth probe shader ", path);
                return;
            }
            VkComputePipelineCreateInfo cpCI{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            cpCI.stage = module.stageInfo(VK_SHADER_STAGE_COMPUTE_BIT);
            cpCI.layout = probeLayout_;
            if (vkCreateComputePipelines(device, ctx_->getPipelineCache(), 1, &cpCI, nullptr, &out) != VK_SUCCESS) {
                out = VK_NULL_HANDLE;
                LOG_WARNING("EyeAdaptation: failed to create the depth probe pipeline ", path);
            }
            module.destroy();
        };
        probePipeline("assets/shaders/eye_depth_probe.comp.spv", probePipeline_);
        probePipeline("assets/shaders/eye_depth_probe_ms.comp.spv", probePipelineMs_);
    }
    // Without a sampled depth every clipped pixel counts, sky or not.
    VkFormatProperties depthProps{};
    vkGetPhysicalDeviceFormatProperties(ctx_->getPhysicalDevice(), ctx_->getDepthFormat(), &depthProps);
    depthSampleable_ = (depthProps.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;

    const VkPushConstantRange push{.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT, .offset = 0,
                                   .size = sizeof(CompositePush)};
    compositeLayout_ = createPipelineLayout(device, {compositeSetLayout_}, {push});
    if (compositeLayout_ == VK_NULL_HANDLE || !ensureCompositePipeline()) return false;

    log_ = std::getenv("WOWEE_EXPOSURE_LOG") != nullptr;
    usable_ = true;
    return true;
}

bool EyeAdaptationPass::ensureCompositePipeline() {
    const VkFormat format = ctx_->getSwapchainFormat();
    if (compositePipeline_ != VK_NULL_HANDLE && format == compositeFormat_) return true;
    VkDevice device = ctx_->getDevice();
    // A rebuild replaces a pipeline an in-flight frame may have bound.
    if (compositePipeline_ != VK_NULL_HANDLE) ::wowee::rendering::deviceWaitIdle(device);
    destroy(device, compositePipeline_);

    ShaderPair shaders = loadShaderPair(device, "assets/shaders/postprocess.vert.spv",
                                        "assets/shaders/eye_adaptation.frag.spv", "eye adaptation");
    if (!shaders) return false;

    // The frame redrawn from its copy, no blending; the alpha is left alone.
    VkPipelineColorBlendAttachmentState over{};
    over.blendEnable = VK_FALSE;
    over.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;

    compositePipeline_ = PipelineBuilder()
        .setShaders(shaders.vertStage, shaders.fragStage)
        .setVertexInput({}, {})
        .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
        .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
        .setNoDepthTest()
        .setColorBlendAttachment(over)
        .setMultisample(VK_SAMPLE_COUNT_1_BIT)
        .setLayout(compositeLayout_)
        .setRenderPass(ctx_->getOverlayRenderPass())
        .setDynamicStates({VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR})
        .build(device, ctx_->getPipelineCache());
    if (compositePipeline_ == VK_NULL_HANDLE) {
        LOG_ERROR("EyeAdaptation: failed to create the composite pipeline");
        return false;
    }
    compositeFormat_ = format;
    return true;
}

void EyeAdaptationPass::forget() {
    adapting_ = false;
    exposure_ = 1.0f;
    selfLitShare_ = 0.0f;
    selfLitEased_ = 0.0f;
    for (bool& m : measured_) m = false;
    for (bool& p : probed_) p = false;
}

void EyeAdaptationPass::setSelfLitPatches(std::vector<eye_self_lit::Patch> patches) {
    selfLitPatches_.build(std::move(patches));
}

bool EyeAdaptationPass::recordProbe(VkCommandBuffer cmd, uint32_t frame, const SceneDepth& depth) {
    if (probeSets_[frame] == VK_NULL_HANDLE || !depthSampleable_ || depth.image == VK_NULL_HANDLE) return false;
    const VkPipeline pipeline = depth.multisampled ? probePipelineMs_ : probePipeline_;
    if (pipeline == VK_NULL_HANDLE) return false;
    const VkImageView depthView = depthView_.viewFor(*ctx_, depth.image, depth.generation);
    if (depthView == VK_NULL_HANDLE) return false;
    // This slot's set was last bound two frames ago, which has finished.
    if (probeSetSerial_[frame] != depthView_.serial) {
        VkDescriptorImageInfo depthIn{.sampler = sampler_, .imageView = depthView,
                                      .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet w{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = probeSets_[frame];
        w.dstBinding = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &depthIn;
        vkUpdateDescriptorSets(ctx_->getDevice(), 1, &w, 0, nullptr);
        probeSetSerial_[frame] = depthView_.serial;
    }
    // The depth from wherever the scene's last pass left it, sampled, and
    // back, as the clip mask takes it (prepareComposite).
    const auto depthBarrier = [&](VkImageLayout from, VkImageLayout to, bool toRead) {
        const VkPipelineStageFlags2 tests =
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        const VkPipelineStageFlags2 readers = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        VkImageMemoryBarrier2 b{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = toRead ? (tests | readers) : readers;
        b.srcAccessMask = toRead ? VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : 0;
        b.dstStageMask = toRead ? readers : (tests | readers);
        b.dstAccessMask = toRead ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT
                                 : (VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = depth.image;
        b.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .baseMipLevel = 0, .levelCount = 1,
                              .baseArrayLayer = 0, .layerCount = 1};
        VkDependencyInfo dep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &b;
        cmdPipelineBarrier2(cmd, dep);
    };
    depthBarrier(depth.layout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, true);
    const ProbePush push{.region = {kRegionLeft, kRegionTop, kRegionRight, kRegionBottom},
                         .grid = {static_cast<int32_t>(kWidth), static_cast<int32_t>(kHeight)}};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, probeLayout_, 0, 1, &probeSets_[frame], 0, nullptr);
    vkCmdPushConstants(cmd, probeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(cmd, (kWidth + 7) / 8, (kHeight + 7) / 8, 1);
    depthBarrier(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, depth.layout, false);
    VkBufferMemoryBarrier2 toHost{.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
    toHost.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    toHost.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    toHost.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    toHost.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    toHost.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toHost.buffer = depthReadback_[frame].buffer;
    toHost.offset = 0;
    toHost.size = VK_WHOLE_SIZE;
    VkDependencyInfo dep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.bufferMemoryBarrierCount = 1;
    dep.pBufferMemoryBarriers = &toHost;
    cmdPipelineBarrier2(cmd, dep);
    return true;
}

void EyeAdaptationPass::record(VkCommandBuffer cmd, uint32_t frame, VkImage swapchainImage, VkExtent2D extent,
                               bool active, float dt, const SceneDepth* depth,
                               const glm::mat4& inverseViewProjection) {
    ZoneScopedN("EyeAdaptation::record");
    if (frame >= MAX_FRAMES) return;
    if (!usable_ || !active || cmd == VK_NULL_HANDLE || swapchainImage == VK_NULL_HANDLE || extent.width < 16 ||
        extent.height < 16) {
        forget();
        return;
    }
    // The swapchain may have been rebuilt in another format. The composite
    // is built against it again; the copy keeps the format it was made in,
    // which the blit converts to and the measurement reads.
    if (!ensureCompositePipeline()) {
        forget();
        return;
    }

    // What this slot measured two frames ago. Its fence has been waited on
    // for this frame to be recorded into it, so the copy has landed.
    if (measured_[frame]) {
        vmaInvalidateAllocation(ctx_->getAllocator(), readback_[frame].allocation, 0, VK_WHOLE_SIZE);
        // Lava and slime seen from outside: the points whose depth lies on
        // such a liquid, by the view that frame was drawn with, are left out
        // (eye_self_lit.hpp). None loaded near, or no depth: none.
        selfLitShare_ = 0.0f;
        const uint8_t* skip = nullptr;
        if (probed_[frame] && !selfLitPatches_.empty()) {
            vmaInvalidateAllocation(ctx_->getAllocator(), depthReadback_[frame].allocation, 0, VK_WHOLE_SIZE);
            selfLitShare_ = eye_self_lit::classify(
                selfLitPatches_, static_cast<const float*>(depthReadback_[frame].info.pMappedData), kWidth, kHeight,
                {kRegionLeft, kRegionTop, kRegionRight, kRegionBottom}, probedInverseViewProjection_[frame],
                selfLitSeen_);
            if (selfLitShare_ > 0.0f) skip = selfLitSeen_.data();
        }
        bool measuredAny = false;
        float measured = eye_adaptation::measureLog2(
            static_cast<const uint8_t*>(readback_[frame].info.pMappedData), kWidth, kHeight, bgra_, skip,
            &measuredAny);
        // Inside lava or slime the view is the liquid's own light: not
        // measured, held (eye_adaptation::selfLitTarget). So too a view
        // that is all such a liquid seen from outside.
        if (selfLitView_ || !measuredAny) {
            measured = adapting_ ? eye_adaptation::selfLitTarget(adaptedLog2_, params_)
                                 : eye_adaptation::selfLitStart(params_);
        }
        if (!adapting_) {
            adaptedLog2_ = eye_adaptation::initialAdaptation(measured, params_);
            adapting_ = true;
        }
        // A hitch - a loading stall, a dragged window - is not a long look.
        adaptedLog2_ = eye_adaptation::adapt(adaptedLog2_, measured, std::clamp(dt, 0.0f, 0.1f), params_);
        // The floor the visible lava or slime holds the exposure up to, at
        // the eye's own pace (eye_self_lit::withFloor).
        selfLitEased_ = eye_self_lit::easeShare(selfLitEased_, selfLitShare_, std::clamp(dt, 0.0f, 0.1f), params_);
        exposure_ = eye_self_lit::withFloor(eye_adaptation::exposureFor(adaptedLog2_, params_), selfLitEased_);
        if (log_) {
            logTimer_ += dt;
            if (logTimer_ >= 1.0f) {
                logTimer_ = 0.0f;
                LOG_WARNING("EyeAdaptation: measured ", measured, " adapted ", adaptedLog2_, " exposure ",
                            exposure_);
            }
        }
    }

    const auto barrier = [&](VkImage image, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 srcStage,
                             VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
        VkImageMemoryBarrier2 b{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = srcStage;
        b.srcAccessMask = srcAccess;
        b.dstStageMask = dstStage;
        b.dstAccessMask = dstAccess;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .baseMipLevel = 0, .levelCount = 1,
                              .baseArrayLayer = 0, .layerCount = 1};
        VkDependencyInfo dep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &b;
        cmdPipelineBarrier2(cmd, dep);
    };

    // The finished frame, as the sun shafts find it: in PRESENT_SRC, and
    // perhaps just read by them or by the water's copy.
    barrier(swapchainImage, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT);
    // Its last contents went to the buffer two frames ago.
    barrier(small_[frame].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT);

    VkImageBlit blit{};
    blit.srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .mipLevel = 0, .baseArrayLayer = 0,
                           .layerCount = 1};
    blit.dstSubresource = blit.srcSubresource;
    blit.srcOffsets[0] = {.x = static_cast<int32_t>(float(extent.width) * kRegionLeft),
                          .y = static_cast<int32_t>(float(extent.height) * kRegionTop), .z = 0};
    blit.srcOffsets[1] = {.x = static_cast<int32_t>(float(extent.width) * kRegionRight),
                          .y = static_cast<int32_t>(float(extent.height) * kRegionBottom), .z = 1};
    blit.dstOffsets[1] = {.x = static_cast<int32_t>(kWidth), .y = static_cast<int32_t>(kHeight), .z = 1};
    vkCmdBlitImage(cmd, swapchainImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, small_[frame].image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);

    // Back for the overlay pass, which loads it from PRESENT_SRC.
    barrier(swapchainImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    barrier(small_[frame].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT);

    VkBufferImageCopy copy{};
    copy.imageSubresource = blit.dstSubresource;
    copy.imageExtent = {.width = kWidth, .height = kHeight, .depth = 1};
    vkCmdCopyImageToBuffer(cmd, small_[frame].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           readback_[frame].buffer, 1, &copy);

    VkBufferMemoryBarrier2 toHost{.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
    toHost.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    toHost.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    toHost.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    toHost.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    toHost.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toHost.buffer = readback_[frame].buffer;
    toHost.offset = 0;
    toHost.size = VK_WHOLE_SIZE;
    VkDependencyInfo dep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.bufferMemoryBarrierCount = 1;
    dep.pBufferMemoryBarriers = &toHost;
    cmdPipelineBarrier2(cmd, dep);

    measured_[frame] = true;
    // The depth at the same points, only while lava or slime is loaded near.
    probed_[frame] = !selfLitPatches_.empty() && depth != nullptr && recordProbe(cmd, frame, *depth);
    if (probed_[frame]) probedInverseViewProjection_[frame] = inverseViewProjection;
}

bool EyeAdaptationPass::wantsComposite() const {
    return usable_ && compositePipeline_ != VK_NULL_HANDLE && std::abs(exposure_ - 1.0f) >= kNeutral;
}

void EyeAdaptationPass::destroyCopies() {
    for (uint32_t i = 0; i < MAX_FRAMES; i++) {
        destroyScreenTarget(*ctx_, frameCopy_[i]);
        destroyScreenTarget(*ctx_, mask_[i]);
        destroyScreenTarget(*ctx_, blur_[i]);
    }
    copyExtent_ = {};
    maskExtent_ = {};
    cell_ = 0;
    // The frame's copy may have stood in for the depth in a slot's sets.
    for (bool& w : depthSetWritten_) w = false;
}

bool EyeAdaptationPass::ensureCopies(VkExtent2D extent) {
    if (extent.width == copyExtent_.width && extent.height == copyExtent_.height &&
        frameCopy_[0].image != VK_NULL_HANDLE) {
        return true;
    }
    // Both slots' copies are replaced, and the other slot's frame may still
    // be reading its own. A resize is rare enough to wait for it.
    ::wowee::rendering::deviceWaitIdle(ctx_->getDevice());
    destroyCopies();
    const VkFormat format = ctx_->getSwapchainFormat();
    const uint32_t cell = eye_adaptation::glareCell(extent.height);
    const VkExtent2D maskExtent{.width = (extent.width + cell - 1) / cell, .height = (extent.height + cell - 1) / cell};
    for (uint32_t i = 0; i < MAX_FRAMES; i++) {
        if (!createScreenTarget(*ctx_, frameCopy_[i], extent, format,
                                VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT) ||
            !createScreenTarget(*ctx_, mask_[i], maskExtent, kMaskFormat,
                                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT) ||
            !createScreenTarget(*ctx_, blur_[i], maskExtent, kMaskFormat,
                                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)) {
            LOG_WARNING("EyeAdaptation: could not allocate the ", extent.width, "x", extent.height,
                        " frame copy - the exposure is left off");
            destroyCopies();
            return false;
        }
        VkDescriptorImageInfo frameIn{.sampler = sampler_, .imageView = frameCopy_[i].view,
                                      .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        // The composite reads the blurred mask, filtered; the blur reads the
        // mask texel for texel.
        VkDescriptorImageInfo maskIn{.sampler = linearSampler_, .imageView = blur_[i].view,
                                     .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo maskOut{.sampler = VK_NULL_HANDLE, .imageView = mask_[i].view,
                                      .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo blurIn{.sampler = sampler_, .imageView = mask_[i].view,
                                     .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo blurOut{.sampler = VK_NULL_HANDLE, .imageView = blur_[i].view,
                                      .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w[6]{};
        for (auto& write : w) {
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        }
        w[0].dstSet = compositeSets_[i];
        w[0].dstBinding = 0;
        w[0].pImageInfo = &frameIn;
        w[1].dstSet = compositeSets_[i];
        w[1].dstBinding = 1;
        w[1].pImageInfo = &maskIn;
        w[2].dstSet = maskSets_[i];
        w[2].dstBinding = 0;
        w[2].pImageInfo = &frameIn;
        w[3].dstSet = maskSets_[i];
        w[3].dstBinding = 1;
        w[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w[3].pImageInfo = &maskOut;
        w[4].dstSet = blurSets_[i];
        w[4].dstBinding = 0;
        w[4].pImageInfo = &blurIn;
        w[5].dstSet = blurSets_[i];
        w[5].dstBinding = 1;
        w[5].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w[5].pImageInfo = &blurOut;
        vkUpdateDescriptorSets(ctx_->getDevice(), 6, w, 0, nullptr);
    }
    copyExtent_ = extent;
    maskExtent_ = maskExtent;
    cell_ = cell;
    return true;
}

bool EyeAdaptationPass::prepareComposite(VkCommandBuffer cmd, uint32_t frame, VkImage swapchainImage,
                                         VkExtent2D extent, const SceneDepth& depth, bool holdDepth) {
    releaseDepth(cmd);
    if (frame >= MAX_FRAMES || cmd == VK_NULL_HANDLE || swapchainImage == VK_NULL_HANDLE || !wantsComposite() ||
        compositeSets_[frame] == VK_NULL_HANDLE || maskSets_[frame] == VK_NULL_HANDLE ||
        blurSets_[frame] == VK_NULL_HANDLE ||
        maskPipeline_ == VK_NULL_HANDLE || extent.width == 0 || extent.height == 0 || !ensureCopies(extent)) {
        return false;
    }
    const auto barrier = [&](VkImage image, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 srcStage,
                             VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
        VkImageMemoryBarrier2 b{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = srcStage;
        b.srcAccessMask = srcAccess;
        b.dstStageMask = dstStage;
        b.dstAccessMask = dstAccess;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .baseMipLevel = 0, .levelCount = 1,
                              .baseArrayLayer = 0, .layerCount = 1};
        VkDependencyInfo dep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &b;
        cmdPipelineBarrier2(cmd, dep);
    };
    // The frame with the shafts and the screen effects drawn over it, the
    // overlay pass that drew them ended.
    barrier(swapchainImage, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    // Its last contents were read by this slot's mask pass and composite two
    // frames ago.
    barrier(frameCopy_[frame].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageCopy copy{};
    copy.srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .mipLevel = 0, .baseArrayLayer = 0,
                           .layerCount = 1};
    copy.dstSubresource = copy.srcSubresource;
    copy.extent = {.width = extent.width, .height = extent.height, .depth = 1};
    vkCmdCopyImage(cmd, swapchainImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, frameCopy_[frame].image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    // Back for the overlay pass that draws from the copy over it.
    barrier(swapchainImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    barrier(frameCopy_[frame].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

    // The scene's depth for binding 2, which tells the sky; where there is
    // none to read, the frame's copy stands in, unread. This slot's sets
    // were last bound two frames ago, which has finished.
    const VkImageView depthView =
        depthSampleable_ && depth.image != VK_NULL_HANDLE ? depthView_.viewFor(*ctx_, depth.image, depth.generation)
                                                          : VK_NULL_HANDLE;
    const bool haveDepth = depthView != VK_NULL_HANDLE;
    const uint64_t depthSerial = haveDepth ? depthView_.serial : 0;
    if (!depthSetWritten_[frame] || depthSetSerial_[frame] != depthSerial) {
        VkDescriptorImageInfo depthIn{.sampler = sampler_, .imageView = haveDepth ? depthView : frameCopy_[frame].view,
                                      .imageLayout = haveDepth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                                               : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet w[2]{};
        for (uint32_t i = 0; i < 2; i++) {
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i].dstSet = i == 0 ? maskSets_[frame] : blurSets_[frame];
            w[i].dstBinding = 2;
            w[i].descriptorCount = 1;
            w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w[i].pImageInfo = &depthIn;
        }
        vkUpdateDescriptorSets(ctx_->getDevice(), 2, w, 0, nullptr);
        depthSetSerial_[frame] = depthSerial;
        depthSetWritten_[frame] = true;
    }
    const VkPipeline pipeline = haveDepth && depth.multisampled ? maskPipelineMs_ : maskPipeline_;
    // The depth from wherever the scene's last pass left it, to be sampled
    // through both passes - and back afterwards, so whatever comes next
    // finds it as it was. The names redrawn over the exposure read it in the
    // fragment stage.
    const auto depthBarrier = [&](VkImageLayout from, VkImageLayout to, bool toRead) {
        const VkPipelineStageFlags2 tests =
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        const VkPipelineStageFlags2 readers =
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        VkImageMemoryBarrier2 b{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = toRead ? (tests | readers) : readers;
        b.srcAccessMask = toRead ? VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : 0;
        b.dstStageMask = toRead ? readers : (tests | readers);
        b.dstAccessMask = toRead ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT
                                 : (VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = depth.image;
        b.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .baseMipLevel = 0, .levelCount = 1,
                              .baseArrayLayer = 0, .layerCount = 1};
        VkDependencyInfo dep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &b;
        cmdPipelineBarrier2(cmd, dep);
    };
    if (haveDepth) depthBarrier(depth.layout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, true);

    // Where the copy's sky is clipped white, one texel a cell. The mask's
    // last contents were read by this slot's composite two frames ago; all
    // of it is written again.
    barrier(mask_[frame].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    MaskPush maskPush{.frameWidth = static_cast<int32_t>(extent.width),
                      .frameHeight = static_cast<int32_t>(extent.height),
                      .cell = static_cast<int32_t>(cell_), .mode = 0, .depth = haveDepth ? 1 : 0};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, maskLayout_, 0, 1, &maskSets_[frame], 0, nullptr);
    vkCmdPushConstants(cmd, maskLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(maskPush), &maskPush);
    vkCmdDispatch(cmd, (maskExtent_.width + 7) / 8, (maskExtent_.height + 7) / 8, 1);
    barrier(mask_[frame].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    // The mask blurred wide, beside the mask itself, at the mask's own size
    // (eye_adaptation::blurMask): the composite reads both through one
    // smooth filter, four taps a pixel. Its last contents were read by this
    // slot's composite two frames ago.
    barrier(blur_[frame].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    maskPush.mode = 1;
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, maskLayout_, 0, 1, &blurSets_[frame], 0, nullptr);
    vkCmdPushConstants(cmd, maskLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(maskPush), &maskPush);
    vkCmdDispatch(cmd, (maskExtent_.width + 7) / 8, (maskExtent_.height + 7) / 8, 1);
    if (haveDepth && holdDepth) {
        heldDepth_ = depth;
        heldDepthView_ = depthView;
    } else if (haveDepth) {
        depthBarrier(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, depth.layout, false);
    }
    barrier(blur_[frame].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    return true;
}

void EyeAdaptationPass::releaseDepth(VkCommandBuffer cmd) {
    if (heldDepthView_ == VK_NULL_HANDLE || heldDepth_.image == VK_NULL_HANDLE || cmd == VK_NULL_HANDLE) return;
    const VkPipelineStageFlags2 tests =
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    const VkPipelineStageFlags2 readers =
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    VkImageMemoryBarrier2 b{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = readers;
    b.srcAccessMask = 0;
    b.dstStageMask = tests | readers;
    b.dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                      VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    b.newLayout = heldDepth_.layout;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = heldDepth_.image;
    b.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .baseMipLevel = 0, .levelCount = 1,
                          .baseArrayLayer = 0, .layerCount = 1};
    VkDependencyInfo dep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &b;
    cmdPipelineBarrier2(cmd, dep);
    heldDepth_ = {};
    heldDepthView_ = VK_NULL_HANDLE;
}

void EyeAdaptationPass::composite(VkCommandBuffer cmd, uint32_t frame) {
    if (frame >= MAX_FRAMES || !wantsComposite() || frameCopy_[frame].view == VK_NULL_HANDLE ||
        blur_[frame].view == VK_NULL_HANDLE || cell_ == 0) {
        return;
    }
    const CompositePush push{.exposure = exposure_, .cell = static_cast<float>(cell_)};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, compositePipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, compositeLayout_, 0, 1, &compositeSets_[frame], 0,
                            nullptr);
    vkCmdPushConstants(cmd, compositeLayout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    vkCmdDraw(cmd, 3, 1, 0, 0);
}

void EyeAdaptationPass::shutdown() {
    if (!ctx_) return;
    VkDevice device = ctx_->getDevice();
    ::wowee::rendering::deviceWaitIdle(device);
    for (uint32_t i = 0; i < MAX_FRAMES; i++) {
        destroyScreenTarget(*ctx_, small_[i]);
        if (readback_[i].buffer) vmaDestroyBuffer(ctx_->getAllocator(), readback_[i].buffer, readback_[i].allocation);
        readback_[i] = {};
        if (depthReadback_[i].buffer) {
            vmaDestroyBuffer(ctx_->getAllocator(), depthReadback_[i].buffer, depthReadback_[i].allocation);
        }
        depthReadback_[i] = {};
        probed_[i] = false;
        probeSets_[i] = VK_NULL_HANDLE;
        probeSetSerial_[i] = 0;
        measured_[i] = false;
        compositeSets_[i] = VK_NULL_HANDLE;
        maskSets_[i] = VK_NULL_HANDLE;
        blurSets_[i] = VK_NULL_HANDLE;
    }
    destroyCopies();
    destroy(device, descPool_);
    destroy(device, compositePipeline_);
    destroy(device, compositeLayout_);
    destroy(device, compositeSetLayout_);
    destroy(device, maskPipeline_);
    destroy(device, maskPipelineMs_);
    depthView_.destroy(device);
    for (bool& w : depthSetWritten_) w = false;
    destroy(device, maskLayout_);
    destroy(device, maskSetLayout_);
    destroy(device, probePipeline_);
    destroy(device, probePipelineMs_);
    destroy(device, probeLayout_);
    destroy(device, probeSetLayout_);
    sampler_ = VK_NULL_HANDLE;
    linearSampler_ = VK_NULL_HANDLE;
    compositeFormat_ = VK_FORMAT_UNDEFINED;
    usable_ = false;
    ctx_ = nullptr;
}

} // namespace rendering
} // namespace wowee
