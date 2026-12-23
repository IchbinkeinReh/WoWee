#include "rendering/motion_vectors.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "core/logger.hpp"
#include "rendering/camera.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"

namespace wowee {
namespace rendering {

namespace {

// motion_frame.glsli's MotionFrame, std140.
struct MotionFrameUBO {
    glm::mat4 depthToPrevClip;
    glm::mat4 depthToCurrClip;
    glm::mat4 jitteredViewProj;
    glm::mat4 currViewProj;
    glm::mat4 prevViewProj;
    glm::vec4 renderSize;  // w, h, 1/w, 1/h
    glm::vec4 params;      // x: how near an object's depth must be to the scene's, relative
};
static_assert(sizeof(MotionFrameUBO) == 352, "motion_frame.glsli reads 352 bytes");

// A fragment of an object belongs to the surface the depth buffer holds when
// the two depths agree to this, relative: the object is drawn with the same
// matrices, in another order of operations, and the scene's own rounding of a
// world position far from the origin is about a ten-thousandth of the depth.
constexpr float kDepthTolerance = 1.0e-3f;

void imageBarrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                  VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                  VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {
    VkImageMemoryBarrier b{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = from;
    b.newLayout = to;
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

}  // namespace

std::vector<VkPipelineColorBlendAttachmentState> motionObjectBlends() {
    VkPipelineColorBlendAttachmentState vec = PipelineBuilder::blendDisabled();
    vec.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT;
    VkPipelineColorBlendAttachmentState none = PipelineBuilder::blendDisabled();
    none.colorWriteMask = 0;
    return {vec, none};
}

std::vector<VkPipelineColorBlendAttachmentState> motionReactiveBlends() {
    VkPipelineColorBlendAttachmentState none = PipelineBuilder::blendDisabled();
    none.colorWriteMask = 0;
    VkPipelineColorBlendAttachmentState most = PipelineBuilder::blendDisabled();
    most.blendEnable = VK_TRUE;
    most.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    most.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
    most.colorBlendOp = VK_BLEND_OP_MAX;
    most.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    most.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    most.alphaBlendOp = VK_BLEND_OP_MAX;
    most.colorWriteMask = VK_COLOR_COMPONENT_R_BIT;
    return {none, most};
}

// ============================ MotionObjectPipeline ============================

bool MotionObjectPipeline::ensureLayout(VkDevice device, const VkDescriptorSetLayout* sets, uint32_t setCount,
                                        uint32_t pushBytes) {
    if (layout) return true;
    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT, 0, pushBytes};
    VkPipelineLayoutCreateInfo pl{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = setCount;
    pl.pSetLayouts = sets;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;
    return vkCreatePipelineLayout(device, &pl, nullptr, &layout) == VK_SUCCESS;
}

bool MotionObjectPipeline::build(VkContext* ctx, VkRenderPass renderPass, const char* vertexShader,
                                 const VkVertexInputBindingDescription& binding,
                                 const std::vector<VkVertexInputAttributeDescription>& attributes) {
    VkDevice device = ctx->getDevice();
    destroy(device, pipeline);
    pass = VK_NULL_HANDLE;
    if (!layout) return false;
    VkShaderModule vert, frag;
    if (!vert.loadFromFile(device, vertexShader) ||
        !frag.loadFromFile(device, "assets/shaders/motion_object.frag.spv")) {
        LOG_ERROR("Motion vectors: shaders could not be loaded (", vertexShader, ")");
        return false;
    }
    pipeline = PipelineBuilder()
                   .setShaders(vert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT), frag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
                   .setVertexInput({binding}, attributes)
                   .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
                   .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
                   .setNoDepthTest()
                   .setColorBlendAttachments(motionObjectBlends())
                   .setMultisample(VK_SAMPLE_COUNT_1_BIT)
                   .setLayout(layout)
                   .setRenderPass(renderPass)
                   .setDynamicStates(viewportAndScissorDynamic())
                   .build(device, ctx->getPipelineCache());
    pass = renderPass;
    return pipeline != VK_NULL_HANDLE;
}

void MotionObjectPipeline::release(VkDevice device) {
    destroy(device, pipeline);
    destroy(device, layout);
    pass = VK_NULL_HANDLE;
}

// ============================== MotionUploadRing ==============================

bool MotionUploadRing::initialize(VkContext* ctx, VkShaderStageFlags stages) {
    ctx_ = ctx;
    VkDevice device = ctx->getDevice();
    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    binding.descriptorCount = 1;
    binding.stageFlags = stages;
    VkDescriptorSetLayoutCreateInfo li{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 1;
    li.pBindings = &binding;
    if (vkCreateDescriptorSetLayout(device, &li, nullptr, &layout_) != VK_SUCCESS) return false;
    VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    VkDescriptorPoolCreateInfo pi{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = 2;
    pi.poolSizeCount = 1;
    pi.pPoolSizes = &size;
    if (vkCreateDescriptorPool(device, &pi, nullptr, &pool_) != VK_SUCCESS) return false;
    const VkDescriptorSetLayout layouts[2] = {layout_, layout_};
    VkDescriptorSetAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = pool_;
    ai.descriptorSetCount = 2;
    ai.pSetLayouts = layouts;
    return vkAllocateDescriptorSets(device, &ai, set_) == VK_SUCCESS;
}

void MotionUploadRing::shutdown() {
    if (!ctx_) return;
    VkDevice device = ctx_->getDevice();
    for (int s = 0; s < 2; ++s) {
        if (buffer_[s]) vmaDestroyBuffer(ctx_->getAllocator(), buffer_[s], alloc_[s]);
        buffer_[s] = VK_NULL_HANDLE;
        alloc_[s] = VK_NULL_HANDLE;
        mapped_[s] = nullptr;
        capacity_[s] = 0;
        set_[s] = VK_NULL_HANDLE;
    }
    destroy(device, pool_);
    destroy(device, layout_);
    ctx_ = nullptr;
}

void MotionUploadRing::releaseBuffers() {
    if (!ctx_) return;
    VmaAllocator allocator = ctx_->getAllocator();
    for (int s = 0; s < 2; ++s) {
        if (!buffer_[s]) continue;
        ::VkBuffer old = buffer_[s];
        VmaAllocation oldAlloc = alloc_[s];
        ctx_->deferAfterAllFrameFences([allocator, old, oldAlloc]() { vmaDestroyBuffer(allocator, old, oldAlloc); });
        buffer_[s] = VK_NULL_HANDLE;
        alloc_[s] = VK_NULL_HANDLE;
        mapped_[s] = nullptr;
        capacity_[s] = 0;
    }
}

glm::mat4* MotionUploadRing::reserve(uint32_t slot, uint32_t count) {
    if (!ctx_ || slot >= 2 || !set_[slot]) return nullptr;
    if (count > capacity_[slot] || !mapped_[slot]) {
        const uint32_t cap = std::max<uint32_t>(4096, count + count / 2);
        VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = VkDeviceSize(cap) * sizeof(glm::mat4);
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        ::VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation a = VK_NULL_HANDLE;
        VmaAllocationInfo info{};
        if (createVmaBuffer(ctx_->getAllocator(), &bci, &aci, &buffer, &a, &info) != VK_SUCCESS ||
            !info.pMappedData) {
            if (buffer) vmaDestroyBuffer(ctx_->getAllocator(), buffer, a);
            return nullptr;
        }
        // The slot's last frame is fenced; the frame before it may still read
        // the other slot, never this one, but the old buffer goes only once
        // every frame in flight is done all the same.
        if (buffer_[slot]) {
            VmaAllocator allocator = ctx_->getAllocator();
            ::VkBuffer old = buffer_[slot];
            VmaAllocation oldAlloc = alloc_[slot];
            ctx_->deferAfterAllFrameFences([allocator, old, oldAlloc]() { vmaDestroyBuffer(allocator, old, oldAlloc); });
        }
        buffer_[slot] = buffer;
        alloc_[slot] = a;
        mapped_[slot] = info.pMappedData;
        capacity_[slot] = cap;
        const VkDescriptorBufferInfo bi{buffer, 0, bci.size};
        VkWriteDescriptorSet w{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set_[slot];
        w.dstBinding = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &bi;
        vkUpdateDescriptorSets(ctx_->getDevice(), 1, &w, 0, nullptr);
    }
    return static_cast<glm::mat4*>(mapped_[slot]);
}

// ============================== MotionVectorPass ==============================

MotionVectorPass::~MotionVectorPass() { shutdown(); }

int MotionVectorPass::debugMode() {
    static const int mode = [] {
        const char* v = std::getenv("WOWEE_MOTION_DEBUG");
        return (v && *v) ? std::atoi(v) : 0;
    }();
    return mode;
}

bool MotionVectorPass::initialize(VkContext* ctx) {
    if (ctx_) return true;
    ctx_ = ctx;
    VkDevice device = ctx->getDevice();

    // The pass: the vectors loaded over the camera's, the mask cleared, the
    // depth read-only (tested by the reactive draws, sampled by the others).
    {
        VkAttachmentDescription att[3]{};
        att[0].format = VK_FORMAT_R16G16_SFLOAT;
        att[0].samples = VK_SAMPLE_COUNT_1_BIT;
        att[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att[0].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        att[1] = att[0];
        att[1].format = VK_FORMAT_R8_UNORM;
        att[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        att[2].format = ctx->getDepthFormat();
        att[2].samples = VK_SAMPLE_COUNT_1_BIT;
        att[2].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att[2].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att[2].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att[2].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att[2].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        att[2].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        const VkAttachmentReference colours[2] = {{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                                                  {1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}};
        const VkAttachmentReference depthRef{2, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 2;
        sub.pColorAttachments = colours;
        sub.pDepthStencilAttachment = &depthRef;
        VkSubpassDependency deps[2]{};
        deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
        deps[0].dstSubpass = 0;
        deps[0].srcStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                               VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        deps[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
        deps[1].srcSubpass = 0;
        deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[1].dstStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        VkRenderPassCreateInfo rp{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        rp.attachmentCount = 3;
        rp.pAttachments = att;
        rp.subpassCount = 1;
        rp.pSubpasses = &sub;
        rp.dependencyCount = 2;
        rp.pDependencies = deps;
        if (vkCreateRenderPass(device, &rp, nullptr, &pass_) != VK_SUCCESS) {
            LOG_ERROR("Motion vectors: render pass could not be made");
            shutdown();
            return false;
        }
    }

    // Set 0 of every object draw and of the camera's: the frame's matrices and
    // the scene's depth.
    {
        VkDescriptorSetLayoutBinding b[2]{};
        b[0].binding = 0;
        b[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        b[0].descriptorCount = 1;
        b[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
        b[1].binding = 1;
        b[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[1].descriptorCount = 1;
        b[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
        VkDescriptorSetLayoutCreateInfo li{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = 2;
        li.pBindings = b;
        vkCreateDescriptorSetLayout(device, &li, nullptr, &frameLayout_);

        VkDescriptorSetLayoutBinding t{};
        t.binding = 0;
        t.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        t.descriptorCount = 1;
        t.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        li.bindingCount = 1;
        li.pBindings = &t;
        vkCreateDescriptorSetLayout(device, &li, nullptr, &targetLayout_);

        VkDescriptorSetLayoutBinding d[2]{};
        for (uint32_t i = 0; i < 2; ++i) {
            d[i].binding = i;
            d[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            d[i].descriptorCount = 1;
            d[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        }
        li.bindingCount = 2;
        li.pBindings = d;
        vkCreateDescriptorSetLayout(device, &li, nullptr, &debugLayout_);
    }
    if (!frameLayout_ || !targetLayout_ || !debugLayout_) {
        LOG_ERROR("Motion vectors: descriptor layouts could not be made");
        shutdown();
        return false;
    }
    {
        const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2},
                                              {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4},
                                              {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
        VkDescriptorPoolCreateInfo pi{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pi.maxSets = 4;
        pi.poolSizeCount = 3;
        pi.pPoolSizes = sizes;
        if (vkCreateDescriptorPool(device, &pi, nullptr, &pool_) != VK_SUCCESS) {
            shutdown();
            return false;
        }
        const VkDescriptorSetLayout layouts[4] = {frameLayout_, frameLayout_, targetLayout_, debugLayout_};
        VkDescriptorSet sets[4]{};
        VkDescriptorSetAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = pool_;
        ai.descriptorSetCount = 4;
        ai.pSetLayouts = layouts;
        if (vkAllocateDescriptorSets(device, &ai, sets) != VK_SUCCESS) {
            shutdown();
            return false;
        }
        frameSet_[0] = sets[0];
        frameSet_[1] = sets[1];
        targetSet_ = sets[2];
        debugSet_ = sets[3];
    }
    for (int s = 0; s < 2; ++s) {
        VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = sizeof(MotionFrameUBO);
        bci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info{};
        if (createVmaBuffer(ctx->getAllocator(), &bci, &aci, &ubo_[s], &uboAlloc_[s], &info) != VK_SUCCESS ||
            !info.pMappedData) {
            shutdown();
            return false;
        }
        uboMapped_[s] = info.pMappedData;
        const VkDescriptorBufferInfo bi{ubo_[s], 0, sizeof(MotionFrameUBO)};
        VkWriteDescriptorSet w{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = frameSet_[s];
        w.dstBinding = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        w.pBufferInfo = &bi;
        vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
    }
    {
        VkSamplerCreateInfo si{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.minFilter = VK_FILTER_NEAREST;
        si.magFilter = VK_FILTER_NEAREST;
        si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        nearest_ = ctx->getOrCreateSampler(si);
    }
    // The camera's vectors.
    {
        const VkDescriptorSetLayout layouts[2] = {frameLayout_, targetLayout_};
        VkPipelineLayoutCreateInfo pl{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 2;
        pl.pSetLayouts = layouts;
        vkCreatePipelineLayout(device, &pl, nullptr, &cameraLayout_);
        VkShaderModule comp;
        if (!cameraLayout_ || !comp.loadFromFile(device, "assets/shaders/motion_camera.comp.spv")) {
            LOG_ERROR("Motion vectors: motion_camera.comp.spv could not be loaded");
            shutdown();
            return false;
        }
        VkComputePipelineCreateInfo ci{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = comp.stageInfo(VK_SHADER_STAGE_COMPUTE_BIT);
        ci.layout = cameraLayout_;
        if (vkCreateComputePipelines(device, ctx->getPipelineCache(), 1, &ci, nullptr, &cameraPipeline_) !=
            VK_SUCCESS) {
            LOG_ERROR("Motion vectors: camera pipeline could not be made");
            shutdown();
            return false;
        }
    }
    resetRequested_ = true;
    return true;
}

void MotionVectorPass::shutdown() {
    if (!ctx_) return;
    VkDevice device = ctx_->getDevice();
    destroyTargets();
    destroy(device, debugPipeline_);
    destroy(device, debugPipelineLayout_);
    destroy(device, cameraPipeline_);
    destroy(device, cameraLayout_);
    for (int s = 0; s < 2; ++s) {
        if (ubo_[s]) vmaDestroyBuffer(ctx_->getAllocator(), ubo_[s], uboAlloc_[s]);
        ubo_[s] = VK_NULL_HANDLE;
        uboAlloc_[s] = VK_NULL_HANDLE;
        uboMapped_[s] = nullptr;
        frameSet_[s] = VK_NULL_HANDLE;
    }
    targetSet_ = VK_NULL_HANDLE;
    debugSet_ = VK_NULL_HANDLE;
    destroy(device, pool_);
    destroy(device, debugLayout_);
    destroy(device, targetLayout_);
    destroy(device, frameLayout_);
    if (pass_) vkDestroyRenderPass(device, pass_, nullptr);
    pass_ = VK_NULL_HANDLE;
    nearest_ = VK_NULL_HANDLE;
    ctx_ = nullptr;
}

bool MotionVectorPass::createTargets(uint32_t width, uint32_t height, VkImageView sceneDepthView) {
    if (!ctx_ || !pass_ || width == 0 || height == 0 || !sceneDepthView) return false;
    destroyTargets();
    VkDevice device = ctx_->getDevice();
    VmaAllocator alloc = ctx_->getAllocator();
    motion_ = createImage(device, alloc, width, height, VK_FORMAT_R16G16_SFLOAT,
                          VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                              VK_IMAGE_USAGE_SAMPLED_BIT);
    reactive_ = createImage(device, alloc, width, height, VK_FORMAT_R8_UNORM,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    if (!motion_.image || !reactive_.image) {
        LOG_ERROR("Motion vectors: targets could not be made at ", width, "x", height);
        destroyTargets();
        return false;
    }
    const VkImageView views[3] = {motion_.imageView, reactive_.imageView, sceneDepthView};
    VkFramebufferCreateInfo fi{.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = pass_;
    fi.attachmentCount = 3;
    fi.pAttachments = views;
    fi.width = width;
    fi.height = height;
    fi.layers = 1;
    if (vkCreateFramebuffer(device, &fi, nullptr, &framebuffer_) != VK_SUCCESS) {
        destroyTargets();
        return false;
    }
    extent_ = {width, height};

    VkDescriptorImageInfo depthInfo{nearest_, sceneDepthView, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo storeInfo{VK_NULL_HANDLE, motion_.imageView, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo debugInfo[2] = {{nearest_, motion_.imageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                          {nearest_, reactive_.imageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    VkWriteDescriptorSet w[5]{};
    for (int s = 0; s < 2; ++s) {
        w[s].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[s].dstSet = frameSet_[s];
        w[s].dstBinding = 1;
        w[s].descriptorCount = 1;
        w[s].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[s].pImageInfo = &depthInfo;
    }
    w[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[2].dstSet = targetSet_;
    w[2].dstBinding = 0;
    w[2].descriptorCount = 1;
    w[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    w[2].pImageInfo = &storeInfo;
    for (int i = 0; i < 2; ++i) {
        w[3 + i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[3 + i].dstSet = debugSet_;
        w[3 + i].dstBinding = static_cast<uint32_t>(i);
        w[3 + i].descriptorCount = 1;
        w[3 + i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[3 + i].pImageInfo = &debugInfo[i];
    }
    // The sets may still be read by a frame in flight that drew with the old
    // targets: those were destroyed after a wait for the device (the caller
    // remakes its targets only there), so nothing is.
    vkUpdateDescriptorSets(device, 5, w, 0, nullptr);
    resetRequested_ = true;
    return true;
}

void MotionVectorPass::destroyTargets() {
    if (!ctx_) return;
    VkDevice device = ctx_->getDevice();
    if (framebuffer_) vkDestroyFramebuffer(device, framebuffer_, nullptr);
    framebuffer_ = VK_NULL_HANDLE;
    destroyImage(device, ctx_->getAllocator(), motion_);
    destroyImage(device, ctx_->getAllocator(), reactive_);
    extent_ = {};
    havePrevious_ = false;
}

uint64_t MotionVectorPass::targetBytes() const {
    return uint64_t(extent_.width) * extent_.height * (4 + 1);
}

void MotionVectorPass::record(VkCommandBuffer cmd, const Camera& camera, uint64_t frameNumber) {
    if (!ready() || !cameraPipeline_) return;
    const uint32_t slot = ctx_->getCurrentFrame() % 2;

    // Whether the history goes on from the previous frame.
    motion_history::HistoryFrame now;
    now.frame = frameNumber;
    now.cameraPos = camera.getPosition();
    now.forward = camera.getForward();
    now.width = extent_.width;
    now.height = extent_.height;
    historyCut_ = motion_history::historyCut(havePrevious_, previous_, now, resetRequested_);
    resetRequested_ = false;

    const glm::dmat4 jittered(camera.getViewProjectionMatrix());
    const glm::dmat4 unjittered(camera.getUnjitteredViewProjectionMatrix());
    const glm::dvec3 camPos(camera.getPosition());
    const glm::dmat4 prev = historyCut_ ? unjittered : prevUnjitteredViewProj_;
    const motion_history::MotionMatrices m = motion_history::buildMotionMatrices(jittered, unjittered, prev, camPos);

    MotionFrameUBO ubo{};
    ubo.depthToPrevClip = m.depthToPrevClip;
    ubo.depthToCurrClip = m.depthToCurrClip;
    ubo.jitteredViewProj = m.jitteredViewProj;
    ubo.currViewProj = m.currViewProj;
    ubo.prevViewProj = m.prevViewProj;
    ubo.renderSize = glm::vec4(static_cast<float>(extent_.width), static_cast<float>(extent_.height),
                               1.0f / static_cast<float>(extent_.width), 1.0f / static_cast<float>(extent_.height));
    ubo.params = glm::vec4(kDepthTolerance, 0.0f, 0.0f, 0.0f);
    std::memcpy(uboMapped_[slot], &ubo, sizeof(ubo));

    // 1. The camera's vectors, everywhere.
    imageBarrier(cmd, motion_.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                 VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                 VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cameraPipeline_);
    const VkDescriptorSet sets[2] = {frameSet_[slot], targetSet_};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cameraLayout_, 0, 2, sets, 0, nullptr);
    vkCmdDispatch(cmd, (extent_.width + 7) / 8, (extent_.height + 7) / 8, 1);
    imageBarrier(cmd, motion_.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);

    // 2. What moves on its own, and the reactive mask.
    VkClearValue clears[3]{};
    clears[1].color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    VkRenderPassBeginInfo rb{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rb.renderPass = pass_;
    rb.framebuffer = framebuffer_;
    rb.renderArea.extent = extent_;
    rb.clearValueCount = 3;
    rb.pClearValues = clears;
    vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vp{0.0f, 0.0f, static_cast<float>(extent_.width), static_cast<float>(extent_.height), 0.0f, 1.0f};
    VkRect2D sc{{0, 0}, extent_};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    if (recorder_) {
        MotionDrawContext dc;
        dc.cmd = cmd;
        dc.renderPass = pass_;
        dc.frameLayout = frameLayout_;
        dc.frameSet = frameSet_[slot];
        dc.perFrameSet = perFrameSet_;
        dc.frameSlot = slot;
        dc.frameNumber = frameNumber;
        dc.cameraPos = camPos;
        dc.viewProj = camera.getViewProjectionMatrix();
        dc.extent = extent_;
        dc.historyCut = historyCut_;
        recorder_(dc);
    }
    vkCmdEndRenderPass(cmd);

    previous_ = now;
    havePrevious_ = true;
    prevUnjitteredViewProj_ = unjittered;
}

void MotionVectorPass::drawDebug(VkCommandBuffer cmd, VkRenderPass overlayPass, VkExtent2D outputExtent) {
    const int mode = debugMode();
    if (mode <= 0 || !ready() || !ctx_) return;
    VkDevice device = ctx_->getDevice();
    if (debugPipeline_ && debugPipelinePass_ != overlayPass) destroy(device, debugPipeline_);
    if (!debugPipelineLayout_) {
        VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(glm::vec4)};
        VkPipelineLayoutCreateInfo pl{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &debugLayout_;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &range;
        vkCreatePipelineLayout(device, &pl, nullptr, &debugPipelineLayout_);
    }
    if (!debugPipeline_ && debugPipelineLayout_) {
        VkShaderModule vert, frag;
        if (!vert.loadFromFile(device, "assets/shaders/postprocess.vert.spv") ||
            !frag.loadFromFile(device, "assets/shaders/motion_debug.frag.spv")) {
            return;
        }
        debugPipeline_ = PipelineBuilder()
                             .setShaders(vert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                                         frag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
                             .setVertexInput({}, {})
                             .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
                             .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
                             .setNoDepthTest()
                             .setColorBlendAttachment(PipelineBuilder::blendDisabled())
                             .setMultisample(VK_SAMPLE_COUNT_1_BIT)
                             .setLayout(debugPipelineLayout_)
                             .setRenderPass(overlayPass)
                             .setDynamicStates(viewportAndScissorDynamic())
                             .build(device, ctx_->getPipelineCache());
        debugPipelinePass_ = overlayPass;
    }
    if (!debugPipeline_) return;
    VkViewport vp{0.0f, 0.0f, static_cast<float>(outputExtent.width), static_cast<float>(outputExtent.height),
                  0.0f, 1.0f};
    VkRect2D sc{{0, 0}, outputExtent};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, debugPipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, debugPipelineLayout_, 0, 1, &debugSet_, 0,
                            nullptr);
    const glm::vec4 push(static_cast<float>(mode), static_cast<float>(extent_.width),
                         static_cast<float>(extent_.height), 0.0f);
    vkCmdPushConstants(cmd, debugPipelineLayout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    vkCmdDraw(cmd, 3, 1, 0, 0);
}

}  // namespace rendering
}  // namespace wowee
