#include "core/character_component.hpp"
#include "rendering/character_preview.hpp"
#include "rendering/glue_scene.hpp"
#include "rendering/imgui_texture.hpp"
#include "rendering/vk_utils.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/character_renderer.hpp"
#include "rendering/animation/animation_ids.hpp"
#include "rendering/vk_render_target.hpp"
#include "rendering/vk_texture.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_frame_data.hpp"
#include "rendering/camera.hpp"
#include "rendering/portrait_camera.hpp"
#include "rendering/renderer.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/m2_loader.hpp"
#include "pipeline/dbc_loader.hpp"
#include "pipeline/char_sections.hpp"
#include "pipeline/dbc_layout.hpp"
#include "core/appearance_composer.hpp"
#include "core/geoset_rules.hpp"
#include "core/item_attachments.hpp"
#include "pipeline/item_textures.hpp"
#include "pipeline/m2_asset_loader.hpp"
#include "core/logger.hpp"
#include <cstdlib>
#include "core/application.hpp"
#include <imgui.h>
#include <backends/imgui_impl_vulkan.h>
#include <glm/gtc/matrix_transform.hpp>
#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <cstring>

namespace wowee {
namespace rendering {

namespace {

/// WoW's own key bone numbering: 4 is the lower spine, 6 the head, 7 the jaw.
constexpr int32_t kKeyBoneHead = 6;

bool isFiniteVec3(const glm::vec3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

void frameCameraForModelBounds(Camera& camera, const glm::vec3& boundMin, const glm::vec3& boundMax) {
    if (!isFiniteVec3(boundMin) || !isFiniteVec3(boundMax)) {
        return;
    }

    const glm::vec3 extent = boundMax - boundMin;
    if (extent.z <= 0.0f) {
        return;
    }

    const float fovY = glm::radians(camera.getFovDegrees());
    const float tanHalfY = std::tan(fovY * 0.5f);
    if (!std::isfinite(tanHalfY) || tanHalfY <= 0.0f) {
        return;
    }

    const float tanHalfX = tanHalfY * std::max(camera.getAspectRatio(), 0.1f);
    const float height = std::max(extent.z, 0.1f);
    const float width = std::max(std::max(extent.x, extent.y), 0.1f);
    const float margin = 1.50f;
    const float distanceForHeight = (height * margin) / (2.0f * tanHalfY);
    const float distanceForWidth = (width * margin) / (2.0f * tanHalfX);
    const float distance = std::max({4.5f, distanceForHeight, distanceForWidth});
    const float centerZ = (boundMin.z + boundMax.z) * 0.5f;

    camera.setPosition(glm::vec3(0.0f, distance, centerZ));
    camera.setRotation(270.0f, 0.0f);
}

} // namespace

CharacterPreview::CharacterPreview() = default;

CharacterPreview::~CharacterPreview() {
    shutdown();
}

core::CharacterLook CharacterPreview::characterLook() {
    if (!appearanceGeosetsLoaded_ && assetManager_) {
        appearanceTables_ = core::loadAppearanceGeosetTables(*assetManager_);
        appearanceGeosetsLoaded_ = true;
    }
    core::CharacterLook look;
    look.raceId = static_cast<uint8_t>(race_);
    look.genderId = (gender_ == game::Gender::FEMALE ||
                     (gender_ == game::Gender::NONBINARY && useFemaleModel_)) ? 1u : 0u;
    look.classId = classId_;
    look.tabardDesigner = tabardDesigner_;
    look.skinId = skin_;
    look.faceId = face_;
    look.hairGeoset = appearanceTables_.hairGeoset(look.raceId, look.genderId, hairStyle_);
    if (const auto* f = appearanceTables_.facialColumns(look.raceId, look.genderId, facialHair_)) {
        look.facial = *f;
    }
    return look;
}

std::unordered_set<uint16_t> CharacterPreview::lookGeosets(const core::CharacterLook& look) {
    std::vector<uint16_t> ids;
    if (const auto* md = charRenderer_ ? charRenderer_->getModelData(PREVIEW_MODEL_ID) : nullptr) {
        for (const auto& batch : md->batches) ids.push_back(batch.submeshId);
    }
    if (!assetManager_) return {};
    return core::modelGeosetsShown(core::characterLookGeosets(*assetManager_, look), ids);
}

bool CharacterPreview::initialize(pipeline::AssetManager* am, int width, int height) {
    return beginInitialize(am, width, height) && initializeDone(true);
}

bool CharacterPreview::beginInitialize(pipeline::AssetManager* am, int width, int height) {
    assetManager_ = am;
    // If already initialized with valid resources, reuse them.
    // This avoids destroying GPU resources that may still be referenced by
    // an in-flight command buffer (compositePass recorded earlier this frame).
    if (renderTarget_ && renderTarget_->isValid() && charRenderer_ && camera_) {
        // Mark model as not loaded - loadCharacter() will handle instance cleanup
        modelLoaded_ = false;
        return true;
    }
    // On its way already.
    if (rendererBuilding_.started()) return true;
    initializeFailed_ = false;

    // Only where the view is actually being built. The render target, the
    // camera's aspect ratio and the composite are all sized from these, so
    // taking a new size while keeping a target built at the old one would put
    // every one of the three out of step with the image they are drawing into.
    if (width > 0) fboWidth_ = width;
    if (height > 0) fboHeight_ = height;

    auto* appRenderer = core::Application::getInstance().getRenderer();
    vkCtx_ = appRenderer ? appRenderer->getVkContext() : nullptr;
    VkDescriptorSetLayout perFrameLayout = appRenderer ? appRenderer->getPerFrameSetLayout() : VK_NULL_HANDLE;

    if (!vkCtx_ || perFrameLayout == VK_NULL_HANDLE) {
        LOG_ERROR("CharacterPreview: no VkContext or perFrameLayout available");
        return false;
    }

    // Create off-screen render target first (need its render pass for pipeline creation)
    createFBO();
    if (!renderTarget_ || !renderTarget_->isValid()) {
        LOG_ERROR("CharacterPreview: failed to create off-screen render target");
        return false;
    }

    // The CharacterRenderer with our off-screen render pass, on a thread of
    // its own: its pipelines are the driver's work of seconds with its cache
    // empty (BuiltBeside). Everything it is given outlives it: the target is
    // destroyed only after shutdown has taken it.
    rendererBuilding_.begin([ctx = vkCtx_, perFrameLayout, am, pass = renderTarget_->getRenderPass(),
                             samples = renderTarget_->getSampleCount()]() -> std::unique_ptr<CharacterRenderer> {
        auto renderer = std::make_unique<CharacterRenderer>();
        if (!renderer->initialize(ctx, perFrameLayout, am, pass, samples)) {
            LOG_ERROR("CharacterPreview: failed to initialize CharacterRenderer");
            return nullptr;
        }
        return renderer;
    });
    return true;
}

bool CharacterPreview::initializeDone(bool wait) {
    if (charRenderer_ && camera_) return true;
    if (!rendererBuilding_.started() || (!wait && rendererBuilding_.pending())) return false;
    charRenderer_ = rendererBuilding_.take(true);
    if (!charRenderer_) {
        initializeFailed_ = true;
        return false;
    }

    // Configure lighting for character preview
    // Use distant fog to avoid clipping, enable shadows for visual depth
    charRenderer_->setFog(glm::vec3(0.05f, 0.05f, 0.1f), 9999.0f, 10000.0f);

    camera_ = std::make_unique<Camera>();
    // Portrait-style camera: WoW Z-up coordinate system
    // Model at origin, camera positioned along +Y looking toward -Y
    camera_->setFov(30.0f);
    camera_->setAspectRatio(static_cast<float>(fboWidth_) / static_cast<float>(fboHeight_));
    // Pull camera back far enough to see full body + head with margin
    camera_->setPosition(glm::vec3(0.0f, 4.5f, 0.9f));
    camera_->setRotation(270.0f, 0.0f);

    LOG_INFO("CharacterPreview initialized (", fboWidth_, "x", fboHeight_, ")");
    return true;
}

void CharacterPreview::shutdown() {
    // Unregister from renderer before destroying resources
    auto* appRenderer = core::Application::getInstance().getRenderer();
    if (appRenderer) appRenderer->unregisterPreview(this);

    // What is still being made is taken first: it was given the target.
    (void)rendererBuilding_.take(true);
    if (!effects_) effects_ = effectsBuilding_.take(true);
    effectsFailed_ = false;
    if (effects_) {
        effects_->shutdown();
        effects_.reset();
    }
    effectTwins_.clear();
    effectless_.clear();
    if (charRenderer_) {
        charRenderer_->shutdown();
        charRenderer_.reset();
    }
    camera_.reset();
    destroyFBO();
    modelLoaded_ = false;
    compositeRendered_ = false;
    instanceId_ = 0;
}

void CharacterPreview::createFBO() {
    if (!vkCtx_) return;
    VkDevice device = vkCtx_->getDevice();
    VmaAllocator allocator = vkCtx_->getAllocator();

    // 1. Create off-screen render target with depth
    // WOWEE_PREVIEW_MSAA=1|2|4|8 overrides the preview's own sample count. A
    // diagnostic for the NVIDIA device loss at character select (#154), which
    // needs scene MSAA on and a draw into this 4x pass: it separates "the
    // preview's multisampling" from "the scene's".
    static const VkSampleCountFlagBits previewSamples = [] {
        const char* v = std::getenv("WOWEE_PREVIEW_MSAA");
        if (!v || !*v) return VK_SAMPLE_COUNT_4_BIT;
        switch (std::atoi(v)) {
            case 1: return VK_SAMPLE_COUNT_1_BIT;
            case 2: return VK_SAMPLE_COUNT_2_BIT;
            case 8: return VK_SAMPLE_COUNT_8_BIT;
            default: return VK_SAMPLE_COUNT_4_BIT;
        }
    }();
    if (previewSamples != VK_SAMPLE_COUNT_4_BIT) {
        LOG_WARNING("CharacterPreview: WOWEE_PREVIEW_MSAA - ", static_cast<int>(previewSamples),
                    "x instead of 4x");
    }
    renderTarget_ = std::make_unique<VkRenderTarget>();
    if (!renderTarget_->create(*vkCtx_, fboWidth_, fboHeight_, VK_FORMAT_R8G8B8A8_UNORM, true,
                               previewSamples)) {
        LOG_ERROR("CharacterPreview: failed to create render target");
        renderTarget_.reset();
        return;
    }

    // 1b. Transition the color image from UNDEFINED to SHADER_READ_ONLY_OPTIMAL
    // so that ImGui::Image doesn't sample an image in UNDEFINED layout before
    // the first compositePass runs.
    {
        VkCommandBuffer cmd = vkCtx_->beginSingleTimeCommands();
        VkImageMemoryBarrier2 barrier{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        barrier.srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = renderTarget_->getColorImage();
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        VkDependencyInfo barrierDep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        barrierDep.dependencyFlags = 0;
        barrierDep.imageMemoryBarrierCount = 1;
        barrierDep.pImageMemoryBarriers = &barrier;
        cmdPipelineBarrier2(cmd, barrierDep);
        vkCtx_->endSingleTimeCommands(cmd);
    }

    // 2. Create 1x1 dummy depth texture (shadow map placeholder, depth=1.0 = no shadow).
    //    Must be a depth format for sampler2DShadow compatibility.
    {
        VkImageCreateInfo imgCI{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        imgCI.imageType = VK_IMAGE_TYPE_2D;
        imgCI.format = VK_FORMAT_D16_UNORM;
        imgCI.extent = {.width = 1, .height = 1, .depth = 1};
        imgCI.mipLevels = 1;
        imgCI.arrayLayers = 1;
        imgCI.samples = VK_SAMPLE_COUNT_1_BIT;
        imgCI.tiling = VK_IMAGE_TILING_OPTIMAL;
        imgCI.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo allocCI{};
        allocCI.usage = VMA_MEMORY_USAGE_GPU_ONLY;
        if (vmaCreateImage(vkCtx_->getAllocator(), &imgCI, &allocCI,
                &dummyShadowImage_, &dummyShadowAlloc_, nullptr) != VK_SUCCESS) {
            LOG_ERROR("CharacterPreview: failed to create dummy shadow image");
            return;
        }
        setObjectName(vkCtx_->getDevice(), VK_OBJECT_TYPE_IMAGE, reinterpret_cast<uint64_t>(dummyShadowImage_), "character preview dummy shadow");
        VkImageViewCreateInfo viewCI{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        viewCI.image = dummyShadowImage_;
        viewCI.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewCI.format = VK_FORMAT_D16_UNORM;
        viewCI.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
        if (vkCreateImageView(device, &viewCI, nullptr, &dummyShadowView_) != VK_SUCCESS) {
            LOG_ERROR("CharacterPreview: failed to create dummy shadow image view");
            return;
        }
        // Clear to depth 1.0 and transition to shader-read layout
        vkCtx_->immediateSubmit([&](VkCommandBuffer cmd) {
            VkImageMemoryBarrier2 toTransfer{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            toTransfer.srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
            toTransfer.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
            toTransfer.image = dummyShadowImage_;
            toTransfer.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            toTransfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toTransfer.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
            toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            VkDependencyInfo toTransferDep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            toTransferDep.dependencyFlags = 0;
            toTransferDep.imageMemoryBarrierCount = 1;
            toTransferDep.pImageMemoryBarriers = &toTransfer;
            cmdPipelineBarrier2(cmd, toTransferDep);
            VkClearDepthStencilValue clearVal{.depth = 1.0f, .stencil = 0};
            VkImageSubresourceRange range{.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
            vkCmdClearDepthStencilImage(cmd, dummyShadowImage_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearVal, 1, &range);
            VkImageMemoryBarrier2 toRead{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            toRead.srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
            toRead.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            toRead.image = dummyShadowImage_;
            toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            toRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toRead.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
            toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            VkDependencyInfo toReadDep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            toReadDep.dependencyFlags = 0;
            toReadDep.imageMemoryBarrierCount = 1;
            toReadDep.pImageMemoryBarriers = &toRead;
            cmdPipelineBarrier2(cmd, toReadDep);
        });
    }

    // 3. Create descriptor pool for per-frame sets (2 UBO + 2 shadow + 2 fog volume)
    {
        VkDescriptorPoolSize sizes[2]{};
        sizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        sizes[0].descriptorCount = MAX_FRAMES;
        sizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        sizes[1].descriptorCount = MAX_FRAMES * 5;

        VkDescriptorPoolCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = MAX_FRAMES;
        ci.poolSizeCount = 2;
        ci.pPoolSizes = sizes;
        if (vkCreateDescriptorPool(device, &ci, nullptr, &previewDescPool_) != VK_SUCCESS) {
            LOG_ERROR("CharacterPreview: failed to create descriptor pool");
            return;
        }
    }

    // 4. Create per-frame UBOs and descriptor sets
    auto* appRenderer = core::Application::getInstance().getRenderer();
    VkDescriptorSetLayout perFrameLayout = appRenderer->getPerFrameSetLayout();

    for (uint32_t i = 0; i < MAX_FRAMES; i++) {
        // Create mapped UBO
        VkBufferCreateInfo bufInfo{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bufInfo.size = sizeof(GPUPerFrameData);
        bufInfo.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;

        VmaAllocationCreateInfo allocInfo{};
        allocInfo.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        allocInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;

        VmaAllocationInfo mapInfo{};
        if (vmaCreateBuffer(allocator, &bufInfo, &allocInfo,
                &previewUBO_[i], &previewUBOAlloc_[i], &mapInfo) != VK_SUCCESS) {
            LOG_ERROR("CharacterPreview: failed to create UBO ", i);
            return;
        }
        previewUBOMapped_[i] = mapInfo.pMappedData;

        // Allocate descriptor set
        VkDescriptorSetAllocateInfo setAlloc{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        setAlloc.descriptorPool = previewDescPool_;
        setAlloc.descriptorSetCount = 1;
        setAlloc.pSetLayouts = &perFrameLayout;
        if (vkAllocateDescriptorSets(device, &setAlloc, &previewPerFrameSet_[i]) != VK_SUCCESS) {
            LOG_ERROR("CharacterPreview: failed to allocate descriptor set ", i);
            return;
        }

        // Write UBO binding (0) and shadow sampler binding (1) using dummy white texture
        VkDescriptorBufferInfo descBuf{};
        descBuf.buffer = previewUBO_[i];
        descBuf.offset = 0;
        descBuf.range = sizeof(GPUPerFrameData);

        VkDescriptorImageInfo shadowImg{};
        // sampler is ignored: this set comes from the renderer's per-frame
        // layout, where binding 1 declares an immutable comparison sampler.
        shadowImg.imageView = dummyShadowView_;
        shadowImg.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        // Binding 2 is the fog volume, which a portrait has no air for: the
        // renderer's neutral one, with the block's switch left at zero. Its
        // sampler is immutable in the layout, like binding 1's.
        VkDescriptorImageInfo fogImg{};
        fogImg.imageView = appRenderer->getNeutralFogVolumeView();
        fogImg.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

        // Bindings 3 to 5 are the world's ray traced lighting; the neutral
        // image, with the block's switch left at zero.
        VkDescriptorImageInfo rtImg{};
        rtImg.imageView = appRenderer->getNeutralRtLightingView();
        rtImg.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

        VkWriteDescriptorSet writes[6]{};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = previewPerFrameSet_[i];
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writes[0].pBufferInfo = &descBuf;
        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet = previewPerFrameSet_[i];
        writes[1].dstBinding = 1;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[1].pImageInfo = &shadowImg;
        writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[2].dstSet = previewPerFrameSet_[i];
        writes[2].dstBinding = 2;
        writes[2].descriptorCount = 1;
        writes[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[2].pImageInfo = &fogImg;
        for (uint32_t b = 3; b <= 5; ++b) {
            writes[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[b].dstSet = previewPerFrameSet_[i];
            writes[b].dstBinding = b;
            writes[b].descriptorCount = 1;
            writes[b].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[b].pImageInfo = &rtImg;
        }

        vkUpdateDescriptorSets(device, 6, writes, 0, nullptr);
    }

    // 5. Register the color attachment as an ImGui texture
    imguiTextureId_ = ImGui_ImplVulkan_AddTexture(
        renderTarget_->getSampler(),
        renderTarget_->getColorImageView(),
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    LOG_INFO("CharacterPreview: off-screen FBO created (", fboWidth_, "x", fboHeight_, ")");
}

void CharacterPreview::destroyFBO() {
    if (!vkCtx_) return;
    VkDevice device = vkCtx_->getDevice();
    VmaAllocator allocator = vkCtx_->getAllocator();

    if (imguiTextureId_) {
        removeImGuiTexture(imguiTextureId_);
        imguiTextureId_ = VK_NULL_HANDLE;
    }

    for (uint32_t i = 0; i < MAX_FRAMES; i++) {
        destroy(allocator, previewUBO_[i], previewUBOAlloc_[i]);
    }

    destroy(device, previewDescPool_);

    if (dummyShadowView_) { vkDestroyImageView(device, dummyShadowView_, nullptr); dummyShadowView_ = VK_NULL_HANDLE; }
    if (dummyShadowImage_) { vmaDestroyImage(allocator, dummyShadowImage_, dummyShadowAlloc_); dummyShadowImage_ = VK_NULL_HANDLE; dummyShadowAlloc_ = VK_NULL_HANDLE; }

    if (renderTarget_) {
        renderTarget_->destroy(device, allocator);
        renderTarget_.reset();
    }
}

bool CharacterPreview::loadCharacter(game::Race race, game::Gender gender,
                                      uint8_t skin, uint8_t face,
                                      uint8_t hairStyle, uint8_t hairColor,
                                      uint8_t facialHair, bool useFemaleModel) {
    if (!charRenderer_ || !assetManager_ || !assetManager_->isInitialized()) {
        return false;
    }

    // Remove existing instance.
    // Must wait for GPU to finish - an earlier frame's compositePass() may still
    // be drawing this instance's bone buffers. This frame's is recorded after
    // the interface, so it sees the instance as it is left here.
    if (instanceId_ > 0) {
        if (vkCtx_) ::wowee::rendering::deviceWaitIdle(vkCtx_->getDevice());
        charRenderer_->removeInstance(instanceId_);
        instanceId_ = 0;
        modelLoaded_ = false;
    }

    std::string m2Path = game::getPlayerModelPath(race, gender, useFemaleModel);

    auto m2Data = assetManager_->readFile(m2Path);
    if (m2Data.empty()) {
        LOG_WARNING("CharacterPreview: failed to read M2: ", m2Path);
        return false;
    }

    auto model = pipeline::M2Loader::load(m2Data);
    if (model.name.empty()) model.name = m2Path;

    // M2 version 264+ (WotLK) stores submesh/bone data in external .skin files.
    // Earlier versions (Classic ≤256, TBC ≤263) have skin data embedded in the M2.
    std::string skinPath = pipeline::skinPathForM2(m2Path);
    auto skinData = assetManager_->readFile(skinPath);
    if (!skinData.empty() && model.version >= 264) {
        pipeline::M2Loader::loadSkin(skinData, model);
    }

    if (!model.isValid()) {
        LOG_WARNING("CharacterPreview: invalid model: ", m2Path);
        return false;
    }

    if (camera_) {
        glm::vec3 frameMin = model.boundMin;
        glm::vec3 frameMax = model.boundMax;
        if (!model.vertices.empty()) {
            glm::vec3 tightMin(std::numeric_limits<float>::max());
            glm::vec3 tightMax(-std::numeric_limits<float>::max());
            for (const auto& v : model.vertices) {
                if (!isFiniteVec3(v.position)) continue;
                tightMin = glm::min(tightMin, v.position);
                tightMax = glm::max(tightMax, v.position);
            }
            if (tightMin.x <= tightMax.x && tightMin.y <= tightMax.y && tightMin.z <= tightMax.z) {
                frameMin = tightMin;
                frameMax = tightMax;
            }
        }
        frameCameraForModelBounds(*camera_, frameMin, frameMax);
        modelBoundMinZ_ = frameMin.z;
        modelBoundMaxZ_ = frameMax.z;
        modelHeadZ_ = 0.0f;
        if (charRenderer_ && instanceId_ > 0) {
            float headZ = 0.0f;
            if (charRenderer_->getInstanceKeyBonePivotZ(instanceId_, kKeyBoneHead, headZ)) {
                modelHeadZ_ = headZ;
            }
        }
        fullBodyDistance_ = camera_->getPosition().y;
    }
    // A portrait looks through the model's own portrait camera, a player's
    // as much as a creature's (0x00619580 asks every model for camera 0):
    // on the race models it is the head and nothing else.
    readModelCameras(model, true);

    // Look up CharSections.dbc for all appearance textures
    uint32_t targetRaceId = static_cast<uint32_t>(race);
    uint32_t targetSexId = (gender == game::Gender::FEMALE ||
                            (gender == game::Gender::NONBINARY && useFemaleModel)) ? 1u : 0u;

    std::string faceLowerPath;
    std::string faceUpperPath;
    std::string hairScalpPath;
    std::vector<pipeline::FaceRegionLayer> faceLayers;
    std::vector<std::string> underwearPaths;
    bodySkinPath_.clear();
    baseLayers_.clear();

    auto charSectionsDbc = assetManager_->loadDBC("CharSections.dbc");
    if (charSectionsDbc) {
        const auto* csL = pipeline::getActiveDBCLayout()
            ? pipeline::getActiveDBCLayout()->getLayout("CharSections") : nullptr;
        const auto csF = pipeline::detectCharSectionsFields(charSectionsDbc.get(), csL);

        // The one reader, in pipeline/char_sections.hpp. This copy had no
        // fallback for a face the table does not carry - a character created
        // with a face number that has no row simply had no face - and it
        // matched the skin and underwear rows on variation 0, which the other
        // readers do not, so a table that numbers those rows any other way
        // found nothing here and everything there.
        pipeline::CharacterAppearance who;
        who.raceId = targetRaceId;
        who.sexId = targetSexId;
        who.skinId = static_cast<uint8_t>(skin);
        who.faceId = static_cast<uint8_t>(face);
        who.hairStyleId = static_cast<uint8_t>(hairStyle);
        who.hairColorId = static_cast<uint8_t>(hairColor);
        who.facialHairId = facialHair;

        const auto sections = pipeline::resolveCharacterSections(
            charSectionsDbc.get(), csF, who,
            [](const std::string& path, void* ctx) {
                return static_cast<pipeline::AssetManager*>(ctx)->fileExists(path);
            },
            assetManager_);

        bodySkinPath_   = sections.bodySkin;
        skinExtraPath_  = sections.skinExtra;
        faceLowerPath   = sections.faceLower;
        faceUpperPath   = sections.faceUpper;
        faceLayers      = pipeline::faceRegionLayers(sections);
        hairScalpPath   = sections.hair;
        underwearPaths  = sections.underwear;

        LOG_INFO("CharSections lookup: skin=",
                 bodySkinPath_.empty() ? "(not found)" : bodySkinPath_,
                 " face=", sections.haveFace
                     ? (sections.exactFace ? faceLowerPath : faceLowerPath + " (nearest)")
                     : "(not found)",
                 " hair=", sections.haveHair ? hairScalpPath : "(not found)",
                 " underwear=", underwearPaths.size(), " textures");
    } else {
        LOG_WARNING("CharSections.dbc not loaded - no character textures");
    }

    // Assign texture filenames on model before GPU upload
    // pipeline/char_sections.hpp fills the runtime slots. This copy still
    // guarded types 1 and 6 with "only if the slot is empty", which is the trap
    // the skin-extra slot was already fixed for: a name in a runtime slot is not
    // a filename, and 'Ohren' is what a model in the wild puts there.
    {
        pipeline::CharacterSectionTextures resolved;
        resolved.bodySkin  = bodySkinPath_;
        resolved.skinExtra = skinExtraPath_;
        resolved.hair      = hairScalpPath;
        resolved.underwear = underwearPaths;
        // The race folder is the second component of the model path:
        // Character\Human\Female\HumanFemale.m2 -> Human. Taken from the path
        // rather than restated, so the two cannot disagree.
        std::string raceFolder;
        {
            const size_t first = m2Path.find('\\');
            const size_t second = (first == std::string::npos)
                ? std::string::npos : m2Path.find('\\', first + 1);
            if (first != std::string::npos && second != std::string::npos) {
                raceFolder = m2Path.substr(first + 1, second - first - 1);
            }
        }
        pipeline::applyCharacterTextures(model, resolved, raceFolder);
    }

    // Load external .anim files for sequences that store keyframes outside the M2.
    // Flag 0x20 = embedded data; when clear, animation lives in {ModelName}{SeqID}-{Var}.anim
    pipeline::loadExternalAnimations(*assetManager_, m2Path, m2Data, model);

    if (!charRenderer_->loadModel(model, PREVIEW_MODEL_ID)) {
        LOG_WARNING("CharacterPreview: failed to load model to GPU");
        return false;
    }
    // Composite body skin + face + underwear overlays
    if (!bodySkinPath_.empty()) {
        std::vector<std::string> layers;
        layers.push_back(bodySkinPath_);
        // The head's layers - face, facial hair, scalp - on its two regions.
        for (const auto& fl : faceLayers) {
            charRenderer_->setFaceRegionLayer(fl.path, fl.lower);
            layers.push_back(fl.path);
        }
        for (const auto& up : underwearPaths) {
            layers.push_back(up);
        }

        // Cache for later equipment compositing.
        // Keep baseLayers_ without the base skin (compositeWithRegions takes basePath separately).
        for (const auto& fl : faceLayers) baseLayers_.push_back(fl.path);
        for (const auto& up : underwearPaths) baseLayers_.push_back(up);

        if (layers.size() > 1) {
            VkTexture* compositeTex = charRenderer_->compositeTextures(layers);
            if (compositeTex != nullptr) {
                for (size_t ti = 0; ti < model.textures.size(); ti++) {
                    if (model.textures[ti].type == 1) {
                        charRenderer_->setModelTexture(PREVIEW_MODEL_ID, static_cast<uint32_t>(ti), compositeTex);
                        break;
                    }
                }
            }
        } else {
            // Single layer (body skin only, no face/underwear overlays) - load directly
            VkTexture* skinTex = charRenderer_->loadTexture(bodySkinPath_);
            if (skinTex != nullptr) {
                for (size_t ti = 0; ti < model.textures.size(); ti++) {
                    if (model.textures[ti].type == 1) {
                        charRenderer_->setModelTexture(PREVIEW_MODEL_ID, static_cast<uint32_t>(ti), skinTex);
                        break;
                    }
                }
            }
        }
    }

    // If hair scalp texture was found, ensure it's loaded for type-6 slot
    if (!hairScalpPath.empty()) {
        VkTexture* hairTex = charRenderer_->loadTexture(hairScalpPath);
        if (hairTex != nullptr) {
            for (size_t ti = 0; ti < model.textures.size(); ti++) {
                if (model.textures[ti].type == 6) {
                    charRenderer_->setModelTexture(PREVIEW_MODEL_ID, static_cast<uint32_t>(ti), hairTex);
                    break;
                }
            }
        }
    }

    // Create instance at origin with current yaw
    instanceId_ = charRenderer_->createInstance(PREVIEW_MODEL_ID,
        glm::vec3(0.0f, 0.0f, 0.0f),
        glm::vec3(0.0f, 0.0f, standsTurned()),
        1.0f);

    if (instanceId_ == 0) {
        LOG_WARNING("CharacterPreview: failed to create instance");
        return false;
    }

    // Cache core appearance before geoset selection; the DBC resolver uses it.
    race_ = race;
    gender_ = gender;
    useFemaleModel_ = useFemaleModel;
    hairStyle_ = hairStyle;
    facialHair_ = facialHair;
    skin_ = skin;
    face_ = face;

    // The character component's geosets before the equipment (0x004ed900).
    charRenderer_->setActiveGeosets(instanceId_, lookGeosets(characterLook()));

    // Play idle animation (Stand = animation ID 0)
    charRenderer_->playAnimation(instanceId_, rendering::anim::STAND, true);

    // Cache the type-1 texture slot index so applyEquipment can update it.
    skinTextureSlotIndex_ = 0;
    for (size_t ti = 0; ti < model.textures.size(); ti++) {
        if (model.textures[ti].type == 1) {
            skinTextureSlotIndex_ = static_cast<uint32_t>(ti);
            break;
        }
    }

    modelLoaded_ = true;
    loadRacialBackdrop(race);
    LOG_INFO("CharacterPreview: loaded ", m2Path,
             " skin=", static_cast<int>(skin), " face=", static_cast<int>(face),
             " hair=", static_cast<int>(hairStyle), " hairColor=", static_cast<int>(hairColor),
             " facial=", static_cast<int>(facialHair));
    return true;
}

namespace {
std::vector<core::PreviewItem> previewItems(const std::vector<game::EquipmentItem>& items) {
    std::vector<core::PreviewItem> out;
    out.reserve(items.size());
    for (const auto& it : items) {
        out.push_back({.display = it.displayModel, .inventoryType = it.inventoryType, .enchant = it.enchantment,
                       .hand = it.hand == game::EquipmentItem::Hand::Main  ? core::PreviewItem::Hand::Main
                               : it.hand == game::EquipmentItem::Hand::Off ? core::PreviewItem::Hand::Off
                                                                           : core::PreviewItem::Hand::ByKind});
    }
    return out;
}
std::vector<game::EquipmentItem> equipmentItems(const std::vector<core::PreviewItem>& items) {
    std::vector<game::EquipmentItem> out;
    out.reserve(items.size());
    for (const auto& it : items) {
        out.push_back({.displayModel = it.display, .inventoryType = it.inventoryType, .enchantment = it.enchant});
    }
    return out;
}
}  // namespace

bool CharacterPreview::applyEquipment(const std::vector<game::EquipmentItem>& equipment, bool paintArmour) {
    const core::PreviewDress d = core::wornDress(previewItems(equipment));
    return dress(equipmentItems(d.worn), d.head, d.held, {}, paintArmour);
}

bool CharacterPreview::applyCharacterSelectEquipment(const std::vector<game::EquipmentItem>& slots,
                                                     uint32_t characterFlags) {
    const core::PreviewDress d = core::characterSelectDress(previewItems(slots), classId_, characterFlags);
    return dress(equipmentItems(d.worn), d.head, d.held, d.quivers);
}

bool CharacterPreview::applyStartOutfit() {
    if (!assetManager_ || !assetManager_->isInitialized()) return false;
    // CharStartOutfit.dbc: id, then race, class, sex and outfit as the bytes
    // of one field (the row match at 0x004e0fd0 reads +4, +5, +6), then 24
    // item ids, 24 displays and 24 inventory types.
    auto dbc = assetManager_->loadDBCOptional("CharStartOutfit.dbc");
    std::vector<core::PreviewItem> outfit;
    if (dbc && dbc->isLoaded() && dbc->getFieldCount() >= 74) {
        const uint32_t race = static_cast<uint8_t>(race_);
        const uint32_t sex = (gender_ == game::Gender::FEMALE ||
                              (gender_ == game::Gender::NONBINARY && useFemaleModel_)) ? 1u : 0u;
        for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) {
            const uint32_t key = dbc->getUInt32(r, 1);
            if ((key & 0xFFu) != race || ((key >> 8) & 0xFFu) != classId_ || ((key >> 16) & 0xFFu) != sex) continue;
            for (uint32_t i = 0; i < 24; ++i) {
                const auto display = static_cast<int32_t>(dbc->getUInt32(r, 26 + i));
                if (display <= 0) continue;
                outfit.push_back({.display = static_cast<uint32_t>(display),
                                  .inventoryType = static_cast<uint8_t>(dbc->getUInt32(r, 50 + i))});
            }
            break;
        }
    }
    const core::PreviewDress d = core::characterCreateDress(outfit, classId_);
    return dress(equipmentItems(d.worn), d.head, d.held, d.quivers);
}

bool CharacterPreview::dress(const std::vector<game::EquipmentItem>& equipment, uint32_t headDisplay,
                             const std::vector<core::PreviewWeapon>& held, const std::vector<uint32_t>& quivers,
                             bool paintArmour) {
    if (!modelLoaded_ || instanceId_ == 0 || !charRenderer_ || !assetManager_ || !assetManager_->isInitialized()) {
        return false;
    }

    // Weapons first, and unconditionally: they depend on nothing below, while the
    // geoset/skin work that follows bails out early on characters whose body skin
    // could not be composited.
    attachWeapons(held);
    attachQuiver(quivers);

    // The helmet (0x004ef0d0) and shoulders (0x004ef840), each by its
    // display; none clears the point.
    const uint8_t raceId = static_cast<uint8_t>(race_);
    const uint8_t sexId = (gender_ == game::Gender::FEMALE ||
                           (gender_ == game::Gender::NONBINARY && useFemaleModel_)) ? 1u : 0u;
    core::attachHelm(*charRenderer_, *assetManager_, instanceId_, headDisplay, raceId, sexId,
                     [this, headDisplay, raceId, sexId] {
                         return previewModelIdFor("helm:" + std::to_string(headDisplay) + ":" +
                                                  std::to_string(raceId) + ":" + std::to_string(sexId));
                     });
    uint32_t shoulderDisplay = 0;
    for (const auto& it : equipment) {
        if (it.displayModel != 0 && it.inventoryType == 3) { shoulderDisplay = it.displayModel; break; }
    }
    int shoulderModel = 0;
    core::attachShoulders(*charRenderer_, *assetManager_, instanceId_, shoulderDisplay,
                          [this, shoulderDisplay, &shoulderModel] {
                              return previewModelIdFor("shoulder:" + std::to_string(shoulderDisplay) + ":" +
                                                       std::to_string(shoulderModel++));
                          });

    // A baked skin stays: the component paints nothing over it.
    if (paintArmour) charRenderer_->clearTextureSlotOverride(instanceId_, static_cast<uint16_t>(skinTextureSlotIndex_));
    charRenderer_->setGroupTextureOverride(instanceId_, 15, nullptr);

    auto displayInfoDbc = assetManager_->loadDBC("ItemDisplayInfo.dbc");
    if (!displayInfoDbc || !displayInfoDbc->isLoaded()) {
        LOG_WARNING("applyEquipment: ItemDisplayInfo.dbc not loaded");
        return false;
    }

    auto hasInvType = [&](std::initializer_list<uint8_t> types) -> bool {
        for (const auto& it : equipment) {
            if (it.displayModel == 0) continue;
            for (uint8_t t : types) {
                if (it.inventoryType == t) return true;
            }
        }
        return false;
    };

    auto findDisplayId = [&](std::initializer_list<uint8_t> types) -> uint32_t {
        for (const auto& it : equipment) {
            if (it.displayModel == 0) continue;
            for (uint8_t t : types) {
                if (it.inventoryType == t) return it.displayModel;
            }
        }
        return 0;
    };

    // --- Geosets ---
    // The client's character component (0x004ed900), by inventory type, and
    // the helmet's masks when it wears one.
    core::CharacterLook look = characterLook();
    look.worn.head = headDisplay;
    look.worn.shirt = findDisplayId({4});
    look.worn.chest = findDisplayId({5, 20});
    look.worn.belt = findDisplayId({6});
    look.worn.legs = findDisplayId({7});
    look.worn.boots = findDisplayId({8});
    look.worn.gloves = findDisplayId({10});
    look.worn.cape = findDisplayId({16});
    look.worn.tabard = findDisplayId({19});
    charRenderer_->setActiveGeosets(instanceId_, lookGeosets(look));

    // --- Textures (equipment overlays onto body skin) ---
    if (bodySkinPath_.empty()) return true; // geosets applied, but can't composite


    // The character component's layers (0x004f2880), with a guild
    // tabard's emblem from the guild's design (0x004e3cd0); none on a baked
    // component (0x004f2640 tests +0x3c & 1).
    std::vector<core::ComponentItem> componentItems;
    for (const auto& it : equipment) {
        if (it.displayModel == 0 || !paintArmour) continue;
        componentItems.push_back({core::componentItemForInventoryType(it.inventoryType), it.displayModel});
    }
    const std::vector<std::pair<int, std::string>> regionLayers = core::characterComponentLayers(
        *assetManager_, *displayInfoDbc, componentItems, gender_ == game::Gender::FEMALE, guildEmblem_,
        tabardDesigner_);

    if (!regionLayers.empty()) {
        VkTexture* newTex = charRenderer_->compositeWithRegions(bodySkinPath_, baseLayers_, regionLayers);
        if (newTex != nullptr) {
            charRenderer_->setTextureSlotOverride(instanceId_, static_cast<uint16_t>(skinTextureSlotIndex_), newTex);
        }
    }

    // Cloak texture (group 15) is separate from body compositing.
    if (hasInvType({16})) {
        uint32_t capeDisplayId = findDisplayId({16});
        if (capeDisplayId != 0) {
            int32_t capeRecIdx = displayInfoDbc->findRecordById(capeDisplayId);
            if (capeRecIdx >= 0) {
                std::vector<std::string> capeNames;
                auto addName = [&](const std::string& n) {
                    if (!n.empty() && std::find(capeNames.begin(), capeNames.end(), n) == capeNames.end()) {
                        capeNames.push_back(n);
                    }
                };
                // LeftModelTexture only, whoever wears it (0x004f21e0).
                addName(displayInfoDbc->getString(static_cast<uint32_t>(capeRecIdx), 3));

                // pipeline/item_textures.hpp knows where a cape's art is and
                // in what order to try for it.
                std::vector<std::string> candidates;
                for (const auto& nameRaw : capeNames) {
                    for (auto& c : pipeline::capeTextureCandidates(
                             nameRaw, gender_ == game::Gender::FEMALE)) {
                        if (std::find(candidates.begin(), candidates.end(), c) == candidates.end()) {
                            candidates.push_back(std::move(c));
                        }
                    }
                }
                VkTexture* whiteTex = charRenderer_->loadTexture("");
                for (const auto& c : candidates) {
                    VkTexture* capeTex = charRenderer_->loadTexture(c);
                    if (capeTex != nullptr && capeTex != whiteTex) {
                        charRenderer_->setGroupTextureOverride(instanceId_, 15, capeTex);
                        if (const auto* md = charRenderer_->getModelData(PREVIEW_MODEL_ID)) {
                            for (size_t ti = 0; ti < md->textures.size(); ti++) {
                                if (md->textures[ti].type == 2) {
                                    charRenderer_->setTextureSlotOverride(instanceId_, static_cast<uint16_t>(ti), capeTex);
                                }
                            }
                        }
                        break;
                    }
                }
            }
        }
    } else {
        if (const auto* md = charRenderer_->getModelData(PREVIEW_MODEL_ID)) {
            for (size_t ti = 0; ti < md->textures.size(); ti++) {
                if (md->textures[ti].type == 2) {
                    charRenderer_->clearTextureSlotOverride(instanceId_, static_cast<uint16_t>(ti));
                }
            }
        }
    }

    return true;
}

/// Any model, by path, with none of the appearance work.
///
/// loadCharacter builds a player: a race model, a composited skin, geosets
/// chosen from hair and facial hair, underwear. A creature is none of that -
/// its M2 names its own textures and has no geoset choices to make - so this
/// is the same three steps with the middle two thirds left out: read the M2,
/// frame the camera on its bounds, hand it to the renderer and stand it up.
///
/// The renderer is the one that already draws every unit in the world, so a
/// creature model needs nothing here that the world does not already do.
bool CharacterPreview::setBakedSkin(const std::string& bakePath) {
    if (!charRenderer_ || instanceId_ == 0 || bakePath.empty()) return false;
    // A bake is only right for the model it was baked for. Where an asset pack
    // has put an HD character model under a display, the bake knows nothing
    // about its face and the table is the better answer - the same rule, and
    // the same vertex ceiling, the world spawner applies.
    constexpr size_t kShippedCharacterVertexCeiling = 12000;
    if (const auto* md = charRenderer_->getModelData(PREVIEW_MODEL_ID)) {
        if (md->vertices.size() > kShippedCharacterVertexCeiling) return false;
    }
    VkTexture* tex = charRenderer_->loadTexture(bakePath);
    if (!tex) return false;
    charRenderer_->setTextureSlotOverride(
        instanceId_, static_cast<uint16_t>(skinTextureSlotIndex_), tex);
    return true;
}

bool CharacterPreview::loadCreature(
        const std::string& m2Path,
        const std::vector<std::pair<uint32_t, std::string>>& skins, uint32_t geosetData) {
    if (!charRenderer_ || !assetManager_ || !assetManager_->isInitialized()) {
        return false;
    }
    if (m2Path.empty()) return false;

    if (instanceId_ > 0) {
        charRenderer_->removeInstance(instanceId_);
        instanceId_ = 0;
    }

    // The world's own parse of the file while it holds one (a portrait shows
    // what is in the world): the same model, kept once (shareModel). Else
    // this preview's own, which the world never takes - it has no .anim.
    std::shared_ptr<const pipeline::M2Model> shared = CharacterRenderer::sharedModel(m2Path);
    if (shared && !shared->hasDrawableContent()) {
        LOG_WARNING("CharacterPreview: could not read creature model: ", m2Path);
        return false;
    }
    if (!shared) {
        pipeline::M2Model parsed;
        if (!loadPreviewM2(m2Path, parsed)) {
            LOG_WARNING("CharacterPreview: could not read creature model: ", m2Path);
            return false;
        }
        shared = std::make_shared<const pipeline::M2Model>(std::move(parsed));
    }
    const pipeline::M2Model& model = *shared;

    if (camera_) {
        // The declared bounds where there are any, and the vertices where
        // there are not - the same choice loadCharacter makes, and for the
        // same reason: a model whose header bounds are wrong frames wrong.
        glm::vec3 frameMin = model.boundMin;
        glm::vec3 frameMax = model.boundMax;
        if (!model.vertices.empty()) {
            glm::vec3 tightMin(std::numeric_limits<float>::max());
            glm::vec3 tightMax(-std::numeric_limits<float>::max());
            for (const auto& v : model.vertices) {
                if (!isFiniteVec3(v.position)) continue;
                tightMin = glm::min(tightMin, v.position);
                tightMax = glm::max(tightMax, v.position);
            }
            if (tightMin.x <= tightMax.x && tightMin.y <= tightMax.y &&
                tightMin.z <= tightMax.z) {
                frameMin = tightMin;
                frameMax = tightMax;
            }
        }
        frameCameraForModelBounds(*camera_, frameMin, frameMax);
        modelBoundMinZ_ = frameMin.z;
        modelBoundMaxZ_ = frameMax.z;
        modelHeadZ_ = 0.0f;
        if (charRenderer_ && instanceId_ > 0) {
            float headZ = 0.0f;
            if (charRenderer_->getInstanceKeyBonePivotZ(instanceId_, kKeyBoneHead, headZ)) {
                modelHeadZ_ = headZ;
            }
        }
        fullBodyDistance_ = camera_->getPosition().y;
    }

    // The artist's own portrait framing, where the model carries one.
    readModelCameras(model, false);

    if (!charRenderer_->loadModel(std::move(shared), PREVIEW_MODEL_ID)) {
        LOG_WARNING("CharacterPreview: failed to upload creature model");
        return false;
    }

    instanceId_ = charRenderer_->createInstance(PREVIEW_MODEL_ID,
        glm::vec3(0.0f, 0.0f, 0.0f),
        glm::vec3(0.0f, 0.0f, standsTurned()),
        1.0f);
    if (instanceId_ == 0) {
        LOG_WARNING("CharacterPreview: failed to create creature instance");
        return false;
    }

    // The display's skins, into the slots the model declared for them. Without
    // this the geometry draws with no texture at all, which is what the target
    // frame's portrait showed: a white shape in the right silhouette.
    if (const auto* data = charRenderer_->getModelData(PREVIEW_MODEL_ID)) {
        for (size_t ti = 0; ti < data->textures.size(); ++ti) {
            for (const auto& [texType, path] : skins) {
                if (data->textures[ti].type != texType) continue;
                if (VkTexture* tex = charRenderer_->loadTexture(path)) {
                    charRenderer_->setModelTexture(PREVIEW_MODEL_ID,
                                                   static_cast<uint32_t>(ti), tex);
                }
                break;
            }
        }
    }

    // A creature shows every submesh its skin declares, which is what leaving
    // the active set alone means, but for those its display picks (0x004e7790).
    if (const auto* data = geosetData != 0 ? charRenderer_->getModelData(PREVIEW_MODEL_ID) : nullptr) {
        std::vector<uint16_t> ids;
        for (const auto& batch : data->batches) ids.push_back(batch.submeshId);
        const auto shown = core::creatureGeosets(ids, geosetData);
        if (!shown.empty()) charRenderer_->setActiveGeosets(instanceId_, shown);
    }
    charRenderer_->playAnimation(instanceId_, rendering::anim::STAND, true);
    modelLoaded_ = true;
    return true;
}

bool CharacterPreview::loadPreviewM2(const std::string& m2Path, pipeline::M2Model& outModel) {
    if (!assetManager_) return false;
    return pipeline::loadM2WithSkin(*assetManager_, m2Path, outModel);  // m2_asset_loader.hpp
}

void CharacterPreview::attachWeapons(const std::vector<core::PreviewWeapon>& held) {
    if (!charRenderer_ || !assetManager_ || instanceId_ == 0) return;

    for (uint32_t point : {core::attachment::kShield, core::attachment::kHandRight, core::attachment::kHandLeft}) {
        charRenderer_->detachWeapon(instanceId_, point);
    }

    auto displayInfoDbc = assetManager_->loadDBC("ItemDisplayInfo.dbc");
    if (!displayInfoDbc || !displayInfoDbc->isLoaded()) return;

    for (const auto& w : held) {
        if (w.display == 0 || w.point == core::attachment::kNone) continue;
        const int32_t recIdx = displayInfoDbc->findRecordById(w.display);
        if (recIdx < 0) continue;
        const auto art = pipeline::readItemDisplayArt(*displayInfoDbc, static_cast<uint32_t>(recIdx));
        if (art.modelFile.empty()) continue;

        // 0x004eacd0: a shield's model from the Shield folder, the rest
        // from Weapon.
        const std::string dir = w.shield ? "Item\\ObjectComponents\\Shield\\"
                                         : "Item\\ObjectComponents\\Weapon\\";
        const std::string m2Path = dir + art.modelFile;
        pipeline::M2Model weaponModel;
        if (!loadPreviewM2(m2Path, weaponModel)) {
            LOG_WARNING("CharacterPreview: failed to load weapon model ", m2Path);
            continue;
        }
        const std::string texturePath = art.textureName.empty() ? std::string() : dir + art.textureName + ".blp";
        if (!charRenderer_->attachWeapon(instanceId_, w.point, weaponModel, previewModelIdFor(m2Path),
                                         texturePath)) {
            continue;
        }
        // An ItemVisuals row, as SMSG_CHAR_ENUM has an enchant's; none is the display's own
        // (0x004eacd0).
        attachWeaponEnchantVisual(
            w.point, w.enchant != 0 ? w.enchant : pipeline::displayItemVisual(*displayInfoDbc, w.display));
    }
}

void CharacterPreview::attachQuiver(const std::vector<uint32_t>& displays) {
    if (!charRenderer_ || !assetManager_ || instanceId_ == 0) return;
    charRenderer_->detachWeapon(instanceId_, core::attachment::kSheathMainHand);
    auto displayInfoDbc = assetManager_->loadDBC("ItemDisplayInfo.dbc");
    if (!displayInfoDbc || !displayInfoDbc->isLoaded()) return;
    const auto* layout = pipeline::getActiveDBCLayout()
        ? pipeline::getActiveDBCLayout()->getLayout("ItemDisplayInfo") : nullptr;
    const uint32_t modelField = layout ? (*layout)["LeftModel"] : 1u;
    const uint32_t textureField = layout ? (*layout)["LeftModelTexture"] : 3u;
    // 0x004ef250: a display without a left model (+4) puts nothing on, and
    // leaves what an earlier one put there.
    std::string modelName;
    std::string textureName;
    for (uint32_t display : displays) {
        const int32_t rec = displayInfoDbc->findRecordById(display);
        if (rec < 0) continue;
        std::string model = displayInfoDbc->getString(static_cast<uint32_t>(rec), modelField);
        if (model.empty()) continue;
        modelName = std::move(model);
        textureName = displayInfoDbc->getString(static_cast<uint32_t>(rec), textureField);
    }
    if (modelName.empty()) return;
    const size_t dot = modelName.rfind('.');
    if (dot != std::string::npos) modelName.resize(dot);
    // 0x004ef3b0: the model and its texture (+0xc) from the Quiver folder.
    const std::string dir = "Item\\ObjectComponents\\Quiver\\";
    const std::string m2Path = dir + modelName + ".m2";
    pipeline::M2Model quiverModel;
    if (!loadPreviewM2(m2Path, quiverModel)) {
        LOG_WARNING("CharacterPreview: failed to load quiver model ", m2Path);
        return;
    }
    const std::string texturePath = textureName.empty() ? std::string() : dir + textureName + ".blp";
    charRenderer_->attachWeapon(instanceId_, core::attachment::kSheathMainHand, quiverModel,
                                previewModelIdFor(m2Path), texturePath);
}

uint32_t CharacterPreview::previewModelIdFor(const std::string& assetKey) {
    auto it = previewModelIds_.find(assetKey);
    if (it != previewModelIds_.end()) return it->second;
    uint32_t id = nextPreviewModelId_++;
    previewModelIds_.emplace(assetKey, id);
    return id;
}

void CharacterPreview::attachWeaponEnchantVisual(uint32_t attachmentId, uint32_t itemVisualId) {
    if (itemVisualId == 0 || !charRenderer_ || !assetManager_) return;

    auto visualsDbc = assetManager_->loadDBC("ItemVisuals.dbc");
    auto effectsDbc = assetManager_->loadDBC("ItemVisualEffects.dbc");
    if (!visualsDbc || !visualsDbc->isLoaded() || !effectsDbc || !effectsDbc->isLoaded()) return;

    auto effectModels = pipeline::resolveItemVisualModels(itemVisualId, visualsDbc.get(),
                                                          effectsDbc.get());

    for (uint32_t visualSlot = 0; visualSlot < effectModels.size(); ++visualSlot) {
        const std::string& modelName = effectModels[visualSlot];
        if (modelName.empty()) continue;

        std::string m2Path = modelName;
        size_t dot = m2Path.rfind('.');
        m2Path = (dot != std::string::npos ? m2Path.substr(0, dot) : m2Path) + ".m2";

        pipeline::M2Model effectModel;
        if (!loadPreviewM2(m2Path, effectModel)) {
            LOG_WARNING("CharacterPreview: failed to load enchant visual ", m2Path);
            continue;
        }
        charRenderer_->attachWeaponEffect(instanceId_, attachmentId, visualSlot,
                                          effectModel, previewModelIdFor(m2Path));
    }
}

void CharacterPreview::loadRacialBackdrop(game::Race race) {
    // Nothing to stand in front of when the background is meant to show
    // through. Skipped here rather than removed afterwards, so a portrait does
    // not read and build a scene on every rebuild only to discard it.
    if (transparentBackground_) return;

    if (!charRenderer_ || !assetManager_) return;

    // The scene GetSelectBackgroundModel (0x004e3620) and
    // GetCreateBackgroundModel (0x004e0dd0) name: a death knight's is its
    // class's (ChrClasses 6 +0x1c), anyone else's its race's ClientFileString
    // (ChrRaces +0x2c) - a gnome's the dwarf's and a troll's the orc's.
    const char* sceneName = glue_scene::backgroundScene(race, classId_);
    if (backdropScene_ == (sceneName ? sceneName : "") && backdropInstanceId_ != 0) {
        // Appearance changes recreate the character instance but keep the
        // scene. Reapply its stand mark and camera rig to the new instance.
        applyPreviewView();
        return;
    }

    if (backdropInstanceId_ != 0) {
        charRenderer_->removeInstance(backdropInstanceId_);
        backdropInstanceId_ = 0;
    }
    backdropScene_ = sceneName ? sceneName : "";
    previewStandPosition_ = glm::vec3(0.0f);
    previewViewDirection_ = glm::vec3(0.0f, 1.0f, 0.0f);
    applyPreviewView();
    if (!sceneName) return;

    std::string scenePath = std::string("Interface\\Glues\\Models\\") + sceneName + "\\" +
                            sceneName + ".m2";
    pipeline::M2Model sceneModel;
    if (!loadPreviewM2(scenePath, sceneModel)) {
        LOG_WARNING("CharacterPreview: no racial backdrop at ", scenePath);
        return;
    }

    // These scenes are authored in their own space - the human one sits ~230 units
    // from its origin - and carry the camera and the spot the character stands on.
    // Without both there is no way to place the scene, so leave it out entirely
    // rather than drop geometry somewhere off-screen.
    if (sceneModel.cameras.empty()) {
        LOG_WARNING("CharacterPreview: racial backdrop ", scenePath, " has no camera; skipping");
        return;
    }
    const auto& sceneCam = sceneModel.cameras[0];

    // Attachment 0 is the character's mark on the scene's ground.
    glm::vec3 standPos = sceneCam.targetBase;
    for (const auto& att : sceneModel.attachments) {
        if (att.id == 0) { standPos = att.position; break; }
    }

    if (!charRenderer_->loadModel(sceneModel, PREVIEW_BACKDROP_MODEL_ID)) {
        LOG_WARNING("CharacterPreview: failed to load racial backdrop ", scenePath);
        return;
    }

    backdropInstanceId_ = charRenderer_->createInstance(PREVIEW_BACKDROP_MODEL_ID, glm::vec3(0.0f));
    if (backdropInstanceId_ == 0) return;
    charRenderer_->setInstanceSceneModel(backdropInstanceId_, true);

    // Keep the character on the scene's authored stand mark and use the scene
    // camera only for viewing direction. Distance and focus come from our portrait
    // rig so scroll-wheel zoom can move naturally toward the face.
    glm::vec3 toCamera = sceneCam.positionBase - sceneCam.targetBase;
    if (glm::length(toCamera) < 0.001f) toCamera = glm::vec3(0.0f, 1.0f, 0.0f);
    previewStandPosition_ = standPos;
    previewViewDirection_ = glm::normalize(toCamera);
    applyPreviewView();

    LOG_INFO("CharacterPreview: racial backdrop ", scenePath,
             " stand=(", standPos.x, ",", standPos.y, ",", standPos.z, ")");
}

void CharacterPreview::update(float deltaTime) {
    if (charRenderer_ && modelLoaded_) {
        // Racial glue scenes place the character far from world origin (the
        // human scene is roughly 230 units away). Use this preview's camera for
        // animation distance checks; testing against the renderer's default
        // origin culled bone and weapon-attachment updates, leaving the paper
        // doll rigid and its equipped weapons invisible.
        const glm::vec3 cameraPos = camera_ ? camera_->getPosition()
                                            : previewStandPosition_;
        charRenderer_->update(deltaTime, cameraPos);
        syncEffects(deltaTime);
    }
}

CharacterPreview::EffectsState CharacterPreview::makeEffects() {
    if (effects_) return EffectsState::Ready;
    if (effectsBuilding_.started()) {
        if (effectsBuilding_.pending()) return EffectsState::Pending;
        effects_ = effectsBuilding_.take();
        if (!effects_) {
            effectsFailed_ = true;
            return EffectsState::Failed;
        }
        effects_->setForceNoCull(true);
        return EffectsState::Ready;
    }
    if (effectsFailed_) return EffectsState::Failed;
    auto* appRenderer = core::Application::getInstance().getRenderer();
    if (!appRenderer || !renderTarget_ || !vkCtx_) return EffectsState::Failed;
    // On a thread of its own (BuiltBeside): some hundred pipelines.
    effectsBuilding_.begin([ctx = vkCtx_, perFrameLayout = appRenderer->getPerFrameSetLayout(), am = assetManager_,
                            pass = renderTarget_->getRenderPass(),
                            samples = renderTarget_->getSampleCount()]() -> std::unique_ptr<M2Renderer> {
        auto effects = std::make_unique<M2Renderer>();
        effects->setRenderPassOverride(pass, samples);
        effects->setOverNothing(true);
        if (!effects->initialize(ctx, perFrameLayout, am)) {
            LOG_ERROR("CharacterPreview: no renderer for its particles");
            return nullptr;
        }
        return effects;
    });
    return EffectsState::Pending;
}

void CharacterPreview::syncEffects(float deltaTime) {
    // A portrait is of the face, and a still.
    std::vector<CharacterRenderer::AttachedInstance> shown;
    if (!portraitFraming_ && instanceId_ != 0) {
        charRenderer_->collectAttachedInstances(shown);
        shown.push_back({.instanceId = instanceId_, .modelId = PREVIEW_MODEL_ID, .alpha = 1.0f});
    }
    std::unordered_set<uint32_t> present;
    for (const auto& a : shown) present.insert(a.instanceId);
    std::erase_if(effectless_, [&](uint32_t id) { return !present.count(id); });
    for (auto it = effectTwins_.begin(); it != effectTwins_.end();) {
        if (present.count(it->first)) {
            ++it;
            continue;
        }
        effects_->removeInstance(it->second.instance);
        effects_->unloadModel(it->second.model);
        it = effectTwins_.erase(it);
    }
    for (const auto& a : shown) {
        if (effectTwins_.count(a.instanceId) || effectless_.count(a.instanceId)) continue;
        const auto* data = charRenderer_->getModelData(a.modelId);
        if (!data) continue;
        const bool any = !data->particleEmitters.empty() || !data->ribbonEmitters.empty();
        const uint32_t model = nextEffectModel_;
        const EffectsState effects = any ? makeEffects() : EffectsState::Failed;
        // Asked again next frame while its renderer is made.
        if (effects == EffectsState::Pending) continue;
        if (effects == EffectsState::Failed || !effects_->loadModel(*data, model)) {
            effectless_.insert(a.instanceId);
            continue;
        }
        ++nextEffectModel_;
        effects_->setModelParticlesOnly(model);
        const uint32_t twin = effects_->createInstance(model, glm::vec3(0.0f), glm::vec3(0.0f), 1.0f, false);
        if (a.instanceId == instanceId_ && particleColors_) effects_->setInstanceParticleColors(twin, *particleColors_);
        effectTwins_[a.instanceId] = {.instance = twin, .model = model};
    }
    if (effectTwins_.empty() || !camera_) return;
    effects_->update(deltaTime, camera_->getPosition(), camera_->getViewProjectionMatrix());
    for (const auto& a : shown) {
        const auto it = effectTwins_.find(a.instanceId);
        if (it == effectTwins_.end()) continue;
        glm::mat4 model(1.0f);
        const std::vector<glm::mat4>* bones = nullptr;
        int sequence = 0;
        float time = 0.0f, globalTime = 0.0f;
        if (charRenderer_->getInstancePose(a.instanceId, model, bones, sequence, time, globalTime) && bones)
            effects_->setInstanceExternalPose(it->second.instance, model, *bones, sequence, time, globalTime);
        effects_->setInstanceFade(it->second.instance, a.alpha);
    }
    effects_->stepPosedParticles(deltaTime);
}

void CharacterPreview::render() {
    // No-op - actual rendering happens in compositePass(), which Renderer::endFrame
    // records after the scene's passes
}

void CharacterPreview::compositePass(VkCommandBuffer cmd, uint32_t frameIndex) {
    // Only composite when a UI screen actually requested it this frame
    if (!compositeRequested_) return;
    compositeRequested_ = false;

    if (!charRenderer_ || !camera_ || !modelLoaded_ || !renderTarget_ || !renderTarget_->isValid()) {
        return;
    }

    uint32_t fi = frameIndex % MAX_FRAMES;

    // Update per-frame UBO with preview camera matrices and studio lighting
    GPUPerFrameData ubo{};
    ubo.view = camera_->getViewMatrix();
    ubo.projection = camera_->getProjectionMatrix();
    ubo.lightSpaceMatrix = glm::mat4(1.0f);
    // Studio lighting: key light from upper-right-front
    ubo.lightDir = glm::vec4(glm::normalize(glm::vec3(0.5f, -0.7f, 0.5f)), 0.0f);
    ubo.lightColor = glm::vec4(1.0f, 0.95f, 0.9f, 0.0f);
    ubo.ambientColor = glm::vec4(0.35f, 0.35f, 0.4f, 0.0f);
    ubo.viewPos = glm::vec4(camera_->getPosition(), 0.0f);
    // No fog in preview
    ubo.fogColor = glm::vec4(0.05f, 0.05f, 0.1f, 1.0f);
    ubo.fogParams = glm::vec4(9999.0f, 10000.0f, 0.0f, 0.0f);
    // A model frame's figure: the frame's own (0x00960070). A portrait: its own.
    if (figureFraming_) {
        model_frame::put(figureLight_, figureFog_, ubo);
    } else if (portraitFraming_) {
        model_lights::Lighting light = model_lights::portrait();
        light.direction = glm::vec3(glm::rotate(glm::mat4(1.0f), portraitYaw_, glm::vec3(0.0f, 0.0f, 1.0f)) *
                                    glm::vec4(light.direction, 0.0f));
        model_frame::put(light, {}, ubo);
    }
    // A character screen's: its scene's.
    charRenderer_->setFogScenesOnly(false);
    if (!figureFraming_ && !portraitFraming_) {
        if (const auto light = glue_scene::lighting(backdropScene_)) {
            model_frame::Fog fog;
            if (const auto* f = glue_scene::fog(backdropScene_))
                fog = {.enabled = true, .color = f->color, .nearDist = 0.0f, .farDist = f->farDist};
            model_frame::put(*light, fog, ubo);
            charRenderer_->setFogScenesOnly(true);
        }
    }
    // The models' own point lights, as everywhere (m2_vertex_lights.hpp).
    vertexLights_.clear();
    charRenderer_->addVertexLights(vertexLights_);
    charRenderer_->setVertexLightGrid(&vertexLights_);
    // Off-screen preview has no real shadow pass/light-space setup. Sampling
    // the global shadow binding here can produce unstable fragments on some
    // drivers, so keep the portrait on studio lighting only.
    ubo.shadowParams = glm::vec4(0.0f);
    // No cascades either (ubo{} has zeroed their matrices and tiles): with a
    // count of 0 shadow_csm.glsli reads everything as lit, whatever the
    // binding holds.
    ubo.cascadeInfo = glm::vec4(0.0f);

    std::memcpy(previewUBOMapped_[fi], &ubo, sizeof(GPUPerFrameData));

    // Begin off-screen render pass
    // Nothing at all behind a portrait, so the frame art around it shows
    // through; the studio backdrop everywhere else.
    VkClearColorValue clearColor = transparentBackground_
        ? VkClearColorValue{{0.0f, 0.0f, 0.0f, opaqueBlackBackground_ ? 1.0f : 0.0f}}
        : VkClearColorValue{{0.05f, 0.05f, 0.1f, 1.0f}};
    renderTarget_->beginPass(cmd, clearColor);

    // Preview rendering bypasses Renderer::renderWorld(), so it must run the
    // same resource-preparation hook itself after server appearance data has
    // produced bone matrices. This preserves lazy data loading while keeping
    // GPU allocation outside CharacterRenderer::render().
    charRenderer_->prepareRender(fi);

    // Render the character model
    charRenderer_->render(cmd, previewPerFrameSet_[fi], *camera_);
    if (effects_ && !effectTwins_.empty()) {
        effects_->prepareRender(fi);
        effects_->render(cmd, previewPerFrameSet_[fi], *camera_);
        effects_->renderM2Particles(cmd, previewPerFrameSet_[fi]);
        effects_->renderClientRibbons(cmd, previewPerFrameSet_[fi]);
    }

    renderTarget_->endPass(cmd);

    compositeRendered_ = true;
}

float CharacterPreview::standsTurned() const {
    return glue_scene::standsTurned(previewViewDirection_, facingDegrees_);
}

void CharacterPreview::rotate(float degrees) { setFacing(facingDegrees_ + degrees); }

void CharacterPreview::setFacing(float degrees) {
    facingDegrees_ = degrees;
    if (instanceId_ > 0 && charRenderer_)
        charRenderer_->setInstanceRotation(instanceId_, glm::vec3(0.0f, 0.0f, standsTurned()));
}

void CharacterPreview::zoom(float wheelDelta) {
    if (!std::isfinite(wheelDelta) || wheelDelta == 0.0f) return;
    zoomLevel_ = std::clamp(zoomLevel_ + wheelDelta * 0.12f, 0.0f, 1.0f);
    portraitFraming_ = false;
    applyPreviewView();
}

void CharacterPreview::setTransparentBackground(bool transparent, bool opaqueBlack) {
    transparentBackground_ = transparent;
    opaqueBlackBackground_ = transparent && opaqueBlack;
    // The scene model behind the character is as opaque as the clear colour,
    // so it goes as well.
    if (transparent && backdropInstanceId_ != 0 && charRenderer_) {
        charRenderer_->removeInstance(backdropInstanceId_);
        backdropInstanceId_ = 0;
        backdropScene_.clear();
    }
}

void CharacterPreview::readModelCameras(const pipeline::M2Model& model, bool playerModel) {
    portraitCameraValid_ = false;
    portraitCameraOnPlayer_ = playerModel;
    modelCameras_ = model.cameras;
    std::erase_if(modelCameras_, [](const pipeline::M2Camera& cam) {
        return !isFiniteVec3(cam.positionBase) || !isFiniteVec3(cam.targetBase);
    });
    modelBoxMiddle_ = (model.vertexBoxMin + model.vertexBoxMax) * 0.5f;
    for (const auto& cam : modelCameras_) {
        if (cam.type != 0) continue;
        portraitCamera_ = figure_camera::of(cam);
        portraitCameraValid_ = true;
        return;
    }
    // A model without one (0x00619580): by the bounds of its stand.
    for (const auto& seq : model.sequences) {
        if (seq.id != rendering::anim::STAND || seq.boundRadius <= 0.01f) continue;
        portraitCamera_ = figure_camera::portraitWithoutOne((seq.boundMin + seq.boundMax) * 0.5f, seq.boundRadius);
        portraitCameraValid_ = true;
        return;
    }
}

void CharacterPreview::setPortraitFraming() {
    zoomLevel_ = 1.0f;
    portraitFraming_ = true;
    figureFraming_ = false;
    // Straight at the character, which is turned to face the camera by it
    // (standsTurned).
    previewViewDirection_ = glm::vec3(0.0f, 1.0f, 0.0f);
    facingDegrees_ = 0.0f;
    applyPreviewView();
}

void CharacterPreview::setFigureFraming(int index, const figure_camera::Pose& pose) {
    figureFraming_ = true;
    portraitFraming_ = false;
    figureCamera_ = index;
    figurePose_ = pose;
    applyPreviewView();
}

void CharacterPreview::playModelAnimation(uint32_t animationId, bool loop) {
    if (charRenderer_ && instanceId_ > 0 && charRenderer_->hasAnimation(instanceId_, animationId))
        charRenderer_->playAnimation(instanceId_, animationId, loop);
}

void CharacterPreview::resetView() {
    zoomLevel_ = 0.0f;
    portraitFraming_ = false;
    figureFraming_ = false;
    applyPreviewView();
}

void CharacterPreview::lookThrough(const figure_camera::Camera& camera, float headroom) {
    const glm::vec3 focus = previewStandPosition_ + camera.target;
    const glm::vec3 camPos = focus + (camera.eye - camera.target) * headroom;
    camera_->setPosition(camPos);
    const glm::vec3 forward = glm::normalize(focus - camPos);
    camera_->setRotation(glm::degrees(std::atan2(forward.y, forward.x)),
                         glm::degrees(std::asin(std::clamp(forward.z, -1.0f, 1.0f))));
    // Diagonal, as every camera's is; the vertical one is taken against the
    // target's shape (0x006bfe00).
    if (camera.diagonalFov > 0.0f && camera.diagonalFov < 3.14159f) {
        if (defaultFovDegrees_ <= 0.0f) defaultFovDegrees_ = camera_->getFovDegrees();
        const float aspect = static_cast<float>(fboWidth_) / static_cast<float>(std::max(fboHeight_, 1));
        camera_->setFov(glm::degrees(portrait_camera::verticalFov(camera.diagonalFov, aspect)));
    }
}

void CharacterPreview::applyPreviewView() {
    if (!camera_) return;

    // A model frame's (0x005974a0), whatever the model is.
    if (figureFraming_) {
        const bool own = figureCamera_ >= 0 && static_cast<size_t>(figureCamera_) < modelCameras_.size();
        lookThrough(own ? figure_camera::of(modelCameras_[static_cast<size_t>(figureCamera_)])
                        : figure_camera::asItComes(modelCameras_, modelBoxMiddle_),
                    1.0f);
        if (instanceId_ > 0 && charRenderer_) {
            const figure_camera::Pose stands = own ? figure_camera::Pose{} : figurePose_;
            charRenderer_->setInstancePosition(instanceId_, previewStandPosition_ + stands.offset);
            charRenderer_->setInstanceRotation(instanceId_, glm::vec3(0.0f, 0.0f, stands.facing));
            charRenderer_->setInstanceScale(instanceId_, stands.scale);
        }
        return;
    }

    // A model that carries its own portrait camera is framed by it. The
    // fraction-of-height guess below assumes the bind pose is the drawn pose,
    // which holds for a player and not for a creature that hunches: a gnoll
    // stands 2.04 tall in bind pose, so 82% of it aimed at 1.67 while the
    // artist's own camera looks at 0.96, and the portrait showed the top of
    // its head. The camera is placed in model space, so it is offset by where
    // the model stands and the model is left in its own orientation.
    // A player model's camera only for a portrait: the character screens
    // zoom a player in by its bounds, as they always have.
    if (zoomLevel_ >= 1.0f && portraitCameraValid_ && (portraitFraming_ || !portraitCameraOnPlayer_)) {
        // Room for the idle to move in, when it moves.
        //
        // The artist's camera frames the pose Stand opens on, tightly. Left at
        // exactly that, a gnoll swings its head out of shot for most of the
        // loop. Backing off along the same axis keeps the framing the artist
        // chose - the angle, the target, the whole composition - and only
        // loosens the crop, which is the one thing an animated portrait needs
        // and a still one does not (portrait_camera::kAnimatedHeadroom).
        lookThrough(portraitCamera_, portraitHeadroom_);
        if (instanceId_ > 0 && charRenderer_) {
            charRenderer_->setInstancePosition(instanceId_, previewStandPosition_);
            charRenderer_->setInstanceRotation(instanceId_, glm::vec3(0.0f));
        }
        portraitYaw_ = 0.0f;
        return;
    }

    // Whatever a portrait camera last set, handed back.
    if (defaultFovDegrees_ > 0.0f) camera_->setFov(defaultFovDegrees_);

    const float modelHeight = std::max(modelBoundMaxZ_ - modelBoundMinZ_, 0.1f);
    const float bodyFocusZ = (modelBoundMinZ_ + modelBoundMaxZ_) * 0.5f;

    // Aim at the bone the head is on, not at a share of the bounding box.
    //
    // Measured across the player models, the head bone sits at 82% of height
    // on a tauren and a dwarf - which is why 82% was chosen and why it looked
    // right - but at 87% on a human, 89% on a night elf and 60% on a gnome. A
    // gnome's hair and oversized head are 40% of everything above its feet, so
    // the fraction aimed 26cm over the top of its skull and the face fell out
    // of the bottom of the frame. The skeleton has no such opinion: the head
    // bone is where the head is, on every race, by construction.
    //
    // This is what the creature path already does by another route, reading
    // the artist's own portrait camera - whose target for a gnoll is within a
    // few centimetres of that model's head bone.
    const float faceFocusZ = modelHeadZ_ > 0.001f
                                 ? modelHeadZ_
                                 : modelBoundMinZ_ + modelHeight * 0.82f;
    const float focusZ = bodyFocusZ + (faceFocusZ - bodyFocusZ) * zoomLevel_;

    // Stay outside the near plane while getting close enough to inspect facial
    // textures and hair. Large races retain proportionally more distance.
    const float faceDistance = std::max(1.15f, modelHeight * 0.70f);
    const float distance = fullBodyDistance_ +
                           (std::min(faceDistance, fullBodyDistance_) - fullBodyDistance_) * zoomLevel_;
    const glm::vec3 focus = previewStandPosition_ + glm::vec3(0.0f, 0.0f, focusZ);
    const glm::vec3 camPos = focus + previewViewDirection_ * distance;
    camera_->setPosition(camPos);

    const glm::vec3 forward = glm::normalize(focus - camPos);
    const float yaw = glm::degrees(std::atan2(forward.y, forward.x));
    const float pitch = glm::degrees(std::asin(std::clamp(forward.z, -1.0f, 1.0f)));
    camera_->setRotation(yaw, pitch);

    if (instanceId_ > 0 && charRenderer_) {
        charRenderer_->setInstancePosition(instanceId_, previewStandPosition_);
        charRenderer_->setInstanceRotation(instanceId_, glm::vec3(0.0f, 0.0f, standsTurned()));
    }
    portraitYaw_ = standsTurned();
}

} // namespace rendering
} // namespace wowee
