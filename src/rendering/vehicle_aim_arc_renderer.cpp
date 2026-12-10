#include "rendering/vehicle_aim_arc_renderer.hpp"
#include "rendering/depth_convention.hpp"

#include "core/logger.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/blp_loader.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/vk_utils.hpp"

#include <algorithm>
#include <cstring>

namespace wowee::rendering {

namespace {
constexpr const char* kVert = "assets/shaders/vehicle_aim_arc.vert.spv";
constexpr const char* kFrag = "assets/shaders/vehicle_aim_arc.frag.spv";
static_assert(sizeof(game::vehicle_aim_arc::StripVertex) == 24, "the strip's vertices go up as they are");

/// The DBC's names carry stray spaces at their ends in some rows
/// ("Spells\Textures\Target_Line.blp ").
std::string trimmed(const std::string& s) {
    const auto b = s.find_first_not_of(" \t");
    if (b == std::string::npos) return {};
    const auto e = s.find_last_not_of(" \t");
    return s.substr(b, e - b + 1);
}
}  // namespace

VehicleAimArcRenderer::~VehicleAimArcRenderer() { shutdown(); }

bool VehicleAimArcRenderer::initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout,
                                       pipeline::AssetManager* assets) {
    if (!ctx || !assets) return false;
    if (vkCtx_) return true;
    vkCtx_ = ctx;
    assets_ = assets;
    perFrameLayout_ = perFrameLayout;
    VkDevice device = vkCtx_->getDevice();

    VkDescriptorSetLayoutBinding sampler{};
    sampler.binding = 0;
    sampler.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    sampler.descriptorCount = 1;
    sampler.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    textureLayout_ = createDescriptorSetLayout(device, {sampler});
    VkDescriptorPoolSize size{};
    size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    size.descriptorCount = kMaxTextures;
    VkDescriptorPoolCreateInfo pool{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets = kMaxTextures;
    pool.poolSizeCount = 1;
    pool.pPoolSizes = &size;
    if (!textureLayout_ || vkCreateDescriptorPool(device, &pool, nullptr, &descriptorPool_) != VK_SUCCESS) {
        shutdown();
        return false;
    }
    pipelineLayout_ = createPipelineLayout(device, {perFrameLayout_, textureLayout_}, {});
    if (!pipelineLayout_ || !buildPipeline()) {
        shutdown();
        return false;
    }
    for (uint32_t f = 0; f < MAX_FRAMES_IN_FLIGHT; ++f) {
        AllocatedBuffer buf = createBuffer(vkCtx_->getAllocator(),
                                           kMaxVertices * sizeof(game::vehicle_aim_arc::StripVertex),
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

void VehicleAimArcRenderer::shutdown() {
    if (!vkCtx_) return;
    VkDevice device = vkCtx_->getDevice();
    VmaAllocator allocator = vkCtx_->getAllocator();
    ::wowee::rendering::deviceWaitIdle(device);
    for (uint32_t f = 0; f < MAX_FRAMES_IN_FLIGHT; ++f) {
        destroy(allocator, vertexBuffer_[f], vertexAlloc_[f]);
        vertexMapped_[f] = nullptr;
    }
    for (auto& [path, t] : textures_) {
        if (t.texture) t.texture->destroy(device, allocator);
    }
    textures_.clear();
    destroy(device, pipeline_);
    destroy(device, pipelineLayout_);
    destroy(device, descriptorPool_);
    destroy(device, textureLayout_);
    strip_.clear();
    vkCtx_ = nullptr;
}

bool VehicleAimArcRenderer::buildPipeline() {
    VkDevice device = vkCtx_->getDevice();
    auto shaders = loadShaderPair(device, kVert, kFrag, "vehicle_aim_arc");
    if (!shaders) return false;
    using V = game::vehicle_aim_arc::StripVertex;
    const VkVertexInputAttributeDescription attributes[3] = {
        {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT,
         .offset = static_cast<uint32_t>(offsetof(V, position))},
        {.location = 1, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT,
         .offset = static_cast<uint32_t>(offsetof(V, uv))},
        {.location = 2, .binding = 0, .format = VK_FORMAT_R32_SFLOAT,
         .offset = static_cast<uint32_t>(offsetof(V, alpha))},
    };
    // Blend mode 3 (0x006fdfb0 sets state 6 to 3): source alpha and one, the
    // alpha left alone. States 0xb (depth write) and 0xf (cull) are 0, the
    // fog (0xc) and the lighting (0x11) off.
    VkPipelineColorBlendAttachmentState add = PipelineBuilder::blendAdditive();
    add.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    add.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
    add.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    add.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    pipeline_ = PipelineBuilder()
        .setShaders(shaders.vertStage, shaders.fragStage)
        .setVertexInput({tightVertexBinding(sizeof(V))}, {attributes[0], attributes[1], attributes[2]})
        .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP)
        .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
        .setDepthTest(true, false, depth::kNearerOrEqual)
        .setColorBlendAttachment(add)
        .setMultisample(vkCtx_->getMsaaSamples())
        .setLayout(pipelineLayout_)
        .setRenderPass(vkCtx_->getImGuiRenderPass())
        .setDynamicStates(viewportAndScissorDynamic())
        .build(device, vkCtx_->getPipelineCache());
    return pipeline_ != VK_NULL_HANDLE;
}

void VehicleAimArcRenderer::recreatePipelines() {
    if (!vkCtx_) return;
    destroy(vkCtx_->getDevice(), pipeline_);
    if (!buildPipeline()) LOG_WARNING("VehicleAimArcRenderer: pipeline recreation failed");
}

VkDescriptorSet VehicleAimArcRenderer::textureSet(const std::string& rawPath) {
    const std::string path = trimmed(rawPath);
    if (path.empty() || !vkCtx_ || !assets_) return VK_NULL_HANDLE;
    if (auto it = textures_.find(path); it != textures_.end()) return it->second.set;
    Texture& t = textures_[path];
    if (textures_.size() > kMaxTextures) return VK_NULL_HANDLE;
    VkDevice device = vkCtx_->getDevice();
    pipeline::BLPImage image = assets_->loadTexture(path);
    auto texture = std::make_unique<VkTexture>();
    if (!image.isValid() ||
        !texture->upload(*vkCtx_, image.data.data(), image.width, image.height, VK_FORMAT_R8G8B8A8_UNORM, true)) {
        LOG_WARNING("VehicleAimArcRenderer: ", path, " unavailable");
        return VK_NULL_HANDLE;
    }
    // u runs along the path past 1 (the repeat a point), v across it.
    texture->createSampler(device, VK_FILTER_LINEAR, VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT);
    if (!texture->isValid()) return VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo alloc{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = descriptorPool_;
    alloc.descriptorSetCount = 1;
    alloc.pSetLayouts = &textureLayout_;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(device, &alloc, &set) != VK_SUCCESS) {
        texture->destroy(device, vkCtx_->getAllocator());
        return VK_NULL_HANDLE;
    }
    VkDescriptorImageInfo imageInfo = texture->descriptorInfo();
    VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &imageInfo;
    vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    t.texture = std::move(texture);
    t.set = set;
    return set;
}

void VehicleAimArcRenderer::setStrip(std::vector<game::vehicle_aim_arc::StripVertex> strip,
                                     const std::string& texture) {
    strip_ = std::move(strip);
    if (strip_.size() > kMaxVertices) strip_.resize(kMaxVertices);
    texture_ = texture;
}

void VehicleAimArcRenderer::render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet) {
    // 0x006fdfb0 draws nothing without its texture (DAT_00ca0ad0).
    if (strip_.size() < 4 || !pipeline_ || !vkCtx_) return;
    const VkDescriptorSet set = textureSet(texture_);
    if (set == VK_NULL_HANDLE) return;
    const uint32_t frame = vkCtx_->getCurrentFrame() % MAX_FRAMES_IN_FLIGHT;
    if (!vertexBuffer_[frame] || !vertexMapped_[frame]) return;
    std::memcpy(vertexMapped_[frame], strip_.data(), strip_.size() * sizeof(strip_[0]));
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
    const VkDescriptorSet sets[2] = {perFrameSet, set};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout_, 0, 2, sets, 0, nullptr);
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &vertexBuffer_[frame], &offset);
    vkCmdDraw(cmd, static_cast<uint32_t>(strip_.size()), 1, 0, 0);
}

}  // namespace wowee::rendering
