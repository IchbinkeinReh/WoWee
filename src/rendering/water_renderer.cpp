#include "core/coordinates.hpp"
#include "rendering/depth_convention.hpp"
#include "rendering/water_surface_grid.hpp"
#include "rendering/water_mask.hpp"
#include "rendering/water_renderer.hpp"
#include "rendering/water_sheet.hpp"
#include "rendering/water_tessellation.hpp"
#include "rendering/swim_wave.hpp"
#include "rendering/wave_spectrum.hpp"
#include "rendering/shallow_water.hpp"
#include "rendering/collision_liquid.hpp"
#include "rendering/collision_facets.hpp"
#include "rendering/wmo_liquid_load.hpp"
#include <array>
#include <unordered_set>
#include "rendering/water_mask.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/vk_utils.hpp"
#include "rendering/vk_frame_data.hpp"
#include "rendering/camera.hpp"
#include "rendering/frustum.hpp"
#include "rendering/name_through_water.hpp"
#include "pipeline/adt_loader.hpp"
#include "pipeline/wmo_loader.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_loader.hpp"
#include "pipeline/dbc_layout.hpp"
#include "core/logger.hpp"
#include <glm/gtc/matrix_transform.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <array>
#include <unordered_map>

namespace wowee {
namespace rendering {

// Matches set 1 binding 0 in water.frag.glsl
struct WaterMaterialUBO {
    glm::vec4 waterColor;
    float waterAlpha;
    float shimmerStrength;
    float alphaScale;
    float bodyFloor;   // least the water's own colour shows, however shallow
};

// A water vertex (createWaterMesh, buildWaterPipeline): position (3 floats),
// the bed under it (4, WaterSurface::bed), texture coordinate (2).
constexpr uint32_t kWaterVertexFloats = 9;

// Push constants matching water.vert.glsl
struct WaterPushConstants {
    // The light's ramp for this liquid: the shallows' colour and alpha, then
    // the deep's (LightWaterColors). Only read when lightColors is set.
    glm::vec4 closeColor;
    glm::vec4 farColor;
    float waveAmp;
    float waveFreq;
    float waveSpeed;
    float liquidBasicType; // 0=water, 1=ocean, 2=magma, 3=slime
    glm::vec2 screenSize;  // target size, for screen-space UVs
    glm::vec2 depthRange;  // camera near, far - the shader linearises SceneDepth with these
    float sceneValid = 0.0f; // 1 once captureSceneHistory has run; the shader used to guess this per pixel
    float lightColors = 0.0f; // 1: water and ocean take the light's colours above
    float interiorFog = 0.0f; // 1: an interior WMO liquid (2: of a group with vertex colours), fogged with the camera's fog
    float pad2 = 0.0f;
    // x 1: the shore waves and their surf (water_waves.glsli, water.frag's
    // surfFoam); y how rough the weather makes the sea, 1 calm; z, w the
    // physics waves' normal in calm weather (wave_surface::WaveParams'
    // normalMinWavelength and detail).
    glm::vec4 shore{0.0f};
    // x the physics waves' upper rung's share, y its wind, z the lower rung's
    // place (wave_spectrum::windRungs; water_waves.glsli's pwWindBlend); w
    // the tessellation's density (RtWaterFrame::tessDensity, water_tess.glsli).
    glm::vec4 windBlend{0.0f};
};
static_assert(sizeof(WaterPushConstants) == 112, "the shaders' declarations of this range are laid out for 112 bytes");



WaterRenderer::WaterRenderer() = default;

WaterRenderer::~WaterRenderer() {
    shutdown();
}

bool WaterRenderer::initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout) {
    vkCtx = ctx;
    if (!vkCtx) return false;
    perFrameLayout_ = perFrameLayout;

    LOG_INFO("Initializing water renderer (Vulkan)");
    VkDevice device = vkCtx->getDevice();
    // The tessellated water's control and evaluation stages read the push
    // constants too, where the device has them (buildWaterPipeline).
    const bool tessellation = vkCtx->isTessellationSupported();
    pushStages_ = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    if (tessellation) {
        pushStages_ |= VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
    }

    // --- Material descriptor set layout (set 1) ---
    // binding 0: WaterMaterial UBO
    VkDescriptorSetLayoutBinding matBinding{};
    matBinding.binding = 0;
    matBinding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    matBinding.descriptorCount = 1;
    matBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

    materialSetLayout = createDescriptorSetLayout(device, { matBinding });
    if (!materialSetLayout) {
        LOG_ERROR("WaterRenderer: failed to create material set layout");
        return false;
    }

    // --- Descriptor pool ---
    VkDescriptorPoolSize poolSize{};
    poolSize.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    poolSize.descriptorCount = MAX_WATER_SETS;

    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets = MAX_WATER_SETS;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;

    if (vkCreateDescriptorPool(device, &poolInfo, nullptr, &materialDescPool) != VK_SUCCESS) {
        LOG_ERROR("WaterRenderer: failed to create descriptor pool");
        return false;
    }

    // --- Scene history + frame block descriptor set layout (set 2) ---
    VkDescriptorSetLayoutBinding sceneColorBinding{};
    sceneColorBinding.binding = 0;
    sceneColorBinding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    sceneColorBinding.descriptorCount = 1;
    sceneColorBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

    VkDescriptorSetLayoutBinding sceneDepthBinding{};
    sceneDepthBinding.binding = 1;
    sceneDepthBinding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    sceneDepthBinding.descriptorCount = 1;
    sceneDepthBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

    // Binding 2 was the planar reflection's picture, which went with the
    // enhanced water; the frame block keeps its number.
    VkDescriptorSetLayoutBinding frameUBOBinding{};
    frameUBOBinding.binding = 3;
    frameUBOBinding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    frameUBOBinding.descriptorCount = 1;
    frameUBOBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    // The tessellated water raises the rings and wakes it holds (water.tese).
    if (tessellation) frameUBOBinding.stageFlags |= VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;

    sceneSetLayout = createDescriptorSetLayout(device,
        {sceneColorBinding, sceneDepthBinding, frameUBOBinding});
    if (!sceneSetLayout) {
        LOG_ERROR("WaterRenderer: failed to create scene set layout");
        return false;
    }

    // Pool needs 2 combined image samplers + 1 uniform buffer per frame
    std::array<VkDescriptorPoolSize, 2> scenePoolSizes{};
    scenePoolSizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    scenePoolSizes[0].descriptorCount = 2 * SCENE_HISTORY_FRAMES;
    scenePoolSizes[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    scenePoolSizes[1].descriptorCount = SCENE_HISTORY_FRAMES;
    VkDescriptorPoolCreateInfo scenePoolInfo{};
    scenePoolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    scenePoolInfo.maxSets = SCENE_HISTORY_FRAMES;
    scenePoolInfo.poolSizeCount = static_cast<uint32_t>(scenePoolSizes.size());
    scenePoolInfo.pPoolSizes = scenePoolSizes.data();
    if (vkCreateDescriptorPool(device, &scenePoolInfo, nullptr, &sceneDescPool) != VK_SUCCESS) {
        LOG_ERROR("WaterRenderer: failed to create scene descriptor pool");
        return false;
    }

    // --- Pipeline layout ---
    VkPushConstantRange pushRange{};
    pushRange.stageFlags = pushStages_;
    pushRange.offset = 0;
    pushRange.size = sizeof(WaterPushConstants);

    std::vector<VkDescriptorSetLayout> setLayouts = { perFrameLayout, materialSetLayout, sceneSetLayout };
    pipelineLayout = createPipelineLayout(device, setLayouts, { pushRange });
    if (!pipelineLayout) {
        LOG_ERROR("WaterRenderer: failed to create pipeline layout");
        return false;
    }

    // The frame block FIRST, so it exists when createSceneHistoryResources
    // writes descriptor binding 3.
    createFrameUBO();

    createSceneHistoryResources(refractionCaptureExtent(),
                                vkCtx->getSwapchainFormat(),
                                vkCtx->getDepthFormat());

    // The traced water's pipelines are built when first drawn with
    // (setRtWaterScene, buildWaterPipeline).

    // The client's own liquid, drawn while enhanced water is off.
    if (!initClientLiquid(perFrameLayout)) {
        LOG_ERROR("WaterRenderer: failed to set up the client's liquid pipelines");
    }

    LOG_INFO("Water renderer initialized (Vulkan)");
    return true;
}

glm::vec3 WaterRenderer::interiorLiquidAverage(uint32_t liquidType) {
    if (auto it = interiorLiquidAverages_.find(liquidType); it != interiorLiquidAverages_.end()) return it->second;
    glm::vec3 average(0.0f);
    ClientLiquid* liquid = clientLiquidFor(liquidType);
    if (liquid && liquid->kind == client_liquid::MaterialKind::Water) {
        const auto& st = client_liquid::kWaterStages;
        auto& slot = liquid->slots[st.animSlot];
        if (!slot.loaded) loadClientSlot(slot, liquid->record.textures[st.animSlot]);
        // Over all its frames. psLiquidWater adds tex.rgb and a quarter of
        // tex.a; a texel with no alpha is taken as adding nothing.
        float coverage = 0.0f;
        glm::vec3 visible(0.0f);
        for (const auto& frame : slot.frames) {
            average += frame->averageColor() * frame->alphaCoverage() + glm::vec3(0.25f * frame->alphaCoverage());
            coverage += frame->alphaCoverage();
            visible += frame->averageColor();
        }
        if (!slot.frames.empty()) average /= static_cast<float>(slot.frames.size());
        const float frames = static_cast<float>(std::max<size_t>(slot.frames.size(), 1));
        LOG_INFO("Interior liquid ", liquidType, ": texture adds ", average.r, " ", average.g, " ", average.b,
                 " over ", slot.frames.size(), " frames; visible texels ", coverage / frames, " of it, their mean ",
                 visible.r / frames, " ", visible.g / frames, " ", visible.b / frames);
    }
    interiorLiquidAverages_[liquidType] = average;
    return average;
}

void WaterRenderer::setRtWaterScene(VkDescriptorSetLayout sceneLayout, bool hardware) {
    if (!vkCtx || !sceneLayout || rtPipelineLayout_) return;
    VkPushConstantRange pushRange{};
    pushRange.stageFlags = pushStages_;
    pushRange.size = sizeof(WaterPushConstants);
    rtPipelineLayout_ = createPipelineLayout(vkCtx->getDevice(),
                                             {perFrameLayout_, materialSetLayout, sceneSetLayout, sceneLayout},
                                             {pushRange});
    rtHardware_ = hardware;
    if (!rtPipelineLayout_) LOG_ERROR("WaterRenderer: no pipeline layout for the ray traced water");
}

void WaterRenderer::destroyRtPipelines() {
    if (!vkCtx) return;
    finishRtBuilds();
    rtDrawn_ = VK_NULL_HANDLE;
    rtPipelineFailed_ = false;
    VkDevice device = vkCtx->getDevice();
    destroy(device, rtPipeline_);
    destroy(device, rt1xPipeline_);
    destroy(device, rtTessPipeline_);
    destroy(device, rt1xTessPipeline_);
}

void WaterRenderer::finishRtBuilds() {
    for (RtBuild& b : rtBuilds_) *b.into = b.pipeline.get();
    rtBuilds_.clear();
}

// The pipeline the traced water draws with, against the pass it draws in: none
// while it compiles. Built as the water was first drawn with, on the main
// thread, it stopped the picture for ten seconds and more - behind the loading
// screen where there was water at the place of arrival, and in the middle of
// the play where the first lake came into view.
VkPipeline WaterRenderer::readyRtPipeline(bool onePass) {
    if (!vkCtx || !rtPipelineLayout_ || rtPipelineFailed_) return VK_NULL_HANDLE;
    for (size_t i = 0; i < rtBuilds_.size();) {
        if (rtBuilds_[i].pipeline.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++i;
            continue;
        }
        VkPipeline* into = rtBuilds_[i].into;
        *into = rtBuilds_[i].pipeline.get();
        rtBuilds_.erase(rtBuilds_.begin() + static_cast<std::ptrdiff_t>(i));
        if (*into) continue;
        if (into == &rtTessPipeline_ || into == &rt1xTessPipeline_) {
            LOG_WARNING("WaterRenderer: the tessellated water's pipeline did not build; drawing the grid");
            tessellationOff_ = true;
        } else {
            LOG_ERROR("WaterRenderer: could not build the ray traced water's pipeline");
            rtPipelineFailed_ = true;
        }
    }
    onePass = onePass && water1xRenderPass != VK_NULL_HANDLE;
    // Tessellated near the camera when asked for and the device can; where it
    // cannot, or its pipeline will not build, the grid as it is, said once and
    // not tried again every frame.
    bool tessellated = rtFrame_.tessellation && !tessellationOff_;
    if (tessellated && !vkCtx->isTessellationSupported()) {
        LOG_INFO("WaterRenderer: no tessellation shaders on this device; 'Tessellated water' has no effect");
        tessellationOff_ = true;
        tessellated = false;
    }
    VkPipeline& pipe = tessellated ? (onePass ? rt1xTessPipeline_ : rtTessPipeline_)
                                   : (onePass ? rt1xPipeline_ : rtPipeline_);
    if (pipe || rtPipelineFailed_) return pipe;
    if (std::none_of(rtBuilds_.begin(), rtBuilds_.end(), [&](const RtBuild& b) { return b.into == &pipe; })) {
        rtPassKind_ = {vkCtx->getSwapchainFormat(), vkCtx->getDepthFormat(), vkCtx->getMsaaSamples()};
        const VkRenderPass pass = onePass ? water1xRenderPass : vkCtx->getImGuiRenderPass();
        const VkSampleCountFlagBits samples = onePass ? VK_SAMPLE_COUNT_1_BIT : vkCtx->getMsaaSamples();
        const char* frag = rtHardware_ ? "assets/shaders/water_rt_hw.frag.spv" : "assets/shaders/water.frag.spv";
        vkCtx->setBeforePassesDestroyed([this] { finishRtBuilds(); });
        auto build = [this, pass, samples, frag, tessellated] {
            const auto from = std::chrono::steady_clock::now();
            const VkPipeline built = buildWaterPipeline(pass, samples, frag, rtPipelineLayout_, tessellated);
            LOG_INFO("WaterRenderer: the ray traced water's pipeline compiled in ",
                     std::chrono::duration<float>(std::chrono::steady_clock::now() - from).count(), " s");
            return built;
        };
        rtBuilds_.push_back({std::async(std::launch::async, std::move(build)), &pipe});
    }
    // Till then with the grid's, where that is there.
    return tessellated ? (onePass ? rt1xPipeline_ : rtPipeline_) : VK_NULL_HANDLE;
}

void WaterRenderer::setRtWaterFrame(const RtWaterFrame& frame) {
    rtFrame_ = frame;
    // The pass the water will draw in, as far as can be told now: the
    // single-sampled one under MSAA. render() is told for certain.
    rtDrawnOnePass_ = vkCtx && vkCtx->getMsaaSamples() > VK_SAMPLE_COUNT_1_BIT;
    rtDrawn_ = rtFrame_.on && rtFrame_.sceneSet ? readyRtPipeline(rtDrawnOnePass_) : VK_NULL_HANDLE;
}

void WaterRenderer::recreatePipelines() {
    if (!vkCtx) return;
    // Built again against the new passes when next drawn with - where they
    // are others in kind: a pipeline is as good for a pass compatible with
    // the one it was made for, and a change of the window's size is no more
    // than that (T330: each compiled it for twenty seconds).
    finishRtBuilds();
    rtDrawn_ = VK_NULL_HANDLE;
    const RtPassKind kind{vkCtx->getSwapchainFormat(), vkCtx->getDepthFormat(), vkCtx->getMsaaSamples()};
    if (!(kind == rtPassKind_)) destroyRtPipelines();
    rtPassKind_ = kind;

    destroyFrameUBO();
    createFrameUBO();
    createSceneHistoryResources(refractionCaptureExtent(),
                                vkCtx->getSwapchainFormat(),
                                vkCtx->getDepthFormat());

    VkRenderPass mainPass = vkCtx->getImGuiRenderPass();
    if (clientPipelineLayout_) {
        buildClientPipelines(mainPass, vkCtx->getMsaaSamples(), clientWaterPipeline_, clientMagmaPipeline_,
                             clientProcPipeline_);
    }
}

VkPipeline WaterRenderer::buildWaterPipeline(VkRenderPass pass, VkSampleCountFlagBits samples,
                                             const char* fragPath, VkPipelineLayout layout, bool tessellated) {
    if (!vkCtx || !pass || !layout) return VK_NULL_HANDLE;
    VkDevice device = vkCtx->getDevice();
    // Tessellated, the vertex stage hands the grid's corners on as they are
    // (water_tess.vert) and the evaluation stage does what water.vert does,
    // on the finer surface water.tesc cuts near the camera.
    VkShaderModule vertShader, fragShader, controlShader, evalShader;
    auto release = [&] {
        vertShader.destroy();
        fragShader.destroy();
        controlShader.destroy();
        evalShader.destroy();
    };
    const char* vertPath = tessellated ? "assets/shaders/water_tess.vert.spv" : "assets/shaders/water.vert.spv";
    if (!vertShader.loadFromFile(device, vertPath) || !fragShader.loadFromFile(device, fragPath) ||
        (tessellated && (!controlShader.loadFromFile(device, "assets/shaders/water.tesc.spv") ||
                         !evalShader.loadFromFile(device, "assets/shaders/water.tese.spv")))) {
        release();
        return VK_NULL_HANDLE;
    }
    VkVertexInputBindingDescription vertBinding{};
    vertBinding.binding = 0;
    // Position, the bed under the vertex (WaterSurface::bed), texture
    // coordinate (createWaterMesh).
    vertBinding.stride = kWaterVertexFloats * sizeof(float);
    vertBinding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    std::vector<VkVertexInputAttributeDescription> vertAttribs = {
        { .location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 0 },
        { .location = 1, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 7 * sizeof(float) },
        { .location = 2, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 3 * sizeof(float) },
    };
    PipelineBuilder builder;
    builder.setShaders(vertShader.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                       fragShader.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
        .setVertexInput({ vertBinding }, vertAttribs)
        .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
        .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
        .setDepthTest(true, false, depth::kNearerOrEqual)
        .setColorBlendAttachment(PipelineBuilder::blendAlpha())
        .setMultisample(samples)
        .setLayout(layout)
        .setRenderPass(pass)
        .setDynamicStates(viewportAndScissorDynamic());
    // The same index buffers, read three corners to a patch: each of the
    // grid's triangles is one.
    if (tessellated) {
        builder.setTessellation(controlShader.stageInfo(VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT),
                                evalShader.stageInfo(VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT), 3)
            .setTopology(VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
    }
    VkPipeline p = builder.build(device, vkCtx->getPipelineCache());
    release();
    return p;
}

void WaterRenderer::setRefractionEnabled(bool enabled) {
    if (refractionEnabled == enabled) return;
    refractionEnabled = enabled;

    // When turning off, clear scene history images to black so the shader
    // detects "no data" and uses the non-refraction path.
    if (!enabled && vkCtx) {
        vkCtx->immediateSubmit([&](VkCommandBuffer cmd) {
            for (auto& sh : sceneHistory) {
                if (!sh.colorImage) continue;

                VkImageMemoryBarrier2 toTransfer{};
                toTransfer.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
                toTransfer.srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                toTransfer.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
                toTransfer.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                toTransfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                toTransfer.image = sh.colorImage;
                toTransfer.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
                toTransfer.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
                toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                VkDependencyInfo toTransferDep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                toTransferDep.imageMemoryBarrierCount = 1;
                toTransferDep.pImageMemoryBarriers = &toTransfer;
                cmdPipelineBarrier2(cmd, toTransferDep);

                VkClearColorValue clearColor = {{0.0f, 0.0f, 0.0f, 0.0f}};
                VkImageSubresourceRange range = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
                vkCmdClearColorImage(cmd, sh.colorImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearColor, 1, &range);

                VkImageMemoryBarrier2 toRead = toTransfer;
                toRead.srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
                toRead.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                VkDependencyInfo toReadDep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                toReadDep.imageMemoryBarrierCount = 1;
                toReadDep.pImageMemoryBarriers = &toRead;
                cmdPipelineBarrier2(cmd, toReadDep);
            }
        });
    }
}

void WaterRenderer::shutdown() {
    clear();

    if (!vkCtx) return;
    VkDevice device = vkCtx->getDevice();
    ::wowee::rendering::deviceWaitIdle(device);
    releaseReactive();

    // clear() defers surface destruction, and those lambdas free descriptor sets
    // from the pools destroyed just below. Drain them here, while the pools are
    // still valid - otherwise they linger until some later subsystem's flush
    // runs them against a dead pool.
    vkCtx->flushDeferredCleanup();

    destroyWater1xResources();
    vkCtx->setBeforePassesDestroyed({});
    destroyFrameUBO();
    destroySceneHistoryResources();
    destroyClientLiquid();
    destroy(device, pipelineLayout);
    destroyRtPipelines();
    destroy(device, rtPipelineLayout_);
    destroy(device, sceneDescPool);
    destroy(device, sceneSetLayout);
    destroy(device, materialDescPool);
    destroy(device, materialSetLayout);

    vkCtx = nullptr;
}

VkDescriptorSet WaterRenderer::allocateMaterialSet() {
    VkDescriptorSetAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    allocInfo.descriptorPool = materialDescPool;
    allocInfo.descriptorSetCount = 1;
    allocInfo.pSetLayouts = &materialSetLayout;

    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(vkCtx->getDevice(), &allocInfo, &set) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    return set;
}

void WaterRenderer::destroySceneHistoryResources() {
    if (!vkCtx) return;
    VkDevice device = vkCtx->getDevice();
    for (auto& sh : sceneHistory) {
        if (sh.colorView) { vkDestroyImageView(device, sh.colorView, nullptr); sh.colorView = VK_NULL_HANDLE; }
        if (sh.depthView) { vkDestroyImageView(device, sh.depthView, nullptr); sh.depthView = VK_NULL_HANDLE; }
        if (sh.colorImage) { vmaDestroyImage(vkCtx->getAllocator(), sh.colorImage, sh.colorAlloc); sh.colorImage = VK_NULL_HANDLE; sh.colorAlloc = VK_NULL_HANDLE; }
        if (sh.depthImage) { vmaDestroyImage(vkCtx->getAllocator(), sh.depthImage, sh.depthAlloc); sh.depthImage = VK_NULL_HANDLE; sh.depthAlloc = VK_NULL_HANDLE; }
        sh.sceneSet = VK_NULL_HANDLE;
    }
    sceneColorSampler = VK_NULL_HANDLE; // Owned by VkContext sampler cache
    sceneDepthSampler = VK_NULL_HANDLE; // Owned by VkContext sampler cache
    sceneHistoryExtent = {.width = 0, .height = 0};
    sceneHistoryReady = false;
}

// Full resolution, deliberately.
//
// This was half, on the grounds that refraction is low-frequency - sampled
// through a rippling normal that displaces it by a few pixels anyway - so the
// difference would not show through moving water. That holds for a lake bed.
// It does not hold for the player's own character, which is what is under the
// surface most of the time this is being looked at, and which arrived through
// the refraction visibly aliased however much anti-aliasing was asked for: the
// copy it was sampled from had already thrown half the resolution away, and
// nothing downstream can put that back. It is the thing in the middle of the
// screen, so it gets the pixels.
VkExtent2D WaterRenderer::refractionCaptureExtent() const {
    VkExtent2D full = vkCtx ? vkCtx->getSwapchainExtent() : VkExtent2D{.width = 0, .height = 0};
    return { .width = std::max(1u, full.width), .height = std::max(1u, full.height) };
}

void WaterRenderer::createSceneHistoryResources(VkExtent2D extent, VkFormat colorFormat, VkFormat depthFormat) {
    if (!vkCtx || extent.width == 0 || extent.height == 0 || !sceneSetLayout || !sceneDescPool) return;
    VkDevice device = vkCtx->getDevice();

    destroySceneHistoryResources();
    vkResetDescriptorPool(device, sceneDescPool, 0);
    sceneHistoryExtent = extent;

    // Create shared samplers
    VkSamplerCreateInfo sampCI{};
    sampCI.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampCI.magFilter = VK_FILTER_LINEAR;
    sampCI.minFilter = VK_FILTER_LINEAR;
    sampCI.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampCI.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampCI.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sceneColorSampler = vkCtx->getOrCreateSampler(sampCI);
    if (sceneColorSampler == VK_NULL_HANDLE) {
        LOG_ERROR("WaterRenderer: failed to create scene color sampler");
        return;
    }
    sampCI.magFilter = VK_FILTER_NEAREST;
    sampCI.minFilter = VK_FILTER_NEAREST;
    sceneDepthSampler = vkCtx->getOrCreateSampler(sampCI);
    if (sceneDepthSampler == VK_NULL_HANDLE) {
        LOG_ERROR("WaterRenderer: failed to create scene depth sampler");
        return;
    }

    VkImageCreateInfo colorImgInfo{};
    colorImgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    colorImgInfo.imageType = VK_IMAGE_TYPE_2D;
    colorImgInfo.format = colorFormat;
    colorImgInfo.extent = {.width = extent.width, .height = extent.height, .depth = 1};
    colorImgInfo.mipLevels = 1;
    colorImgInfo.arrayLayers = 1;
    colorImgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    colorImgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    colorImgInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    colorImgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImageCreateInfo depthImgInfo = colorImgInfo;
    depthImgInfo.format = depthFormat;

    VmaAllocationCreateInfo allocCI{};
    allocCI.usage = VMA_MEMORY_USAGE_GPU_ONLY;

    // Create per-frame images, views, and descriptor sets
    for (uint32_t f = 0; f < SCENE_HISTORY_FRAMES; f++) {
        auto& sh = sceneHistory[f];

        if (vmaCreateImage(vkCtx->getAllocator(), &colorImgInfo, &allocCI, &sh.colorImage, &sh.colorAlloc, nullptr) != VK_SUCCESS) {
            LOG_ERROR("WaterRenderer: failed to create scene color history image [", f, "]");
            return;
        }
        if (vmaCreateImage(vkCtx->getAllocator(), &depthImgInfo, &allocCI, &sh.depthImage, &sh.depthAlloc, nullptr) != VK_SUCCESS) {
            LOG_ERROR("WaterRenderer: failed to create scene depth history image [", f, "]");
            return;
        }

        VkImageViewCreateInfo colorViewInfo{};
        colorViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        colorViewInfo.image = sh.colorImage;
        colorViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        colorViewInfo.format = colorFormat;
        colorViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        colorViewInfo.subresourceRange.levelCount = 1;
        colorViewInfo.subresourceRange.layerCount = 1;
        if (vkCreateImageView(device, &colorViewInfo, nullptr, &sh.colorView) != VK_SUCCESS) {
            LOG_ERROR("WaterRenderer: failed to create scene color history view [", f, "]");
            return;
        }

        VkImageViewCreateInfo depthViewInfo = colorViewInfo;
        depthViewInfo.image = sh.depthImage;
        depthViewInfo.format = depthFormat;
        depthViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        if (vkCreateImageView(device, &depthViewInfo, nullptr, &sh.depthView) != VK_SUCCESS) {
            LOG_ERROR("WaterRenderer: failed to create scene depth history view [", f, "]");
            return;
        }

        // Allocate descriptor set for this frame
        VkDescriptorSetAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorPool = sceneDescPool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &sceneSetLayout;
        if (vkAllocateDescriptorSets(device, &ai, &sh.sceneSet) != VK_SUCCESS) {
            LOG_ERROR("WaterRenderer: failed to allocate scene descriptor set [", f, "]");
            sh.sceneSet = VK_NULL_HANDLE;
            return;
        }

        VkDescriptorImageInfo colorInfo{};
        colorInfo.sampler = sceneColorSampler;
        colorInfo.imageView = sh.colorView;
        colorInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkDescriptorImageInfo depthInfo{};
        depthInfo.sampler = sceneDepthSampler;
        depthInfo.imageView = sh.depthView;
        depthInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkDescriptorBufferInfo reflUBOInfo{};
        reflUBOInfo.buffer = frameUBOBuffer_;
        // Each frame in flight reads its own slot; see uploadFrameUBO.
        reflUBOInfo.offset = static_cast<VkDeviceSize>(f) * kFrameUBOStride;
        reflUBOInfo.range = sizeof(WaterFrameUBOData);

        std::vector<VkWriteDescriptorSet> writes;

        VkWriteDescriptorSet w0{};
        w0.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w0.dstSet = sh.sceneSet;
        w0.dstBinding = 0;
        w0.descriptorCount = 1;
        w0.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w0.pImageInfo = &colorInfo;
        writes.push_back(w0);

        VkWriteDescriptorSet w1{};
        w1.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w1.dstSet = sh.sceneSet;
        w1.dstBinding = 1;
        w1.descriptorCount = 1;
        w1.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w1.pImageInfo = &depthInfo;
        writes.push_back(w1);

        if (frameUBOBuffer_) {
            VkWriteDescriptorSet w3{};
            w3.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w3.dstSet = sh.sceneSet;
            w3.dstBinding = 3;
            w3.descriptorCount = 1;
            w3.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            w3.pBufferInfo = &reflUBOInfo;
            writes.push_back(w3);
        }

        vkUpdateDescriptorSets(device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
    }

    // Initialize all per-frame history images to shader-read layout
    vkCtx->immediateSubmit([&](VkCommandBuffer cmd) {
        std::vector<VkImageMemoryBarrier2> barriers;
        for (auto& sh : sceneHistory) {
            VkImageMemoryBarrier2 b{};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
            b.srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
            b.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = sh.colorImage;
            b.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            barriers.push_back(b);

            b.image = sh.depthImage;
            b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            barriers.push_back(b);
        }
        VkDependencyInfo dep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = static_cast<uint32_t>(barriers.size());
        dep.pImageMemoryBarriers = barriers.data();
        cmdPipelineBarrier2(cmd, dep);
    });
}

WaterRenderer::MaterialValues WaterRenderer::materialValuesOf(const WaterSurface& surface) const {
    glm::vec4 color = getLiquidColor(surface.look);
    float alpha = getLiquidAlpha(surface.look);

    // WMO liquid material override
    if (surface.wmoId != 0) {
        const uint8_t basicType = wave_surface::basicTypeOf(surface.look);
        if (basicType == 2) {
            // Magma - bright orange-red, opaque
            color = glm::vec4(1.0f, 0.35f, 0.05f, 1.0f);
            alpha = 0.95f;
        } else if (basicType == 3) {
            // Slime - green, semi-opaque
            color = glm::vec4(0.2f, 0.6f, 0.1f, 1.0f);
            alpha = 0.85f;
        }
    }

    bool canalProfile = (surface.wmoId != 0) || (surface.look == 5);
    float shimmerStrength = canalProfile ? 0.95f : 0.50f;
    // A canal is a couple of yards deep, and the water's colour is weighted by
    // depth - so it came out as clear glass over the stone bed. Its own colour
    // is given a floor, a little deeper than a lake's, and it is no longer
    // thinned below open water.
    float alphaScale = canalProfile ? 1.15f : 1.00f;
    float bodyFloor = 0.0f;
    if (canalProfile && wave_surface::basicTypeOf(surface.look) < 2) {
        color = glm::vec4(0.08f, 0.30f, 0.40f, 1.0f);
        bodyFloor = 0.45f;
    }

    return {color, alpha, shimmerStrength, alphaScale, bodyFloor};
}

void WaterRenderer::updateMaterialUBO(WaterSurface& surface) {
    const MaterialValues values = materialValuesOf(surface);
    WaterMaterialUBO mat{};
    mat.waterColor = values.color;
    mat.waterAlpha = values.alpha;
    mat.shimmerStrength = values.shimmerStrength;
    mat.alphaScale = values.alphaScale;
    mat.bodyFloor = values.bodyFloor;

    // Create UBO
    VkBufferCreateInfo bufCI{};
    bufCI.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufCI.size = sizeof(WaterMaterialUBO);
    bufCI.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;

    VmaAllocationCreateInfo allocCI{};
    allocCI.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    allocCI.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;

    VmaAllocationInfo mapInfo{};
    createVmaBuffer(vkCtx->getAllocator(), &bufCI, &allocCI,
                    &surface.materialUBO, &surface.materialAlloc, &mapInfo);
    if (mapInfo.pMappedData) {
        std::memcpy(mapInfo.pMappedData, &mat, sizeof(mat));
    }

    // Allocate and write descriptor set
    surface.materialSet = allocateMaterialSet();
    if (surface.materialSet) {
        VkDescriptorBufferInfo bufInfo{};
        bufInfo.buffer = surface.materialUBO;
        bufInfo.offset = 0;
        bufInfo.range = sizeof(WaterMaterialUBO);

        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = surface.materialSet;
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        write.pBufferInfo = &bufInfo;

        vkUpdateDescriptorSets(vkCtx->getDevice(), 1, &write, 0, nullptr);
    } else {
        LOG_WARNING("Water: failed to allocate material descriptor set (pool exhaustion?)");
    }
}

// ==============================================================
// Data loading (preserved from GL version - no GL calls)
// ==============================================================

namespace {

/// The LiquidType row a terrain layer is drawn with: MH2O names it, MCLQ
/// carries the basic type, which is the row one above it (1 water, 2 ocean,
/// 3 magma, 4 slime).
uint32_t clientTypeOfLayer(const pipeline::ADTTerrain::WaterLayer& layer) {
    return layer.fromMCLQ ? static_cast<uint32_t>(layer.liquidType) + 1u : layer.liquidType;
}

/// A layer's stored coordinate at one of its vertices, as the client scales it.
glm::vec2 layerStoredUV(const pipeline::ADTTerrain::WaterLayer& layer, size_t vertex) {
    if (vertex * 2 + 1 >= layer.uvs.size()) return glm::vec2(0.0f);
    return client_liquid::chunkStoredCoord(layer.uvs[vertex * 2], layer.uvs[vertex * 2 + 1]);
}

/// The ground under a tile's water, for the shore waves (WaterSurface::bed).
/// The liquid grid's corners are the terrain chunks' outer height samples
/// (MCVT's 9 x 9 a chunk), so the ground under every corner is known exactly:
/// a grid of 129 x 129 over the tile, node (i, j) `i` cells along render -X
/// and `j` along render -Y from chunk (0, 0)'s corner, with the ground's
/// smoothed uphill slope at each (shallow_water::uphillField).
struct TileBed {
    static constexpr int kNodes = 129;
    float originX = 0.0f;
    float originY = 0.0f;
    float cell = 1.0f;
    std::vector<float> ground;  ///< index j * kNodes + i; NaN where a chunk has no heights
    std::vector<shallow_water::Uphill> uphill;
};

TileBed tileBed(const pipeline::ADTTerrain& terrain, float cell) {
    TileBed bed;
    constexpr int kChunkCells = 8;
    constexpr int kMcvtRow = 17;  // 9 outer + 8 inner samples a row
    const auto& corner = terrain.getChunk(0, 0);
    bed.originX = corner.position[0];
    bed.originY = corner.position[1];
    bed.cell = cell;
    bed.ground.assign(static_cast<size_t>(TileBed::kNodes) * TileBed::kNodes, std::numeric_limits<float>::quiet_NaN());
    for (int j = 0; j < TileBed::kNodes; ++j) {
        // Render -Y walks the chunks' columns, -X their rows (terrain_mesh.cpp);
        // the tile's last line of nodes is the last chunk's far edge.
        const int chunkCol = std::min(j / kChunkCells, 15);
        const int c = j - chunkCol * kChunkCells;
        for (int i = 0; i < TileBed::kNodes; ++i) {
            const int chunkRow = std::min(i / kChunkCells, 15);
            const int r = i - chunkRow * kChunkCells;
            const auto& chunk = terrain.getChunk(chunkCol, chunkRow);
            if (!chunk.hasHeightMap()) continue;
            const float z = chunk.position[2] + chunk.heightMap.heights[r * kMcvtRow + c];
            if (std::isfinite(z)) bed.ground[static_cast<size_t>(j) * TileBed::kNodes + i] = z;
        }
    }
    bed.uphill = shallow_water::uphillField(bed.ground, TileBed::kNodes, cell);
    return bed;
}

/// Each of the surface's vertices' bed (WaterSurface::bed) from the ground
/// under it: the depth from the water to the ground, and the way up the
/// ground's slope - toward the shallows, the water lying flat - and the slope.
/// A vertex that is not on a node of the tile's grid, or over a chunk with no
/// heights, is left deep.
void fillBed(WaterSurface& surface, const TileBed& tile) {
    const int gridWidth = surface.width + 1;
    const int gridHeight = surface.height + 1;
    surface.bed.assign(static_cast<size_t>(gridWidth) * gridHeight,
                       glm::vec4(shallow_water::kNoBedDepth, 0.0f, 0.0f, 0.0f));
    for (int y = 0; y < gridHeight; ++y) {
        for (int x = 0; x < gridWidth; ++x) {
            const glm::vec3 pos = surface.origin + surface.stepX * static_cast<float>(x) +
                                  surface.stepY * static_cast<float>(y);
            const float fi = (tile.originX - pos.x) / tile.cell;
            const float fj = (tile.originY - pos.y) / tile.cell;
            const float i = std::round(fi);
            const float j = std::round(fj);
            if (std::abs(fi - i) > 0.05f || std::abs(fj - j) > 0.05f) continue;
            if (i < 0.0f || j < 0.0f || i >= TileBed::kNodes || j >= TileBed::kNodes) continue;
            const size_t node = static_cast<size_t>(j) * TileBed::kNodes + static_cast<size_t>(i);
            const float ground = tile.ground[node];
            if (!std::isfinite(ground)) continue;
            const size_t index = static_cast<size_t>(y) * gridWidth + x;
            const float water = index < surface.heights.size() ? surface.heights[index] : surface.minHeight;
            // Uphill along +i and +j is along -X and -Y.
            const glm::vec2 up(-tile.uphill[node].gx, -tile.uphill[node].gy);
            const float slope = glm::length(up);
            const glm::vec2 toShallows =
                slope > 0.0f ? up / slope * shallow_water::slopeWeight(slope) : glm::vec2(0.0f);
            surface.bed[index] = glm::vec4(std::max(water - ground, -shallow_water::kMaxDryHeight), toShallows.x,
                                           toShallows.y, slope);
        }
    }
}

}  // namespace

void WaterRenderer::loadFromTerrain(const pipeline::ADTTerrain& terrain, bool append,
                                     int tileX, int tileY) {
    constexpr float TILE_SIZE = 33.33333f / 8.0f;

    if (!append) {
        clear();
    }

    // ── Pass 1: collect layers into merge groups keyed by {liquidType, roundedHeight} ──
    struct ChunkLayerInfo {
        int chunkX, chunkY;
        const pipeline::ADTTerrain::WaterLayer* layer;
    };

    struct MergeKey {
        uint16_t liquidType;
        int32_t roundedHeight;  // minHeight * 2, rounded to int
        bool operator==(const MergeKey& o) const {
            return liquidType == o.liquidType && roundedHeight == o.roundedHeight;
        }
    };

    struct MergeKeyHash {
        size_t operator()(const MergeKey& k) const {
            return std::hash<uint64_t>()((uint64_t(k.liquidType) << 32) | uint32_t(k.roundedHeight));
        }
    };

    std::unordered_map<MergeKey, std::vector<ChunkLayerInfo>, MergeKeyHash> mergeGroups;

    for (int chunkIdx = 0; chunkIdx < 256; chunkIdx++) {
        const auto& chunkWater = terrain.waterData[chunkIdx];
        if (!chunkWater.hasWater()) continue;

        int chunkX = chunkIdx % 16;
        int chunkY = chunkIdx / 16;

        for (const auto& layer : chunkWater.layers) {
            MergeKey key;
            key.liquidType = layer.liquidType;
            key.roundedHeight = static_cast<int32_t>(std::round(layer.minHeight * 2.0f));
            mergeGroups[key].push_back({.chunkX = chunkX, .chunkY = chunkY, .layer = &layer});
        }
    }

    // Tile origin = NW corner = chunk(0,0) position
    const auto& chunk00 = terrain.getChunk(0, 0);
    // The ground under the tile's water, for the shore waves.
    const TileBed groundUnder = mergeGroups.empty() ? TileBed{} : tileBed(terrain, TILE_SIZE);

    int totalSurfaces = 0;

    // Merge threshold: groups with more than this many chunks get merged into
    // one tile-wide surface.  Small groups (shore, lakes) stay per-chunk so
    // their original mask / height data is preserved exactly.
    constexpr size_t MERGE_THRESHOLD = 4;

    // ── Pass 2: create surfaces ──
    for (auto& [key, chunkLayers] : mergeGroups) {

        // ── Small group → per-chunk surfaces (original code path) ──
        if (chunkLayers.size() <= MERGE_THRESHOLD) {
            for (const auto& info : chunkLayers) {
                const auto& layer = *info.layer;
                const auto& terrainChunk = terrain.getChunk(info.chunkX, info.chunkY);

                WaterSurface surface;
                surface.position = glm::vec3(
                    terrainChunk.position[0],
                    terrainChunk.position[1],
                    layer.minHeight
                );
                surface.origin = glm::vec3(
                    // Same axis convention as terrain_mesh.cpp vertices:
                    // MH2O rows (y) advance along render X, columns (x)
                    // along render Y.
                    surface.position.x - (static_cast<float>(layer.y) * TILE_SIZE),
                    surface.position.y - (static_cast<float>(layer.x) * TILE_SIZE),
                    layer.minHeight
                );
                // stepX walks the mesh grid's x (MH2O column → render Y),
                // stepY walks the grid's y (MH2O row → render X).
                surface.stepX = glm::vec3(0.0f, -TILE_SIZE, 0.0f);
                surface.stepY = glm::vec3(-TILE_SIZE, 0.0f, 0.0f);

                surface.minHeight = layer.minHeight;
                surface.maxHeight = layer.maxHeight;
                surface.liquidType = layer.liquidType;
                // Keep mask coordinates in the MH2O chunk's native x/y order;
                // only the world-space origin needs the terrain axis conversion.
                surface.xOffset = layer.x;
                surface.yOffset = layer.y;
                surface.width = layer.width;
                surface.height = layer.height;

                size_t numVertices = (layer.width + 1) * (layer.height + 1);
                bool useFlat = true;
                if (layer.heights.size() == numVertices) {
                    bool sane = true;
                    for (float h : layer.heights) {
                        if (!std::isfinite(h) || std::abs(h) > 50000.0f) { sane = false; break; }
                        if (h < layer.minHeight - 8.0f || h > layer.maxHeight + 8.0f) { sane = false; break; }
                    }
                    if (sane) { useFlat = false; surface.heights = layer.heights; }
                }
                if (useFlat) surface.heights.resize(numVertices, layer.minHeight);

                surface.mask = layer.mask;
                surface.clientLiquidType = clientTypeOfLayer(layer);
                surface.look = lookOfRow(surface.clientLiquidType);
                if (layer.depths.size() == numVertices) surface.depths = layer.depths;
                if (layer.uvs.size() == numVertices * 2) {
                    surface.storedUVs.resize(numVertices);
                    for (size_t v = 0; v < numVertices; ++v) surface.storedUVs[v] = layerStoredUV(layer, v);
                }
                surface.tileX = tileX;
                surface.tileY = tileY;
                fillBed(surface, groundUnder);

                createWaterMesh(surface);
                if (surface.indexCount > 0 && vkCtx) {
                    updateMaterialUBO(surface);
                }
                surfaces.push_back(std::move(surface));
                totalSurfaces++;
            }
            continue;
        }

        // ── Large group → merged tile-wide surface ──
        WaterSurface surface;

        float groupHeight = key.roundedHeight / 2.0f;

        surface.width = 128;
        surface.height = 128;
        surface.xOffset = 0;
        surface.yOffset = 0;
        surface.liquidType = key.liquidType;
        surface.tileX = tileX;
        surface.tileY = tileY;

        // Origin = chunk(0,0) position (NW corner of tile)
        surface.origin = glm::vec3(chunk00.position[0], chunk00.position[1], groupHeight);
        surface.position = surface.origin;
        surface.stepX = glm::vec3(-TILE_SIZE, 0.0f, 0.0f);
        surface.stepY = glm::vec3(0.0f, -TILE_SIZE, 0.0f);

        surface.minHeight = groupHeight;
        surface.maxHeight = groupHeight;

        // Initialize height grid (129×129) with group height
        constexpr int MERGED_W = 128;
        const int gridW = MERGED_W + 1;  // 129
        const int gridH = MERGED_W + 1;
        surface.heights.resize(gridW * gridH, groupHeight);
        surface.clientLiquidType = chunkLayers.empty() ? key.liquidType
                                                       : clientTypeOfLayer(*chunkLayers.front().layer);
        surface.look = lookOfRow(surface.clientLiquidType);

        // Initialize mask (128×128 sub-tiles)
        // Mask uses LSB bit order: tileIndex = row * 128 + col
        const int maskBytes = (MERGED_W * MERGED_W + 7) / 8;
        // Ocean water (basicType 1) at sea level fills each chunk that declares
        // it, whatever its own bitmap says - an ocean layer's sub-rect is often
        // sparse and the gaps read as holes in open sea.
        //
        // Each chunk that declares it, not the whole tile. This used to seed
        // the entire 128×128 mask, on the reading that depth testing against
        // the terrain would hide the water wherever there was land. That holds
        // only for land *above* sea level. Somewhere the ground drops below it
        // the water is drawn over the top with nothing to occlude it, and a
        // chunk that declares no liquid at all got a surface anyway: the
        // Caverns of Time, a hole in a coastal tile in Tanaris, was roofed with
        // ocean. Any cave below sea level on an ocean tile had the same.
        uint8_t basicType = (key.liquidType == 0) ? 0 : ((key.liquidType - 1) % 4);
        bool isOcean = (basicType == 1) && (std::abs(groupHeight) < 1.0f);
        surface.mask.resize(maskBytes, 0x00);

        // ── Fill from each contributing chunk ──
        for (const auto& info : chunkLayers) {
            const auto& layer = *info.layer;

            // Merged grid offset for this chunk.
            // Grid x is the row axis (render X): chunk row (idx/16) and MH2O y.
            // Grid y is the column axis (render Y): chunk col (idx%16) and MH2O x.
            int baseGx = info.chunkY * 8;
            int baseGy = info.chunkX * 8;

            // Copy heights
            int layerGridW = layer.width + 1;
            size_t numVertices = static_cast<size_t>(layerGridW) * (layer.height + 1);
            bool useFlat = true;
            if (layer.heights.size() == numVertices) {
                bool sane = true;
                for (float h : layer.heights) {
                    if (!std::isfinite(h) || std::abs(h) > 50000.0f) { sane = false; break; }
                    if (h < layer.minHeight - 8.0f || h > layer.maxHeight + 8.0f) { sane = false; break; }
                }
                if (sane) useFlat = false;
            }

            for (int ly = 0; ly <= layer.height; ly++) {
                for (int lx = 0; lx <= layer.width; lx++) {
                    int mgx = baseGx + layer.y + ly;
                    int mgy = baseGy + layer.x + lx;
                    if (mgx >= gridW || mgy >= gridH) continue;

                    float h;
                    if (!useFlat) {
                        int layerIdx = ly * layerGridW + lx;
                        h = layer.heights[layerIdx];
                    } else {
                        h = layer.minHeight;
                    }

                    surface.heights[mgy * gridW + mgx] = h;
                    const size_t layerVertex = static_cast<size_t>(ly) * layerGridW + lx;
                    if (layer.depths.size() == numVertices) {
                        if (surface.depths.empty()) surface.depths.assign(surface.heights.size(), 0);
                        surface.depths[mgy * gridW + mgx] = layer.depths[layerVertex];
                    }
                    if (layer.uvs.size() == numVertices * 2) {
                        if (surface.storedUVs.empty()) surface.storedUVs.assign(surface.heights.size(), glm::vec2(0.0f));
                        surface.storedUVs[mgy * gridW + mgx] = layerStoredUV(layer, layerVertex);
                    }
                    if (h < surface.minHeight) surface.minHeight = h;
                    if (h > surface.maxHeight) surface.maxHeight = h;
                }
            }

            // Which of this chunk's sixty-four sub-tiles are drawn. The rule
            // lives in water_mask.hpp so it can be checked without a device;
            // this places the answer, in the chunk-row-to-render-X order the
            // merged grid uses.
            const uint64_t chunkMask = chunkWaterMask(
                layer.mask, layer.x, layer.y, layer.width, layer.height, isOcean);
            for (int row = 0; row < 8; row++) {
                for (int col = 0; col < 8; col++) {
                    if (!(chunkMask & (uint64_t{1} << (row * 8 + col)))) continue;
                    const int mx = baseGx + row;
                    const int my = baseGy + col;
                    if (mx >= MERGED_W || my >= MERGED_W) continue;
                    const int mergedTileIdx = my * MERGED_W + mx;
                    surface.mask[mergedTileIdx / 8] |=
                        static_cast<uint8_t>(1 << (mergedTileIdx % 8));
                }
            }
        }

        fillBed(surface, groundUnder);
        createWaterMesh(surface);
        if (surface.indexCount > 0 && vkCtx) {
            updateMaterialUBO(surface);
        }
        surfaces.push_back(std::move(surface));
        totalSurfaces++;
    }

    if (totalSurfaces > 0) {
        LOG_INFO("Water: Loaded ", totalSurfaces, " surfaces from tile [", tileX, ",", tileY,
                 "] (", mergeGroups.size(), " groups), total surfaces: ", surfaces.size());
    }
}

void WaterRenderer::removeTile(int tileX, int tileY) {
    // Destroyed in place and compacted once, as TerrainRenderer::removeTile.
    auto onTile = [tileX, tileY](const WaterSurface& w) { return w.tileX == tileX && w.tileY == tileY; };
    for (auto& surface : surfaces) {
        if (onTile(surface)) destroyWaterMesh(surface);
    }
    const size_t before = surfaces.size();
    surfaces.erase(std::remove_if(surfaces.begin(), surfaces.end(), onTile), surfaces.end());
    const size_t removed = before - surfaces.size();
    if (removed > 0) {
        LOG_DEBUG("Water: Removed ", removed, " surfaces for tile [", tileX, ",", tileY, "], remaining: ", surfaces.size());
    }
}

void WaterRenderer::loadFromWMO(const pipeline::WMOLiquid& liquid,
                                 const glm::mat4& modelMatrix,
                                 uint32_t wmoId, uint32_t momtDiffuseBGRA, uint32_t wmoGroup) {
    if (!liquid.hasLiquid() || liquid.xTiles == 0 || liquid.yTiles == 0) return;
    if (liquid.xVerts < 2 || liquid.yVerts < 2) return;
    if (liquid.xTiles != liquid.xVerts - 1 || liquid.yTiles != liquid.yVerts - 1) return;
    // A tile count fits a surface's byte; Blackrock Mountain's lava lake is
    // 54 by 81 tiles, and a cap of 64 left it undrawn.
    if (liquid.xTiles > 255 || liquid.yTiles > 255) return;

    WaterSurface surface;
    surface.tileX = -1;
    surface.tileY = -1;
    surface.wmoId = wmoId;
    surface.wmoGroup = wmoGroup;
    // As the building group's liquid search reads it.
    surface.wmoWorldToLocal = glm::inverse(modelMatrix);
    surface.wmoLocalCorner = glm::vec2(liquid.basePosition.x, liquid.basePosition.y);
    surface.wmoLocalHeights.assign(static_cast<size_t>(liquid.xVerts) * liquid.yVerts, liquid.basePosition.z);
    std::copy_n(liquid.heights.begin(), std::min(liquid.heights.size(), surface.wmoLocalHeights.size()),
                surface.wmoLocalHeights.begin());
    surface.wmoTileFlags = liquid.flags;
    surface.liquidType = static_cast<uint16_t>(liquid.liquidType);
    surface.xOffset = 0;
    surface.yOffset = 0;
    surface.width = static_cast<uint8_t>(std::min<uint32_t>(255, liquid.xTiles));
    surface.height = static_cast<uint8_t>(std::min<uint32_t>(255, liquid.yTiles));

    constexpr float WMO_LIQUID_TILE_SIZE = 4.1666625f;
    const glm::vec3 localBase(liquid.basePosition.x, liquid.basePosition.y, liquid.basePosition.z);
    const glm::vec3 localStepX(WMO_LIQUID_TILE_SIZE, 0.0f, 0.0f);
    const glm::vec3 localStepY(0.0f, WMO_LIQUID_TILE_SIZE, 0.0f);

    surface.origin = glm::vec3(modelMatrix * glm::vec4(localBase, 1.0f));
    surface.stepX = glm::vec3(modelMatrix * glm::vec4(localStepX, 0.0f));
    surface.stepY = glm::vec3(modelMatrix * glm::vec4(localStepY, 0.0f));
    surface.position = surface.origin;

    float stepXLen = glm::length(surface.stepX);
    float stepYLen = glm::length(surface.stepY);
    glm::vec3 planeN = glm::cross(surface.stepX, surface.stepY);
    float planeNLenSq = glm::dot(planeN, planeN);
    float nz = (planeNLenSq > 1e-8f) ? std::abs(planeN.z * glm::inversesqrt(planeNLenSq)) : 0.0f;
    float spanX = stepXLen * static_cast<float>(surface.width);
    float spanY = stepYLen * static_cast<float>(surface.height);
    if (stepXLen < 0.2f || stepXLen > 12.0f ||
        stepYLen < 0.2f || stepYLen > 12.0f ||
        nz < 0.60f || spanX > 450.0f || spanY > 450.0f) return;

    const int gridWidth = static_cast<int>(surface.width) + 1;
    const int gridHeight = static_cast<int>(surface.height) + 1;
    const int vertexCount = gridWidth * gridHeight;

    // The surface every query asks of - swimming, the camera under it, the
    // fog, the enhanced draw - is the one the client draws (below): each
    // vertex at the file's height. It used to be the base height a yard
    // lower ("WMO liquid base heights sit ~2 units above the visual
    // waterline", from the code this repository started from) while the
    // client's own draw kept the file's, so in the Stormwind canals a
    // swimmer floated a yard under the surface drawn over him, head and all.
    surface.heights.assign(vertexCount, surface.origin.z);
    surface.minHeight = std::numeric_limits<float>::max();
    surface.maxHeight = -std::numeric_limits<float>::max();
    // The vertices a liquid tile uses, each at its own height (T376).
    const std::vector<uint8_t> usedVertex =
        wmo_liquid_load::usedVertices(surface.width, surface.height, liquid.flags);

    if (surface.origin.z > 2000.0f || surface.origin.z < -500.0f) return;

    // The client's draw of it: every vertex at its own height, the depth byte
    // or the magma coordinate ahead of it, and the interior look for a group
    // that is not exterior.
    {
        // The group's LiquidType, water (1) where LiquidType.dbc has none.
        uint32_t type = liquid.liquidType;
        auto it = clientTypeRecords_.find(type);
        if (it == clientTypeRecords_.end() && !clientTypeRecords_.empty()) {
            type = 1;
            it = clientTypeRecords_.find(type);
        }
        const uint32_t ltFlags = it != clientTypeRecords_.end() ? it->second.flags : 0u;
        surface.look = lookOfRow(type);
        surface.wmoInterior = client_liquid::wmoLiquidIsInterior(liquid.groupFlags, liquid.groupInfoFlags, ltFlags);
        surface.clientLiquidType = surface.wmoInterior ? client_liquid::wmoInteriorLiquidType(type) : type;
        surface.wmoColorBGRA = momtDiffuseBGRA;
        surface.wmoPainted = (liquid.groupFlags & 0x4u) != 0;
        const bool haveInfo = liquid.vertexInfo.size() == static_cast<size_t>(vertexCount);
        surface.clientPositions.resize(vertexCount);
        if (haveInfo) {
            surface.depths.resize(vertexCount);
            surface.storedUVs.resize(vertexCount);
        }
        for (int gy = 0; gy < gridHeight; ++gy) {
            for (int gx = 0; gx < gridWidth; ++gx) {
                const int i = gy * gridWidth + gx;
                const float h = i < static_cast<int>(liquid.heights.size()) ? liquid.heights[i]
                                                                            : liquid.basePosition.z;
                const glm::vec3 local = localBase + localStepX * static_cast<float>(gx) +
                                        localStepY * static_cast<float>(gy);
                surface.clientPositions[i] = glm::vec3(modelMatrix * glm::vec4(local.x, local.y, h, 1.0f));
                // A vertex no liquid tile uses has no height of its own
                // (wmo_liquid_load::usedVertices); the rest are where the
                // file has them, however far over the MLIQ's base.
                const float z = surface.clientPositions[i].z;
                if (std::isfinite(z) && usedVertex[static_cast<size_t>(i)] != 0) {
                    surface.heights[i] = z;
                    surface.minHeight = std::min(surface.minHeight, z);
                    surface.maxHeight = std::max(surface.maxHeight, z);
                }
                if (haveInfo) {
                    const uint32_t info = liquid.vertexInfo[i];
                    surface.depths[i] = static_cast<uint8_t>(info & 0xff);
                    surface.storedUVs[i] = client_liquid::wmoStoredCoord(
                        static_cast<int16_t>(info & 0xffff), static_cast<int16_t>(info >> 16));
                }
            }
        }
    }

    if (surface.minHeight > surface.maxHeight) {
        surface.minHeight = surface.maxHeight = surface.origin.z;
    }
    // The unused ones at the lowest used height, inside the surface's band
    // (raySurfaceHit's span), not at the base far under it.
    for (int i = 0; i < vertexCount; ++i) {
        if (usedVertex[static_cast<size_t>(i)] == 0) surface.heights[i] = surface.minHeight;
    }

    // Build tile mask from MLIQ flags
    size_t tileCount = static_cast<size_t>(surface.width) * static_cast<size_t>(surface.height);
    size_t maskBytes = (tileCount + 7) / 8;
    surface.mask.assign(maskBytes, 0x00);
    for (size_t t = 0; t < tileCount; t++) {
        bool hasLiquid = true;
        int tx = static_cast<int>(t) % surface.width;
        int ty = static_cast<int>(t) / surface.width;

        // Standard WoW check: low nibble 0x0F = "don't render"
        if (t < liquid.flags.size()) {
            if ((liquid.flags[t] & 0x0F) == 0x0F) {
                hasLiquid = false;
            }
        }
        // Suppress water tiles that extend into enclosed WMO areas
        // (e.g. Stormwind barracks stairway where canal water pokes through)
        // Render coords: x=wowY(west), y=wowX(north)
        if (hasLiquid) {
            glm::vec3 tileWorld = surface.origin +
                surface.stepX * (static_cast<float>(tx) + 0.5f) +
                surface.stepY * (static_cast<float>(ty) + 0.5f);
            // Stormwind Barracks / Stockade stairway:
            // Stockade entrance at approximately render (-8768, 848)
            if (tileWorld.x > -8790.0f && tileWorld.x < -8735.0f &&
                tileWorld.y > 828.0f && tileWorld.y < 878.0f) {
                hasLiquid = false;
            }
        }
        if (hasLiquid) {
            size_t byteIdx = t / 8;
            size_t bitIdx = t % 8;
            surface.mask[byteIdx] |= (1 << bitIdx);
        }
    }

    createWaterMesh(surface);

    // Count how many tiles passed the flag check and compute bounds
    size_t activeTiles = 0;
    float minWX = 1e9f, maxWX = -1e9f, minWY = 1e9f, maxWY = -1e9f;
    for (size_t t = 0; t < tileCount; t++) {
        size_t byteIdx = t / 8;
        size_t bitIdx = t % 8;
        if (surface.mask[byteIdx] & (1 << bitIdx)) {
            activeTiles++;
            int atx = static_cast<int>(t) % surface.width;
            int aty = static_cast<int>(t) / surface.width;
            glm::vec3 tw = surface.origin +
                surface.stepX * (static_cast<float>(atx) + 0.5f) +
                surface.stepY * (static_cast<float>(aty) + 0.5f);
            if (tw.x < minWX) minWX = tw.x;
            if (tw.x > maxWX) maxWX = tw.x;
            if (tw.y < minWY) minWY = tw.y;
            if (tw.y > maxWY) maxWY = tw.y;
        }
    }
    LOG_DEBUG("WMO water: origin=(", surface.origin.x, ",", surface.origin.y, ",", surface.origin.z,
             ") tiles=", static_cast<int>(surface.width), "x", static_cast<int>(surface.height),
             " active=", activeTiles, "/", tileCount,
             " wmoId=", wmoId, " indexCount=", surface.indexCount,
             " bounds x=[", minWX, "..", maxWX, "] y=[", minWY, "..", maxWY, "]");

    if (surface.indexCount > 0) {
        if (vkCtx) updateMaterialUBO(surface);
        surfaces.push_back(std::move(surface));
    }
}

void WaterRenderer::removeWMOs(const std::vector<uint32_t>& wmoIds) {
    // A tile's WMOs leave together; one sweep of the surfaces for all of them
    // rather than one sweep, with an erase per hit, for each.
    std::unordered_set<uint32_t> ids;
    for (uint32_t id : wmoIds) {
        if (id != 0) ids.insert(id);
    }
    if (ids.empty()) return;
    auto ofRemovedWmo = [&ids](const WaterSurface& w) { return w.wmoId != 0 && ids.count(w.wmoId) != 0; };
    for (auto& surface : surfaces) {
        if (ofRemovedWmo(surface)) destroyWaterMesh(surface);
    }
    surfaces.erase(std::remove_if(surfaces.begin(), surfaces.end(), ofRemovedWmo), surfaces.end());
}

void WaterRenderer::clear() {
    for (auto& surface : surfaces) {
        destroyWaterMesh(surface);
    }
    surfaces.clear();
}

// ==============================================================
// Rendering
// ==============================================================

void WaterRenderer::render(VkCommandBuffer cmd, VkDescriptorSet perFrameSet,
                            const Camera& camera, float time, bool use1x, uint32_t frameIndex) {
    // The ray traced water this frame (water_rt.glsli).
    VkPipelineLayout layout = rtPipelineLayout_;
    VkPipeline pipeline = rtDrawn_;
    // Under MSAA the water draws in the multisampled scene pass after all when
    // the scene goes to the post-processing's target - known for certain only
    // here, and on the frame that target first appears not before: the
    // pipeline for the pass it is in, none (no traced water this one frame)
    // while that one compiles.
    if (pipeline && use1x != rtDrawnOnePass_) {
        rtDrawnOnePass_ = use1x;
        pipeline = rtDrawn_ = readyRtPipeline(use1x);
    }
    const bool traced = rtWaterDrawn();
    // The client's own liquid: all of it, or with the traced water its magma
    // and slime.
    clientTimeSeconds_ = time;
    clientFrameSeen_ = true;
    if (renderingEnabled && !surfaces.empty()) renderClient(cmd, perFrameSet, camera, use1x, frameIndex, traced);
    if (!traced) return;
    frameUBO_.rtWater = glm::vec4(traced ? 1.0f : 0.0f, static_cast<float>(rtFrame_.view), rtFrame_.reflectReach,
                                  rtFrame_.sceneHasContent ? 1.0f : 0.0f);
    // The waves' height at half what they were made with: the mirror showed
    // them as a choppy sea on a still pond.
    frameUBO_.rtWater2 = glm::vec4(rtFrame_.refractReach, rtFrame_.rain, kRtWaveAmpScale * rtFrame_.waveAmp,
                                   rtFrame_.waveFreq);
    frameUBO_.rtSkyTop = glm::vec4(rtFrame_.skyTop, 1.0f);
    frameUBO_.rtSkyHorizon = glm::vec4(rtFrame_.skyHorizon, 1.0f);
    frameUBO_.rtSunRay = glm::vec4(rtFrame_.sunDir, rtFrame_.minBrightness);
    frameUBO_.rtGlint = glm::vec4(rtFrame_.glintDir, rtFrame_.glintStrength);
    fillWaveSpectra();
    // The wake as it stands, into this frame's slot - safe now, the frame has
    // waited for the GPU to finish with it.
    uploadFrameUBO();
    if (!renderingEnabled || surfaces.empty() || !pipeline) {
        if (renderDiagCounter_++ % 300 == 0 && !surfaces.empty()) {
            LOG_WARNING("Water: render skipped - enabled=", renderingEnabled,
                        " surfaces=", surfaces.size(),
                        " pipeline=", (pipeline ? "ok" : "null"),
                        " use1x=", use1x);
        }
        return;
    }
    uint32_t fi = frameIndex % SCENE_HISTORY_FRAMES;
    VkDescriptorSet activeSceneSet = sceneHistory[fi].sceneSet;
    if (!activeSceneSet) {
        if (renderDiagCounter_++ % 300 == 0) {
            LOG_WARNING("Water: render skipped - sceneSet is null, surfaces=", surfaces.size());
        }
        return;
    }

    // Frustum culling setup
    Frustum frustum;
    frustum.extractFromMatrix(camera.getViewProjectionMatrix());

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);

    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout,
                             0, 1, &perFrameSet, 0, nullptr);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout,
                             2, 1, &activeSceneSet, 0, nullptr);
    if (traced) {
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout,
                                 3, 1, &rtFrame_.sceneSet, 0, nullptr);
    }

    for (const auto& surface : surfaces) {
        if (surface.vertexBuffer == VK_NULL_HANDLE || surface.indexCount == 0) continue;
        if (!surface.materialSet) continue;

        // Frustum cull: compute AABB from surface origin + step vectors
        {
            const glm::vec3 extentX = surface.stepX * static_cast<float>(surface.width);
            const glm::vec3 extentY = surface.stepY * static_cast<float>(surface.height);
            const glm::vec3 c0 = surface.origin;
            const glm::vec3 c1 = surface.origin + extentX;
            const glm::vec3 c2 = surface.origin + extentY;
            const glm::vec3 c3 = surface.origin + extentX + extentY;
            const glm::vec3 aabbMin(
                std::min({c0.x, c1.x, c2.x, c3.x}),
                std::min({c0.y, c1.y, c2.y, c3.y}),
                surface.minHeight
            );
            const glm::vec3 aabbMax(
                std::max({c0.x, c1.x, c2.x, c3.x}),
                std::max({c0.y, c1.y, c2.y, c3.y}),
                surface.maxHeight
            );
            if (!frustum.intersectsAABB(aabbMin, aabbMax)) continue;
        }

        bool isWmoWater = (surface.wmoId != 0);
        uint8_t basicType = wave_surface::basicTypeOf(surface.look);
        // The waves' push constants (wave_surface::paramsFor, which the
        // swimmers and boats riding them read as well, so the two agree).
        // None for magma and slime: the client's (renderClient).
        const auto waves = wave_surface::paramsFor(surface.look, isWmoWater, waveSettings());
        if (!waves) continue;

        WaterPushConstants push{};
        // Ocean or river, from the light; magma and slime are not lit by these
        // and keep their material colour.
        if (hasLightWaterColors_ && basicType < 2) {
            push.closeColor = basicType == 1 ? lightWaterColors_.oceanClose : lightWaterColors_.riverClose;
            push.farColor = basicType == 1 ? lightWaterColors_.oceanFar : lightWaterColors_.riverFar;
            // A building's water takes proceduralWmoWaterTex's colour, the
            // river's far colour at every depth with the river's alphas
            // (client_liquid::wmoWaterRamp, as the client's own draw has it):
            // its shallows are not the river's clear close colour. With that
            // the traced pool of a cave showed its orange bed bare where the
            // client shows the pool's own green water over it (the Pools of
            // Vision, ray tracing off and on).
            if (isWmoWater && basicType == 0) {
                push.closeColor = glm::vec4(glm::vec3(lightWaterColors_.riverFar), lightWaterColors_.riverClose.a);
                push.farColor = lightWaterColors_.riverFar;
            }
            push.lightColors = 1.0f;
        }
        // The hand-made waves' height, frequency and pace, or the physics
        // waves' slider, fetch, wind direction and wind (pad2); the shore
        // waves and how much a storm whitens their surf.
        push.waveAmp = waves->amp;
        push.waveFreq = waves->freq;
        push.waveSpeed = waves->speed;
        push.pad2 = waves->wind;
        push.shore = glm::vec4(waves->shore ? 1.0f : 0.0f, waves->shore ? waves->surf : 0.0f,
                               waves->normalMinWavelength, waves->detail);
        push.windBlend = glm::vec4(waves->windUpperShare, waves->windUpper, waves->windRung, rtFrame_.tessDensity);
        push.liquidBasicType = waves->basicType;
        push.screenSize = glm::vec2(static_cast<float>(renderExtent_.width),
                                    static_cast<float>(renderExtent_.height));
        // Asked of the camera rather than written out in the shader, which is
        // how the two came to disagree: the shader linearised the depth buffer
        // against a near plane of 0.05 while the camera's is 0.5.
        push.depthRange = glm::vec2(camera.getNearPlane(), camera.getFarPlane());
        push.sceneValid = sceneHistoryReady ? 1.0f : 0.0f;
        // 2 where the group is painted with its light (MOGP 0x4, vertex
        // colours): the traced water takes the room's traced shade there
        // (water.frag's rtwRoomShade).
        push.interiorFog = surface.wmoId != 0 && surface.wmoInterior ? (surface.wmoPainted ? 2.0f : 1.0f) : 0.0f;
        // A building's interior water, traced: one colour, the client's liquid
        // averaged - the MOMT colour its vertices have and the mean of its
        // animated texture, where the client's pixel program adds them.
        if (push.interiorFog > 0.5f) {
            const uint32_t c = surface.wmoColorBGRA;
            const glm::vec3 momt(static_cast<float>((c >> 16) & 0xff), static_cast<float>((c >> 8) & 0xff),
                                 static_cast<float>(c & 0xff));
            const glm::vec3 average = interiorLiquidAverage(surface.clientLiquidType);
            push.closeColor = glm::vec4(glm::min(momt / 255.0f + average, glm::vec3(1.0f)), 1.0f);
            if (interiorColorsLogged_.insert(c).second) {
                LOG_INFO("Interior water: wmo ", surface.wmoId, " MOMT ", momt.r, " ", momt.g, " ", momt.b,
                         " alpha ", (c >> 24) & 0xff, " colour ", push.closeColor.r, " ", push.closeColor.g, " ",
                         push.closeColor.b);
            }
        }

        vkCmdPushConstants(cmd, layout, pushStages_, 0, sizeof(WaterPushConstants), &push);

        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout,
                                 1, 1, &surface.materialSet, 0, nullptr);

        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &surface.vertexBuffer, &offset);
        vkCmdBindIndexBuffer(cmd, surface.indexBuffer, 0, VK_INDEX_TYPE_UINT32);

        vkCmdDrawIndexed(cmd, static_cast<uint32_t>(surface.indexCount), 1, 0, 0, 0);
    }
}

void WaterRenderer::captureSceneHistory(VkCommandBuffer cmd,
                                        VkImage srcColorImage,
                                        VkImage srcDepthImage,
                                        VkExtent2D srcExtent,
                                        bool srcDepthIsMsaa,
                                        uint32_t frameIndex,
                                        VkExtent2D srcDepthExtent) {
    uint32_t fi = frameIndex % SCENE_HISTORY_FRAMES;
    auto& sh = sceneHistory[fi];
    if (!vkCtx || !cmd || !sh.colorImage || !sh.depthImage || srcExtent.width == 0 || srcExtent.height == 0) {
        return;
    }

    // The scene is not always rendered at the history's resolution - FSR renders
    // smaller and upscales later. Copying the smaller image into the corner of a
    // larger history would leave the refraction sampling a fraction of the frame
    // stretched over all of it, so scale with a blit whenever they differ and
    // keep the cheap straight copy when they match.
    const bool needsScaling = (srcExtent.width != sceneHistoryExtent.width ||
                               srcExtent.height != sceneHistoryExtent.height);
    VkExtent2D copyExtent{
        .width = std::min(srcExtent.width, sceneHistoryExtent.width),
        .height = std::min(srcExtent.height, sceneHistoryExtent.height)
    };
    if (copyExtent.width == 0 || copyExtent.height == 0) return;
    // The depth can come at its own size: with MSAA and an upscaler the colour
    // is the finished swapchain image and the depth the scene's, rendered
    // smaller. Each is copied or scaled by its own size.
    if (srcDepthExtent.width == 0 || srcDepthExtent.height == 0) srcDepthExtent = srcExtent;
    const bool depthNeedsScaling = (srcDepthExtent.width != sceneHistoryExtent.width ||
                                    srcDepthExtent.height != sceneHistoryExtent.height);
    const VkExtent2D depthCopyExtent{
        .width = std::min(srcDepthExtent.width, sceneHistoryExtent.width),
        .height = std::min(srcDepthExtent.height, sceneHistoryExtent.height)
    };

    auto barrier2 = [&](VkImage image,
                        VkImageAspectFlags aspect,
                        VkImageLayout oldLayout,
                        VkImageLayout newLayout,
                        VkAccessFlags srcAccess,
                        VkAccessFlags dstAccess,
                        VkPipelineStageFlags srcStage,
                        VkPipelineStageFlags dstStage) {
        VkImageMemoryBarrier2 b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b.srcStageMask = srcStage;
        b.dstStageMask = dstStage;
        b.oldLayout = oldLayout;
        b.newLayout = newLayout;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange.aspectMask = aspect;
        b.subresourceRange.baseMipLevel = 0;
        b.subresourceRange.levelCount = 1;
        b.subresourceRange.baseArrayLayer = 0;
        b.subresourceRange.layerCount = 1;
        b.srcAccessMask = srcAccess;
        b.dstAccessMask = dstAccess;
        VkDependencyInfo dep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &b;
        cmdPipelineBarrier2(cmd, dep);
    };

    // Color source: final render pass layout is PRESENT_SRC.
    // srcAccessMask must be COLOR_ATTACHMENT_WRITE (not 0) so that GPU cache flushes
    // happen before the transfer read.  Using srcAccessMask=0 with BOTTOM_OF_PIPE
    // causes VK_ERROR_DEVICE_LOST on strict drivers (AMD/Mali) because color writes
    // are not made visible to the transfer unit before the copy begins.
    barrier2(srcColorImage, VK_IMAGE_ASPECT_COLOR_BIT,
             VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    barrier2(sh.colorImage, VK_IMAGE_ASPECT_COLOR_BIT,
             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

    if (needsScaling) {
        VkImageBlit colorBlit{};
        colorBlit.srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1};
        colorBlit.dstSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1};
        colorBlit.srcOffsets[1] = {.x = static_cast<int32_t>(srcExtent.width),
                                   .y = static_cast<int32_t>(srcExtent.height), .z = 1};
        colorBlit.dstOffsets[1] = {.x = static_cast<int32_t>(sceneHistoryExtent.width),
                                   .y = static_cast<int32_t>(sceneHistoryExtent.height), .z = 1};
        vkCmdBlitImage(cmd, srcColorImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       sh.colorImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &colorBlit, VK_FILTER_LINEAR);
    } else {
        VkImageCopy colorCopy{};
        colorCopy.srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1};
        colorCopy.dstSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1};
        colorCopy.extent = {.width = copyExtent.width, .height = copyExtent.height, .depth = 1};
        vkCmdCopyImage(cmd, srcColorImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       sh.colorImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &colorCopy);
    }

    barrier2(sh.colorImage, VK_IMAGE_ASPECT_COLOR_BIT,
             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
             VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    barrier2(srcColorImage, VK_IMAGE_ASPECT_COLOR_BIT,
             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
             VK_ACCESS_TRANSFER_READ_BIT, 0,
             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);

    // Depth source: only copy when source is single-sampled.
    if (!srcDepthIsMsaa && srcDepthImage != VK_NULL_HANDLE) {
        barrier2(srcDepthImage, VK_IMAGE_ASPECT_DEPTH_BIT,
                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                 VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        barrier2(sh.depthImage, VK_IMAGE_ASPECT_DEPTH_BIT,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

        if (depthNeedsScaling) {
            // Depth must not be filtered - an interpolated depth is a surface
            // that exists nowhere.
            VkImageBlit depthBlit{};
            depthBlit.srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1};
            depthBlit.dstSubresource = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1};
            depthBlit.srcOffsets[1] = {.x = static_cast<int32_t>(srcDepthExtent.width),
                                       .y = static_cast<int32_t>(srcDepthExtent.height), .z = 1};
            depthBlit.dstOffsets[1] = {.x = static_cast<int32_t>(sceneHistoryExtent.width),
                                       .y = static_cast<int32_t>(sceneHistoryExtent.height), .z = 1};
            vkCmdBlitImage(cmd, srcDepthImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           sh.depthImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &depthBlit, VK_FILTER_NEAREST);
        } else {
            VkImageCopy depthCopy{};
            depthCopy.srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1};
            depthCopy.dstSubresource = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1};
            depthCopy.extent = {.width = depthCopyExtent.width, .height = depthCopyExtent.height, .depth = 1};
            vkCmdCopyImage(cmd, srcDepthImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           sh.depthImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &depthCopy);
        }

        barrier2(sh.depthImage, VK_IMAGE_ASPECT_DEPTH_BIT,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        barrier2(srcDepthImage, VK_IMAGE_ASPECT_DEPTH_BIT,
                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                 VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
    }

    sceneHistoryReady = true;
}

// ==============================================================
// Mesh creation (Vulkan upload instead of GL)
// ==============================================================

void WaterRenderer::createWaterMesh(WaterSurface& surface) {
    const int gridWidth = surface.width + 1;
    const int gridHeight = surface.height + 1;
    constexpr float VISUAL_WATER_Z_BIAS = 0.02f;

    std::vector<float> vertices;
    std::vector<uint32_t> indices;
    vertices.reserve(static_cast<size_t>(gridWidth) * gridHeight * kWaterVertexFloats);

    for (int y = 0; y < gridHeight; y++) {
        for (int x = 0; x < gridWidth; x++) {
            int index = y * gridWidth + x;
            float height = ((index < static_cast<int>(surface.heights.size()))
                ? surface.heights[index] : surface.minHeight);

            glm::vec3 pos = surface.origin +
                            surface.stepX * static_cast<float>(x) +
                            surface.stepY * static_cast<float>(y);
            pos.z = height + VISUAL_WATER_Z_BIAS;

            // pos (3 floats)
            vertices.push_back(pos.x);
            vertices.push_back(pos.y);
            vertices.push_back(pos.z);
            // The bed under it (4 floats): deep water where it is not known.
            const glm::vec4 bed = index < static_cast<int>(surface.bed.size())
                                      ? surface.bed[index]
                                      : glm::vec4(shallow_water::kNoBedDepth, 0.0f, 0.0f, 0.0f);
            vertices.push_back(bed.x);
            vertices.push_back(bed.y);
            vertices.push_back(bed.z);
            vertices.push_back(bed.w);
            // texcoord (2 floats)
            vertices.push_back(static_cast<float>(x) / std::max(1, gridWidth - 1));
            vertices.push_back(static_cast<float>(y) / std::max(1, gridHeight - 1));
        }
    }

    // Generate indices respecting render mask (same logic as GL version)
    for (int y = 0; y < gridHeight - 1; y++) {
        for (int x = 0; x < gridWidth - 1; x++) {
            const bool renderTile =
                waterCellRendered(surface.mask, surface.wmoId, surface.width,
                                  surface.xOffset, surface.yOffset, x, y);

            if (!renderTile) continue;

            int topLeft = y * gridWidth + x;
            int topRight = topLeft + 1;
            int bottomLeft = (y + 1) * gridWidth + x;
            int bottomRight = bottomLeft + 1;

            indices.push_back(topLeft);
            indices.push_back(bottomLeft);
            indices.push_back(topRight);
            indices.push_back(topRight);
            indices.push_back(bottomLeft);
            indices.push_back(bottomRight);
        }
    }

    if (indices.empty()) return;
    surface.indexCount = static_cast<int>(indices.size());

    if (!vkCtx) return;

    // Upload vertex buffer
    VkDeviceSize vbSize = vertices.size() * sizeof(float);
    AllocatedBuffer vb = uploadBuffer(*vkCtx, vertices.data(), vbSize,
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    surface.vertexBuffer = vb.buffer;
    surface.vertexAlloc = vb.allocation;

    // Upload index buffer
    VkDeviceSize ibSize = indices.size() * sizeof(uint32_t);
    AllocatedBuffer ib = uploadBuffer(*vkCtx, indices.data(), ibSize,
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    surface.indexBuffer = ib.buffer;
    surface.indexAlloc = ib.allocation;

    createClientMesh(surface);
}

void WaterRenderer::destroyWaterMesh(WaterSurface& surface) {
    if (!vkCtx) return;
    VkDevice device = vkCtx->getDevice();
    VmaAllocator allocator = vkCtx->getAllocator();

    ::VkBuffer vertexBuffer = surface.vertexBuffer;
    VmaAllocation vertexAlloc = surface.vertexAlloc;
    ::VkBuffer indexBuffer = surface.indexBuffer;
    VmaAllocation indexAlloc = surface.indexAlloc;
    ::VkBuffer materialUBO = surface.materialUBO;
    VmaAllocation materialAlloc = surface.materialAlloc;
    VkDescriptorPool pool = materialDescPool;
    VkDescriptorSet materialSet = surface.materialSet;
    ::VkBuffer clientVB = surface.clientVertexBuffer;
    VmaAllocation clientVBAlloc = surface.clientVertexAlloc;
    surface.clientVertexBuffer = VK_NULL_HANDLE;
    surface.clientVertexAlloc = VK_NULL_HANDLE;

    surface.vertexBuffer = VK_NULL_HANDLE;
    surface.vertexAlloc = VK_NULL_HANDLE;
    surface.indexBuffer = VK_NULL_HANDLE;
    surface.indexAlloc = VK_NULL_HANDLE;
    surface.materialUBO = VK_NULL_HANDLE;
    surface.materialAlloc = VK_NULL_HANDLE;
    surface.materialSet = VK_NULL_HANDLE;

    vkCtx->deferAfterAllFrameFences([device, allocator, vertexBuffer, vertexAlloc, indexBuffer, indexAlloc,
                                     materialUBO, materialAlloc, pool, materialSet, clientVB, clientVBAlloc]() {
        if (clientVB) {
            AllocatedBuffer ab{}; ab.buffer = clientVB; ab.allocation = clientVBAlloc;
            destroyBuffer(allocator, ab);
        }
        if (vertexBuffer) {
            AllocatedBuffer ab{}; ab.buffer = vertexBuffer; ab.allocation = vertexAlloc;
            destroyBuffer(allocator, ab);
        }
        if (indexBuffer) {
            AllocatedBuffer ab{}; ab.buffer = indexBuffer; ab.allocation = indexAlloc;
            destroyBuffer(allocator, ab);
        }
        if (materialUBO) {
            AllocatedBuffer ab{}; ab.buffer = materialUBO; ab.allocation = materialAlloc;
            destroyBuffer(allocator, ab);
        }
        if (materialSet && pool) {
            VkDescriptorSet set = materialSet;
            vkFreeDescriptorSets(device, pool, 1, &set);
        }
    });
}

// ==============================================================
// Query functions (data-only, no GL)
// ==============================================================

/// Where a point sits on a surface, if that surface has water there at all.
///
/// Every water query starts with the same pair of questions: does the point
/// fall on this surface, and does its render mask say the cell it lands in
/// holds water. Three of them asked it separately - the height, the nearest
/// height and the liquid type - and the cell arithmetic between the two halves
/// was written out each time.
///
/// The cell is clamped at the far edge because a grid of `width` cells has
/// `width + 1` corners: a point exactly on the last corner belongs to the last
/// cell, not to one past it.
std::optional<glm::vec2> WaterRenderer::wateredGridPosition(const WaterSurface& surface,
                                                            float glX, float glY) const {
    const auto grid = surfaceGridPosition(surface.origin, surface.stepX, surface.stepY,
                                          surface.width, surface.height, glX, glY);
    if (!grid) return std::nullopt;

    const int ix = std::min(static_cast<int>(grid->x), static_cast<int>(surface.width) - 1);
    const int iy = std::min(static_cast<int>(grid->y), static_cast<int>(surface.height) - 1);
    if (!waterCellRendered(surface.mask, surface.wmoId, surface.width,
                           surface.xOffset, surface.yOffset, ix, iy)) {
        return std::nullopt;
    }
    return grid;
}

std::optional<float> WaterRenderer::getWaterHeightAt(float glX, float glY) const {
    std::optional<float> best;

    for (const auto& surface : surfaces) {
        const auto grid = wateredGridPosition(surface, glX, glY);
        if (!grid) continue;

        const auto sampled = sampleGridHeight(surface.heights, surface.width,
                                              surface.height, grid->x, grid->y);
        if (!sampled) continue;
        const float h = *sampled;

        if (!best || h > *best) best = h;
    }

    return best;
}

const WaterSurface* WaterRenderer::tracedSurfaceOver(const glm::vec3& point, const glm::vec3& eye,
                                                     float& level) const {
    if (!rtWaterDrawn()) return nullptr;
    // The highest surface over the point, as getWaterHeightAt.
    const WaterSurface* over = nullptr;
    level = 0.0f;
    for (const auto& surface : surfaces) {
        const auto grid = wateredGridPosition(surface, point.x, point.y);
        if (!grid) continue;
        const auto h = sampleGridHeight(surface.heights, surface.width, surface.height, grid->x, grid->y);
        if (!h || *h <= point.z) continue;
        if (!over || *h > level) {
            over = &surface;
            level = *h;
        }
    }
    if (!over) return nullptr;
    // Traced: water and ocean (water.frag's rtOn), not a building's interior
    // water, whose traced draw blends its own cover.
    const uint8_t basicType = wave_surface::basicTypeOf(over->look);
    if (basicType >= 2 || (over->wmoId != 0 && over->wmoInterior)) return nullptr;
    // Seen from above only: from below the sheet is not between.
    if (eye.z <= level) return nullptr;
    return over;
}

glm::vec3 WaterRenderer::tracedSeenAnchor(const glm::vec3& point, const glm::vec3& eye) const {
    float level = 0.0f;
    if (!tracedSurfaceOver(point, eye, level)) return point;
    return name_through_water::seenAnchor(point, eye, level);
}

std::optional<float> WaterRenderer::tracedSheetCover(const glm::vec3& point, const glm::vec3& eye) const {
    float level = 0.0f;
    const WaterSurface* over = tracedSurfaceOver(point, eye, level);
    if (!over) return std::nullopt;
    const uint8_t basicType = wave_surface::basicTypeOf(over->look);
    // Where the line of sight crosses the surface, and the terms there as
    // render() hands them over (its push constants, the material block).
    const glm::vec3 toPoint = point - eye;
    const float t = (level - eye.z) / toPoint.z;
    const glm::vec3 hit = eye + toPoint * t;
    const float dist = glm::length(hit - eye);
    const float NdotV = dist > 1e-4f ? (eye.z - level) / dist : 1.0f;
    const MaterialValues values = materialValuesOf(*over);
    water_sheet::Material m;
    m.waterAlpha = values.alpha;
    m.alphaScale = values.alphaScale;
    m.bodyFloor = values.bodyFloor;
    if (hasLightWaterColors_) {
        m.lightRamp = true;
        m.closeAlpha = basicType == 1 ? lightWaterColors_.oceanClose.a : lightWaterColors_.riverClose.a;
        m.farAlpha = basicType == 1 ? lightWaterColors_.oceanFar.a : lightWaterColors_.riverFar.a;
    }
    // The shader's verticalDepth: the depth along the view times its
    // vertical share, the point's own depth under a flat surface.
    return water_sheet::alpha(m, level - point.z, NdotV, dist);
}

std::optional<float> WaterRenderer::raySurfaceHit(const glm::vec3& origin, const glm::vec3& dir, float maxT) const {
    if (std::abs(dir.z) < 1e-5f) return std::nullopt;
    std::optional<float> best;
    float limit = maxT;
    for (const auto& surface : surfaces) {
        if (surface.heights.empty()) continue;
        const auto [lo, hi] = std::minmax_element(surface.heights.begin(), surface.heights.end());
        // Only between the surface's lowest and highest is there any of it.
        float t0 = (*lo - origin.z) / dir.z, t1 = (*hi - origin.z) / dir.z;
        if (t0 > t1) std::swap(t0, t1);
        t0 = std::max(t0 - 0.05f, 0.0f);
        t1 = std::min(t1 + 0.05f, limit);
        if (t0 > t1) continue;
        const auto over = [&](float t) -> std::optional<float> {
            const glm::vec3 p = origin + dir * t;
            const auto grid = wateredGridPosition(surface, p.x, p.y);
            if (!grid) return std::nullopt;
            const auto h = sampleGridHeight(surface.heights, surface.width, surface.height, grid->x, grid->y);
            if (!h) return std::nullopt;
            return p.z - *h;
        };
        const int steps = std::clamp(static_cast<int>(std::ceil(t1 - t0)), 1, 64);
        std::optional<float> before = over(t0);
        float from = t0;
        for (int i = 1; i <= steps; ++i) {
            const float t = t0 + (t1 - t0) * static_cast<float>(i) / static_cast<float>(steps);
            const auto now = over(t);
            if (before && now && (*before > 0.0f) != (*now > 0.0f)) {
                limit = from + (t - from) * (*before / (*before - *now));
                best = limit;
                break;
            }
            before = now;
            from = t;
        }
    }
    return best;
}

void WaterRenderer::fillWaveSpectra() {
    const wave_surface::WaveSettings settings = waveSettings();
    // A lake's (liquid type 1, water) and the open sea's (2, ocean).
    const uint16_t liquidTypes[2] = {1, 2};
    for (int slot = 0; slot < 2; ++slot) {
        frameUBO_.pwSpecKey[2 * slot] = glm::vec4(0.0f);
        frameUBO_.pwSpecKey[2 * slot + 1] = glm::vec4(0.0f);
        const auto p = wave_surface::paramsFor(liquidTypes[slot], false, settings);
        // What else of each wave stays the same all frame, for every pixel
        // and vertex (water_waves.glsli's pwWaveAt, pwVarianceAt): its
        // shortness and its share of the slope variance before the patches.
        if (!p || p->wind <= 0.0f) continue;
        // With the calm band's side waves, for the normal only: the
        // vertex stages and the C++ twin ride the waves the grid carries,
        // which the split leaves alone.
        const auto sp = wave_surface::variety::splitCalmBand(
            wave_spectrum::sampleBlend(p->wind, p->freq, p->speed, p->amp, p->windUpperShare, p->windUpper,
                                       p->windRung),
            p->normalMinWavelength, wave_surface::variety::fromDetail(p->detail));
        constexpr std::size_t stride = WaterFrameUBOData::kSpecStride;
        const std::size_t base = static_cast<std::size_t>(slot) * stride;
        for (std::size_t i = 0; i < stride; ++i) {
            const auto& w = sp.waves[i];
            const std::size_t n = base + i;
            if (i >= sp.count) {
                frameUBO_.pwSpecWaves[n] = glm::vec4(0.0f);
                frameUBO_.pwSpecVariance[n / 4][n % 4] = 0.0f;
                continue;
            }
            // A side wave carries its parent and turn as 2 x (1 + 2 parent +
            // which side) over its shortness (water_waves.glsli's pwWaveAt).
            float shortness = wave_surface::variety::shortness(w.k);
            if (w.parent >= 0) {
                shortness += 2.0f * static_cast<float>(1 + 2 * w.parent + (w.turn > 0.0f ? 1 : 0));
            }
            frameUBO_.pwSpecWaves[n] = glm::vec4(w.k, w.omega, w.amplitude, shortness);
            frameUBO_.pwSpecVariance[n / 4][n % 4] = 0.5f * w.k * w.amplitude * w.k * w.amplitude;
        }
        // The key is what the shader is pushed (push.waveFreq, pad2, waveAmp,
        // windBlend.x and .y): the spectrum is used only where they match.
        frameUBO_.pwSpecKey[2 * slot] = glm::vec4(p->freq, p->wind, p->amp, p->windUpperShare);
        frameUBO_.pwSpecKey[2 * slot + 1] = glm::vec4(p->windUpper, static_cast<float>(sp.count),
                                                      sp.count > 0 ? sp.waves[0].steepness : 0.0f, 1.0f);
    }
}

wave_surface::WaveSettings WaterRenderer::waveSettings() const {
    wave_surface::WaveSettings s;
    s.waveAmp = rtFrame_.waveAmp;
    s.waveFreq = rtFrame_.waveFreq;
    s.physicsWaves = rtFrame_.physicsWaves;
    s.windSpeed = rtFrame_.windSpeed;
    s.weather = rtFrame_.weather;
    s.shoreWaves = rtFrame_.shoreWaves;
    return s;
}

std::optional<WaterRenderer::WaveSurfaceSample> WaterRenderer::waveSurfaceAt(float glX, float glY, float time,
                                                                             bool rideOn) const {
    // The surface getWaterHeightAt answers with: the highest with water here.
    const WaterSurface* best = nullptr;
    float bestHeight = 0.0f;
    for (const auto& surface : surfaces) {
        const auto grid = wateredGridPosition(surface, glX, glY);
        if (!grid) continue;
        const auto sampled = sampleGridHeight(surface.heights, surface.width, surface.height, grid->x, grid->y);
        if (!sampled) continue;
        if (!best || *sampled > bestHeight) {
            best = &surface;
            bestHeight = *sampled;
        }
    }
    if (!best) return std::nullopt;
    WaveSurfaceSample out;
    out.flatLevel = bestHeight;
    const auto waves = wave_surface::rideParams(rideOn, rtWaterDrawn(), best->look, best->wmoId != 0,
                                                waveSettings());
    if (!waves) return out;
    // The bed under a point of this surface, as the shader has it between
    // the grid's vertices (interpolated, the tessellated water's way; the
    // grid's own triangles take each vertex's as it is). A point the waves
    // carry in from past the surface's edge takes the edge's.
    const WaterSurface& surface = *best;
    auto bedAt = [&surface](glm::vec2 at) -> glm::vec4 {
        const glm::vec4 deep(shallow_water::kNoBedDepth, 0.0f, 0.0f, 0.0f);
        const int gridWidth = surface.width + 1;
        const int gridHeight = surface.height + 1;
        if (surface.bed.size() < static_cast<size_t>(gridWidth) * gridHeight) return deep;
        const glm::vec2 rel(at.x - surface.origin.x, at.y - surface.origin.y);
        const glm::vec2 ax(surface.stepX.x, surface.stepX.y);
        const glm::vec2 ay(surface.stepY.x, surface.stepY.y);
        const float lx = glm::dot(ax, ax);
        const float ly = glm::dot(ay, ay);
        if (lx < 1e-6f || ly < 1e-6f) return deep;
        const float gx = std::clamp(glm::dot(rel, ax) / lx, 0.0f, static_cast<float>(surface.width));
        const float gy = std::clamp(glm::dot(rel, ay) / ly, 0.0f, static_cast<float>(surface.height));
        const int ix = std::min(static_cast<int>(gx), std::max(static_cast<int>(surface.width) - 1, 0));
        const int iy = std::min(static_cast<int>(gy), std::max(static_cast<int>(surface.height) - 1, 0));
        const float fx = gx - static_cast<float>(ix);
        const float fy = gy - static_cast<float>(iy);
        auto at2 = [&](int x, int y) {
            return surface.bed[static_cast<size_t>(std::min(y, gridHeight - 1)) * gridWidth +
                               static_cast<size_t>(std::min(x, gridWidth - 1))];
        };
        return at2(ix, iy) * (1.0f - fx) * (1.0f - fy) + at2(ix + 1, iy) * fx * (1.0f - fy) +
               at2(ix, iy + 1) * (1.0f - fx) * fy + at2(ix + 1, iy + 1) * fx * fy;
    };
    out.surface = wave_surface::sample(*waves, glm::vec2(glX, glY), time, bedAt);
    return out;
}

std::string WaterRenderer::testWaterProbe(glm::vec2 from, glm::vec2 dir, float time, glm::vec2 centre,
                                          float radius) const {
    std::string out;
    char buf[160];
    // The waterline along the line: the first point out from `from` where
    // the ground stands over the water (the bed's depth under 0), and the
    // first where it stands over the water raised by the swash.
    const WaterSurface* best = nullptr;
    float bestHeight = 0.0f;
    for (const auto& surface : surfaces) {
        const auto grid = wateredGridPosition(surface, from.x, from.y);
        if (!grid) continue;
        const auto sampled = sampleGridHeight(surface.heights, surface.width, surface.height, grid->x, grid->y);
        if (sampled && (!best || *sampled > bestHeight)) {
            best = &surface;
            bestHeight = *sampled;
        }
    }
    if (best) {
        const WaterSurface& surface = *best;
        const auto params = wave_surface::paramsFor(best->look, best->wmoId != 0, waveSettings());
        const int gridWidth = surface.width + 1;
        const int gridHeight = surface.height + 1;
        auto bedAt = [&](glm::vec2 at) -> std::optional<glm::vec4> {
            if (surface.bed.size() < static_cast<size_t>(gridWidth) * gridHeight) return std::nullopt;
            const glm::vec2 rel(at.x - surface.origin.x, at.y - surface.origin.y);
            const glm::vec2 ax(surface.stepX.x, surface.stepX.y);
            const glm::vec2 ay(surface.stepY.x, surface.stepY.y);
            const float lx = glm::dot(ax, ax), ly = glm::dot(ay, ay);
            if (lx < 1e-6f || ly < 1e-6f) return std::nullopt;
            const float gx = glm::dot(rel, ax) / lx, gy = glm::dot(rel, ay) / ly;
            if (gx < 0.0f || gy < 0.0f || gx > surface.width || gy > surface.height) return std::nullopt;
            const int ix = std::min(static_cast<int>(gx), std::max(static_cast<int>(surface.width) - 1, 0));
            const int iy = std::min(static_cast<int>(gy), std::max(static_cast<int>(surface.height) - 1, 0));
            const float fx = gx - static_cast<float>(ix), fy = gy - static_cast<float>(iy);
            auto at2 = [&](int x, int y) {
                return surface.bed[static_cast<size_t>(std::min(y, gridHeight - 1)) * gridWidth +
                                   static_cast<size_t>(std::min(x, gridWidth - 1))];
            };
            return at2(ix, iy) * (1.0f - fx) * (1.0f - fy) + at2(ix + 1, iy) * fx * (1.0f - fy) +
                   at2(ix, iy + 1) * (1.0f - fx) * fy + at2(ix + 1, iy + 1) * fx * fy;
        };
        auto swashAt = [&](glm::vec2 at, const glm::vec4& bed) -> shallow_water::SwashLevel {
            if (!params || !params->shore || !rtWaterDrawn()) return {};
            if (params->wind > 0.0f) {
                const auto sp = wave_spectrum::sampleBlend(params->wind, params->freq, params->speed, params->amp,
                                                           params->windUpperShare, params->windUpper,
                                                           params->windRung);
                return wave_surface::physicalSwash(sp, at, time, bed);
            }
            return wave_surface::gerstnerSwash(at, time, params->amp, params->freq, params->speed,
                                               params->basicType, bed);
        };
        const glm::vec2 d = glm::length(dir) > 1e-6f ? glm::normalize(dir) : glm::vec2(1.0f, 0.0f);
        // The still waterline first, the bed alone; then the moved one near it.
        float still = -1.0f, moved = -1.0f, depthBefore = -1.0f;
        for (float t = 0.0f; t <= 150.0f; t += 0.02f) {
            const auto bed = bedAt(from + d * t);
            if (!bed) break;
            if (bed->x <= 0.0f) {
                still = t;
                break;
            }
        }
        shallow_water::SwashLevel atLine;
        if (still >= 0.0f) {
            if (const auto bed = bedAt(from + d * std::max(still - 2.0f, 0.0f))) depthBefore = bed->x;
            for (float t = std::max(still - 5.0f, 0.0f); t <= still + 5.0f; t += 0.02f) {
                const glm::vec2 p = from + d * t;
                const auto bed = bedAt(p);
                if (!bed) break;
                const auto sw = swashAt(p, *bed);
                if (bed->x + sw.level <= 0.0f) {
                    moved = t;
                    atLine = sw;
                    break;
                }
            }
        }
        std::snprintf(buf, sizeof(buf),
                      "line still=%.3f swash=%.3f level=%.4f rate=%.4f rms=%.4f flat=%.3f d2=%.3f", still, moved,
                      atLine.level, atLine.rate, atLine.rms, bestHeight, depthBefore);
        out += buf;
    } else {
        out += "line none";
    }
    std::snprintf(buf, sizeof(buf), " t=%.3f phys=%d", time, rtFrame_.physicsWaves ? 1 : 0);
    out += buf;
    // The trail's points and the rings near the centre, as the shader has them.
    const int points = std::clamp(static_cast<int>(frameUBO_.wakeBounds.w), 0, kMaxWakePoints);
    out += " wake[";
    for (int i = 0; i < points; ++i) {
        const glm::vec4& p = frameUBO_.wakePoints[i];
        if (glm::length(glm::vec2(p) - centre) > radius) continue;
        std::snprintf(buf, sizeof(buf), "%.2f,%.2f,%.3f,%.3f;", p.x, p.y, p.z, p.w);
        out += buf;
    }
    const int rings = std::clamp(static_cast<int>(frameUBO_.swimWaveInfo.x), 0, static_cast<int>(swim_wave::kMaxWaves));
    out += "] rings[";
    for (int i = 0; i < rings; ++i) {
        const glm::vec4& w = frameUBO_.swimWaves[i];
        if (glm::length(glm::vec2(w) - centre) > radius) continue;
        std::snprintf(buf, sizeof(buf), "%.2f,%.2f,%.3f,%.3f;", w.x, w.y, w.z, w.w);
        out += buf;
    }
    out += "]";
    return out;
}

std::optional<float> WaterRenderer::getNearestWaterHeightAt(float glX, float glY, float queryZ, float maxAbove) const {
    std::optional<float> best;
    float bestDist = 1e9f;

    for (const auto& surface : surfaces) {
        const auto grid = wateredGridPosition(surface, glX, glY);
        if (!grid) continue;

        const auto sampled = sampleGridHeight(surface.heights, surface.width,
                                              surface.height, grid->x, grid->y);
        if (!sampled) continue;
        const float h = *sampled;

        // Only consider water that's above queryZ but not too far above
        if (h < queryZ - 2.0f) continue;  // water below camera, skip
        if (h > queryZ + maxAbove) continue;  // water way above camera, skip

        float dist = std::abs(h - queryZ);
        if (!best || dist < bestDist) {
            best = h;
            bestDist = dist;
        }
    }

    return best;
}

std::optional<float> WaterRenderer::levelWithin(float glX, float glY, float zLo, float zHi) const {
    std::optional<float> best;
    for (const auto& surface : surfaces) {
        const auto grid = wateredGridPosition(surface, glX, glY);
        if (!grid) continue;
        const auto h = sampleGridHeight(surface.heights, surface.width, surface.height, grid->x, grid->y);
        if (!h || *h < zLo || *h > zHi) continue;
        if (!best || *h > *best) best = *h;
    }
    return best;
}

std::optional<uint16_t> WaterRenderer::getWaterTypeAt(float glX, float glY) const {
    std::optional<float> bestHeight;
    std::optional<uint16_t> bestType;

    for (const auto& surface : surfaces) {
        if (!wateredGridPosition(surface, glX, glY)) continue;

        float h = surface.minHeight;
        if (!bestHeight || h > *bestHeight) {
            bestHeight = h;
            // The LiquidType row, as every caller reads it (1 water, 2 ocean,
            // 3 magma, 4 slime, 13+ a building's): an ADT's MCLQ layer keeps
            // the basic type (0 water .. 2 magma) in liquidType, one below
            // its row, and lava read as ocean - underwater lava drew the
            // ocean's blue light and fog.
            // A building's liquidType is its row already (wmoGroupLiquidType).
            bestType = static_cast<uint16_t>(surface.wmoId == 0 && surface.clientLiquidType != 0
                                                 ? surface.clientLiquidType
                                                 : surface.liquidType);
        }
    }

    return bestType;
}

void WaterRenderer::collectSelfLitPatches(const glm::vec3& eye, float range,
                                          std::vector<eye_self_lit::Patch>& out) const {
    out.clear();
    const float rangeSq = range * range;
    for (const auto& surface : surfaces) {
        // Magma with tiles drawn: what the lava's glow is made from.
        if (surface.lavaPatches.empty()) continue;
        eye_self_lit::Patch p;
        p.origin = glm::vec2(surface.origin);
        p.stepX = glm::vec2(surface.stepX);
        p.stepY = glm::vec2(surface.stepY);
        p.cellsX = static_cast<float>(surface.width);
        p.cellsY = static_cast<float>(surface.height);
        p.zLow = surface.minHeight;
        p.zHigh = surface.maxHeight;
        // Per cell its drawn tiles and their heights, as the mesh has them
        // (createClientMesh).
        const int w = surface.width, h = surface.height, gw = w + 1;
        const auto vertexZ = [&](int x, int y) {
            const size_t i = size_t(y) * gw + x;
            if (i < surface.clientPositions.size()) return surface.clientPositions[i].z;
            return i < surface.heights.size() ? surface.heights[i] : surface.minHeight;
        };
        p.cellZ.assign(size_t(w) * h, glm::vec2(1.0f, -1.0f));
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                if (!waterCellRendered(surface.mask, surface.wmoId, surface.width, surface.xOffset, surface.yOffset,
                                       x, y)) {
                    continue;
                }
                const float a = vertexZ(x, y), b = vertexZ(x + 1, y), c = vertexZ(x, y + 1), d = vertexZ(x + 1, y + 1);
                p.cellZ[size_t(y) * w + x] = glm::vec2(std::min({a, b, c, d}), std::max({a, b, c, d}));
            }
        }
        // Its box on the ground, against the range.
        glm::vec2 lo, hi;
        eye_self_lit::groundBox(p, lo, hi);
        const glm::vec2 nearest = glm::clamp(glm::vec2(eye), lo, hi) - glm::vec2(eye);
        const float dz = std::max({0.0f, p.zLow - eye.z, eye.z - p.zHigh});
        if (glm::dot(nearest, nearest) + dz * dz > rangeSq) continue;
        out.push_back(p);
    }
}

client_liquid::MaterialKind WaterRenderer::liquidKindOf(uint32_t row) const {
    if (row == 0) return client_liquid::MaterialKind::None;
    const auto it = clientTypeRecords_.find(row);
    return client_liquid::liquidKindOfRow(row, it != clientTypeRecords_.end() ? &it->second : nullptr);
}

std::vector<audio::zone_ambience::LiquidCell>
WaterRenderer::liquidCellsNear(const glm::vec3& at, float radius, bool ground,
                               const std::vector<minimap_indoor::GroupRef>& groups) const {
    namespace za = audio::zone_ambience;
    std::vector<za::LiquidCell> cells;
    // First each building group the walk through the portals met, in the order
    // it met them: the nearest tile of each LiquidType, however far. Where it
    // is, is the player's place in the world and the way to the tile in the
    // building's space, not turned by the building.
    std::vector<za::BuildingLiquidFound> found;
    for (const auto& ref : groups) {
        for (const auto& surface : surfaces) {
            if (surface.wmoId != ref.instanceId || surface.wmoGroup != ref.group) continue;
            const za::BuildingLiquid liquid{surface.liquidType,
                                            surface.width,
                                            surface.height,
                                            surface.wmoLocalCorner,
                                            surface.wmoLocalHeights,
                                            surface.wmoTileFlags};
            za::searchBuildingLiquid(liquid, glm::vec3(surface.wmoWorldToLocal * glm::vec4(at, 1.0f)), found);
        }
    }
    for (const auto& f : found) cells.push_back({f.liquidType, at + f.offset});

    // Then the ground's, where it is asked for: every cell whose middle is
    // within the radius.
    if (!ground) return cells;
    const float radiusSq = radius * radius;
    for (const auto& surface : surfaces) {
        if (surface.wmoId != 0) continue;
        const uint32_t liquidType = surface.clientLiquidType != 0 ? surface.clientLiquidType : surface.liquidType;
        const float z = (surface.minHeight + surface.maxHeight) * 0.5f;
        const float dz = z - at.z;
        if (dz * dz > radiusSq) continue;
        // The surface's box on the ground first: most are far off.
        const glm::vec3 corners[4] = {surface.origin, surface.origin + surface.stepX * float(surface.width),
                                      surface.origin + surface.stepY * float(surface.height),
                                      surface.origin + surface.stepX * float(surface.width) +
                                          surface.stepY * float(surface.height)};
        glm::vec2 lo(corners[0]), hi(corners[0]);
        for (const auto& c : corners) {
            lo = glm::min(lo, glm::vec2(c));
            hi = glm::max(hi, glm::vec2(c));
        }
        const glm::vec2 nearest = glm::clamp(glm::vec2(at), lo, hi) - glm::vec2(at);
        if (glm::dot(nearest, nearest) > radiusSq) continue;
        for (int iy = 0; iy < surface.height; ++iy) {
            for (int ix = 0; ix < surface.width; ++ix) {
                if (!waterCellRendered(surface.mask, surface.wmoId, surface.width, surface.xOffset,
                                       surface.yOffset, ix, iy)) {
                    continue;
                }
                const glm::vec2 c = surfaceCellCentre(surface.origin, surface.stepX, surface.stepY, ix, iy);
                const glm::vec3 p(c.x, c.y, z);
                const glm::vec3 d = p - at;
                if (glm::dot(d, d) <= radiusSq) cells.push_back({liquidType, p});
            }
        }
    }
    return cells;
}

std::optional<liquid_place::Liquid> WaterRenderer::buildingLiquidAt(uint32_t instanceId, uint32_t group,
                                                                    const glm::vec3& world) const {
    for (const auto& surface : surfaces) {
        if (surface.wmoId != instanceId || surface.wmoGroup != group || surface.wmoLocalHeights.empty()) continue;
        const glm::vec3 local(surface.wmoWorldToLocal * glm::vec4(world, 1.0f));
        const auto level = collision::buildingLiquidLevel(local, surface.wmoLocalCorner, surface.width,
                                                          surface.height, surface.wmoLocalHeights,
                                                          surface.wmoTileFlags);
        if (!level) continue;
        // Back to the world.
        const glm::vec3 top(glm::inverse(surface.wmoWorldToLocal) * glm::vec4(local.x, local.y, *level, 1.0f));
        // A building's liquidType is its row already (wmoGroupLiquidType).
        return liquid_place::Liquid{top.z, surface.liquidType, true};
    }
    return std::nullopt;
}

std::optional<liquid_place::Liquid> WaterRenderer::groundLiquidAt(const glm::vec3& world,
                                                                  const std::optional<float>& groundZ) const {
    for (const auto& surface : surfaces) {
        if (surface.wmoId != 0) continue;
        const auto grid = wateredGridPosition(surface, world.x, world.y);
        if (!grid) continue;
        const auto level = sampleGridHeight(surface.heights, surface.width, surface.height, grid->x, grid->y);
        if (!level) continue;
        if (!collision::groundLiquidHolds(world.z, *level, groundZ)) continue;
        // The LiquidType row (getWaterTypeAt).
        const uint32_t row = surface.clientLiquidType != 0 ? surface.clientLiquidType : surface.liquidType;
        return liquid_place::Liquid{*level, row, false};
    }
    return std::nullopt;
}

void WaterRenderer::gatherLiquidFacets(const glm::vec3& boxMin, const glm::vec3& boxMax,
                                       std::vector<collision::Facet>& out) const {
    for (const auto& surface : surfaces) {
        if (surface.heights.empty() || surface.width == 0 || surface.height == 0) continue;
        if (surface.maxHeight < boxMin.z - 1.0f || surface.minHeight > boxMax.z + 1.0f) continue;
        const glm::vec2 spanX(surface.stepX * static_cast<float>(surface.width));
        const glm::vec2 spanY(surface.stepY * static_cast<float>(surface.height));
        const glm::vec2 lo = glm::vec2(surface.origin) + glm::min(spanX, glm::vec2(0.0f)) + glm::min(spanY, glm::vec2(0.0f));
        const glm::vec2 hi = glm::vec2(surface.origin) + glm::max(spanX, glm::vec2(0.0f)) + glm::max(spanY, glm::vec2(0.0f));
        if (hi.x < boxMin.x || lo.x > boxMax.x || hi.y < boxMin.y || lo.y > boxMax.y) continue;
        const int gw = static_cast<int>(surface.width) + 1;
        for (int iy = 0; iy < static_cast<int>(surface.height); ++iy) {
            for (int ix = 0; ix < static_cast<int>(surface.width); ++ix) {
                if (!waterCellRendered(surface.mask, surface.wmoId, surface.width, surface.xOffset,
                                       surface.yOffset, ix, iy)) {
                    continue;
                }
                const auto corner = [&](int cx, int cy) {
                    const size_t i = static_cast<size_t>(cy * gw + cx);
                    glm::vec3 p = surface.origin + surface.stepX * static_cast<float>(cx) +
                                  surface.stepY * static_cast<float>(cy);
                    p.z = i < surface.heights.size() ? surface.heights[i] : surface.origin.z;
                    return p;
                };
                const glm::vec3 a = corner(ix, iy), b = corner(ix + 1, iy), c = corner(ix + 1, iy + 1),
                                d = corner(ix, iy + 1);
                for (const auto& t : {std::array<glm::vec3, 3>{a, b, c}, std::array<glm::vec3, 3>{a, c, d}}) {
                    if (collision::outsideBox(t[0], t[1], t[2], boxMin, boxMax)) continue;
                    glm::vec3 n = collision::windingNormal(t[0], t[1], t[2]);
                    if (n.z < 0.0f) {
                        out.push_back(collision::makeFacet(-n, t[0], t[2], t[1]));
                    } else {
                        out.push_back(collision::makeFacet(n, t[0], t[1], t[2]));
                    }
                }
            }
        }
    }
}

glm::vec4 WaterRenderer::getLiquidColor(uint16_t liquidType) const {
    uint8_t basicType = (liquidType == 0) ? 0 : ((liquidType - 1) % 4);
    switch (basicType) {
        case 0:  return glm::vec4(0.10f, 0.28f, 0.55f, 1.0f); // inland: richer blue
        case 1:  return glm::vec4(0.04f, 0.16f, 0.38f, 1.0f); // ocean: deep blue
        case 2:  return glm::vec4(0.9f, 0.3f, 0.05f, 1.0f);   // magma
        case 3:  return glm::vec4(0.2f, 0.6f, 0.1f, 1.0f);    // slime
        default: return glm::vec4(0.10f, 0.28f, 0.55f, 1.0f);
    }
}

float WaterRenderer::getLiquidAlpha(uint16_t liquidType) const {
    uint8_t basicType = (liquidType == 0) ? 0 : ((liquidType - 1) % 4);
    switch (basicType) {
        case 1:  return 0.72f;  // ocean
        case 2:  return 0.75f;  // magma
        case 3:  return 0.65f;  // slime
        default: return 0.48f;  // inland water
    }
}

// ==============================================================
// The frame block
// ==============================================================

void WaterRenderer::createFrameUBO() {
    if (!vkCtx) return;
    VmaAllocator allocator = vkCtx->getAllocator();
    VkBufferCreateInfo bufCI{};
    bufCI.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufCI.size = kFrameUBOStride * SCENE_HISTORY_FRAMES;
    bufCI.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;

    VmaAllocationCreateInfo uboAllocCI{};
    uboAllocCI.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    uboAllocCI.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;

    VmaAllocationInfo mapInfo{};
    if (createVmaBuffer(allocator, &bufCI, &uboAllocCI, &frameUBOBuffer_, &frameUBOAlloc_, &mapInfo) !=
        VK_SUCCESS) {
        LOG_ERROR("WaterRenderer: failed to create the frame UBO");
        return;
    }
    frameUBOMapped_ = mapInfo.pMappedData;
    const WaterFrameUBOData initData{};
    if (frameUBOMapped_) {
        for (uint32_t f = 0; f < SCENE_HISTORY_FRAMES; ++f) {
            std::memcpy(static_cast<char*>(frameUBOMapped_) + f * kFrameUBOStride, &initData, sizeof(initData));
        }
    }
}

void WaterRenderer::destroyFrameUBO() {
    if (!vkCtx) return;
    if (frameUBOBuffer_) {
        AllocatedBuffer ab{};
        ab.buffer = frameUBOBuffer_;
        ab.allocation = frameUBOAlloc_;
        destroyBuffer(vkCtx->getAllocator(), ab);
        frameUBOBuffer_ = VK_NULL_HANDLE;
        frameUBOMapped_ = nullptr;
    }
}

// Into the slot of the frame being recorded: a block the GPU is still drawing
// the last frame with is not rewritten under it.
void WaterRenderer::uploadFrameUBO() {
    if (!frameUBOMapped_ || !vkCtx) return;
    const uint32_t slot = vkCtx->getCurrentFrame() % SCENE_HISTORY_FRAMES;
    std::memcpy(static_cast<char*>(frameUBOMapped_) + slot * kFrameUBOStride,
                &frameUBO_, sizeof(frameUBO_));
}

// The painted rooms' water near the camera, as boxes, and the lamps that
// reach it. Out to where the traced lights are gathered at the most.
void WaterRenderer::setRoomLamps(const std::vector<rt_lights::PointLight>& lights, const glm::vec3& eye, float wrap,
                                 bool realistic) {
    constexpr float kNear = 400.0f;
    static thread_local std::vector<rt_room_water::Box> boxes;
    boxes.clear();
    for (const auto& surface : surfaces) {
        if (surface.wmoId == 0 || !surface.wmoInterior || !surface.wmoPainted) continue;
        const glm::vec3 a = surface.origin;
        const glm::vec3 b = surface.origin + surface.stepX * static_cast<float>(surface.width);
        const glm::vec3 c = surface.origin + surface.stepY * static_cast<float>(surface.height);
        const glm::vec3 d = b + (c - a);
        rt_room_water::Box box;
        box.lo = glm::min(glm::min(a, b), glm::min(c, d));
        box.hi = glm::max(glm::max(a, b), glm::max(c, d));
        box.lo.z = std::min(box.lo.z, surface.minHeight);
        box.hi.z = std::max(box.hi.z, surface.maxHeight);
        if (rt_room_water::distanceTo(box, eye) > kNear) continue;
        boxes.push_back(box);
    }
    const rt_room_water::Chosen chosen = rt_room_water::choose(lights, boxes, realistic);
    frameUBO_.roomLampInfo = glm::vec4(static_cast<float>(chosen.count), wrap, realistic ? 1.0f : 0.0f, 0.0f);
    for (int i = 0; i < chosen.count; ++i) {
        const rt_room_water::Lamp& l = chosen.lamps[static_cast<size_t>(i)];
        frameUBO_.roomLampAt[i] = glm::vec4(l.position, l.end);
        frameUBO_.roomLampColour[i] = glm::vec4(l.color, l.start);
    }
}

// Disturbance trail. Points are dropped along the path rather than parented to
// the character, so the froth stays where the water was churned and the
// character runs out of it - froth pinned under the feet reads as a decal.
void WaterRenderer::setWaterLamps(const std::vector<rt_lights::PointLight>& lights, const glm::vec3& from) {
    std::vector<const rt_lights::PointLight*> nearest;
    nearest.reserve(lights.size());
    for (const auto& l : lights) nearest.push_back(&l);
    const size_t n = std::min(nearest.size(), kMaxWaterLamps);
    std::partial_sort(nearest.begin(), nearest.begin() + static_cast<std::ptrdiff_t>(n), nearest.end(),
                      [&](const rt_lights::PointLight* a, const rt_lights::PointLight* b) {
                          const glm::vec3 da = a->position - from;
                          const glm::vec3 db = b->position - from;
                          return glm::dot(da, da) < glm::dot(db, db);
                      });
    frameUBO_.swimWaveInfo.y = static_cast<float>(n);
    for (size_t i = 0; i < n; ++i) {
        const rt_lights::PointLight& l = *nearest[i];
        frameUBO_.waterLampAt[i] = glm::vec4(l.position, l.attenuationEnd);
        frameUBO_.waterLampColour[i] = glm::vec4(glm::vec3(l.color), l.attenuationStart);
    }
}

// One trail's points for this frame: laid by distance travelled.
void WaterRenderer::emitWake(WakeEmitter& emitter, const glm::vec2& pos, const glm::vec2& travelDir,
                             float intensity, bool wading, uint64_t key, size_t share) {
    const bool unit = key != 0;
    if (intensity > 0.0f) {
        // Emit by distance travelled, not by time: standing still in the
        // shallows should settle rather than pile froth up in one spot.
        // Close enough together that the patches overlap into a continuous
        // trail. Spaced out, each one reads as its own blob.
        float spacing = wading ? 0.40f : 0.60f;
        // With the physics waves each point is an impulse whose rings live
        // for seconds (water_tessellation::kWakeRingLife): laid as closely,
        // a run kept five times the points, each summed at every pixel and
        // every tessellated vertex near it. Their rings are long enough (a
        // runner's Kelvin wave some 2 pi U^2 / g, yards) for half again the
        // spacing.
        if (rtFrame_.physicsWaves) spacing *= 1.5f;
        // Another unit with a share smaller than its natural trail (wading,
        // 1.5 s of points every 0.4 yd; swimming, a pair for 1.9 s every
        // 0.6 yd; at 7 yd/s, as a creature following runs) lays its points
        // farther apart, so its share holds a trail of the same length.
        if (unit && share > 0) {
            // Its points stay as long as their rings settle (updateWake).
            const float kept = rtFrame_.physicsWaves ? water_tess::kWakeRingLife : water_tess::kWakeClassicLife;
            const float natural = wading ? kept * 7.0f / 0.40f : 2.0f * kept * 7.0f / 0.60f;
            spacing *= std::max(1.0f, natural / static_cast<float>(share));
        }
        bool emit = !emitter.has;
        if (!emit) {
            const glm::vec2 delta = pos - emitter.last;
            emit = glm::dot(delta, delta) >= spacing * spacing;
        }

        if (emit) {
            emitter.has = true;
            emitter.last = pos;

            glm::vec2 fwd = travelDir;
            const float fwdLenSq = glm::dot(fwd, fwd);
            fwd = (fwdLenSq > 1e-6f) ? fwd * glm::inversesqrt(fwdLenSq) : glm::vec2(0.0f, 1.0f);
            const glm::vec2 side(-fwd.y, fwd.x);

            auto push = [&](const glm::vec2& at, const glm::vec2& drift,
                            float life, float strength) {
                if (unit) {
                    // Another unit's: at its share its own oldest gives way;
                    // otherwise only while the units' part has room.
                    size_t mine = 0, units = 0;
                    auto oldest = wakePoints_.end();
                    for (auto it = wakePoints_.begin(); it != wakePoints_.end(); ++it) {
                        if (it->key == key && mine++ == 0) oldest = it;
                        units += it->key != 0 ? 1u : 0u;
                    }
                    if (mine >= share) {
                        if (oldest == wakePoints_.end()) {
                            ++wakeLosses_.dropped;
                            return;
                        }
                        wakePoints_.erase(oldest);
                        ++wakeLosses_.shortened;
                    } else if (units >= static_cast<size_t>(kMaxWakePoints - kOwnWakePoints) ||
                               static_cast<int>(wakePoints_.size()) >= kMaxWakePoints) {
                        ++wakeLosses_.dropped;
                        return;
                    }
                } else if (static_cast<int>(wakePoints_.size()) >= kMaxWakePoints) {
                    // The character's in place of a unit's oldest, or with
                    // none its own oldest.
                    auto unitPoint = std::find_if(wakePoints_.begin(), wakePoints_.end(),
                                                  [](const WakePoint& p) { return p.key != 0; });
                    wakePoints_.erase(unitPoint != wakePoints_.end() ? unitPoint : wakePoints_.begin());
                }
                WakePoint wp;
                wp.pos = at;
                wp.drift = drift;
                wp.life = life;
                wp.strength = strength;
                wp.key = key;
                wakePoints_.push_back(wp);
            };

            if (wading) {
                // Legs punching through the surface: one churned patch per
                // stride, thrown slightly forward of where the foot lands.
                push(pos + fwd * 0.25f, side * 0.30f, 1.5f, intensity);
            } else {
                // Swimming: a pair off the shoulders, each drifting outward and
                // back. The arms open with age because the emissions keep
                // separating after the swimmer has moved on, so the trail is a V
                // even though every point is laid down on the same line.
                const float spread = 0.50f;
                const float lateral = 1.15f;
                const float life = 1.9f;
                push(pos + side * spread - fwd * 0.2f,
                     side * lateral - fwd * 0.30f, life, intensity * 0.8f);
                push(pos - side * spread - fwd * 0.2f,
                     -side * lateral - fwd * 0.30f, life, intensity * 0.8f);
            }
        }
    } else {
        emitter.has = false;
    }

}

void WaterRenderer::updateWake(float deltaTime, const glm::vec2& pos,
                               const glm::vec2& travelDir, float intensity, bool wading) {
    // Age the existing trail. Drift is what spreads a swimmer's two emission
    // lines apart with distance behind, which is the V.
    for (auto& p : wakePoints_) {
        p.age += deltaTime;
        p.pos += p.drift * deltaTime;
        // Barely any drag. A wake's arms are straight because the separation
        // keeps growing with distance behind; damping the drift collapsed the
        // two arms back onto each other and the V read as a single line.
        p.drift *= std::max(0.0f, 1.0f - 0.25f * deltaTime);
    }
    // A point stays while its rings settle (water_tessellation's
    // kWakeRingLife with the physics waves, kWakeClassicLife without); its
    // froth is gone sooner (kWakeFrothLife).
    const float ringLife = rtFrame_.physicsWaves ? water_tess::kWakeRingLife : water_tess::kWakeClassicLife;
    wakePoints_.erase(std::remove_if(wakePoints_.begin(), wakePoints_.end(),
                                     [&](const WakePoint& p) { return p.age >= std::max(p.life, ringLife); }),
                      wakePoints_.end());

    emitWake(ownWake_, pos, travelDir, intensity, wading, 0, 0);
    // The other units in the water (unitWake), each by its own trail; one
    // not fed for five seconds is forgotten.
    wakeClock_ += deltaTime;
    for (const WakeSource& u : pendingUnitWakes_) {
        WakeEmitter& e = unitWakes_[u.key];
        e.seen = wakeClock_;
        emitWake(e, u.pos, u.travelDir, u.intensity, u.wading, u.key, u.share);
    }
    pendingUnitWakes_.clear();
    std::erase_if(unitWakes_, [&](const auto& entry) { return wakeClock_ - entry.second.seen > 5.0f; });

    // Pack for the shader grouped by who laid them, each group with the
    // circle its froth reaches, so a pixel looks only at the points of the
    // trails near it (water_share::groupByOwner).
    std::stable_sort(wakePoints_.begin(), wakePoints_.end(),
                     [](const WakePoint& a, const WakePoint& b) { return a.key < b.key; });
    const int count = std::min(static_cast<int>(wakePoints_.size()), kMaxWakePoints);
    for (int i = 0; i < count; ++i) {
        const WakePoint& p = wakePoints_[i];
        // The age in seconds, which the rings (water_interaction.glsli's
        // ring fades) and the froth (water.frag's WAKE_FROTH_LIFE) are timed
        // by.
        frameUBO_.wakePoints[i] = glm::vec4(p.pos.x, p.pos.y, p.age, p.strength);
    }
    // Must cover a point's own spread, or froth is clipped mid-patch. The
    // physics waves' rings carry further: in a trail point's first five
    // seconds its strongest rings go some 6 yards out; what has gone further
    // by the end of its kWakeRingLife has settled to a few thousandths of a
    // yard (wakeRingFade).
    constexpr float kMaxPatchRadius = 1.45f;
    constexpr float kPhysicsPatchRadius = 8.0f;
    const auto groups = water_share::groupByOwner(
        static_cast<size_t>(count), kMaxWaterGroups, rtFrame_.physicsWaves ? kPhysicsPatchRadius : kMaxPatchRadius,
        [&](size_t i) { return wakePoints_[i].key; }, [&](size_t i) { return wakePoints_[i].pos; });
    for (size_t g = 0; g < groups.size(); ++g) {
        frameUBO_.wakeGroups[g] = glm::vec4(groups[g].x, groups[g].y, groups[g].radius,
                                            static_cast<float>(groups[g].first));
    }
    frameUBO_.wakeBounds.x = static_cast<float>(groups.size());
    frameUBO_.wakeBounds.w = static_cast<float>(count);
    frameUBO_.wakeBounds.z = interactiveWater_ ? 1.0f : 0.0f;
    // Uploaded when the frame is recorded, not here: this runs before the frame
    // has waited for its slot, and the slot it would name is still being read
    // by the frame the GPU is drawing.
    
}

// A stroke's ring is kept as long as it takes to settle away.
static_assert(swim_wave::kLife == water_tess::kSwimRingLife);

void WaterRenderer::setSwimWaves(const std::vector<swim_wave::Wave>& waves) {
    // By owner, the character's first, each owner's oldest first.
    std::vector<const swim_wave::Wave*> sorted;
    sorted.reserve(waves.size());
    for (const auto& w : waves) sorted.push_back(&w);
    std::stable_sort(sorted.begin(), sorted.end(),
                     [](const swim_wave::Wave* a, const swim_wave::Wave* b) { return a->owner < b->owner; });
    const size_t n = std::min(sorted.size(), swim_wave::kMaxWaves);
    frameUBO_.swimWaveInfo.x = static_cast<float>(n);
    // The swimmers' rings and the trails' wakes as the physics waves' deep
    // water has them (water.frag impulseRingTilt), with physics waves on.
    frameUBO_.swimWaveInfo.z = rtFrame_.physicsWaves ? 1.0f : 0.0f;
    for (size_t i = 0; i < n; ++i) {
        frameUBO_.swimWaves[i] = glm::vec4(sorted[i]->position, sorted[i]->age, sorted[i]->strength);
    }
    // A ring's crest has gone out at most 0.15 + 1.6 * 1.7 yards when it
    // ends, and is (0.28 + 1.6 * 0.25) wide either side; three widths more
    // and it is gone (water.frag.glsl).
    constexpr float kRingReach = 0.15f + swim_wave::kLife * 1.7f + 3.0f * (0.28f + swim_wave::kLife * 0.25f);
    const auto groups = water_share::groupByOwner(
        n, kMaxWaterGroups, kRingReach, [&](size_t i) { return sorted[i]->owner; },
        [&](size_t i) { return sorted[i]->position; });
    for (size_t g = 0; g < groups.size(); ++g) {
        frameUBO_.swimWaveGroups[g] = glm::vec4(groups[g].x, groups[g].y, groups[g].radius,
                                                static_cast<float>(groups[g].first));
    }
    frameUBO_.wakeBounds.y = static_cast<float>(groups.size());
}

// ==============================================================
// Separate 1x water pass (used when MSAA is active)
// ==============================================================

bool WaterRenderer::createWater1xPass(VkFormat colorFormat, VkFormat depthFormat) {
    if (!vkCtx) return false;
    VkDevice device = vkCtx->getDevice();

    VkAttachmentDescription attachments[2]{};
    // Color: load existing resolved content, store after water draw
    attachments[0].format = colorFormat;
    attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[0].initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    attachments[0].finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    // Depth: load resolved depth for depth testing
    attachments[1].format = depthFormat;
    attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachments[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    VkAttachmentReference colorRef{.attachment = 0, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depthRef{.attachment = 1, .layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;
    subpass.pDepthStencilAttachment = &depthRef;

    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;

    VkRenderPassCreateInfo rpCI{};
    rpCI.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpCI.attachmentCount = 2;
    rpCI.pAttachments = attachments;
    rpCI.subpassCount = 1;
    rpCI.pSubpasses = &subpass;
    rpCI.dependencyCount = 1;
    rpCI.pDependencies = &dep;

    if (vkCreateRenderPass(device, &rpCI, nullptr, &water1xRenderPass) != VK_SUCCESS) {
        LOG_ERROR("WaterRenderer: failed to create 1x water render pass");
        return false;
    }

    if (clientPipelineLayout_) {
        buildClientPipelines(water1xRenderPass, VK_SAMPLE_COUNT_1_BIT,
                             clientWater1xPipeline_, clientMagma1xPipeline_, clientProc1xPipeline_);
    }

    LOG_INFO("WaterRenderer: created 1x water pass");
    return true;
}

void WaterRenderer::createWater1xFramebuffers(const std::vector<VkImageView>& swapViews,
                                               VkImageView depthView, VkExtent2D extent) {
    if (!vkCtx || !water1xRenderPass || !depthView) return;
    VkDevice device = vkCtx->getDevice();

    // Destroy old framebuffers
    for (auto fb : water1xFramebuffers) {
        if (fb) vkDestroyFramebuffer(device, fb, nullptr);
    }
    water1xFramebuffers.clear();

    water1xFramebuffers.resize(swapViews.size());
    for (size_t i = 0; i < swapViews.size(); i++) {
        VkImageView views[2] = { swapViews[i], depthView };
        VkFramebufferCreateInfo fbCI{};
        fbCI.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbCI.renderPass = water1xRenderPass;
        fbCI.attachmentCount = 2;
        fbCI.pAttachments = views;
        fbCI.width = extent.width;
        fbCI.height = extent.height;
        fbCI.layers = 1;
        if (vkCreateFramebuffer(device, &fbCI, nullptr, &water1xFramebuffers[i]) != VK_SUCCESS) {
            LOG_ERROR("WaterRenderer: failed to create 1x framebuffer ", i);
        }
    }
}

void WaterRenderer::destroyWater1xResources() {
    if (!vkCtx) return;
    VkDevice device = vkCtx->getDevice();
    for (auto fb : water1xFramebuffers) {
        if (fb) vkDestroyFramebuffer(device, fb, nullptr);
    }
    water1xFramebuffers.clear();
    finishRtBuilds();
    rtDrawn_ = VK_NULL_HANDLE;
    destroy(device, clientWater1xPipeline_);
    destroy(device, clientMagma1xPipeline_);
    destroy(device, clientProc1xPipeline_);
    if (water1xRenderPass) { vkDestroyRenderPass(device, water1xRenderPass, nullptr); water1xRenderPass = VK_NULL_HANDLE; }
}

// ==============================================================
// The client's own liquid (client_liquid.hpp)
// ==============================================================

namespace {

/// The client's liquid vertex: position, surface coordinate, depth coordinate
/// and colour.
struct ClientLiquidVertex {
    glm::vec3 pos;
    glm::vec2 surfaceUV;
    glm::vec2 depthUV;
    uint8_t color[4];
};
static_assert(sizeof(ClientLiquidVertex) == 32, "liquid.vert.glsl reads a 32-byte vertex");

struct ClientLiquidPush {
    glm::vec4 animMatrix;  // the surface coordinate's 2x2, column by column
    glm::vec4 params;      // depth v scale, light, kind, depth source
    glm::vec4 scroll;      // the surface coordinate's translation
    glm::vec4 specular;    // c36: colour, and the exponent in w (0 for no highlight)
};

/// psLiquidWater's specular exponent, c36.w.
constexpr float kLiquidSpecularPower = 6.0f;

constexpr uint32_t kClientTexSets = 2048;

/// Where a liquid's depth stage reads from, as liquid.frag.glsl numbers them.
float depthSourceOf(client_liquid::ProceduralTex p) {
    switch (p) {
        case client_liquid::ProceduralTex::River: return 0.0f;
        case client_liquid::ProceduralTex::Ocean: return 1.0f;
        case client_liquid::ProceduralTex::WmoWater: return 2.0f;
        case client_liquid::ProceduralTex::Unknown: return 3.0f;
        default: return 4.0f;
    }
}

/// A row for a liquid type this data has none for: the basic type's look as
/// 3.3.5a's own rows give it, so data from before LiquidType carried textures
/// still draws. Inferred: the numbers are not from the exe.
client_liquid::LiquidTypeRecord fallbackLiquidRecord(uint32_t type) {
    client_liquid::LiquidTypeRecord r;
    r.id = type;
    const uint32_t basic = type == 0 ? 0 : (type - 1) % 4;
    r.floats[0] = 1.0f;   // surface scale
    r.floats[2] = 1.0f;   // depth v scale
    r.ints[0] = 0;        // depth table
    r.ints[1] = 1000;     // animation period, ms
    switch (basic) {
        case 1:
            r.materialId = 1;
            r.textures[0] = "XTextures\\ocean\\ocean_h.%d.blp";
            r.textures[1] = "proceduralOceanDepthTex";
            break;
        case 2:
            r.materialId = 2;
            r.textures[0] = "XTextures\\lava\\lava.%d.blp";
            r.floats[0] = 0.0f;
            break;
        case 3:
            r.materialId = 2;
            r.textures[0] = "XTextures\\slime\\slime.%d.blp";
            r.floats[0] = 0.0f;
            break;
        default:
            r.materialId = 1;
            r.textures[0] = "XTextures\\river\\lake_a.%d.blp";
            r.textures[1] = "proceduralRiverDepthTex";
            break;
    }
    return r;
}

}  // namespace

void WaterRenderer::loadClientLiquids(pipeline::AssetManager* assetManager) {
    assetManager_ = assetManager;
    if (!assetManager) return;
    const auto* layouts = pipeline::getActiveDBCLayout();
    const auto* lt = layouts ? layouts->getLayout("LiquidType") : nullptr;
    if (lt && lt->tryField("MaterialID") != 0xFFFFFFFFu) {
        auto data = assetManager->readFile("DBFilesClient\\LiquidType.dbc");
        pipeline::DBCFile dbc;
        if (!data.empty() && dbc.load(data)) {
            const uint32_t fields = dbc.getFieldCount();
            const uint32_t idCol = lt->tryField("ID");
            const uint32_t flagsCol = lt->tryField("Flags");
            const uint32_t typeCol = lt->tryField("Type");
            const uint32_t matCol = lt->tryField("MaterialID");
            const uint32_t texCol = lt->tryField("Texture");
            const uint32_t floatCol = lt->tryField("Float");
            const uint32_t intCol = lt->tryField("Int");
            if (idCol < fields && matCol < fields && texCol + 6 <= fields &&
                floatCol + 18 <= fields && intCol + 4 <= fields) {
                for (uint32_t i = 0; i < dbc.getRecordCount(); ++i) {
                    client_liquid::LiquidTypeRecord r;
                    r.id = dbc.getUInt32(i, idCol);
                    if (flagsCol < fields) r.flags = dbc.getUInt32(i, flagsCol);
                    if (typeCol < fields) r.type = dbc.getUInt32(i, typeCol);
                    r.materialId = dbc.getUInt32(i, matCol);
                    for (int t = 0; t < 6; ++t) r.textures[t] = dbc.getString(i, texCol + t);
                    for (int f = 0; f < 18; ++f) r.floats[f] = dbc.getFloat(i, floatCol + f);
                    for (int n = 0; n < 4; ++n) r.ints[n] = dbc.getUInt32(i, intCol + n);
                    clientTypeRecords_[r.id] = std::move(r);
                }
            }
        }
    }
    const auto* lm = layouts ? layouts->getLayout("LiquidMaterial") : nullptr;
    if (lm) {
        auto data = assetManager->readFile("DBFilesClient\\LiquidMaterial.dbc");
        pipeline::DBCFile dbc;
        if (!data.empty() && dbc.load(data)) {
            const uint32_t fields = dbc.getFieldCount();
            const uint32_t idCol = lm->tryField("ID");
            const uint32_t lvfCol = lm->tryField("LVF");
            const uint32_t flagsCol = lm->tryField("Flags");
            if (idCol < fields && lvfCol < fields) {
                for (uint32_t i = 0; i < dbc.getRecordCount(); ++i) {
                    client_liquid::LiquidMaterialRecord m;
                    m.id = dbc.getUInt32(i, idCol);
                    m.lvf = static_cast<int32_t>(dbc.getUInt32(i, lvfCol));
                    if (flagsCol < fields) m.flags = dbc.getUInt32(i, flagsCol);
                    clientMaterials_[m.id] = m;
                }
            }
        }
    }
    LOG_INFO("Water: client liquids - ", clientTypeRecords_.size(), " LiquidType rows, ",
             clientMaterials_.size(), " LiquidMaterial rows");
}

uint16_t WaterRenderer::lookOfRow(uint32_t row) const {
    auto it = clientTypeRecords_.find(row);
    // A row the table lacks is drawn as water.
    if (it == clientTypeRecords_.end() && !clientTypeRecords_.empty()) it = clientTypeRecords_.find(1);
    return client_liquid::lookOfRow(row, it != clientTypeRecords_.end() ? &it->second : nullptr);
}

WaterRenderer::ClientLiquid* WaterRenderer::clientLiquidFor(uint32_t liquidType) {
    auto it = clientLiquids_.find(liquidType);
    if (it != clientLiquids_.end()) return &it->second;
    ClientLiquid liquid;
    // An unknown type is drawn as water, as both banks default it.
    if (auto rec = clientTypeRecords_.find(liquidType); rec != clientTypeRecords_.end()) {
        liquid.record = rec->second;
    } else if (auto water = clientTypeRecords_.find(1); water != clientTypeRecords_.end() &&
               !clientTypeRecords_.empty()) {
        liquid.record = water->second;
    } else {
        liquid.record = fallbackLiquidRecord(liquidType);
    }
    liquid.kind = client_liquid::materialKind(liquid.record.materialId);
    if (auto m = clientMaterials_.find(liquid.record.materialId); m != clientMaterials_.end()) {
        liquid.lvf = m->second.lvf;
    } else {
        // 3.3.5a's LiquidMaterial: water carries depth, magma coordinates.
        liquid.lvf = liquid.kind == client_liquid::MaterialKind::Magma ? 1 : 0;
    }
    return &clientLiquids_.emplace(liquidType, std::move(liquid)).first->second;
}

namespace {

// A "%d" name is frames 1 to 30; any other is one texture.
std::vector<std::string> liquidSlotPaths(const std::string& name) {
    std::vector<std::string> paths;
    if (client_liquid::isFrameSequence(name)) {
        for (int n = 1; n <= client_liquid::kMaxAnimFrames; ++n)
            paths.push_back(client_liquid::frameName(name, n));
    } else {
        paths.push_back(name);
    }
    return paths;
}

}  // namespace

void WaterRenderer::loadClientSlot(ClientTexSlot& slot, const std::string& name) {
    slot.loaded = true;
    if (name.empty() || !vkCtx || !assetManager_ || !clientTexPool_) return;
    slot.procedural = client_liquid::proceduralTexFor(name);
    if (slot.procedural != client_liquid::ProceduralTex::None) return;

    // Already read on a worker since the surface was set up (T648): finish
    // it - waiting for the read if it is still going - rather than read it
    // all again here.
    if (auto pending = slotDecodes_.find(&slot); pending != slotDecodes_.end()) {
        SlotDecode& d = pending->second;
        if (!d.taken) {
            d.ready = d.images.get();
            d.taken = true;
        }
        for (; d.next < d.ready.size(); ++d.next) {
            if (!uploadClientFrame(slot, d.ready[d.next])) break;
        }
        slotDecodes_.erase(pending);
        if (slot.frames.empty()) LOG_WARNING("Water: no texture for liquid slot '", name, "'");
        return;
    }

    for (const auto& path : liquidSlotPaths(name)) {
        pipeline::BLPImage blp = assetManager_->loadTexture(path, true);
        if (!uploadClientFrame(slot, blp)) break;
    }
    if (slot.frames.empty()) LOG_WARNING("Water: no texture for liquid slot '", name, "'");
}

bool WaterRenderer::uploadClientFrame(ClientTexSlot& slot, const pipeline::BLPImage& blp) {
    if (!blp.isValid()) return true;
    VkDevice device = vkCtx->getDevice();
    auto tex = std::make_unique<VkTexture>();
    if (!tex->uploadBLP(*vkCtx, blp)) return true;
    // Filtered and wrapped, as the client creates a file's texture.
    tex->createSampler(device, VK_FILTER_LINEAR, VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT);
    if (!tex->isValid()) return true;
    VkDescriptorSetAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = clientTexPool_;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &clientTexSetLayout_;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(device, &ai, &set) != VK_SUCCESS) return false;
    VkDescriptorImageInfo img = tex->descriptorInfo();
    VkWriteDescriptorSet w{};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = set;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &img;
    vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
    slot.frames.push_back(std::move(tex));
    slot.sets.push_back(set);
    return true;
}

void WaterRenderer::prefetchClientSlot(ClientTexSlot& slot, const std::string& name) {
    if (slot.loaded || name.empty() || !assetManager_ || !clientTexPool_) return;
    if (client_liquid::proceduralTexFor(name) != client_liquid::ProceduralTex::None) return;
    if (slotDecodes_.count(&slot)) return;
    SlotDecode d;
    // AssetManager::loadTexture is the tile workers' call too (thread safe).
    d.images = std::async(std::launch::async, [am = assetManager_, paths = liquidSlotPaths(name)] {
        std::vector<pipeline::BLPImage> images;
        images.reserve(paths.size());
        for (const auto& path : paths) images.push_back(am->loadTexture(path, true));
        return images;
    });
    slotDecodes_.emplace(&slot, std::move(d));
}

void WaterRenderer::prefetchClientLiquid(const WaterSurface& surface) {
    if (!vkCtx || !clientTexPool_ || surface.indexCount == 0) return;
    ClientLiquid* liquid = clientLiquidFor(surface.clientLiquidType);
    if (!liquid) return;
    const auto& rec = liquid->record;
    if (liquid->kind == client_liquid::MaterialKind::Magma) {
        prefetchClientSlot(liquid->slots[client_liquid::kMagmaSlot], rec.textures[client_liquid::kMagmaSlot]);
        return;
    }
    // Procedural water's units load through loadProcCubeSlot at the first
    // draw, as before.
    if (liquid->kind != client_liquid::MaterialKind::Water) return;
    const auto& st = client_liquid::kWaterStages;
    // Only what this mode draws, so no texture is made that today's first
    // draw would not make: with the traced water, renderClient leaves water
    // and ocean to it and only a building's interior water reads the
    // animated slot (interiorLiquidAverage). Before the first frame the mode
    // is not known yet - only what both modes draw.
    const bool drawnByClient = wave_surface::basicTypeOf(surface.look) >= 2 ||
                               (clientFrameSeen_ && !rtWaterDrawn());
    const bool interior = surface.wmoId != 0 && surface.wmoInterior;
    if (drawnByClient) prefetchClientSlot(liquid->slots[st.depthSlot], rec.textures[st.depthSlot]);
    if (drawnByClient || interior) prefetchClientSlot(liquid->slots[st.animSlot], rec.textures[st.animSlot]);
}

void WaterRenderer::pumpClientDecodes() {
    if (slotDecodes_.empty()) return;
    // A few frames a frame, in one upload batch (no wait per texture).
    constexpr size_t kFramesPerPump = 4;
    size_t budget = kFramesPerPump;
    bool batched = false;
    for (auto it = slotDecodes_.begin(); it != slotDecodes_.end() && budget > 0;) {
        SlotDecode& d = it->second;
        if (!d.taken) {
            if (d.images.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                ++it;
                continue;
            }
            d.ready = d.images.get();
            d.taken = true;
        }
        ClientTexSlot& slot = *it->first;
        bool ok = true;
        while (ok && budget > 0 && d.next < d.ready.size()) {
            if (!batched) {
                vkCtx->beginUploadBatch();
                batched = true;
            }
            ok = uploadClientFrame(slot, d.ready[d.next]);
            ++d.next;
            --budget;
        }
        if (!ok || d.next >= d.ready.size()) {
            slot.loaded = true;
            if (slot.frames.empty()) LOG_WARNING("Water: no texture for a prefetched liquid slot");
            it = slotDecodes_.erase(it);
        } else {
            ++it;
        }
    }
    if (batched) vkCtx->endUploadBatch();
}

bool WaterRenderer::initClientLiquid(VkDescriptorSetLayout perFrameLayout) {
    VkDevice device = vkCtx->getDevice();

    VkDescriptorSetLayoutBinding texBinding{};
    texBinding.binding = 0;
    texBinding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    texBinding.descriptorCount = 1;
    texBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    clientTexSetLayout_ = createDescriptorSetLayout(device, {texBinding});

    VkDescriptorSetLayoutBinding rampBinding{};
    rampBinding.binding = 0;
    rampBinding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    rampBinding.descriptorCount = 1;
    rampBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    clientRampSetLayout_ = createDescriptorSetLayout(device, {rampBinding});
    if (!clientTexSetLayout_ || !clientRampSetLayout_) return false;

    VkDescriptorPoolSize texPoolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kClientTexSets};
    VkDescriptorPoolCreateInfo pi{};
    pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pi.maxSets = kClientTexSets;
    pi.poolSizeCount = 1;
    pi.pPoolSizes = &texPoolSize;
    if (vkCreateDescriptorPool(device, &pi, nullptr, &clientTexPool_) != VK_SUCCESS) return false;

    VkDescriptorPoolSize rampPoolSize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2};
    pi.maxSets = 2;
    pi.pPoolSizes = &rampPoolSize;
    if (vkCreateDescriptorPool(device, &pi, nullptr, &clientRampPool_) != VK_SUCCESS) return false;

    VkPushConstantRange push{};
    push.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    push.size = sizeof(ClientLiquidPush);
    clientPipelineLayout_ = createPipelineLayout(
        device, {perFrameLayout, clientTexSetLayout_, clientTexSetLayout_, clientRampSetLayout_}, {push});
    if (!clientPipelineLayout_) return false;

    // The ramps, one slot per frame in flight.
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = kRampUBOSize * 2;
    bi.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo mi{};
    if (createVmaBuffer(vkCtx->getAllocator(), &bi, &aci, &clientRampUBO_, &clientRampAlloc_, &mi) != VK_SUCCESS)
        return false;
    clientRampMapped_ = mi.pMappedData;
    for (uint32_t f = 0; f < 2; ++f) {
        VkDescriptorSetAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorPool = clientRampPool_;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &clientRampSetLayout_;
        if (vkAllocateDescriptorSets(device, &ai, &clientRampSets_[f]) != VK_SUCCESS) return false;
        VkDescriptorBufferInfo buf{clientRampUBO_, kRampUBOSize * f, kRampUBOSize};
        VkWriteDescriptorSet w{};
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet = clientRampSets_[f];
        w.dstBinding = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        w.pBufferInfo = &buf;
        vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
    }
    for (uint32_t f = 0; f < 2; ++f) writeClientRamps(f);

    // The depth stage's set when the depth texture is procedural.
    clientWhiteTex_ = std::make_unique<VkTexture>();
    const uint8_t white[4] = {255, 255, 255, 255};
    if (!clientWhiteTex_->upload(*vkCtx, white, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, false)) return false;
    clientWhiteTex_->createSampler(device, VK_FILTER_LINEAR, VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT);
    {
        VkDescriptorSetAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorPool = clientTexPool_;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &clientTexSetLayout_;
        if (vkAllocateDescriptorSets(device, &ai, &clientWhiteSet_) != VK_SUCCESS) return false;
        VkDescriptorImageInfo img = clientWhiteTex_->descriptorInfo();
        VkWriteDescriptorSet w{};
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet = clientWhiteSet_;
        w.dstBinding = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &img;
        vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
    }

    if (!initProcWater(perFrameLayout)) LOG_WARNING("Water: procedural water unavailable");
    buildClientPipelines(vkCtx->getImGuiRenderPass(), vkCtx->getMsaaSamples(),
                         clientWaterPipeline_, clientMagmaPipeline_, clientProcPipeline_);
    return clientWaterPipeline_ != VK_NULL_HANDLE && clientMagmaPipeline_ != VK_NULL_HANDLE;
}

void WaterRenderer::buildClientPipelines(VkRenderPass pass, VkSampleCountFlagBits samples,
                                         VkPipeline& water, VkPipeline& magma, VkPipeline& proc) {
    VkDevice device = vkCtx->getDevice();
    destroy(device, water);
    destroy(device, magma);
    destroy(device, proc);
    if (!clientPipelineLayout_ || !pass) return;
    VkShaderModule vert, frag;
    if (!vert.loadFromFile(device, "assets/shaders/liquid.vert.spv") ||
        !frag.loadFromFile(device, "assets/shaders/liquid.frag.spv")) {
        LOG_ERROR("WaterRenderer: failed to load the liquid shaders");
        return;
    }
    VkVertexInputBindingDescription binding{};
    binding.binding = 0;
    binding.stride = sizeof(ClientLiquidVertex);
    binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    const std::vector<VkVertexInputAttributeDescription> attribs = {
        {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT,
         .offset = static_cast<uint32_t>(offsetof(ClientLiquidVertex, pos))},
        {.location = 1, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT,
         .offset = static_cast<uint32_t>(offsetof(ClientLiquidVertex, surfaceUV))},
        {.location = 2, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT,
         .offset = static_cast<uint32_t>(offsetof(ClientLiquidVertex, depthUV))},
        {.location = 3, .binding = 0, .format = VK_FORMAT_R8G8B8A8_UNORM,
         .offset = static_cast<uint32_t>(offsetof(ClientLiquidVertex, color))},
    };
    // Both draw both faces (render state 0x11, culling, set 0). Water blends by
    // its alpha (state 6 set to 2) and leaves depth alone; magma sets no blend
    // and is drawn solid.
    for (int kind = 0; kind < 2; ++kind) {
        const bool isWater = kind == 0;
        VkPipeline p = PipelineBuilder()
            .setShaders(vert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                        frag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
            .setVertexInput({binding}, attribs)
            .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
            .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
            .setDepthTest(true, !isWater, depth::kNearerOrEqual)
            .setColorBlendAttachment(isWater ? PipelineBuilder::blendAlpha() : PipelineBuilder::blendDisabled())
            .setMultisample(samples)
            .setLayout(clientPipelineLayout_)
            .setRenderPass(pass)
            .setDynamicStates(viewportAndScissorDynamic())
            .build(device, vkCtx->getPipelineCache());
        (isWater ? water : magma) = p;
    }
    vert.destroy();
    frag.destroy();

    // Procedural water: the water's states.
    if (!procPipelineLayout_) return;
    VkShaderModule pvert, pfrag;
    if (!pvert.loadFromFile(device, "assets/shaders/liquid_proc.vert.spv") ||
        !pfrag.loadFromFile(device, "assets/shaders/liquid_proc.frag.spv")) {
        LOG_ERROR("WaterRenderer: failed to load the procedural water shaders");
        return;
    }
    proc = PipelineBuilder()
        .setShaders(pvert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                    pfrag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
        .setVertexInput({binding}, attribs)
        .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
        .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
        .setDepthTest(true, false, depth::kNearerOrEqual)
        .setColorBlendAttachment(PipelineBuilder::blendAlpha())
        .setMultisample(samples)
        .setLayout(procPipelineLayout_)
        .setRenderPass(pass)
        .setDynamicStates(viewportAndScissorDynamic())
        .build(device, vkCtx->getPipelineCache());
    pvert.destroy();
    pfrag.destroy();
}

void WaterRenderer::destroyClientLiquid() {
    // Their slots go with clientLiquids_; a read still running is waited for.
    slotDecodes_.clear();
    if (!vkCtx) return;
    VkDevice device = vkCtx->getDevice();
    destroy(device, clientWaterPipeline_);
    destroy(device, clientMagmaPipeline_);
    destroy(device, clientWater1xPipeline_);
    destroy(device, clientMagma1xPipeline_);
    destroyProcWater();
    destroy(device, clientPipelineLayout_);
    clientLiquids_.clear();
    clientWhiteTex_.reset();
    clientWhiteSet_ = VK_NULL_HANDLE;
    destroy(device, clientTexPool_);
    destroy(device, clientRampPool_);
    destroy(device, clientTexSetLayout_);
    destroy(device, clientRampSetLayout_);
    if (clientRampUBO_) {
        vmaDestroyBuffer(vkCtx->getAllocator(), clientRampUBO_, clientRampAlloc_);
        clientRampUBO_ = VK_NULL_HANDLE;
        clientRampAlloc_ = VK_NULL_HANDLE;
        clientRampMapped_ = nullptr;
    }
    clientRampSets_[0] = clientRampSets_[1] = VK_NULL_HANDLE;
}

void WaterRenderer::writeClientRamps(uint32_t frameSlot) {
    if (!clientRampMapped_) return;
    // The light's colours, or what LightingParams starts with before a light
    // has been sampled.
    LightWaterColors c = lightWaterColors_;
    if (!hasLightWaterColors_) {
        c.oceanClose = glm::vec4(0.1f, 0.3f, 0.5f, 0.75f);
        c.oceanFar = glm::vec4(0.04f, 0.16f, 0.38f, 1.0f);
        c.riverClose = glm::vec4(0.1f, 0.3f, 0.5f, 0.5f);
        c.riverFar = glm::vec4(0.1f, 0.28f, 0.55f, 1.0f);
    }
    std::array<glm::vec4, 192> out{};
    auto put = [&](int base, const client_liquid::RampTexel& t, int row) {
        out[base * 64 + row] = glm::vec4(t.r, t.g, t.b, t.a) / 255.0f;
    };
    const auto river = client_liquid::depthRamp(glm::vec3(c.riverClose), c.riverClose.a,
                                                glm::vec3(c.riverFar), c.riverFar.a, false);
    const auto ocean = client_liquid::depthRamp(glm::vec3(c.oceanClose), c.oceanClose.a,
                                                glm::vec3(c.oceanFar), c.oceanFar.a, true);
    const auto wmo = client_liquid::wmoWaterRamp(glm::vec3(c.riverFar), c.riverClose.a, c.riverFar.a);
    for (int row = 0; row < client_liquid::kRampRows; ++row) {
        put(0, river[row], row);
        put(1, ocean[row], row);
        put(2, wmo[row][0], row);
    }
    std::memcpy(static_cast<uint8_t*>(clientRampMapped_) + kRampUBOSize * (frameSlot % 2),
                out.data(), kRampUBOSize);
}

void WaterRenderer::createClientMesh(WaterSurface& surface) {
    if (!vkCtx || surface.indexCount == 0) return;
    ClientLiquid* liquid = clientLiquidFor(surface.clientLiquidType);
    const int32_t lvf = liquid ? liquid->lvf : 0;
    const uint32_t table = liquid ? liquid->record.ints[0] : 0;
    const bool depthCoord = client_liquid::hasDepthCoord(lvf, table);
    const bool isWmo = surface.wmoId != 0;

    uint8_t color[4] = {255, 255, 255, 255};
    if (isWmo && surface.wmoInterior) {
        // The MOMT colour, a D3DCOLOR, alpha and all: vsLiquidWater
        // multiplies its lit colour, alpha 1, by the vertex colour.
        color[0] = static_cast<uint8_t>((surface.wmoColorBGRA >> 16) & 0xff);
        color[1] = static_cast<uint8_t>((surface.wmoColorBGRA >> 8) & 0xff);
        color[2] = static_cast<uint8_t>(surface.wmoColorBGRA & 0xff);
        color[3] = static_cast<uint8_t>((surface.wmoColorBGRA >> 24) & 0xff);
    }

    const int gridWidth = surface.width + 1;
    const int gridHeight = surface.height + 1;
    std::vector<ClientLiquidVertex> verts(static_cast<size_t>(gridWidth) * gridHeight);
    for (int y = 0; y < gridHeight; ++y) {
        for (int x = 0; x < gridWidth; ++x) {
            const size_t i = static_cast<size_t>(y) * gridWidth + x;
            ClientLiquidVertex& v = verts[i];
            if (i < surface.clientPositions.size()) {
                v.pos = surface.clientPositions[i];
            } else {
                v.pos = surface.origin + surface.stepX * static_cast<float>(x) +
                        surface.stepY * static_cast<float>(y);
                v.pos.z = i < surface.heights.size() ? surface.heights[i] : surface.minHeight;
            }
            if (lvf == 1 && i < surface.storedUVs.size()) {
                v.surfaceUV = surface.storedUVs[i];
            } else if (isWmo) {
                v.surfaceUV = client_liquid::wmoSurfaceCoord(x, y);
            } else {
                v.surfaceUV = client_liquid::chunkSurfaceCoord(v.pos);
            }
            const float depth = (depthCoord && i < surface.depths.size())
                ? client_liquid::depthCoord(surface.depths[i], table) : 0.0f;
            // A WMO's u picks proceduralWmoWaterTex's white half when it is
            // drawn the interior way.
            v.depthUV = glm::vec2(isWmo && surface.wmoInterior ? 1.0f : 0.0f, depth);
            std::memcpy(v.color, color, 4);
        }
    }
    // Lava glows (rt_lights::liquidGlowPatches): its drawn tiles, where the
    // client draws them, as lights for the ray traced lighting.
    surface.lavaPatches.clear();
    if (liquid && liquid->kind == client_liquid::MaterialKind::Magma) {
        std::vector<glm::vec3> positions;
        positions.reserve(verts.size());
        for (const auto& v : verts) positions.push_back(v.pos);
        surface.lavaPatches = rt_lights::liquidGlowPatches(
            positions, surface.width, surface.height, [&](int x, int y) {
                return waterCellRendered(surface.mask, surface.wmoId, surface.width, surface.xOffset,
                                         surface.yOffset, x, y);
            });
    }
    AllocatedBuffer vb = uploadBuffer(*vkCtx, verts.data(), verts.size() * sizeof(ClientLiquidVertex),
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    surface.clientVertexBuffer = vb.buffer;
    surface.clientVertexAlloc = vb.allocation;
    if (surface.clientVertexBuffer) prefetchClientLiquid(surface);
}

// ==============================================================
// Procedural water (client_proc_water.hpp)
// ==============================================================

namespace {

/// liquid_proc.glsli's ProcWater block, std140.
struct ProcWaterUBO {
    glm::vec4 normalMat[4];
    glm::vec4 maskMat;
    glm::vec4 depthParams;
    glm::vec4 c46, c47;
    glm::vec4 circle[3];
    glm::vec4 c51, c52;
    glm::vec4 plane[3];
    glm::vec4 c56, c57;
    glm::vec4 c9, c10, c11;
};
static_assert(sizeof(ProcWaterUBO) == 21 * 16, "liquid_proc.glsli's ProcWater block");

glm::vec4 packMat2(const glm::mat2& m) { return glm::vec4(m[0], m[1]); }

}  // namespace

bool WaterRenderer::initProcWater(VkDescriptorSetLayout perFrameLayout) {
    VkDevice device = vkCtx->getDevice();
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    for (uint32_t b = 0; b < 6; ++b) {
        VkDescriptorSetLayoutBinding s{};
        s.binding = b;
        s.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        s.descriptorCount = 1;
        s.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        bindings.push_back(s);
    }
    VkDescriptorSetLayoutBinding ubo{};
    ubo.binding = 6;
    ubo.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    ubo.descriptorCount = 1;
    ubo.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings.push_back(ubo);
    procSetLayout_ = createDescriptorSetLayout(device, bindings);
    if (!procSetLayout_) return false;
    // x 1: the camera's fog, as liquid.frag's scroll.z (T375).
    VkPushConstantRange procPush{};
    procPush.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    procPush.offset = 0;
    procPush.size = sizeof(glm::vec4);
    procPipelineLayout_ = createPipelineLayout(device, {perFrameLayout, procSetLayout_, clientRampSetLayout_}, {procPush});
    if (!procPipelineLayout_) return false;

    const VkDescriptorPoolSize sizes[2] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kProcSetsPerFrame * 6},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kProcSetsPerFrame},
    };
    VkDescriptorPoolCreateInfo pi{};
    pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pi.maxSets = kProcSetsPerFrame;
    pi.poolSizeCount = 2;
    pi.pPoolSizes = sizes;
    for (auto& pool : procPools_) {
        if (vkCreateDescriptorPool(device, &pi, nullptr, &pool) != VK_SUCCESS) return false;
    }

    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = kProcUBOStride * kProcSetsPerFrame * 2;
    bi.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo mi{};
    if (createVmaBuffer(vkCtx->getAllocator(), &bi, &aci, &procUBO_, &procAlloc_, &mi) != VK_SUCCESS) return false;
    procMapped_ = mi.pMappedData;

    // Cube maps filtered and clamped.
    VkSamplerCreateInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = VK_FILTER_LINEAR;
    si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = VK_LOD_CLAMP_NONE;
    if (vkCreateSampler(device, &si, nullptr, &procCubeSampler_) != VK_SUCCESS) return false;

    // A file the client cannot open is its 1x1 stand-in, bytes 00 ff 00 ff:
    // opaque green.
    const uint8_t green[4] = {0x00, 0xff, 0x00, 0xff};
    procGreenTex_ = std::make_unique<VkTexture>();
    if (!procGreenTex_->upload(*vkCtx, green, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, false)) return false;
    procGreenTex_->createSampler(device, VK_FILTER_LINEAR, VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT);
    CubeTexture greenCube;
    if (!uploadCubeTexture(*vkCtx, green, 1, 1, greenCube)) return false;
    procGreenCube_.cubes.push_back(greenCube);
    return true;
}

void WaterRenderer::destroyProcWater() {
    if (!vkCtx) return;
    VkDevice device = vkCtx->getDevice();
    VmaAllocator allocator = vkCtx->getAllocator();
    destroy(device, clientProcPipeline_);
    destroy(device, clientProc1xPipeline_);
    destroy(device, procPipelineLayout_);
    for (auto& pool : procPools_) destroy(device, pool);
    destroy(device, procSetLayout_);
    if (procUBO_) {
        vmaDestroyBuffer(allocator, procUBO_, procAlloc_);
        procUBO_ = VK_NULL_HANDLE;
        procAlloc_ = VK_NULL_HANDLE;
        procMapped_ = nullptr;
    }
    destroy(device, procCubeSampler_);
    procGreenTex_.reset();
    for (auto& c : procGreenCube_.cubes) destroyCubeTexture(*vkCtx, c);
    procGreenCube_.cubes.clear();
    for (auto& [type, liquid] : clientLiquids_) {
        for (auto& slot : liquid.slots) {
            for (auto& c : slot.cubes) destroyCubeTexture(*vkCtx, c);
            slot.cubes.clear();
        }
    }
}

void WaterRenderer::loadProcCubeSlot(ClientTexSlot& slot, const std::string& name) {
    slot.loaded = true;
    // No name and the slot has no textures: the client returns none and the
    // material draws nothing.
    if (name.empty() || !vkCtx || !assetManager_) return;
    slot.procedural = client_liquid::proceduralTexFor(name);
    if (slot.procedural != client_liquid::ProceduralTex::None) return;
    std::vector<std::string> paths;
    if (client_liquid::isFrameSequence(name)) {
        for (int n = 1; n <= client_liquid::kMaxAnimFrames; ++n)
            paths.push_back(client_liquid::frameName(name, n));
    } else {
        paths.push_back(name);
    }
    for (const auto& path : paths) {
        pipeline::BLPImage blp = assetManager_->loadTexture(path, false);
        if (!blp.isValid() || blp.data.size() < static_cast<size_t>(blp.width) * blp.height * 4) continue;
        // A six-wide strip is a cube; see cube_texture.hpp.
        CubeTexture cube;
        if (uploadCubeTexture(*vkCtx, blp.data.data(), static_cast<uint32_t>(blp.width),
                              static_cast<uint32_t>(blp.height), cube))
            slot.cubes.push_back(cube);
    }
}

void WaterRenderer::renderClient(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, const Camera& camera,
                                 bool use1x, uint32_t frameIndex, bool tracedWater) {
    VkPipeline waterPipe = use1x && clientWater1xPipeline_ ? clientWater1xPipeline_ : clientWaterPipeline_;
    VkPipeline magmaPipe = use1x && clientMagma1xPipeline_ ? clientMagma1xPipeline_ : clientMagmaPipeline_;
    VkPipeline procPipe = use1x && clientProc1xPipeline_ ? clientProc1xPipeline_ : clientProcPipeline_;
    if (!waterPipe || !magmaPipe || !clientPipelineLayout_) return;
    pumpClientDecodes();

    const uint32_t slot = frameIndex % 2;
    writeClientRamps(slot);
    const uint32_t timeMs = static_cast<uint32_t>(clientTimeSeconds_ * 1000.0);

    Frustum frustum;
    frustum.extractFromMatrix(camera.getViewProjectionMatrix());

    auto bindClientSets = [&]() {
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, clientPipelineLayout_,
                                0, 1, &perFrameSet, 0, nullptr);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, clientPipelineLayout_,
                                3, 1, &clientRampSets_[slot], 0, nullptr);
    };
    bindClientSets();

    // Procedural water's waves: the one wave manager the chunk liquids share,
    // stepped once a frame.
    const bool procReady = procPipe && procMapped_ && procPools_[slot];
    std::unordered_map<uint32_t, VkDescriptorSet> procSets;
    uint32_t procUsed = 0;
    if (procReady) {
        vkResetDescriptorPool(vkCtx->getDevice(), procPools_[slot], 0);
        const glm::vec3 eye = core::coords::renderToCanonical(camera.getPosition());
        const glm::vec3 target = eye + core::coords::renderToCanonical(camera.getForward());
        waves_.update(timeMs, eye, target, waveRand_);
    }
    // The set a procedural water draws with: its six units and its constants.
    // None when a unit's LiquidType texture is unnamed - the client returns
    // none and the material draws nothing.
    auto procSetFor = [&](ClientLiquid& liquid, uint32_t type, bool wmo) -> VkDescriptorSet {
        const uint32_t key = type * 2 + (wmo ? 1u : 0u);
        if (auto it = procSets.find(key); it != procSets.end()) return it->second;
        procSets[key] = VK_NULL_HANDLE;
        if (procUsed >= kProcSetsPerFrame) return VK_NULL_HANDLE;
        const auto& rec = liquid.record;
        std::array<VkDescriptorImageInfo, 6> imgs{};
        for (int unit = 0; unit < 6; ++unit) {
            const int t = client_proc_water::kUnitTexture[unit];
            auto& sl = liquid.slots[t];
            const std::string& name = rec.textures[t];
            if (name.empty()) return VK_NULL_HANDLE;
            const int periodInt = client_proc_water::kTexturePeriodInt[t];
            const uint32_t period = periodInt < 0 ? client_liquid::kFixedSlotPeriodMs : rec.ints[periodInt];
            if (unit < 2) {
                if (!sl.loaded) loadProcCubeSlot(sl, name);
                const auto& cubes = sl.cubes.empty() ? procGreenCube_.cubes : sl.cubes;
                if (cubes.empty()) return VK_NULL_HANDLE;
                imgs[unit] = {procCubeSampler_,
                              cubes[client_liquid::animFrameIndex(timeMs, period, static_cast<uint32_t>(cubes.size()))].view,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            } else {
                if (!sl.loaded) loadClientSlot(sl, name);
                if (sl.procedural != client_liquid::ProceduralTex::None) {
                    // Unit 2 reads the ramps (depthParams.y); a procedural
                    // name elsewhere is not one 3.3.5a's rows give.
                    imgs[unit] = clientWhiteTex_->descriptorInfo();
                } else if (sl.frames.empty()) {
                    imgs[unit] = procGreenTex_->descriptorInfo();
                } else {
                    imgs[unit] = sl.frames[client_liquid::animFrameIndex(
                        timeMs, period, static_cast<uint32_t>(sl.frames.size()))]->descriptorInfo();
                }
            }
        }

        ProcWaterUBO u{};
        const auto mats = client_proc_water::normalMatrices(rec.floats);
        for (int i = 0; i < 4; ++i) u.normalMat[i] = packMat2(mats[i]);
        u.maskMat = packMat2(client_proc_water::maskMatrix(rec.floats));
        // Float 8 times a scale of 1 scales the depth coordinate's v
        // (c26).
        u.depthParams = glm::vec4(rec.floats[8], depthSourceOf(liquid.slots[4].procedural), 0.0f, 0.0f);
        // A WMO liquid's instance has no wave manager: every wave argument 0.
        const auto r = wmo ? client_proc_water::rippleConstants(timeMs, {}, {})
                           : client_proc_water::rippleConstants(timeMs, waves_.circularWaves(), waves_.waves());
        u.c46 = r.circlePhase;
        u.c47 = r.planePhase;
        for (int i = 0; i < 3; ++i) {
            u.circle[i] = r.circle[i];
            u.plane[i] = r.plane[i];
        }
        u.c51 = r.circleFalloff;
        u.c52 = r.planeFalloff;
        u.c56 = r.planeFrequency;
        u.c57 = r.planeAmplitude;
        const glm::vec3 spec = hasLightWaterColors_ ? lightWaterColors_.sunColor : glm::vec3(1.0f);
        u.c9 = glm::vec4(spec, client_proc_water::kSpecularPower);
        const auto pc = client_proc_water::pixelConstants(rec.floats);
        u.c10 = pc.c10;
        u.c11 = pc.c11;
        const VkDeviceSize offset = kProcUBOStride * (slot * kProcSetsPerFrame + procUsed);
        std::memcpy(static_cast<uint8_t*>(procMapped_) + offset, &u, sizeof(u));

        VkDescriptorSetAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorPool = procPools_[slot];
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &procSetLayout_;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (vkAllocateDescriptorSets(vkCtx->getDevice(), &ai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
        ++procUsed;
        VkDescriptorBufferInfo buf{procUBO_, offset, sizeof(ProcWaterUBO)};
        std::array<VkWriteDescriptorSet, 7> writes{};
        for (uint32_t b = 0; b < 7; ++b) {
            writes[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[b].dstSet = set;
            writes[b].dstBinding = b;
            writes[b].descriptorCount = 1;
            if (b < 6) {
                writes[b].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[b].pImageInfo = &imgs[b];
            } else {
                writes[b].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                writes[b].pBufferInfo = &buf;
            }
        }
        vkUpdateDescriptorSets(vkCtx->getDevice(), static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
        procSets[key] = set;
        return set;
    };
    VkPipeline boundPipe = VK_NULL_HANDLE;

    // The client draws its liquids, the ground's and the buildings', in one
    // list after the world's opaque passes. The client qsorts that list of
    // the liquid instance pointers, which reads its keys at the element - the
    // pointer itself and its neighbours - rather than through it, so the order
    // is the instances' addresses: in effect the order they were made in, magma
    // and water alike. The surfaces are kept in that order here.
    {
        for (auto& surface : surfaces) {
            if (!surface.clientVertexBuffer || !surface.indexBuffer || surface.indexCount == 0) continue;
            if (tracedWater) {
                const uint8_t basicType = wave_surface::basicTypeOf(surface.look);
                // The traced water's, a building's interior water with it: that
                // has its own colour, this draw's averaged (water.frag).
                if (basicType < 2) continue;
            }
            ClientLiquid* liquid = clientLiquidFor(surface.clientLiquidType);
            if (!liquid || liquid->kind == client_liquid::MaterialKind::None) continue;
            const bool isMagma = liquid->kind == client_liquid::MaterialKind::Magma;

            {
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
            }

            if (liquid->kind == client_liquid::MaterialKind::ProcWater) {
                // the procedural water material with vsLiquidProcWater and
                // psLiquidProcWater; see liquid_proc.frag.glsl.
                if (!procReady) continue;
                VkDescriptorSet set = procSetFor(*liquid, surface.clientLiquidType, surface.wmoId != 0);
                if (!set) continue;
                if (boundPipe != procPipe) {
                    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, procPipe);
                    boundPipe = procPipe;
                    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, procPipelineLayout_,
                                            0, 1, &perFrameSet, 0, nullptr);
                    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, procPipelineLayout_,
                                            2, 1, &clientRampSets_[slot], 0, nullptr);
                }
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, procPipelineLayout_,
                                        1, 1, &set, 0, nullptr);
                // The fog its group is drawn in, as the other liquids' (T375).
                const glm::vec4 procFog(client_liquid::liquidTakesCameraFog(
                                            surface.wmoId != 0,
                                            interiorPassQuery_ && interiorPassQuery_(surface.wmoId, surface.wmoGroup))
                                            ? 1.0f : 0.0f,
                                        0.0f, 0.0f, 0.0f);
                vkCmdPushConstants(cmd, procPipelineLayout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                                   sizeof(glm::vec4), &procFog);
                VkDeviceSize offset = 0;
                vkCmdBindVertexBuffers(cmd, 0, 1, &surface.clientVertexBuffer, &offset);
                vkCmdBindIndexBuffer(cmd, surface.indexBuffer, 0, VK_INDEX_TYPE_UINT32);
                vkCmdDrawIndexed(cmd, static_cast<uint32_t>(surface.indexCount), 1, 0, 0, 0);
                continue;
            }

            const auto& rec = liquid->record;
            ClientLiquidPush push{};
            VkDescriptorSet animSet = VK_NULL_HANDLE;
            VkDescriptorSet depthSet = clientWhiteSet_;
            if (isMagma) {
                // Slot 0 over the fixed period, scrolled by Float[0] and
                // Float[1], unlit.
                auto& s0 = liquid->slots[client_liquid::kMagmaSlot];
                if (!s0.loaded) loadClientSlot(s0, rec.textures[client_liquid::kMagmaSlot]);
                if (s0.sets.empty()) continue;
                animSet = s0.sets[client_liquid::animFrameIndex(
                    timeMs, client_liquid::kFixedSlotPeriodMs, static_cast<uint32_t>(s0.sets.size()))];
                push.animMatrix = glm::vec4(1.0f, 0.0f, 0.0f, 1.0f);
                push.params = glm::vec4(1.0f, 2.0f, 1.0f, 4.0f);
                push.scroll = glm::vec4(client_liquid::magmaScroll(timeMs, rec.floats[0], rec.floats[1]), 0.0f, 0.0f);
            } else {
                const auto& st = client_liquid::kWaterStages;
                auto& depthSlot = liquid->slots[st.depthSlot];
                auto& animSlot = liquid->slots[st.animSlot];
                if (!depthSlot.loaded) loadClientSlot(depthSlot, rec.textures[st.depthSlot]);
                if (!animSlot.loaded) loadClientSlot(animSlot, rec.textures[st.animSlot]);
                // Either texture missing and the material draws nothing.
                if (animSlot.sets.empty()) continue;
                const bool procDepth = depthSlot.procedural != client_liquid::ProceduralTex::None;
                if (!procDepth && depthSlot.sets.empty()) continue;
                animSet = animSlot.sets[client_liquid::animFrameIndex(
                    timeMs, rec.ints[st.animPeriodInt], static_cast<uint32_t>(animSlot.sets.size()))];
                if (!procDepth) {
                    depthSet = depthSlot.sets[client_liquid::animFrameIndex(
                        timeMs, client_liquid::kFixedSlotPeriodMs, static_cast<uint32_t>(depthSlot.sets.size()))];
                }
                // The scale both floats are multiplied by, is 1.
                const glm::mat2 m = client_liquid::animStageMatrix(rec.floats[st.rotationFloat],
                                                                   rec.floats[st.scaleFloat]);
                push.animMatrix = glm::vec4(m[0], m[1]);
                const bool interiorLight = surface.wmoId != 0 && surface.wmoInterior;
                push.params = glm::vec4(rec.floats[st.depthScaleFloat], interiorLight ? 1.0f : 0.0f, 0.0f,
                                        depthSourceOf(depthSlot.procedural));
                // Water draws with vsLiquidWater/psLiquidWater only with the
                // 'specular' option on: the client sets a specular flag from
                // it and picks NoSpec without,
                // vsLiquidWaterNoSpec/psLiquidWaterNoSpec - no highlight and no
                // quarter lift.
                if (clientSpecular_) {
                    const glm::vec3 sun = hasLightWaterColors_ ? lightWaterColors_.sunColor : glm::vec3(1.0f);
                    push.specular = glm::vec4(sun, kLiquidSpecularPower);
                }
            }

            // The fog its group is drawn in (client_liquid::liquidTakesCameraFog):
            // scroll.z 1 for the camera's (liquid.frag).
            push.scroll.z = client_liquid::liquidTakesCameraFog(
                                surface.wmoId != 0,
                                interiorPassQuery_ && interiorPassQuery_(surface.wmoId, surface.wmoGroup))
                                ? 1.0f : 0.0f;

            VkPipeline pipe = isMagma ? magmaPipe : waterPipe;
            if (boundPipe != pipe) {
                // After procedural water's layout the shared sets go back on.
                if (boundPipe == procPipe) bindClientSets();
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
                boundPipe = pipe;
            }
            VkDescriptorSet sets[2] = {animSet, depthSet};
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, clientPipelineLayout_,
                                    1, 2, sets, 0, nullptr);
            vkCmdPushConstants(cmd, clientPipelineLayout_,
                               VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                               0, sizeof(push), &push);
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &surface.clientVertexBuffer, &offset);
            vkCmdBindIndexBuffer(cmd, surface.indexBuffer, 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cmd, static_cast<uint32_t>(surface.indexCount), 1, 0, 0, 0);
        }
    }
}

} // namespace rendering
} // namespace wowee

namespace wowee {
namespace rendering {

void WaterRenderer::collectRtLights(const glm::vec3& eye, float range,
                                    std::vector<rt_lights::PointLight>& out) const {
    std::vector<std::pair<float, rt_lights::PointLight>> closest;
    for (const auto& surface : surfaces) {
        for (const rt_lights::GlowPatch& patch : surface.lavaPatches) {
            rt_lights::PointLight l =
                rt_lights::glowLight(patch.centre, patch.color, patch.area, rt_lights::Source::Emissive);
            const float d = glm::length(l.position - eye);
            if (d - l.attenuationEnd > range) continue;
            closest.emplace_back(d, l);
        }
    }
    // WOWEE_RT_LIGHT_DIAG: now and then, how much lava there is and how much
    // of it reaches.
    static int diagTick = 0;
    if (std::getenv("WOWEE_RT_LIGHT_DIAG") && (++diagTick % 300) == 0) {
        size_t patches = 0, magma = 0;
        for (const auto& surface : surfaces) { patches += surface.lavaPatches.size(); magma += surface.lavaPatches.empty() ? 0 : 1; }
        LOG_WARNING("RT lava: surfaces ", surfaces.size(), " with lava ", magma, " patches ", patches, " in reach ", closest.size());
    }
    const size_t keep = std::min(closest.size(), kMaxLavaLights);
    std::partial_sort(closest.begin(), closest.begin() + keep, closest.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });
    for (size_t i = 0; i < keep; ++i) out.push_back(closest[i].second);
}

} // namespace rendering
} // namespace wowee
