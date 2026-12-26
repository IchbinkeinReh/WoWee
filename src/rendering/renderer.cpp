#include "rendering/build_step_timer.hpp"
#include "rendering/swim_pitch.hpp"
#include "core/platform.hpp"
#include "rendering/renderer.hpp"
#include "rendering/water_unit_share.hpp"
#include "rendering/model_frame_view.hpp"
#include "rendering/imgui_blend.hpp"
#include "rendering/shadow_sun.hpp"
#include "rendering/rt_lamp_wrap.hpp"
#include "rendering/rt_min_brightness.hpp"
#include "rendering/rt_light_reach.hpp"
#include "rendering/rt_normal_blend.hpp"
#include "rendering/rt_light_kinds.hpp"
#include "rendering/depth_convention.hpp"
#include "rendering/shadow_pass_work.hpp"
#include "rendering/quality_summary.hpp"
#include "rendering/sun_direction.hpp"
#include "rendering/wmo_sidn.hpp"

#include <fstream>
#include <iterator>
#include "addons/lua_api_registrations.hpp"
#include "rendering/horizon_renderer.hpp"
#include "pipeline/wdl_loader.hpp"
#include "pipeline/adt_tile_name.hpp"
#include "rendering/msaa_memory.hpp"
#include "core/env_flag.hpp"
#include "core/load_stage.hpp"
#include "rendering/sky_params_from_lighting.hpp"
#include "core/coordinates.hpp"
#include "rendering/camera.hpp"
#include "rendering/camera_controller.hpp"
#include "rendering/terrain_renderer.hpp"
#include "rendering/terrain_manager.hpp"
#include "rendering/frustum.hpp"
#include "pipeline/custom_zone_discovery.hpp"
#include "rendering/performance_hud.hpp"
#include "rendering/water_renderer.hpp"
#include "rendering/skybox.hpp"
#include "rendering/celestial.hpp"
#include "rendering/starfield.hpp"
#include "rendering/day_night.hpp"
#include "core/memory_monitor.hpp"
#include "rendering/vk_texture.hpp"
#include "rendering/clouds.hpp"
#include "rendering/lens_flare.hpp"
#include "rendering/water_motes_renderer.hpp"
#include "rendering/weather.hpp"
#include "rendering/wave_spectrum.hpp"
#include "rendering/rain_ripple.hpp"
#include "rendering/lightning.hpp"
#include "rendering/lightning_flash.hpp"
#include "rendering/lighting_manager.hpp"
#include "core/profiler.hpp"
#include "core/frame_profiler.hpp"
#include "core/slow_step.hpp"
#include "core/thread_pool.hpp"
#include "rendering/built_beside.hpp"
#include "rendering/sky_system.hpp"
#include "rendering/swim_effects.hpp"
#include "rendering/mount_dust.hpp"
#include "rendering/levelup_effect.hpp"
#include "rendering/character_renderer.hpp"
#include "rendering/character_preview.hpp"
#include "rendering/pointer_pick.hpp"
#include "rendering/wmo_renderer.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/collision_geometry.hpp"
#include "pipeline/grass_profile.hpp"
#include "pipeline/grass_population.hpp"
#include "pipeline/grass_terrain.hpp"
#include "rendering/grass_renderer.hpp"
#include "rendering/hiz_system.hpp"
#include "rendering/volumetric_fog.hpp"
#include "rendering/sun_shafts.hpp"
#include "rendering/volumetric_light.hpp"
#include "rendering/volumetric_light_math.hpp"
#include "rendering/eye_adaptation_pass.hpp"
#include "rendering/screen_effects.hpp"
#include "rendering/rt_lighting.hpp"
#include "rendering/rt_water.hpp"
#include "rendering/rt_point_lights.hpp"
#include "rendering/rt_see_through.hpp"
#include "rendering/rt_scene.hpp"
#include <cstdio>
#include "rendering/screen_capture.hpp"
#include "rendering/loot_sparkles.hpp"
#include "rendering/minimap.hpp"
#include "rendering/world_map.hpp"
#include "rendering/quest_giver_markers.hpp"
#include "rendering/footprint_renderer.hpp"
#include "rendering/fishing_line.hpp"
#include "rendering/vehicle_aim_arc_renderer.hpp"
#include "rendering/world_text_renderer.hpp"
#include "rendering/blob_shadow_renderer.hpp"
#include "rendering/selection_circle.hpp"
#include "rendering/spell_target_circle.hpp"
#include "game/game_handler.hpp"
#include "pipeline/m2_loader.hpp"
#include <algorithm>
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_loader.hpp"
#include "pipeline/dbc_layout.hpp"
#include "pipeline/wmo_loader.hpp"
#include "pipeline/adt_loader.hpp"
#include "pipeline/terrain_mesh.hpp"
#include "core/application.hpp"
#include "core/world_loader.hpp"
#include "core/window.hpp"
#include "core/logger.hpp"
#include "mcp/gate.hpp"
#include "game/world.hpp"
#include "game/zone_manager.hpp"
#include "audio/audio_coordinator.hpp"
#include "audio/audio_engine.hpp"
#include "audio/music_manager.hpp"
#include "audio/footstep_manager.hpp"
#include "audio/npc_voice_manager.hpp"
#include "audio/player_voice_manager.hpp"
#include "audio/ambient_sound_manager.hpp"
#include "audio/ui_sound_manager.hpp"
#include "audio/combat_sound_manager.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_frame_data.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_utils.hpp"
#include "rendering/spell_visual_system.hpp"
#include "rendering/m2_event_sounds.hpp"
#include "rendering/post_process_pipeline.hpp"
#include "rendering/screen_target.hpp"
#include "rendering/animation_controller.hpp"
#include "rendering/animation/animation_ids.hpp"
#include "rendering/render_graph.hpp"
#include "rendering/overlay_system.hpp"
#include <imgui.h>
#include <imgui_impl_vulkan.h>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtx/euler_angles.hpp>
#include <glm/gtc/quaternion.hpp>
#include <cctype>
#include <cmath>
#include <chrono>
#include <filesystem>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#include <cstdlib>
#include <string_view>
#include "core/stall_report.hpp"
#include <optional>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <set>
#include <future>
#include <thread>
#ifdef WOWEE_VR
#include "vr/vr_runtime.hpp"
#endif
#if defined(_WIN32)
#include <windows.h>
#elif defined(__linux__)
#include <unistd.h>
#endif

namespace wowee {
namespace rendering {

#ifdef WOWEE_VR
namespace {
// The minimap is the interface's, and in the headset the interface is on its
// own panel: the disc is drawn into that image, under the interface, and not
// into either eye. Its pipeline is built for the panel's pass once per
// minimap (vrRetargetMinimap); renderMinimapOverlay draws only while the
// panel's image is being recorded.
bool gVrMinimapIntoPanel = false;
const void* gVrMinimapBuiltFor = nullptr;
}  // namespace
#endif

namespace {
/// The light-space depth every cascade shares, near and far, in yards from
/// the light: from a yard in front of it to 6.5 x the shadow distance.
constexpr float kShadowNearPlane = 1.0f;
/// The least height (sine of elevation) the shadows' sun is held at: the
/// map's floor (computeLightSpaceMatrix) and the trace's alike.
constexpr float kShadowSunMinHeight = 0.15f;
// A unit counts as at a liquid for the traced pose's ranking within this of
// its surface above it (a wader's feet on a shelf, a swimmer bobbing).
constexpr float kRtPoseOverLiquid = 0.5f;
float shadowFarPlane(float distance) { return distance * 6.5f; }
float shadowDepthRange(float distance) { return shadowFarPlane(distance) - kShadowNearPlane; }
}  // namespace


Renderer::Renderer() = default;
Renderer::~Renderer() = default;

bool Renderer::createShadowMapImages() {
    VkDevice device = vkCtx->getDevice();

    // --- The shadow atlas, every cascade's tile in it ---
    // One for both frames in flight (user memory item (4)): frame N's write is
    // ordered after frame N-1's reads by the shadow pass's first barrier
    // (recordShadowPass, src FRAGMENT | COMPUTE on the one queue).
    // 1x1 while dynamic shadows are off: it is bound but nothing reads what it
    // holds (shadowAtlasMinimal_). setShadowsEnabled remakes it on a change.
    shadowAtlasMinimal_ = !shadowsEnabled;
    const uint32_t atlasW = shadowAtlasMinimal_ ? 1u : shadowAtlasWidth(shadowCascadeCount_, SHADOW_MAP_SIZE);
    const uint32_t atlasH = shadowAtlasMinimal_ ? 1u : shadowAtlasHeight(shadowCascadeCount_, SHADOW_MAP_SIZE);
    VkImageCreateInfo imgCI{};
    imgCI.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgCI.imageType = VK_IMAGE_TYPE_2D;
    imgCI.format = VK_FORMAT_D32_SFLOAT;
    imgCI.extent = {.width = atlasW, .height = atlasH, .depth = 1};
    imgCI.mipLevels = 1;
    imgCI.arrayLayers = 1;
    imgCI.samples = VK_SAMPLE_COUNT_1_BIT;
    imgCI.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgCI.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VmaAllocationCreateInfo imgAllocCI{};
    imgAllocCI.usage = VMA_MEMORY_USAGE_GPU_ONLY;
    if (vmaCreateImage(vkCtx->getAllocator(), &imgCI, &imgAllocCI,
            &shadowDepthImage, &shadowDepthAlloc, nullptr) != VK_SUCCESS) {
        LOG_ERROR("Failed to create the shadow atlas at ", atlasW, "x", atlasH);
        return false;
    }
    setObjectName(device, VK_OBJECT_TYPE_IMAGE, reinterpret_cast<uint64_t>(shadowDepthImage), "shadow atlas");
    shadowDepthLayout_ = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImageViewCreateInfo viewCI{};
    viewCI.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewCI.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewCI.format = VK_FORMAT_D32_SFLOAT;
    viewCI.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
    viewCI.image = shadowDepthImage;
    if (vkCreateImageView(device, &viewCI, nullptr, &shadowDepthView) != VK_SUCCESS) {
        LOG_ERROR("Failed to create the shadow atlas view");
        return false;
    }

    VkFramebufferCreateInfo fbCI{};
    fbCI.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fbCI.renderPass = shadowRenderPass;
    fbCI.attachmentCount = 1;
    fbCI.width = atlasW;
    fbCI.height = atlasH;
    fbCI.layers = 1;
    fbCI.pAttachments = &shadowDepthView;
    if (vkCreateFramebuffer(device, &fbCI, nullptr, &shadowFramebuffer) != VK_SUCCESS) {
        LOG_ERROR("Failed to create the shadow framebuffer");
        return false;
    }
    return true;
}

void Renderer::destroyShadowMapImages() {
    VkDevice device = vkCtx->getDevice();
    if (shadowFramebuffer) { vkDestroyFramebuffer(device, shadowFramebuffer, nullptr); shadowFramebuffer = VK_NULL_HANDLE; }
    if (shadowDepthView) { vkDestroyImageView(device, shadowDepthView, nullptr); shadowDepthView = VK_NULL_HANDLE; }
    if (shadowDepthImage) { vmaDestroyImage(vkCtx->getAllocator(), shadowDepthImage, shadowDepthAlloc); shadowDepthImage = VK_NULL_HANDLE; shadowDepthAlloc = VK_NULL_HANDLE; }
    shadowDepthLayout_ = VK_IMAGE_LAYOUT_UNDEFINED;
}

bool Renderer::createPerFrameResources() {
    VkDevice device = vkCtx->getDevice();

    // --- Create shadow sampler (shared - read-only, no per-frame needed) ---
    VkSamplerCreateInfo sampCI{};
    sampCI.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampCI.magFilter = VK_FILTER_LINEAR;
    sampCI.minFilter = VK_FILTER_LINEAR;
    sampCI.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampCI.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    sampCI.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    sampCI.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    sampCI.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    sampCI.compareEnable = VK_TRUE;
    sampCI.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    shadowSampler = vkCtx->getOrCreateSampler(sampCI);
    if (shadowSampler == VK_NULL_HANDLE) {
        LOG_ERROR("Failed to create shadow sampler");
        return false;
    }

    // --- Create shadow render pass (depth-only) ---
    VkAttachmentDescription depthAtt{};
    depthAtt.format = VK_FORMAT_D32_SFLOAT;
    depthAtt.samples = VK_SAMPLE_COUNT_1_BIT;
    depthAtt.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depthAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depthAtt.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    depthAtt.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    depthAtt.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    depthAtt.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    VkAttachmentReference depthRef{};
    depthRef.attachment = 0;
    depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.pDepthStencilAttachment = &depthRef;

    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    dep.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    dep.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rpCI{};
    rpCI.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpCI.attachmentCount = 1;
    rpCI.pAttachments = &depthAtt;
    rpCI.subpassCount = 1;
    rpCI.pSubpasses = &subpass;
    rpCI.dependencyCount = 1;
    rpCI.pDependencies = &dep;
    if (vkCreateRenderPass(device, &rpCI, nullptr, &shadowRenderPass) != VK_SUCCESS) {
        LOG_ERROR("Failed to create shadow render pass");
        return false;
    }

    // --- Create the per-frame shadow maps themselves ---
    // After the render pass, which their framebuffers are made against. The
    // same function rebuilds them when the resolution setting changes.
    // The quality level's side is at most 4096, which every device makes; two
    // cascades side by side are twice that across, which not every one does.
    {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(vkCtx->getPhysicalDevice(), &props);
        shadowAtlasMaxWidth_ = std::min({props.limits.maxImageDimension2D,
                                         props.limits.maxFramebufferWidth,
                                         props.limits.maxViewportDimensions[0]});
        shadowAtlasMaxHeight_ = std::min({props.limits.maxImageDimension2D,
                                          props.limits.maxFramebufferHeight,
                                          props.limits.maxViewportDimensions[1]});
    }
    SHADOW_MAP_SIZE = std::min(SHADOW_MAP_SIZE, maxShadowMapSize(shadowCascadeCount_));
    shadowUnitSide_ = shadowUnitSideFor(shadowCascadeCount_, SHADOW_MAP_SIZE);
    if (!createShadowMapImages()) return false;

    // The fog's sampler and neutral volume come first: the layout below bakes
    // the one in, and every set written below binds the other until the fog
    // has volumes of its own.
    volumetricFog_ = std::make_unique<VolumetricFog>();
    if (!volumetricFog_->initialize(vkCtx)) {
        LOG_ERROR("Failed to create the volumetric fog's sampler and neutral volume");
        return false;
    }

    // The ray traced lighting's scene and pass. They outlive the per-frame
    // sets: the renderers register geometry with the scene as they load, and
    // bindings 3 to 5 below take the pass's sampler as immutable.
    if (!rtScene_) {
        rtScene_ = std::make_unique<RtScene>();
        if (!rtScene_->initialize(vkCtx)) {
            LOG_ERROR("Failed to create the ray tracing scene");
            return false;
        }
        rtLighting_ = std::make_unique<RtLighting>();
        if (!rtLighting_->initialize(vkCtx, rtScene_.get())) {
            LOG_ERROR("Failed to create the ray traced lighting");
            return false;
        }
        // What the device can do for it, said once, with what the verdict
        // rests on - the line to read in a log from a phone where the
        // lighting never came on.
        {
            const auto& in = vkCtx->rtCapabilityInput();
            const auto cap = vkCtx->rtCapability();
            const std::string verdict = "Ray traced lighting: " + rt_capability::describe(cap) + " at " +
                                        std::to_string(static_cast<int>(vkCtx->getMsaaSamples())) +
                                        "x MSAA [ray query ext " + (in.rayQueryExt ? "yes" : "no") +
                                        ", accel struct " + (in.accelerationStructure ? "yes" : "no") +
                                        ", rayQuery " + (in.rayQuery ? "yes" : "no") +
                                        ", dualSrcBlend " + (in.dualSrcBlend ? "yes" : "no") +
                                        ", independentBlend " + (in.independentBlend ? "yes" : "no") +
                                        ", sampleRateShading " + (in.sampleRateShading ? "yes" : "no") +
                                        ", G-buffer samples 0x" + [&] {
                                            char b[16];
                                            std::snprintf(b, sizeof(b), "%x", in.gbufferSampleCounts);
                                            return std::string(b);
                                        }() + ", rgba16f storage " + (in.storageImageRgba16f ? "yes" : "no") +
                                        ", storage buffers/images per stage " +
                                        std::to_string(in.maxPerStageStorageBuffers) + "/" +
                                        std::to_string(in.maxPerStageStorageImages) + "]";
            // Warning either way: a log sent with a report carries nothing
            // quieter, and this is the line such a report needs.
            LOG_WARNING(verdict);
        }
        // Off until the settings say otherwise - or WOWEE_RT_LIGHTING does.
        setRtLightingMode(0);
        setRtTraceScale(0.5f);
    }

    // --- Create descriptor set layout for set 0 (per-frame UBO + shadow sampler + fog volume
    //     + ray traced lighting) ---
    VkDescriptorSetLayoutBinding bindings[6]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    bindings[0].descriptorCount = 1;
    // Compute as well: the fog volume is lit from this same block.
    bindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT |
                             VK_SHADER_STAGE_COMPUTE_BIT;
    // And the tessellated water's control and evaluation stages (the camera,
    // its matrices and the time), where the device has them.
    if (vkCtx->isTessellationSupported()) {
        bindings[0].stageFlags |= VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT |
                                  VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
    }
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    // Immutable, because this one compares. Portability implementations may
    // report VkPhysicalDevicePortabilitySubsetFeaturesKHR::mutableComparisonSamplers
    // as false -- MoltenVK does -- and then a sampler with compareEnable set is
    // only legal here, baked into the layout, rather than written into the
    // descriptor per frame. shadowSampler is created above this point.
    bindings[1].pImmutableSamplers = &shadowSampler;
    // The fog volume, read per fragment by surfaces and per vertex by
    // particles and ribbons. Immutable like binding 1, so a set allocated
    // anywhere else - the character preview's - only has to name a view.
    const VkSampler fogSampler = volumetricFog_->getSampler();
    bindings[2].binding = 2;
    bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[2].descriptorCount = 1;
    bindings[2].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[2].pImmutableSamplers = &fogSampler;
    // Last frame's ray traced lighting (RtLighting), read by the terrain,
    // building, doodad and character surfaces: the sun, occlusion and point
    // light share, the probe atlas, the point lights. Immutable samplers
    // again, so the preview's sets only name the neutral view.
    const VkSampler rtSampler = rtLighting_->sampler();
    for (uint32_t b = 3; b <= 5; ++b) {
        bindings[b].binding = b;
        bindings[b].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[b].descriptorCount = 1;
        bindings[b].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        bindings[b].pImmutableSamplers = &rtSampler;
    }
    // The probe atlas also in the water's vertex stages, which read the
    // probes' ratio over the ambient at the liquid grid's corners
    // (water_gi_ratio.glsli) rather than at every pixel.
    bindings[4].stageFlags |= VK_SHADER_STAGE_VERTEX_BIT;

    VkDescriptorSetLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount = 6;
    layoutInfo.pBindings = bindings;

    if (vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &perFrameSetLayout) != VK_SUCCESS) {
        LOG_ERROR("Failed to create per-frame descriptor set layout");
        return false;
    }

    // --- Create descriptor pool for UBO + image sampler (normal frames + reflection) ---
    VkDescriptorPoolSize poolSizes[2]{};
    poolSizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    poolSizes[0].descriptorCount = MAX_FRAMES * 2; // normal frames + reflection frames
    poolSizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    poolSizes[1].descriptorCount = MAX_FRAMES * 2 * 5;  // shadow, fog, three RT results, per set

    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = MAX_FRAMES * 2; // normal frames + reflection frames
    poolInfo.poolSizeCount = 2;
    poolInfo.pPoolSizes = poolSizes;

    if (vkCreateDescriptorPool(device, &poolInfo, nullptr, &sceneDescriptorPool) != VK_SUCCESS) {
        LOG_ERROR("Failed to create scene descriptor pool");
        return false;
    }

    // --- Create per-frame UBOs and descriptor sets ---
    for (uint32_t i = 0; i < MAX_FRAMES; i++) {
        // Create mapped UBO
        VkBufferCreateInfo bufInfo{};
        bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufInfo.size = sizeof(GPUPerFrameData);
        bufInfo.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;

        VmaAllocationCreateInfo allocInfo{};
        allocInfo.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        allocInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;

        VmaAllocationInfo mapInfo{};
        if (createVmaBuffer(vkCtx->getAllocator(), &bufInfo, &allocInfo,
                &perFrameUBOs[i], &perFrameUBOAllocs[i], &mapInfo) != VK_SUCCESS) {
            LOG_ERROR("Failed to create per-frame UBO ", i);
            return false;
        }
        perFrameUBOMapped[i] = mapInfo.pMappedData;

        // Allocate descriptor set
        VkDescriptorSetAllocateInfo setAlloc{};
        setAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        setAlloc.descriptorPool = sceneDescriptorPool;
        setAlloc.descriptorSetCount = 1;
        setAlloc.pSetLayouts = &perFrameSetLayout;

        if (vkAllocateDescriptorSets(device, &setAlloc, &perFrameDescSets[i]) != VK_SUCCESS) {
            LOG_ERROR("Failed to allocate per-frame descriptor set ", i);
            return false;
        }

        // Write binding 0 (UBO) and binding 1 (shadow sampler)
        VkDescriptorBufferInfo descBuf{};
        descBuf.buffer = perFrameUBOs[i];
        descBuf.offset = 0;
        descBuf.range = sizeof(GPUPerFrameData);

        VkDescriptorImageInfo shadowImgInfo{};
        // sampler is ignored: binding 1 declares it immutable in the layout.
        shadowImgInfo.imageView = shadowDepthView;
        shadowImgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        // Neutral until the fog is switched on; writeFogVolumeBindings swaps
        // in this slot's own volume then.
        VkDescriptorImageInfo fogImgInfo{};
        fogImgInfo.imageView = volumetricFog_->getVolumeView(i);
        fogImgInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

        // Neutral until the ray traced lighting is on; writeRtLightingBindings
        // swaps in the other slot's results then.
        VkDescriptorImageInfo rtImgInfo[3]{};
        rtImgInfo[0].imageView = rtLighting_->lightViewForSlot(i);
        rtImgInfo[1].imageView = rtLighting_->giViewForSlot(i);
        rtImgInfo[2].imageView = rtLighting_->pointViewForSlot(i);
        for (auto& info : rtImgInfo) info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

        VkWriteDescriptorSet writes[6]{};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = perFrameDescSets[i];
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writes[0].pBufferInfo = &descBuf;
        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet = perFrameDescSets[i];
        writes[1].dstBinding = 1;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[1].pImageInfo = &shadowImgInfo;
        writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[2].dstSet = perFrameDescSets[i];
        writes[2].dstBinding = 2;
        writes[2].descriptorCount = 1;
        writes[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[2].pImageInfo = &fogImgInfo;
        for (uint32_t b = 0; b < 3; ++b) {
            writes[3 + b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[3 + b].dstSet = perFrameDescSets[i];
            writes[3 + b].dstBinding = 3 + b;
            writes[3 + b].descriptorCount = 1;
            writes[3 + b].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[3 + b].pImageInfo = &rtImgInfo[b];
        }

        vkUpdateDescriptorSets(device, 6, writes, 0, nullptr);
    }

    // The compute side. Not fatal: without it the fog simply stays off, and
    // applyPendingQuality says so when it is asked for.
    // Both frame slots' sets name the one atlas.
    const VkImageView atlasForSlots[MAX_FRAMES] = {shadowDepthView, shadowDepthView};
    if (!volumetricFog_->createPipelines(perFrameSetLayout, atlasForSlots)) {
        LOG_WARNING("Volumetric fog pipelines failed to build - volumetric fog unavailable");
    }

    LOG_INFO("Per-frame Vulkan resources created (shadow atlas ",
             shadowAtlasWidth(shadowCascadeCount_, SHADOW_MAP_SIZE), "x",
             shadowAtlasHeight(shadowCascadeCount_, SHADOW_MAP_SIZE), ", ",
             shadowCascadeCount_, " cascade(s) of ", SHADOW_MAP_SIZE, ")");
    return true;
}

void Renderer::destroyPerFrameResources() {
    if (!vkCtx) return;
    ::wowee::rendering::deviceWaitIdle(vkCtx->getDevice());
    VkDevice device = vkCtx->getDevice();

    for (uint32_t i = 0; i < MAX_FRAMES; i++) {
        destroy(vkCtx->getAllocator(), perFrameUBOs[i], perFrameUBOAllocs[i]);
    }
    // Before the layout: its compute pipeline layout was built from it.
    if (volumetricFog_) {
        volumetricFog_->shutdown();
        volumetricFog_.reset();
    }
    destroy(device, sceneDescriptorPool);
    destroy(device, perFrameSetLayout);
    // After every renderer has let go of its geometry, which is why this is
    // here rather than beside the fog: shutdown() calls this last.
    if (rtLighting_) {
        rtLighting_->shutdown();
        rtLighting_.reset();
    }
    if (rtScene_) {
        rtScene_->shutdown();
        rtScene_.reset();
    }
    // Its activation listener went with it. A device rebuild makes a new
    // scene, and without the listener added again the terrain, buildings and
    // doodads were never told the tracing is on: nothing static registered,
    // and the world cast no traced shadows.
    rtListenerAdded_ = false;

    // Destroy per-frame shadow resources
    destroyShadowMapImages();
    if (shadowRenderPass) { vkDestroyRenderPass(device, shadowRenderPass, nullptr); shadowRenderPass = VK_NULL_HANDLE; }
    shadowSampler = VK_NULL_HANDLE; // Owned by VkContext sampler cache
}

void Renderer::updatePerFrameUBO() {
    if (!camera) return;

    currentFrameData.view = camera->getViewMatrix();
    currentFrameData.projection = camera->getProjectionMatrix();
    // w: the close-up texture filter, 1 + the mode (texture_filter.glsli).
    currentFrameData.viewPos = glm::vec4(camera->getPosition(),
                                         1.0f + static_cast<float>(lowCostShading_ ? 0 : textureMagnification_));
    currentFrameData.fogParams.z = globalTime;
    // w of the light's direction: the far clip the world's vertex programs clip
    // at (far_clip.glsli), as the client's camera far plane does. Set again
    // below where the lighting writes the direction.
    currentFrameData.lightDir.w = farClip_;

    // Lighting from LightingManager
    if (lightingManager) {
        const auto& lp = lightingManager->getLightingParams();
        currentFrameData.lightDir = glm::vec4(lp.directionalDir, farClip_);
        // Looking into the sun's glare darkens the world: the ambient and the
        // direct light by up to 35%.
        const float glareDim = skySystem ? 1.0f - skySystem->getSunGlareDim() : 1.0f;
        // The Debug Graphics settings' sun and baked-shadow strengths, 1 by
        // default (lightingTune_).
        const float sunScale = std::max(lightingTune_.sun, 0.0f);
        // w: the texture mip bias a temporal upscaler wants, as a scale on
        // the derivatives (texture_filter.glsli), 1 for none.
        currentFrameData.lightColor = glm::vec4(lp.diffuseColor * glareDim * sunScale,
            postProcessPipeline_ ? postProcessPipeline_->textureMipScale() : 1.0f);
        // w: how much of the terrain's painted shadow (MCSH) shows, the Debug
        // Shadows "Terrain painted shadows" setting (1 as the client draws it).
        // ch8's red, the zone's shadow opacity, went here before, and no shader
        // read it: the client writes ch8 into its shadow colour and nothing
        // reads that either. Its terrain draws the mask as a 0 / 0xffff texture
        // through the Terrain programs' 0.7 + 0.3 x the light let through.
        const float ambientScale = std::max(lightingTune_.ambient, 0.0f);
        currentFrameData.ambientColor = glm::vec4(lp.ambientColor * glareDim * ambientScale,
                                                  std::max(lightingTune_.bakedTerrainShadow, 0.0f));
        // The lightning's share of it, which the ray traced probes' open sky
        // leaves out (LightingParams::lightningAmbient).
        lightningAmbientFrame_ = lp.lightningAmbient * glareDim * ambientScale;
        // The zone's fog colour for the world, the camera's own - its
        // interior's blended in - for interior groups and what stands in them.
        // w: the power the fog is drawn with, 1 before map 530.
        currentFrameData.fogColor = glm::vec4(lp.zoneFogColor, lp.fogExponent);
        currentFrameData.cameraFogColor = glm::vec4(lp.fogColor, lp.fogExponent);
        // Not dimmed by the glare: the client darkens only/cac.
        currentFrameData.averagedDirectColor = glm::vec4(lp.averagedDirectColor * sunScale, 1.0f);
        currentFrameData.averagedAmbientColor = glm::vec4(lp.averagedAmbientColor * ambientScale, 1.0f);
        // y, z: the normal blend's cosines, which wmo.frag's rooms take from
        // here and rt_trace from its pass block - one pair for both.
        const NormalBlendCosines blend = normalBlendCosines(rtNormalKeepDeg_, rtNormalFaceDeg_);
        currentFrameData.windowLight = glm::vec4(
            wmo_sidn::windowLevel(lightingManager->getTimeOfDay()), blend.nearCos, blend.farCos, 0.0f);
        if (wmoRenderer) wmoRenderer->setRtWindowLevel(currentFrameData.windowLight.x);
        currentFrameData.specularColor = glm::vec4(lp.sunColor, clientSpecular_ ? 1.0f : 0.0f);
        currentFrameData.fogParams.x = lp.fogStart;
        currentFrameData.fogParams.y = lp.fogEnd;

        // Under water the fog is the light's own: the underwater set, darkened
        // with depth by the liquid's LiquidType row (LightingManager::update).
        // There is no fixed blue fog in the client.
    }

    // The cascades, as shadow_csm.glsli reads them. None before the player
    // has a position (computeLightSpaceMatrix gave a zero matrix and the
    // shadow pass skips itself), which the shaders read as lit.
    {
        const int cascades = (lightSpaceMatrix == glm::mat4(0.0f)) ? 0 : activeShadowCascades_;
        const uint32_t atlasW = shadowAtlasWidth(shadowCascadeCount_, SHADOW_MAP_SIZE);
        const uint32_t atlasH = shadowAtlasHeight(shadowCascadeCount_, SHADOW_MAP_SIZE);
        for (int c = 0; c < GPUPerFrameData::kMaxShadowCascades; ++c) {
            if (c < cascades) {
                const ShadowCascade& sc = shadowCascades_[c];
                currentFrameData.cascadeMatrix[c] = sc.atlas;
                currentFrameData.cascadeRect[c] = glm::vec4(
                    static_cast<float>(sc.tile.offset.x) / static_cast<float>(atlasW),
                    static_cast<float>(sc.tile.offset.y) / static_cast<float>(atlasH),
                    static_cast<float>(sc.tile.offset.x + static_cast<int32_t>(sc.tile.extent.width)) /
                        static_cast<float>(atlasW),
                    static_cast<float>(sc.tile.offset.y + static_cast<int32_t>(sc.tile.extent.height)) /
                        static_cast<float>(atlasH));
                currentFrameData.cascadeTexel[c] = glm::vec4(
                    sc.texelWorld, 1.0f / static_cast<float>(atlasW), 1.0f / static_cast<float>(atlasH), 0.0f);
            } else {
                currentFrameData.cascadeMatrix[c] = glm::mat4(0.0f);
                currentFrameData.cascadeRect[c] = glm::vec4(0.0f);
                currentFrameData.cascadeTexel[c] = glm::vec4(0.0f);
            }
        }
        // The units' tile in the last slot (shadow_csm.glsli's csmUnitShadow),
        // its texel's w 1 while there is one.
        if (cascades > 0 && shadowUnitTileActive_) {
            constexpr int u = GPUPerFrameData::kMaxShadowCascades - 1;
            static_assert(u >= kMaxShadowCascades, "the units' tile needs a slot of its own");
            const ShadowCascade& ut = shadowUnitTile_;
            currentFrameData.cascadeMatrix[u] = ut.atlas;
            currentFrameData.cascadeRect[u] = glm::vec4(
                static_cast<float>(ut.tile.offset.x) / static_cast<float>(atlasW),
                static_cast<float>(ut.tile.offset.y) / static_cast<float>(atlasH),
                static_cast<float>(ut.tile.offset.x + static_cast<int32_t>(ut.tile.extent.width)) /
                    static_cast<float>(atlasW),
                static_cast<float>(ut.tile.offset.y + static_cast<int32_t>(ut.tile.extent.height)) /
                    static_cast<float>(atlasH));
            currentFrameData.cascadeTexel[u] = glm::vec4(
                ut.texelWorld, 1.0f / static_cast<float>(atlasW), 1.0f / static_cast<float>(atlasH), 1.0f);
        }
        // y: 1 for the four-tap filter (setLowCostShading), 0 for the nine -
        // the cascades switch with no blend either way, as the client's do;
        // z: the last one fades out from 90% of its half-width, to 99% of it
        // as the client's does (shadow_csm.glsli).
        // w: one yard of the shared light-space depth range in depth units,
        // so a shader can bias by a distance (character.frag's self-shadow).
        currentFrameData.cascadeInfo = glm::vec4(static_cast<float>(cascades), lowCostShading_ ? 1.0f : 0.0f, 0.9f,
                                                 1.0f / shadowDepthRange(shadowDistance_));
        // The outer cascade's, in the same atlas terms, for anything that
        // reads the one matrix rather than the cascades.
        currentFrameData.lightSpaceMatrix = cascades > 0 ? shadowCascades_[cascades - 1].atlas
                                                         : lightSpaceMatrix;
    }
    // Scale shadow bias proportionally to ortho extent to avoid acne at close range / gaps at far range
    float shadowBias = glm::clamp(0.8f * (shadowDistance_ / 300.0f), 0.0f, 1.0f);
    // z carries one texel of a cascade's tile, as it carried one of the single
    // map; the cascades' own are in cascadeTexel.
    // y is what the shaders take as the map's strength (mix(1, shadow, y)),
    // times the Debug Graphics setting's.
    if (lightingTune_.mapSunShadow != 1.0f) {
        shadowBias = std::clamp(shadowBias * lightingTune_.mapSunShadow, 0.0f, 1.0f);
    }
    currentFrameData.shadowParams = glm::vec4(sunShadowMapUsed() ? 1.0f : 0.0f, shadowBias,
                                              1.0f / static_cast<float>(SHADOW_MAP_SIZE), 0.0f);

    // Whether this frame builds the fog volume. Decided here, beside the
    // switch in the block the shaders read, and the frame graph dispatches by
    // the same flag - so no shader reads a volume its frame did not build.
    //
    // Only on a frame whose shadow pass draws. The inject pass samples this
    // slot's shadow map, and before the player has a position - the login,
    // realm and character screens - there is none: computeLightSpaceMatrix
    // gives a zero matrix and the shadow pass skips itself. Those frames used
    // to switch the volume on in this block and enable the fog's pass anyway,
    // leaving a layout check made while recording as the only thing between
    // the dispatch and a map that was never drawn. Decided here instead, the
    // screens with no world never record the fog at all.
    volumetricThisFrame_ = volumetricFog_ && volumetricFog_->isOn() &&
                           volumetricFogDensity_ > 0.0f && shadowMapReadyThisFrame() &&
                           !(passAblation_ && passAblation_->skip(AblationPass::VolumetricFog));
    currentFrameData.volumetricParams = volumetricThisFrame_ ? volumetricFog_->frameParams()
                                                             : glm::vec4(0.0f);

    // No local lights: the client has no dynamic point lights from torches,
    // braziers, glow cards or lava. Its WMO light is baked into the vertex
    // colours.

    if (rtLighting_) {
        // The mode when this frame is traced, which is when what draws after
        // the trace reads its result (rt_lighting.glsli).
        rtLighting_->setSplitAt(rtSplitView_ ? 0.5f : 0.0f);
        const RtLighting::ConsumerData rt = rtLighting_->consumerData(rtDeferredThisFrame_);
        currentFrameData.rtParams = rt.params;
        for (int c = 0; c < 2; ++c) {
            currentFrameData.giVolume[c] = rt.gi.volume[c];
            currentFrameData.giVolumeMod[c] = rt.gi.volumeMod[c];
        }
        currentFrameData.giSky = rt.gi.sky;
        currentFrameData.giGround = rt.gi.ground;
        currentFrameData.giParams = glm::vec4(glm::vec3(rt.gi.params), rtMinBrightnessFactor(rtMinBrightnessPercent_));
        // The debug view: WOWEE_GI_DEBUG's when set, else the settings'. The
        // traced terms' views (5-7) work in every mode; the probes' need Full.
        if (currentFrameData.giParams.y < 0.5f) {
            currentFrameData.giParams.y = static_cast<float>(rtDebugView_);
        }
    }
    // The ray traced water this frame (water_rt.glsli): with the traced
    // lighting running and the setting on, through the scene the lighting
    // traces - with ray queries, or without them by the compute tracer's walk
    // of its BVH in the water's shader, as far either way (rt_water::reach).
    if (waterRenderer) {
        RtWaterFrame wf;
        if (rtScene_) rtScene_->refreshDescriptors();
        // Its set bound as the water records, on a worker, ahead of the
        // scene's update: bound before it is written after the tracing comes
        // back on, it named what had been freed and the device was lost.
        wf.on = rtWater_ && rtLighting_ && rtLighting_->active() && rtDeferredThisFrame_ && rtScene_ &&
                rtScene_->descriptorsWritten();
        // Test hook: a frame the setting asks for the traced water and does not
        // get it, and which of the conditions said no.
        static const bool waterPathLog = std::getenv("WOWEE_AUTO_LUA") != nullptr;
        if (waterPathLog && rtWater_ && !wf.on) {
            LOG_WARNING("Water path: client water this frame: lighting ", rtLighting_ && rtLighting_->active(),
                        " deferred ", rtDeferredThisFrame_, " scene ", rtScene_ != nullptr, " written ",
                        rtScene_ && rtScene_->descriptorsWritten());
        }
        if (wf.on) {
            const bool hw = rtScene_->backend() == RtScene::Backend::Hardware;
            wf.sceneSet = rtScene_->descriptorSet();
            wf.sceneHasContent = rtScene_->hasContent();
            wf.view = rtDebugView_ == kRtWaterReflectionView    ? 1
                      : rtDebugView_ == kRtWaterRefractionView  ? 2
                      : rtDebugView_ == kRtWaterTracedOnlyView ? 3
                      : rtDebugView_ == kRtWaterRefractionTracedOnlyView ? 4
                                                                 : 0;
            wf.waveAmp = rtWaveAmp_;
            wf.waveFreq = rtWaveFreq_;
            wf.physicsWaves = physicsWaves_;
            wf.windSpeed = physicsWind_;
            wf.weather = wave_spectrum::weatherWaves(waterRain_, waterStorm_, weatherWaveStrength_);
            // The pace as the clock it has run (waterWaveClock_): times
            // globalTime in the shader, the summed pace, whole as it eases.
            wf.weather.speedScale = wave_spectrum::paceOverClock(waterWaveClock_, globalTime);
            // The physics waves' wind where its own ease has it (easeRung).
            wf.weather.windScale = wave_spectrum::windScaleAtRung(waterWindRung_);
            wf.tessellation = waterTessellation_;
            wf.tessDensity = waterTessDensity_;
            wf.shoreWaves = shoreWaves_;
            const rt_water::Reach reach = rt_water::reach(hw);
            wf.reflectReach = reach.reflect;
            wf.refractReach = reach.refract;
            // The floor the apply pass holds the traced darkening to, which a
            // room's interior water takes with the room's shade.
            wf.minBrightness = rtMinBrightnessFactor(rtMinBrightnessPercent_);
            if (lightingManager) {
                const auto& sky = lightingManager->getLightingParams();
                wf.skyTop = sky.skyTopColor;
                wf.skyHorizon = sky.skySmogColor;
                wf.sunDir = shadow_sun::towardSun(-sky.directionalDir, sky.sunDir, kShadowSunMinHeight);
                const auto glint = rt_water::glintBody(sky.sunDir, sky.moonDir);
                wf.glintDir = glint.dir;
                wf.glintStrength = glint.strength;
            }
            // Rain's rings on the water, under the swimmer's waves' setting:
            // while it rains and the weather is drawn (rain_ripple.hpp).
            if (weather) {
                wf.rain = rain_ripple::strength(weather->getWeatherType() == Weather::Type::RAIN,
                                                weather->getIntensity(), weather->densityLevel(), weatherIndoors_,
                                                rtSwimWaves_);
            }
        }
        waterRenderer->setRtWaterFrame(wf);
        // The copy of the frame under the water is the traced water's alone:
        // the client's liquid reads none of it.
        waterRenderer->setRefractionEnabled(waterRenderer->rtWaterDrawn());
    }
    currentFrameData.rtTune = glm::vec4(std::max(lightingTune_.shadowStrength, 0.0f),
                                        std::max(lightingTune_.pointLights, 0.0f),
                                        std::max(lightingTune_.bakedLampShadow, 0.0f), 1.0f);
    currentFrameData.lightTune = glm::vec4(std::max(lightingTune_.bakedLight, 0.0f),
                                           std::clamp(lightingTune_.tracedSunShadow, 0.0f, 1.0f),
                                           std::clamp(lightingTune_.pointShadow, 0.0f, 1.0f),
                                           std::clamp(lightingTune_.occlusion, 0.0f, 1.0f));
    // y, z: inside, a baked colour where no point light reaches and the
    // light at which all of it shows (rtInteriorShade).
    currentFrameData.rtTune2 = glm::vec4(std::max(lightingTune_.bounce, 0.0f),
                                         std::clamp(lightingTune_.interiorBase, 0.0f, 1.0f),
                                         std::max(lightingTune_.interiorFullAt, 0.01f),
                                         std::max(lightingTune_.maxLight, 0.0f));

    // Player motion, consumed by water ripples and by the foliage brush in
    // m2.vert. Horizontal speed only: a fall shouldn't read as running.
    {
        const float dt = std::max(lastDeltaTime_, 0.0f);
        if (!playerMotionTracked_) {
            prevPlayerPos_ = characterPosition;
            playerWakePos_ = characterPosition;
            playerMotionTracked_ = true;
        }
        if (dt > 0.0f) {
            const glm::vec2 step(characterPosition.x - prevPlayerPos_.x,
                                 characterPosition.y - prevPlayerPos_.y);
            // A teleport is not a sprint. Anything past a gallop is discarded
            // rather than smoothed, or one map change flattens a whole field.
            constexpr float MAX_TRACKED_SPEED = 30.0f;
            const float rawSpeed = glm::length(step) / dt;
            playerSpeed_ = (rawSpeed > MAX_TRACKED_SPEED) ? 0.0f
                                                          : glm::mix(playerSpeed_, rawSpeed, 0.25f);

            // Exponential chase, framerate independent.
            constexpr float WAKE_TIME_CONSTANT = 0.30f;  // seconds of springback
            const float k = 1.0f - std::exp(-dt / WAKE_TIME_CONSTANT);
            playerWakePos_ += (characterPosition - playerWakePos_) * k;
            if (rawSpeed > MAX_TRACKED_SPEED) playerWakePos_ = characterPosition;
        }
        prevPlayerPos_ = characterPosition;
    }
    currentFrameData.playerPos = glm::vec4(characterPosition, playerSpeed_);
    currentFrameData.playerWake = glm::vec4(playerWakePos_, 0.0f);

    currentFrameData.fogParams.w = 0.0f;

    // Copy to current frame's mapped UBO
    uint32_t frame = vkCtx->getCurrentFrame();
    std::memcpy(perFrameUBOMapped[frame], &currentFrameData, sizeof(GPUPerFrameData));
}

bool Renderer::initialize(core::Window* win) {
    window = win;
    needsShutdown_ = true;
    allocFailureSeen_ = lastAllocationFailure().serial;
    // The thread that records frames, and so the one that waits on the doodad
    // worker when something reaches for the renderers it is reading.
    mainThreadId_ = std::this_thread::get_id();
    vkCtx = win->getVkContext();
    swapchainResourcesGeneration_ = vkCtx ? vkCtx->swapchainGeneration() : 0;
    deferredWorldInitEnabled_ = core::envFlagEnabled("WOWEE_DEFER_WORLD_SYSTEMS", true);
    LOG_INFO("Initializing renderer (Vulkan)");

    // Create camera (in front of Stormwind gate, looking north)
    camera = std::make_unique<Camera>();
    camera->setPosition(glm::vec3(-8900.0f, -170.0f, 150.0f));
    camera->setRotation(0.0f, -5.0f);
    camera->setAspectRatio(window->getAspectRatio());
    camera->setFov(54.0f);

    // Create camera controller
    cameraController = std::make_unique<CameraController>(camera.get());
    cameraController->setUseWoWSpeed(true);  // Use realistic WoW movement speed
    cameraController->setMouseLook(0.15f);

    // Create performance HUD
    performanceHUD = std::make_unique<PerformanceHUD>();
    performanceHUD->setPosition(PerformanceHUD::Position::TOP_LEFT);

    // What the player last chose for shadow quality, before the resources that
    // bake it in are built. Read from the CVar file rather than waited for:
    // the interface that would normally hand it over does not load until well
    // after this, and by then the shadow map exists at whatever size it was
    // given here. See Renderer::SHADOW_MAP_SIZE.
    {
        // The top two levels are the same size on purpose, and it is worth
        // saying why before someone raises the last one to 8192 as an easy win
        // for modern hardware. Each level doubles the side, so it quadruples
        // the image: at 4096 a depth map is 64 MB and there are two of them,
        // one per frame in flight, which is 128 MB. 8192 would be 512 MB of
        // VRAM for shadows alone - not a step a machine that can run this is
        // certain to have spare, and the allocation failing at start-up is not
        // a path this renderer handles gently. setShadowMapSize clamps to 4096
        // for the same reason. Larger is the shadow resolution setting's to
        // ask for, as a step above this size, and that path falls back to a
        // smaller map when the allocation fails (applyPendingShadowMapSize).
        constexpr uint32_t kShadowSideForLevel[] = {512, 1024, 2048, 4096, 4096};
        // 4096 was the default, and the arithmetic above says what that costs:
        // 64 MB a map, two of them in flight, 128 MB of depth before anything
        // is drawn, refilled every frame. That is a lot to ask of a machine
        // nobody checked, and a good part of the reports of this client running
        // badly are hardware that was never going to carry it. 2048 is a
        // quarter of the fill and 32 MB for the pair, and the slider still
        // reaches the top for anyone who wants to spend it.
        //
        // These are the side of one cascade's tile. The default two cascades
        // sit side by side in an atlas twice as wide, so twice the memory:
        // 64 MB the pair at 2048 (see shadowAtlasWidth).
        //
        // A phone starts lower again: its GPU memory is the system's memory.
#ifdef WOWEE_MOBILE
        constexpr const char* kDefaultShadowLevel = "1";   // 1024, 8 MB the pair a cascade
#else
        constexpr const char* kDefaultShadowLevel = "2";   // 2048, 32 MB the pair a cascade
#endif
        const int level = std::clamp(
            std::atoi(addons::storedCVarValue("extShadowQuality", kDefaultShadowLevel).c_str()),
            0, 4);
        extShadowQuality_ = level;
        setShadowMapSize(kShadowSideForLevel[level]);
    }

    // Create per-frame UBO and descriptor sets
    if (!createPerFrameResources()) {
        LOG_ERROR("Failed to create per-frame Vulkan resources");
        return false;
    }

    // Initialize Vulkan sub-renderers (Phase 3)

    // Sky system (owns skybox, starfield, celestial, clouds, lens flare)
    skySystem = std::make_unique<SkySystem>();
    if (!skySystem->initialize(vkCtx, perFrameSetLayout)) {
        LOG_ERROR("Failed to initialize sky system");
        return false;
    }
    horizon_ = std::make_unique<HorizonRenderer>();
    if (!horizon_->initialize(vkCtx, perFrameSetLayout)) {
        LOG_WARNING("Horizon initialization failed (non-fatal)");
        horizon_.reset();
    }
    // Expose sub-components via renderer accessors
    skybox = nullptr;  // Owned by skySystem; access via skySystem->getSkybox()
    celestial = nullptr;
    starField = nullptr;
    clouds = nullptr;
    lensFlare = nullptr;

    waterMotes_ = std::make_unique<WaterMotesRenderer>();
    if (!waterMotes_->initialize(vkCtx, perFrameSetLayout))
        LOG_WARNING("Water motes initialization failed (non-fatal)");
    weather = std::make_unique<Weather>();
    if (!weather->initialize(vkCtx, perFrameSetLayout))
        LOG_WARNING("Weather effect initialization failed (non-fatal)");
    // The ground the weather falls to: the highest of the terrain, the liquid
    // on it and anything standing there, within 200 yards above or below. The
    // buildings are met by a segment straight down from 200 yards up: the first
    // face it crosses, a roof as much as a floor - that is what keeps the rain
    // out of a house. The floor query asked here before looks only a few yards
    // under its start, so from 200 yards up it met no building at all and the
    // rain fell through every roof onto the terrain beneath.
    //
    // The doodads are asked through what was gathered for the 32-yard tile
    // the point is in (M2Renderer::gatherFloorCandidates): their own floor
    // query gathers a 64-yard grid cell for every point, a thousand doodads
    // or more in a town, and the cells a weather change empties number in
    // the thousands. Gathered afresh each second, so a doodad that has come
    // since is missed for no longer than that - and a cell, once asked, is
    // kept by the weather far longer.
    struct GroundTile {
        float zLo = 0.0f, zHi = 0.0f;
        std::vector<uint32_t> doodads;
    };
    struct GroundTiles {
        std::unordered_map<int64_t, GroundTile> tiles;
        std::chrono::steady_clock::time_point gathered{};
    };
    // Not the client's: ours streams the world in after the camera arrives.
    // Where the terrain tile has not come yet the ground is not known, and no
    // drop is made there (HeightCache): the tile brings its buildings and
    // doodads with it, and a cell kept from before would let the rain through
    // a roof that came later. For the same reason whatever comes or goes
    // later - a tile, a building - has its cells asked again (forgetGround).
    struct GroundChanges {
        std::vector<glm::vec4> tiles;
        std::vector<std::pair<glm::vec3, glm::vec3>> buildings;
    };
    auto tiles = std::make_shared<GroundTiles>();
    auto changes = std::make_shared<GroundChanges>();
    weather->setGroundQuery([this, tiles](float x, float y, float z) -> std::optional<float> {
        WOWEE_PROFILE_SCOPE("weather: ground query", Cpu);
        if (terrainManager && !terrainManager->isTileLoadedAt(x, y)) return std::nullopt;
        // The terrain wherever it stands - the hill over a cave stops the drops
        // however high it is - and the highest of the rest within 200 yards of
        // the asking height.
        client_weather::GroundAnswer answer{.askZ = z};
        if (terrainManager) answer.terrain(terrainManager->getHeightAt(x, y));
        if (waterRenderer) answer.inSegment(waterRenderer->getNearestWaterHeightAt(x, y, z, 200.0f));
        if (wmoRenderer) {
            const glm::vec3 top(x, y, z + 200.0f), bottom(x, y, z - 200.0f);
            if (const auto t = wmoRenderer->segmentHit(top, bottom, 0x08))
                answer.inSegment(top.z + (bottom.z - top.z) * *t);
        }
        // The models' collision: their floor query reaches a few yards around
        // where it is asked, so ask it just over the ground found.
        if (m2Renderer && answer.any()) {
            const float h = answer.height;
            constexpr float kTile = 32.0f;
            const int tx = static_cast<int>(std::floor(x / kTile));
            const int ty = static_cast<int>(std::floor(y / kTile));
            const int64_t key = (static_cast<int64_t>(tx) << 32) ^ static_cast<int64_t>(static_cast<uint32_t>(ty));
            const float askZ = h + 8.0f;
            auto [it, fresh] = tiles->tiles.try_emplace(key);
            GroundTile& tile = it->second;
            if (fresh || askZ < tile.zLo || askZ > tile.zHi) {
                tile.zLo = askZ - 400.0f;
                tile.zHi = askZ + 400.0f;
                m2Renderer->gatherFloorCandidates(glm::vec3(tx * kTile, ty * kTile, tile.zLo),
                                                  glm::vec3((tx + 1) * kTile, (ty + 1) * kTile, tile.zHi),
                                                  tile.doodads);
            }
            answer.inSegment(m2Renderer->getFloorHeightAmong(tile.doodads, x, y, askZ));
        }
        return answer.result();
    }, [this, tiles, changes] {
        // What came or went: its cells are asked again, and the doodads
        // gathered for the 32-yard tiles under it are gathered afresh, or a
        // cell asked again within the second would miss what just came.
        auto changed = [&](const glm::vec2& lo, const glm::vec2& hi) {
            weather->forgetGround(glm::vec3(lo, 0.0f), glm::vec3(hi, 0.0f));
            constexpr float kTile = 32.0f;
            for (auto it = tiles->tiles.begin(); it != tiles->tiles.end();) {
                const float tx = static_cast<float>(static_cast<int32_t>(it->first >> 32)) * kTile;
                const float ty = static_cast<float>(static_cast<int32_t>(static_cast<uint32_t>(it->first))) * kTile;
                const bool over = tx <= hi.x && tx + kTile >= lo.x && ty <= hi.y && ty + kTile >= lo.y;
                it = over ? tiles->tiles.erase(it) : std::next(it);
            }
        };
        if (terrainManager) {
            terrainManager->takeGroundChanges(changes->tiles);
            for (const glm::vec4& t : changes->tiles) changed({t.x, t.y}, {t.z, t.w});
        }
        if (wmoRenderer) {
            wmoRenderer->takeChangedBounds(changes->buildings);
            // A yard over: a cell is asked at its centre, a face may reach past it.
            for (const auto& [lo, hi] : changes->buildings)
                changed(glm::vec2(lo) - glm::vec2(1.0f), glm::vec2(hi) + glm::vec2(1.0f));
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - tiles->gathered < std::chrono::seconds(1)) return;
        tiles->tiles.clear();
        tiles->gathered = now;
    });

    lightning = std::make_unique<Lightning>();
    if (!lightning->initialize(vkCtx, perFrameSetLayout))
        LOG_WARNING("Lightning effect initialization failed (non-fatal)");

    swimEffects = std::make_unique<SwimEffects>();
    syncSwimEffectsTargetPass();
    if (!swimEffects->initialize(vkCtx, perFrameSetLayout))
        LOG_WARNING("Swim effect initialization failed (non-fatal)");

    mountDust = std::make_unique<MountDust>();
    if (!mountDust->initialize(vkCtx, perFrameSetLayout))
        LOG_WARNING("Mount dust effect initialization failed (non-fatal)");

    fishingLines_ = std::make_unique<FishingLineRenderer>();
    if (!fishingLines_->initialize(this, vkCtx, perFrameSetLayout))
        LOG_WARNING("Fishing line initialization failed (non-fatal)");

    worldText_ = std::make_unique<WorldTextRenderer>();
    if (!worldText_->initialize(vkCtx, perFrameSetLayout)) {
        LOG_WARNING("World text initialization failed (non-fatal)");
        worldText_.reset();
    }

    levelUpEffect = std::make_unique<LevelUpEffect>();
    lootSparkles_ = std::make_unique<LootSparkles>();

    // Non-fatal like the effects above: a device that cannot build the compute
    // pipeline still gets everything else, and isReady() gates both call sites.
    grassRenderer_ = std::make_unique<GrassRenderer>();
    if (!grassRenderer_->initialize(vkCtx, perFrameSetLayout))
        LOG_WARNING("Grass renderer initialization failed (non-fatal)");
    // The distance setting may have been applied before this existed.
    grassRenderer_->setCullDistance(grassDistance_);

    questGiverMarkers_ = std::make_unique<QuestGiverMarkers>();
    footprintRenderer = std::make_unique<FootprintRenderer>();
    blobShadowRenderer = std::make_unique<BlobShadowRenderer>();

    LOG_INFO("Vulkan sub-renderers initialized (Phase 3)");

    // LightingManager doesn't use GL - initialize for data-only use.
    //
    // Kept by a rebuild after a lost device: it holds nothing of the GPU, and
    // its tables are read from the DBCs by the application, once, after the
    // asset manager exists (Application::initialize).
    if (!lightingManager) lightingManager = std::make_unique<LightingManager>();
    auto* assetManager = core::Application::getInstance().getAssetManager();

    // Create zone manager; enrich music paths from DBC if available
    zoneManager = std::make_unique<game::ZoneManager>();
    zoneManager->initialize();
    if (assetManager) {
        zoneManager->loadAreaTable(assetManager);
    }

    // Audio is now owned by AudioCoordinator (created by Application).
    // Renderer receives AudioCoordinator* via setAudioCoordinator().

    // Create secondary command buffer resources for multithreaded rendering.
    //
    // WOWEE_SINGLE_THREAD_RECORD takes the fallback path instead. That path
    // records the world inline on one thread, which costs CPU time but marks
    // every pass separately - grass included, where the parallel path records
    // grass into the terrain secondary and so reports the two as one number.
    // Running a frame profile both ways says how much of "terrain" is grass,
    // and whether serialising the recording moves the frame time at all.
    if (std::getenv("WOWEE_PASS_ABLATION") != nullptr) {
        passAblation_ = std::make_unique<PassAblation>();
        LOG_WARNING("Pass ablation enabled - ", PassAblation::phaseCount(),
                    " phases over about ",
                    static_cast<int>(passAblation_->expectedRunMs() / 1000.0),
                    "s of being in the world, the first 10s of it settling. Stand "
                    "still outdoors, do not move the camera, and do not quit before "
                    "the table is logged.");
    }

    static const bool forceSingleThread = std::getenv("WOWEE_SINGLE_THREAD_RECORD") != nullptr;
    if (forceSingleThread) {
        LOG_INFO("WOWEE_SINGLE_THREAD_RECORD set - inline recording, one pass per GPU mark");
    } else if (!createSecondaryCommandResources()) {
        LOG_WARNING("Failed to create secondary command buffers - falling back to single-threaded rendering");
    }

    // Create PostProcessPipeline (§4.3 - owns FXAA, FSR 3.1/XeSS and brightness)
    postProcessPipeline_ = std::make_unique<PostProcessPipeline>();
    postProcessPipeline_->initialize(vkCtx);
    // What moves on its own, for the temporal upscaler's motion vectors: the
    // buildings, the doodads, the units, then the liquids' and particles'
    // share of the reactive mask. Called only while the upscaler is on.
    postProcessPipeline_->motionVectors().setRecorder([this](const MotionDrawContext& ctx) {
        if (wmoRenderer) {
            WOWEE_PROFILE_SCOPE("motion vectors: buildings", Cpu);
            wmoRenderer->recordMotion(ctx);
        }
        if (m2Renderer) {
            WOWEE_PROFILE_SCOPE("motion vectors: doodads", Cpu);
            m2Renderer->recordMotion(ctx);
        }
        if (characterRenderer) {
            WOWEE_PROFILE_SCOPE("motion vectors: units", Cpu);
            characterRenderer->recordMotion(ctx);
        }
        if (waterRenderer) {
            WOWEE_PROFILE_SCOPE("motion vectors: liquids", Cpu);
            waterRenderer->recordReactive(ctx);
        }
    });

    // Not fatal: without them the picture is only missing its glow.
    screenEffects_ = std::make_unique<ScreenEffects>();
    if (!screenEffects_->initialize(vkCtx)) {
        LOG_WARNING("Screen effects failed to initialise - glow and the death effect unavailable");
        screenEffects_->shutdown();
        screenEffects_.reset();
    }

    // Not fatal: without them the picture is only missing its rays.
    sunShafts_ = std::make_unique<SunShafts>();
    if (!sunShafts_->initialize(vkCtx)) {
        LOG_WARNING("Sun shafts failed to initialise - sun shafts unavailable");
        sunShafts_->shutdown();
        sunShafts_.reset();
    }

    // Not fatal: without it the option does nothing.
    volumetricLight_ = std::make_unique<VolumetricLight>();
    if (!volumetricLight_->initialize(vkCtx, perFrameSetLayout)) {
        LOG_WARNING("Volumetric light failed to initialise - volumetric light unavailable");
        volumetricLight_->shutdown();
        volumetricLight_.reset();
    } else {
        volumetricLight_->setQuality(volumetric_light::qualityFromIndex(volumetricLightQuality_));
        volumetricLight_->setLampRays(volumetricLightLampRays_);
    }

    // Not fatal either: without it the eye does not adapt.
    eyeAdaptation_ = std::make_unique<EyeAdaptationPass>();
    if (!eyeAdaptation_->initialize(vkCtx)) {
        LOG_WARNING("Eye adaptation failed to initialise - no eye adaptation");
        eyeAdaptation_->shutdown();
        eyeAdaptation_.reset();
    } else {
        setEyeAdaptation(eyeBrighteningPercent_, eyeAdaptSeconds_, eyeSensitivityPercent_);
    }

    // Create render graph and register virtual resources
    renderGraph_ = std::make_unique<RenderGraph>();

    // Create overlay system (selection circle + fullscreen overlay)
    overlaySystem_ = std::make_unique<OverlaySystem>(vkCtx);
    renderGraph_->registerResource("shadow_depth");
    renderGraph_->registerResource("volumetric_fog");
    renderGraph_->registerResource("scene_color");
    renderGraph_->registerResource("scene_depth");
    renderGraph_->registerResource("final_image");

    LOG_INFO("Renderer initialized");
    return true;
}

void Renderer::shutdown() {
    // Once per initialize. A rebuild after a lost device that did not come
    // back leaves this shut down against a context that is gone, and the
    // application's own shutdown then asks again.
    // A screenshot still being written is finished, not cut off.
    for (auto& write : screenshotWrites_) write.wait();
    screenshotWrites_.clear();
    if (!needsShutdown_) return;
    needsShutdown_ = false;
    syncWorldRecording();
    // A recording in progress is finished, not abandoned: the file is only
    // playable once its index is written.
    if (recorder_) stopRecording();

    destroySecondaryCommandResources();

    LOG_DEBUG("Renderer::shutdown - terrainManager stopWorkers...");
    if (terrainManager) {
        terrainManager->stopWorkers();
        LOG_DEBUG("Renderer::shutdown - terrainManager reset...");
        terrainManager.reset();
    }

    LOG_DEBUG("Renderer::shutdown - terrainRenderer...");
    if (terrainRenderer) {
        terrainRenderer->shutdown();
        terrainRenderer.reset();
    }

    LOG_DEBUG("Renderer::shutdown - waterRenderer...");
    if (waterRenderer) {
        waterRenderer->shutdown();
        waterRenderer.reset();
    }

    LOG_DEBUG("Renderer::shutdown - minimap...");
    if (minimap) {
        minimap->shutdown();
        minimap.reset();
    }

    LOG_DEBUG("Renderer::shutdown - worldMap...");
    if (worldMap) {
        worldMap->shutdown();
        worldMap.reset();
    }

    if (sunShafts_) {
        sunShafts_->shutdown();
        sunShafts_.reset();
    }
    if (volumetricLight_) {
        volumetricLight_->shutdown();
        volumetricLight_.reset();
    }
    if (eyeAdaptation_) {
        eyeAdaptation_->shutdown();
        eyeAdaptation_.reset();
    }
    if (screenEffects_) {
        screenEffects_->shutdown();
        screenEffects_.reset();
    }

    if (horizon_) {
        horizon_->shutdown();
        horizon_.reset();
    }
    LOG_DEBUG("Renderer::shutdown - skySystem...");
    if (skySystem) {
        skySystem->shutdown();
        skySystem.reset();
    }

    // Individual sky components are owned by skySystem; just null the aliases
    skybox = nullptr;
    celestial = nullptr;
    starField = nullptr;
    clouds = nullptr;
    lensFlare = nullptr;

    if (weather) {
        waterMotes_.reset();
        weather.reset();
    }

    if (lightning) {
        lightning->shutdown();
        lightning.reset();
    }

    if (swimEffects) {
        swimEffects->shutdown();
        swimEffects.reset();
    }

    // These three used to be left to ~Renderer, which was enough while the
    // only shutdown was the last one: the device was still there when the
    // destructor ran. A rebuild after a lost device runs shutdown and then
    // initialize on this same object, and initialize's assignments would
    // destroy them against a device that has been replaced.
    if (mountDust) {
        mountDust->shutdown();
        mountDust.reset();
    }
    if (screenCapture_) {
        screenCapture_->shutdown();
        screenCapture_.reset();
    }

    if (blobShadowRenderer) {
        blobShadowRenderer->shutdown();
        blobShadowRenderer.reset();
    }
    if (footprintRenderer) {
        footprintRenderer->shutdown();
        footprintRenderer.reset();
    }
    if (fishingLines_) {
        fishingLines_->shutdown();
        fishingLines_.reset();
    }
    if (aimArc_) {
        aimArc_->shutdown();
        aimArc_.reset();
    }
    aimImpactInstances_ = {};
    aimImpactInstancePaths_ = {};
    aimPreview_.reset();
    if (worldText_) {
        worldText_->shutdown();
        worldText_.reset();
    }

    LOG_DEBUG("Renderer::shutdown - characterRenderer...");
    if (characterRenderer) {
        characterRenderer->shutdown();
        characterRenderer.reset();
    }

    // Shutdown AnimationController before renderers it references (§4.2)
    animationController_.reset();

    LOG_DEBUG("Renderer::shutdown - wmoRenderer...");
    if (wmoRenderer) {
        wmoRenderer->shutdown();
        wmoRenderer.reset();
    }

    // Shutdown SpellVisualSystem before M2Renderer (it holds M2Renderer pointer) (§4.4)
    if (spellVisualSystem_) {
        spellVisualSystem_->shutdown();
        spellVisualSystem_.reset();
    }

    if (grassRenderer_) {
        // The whole session in one line, at the end where the bounded log
        // cannot rotate it away before anyone reads it.
        if (grassRebuilds_ > 0) {
            LOG_INFO("Grass session: ", grassRebuilds_, " rebuilds, last population ",
                     grassLastCount_, " blades, ", grassProfiles_.size(),
                     " profiles derived, worst generate ",
                     static_cast<int>(grassWorstGenerateMs_), "ms");
        }
        grassRenderer_->shutdown();
        grassRenderer_.reset();
    }

    LOG_DEBUG("Renderer::shutdown - m2Renderer...");
    if (hizSystem_) {
        hizSystem_->shutdown();
        hizSystem_.reset();
    }
    if (m2Renderer) {
        m2Renderer->shutdown();
        m2Renderer.reset();
    }
    if (skyboxModelRenderer_) {
        skyboxModelRenderer_->shutdown();
        skyboxModelRenderer_.reset();
        skyLayers_.clear();
        loadedSkyModels_.clear();
    }
    if (starsModelRenderer_) {
        starsModelRenderer_->shutdown();
        starsModelRenderer_.reset();
        starsInstanceId_ = 0;
        starsModelTried_ = false;
        starsAlpha_ = 0.0f;
    }

    // Audio shutdown is handled by AudioCoordinator (owned by Application).
    audioCoordinator_ = nullptr;

    // Cleanup selection circle + overlay resources
    if (overlaySystem_) {
        overlaySystem_->cleanup();
        overlaySystem_.reset();
    }

    destroyFrameGenerationCapture();

    // Shutdown post-process pipeline (FXAA and temporal upscaling resources) (§4.3)
    if (postProcessPipeline_) {
        postProcessPipeline_->shutdown();
        postProcessPipeline_.reset();
    }

    // Destroy render graph
    renderGraph_.reset();

    destroyPerFrameResources();

    zoneManager.reset();

    performanceHUD.reset();
    cameraController.reset();
    camera.reset();

    // What still names an instance in the renderers above, which are gone.
    // Nothing of the GPU in these, but every id they hold is now another
    // model's, or nobody's, in the renderers a rebuild makes.
    levelUpEffect.reset();
    lootSparkles_.reset();
    questGiverMarkers_.reset();
    setCharacterFollow(0);
    characterBodyInstance_ = 0;
    activePreviews_.clear();
    blobCasters_.clear();
    selectionCircle_.reset();
    spellTargetCircle_.reset();
    worldDrawnLastFrame_ = false;
    worldDrawnThisFrame_ = false;
    terrainLoaded = false;
    msaaChangePending_ = false;
    // The sky's textures, the footprints and the blob shadows are loaded once
    // per run, by the world's first load, behind cachedAssetManager. A rebuilt
    // renderer has none of them, so the next world load loads them again.
    deferredWorldInitPending_ = false;
    deferredWorldInitStage_ = 0;
    worldGpuAssetsReloadPending_ = cachedAssetManager != nullptr;

    LOG_INFO("Renderer shutdown");
}

float Renderer::startTimeWarp(const time_warp::Args& args) {
    // From the time drawn now, so the light does not jump when it starts.
    float drawn = gameTimeOverride_ >= 0.0f ? std::fmod(gameTimeOverride_, 24.0f) : 12.0f;
    if (lightingManager) drawn = lightingManager->getTimeOfDayHours();
    timeWarp_ = time_warp::start(drawn, args);
    timeWarpStart_ = std::chrono::steady_clock::now();
    return timeWarp_->startHours;
}

void Renderer::registerPreview(CharacterPreview* preview) {
    if (!preview) return;
    auto it = std::find(activePreviews_.begin(), activePreviews_.end(), preview);
    if (it == activePreviews_.end()) {
        activePreviews_.push_back(preview);
    }
}

void Renderer::unregisterPreview(CharacterPreview* preview) {
    auto it = std::find(activePreviews_.begin(), activePreviews_.end(), preview);
    if (it != activePreviews_.end()) {
        activePreviews_.erase(it);
    }
}

void Renderer::registerModelFrame(ModelFrameView* view) {
    if (view && std::find(activeModelFrames_.begin(), activeModelFrames_.end(), view) == activeModelFrames_.end())
        activeModelFrames_.push_back(view);
}

void Renderer::unregisterModelFrame(ModelFrameView* view) {
    activeModelFrames_.erase(std::remove(activeModelFrames_.begin(), activeModelFrames_.end(), view),
                             activeModelFrames_.end());
}

void Renderer::setMsaaSamples(VkSampleCountFlagBits samples) {
    if (!vkCtx) return;

    // Only a device that cannot resolve depth has to choose between the
    // temporal upscaler and multisampling; everywhere else both run. The
    // saved choice is kept either way and re-asserted when the upscaler goes
    // off, by the settings panel.
    if (postProcessPipeline_ && postProcessPipeline_->isTemporalBlockingMsaa() && samples > VK_SAMPLE_COUNT_1_BIT) {
        LOG_WARNING("Multisampling left off: the temporal upscaler is on and this device "
                    "cannot resolve depth");
        return;
    }

    // Clamp to device maximum
    VkSampleCountFlagBits maxSamples = vkCtx->getMaxUsableSampleCount();
    if (samples > maxSamples) samples = maxSamples;

#ifdef WOWEE_MOBILE
    // A phone's GPU memory is the app's RAM, and past its limit the system
    // ends the app (U10): a raise is held to what fits (msaa_memory.hpp).
    if (samples > vkCtx->getMsaaSamples()) {
        const VkExtent2D ext = sceneRenderExtent();
        const bool rt = rtLighting_ && rtLighting_->mode() != RtLighting::Mode::Off;
        const auto fits = static_cast<VkSampleCountFlagBits>(msaa_memory::samplesThatFit(
            static_cast<uint32_t>(samples), static_cast<uint32_t>(vkCtx->getMsaaSamples()), ext.width, ext.height,
            rt, memorySnapshot()));
        if (fits != samples) {
            LOG_WARNING("Multisampling held at ", static_cast<int>(fits), "x of ", static_cast<int>(samples),
                        "x asked for want of memory (", ext.width, "x", ext.height, ")");
            samples = fits;
        }
    }
#endif
    if (samples == vkCtx->getMsaaSamples()) return;

    // Defer to between frames - cannot destroy render pass/framebuffers mid-frame
    pendingMsaaSamples_ = samples;
    msaaChangePending_ = true;
}

void Renderer::applyMsaaChange() {
    VkSampleCountFlagBits samples = pendingMsaaSamples_;
    msaaChangePending_ = false;

    // Only where the upscaler cannot share a multisampled scene - a device
    // with no depth resolve - does a queued change have to fall back to 1x.
    if (samples > VK_SAMPLE_COUNT_1_BIT &&
        postProcessPipeline_ && postProcessPipeline_->isTemporalBlockingMsaa()) {
        samples = VK_SAMPLE_COUNT_1_BIT;
    }

    VkSampleCountFlagBits current = vkCtx->getMsaaSamples();
    if (samples == current) return;

    // Where the freeze goes, step by step (build_step_timer.hpp).
    BuildStepTimer timer("MSAA change to " + std::to_string(static_cast<int>(samples)) + "x");

    // Single GPU wait - all subsequent operations are CPU-side object creation
    ::wowee::rendering::deviceWaitIdle(vkCtx->getDevice());
    timer.step("idle");

    // Set new MSAA and recreate swapchain (render pass, depth, MSAA image, framebuffers)
    vkCtx->setMsaaSamples(samples);
    if (!vkCtx->recreateSwapchain(window->getDrawableWidth(), window->getDrawableHeight())) {
        LOG_ERROR("MSAA change failed - reverting to 1x");
        vkCtx->setMsaaSamples(VK_SAMPLE_COUNT_1_BIT);
        (void)vkCtx->recreateSwapchain(window->getDrawableWidth(), window->getDrawableHeight());
    }
    timer.step("swapchain");

    // Recreate all sub-renderer pipelines (they embed sample count from render pass)
    if (terrainRenderer) terrainRenderer->recreatePipelines();
    timer.step("terrainRenderer");
    if (grassRenderer_) grassRenderer_->recreatePipelines();
    timer.step("grassRenderer");
    if (waterRenderer) {
        waterRenderer->recreatePipelines();
        // Under MSAA the water draws single-sampled in its own pass, after the
        // scene has resolved - it is a large alpha-blended surface whose edges
        // MSAA does nothing for, and drawing it there also keeps it out of its
        // own refraction copy.
        waterRenderer->destroyWater1xResources();
        setupWater1xPass();
    }
    timer.step("water");
    if (wmoRenderer) wmoRenderer->recreatePipelines();
    timer.step("wmoRenderer");
    if (m2Renderer) m2Renderer->recreatePipelines();
    timer.step("m2Renderer");
    if (skyboxModelRenderer_) skyboxModelRenderer_->recreatePipelines();
    timer.step("skyboxModelRenderer");
    if (starsModelRenderer_) starsModelRenderer_->recreatePipelines();
    timer.step("starsModelRenderer");
    if (characterRenderer) characterRenderer->recreatePipelines();
    timer.step("characterRenderer");
    if (footprintRenderer) footprintRenderer->recreatePipelines();
    timer.step("footprintRenderer");
    if (blobShadowRenderer) blobShadowRenderer->recreatePipelines();
    timer.step("blobShadowRenderer");
    if (weather) weather->recreatePipelines();
    timer.step("weather");
    if (waterMotes_) waterMotes_->recreatePipelines();
    timer.step("waterMotes");
    if (lightning) lightning->recreatePipelines();
    timer.step("lightning");
    if (swimEffects) {
        syncSwimEffectsTargetPass();
        swimEffects->recreatePipelines();
    }
    timer.step("swimEffects");
    if (mountDust) mountDust->recreatePipelines();
    timer.step("mountDust");
    if (fishingLines_) fishingLines_->recreatePipelines();
    timer.step("fishingLines");
    if (aimArc_) aimArc_->recreatePipelines();
    timer.step("aimArc");
    if (worldText_) worldText_->recreatePipelines();
    timer.step("worldText");
    if (horizon_) horizon_->recreatePipelines();
    timer.step("horizon");

    // Sky system sub-renderers
    if (skySystem) {
        if (auto* sb = skySystem->getSkybox()) sb->recreatePipelines();
        if (auto* sf = skySystem->getStarField()) sf->recreatePipelines();
        if (auto* ce = skySystem->getCelestial()) ce->recreatePipelines();
        if (auto* cl = skySystem->getClouds()) cl->recreatePipelines();
        if (auto* lf = skySystem->getLensFlare()) lf->recreatePipelines();
    }
    timer.step("sky");

    if (minimap) {
        // After syncSwimEffectsTargetPass above, which is what decides the pass
        // this is built against.
        minimap->recreatePipelines();
    }
    timer.step("minimap");

    // Resize HiZ pyramid (depth format/MSAA may have changed)
    if (hizSystem_) {
        auto ext = vkCtx->getSwapchainExtent();
        if (!hizSystem_->resize(ext.width, ext.height)) {
            LOG_WARNING("HiZ resize failed after MSAA change");
            hizSystem_->shutdown();
            hizSystem_.reset();
        }
    }

    // The ray traced lighting may run at this sample count and not the last
    // (per-sample shading, the G-buffer format's sample counts): the mode
    // asked for, held off or given back.
    setRtLightingMode(rtRequestedMode_);
    timer.step("hiz+rt");

    // Selection circle + overlay + upscaling use lazy init, just destroy them
    if (overlaySystem_) overlaySystem_->recreatePipelines();
    timer.step("overlaySystem");
    if (postProcessPipeline_) postProcessPipeline_->destroyAllResources(); // Will be lazily recreated in beginFrame()
    timer.step("overlay+post");
    // Everything sized from the swapchain was rebuilt above, against the
    // swapchain this change just made.
    swapchainResourcesGeneration_ = vkCtx->swapchainGeneration();

    // ImGui is deliberately not restarted here.
    //
    // It always initialises at one sample into the overlay pass, which is
    // itself always single-sampled and depends only on the swapchain format -
    // so a change of scene anti-aliasing does not change anything ImGui built.
    // Recreating the swapchain produces a new overlay pass handle, but a
    // structurally identical one, and Vulkan requires a pipeline's render pass
    // to be compatible rather than the same object.
    //
    // Tearing the backend down destroyed its descriptor pool, and every UI
    // texture in the client - item and spell icons, raid icons, the talent
    // background, the world map layers, the widget renderer - holds a
    // descriptor set allocated from it. Nothing was told, so the next frame
    // drew with freed descriptors and the GPU was reset: the log shows the
    // swapchain and pipelines rebuilt, then the fence wait failing with
    // VK_ERROR_DEVICE_LOST a fraction of a second later. Applying a saved
    // anti-aliasing setting at startup made that look like a crash on launch.

}

void Renderer::rebuildSwapchainSizedResources() {
    swapchainResourcesGeneration_ = vkCtx->swapchainGeneration();
    // Rebuild water resources that reference swapchain extent/views
    if (waterRenderer) {
        waterRenderer->recreatePipelines();
        waterRenderer->destroyWater1xResources();
        setupWater1xPass();
    }
    // Recreate post-process resources for new swapchain dimensions
    if (postProcessPipeline_) postProcessPipeline_->handleSwapchainResize();
    // Resize HiZ depth pyramid for new swapchain dimensions
    if (hizSystem_) {
        auto ext = vkCtx->getSwapchainExtent();
        if (!hizSystem_->resize(ext.width, ext.height)) {
            LOG_WARNING("HiZ resize failed - disabling occlusion culling");
            hizSystem_->shutdown();
            hizSystem_.reset();
        }
    }
}

void Renderer::beginFrame() {
    ZoneScopedN("Renderer::beginFrame");
    // Set by renderWorld for its frame (worldTextPlace_).
    worldTextPlace_ = WorldTextPlace::None;
    worldTextPlaceBeforeLiquid_ = WorldTextPlace::None;
    // A world still pending here belongs to a frame that never reached
    // endFrame - an exception out of the interface, say. Its command buffer
    // is not going to be submitted; only its worker has to be waited for.
    if (pendingWorld_.pending) {
        LOG_WARNING("renderWorld was never finished; dropping its recording");
        pendingWorld_.pending = false;
    }
    // The same for a shadow pass planned and never recorded: its prologue is
    // reset with the rest of the slot below.
    shadowPlan_.pending = false;
    { WOWEE_PROFILE_SCOPE("beginFrame: join last frame's recording", Cpu);
    syncWorldRecording();
    }
    if (!vkCtx) return;
    if (vkCtx->isDeviceLost()) return;

    // The ablation's clock. Top of one frame to the top of the next is the
    // frame's whole wall time, which is the number a pass has to move to be
    // worth anything - a pass that gets cheaper while the frame does not has
    // not been paid for.
    if (passAblation_) {
        const auto now = std::chrono::steady_clock::now();
        // Only frames that drew the world. A frame of character select costs
        // five milliseconds and a frame with a zone streaming into it costs a
        // hundred and twenty, and the first run of this walked its baseline
        // through the former and its terrain phase through the latter - it
        // reported that terrain was worth minus 110 milliseconds.
        if (worldDrawnLastFrame_ && lastFrameStart_.time_since_epoch().count() != 0) {
            const bool wasSettling = passAblation_->settling();
            const AblationPass before = passAblation_->current();
            passAblation_->frame(std::chrono::duration<double, std::milli>(
                now - lastFrameStart_).count());
            // Say where it has got to. A run is the better part of a minute of
            // standing still and the first one silently went eight phases deep
            // before it was quit, with no way to tell it had started.
            if (passAblation_->running() &&
                (passAblation_->current() != before || (wasSettling && !passAblation_->settling()))) {
                LOG_WARNING("Pass ablation ", passAblation_->phaseNumber(), "/",
                            PassAblation::phaseCount(), ": ",
                            ablationPassName(passAblation_->current()),
                            passAblation_->current() == AblationPass::None ? "" : " off");
            }
        }
        lastFrameStart_ = now;
        worldDrawnLastFrame_ = false;
        if (!passAblation_->running() && !passAblationReported_) {
            passAblationReported_ = true;
            // Headed by the settings it ran under, so a table sent from a phone
            // says what it measured.
            passAblationReportText_ = "Settings: " + qualitySummary() + "\n" + passAblation_->report();
            LOG_WARNING(passAblationReportText_);
        }
    }

    // The settings in force, said whenever they change (looked at every two
    // seconds): a warnings-only log from a phone then says what the run was
    // measured under without anyone typing /perf.
    {
        const auto now = std::chrono::steady_clock::now();
        if (now - lastQualitySummaryCheck_ > std::chrono::seconds(2)) {
            lastQualitySummaryCheck_ = now;
            std::string summary = qualitySummary();
            if (summary != lastQualitySummary_) {
                LOG_WARNING("Settings in force: ", summary);
                lastQualitySummary_ = std::move(summary);
            }
        }
    }

    worldDrawnThisFrame_ = false;

    // Nothing is drawn while the window has no area, and nothing sized from
    // the swapchain is rebuilt. A minimised window on Windows has a 0x0
    // surface, and rebuilding at that size failed every target from the depth
    // buffer to FXAA's scene colour and then faulted on the next frame. The
    // frame is skipped instead - currentCmd stays null, which every recording
    // path already treats as "no frame", the same as an out-of-date acquire -
    // while the caller keeps pumping events, so the window can come back.
    // Anything queued (an MSAA change, a swapchain marked dirty) waits for it.
    // After the ablation's clock, so the time spent minimised is not counted
    // against the first frame drawn afterwards.
#ifdef WOWEE_VR
    // Off in the headset: the upscalers (their history would be the other
    // eye's, at a jitter it was not rendered with) and the sun shafts (a
    // screen-space effect that lands in a different place in each eye).
    //
    // The ray traced lighting stays as the player set it. Each eye is a whole
    // frame of its own, so its G-buffer, depth, trace and apply are that
    // eye's, with that eye's matrices. Its temporal history is the other
    // slot's - the other eye's, one frame earlier - and it is reprojected
    // through that eye's own view-projection (prevViewProj_), which is
    // exactly the reuse a camera moving by the distance between the eyes
    // would get. The eyes alternate slots strictly in the world (two frames
    // to each headset frame), so the history is always the frame right
    // before, as RtLighting requires.
    sunShaftsEnabled_ = false;
    // The minimap's display pipeline, built for the panel's pass, once for
    // each minimap there is (one is made with each world's renderers).
    if (minimap && gVrMinimapBuiltFor != minimap.get() && vkCtx->getOverlayRenderPass() != VK_NULL_HANDLE) {
        ::wowee::rendering::deviceWaitIdle(vkCtx->getDevice());
        minimap->setTargetPass(vkCtx->getOverlayRenderPass(), VK_SAMPLE_COUNT_1_BIT);
        minimap->recreatePipelines();
        gVrMinimapBuiltFor = minimap.get();
    }
    if (postProcessPipeline_ && postProcessPipeline_->isTemporalUpscalingEnabled()) setTemporalUpscalingEnabled(false);
#else
    if (!window->hasDrawableArea()) return;
#endif

    // Apply deferred MSAA change between frames (before any rendering state is used)
    // Not onto a surface with no area: the rebuild would refuse it, and a
    // refused rebuild reads to applyMsaaChange as the change having failed -
    // which reverts the player's setting to 1x. Left pending, it applies when
    // the surface comes back.
    if (msaaChangePending_ && vkCtx->surfaceHasArea()) {
        applyMsaaChange();
        // The rebuild destroys and remakes the swapchain, every render pass and
        // every pipeline. The frame slots are left mid-cycle by it, and the
        // next frame would reset a fence and re-record a command buffer the
        // GPU has not finished with - which is what validation reports and the
        // driver answers by losing the device.
        if (vkCtx) vkCtx->resetFrameSyncState();
    }

    // A shadow resolution change remakes the maps the per-frame sets and the
    // fog's sets bind. Between frames for the same reason as the fog below,
    // and before it, so a fog rebuild in the same frame binds the new views.
    applyPendingShadowMapSize();

    // A fog quality change builds or frees its volumes, which the per-frame
    // sets bind - so between frames, before this one's set is used.
    if (volumetricFog_ && volumetricFog_->applyPendingQuality()) writeFogVolumeBindings();

    // Retire finished upload batches every frame.
    //
    // This was polled only from the terrain manager, so batches submitted by
    // anything else retired only while terrain happened to be streaming. A
    // rebuild reported 1423 submitted against 1241 retired - 182 outstanding,
    // each holding a fence, a command buffer and its staging buffers. With
    // FrameXML uploading hundreds of textures the backlog is much larger than
    // it was, and nothing bounded it.
    if (vkCtx) vkCtx->pollUploadBatches();

    // Post-process resource management (§4.3 - delegates to PostProcessPipeline)
    if (postProcessPipeline_) postProcessPipeline_->manageResources();

    // The target that call may have just created or destroyed decides where
    // the water draws, and with it where the spray and the minimap go. Asked
    // again here, after the answer can have changed, rather than only at the
    // anti-aliasing rebuild that runs before the target exists.
    refreshSwimEffectsPass();

    // Handle swapchain recreation if needed
    if (vkCtx->isSwapchainDirty()) {
        // Skip recreation while window is minimized (0×0 extent is a Vulkan spec violation)
        // Pixels, like the extent below: a window with a surface behind it is
        // never rebuilt from the size the desktop places it at.
        //
        // The drawable size holds the last real size through a minimise, so
        // it never answers zero here; the surface is asked as well, because
        // it can be 0x0 while SDL still reports a size - a window something
        // has hidden for a moment, as a screenshot tool does.
#ifndef WOWEE_VR
        if (window->getDrawableWidth() == 0 || window->getDrawableHeight() == 0) return;
        if (!vkCtx->surfaceHasArea()) return;
#endif
        // Nothing below is rebuilt against a swapchain that did not come back.
        // It stays dirty and the next frame tries again; resizing the post
        // effects at a size that failed is what disabled FXAA for good.
        if (!vkCtx->recreateSwapchain(window->getDrawableWidth(), window->getDrawableHeight())) return;
    }
    // Everything holding views of the swapchain or sized from it, for whichever
    // rebuild happened since they were made - this one, or one the loading
    // screen made while the world was loading, which nothing here was told of.
    if (swapchainResourcesGeneration_ != vkCtx->swapchainGeneration()) {
        rebuildSwapchainSizedResources();
    }

    // Between frames, so a resize of the ray traced lighting's images can wait
    // for the device and rewrite both slots' sets.
    rtMemoryGuard();
    if (rtLighting_ && rtLighting_->prepare(sceneRenderExtent(), vkCtx->getMsaaSamples())) {
        writeRtLightingBindings();
    }

    // Acquire swapchain image and begin command buffer
    { WOWEE_PROFILE_SCOPE("beginFrame: acquire", Cpu);
    currentCmd = vkCtx->beginFrame(currentImageIndex);
    }
    if (currentCmd == VK_NULL_HANDLE) {
        // Swapchain out of date, will retry next frame
        return;
    }

    // This slot's fence has just been waited on, so a frame it copied for the
    // recording two frames ago is complete.
    { WOWEE_PROFILE_SCOPE("beginFrame: collect recorded frame", Cpu);
    collectRecordedFrame();
    }

    // The same fence finished the sun's occlusion query this slot asked two
    // frames ago (Celestial::renderSunQuery); update() eases toward it.
    if (skySystem && skySystem->getCelestial()) {
        const Celestial::BodyVisibility seen = skySystem->getCelestial()->readVisibility(vkCtx->getCurrentFrame());
        sunQueryVisibility_ = seen.sun;
        moonQueryVisibility_ = seen.moon;
    }

    // The temporal upscaler's jitter (§4.3 - delegates to PostProcessPipeline)
    if (postProcessPipeline_ && camera) postProcessPipeline_->applyJitter(camera.get());

    // Whether the scene draws through the ray traced lighting's G-buffer pass
    // this frame (docs/deferred_rt_design.md): the lighting is on and ready,
    // and the scene's own colour and depth views are there to draw into.
    rtDeferredThisFrame_ = false;
    ++rtUnitFrame_;
    gbufferPhaseOpen_ = false;
    gbufferFramebuffer_ = VK_NULL_HANDLE;
    if (rtLighting_) {
        // Its framebuffers and depth view are found by the scene's handles,
        // which a rebuild of the targets can give out again for new images:
        // FXAA switched off and on under MSAA handed back both views at their
        // old values, and the framebuffer made over the destroyed targets was
        // found by them. Told of every rebuild, it makes them again instead.
        const uint64_t ppGen = postProcessPipeline_ ? postProcessPipeline_->targetsGeneration() : 0;
        rtLighting_->setSceneTargetsGeneration((vkCtx->swapchainGeneration() << 32) ^ ppGen);
    }
    if (rtLighting_ && rtLighting_->ready() && camera) {
        VkImageView colour = VK_NULL_HANDLE;
        VkImageView depth = VK_NULL_HANDLE;
        VkImage depthImage = VK_NULL_HANDLE;
        const bool offscreen = postProcessPipeline_ && postProcessPipeline_->getSceneFramebuffer() != VK_NULL_HANDLE;
        if (offscreen) {
            postProcessPipeline_->getSceneAttachments(colour, depth, depthImage);
        } else if (currentImageIndex < vkCtx->getSwapchainImageViews().size()) {
            colour = vkCtx->getMsaaSamples() > VK_SAMPLE_COUNT_1_BIT
                         ? vkCtx->getMsaaColorImageView() : vkCtx->getSwapchainImageViews()[currentImageIndex];
            depth = vkCtx->getDepthImageView();
            depthImage = vkCtx->getDepthImage();
        }
        gbufferFramebuffer_ = rtLighting_->gbufferFramebuffer(colour, depth);
        rtDeferredThisFrame_ = gbufferFramebuffer_ != VK_NULL_HANDLE;
        rtSceneColour_ = colour;
        rtSceneDepth_ = depthImage;
    }
    if (characterRenderer) characterRenderer->expectRtSeeThroughLights(rtDeferredThisFrame_);

    // Compute fresh shadow matrix BEFORE UBO update so shaders get current-frame data.
    lightSpaceMatrix = computeLightSpaceMatrix();

    // Update per-frame UBO with current camera/lighting state
    { WOWEE_PROFILE_SCOPE("beginFrame: per-frame data", Cpu);
    updatePerFrameUBO();
    }

    // The shadow pass, planned now and recorded later into the prologue (see
    // planShadowPass). Before anything else marks the frame: its timestamps
    // are reserved here so that they read back in the order they execute,
    // and the prologue executes ahead of everything this buffer records.
    { WOWEE_PROFILE_SCOPE("beginFrame: plan shadows", Cpu);
    planShadowPass();
    }

    // Grass culls here too, for the same reason: a dispatch has to be recorded
    // outside a render pass. Unlike the M2 path nothing reads the result back -
    // the count it produces is consumed by the indirect draw on the GPU.
    if (grassRenderer_ && camera && vkCtx) {
        { WOWEE_PROFILE_SCOPE("beginFrame: grass population", Cpu);
        updateGrassPopulation();
        }
        grassRenderer_->reportCullResult();
        grassRenderer_->dispatchCull(currentCmd, vkCtx->getCurrentFrame(), *camera,
                                     characterPosition);
        vkCtx->gpuMark(currentCmd, "grass cull (compute)");
    }

    // --- Off-screen pre-passes ---
    // Build frame graph: registers pre-passes as graph nodes with dependencies.
    // compile() topologically sorts; execute() runs them with auto barriers.
    { WOWEE_PROFILE_SCOPE("beginFrame: frame graph", Cpu);
    buildFrameGraph(nullptr);
    }
    if (renderGraph_) {
        renderGraph_->execute(currentCmd);
    }

    // --- Begin render pass ---
    // Select framebuffer: PP off-screen target or swapchain (§4.3 - PostProcessPipeline)
    VkRenderPassBeginInfo rpInfo{};
    rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpInfo.renderPass = vkCtx->getImGuiRenderPass();

    VkExtent2D renderExtent;
    VkFramebuffer ppFB = postProcessPipeline_ ? postProcessPipeline_->getSceneFramebuffer() : VK_NULL_HANDLE;
    if (ppFB != VK_NULL_HANDLE) {
        rpInfo.framebuffer = ppFB;
        renderExtent = postProcessPipeline_->getSceneRenderExtent();
    } else {
        rpInfo.framebuffer = vkCtx->getSwapchainFramebuffers()[currentImageIndex];
        renderExtent = vkCtx->getSwapchainExtent();
    }

    rpInfo.renderArea.offset = {.x = 0, .y = 0};
    rpInfo.renderArea.extent = renderExtent;

    // Clear values must match attachment count: 2 (no MSAA), 3 (MSAA), or 4 (MSAA+depth resolve)
    VkClearValue clearValues[4]{};
    clearValues[0].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
    clearValues[1].depthStencil = {.depth = depth::kFar, .stencil = 0};
    clearValues[2].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
    clearValues[3].depthStencil = {.depth = depth::kFar, .stencil = 0};
    bool msaaOn = (vkCtx->getMsaaSamples() > VK_SAMPLE_COUNT_1_BIT);
    if (msaaOn) {
        bool depthRes = (vkCtx->getDepthResolveImageView() != VK_NULL_HANDLE);
        rpInfo.clearValueCount = depthRes ? 4 : 3;
    } else {
        rpInfo.clearValueCount = 2;
    }
    rpInfo.pClearValues = clearValues;

    // The water reads this frame's scene, so a scene that cannot hand over to a
    // pass of the water's own is closed under it (cutSceneForWater).
    sceneCutPending_ = msaaOn && !waterDrawsInContinuePass() && waterRenderer && waterRenderer->isRefractionEnabled() &&
                       vkCtx->getSceneCutOpenRenderPass() != VK_NULL_HANDLE;
    if (sceneCutPending_) rpInfo.renderPass = vkCtx->getSceneCutOpenRenderPass();

    // Cache render pass state for secondary command buffer inheritance
    activeRenderPass_ = rpInfo.renderPass;
    activeFramebuffer_ = rpInfo.framebuffer;
    activeRenderExtent_ = renderExtent;

    VkSubpassContents subpassMode = parallelRecordingEnabled_
        ? VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS
        : VK_SUBPASS_CONTENTS_INLINE;
    // The sun's occlusion query is asked in the scene pass; its reset has
    // to come before, outside any pass.
    if (skySystem && skySystem->getCelestial()) {
        skySystem->getCelestial()->resetSunQuery(currentCmd, vkCtx->getCurrentFrame());
    }
    // With the ray traced lighting the frame begins in its G-buffer pass,
    // over the same colour and depth, cleared alike, and the G-buffer cleared
    // to no surface. leaveGbufferPhase resumes the scene pass above, which
    // everything after the opaque phase inherits.
    if (rtDeferredThisFrame_) {
        VkRenderPassBeginInfo gbInfo = rpInfo;
        gbInfo.renderPass = vkCtx->getGbufferRenderPass();
        gbInfo.framebuffer = gbufferFramebuffer_;
        VkClearValue gbClear[4]{};
        gbClear[0] = clearValues[0];
        gbClear[1] = clearValues[1];
        gbInfo.clearValueCount = 4;
        gbInfo.pClearValues = gbClear;
        vkCmdBeginRenderPass(currentCmd, &gbInfo, subpassMode);
        gbufferPhaseOpen_ = true;
    } else {
        vkCmdBeginRenderPass(currentCmd, &rpInfo, subpassMode);
    }

    if (!parallelRecordingEnabled_) {
        // Fallback: set dynamic viewport and scissor on primary (inline mode)
        VkViewport viewport{};
        viewport.width = static_cast<float>(renderExtent.width);
        viewport.height = static_cast<float>(renderExtent.height);
        viewport.maxDepth = 1.0f;
        vkCmdSetViewport(currentCmd, 0, 1, &viewport);

        VkRect2D scissor{};
        scissor.extent = renderExtent;
        vkCmdSetScissor(currentCmd, 0, 1, &scissor);
    }
}

void Renderer::endFrame() {
    ZoneScopedN("Renderer::endFrame");
    // Normally already done by the caller, which times it as its own stage.
    // It joins the shadow worker too.
    finishRenderWorld();
    if (!vkCtx || currentCmd == VK_NULL_HANDLE) {
        shadowPlan_.pending = false;
        return;
    }
    // A shadow pass no worker took - no world this frame, or the world drawn
    // inline - is recorded here, before the prologue it goes into is ended.
    flushShadowPass();

    // A frame begun in the ray traced lighting's G-buffer pass whose world was
    // never drawn: into the scene pass all the same, where the post-processing
    // and the resolve expect it.
    leaveGbufferPhase();

    logViewDistanceDiag();

    // Post-process execution (§4.3 - delegates to PostProcessPipeline). Whether
    // it swapped the scene pass for an INLINE one no longer matters to the
    // caller: the UI is drawn in the overlay pass, which this function opens
    // itself once whichever pass is current has been closed.
    bool postProcessed = false;
    // Under FSR 3 frame generation the interface goes into an image of its
    // own, which AMD's swap chain lays over every frame it shows.
    const bool frameGenerationUi = vkCtx->frameGenerationLive() &&
                                   vkCtx->frameGenerationUiFramebuffer() != VK_NULL_HANDLE;
    // Under frame generation, the frame without the names over heads kept
    // for the in-between frames (VkContext::frameGenerationHudlessImage).
    bool hudlessThisFrame = false;
    if (postProcessPipeline_ && postProcessPipeline_->motionVectorsActive()) {
        MotionVectorPass& motion = postProcessPipeline_->motionVectors();
        motion.setPerFrameSet(perFrameDescSets[vkCtx->getCurrentFrame()]);
        // A loading screen's frames break the history as a teleport does.
        const auto* loader = core::Application::getInstance().getWorldLoader();
        if ((loader && loader->isWorldEntryUnderway()) || core::Application::getInstance().loadingScreenUp()) {
            motion.requestReset();
        }
    }
    if (postProcessPipeline_) {
        // True when it closed the scene pass and opened its own output pass,
        // which is when there is something of its own to mark - and a pass
        // the primary may record into. Otherwise the scene pass, perhaps one
        // that takes only secondaries, is still open.
        const bool namesHere = worldTextPlace_ == WorldTextPlace::AfterUpscale && worldText_ && camera;
        const auto drawNames = [this](VkCommandBuffer cmd) {
            worldText_->renderAfterUpscale(cmd, perFrameDescSets[vkCtx->getCurrentFrame()],
                                           postProcessPipeline_->upscalerSceneDepthView(),
                                           postProcessPipeline_->upscalerRenderExtent(),
                                           vkCtx->getSwapchainExtent(), camera->getUnjitteredProjectionMatrix());
        };
        // With no upscaler running (frame generation's plain path) and FXAA
        // on, the names go in before FXAA, as with the temporal path off;
        // the copy without them gets the same FXAA.
        if (namesHere) {
            postProcessPipeline_->setNamesBeforeFxaa(
                drawNames, frameGenerationUi ? vkCtx->frameGenerationHudlessImage() : VK_NULL_HANDLE,
                frameGenerationUi ? vkCtx->frameGenerationHudlessFramebuffer() : VK_NULL_HANDLE);
        }
        if (postProcessPipeline_->executePostProcessing(
                currentCmd, currentImageIndex, camera.get(), lastDeltaTime_)) {
            postProcessed = true;
            if (vkCtx) vkCtx->gpuMark(currentCmd, "post-process output (FXAA / upscaler sharpen)");
            // The names over heads, over the upscaler's output at the
            // display's resolution: in its scene they would be drawn small
            // and jittered and smeared by it (WorldTextRenderer). Under
            // frame generation the same, into the frame, the screen effects
            // then drawn over them as without it; the frame as
            // it stands before them is kept, and the in-between frames are
            // made from that with the effects drawn over it too, the names
            // taken into them from the drawn frame unmoved.
            if (postProcessPipeline_->namesWentBeforeFxaa()) {
                hudlessThisFrame = frameGenerationUi && postProcessPipeline_->frameWithoutNamesMade();
            } else if (namesHere) {
                hudlessThisFrame = frameGenerationUi && keepFrameWithoutNames();
                drawNames(currentCmd);
                vkCtx->gpuMark(currentCmd, "names over heads (after the upscaler)");
            }
        }
    }

    // The scene is complete: close its pass so the water refraction copy can run
    // (a copy is illegal inside a render pass), then draw the UI in the overlay
    // pass. Capturing after the UI instead is what refracted the interface into
    // the water. The overlay pass is single-sampled and colour-only, which is
    // also why the UI costs the same here whatever MSAA the scene uses.
    vkCmdEndRenderPass(currentCmd);
    // The scene's own store and resolve, when no post-processing took the
    // pass over and marked its end itself.
    if (vkCtx && !postProcessed) vkCtx->gpuMark(currentCmd, "scene pass end (store / resolve)");

    // After the scene's passes, before the overlay pass that shows them.
    recordPreviewComposites();

    // The picture is finished and out of every pass that drew it: the one
    // point where the shafts can copy it down, before the overlay pass opens.
    recordScreenEffects();
    if (vkCtx) vkCtx->gpuMark(currentCmd, "screen effects");
    recordSunShafts();
    if (vkCtx) vkCtx->gpuMark(currentCmd, "sun shafts");
    recordVolumetricLight();
    if (vkCtx) vkCtx->gpuMark(currentCmd, "volumetric light");
    recordEyeAdaptation();

    const auto& overlayFbs = vkCtx->getOverlayFramebuffers();
    if (vkCtx->getOverlayRenderPass() != VK_NULL_HANDLE && currentImageIndex < overlayFbs.size()) {
        VkRenderPassBeginInfo overlayRp{};
        overlayRp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        overlayRp.renderPass = vkCtx->getOverlayRenderPass();
        overlayRp.framebuffer = overlayFbs[currentImageIndex];
        overlayRp.renderArea.extent = vkCtx->getSwapchainExtent();
        vkCmdBeginRenderPass(currentCmd, &overlayRp, VK_SUBPASS_CONTENTS_INLINE);

        VkExtent2D ext = vkCtx->getSwapchainExtent();
        VkViewport vp{};
        vp.width = static_cast<float>(ext.width);
        vp.height = static_cast<float>(ext.height);
        vp.maxDepth = 1.0f;
        vkCmdSetViewport(currentCmd, 0, 1, &vp);
        VkRect2D sc{};
        sc.extent = ext;
        vkCmdSetScissor(currentCmd, 0, 1, &sc);

        // Under the interface, over everything else: the frame redrawn with
        // the glow and death passes, then the shafts screened over it.
        if (screenEffects_) screenEffects_->composite(currentCmd, vkCtx->getCurrentFrame());
        if (sunShafts_) sunShafts_->composite(currentCmd, vkCtx->getCurrentFrame());
        // The debug view "VL only" is drawn after the eye's exposure instead,
        // so it shows the light as it is.
        if (volumetricLight_ && !volumetricLight_->debugViewDrawn(vkCtx->getCurrentFrame())) {
            volumetricLight_->composite(currentCmd, vkCtx->getCurrentFrame());
        }
        vkCtx->gpuMark(currentCmd, "effects composite");
        // The eye's exposure over all of it, the interface left out. It is
        // not a plain multiply - white times an exposure under one is grey,
        // and the clipped sky round a low sun was a grey disc - so the frame
        // as it now stands is copied, its clipped white marked, and redrawn
        // with the exposure let go round that (eye_adaptation_pass.hpp): the
        // overlay pass is ended for the copy and begun again. Only while
        // there is an exposure other than one.
        if (eyeAdaptation_ && eyeAdaptation_->wantsComposite()) {
            const auto& images = vkCtx->getSwapchainImages();
            vkCmdEndRenderPass(currentCmd);
            // The scene's depth tells it the sky, whose clipped white alone
            // is let go (eye_adaptation.hpp) - as the sun shafts read it.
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
            const bool copied = eyeAdaptation_->prepareComposite(
                currentCmd, vkCtx->getCurrentFrame(),
                currentImageIndex < images.size() ? images[currentImageIndex] : VK_NULL_HANDLE, ext, depth);
            vkCmdBeginRenderPass(currentCmd, &overlayRp, VK_SUBPASS_CONTENTS_INLINE);
            vkCmdSetViewport(currentCmd, 0, 1, &vp);
            vkCmdSetScissor(currentCmd, 0, 1, &sc);
            if (copied) eyeAdaptation_->composite(currentCmd, vkCtx->getCurrentFrame());
            vkCtx->gpuMark(currentCmd, "eye adaptation composite");
        }
        // The volumetric light's debug view over black, under the interface
        // (and the minimap drawn here) - VolumetricLight::composite.
        if (volumetricLight_ && volumetricLight_->debugViewDrawn(vkCtx->getCurrentFrame())) {
            volumetricLight_->composite(currentCmd, vkCtx->getCurrentFrame());
        }
        // The motion vectors or the reactive mask in place of the picture, to
        // be checked by eye (WOWEE_MOTION_DEBUG): after the eye's exposure,
        // so the colours are the vectors' own.
        if (postProcessPipeline_ && postProcessPipeline_->motionVectorsActive() &&
            MotionVectorPass::debugMode() > 0) {
            postProcessPipeline_->motionVectors().drawDebug(currentCmd, vkCtx->getOverlayRenderPass(), ext);
        }

        // After the water's capture of the finished frame, or the traced
        // water mirrors the map as a disc in the pond. Under the whole
        // interface only where no Minimap frame put it in its own place in
        // the interface's order (drawMinimapInInterface).
        if (frameGenerationUi) {
            // The frame is complete; the interface from here on is drawn
            // into its own image, cleared to nothing.
            vkCmdEndRenderPass(currentCmd);
            vkCtx->frameGenerationUiBarrier(currentCmd, true);
            VkRenderPassBeginInfo uiRp{};
            uiRp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            uiRp.renderPass = vkCtx->frameGenerationUiPass(false);
            uiRp.framebuffer = vkCtx->frameGenerationUiFramebuffer();
            uiRp.renderArea.extent = ext;
            VkClearValue nothing{};
            uiRp.clearValueCount = 1;
            uiRp.pClearValues = &nothing;
            vkCmdBeginRenderPass(currentCmd, &uiRp, VK_SUBPASS_CONTENTS_INLINE);
            vkCmdSetViewport(currentCmd, 0, 1, &vp);
            vkCmdSetScissor(currentCmd, 0, 1, &sc);
        }

        if (minimapDrawsInOverlay_ && !minimapQueuedInInterface_) renderMinimapOverlay(currentCmd);

        // ImGui's pipelines are built against the overlay pass, so it always
        // records inline here rather than into a scene-pass secondary buffer.
        {
            WOWEE_PROFILE_SCOPE("record interface (ImGui)", Cpu);
#ifndef WOWEE_VR
            updateImGuiTextures(ImGui::GetDrawData());
            setImGuiBlendLayer(frameGenerationUi);
            ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), currentCmd);
            setImGuiBlendLayer(false);
#endif
        }
        minimapQueuedInInterface_ = false;
        vkCmdEndRenderPass(currentCmd);
        if (frameGenerationUi) {
            vkCtx->frameGenerationUiBarrier(currentCmd, false);
            vkCtx->noteFrameGenerationUiDrawn();
        }
        if (vkCtx) vkCtx->gpuMark(currentCmd, "interface (ImGui)");
        if (hudlessThisFrame) drawEffectsOverFrameWithoutNames();
    } else {
        LOG_ERROR("Overlay render pass missing - UI not drawn this frame");
    }

    // Water now renders in the main pass (renderWorld), no separate 1x pass needed.

    if (afterInterface_) afterInterface_(currentCmd);

    // Under frame generation the frame with its interface, for what reads it.
    if (frameGenerationUi && (!frameReadRequests_.empty() || (recorder_ && recorder_->isRecording()))) {
        composeFrameGenerationCapture();
    }
    // Last, so the recording holds everything the player sees - and then the
    // recording dot, which it does not.
    recordScreenCapture();
    if (afterInterface_ || recorder_) vkCtx->gpuMark(currentCmd, "capture / after interface");
    // A screenshot or the MCP's picture of this frame, while its image is
    // still its own (requestFrameRead).
    recordFrameRead();

    // Submit and present
#ifdef WOWEE_VR
    vr::Runtime::get().setPanelUnderlay([this](VkCommandBuffer panelCmd) {
        gVrMinimapIntoPanel = true;
        renderMinimapOverlay(panelCmd);
        gVrMinimapIntoPanel = false;
    });
    if (currentImageIndex < vkCtx->getSwapchainImages().size()) {
        vr::Runtime::get().recordAfterFrame(currentCmd, vkCtx->getSwapchainImages()[currentImageIndex]);
    }
#endif
    vkCtx->endFrame(currentCmd, currentImageIndex);
    currentCmd = VK_NULL_HANDLE;
    finishFrameRead();
}

void Renderer::abandonFrame() {
    // The workers first: they record into this frame's buffers.
    try {
        syncWorldRecording();
    } catch (const std::exception& e) {
        LOG_ERROR("Abandoned frame: a world worker failed too: ", e.what());
    }
    pendingWorld_.pending = false;
    shadowPlan_.pending = false;
    dropFrameRead();
    if (!vkCtx || currentCmd == VK_NULL_HANDLE) return;
    vkCtx->endAbandonedFrame(currentCmd, currentImageIndex);
    currentCmd = VK_NULL_HANDLE;
}

void Renderer::setCharacterFollow(uint32_t instanceId) {
    characterInstanceId = instanceId;
    if (cameraController && instanceId > 0) {
        cameraController->setFollowTarget(&characterPosition);
    }
}

bool Renderer::startRecording(const std::string& path, std::string& error) {
    if (recorder_ && recorder_->isRecording()) {
        error = "already recording";
        return false;
    }
    if (!vkCtx) {
        error = "there is no renderer to record from";
        return false;
    }
    if (!core::ScreenRecorder::compiledIn()) {
        error = "this build was made without FFmpeg 5.1 or later, which recording needs";
        return false;
    }
    const VkExtent2D extent = vkCtx->getSwapchainExtent();
    const core::RecordingSize size = core::recordingFrameSize(extent.width, extent.height);
    auto capture = std::make_unique<ScreenCapture>();
    if (!capture->initialize(vkCtx, size.width, size.height)) {
        capture->shutdown();
        error = "could not set up reading frames back from the GPU";
        return false;
    }
    auto recorder = std::make_unique<core::ScreenRecorder>();
    if (!recorder->start(path, size, error)) {
        capture->shutdown();
        return false;
    }
    screenCapture_ = std::move(capture);
    recorder_ = std::move(recorder);
    recordingFailure_.clear();
    return true;
}

core::ScreenRecorder::Stats Renderer::stopRecording() {
    core::ScreenRecorder::Stats stats;
    if (!recorder_) return stats;
    // The frames still on the GPU are finished and handed over, oldest first,
    // so the file ends where the recording did rather than two frames short.
    if (vkCtx && screenCapture_) {
        ::wowee::rendering::deviceWaitIdle(vkCtx->getDevice());
        ScreenCapture::Ready ready[2] = {screenCapture_->collect(0), screenCapture_->collect(1)};
        if (ready[0].valid && ready[1].valid && ready[1].pts < ready[0].pts) std::swap(ready[0], ready[1]);
        ScreenCapture* capture = screenCapture_.get();
        for (const auto& r : ready) {
            if (!r.valid) continue;
            const uint32_t buffer = r.buffer;
            recorder_->submit({.bgra = r.bgra, .stride = r.stride, .pts = r.pts,
                               .release = [capture, buffer] { capture->release(buffer); }});
        }
    }
    // The recorder first: its thread holds readback buffers until it is done.
    stats = recorder_->stop();
    recorder_.reset();
    if (screenCapture_) {
        screenCapture_->shutdown();
        screenCapture_.reset();
    }
    return stats;
}

bool Renderer::isRecording() const {
    return recorder_ && recorder_->isRecording();
}

std::string Renderer::takeRecordingFailure() {
    std::string failure;
    failure.swap(recordingFailure_);
    return failure;
}

void Renderer::collectRecordedFrame() {
    if (!recorder_ || !screenCapture_ || !vkCtx) return;
    const ScreenCapture::Ready ready = screenCapture_->collect(vkCtx->getCurrentFrame());
    if (ready.valid) {
        ScreenCapture* capture = screenCapture_.get();
        const uint32_t buffer = ready.buffer;
        recorder_->submit({.bgra = ready.bgra, .stride = ready.stride, .pts = ready.pts,
                           .release = [capture, buffer] { capture->release(buffer); }});
    }
    // Given up on its own: finish what it has and say why, once.
    if (recorder_->failed()) {
        recordingFailure_ = recorder_->failure();
        stopRecording();
    }
}

void Renderer::recordScreenCapture() {
    if (!recorder_ || !screenCapture_ || !recorder_->isRecording() || currentCmd == VK_NULL_HANDLE) return;
    const auto& images = vkCtx->getSwapchainImages();
    const VkExtent2D extent = vkCtx->getSwapchainExtent();
    int64_t pts = 0;
    if (currentImageIndex < images.size() && recorder_->frameDue(&pts)) {
        if (!screenCapture_->record(currentCmd, vkCtx->getCurrentFrame(), frameCaptureSource(),
                                    extent, pts)) {
            recorder_->frameDropped();
        }
        recorder_->frameTaken(pts);
    }
    const auto& overlayFbs = vkCtx->getOverlayFramebuffers();
    if (vkCtx->frameGenerationLive() && vkCtx->frameGenerationUiFramebuffer() != VK_NULL_HANDLE) {
        // Into the interface's image, which the swap chain shows.
        vkCtx->frameGenerationUiBarrier(currentCmd, true);
        screenCapture_->drawIndicator(currentCmd, vkCtx->frameGenerationUiFramebuffer(), extent,
                                      static_cast<float>(recorder_->elapsedSeconds()),
                                      vkCtx->frameGenerationUiPass(true));
        vkCtx->frameGenerationUiBarrier(currentCmd, false);
    } else if (vkCtx->getOverlayRenderPass() != VK_NULL_HANDLE && currentImageIndex < overlayFbs.size()) {
        screenCapture_->drawIndicator(currentCmd, overlayFbs[currentImageIndex], extent,
                                      static_cast<float>(recorder_->elapsedSeconds()));
    }
}

void Renderer::recordFrameRead() {
    if (frameReadRequests_.empty() || !vkCtx || currentCmd == VK_NULL_HANDLE) return;
    const auto& images = vkCtx->getSwapchainImages();
    if (images.empty() || currentImageIndex >= images.size()) return;
    const VkExtent2D extent = vkCtx->getSwapchainExtent();
    const VkDeviceSize bufSize = static_cast<VkDeviceSize>(extent.width) * extent.height * 4;

    VkBufferCreateInfo bufInfo{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufInfo.size = bufSize;
    bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    // Memory the CPU reads back from: cached, where CPU_ONLY's is write-
    // combined and every byte read from it crawls - the colour swap and the
    // PNG encoder's five filter passes a row over it held the frame for
    // seconds.
    VmaAllocationCreateInfo allocCI{};
    allocCI.usage = VMA_MEMORY_USAGE_GPU_TO_CPU;
    // Memory of its own, given back with it: in a shared block, VMA keeps
    // the emptied 32 MB block for good after the screenshot.
    allocCI.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    if (vmaCreateBuffer(vkCtx->getAllocator(), &bufInfo, &allocCI, &frameReadBuffer_, &frameReadAlloc_,
                        nullptr) != VK_SUCCESS) {
        LOG_WARNING("Screenshot: failed to create staging buffer");
        frameReadBuffer_ = VK_NULL_HANDLE;
        frameReadAlloc_ = VK_NULL_HANDLE;
        for (auto& done : frameReadRequests_) done(false, {}, 0, 0);
        frameReadRequests_.clear();
        return;
    }
    frameReadExtent_ = extent;
    frameReadInFlight_ = std::move(frameReadRequests_);
    frameReadRequests_.clear();

    // The overlay pass left the image ready to present; it is still this
    // frame's, the present not yet queued.
    const VkImage image = frameCaptureSource();
    VkImageMemoryBarrier2 toTransfer{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    toTransfer.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    toTransfer.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    toTransfer.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    toTransfer.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    toTransfer.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    toTransfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toTransfer.image = image;
    toTransfer.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .baseMipLevel = 0, .levelCount = 1,
                                   .baseArrayLayer = 0, .layerCount = 1};
    VkDependencyInfo dep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &toTransfer;
    cmdPipelineBarrier2(currentCmd, dep);

    VkBufferImageCopy region{};
    region.imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .mipLevel = 0, .baseArrayLayer = 0,
                               .layerCount = 1};
    region.imageExtent = {.width = extent.width, .height = extent.height, .depth = 1};
    vkCmdCopyImageToBuffer(currentCmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, frameReadBuffer_, 1, &region);

    VkImageMemoryBarrier2 toPresent = toTransfer;
    toPresent.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    toPresent.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    // The present waits on the frame's semaphore; nothing after reads it.
    toPresent.dstStageMask = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
    toPresent.dstAccessMask = VK_ACCESS_2_NONE;
    toPresent.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    toPresent.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    dep.pImageMemoryBarriers = &toPresent;
    cmdPipelineBarrier2(currentCmd, dep);
    vkCtx->gpuMark(currentCmd, "frame read-back copy");
}

void Renderer::finishFrameRead() {
    if (frameReadBuffer_ == VK_NULL_HANDLE) return;
    VmaAllocator alloc = vkCtx->getAllocator();
    // The frame was just submitted: wait for it, as the copy after the
    // present used to wait for the whole device.
    ::wowee::rendering::deviceWaitIdle(vkCtx->getDevice());
    std::vector<uint8_t> bgra(static_cast<size_t>(frameReadExtent_.width) * frameReadExtent_.height * 4);
    void* mapped = nullptr;
    const bool ok = vmaMapMemory(alloc, frameReadAlloc_, &mapped) == VK_SUCCESS;
    if (ok) {
        vmaInvalidateAllocation(alloc, frameReadAlloc_, 0, VK_WHOLE_SIZE);
        std::memcpy(bgra.data(), mapped, bgra.size());
        vmaUnmapMemory(alloc, frameReadAlloc_);
    } else {
        LOG_WARNING("Screenshot: could not map the staging buffer");
        bgra.clear();
    }
    vmaDestroyBuffer(alloc, frameReadBuffer_, frameReadAlloc_);
    frameReadBuffer_ = VK_NULL_HANDLE;
    frameReadAlloc_ = VK_NULL_HANDLE;
    auto waiting = std::move(frameReadInFlight_);
    frameReadInFlight_.clear();
    for (auto& done : waiting) done(ok, bgra, ok ? frameReadExtent_.width : 0, ok ? frameReadExtent_.height : 0);
}

void Renderer::dropFrameRead() {
    // A frame that was not submitted: its copy never ran. The requests wait
    // for the next one.
    if (frameReadBuffer_ == VK_NULL_HANDLE) return;
    vmaDestroyBuffer(vkCtx->getAllocator(), frameReadBuffer_, frameReadAlloc_);
    frameReadBuffer_ = VK_NULL_HANDLE;
    frameReadAlloc_ = VK_NULL_HANDLE;
    for (auto& done : frameReadInFlight_) frameReadRequests_.push_back(std::move(done));
    frameReadInFlight_.clear();
}

bool Renderer::captureScreenshot(const std::string& outputPath, int jpegQuality,
                                 std::function<void(bool taken)> taken) {
    if (!vkCtx) return false;
    requestFrameRead([this, outputPath, jpegQuality, taken = std::move(taken)](
                         bool ok, const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h) {
        if (taken) taken(ok);
        if (ok) writeScreenshot(bgra, w, h, outputPath, jpegQuality);
    });
    return true;
}

void Renderer::writeScreenshot(std::vector<uint8_t> pixels, uint32_t w, uint32_t h,
                               const std::string& outputPath, int jpegQuality) {
    // The rest - BGRA to RGBA, the folder, the PNG's compression - on a
    // worker, while the client goes on drawing. Finished writes are dropped
    // from the list; the rest are waited for at shutdown.
    std::erase_if(screenshotWrites_, [](const std::future<void>& f) {
        return f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    });
    screenshotWrites_.push_back(std::async(std::launch::async,
        [pixels = std::move(pixels), w, h, outputPath, jpegQuality]() mutable {
            for (size_t i = 0; i + 3 < pixels.size(); i += 4) std::swap(pixels[i], pixels[i + 2]);
            std::error_code ec;
            const std::filesystem::path outPath(outputPath);
            if (outPath.has_parent_path()) std::filesystem::create_directories(outPath.parent_path(), ec);
            std::string ext = outPath.extension().string();
            for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            int ok = 0;
            if (ext == ".jpg") {
                ok = stbi_write_jpg(outputPath.c_str(), static_cast<int>(w), static_cast<int>(h), 4,
                                    pixels.data(), std::clamp(jpegQuality, 1, 100));
            } else if (ext == ".tga") {
                // 32 bits a pixel, uncompressed; the frame's alpha is not the picture's,
                // so it is opaque.
                for (size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 0xFF;
                stbi_write_tga_with_rle = 0;
                ok = stbi_write_tga(outputPath.c_str(), static_cast<int>(w), static_cast<int>(h), 4,
                                    pixels.data());
            } else {
                ok = stbi_write_png(outputPath.c_str(), static_cast<int>(w), static_cast<int>(h), 4,
                                    pixels.data(), static_cast<int>(w * 4));
            }
            if (ok) {
                LOG_INFO("Screenshot saved: ", outputPath);
            } else {
                LOG_WARNING("Screenshot: could not write ", outputPath);
            }
        }));
}

void Renderer::resetCombatVisualState() {
    if (animationController_) animationController_->resetCombatVisualState();
    if (spellVisualSystem_) spellVisualSystem_->reset();
}

void Renderer::stopModelEventSounds() {
    if (m2EventSounds_) m2EventSounds_->clear();
}

const std::string& Renderer::getCurrentZoneName() const {
    // The zone text, once the place is known.
    static const std::string empty;
    return zoneTextsKnown_ ? zoneTexts_.zone : empty;
}

namespace {
std::string skyLayerPath(std::string p) {
    std::replace(p.begin(), p.end(), '/', '\\');
    return p;
}
} // namespace

bool Renderer::skyLayerDrawn(const std::string& lightPath) const {
    if (!skyboxModelRenderer_) return false;
    const std::string path = skyLayerPath(lightPath);
    return std::any_of(skyLayers_.begin(), skyLayers_.end(), [&](const SkyLayerInstance& sky) {
        return sky.path == path && skyboxModelRenderer_->hasInstance(sky.instanceId);
    });
}

bool Renderer::updateSkyboxLayers() {
    // Which skybox models a place uses is Light.dbc's answer, not a map id:
    // LightParams names a LightSkybox row and LightSkybox names the model.
    // LightingManager walks that for the lights around the player and says
    // how much of each is up; this keeps one instance per model and fades it
    // by that weight, so crossing from one zone's sky to another's is a blend
    // and not a swap. WOWEE_NO_SKY_M2=1 draws the procedural sky alone.
    static const bool noSkyM2 = std::getenv("WOWEE_NO_SKY_M2") != nullptr;
    if (noSkyM2) return false;
    if (!skyboxModelRenderer_ || !lightingManager || !cachedAssetManager || !camera) {
        return false;
    }

    const auto& layers = lightingManager->getSkyboxLayers();

    // Faded out and no longer wanted, or no instance any more.
    std::erase_if(skyLayers_, [&](const SkyLayerInstance& sky) {
        const bool wanted = skyboxModelRenderer_->hasInstance(sky.instanceId) &&
            std::any_of(layers.begin(), layers.end(), [&](const auto& l) {
                return skyLayerPath(l.path) == sky.path;
            });
        if (!wanted) skyboxModelRenderer_->removeInstance(sky.instanceId);
        return !wanted;
    });

    for (size_t slot = 0; slot < layers.size(); ++slot) {
        const auto& layer = layers[slot];
        const std::string path = skyLayerPath(layer.path);
        auto it = std::find_if(skyLayers_.begin(), skyLayers_.end(),
                               [&](const SkyLayerInstance& s) { return s.path == path; });
        if (it == skyLayers_.end()) {
            const uint32_t modelId = loadSkyboxModel(path);
            if (modelId == 0) continue;
            const uint32_t instanceId = skyboxModelRenderer_->createInstance(
                modelId, camera->getPosition(), glm::vec3(0.0f), 1.0f);
            if (instanceId == 0) continue;
            skyboxModelRenderer_->setSkipCollision(instanceId, true);
            skyLayers_.push_back({.path = path, .instanceId = instanceId});
            it = std::prev(skyLayers_.end());
        }
        skyboxModelRenderer_->setInstanceFade(it->instanceId, layer.weight);
        // Drawn in the slots' order, first slot first (m2_blended_order.hpp).
        skyboxModelRenderer_->setInstanceSkyOrder(it->instanceId, static_cast<uint32_t>(slot));
        skyboxModelRenderer_->setInstancePosition(it->instanceId, camera->getPosition());
        // Flag 0x1: the model's animation is the time of day, game minutes over
        // 1440 of its length, not a clock of its own.
        if (layer.flags & LightingManager::kSkyboxFlagTimeOfDayAnim) {
            skyboxModelRenderer_->setInstanceAnimationFraction(
                it->instanceId, lightingManager->getTimeOfDay());
        }
    }
    return !skyLayers_.empty();
}

uint32_t Renderer::loadSkyboxModel(const std::string& path) {
    if (auto it = loadedSkyModels_.find(path); it != loadedSkyModels_.end()) return it->second;
    if (failedSkyboxPaths_.count(path)) return 0;
    const uint32_t modelId = uploadSkyModel(*skyboxModelRenderer_, path);
    if (modelId == 0) {
        failedSkyboxPaths_.insert(path);
        return 0;
    }
    loadedSkyModels_[path] = modelId;
    return modelId;
}

uint32_t Renderer::uploadSkyModel(M2Renderer& target, const std::string& path) {
    std::vector<std::string> candidates{path};
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos) {
        candidates.push_back(path + ".m2");
    } else {
        std::string ext = path.substr(dot);
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ext == ".mdx" || ext == ".mdl") candidates.push_back(path.substr(0, dot) + ".m2");
    }

    std::vector<uint8_t> modelData;
    std::string resolvedPath;
    for (const auto& candidate : candidates) {
        modelData = cachedAssetManager->readFileOptional(candidate);
        if (!modelData.empty()) {
            resolvedPath = candidate;
            break;
        }
    }
    if (modelData.empty()) {
        LOG_WARNING("Sky model unavailable: ", path);
        return 0;
    }

    pipeline::M2Model model = pipeline::M2Loader::load(modelData);
    model.name = resolvedPath + "#original-sky";
    const std::string skinPath = pipeline::skinPathForM2(resolvedPath);
    auto skinData = cachedAssetManager->readFileOptional(skinPath);
    if (!skinData.empty() && model.version >= 264) {
        pipeline::M2Loader::loadSkin(skinData, model);
    }
    if (!model.isValid()) {
        LOG_WARNING("Sky model is invalid: ", resolvedPath);
        return 0;
    }

    const uint32_t modelId = static_cast<uint32_t>(std::hash<std::string>{}(model.name));
    if (!target.loadModel(model, modelId)) {
        LOG_WARNING("Failed to upload sky model: ", resolvedPath);
        return 0;
    }
    LOG_INFO("Sky model loaded: ", resolvedPath);
    return modelId;
}

void Renderer::updateStarsModel(float deltaTime) {
    // Loaded once, the first frame there is somewhere to put it.
    if (!starsModelRenderer_ || !camera || !cachedAssetManager) return;
    if (!starsModelTried_) {
        starsModelTried_ = true;
        const uint32_t modelId = uploadSkyModel(*starsModelRenderer_, daynight::kStarsModelPath);
        if (modelId != 0) {
            starsInstanceId_ = starsModelRenderer_->createInstance(
                modelId, camera->getPosition(), glm::vec3(0.0f), 1.0f);
            if (starsInstanceId_ != 0) starsModelRenderer_->setSkipCollision(starsInstanceId_, true);
        }
    }
    if (starsInstanceId_ == 0) {
        starsAlpha_ = 0.0f;
        return;
    }
    // At the eye, at the alpha the star clock gives, running on its own clock.
    const float dayFraction = lightingManager ? lightingManager->getTimeOfDay() : 0.5f;
    starsAlpha_ = daynight::starsAlpha(dayFraction);
    starsModelRenderer_->setInstanceFade(starsInstanceId_, starsAlpha_);
    starsModelRenderer_->setInstancePosition(starsInstanceId_, camera->getPosition());
    starsModelRenderer_->update(deltaTime, camera->getPosition(),
                                camera->getProjectionMatrix() * camera->getViewMatrix());
}

bool Renderer::isOnOutdoorPvpObjective() const {
    if (!zoneManager || !terrainManager) return false;
    if (const auto areaId = terrainManager->getAreaIdAt(
            characterPosition.x, characterPosition.y)) {
        return zoneManager->isOutdoorPvpArea(*areaId);
    }
    return false;
}

uint32_t Renderer::getCurrentZoneId() const {
    // A zone remembered from the last map is worse than none: the sticky
    // answer below would hold Duskwood's pinned midnight over a continent
    // away until the first chunk of the new one loaded.
    if (const auto* gh = core::Application::getInstance().getGameHandler()) {
        const uint32_t mapId = gh->getCurrentMapId();
        if (mapId != lastResolvedZoneMapId_) {
            lastResolvedZoneMapId_ = mapId;
            lastResolvedZoneId_ = 0;
        }
    }

    uint32_t tileZoneId = 0;
    if (zoneManager && terrainManager) {
        // The area the player is in as the music and the ambience have it: the
        // building's group the player stands on where its row names one -
        // Dalaran, not the Crystalsong Forest a long way under it - and the
        // chunk under the player otherwise.
        std::optional<uint32_t> areaId;
        if (playerLinkedArea_ != 0) areaId = playerLinkedArea_;
        else areaId = terrainManager->getAreaIdAt(characterPosition.x, characterPosition.y);
        if (areaId) {
            lastResolvedZoneId_ = zoneManager->resolveAreaZoneId(*areaId);
            return lastResolvedZoneId_;
        }
        const auto tile = terrainManager->getCurrentTile();
        tileZoneId = zoneManager->getZoneId(tile.x, tile.y);
    }

    // The chunk under the player did not say which area it is - either its
    // ADT is not resident yet, or its area id is zero, which a great many
    // chunks carry. That is "this chunk does not know", not "the zone
    // changed", and answering from a different source instead made the zone
    // id flip back and forth as the player walked from a chunk that knew to
    // one that did not.
    //
    // Nothing about that is quiet. The zone id picks the dark-zone ambience
    // override, which replaces the four sky colours outright, and in Duskwood
    // it also pins the visual hour to the small hours - so the sky changed
    // brightness every time a chunk boundary was crossed and held still the
    // moment the player did. Keep the last chunk that did know.
    if (lastResolvedZoneId_ != 0) return lastResolvedZoneId_;

    const auto* gh = core::Application::getInstance().getGameHandler();
    if (gh && gh->getWorldStateZoneId() != 0) {
        const uint32_t areaId = gh->getWorldStateZoneId();
        return zoneManager ? zoneManager->resolveAreaZoneId(areaId) : areaId;
    }
    return tileZoneId;
}

void Renderer::updatePlayerArea() {
    namespace za = game::zone_area;
    namespace mi = minimap_indoor;
    auto* gh = core::Application::getInstance().getGameHandler();
    playerLinks_.clear();
    playerLinkedArea_ = 0;
    playerLinkIndoors_ = false;
    playerIndoors_ = false;
    playerPlace_ = {};
    playerPlaceGroup_ = {};
    // Out of the world the texts go back to nothing, as leaving it clears the
    // client's - so the first area after entering again is a new area, as it is
    // on a new map.
    if (!gh || !gh->isInWorld()) {
        zoneTextsKnown_ = false;
        zoneUpdateZone_ = zoneUpdateArea_ = 0xFFFFFFFFu;
        return;
    }
    // Nor while a world is being entered. The client's area check (every tenth
    // tick) needs the player object, which a transfer only builds once the new
    // world is in - and that is where PLAYER_ENTERING_WORLD is raised - so the
    // first ZONE_CHANGED_NEW_AREA of a map comes after it. Asked from the
    // load's own frames, the event came twenty seconds before it, with the
    // loading screen still up. Nor while WoWee keeps the loading screen over a
    // world already drawn behind it (Application::beginWorldSettle): the client has
    // taken its loading screen down when the check first runs, and
    // ZoneText.lua's 3.5-s fade ran out unseen behind ours (T445).
    if (const auto* loader = core::Application::getInstance().getWorldLoader();
        (loader && loader->isWorldEntryUnderway()) || core::Application::getInstance().loadingScreenUp()) {
        return;
    }
    if (!terrainManager || !zoneManager) return;
    if (gh->getCurrentMapId() != zoneTextsMapId_) {
        zoneTextsMapId_ = gh->getCurrentMapId();
        zoneTextsKnown_ = false;
        zoneTexts_ = {};
    }
    loadWmoAreaRows();
    const mi::AreaRows* rows = wmoAreaRows_.empty() ? nullptr : &wmoAreaRows_;
    const glm::vec3 feet = characterPosition;
    const std::optional<float> groundZ = terrainManager->getHeightAt(feet.x, feet.y);
    // How far down from `startZ` the ground is met, none where it is not met
    // on the way down to `endZ`.
    const auto groundDown = [&](float startZ, float endZ) -> std::optional<float> {
        if (!groundZ || *groundZ > startZ || *groundZ < endZ) return std::nullopt;
        return startZ - *groundZ;
    };

    // The groups the player is linked to: the group of the first face under the
    // feet that collides, then of the first that is drawn, from a tenth of a
    // yard over them to a thousand under - unless the ground is met first, the
    // client dropping a building's face the ground's is nearer than.
    std::optional<WMORenderer::GroupArea> linked;
    if (wmoRenderer) {
        const float startZ = feet.z + 0.1f;
        const float endZ = feet.z - 1000.0f;
        const auto links = wmoRenderer->linksAlong(glm::vec3(feet.x, feet.y, startZ), endZ);
        const auto ground = groundDown(startZ, endZ);
        for (const auto& hit : {links.collides, links.drawn}) {
            if (!hit || (ground && *ground < hit->dist)) continue;
            if (std::find(playerLinks_.begin(), playerLinks_.end(), hit->ref) == playerLinks_.end())
                playerLinks_.push_back(hit->ref);
        }
        // The first that is not a moving building's group open to the sky: the
        // one, the client all stop at.
        for (const auto& ref : playerLinks_) {
            const auto g = wmoRenderer->groupArea(ref);
            if (!g || (g->dynamic && !mi::isInteriorGroup(g->flags))) continue;
            linked = g;
            playerLinkIndoors_ = mi::isInteriorGroup(g->flags);
            break;
        }
    }
    const uint32_t groundArea = terrainManager->getAreaIdAt(feet.x, feet.y).value_or(0);
    // Indoors or out: the first group linked, moving or not, with its
    // WMOAreaTable row; else the ground's area.
    playerPlace_.known = true;
    playerPlace_.groundArea = groundArea;
    if (wmoRenderer && !playerLinks_.empty()) {
        if (const auto g = wmoRenderer->groupArea(playerLinks_.front())) {
            playerPlace_.inGroup = true;
            playerPlace_.groupFlags = g->flags;
            if (const auto* row = mi::areaRow(rows, g->wmoId, g->nameSet, g->areaGroupId)) {
                playerPlace_.hasRow = true;
                playerPlace_.rowFlags = row->flags;
            }
        }
    }
    // IsIndoors. It was whether the camera stood in a building's bounding box,
    // which beside a house it does.
    playerIndoors_ = !game::outdoors::outdoors(playerPlace_, gh->getAreaFlags(groundArea));
    // Which group decided it, once per change: the building's id, the
    // group's index, its flags as the root's MOGI lists them (0x8 exterior,
    // 0x40 exterior lit, 0x2000 interior; the group file's MOGP word adds
    // bits such as 0x1/0x4/0x800 the indoors answer does not read) and its
    // WMOAreaTable row's flags. Keyed by the building instance too, so a step
    // from one building's group n to another's prints a line.
    {
        const auto& p = playerPlace_;
        uint32_t wmoId = 0, instanceId = 0, group = 0;
        if (p.inGroup) {
            instanceId = playerLinks_.front().instanceId;
            group = playerLinks_.front().group;
            if (wmoRenderer)
                if (const auto g = wmoRenderer->groupArea(playerLinks_.front())) wmoId = g->wmoId;
        }
        playerPlaceGroup_ = {.wmoId = wmoId, .instanceId = instanceId, .group = group};
        const uint64_t key = (uint64_t(p.inGroup) << 63) ^ (uint64_t(p.groupFlags) << 20) ^
                             (uint64_t(p.hasRow ? p.rowFlags + 1 : 0) << 8) ^ uint64_t(playerIndoors_) ^
                             (uint64_t(group) << 40) ^ (uint64_t(instanceId) * 0x9E3779B97F4A7C15ull) ^
                             (p.inGroup ? 0 : uint64_t(groundArea) << 1);
        if (key != playerPlaceLogKey_) {
            playerPlaceLogKey_ = key;
            char text[160];
            if (p.inGroup) {
                std::snprintf(text, sizeof(text), "in WMO %u (instance %u) group %u MOGI flags 0x%x", wmoId,
                              instanceId, group, p.groupFlags);
            } else {
                std::snprintf(text, sizeof(text), "on ground area %u", groundArea);
            }
            char row[40];
            if (p.hasRow) std::snprintf(row, sizeof(row), ", row flags 0x%x", p.rowFlags);
            else std::snprintf(row, sizeof(row), ", no row");
            LOG_INFO("Player place: ", playerIndoors_ ? "indoors " : "outdoors ", text, row);
        }
    }
    // A moving building's group names nothing.
    const bool linkedStill = linked && !linked->dynamic;
    if (linkedStill) {
        const auto* row = mi::areaRow(rows, linked->wmoId, linked->nameSet, linked->areaGroupId);
        playerLinkedArea_ = za::linkedArea(true, row ? row->areaId : 0, 0);
    }

    // The area the place is named by.
    std::optional<float> wmoDist;
    uint32_t wmoArea = 0;
    const float nameStartZ = feet.z + 0.33f;
    const float nameEndZ = feet.z - 1760.0f;
    playerAreaWmoId_ = 0;
    if (wmoRenderer) {
        if (const auto hit = wmoRenderer->areaGroupAlong(glm::vec3(feet.x, feet.y, nameStartZ), nameEndZ)) {
            wmoDist = hit->dist;
            if (const auto g = wmoRenderer->groupArea(hit->ref)) {
                playerAreaWmoId_ = static_cast<uint32_t>(g->areaGroupId);
                if (const auto* row = mi::areaRow(rows, g->wmoId, g->nameSet, g->areaGroupId)) wmoArea = row->areaId;
            }
        }
    }
    // A map that is one building is in the area Map.dbc gives it, before
    // anything under the feet is asked: the Deeprun Tram's tunnel has no area
    // of its own, and its texts stayed the last map's.
    const uint32_t area = globalWmoMapArea_ != 0
        ? globalWmoMapArea_
        : za::placeArea(wmoDist, wmoArea, groundDown(nameStartZ, nameEndZ), groundArea);
    if (area == 0) return;

    // Where the ambience and the music are for: the place's area and its zone, and the rows
    // of the building group the player is linked to with whether it is inside.
    if (const auto parent = zoneManager->areaParent(area)) {
        audio::zone_ambience::Place place;
        place.zone = *parent != 0 ? *parent : area;
        place.area = *parent != 0 ? area : 0;
        if (linked) {
            if (const auto* row = mi::areaRow(rows, linked->wmoId, linked->nameSet, linked->areaGroupId)) {
                place.groupRow = row->id;
                place.groupAmbience = row->soundAmbience;
                place.groupMusic = row->zoneMusic;
                place.groupIntro = row->introSound;
                place.groupReverb = row->soundProvider;
                place.groupReverbUnderwater = row->soundProviderUnderwater;
            }
            if (const auto* row = mi::areaRow(rows, linked->wmoId, linked->nameSet, -1)) {
                place.buildingRow = row->id;
                place.buildingAmbience = row->soundAmbience;
                place.buildingMusic = row->zoneMusic;
                place.buildingIntro = row->introSound;
                place.buildingReverb = row->soundProvider;
                place.buildingReverbUnderwater = row->soundProviderUnderwater;
            }
            place.indoors = playerLinkIndoors_;
        }
        ambiencePlace_ = place;
    }

    // AreaTable as the texts read it: ParentAreaID and the name.
    std::unordered_map<uint32_t, za::AreaInfo> areaRows;
    const auto lookup = [&](uint32_t id) -> const za::AreaInfo* {
        auto it = areaRows.find(id);
        if (it == areaRows.end()) {
            const auto parent = zoneManager->areaParent(id);
            if (!parent) return nullptr;
            it = areaRows.emplace(id, za::AreaInfo{*parent, gh->getAreaName(id)}).first;
        }
        return &it->second;
    };
    // The building's names where the player is linked to one that is not
    // moving: its group's row's, and its own row's
    // - which, nameless, gives the name of its area or, with none, of the
    // ground's. A building with no row of its own names nothing.
    std::optional<za::BuildingNames> names;
    if (linkedStill) {
        if (const auto* root = mi::areaRow(rows, linked->wmoId, linked->nameSet, -1)) {
            za::BuildingNames n;
            if (const auto* row = mi::areaRow(rows, linked->wmoId, linked->nameSet, linked->areaGroupId))
                n.group = row->name;
            n.building = root->name;
            if (n.building.empty()) n.building = gh->getAreaName(root->areaId != 0 ? root->areaId : groundArea);
            names = std::move(n);
        }
    }
    // The server told the zone (CMSG_ZONEUPDATE with its id, u32): outside a
    // building's names, whenever the zone or the subzone is not the pair last
    // told. A building's names keep the subzone, or the zone where there is
    // none, as the last zone told, so stepping out into a subzone tells it
    // again.
    if (const auto parent = zoneManager->areaParent(area)) {
        const uint32_t zone = *parent != 0 ? *parent : area;
        const uint32_t sub = *parent != 0 ? area : 0;
        if (names) {
            zoneUpdateZone_ = sub != 0 ? sub : zone;
        } else if (zone != zoneUpdateZone_ || sub != zoneUpdateArea_) {
            zoneUpdateZone_ = zone;
            zoneUpdateArea_ = sub;
            gh->sendZoneUpdate(zone);
        }
    }
    const auto next = za::texts(area, lookup, names);
    if (!next) return;
    // The event. The first texts on a map are a new area, as the client's first
    // are against the zero it starts from.
    const bool firstOnMap = !zoneTextsKnown_;
    const za::Event e = zoneTextsKnown_ ? za::event(zoneTexts_, *next, playerLinkIndoors_)
                                        : za::Event::ZoneChangedNewArea;
    zoneTexts_ = *next;
    zoneTextsKnown_ = true;
    // The first area on a map sets the world map to the player's zone before
    // the event, whether or not the map is ever opened: GetPlayerMapPosition
    // and GetCurrentMapAreaID answer from it, and were 0,0 and 0 until the map
    // was first shown.
    if (firstOnMap) syncWorldMapToPlayer();
    if (const char* name = za::eventName(e)) gh->fireAddonEvent(name, {});
}

void Renderer::syncWorldMapToPlayer() {
    if (!worldMap) return;
    auto* gh = core::Application::getInstance().getGameHandler();
    // Out of a browsed-to world or cosmic view first, which holds the map's
    // name back.
    worldMap->showPlayerZone();
    if (minimap) worldMap->setMapName(minimap->getMapName());
    const uint32_t liveZone = getCurrentZoneId();
    worldMap->setPlayerZoneId(liveZone != 0 ? liveZone : (gh ? gh->getWorldStateZoneId() : 0u));
    worldMap->setPlayerWmoId(getPlayerAreaWmoId());
    worldMap->syncToPlayer(characterPosition);
}

float Renderer::sampleSunOcclusion(const glm::vec3& sunDir, std::string* why) const {
    const auto because = [why](std::string reason) { if (why) *why = std::move(reason); };
    if (!camera) { because("no camera"); return 1.0f; }
    const glm::vec3 eye = camera->getPosition();

    // Below the horizon there is nothing to be occluded by, and nothing to
    // flare either - the time-of-day gate in LensFlare covers the same ground.
    if (sunDir.z <= 0.0f) { because("below the horizon"); return 1.0f; }

    // Indoors the sun is behind a roof by definition, and a roof is the one
    // occluder the terrain march below cannot see. Indoors means an interior
    // group (MOGP 0x2000): a building's outdoor groups - courtyards, bridges,
    // the open plazas of Silvermoon and Sunstrider Isle - have bounding boxes
    // that take in open sky, and counting those put out the sun's glare for
    // anyone standing near one. The client asks an occlusion query of the sun
    // itself, which an open courtyard does not block.
    if (wmoRenderer && wmoRenderer->isInsideInteriorWMO(eye.x, eye.y, eye.z)) {
        because("inside an interior WMO group");
        return 1.0f;
    }

    // How far to look. Far enough to clear the hill the camera is standing
    // under, and no further: past a few hundred yards a ridge on the horizon
    // is the sky's business, not the flare's.
    constexpr float kReach = 600.0f;

    if (wmoRenderer) {
        const float hit = wmoRenderer->raycastBoundingBoxes(eye, sunDir, kReach);
        if (hit < kReach) {
            because("WMO in the way at " + std::to_string(hit));
            return 1.0f;
        }
    }

    // The terrain, marched rather than intersected: the heightmap is what
    // terrain collision is here, so asking it how high the ground is under each
    // sample answers the same question an intersection would.
    //
    // Geometric steps, because the sample that decides this is almost always
    // near the eye - the lip of the slope being stood under, or the hillside
    // the camera has been pushed into - while a sample five hundred yards out
    // only has to be finer than a mountain. Nineteen of them cover the range.
    if (terrainManager) {
        for (float t = 1.0f; t < kReach; t *= 1.4f) {
            const glm::vec3 p = eye + sunDir * t;
            const std::optional<float> ground = terrainManager->getHeightAt(p.x, p.y);
            if (ground && *ground > p.z) {
                because("terrain in the way at " + std::to_string(t));
                return 1.0f;
            }
        }
    }
    because("clear");
    return 0.0f;
}

M2EventSounds& Renderer::getM2EventSounds() {
    if (!m2EventSounds_) m2EventSounds_ = std::make_unique<M2EventSounds>();
    return *m2EventSounds_;
}

void Renderer::update(float deltaTime) {
    ZoneScopedN("Renderer::update");
    globalTime += deltaTime;
    // The hand-made waves' phase is their pace times the shader's clock
    // (globalTime). Their pace follows the weather; multiplied by a clock
    // a thousand seconds on, a pace easing up by a third over the six
    // seconds the weather's ease takes swept the crests along some fifty times as fast as
    // either weather's while it changed. The pace is summed over the time
    // instead, and handed on as this clock over globalTime.
    waterWaveClock_ += static_cast<double>(std::max(deltaTime, 0.0f)) *
                       wave_spectrum::weatherWaves(waterRain_, waterStorm_, weatherWaveStrength_).speedScale;
    runDeferredWorldInitStep(deltaTime);

    // Ease toward it rather than taking it. The sample is a yes or a no, and
    // walking a hill edge across the line to the sun would otherwise snap the
    // flare on and off; a quarter second of travel reads as the sun going
    // behind something.
    {
        const LightingParams* lp = lightingManager ? &lightingManager->getLightingParams() : nullptr;
        const float rate = glm::clamp(1.0f - std::exp(-deltaTime / 0.25f), 0.0f, 1.0f);
        // WOWEE_GLARE_DIAG: say every few seconds what decided the sun's
        // occlusion, the factor the glare is most often put out by.
        static const bool glareDiag = std::getenv("WOWEE_GLARE_DIAG") != nullptr;
        std::string why;
        float sunTarget = lp ? sampleSunOcclusion(lp->sunDir, glareDiag ? &why : nullptr) : 1.0f;
        // And what the world drew over the sun's disc, as the client asks it:
        // trees and their leaves, roofs, anything opaque or cut out - none of
        // which the line above sees but the terrain and the buildings' boxes.
        // Only while the query had the sun on screen.
        if (sunQueryVisibility_ >= 0.0f) {
            const float hidden = 1.0f - glm::clamp(sunQueryVisibility_, 0.0f, 1.0f);
            if (glareDiag && hidden > sunTarget) why += "; the world over the sun's disc, " + std::to_string(hidden);
        }
        // The line and the query, the query's last answer standing while the
        // sun is off screen, and taken at once when it first comes back
        // hidden (daynight::stepSkyBodyOcclusion).
        daynight::stepSkyBodyOcclusion(sunOcclusionState_, sunTarget, sunQueryVisibility_, rate);
        sunOcclusion_ = sunOcclusionState_.eased;
        sunScreenOcclusion_ = sunOcclusionState_.screenEased;
        if (glareDiag && (glareDiagTimer_ -= deltaTime) <= 0.0f) {
            glareDiagTimer_ = 3.0f;
            const bool anyGroup = camera && wmoRenderer &&
                wmoRenderer->isInsideWMO(camera->getPosition().x, camera->getPosition().y,
                                         camera->getPosition().z);
            LOG_INFO("[glare-diag] sun occlusion target=", sunTarget, " eased=", sunOcclusion_,
                     " (", lp ? why : std::string("no lighting"), "); inside any WMO group=",
                     anyGroup ? "yes" : "no", " skyboxWeight=",
                     lightingManager ? LightingManager::skyboxGlareWeight(lightingManager->getSkyboxLayers())
                                     : 0.0f);
        }
        // The White Lady the same: the line and her own query, so a tree in
        // front of her puts out her glare as it does the sun's.
        daynight::stepSkyBodyOcclusion(moonOcclusionState_, lp ? sampleSunOcclusion(lp->moonDir) : 1.0f,
                                       moonQueryVisibility_, rate);
        moonScreenOcclusion_ = moonOcclusionState_.screenEased;
    }

    auto updateStart = std::chrono::steady_clock::now();
    lastDeltaTime_ = deltaTime;

    if (wmoRenderer) wmoRenderer->resetQueryStats();
    if (m2Renderer) m2Renderer->resetQueryStats();

    if (cameraController) {
        auto cameraStart = std::chrono::steady_clock::now();
        WOWEE_PROFILE_SCOPE("camera + movement", Cpu); WOWEE_STEP_TIMER("camera + movement");
        cameraController->update(deltaTime);
        // A cinematic's camera over the controller's (game/cinematic.hpp).
        if (cinematicView_ && camera) {
            camera->setPosition(cinematicView_->position);
            camera->setLookDirection(cinematicView_->forward, cinematicView_->up);
        }
        // Swimmers, floating ships and the camera on the traced water's waves,
        // drawn only (renderer_wave_ride.cpp): after the controller has moved
        // the character and placed the camera, before anything looks at it.
        updateWaveRide(deltaTime);
        auto cameraEnd = std::chrono::steady_clock::now();
        lastCameraUpdateMs = std::chrono::duration<double, std::milli>(cameraEnd - cameraStart).count();
        if (lastCameraUpdateMs > 50.0) {
            LOG_WARNING("SLOW cameraController->update: ", lastCameraUpdateMs, "ms");
        }

        // At the camera, facing its way. getUp() internally calls getRight()
        // which calls getForward() again - three independent trig sequences -
        // so the basis is built once here.
        const auto setListenerAtCamera = [this]() {
            const glm::vec3 fwd = camera->getForward();
            const glm::vec3 worldUp(0.0f, 0.0f, 1.0f);
            glm::vec3 right = glm::cross(fwd, worldUp);
            float rLen = glm::length(right);
            right = (rLen < 1e-6f) ? glm::vec3(1.0f, 0.0f, 0.0f) : right / rLen;
            glm::vec3 up = glm::cross(right, fwd);
            float uLen = glm::length(up);
            up = (uLen < 1e-6f) ? glm::vec3(0.0f, 0.0f, 1.0f) : up / uLen;
            audio::AudioEngine::instance().setListenerPosition(camera->getPosition());
            audio::AudioEngine::instance().setListenerOrientation(fwd, up);
        };
        // The sound listener, once the camera has moved: with
        // Sound_ListenerAtCharacter on, two yards behind the listener object
        // and four above it, facing its way, the world's up its up; else at the
        // camera, facing the camera's way - as it is while a cinematic drives
        // the camera (the camera's +0x50 set).
        if (camera && soundListenerAnchor_ && !cinematicView_) {
            if (const auto anchor = soundListenerAnchor_()) {
                const auto placed =
                    audio::sound_listener::place(anchor, camera->getPosition(), camera->getForward());
                audio::AudioEngine::instance().setListenerPosition(placed.position);
                audio::AudioEngine::instance().setListenerOrientation(placed.forward, placed.up);
            } else {
                setListenerAtCamera();
            }
        } else if (camera) {
            setListenerAtCamera();
        }
    } else {
        lastCameraUpdateMs = 0.0;
    }

    // Visibility hardening: ensure player instance cannot stay hidden after
    // taxi/camera transitions, but preserve first-person self-hide.
    if (characterRenderer && characterInstanceId > 0 && cameraController) {
        if ((cameraController->isThirdPerson() && !cameraController->isFirstPersonView()) || (animationController_ && animationController_->isTaxiFlight())) {
            characterRenderer->setInstanceVisible(characterInstanceId, true);
        }
        // The own mount goes with the rider: in first person the client
        // draws neither (a taxi's view is always from behind).
        if (animationController_) {
            if (const uint32_t mount = animationController_->getMountInstanceId(); mount > 0) {
                const bool firstPerson = cameraController->isFirstPersonView() &&
                                         !animationController_->isTaxiFlight();
                characterRenderer->setInstanceVisible(mount, !firstPerson);
            }
        }
    }

    // Where the player is, and the zone events when that changes: on the texts
    // changing, as the client raises them, rather than on the camera entering a
    // building's box - Dalaran's streets are inside a dozen, and every one of
    // them fired ZONE_CHANGED_INDOORS.
    { WOWEE_PROFILE_SCOPE("player area", Cpu); WOWEE_STEP_TIMER("player area"); updatePlayerArea(); }

    // Update lighting system
    if (lightingManager) {
        const auto* gh = core::Application::getInstance().getGameHandler();
        uint32_t mapId    = gh ? gh->getCurrentMapId() : 0;
        float gameTime    = gh ? gh->getGameTime() : -1.0f;
        // A time of day of one's choosing, for comparing lighting work at
        // noon in the middle of the night: WOWEE_GAME_TIME=<hours>, or the
        // Debug Graphics settings' (setGameTimeOverride), which win once set.
        // Only what is drawn; the server's clock is left alone.
        static const float envGameTime = [] {
            const char* v = std::getenv("WOWEE_GAME_TIME");
            return (v && *v) ? static_cast<float>(std::atof(v)) : -1.0f;
        }();
        if (gameTimeOverride_ >= 0.0f) gameTime = std::fmod(gameTimeOverride_, 24.0f);
        else if (envGameTime >= 0.0f) gameTime = envGameTime;
        // A /timewarp under way wins over both, until its real time is up.
        if (timeWarp_) {
            const float elapsed =
                std::chrono::duration<float>(std::chrono::steady_clock::now() - timeWarpStart_).count();
            if (time_warp::finished(*timeWarp_, elapsed)) {
                timeWarp_.reset();
            } else {
                gameTime = time_warp::hoursAt(*timeWarp_, elapsed);
            }
        }
        // SMSG_WEATHER names a Weather.dbc row; the weather takes it from
        // there. Nothing falls without one: the client makes up no weather of
        // its own, and draws it indoors as out, the ground it traces against
        // stopping it at a roof.
        if (weather && gh && gh->getWeatherSerial() != weatherSerialSeen_) {
            weatherSerialSeen_ = gh->getWeatherSerial();
            weather->setWeather(gh->getWeatherType(), gh->getWeatherIntensity(),
                                gh->isWeatherAbrupt());
        }
        // The storm light sets blend in by min(1, 4 x what the weather hands
        // the light): its eased intensity, held to 0.25, times the row's
        // Weather.dbc +0xc, not the server's raw intensity.
        weatherLight_ = weather ? weather->lightValue() : 0.0f;
        const float weatherIntensity = weatherLight_;
        // A thunderstorm's lightning (lightning_flash.hpp - WoWee's own; the
        // client's storm is rain, its light sets and thunder heard): the
        // strike under way lights the sky's light for this frame's lighting.
        // None reaches the camera inside a building or a cave (the interior
        // groups the weather is not drawn in), asked here for this frame.
        {
            lightningFlash_.update(deltaTime, weather ? weather->weatherId() : 0u,
                                   weather ? weather->getIntensity() : 0.0f);
            float flash = lightningFlash_.value();
            if (flash > 0.0f && camera && wmoRenderer) {
                const glm::vec3 eye = camera->getPosition();
                if (wmoRenderer->isInsideInteriorWMO(eye.x, eye.y, eye.z)) flash = 0.0f;
            }
            lightningFlashValue_ = flash;
            lightingManager->setLightningFlash(flash);
        }
        // The underwater sets are for the camera in liquid, not the player
        // swimming. How far under, and in what: the LiquidType row darkens the
        // light with depth or names a light of its own.
        LightingManager::CameraLiquid cameraLiquid;
        if (waterRenderer && camera) {
            // Where the camera would be without riding the waves: whether it
            // is under is the flat surface's to say, as ever.
            const glm::vec3 eye = camera->getPosition() - cameraRideOffset_;
            if (const auto liquid = liquid_query::atCamera(liquidWorld(), eye)) {
                cameraLiquid.submerged = true;
                cameraLiquid.depth = liquid->level - eye.z;
                cameraLiquid.liquidType = liquid->liquidType;
            }
        }
        // ScreenEffect's row: its light slot - the death set for a ghost - and
        // the nether world's fog.
        updateScreenEffect(deltaTime);
        cameraInLiquid_ = cameraLiquid.submerged;
        cameraLiquidType_ = cameraLiquid.submerged ? std::max<uint32_t>(cameraLiquid.liquidType, 1u) : 0u;
        const bool ghost = gh && gh->isPlayerGhost();
        if (screenEffectState_.kind() == screen_effect::Kind::NetherWorld) {
            // White with the full-screen effects on, as they always are here.
            lightingManager->setFogOverride(LightingManager::FogOverride{
                .end = screen_effect::kNetherFogEnd,
                .startScalar = screen_effect::kNetherFogStartScalar,
                .colour = glm::vec3(1.0f)});
        } else {
            lightingManager->setFogOverride(std::nullopt);
        }

        // The far clip for this map, and the fog's end held inside it.
        if (mapId != farClipMapId_) applyFarClip(mapId);
        lightingManager->setFarClip(farClip_);
        // The ground under the camera this frame, which bounds the search for
        // the face below it and so the groups the camera is in (the interior
        // fog's and the interior pass's).
        if (wmoRenderer && camera) {
            const glm::vec3 eye = camera->getPosition();
            wmoRenderer->setCameraGround(terrainManager && !terrainManager->isHoleAt(eye.x, eye.y)
                                             ? terrainManager->getHeightAt(eye.x, eye.y)
                                             : std::nullopt);
        }
        // The interior fog of the WMO group the camera is in (MFOG).
        {
            std::optional<LightingManager::InteriorFog> interiorFog;
            // None for a ghost: the client returns before looking when
            // PLAYER_FLAGS (the player's +0x1008 fields, +8) has 0x10,
            // PLAYER_FLAGS_GHOST.
            if (wmoRenderer && camera && !ghost) {
                WOWEE_PROFILE_SCOPE("interior fog", Cpu); WOWEE_STEP_TIMER("interior fog");
                if (auto f = wmoRenderer->interiorFogAt(camera->getPosition())) {
                    interiorFog = LightingManager::InteriorFog{
                        .end = f->end, .startScalar = f->startScalar, .color = f->color,
                        .liquidEnd = f->liquidEnd, .liquidStartScalar = f->liquidStartScalar,
                        .liquidColor = f->liquidColor, .flags = f->flags,
                        .distanceInside = f->distanceInside};
                }
            }
            lightingManager->setInteriorFog(interiorFog);
        }
        WOWEE_PROFILE_SCOPE("lighting", Cpu); WOWEE_STEP_TIMER("lighting");
        { WOWEE_PROFILE_SCOPE("lighting: zone", Cpu); WOWEE_STEP_TIMER("lighting: zone");
        lightingManager->update(characterPosition, mapId,
                                gameTime, weatherIntensity, cameraLiquid, screenEffectLightOverride_);
        }
        // A world object - unit, player or game object - on an interior floor
        // is lit by that floor's vertex colour, not the zone's light, and on a
        // transition face partly by the zone's; a unit's ambient eases between
        // the two as it walks.
        if (wmoRenderer) {
            // The groups drawn in the camera's interior pass, which take the
            // camera's fog colour, as does what stands in them.
            if (camera) {
                Frustum frustum;
                frustum.extractFromMatrix(camera->getProjectionMatrix() * camera->getViewMatrix());
                WOWEE_PROFILE_SCOPE("wmo interior pass", Cpu); WOWEE_STEP_TIMER("wmo interior pass");
                wmoRenderer->updateInteriorPass(camera->getPosition(), &frustum);
            }
            const auto& zl = lightingManager->getLightingParams();
            // The terrain's baked shadow halves a world object's direct light
            // only with extShadowQuality below 2.
            const bool bakedShadowCounts = !shadowsEnabled || extShadowQuality_ < 2;
            // The first WMO floor from `startZ` down a thousand yards, unless
            // the ground is nearer; with neither, up a thousand yards from the
            // feet.
            const auto objectFloor = [&](const glm::vec3& feet, float startZ, bool unit) {
                namespace wl = pipeline::wmo_doodad_light;
                const glm::vec3 start(feet.x, feet.y, startZ);
                std::optional<float> ground;
                // Not where the ground has a hole: a shaft or a cave mouth
                // cut through it is no floor, and taking the surface over
                // it as one lit the Undercity lifts as outdoors each time
                // they rose past the height of the ruins above - a flash
                // of daylight on the platform mid-ride.
                if (terrainManager && !terrainManager->isHoleAt(feet.x, feet.y))
                    ground = terrainManager->getHeightAt(feet.x, feet.y);
                auto found = wmoRenderer->floorAlong(start, startZ - wl::kFloorReach);
                if (found && wl::terrainNearer(startZ, ground, found->z)) found.reset();
                const bool groundBelow = ground && *ground <= startZ;
                if (!found && !groundBelow) found = wmoRenderer->floorAlong(feet, feet.z + wl::kFloorReach);
                wl::ObjectFloorState state;
                if (found) {
                    state.light = found->light;
                    state.onWmo = unit;
                }
                state.inBakedShadow = bakedShadowCounts && terrainManager &&
                                      terrainManager->isInBakedShadowAt(feet.x, feet.y);
                return state;
            };
            const auto inPass = [&](const glm::vec3& p) { return wmoRenderer->inInteriorPass(p); };
            // The frame's scale on the zone's light, as updatePerFrameUBO puts
            // it on ambientColor and lightColor: the sun's glare and the Debug
            // Graphics strengths. A world object off any floor takes it too
            // (wmo_doodad_light::drawnObjectLight).
            const float glare = skySystem ? 1.0f - skySystem->getSunGlareDim() : 1.0f;
            const float frameAmbient = glare * std::max(lightingTune_.ambient, 0.0f);
            const float frameDirect = glare * std::max(lightingTune_.sun, 0.0f);
            { WOWEE_PROFILE_SCOPE("lighting: characters", Cpu); WOWEE_STEP_TIMER("lighting: characters");
            if (characterRenderer) {
                characterRenderer->refreshInteriorLights(
                    [&](const glm::vec3& feet) {
                        return objectFloor(feet, feet.z + pipeline::wmo_doodad_light::kUnitFloorAbove, true);
                    },
                    inPass, zl.ambientColor, zl.diffuseColor, deltaTime, wmoRenderer->instanceGeneration(),
                    frameAmbient, frameDirect);
            }
            }
            WOWEE_PROFILE_SCOPE("lighting: game objects", Cpu); WOWEE_STEP_TIMER("lighting: game objects");
            if (m2Renderer) {
                m2Renderer->refreshGameObjectLights(
                    [&](const glm::vec3& feet, float startZ) { return objectFloor(feet, startZ, false); },
                    inPass, wmoRenderer->interiorPassGeneration(), zl.ambientColor, zl.diffuseColor, deltaTime,
                    wmoRenderer->instanceGeneration(), frameAmbient, frameDirect);
            }
        }
        if (waterRenderer) {
            const auto& wl = lightingManager->getLightingParams();
            WaterRenderer::LightWaterColors wc;
            wc.oceanClose = glm::vec4(wl.oceanCloseColor, wl.oceanShallowAlpha);
            wc.oceanFar = glm::vec4(wl.oceanFarColor, wl.oceanDeepAlpha);
            wc.riverClose = glm::vec4(wl.riverCloseColor, wl.waterShallowAlpha);
            wc.riverFar = glm::vec4(wl.riverFarColor, wl.waterDeepAlpha);
            wc.sunColor = wl.sunColor;
            waterRenderer->setLightWaterColors(wc);
        }

        if (lightning) lightning->setEnabled(false);
    }

    // Sync character model position/rotation and animation with follow target
    if (characterInstanceId > 0 && characterRenderer && cameraController && heldCharacter_) {
        // The player stands where it was while the keys move a unit it
        // possesses: its model is not the camera's character now, and is
        // neither moved nor turned by them. Its animation is what its own
        // state asks (the channel it keeps up), not the keys' locomotion.
        characterRenderer->setInstancePosition(characterInstanceId, heldCharacter_->position);
        characterBody_.body = body_yaw::wrap(glm::radians(heldCharacter_->yawDeg));
        characterBodyInstance_ = characterInstanceId;
        characterRenderer->setInstanceRotation(characterInstanceId, glm::vec3(0.0f, 0.0f, characterBody_.body));
        characterRenderer->setInstanceTorsoYaw(characterInstanceId, 0.0f, 0.0f);
        if (animationController_) animationController_->setTurnShuffle(body_yaw::TurnShuffle::None);
    } else if (characterInstanceId > 0 && characterRenderer && cameraController) {
        characterRenderer->setInstancePosition(characterInstanceId, characterPosition);

        // Movement-facing comes from camera controller and is decoupled from LMB orbit.
        bool taxiFlight = animationController_ && animationController_->isTaxiFlight();
        // The facing is the movement facing, strafing too: the server is
        // told where the character faces, and the strafe flag says which way
        // it goes from there. Where the body is drawn is the body yaw below.
        if (taxiFlight || cameraController->isMoving() || cameraController->isRightMouseHeld() ||
            cameraController->isTurningLeft() || cameraController->isTurningRight()) {
            characterYaw = cameraController->getFacingYaw();
        }
        // No turning toward the target in combat. The client turns the player
        // only as the player steers, and this one swung the character round to
        // its target at 360 degrees a second whenever it stood still in a fight
        // - and sent that facing to the server.

        // The body is drawn at its own yaw, brought round to the facing by
        // the unit's animation update (see body_yaw.hpp): held while the player
        // turns, the spine and head looking round, and shuffled after on the
        // spot.
        const bool mounted = animationController_ && animationController_->isMounted();
        uint32_t moveFlags = 0;
        if (cameraController->isMovingForward()) moveFlags |= body_yaw::kForward;
        if (cameraController->isMovingBackward()) moveFlags |= body_yaw::kBackward;
        if (cameraController->isStrafingLeft()) moveFlags |= body_yaw::kStrafeLeft;
        if (cameraController->isStrafingRight()) moveFlags |= body_yaw::kStrafeRight;
        if (cameraController->isTurningLeft()) moveFlags |= body_yaw::kTurnLeft;
        if (cameraController->isTurningRight()) moveFlags |= body_yaw::kTurnRight;
        if (cameraController->isSwimming()) moveFlags |= body_yaw::kSwimming;
        if (cameraController->isFlightAirborne()) moveFlags |= body_yaw::kFlying;
        else if (!cameraController->isGrounded() && !cameraController->isSwimming())
            moveFlags |= body_yaw::kFalling;
        if (cameraController->isAscending()) moveFlags |= body_yaw::kAscending;
        if (cameraController->isDescending()) moveFlags |= body_yaw::kDescending;
        // Dead, the body lies as it fell.
        bool dead = false;
        {
            uint32_t curAnim = 0;
            float curTime = 0.0f, curDuration = 0.0f;
            if (characterRenderer->getAnimationState(characterInstanceId, curAnim, curTime, curDuration))
                dead = curAnim == anim::DEATH || curAnim == anim::DEAD;
        }
        const float facingRad = body_yaw::wrap(glm::radians(characterYaw));
        if (characterBodyInstance_ != characterInstanceId) {
            characterBody_ = body_yaw::State{};
            characterBody_.body = facingRad;
            characterBodyInstance_ = characterInstanceId;
        }
        body_yaw::Input bodyIn;
        bodyIn.facing = facingRad;
        bodyIn.dt = deltaTime;
        bodyIn.moveFlags = moveFlags;
        // The camera stamps +0xabc after the units' update each frame the
        // player is not turning, so the catch-up runs for the frame's time.
        bodyIn.catchUpSeconds = deltaTime;
        bodyIn.turnRate = cameraController->getTurnRateRad();
        bodyIn.inputTurning = (moveFlags & (body_yaw::kTurnLeft | body_yaw::kTurnRight)) != 0 ||
                              cameraController->isMouseSteering();
        // Mounted, the body is the mount's: it lags and shuffles as on foot,
        // and applyMountPositioning draws mount and rider at it. On a taxi
        // the facing is the route's.
        bodyIn.snap = dead || taxiFlight;
        bodyIn.hasSpine = characterRenderer->hasKeyBone(characterInstanceId, 4);
        bodyIn.hasHead = characterRenderer->hasKeyBone(characterInstanceId, 6);
        bodyIn.spineAllowed = !mounted;
        bodyIn.halveSpine = false;  // The player's own unit takes the whole lag on SpineLow first
        const body_yaw::Result body = body_yaw::update(characterBody_, bodyIn);
        // Swimming or flying on foot, the body tilts toward where it goes
        // (swim_pitch.hpp): the pitch it moves at (+0x7ac) moving forward or
        // back - the camera's only while that steers - and 45 degrees with the
        // swim-up and swim-down keys. Mounted, the mount takes the pitch
        // (applyMountPositioning) - swimming this one, flying the one the mount
        // steers by.
        {
            swim_pitch::Motion motion;
            motion.forward = (moveFlags & body_yaw::kForward) != 0;
            motion.backward = (moveFlags & body_yaw::kBackward) != 0;
            motion.strafing = (moveFlags & (body_yaw::kStrafeLeft | body_yaw::kStrafeRight)) != 0;
            motion.ascending = (moveFlags & body_yaw::kAscending) != 0 || cameraController->isSwimRising();
            motion.descending = (moveFlags & body_yaw::kDescending) != 0 || cameraController->isSwimDiving();
            const bool swimOrFly = !dead && !taxiFlight &&
                                   (moveFlags & (mounted ? body_yaw::kSwimming
                                                         : body_yaw::kSwimming | body_yaw::kFlying)) != 0;
            const float movementPitch = (moveFlags & body_yaw::kSwimming) != 0 ? cameraController->getSwimPitchRad()
                                                                               : cameraController->getFlightPitchRad();
            if (swimOrFly) {
                characterSwimPitch_ = swim_pitch::step(characterSwimPitch_,
                                                       swim_pitch::target(motion, movementPitch), deltaTime);
            } else {
                characterSwimPitch_ = 0.0f;
            }
            const float tilt = swim_pitch::active(swimOrFly, motion, characterSwimPitch_) ? characterSwimPitch_ : 0.0f;
            if (mounted && (moveFlags & body_yaw::kSwimming) != 0 && !taxiFlight)
                animationController_->setMountPitchRoll(tilt, 0.0f);
            // Flying, it banks into a turn as well (swim_pitch::stepRoll),
            // from how fast the body's yaw turned this frame.
            const bool flyingNow = swimOrFly && (moveFlags & body_yaw::kFlying) != 0;
            if (flyingNow && deltaTime > 0.0f) {
                const float turned = body_yaw::wrap(characterBody_.body - characterRollYaw_);
                characterRoll_ = swim_pitch::stepRoll(characterRoll_, turned / deltaTime, deltaTime,
                                                      motion.forward || motion.backward);
            } else {
                characterRoll_ = 0.0f;
            }
            characterRollYaw_ = characterBody_.body;
            const float roll = swim_pitch::active(swimOrFly, motion, characterSwimPitch_) || std::abs(characterRoll_) > 0.01f
                                   ? characterRoll_ : 0.0f;
            // The model faces +X: a nose-up pitch turns it about its own Y
            // axis the negative way, and the bank about its X - composed yaw,
            // pitch, roll as the client does (CharacterRenderer::getModelMatrix).
            characterRenderer->setInstanceRotation(characterInstanceId,
                                                   glm::vec3(roll, -tilt, characterBody_.body));
        }
        characterRenderer->setInstanceTorsoYaw(characterInstanceId, body.spineYaw, body.headYaw);

        // Turning on the spot shuffles, standing up and alive.
        if (animationController_) {
            animationController_->setTurnShuffle(body_yaw::turnShuffle(
                moveFlags, body.step, !dead && !taxiFlight && !cameraController->isSitting()));
            if (mounted) animationController_->setMountBodyYaw(glm::degrees(characterBody_.body));
        }

        // Update animation based on movement state (delegated to AnimationController §4.2)
        if (animationController_) {
            WOWEE_PROFILE_SCOPE("player animation", Cpu); WOWEE_STEP_TIMER("player animation");
            animationController_->setDeltaTime(deltaTime);
            animationController_->updateCharacterAnimation();
        }
    }

    // Update terrain streaming
    if (terrainManager && camera) {
        // About what the camera turns about - the character or a possessed
        // unit - not the eye orbiting it, so a turn of the camera loads and
        // unloads nothing; a cinematic's camera flies free and is its own.
        std::optional<glm::vec3> focus;
        if (!cinematicView_ && cameraController) {
            if (const glm::vec3* target = cameraController->getFollowTarget()) focus = *target;
        }
        terrainManager->setStreamFocus(focus);
        auto terrStart = std::chrono::steady_clock::now();
        { WOWEE_STEP_TIMER("terrain streaming"); terrainManager->update(*camera, deltaTime); }
        float terrMs = std::chrono::duration<float, std::milli>(
            std::chrono::steady_clock::now() - terrStart).count();
        if (terrMs > 50.0f) {
            LOG_WARNING("SLOW terrainManager->update: ", terrMs, "ms");
        }
    }

    // Update sky system (skybox time, star twinkle, clouds, celestial moon phases)
    if (skySystem) {
        WOWEE_PROFILE_SCOPE("sky", Cpu); WOWEE_STEP_TIMER("sky");
        skySystem->update(deltaTime);
    }
    if (updateSkyboxLayers() && skyboxModelRenderer_ && camera) {
        skyboxModelRenderer_->update(deltaTime, camera->getPosition(),
            camera->getProjectionMatrix() * camera->getViewMatrix());
    }
    { WOWEE_PROFILE_SCOPE("stars", Cpu); WOWEE_STEP_TIMER("stars"); updateStarsModel(deltaTime); }

    if (waterMotes_ && camera) waterMotes_->update(deltaTime, *camera, cameraLiquidType_);
    // Update weather particles
    if (weather && camera) {
        Weather::FrameInput in;
        in.deltaTime = deltaTime;
        in.cameraPosition = camera->getPosition();
        in.cameraRight = camera->getRight();
        in.cameraUp = camera->getUp();
        in.playerPosition = characterPosition;
        in.playerYawDeg = characterYaw;
        in.riding = animationController_ && animationController_->isTaxiFlight();
        in.viewportWidth = activeRenderExtent_.width ? activeRenderExtent_.width
                                                     : (vkCtx ? vkCtx->getSwapchainExtent().width : 0);
        WOWEE_PROFILE_SCOPE("weather", Cpu); WOWEE_STEP_TIMER("weather");
        weather->update(in);
        // Drawn wherever the camera is, as the client draws it: rain stays out of a
        // building or a cave because each drop is traced against the highest
        // surface over its cell - the roof, the hill's terrain over a cave
        // (HeightCache), not by hiding the weather. The camera's interior group
        // is kept for the rain's rings on water alone (rain_ripple, a
        // WoWee-only RT effect).
        const bool indoors = wmoRenderer && wmoRenderer->isInsideInteriorWMO(in.cameraPosition.x,
                                                                             in.cameraPosition.y,
                                                                             in.cameraPosition.z);
        if (indoors != weatherIndoors_) {
            weatherIndoors_ = indoors;
            LOG_INFO("Weather: the camera is ", indoors ? "indoors" : "outdoors", " (rain rings on water only)");
        }
    }

    // The rain and storm the water answers (wave_spectrum::weatherWaves),
    // eased with a time constant of six seconds so the sea builds up as the
    // weather comes in and calms after it, not in a step.
    {
        float rain = 0.0f;
        float storm = 0.0f;
        if (weather) {
            const bool raining = weather->getWeatherType() == Weather::Type::RAIN;
            const float intensity = weather->getIntensity();
            rain = raining ? intensity : 0.0f;
            storm = wave_spectrum::storminess(raining, weather->weatherId(), intensity);
        }
        const float ease = 1.0f - std::exp(-std::max(deltaTime, 0.0f) / 6.0f);
        waterRain_ += (rain - waterRain_) * ease;
        waterStorm_ += (storm - waterStorm_) * ease;
        // The physics waves' wind takes its own way there, on the ladder of
        // winds (wave_spectrum::easeRung): the same start, but done in
        // seconds rather than a minute, the stretch where two rungs' waves
        // are summed.
        const float targetRung =
            wave_spectrum::rungPosition(wave_spectrum::weatherWaves(rain, storm, weatherWaveStrength_).windScale);
        waterWindRung_ = wave_spectrum::easeRung(waterWindRung_, targetRung, deltaTime);
    }

    // Update lightning (storm / heavy rain)
    if (lightning && camera && lightning->isEnabled()) {
        lightning->update(deltaTime, *camera);
    }

    // Update swim effects
    if (swimEffects && camera && cameraController && waterRenderer) {
        WOWEE_PROFILE_SCOPE("swim effects", Cpu); WOWEE_STEP_TIMER("swim effects");
        swimEffects->setSurfaceRipplesShown(!waterRenderer->rtWaterDrawn());
        swimEffects->setCameraRideOffset(cameraRideOffset_);
        swimEffects->update(*camera, *cameraController, *waterRenderer, liquidWorld(), deltaTime);
    }

    // Surface disturbance the character leaves in the water. The droplet spray
    // is thrown by SwimEffects above; this is the froth on the surface itself,
    // which has to come from the water shader to move and light with the water.
    if (waterRenderer && camera && cameraController) {
        glm::vec3 charPos = camera->getPosition();
        const glm::vec3* followTarget = cameraController->getFollowTarget();
        if (cameraController->isThirdPerson() && followTarget) {
            charPos = *followTarget;
        }

        const bool swimming = cameraController->isSwimming();
        float intensity = 0.0f;
        bool wading = false;
        // The depths below are those of a body of the client's own height
        // (73/36 yards). A taller one - a rider's, with its mount under it -
        // wades and floats that much deeper.
        const float bodies = cameraController->collisionHeight() / (73.0f / 36.0f);

        const auto waterH = liquid_query::surfaceOverUnit(liquidWorld(), charPos);
        if (cameraController->isMoving()) {
            if (waterH) {
                if (swimming) {
                    // A wake only exists where the swimmer meets the surface -
                    // diving deep leaves the surface undisturbed.
                    const float below = (*waterH - charPos.z) / bodies;
                    intensity = glm::clamp(1.0f - (below - 0.6f) / 1.4f, 0.0f, 1.0f);
                } else {
                    // Ankle-deep barely marks the water; thigh-deep throws the
                    // most, past which the character starts swimming anyway.
                    const float depth = (*waterH - charPos.z) / bodies;
                    if (depth > 0.03f && depth < 1.8f) {
                        wading = true;
                        intensity = glm::clamp(depth / 0.6f, 0.3f, 1.0f);
                    }
                }
            }
        }

        const float yawRad = glm::radians(cameraController->getYaw());
        const glm::vec2 travelDir(std::sin(yawRad), -std::cos(yawRad));
        WOWEE_PROFILE_SCOPE("water wake", Cpu); WOWEE_STEP_TIMER("water wake");
        // The other units in the traced water (unitInRtWater): the client's
        // every unit in liquid ripples (SwimEffects), and with its ripples not
        // drawn over the traced water they disturb it as the character does - a
        // trail by the same rules, wading or swimming.
        rtWaterUnitClock_ += deltaTime;
        // Nearest first: the character keeps its own part of the trail's
        // points and of the rings, and the units share the rest, a nearer
        // one more than a far one, each at least a few (water_unit_share.hpp),
        // so a crowd out to 150 yards all disturb the water.
        std::sort(rtWaterUnits_.begin(), rtWaterUnits_.end(), [&](const RtWaterUnit& a, const RtWaterUnit& b) {
            const glm::vec2 da(a.feet - charPos);
            const glm::vec2 db(b.feet - charPos);
            return glm::dot(da, da) < glm::dot(db, db);
        });
        // Main thread only; kept to keep its capacity, as lightScratch below.
        static std::vector<float> unitYards;
        unitYards.clear();
        for (const RtWaterUnit& u : rtWaterUnits_) unitYards.push_back(glm::length(glm::vec2(u.feet - charPos)));
        const auto shares = water_share::shareOut(unitYards, swim_wave::kMaxWaves - swim_wave::kOwnRings,
                                                  static_cast<size_t>(kMaxWakePoints - kOwnWakePoints));
        for (size_t ui = 0; ui < rtWaterUnits_.size(); ++ui) {
            const RtWaterUnit& u = rtWaterUnits_[ui];
            RtWaterUnitState& st = rtWaterUnitStates_[u.guid];
            st.seen = rtWaterUnitClock_;
            st.share = shares[ui];
            st.yards = unitYards[ui];
            const glm::vec2 at(u.feet.x, u.feet.y);
            if (st.hasLast) {
                const glm::vec2 step = at - st.last;
                if (glm::dot(step, step) > 1e-4f) st.travelDir = glm::normalize(step);
            }
            st.last = at;
            st.hasLast = true;
            const float depth = u.waterZ - u.feet.z;
            float unitIntensity = 0.0f;
            bool unitWading = false;
            if (u.moving) {
                if (u.swimming || depth >= 1.8f) {
                    unitIntensity = glm::clamp(1.0f - (depth - 0.6f) / 1.4f, 0.0f, 1.0f);
                } else if (depth > 0.03f) {
                    unitWading = true;
                    unitIntensity = glm::clamp(depth / 0.6f, 0.3f, 1.0f);
                }
            }
            waterRenderer->unitWake({u.guid, at, st.travelDir, unitIntensity, unitWading, st.share.wakePoints});
        }
        waterRenderer->updateWake(deltaTime, glm::vec2(charPos.x, charPos.y),
                                  travelDir, intensity, wading);

        // The swimmer's small waves, from its hands and body at the surface.
        namespace sw = swim_wave;
        sw::age(swimWaves_, deltaTime);
        const auto waterZ = rtSwimWaves_ ? waterH : std::nullopt;
        if (waterZ && characterRenderer && characterInstanceId != 0) {
            for (uint32_t hand : {1u, 2u}) {
                glm::mat4 at(1.0f);
                if (characterRenderer->getAttachmentTransform(characterInstanceId, hand, at)) {
                    sw::limbMoved(swimWaves_, swimLimbs_[hand - 1], glm::vec3(at[3]), *waterZ, deltaTime);
                }
            }
            if (swimming) {
                sw::limbMoved(swimWaves_, swimLimbs_[2], glm::vec3(charPos.x, charPos.y, *waterZ), *waterZ,
                              deltaTime);
            }
        }
        // The other units' rings, from their hands and a swimmer's body, as
        // the character's; each within its share, the character's kept.
        if (rtSwimWaves_) {
            for (const RtWaterUnit& u : rtWaterUnits_) {
                RtWaterUnitState& st = rtWaterUnitStates_[u.guid];
                const bool body = u.swimming || u.waterZ - u.feet.z >= 1.8f;
                const int limbs = body ? 3 : 2;
                auto count = [&](sw::Made made) {
                    if (made == sw::Made::Ring) ++st.ringsMade;
                    if (made == sw::Made::OverShare) ++st.ringsOverShare;
                    if (made == sw::Made::Full) ++st.ringsDropped;
                };
                if (characterRenderer && u.instanceId != 0) {
                    for (uint32_t hand : {1u, 2u}) {
                        glm::mat4 at(1.0f);
                        if (characterRenderer->getAttachmentTransform(u.instanceId, hand, at)) {
                            count(sw::unitLimbMoved(swimWaves_, st.limbs[hand - 1], glm::vec3(at[3]), u.waterZ,
                                                    deltaTime, u.guid, st.share.rings, limbs));
                        }
                    }
                }
                if (body) {
                    count(sw::unitLimbMoved(swimWaves_, st.limbs[2], glm::vec3(u.feet.x, u.feet.y, u.waterZ),
                                            u.waterZ, deltaTime, u.guid, st.share.rings, limbs));
                }
            }
        }
        waterRenderer->setSwimWaves(swimWaves_);

        // WOWEE_RIPPLE_DIAG=1: every five seconds, the other units in the
        // traced water (the most at once, the farthest from the character)
        // and the trail's points and rings they and the character have.
        static const bool kRippleDiag = std::getenv("WOWEE_RIPPLE_DIAG") != nullptr;
        rtWaterUnitsPeak_ = std::max(rtWaterUnitsPeak_, rtWaterUnits_.size());
        if (kRippleDiag && rtWaterUnitClock_ - rtWaterDiagClock_ >= 5.0f) {
            rtWaterDiagClock_ = rtWaterUnitClock_;
            const RtWaterUnit* farUnit = nullptr;
            float farthest = 0.0f;
            for (const RtWaterUnit& u : rtWaterUnits_) {
                const float d = glm::length(glm::vec2(u.feet - charPos));
                if (!farUnit || d > farthest) {
                    farUnit = &u;
                    farthest = d;
                }
            }
            const auto [ownPoints, unitPoints] = waterRenderer->wakePointCounts();
            const auto losses = waterRenderer->takeWakeLosses();
            size_t ownRings = 0;
            for (const sw::Wave& w : swimWaves_) ownRings += w.owner == 0 ? 1u : 0u;
            LOG_WARNING("RT water ripples: drawn=", waterRenderer->rtWaterDrawn() ? 1 : 0, " ",
                        rtWaterUnits_.size(), " units in the water (peak ", rtWaterUnitsPeak_, "; farthest ",
                        farthest, " yd, depth ", farUnit ? farUnit->waterZ - farUnit->feet.z : 0.0f, " moving ",
                        farUnit && farUnit->moving ? 1 : 0, " swimming ", farUnit && farUnit->swimming ? 1 : 0, "), ",
                        rtWaterUnitStates_.size(), " tracked, wake points ", ownPoints, " own + ", unitPoints,
                        " units of ", kMaxWakePoints, " (units' points dropped ", losses.dropped, ", shortened ",
                        losses.shortened, "), rings ", ownRings, " own + ", swimWaves_.size() - ownRings,
                        " units of ", sw::kMaxWaves);
            // Each unit in the water: how far, its share, what it has now,
            // and its rings since the last line - made, not made at its
            // share (its cooldown keeps it under), not made for want of room.
            for (const RtWaterUnit& u : rtWaterUnits_) {
                RtWaterUnitState& st = rtWaterUnitStates_[u.guid];
                size_t rings = 0;
                for (const sw::Wave& w : swimWaves_) rings += w.owner == u.guid ? 1u : 0u;
                LOG_WARNING("RT water unit 0x", std::hex, u.guid, std::dec, " ", st.yards, " yd moving ",
                            u.moving ? 1 : 0, " swimming ", u.swimming ? 1 : 0, " share rings ", st.share.rings,
                            " points ", st.share.wakePoints, ": rings ", rings, " points ",
                            waterRenderer->wakePointsOf(u.guid), "; rings made ", st.ringsMade, " at share ",
                            st.ringsOverShare, " dropped ", st.ringsDropped);
                st.ringsMade = st.ringsOverShare = st.ringsDropped = 0;
            }
            rtWaterUnitsPeak_ = rtWaterUnits_.size();
        }
        std::erase_if(rtWaterUnitStates_,
                      [&](const auto& entry) { return rtWaterUnitClock_ - entry.second.seen > 5.0f; });
    }
    rtWaterUnits_.clear();

    // Update mount dust effects
    if (mountDust) {
        mountDust->update(deltaTime);

        // Spawn dust when mounted and moving on ground
        if ((animationController_ && animationController_->isMounted()) && camera && cameraController && !(animationController_ && animationController_->isTaxiFlight())) {
            bool isMoving = cameraController->isMoving();
            bool onGround = cameraController->isGrounded();

            if (isMoving && onGround) {
                // Calculate velocity from camera direction and speed
                glm::vec3 forward = camera->getForward();
                float speed = cameraController->getMovementSpeed();
                glm::vec3 velocity = forward * speed;
                velocity.z = 0.0f;  // Ignore vertical component

                // Spawn dust at mount's feet (slightly below character position)
                float mho = animationController_ ? animationController_->getMountHeightOffset() : 0.0f;
                glm::vec3 dustPos = characterPosition - glm::vec3(0.0f, 0.0f, mho * 0.8f);
                mountDust->spawnDust(dustPos, velocity, isMoving);
            }
        }
    }
    // Update level-up effect
    if (levelUpEffect) {
        levelUpEffect->update(deltaTime);
    }
    // Update transient spell visual instances (delegated to SpellVisualSystem §4.4)
    { WOWEE_PROFILE_SCOPE("spell visuals", Cpu); WOWEE_STEP_TIMER("spell visuals"); if (spellVisualSystem_) spellVisualSystem_->update(deltaTime); }


    // Launch M2 doodad animation on background thread (overlaps with character animation + audio)
    std::future<void> m2AnimFuture;
    const core::JoinOnExit m2AnimJoin(m2AnimFuture);
    bool m2AnimLaunched = false;
    if (m2Renderer && camera) {
        float m2DeltaTime = deltaTime;
        glm::vec3 m2CamPos = camera->getPosition();
        glm::mat4 m2ViewProj = camera->getProjectionMatrix() * camera->getViewMatrix();
        m2AnimFuture = core::ThreadPool::frameWorkers().submit(
            [this, m2DeltaTime, m2CamPos, m2ViewProj]() {
                m2Renderer->update(m2DeltaTime, m2CamPos, m2ViewProj);
            });
        m2AnimLaunched = true;
    }

    // Update character animations (runs in parallel with M2 animation above)
    if (characterRenderer && camera) {
        WOWEE_PROFILE_SCOPE("animation: characters", Cpu); WOWEE_STEP_TIMER("animation: characters");
        const glm::mat4 viewProjection = camera->getViewProjectionMatrix();
        characterRenderer->update(deltaTime, camera->getPosition(), &viewProjection);
    }

    // Update AudioEngine (cleanup finished sounds, etc.)
    audio::AudioEngine::instance().update(deltaTime);

    // M2Renderer::update may rebuild the instance spatial index when streaming
    // marked it dirty. Footprint spawning below performs an M2 floor query and
    // traverses that same index. Joining only after footsteps allowed the main
    // thread to walk unordered_map nodes while the animation worker cleared and
    // rebuilt them, producing a SIGSEGV in M2Renderer::gatherCandidates. Keep
    // the useful overlap with character animation and audio above, but finish
    // structural M2 work before any main-thread collision query.
    if (m2AnimLaunched) {
        WOWEE_PROFILE_SCOPE("join m2 animation", Cpu); WOWEE_STEP_TIMER("join m2 animation");
        try { m2AnimFuture.get(); }
        catch (const std::exception& e) { LOG_ERROR("M2 animation worker: ", e.what()); }
        m2AnimLaunched = false;
    }
    // The units' particle twins, posed from the units as they were just
    // animated, and only then their particles stepped: a torch's flame on a
    // running bearer's hand emits from the hand as it is drawn this frame.
    // The posing stays here - it writes the instances' poses, which the light
    // gathering and the blob shadows below read - but the stepping itself,
    // the emission and the particles and ribbons over every emitter in range,
    // runs on a frame worker: it writes only each instance's own particles,
    // and nothing the main thread does before the join below touches them.
    // Joined on the way out as well, should anything in between throw: the
    // next frame may drop what the step reads.
    std::future<void> particleStepFuture;
    const core::JoinOnExit particleStepJoin(particleStepFuture);
    if (m2Renderer) {
        WOWEE_PROFILE_SCOPE("particle twins", Cpu); WOWEE_STEP_TIMER("particle twins");
        if (particleTwinPoser_) particleTwinPoser_();
        particleStepFuture = core::ThreadPool::frameWorkers().submit([this, deltaTime]() {
            WOWEE_PROFILE_SCOPE("worker: particle step", Worker);
            m2Renderer->stepPosedParticles(deltaTime);
        });
    }
    // The client's M2 point lights outside the ray traced lighting, this
    // frame's (m2_vertex_lights.hpp): every model's and every unit's that was
    // just animated, gathered once both are posed, before anything is drawn.
    if (m2Renderer) {
        const bool vertexLights = !(rtLighting_ && rtLighting_->active());
        m2Renderer->gatherVertexLights(vertexLights, [this](m2_vertex_lights::Grid& grid) {
            if (characterRenderer) characterRenderer->addVertexLights(grid);
        });
        if (characterRenderer) characterRenderer->setVertexLightGrid(&m2Renderer->vertexLightGrid());
    }

    // What the models' events play, now the step that found them is done - and
    // the camera shakes they start, by SpellEffectCameraShakes as a spell
    // kit's.
    if (m2Renderer) {
        getM2EventSounds().update(*m2Renderer, cachedAssetManager, [this](uint32_t shakesId, const glm::vec3& at) {
            if (spellVisualSystem_) spellVisualSystem_->playCameraShakes(shakesId, at);
        });
    }

    // Footsteps: age visual prints, then let authored footfall events add new ones.
    { WOWEE_PROFILE_SCOPE("footprints", Cpu); WOWEE_STEP_TIMER("footprints"); if (footprintRenderer) footprintRenderer->update(deltaTime); }

    // The blob shadows under the units: with shadowLOD 1 and while
    // extShadowQuality is below 1, which it is here whenever the dynamic
    // shadows are off. The ground under each is gathered now, before the frame
    // is recorded on other threads.
    if (blobShadowRenderer) {
        blobCasters_.clear();
        const int shadowLOD = std::atoi(
            addons::storedCVarValue("shadowLOD", "1").c_str());
        const int extShadowQuality = shadowsEnabled ? extShadowQuality_ : 0;
        // Not under the ray traced lighting: every unit casts its traced
        // shadow there (character_renderer_rt.cpp), and a blob beneath it
        // would be a second shadow, round and pointing nowhere.
        const bool tracedShadows = rtLighting_ && rtLighting_->active();
        if (characterRenderer && camera && !tracedShadows && blob_shadow::drawn(shadowLOD, extShadowQuality)) {
            characterRenderer->collectBlobShadows(blobCasters_);
            if (lightingTune_.blobShadow != 1.0f) {
                const float s = std::clamp(lightingTune_.blobShadow, 0.0f, 1.0f);
                for (auto& c : blobCasters_) c.alpha *= s;
            }
        }
        blobShadowRenderer->prepare(vkCtx ? vkCtx->getCurrentFrame() : 0, blobCasters_,
                                    camera ? camera->getViewProjectionMatrix() : glm::mat4(1.0f),
                                    terrainManager.get(), wmoRenderer.get(), m2Renderer.get());
        // The circle under the target, laid on the ground the same way, turned
        // with the camera's bearing.
        std::optional<blob_shadow::Projection> circle;
        // Where the target stands this frame, as its model is drawn
        // (setSelectionCircleTarget).
        selectionCircle_.reset();
        if (selectionTarget_ != 0 && selectionCirclePlace_) {
            if (const auto place = selectionCirclePlace_(selectionTarget_)) {
                selectionCircle_ = SelectionCircle{place->first, place->second, selectionColor_};
            }
        }
        if (selectionCircle_ && camera) {
            circle = selection_circle::project(selectionCircle_->position, selectionCircle_->radius,
                                               camera->getPosition());
        }
        blobShadowRenderer->prepareSelection(circle, selectionCircle_ ? selectionCircle_->color : glm::vec4(0.0f),
                                             camera ? camera->getViewProjectionMatrix() : glm::mat4(1.0f),
                                             terrainManager.get(), wmoRenderer.get(), m2Renderer.get());
        // The pet's ring, laid the same way about the pet.
        std::optional<blob_shadow::Projection> pulseCircle;
        glm::vec4 pulseColor(0.0f);
        if (petPulseGuid_ != 0 && selectionCirclePlace_ && camera) {
            if (const auto place = selectionCirclePlace_(petPulseGuid_)) {
                if (const auto pulse = selection_circle::petPulse(place->second, petPulseMs_)) {
                    pulseCircle = selection_circle::project(place->first, pulse->radius, camera->getPosition());
                    pulseColor = pulse->color;
                }
            }
        }
        blobShadowRenderer->preparePetPulse(pulseCircle, pulseColor,
                                            camera ? camera->getViewProjectionMatrix() : glm::mat4(1.0f),
                                            terrainManager.get(), wmoRenderer.get(), m2Renderer.get());
        // A click-to-move's place: the selection texture, white, laid square to
        // the world (an identity turn, so the "camera" for the bearing is put a
        // yard south of it).
        std::optional<blob_shadow::Projection> markerCircle;
        if (moveMarker_) {
            markerCircle = selection_circle::project(moveMarker_->first, moveMarker_->second,
                                                     moveMarker_->first - glm::vec3(0.0f, 1.0f, 0.0f));
        }
        blobShadowRenderer->prepareMoveMarker(markerCircle, glm::vec4(1.0f),
                                              camera ? camera->getViewProjectionMatrix() : glm::mat4(1.0f),
                                              terrainManager.get(), wmoRenderer.get(), m2Renderer.get());
        // A spell's circle on the place under the cursor.
        std::optional<blob_shadow::Projection> spellCircle;
        if (spellTargetCircle_) {
            spellCircle = spell_target_circle::project(spellTargetCircle_->position, spellTargetCircle_->radius);
        }
        blobShadowRenderer->prepareSpellTarget(spellCircle, spellTargetCircle_ && spellTargetCircle_->unacceptable,
                                               camera ? camera->getViewProjectionMatrix() : glm::mat4(1.0f),
                                               terrainManager.get(), wmoRenderer.get(), m2Renderer.get(),
                                               waterRenderer.get());
        // A vehicle's aim preview's ground texture where its shot lands.
        std::optional<blob_shadow::Projection> aimImpact;
        if (aimPreview_) {
            aimImpact = spell_target_circle::projectTurned(aimPreview_->impact, aimPreview_->impactTexRadius,
                                                           aimPreview_->facing);
        }
        blobShadowRenderer->prepareAimImpact(aimImpact, aimPreview_ ? aimPreview_->impactTexture : std::string(),
                                             aimPreview_ ? aimPreview_->shown : 0.0f,
                                             camera ? camera->getViewProjectionMatrix() : glm::mat4(1.0f),
                                             terrainManager.get(), wmoRenderer.get(), m2Renderer.get());
    }
    { WOWEE_PROFILE_SCOPE("footsteps", Cpu); WOWEE_STEP_TIMER("footsteps"); if (animationController_) animationController_->updateFootsteps(deltaTime); }

    // Activity SFX + mount ambient sounds: delegated to AnimationController (§4.2)

    // Ambient environmental sounds + zone/music transitions (delegated to AudioCoordinator)
    if (audioCoordinator_) {
        audio::ZoneAudioContext zctx;
        zctx.deltaTime = deltaTime;
        if (lightingManager) {
            zctx.gameTimeHours = lightingManager->getTimeOfDayHours();
        }
        zctx.place = ambiencePlace_;
        zctx.playerPosition = characterPosition;
        if (const auto* gh = core::Application::getInstance().getGameHandler()) {
            zctx.weatherId = gh->getWeatherType();
            zctx.weatherSerial = gh->getWeatherSerial();
            zctx.worldStates = &gh->getWorldStates();
        }
        zctx.cameraLiquidType = cameraLiquidType_;
        if (waterRenderer) {
            zctx.liquidQuery = [this](const glm::vec3& at, float radius) {
                // The ground's, and the buildings' the portal walk from the
                // player's groups meets.
                WMORenderer::LiquidSources sources;
                if (wmoRenderer) sources = wmoRenderer->liquidSourcesAt(at, playerLinks_);
                return waterRenderer->liquidCellsNear(at, radius, sources.ground, sources.groups);
            };
        }
        zctx.screenEffectAmbienceId = screenEffectAmbience_;
        zctx.screenEffectZoneMusicId = screenEffectZoneMusic_;
        zctx.assetManager = core::Application::getInstance().getAssetManager();
        WOWEE_PROFILE_SCOPE("zone audio", Cpu); WOWEE_STEP_TIMER("zone audio");
        audioCoordinator_->updateZoneAudio(zctx);
    }

    // Update performance HUD
    if (performanceHUD) {
        performanceHUD->update(deltaTime);
    }

    // The particle step joins here, before the cache hygiene below: a cleanup
    // can drop the models and instances the step reads. Nothing between the
    // step and here touches an instance's particles - the light gathering and
    // the event sounds read what the step does not write, and the blob
    // shadows, footprints and zone audio read geometry and game state.
    if (particleStepFuture.valid()) {
        WOWEE_PROFILE_SCOPE("join particle step", Cpu); WOWEE_STEP_TIMER("join particle step");
        try { particleStepFuture.get(); }
        catch (const std::exception& e) { LOG_ERROR("particle step worker: ", e.what()); }
    }

    // Periodic cache hygiene: drop model GPU data no longer referenced by active instances.
    static float modelCleanupTimer = 0.0f;
    modelCleanupTimer += deltaTime;
    // The system asked for memory back (iOS's memory warning, Android's
    // onTrimMemory): a phone ends an app that ignores it. Once per warning,
    // the file cache goes and the cleanup runs now, letting go of every
    // creature model nothing draws rather than only those unused for five
    // minutes. All of it loads again when it is next needed.
    const double lowAt = systemLowAt_.load();
    const bool freeForSystem = lowAt > systemLowFreedAt_;
    if (freeForSystem) {
        systemLowFreedAt_ = lowAt;
        if (cachedAssetManager) cachedAssetManager->clearFileCache();
        modelCleanupTimer = 5.0f;
    }
    if (modelCleanupTimer >= 5.0f) {
        // Both can wait for the device to go idle when there is something to
        // free, which shows up as a worst-case spike every five seconds.
        WOWEE_PROFILE_SCOPE("model cache cleanup (every 5s)", Cpu); WOWEE_STEP_TIMER("model cache cleanup (every 5s)");
        if (wmoRenderer) {
            wmoRenderer->cleanupUnusedModels();
        }
        if (m2Renderer) {
            m2Renderer->cleanupUnusedModels();
        }
        // The idle texture trim (user 2026-12-05): a few cached textures
        // nothing points at and nothing asked for in five minutes - never in
        // combat, while a world loads, or in the first minute on a new map.
        {
            const auto now = std::chrono::steady_clock::now();
            auto& app = core::Application::getInstance();
            const auto* gh = app.getGameHandler();
            const auto* loader = app.getWorldLoader();
            const uint32_t mapId = gh ? gh->getCurrentMapId() : 0xFFFFFFFFu;
            if (mapId != textureTrimMapId_) {
                textureTrimMapId_ = mapId;
                textureTrimMapSince_ = now;
            }
            const bool loading = (loader && loader->isWorldEntryUnderway()) || app.loadingScreenUp();
            if (gh && !loading && !gh->isInCombat() && now - textureTrimMapSince_ >= std::chrono::seconds(60)) {
                if (m2Renderer) m2Renderer->trimIdleTextures();
                if (terrainRenderer) terrainRenderer->trimIdleTextures();
            }
        }
        // A creature display's model five minutes after the last creature
        // drawn with it went: long enough that walking off and straight back
        // finds it still loaded, and the spawner loads it again in the
        // background if not (EntitySpawner::forgetUnloadedModels).
        if (characterRenderer) {
            // A test hook (with WOWEE_AUTO_LUA only): WOWEE_MODEL_UNLOAD_SECONDS
            // shortens the wait, so a scripted run can see a model go and come back.
            static const long graceSeconds = [] {
                const char* lua = std::getenv("WOWEE_AUTO_LUA");
                const char* v = std::getenv("WOWEE_MODEL_UNLOAD_SECONDS");
                return (lua && *lua && v && *v) ? std::max(1L, std::atol(v)) : 300L;
            }();
            characterRenderer->cleanupUnusedModels(
                std::chrono::seconds(freeForSystem ? 0L : graceSeconds));
        }
        modelCleanupTimer = 0.0f;
    }

    auto updateEnd = std::chrono::steady_clock::now();
    lastUpdateMs = std::chrono::duration<double, std::milli>(updateEnd - updateStart).count();
}

void Renderer::runDeferredWorldInitStep(float deltaTime) {
    if (!deferredWorldInitEnabled_ || !deferredWorldInitPending_ || !cachedAssetManager) return;
    if (deferredWorldInitCooldown_ > 0.0f) {
        deferredWorldInitCooldown_ = std::max(0.0f, deferredWorldInitCooldown_ - deltaTime);
        if (deferredWorldInitCooldown_ > 0.0f) return;
    }

    switch (deferredWorldInitStage_) {
        case 0:
            if (audioCoordinator_->getAmbientSoundManager()) {
                audioCoordinator_->getAmbientSoundManager()->initialize(cachedAssetManager);
            }
            break;
        case 1:
            if (audioCoordinator_->getUiSoundManager()) audioCoordinator_->getUiSoundManager()->initialize(cachedAssetManager);
            break;
        case 2:
            if (audioCoordinator_->getCombatSoundManager()) audioCoordinator_->getCombatSoundManager()->initialize(cachedAssetManager);
            break;
        case 3:
            // Nothing left at this stage; the later ones keep their numbers.
            break;
        case 4:
            break;
        case kDeferredWorldTexturesStage:
            loadDeferredWorldTextures();
            break;
        default:
            deferredWorldInitPending_ = false;
            return;
    }

    deferredWorldInitStage_++;
    deferredWorldInitCooldown_ = 0.12f;
}

void Renderer::loadDeferredWorldTextures() {
    if (skySystem) skySystem->loadTextures(cachedAssetManager);
    // The swim effects keep the render pass they draw into as a bare handle,
    // set when they were last told (syncSwimEffectsTargetPass). That pass is
    // the scene continuation or ImGui pass of the context, or the water's
    // single-sampled one, and a swapchain rebuild destroys the context's
    // passes and makes new ones. The loading screen rebuilds the swapchain
    // whenever it finds it dirty (a resize, a capture hook hiding the window
    // for a moment), and the world loader's warm-up keeps calling update(),
    // which reaches this step, without a beginFrame in between to hand the
    // spray the new pass. The ripple pipeline was then built against a
    // destroyed VkRenderPass, and the driver faulted inside
    // vkCreateGraphicsPipelines: two world entries in ten on 2026-11-08.
    // Asked again here, as beginFrame asks, so the build gets a live pass.
    refreshSwimEffectsPass();
    if (swimEffects) swimEffects->loadRippleTextures(cachedAssetManager);
    if (footprintRenderer && !footprintRenderer->initialize(this, vkCtx, perFrameSetLayout, cachedAssetManager))
        LOG_WARNING("Footprint renderer re-init failed (non-fatal)");
    if (blobShadowRenderer && !blobShadowRenderer->initialize(vkCtx, perFrameSetLayout, cachedAssetManager))
        LOG_WARNING("Blob shadow renderer re-init failed (non-fatal)");
    if (weather) weather->loadAssets(cachedAssetManager);
    if (waterMotes_) waterMotes_->loadAssets(cachedAssetManager);
}

void Renderer::setSelectionCircleTarget(uint64_t guid, const glm::vec4& color) {
    selectionTarget_ = guid;
    selectionColor_ = color;
}

void Renderer::setSpellTargetCircle(const glm::vec3& pos, float radius, bool unacceptable) {
    spellTargetCircle_ = SpellTargetCircle{pos, radius, unacceptable};
}

void Renderer::clearSpellTargetCircle() {
    spellTargetCircle_.reset();
}

bool Renderer::cameraMouseSteering() const {
    // The input's 0x2000001 - the right button or mouselook.
    return cameraController && cameraController->isMouseSteering();
}

void Renderer::setVehicleAimPreview(std::optional<game::vehicle_aim_arc::Preview> preview) {
    aimPreview_ = std::move(preview);
    if (aimPreview_ && !aimArc_ && vkCtx && cachedAssetManager) {
        aimArc_ = std::make_unique<VehicleAimArcRenderer>();
        if (!aimArc_->initialize(vkCtx, perFrameSetLayout, cachedAssetManager)) {
            LOG_WARNING("Vehicle aim preview initialization failed (non-fatal)");
            aimArc_.reset();
        }
    }
    if (aimArc_) {
        if (aimPreview_) aimArc_->setStrip(aimPreview_->strip, aimPreview_->arcTexture);
        else aimArc_->clear();
    }
    updateAimImpactModels();
}

void Renderer::updateAimImpactModels() {
    // Each of the row's two impact models stood where the shot lands, turned to
    // the mover's facing, its radius the row's (+0x6c, +0x70) over the model's
    // own (the header's +0xb8), at the preview's alpha (+0x178).
    M2Renderer* m2 = m2Renderer.get();
    SpellVisualSystem* svs = spellVisualSystem_.get();
    for (int i = 0; i < 2; ++i) {
        std::string path = aimPreview_ ? aimPreview_->impactModels[i] : std::string();
        while (!path.empty() && (path.back() == ' ' || path.back() == '\t')) path.pop_back();
        // An .mdx is the M2 of the same name.
        if (path.size() > 4) {
            std::string ext = path.substr(path.size() - 4);
            for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (ext == ".mdx" || ext == ".mdl") path = path.substr(0, path.size() - 4) + ".m2";
        }
        if (aimImpactInstances_[i] != 0 && (path.empty() || path != aimImpactInstancePaths_[i] || !m2)) {
            if (m2) m2->removeInstance(aimImpactInstances_[i]);
            aimImpactInstances_[i] = 0;
            aimImpactInstancePaths_[i].clear();
        }
        if (path.empty() || !m2 || !svs || !aimPreview_) continue;
        // This install has neither of the rows' models (Vehicle_Target_01 and
        // _02 in Interface/Vehicles): the client's load fails and stands nothing.
        auto known = aimImpactModelExists_.find(path);
        if (known == aimImpactModelExists_.end())
            known = aimImpactModelExists_.emplace(path, cachedAssetManager && cachedAssetManager->fileExists(path)).first;
        if (!known->second) continue;
        const uint32_t modelId = svs->effectModelId(path);
        if (modelId == 0) continue;
        const float own = m2->getModelVertexRadius(modelId);
        const float radius = aimPreview_->impactRadius[i];
        const float scale = own > 0.0f ? radius / own : radius;
        glm::mat4 transform = glm::translate(glm::mat4(1.0f), aimPreview_->impact);
        transform = glm::rotate(transform, aimPreview_->facing, glm::vec3(0.0f, 0.0f, 1.0f));
        transform = glm::scale(transform, glm::vec3(scale));
        if (aimImpactInstances_[i] == 0) {
            aimImpactInstances_[i] = m2->createInstanceWithMatrix(modelId, transform, aimPreview_->impact);
            aimImpactInstancePaths_[i] = path;
        } else {
            m2->setInstanceTransform(aimImpactInstances_[i], transform);
        }
        if (aimImpactInstances_[i] != 0) m2->setInstanceFade(aimImpactInstances_[i], aimPreview_->shown);
    }
}

std::optional<float> Renderer::intersectSegment(const glm::vec3& from, const glm::vec3& to) const {
    const glm::vec3 delta = to - from;
    const float length = glm::length(delta);
    if (length <= 0.0f) return std::nullopt;
    float best = 1.0f;
    bool hit = false;
    // Buildings (0x10).
    if (wmoRenderer) {
        if (const auto t = wmoRenderer->segmentHit(from, to); t && *t < best) {
            best = *t;
            hit = true;
        }
    }
    // The terrain (0x100): where the segment crosses it, from either side -
    // marched in half-yard steps and the crossing halved down.
    if (terrainManager) {
        auto above = [&](float f) -> std::optional<bool> {
            const glm::vec3 p = from + delta * f;
            const auto h = terrainManager->getHeightAt(p.x, p.y);
            if (!h) return std::nullopt;
            return p.z > *h;
        };
        const float step = 0.5f / length;
        std::optional<bool> prevSide = above(0.0f);
        float prev = 0.0f;
        for (float f = std::min(step, 1.0f); prev < best; f = std::min(f + step, 1.0f)) {
            const auto side = above(f);
            if (side && prevSide && *side != *prevSide) {
                float lo = prev, hi = f;
                for (int i = 0; i < 16; ++i) {
                    const float mid = 0.5f * (lo + hi);
                    const auto midSide = above(mid);
                    (midSide && *midSide == *prevSide ? lo : hi) = mid;
                }
                if (hi < best) {
                    best = hi;
                    hit = true;
                }
                break;
            }
            prevSide = side;
            prev = f;
            if (f >= 1.0f) break;
        }
    }
    // Doodads (0x1), by their collision meshes, either face.
    if (m2Renderer) {
        const glm::vec3 end = from + delta * best;
        std::vector<glm::vec3> tris;
        m2Renderer->gatherCollisionTriangles(glm::min(from, end) - glm::vec3(0.5f),
                                             glm::max(from, end) + glm::vec3(0.5f), tris);
        const glm::vec3 dir = delta / length;
        for (size_t i = 0; i + 2 < tris.size(); i += 3) {
            const float t = rayTriangleIntersect(from, dir, tris[i], tris[i + 1], tris[i + 2]);
            if (t > 0.0f && t < best * length) {
                best = t / length;
                hit = true;
            }
        }
    }
    if (!hit) return std::nullopt;
    return best;
}

// Where a ray crosses a height field, marched in steps of `step` up to `reach`
// and the crossing halved down, from either side.
//
// A crossing, not being under it. The terrain is a surface the ray meets,
// and a ray that starts beneath it has met nothing: the Undercity lies a
// hundred yards under Tirisfal's ground, so every ray from its camera began
// "below" and was stopped at its first step. The pointer then found no one
// there (Edward Cairn in the Trade Quarter could not be clicked, and a
// click on him cleared the target as a click on nothing does), and a spell
// aimed at the floor was put down at the camera instead.
static std::optional<float> crossHeights(const std::function<std::optional<float>(float, float)>& heightAt,
                                         const glm::vec3& origin, const glm::vec3& d, float reach, float step) {
    auto below = [&](float t) -> std::optional<bool> {
        const glm::vec3 p = origin + d * t;
        const auto h = heightAt(p.x, p.y);
        if (!h) return std::nullopt;
        return p.z <= *h;
    };
    std::optional<bool> prevSide = below(0.0f);
    float prev = 0.0f;
    for (float t = step; t <= reach; t += step) {
        const auto side = below(t);
        if (side && prevSide && *side != *prevSide) {
            float lo = prev, hi = t;
            for (int i = 0; i < 16; ++i) {
                const float mid = 0.5f * (lo + hi);
                const auto midSide = below(mid);
                (midSide && *midSide == *prevSide ? lo : hi) = mid;
            }
            return hi;
        }
        prevSide = side;
        prev = t;
    }
    return std::nullopt;
}

std::optional<float> Renderer::pointerBlockedAt(const glm::vec3& origin, const glm::vec3& dir, float maxDistance,
                                                bool liquid, uint32_t* wmoInstanceId) const {
    // 0x1000124, with the liquid's surface 0x1020124.
    const uint32_t mask =
        pointer_pick::buildingFaceMask(liquid ? pointer_pick::kTraceSeenLiquid : pointer_pick::kTraceSeen);
    float best = maxDistance;
    bool hit = false;
    uint32_t building = 0;
    if (wmoRenderer) {
        uint32_t id = 0;
        if (const auto f = wmoRenderer->segmentHit(origin, origin + dir * best, mask, &id)) {
            best *= *f;
            hit = true;
            building = id;
        }
    }
    if (terrainManager) {
        const auto t = crossHeights([this](float x, float y) { return terrainManager->getHeightAt(x, y); }, origin, dir,
                                    best, 0.5f);
        if (t && *t < best) {
            best = *t;
            hit = true;
            building = 0;
        }
    }
    if (liquid && waterRenderer) {
        if (const auto t = waterRenderer->raySurfaceHit(origin, dir, best); t && *t < best) {
            best = *t;
            hit = true;
            building = 0;
        }
    }
    if (m2Renderer) {
        if (const auto t = m2Renderer->rayHitDrawnDoodad(origin, dir, best)) {
            best = *t;
            hit = true;
            building = 0;
        }
    }
    if (!hit) return std::nullopt;
    if (wmoInstanceId) *wmoInstanceId = building;
    return best;
}

std::optional<glm::vec3> Renderer::pickGround(const glm::vec3& origin, const glm::vec3& dir, float maxDistance,
                                              bool liquid, uint32_t* wmoInstanceId) const {
    const glm::vec3 d = glm::normalize(dir);
    float best = maxDistance;
    uint32_t building = 0;
    bool hit = false;
    if (const auto t = pointerBlockedAt(origin, d, best, liquid, &building)) {
        best = *t;
        hit = true;
    }
    // Then what stands in the way before it (0x100151): a building's faces
    // but the detail ones and those the camera goes through, the models'
    // collision, game objects' too, whichever way they face. The terrain is
    // behind what it was met at above.
    if (wmoRenderer) {
        uint32_t id = 0;
        if (const auto f = wmoRenderer->segmentHit(
                origin, origin + d * best, pointer_pick::buildingFaceMask(pointer_pick::kTraceGround), &id)) {
            best *= *f;
            hit = true;
            building = id;
        }
    }
    if (m2Renderer) {
        const glm::vec3 end = origin + d * best;
        std::vector<glm::vec3> tris;
        m2Renderer->gatherCollisionTriangles(glm::min(origin, end) - glm::vec3(0.5f),
                                             glm::max(origin, end) + glm::vec3(0.5f), tris, false, true);
        for (size_t i = 0; i + 2 < tris.size(); i += 3) {
            const float t = rayTriangleIntersect(origin, d, tris[i], tris[i + 1], tris[i + 2]);
            if (t > 0.0f && t < best) {
                best = t;
                hit = true;
                building = 0;
            }
        }
    }
    if (!hit) return std::nullopt;
    if (wmoInstanceId) *wmoInstanceId = building;
    return origin + d * best;
}

void Renderer::clearSelectionCircle() {
    selectionTarget_ = 0;
    selectionCircle_.reset();
}

// ========================= PostProcessPipeline delegation stubs (§4.3) =========================

PostProcessPipeline* Renderer::getPostProcessPipeline() const {
    return postProcessPipeline_.get();
}

bool Renderer::namesDrawnAfterUpscale() const {
    return postProcessPipeline_ && postProcessPipeline_->scenePassesThroughUpscaler();
}

WorldTextFrame Renderer::worldTextFrameNow() const {
    WorldTextFrame f;
    f.camera = worldText_ && camera;
    f.volumetricLightDebugView = volumetricLightDebugViewShown();
    f.sceneThroughUpscaler = namesDrawnAfterUpscale();
    f.waterInOwnPass = waterDrawsInContinuePass();
    f.namesPipelineForWaterPass = worldText_ && worldText_->drawsInWaterPass();
    return f;
}

glm::vec3 Renderer::nameAnchorSeen(const glm::vec3& anchor) const {
    if (cameraInLiquid_ || !waterRenderer || !camera) return anchor;
    return waterRenderer->tracedSeenAnchor(anchor, camera->getPosition());
}

NameByLiquid Renderer::nameByLiquidAt(const glm::vec3& centre, float radius, const glm::vec3& anchor) const {
    // The surface over the sphere's centre: a sphere wholly below it has its
    // centre in the liquid. A group filled throughout has no surface.
    if (cameraInLiquid_) return {};
    const auto liquid = liquid_query::atUnit(liquidWorld(), centre);
    const bool over = liquid && !liquid->filled();
    const bool submerged = worldTextBeforeLiquid(cameraInLiquid_, over, over ? liquid->level : 0.0f, centre.z, radius);
    if (!submerged) return {};
    // Under the traced water: after it, with what the untraced sheet would
    // leave of the name where it stands.
    std::optional<float> cover;
    if (waterRenderer && camera) cover = waterRenderer->tracedSheetCover(anchor, camera->getPosition());
    return nameByLiquid(true, cover ? *cover : -1.0f);
}

void Renderer::setTemporalUpscalingEnabled(bool enabled) {
    if (!postProcessPipeline_) return;
    // Never refused for what the device lacks: FSR 3.1 checks its own needs
    // when it starts and the path scales the picture plainly where they are
    // missing - not full resolution by surprise (a phone's reduced render
    // size); XeSS, which runs on the same targets, asks for what it needs
    // itself.
    auto req = postProcessPipeline_->setTemporalUpscalingEnabled(enabled, camera.get());
    // Off: what the motion vectors kept of the frames goes with it.
    if (!enabled) {
        if (m2Renderer) m2Renderer->forgetMotion();
        if (characterRenderer) characterRenderer->forgetMotion();
        if (wmoRenderer) wmoRenderer->forgetMotion();
    }
    if (req.requested) {
        pendingMsaaSamples_ = req.samples;
        msaaChangePending_ = true;
    }
    // A pending multisampling change loaded before the upscaler only has to
    // yield on a device that cannot resolve depth.
    if (enabled && msaaChangePending_ && pendingMsaaSamples_ > VK_SAMPLE_COUNT_1_BIT &&
        postProcessPipeline_->isTemporalBlockingMsaa()) {
        pendingMsaaSamples_ = VK_SAMPLE_COUNT_1_BIT;
    }
}
void Renderer::setGrassEnabled(bool enabled) {
    if (enabled == grassEnabled_) return;
    grassEnabled_ = enabled;
    if (!enabled && grassRenderer_) {
        // Empty the population rather than just skipping the draw: a blade
        // count of zero is what stops the cull dispatching too, and the buffer
        // it was holding is the point of turning it off.
        grassRenderer_->setPopulation(nullptr, 0);
    }
    grassBuilder_ = pipeline::GrassPopulationBuilder{};
    grassWindowValid_ = false;
}

void Renderer::setGrassScales(float density, float height) {
    // Up to triple. Density past 1 costs generation time and can meet the
    // blade cap, which thins the whole window rather than cutting a side off
    // it; height past 1 costs nothing.
    const float d = glm::clamp(density, 0.0f, 3.0f);
    const float h = glm::clamp(height, 0.5f, 3.0f);
    if (d == grassDensityScale_ && h == grassHeightScale_) return;
    grassDensityScale_ = d;
    grassHeightScale_ = h;
    // The live population was generated with the old numbers, so it has to go
    // rather than wait for the player to walk far enough to be rebuilt - and
    // so does a build in progress, which froze them when it began.
    grassBuilder_ = pipeline::GrassPopulationBuilder{};
    grassWindowValid_ = false;
}

void Renderer::setGrassDistance(float yards) {
    // The slider's own range. The ceiling is generosity rather than promise:
    // a 0.4 yard blade is under a pixel tall past a couple of hundred yards,
    // so the far end of a long range is carried by the taller seeded stems
    // and by density, not by every blade surviving.
    const float d = glm::clamp(yards, 30.0f, 2000.0f);
    if (d == grassDistance_) return;
    grassDistance_ = d;
    if (grassRenderer_) grassRenderer_->setCullDistance(d);
    // Regenerate: the window radius and the falloff are both functions of the
    // distance, so neither the live population nor a build in progress
    // matches it any more.
    grassBuilder_ = pipeline::GrassPopulationBuilder{};
    grassWindowValid_ = false;
}

uint32_t Renderer::grassProfileFor(uint32_t effectId, uint32_t areaId) {
    // The biome table, read once. Its absence is fine - grass then looks the
    // way the effect data alone says - but a file that exists and does not
    // parse is an authoring error worth a line.
    if (!grassBiomesLoaded_) {
        grassBiomesLoaded_ = true;
        std::ifstream f("assets/grass_biomes.json");
        if (f) {
            const std::string text((std::istreambuf_iterator<char>(f)),
                                   std::istreambuf_iterator<char>());
            std::string parseError;
            grassBiomes_ = pipeline::loadGrassBiomes(text, parseError);
            if (!parseError.empty()) {
                LOG_WARNING("Grass biomes: ", parseError);
            } else {
                LOG_INFO("Grass biomes: ", grassBiomes_.size(), " regions");
            }
        }
    }

    // Which biome this ground belongs to, memoised per area: the zone walk
    // costs a few map lookups and this is called for every sampled blade.
    uint32_t biomeIdx = 0;
    const auto cachedBiome = grassBiomeForArea_.find(areaId);
    if (cachedBiome != grassBiomeForArea_.end()) {
        biomeIdx = cachedBiome->second;
    } else {
        const uint32_t zoneId =
            zoneManager ? zoneManager->resolveAreaZoneId(areaId) : areaId;
        biomeIdx = grassBiomes_.findFor(areaId, zoneId);
        grassBiomeForArea_[areaId] = biomeIdx;
    }

    // Derived once per (biome, effect) and kept. The table is uploaded whole
    // whenever it grows, which happens a handful of times as the player
    // crosses into ground they have not stood on before and then stops.
    const uint64_t key = (static_cast<uint64_t>(biomeIdx) << 32) | effectId;
    const auto known = grassProfileIndex_.find(key);
    if (known != grassProfileIndex_.end()) return known->second;

    std::vector<std::string> models;
    std::vector<uint32_t> weights;
    if (terrainManager) terrainManager->getGroundEffectDoodads(effectId, models, weights);

    pipeline::GrassProfile profile = pipeline::deriveProfile(models, weights);
    if (const auto* biome = grassBiomes_.biome(biomeIdx)) {
        biome->override_.apply(profile);
    }

    uint32_t index = 0;
    if (grassProfiles_.size() < GrassRenderer::kMaxProfiles) {
        index = static_cast<uint32_t>(grassProfiles_.size());
        grassProfiles_.push_back(profile);
    }
    grassProfileIndex_[key] = index;
    return index;
}

void Renderer::prepareGrassBeforeEntry() {
    if (!grassEnabled_) return;
    const double frameShare = grassSliceBudgetMs_;
    grassSliceBudgetMs_ = 2000.0;
    // A build runs to its end in one call with this budget; a second one
    // only if the first found the window had already moved on.
    for (int i = 0; i < 3; ++i) {
        updateGrassPopulation();
        if (grassWindowValid_ && !grassBuilder_.active()) break;
    }
    grassSliceBudgetMs_ = frameShare;
}

void Renderer::updateGrassPopulation() {
    if (!grassEnabled_) return;
    if (!grassRenderer_ || !grassRenderer_->isReady() || !terrainManager) return;

    // How far out blades are generated, and how far the player may walk before
    // the window is rebuilt. Both follow the grass distance setting. The
    // margin between them is the invariant: at its stalest the window centre
    // lags the player by a full step, so the grass ahead reaches
    // (radius - step) - and that must clear the cull distance, or the field
    // ends at a visible edge on one side of the player and pops forward on
    // every rebuild. The first numbers this had put the window *inside* the
    // cull distance, which is exactly how it looked; building the radius as
    // distance + step keeps the margin by construction at every distance the
    // slider allows.
    // Constant, not scaled by the distance setting: the octave walk made
    // rebuild cost grow with the log of the window rather than its area, so
    // frequent small steps beat rare big ones - and the slack every ring
    // must carry to cover a stale centre is the step, which at three
    // hundred yards would have meant full-density generation far past the
    // near field.
    const float rebuildStep = 24.0f;
    const float windowRadius = grassDistance_ + rebuildStep;
    const float rebuildStepSq = rebuildStep * rebuildStep;

    const glm::vec3 center = characterPosition;
    if (glm::dot(center, center) <= 0.0f) return;  // no character yet

    // High over the ground - Dalaran floats some four hundred yards above
    // Crystalsong - every blade the window would hold lies far past where grass
    // is drawn, and building it cost tens of milliseconds a frame every rebuild
    // step walked through the city. Twice the window plus a margin, so a hill
    // inside the window cannot come within reach unseen.
    if (const auto ground = terrainManager->getHeightAt(center.x, center.y);
        ground && center.z - *ground > 2.0f * windowRadius + 50.0f) {
        if (grassBuilder_.active() || grassWindowValid_) {
            grassBuilder_ = pipeline::GrassPopulationBuilder{};
            grassRenderer_->setPopulation(nullptr, 0);
            grassWindowValid_ = false;
        }
        return;
    }

    // Whether a new build has to start. While one is running the comparison
    // is against its centre rather than the live window's, so walking far
    // during a long build restarts it around where the player now is instead
    // of finishing a window they have already left.
    bool needBegin;
    if (grassBuilder_.active()) {
        const glm::vec2 moved(center.x - grassBuildCenter_.x, center.y - grassBuildCenter_.y);
        needBegin = glm::dot(moved, moved) >= rebuildStepSq;
    } else if (grassWindowValid_) {
        const glm::vec2 moved(center.x - grassWindowCenter_.x, center.y - grassWindowCenter_.y);
        needBegin = glm::dot(moved, moved) >= rebuildStepSq;
    } else {
        needBegin = true;
    }
    if (!needBegin && !grassBuilder_.active()) return;

    // One chunk decoded at a time. populateArea walks cells in world order, so
    // consecutive samples land in the same chunk and this memo almost always
    // hits - without it every candidate would decode the chunk's alpha maps
    // again, which is four kilobytes a layer for each of tens of thousands.
    const pipeline::MapChunk* cached = nullptr;
    const TerrainTile* cachedTile = nullptr;
    pipeline::ChunkGrassContext context;
    auto densityFor = [this](uint32_t effectId) {
        return terrainManager->getGroundEffectDensity(effectId);
    };
    // One-shot diagnostic: which link in the chain is empty. A population of
    // zero can mean no chunk under the sample, no effect id on its layers, or
    // an effect the table grows nothing for, and the three are indistinguish-
    // able from the outside.
    static bool reportedChain = false;
    size_t noChunk = 0;
    size_t sampled = 0;

    // A chunk is 33 yards across and candidates are a third of a yard apart, so
    // a hundred consecutive samples land in the chunk the last one did. Testing
    // that chunk before searching for another is what takes this off the frame:
    // findChunkAt is a tile lookup and a 3x3 probe, and running it per sample
    // was most of the cost.
    constexpr float kUnitSize = core::coords::TILE_SIZE / 16.0f / 8.0f;

    // Chunk cells known to have no terrain under them yet. A miss is the
    // expensive answer - findChunkAt looks through every chunk of every loaded
    // tile before giving up - and right after a teleport, before the tiles
    // around have streamed in, it was the answer for every sample: seconds a
    // slice on the main thread. Cells on the map's own chunk grid, so one miss
    // covers the hundred samples that fall in the same chunk.
    constexpr float kChunkSize = kUnitSize * 8.0f;
    std::unordered_set<uint64_t> emptyCells;
    auto chunkCellKey = [](float wx, float wy) {
        const auto cx = static_cast<int32_t>(std::floor((core::coords::ZEROPOINT - wx) / kChunkSize));
        const auto cy = static_cast<int32_t>(std::floor((core::coords::ZEROPOINT - wy) / kChunkSize));
        return (static_cast<uint64_t>(static_cast<uint32_t>(cx)) << 32) | static_cast<uint32_t>(cy);
    };

    auto sampler = [&](float wx, float wy) -> pipeline::GrassSuitability {
        float fracX = 0.0f;
        float fracY = 0.0f;
        ++sampled;
        const pipeline::MapChunk* chunk = nullptr;
        if (cached && pipeline::TerrainMeshGenerator::chunkFractionsAt(
                          cached->position, wx, wy, kUnitSize, fracX, fracY)) {
            chunk = cached;
        } else {
            const uint64_t cell = chunkCellKey(wx, wy);
            if (emptyCells.count(cell) == 0) {
                chunk = terrainManager->findChunkAt(wx, wy, fracX, fracY, &cachedTile);
                if (!chunk) emptyCells.insert(cell);
            }
        }
        if (!chunk) { ++noChunk; return {}; }
        if (chunk != cached) {
            // The texture names live on the tile, which pipeline code never
            // sees, so they arrive as a lookup. build() uses them to keep
            // grass off made surfaces; nothing else can, because a road's
            // ground effect is as real as a meadow's.
            const TerrainTile* tile = cachedTile;
            auto textureNameFor = [tile](uint32_t texId) -> std::string {
                if (!tile || texId >= tile->terrain.textures.size()) return {};
                return tile->terrain.textures[texId];
            };
            context = pipeline::ChunkGrassContext{};
            context.build(*chunk, densityFor, textureNameFor);

            // Reported for the first few chunks that carry a made surface, at
            // a level the default log actually keeps. Grass on cobblestone has
            // survived two fixes that each looked right, so this is the code
            // saying what it sees rather than me saying what it should - and
            // aimed at the chunks in question rather than at whichever chunk
            // happened to be sampled first.
            static int reportedRoadChunks = 0;
            bool anyRoad = false;
            for (size_t i = 0; i < std::min<size_t>(chunk->layers.size(), 4); ++i) {
                anyRoad = anyRoad ||
                          pipeline::isRoadLikeTexture(textureNameFor(chunk->layers[i].textureId));
            }
            if (anyRoad && reportedRoadChunks < 4) {
                ++reportedRoadChunks;
                std::string detail;
                for (size_t i = 0; i < std::min<size_t>(chunk->layers.size(), 4); ++i) {
                    const std::string name = textureNameFor(chunk->layers[i].textureId);
                    detail += "\n    [" + std::to_string(i) + "] tex=" +
                              std::to_string(chunk->layers[i].textureId) + " '" +
                              (name.empty() ? std::string("<no name>") : name) + "' effect=" +
                              std::to_string(chunk->layers[i].effectId) +
                              (pipeline::isRoadLikeTexture(name) ? " ROAD" : "") +
                              (context.grows[i] ? " grows" : " bare");
                }
                LOG_WARNING("Grass road chunk: ", chunk->layers.size(), " layers", detail);
            }

            // Any water over this chunk. Sampled once here rather than per
            // blade: a pond's surface is flat, and three hundred thousand
            // height queries a rebuild is not.
            if (waterRenderer) {
                const float cx = chunk->position[0] - 4.0f * kUnitSize;
                const float cy = chunk->position[1] - 4.0f * kUnitSize;
                if (const auto level = waterRenderer->getWaterHeightAt(cx, cy)) {
                    context.waterHeight = *level;
                    context.hasWater = true;
                }
            }

            // The tones the ground is painted in, for colouring the blades.
            const size_t n = std::min<size_t>(chunk->layers.size(), 4);
            for (size_t i = 0; i < n; ++i) {
                const std::string name = textureNameFor(chunk->layers[i].textureId);
                if (name.empty()) continue;
                const auto tones = terrainManager->getTerrainTextureTones(name);
                context.layerShadow[i] = tones.shadow;
                context.layerHighlight[i] = tones.highlight;
                context.hasLayerColors = true;
            }
            cached = chunk;
            if (!reportedChain) {
                reportedChain = true;
                std::string layers;
                for (size_t i = 0; i < chunk->layers.size(); ++i) {
                    layers += " [" + std::to_string(i) +
                              "] effect=" + std::to_string(chunk->layers[i].effectId) +
                              " density=" +
                              std::to_string(terrainManager->getGroundEffectDensity(
                                  chunk->layers[i].effectId));
                }
                const auto fit = pipeline::evaluateGrass(context, *chunk, fracX, fracY);
                LOG_INFO("Grass chain: chunk at (", wx, ",", wy, ") frac=(", fracX, ",", fracY,
                         ") layers=", chunk->layers.size(), layers,
                         " -> suitability=", fit.suitability, " slope=", fit.slope);
            }
        }
        auto fit = pipeline::evaluateGrass(context, *chunk, fracX, fracY);
        // The terrain's verge eased toward roads; the placed world eases the
        // same number toward walls and wagon wheels.
        if (fit.suitability > 0.0f) {
            fit.wildness = std::min(fit.wildness, grassClearing_.wildness(wx, wy));
        }
        return fit;
    };

    pipeline::GrassPopulationParams params;
    params.densityScale = grassDensityScale_;
    params.baseHeight *= grassHeightScale_;
    // Full density out to the base range; past it the lattice coarsens by
    // octaves, so the long ranges the slider allows cost blades - and build
    // time - by the log of the radius rather than by its area. The slack
    // keeps blades in the buffer a rebuild step before they fade in, so a
    // ride toward them never outruns the window.
    params.fullDensityRadius = GrassRenderer::kCullDistance;
    params.ringSlack = rebuildStep;

    // Zero means the player turned grass off. Said out loud once: a density of
    // zero produces an empty population through a chain that is otherwise
    // working perfectly, and nothing about that looks like a setting rather
    // than a fault.
    if (params.densityScale <= 0.0f) {
        static bool warnedDisabled = false;
        if (!warnedDisabled) {
            warnedDisabled = true;
            LOG_WARNING("Grass: density is 0, so no grass will grow. "
                        "Raise Grass Density in Settings > Graphics to see any.");
        }
        grassBuilder_ = pipeline::GrassPopulationBuilder{};
        grassRenderer_->setPopulation(nullptr, 0);
        grassWindowCenter_ = center;
        grassWindowValid_ = true;
        return;
    }

    if (needBegin) {
        // Clearings around the built and the placed, gathered once per
        // rebuild: the terrain's own verges handle roads and paths, but a
        // building is a placement, and only its renderer knows where it is.
        std::vector<pipeline::GrassClearingSource> clearings;
        const float winMinX = center.x - windowRadius;
        const float winMaxX = center.x + windowRadius;
        const float winMinY = center.y - windowRadius;
        const float winMaxY = center.y + windowRadius;
        if (wmoRenderer) {
            wmoRenderer->collectGrassClearings(winMinX, winMinY, winMaxX, winMaxY, clearings);
        }
        if (m2Renderer) {
            m2Renderer->collectGrassClearings(winMinX, winMinY, winMaxX, winMaxY, clearings);
        }
        grassClearing_.build(std::move(clearings), winMinX, winMinY, winMaxX, winMaxY);

        grassBuilder_.begin(center.x, center.y, windowRadius, params,
                            GrassRenderer::kMaxBlades);
        grassBuildCenter_ = center;
    }

    // WOWEE_GRASS_DEBUG=1: everything about the ground the player is standing
    // on. Screenshots cannot say whether a stretch of cobble resolved to a
    // road layer that was suppressed, a dirt layer that was not, or a grass
    // layer underneath showing through - and those want three different fixes.
    // Once per build, not per slice.
    if (needBegin && rendering::envFlagEnabled("WOWEE_GRASS_DEBUG")) {
        float fx = 0.0f;
        float fy = 0.0f;
        const TerrainTile* tile = nullptr;
        if (const pipeline::MapChunk* here =
                terrainManager->findChunkAt(center.x, center.y, fx, fy, &tile)) {
            auto nameFor = [tile](uint32_t texId) -> std::string {
                if (!tile || texId >= tile->terrain.textures.size()) return {};
                return tile->terrain.textures[texId];
            };
            pipeline::ChunkGrassContext ctx;
            ctx.build(*here, densityFor, nameFor);
            std::string report;
            for (size_t i = 0; i < std::min<size_t>(here->layers.size(), 4); ++i) {
                const uint32_t texId = here->layers[i].textureId;
                const std::string name = nameFor(texId).empty() ? std::string("<none>")
                                                                : nameFor(texId);
                const bool road = pipeline::isRoadLikeTexture(name);
                report += "\n    [" + std::to_string(i) + "] effect=" +
                          std::to_string(here->layers[i].effectId) + " density=" +
                          std::to_string(terrainManager->getGroundEffectDensity(
                              here->layers[i].effectId)) +
                          (road ? " ROAD-SUPPRESSED " : " ") + name;
            }
            const auto fit = pipeline::evaluateGrass(ctx, *here, fx, fy);
            // The no-effect mask in full, plus the player's own quad. Stand on
            // a farm row or an abbey floor and this is the line that says
            // whether the data flags it and whether the bit order reads it
            // the right way round.
            const int qx = std::clamp(static_cast<int>(fx), 0, 7);
            const int qy = std::clamp(static_cast<int>(fy), 0, 7);
            LOG_INFO("Grass under player: frac=(", fx, ",", fy, ") suitability=",
                     fit.suitability, " growsAnything=", ctx.growsAnything ? 1 : 0,
                     " noEffectDoodad=0x", std::hex, here->noEffectDoodad, std::dec,
                     " thisQuad=", here->isEffectDisabled(qy, qx) ? "no-grow" : "grows",
                     " mappedLayer=", here->effectLayerFor(qy, qx),
                     report);
        }
    }

    const size_t profilesBefore = grassProfiles_.size();
    auto profileFor = [this](uint32_t effectId, uint32_t areaId) {
        pipeline::GrassProfileRef ref;
        ref.index = grassProfileFor(effectId, areaId);
        const auto& p = grassProfiles_[ref.index];
        ref.heightScale = p.heightScale;
        ref.widthScale = p.widthScale;
        ref.densityScale = p.densityScale;
        return ref;
    };

    // A bounded number of lattice blocks per frame, so a rebuild costs the
    // same per frame at any window size - a large one just takes more frames
    // and the field grows in when it lands. Since the octave walk, nearly
    // every block surveyed becomes a terrain sample, so the budget is set by
    // the cost of sampling rather than of walking: small enough to stay off
    // the frame, large enough that a default window lands in a few slices.
    //
    // Bounded by time as well: a slice of 64000 cells cost 10 to 50 ms
    // depending on how much of it was terrain, a stutter every rebuild step.
    // Small slices until the frame's share is spent; a rebuild at walking pace
    // still lands well inside the step it has before it would restart.
    constexpr size_t kCellsPerSlice = 8000;
    const double kSliceBudgetMs = grassSliceBudgetMs_;
    const auto started = std::chrono::steady_clock::now();
    bool done = false;
    do {
        done = grassBuilder_.step(sampler, profileFor, kCellsPerSlice);
    } while (!done && std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - started).count() < kSliceBudgetMs);

    // Only when it grew, and after every slice rather than at the end: the
    // shaders index this by blade, so it has to reach the device before the
    // population that refers to it does.
    if (grassProfiles_.size() != profilesBefore) {
        grassRenderer_->setProfiles(grassProfiles_);
    }
    const double generateMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    grassWorstGenerateMs_ = std::max(grassWorstGenerateMs_, generateMs);
    if (!done) return;

    std::vector<pipeline::GrassBladeSample>& blades = grassBuilder_.blades();
    const bool complete = grassBuilder_.complete();
    if (!complete) {
        // The window met the blade cap. The generator thins uniformly when it
        // can see this coming, so meeting it anyway means the density slider
        // and the terrain conspired past the estimate - worth a line, because
        // the visible symptom is a field that ends early on its north side.
        LOG_WARNING("Grass population truncated at ", blades.size(),
                    " blades; lower Grass Density or Grass Distance");
    }

    // WOWEE_GRASS_DUMP=1: write the first generated population to a CSV so
    // the field's actual shape around the player can be analysed offline. The
    // cull reports a stable 2-3x more grass kept looking one way than the
    // other, which is a claim about where blades are, and this answers it.
    static const bool dumpPopulation = rendering::envFlagEnabled("WOWEE_GRASS_DUMP");
    if (dumpPopulation) {
        static bool dumped = false;
        if (!dumped && !blades.empty()) {
            dumped = true;
            std::ofstream out("grass_population.csv");
            out << "# player," << center.x << "," << center.y << "," << center.z << "\n";
            for (const auto& b : blades) {
                out << b.x << "," << b.y << "," << b.z << "," << b.height << "\n";
            }
            LOG_INFO("Grass population dumped: ", blades.size(), " blades");
        }
    }

    grassRenderer_->setPopulation(blades.data(), blades.size());
    // The build's centre, not where the player stands now: they may have
    // walked most of a rebuild step while the window generated, and measuring
    // future movement from here rather than from them is what keeps the
    // stale-window margin honest.
    grassWindowCenter_ = grassBuildCenter_;
    grassWindowValid_ = true;
    ++grassRebuilds_;
    grassLastCount_ = blades.size();

    const double totalMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    if (!blades.empty()) {
        float minZ = blades[0].z, maxZ = blades[0].z;
        float minH = blades[0].height, maxH = blades[0].height;
        for (const auto& b : blades) {
            minZ = std::min(minZ, b.z); maxZ = std::max(maxZ, b.z);
            minH = std::min(minH, b.height); maxH = std::max(maxH, b.height);
        }
        LOG_INFO("Grass extent: player=(", center.x, ",", center.y, ",", center.z,
                 ") bladeZ=[", minZ, ",", maxZ, "] height=[", minH, ",", maxH,
                 "] first=(", blades[0].x, ",", blades[0].y, ",", blades[0].z, ")");
    }
    if (blades.empty()) {
        LOG_INFO("Grass population empty: ", sampled, " samples, ", noChunk,
                 " with no chunk under them");
    }
    LOG_INFO("Grass population rebuilt: ", blades.size(), " blades, final slice ",
             static_cast<int>(totalMs), "ms (generate ", static_cast<int>(generateMs),
             "ms, density ", params.densityScale, ", distance ", grassDistance_, ")",
             complete ? "" : " - hit the blade cap");
}

rendering::SkyParams Renderer::frameSkyParams(game::GameHandler* gameHandler, float timeOfDay,
                                              bool useOriginalSkybox, bool drawSkyModels) const {
    // The sky's inputs this frame, as both recording paths hand them over.
    rendering::SkyParams skyParams = rendering::skyParamsFromLighting(
        timeOfDay,
        gameHandler ? gameHandler->getGameTime() : -1.0f,
        gameHandler ? gameHandler->getWeatherIntensity() : 0.0f,
        lightingManager ? &lightingManager->getLightingParams() : nullptr,
        useOriginalSkybox);
    skyParams.weatherLight = weatherLight_;
    skyParams.sunOcclusion = sunScreenOcclusion_;
    skyParams.moonOcclusion = moonScreenOcclusion_;
    skyParams.skyboxWeight = drawSkyModels && lightingManager
        ? LightingManager::skyboxGlareWeight(lightingManager->getSkyboxLayers()) : 0.0f;
    return skyParams;
}

void Renderer::renderWorld(game::World* world, game::GameHandler* gameHandler) {
    ZoneScopedN("Renderer::renderWorld");
    (void)world;

    // Guard against null command buffer (e.g. after VK_ERROR_DEVICE_LOST)
    if (currentCmd == VK_NULL_HANDLE) return;

    // GPU crash diagnostic: skip ALL world rendering to isolate crash source
    static const bool skipAll = (std::getenv("WOWEE_SKIP_ALL_RENDER") != nullptr);
    if (skipAll) return;

    worldDrawnLastFrame_ = true;
    worldDrawnThisFrame_ = true;
    // Where the names over heads go this frame: decided once, read at every
    // place that can draw them, so exactly one of them draws each half.
    {
        const WorldTextFrame textFrame = worldTextFrameNow();
        worldTextPlace_ = worldTextPlace(textFrame);
        worldTextPlaceBeforeLiquid_ = worldTextPlaceBeforeLiquid(textFrame);
    }

    auto renderStart = std::chrono::steady_clock::now();
    lastTerrainRenderMs = 0.0;
    lastWMORenderMs = 0.0;
    lastM2RenderMs = 0.0;


    uint32_t frameIdx = vkCtx->getCurrentFrame();
    VkDescriptorSet perFrameSet = perFrameDescSets[frameIdx];
    // The opaque phase into the ray traced lighting's G-buffer pass, the
    // blended one after its trace (beginFrame, leaveGbufferPhase).
    const bool deferred = gbufferPhaseOpen_;

    // GPU crash diagnostic: skip individual renderers to isolate which one faults
    static const bool envSkipWMO = (std::getenv("WOWEE_SKIP_WMO") != nullptr);
    static const bool envSkipChars = (std::getenv("WOWEE_SKIP_CHARS") != nullptr);
    static const bool envSkipM2 = (std::getenv("WOWEE_SKIP_M2") != nullptr);
    static const bool envSkipTerrain = (std::getenv("WOWEE_SKIP_TERRAIN") != nullptr);
    static const bool envSkipSky = (std::getenv("WOWEE_SKIP_SKY") != nullptr);
    // ...and the ablation switches the same passes off, one phase at a time.
    const auto ablated = [&](AblationPass p) {
        return passAblation_ && passAblation_->skip(p);
    };
    const bool skipWMO = envSkipWMO || ablated(AblationPass::WMO);
    const bool skipChars = envSkipChars || ablated(AblationPass::Characters);
    const bool skipM2 = envSkipM2 || ablated(AblationPass::M2);
    const bool skipTerrain = envSkipTerrain || ablated(AblationPass::Terrain);
    const bool skipSky = envSkipSky || ablated(AblationPass::Sky);
    const bool skipGrass = ablated(AblationPass::Grass);
    if (m2Renderer) {
        m2Renderer->setSkipGroundDetail(ablated(AblationPass::Clutter));
        // 250 yards: past the shadow distance and well past where a tree with
        // no LOD is still worth every triangle it has.
        m2Renderer->setDoodadDistanceCap(ablated(AblationPass::FarDoodads) ? 250.0f : 0.0f);
    }

    // Get time of day for sky-related rendering
    auto* skybox = skySystem ? skySystem->getSkybox() : nullptr;
    float timeOfDay = lightingManager
        ? lightingManager->getTimeOfDayHours()
        : (skybox ? skybox->getTimeOfDay() : 12.0f);
    // Two questions. The sky models are drawn whenever any is up at all, each
    // at its own weight. The procedural sky - sun, moons, stars and clouds -
    // stays under them unless one is up past 0.99 without LightSkybox flag 0x2
    // 'combine with the procedural sky', or the death model is. Most Northrend
    // models carry 0x2 and show the client's sun and clouds through them; they
    // used to be hidden at half coverage whatever the flags said.
    const bool drawSkyModels = skyboxModelRenderer_ && !skyLayers_.empty();
    const bool useOriginalSkybox = drawSkyModels && lightingManager &&
        LightingManager::skyboxHidesProceduralSky(
            lightingManager->getSkyboxLayers(),
            [this](const LightingManager::SkyboxLayer& l) { return skyLayerDrawn(l.path); });
    // The client's stars go with the procedural sky: drawn while it is, at the
    // star clock's alpha, and not under a sharp-stars point field that stands
    // in for them. Whether the sky shows its own sun and moons this frame: the
    // volumetric light's sun and moon follow it (T670).
    skyBodiesShown_ = !useOriginalSkybox;
    const bool drawStarsModel = starsModelRenderer_ && starsAlpha_ > 0.0f &&
        !useOriginalSkybox && !sharpStars_;
    const auto drawStars = [&](VkCommandBuffer starCmd) {
        if (drawStarsModel && camera) starsModelRenderer_->render(starCmd, perFrameSet, *camera);
    };

    // GPU marks for the passes inside the scene pass, reserved in the order
    // they execute. Both paths use the same set so a profile taken either way
    // reads the same; on the parallel path each mark is written by whichever
    // thread records its pass, into its own secondary (see gpuReserveMarks
    // for why the primary cannot). A pass that is skipped leaves its mark
    // unwritten, and readback steps over it.
    // kMarkSceneBegin is the pass's first: the terrain secondary (the first
    // executed) writes it before drawing, so "terrain" is the terrain's own
    // draws and not also the pass's load and clear.
    enum SceneMark : uint32_t {
        kMarkSceneBegin, kMarkTerrain, kMarkGrass, kMarkSky, kMarkWmo, kMarkChars,
        kMarkM2Opaque, kMarkM2Blended, kMarkM2Particles, kMarkRibbons,
        kMarkBlobShadows, kMarkWater, kMarkWorldEffects, kMarkSelection, kMarkOverlays,
        kSceneMarkCount
    };
    const uint32_t sceneMarks = vkCtx ? vkCtx->gpuReserveMarks(kSceneMarkCount)
                                      : VkContext::kNoGpuMark;
    // By value: the doodad worker carries a copy past the end of this function.
    const auto sceneMark = [this, sceneMarks](VkCommandBuffer cmd, uint32_t which, const char* label) {
        if (sceneMarks != VkContext::kNoGpuMark) vkCtx->gpuMarkAt(cmd, sceneMarks + which, label);
    };
    // The model renderer marks the end of its opaque half itself, from inside
    // the one call that draws both halves. Set every frame, none included, so
    // a mark left over from a frame whose model pass returned early is never
    // written into a frame that is not profiling.
    if (m2Renderer) {
        m2Renderer->setGpuOpaqueMark(sceneMarks != VkContext::kNoGpuMark
                                         ? sceneMarks + kMarkM2Opaque
                                         : VkContext::kNoGpuMark);
    }

    // A building's room doodads only where their rooms are seen (U14):
    // set before any M2 pass reads them, on this thread.
    if (wmoRenderer && m2Renderer && camera) wmoRenderer->updateRoomDoodads(*camera);

    // ── Multithreaded secondary command buffer recording ──
    // Terrain, WMO, and M2 record on worker threads while main thread handles
    // sky, characters, water, and effects.  prepareRender() on main thread first
    // to handle thread-unsafe GPU allocations (descriptor pools, bone SSBOs).
    if (parallelRecordingEnabled_) {
        // --- Pre-compute state + GPU allocations on main thread (not thread-safe) ---
        auto prepStart = std::chrono::steady_clock::now();
        std::optional<core::ProfileScope> prepScope;
        if (core::FrameProfiler::enabled()) {
            prepScope.emplace("prepare (wmo, m2, sky, characters)", core::ProfileKind::Cpu);
        }
        if (wmoRenderer) wmoRenderer->prepareRender();
        auto prepWmoEnd = std::chrono::steady_clock::now();
        if (m2Renderer && camera) m2Renderer->prepareRender(frameIdx);
        if (drawSkyModels && camera)
            skyboxModelRenderer_->prepareRender(frameIdx);
        if (drawStarsModel && camera)
            starsModelRenderer_->prepareRender(frameIdx);
        auto prepM2End = std::chrono::steady_clock::now();
        if (characterRenderer) characterRenderer->prepareRender(frameIdx);
        auto prepEnd = std::chrono::steady_clock::now();
        prepScope.reset();
        const double prepWmoMs  = std::chrono::duration<double, std::milli>(prepWmoEnd - prepStart).count();
        const double prepM2Ms   = std::chrono::duration<double, std::milli>(prepM2End - prepWmoEnd).count();
        const double prepCharMs = std::chrono::duration<double, std::milli>(prepEnd - prepM2End).count();

        // --- Dispatch worker threads (terrain + WMO + M2) ---
        std::future<double> terrainFuture, wmoFuture, charFuture, charFuture2, postFuture;

        // Grass rides in the terrain secondary: it sits on the ground, and
        // that buffer is executed after the sky and before WMO, which is
        // exactly the order grass wants. Recording it there touches only the
        // one worker's command buffer.
        //
        // So the buffer is recorded when EITHER wants it, not when terrain
        // does. Hanging it off terrain alone meant that switching terrain off
        // took grass with it - which for a crash bisect is harmless and for an
        // ablation is the whole measurement, since the terrain phase would
        // then be reporting what terrain and grass cost together.
        const bool drawTerrain = terrainRenderer && camera && terrainEnabled && !skipTerrain;
        const bool drawGrass = grassRenderer_ && !skipGrass;
        if (drawTerrain || drawGrass) {
            terrainFuture = core::ThreadPool::frameWorkers().submit([&]() -> double {
                WOWEE_PROFILE_SCOPE("worker: terrain + grass", Worker);
                auto t0 = std::chrono::steady_clock::now();
                VkCommandBuffer cmd = beginSecondary(SEC_TERRAIN, deferred);
                setSecondaryViewportScissor(cmd);
                sceneMark(cmd, kMarkSceneBegin, "scene pass begin (load / clear)");
                if (drawTerrain) terrainRenderer->render(cmd, perFrameSet, *camera, deferred);
                sceneMark(cmd, kMarkTerrain, "terrain");
                if (drawGrass) grassRenderer_->render(cmd, frameIdx, perFrameSet, deferred);
                sceneMark(cmd, kMarkGrass, "grass");
                vkEndCommandBuffer(cmd);
                return std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t0).count();
            });
        }

        if (wmoRenderer && camera && !skipWMO) {
            wmoFuture = core::ThreadPool::frameWorkers().submit([&]() -> double {
                WOWEE_PROFILE_SCOPE("worker: wmo", Worker);
                auto t0 = std::chrono::steady_clock::now();
                VkCommandBuffer cmd = beginSecondary(SEC_WMO, deferred);
                setSecondaryViewportScissor(cmd);
                wmoRenderer->render(cmd, perFrameSet, *camera, &characterPosition, deferred);
                sceneMark(cmd, kMarkWmo, "wmo");
                vkEndCommandBuffer(cmd);
                if (deferred) {
                    // The blended batches it kept, for after the trace.
                    VkCommandBuffer blended = beginSecondary(SEC_WMO_BLEND);
                    setSecondaryViewportScissor(blended);
                    wmoRenderer->renderBlended(blended, perFrameSet);
                    vkEndCommandBuffer(blended);
                }
                return std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t0).count();
            });
        }

        // This one outlives renderWorld - finishRenderWorld joins it, after the
        // interface - so it captures by value and touches nothing of this
        // function's but what it was handed.
        if (m2Renderer && camera && !skipM2) {
            m2Future_ = core::ThreadPool::frameWorkers().submit(
                    [this, perFrameSet, skipChars, sceneMark, deferred]() -> double {
                WOWEE_PROFILE_SCOPE("worker: m2", Worker);
                auto t0 = std::chrono::steady_clock::now();
                VkCommandBuffer cmd = beginSecondary(SEC_M2, deferred);
                setSecondaryViewportScissor(cmd);
                const auto tBegin = std::chrono::steady_clock::now();
                {
                    WOWEE_PROFILE_SCOPE("m2 models (cull, sort, record)", Worker);
                    {
                        WOWEE_PROFILE_SCOPE("m2 opaque pass", Worker);
                        m2Renderer->renderOpaque(cmd, perFrameSet, *camera, deferred);
                    }
                    if (deferred) {
                        // The rest goes after the trace, in a buffer of its own.
                        vkEndCommandBuffer(cmd);
                        cmd = beginSecondary(SEC_M2_BLEND);
                        setSecondaryViewportScissor(cmd);
                    }
                    WOWEE_PROFILE_SCOPE("m2 blended pass (and blended characters)", Worker);
                    renderM2Blended(cmd, perFrameSet, !skipChars);
                }
                sceneMark(cmd, kMarkM2Blended, "m2 transparent + blended characters");
                const auto tModels = std::chrono::steady_clock::now();
                {
                    WOWEE_PROFILE_SCOPE("m2 particles", Worker);
                    m2Renderer->renderM2Particles(cmd, perFrameSet);
                }
                sceneMark(cmd, kMarkM2Particles, "m2 particles");
                const auto tParts = std::chrono::steady_clock::now();
                {
                    WOWEE_PROFILE_SCOPE("ribbons", Worker);
                    m2Renderer->renderClientRibbons(cmd, perFrameSet);
                }
                sceneMark(cmd, kMarkRibbons, "ribbons");
                const auto tParticles = std::chrono::steady_clock::now();
                {
                    WOWEE_PROFILE_SCOPE("m2 end command buffer", Worker);
                    vkEndCommandBuffer(cmd);
                }

                // This worker is the critical path of renderWorld, and the
                // model pass inside it accounts for barely a fifth of what it
                // takes: the cull, the sort and the draw recording together
                // measure half a millisecond against the three this returns.
                // So the rest is timed too - the particles and ribbons that
                // share the buffer, and ending the buffer itself, which on
                // this driver is where a secondary is actually encoded.
                static const bool prof = core::envFlagEnabled("WOWEE_FRAME_PROFILE", false);
                if (prof) {
                    static auto lastSaid = std::chrono::steady_clock::now();
                    const auto tEnd = std::chrono::steady_clock::now();
                    if (tEnd - lastSaid > std::chrono::seconds(10)) {
                        lastSaid = tEnd;
                        const auto ms = [](auto a, auto b) {
                            return std::chrono::duration<double, std::milli>(b - a).count();
                        };
                        LOG_WARNING("  m2 worker: begin ", ms(t0, tBegin),
                                    "ms, models ", ms(tBegin, tModels),
                                    "ms, particles ", ms(tModels, tParts),
                                    "ms, ribbons ", ms(tParts, tParticles),
                                    "ms, endCommandBuffer ", ms(tParticles, tEnd), "ms");
                    }
                }
                return std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t0).count();
            });
            m2WorkerInFlight_.store(true, std::memory_order_release);
        }

        // --- Main thread: record sky (SEC_SKY) ---
        {
            WOWEE_PROFILE_SCOPE("record sky", Cpu);
            VkCommandBuffer cmd = beginSecondary(SEC_SKY);
            setSecondaryViewportScissor(cmd);
            // The horizon first: it writes the depth the sky's layers are
            // then kept off by, as the client draws it over its sky.
            if (horizon_ && camera && drawTerrain) {
                horizon_->update(cachedAssetManager);
                horizon_->render(cmd, perFrameSet, *camera, farClip_, horizonScale_, horizonGroundIn());
            }
            if (skySystem && camera && !skipSky) {
                const rendering::SkyParams skyParams =
                    frameSkyParams(gameHandler, timeOfDay, useOriginalSkybox, drawSkyModels);
                skySystem->render(cmd, perFrameSet, *camera, skyParams, drawStars);
                if (drawSkyModels) {
                    skyboxModelRenderer_->render(cmd, perFrameSet, *camera);
                }
                // The glare steps here, on the main thread, and is drawn at the
                // end of the world by the post worker.
                skySystem->updateGlare(*camera, skyParams);
            }
            sceneMark(cmd, kMarkSky, "sky");
            vkEndCommandBuffer(cmd);
        }

        // --- Main thread: record selection circle before overlay state is used by post ---
        {
            WOWEE_PROFILE_SCOPE("record selection circle", Cpu);
            VkCommandBuffer cmd = beginSecondary(SEC_SELECTION);
            setSecondaryViewportScissor(cmd);
            // On the finished world, depth tested; queued after the world's
            // passes below. A vehicle's aim preview just before.
            if (aimArc_ && camera) aimArc_->render(cmd, perFrameSet);
            if (blobShadowRenderer && camera) blobShadowRenderer->renderAimImpact(cmd, perFrameSet);
            if (blobShadowRenderer && camera) blobShadowRenderer->renderSelection(cmd, perFrameSet);
            if (blobShadowRenderer && camera) blobShadowRenderer->renderSpellTarget(cmd, perFrameSet);
            // The names over heads go with the water (SEC_POST), as the
            // client's go with its models' passes around the liquid.
            sceneMark(cmd, kMarkSelection, "selection circle");
            vkEndCommandBuffer(cmd);
        }

        // Character recording is independent after prepareRender() and no
        // longer shares the selection-circle overlay command buffer.
        // In two halves, each on a worker of its own, executed one after
        // the other: the same draws in the same order as one buffer. The
        // pass' GPU mark goes at the end of the second.
        charFuture = core::ThreadPool::frameWorkers().submit([&]() -> double {
            WOWEE_PROFILE_SCOPE("worker: characters", Worker);
            auto t0 = std::chrono::steady_clock::now();
            VkCommandBuffer cmd = beginSecondary(SEC_CHARS, deferred);
            setSecondaryViewportScissor(cmd);
            if (characterRenderer && camera && !skipChars) {
                characterRenderer->render(cmd, perFrameSet, *camera,
                                          CharacterRenderer::Phase::Opaque, 0, deferred, 0, 2);
            }
            vkEndCommandBuffer(cmd);
            return std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t0).count();
        });
        charFuture2 = core::ThreadPool::frameWorkers().submit([&]() -> double {
            WOWEE_PROFILE_SCOPE("worker: characters 2", Worker);
            auto t0 = std::chrono::steady_clock::now();
            VkCommandBuffer cmd = beginSecondary(SEC_CHARS2, deferred);
            setSecondaryViewportScissor(cmd);
            if (characterRenderer && camera && !skipChars) {
                characterRenderer->render(cmd, perFrameSet, *camera,
                                          CharacterRenderer::Phase::Opaque, 0, deferred, 1, 2);
            }
            sceneMark(cmd, kMarkChars, "characters (opaque)");
            vkEndCommandBuffer(cmd);
            return std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t0).count();
        });

        // Post-world systems are disjoint from terrain/WMO/M2/characters. Start
        // this after selection recording so OverlaySystem is never used from
        // two threads at once.
        postFuture = core::ThreadPool::frameWorkers().submit([&]() -> double {
            WOWEE_PROFILE_SCOPE("worker: water + effects", Worker);
            auto t0 = std::chrono::steady_clock::now();
            // On the ground the world has drawn, under the liquid (the client
            // draws them with its units): in their own buffer, for they go
            // ahead of the water's copy of the scene.
            VkCommandBuffer groundCmd = beginSecondary(SEC_GROUND);
            setSecondaryViewportScissor(groundCmd);
            if (blobShadowRenderer && camera) blobShadowRenderer->render(groundCmd, perFrameSet);
            sceneMark(groundCmd, kMarkBlobShadows, "blob shadows");
            vkEndCommandBuffer(groundCmd);

            VkCommandBuffer cmd = beginSecondary(SEC_POST);
            setSecondaryViewportScissor(cmd);
            // The names over heads, a world string batch tested against the
            // scene's depth and writing it, in two
            // halves about the liquid as the model passes they are drawn in
            // (worldTextBeforeLiquid): after the copy the water reads, under
            // its sheet the wholly submerged units' with the camera out of
            // the liquid, over it all the others. Not under the volumetric
            // light's debug view; the half after the liquid over the
            // upscaler's output while one runs; both in the water's own pass
            // where it has one (worldTextPlace_, worldTextPlaceBeforeLiquid_).
            // Only here in this frame: recorded on this worker alone.
            if (worldTextPlaceBeforeLiquid_ == WorldTextPlace::Scene)
                worldText_->render(cmd, perFrameSet, WorldTextSide::BeforeLiquid);
            if (waterRenderer && camera && !waterDrawsInContinuePass()) {
                waterRenderer->setRenderExtent(activeRenderExtent_);
                waterRenderer->render(cmd, perFrameSet, *camera, globalTime, false, frameIdx);
                sceneMark(cmd, kMarkWater, "water");
            }
            if (worldTextPlace_ == WorldTextPlace::Scene)
                worldText_->render(cmd, perFrameSet, WorldTextSide::AfterLiquid);
            if (weather && camera) weather->render(cmd, perFrameSet);
            if (waterMotes_ && camera) waterMotes_->render(cmd, perFrameSet);
            if (lightning && camera && lightning->isEnabled()) lightning->render(cmd, perFrameSet);
            if (swimEffects && camera && !swimEffectsDrawWithWater_) {
                swimEffects->render(cmd, perFrameSet);
            }
            if (mountDust && camera) mountDust->render(cmd, perFrameSet);
            if (fishingLines_ && camera) fishingLines_->render(cmd, perFrameSet);
            if (footprintRenderer && camera) footprintRenderer->render(cmd, perFrameSet, *camera);
            sceneMark(cmd, kMarkWorldEffects, "weather, dust, footprints");

            // The sun's occlusion query on the same finished world, in this
            // pass whichever the glare is drawn in: only it has the depth.
            if (skySystem && skySystem->getCelestial() && camera && !skipSky)
                skySystem->getCelestial()->renderSunQuery(cmd, perFrameSet, frameIdx);
            // The sun's and the White Lady's glare, over the whole world with
            // no depth test, last before the overlays - after the water's
            // continuation pass when there is one.
            if (skySystem && camera && !skipSky && !glareDrawsWithWater_) skySystem->renderGlare(cmd, perFrameSet);
            renderUnderwaterOverlay(cmd);
            renderPostSceneOverlays(cmd);
            sceneMark(cmd, kMarkOverlays, "glare, underwater, minimap overlay");
            vkEndCommandBuffer(cmd);
            return std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t0).count();
        });

        // --- Wait for the workers, all but the doodads ---
        // Guard with try-catch: future::get() re-throws any exception from the
        // async task. Without this, a single bad_alloc in a render worker would
        // propagate as an unhandled exception and terminate the process.
        //
        // Profiled as main-thread work, not as a wait on the GPU: what shows
        // through here is the slowest worker's recording, which is CPU time.
        //
        // The doodad worker is left running through the interface, and these
        // are not, though nothing they record is needed before it either:
        // they finish in a fraction of its time, so letting them run on would
        // save nothing, and joining them here keeps what the interface can
        // race small. The post worker in particular draws the minimap, whose
        // rect and zoom the interface sets in addonWidgets.
        std::optional<core::ProfileScope> joinScope;
        if (core::FrameProfiler::enabled()) {
            joinScope.emplace("join render workers", core::ProfileKind::Cpu);
        }
        try { if (terrainFuture.valid()) lastTerrainRenderMs = terrainFuture.get(); }
        catch (const std::exception& e) { LOG_ERROR("Terrain render worker: ", e.what()); }
        try { if (wmoFuture.valid()) lastWMORenderMs = wmoFuture.get(); }
        catch (const std::exception& e) { LOG_ERROR("WMO render worker: ", e.what()); }
        try { if (charFuture.valid()) (void)charFuture.get(); }
        catch (const std::exception& e) { LOG_ERROR("Character render worker: ", e.what()); }
        try { if (charFuture2.valid()) (void)charFuture2.get(); }
        catch (const std::exception& e) { LOG_ERROR("Character render worker 2: ", e.what()); }
        try { if (postFuture.valid()) (void)postFuture.get(); }
        catch (const std::exception& e) { LOG_ERROR("Post render worker: ", e.what()); }
        joinScope.reset();

        // The shadow pass, recorded through the interface as the doodads are.
        // Not before this point: prepareRender above is what changes the
        // casters' state on this thread - the characters' bone buffers, the
        // doodads' bone offsets - and the terrain, WMO and character workers
        // read the same renderers. Joined, they leave only the doodad worker
        // running beside it; see launchShadowWorker for what the two share.
        launchShadowWorker();

        pendingWorld_.queueTerrain = drawTerrain || drawGrass;
        pendingWorld_.queueWmo = wmoRenderer && camera && !skipWMO;
        pendingWorld_.queueM2 = m2Renderer && camera && !skipM2;
        pendingWorld_.prepWmoMs = prepWmoMs;
        pendingWorld_.prepM2Ms = prepM2Ms;
        pendingWorld_.prepCharMs = prepCharMs;

    } else {
        // ── Fallback: single-threaded inline recording (original path) ──

        sceneMark(currentCmd, kMarkSceneBegin, "scene pass begin (load / clear)");
        if (terrainRenderer && camera && terrainEnabled && !skipTerrain) {
            auto terrainStart = std::chrono::steady_clock::now();
            terrainRenderer->render(currentCmd, perFrameSet, *camera, deferred);
            sceneMark(currentCmd, kMarkTerrain, "terrain");
            lastTerrainRenderMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - terrainStart).count();
        }

        // After terrain, before the world's models: grass sits on the ground and
        // is occluded by everything standing on it.
        if (grassRenderer_ && vkCtx && !skipGrass) {
            grassRenderer_->render(currentCmd, vkCtx->getCurrentFrame(), perFrameSet, deferred);
            sceneMark(currentCmd, kMarkGrass, "grass");
        }

        // With the ray traced lighting the rest of the opaque phase first, then
        // the trace, and the sky with the blended phase after it.
        if (deferred) {
            if (wmoRenderer && camera && !skipWMO) {
                wmoRenderer->prepareRender();
                wmoRenderer->render(currentCmd, perFrameSet, *camera, &characterPosition, true);
            }
            if (characterRenderer && camera && !skipChars) {
                characterRenderer->prepareRender(frameIdx);
                characterRenderer->render(currentCmd, perFrameSet, *camera,
                                          CharacterRenderer::Phase::Opaque, 0, true);
            }
            if (m2Renderer && camera && !skipM2) {
                m2Renderer->prepareRender(frameIdx);
                m2Renderer->renderOpaque(currentCmd, perFrameSet, *camera, true);
            }
            leaveGbufferPhase();
        }

        // Sky after the ground, for the reason given on the parallel path.
        if (horizon_ && camera && terrainRenderer && terrainEnabled && !skipTerrain) {
            horizon_->update(cachedAssetManager);
            horizon_->render(currentCmd, perFrameSet, *camera, farClip_, horizonScale_, horizonGroundIn());
        }
        if (skySystem && camera && !skipSky) {
            const rendering::SkyParams skyParams =
                frameSkyParams(gameHandler, timeOfDay, useOriginalSkybox, drawSkyModels);
            if (drawStarsModel) starsModelRenderer_->prepareRender(frameIdx);
            skySystem->render(currentCmd, perFrameSet, *camera, skyParams, drawStars);
            if (drawSkyModels) {
                skyboxModelRenderer_->prepareRender(frameIdx);
                skyboxModelRenderer_->render(currentCmd, perFrameSet, *camera);
            }
            skySystem->updateGlare(*camera, skyParams);
            sceneMark(currentCmd, kMarkSky, "sky");
        }

        if (wmoRenderer && camera && !skipWMO) {
            auto wmoStart = std::chrono::steady_clock::now();
            if (deferred) {
                wmoRenderer->renderBlended(currentCmd, perFrameSet);
            } else {
                wmoRenderer->prepareRender();
                wmoRenderer->render(currentCmd, perFrameSet, *camera, &characterPosition);
            }
            sceneMark(currentCmd, kMarkWmo, "wmo");
            lastWMORenderMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - wmoStart).count();
        }

        if (characterRenderer && camera && !skipChars && !deferred) {
            characterRenderer->prepareRender(frameIdx);
            characterRenderer->render(currentCmd, perFrameSet, *camera,
                                      CharacterRenderer::Phase::Opaque);
            sceneMark(currentCmd, kMarkChars, "characters (opaque)");
        }

        if (m2Renderer && camera && !skipM2) {
            auto m2Start = std::chrono::steady_clock::now();
            if (!deferred) {
                m2Renderer->prepareRender(frameIdx);
                m2Renderer->renderOpaque(currentCmd, perFrameSet, *camera);
            }
            renderM2Blended(currentCmd, perFrameSet, !skipChars);
            sceneMark(currentCmd, kMarkM2Blended, "m2 transparent + blended characters");
            m2Renderer->renderM2Particles(currentCmd, perFrameSet);
            sceneMark(currentCmd, kMarkM2Particles, "m2 particles");
            m2Renderer->renderClientRibbons(currentCmd, perFrameSet);
            sceneMark(currentCmd, kMarkRibbons, "ribbons");
            lastM2RenderMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - m2Start).count();
        }

        if (blobShadowRenderer && camera) blobShadowRenderer->render(currentCmd, perFrameSet);
        sceneMark(currentCmd, kMarkBlobShadows, "blob shadows");
        cutSceneForWater();
        // The names in two halves about the liquid, as in SEC_POST.
        if (worldTextPlaceBeforeLiquid_ == WorldTextPlace::Scene)
            worldText_->render(currentCmd, perFrameSet, WorldTextSide::BeforeLiquid);
        if (waterRenderer && camera && !waterDrawsInContinuePass()) {
            waterRenderer->setRenderExtent(activeRenderExtent_);
            waterRenderer->render(currentCmd, perFrameSet, *camera, globalTime, false, frameIdx);
            sceneMark(currentCmd, kMarkWater, "water");
        }
        if (worldTextPlace_ == WorldTextPlace::Scene)
            worldText_->render(currentCmd, perFrameSet, WorldTextSide::AfterLiquid);
        if (weather && camera) weather->render(currentCmd, perFrameSet);
        if (waterMotes_ && camera) waterMotes_->render(currentCmd, perFrameSet);
        if (lightning && camera && lightning->isEnabled()) lightning->render(currentCmd, perFrameSet);
        if (swimEffects && camera && !swimEffectsDrawWithWater_) {
            swimEffects->render(currentCmd, perFrameSet);
        }
        if (mountDust && camera) mountDust->render(currentCmd, perFrameSet);
        if (fishingLines_ && camera) fishingLines_->render(currentCmd, perFrameSet);
        if (footprintRenderer && camera) footprintRenderer->render(currentCmd, perFrameSet, *camera);
        sceneMark(currentCmd, kMarkWorldEffects, "weather, dust, footprints");
        // The circle under the target, on the finished world.
        if (aimArc_ && camera) aimArc_->render(currentCmd, perFrameSet);
        if (blobShadowRenderer && camera) blobShadowRenderer->renderAimImpact(currentCmd, perFrameSet);
        if (blobShadowRenderer && camera) blobShadowRenderer->renderSelection(currentCmd, perFrameSet);
        if (blobShadowRenderer && camera) blobShadowRenderer->renderSpellTarget(currentCmd, perFrameSet);
        sceneMark(currentCmd, kMarkSelection, "selection circle");
    }

    pendingWorld_.pending = true;
    pendingWorld_.parallel = parallelRecordingEnabled_;
    pendingWorld_.deferred = deferred && parallelRecordingEnabled_;
    pendingWorld_.skipSky = skipSky;
    pendingWorld_.frameIdx = frameIdx;
    pendingWorld_.perFrameSet = perFrameSet;
    pendingWorld_.overlaysMark = sceneMarks != VkContext::kNoGpuMark
        ? sceneMarks + kMarkOverlays : VkContext::kNoGpuMark;
    pendingWorld_.launchMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - renderStart).count();

    // Inline recording has nothing still running to wait for, and the overlays
    // it draws read state the interface is about to change (the minimap's rect),
    // so it finishes now, exactly as it always did.
    if (!pendingWorld_.parallel) finishRenderWorld();
}

// Where in the frame the main thread waits for the doodad or the shadow
// worker: a scope per stage the wait falls in. Only a wait that
// happens is timed.
namespace {
const char* worldWaitLabel(const char* stage) {
    if (!stage) return "world wait: outside any stage";
    const std::string_view s(stage);
    if (s == "uiManager->render") return "world wait: in uiManager->render";
    if (s == "frameXml->draw") return "world wait: in frameXml->draw";
    if (s == "finishWorld") return "world wait: in finishWorld";
    if (s == "endFrame") return "world wait: in endFrame";
    if (s == "mapWindow") return "world wait: in mapWindow";
    return "world wait: in another stage";
}
template <class Join>
void timedWorldWait(Join&& join) {
    std::optional<core::ProfileScope> scope;
    if (core::FrameProfiler::enabled())
        scope.emplace(worldWaitLabel(core::stall_report::stage()), core::ProfileKind::Cpu);
    join();
}
}  // namespace

void Renderer::joinM2Worker() const {
    // Only the main thread. The others that reach the getters are the render
    // workers themselves - the post worker asks for the model renderer for its
    // fishing lines and footprints - and one of them waiting on the doodads
    // would only serialise two recordings that are meant to overlap. Nothing
    // off the main thread changes these renderers' state while a frame
    // records; anything that did would race the main thread just the same.
    if (std::this_thread::get_id() != mainThreadId_) return;
    if (!m2WorkerInFlight_.load(std::memory_order_acquire)) return;
    std::optional<core::ProfileScope> joinScope;
    if (core::FrameProfiler::enabled()) {
        joinScope.emplace("join m2 worker", core::ProfileKind::Cpu);
    }
    // Written only here, on the main thread, which is also the only reader.
    auto* self = const_cast<Renderer*>(this);
    timedWorldWait([&] {
        try { if (m2Future_.valid()) self->lastM2RenderMs = m2Future_.get(); }
        catch (const std::exception& e) { LOG_ERROR("M2 render worker: ", e.what()); }
    });
    m2WorkerInFlight_.store(false, std::memory_order_release);
}

void Renderer::finishRenderWorld() {
    syncWorldRecording();
    if (!pendingWorld_.pending) return;
    const PendingWorld pw = pendingWorld_;
    pendingWorld_.pending = false;

    // The frame may have gone since renderWorld: a lost device clears the
    // command buffer. The worker is joined above either way.
    if (currentCmd == VK_NULL_HANDLE) return;

    const auto finishStart = std::chrono::steady_clock::now();
    const uint32_t frameIdx = pw.frameIdx;
    const VkDescriptorSet perFrameSet = pw.perFrameSet;
    const bool skipSky = pw.skipSky;

    if (pw.parallel) {
        // prepareRender() does the GPU allocations that are not thread-safe, so it runs
        // on the main thread and is not covered by the worker timings. Name the culprit
        // when a frame runs long instead of leaving renderWorld as one opaque number.
        const double prepWmoMs = pw.prepWmoMs;
        const double prepM2Ms = pw.prepM2Ms;
        const double prepCharMs = pw.prepCharMs;
        const double prepTotalMs = prepWmoMs + prepM2Ms + prepCharMs;
        const double worstWorkerMs = std::max({lastTerrainRenderMs, lastWMORenderMs, lastM2RenderMs});

        // The same breakdown on a timer, not only when a frame runs long.
        //
        // renderWorld is 3.3ms of a 15.8ms frame and the CPU and the GPU are
        // within a millisecond of each other now, so what the main thread
        // spends here decides the frame as much as any pass does - and the
        // 40ms threshold below only ever speaks when something has already
        // gone wrong. This says where the steady state goes.
        static const bool frameProfile = core::envFlagEnabled("WOWEE_FRAME_PROFILE", false);
        if (frameProfile) {
            static auto lastSaid = std::chrono::steady_clock::now();
            const auto sayNow = std::chrono::steady_clock::now();
            if (sayNow - lastSaid > std::chrono::seconds(10)) {
                lastSaid = sayNow;
                LOG_WARNING("  renderWorld: prepare ", prepTotalMs,
                            "ms (wmo ", prepWmoMs, " m2 ", prepM2Ms,
                            " char ", prepCharMs, "), workers terrain ",
                            lastTerrainRenderMs, " wmo ", lastWMORenderMs,
                            " m2 ", lastM2RenderMs, " (worst ", worstWorkerMs,
                            "), terrain chunks drawn ",
                            terrainRenderer ? terrainRenderer->getRenderedChunkCount() : 0,
                            " culled ",
                            terrainRenderer ? terrainRenderer->getCulledChunkCount() : 0);
            }
        }

        if (prepTotalMs + worstWorkerMs > 40.0) {
            LOG_WARNING("SLOW renderWorld breakdown: prepare=", prepTotalMs,
                        "ms (wmo=", prepWmoMs, " m2=", prepM2Ms, " char=", prepCharMs,
                        ") workers: terrain=", lastTerrainRenderMs,
                        " wmo=", lastWMORenderMs, " m2=", lastM2RenderMs,
                        // Terrain is usually the critical path here, and its cost
                        // is one descriptor bind plus one draw per surviving
                        // chunk - so the counts say whether a slow frame is draw
                        // volume or something else entirely.
                        " | terrain chunks drawn=",
                        terrainRenderer ? terrainRenderer->getRenderedChunkCount() : 0,
                        " culled=",
                        terrainRenderer ? terrainRenderer->getCulledChunkCount() : 0,
                        " resident=",
                        terrainRenderer ? terrainRenderer->getChunkCount() : 0);
        }

        // --- Execute all secondary buffers in correct draw order ---
        VkCommandBuffer validCmds[NUM_SECONDARIES];
        const char* validLabels[NUM_SECONDARIES];
        uint32_t numCmds = 0;
        // Terrain first, then the sky. Every sky layer sits on the far plane
        // and depth-tests against what is already there, so drawing it after
        // the ground skips the clouds' noise on every pixel a hill covers,
        // which outdoors is most of them. Only the terrain goes ahead of it:
        // it is the one pass that is opaque throughout. Buildings carry
        // blended windows and doodads carry leaves and particles, and blended
        // pixels leave no depth behind, so a sky drawn after them would paint
        // over whichever of them stood against it.
        const auto queue = [&](VkCommandBuffer buffer, const char* label) {
            validLabels[numCmds] = label;
            validCmds[numCmds++] = buffer;
        };
        if (pw.deferred) {
            // With the ray traced lighting: the opaque phase in the G-buffer
            // pass, then the trace and the apply pass (leaveGbufferPhase), then
            // the sky and everything blended in the scene pass, which the
            // sky's depth test against the far plane leaves the same picture.
            if (pw.queueTerrain)
                queue(secondaryCmds_[SEC_TERRAIN][frameIdx], "terrain");
            if (pw.queueWmo)
                queue(secondaryCmds_[SEC_WMO][frameIdx], "wmo");
            queue(secondaryCmds_[SEC_CHARS][frameIdx], "characters");
            queue(secondaryCmds_[SEC_CHARS2][frameIdx], "characters 2");
            if (pw.queueM2)
                queue(secondaryCmds_[SEC_M2][frameIdx], "m2");
            if (numCmds > 0) vkCmdExecuteCommands(currentCmd, numCmds, validCmds);
            numCmds = 0;
            leaveGbufferPhase();
            queue(secondaryCmds_[SEC_SKY][frameIdx], "sky");
            if (pw.queueWmo)
                queue(secondaryCmds_[SEC_WMO_BLEND][frameIdx], "wmo blended");
            if (pw.queueM2)
                queue(secondaryCmds_[SEC_M2_BLEND][frameIdx], "m2 blended");
        } else {
            if (pw.queueTerrain)
                queue(secondaryCmds_[SEC_TERRAIN][frameIdx], "terrain");
            queue(secondaryCmds_[SEC_SKY][frameIdx], "sky");
            if (pw.queueWmo)
                queue(secondaryCmds_[SEC_WMO][frameIdx], "wmo");
            queue(secondaryCmds_[SEC_CHARS][frameIdx], "characters");
            queue(secondaryCmds_[SEC_CHARS2][frameIdx], "characters 2");
            if (pw.queueM2)
                queue(secondaryCmds_[SEC_M2][frameIdx], "m2");
        }
        queue(secondaryCmds_[SEC_GROUND][frameIdx], "blob shadows");
        if (sceneCutPending_) {
            vkCmdExecuteCommands(currentCmd, numCmds, validCmds);
            numCmds = 0;
            cutSceneForWater();
        }
        queue(secondaryCmds_[SEC_POST][frameIdx], "water/effects");
        // The client draws the target's circle once the world is down.
        queue(secondaryCmds_[SEC_SELECTION][frameIdx], "selection");

        // In one call. The marks that used to follow each of these were
        // written from the primary, which a subpass begun with
        // SECONDARY_COMMAND_BUFFERS contents does not allow - only
        // vkCmdExecuteCommands may be recorded there - so what those
        // timestamps read was undefined on every driver, not only on
        // MoltenVK, which resolves any mark to its render pass anyway. The
        // secondaries mark themselves now (sceneMark above), in the indices
        // reserved for them in this same order.
        (void)validLabels;
        if (numCmds > 0) vkCmdExecuteCommands(currentCmd, numCmds, validCmds);
    }

    // Underwater overlay and minimap - in the fallback path these run inline;
    // in the parallel path they were already recorded into SEC_POST above.
    if (!pw.parallel) {
        // The sun's occlusion query, then the glare, over the finished world.
        if (skySystem && skySystem->getCelestial() && camera && !skipSky)
            skySystem->getCelestial()->renderSunQuery(currentCmd, perFrameSet, frameIdx);
        if (skySystem && camera && !skipSky && !glareDrawsWithWater_) skySystem->renderGlare(currentCmd, perFrameSet);
        renderUnderwaterOverlay(currentCmd);
        renderPostSceneOverlays(currentCmd);
        if (pw.overlaysMark != VkContext::kNoGpuMark)
            vkCtx->gpuMarkAt(currentCmd, pw.overlaysMark, "glare, underwater, minimap overlay");
    }

    // Water is drawn last, in a continuation of the scene pass, so that the
    // refraction copy taken just before it holds the scene WITHOUT water. Taking
    // that copy from the finished frame instead fed the water its own output:
    // a moving object left one sharp copy per frame (a train of ghosts) and the
    // brightness applied to the water compounded through the loop and pumped.
    if (waterDrawsInContinuePass() && camera) {
        vkCmdEndRenderPass(currentCmd);
        if (vkCtx) vkCtx->gpuMark(currentCmd, "scene pass end (store / resolve)");

        captureSceneForWater();

        // Without MSAA the water continues into the scene's own framebuffer. With
        // MSAA it draws single-sampled into the resolved image instead, which is
        // both cheaper and what lets it leave the multisampled pass at all.
        const bool msaaOn = vkCtx->getMsaaSamples() > VK_SAMPLE_COUNT_1_BIT;
        VkRenderPassBeginInfo contRp{};
        contRp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        VkExtent2D waterExtent = activeRenderExtent_;
        if (msaaOn) {
            contRp.renderPass = waterRenderer->getWater1xRenderPass();
            contRp.framebuffer = waterRenderer->getWater1xFramebuffer(currentImageIndex);
            waterExtent = vkCtx->getSwapchainExtent();
        } else {
            contRp.renderPass = vkCtx->getSceneContinueRenderPass();
            contRp.framebuffer = activeFramebuffer_;
        }
        contRp.renderArea.extent = waterExtent;
        vkCmdBeginRenderPass(currentCmd, &contRp, VK_SUBPASS_CONTENTS_INLINE);

        VkViewport vp{};
        vp.width = static_cast<float>(waterExtent.width);
        vp.height = static_cast<float>(waterExtent.height);
        vp.maxDepth = 1.0f;
        vkCmdSetViewport(currentCmd, 0, 1, &vp);
        VkRect2D sc{};
        sc.extent = waterExtent;
        vkCmdSetScissor(currentCmd, 0, 1, &sc);

        // The names over heads after the copy the water reads - in it, the
        // traced water seen from below mirrored them, upside down - in two
        // halves about the liquid as the client's model passes
        // (worldTextBeforeLiquid): the wholly submerged units' under the
        // sheet with the camera out of the liquid, every other after it -
        // all of them with the camera in it, where drawn first the sheet
        // nearer the eye covered a name over the surface. Tested against
        // the scene's depth either way: this pass's is the scene's (the
        // resolved one with MSAA), the water writes none.
        // Drawn after the interface has laid this frame's text out where the
        // world is finished after it (Application), before where it is
        // finished at once: either (worldTextFrameUsable).
        if (worldTextPlaceBeforeLiquid_ == WorldTextPlace::WaterPass)
            worldText_->render(currentCmd, perFrameSet, WorldTextSide::BeforeLiquid, WorldTextWhen::Either);

        waterRenderer->setRenderExtent(waterExtent);
        waterRenderer->render(currentCmd, perFrameSet, *camera, globalTime, msaaOn, frameIdx);
        if (vkCtx) vkCtx->gpuMark(currentCmd, "water");

        if (worldTextPlace_ == WorldTextPlace::WaterPass)
            worldText_->render(currentCmd, perFrameSet, WorldTextSide::AfterLiquid, WorldTextWhen::Either);

        // The spell circle's part on the liquids, after them: drawn with the
        // rest of the circle before this pass, the water sheet covered it.
        if (blobShadowRenderer && swimEffectsDrawWithWater_)
            blobShadowRenderer->renderSpellTargetLiquid(currentCmd, perFrameSet);

        // Spray belongs on top of the surface it is thrown off. Recorded in the
        // scene pass it went under the water instead, which the sheet then hid -
        // barely at the shore where alpha sits near its floor, completely in the
        // deeper water you swim in.
        if (swimEffects && camera && swimEffectsDrawWithWater_) {
            swimEffects->render(currentCmd, perFrameSet);
        }

        // The glare, after the water as after the rest of the world.
        if (skySystem && !skipSky && glareDrawsWithWater_) skySystem->renderGlare(currentCmd, perFrameSet);

        // And the minimap, last of all: it is the interface rather than the
        // world, and nothing in the world belongs over it.
        if (minimapDrawsWithWater_) renderMinimapOverlay(currentCmd);
        if (vkCtx) vkCtx->gpuMark(currentCmd, "spray, glare, minimap over water");
    }

    lastRenderMs = pw.launchMs + std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - finishStart).count();
}

// Water can leave the scene pass only when there is a continuation pass to draw
// it in; a scene closed under it (cutSceneForWater) keeps it in the scene's own.
// Everything else in the frame is unaffected.
void Renderer::syncSwimEffectsTargetPass() {
    if (!vkCtx) return;

    // Default: they stay in the scene pass, matching its MSAA sample count.
    VkRenderPass pass = vkCtx->getImGuiRenderPass();
    VkSampleCountFlagBits samples = vkCtx->getMsaaSamples();
    swimEffectsDrawWithWater_ = false;
    minimapDrawsWithWater_ = false;
    glareDrawsWithWater_ = false;

    if (waterDrawsInContinuePass()) {
        // Both continuation passes are single-sampled: with MSAA the water draws
        // into the resolved image, and without it there is nothing to resolve.
        if (vkCtx->getMsaaSamples() > VK_SAMPLE_COUNT_1_BIT) {
            pass = waterRenderer->getWater1xRenderPass();
        } else {
            pass = vkCtx->getSceneContinueRenderPass();
        }
        if (pass != VK_NULL_HANDLE) {
            samples = VK_SAMPLE_COUNT_1_BIT;
            swimEffectsDrawWithWater_ = true;
            minimapDrawsWithWater_ = true;
            glareDrawsWithWater_ = true;
        } else {
            pass = vkCtx->getImGuiRenderPass();
        }
    }

    if (swimEffects) swimEffects->setTargetPass(pass, samples);
    // The names over heads too, out of the copy of the scene the water reads.
    if (worldText_) worldText_->setTargetPass(swimEffectsDrawWithWater_ ? pass : VK_NULL_HANDLE, samples);
    // The spell circle's liquid part follows the water the same way.
    if (blobShadowRenderer)
        blobShadowRenderer->setLiquidTargetPass(swimEffectsDrawWithWater_ ? pass : VK_NULL_HANDLE, samples);
    if (skySystem && skySystem->getCelestial()) {
        skySystem->getCelestial()->setGlareTargetPass(glareDrawsWithWater_ ? pass : VK_NULL_HANDLE, samples);
    }
    // The minimap for the same reason as the spray, and it is the more visible
    // of the two: it is a fixed disc in the corner of the screen, so any water
    // on screen behind it painted straight over the terrain it draws. The
    // spray at least only lost against water it was thrown off.
    //
    // Only when water has actually left the scene pass. Where it has not - MSAA
    // onto an off-screen scene, or no continuation pass at all - water is drawn
    // before this and the minimap is already on top of it.
    if (minimap) {
#ifdef WOWEE_VR
        // Onto the interface's panel (see gVrMinimapIntoPanel): its pass,
        // single-sampled, whatever the world's passes are.
        minimapDrawsWithWater_ = false;
        minimap->setTargetPass(vkCtx->getOverlayRenderPass(), VK_SAMPLE_COUNT_1_BIT);
#else
        // In the interface's own pass wherever there is one, water or not: the
        // map is drawn at the Minimap frame's place among the frames (T603),
        // which is after all of the world anyway.
        minimapDrawsInOverlay_ = vkCtx->getOverlayRenderPass() != VK_NULL_HANDLE;
        if (minimapDrawsInOverlay_) minimapDrawsWithWater_ = false;
        if (minimapDrawsInOverlay_) {
            minimap->setTargetPass(vkCtx->getOverlayRenderPass(), VK_SAMPLE_COUNT_1_BIT);
        } else {
            minimap->setTargetPass(minimapDrawsWithWater_ ? pass : VK_NULL_HANDLE, samples);
        }
#endif
    }
}

void Renderer::renderUnderwaterOverlay(VkCommandBuffer cmd) {
    // One implementation, called from both recording paths.
    //
    // There were two. The parallel path had this one - a waterline that
    // sweeps across the view as the eye crosses the surface - and the
    // fallback path had an older one that waited until the eye was 1.5
    // units under before tinting anything at all. Whichever path the
    // client happened to be recording with decided which of the two the
    // player got, and on the fallback path crossing the surface showed a
    // bare line with no water either side of it.
if (overlaySystem_ && waterRenderer && camera) {
        // Without the camera's ride on the waves (updateWaveRide): under the
        // flat surface or not, as the lighting decides it.
        glm::vec3 camPos = camera->getPosition() - cameraRideOffset_;
        // How far the eye is under the surface. The tint used to wait
        // until 1.5 units down and then apply to the whole screen at
        // once, so crossing the surface was a step: no tint, no tint,
        // fully tinted. Start it at the surface and let a waterline
        // sweep up the view over the crossing instead.
        // How wide the crossing really is: the half-height of the near plane in
        // world units, because that is exactly the slab of world the near plane
        // spans and therefore the only depth range over which part of it can be
        // above the surface while the rest is under. It was a flat 0.55, which
        // is a number rather than a measurement - too wide here, and wrong the
        // moment the field of view or the near plane changes.
        const float fovY = glm::radians(camera->getFovDegrees());
        const float kCrossingBand =
            std::max(0.05f, camera->getNearPlane() * std::tan(fovY * 0.5f));
        // The liquid of the place the camera is in, as the light's is: a lake
        // over a dry room is not it. None of a building's, whose view the
        // light's fog alone colours.
        std::optional<float> waterH;
        bool canal = false;
        if (const auto liquid = liquid_query::atCamera(liquidWorld(), camPos, kCrossingBand);
            liquid && !liquid->building) {
            waterH = liquid->level;
            canal = liquid->liquidType == 5 || liquid->liquidType == 13 || liquid->liquidType == 17;
        }
        const float eyeDepth = waterH ? (*waterH - camPos.z) : -1.0f;

        // Says what it decided, so a screenshot of this can be read rather than
        // guessed at. Throttled: it is one line every few seconds, and only
        // while the eye is anywhere near the surface.
        {
            static double lastLog = 0.0;
            if (waterH && std::abs(eyeDepth) < 3.0f && (globalTime - lastLog) > 2.0) {
                lastLog = globalTime;
                LOG_INFO("underwater: camZ=", camPos.z, " waterZ=", *waterH,
                         " eyeDepth=", eyeDepth, " band=", kCrossingBand,
                         " drawing=", (eyeDepth > 0.0f) ? 1 : 0);
            }
        }
        // From a near plane's half-height above the surface, not from the
        // surface itself.
        //
        // Above the water the near plane still cuts the surface, and the water
        // in front of that cut is not drawn at all - which is the hard band of
        // bare lake bed along the bottom of the view when standing in a lake
        // looking across it. Those pixels are looking through water and should
        // be shaded as such.
        //
        // This is only safe because the split is geometric now. It was tried
        // once against the old horizon line and had to be pulled: that test
        // could not tell a dry pixel from a wet one, so standing beside a lake
        // tinted the lower half of the view. The per-pixel test can - a pixel
        // whose ray enters the world above the surface comes out untouched -
        // so the band above the surface costs nothing where there is no water.
        if (waterH && eyeDepth > -kCrossingBand) {
            // Until the eye passes the surface the view is darkened by
            // looking through the water plane itself, which is strong -
            // its alpha runs up towards 0.9 with depth. Once the eye is
            // under, that plane is behind the camera and contributes
            // nothing, so this overlay is all that is left. Starting it
            // near zero made submerging brighten the scene sharply, which
            // is backwards. Begin at a strength comparable to what the
            // surface was contributing and deepen from there.
            const float depth = std::max(eyeDepth, 0.0f);
            constexpr float kSurfaceHandoff = 0.38f;  // matches the plane's own darkening
            const float depthFog = 1.0f - std::exp(-depth * (canal ? 0.25f : 0.12f));
            float fogStrength = kSurfaceHandoff + depthFog * (0.75f - kSurfaceHandoff);
            fogStrength = glm::clamp(fogStrength, kSurfaceHandoff, 0.75f);
            // In the light's fog colour - under water that is the underwater
            // set's ch7, darkened with depth by the LiquidType row
            // - rather than a fixed blue of our own.
            const glm::vec3 waterFog = lightingManager
                ? lightingManager->getLightingParams().fogColor
                : glm::vec3(0.03f, 0.09f, 0.18f);
            glm::vec4 tint(waterFog, fogStrength);

            // The seam is worked out per pixel from the surface height, so
            // there is no screen-space line to place here. Once the eye is
            // well under, the near plane is entirely below the water and there
            // is no seam left to draw - say so, and the whole view tints.
            const bool crossing = eyeDepth < kCrossingBand;
            overlaySystem_->renderWaterline(
                tint,
                glm::inverse(camera->getViewProjectionMatrix()),
                *waterH,
                // Softness and ripple in world units now: how thick the seam is
                // in yards of water, which does not change with where the
                // camera is looking.
                0.030f,   // meniscus half-thickness
                0.004f,   // ripple on the surface height
                globalTime, crossing, cmd);
        }
    }
}

void Renderer::renderPostSceneOverlays(VkCommandBuffer cmd) {
    // A ghost's world is the death light plus ffxDeath's desaturation
    // (LightingManager::update, ScreenEffects), not a tint laid over it.

    // Brightness overlay, applied before the minimap so it doesn't affect UI.
    if (overlaySystem_) {
        float br = postProcessPipeline_ ? postProcessPipeline_->getBrightness() : 1.0f;
        if (br < 0.99f) {
            // Black overlay at alpha (1-br) darkens as scene*br (a true multiply).
            overlaySystem_->renderOverlay(glm::vec4(0.0f, 0.0f, 0.0f, 1.0f - br), cmd);
        } else if (br > 1.01f) {
            // Multiply scene by br instead of lerping to white (washout). The
            // water refraction shader divides br back out of its captured
            // scene sample so this doesn't compound through the history.
            overlaySystem_->renderBrightnessScale(br, cmd);
        }
    }

    // Unless it is following water into the pass after this one, where it is
    // drawn instead - see renderMinimapOverlay's caller below the water.
    if (!minimapDrawsWithWater_ && !minimapDrawsInOverlay_) renderMinimapOverlay(cmd);
}

/// The minimap disc, over whatever has been drawn so far.
void Renderer::renderMinimapOverlay(VkCommandBuffer cmd) {
#ifdef WOWEE_VR
    if (!gVrMinimapIntoPanel) return;
#endif
    if (minimap && minimap->isEnabled() && camera && window) {
        glm::vec3 minimapCenter = camera->getPosition();
        if (cameraController && cameraController->isThirdPerson())
            minimapCenter = characterPosition;
        // The player's arrow is the interface's (MinimapArrow, drawn with the
        // blips), not part of the map.
        minimap->render(cmd, *camera, minimapCenter,
                        window->getWidth(), window->getHeight());
    }
}

void Renderer::drawMinimapInInterface(ImDrawList* list) {
#ifdef WOWEE_VR
    (void)list;
#else
    // The map's pipeline is the overlay pass's only when it draws there.
    if (!list || !minimapDrawsInOverlay_ || !minimap) return;
    minimapQueuedInInterface_ = true;
    list->AddCallback(
        [](const ImDrawList*, const ImDrawCmd* drawCmd) {
            auto* self = static_cast<Renderer*>(drawCmd->UserCallbackData);
            auto* rs = static_cast<ImGui_ImplVulkan_RenderState*>(ImGui::GetPlatformIO().Renderer_RenderState);
            if (!self || !rs || !self->vkCtx) return;
            // ImGui's last clip rectangle is still set; the map draws to its
            // own rectangle and mask, so the whole target is let through.
            const VkRect2D whole{{0, 0}, self->vkCtx->getSwapchainExtent()};
            vkCmdSetScissor(rs->CommandBuffer, 0, 1, &whole);
            self->renderMinimapOverlay(rs->CommandBuffer);
        },
        this);
    // ImGui's own pipeline, buffers and state back for what follows.
    list->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
#endif
}

bool Renderer::waterDrawsInContinuePass() const {
    if (!waterRenderer || !vkCtx) return false;
    if (vkCtx->getMsaaSamples() > VK_SAMPLE_COUNT_1_BIT) {
        // The 1x water pass targets the swapchain directly, so it cannot serve a
        // frame whose scene went to an off-screen post-processing target.
        const bool offscreenScene =
            postProcessPipeline_ && postProcessPipeline_->getSceneFramebuffer() != VK_NULL_HANDLE;
        return !offscreenScene && waterRenderer->hasWater1xPass();
    }
    return vkCtx->getSceneContinueRenderPass() != VK_NULL_HANDLE;
}

// initPostProcess(), resizePostProcess(), shutdownPostProcess() removed -
// post-process pipeline is now handled by Vulkan (Phase 6 cleanup).

void Renderer::setActiveMapName(const std::string& name) {
    if (terrainManager) terrainManager->setMapName(name);
    if (minimap) minimap->setMapName(name);
    if (worldMap) worldMap->setMapName(name);
    if (wmoRenderer) wmoRenderer->setMapName(name);
    if (horizon_) horizon_->setMapName(name);
    horizonScale_ = pipeline::wdl::clampHorizonScale(static_cast<float>(
        std::atof(addons::storedCVarValue("horizonFarclipScale", "4.0").c_str())));
}

bool Renderer::initializeRenderers(pipeline::AssetManager* assetManager, const std::string& mapName) {
    syncWorldRecording();
    if (!assetManager) {
        LOG_ERROR("Asset manager is null");
        return false;
    }

    LOG_INFO("Initializing renderers for map: ", mapName);
    // Each step named for the stall lines; the caller's stage back at the end.
    core::LoadStageScope stageScope("renderers");

    // Scan for custom zones on first initialization
    if (customZones_.empty()) {
        customZones_ = pipeline::CustomZoneDiscovery::scan({"custom_zones", "output"});
        if (!customZones_.empty()) {
            LOG_INFO("=== Custom Zones Available ===");
            for (const auto& z : customZones_) {
                LOG_INFO("  ", z.name, " (", z.directory, ")",
                         z.hasCreatures ? " [NPCs]" : "",
                         z.hasQuests ? " [Quests]" : "");
            }
            LOG_INFO("==============================");
        }
    }

    // The terrain and water renderers are made beside too (as the M2, WMO and
    // character renderers below), their pipelines - the terrain's shadow
    // pipeline and the water's client-liquid ones included - compiled on a
    // helper thread while this one draws the loading screen between waits
    // (pulsePipelineBuiltHook). Made here, one pipeline that a cold mobile
    // driver took 1.5-3.5 s over was as long with no frame and no input
    // answered (the Android logs of build-760 / 761). What touches this
    // renderer's own state stays on this thread, after the take.
    const auto pump = [] { pulsePipelineBuiltHook(); };
    BuiltBeside<TerrainRenderer> terrainBuilding;
    BuiltBeside<WaterRenderer> waterBuilding;
    if (!terrainRenderer) {
        terrainBuilding.begin([ctx = vkCtx, layout = perFrameSetLayout, assetManager,
                               shadowPass = shadowRenderPass]() -> std::unique_ptr<TerrainRenderer> {
            auto made = std::make_unique<TerrainRenderer>();
            if (!made->initialize(ctx, layout, assetManager)) return nullptr;
            if (shadowPass != VK_NULL_HANDLE) made->initializeShadow(shadowPass);
            return made;
        });
    }
    if (!waterRenderer) {
        waterBuilding.begin([ctx = vkCtx, layout = perFrameSetLayout,
                             assetManager]() -> std::unique_ptr<WaterRenderer> {
            auto made = std::make_unique<WaterRenderer>();
            if (!made->initialize(ctx, layout)) return nullptr;
            made->loadClientLiquids(assetManager);
            return made;
        });
    }

    // Create terrain renderer if not already created
    core::setLoadStage("renderers: waiting for the terrain renderer");
    if (terrainBuilding.started()) {
        terrainRenderer = terrainBuilding.takeWaiting(pump);
        if (!terrainRenderer) {
            LOG_ERROR("Failed to initialize terrain renderer");
            return false;
        }
        terrainRenderer->setRtScene(rtScene_.get());
        // The owners of what the ray traced scene holds, told when the
        // tracing goes on and off: it keeps no source of a mesh once
        // uploaded, nor anything while off, so they register again from
        // their own data. Once, here; the renderers are this one's.
        if (rtScene_ && !rtListenerAdded_) {
            rtListenerAdded_ = true;
            rtScene_->addActivationListener([this](bool on) {
                if (terrainRenderer) terrainRenderer->onRtActive(on);
                if (wmoRenderer) wmoRenderer->onRtActive(on);
                if (m2Renderer) m2Renderer->onRtActive(on);
                if (characterRenderer) characterRenderer->onRtActive(on);
            });
        }
        // "Specular enabled on restart." - latched here, once.
        clientSpecular_ = pendingClientSpecular_;
        terrainRenderer->setSpecular(clientSpecular_);
        // Its shadow pipeline was made beside with it (a no-op when made).
        if (shadowRenderPass != VK_NULL_HANDLE) {
            terrainRenderer->initializeShadow(shadowRenderPass);
        }
    } else if (!terrainRenderer->hasShadowPipeline() && shadowRenderPass != VK_NULL_HANDLE) {
        terrainRenderer->initializeShadow(shadowRenderPass);
    }

    // Create water renderer if not already created
    core::setLoadStage("renderers: waiting for the water renderer");
    if (waterBuilding.started()) {
        waterRenderer = waterBuilding.takeWaiting(pump);
        if (!waterRenderer) {
            LOG_ERROR("Failed to initialize water renderer");
        } else {
            waterRenderer->setClientSpecular(clientSpecular_);
            // A building's liquid takes the fog its group is drawn in (T375).
            waterRenderer->setInteriorPassQuery([this](uint32_t instanceId, uint32_t group) {
                return wmoRenderer && wmoRenderer->groupInInteriorPass(instanceId, group);
            });
            if (rtScene_) {
                waterRenderer->setRtWaterScene(rtScene_->descriptorSetLayout(),
                                               rtScene_->backend() == RtScene::Backend::Hardware);
            }
        }
    }

    // Create minimap if not already created
    core::setLoadStage("renderers: minimap");
    if (!minimap) {
        minimap = std::make_unique<Minimap>();
        if (!minimap->initialize(vkCtx, perFrameSetLayout)) {
            LOG_ERROR("Failed to initialize minimap");
            minimap.reset();
        }
    }

    // Create world map if not already created
    core::setLoadStage("renderers: world map");
    if (!worldMap) {
        worldMap = std::make_unique<WorldMap>();
        if (!worldMap->initialize(vkCtx, assetManager)) {
            LOG_ERROR("Failed to initialize world map");
            worldMap.reset();
        }
    }

    // Create M2, WMO, and Character renderers.
    //
    // The M2 renderers' and the character renderer's pipelines are the
    // driver's work of many seconds with its cache empty - the world's M2
    // renderer alone some hundred and fifty, 17 s on a cold cache, one of them
    // over 1.5 s - and the client compiles nothing while its loading screen shows
    // (D3D9 takes its shaders compiled). They are made beside (BuiltBeside),
    // the world's M2 renderer and the character renderer at once, while this
    // thread makes the WMO renderer and then waits with the loading screen
    // going (pulsePipelineBuiltHook).
    BuiltBeside<M2Renderer> m2Building, skyBuilding, starsBuilding;
    BuiltBeside<CharacterRenderer> characterBuilding;
    // Their shadow pipelines are made beside with them, after initialize, as
    // this thread made them after the take before.
    const auto makeM2 = [ctx = vkCtx, layout = perFrameSetLayout, assetManager,
                         shadowPass = shadowRenderPass](bool sky) {
        return [ctx, layout, assetManager, sky, shadowPass]() -> std::unique_ptr<M2Renderer> {
            auto made = std::make_unique<M2Renderer>();
            if (sky) made->setSkyMode(true);
            if (!made->initialize(ctx, layout, assetManager)) {
                if (sky) {
                    LOG_WARNING("Sky M2 renderer initialization failed");
                    return nullptr;
                }
                // Kept, as it always was: the rest asks it and finds nothing.
                LOG_ERROR("M2Renderer initialization failed");
                return made;
            }
            if (!sky && shadowPass != VK_NULL_HANDLE && !made->initializeShadow(shadowPass))
                LOG_WARNING("M2 shadow pipeline initialization failed");
            return made;
        };
    };
    if (!m2Renderer) m2Building.begin(makeM2(false));
    if (!characterRenderer) {
        characterBuilding.begin([ctx = vkCtx, layout = perFrameSetLayout, assetManager,
                                 shadowPass = shadowRenderPass]() -> std::unique_ptr<CharacterRenderer> {
            auto made = std::make_unique<CharacterRenderer>();
            if (!made->initialize(ctx, layout, assetManager)) {
                LOG_ERROR("CharacterRenderer initialization failed");
                return made;
            }
            if (shadowPass != VK_NULL_HANDLE && !made->initializeShadow(shadowPass))
                LOG_WARNING("Character shadow pipeline initialization failed");
            return made;
        });
    }

    // HiZ occlusion culling disabled - the pyramid build + blocking fence was
    // the main frame-rate bottleneck.  GPU frustum culling alone provides good
    // draw-call reduction without the per-frame GPU stall.  HiZ can be re-
    // enabled once the pyramid build is moved to an async compute queue.
    //
    // The WMO renderer is made beside as well: made here, each of its
    // pipelines held the loading screen for as long as the driver took over
    // it (1.3-1.5 s each beside the other two, V650's addendum), the frame
    // only drawn between pipelines. Taken at once, the screen going meanwhile.
    if (!wmoRenderer) {
        BuiltBeside<WMORenderer> wmoBuilding;
        wmoBuilding.begin([ctx = vkCtx, layout = perFrameSetLayout, assetManager,
                           shadowPass = shadowRenderPass]() -> std::unique_ptr<WMORenderer> {
            auto made = std::make_unique<WMORenderer>();
            if (!made->initialize(ctx, layout, assetManager))
                LOG_ERROR("WMORenderer initialization failed");
            // Its shadow pipeline beside as well (made on this thread after
            // the take before).
            if (shadowPass != VK_NULL_HANDLE && !made->initializeShadow(shadowPass))
                LOG_WARNING("WMO shadow pipeline initialization failed");
            return made;
        });
        core::setLoadStage("renderers: waiting for the WMO renderer");
        wmoRenderer = wmoBuilding.takeWaiting(pump);
        wmoRenderer->setRtScene(rtScene_.get());
        setWmoSurfaceDetail(wmoSurfaceDetail_.normalMaps, wmoSurfaceDetail_.strength);
    }

    if (m2Building.started()) {
        core::setLoadStage("renderers: waiting for the M2 renderer");
        m2Renderer = m2Building.takeWaiting(pump);
        m2Renderer->setRtScene(rtScene_.get());
        if (groundClutterDistance_ >= 0.0f) m2Renderer->setGroundDetailDistance(groundClutterDistance_);
        if (swimEffects) {
            swimEffects->setM2Renderer(m2Renderer.get());
        }
        // Initialize SpellVisualSystem once M2Renderer is available (§4.4)
        if (!spellVisualSystem_) {
            spellVisualSystem_ = std::make_unique<SpellVisualSystem>();
            spellVisualSystem_->initialize(m2Renderer.get(), this);
        }
    }
    // The client's skies are camera-centered M2 models selected
    // through LightParams and LightSkybox, on every map that names one - not
    // Outland alone, which is where this was built and where it stayed. The
    // lookup was opened to all maps and this was not, so it went on doing
    // nothing anywhere else: without the renderer there is nothing to draw
    // into.
    //
    // It keeps its own no-depth renderer so the sky draws behind terrain and
    // never enters world collision. Begun once the world's is made: nearly
    // all of their pipelines are its, from the driver's cache by then.
    if (!skyboxModelRenderer_) skyBuilding.begin(makeM2(true));
    if (!starsModelRenderer_) starsBuilding.begin(makeM2(true));
    core::setLoadStage("renderers: waiting for the sky renderers");
    if (skyBuilding.started()) skyboxModelRenderer_ = skyBuilding.takeWaiting(pump);
    if (starsBuilding.started()) starsModelRenderer_ = starsBuilding.takeWaiting(pump);

    // Renderer components can be recreated during map transitions. Restore the
    // configured view distance instead of falling back to their defaults.
    setViewDistance(viewDistance_);
    setSharpStars(sharpStars_);

    // Initialize shadow pipelines for M2 if not yet done (made beside with a
    // new one; this is for one that was there already without).
    core::setLoadStage("renderers: M2 shadow pipeline");
    if (m2Renderer && shadowRenderPass != VK_NULL_HANDLE && !m2Renderer->hasShadowPipeline()) {
        if (!m2Renderer->initializeShadow(shadowRenderPass))
            LOG_WARNING("M2 shadow pipeline initialization failed");
    }
    if (characterBuilding.started()) {
        core::setLoadStage("renderers: waiting for the character renderer");
        characterRenderer = characterBuilding.takeWaiting(pump);
        characterRenderer->setRtScene(rtScene_.get());
        characterRenderer->setTextureCompression(textureCompression_);
        // Its shadow pipeline was made beside with it.
    }

    // Initialize AnimationController (§4.2)
    if (!animationController_) {
        animationController_ = std::make_unique<AnimationController>();
        animationController_->initialize(this);
    }

    // Create and initialize terrain manager
    core::setLoadStage("renderers: terrain manager");
    if (!terrainManager) {
        terrainManager = std::make_unique<TerrainManager>();
        if (!terrainManager->initialize(assetManager, terrainRenderer.get())) {
            LOG_ERROR("Failed to initialize terrain manager");
            terrainManager.reset();
            return false;
        }
        // The saved clutter density before the first tile is prepared: the
        // game screen applies its settings only once it draws, after the
        // login's tiles have been built - a player who logged in inside a
        // forest got the default density there until the tiles reloaded.
        terrainManager->setGroundClutterDensityScale(groundClutterDensity_);
        // Set water renderer for terrain streaming
        if (waterRenderer) {
            terrainManager->setWaterRenderer(waterRenderer.get());
        }
        // Set M2 renderer for doodad loading during streaming
        if (m2Renderer) {
            terrainManager->setM2Renderer(m2Renderer.get());
        }
        // Set WMO renderer for building loading during streaming
        if (wmoRenderer) {
            terrainManager->setWMORenderer(wmoRenderer.get());
        }
        // A WMO's child M2 doodads - a ship's sails, its paddlewheel - are moved
        // and destroyed through this pointer. It was never set, so every one of
        // those paths was behind a null check that never passed: the doodads
        // were created at the origin, never given their parent's transform, and
        // so drawn at the middle of the map rather than on the ship. Static
        // world doodads were unaffected, because terrain streaming places those
        // at their world position itself and never goes through the parent.
        if (wmoRenderer && m2Renderer) {
            wmoRenderer->setM2Renderer(m2Renderer.get());
        }
        // Pass asset manager to character renderer for texture loading
        if (characterRenderer) {
            characterRenderer->setAssetManager(assetManager);
        }
        // Wire asset manager to minimap for tile texture loading
        if (minimap) {
            minimap->setAssetManager(assetManager);
        }
        // Wire terrain manager, WMO renderer, and water renderer to camera controller
        if (cameraController) {
            cameraController->setTerrainManager(terrainManager.get());
            if (wmoRenderer) {
                cameraController->setWMORenderer(wmoRenderer.get());
            }
            if (m2Renderer) {
                cameraController->setM2Renderer(m2Renderer.get());
            }
            if (waterRenderer) {
                cameraController->setWaterRenderer(waterRenderer.get());
            }
        }
    }

    // Set map name on sub-renderers
    setActiveMapName(mapName);

    // Initialize audio managers
    core::setLoadStage("renderers: audio managers, sky / footprint / blob-shadow textures");
    if (audioCoordinator_->getMusicManager() && assetManager && !cachedAssetManager) {
        audio::AudioEngine::instance().setAssetManager(assetManager);
        audioCoordinator_->getMusicManager()->initialize(assetManager);
        if (audioCoordinator_->getFootstepManager()) {
            audioCoordinator_->getFootstepManager()->initialize(assetManager);
        }
        if (audioCoordinator_->getNpcVoiceManager()) {
            audioCoordinator_->getNpcVoiceManager()->initialize(assetManager);
        }
        if (audioCoordinator_->getPlayerVoiceManager()) {
            audioCoordinator_->getPlayerVoiceManager()->initialize(assetManager);
        }
        if (!deferredWorldInitEnabled_) {
            if (audioCoordinator_->getAmbientSoundManager()) {
                audioCoordinator_->getAmbientSoundManager()->initialize(assetManager);
            }
            if (audioCoordinator_->getUiSoundManager()) {
                audioCoordinator_->getUiSoundManager()->initialize(assetManager);
            }
            if (audioCoordinator_->getCombatSoundManager()) {
                audioCoordinator_->getCombatSoundManager()->initialize(assetManager);
            }
            if (skySystem) skySystem->loadTextures(assetManager);
            if (swimEffects) swimEffects->loadRippleTextures(assetManager);
            if (footprintRenderer) {
                if (!footprintRenderer->initialize(this, vkCtx, perFrameSetLayout, assetManager))
                    LOG_WARNING("Footprint renderer initialization failed (non-fatal)");
            }
            if (blobShadowRenderer) {
                if (!blobShadowRenderer->initialize(vkCtx, perFrameSetLayout, assetManager))
                    LOG_WARNING("Blob shadow renderer initialization failed (non-fatal)");
            }
        } else {
            deferredWorldInitPending_ = true;
            deferredWorldInitStage_ = 0;
            deferredWorldInitCooldown_ = 0.25f;
        }

        cachedAssetManager = assetManager;

        // AreaTable, if it was not read at init (the asset manager was null).
        if (zoneManager && assetManager) {
            zoneManager->loadAreaTable(assetManager);
        }
    } else if (worldGpuAssetsReloadPending_ && cachedAssetManager) {
        // A renderer rebuilt after a lost device: the audio above was set up
        // by the first load and outlived the device, but the textures the
        // first load gave the sky, the footprints and the blob shadows did
        // not. The same step that loaded them, on its own.
        if (deferredWorldInitEnabled_) {
            deferredWorldInitPending_ = true;
            deferredWorldInitStage_ = kDeferredWorldTexturesStage;
            deferredWorldInitCooldown_ = 0.25f;
        } else {
            loadDeferredWorldTextures();
        }
    }
    worldGpuAssetsReloadPending_ = false;

    // Snap camera to ground
    if (cameraController) {
        cameraController->reset();
    }

    return true;
}

bool Renderer::loadTestTerrain(pipeline::AssetManager* assetManager, const std::string& adtPath) {
    if (!assetManager) {
        LOG_ERROR("Asset manager is null");
        return false;
    }

    LOG_INFO("Loading test terrain: ", adtPath);

    // Map and tile from the ADT's path: World\Maps\{Map}\{Map}_{X}_{Y}.adt.
    // A map's own name may hold underscores (Azjol_LowerCity), so the tile is
    // the name's last two fields, not what follows its first "_".
    pipeline::AdtTileName tileName;
    tileName.tileX = 32;
    tileName.tileY = 49;  // defaults
    if (!pipeline::parseAdtTileName(adtPath, tileName)) {
        LOG_WARNING("Failed to parse tile coords from: ", adtPath);
    }
    const std::string& mapName = tileName.mapName;
    const int tileX = tileName.tileX;
    const int tileY = tileName.tileY;

    // Initialize all sub-renderers
    if (!initializeRenderers(assetManager, mapName)) {
        return false;
    }

    LOG_INFO("Enqueuing initial tile [", tileX, ",", tileY, "] via terrain manager");

    // Enqueue the initial tile for async loading (avoids long sync stalls)
    if (!terrainManager->enqueueTile(tileX, tileY)) {
        LOG_ERROR("Failed to enqueue initial tile [", tileX, ",", tileY, "]");
        return false;
    }

    terrainLoaded = true;

    LOG_INFO("Test terrain loaded successfully!");
    LOG_INFO("  Chunks: ", terrainRenderer->getChunkCount());
    LOG_INFO("  Triangles: ", terrainRenderer->getTriangleCount());

    return true;
}

void Renderer::setWireframeMode(bool enabled) {
    if (terrainRenderer) {
        terrainRenderer->setWireframe(enabled);
    }
}

// One line naming how far each of the three actually drew this frame.
//
// "Distant objects float with no terrain" is a disagreement between two
// distances, and every attempt to settle it by reading the code picked the
// wrong one of the three places that compute it. This prints the answer:
// if terrain stops short of the doodads the fault is in loading the tiles,
// and if the doodads run past the setting the fault is in the cull. It is at
// warning because the default log is warnings only, and it prints on a change
// of half a tile rather than every frame.
void Renderer::logViewDistanceDiag() {
    static const bool enabled = std::getenv("WOWEE_VIEW_DIAG") != nullptr;
    if (!enabled) return;

    const float terrainFurthest = terrainRenderer
        ? terrainRenderer->getFurthestDrawnDistance() : 0.0f;
    const float m2Furthest = m2Renderer
        ? m2Renderer->getFurthestDrawnDistance() : 0.0f;

    if (std::abs(terrainFurthest - diagTerrainFurthest_) < 266.0f &&
        std::abs(m2Furthest - diagM2Furthest_) < 266.0f) {
        return;
    }
    diagTerrainFurthest_ = terrainFurthest;
    diagM2Furthest_ = m2Furthest;

    LOG_WARNING("view distance ", static_cast<int>(viewDistance_),
                ", far clip ", static_cast<int>(farClip_),
                ": terrain drew to ", static_cast<int>(terrainFurthest),
                ", doodads to ", static_cast<int>(m2Furthest),
                ", tiles loaded to ", static_cast<int>(getTerrainLoadReach()), " yd about the focus");
}

void Renderer::setWmoSurfaceDetail(bool normalMaps, float strength) {
    syncWorldRecording();
    wmoSurfaceDetail_ = {.normalMaps = normalMaps, .strength = strength};
    if (!wmoRenderer) return;
    wmoRenderer->setNormalMappingEnabled(normalMaps);
    wmoRenderer->setNormalMapStrength(strength);
}

void Renderer::setSharpStars(bool enabled) {
    syncWorldRecording();
    sharpStars_ = enabled;
    // Two halves of one switch: the sky model stops drawing its star layer and
    // the client's own point stars take its place. Setting either alone gives a
    // sky with no stars or a sky with two sets of them.
    if (m2Renderer) m2Renderer->setSuppressBakedStars(sharpStars_);
    if (skySystem) skySystem->setProceduralStarsEnabled(sharpStars_);
}

void Renderer::setViewDistance(float distance) {
    syncWorldRecording();
    viewDistance_ = glm::clamp(distance, 177.0f, 1277.0f);
    applyFarClip(farClipMapId_);
}

// The setting is the client's farclip cvar; what the world is drawn to is that
// held to the map's limit, 791 yards before map 530 and 1583 from it. The fog
// ends inside it too (LightingManager::setFarClip).
void Renderer::applyFarClip(uint32_t mapId) {
    farClipMapId_ = mapId;
    const bool moreThan1GB = core::MemoryMonitor::getInstance().getTotalRAM() == 0 ||
                             core::MemoryMonitor::getInstance().getTotalRAM() > 0x40000000ull;
    farClip_ = daynight::clientFarClip(viewDistance_, mapId, false, moreThan1GB);

    if (terrainRenderer) terrainRenderer->setViewDistance(farClip_);
    if (wmoRenderer) wmoRenderer->setViewDistance(farClip_);
    if (m2Renderer) m2Renderer->setViewDistance(farClip_);
    if (characterRenderer) characterRenderer->setViewDistance(farClip_);
    if (terrainManager) {
        terrainManager->setLoadReach(getTerrainLoadReach());
        terrainManager->setUnloadReach(getTerrainUnloadReach());
    }
}

HorizonRenderer::GroundIn Renderer::horizonGroundIn() const {
    // A .wdl tile at (row, column) is ADT tile (column, row): the row runs
    // along render X, which the ADT's y index counts (core/coordinates.hpp).
    const TerrainManager* tm = terrainManager.get();
    if (!tm) return {};
    return [tm](int row, int col) { return tm->isTileLoaded(col, row); };
}

float Renderer::getTerrainLoadReach() const { return terrain_stream::loadReach(farClip_); }
float Renderer::eyeExposure() const { return eyeAdaptation_ ? eyeAdaptation_->exposure() : 1.0f; }
float Renderer::eyeAdaptedLog2() const { return eyeAdaptation_ ? eyeAdaptation_->adaptedLog2() : 0.0f; }
float Renderer::getTerrainUnloadReach() const { return terrain_stream::unloadReach(getTerrainLoadReach()); }
void Renderer::setCinematicView(const std::optional<CinematicView>& view) {
    cinematicView_ = view;
    if (cameraController) cameraController->setCinematicKeysHeld(view.has_value());
    if (!camera) return;
    if (view) {
        camera->setPosition(view->position);
        camera->setLookDirection(view->forward, view->up);
    } else {
        camera->clearLookOverride();
    }
}

void Renderer::renderHUD() {
    if (currentCmd == VK_NULL_HANDLE) return;
    if (performanceHUD && camera) {
        performanceHUD->render(this, camera.get());
    }
    // Its own window, and not only with the HUD above: the HUD is a debug
    // build's F1, and the profiler has to work in the build that is slow.
    if (performanceHUD && core::FrameProfiler::enabled()) {
        performanceHUD->renderFrameProfile(this);
    }
}

// ──────────────────────────────────────────────────────
// Shadow mapping helpers
// ──────────────────────────────────────────────────────

// initShadowMap() and compileShadowShader() removed - shadow resources now created
// in createPerFrameResources() as part of the Vulkan shadow infrastructure.

namespace {

/// How far out cascade `i` of `count` reaches, in yards, for a shadow
/// distance of `distance`: the practical split (Zhang et al.), a mix of the
/// logarithmic split from a yard out and the even one, three parts to one.
/// The last is the distance itself. Two cascades at the default 300 yards
/// split at about 50; three at about 30 and 85.
float shadowCascadeSplit(int i, int count, float distance) {
    if (i + 1 >= count) return distance;
    constexpr float kLambda = 0.75f;
    constexpr float kFirst = 1.0f;
    const float f = static_cast<float>(i + 1) / static_cast<float>(count);
    const float logSplit = kFirst * std::pow(distance / kFirst, f);
    const float evenSplit = kFirst + (distance - kFirst) * f;
    return kLambda * logSplit + (1.0f - kLambda) * evenSplit;
}

}  // namespace

// The cascades: shadowCascadeCount_ squares, all centred on the player, all
// looking down the same light direction over the same depth range - the
// light 3 x the shadow distance back from the centre and 6.5 x it deep - so a
// point has the same depth in every one of them. Only the half-extent
// differs, from the split above. Each is snapped to its own texel grid and
// drawn into its own tile of the atlas. Returns the outer cascade's matrix,
// which is the single map's as it always was, or zero before the player has
// a position.
glm::mat4 Renderer::computeLightSpaceMatrix() {
    activeShadowCascades_ = 0;
    shadowUnitTileActive_ = false;
    const float kShadowLightDistance = shadowDistance_ * 3.0f;
    const float kShadowFarPlane = shadowFarPlane(shadowDistance_);

    // The way the light travels: from the sun as it is drawn on the sky.
    glm::vec3 sunDir = sunTravelDirection();
    // Shadow camera expects light rays pointing downward in render space (Z up).
    // Some profiles/opcode paths provide the opposite convention; normalize here.
    if (sunDir.z > 0.0f) {
        sunDir = -sunDir;
    }
    // Keep a minimum downward component so the frustum doesn't collapse at grazing angles.
    if (sunDir.z > -0.15f) {
        sunDir.z = -0.15f;
        sunDir = glm::normalize(sunDir);
    }

    // LightingManager already smooths the directional light every frame. Keep
    // that continuous direction for the shadow projection as well. Quantizing
    // it into 0.5-degree steps made the entire 600-yard shadow footprint rotate
    // in a single frame, producing a wide light-switch flicker whenever the
    // threshold was crossed. Translation remains stabilized by texel snapping.

    // Shadow center follows the player directly; texel snapping below prevents
    // camera translation from shimmering the projection.
    glm::vec3 desiredCenter = characterPosition;
    if (!shadowCenterInitialized) {
        if (glm::dot(desiredCenter, desiredCenter) < 1.0f) {
            return glm::mat4(0.0f);
        }
        shadowCenterInitialized = true;
    }
    // Stable light-space axes (independent of center position)
    glm::vec3 up(0.0f, 0.0f, 1.0f);
    if (std::abs(glm::dot(sunDir, up)) > 0.99f) {
        up = glm::vec3(0.0f, 1.0f, 0.0f);
    }
    glm::vec3 lightRight = glm::normalize(glm::cross(sunDir, up));
    glm::vec3 lightUp = glm::normalize(glm::cross(lightRight, sunDir));

    const int cascades = std::clamp(shadowCascadeCount_, 1, kMaxShadowCascades);
    const uint32_t tileSide = SHADOW_MAP_SIZE;
    const float atlasW = static_cast<float>(shadowAtlasWidth(cascades, tileSide));
    const float atlasH = static_cast<float>(shadowAtlasHeight(cascades, tileSide));
    for (int c = 0; c < cascades; ++c) {
        ShadowCascade& sc = shadowCascades_[c];
        const float halfExtent = shadowCascadeSplit(c, cascades, shadowDistance_);

        // Snap the centre to this cascade's texel grid so its projection is
        // perfectly stable while moving: along the light's right and up axes
        // (constant for the frame whatever the centre), and not along its
        // depth, which every cascade shares. This eliminates the sub-texel
        // shifts that cause shadow shimmer.
        const float texelWorld = (2.0f * halfExtent) / static_cast<float>(tileSide);
        glm::vec3 center = desiredCenter;
        float dotR = glm::dot(center, lightRight);
        float dotU = glm::dot(center, lightUp);
        dotR = std::floor(dotR / texelWorld) * texelWorld;
        dotU = std::floor(dotU / texelWorld) * texelWorld;
        float dotD = glm::dot(center, sunDir);  // depth axis unchanged
        center = lightRight * dotR + lightUp * dotU + sunDir * dotD;

        glm::mat4 lightView = glm::lookAt(center - sunDir * kShadowLightDistance, center, up);
        glm::mat4 lightProj = glm::ortho(-halfExtent, halfExtent, -halfExtent, halfExtent,
                                         kShadowNearPlane, kShadowFarPlane);
        lightProj[1][1] *= -1.0f; // Vulkan Y-flip for shadow pass

        // Its tile: left to right, in one row or two (shadowAtlasInRow).
        const bool inRow = shadowAtlasInRow(cascades, tileSide);
        const uint32_t tileX = static_cast<uint32_t>(inRow ? c : c % 2) * tileSide;
        const uint32_t tileY = static_cast<uint32_t>(inRow ? 0 : c / 2) * tileSide;

        // Clip space to the tile's atlas UV, the way the viewport puts it
        // there: x from -1..1 to tileX..tileX+side over the atlas width, and
        // y the same (the projection's flip already matches the viewport's
        // downward y). Depth is left alone.
        glm::mat4 toTile(1.0f);
        toTile[0][0] = 0.5f * static_cast<float>(tileSide) / atlasW;
        toTile[1][1] = 0.5f * static_cast<float>(tileSide) / atlasH;
        toTile[3][0] = (static_cast<float>(tileX) + 0.5f * static_cast<float>(tileSide)) / atlasW;
        toTile[3][1] = (static_cast<float>(tileY) + 0.5f * static_cast<float>(tileSide)) / atlasH;

        sc.lightSpace = lightProj * lightView;
        sc.atlas = toTile * sc.lightSpace;
        sc.center = center;
        sc.halfExtent = halfExtent;
        sc.texelWorld = texelWorld;
        sc.tile = VkRect2D{.offset = {.x = static_cast<int32_t>(tileX), .y = static_cast<int32_t>(tileY)},
                           .extent = {.width = tileSide, .height = tileSide}};
    }
    activeShadowCascades_ = cascades;
    shadowCenter = shadowCascades_[cascades - 1].center;

    // The units' own tile (shadow_unit_tile.hpp): the same light and depth
    // range, kHalfExtent about the player, snapped to its own texels - where
    // the atlas was built with room for it.
    const shadow_unit_tile::Placement unitAt = shadowUnitPlacement(cascades, tileSide);
    if (unitAt.placed) {
        ShadowCascade& ut = shadowUnitTile_;
        const float halfExtent = shadow_unit_tile::kHalfExtent;
        const uint32_t side = shadowUnitSide_;
        const float texelWorld = shadow_unit_tile::texelWorld(side);
        glm::vec3 center = desiredCenter;
        const float dotR = std::floor(glm::dot(center, lightRight) / texelWorld) * texelWorld;
        const float dotU = std::floor(glm::dot(center, lightUp) / texelWorld) * texelWorld;
        center = lightRight * dotR + lightUp * dotU + sunDir * glm::dot(center, sunDir);
        glm::mat4 lightView = glm::lookAt(center - sunDir * kShadowLightDistance, center, up);
        glm::mat4 lightProj = glm::ortho(-halfExtent, halfExtent, -halfExtent, halfExtent,
                                         kShadowNearPlane, kShadowFarPlane);
        lightProj[1][1] *= -1.0f;
        glm::mat4 toTile(1.0f);
        toTile[0][0] = 0.5f * static_cast<float>(side) / atlasW;
        toTile[1][1] = 0.5f * static_cast<float>(side) / atlasH;
        toTile[3][0] = (static_cast<float>(unitAt.x) + 0.5f * static_cast<float>(side)) / atlasW;
        toTile[3][1] = (static_cast<float>(unitAt.y) + 0.5f * static_cast<float>(side)) / atlasH;
        ut.lightSpace = lightProj * lightView;
        ut.atlas = toTile * ut.lightSpace;
        ut.center = center;
        ut.halfExtent = halfExtent;
        ut.texelWorld = texelWorld;
        ut.tile = VkRect2D{.offset = {.x = static_cast<int32_t>(unitAt.x), .y = static_cast<int32_t>(unitAt.y)},
                           .extent = {.width = side, .height = side}};
        shadowUnitTileActive_ = true;
    }
    return shadowCascades_[cascades - 1].lightSpace;
}

uint32_t Renderer::shadowUnitSideFor(int cascades, uint32_t tile) const {
    const int count = std::clamp(cascades, 1, kMaxShadowCascades);
    const float finest = shadowCascadeSplit(0, count, shadowDistance_);
    return shadow_unit_tile::wanted(finest, tile) ? shadow_unit_tile::side(tile) : 0u;
}

void Renderer::setShadowDistance(float dist) {
    shadowDistance_ = glm::clamp(dist, 40.0f, 500.0f);
    // The finest cascade grows with the distance: past a point the units want
    // a tile of their own, and short of it no longer do. The atlas is made
    // again for that next frame (applyPendingShadowMapSize), as it is.
    if (pendingShadowCascades_ == 0 &&
        shadowUnitSideFor(shadowCascadeCount_, SHADOW_MAP_SIZE) != shadowUnitSide_) {
        pendingShadowMapSize_ = SHADOW_MAP_SIZE;
        pendingShadowCascades_ = shadowCascadeCount_;
    }
}

void Renderer::setupWater1xPass() {
    if (!waterRenderer || !vkCtx) return;
    if (vkCtx->getMsaaSamples() == VK_SAMPLE_COUNT_1_BIT) {
        refreshSwimEffectsPass();  // scene continuation pass covers the water here
        return;
    }
    VkImageView depthView = vkCtx->getDepthResolveImageView();
    if (!depthView) {
        // Without a resolved depth buffer the single-sampled water has nothing
        // to depth test against, so it has to stay in the multisampled pass.
        LOG_WARNING("No depth resolve image available - water stays in the MSAA scene pass");
        refreshSwimEffectsPass();
        return;
    }

    waterRenderer->createWater1xPass(vkCtx->getSwapchainFormat(), vkCtx->getDepthFormat());
    waterRenderer->createWater1xFramebuffers(
        vkCtx->getSwapchainImageViews(), depthView, vkCtx->getSwapchainExtent());

    // The spray follows the water into its pass, and this is the first point at
    // which that pass exists - the swim effects were built long before it, back
    // when the only choice was the scene pass.
    refreshSwimEffectsPass();
}

// Re-decide where the spray and the minimap draw, and rebuild whichever one
// the answer moved.
//
// Called between frames only: recreatePipelines() destroys the old pipelines
// outright rather than deferring them, so the wait below is what keeps that
// off a frame in flight. Free when nothing changed, which is every frame but
// a handful, so beginFrame runs it too. The decision depends on whether the
// post-process target exists, and that target is created lazily on the frame
// after the anti-aliasing rebuild that first made the decision. With MSAA and
// FXAA together the rebuild chose the single-sample water pass, the FXAA
// target then moved the water back into the scene pass, and the minimap and
// the spray - still flagged for a pass that no longer ran - were drawn
// nowhere at all. The same happened, in either direction, whenever FXAA was
// toggled in the settings.
void Renderer::refreshSwimEffectsPass() {
    if (!vkCtx) return;
    const bool sprayWasWithWater = swimEffectsDrawWithWater_;
    const bool minimapWasWithWater = minimapDrawsWithWater_;
    const bool minimapWasInOverlay = minimapDrawsInOverlay_;
    const bool glareWasWithWater = glareDrawsWithWater_;
    syncSwimEffectsTargetPass();
    const bool sprayMoved = swimEffects && swimEffectsDrawWithWater_ != sprayWasWithWater;
    const bool minimapMoved = minimap && (minimapDrawsWithWater_ != minimapWasWithWater ||
                                          minimapDrawsInOverlay_ != minimapWasInOverlay);
    Celestial* celestial = skySystem ? skySystem->getCelestial() : nullptr;
    const bool glareMoved = celestial && (glareDrawsWithWater_ != glareWasWithWater ||
                                          celestial->glarePipelineStale());
    const bool circleMoved = blobShadowRenderer && blobShadowRenderer->liquidPipelineStale();
    const bool namesMoved = worldText_ && worldText_->pipelineStale();
    if (!sprayMoved && !minimapMoved && !glareMoved && !circleMoved && !namesMoved) return;
    ::wowee::rendering::deviceWaitIdle(vkCtx->getDevice());
    if (sprayMoved) swimEffects->recreatePipelines();
    if (minimapMoved) minimap->recreatePipelines();
    if (glareMoved) celestial->recreateGlarePipeline();
    if (circleMoved) blobShadowRenderer->recreateLiquidPipeline();
    if (namesMoved) worldText_->recreatePipelines();
}

// ========================= Multithreaded Secondary Command Buffers =========================

bool Renderer::createSecondaryCommandResources() {
    if (!vkCtx) return false;
    VkDevice device = vkCtx->getDevice();
    uint32_t queueFamily = vkCtx->getGraphicsQueueFamily();

    VkCommandPoolCreateInfo poolCI{};
    poolCI.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolCI.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolCI.queueFamilyIndex = queueFamily;

    // Create worker command pools (one per worker thread)
    for (uint32_t w = 0; w < NUM_WORKERS; ++w) {
        if (vkCreateCommandPool(device, &poolCI, nullptr, &workerCmdPools_[w]) != VK_SUCCESS) {
            LOG_ERROR("Failed to create worker command pool ", w);
            return false;
        }
    }

    // Create main-thread secondary command pool
    if (vkCreateCommandPool(device, &poolCI, nullptr, &mainSecondaryCmdPool_) != VK_SUCCESS) {
        LOG_ERROR("Failed to create main secondary command pool");
        return false;
    }

    // Allocate secondary command buffers
    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
    allocInfo.commandBufferCount = 1;

    // Each concurrently recorded worker secondary owns a dedicated command pool.
    const uint32_t workerSecondaries[] = { SEC_TERRAIN, SEC_WMO, SEC_CHARS, SEC_M2, SEC_POST, SEC_CHARS2 };
    for (uint32_t w = 0; w < NUM_WORKERS; ++w) {
        allocInfo.commandPool = workerCmdPools_[w];
        for (uint32_t f = 0; f < MAX_FRAMES; ++f) {
            if (vkAllocateCommandBuffers(device, &allocInfo, &secondaryCmds_[workerSecondaries[w]][f]) != VK_SUCCESS) {
                LOG_ERROR("Failed to allocate worker secondary buffer w=", w, " f=", f);
                return false;
            }
        }
    }

    const uint32_t mainSecondaries[] = { SEC_SKY, SEC_SELECTION, SEC_IMGUI };
    for (uint32_t idx : mainSecondaries) {
        allocInfo.commandPool = mainSecondaryCmdPool_;
        for (uint32_t f = 0; f < MAX_FRAMES; ++f) {
            if (vkAllocateCommandBuffers(device, &allocInfo, &secondaryCmds_[idx][f]) != VK_SUCCESS) {
                LOG_ERROR("Failed to allocate main secondary buffer idx=", idx, " f=", f);
                return false;
            }
        }
    }

    // The blended halves, recorded by the same workers as their opaque ones.
    const std::pair<uint32_t, uint32_t> blendedSecondaries[] = {{SEC_WMO_BLEND, 1}, {SEC_M2_BLEND, 3}, {SEC_GROUND, 4}};
    for (const auto& [idx, worker] : blendedSecondaries) {
        allocInfo.commandPool = workerCmdPools_[worker];
        for (uint32_t f = 0; f < MAX_FRAMES; ++f) {
            if (vkAllocateCommandBuffers(device, &allocInfo, &secondaryCmds_[idx][f]) != VK_SUCCESS) {
                LOG_ERROR("Failed to allocate blended secondary buffer idx=", idx, " f=", f);
                return false;
            }
        }
    }

    parallelRecordingEnabled_ = true;
    LOG_INFO("Multithreaded rendering: ", NUM_WORKERS, " worker threads, ",
             NUM_SECONDARIES, " secondary buffers [ENABLED]");
    return true;
}

void Renderer::destroySecondaryCommandResources() {
    // The doodad worker records into one of these pools.
    syncWorldRecording();
    if (!vkCtx) return;
    VkDevice device = vkCtx->getDevice();
    ::wowee::rendering::deviceWaitIdle(device);

    // Secondary buffers are freed when their pool is destroyed
    for (auto& workerCmdPool : workerCmdPools_) {
        if (workerCmdPool) {
            vkDestroyCommandPool(device, workerCmdPool, nullptr);
            workerCmdPool = VK_NULL_HANDLE;
        }
    }
    if (mainSecondaryCmdPool_) {
        vkDestroyCommandPool(device, mainSecondaryCmdPool_, nullptr);
        mainSecondaryCmdPool_ = VK_NULL_HANDLE;
    }

    for (auto& arr : secondaryCmds_)
        for (auto& cmd : arr)
            cmd = VK_NULL_HANDLE;

    parallelRecordingEnabled_ = false;
}

VkCommandBuffer Renderer::beginSecondary(uint32_t secondaryIndex, bool gbufferPhase) {
    uint32_t frame = vkCtx->getCurrentFrame();
    VkCommandBuffer cmd = secondaryCmds_[secondaryIndex][frame];

    // The blended phase of a G-buffer frame runs in a pass compatible with the
    // scene pass (VkContext::getSceneResumeRenderPass) on its framebuffer.
    VkCommandBufferInheritanceInfo inheritInfo{};
    inheritInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
    inheritInfo.renderPass = gbufferPhase ? vkCtx->getGbufferRenderPass() : activeRenderPass_;
    inheritInfo.subpass = 0;
    inheritInfo.framebuffer = gbufferPhase ? gbufferFramebuffer_ : activeFramebuffer_;

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
                    | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
    beginInfo.pInheritanceInfo = &inheritInfo;

    VkResult result = vkBeginCommandBuffer(cmd, &beginInfo);
    if (result != VK_SUCCESS) {
        LOG_ERROR("vkBeginCommandBuffer failed for secondary ", secondaryIndex,
                  " frame ", frame, " result=", static_cast<int>(result));
    }
    return cmd;
}

void Renderer::renderM2Blended(VkCommandBuffer cmd, VkDescriptorSet perFrameSet, bool withCharacters) {
    // The client keeps every model of the scene - doodads and units alike - in
    // one list sorted by distance, and draws the blended ones far to near. The
    // doodads are drawn here; the characters' opaque batches were drawn with
    // the characters, and their blended ones are offered to the doodads' loop,
    // each before the nearest doodad it stands behind.
    std::vector<CharacterRenderer::BlendedDraw> plan;
    if (withCharacters && characterRenderer) plan = characterRenderer->planBlended(*camera);
    size_t next = 0;
    const M2Renderer::BlendedInterleave among{
        .peek = [&](float& distSq) {
            if (next >= plan.size()) return false;
            distSq = plan[next].distSq;
            return true;
        },
        .draw = [&] {
            characterRenderer->renderBlendedInstance(cmd, perFrameSet, *camera, plan[next++].instanceId);
        }};
    m2Renderer->renderBlended(cmd, perFrameSet, &among);
    // Whatever stands in front of every doodad, or when the doodad pass drew
    // nothing at all.
    while (next < plan.size()) among.draw();
}

void Renderer::setSecondaryViewportScissor(VkCommandBuffer cmd) {
    VkViewport vp{};
    vp.width = static_cast<float>(activeRenderExtent_.width);
    vp.height = static_cast<float>(activeRenderExtent_.height);
    vp.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &vp);

    VkRect2D sc{};
    sc.extent = activeRenderExtent_;
    vkCmdSetScissor(cmd, 0, 1, &sc);
}

bool Renderer::sunShadowMapUsed() const {
    // The user's rule (2026-12-09): under the ray traced lighting the sun's
    // shadows are the traced ones alone. Drawn as well, the map's shadow lay
    // over the traced one - a dragonhawk's at Ohura in two shapes, the
    // map's and the trace's, one or both by the frame (T655). Decided per
    // frame by whether this frame is traced (rtDeferredThisFrame_, set in
    // beginFrame before the per-frame block and the shadow plan read this),
    // so switching the tracing off brings the map straight back.
    return rendering::sunMapCasters(shadowsEnabled, rtDeferredThisFrame_).used;
}

void Renderer::syncRtUnits() {
    if (!rtDeferredThisFrame_ || !characterRenderer || !camera) return;
    // Who is posed first: in view and at a liquid (rt_unit_cast::posedFirst).
    characterRenderer->setRtPoseView(camera->getViewProjectionMatrix(),
                                     [world = liquidWorld()](const glm::vec3& feet) {
                                         return liquid_query::atUnit(world, feet, kRtPoseOverLiquid).has_value();
                                     });
    characterRenderer->syncRtScene(camera->getPosition(), sunShadowMapUsed(), rtUnitFrame_);
}

bool Renderer::shadowMapReadyThisFrame() const {
    // One answer for planShadowPass and for the fog, which samples what it
    // draws: two copies of these conditions could disagree, and a fog
    // dispatched on a frame whose map was not drawn reads whatever the slot
    // was left holding - or, before the first drawn frame, an image that has
    // never left UNDEFINED.
    static const bool skipShadows = (std::getenv("WOWEE_SKIP_SHADOWS") != nullptr);
    if (skipShadows) return false;
    if (passAblation_ && passAblation_->skip(AblationPass::Shadows)) return false;
    if (!vkCtx) return false;
    if (shadowDepthImage == VK_NULL_HANDLE || shadowDepthView == VK_NULL_HANDLE) return false;
    // lightSpaceMatrix is computed at frame start, before updatePerFrameUBO.
    // A zero matrix means the character has no position yet.
    return lightSpaceMatrix != glm::mat4(0.0f) && activeShadowCascades_ >= 1;
}

// The shadow pass is recorded off the main thread.
//
// It cost the main thread some 2.5ms a frame - the doodads' cull and sort
// most of it - inside beginFrame, ahead of everything that reads the map, and
// so it could only be recorded there. It is recorded into the frame's
// prologue now (VkContext::getFramePrologue), a second command buffer that is
// submitted ahead of this one in the same batch: whatever goes into it
// executes first, whenever it is recorded, so the map is drawn and readable
// before the fog, the reflection and the scene sample it however late in the
// frame its recording finishes. A secondary executed into this buffer would
// not do: it has to be recorded before the command that executes it, and that
// command would have to sit here in beginFrame.
//
// beginFrame plans the pass (planShadowPass): it settles the layout, the
// cascades and the timestamps, which the fog recorded right after it needs.
// renderWorld hands the plan to a frame worker once the world's preparation is
// done, and the worker records it while the interface runs, beside the doodad
// worker. Without a world, or with the world drawn inline, endFrame records
// it on the main thread instead, exactly as beginFrame used to.
//
// What the worker reads is fenced the way the doodad worker's is (see
// launchShadowWorker): the getters of every renderer it draws wait for it.

void Renderer::planShadowPass() {
    shadowPlan_ = ShadowPlan();
    if (shadowDepthImage == VK_NULL_HANDLE) return;
    if (currentCmd == VK_NULL_HANDLE) return;
    // Shadows render every frame - throttling causes visible flicker on player/NPCs

    // Before the character has a position, or with the pass switched off for
    // measuring (WOWEE_SKIP_SHADOWS, the ablation), there is nothing to draw.
    if (!shadowMapReadyThisFrame()) return;
    const uint32_t frame = vkCtx->getCurrentFrame();

    // Shadows off draws nothing (see shadow_pass_work.hpp): a slot that never
    // left UNDEFINED or was rebuilt gets one empty pass, cleared and
    // transitioned, and after that the pass is skipped whole, exactly as the
    // shadow ablation skips it. Skipping only the casters once lost the
    // device, but that was the inline pass in beginFrame; since the pass is
    // planned here and recorded into the prologue, skipping it whole is what
    // the ablation has done on every frame it measures, desktop and phone.
    // Drawing the casters regardless cost a phone 3 to 13 ms a frame for a
    // map no shader read.
    // A 1x1 atlas has no room for the casters: until the rebuild a switch-on
    // asked for (setShadowsEnabled, applied before the next frame's plan) it
    // is only kept readable.
    const ShadowPassWork work = shadowPassWork(
        true, sunShadowMapUsed() && !shadowAtlasMinimal_,
        shadowDepthLayout_ == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (work == ShadowPassWork::None) return;
    const bool drawCasters = (work == ShadowPassWork::DrawCasters);

    ShadowPlan& plan = shadowPlan_;
    plan.cmd = vkCtx->getFramePrologue();
    if (plan.cmd == VK_NULL_HANDLE) return;
    plan.frame = frame;
    plan.image = shadowDepthImage;
    plan.view = shadowDepthView;
    plan.framebuffer = shadowFramebuffer;
    plan.renderPass = shadowRenderPass;
    plan.oldLayout = shadowDepthLayout_;
    plan.atlas = shadowAtlasMinimal_
        ? VkExtent2D{.width = 1, .height = 1}
        : VkExtent2D{.width = shadowAtlasWidth(shadowCascadeCount_, SHADOW_MAP_SIZE),
                     .height = shadowAtlasHeight(shadowCascadeCount_, SHADOW_MAP_SIZE)};
    // Copied, and the renderers' pointers with them: a worker reads nothing of
    // this object's that the main thread can change while it records.
    if (drawCasters) {
        plan.cascadeCount = std::min(activeShadowCascades_, kMaxShadowCascades);
        for (int c = 0; c < plan.cascadeCount; ++c) plan.cascades[c] = shadowCascades_[c];
        plan.unitTileActive = shadowUnitTileActive_ && plan.cascadeCount > 0;
        plan.unitTile = shadowUnitTile_;
        // Under the ray traced lighting the units the trace does not pose,
        // and nothing else (sunMapCasters, T655).
        const SunMapCasters casters = sunMapCasters(shadowsEnabled, rtDeferredThisFrame_);
        plan.terrain = casters.world ? terrainRenderer.get() : nullptr;
        plan.wmo = casters.world ? wmoRenderer.get() : nullptr;
        plan.m2 = casters.world ? m2Renderer.get() : nullptr;
        plan.characters = characterRenderer.get();
        if (characterRenderer) characterRenderer->setShadowUntracedOnly(casters.untracedUnitsOnly);
        plan.marks = vkCtx->gpuReserveMarks(kMaxShadowCascades + 2);
    } else {
        // The empty pass: no cascades, no casters, no marks in /perf.
        plan.cascadeCount = 0;
        plan.unitTileActive = false;
        plan.marks = VkContext::kNoGpuMark;
    }

    // How recordShadowPass begins the pass, one way or the other.
    //
    // The first pass converted to dynamic rendering, and the one with least
    // to lose by it: one attachment, no colour, no resolve, a single
    // begin/end, and pipelines nothing else shares. Its render pass declared
    // an EXTERNAL->0 dependency covering the same fragment-read to
    // depth-write hazard that barrier 1 already covers explicitly, so
    // nothing is lost by dropping the implicit half - the layout it wants is
    // the layout b1 leaves it in.
    plan.dynamicRendering = vkCtx->useDynamicRendering();
    // Said once, at warning level, because a bug report arrives with a
    // warnings-only log and "are the shadows drawn the new way" is the first
    // question this change makes anyone ask. A line here answers it without
    // a second run.
    static bool saidWhichPath = false;
    if (!saidWhichPath) {
        saidWhichPath = true;
        LOG_WARNING("Shadow pass records with ",
                    plan.dynamicRendering ? "vkCmdBeginRendering" : "a VkRenderPass",
                    ", into the frame's prologue on ",
                    parallelRecordingEnabled_ ? "a frame worker while in the world"
                                              : "the main thread");
    }

    // The layout the map is in once the prologue has run, which is before
    // anything in this frame's own buffer - the fog recorded a moment from
    // now included - reads it.
    shadowDepthLayout_ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    plan.pending = true;
}

void Renderer::launchShadowWorker() {
    if (!shadowPlan_.pending) return;
    // Which units the trace poses this frame, before the map is drawn
    // without them (T655).
    syncRtUnits();
    const ShadowPlan plan = shadowPlan_;
    shadowPlan_.pending = false;
    // What it shares, and why none of it races:
    //
    // - The doodad worker records the same model and character renderers at
    //   the same time. The model renderer's shadow state - the packed cull
    //   copy, the candidate and caster lists, the shadow instance buffer,
    //   its texture-set pool and cache - is touched by nothing but
    //   renderShadow and beginShadowFrame; the main pass writes only its own
    //   lists and each instance's cull verdict, fields the shadow pass does
    //   not read. Both only read the instance table, the models and their
    //   textures. The character renderer's two passes share the bone
    //   buffers they both copy the pose into, so renderShadow takes the same
    //   lock render() does.
    // - The main thread, through the interface, changes nothing either of
    //   them reads except through the getters, which wait (syncWorldRecording
    //   for the model and character renderers, syncShadowRecording for the
    //   terrain and the buildings). The const query accessors that do not
    //   wait read positions and bounds; the shadow pass writes none.
    // - Everything of the Renderer's own it needs is in the plan, by value.
    // - The prologue is recorded by this worker alone, from a pool of its own,
    //   and endFrame submits it only after finishRenderWorld has joined it.
    shadowFuture_ = core::ThreadPool::frameWorkers().submit([this, plan]() {
        WOWEE_PROFILE_SCOPE("worker: shadows", Worker);
        recordShadowPass(plan, true);
    });
    shadowWorkerInFlight_.store(true, std::memory_order_release);
}

void Renderer::joinShadowWorker() const {
    // The main thread only, for the reason joinM2Worker gives.
    if (std::this_thread::get_id() != mainThreadId_) return;
    if (!shadowWorkerInFlight_.load(std::memory_order_acquire)) return;
    std::optional<core::ProfileScope> joinScope;
    if (core::FrameProfiler::enabled()) {
        joinScope.emplace("join shadow worker", core::ProfileKind::Cpu);
    }
    timedWorldWait([&] {
        try { if (shadowFuture_.valid()) shadowFuture_.get(); }
        catch (const std::exception& e) { LOG_ERROR("Shadow render worker: ", e.what()); }
    });
    shadowWorkerInFlight_.store(false, std::memory_order_release);
}

void Renderer::flushShadowPass() {
    if (!shadowPlan_.pending) return;
    syncRtUnits();
    const ShadowPlan plan = shadowPlan_;
    shadowPlan_.pending = false;
    WOWEE_PROFILE_SCOPE("record shadows", Cpu);
    recordShadowPass(plan, false);
}

void Renderer::recordShadowPass(const ShadowPlan& plan, bool onWorker) {
    ZoneScopedN("Renderer::recordShadowPass");
    const VkCommandBuffer cmd = plan.cmd;
    // The stages below are filed with the thread that runs them, so the
    // profile shows them under the render workers when a worker does.
    const core::ProfileKind kind = onWorker ? core::ProfileKind::Worker : core::ProfileKind::Cpu;
    // Written into the indices beginFrame reserved, in the order they draw.
    uint32_t markIndex = 0;
    const auto mark = [&](uint32_t index, const char* label) {
        vkCtx->checkpoint(cmd, label);
        if (plan.marks != VkContext::kNoGpuMark) vkCtx->gpuMarkAt(cmd, plan.marks + index, label);
    };

    // Barrier 1: transition this frame's shadow map into writable depth layout.
    VkImageMemoryBarrier2 b1{};
    b1.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    b1.dstStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    b1.oldLayout = plan.oldLayout;
    b1.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b1.srcAccessMask = (plan.oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        ? VK_ACCESS_SHADER_READ_BIT
        : 0;
    b1.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    b1.image = plan.image;
    b1.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
    // The fog's and the volumetric light's compute passes read the map as well
    // as the fragment shaders. Those reads are the previous use of the one
    // atlas, the last frame's (both frames in flight share it, memory item
    // (4)), and a barrier orders against everything submitted before it on
    // the queue, so being in another command buffer and another submission
    // than they were changes nothing.
    VkPipelineStageFlags srcStage = (plan.oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        ? (VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT)
        : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    b1.srcStageMask = srcStage;
    VkDependencyInfo b1Dep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    b1Dep.dependencyFlags = 0;
    b1Dep.imageMemoryBarrierCount = 1;
    b1Dep.pImageMemoryBarriers = &b1;
    cmdPipelineBarrier2(cmd, b1Dep);

    if (plan.dynamicRendering) {
        VkRenderingAttachmentInfo depthAttach{};
        depthAttach.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        depthAttach.imageView = plan.view;
        depthAttach.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depthAttach.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depthAttach.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depthAttach.clearValue.depthStencil = {.depth = 1.0f, .stencil = 0};

        VkRenderingInfo renderInfo{};
        renderInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        renderInfo.renderArea = {.offset = {.x = 0, .y = 0}, .extent = plan.atlas};
        renderInfo.layerCount = 1;
        renderInfo.pDepthAttachment = &depthAttach;
        vkCmdBeginRendering(cmd, &renderInfo);
    } else {
        VkRenderPassBeginInfo rpInfo{};
        rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpInfo.renderPass = plan.renderPass;
        rpInfo.framebuffer = plan.framebuffer;
        rpInfo.renderArea = {.offset = {.x = 0, .y = 0}, .extent = plan.atlas};
        VkClearValue clear{};
        clear.depthStencil = {.depth = 1.0f, .stencil = 0};
        rpInfo.clearValueCount = 1;
        rpInfo.pClearValues = &clear;
        vkCmdBeginRenderPass(cmd, &rpInfo, VK_SUBPASS_CONTENTS_INLINE);
    }

    // Phase 7/8: render shadow casters, once per cascade into its own tile.
    //
    // What the casters keep for the frame - descriptor pools, the instance and
    // indirect buffers they write their draws into, the bones - is reset here,
    // once, and the cascades after the first append to it. Reset per call, the
    // second cascade's writes would replace what the first one's draws read
    // when the GPU gets to them.
    if (plan.terrain) plan.terrain->beginShadowFrame(plan.frame);
    if (plan.m2) plan.m2->beginShadowFrame(plan.frame);
    if (plan.wmo) plan.wmo->beginShadowFrame(plan.frame);
    if (plan.characters) plan.characters->beginShadowFrame(plan.frame);
    // Largest first: each cascade lies inside the one before it, so the M2
    // renderer culls the first one against every instance and the rest
    // against that list (M2Renderer::shadowCandidates_).
    for (int c = plan.cascadeCount - 1; c >= 0; --c) {
        const ShadowCascade& cascade = plan.cascades[c];
        VkViewport vp{.x = static_cast<float>(cascade.tile.offset.x),
                      .y = static_cast<float>(cascade.tile.offset.y),
                      .width = static_cast<float>(cascade.tile.extent.width),
                      .height = static_cast<float>(cascade.tile.extent.height),
                      .minDepth = 0.0f, .maxDepth = 1.0f};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &cascade.tile);

        const float cullRadius = cascade.halfExtent * 1.35f;
        if (plan.terrain) {
            const core::ProfileScope scope("shadow: terrain", kind);
            plan.terrain->renderShadow(cmd, cascade.lightSpace, cascade.center, cullRadius);
        }
        if (plan.wmo) {
            const core::ProfileScope scope("shadow: wmo", kind);
            plan.wmo->renderShadow(cmd, cascade.lightSpace, cascade.center, cullRadius);
        }
        if (plan.m2) {
            const core::ProfileScope scope("shadow: m2", kind);
            plan.m2->renderShadow(cmd, cascade.lightSpace, cascade.center, cullRadius);
        }
        if (plan.characters) {
            const core::ProfileScope scope("shadow: characters", kind);
            // Not the units the units' tile holds whole: their shadow is that
            // tile's, finer than any cascade's.
            const CharacterRenderer::ShadowTileFilter leaveOut{.lightSpace = plan.unitTile.lightSpace,
                                                              .halfExtent = plan.unitTile.halfExtent,
                                                              .intoTile = false};
            plan.characters->renderShadow(cmd, cascade.lightSpace, cascade.center, cullRadius,
                                          plan.unitTileActive ? &leaveOut : nullptr);
        }
        // One mark per cascade: the far one covers the most ground and is
        // usually the expensive one, which a single shadow total cannot say.
        // The first also carries the clear of the atlas.
        static constexpr const char* kCascadeLabels[kMaxShadowCascades] = {
            "shadow cascade 0 (near)", "shadow cascade 1", "shadow cascade 2 (far)"};
        mark(markIndex++, kCascadeLabels[c]);
    }
    // The units' tile: the units alone, each one that reaches into it.
    if (plan.unitTileActive && plan.characters) {
        const ShadowCascade& ut = plan.unitTile;
        VkViewport vp{.x = static_cast<float>(ut.tile.offset.x),
                      .y = static_cast<float>(ut.tile.offset.y),
                      .width = static_cast<float>(ut.tile.extent.width),
                      .height = static_cast<float>(ut.tile.extent.height),
                      .minDepth = 0.0f, .maxDepth = 1.0f};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &ut.tile);
        const core::ProfileScope scope("shadow: units' tile", kind);
        const CharacterRenderer::ShadowTileFilter into{.lightSpace = ut.lightSpace,
                                                       .halfExtent = ut.halfExtent, .intoTile = true};
        // The distance cull only roughly: which units the tile takes is the
        // filter's to say, and three half-widths is past any that can reach in.
        plan.characters->renderShadow(cmd, ut.lightSpace, ut.center, ut.halfExtent * 3.0f, &into);
        mark(markIndex++, "shadow units' tile");
    }

    if (plan.dynamicRendering) {
        vkCmdEndRendering(cmd);
    } else {
        vkCmdEndRenderPass(cmd);
    }

    // Barrier 2: DEPTH_STENCIL_ATTACHMENT_OPTIMAL → SHADER_READ_ONLY_OPTIMAL
    VkImageMemoryBarrier2 b2{};
    b2.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    b2.srcStageMask = VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    // Compute too: the volumetric fog samples it right after this pass.
    b2.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    b2.oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    b2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b2.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    b2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b2.image = plan.image;
    b2.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
    VkDependencyInfo b2Dep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    b2Dep.dependencyFlags = 0;
    b2Dep.imageMemoryBarrierCount = 1;
    b2Dep.pImageMemoryBarriers = &b2;
    cmdPipelineBarrier2(cmd, b2Dep);
    // The end of the pass, outside it: what the cascades add up to even on a
    // driver that will not split a render pass between its marks.
    mark(kMaxShadowCascades + 1, "shadows (pass end)");
}

VkImageView Renderer::getNeutralRtLightingView() const {
    return rtLighting_ ? rtLighting_->neutralView() : VK_NULL_HANDLE;
}

void Renderer::setTextureCompression(bool on) {
    textureCompression_ = on;
    if (characterRenderer) characterRenderer->setTextureCompression(on);
}

std::string Renderer::textureCompressionUnavailableReason(bool german) const {
    if (!vkCtx || vkCtx->isBlockCompressionSupported()) return {};
    return german ? "Dieses Gerät kann keine BC-Texturen lesen."
                  : "This device cannot sample BC textures.";
}

std::string Renderer::rtUnavailableReason(bool german) const {
    if (!vkCtx) return {};
    return rt_capability::settingsReason(vkCtx->rtCapability(), german);
}

void Renderer::warmUpRayTracing(const std::function<void()>& betweenChunks) {
    if (!rtLighting_ || !rtScene_) return;
    // The meshes the world's renderers have added on the way in; the GPU is
    // the loading screen's to keep busy, and waiting on it here costs the
    // player nothing they would see. Asked first whether they fit.
    rtMemoryGuard();
    rtLighting_->warmUp(betweenChunks);
}

void Renderer::setRtLightingMode(int mode) {
    if (!rtLighting_) return;
    // WOWEE_RT_LIGHTING=<0..3> holds the mode whatever the settings say, so
    // a comparison run leaves the player's own choice untouched.
    static const int modeOverride = [] {
        const char* v = std::getenv("WOWEE_RT_LIGHTING");
        return (v && *v) ? std::atoi(v) : -1;
    }();
    if (modeOverride >= 0) mode = modeOverride;
    rtRequestedMode_ = std::clamp(mode, 0, 3);
    // Off where the device cannot run it (rt_capability.hpp), whatever was
    // asked: its G-buffer pass is never made there, so the mode would trace
    // into nothing. Asked again when the anti-aliasing changes.
    int applied = rtRequestedMode_;
    const std::string reason = rtUnavailableReason();
    if (!reason.empty() && applied != 0) {
        if (reason != rtHeldOffLogged_) {
            LOG_WARNING("Ray traced lighting held off: ", reason);
            rtHeldOffLogged_ = reason;
        }
        applied = 0;
    }
    if (reason.empty()) rtHeldOffLogged_.clear();
    rtLighting_->setMode(static_cast<RtLighting::Mode>(applied));
}

void Renderer::setRtTraceScale(float scale) {
    if (!rtLighting_) return;
    static const int fullOverride = [] {
        const char* v = std::getenv("WOWEE_RT_FULLRES");
        return (v && *v) ? std::atoi(v) : -1;
    }();
    if (fullOverride >= 0) scale = fullOverride != 0 ? 1.0f : 0.5f;
    rtLighting_->setTraceScale(scale);
}

void Renderer::writeRtLightingBindings() {
    if (!rtLighting_ || !vkCtx) return;
    // RtLighting::prepare has waited for the device whenever it reports a
    // change, so neither slot's set is in use.
    for (uint32_t i = 0; i < MAX_FRAMES; i++) {
        VkDescriptorImageInfo info[3]{};
        info[0].imageView = rtLighting_->lightViewForSlot(i);
        info[1].imageView = rtLighting_->giViewForSlot(i);
        info[2].imageView = rtLighting_->pointViewForSlot(i);
        for (auto& image : info) image.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkWriteDescriptorSet writes[3]{};
        for (uint32_t b = 0; b < 3; ++b) {
            writes[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[b].dstSet = perFrameDescSets[i];
            writes[b].dstBinding = 3 + b;
            writes[b].descriptorCount = 1;
            writes[b].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[b].pImageInfo = &info[b];
        }
        vkUpdateDescriptorSets(vkCtx->getDevice(), 3, writes, 0, nullptr);
    }
}

glm::vec3 Renderer::sunTravelDirection() const {
    // Away from the sun as the sky draws it (the sun curve), so the shadows and
    // the shafts through the mist fall from where the sun is seen. The light
    // the surfaces are shaded by keeps its own direction, the light's
    // (Light.dbc), which can stand well apart from it - the shadows used to
    // follow that one, and lay across the sun the player looked at. Below the
    // horizon there is no sun to follow, and the light's direction stands in,
    // as before. Handed over between the two across the horizon
    // (shadow_sun.hpp), not switched: the shadows jumped at sunrise and sunset.
    if (lightingManager) {
        const auto& lp = lightingManager->getLightingParams();
        return shadow_sun::sunTravel(lp.directionalDir, lp.sunDir);
    }
    return glm::normalize(glm::vec3(-0.3f, -0.7f, -0.6f));
}

VkExtent2D Renderer::sceneRenderExtent() const {
    if (postProcessPipeline_ && postProcessPipeline_->getSceneFramebuffer() != VK_NULL_HANDLE) {
        return postProcessPipeline_->getSceneRenderExtent();
    }
    return vkCtx->getSwapchainExtent();
}

// What the water reads of the scene, taken with the scene finished and the
// water not yet over it, between two passes: a copy is illegal inside one.
void Renderer::captureSceneForWater() {
    if (!waterRenderer || !waterRenderer->isRefractionEnabled()) return;
    VkImage sceneColor = VK_NULL_HANDLE;
    VkImage sceneDepth = VK_NULL_HANDLE;
    VkExtent2D sceneExtent = vkCtx->getSwapchainExtent();
    bool depthIsMsaa = vkCtx->isDepthCopySourceMsaa();
    if (postProcessPipeline_ && postProcessPipeline_->getSceneFramebuffer() != VK_NULL_HANDLE) {
        sceneColor = postProcessPipeline_->getSceneColorImage();
        sceneDepth = postProcessPipeline_->getSceneDepthImage();
        sceneExtent = postProcessPipeline_->getSceneRenderExtent();
        depthIsMsaa = postProcessPipeline_->sceneDepthIsMsaa();
    } else if (currentImageIndex < vkCtx->getSwapchainImages().size()) {
        sceneColor = vkCtx->getSwapchainImages()[currentImageIndex];
        sceneDepth = vkCtx->getDepthCopySourceImage();
    }
    if (sceneColor == VK_NULL_HANDLE) return;
    waterRenderer->captureSceneHistory(currentCmd, sceneColor, sceneDepth, sceneExtent, depthIsMsaa,
                                       vkCtx->getCurrentFrame());
    vkCtx->gpuMark(currentCmd, "water refraction copy");
}

// The multisampled scene, closed under the water and carried on: drawn into a
// post-processing target, the water had no pass of its own to go to, and took
// its copy from the finished frame instead, the frame before last with the water
// in it, so what moved or turned was read from where it had been. Here the pass
// ends, which resolves the scene as it stands; the copy is taken; and the next
// pass loads the samples and goes on, so the water and all that follows it are
// drawn as they were, multisampled and in the same order.
void Renderer::cutSceneForWater() {
    if (!sceneCutPending_ || currentCmd == VK_NULL_HANDLE) return;
    sceneCutPending_ = false;
    vkCmdEndRenderPass(currentCmd);
    vkCtx->gpuMark(currentCmd, "scene pass under the water");
    captureSceneForWater();

    VkRenderPassBeginInfo rp{};
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp.renderPass = vkCtx->getSceneCutCloseRenderPass();
    rp.framebuffer = activeFramebuffer_;
    rp.renderArea.extent = activeRenderExtent_;
    vkCmdBeginRenderPass(currentCmd, &rp,
                         parallelRecordingEnabled_ ? VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS
                                                   : VK_SUBPASS_CONTENTS_INLINE);
    if (!parallelRecordingEnabled_) {
        VkViewport viewport{};
        viewport.width = static_cast<float>(activeRenderExtent_.width);
        viewport.height = static_cast<float>(activeRenderExtent_.height);
        viewport.maxDepth = 1.0f;
        vkCmdSetViewport(currentCmd, 0, 1, &viewport);
        VkRect2D scissor{};
        scissor.extent = activeRenderExtent_;
        vkCmdSetScissor(currentCmd, 0, 1, &scissor);
    }
}

void Renderer::leaveGbufferPhase() {
    if (!gbufferPhaseOpen_ || currentCmd == VK_NULL_HANDLE) return;
    gbufferPhaseOpen_ = false;
    vkCmdEndRenderPass(currentCmd);
    vkCtx->gpuMark(currentCmd, "g-buffer pass end");

    // The trace and the apply pass, from what the opaque phase drew.
    if (worldDrawnThisFrame_) recordRtLighting();

    // The scene pass again, loading what is there, for the blended phase;
    // under MSAA it resolves at its end as the scene pass would have.
    VkRenderPassBeginInfo rp{};
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp.renderPass = sceneCutPending_ ? vkCtx->getSceneCutResumeRenderPass() : vkCtx->getSceneResumeRenderPass();
    rp.framebuffer = activeFramebuffer_;
    rp.renderArea.extent = activeRenderExtent_;
    vkCmdBeginRenderPass(currentCmd, &rp,
                         parallelRecordingEnabled_ ? VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS
                                                   : VK_SUBPASS_CONTENTS_INLINE);
    if (!parallelRecordingEnabled_) {
        VkViewport viewport{};
        viewport.width = static_cast<float>(activeRenderExtent_.width);
        viewport.height = static_cast<float>(activeRenderExtent_.height);
        viewport.maxDepth = 1.0f;
        vkCmdSetViewport(currentCmd, 0, 1, &viewport);
        VkRect2D scissor{};
        scissor.extent = activeRenderExtent_;
        vkCmdSetScissor(currentCmd, 0, 1, &scissor);
    }
}

void Renderer::setRtPulseStrengths(int glowPulsePercent, int fireFlickerPercent, int modelFlickerPercent,
                                   int glowAnimationPercent) {
    const auto f = [](int percent) { return static_cast<float>(std::clamp(percent, 0, 300)) / 100.0f; };
    if (m2Renderer) {
        m2Renderer->setRtPulseStrengths(f(glowPulsePercent), f(fireFlickerPercent), f(modelFlickerPercent),
                                        f(glowAnimationPercent));
    }
    if (characterRenderer) {
        characterRenderer->setRtGlowPulseStrength(f(glowPulsePercent));
        characterRenderer->setRtModelFlickerStrength(f(modelFlickerPercent));
    }
}

void Renderer::setRtParticleLights(int n) {
    if (m2Renderer) m2Renderer->setParticleLightsPerEmitter(n);
}

void Renderer::setInteractiveWater(bool on) {
    if (waterRenderer) waterRenderer->setInteractiveWater(on);
}

namespace {
// The lamps the ray traced lighting chose this frame, for the volumetric
// light to take instead of gathering them again; main thread only, valid
// from recordRtLighting to recordVolumetricLight of the same frame.
std::vector<rt_lights::PointLight>& volumetricLampsFromRt() {
    static std::vector<rt_lights::PointLight> lamps;
    return lamps;
}
bool& volumetricLampsFromRtValid() {
    static bool valid = false;
    return valid;
}
}  // namespace

void Renderer::recordRtLighting() {
    if (!rtLighting_ || !rtLighting_->active() || !camera) return;
    RtLighting::FrameInputs in{};
    in.viewProj = camera->getProjectionMatrix() * camera->getViewMatrix();
    in.cameraPos = camera->getPosition();
    // Toward the sun the sky draws, as the shadow map and the mist's shafts
    // have it (sunTravelDirection), not the light's direction (Light.dbc):
    // that one stands the same way round but a good deal higher - in the
    // evening some twenty degrees up over a sun at six - so the buildings'
    // traced shadows came out a third of the length the low sun on screen
    // makes them, and the ground they should have covered lay in the sun.
    // Units near the camera take the map's shadow (rt_trace.comp), which
    // now falls the same way as the traced one beside it. Below the horizon
    // the light's direction, as before: the moon's light. Held at least as
    // high as the map holds it (computeLightSpaceMatrix), so the two agree
    // where both are drawn and a sun on the horizon does not lay every
    // pebble's shadow across the whole field. Across the horizon the one
    // hands over to the other (shadow_sun.hpp) rather than switching:
    // the shadows jumped at sunrise and sunset.
    in.sunDir = -glm::vec3(currentFrameData.lightDir);
    if (lightingManager) {
        in.sunDir = shadow_sun::towardSun(in.sunDir, lightingManager->getLightingParams().sunDir,
                                             kShadowSunMinHeight);
    }
    in.sunColor = glm::vec3(currentFrameData.lightColor);
    // The open sky the probes are lit by and measured against: the zone's
    // ambient without a lightning flash. The probes ease over frames and the
    // reference does not, so with the flash in both the ratio between them
    // dipped through every strike and rose after it; the flat ambient the
    // surfaces take carries the flash through the ratio unchanged.
    in.skyColor = glm::max(glm::vec3(currentFrameData.ambientColor) - lightningAmbientFrame_, glm::vec3(0.0f));
    in.sunUp = in.sunDir.z > -0.05f;
    // The shadow map's reach, short of where its last cascade fades out:
    // within it the units' sun shadows are the map's (rt_trace.comp).
    if (currentFrameData.shadowParams.x > 0.5f && activeShadowCascades_ > 0 &&
        currentFrameData.cascadeInfo.x > 0.5f) {
        in.unitMapCenter = shadowCascades_[activeShadowCascades_ - 1].center;
        in.unitMapRadius = shadowCascades_[activeShadowCascades_ - 1].halfExtent * 0.8f;
    }
    {
        WOWEE_PROFILE_SCOPE("rt: sync scene", Cpu);
        if (wmoRenderer) wmoRenderer->syncRtScene();
        if (m2Renderer) m2Renderer->syncRtScene();
    }
    {
        WOWEE_PROFILE_SCOPE("rt: sync characters", Cpu);
        if (characterRenderer) {
            if (camera) {
                characterRenderer->setRtPoseView(camera->getViewProjectionMatrix(),
                                                 [world = liquidWorld()](const glm::vec3& feet) {
                                                     return liquid_query::atUnit(world, feet, kRtPoseOverLiquid).has_value();
                                                 });
            }
            characterRenderer->syncRtScene(in.cameraPos, sunShadowMapUsed(), rtUnitFrame_);
        }
    }
    // The Debug Graphics strengths and view, as the per-frame block carries
    // them to the forward shaders (updatePerFrameUBO), for the apply pass.
    in.shadowStrength = currentFrameData.rtTune.x;
    in.pointLights = currentFrameData.rtTune.y;
    in.bakedLampShadow = currentFrameData.rtTune.z;
    in.sunShadow = currentFrameData.lightTune.y;
    in.pointShadow = currentFrameData.lightTune.z;
    in.interiorBase = currentFrameData.rtTune2.y;
    in.interiorFullAt = currentFrameData.rtTune2.z;
    in.maxLight = currentFrameData.rtTune2.w;
    in.lampWrap = lampWrap(rtSoftLamps_);
    in.realisticFalloff = rtRealisticFalloff_;
    in.pointSelfShadow = rtPointSelfShadow_;
    in.unitSelfShadow = rtUnitSelfShadow_;
    // What the direct light's share of a sunlit colour is told by (rt_apply).
    in.ambientColor = glm::vec3(currentFrameData.ambientColor);
    in.minBrightness = rtMinBrightnessFactor(rtMinBrightnessPercent_);
    // By the drawn sun's own height: at night in.sunDir is the light's
    // direction, which stands above the horizon with no sun in it.
    if (rtRoomSun_ && lightingManager) {
        const float height = glm::normalize(lightingManager->getLightingParams().sunDir).z;
        in.roomSun = glm::smoothstep(0.0f, 0.08f, height);
    }
    {
        const NormalBlendCosines blend = normalBlendCosines(rtNormalKeepDeg_, rtNormalFaceDeg_);
        in.normalBlendNear = blend.nearCos;
        in.normalBlendFar = blend.farCos;
    }
    in.rays = rtRays_;
    in.splitAt = rtSplitView_ ? 0.5f : 0.0f;
    in.occlusion = currentFrameData.lightTune.w;
    in.debugView = static_cast<int>(currentFrameData.giParams.y + 0.5f);
    {
        // The frame's point lights: what carries one near the camera, cut to
        // what reaches into the view and to the most the pass traces.
        WOWEE_PROFILE_SCOPE("rt: point lights", Cpu);
        // The Ray Tracing page's light distance: a share of the view
        // distance, 100 % the whole of it (U18).
        const float kLightRange = rtLightReach(rtLightReachPercent_, farClip_);
        // Main thread only; kept to keep its capacity.
        static std::vector<rt_lights::PointLight> lightScratch;
        lightScratch.clear();
        // None of it depends on the hour.
        // With the doodads' notes for the MCP server's rt_lights (why a
        // source gives fewer lights), this collection's only.
        if (m2Renderer) m2Renderer->setRtSourceNotes(true);
        if (m2Renderer) m2Renderer->collectRtLights(in.cameraPos, kLightRange, lightScratch);
        if (m2Renderer) m2Renderer->setRtSourceNotes(false);
        if (wmoRenderer) wmoRenderer->collectRtLights(in.cameraPos, kLightRange, lightScratch);
        if (characterRenderer) characterRenderer->collectRtLights(in.cameraPos, kLightRange, lightScratch);
        // Lava (rt_lights::liquidGlowPatches).
        if (waterRenderer) waterRenderer->collectRtLights(in.cameraPos, kLightRange, lightScratch);
        // What keepOneLightPerPlace folds together, per source (rt_lights).
        // Their groups kept, counted when the MCP server asks (finishRtLightDiag) -
        // collected only while one runs, as there is no one to ask otherwise.
        const bool rtDiagOn = mcp::gate::serverRunning;
        if (rtDiagOn) {
            rtLightGroupsBefore_.clear();
            for (const rt_lights::PointLight& l : lightScratch)
                if (l.group != 0) rtLightGroupsBefore_.push_back(l.group);
        }
        rt_lights::keepOneLightPerPlace(lightScratch);
        if (rtDiagOn) {
            rtLightGroupsAfter_.clear();
            for (const rt_lights::PointLight& l : lightScratch)
                if (l.group != 0) rtLightGroupsAfter_.push_back(l.group);
        }
        // The Debug Graphics settings' strength and reach per kind of light.
        for (rt_lights::PointLight& l : lightScratch) {
            // A light fades out by where it stands over the last 15 % of the
            // distance, to none at it (selectLights then drops it as too faint).
            l.color *= rtLightReachShare(glm::length(l.position - in.cameraPos), kLightRange);
            const size_t k = std::min(static_cast<size_t>(l.source), rt_lights::kSourceCount - 1);
            l.color *= std::max(lightingTune_.sourceIntensity[k], 0.0f);
            const float reach = std::max(lightingTune_.sourceReach[k], 0.0f);
            l.attenuationStart *= reach;
            l.attenuationEnd *= reach;
        }
        Frustum frustum;
        frustum.extractFromMatrix(in.viewProj);
        // The lights near the camera before the budget, for the MCP
        // server's rt_lights (U24); matched with what is kept below.
        constexpr float kLightDiagRadius = 120.0f;
        ++rtLightDiag_.frame;
        rtLightDiag_.eye = in.cameraPos;
        rtLightDiag_.range = kLightRange;
        rtLightDiag_.radius = kLightDiagRadius;
        rtLightDiag_.gathered = lightScratch.size();
        rtLightDiag_.limit = rt_lights::lightLimit(lightingTune_.lightCountLimit);
        const auto inView = [&](const glm::vec3& p, float r) { return frustum.intersectsSphere(p, r); };
        if (rtDiagOn) {
            rtLightDiag_.lights.clear();
            for (const rt_lights::PointLight& l : lightScratch) {
                if (glm::length(l.position - in.cameraPos) > kLightDiagRadius) continue;
                rtLightDiag_.lights.push_back(
                    {.position = l.position,
                     .color = l.color,
                     .attenuationStart = l.attenuationStart,
                     .attenuationEnd = l.attenuationEnd,
                     .flameShare = l.flameShare,
                     .cardPulse = l.cardPulse,
                     .group = l.group,
                     .source = static_cast<uint8_t>(l.source),
                     .drop = static_cast<uint8_t>(rt_lights::lightDropBeforeBudget(l, in.cameraPos, kLightRange, inView))});
            }
        }
        rt_lights::selectLights(lightScratch, in.cameraPos, kLightRange,
                                rt_lights::lightLimit(lightingTune_.lightCountLimit), inView);
        rtLightDiag_.kept = lightScratch.size();
        // What the budget kept, for the ranks of the listed lights - worked
        // out when the MCP server asks (rtLightDiag), not every frame (T697),
        // and collected only while one runs.
        if (rtDiagOn) {
            rtLightDiagKept_.clear();
            for (const rt_lights::PointLight& l : lightScratch) rtLightDiagKept_.emplace_back(l.position, l.group);
        }
        rtLightDiagRanked_ = false;
        // A building's light shades the baked colours of its own storey only
        // (rt_light_storey.hpp): found once per place, a quarter yard apart,
        // and again when a building is added or removed over it. Only there:
        // forgetting every light at any instance added or removed anywhere (a
        // transport coming back into range across the map) searched all the
        // lights in view again in one frame - 1.3-1.5 s with Dalaran's city in
        // view (T647). WOWEE_RT_LIGHT_STOREY=0: every storey, as before, to
        // compare.
        static const bool storeys = core::envFlagEnabled("WOWEE_RT_LIGHT_STOREY", true);
        if (wmoRenderer && storeys) {
            struct StoreyEntry {
                glm::vec3 position;
                std::optional<rt_light_storey::Storey> storey;
            };
            static std::unordered_map<uint64_t, StoreyEntry> storeyCache;
            static uint64_t storeyGeneration = ~uint64_t{0};
            static std::vector<std::pair<glm::vec3, glm::vec3>> storeyChanges;
            if (storeyCache.size() > 8192) storeyCache.clear();
            if (storeyGeneration != wmoRenderer->instanceGeneration()) {
                storeyGeneration = wmoRenderer->instanceGeneration();
                wmoRenderer->takeStoreyChangedBounds(storeyChanges);
                // lightStorey asks only the buildings whose box holds the
                // light; a yard of slack for the box's own rounding.
                for (auto it = storeyCache.begin(); it != storeyCache.end();) {
                    if (rt_light_storey::inAnyBox(it->second.position, storeyChanges, 1.0f)) {
                        it = storeyCache.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            for (rt_lights::PointLight& l : lightScratch) {
                if (!l.baked) continue;
                const glm::ivec3 q = glm::ivec3(glm::round(l.position * 4.0f));
                const uint64_t key = (uint64_t(uint32_t(q.x) & 0x1FFFFFu) << 42) |
                                     (uint64_t(uint32_t(q.y) & 0x1FFFFFu) << 21) | uint64_t(uint32_t(q.z) & 0x1FFFFFu);
                auto it = storeyCache.find(key);
                if (it == storeyCache.end()) {
                    it = storeyCache.emplace(key, StoreyEntry{l.position, wmoRenderer->lightStorey(l.position)}).first;
                }
                if (!it->second.storey) continue;
                l.hasStorey = true;
                l.storeyFloor = it->second.storey->floorZ;
                l.storeyCeiling = it->second.storey->ceilingZ;
            }
        }
        rtLighting_->setPointLights(lightScratch);
        // The volumetric light's lamps are these same ones this frame
        // (recordVolumetricLight), rather than gathered a second time.
        if (volumetricLightQuality_ > 0) {
            volumetricLampsFromRt() = lightScratch;
            volumetricLampsFromRtValid() = true;
        }
        if (waterRenderer) {
            waterRenderer->setWaterLamps(lightScratch, in.cameraPos);
            waterRenderer->setRoomLamps(lightScratch, in.cameraPos, in.lampWrap, in.realisticFalloff);
        }
        if (characterRenderer) {
            characterRenderer->setRtSeeThroughLights(
                lightScratch, in.cameraPos, in.lampWrap, in.realisticFalloff,
                [this](const glm::vec3& from, const glm::vec3& to) {
                    const glm::vec3 way = to - from;
                    const float d = glm::length(way);
                    const float reach = d - rt_see_through::kStandoff;
                    if (!wmoRenderer || reach <= 0.0f) return true;
                    return wmoRenderer->raycastBoundingBoxes(from, way / d, reach) >= reach;
                });
        }
        // The view of the lights' kinds: where the traced lights are and
        // what gave each, for the interface's dots and legend. The ones the
        // pass holds, in the order it takes them.
        rtLightKindView_ = in.debugView == rt_light_kinds::kDebugView;
        rtLightMarkers_.clear();
        if (rtLightKindView_) {
            const size_t n = std::min(lightScratch.size(), static_cast<size_t>(RtLighting::kMaxPointLights));
            for (size_t i = 0; i < n; ++i) {
                rtLightMarkers_.push_back({lightScratch[i].position, static_cast<uint8_t>(lightScratch[i].source)});
            }
        }
        // WOWEE_RT_LIGHT_DIAG=1: every five seconds, the lights kept by kind
        // and the nearest of them, and the doodads near the camera with what
        // each gives of light - to tell a fire that has none from one too
        // weak to see.
        static const bool lightDiag = core::envFlagEnabled("WOWEE_RT_LIGHT_DIAG", false);
        static auto lastLightDiag = std::chrono::steady_clock::now();
        if (lightDiag && std::chrono::steady_clock::now() - lastLightDiag > std::chrono::seconds(5)) {
            lastLightDiag = std::chrono::steady_clock::now();
            size_t bySource[rt_lights::kSourceCount] = {};
            for (const auto& l : lightScratch) ++bySource[std::min(size_t(l.source), rt_lights::kSourceCount - 1)];
            LOG_WARNING("RT lights: ", lightScratch.size(), " kept; model ", bySource[0], ", fire ", bySource[1],
                     ", lamp ", bySource[2], ", building ", bySource[3], ", unit ", bySource[4], ", emissive ",
                     bySource[5], ", particle ", bySource[6]);
            for (const auto& l : lightScratch) {
                const float dist = glm::length(l.position - in.cameraPos);
                if (dist > 25.0f) continue;
                LOG_WARNING("RT light: source ", int(l.source), " at ", dist, " yd (", l.position.x, ", ", l.position.y,
                         ", ", l.position.z, ") colour (", l.color.r, ", ", l.color.g, ", ", l.color.b, ") reach ",
                         l.attenuationStart, "-", l.attenuationEnd, l.baked ? " baked" : "");
            }
            if (m2Renderer) m2Renderer->logRtLightDiag(in.cameraPos, 20.0f);
        }
    }
    {
        WOWEE_PROFILE_SCOPE("rt: record", Cpu);
        RtLighting::SceneTarget target;
        target.depthImage = rtSceneDepth_;
        target.colourView = rtSceneColour_;
        target.extent = activeRenderExtent_;
        rtLighting_->record(currentCmd, target, in);
    }
    // What the scene holds, every ten seconds while the lighting is on: to
    // read beside the frame profile when judging its cost.
    static auto lastStats = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - lastStats > std::chrono::seconds(10)) {
        lastStats = now;
        const RtScene::Stats st = rtScene_->stats();
        const CharacterRenderer::RtStats cs =
            characterRenderer ? characterRenderer->rtStats() : CharacterRenderer::RtStats{};
        LOG_INFO("RT: ", st.instances, " static and ", st.dynamicInstances, " dynamic instances, ",
                 st.meshes, " meshes, ", st.triangles, " triangles, ", st.gpuBytes / (1024 * 1024),
                 " MB; characters ", cs.characters, " (", cs.posed, " posed, ", cs.instances,
                 " instances, ", cs.shapes, " shapes); ", rtLighting_->pointLightCount(), " point lights; ",
                 m2Renderer ? m2Renderer->rtAnimatedPieces() : 0u, " pieces of animated doodads");
    }
    vkCtx->gpuMark(currentCmd, "rt_lighting");
}

void Renderer::finishRtLightDiag() const {
    if (rtLightDiagRanked_) return;
    rtLightDiagRanked_ = true;
    {
        // What keepOneLightPerPlace folded together, per source.
        std::unordered_map<uint32_t, uint16_t> perSource;
        for (const uint32_t group : rtLightGroupsBefore_) ++perSource[group];
        for (const uint32_t group : rtLightGroupsAfter_) --perSource[group];
        rtLightDiag_.placeJoined.clear();
        for (const auto& [group, joined] : perSource)
            if (joined != 0) rtLightDiag_.placeJoined[group] = joined;
    }
    const glm::vec3 eye = rtLightDiag_.eye;
    // selectLights merges a source's lights only where there are more
    // than the limit; within it a light not kept was dropped (too faint,
    // out of the view), not merged - V591 saw a cauldron's lights called
    // merged at a limit of 2048.
    // Looked up rather than searched: every light near the camera against
    // every light kept was 2.7 ms a frame in Dalaran (T695). The same
    // answer - the first kept light at its place of its source, else
    // (merging) the first kept light of its source.
    const bool merging = rtLightDiag_.gathered > rtLightDiag_.limit;
    {
        const auto placeKey = [](const glm::vec3& p, uint32_t group) {
            // +0.0f folds -0 into 0, which == takes for the same place.
            const auto bits = [](float f) {
                f += 0.0f;
                uint32_t u = 0;
                std::memcpy(&u, &f, sizeof(u));
                return u;
            };
            uint64_t h = bits(p.x);
            h = h * 0x9E3779B97F4A7C15ull ^ bits(p.y);
            h = h * 0x9E3779B97F4A7C15ull ^ bits(p.z);
            return h * 0x9E3779B97F4A7C15ull ^ group;
        };
        static std::unordered_multimap<uint64_t, uint32_t> firstAtPlace;
        static std::unordered_map<uint32_t, uint32_t> firstOfGroup;
        firstAtPlace.clear();
        firstOfGroup.clear();
        for (uint32_t k = 0; k < rtLightDiagKept_.size(); ++k) {
            const auto& [position, group] = rtLightDiagKept_[k];
            firstAtPlace.emplace(placeKey(position, group), k);
            firstOfGroup.emplace(group, k);  // keeps the first
        }
        for (RtLightDiagEntry& e : rtLightDiag_.lights) {
            int exact = -1;
            const auto [from, to] = firstAtPlace.equal_range(placeKey(e.position, e.group));
            for (auto it = from; it != to; ++it) {
                const auto& [position, group] = rtLightDiagKept_[it->second];
                if (position == e.position && group == e.group &&
                    (exact < 0 || it->second < static_cast<uint32_t>(exact))) {
                    exact = static_cast<int>(it->second);
                }
            }
            if (exact >= 0) {
                e.rank = exact;
                e.merged = false;
            } else if (merging && e.group != 0 && e.rank < 0) {
                if (const auto g = firstOfGroup.find(e.group); g != firstOfGroup.end()) {
                    e.rank = static_cast<int>(g->second);
                    e.merged = true;
                }
            }
        }
    }
    std::sort(rtLightDiag_.lights.begin(), rtLightDiag_.lights.end(),
              [&](const RtLightDiagEntry& a, const RtLightDiagEntry& b) {
                  return glm::length(a.position - eye) < glm::length(b.position - eye);
              });
}

VkImageView Renderer::getNeutralFogVolumeView() const {
    return volumetricFog_ ? volumetricFog_->getNeutralView() : VK_NULL_HANDLE;
}

void Renderer::setVolumetricFogQuality(int quality) {
    if (!volumetricFog_) return;
    volumetricFog_->setQuality(static_cast<VolumetricFog::Quality>(std::clamp(quality, 0, 3)));
}

void Renderer::writeFogVolumeBindings() {
    if (!volumetricFog_ || !vkCtx) return;
    // applyPendingQuality has already waited for the device, so neither
    // slot's set is in use by a frame still in flight.
    for (uint32_t i = 0; i < MAX_FRAMES; i++) {
        VkDescriptorImageInfo fogImgInfo{};
        fogImgInfo.imageView = volumetricFog_->getVolumeView(i);
        fogImgInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = perFrameDescSets[i];
        write.dstBinding = 2;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo = &fogImgInfo;
        vkUpdateDescriptorSets(vkCtx->getDevice(), 1, &write, 0, nullptr);
    }
}

uint32_t Renderer::maxShadowMapSize(int cascades) const {
    cascades = std::clamp(cascades, 1, kMaxShadowCascades);
    // The tile is held to 16384 alone and to 8192 with company: past that the
    // atlas is more memory than a player choosing "sharper" expects to pay.
    uint32_t side = cascades > 1 ? kMaxCascadeTileSize : kMaxShadowMapSize;
    if (vkCtx) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(vkCtx->getPhysicalDevice(), &props);
        // The atlas has to be made, drawn into as a framebuffer and covered by
        // the viewport; the spec only promises 4096 for each. It is two tiles
        // across with two or more cascades, and two down with three.
        const VkPhysicalDeviceLimits& lim = props.limits;
        const uint32_t across = std::min({lim.maxImageDimension2D, lim.maxFramebufferWidth,
                                          lim.maxViewportDimensions[0]});
        const uint32_t down = std::min({lim.maxImageDimension2D, lim.maxFramebufferHeight,
                                        lim.maxViewportDimensions[1]});
        side = std::min({side, across / (cascades > 1 ? 2u : 1u), down / (cascades > 2 ? 2u : 1u)});
    }
    // A power of two, as every size the map is built at is.
    uint32_t pow2 = 512;
    while (pow2 * 2 <= side) pow2 *= 2;
    return pow2;
}

void Renderer::setShadowResolutionScale(int step) {
    shadowResolutionStep_ = std::clamp(step, 0, 3);
    requestShadowAtlas();
}

bool Renderer::startPassAblation() {
    if (passAblation_ && passAblation_->running()) return false;
    passAblation_ = std::make_unique<PassAblation>();
    passAblationReported_ = false;
    lastFrameStart_ = {};
    LOG_WARNING("Pass ablation started - ", PassAblation::phaseCount(), " phases over about ",
                static_cast<int>(passAblation_->expectedRunMs() / 1000.0),
                "s. Stand still outdoors and do not move the camera.");
    return true;
}

void Renderer::setLowCostShading(bool on) {
#ifdef WOWEE_MOBILE
    // A phone's GPU spends its frame in the terrain's fragment shader even on
    // Low; nothing turns the cheap paths off there.
    on = true;
#endif
    if (on != lowCostShading_) LOG_INFO("Low-cost shading ", on ? "on" : "off");
    lowCostShading_ = on;
}

namespace {
double secondsNow() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
uint64_t envMiB(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? std::strtoull(v, nullptr, 10) * rt_memory::kMiB : 0;
}
}  // namespace

void Renderer::noteSystemLowMemory() { systemLowAt_ = secondsNow(); }

bool Renderer::rtTracingActive() const { return rtScene_ && rtScene_->isActive(); }

rt_memory::Snapshot Renderer::memorySnapshot() const {
    rt_memory::Snapshot s;
    if (vkCtx && vkCtx->getAllocator()) {
        const VkPhysicalDeviceMemoryProperties* props = nullptr;
        vmaGetMemoryProperties(vkCtx->getAllocator(), &props);
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
        vmaGetHeapBudgets(vkCtx->getAllocator(), budgets);
        // The driver's own budgets, before VMA turns a 0 into 80 % of the
        // heap: a heap given none is left out of the sums (addDeviceHeap).
        VkPhysicalDeviceMemoryBudgetPropertiesEXT raw{};
        raw.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
        const bool haveRaw = vkCtx->memoryBudgetSupported();
        if (haveRaw) {
            VkPhysicalDeviceMemoryProperties2 props2{};
            props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
            props2.pNext = &raw;
            vkGetPhysicalDeviceMemoryProperties2(vkCtx->getPhysicalDevice(), &props2);
        }
        uint64_t largestLocal = 0;
        for (uint32_t h = 0; props && h < props->memoryHeapCount; ++h) {
            if (props->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                largestLocal = std::max<uint64_t>(largestLocal, props->memoryHeaps[h].size);
        }
        bool largestTaken = false;
        for (uint32_t h = 0; props && h < props->memoryHeapCount; ++h) {
            if (!(props->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
            rt_memory::DeviceHeap heap;
            heap.size = props->memoryHeaps[h].size;
            heap.largest = !largestTaken && heap.size == largestLocal;
            largestTaken = largestTaken || heap.largest;
            heap.budget = budgets[h].budget;
            heap.usage = budgets[h].usage;
            heap.driverKnown = haveRaw;
            heap.driverBudget = raw.heapBudget[h];
            heap.driverUsage = raw.heapUsage[h];
            rt_memory::addDeviceHeap(s, heap);
        }
        VkPhysicalDeviceProperties pdp{};
        vkGetPhysicalDeviceProperties(vkCtx->getPhysicalDevice(), &pdp);
        s.unified = pdp.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ||
                    pdp.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    }
    const auto& mon = core::MemoryMonitor::getInstance();
    s.ramTotal = mon.getTotalRAM();
    s.ramAvailable = mon.getAvailableRAM();
#ifdef WOWEE_IOS
    // os_proc_available_memory: the app's own headroom (MemoryMonitor).
    s.ramIsAppHeadroom = true;
#endif
    s.systemLow = secondsNow() - systemLowAt_ < 30.0;
    static const uint64_t fakeGpuFree = envMiB("WOWEE_FAKE_GPU_FREE_MB");
    static const uint64_t fakeAvail = envMiB("WOWEE_FAKE_AVAIL_MB");
    static const bool fakeUnified = std::getenv("WOWEE_FAKE_UNIFIED") != nullptr;
    if (fakeGpuFree > 0) s.gpuBudget = s.gpuUsage + fakeGpuFree;
    if (fakeAvail > 0) s.ramAvailable = fakeAvail;
    if (fakeUnified) s.unified = true;
    return s;
}

uint64_t Renderer::rtHeldBytes() const {
    std::vector<MemoryEntry> owners;
    if (rtScene_) rtScene_->memoryReport(owners);
    if (rtLighting_) rtLighting_->memoryReport(owners);
    uint64_t n = 0;
    for (const auto& e : owners) n += e.gpuBytes + e.cpuBytes;
    return n;
}

void Renderer::refuseRt(const rt_memory::Refusal& r) {
    LOG_WARNING("Ray tracing ", r.switchedOff ? "switched off" : "offered to be switched off",
                " for want of memory: ", rt_memory::message(r, false));
    if (r.switchedOff) setRtLightingMode(0);
    rtRefusal_ = r;
}

void Renderer::rtMemoryGuard() {
    if (!rtLighting_ || !rtScene_) return;
    using namespace rt_memory;
    // An allocation that failed for want of memory: whatever it was for, the
    // tracing is what gives most back.
    const AllocationFailure failure = lastAllocationFailure();
    if (failure.serial != allocFailureSeen_) {
        allocFailureSeen_ = failure.serial;
        if (rtLighting_->mode() != RtLighting::Mode::Off) {
            Refusal r;
            r.reason = failure.result == VK_ERROR_OUT_OF_HOST_MEMORY ? Reason::OutOfHostMemory
                                                                     : Reason::OutOfDeviceMemory;
            r.needed = failure.bytes;
            refuseRt(r);
            return;
        }
    }
    if (rtLighting_->mode() == RtLighting::Mode::Off) return;
    if (!rtScene_->isActive()) {
        // About to be switched on: whether it fits.
        const VkExtent2D ext = sceneRenderExtent();
        const Need need = estimate(rtScene_->stats().triangles, ext.width, ext.height,
                                   static_cast<uint32_t>(vkCtx->getMsaaSamples()), rtLighting_->traceScale(),
                                   rtLighting_->mode() == RtLighting::Mode::Full,
                                   rtScene_->backend() == RtScene::Backend::Hardware);
        const Verdict v = judgeEnable(memorySnapshot(), need);
        if (v.what != Short::None) {
            Refusal r;
            r.reason = v.what == Short::Gpu ? Reason::GpuBudget : Reason::RamShort;
            r.needed = v.needed;
            r.available = v.available;
            r.reserve = v.reserve;
            refuseRt(r);
        }
        return;
    }
    // Running: the system's RAM, every two seconds.
    const double now = secondsNow();
    if (now - rtLastRamCheck_ < 2.0) return;
    rtLastRamCheck_ = now;
    const Snapshot s = memorySnapshot();
    if (ramCritical(s) && now >= rtOfferAgainAt_) {
        rtOfferAgainAt_ = now + 300.0;  // asked once in five minutes
        Refusal r;
        r.reason = Reason::RamCritical;
        r.needed = rtHeldBytes();
        r.available = s.ramAvailable;
        r.switchedOff = false;
        refuseRt(r);
    }
}

std::vector<MemoryEntry> Renderer::memoryOfWorld(const std::vector<MemoryEntry>& extra) const {
    // Everything that is not the ray tracing's, by owner.
    std::vector<MemoryEntry> world;
    char buf[256];
    auto mb = [](uint64_t b) { return double(b) / (1024.0 * 1024.0); };
    // Each timed (core/slow_step.hpp): a map change's report stood 5-6 s
    // behind a frozen loading screen (T458); logMemory names the slow owner.
    if (terrainRenderer) { WOWEE_STEP_TIMER("memory: terrain renderer"); terrainRenderer->memoryReport(world); }
    if (terrainManager) { WOWEE_STEP_TIMER("memory: terrain manager"); terrainManager->memoryReport(world); }
    if (m2Renderer) { WOWEE_STEP_TIMER("memory: M2 renderer"); m2Renderer->memoryReport(world); }
    if (wmoRenderer) { WOWEE_STEP_TIMER("memory: WMO renderer"); wmoRenderer->memoryReport(world); }
    if (characterRenderer) { WOWEE_STEP_TIMER("memory: character renderer"); characterRenderer->memoryReport(world); }
    if (cachedAssetManager) {
        WOWEE_STEP_TIMER("memory: asset cache");
        const auto cs = cachedAssetManager->cacheStats();
        std::snprintf(buf, sizeof(buf), "File cache (%zu files, budget %.0f MB, %zu hits / %zu reads)", cs.fileCount,
                      mb(cs.fileBudget), cs.fileHits, cs.fileHits + cs.fileMisses);
        world.push_back({buf, 0, cs.fileBytes});
        std::snprintf(buf, sizeof(buf), "DBC tables (%zu)", cs.dbcCount);
        world.push_back({buf, 0, cs.dbcBytes});
    }
    if (vkCtx) {
        WOWEE_STEP_TIMER("memory: upload staging");
        const auto us = vkCtx->uploadStats();
        std::snprintf(buf, sizeof(buf), "Upload staging (%zu buffers, %zu batches in flight, %zu deferred frees)",
                      us.stagingBuffers, us.batchesInFlight, us.deferredCleanups);
        world.push_back({buf, us.stagingBytes, 0});
    }
    world.insert(world.end(), extra.begin(), extra.end());
    return world;
}

std::vector<MemoryEntry> Renderer::memoryOfRt() const {
    std::vector<MemoryEntry> owners;
    if (rtScene_) { WOWEE_STEP_TIMER("memory: RT scene"); rtScene_->memoryReport(owners); }
    if (rtLighting_) { WOWEE_STEP_TIMER("memory: RT lighting"); rtLighting_->memoryReport(owners); }
    owners.push_back({"RT hit textures, copies kept by the textures", 0, VkTexture::rtDetailBytes()});
    return owners;
}

void Renderer::renderTargetMemory(std::vector<MemoryEntry>& out) const {
    if (!vkCtx || !vkCtx->getAllocator()) return;
    char buf[192];
    const auto scene = vkCtx->sceneTargetBytes();
    std::snprintf(buf, sizeof(buf), "Render targets: scene depth, MSAA colour, depth resolve (%u x)",
                  static_cast<unsigned>(vkCtx->getMsaaSamples()));
    out.push_back({buf, scene.depth + scene.msaaColor + scene.depthResolve, 0});
    // The swapchain's images are the driver's: extent x format x count.
    const VkExtent2D ext = vkCtx->getSwapchainExtent();
    const VkFormat fmt = vkCtx->getSwapchainFormat();
    const uint64_t texel = (fmt == VK_FORMAT_R16G16B16A16_SFLOAT || fmt == VK_FORMAT_R16G16B16A16_UNORM) ? 8u : 4u;
    const uint32_t images = vkCtx->getSwapchainImageCount();
    std::snprintf(buf, sizeof(buf), "Render targets: swapchain (%u images %ux%u, estimate)", images, ext.width,
                  ext.height);
    out.push_back({buf, uint64_t(ext.width) * ext.height * texel * images, 0});
    if (postProcessPipeline_) {
        const auto pp = postProcessPipeline_->targetBytes();
        out.push_back({"Render targets: post-process FXAA", pp.fxaa, 0});
        out.push_back({"Render targets: temporal upscaling (scene, upscaler output, frame generation)",
                       pp.temporal, 0});
    }
    const auto& tally = screenTargetTally();
    std::snprintf(buf, sizeof(buf),
                  "Render targets: screen passes (%llu: sun shafts, screen effects, volumetric light, eye adaptation)",
                  static_cast<unsigned long long>(tally.count.load(std::memory_order_relaxed)));
    out.push_back({buf, tally.bytes.load(std::memory_order_relaxed), 0});
    uint64_t shadow = 0;
    if (shadowDepthAlloc) {
        VmaAllocationInfo info{};
        vmaGetAllocationInfo(vkCtx->getAllocator(), shadowDepthAlloc, &info);
        shadow = info.size;
    }
    out.push_back({"Render targets: shadow atlas", shadow, 0});
}

std::vector<MemoryEntry> Renderer::memoryOwners(const std::vector<MemoryEntry>& extra) const {
    std::vector<MemoryEntry> out;
    core::MemoryMonitor::ProcessMemory pm;
    {
        WOWEE_STEP_TIMER("memory: process counters");
        pm = core::MemoryMonitor::processMemory();
    }
    out.push_back({"Process, private", 0, pm.privateBytes});
    out.push_back({"Process, resident", 0, pm.residentBytes});
    out.push_back({"Process, resident and its own", 0, pm.residentPrivateBytes});
    out.push_back({"Process, resident pages of mapped files", 0, pm.residentSharedBytes});
    // No heap sums here (they stay in /mem): HeapSummary walks every block of
    // every heap under that heap's lock - ~30 ms per million blocks, and the
    // map change's report took 0.9 s growing to 4.8 s with them (T458, V649:
    // the timed owners < 2 % of it), every other thread's malloc waiting.
    if (vkCtx && vkCtx->getAllocator()) {
        WOWEE_STEP_TIMER("memory: Vulkan heap budgets");
        const VkPhysicalDeviceMemoryProperties* props = nullptr;
        vmaGetMemoryProperties(vkCtx->getAllocator(), &props);
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
        vmaGetHeapBudgets(vkCtx->getAllocator(), budgets);
        for (uint32_t h = 0; props && h < props->memoryHeapCount; ++h) {
            const std::string name = "Vulkan heap " + std::to_string(h);
            out.push_back({name + ", allocations", budgets[h].statistics.allocationBytes, 0});
            out.push_back({name + ", blocks", budgets[h].statistics.blockBytes, 0});
            out.push_back({name + ", the process as the driver counts it", budgets[h].usage, 0});
        }
    }
    for (auto& e : memoryOfWorld(extra)) out.push_back(std::move(e));
    for (auto& e : memoryOfRt()) out.push_back(std::move(e));
    return out;
}

std::vector<std::string> Renderer::memoryReport(const std::vector<MemoryEntry>& extra) const {
    std::vector<std::string> lines;
    char buf[256];
    auto mb = [](uint64_t b) { return double(b) / (1024.0 * 1024.0); };
    const auto pm = core::MemoryMonitor::processMemory();
    const auto& mon = core::MemoryMonitor::getInstance();
    std::snprintf(buf, sizeof(buf),
                  "Process: resident %.0f MB (its own %.0f, pages of mapped files %.0f), private %.0f MB; %s %.0f "
                  "of %.0f MB",
                  mb(pm.residentBytes), mb(pm.residentPrivateBytes), mb(pm.residentSharedBytes), mb(pm.privateBytes),
                  // iOS answers the app's own headroom before it is ended
                  // (os_proc_available_memory, which counts its GPU memory),
                  // not the system's free memory.
                  memorySnapshot().ramIsAppHeadroom ? "app's headroom" : "system available",
                  mb(mon.getAvailableRAM()), mb(mon.getTotalRAM()));
    lines.emplace_back(buf);
    // Walked once (every block under each heap's lock), read again at the end.
    const auto heap = core::MemoryMonitor::heapUse();
    if (heap.heaps != 0) {
        std::snprintf(buf, sizeof(buf),
                      "Heaps (%u): %.0f MB given out, %.0f MB held; address space: private %.0f MB, mapped %.0f MB, "
                      "write-combined %.0f MB of them",
                      heap.heaps, mb(heap.allocatedBytes), mb(heap.committedBytes), mb(heap.privateBytes),
                      mb(heap.mappedBytes), mb(heap.writeCombinedBytes));
        lines.emplace_back(buf);
    }
    if (vkCtx && vkCtx->getAllocator()) {
        const VkPhysicalDeviceMemoryProperties* props = nullptr;
        vmaGetMemoryProperties(vkCtx->getAllocator(), &props);
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
        vmaGetHeapBudgets(vkCtx->getAllocator(), budgets);
        // The driver's own figures, as VMA read them before its corrections:
        // a heap the driver gives budget 0 (NVIDIA's 214 MB host-visible
        // video memory window) it also counts as wholly used, for any
        // process - one that allocates nothing included (vulkaninfo) - and
        // VMA then shows 80 % of the heap as its budget.
        VkPhysicalDeviceMemoryBudgetPropertiesEXT raw{};
        raw.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
        bool haveRaw = false;
        if (vkCtx->memoryBudgetSupported()) {
            VkPhysicalDeviceMemoryProperties2 props2{};
            props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
            props2.pNext = &raw;
            vkGetPhysicalDeviceMemoryProperties2(vkCtx->getPhysicalDevice(), &props2);
            haveRaw = true;
        }
        for (uint32_t h = 0; props && h < props->memoryHeapCount; ++h) {
            const bool local = (props->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0;
            std::snprintf(buf, sizeof(buf),
                          "Heap %u (%s, %.0f MB): ours %.0f MB in %.0f MB of blocks; process uses %.0f of "
                          "%.0f MB budget%s",
                          h, local ? "device-local" : "host", mb(props->memoryHeaps[h].size),
                          mb(budgets[h].statistics.allocationBytes), mb(budgets[h].statistics.blockBytes),
                          mb(budgets[h].usage), mb(budgets[h].budget),
                          vkCtx->memoryBudgetSupported() ? "" : " (estimated)");
            std::string line(buf);
            if (haveRaw && raw.heapBudget[h] == 0) {
                line += " - the driver's figure: it gives this heap no budget and counts all of it as used by "
                        "every process (the budget shown is 80 % of the heap)";
            }
            lines.push_back(std::move(line));
        }
        // By memory type: what each holds, and which of it can be mapped. A
        // persistently mapped allocation maps its whole block, and VMA counts
        // mappings per block only inside its full allocation walk (a stall at
        // this size), so the host-visible blocks stand for the mapped bytes.
        // Walks VMA's block lists under their locks - /mem only.
        VmaTotalStatistics total{};
        vmaCalculateStatistics(vkCtx->getAllocator(), &total);
        uint64_t mappableBlocks = 0, mappableBytes = 0, mappableLocalBytes = 0;
        uint64_t mappableAllocs = 0, mappableAllocBytes = 0;
        for (uint32_t t = 0; props && t < props->memoryTypeCount; ++t) {
            const VmaStatistics& st = total.memoryType[t].statistics;
            if (st.blockCount == 0) continue;
            const VkMemoryPropertyFlags f = props->memoryTypes[t].propertyFlags;
            const uint32_t heapIndex = props->memoryTypes[t].heapIndex;
            std::string flags;
            if (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) flags += " device-local";
            if (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) flags += " host-visible";
            if (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) flags += " coherent";
            if (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) flags += " cached";
            if (f & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) flags += " lazy";
            if (flags.empty()) flags = " none";
            std::snprintf(buf, sizeof(buf),
                          "  Memory type %u (heap %u,%s): %u blocks %.1f MB, %u allocations %.1f MB", t, heapIndex,
                          flags.c_str(), st.blockCount, mb(st.blockBytes), st.allocationCount,
                          mb(st.allocationBytes));
            lines.emplace_back(buf);
            if (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
                mappableBlocks += st.blockCount;
                mappableBytes += st.blockBytes;
                mappableAllocs += st.allocationCount;
                mappableAllocBytes += st.allocationBytes;
                if (heapIndex < props->memoryHeapCount &&
                    (props->memoryHeaps[heapIndex].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT))
                    mappableLocalBytes += st.blockBytes;
            }
        }
        std::snprintf(buf, sizeof(buf),
                      "Host-visible (mappable) memory: %llu blocks %.0f MB (%.0f MB of them in device-local heaps), "
                      "%llu allocations %.0f MB",
                      static_cast<unsigned long long>(mappableBlocks), mb(mappableBytes), mb(mappableLocalBytes),
                      static_cast<unsigned long long>(mappableAllocs), mb(mappableAllocBytes));
        lines.emplace_back(buf);
        // Each block (a dedicated allocation is one too) is one
        // vkAllocateMemory; many drivers refuse past their limit (4096 is
        // common on Windows).
        const VkPhysicalDeviceProperties* devProps = nullptr;
        vmaGetPhysicalDeviceProperties(vkCtx->getAllocator(), &devProps);
        std::snprintf(buf, sizeof(buf), "Device memory objects (VMA): %u, driver limit %u",
                      total.total.statistics.blockCount, devProps ? devProps->limits.maxMemoryAllocationCount : 0u);
        lines.emplace_back(buf);
        if (const HostWritePool hostPool = hostWritePool();
            hostPool.pool != VK_NULL_HANDLE && hostPool.allocator == vkCtx->getAllocator()) {
            VmaStatistics ps{};
            vmaGetPoolStatistics(hostPool.allocator, hostPool.pool, &ps);
            std::snprintf(buf, sizeof(buf),
                          "  Host-write pool (memory type %u): %u of at most %u blocks of %.0f MB, "
                          "%u allocations %.1f MB; could not grow %u times",
                          hostPool.memoryType, ps.blockCount, hostPool.maxBlocks, mb(hostPool.blockSize),
                          ps.allocationCount, mb(ps.allocationBytes), hostWritePoolGrowthRefusals());
            lines.emplace_back(buf);
        } else {
            lines.emplace_back("  Host-write pool: none (no small video memory window on this GPU)");
        }
    }
    const std::vector<MemoryEntry> world = memoryOfWorld(extra);
    uint64_t worldGpu = 0, worldCpu = 0;
    for (const auto& e : world) {
        worldGpu += e.gpuBytes;
        worldCpu += e.cpuBytes;
        std::snprintf(buf, sizeof(buf), "  %s: GPU %.1f MB, CPU %.1f MB", e.name.c_str(), mb(e.gpuBytes),
                      mb(e.cpuBytes));
        lines.emplace_back(buf);
    }
    std::snprintf(buf, sizeof(buf), "World and caches in all: GPU %.0f MB, CPU %.0f MB", mb(worldGpu), mb(worldCpu));
    lines.emplace_back(buf);

    const std::vector<MemoryEntry> owners = memoryOfRt();
    uint64_t gpuSum = 0, cpuSum = 0;
    for (const auto& e : owners) {
        gpuSum += e.gpuBytes;
        cpuSum += e.cpuBytes;
        std::snprintf(buf, sizeof(buf), "  %s: GPU %.1f MB, CPU %.1f MB", e.name.c_str(), mb(e.gpuBytes),
                      mb(e.cpuBytes));
        lines.emplace_back(buf);
    }
    std::snprintf(buf, sizeof(buf), "Ray tracing in all: GPU %.0f MB, CPU %.0f MB (lighting %s)", mb(gpuSum),
                  mb(cpuSum), rtLighting_ && rtLighting_->active() ? "on" : "off");
    lines.emplace_back(buf);
    // What the private bytes hold that no line above names. GPU memory in a
    // host heap counts toward private bytes too on most drivers, so it is
    // taken off as well - and where the GPU's memory is the system's (an
    // integrated GPU, every phone), the device-local blocks are the process's
    // own pages: on an iPhone they were most of what /mem called "not named"
    // (U10: 1118 of 1640 MB resident, beside 1400 MB of blocks).
    uint64_t hostHeap = 0;
    uint64_t sharedGpuBlocks = 0;
    if (vkCtx && vkCtx->getAllocator()) {
        const VkPhysicalDeviceMemoryProperties* props = nullptr;
        vmaGetMemoryProperties(vkCtx->getAllocator(), &props);
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
        vmaGetHeapBudgets(vkCtx->getAllocator(), budgets);
        const bool unified = memorySnapshot().unified;
        for (uint32_t h = 0; props && h < props->memoryHeapCount; ++h) {
            if ((props->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) == 0) {
                hostHeap += budgets[h].statistics.blockBytes;
            } else if (unified) {
                sharedGpuBlocks += budgets[h].statistics.blockBytes;
            }
        }
    }
    const uint64_t named = worldCpu + cpuSum + hostHeap + sharedGpuBlocks;
    // Resident is the fairer measure: on Windows the driver charges part of
    // the device-local memory to the process's private bytes as well.
    std::snprintf(buf, sizeof(buf),
                  "Not named above: resident %.0f MB, private %.0f MB (host heap blocks %.0f MB, GPU blocks in "
                  "shared memory %.0f MB taken off)",
                  pm.residentBytes > named ? mb(pm.residentBytes - named) : 0.0,
                  pm.privateBytes > named ? mb(pm.privateBytes - named) : 0.0, mb(hostHeap), mb(sharedGpuBlocks));
    lines.emplace_back(buf);
    // Of that, what the heaps have given out that no row above names: blocks
    // some owner holds without a row (interface, caches, libraries), as
    // against pages outside the heaps (driver, mapped, stacks). The named
    // CPU rows are heap blocks too.
    if (heap.heaps != 0) {
        const uint64_t namedCpu = worldCpu + cpuSum;
        std::snprintf(buf, sizeof(buf), "Heap given out, not named: %.0f MB (given out %.0f MB, named CPU rows %.0f MB)",
                      heap.allocatedBytes > namedCpu ? mb(heap.allocatedBytes - namedCpu) : 0.0,
                      mb(heap.allocatedBytes), mb(namedCpu));
        lines.emplace_back(buf);
    }
    return lines;
}

std::string Renderer::qualitySummary() const {
    QualitySummary s;
    s.preset = graphicsPresetLabel_;
    if (vkCtx) {
        const VkExtent2D out = vkCtx->getSwapchainExtent();
        const VkExtent2D scene = sceneRenderExtent();
        s.outputWidth = out.width;
        s.outputHeight = out.height;
        s.sceneWidth = scene.width;
        s.sceneHeight = scene.height;
        s.msaaSamples = static_cast<int>(vkCtx->getMsaaSamples());
    }
    if (postProcessPipeline_) {
        s.upscaler = !postProcessPipeline_->isTemporalUpscalingEnabled() ? 0
                   : postProcessPipeline_->isXessSelected() ? 2
                   : postProcessPipeline_->isFsr3Active()   ? 1
                                                            : 3;
        s.fxaa = postProcessPipeline_->isFXAAEnabled();
    }
    s.shadows = shadowsEnabled;
    s.shadowCascades = shadowCascadeCount_;
    s.shadowDistance = shadowDistance_;
    s.viewDistance = viewDistance_;
    s.lowCostShading = lowCostShading_;
    return formatQualitySummary(s);
}

void Renderer::setShadowCascadeCount(int count) {
    shadowCascadesWanted_ = std::clamp(count, 1, kMaxShadowCascades);
    requestShadowAtlas();
}

void Renderer::requestShadowAtlas() {
    // Never below the quality level's size where the device can draw the
    // atlas at it: alone that is at most 4096, which every device has to
    // support. Two cascades side by side at 4096 are 8192 across, which a
    // device need not, and then the tile gives way rather than the cascades.
    pendingShadowMapSize_ = std::min(shadowMapBaseSize_ << shadowResolutionStep_,
                                     maxShadowMapSize(shadowCascadesWanted_));
    pendingShadowCascades_ = shadowCascadesWanted_;
}

void Renderer::writeShadowMapBindings() {
    // The views are new, so every set naming the old ones is written again:
    // both frame slots' sets, binding 1 each. The
    // character preview binds a dummy view of its own and is not one of them.
    for (uint32_t i = 0; i < MAX_FRAMES; i++) {
        VkDescriptorImageInfo shadowImgInfo{};
        // sampler is ignored: binding 1 declares it immutable in the layout.
        shadowImgInfo.imageView = shadowDepthView;
        shadowImgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkWriteDescriptorSet writes[1]{};
        const VkDescriptorSet sets[1] = {perFrameDescSets[i]};
        uint32_t count = 0;
        for (VkDescriptorSet set : sets) {
            if (set == VK_NULL_HANDLE) continue;
            writes[count].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[count].dstSet = set;
            writes[count].dstBinding = 1;
            writes[count].descriptorCount = 1;
            writes[count].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[count].pImageInfo = &shadowImgInfo;
            ++count;
        }
        if (count > 0) vkUpdateDescriptorSets(vkCtx->getDevice(), count, writes, 0, nullptr);
    }
    // The fog's inject pass reads the map through a set of its own per slot,
    // both naming the one atlas.
    const VkImageView atlasForSlots[MAX_FRAMES] = {shadowDepthView, shadowDepthView};
    if (volumetricFog_) volumetricFog_->setShadowViews(atlasForSlots);
}

void Renderer::applyPendingShadowMapSize() {
    if (pendingShadowCascades_ == 0 || !vkCtx) return;
    const uint32_t wanted = pendingShadowMapSize_;
    const int wantedCascades = pendingShadowCascades_;
    pendingShadowMapSize_ = 0;
    pendingShadowCascades_ = 0;
    // Nothing to remake when the atlas is already this - its size, and 1x1
    // exactly while dynamic shadows are off.
    if (wanted == SHADOW_MAP_SIZE && wantedCascades == shadowCascadeCount_ &&
        shadowUnitSideFor(wantedCascades, wanted) == shadowUnitSide_ &&
        (shadowDepthImage == VK_NULL_HANDLE || shadowAtlasMinimal_ == !shadowsEnabled)) {
        return;
    }
    // Nor before the per-frame resources exist: they are built from these.
    if (shadowRenderPass == VK_NULL_HANDLE) {
        SHADOW_MAP_SIZE = wanted;
        shadowCascadeCount_ = wantedCascades;
        shadowUnitSide_ = shadowUnitSideFor(wantedCascades, wanted);
        return;
    }

    // Both slots' maps are bound in sets a frame still in flight may read,
    // and one may be mid-write - so nothing goes until the device is idle,
    // as for the fog's volumes and the ray traced lighting's images.
    ::wowee::rendering::deviceWaitIdle(vkCtx->getDevice());
    const uint32_t previous = SHADOW_MAP_SIZE;
    const int previousCascades = shadowCascadeCount_;
    destroyShadowMapImages();

    // The larger sizes are a lot of memory, and a failed allocation here
    // must not leave the world without a map to sample. The tile that was
    // built a moment ago is tried next, then smaller again, and at the
    // smallest a single cascade.
    uint32_t side = wanted;
    int cascades = wantedCascades;
    bool built = false;
    for (;;) {
        SHADOW_MAP_SIZE = side;
        shadowCascadeCount_ = cascades;
        shadowUnitSide_ = shadowUnitSideFor(cascades, side);
        if (createShadowMapImages()) { built = true; break; }
        destroyShadowMapImages();
        if (side > previous) side = std::min(previous, maxShadowMapSize(cascades));
        else if (side > 512) side /= 2;
        else if (cascades > 1) cascades = 1;
        else break;
        LOG_WARNING("Shadow map: ", shadowCascadeCount_, " cascade(s) of ", SHADOW_MAP_SIZE,
                    " could not be made - trying ", cascades, " of ", side);
    }
    if (!built) {
        // Not even 512 a side: the device is out of memory, and more than the
        // shadows will fail with it. The shadow pass skips itself without an
        // image; said at error level, since this is what the log has to show.
        LOG_ERROR("Shadow map: no size could be made, down to 512x512");
        // The fog's sets still name the maps just destroyed. Handed the empty
        // views, it switches itself off rather than sample them.
        const VkImageView none[MAX_FRAMES] = {};
        if (volumetricFog_) volumetricFog_->setShadowViews(none);
        return;
    }
    // computeLightSpaceMatrix lays the cascades out in the atlas and snaps
    // them to the texel of whatever SHADOW_MAP_SIZE is, and updatePerFrameUBO
    // hands the shaders the tiles, both each frame - so the views are all
    // that is left to hand on.
    writeShadowMapBindings();
    LOG_WARNING("Shadow map: rebuilt as ", shadowCascadeCount_, " cascade(s) of ", SHADOW_MAP_SIZE,
                " in a ", shadowAtlasWidth(shadowCascadeCount_, SHADOW_MAP_SIZE), "x",
                shadowAtlasHeight(shadowCascadeCount_, SHADOW_MAP_SIZE), " atlas (was ",
                previousCascades, " of ", previous, ")");
}

float Renderer::volumetricFogExtinction() const {
    // Per yard, at and below the layer, near the camera. At this a sixth of
    // the light is gone over the first hundred yards and two fifths across
    // the whole volume, which thins its air out by 400 - a haze, not a wall,
    // before the slider scales it - while a ten-yard shaft near the sun still
    // lifts what is behind it by a tenth or more.
    constexpr float kBaseExtinction = 0.002f;
    float extinction = kBaseExtinction * volumetricFogDensity_;

    if (lightingManager) {
        const auto& lp = lightingManager->getLightingParams();
        // The zone's own opinion, read off how close its authored fog comes
        // in: Duskwood's ends at 525 yards and gets most of the mist, an
        // open plain's ends far out and gets less. The player's fog slider
        // divides those distances, so it is multiplied back out to reach the
        // zone's number rather than the slider's.
        const float strength = lightingManager->getFogStrength();
        if (strength > 0.001f && lp.fogEnd > 1.0f) {
            const float authoredEnd = lp.fogEnd * strength;
            extinction *= glm::clamp(900.0f / authoredEnd, 0.6f, 2.0f);
        }
        // Morning mist: thickest around half past six, gone by nine.
        const float hours = lightingManager->getTimeOfDayHours();
        const float dawn = 1.0f - glm::smoothstep(0.0f, 2.5f, std::abs(hours - 6.5f));
        extinction *= 1.0f + 0.8f * dawn;
    }

    if (weather) {
        const float w = glm::clamp(weather->getIntensity(), 0.0f, 1.0f);
        switch (weather->getWeatherType()) {
            case Weather::Type::RAIN:  extinction *= 1.0f + 1.2f * w; break;
            case Weather::Type::SNOW:  extinction *= 1.0f + 0.8f * w; break;
            default: break;
        }
    }

    // Indoors the outdoor air mostly stays outside. Not all of it: a hall
    // with torches in it should still show their glow.
    if (cameraController && cameraController->isInsideInteriorWMO()) extinction *= 0.35f;
    return extinction;
}

void Renderer::renderVolumetricFog() {
    ZoneScopedN("Renderer::renderVolumetricFog");
    WOWEE_PROFILE_SCOPE("record volumetric fog", Cpu);
    if (!volumetricThisFrame_ || !volumetricFog_ || !camera || currentCmd == VK_NULL_HANDLE) return;
    const uint32_t frame = vkCtx->getCurrentFrame();
    // The inject pass samples this slot's shadow map, so not before the shadow
    // pass has left it readable: at the login screen, before the player has a
    // position, it has never been drawn and is still UNDEFINED, which the
    // validation layer reports for any dispatch that binds it. Skipping leaves
    // this slot's volume as it was - clear air, until the first real frame -
    // and the shaders read that.
    if (shadowDepthLayout_ != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) return;
    const float dt = std::max(lastDeltaTime_, 0.0f);

    // The ground the mist lies on: the terrain under the player, or the
    // player's own feet where those are lower - a cave, a city under a
    // mountain - so the layer is never a ceiling over them. Chased over a
    // second or two so a step off a ledge does not lift the whole bank of
    // mist with it; a teleport snaps it, and drops last frame's air too.
    float ground = characterPosition.z;
    if (terrainManager) {
        if (auto h = terrainManager->getHeightAt(characterPosition.x, characterPosition.y)) {
            ground = std::min(ground, *h);
        }
    }
    if (!fogLayerBaseValid_ || std::abs(ground - fogLayerBase_) > 150.0f) {
        fogLayerBase_ = ground;
        fogLayerBaseValid_ = true;
        volumetricFog_->resetHistory();
    } else {
        fogLayerBase_ += (ground - fogLayerBase_) * (1.0f - std::exp(-dt / 1.5f));
    }

    const float target = volumetricFogExtinction();
    if (fogExtinction_ < 0.0f) fogExtinction_ = target;
    fogExtinction_ += (target - fogExtinction_) * (1.0f - std::exp(-dt / 1.0f));

    VolumetricFog::FrameInputs in;
    in.sunTravel = sunTravelDirection();
    // The light's direction stands in for the sun at night, so the way it
    // travels no longer says whether the sun is up.
    in.sunHeight = lightingManager ? glm::normalize(lightingManager->getLightingParams().sunDir).z : -in.sunTravel.z;
    in.sunSeen = 1.0f - glm::clamp(sunOcclusion_, 0.0f, 1.0f);
    // No sun's shafts in the mist where the sky draws no sun (T670).
    if (!skyBodiesShown_) in.sunSeen = 0.0f;
    in.view = currentFrameData.view;
    in.projection = currentFrameData.projection;
    in.cameraPos = glm::vec3(currentFrameData.viewPos);
    in.time = globalTime;
    in.density = fogExtinction_;
    in.layerBase = fogLayerBase_;
    volumetricFog_->record(currentCmd, frame, perFrameDescSets[frame], in);
    if (vkCtx) vkCtx->gpuMark(currentCmd, "volumetric fog");

    // What it was built from, and again only when that changed.
    //
    // The clock on its own wrote the same three numbers every five seconds for
    // the whole session - some 700 identical lines an hour in a build that logs
    // at INFO - which is the shape timed_log_check exists to find. The first
    // line still says what the fog was built from; after that it speaks when one
    // of the three moved, which is the only thing that made the old ones worth
    // reading again. The five seconds stays: extinction eases toward its target
    // frame by frame, so "it changed" is continuously true while it settles.
    //
    // NaN to start, so the first frame counts as a change without needing a
    // flag beside it.
    static double lastFogLog = 0.0;
    static float lastExtinctionLogged = std::numeric_limits<float>::quiet_NaN();
    static float lastTargetLogged = std::numeric_limits<float>::quiet_NaN();
    static float lastLayerBaseLogged = std::numeric_limits<float>::quiet_NaN();
    if ((fogExtinction_ != lastExtinctionLogged || target != lastTargetLogged ||
         fogLayerBase_ != lastLayerBaseLogged) &&
        globalTime - lastFogLog > 5.0) {
        lastFogLog = globalTime;
        lastExtinctionLogged = fogExtinction_;
        lastTargetLogged = target;
        lastLayerBaseLogged = fogLayerBase_;
        LOG_INFO("volumetricFog: extinction=", fogExtinction_, "/yd (target ", target,
                 ") layerBase=", fogLayerBase_);
    }
}

uint32_t Renderer::areaOfUnitAt(const glm::vec3& feet) {
    namespace mi = minimap_indoor;
    namespace wl = pipeline::wmo_doodad_light;
    loadWmoAreaRows();
    std::optional<WMORenderer::GroupArea> group;
    if (wmoRenderer) {
        const float startZ = feet.z + wl::kUnitFloorAbove;
        const auto links = wmoRenderer->linksAlong(glm::vec3(feet.x, feet.y, startZ), startZ - wl::kFloorReach);
        std::optional<float> ground;
        if (terrainManager && !terrainManager->isHoleAt(feet.x, feet.y))
            ground = terrainManager->getHeightAt(feet.x, feet.y);
        if (links.collides && !wl::terrainNearer(startZ, ground, startZ - links.collides->dist))
            group = wmoRenderer->groupArea(links.collides->ref);
    }
    const auto areaOf = [&](int32_t groupId) -> uint32_t {
        const auto* row = mi::areaRow(&wmoAreaRows_, group->wmoId, group->nameSet, groupId);
        return row ? row->areaId : 0u;
    };
    if (group && mi::isInteriorGroup(group->flags)) {
        if (const uint32_t area = areaOf(group->areaGroupId); area != 0) return area;
        return areaOf(-1);
    }
    if (globalWmoMapArea_ != 0) return globalWmoMapArea_;
    if (group && !group->dynamic)
        if (const uint32_t area = areaOf(group->areaGroupId); area != 0) return area;
    return terrainManager ? terrainManager->getAreaIdAt(feet.x, feet.y).value_or(0u) : 0u;
}

void Renderer::loadWmoAreaRows() {
    if (wmoAreaRowsLoaded_ || !wmoRenderer) return;
    auto* assetManager = core::Application::getInstance().getAssetManager();
    if (!assetManager) return;
    wmoAreaRowsLoaded_ = true;
    const auto* layout = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("WMOAreaTable")
                                                        : nullptr;
    if (!layout) return;
    const uint32_t cols[5] = {layout->tryField("WMOID"), layout->tryField("NameSetID"),
                              layout->tryField("WMOGroupID"), layout->tryField("Flags"),
                              layout->tryField("AreaTableID")};
    const uint32_t nameCol = layout->tryField("AreaName");
    const uint32_t idCol = layout->tryField("ID");
    const uint32_t ambienceCol = layout->tryField("SoundAmbience");
    const uint32_t musicCol = layout->tryField("ZoneMusic");
    const uint32_t introCol = layout->tryField("IntroSound");
    const uint32_t reverbCol = layout->tryField("SoundProviderPref");
    const uint32_t reverbUnderCol = layout->tryField("SoundProviderPrefUnderwater");
    auto data = assetManager->readFile("DBFilesClient\\WMOAreaTable.dbc");
    pipeline::DBCFile dbc;
    if (data.empty() || !dbc.load(data)) return;
    for (uint32_t c : cols) {
        if (c >= dbc.getFieldCount()) return;
    }
    const bool haveNames = nameCol < dbc.getFieldCount();
    // The name ends the record - its locale block and that block's flags,
    // eight locales before TBC and sixteen since - in every layout given for
    // this table. A file it does not end is not laid out as the layout says,
    // and its flags would put the minimap indoors at random.
    if (haveNames && nameCol + 9 != dbc.getFieldCount() && nameCol + 17 != dbc.getFieldCount()) {
        LOG_WARNING("WMOAreaTable.dbc has ", dbc.getFieldCount(), " fields, not what its layout says - not read");
        return;
    }
    for (uint32_t i = 0; i < dbc.getRecordCount(); ++i) {
        minimap_indoor::AreaRow row;
        row.flags = dbc.getUInt32(i, cols[3]);
        row.areaId = dbc.getUInt32(i, cols[4]);
        if (haveNames) row.name = dbc.getString(i, nameCol);
        if (idCol < dbc.getFieldCount()) row.id = dbc.getUInt32(i, idCol);
        if (ambienceCol < dbc.getFieldCount()) row.soundAmbience = dbc.getUInt32(i, ambienceCol);
        if (musicCol < dbc.getFieldCount()) row.zoneMusic = dbc.getUInt32(i, musicCol);
        if (introCol < dbc.getFieldCount()) row.introSound = dbc.getUInt32(i, introCol);
        if (reverbCol < dbc.getFieldCount()) row.soundProvider = dbc.getUInt32(i, reverbCol);
        if (reverbUnderCol < dbc.getFieldCount()) row.soundProviderUnderwater = dbc.getUInt32(i, reverbUnderCol);
        wmoAreaRows_[minimap_indoor::areaKey(dbc.getUInt32(i, cols[0]), dbc.getUInt32(i, cols[1]),
                                             static_cast<int32_t>(dbc.getUInt32(i, cols[2])))] =
            std::move(row);
    }
    LOG_INFO("Loaded WMOAreaTable.dbc: ", wmoAreaRows_.size(), " rows");
}

void Renderer::loadScreenEffectRows() {
    if (screenEffectRowsLoaded_) return;
    auto* assetManager = core::Application::getInstance().getAssetManager();
    if (!assetManager) return;
    screenEffectRowsLoaded_ = true;
    const auto* layout = pipeline::getActiveDBCLayout() ? pipeline::getActiveDBCLayout()->getLayout("ScreenEffect")
                                                        : nullptr;
    if (!layout) return;
    const uint32_t effectCol = layout->tryField("Effect");
    const uint32_t paramCol = layout->tryField("Param0");
    const uint32_t lightCol = layout->tryField("LightParametersID");
    const uint32_t ambienceCol = layout->tryField("SoundAmbienceID");
    const uint32_t musicCol = layout->tryField("ZoneMusicID");
    auto data = assetManager->readFile("DBFilesClient\\ScreenEffect.dbc");
    pipeline::DBCFile dbc;
    if (data.empty() || !dbc.load(data) || effectCol >= dbc.getFieldCount() ||
        paramCol + 3 >= dbc.getFieldCount() || lightCol >= dbc.getFieldCount()) {
        LOG_WARNING("ScreenEffect.dbc not read - a ghost keeps the death effect, nothing else");
        return;
    }
    for (uint32_t i = 0; i < dbc.getRecordCount(); ++i) {
        screen_effect::Row row;
        row.id = dbc.getUInt32(i, 0);
        row.kind = static_cast<screen_effect::Kind>(dbc.getUInt32(i, effectCol));
        for (uint32_t p = 0; p < 4; ++p) row.params[p] = static_cast<int32_t>(dbc.getUInt32(i, paramCol + p));
        row.lightOverride = dbc.getUInt32(i, lightCol);
        if (ambienceCol < dbc.getFieldCount()) row.soundAmbience = dbc.getUInt32(i, ambienceCol);
        if (musicCol < dbc.getFieldCount()) row.zoneMusic = dbc.getUInt32(i, musicCol);
        screenEffectRows_[row.id] = row;
    }
    LOG_INFO("Loaded ScreenEffect.dbc: ", screenEffectRows_.size(), " rows");
}

void Renderer::updateScreenEffect(float deltaTime) {
    namespace se = screen_effect;
    loadScreenEffectRows();
    auto* gh = core::Application::getInstance().getGameHandler();
    std::vector<se::AuraEffects> slots;
    bool ghost = false;
    bool inArena = false;
    uint32_t bytes2 = 0, bytes3 = 0, fakeDrunk = 0;
    screenEffectHavePlayer_ = false;
    if (gh) {
        ghost = gh->isPlayerGhost();
        inArena = ghost && gh->isArenaMap(gh->getCurrentMapId());
        // The aura slots and their spells' three effects.
        for (const auto& aura : gh->getPlayerAuras()) {
            se::AuraEffects a;
            if (!aura.isEmpty()) {
                gh->getSpellName(aura.spellId);  // fills the cache
                auto it = gh->spellNameCacheRef().find(aura.spellId);
                if (it != gh->spellNameCacheRef().end()) {
                    a.spellId = aura.spellId;
                    for (int i = 0; i < 3; ++i) {
                        a.auraType[i] = it->second.effectAuraIds[i];
                        a.miscValue[i] = it->second.effectMiscValues[i];
                    }
                }
            }
            slots.push_back(a);
        }
        if (auto player = gh->getEntityManager().getEntity(gh->getPlayerGuid())) {
            screenEffectHavePlayer_ = true;
            bytes2 = player->getField(game::fieldIndex(game::UF::PLAYER_FIELD_BYTES2));
            bytes3 = player->getField(game::fieldIndex(game::UF::PLAYER_BYTES_3));
            fakeDrunk = player->getField(game::fieldIndex(game::UF::PLAYER_FAKE_INEBRIATION));
        }
    }
    const uint32_t id = se::chooseRow(slots, ghost, inArena, bytes2);
    const se::Row* row = nullptr;
    if (id != 0) {
        auto it = screenEffectRows_.find(id);
        if (it != screenEffectRows_.end()) row = &it->second;
    }
    // Without the table a ghost still gets what row 1 holds: the death
    // effect over the death light (slot 4).
    static const se::Row kDeathRow{.id = se::kRowDeath, .kind = se::Kind::Death, .params = {0, 0, 0, 0},
                                   .lightOverride = 4};
    if (!row && id == se::kRowDeath && screenEffectRows_.empty()) row = &kDeathRow;
    screenEffectState_.select(row);
    screenEffectState_.advance(deltaTime);
    screenEffectLightOverride_ = row && row->lightOverride < 8 ? static_cast<int>(row->lightOverride) : -1;
    // Its sounds take the top sound slot.
    screenEffectAmbience_ = row ? row->soundAmbience : 0;
    screenEffectZoneMusic_ = row ? row->zoneMusic : 0;
    screenEffectDrunk_ = se::drunkAmount(bytes3, fakeDrunk);
}

void Renderer::recordScreenEffects() {
    if (!screenEffects_ || currentCmd == VK_NULL_HANDLE) return;
    namespace se = screen_effect;
    ScreenEffects::FrameInputs in;
    const auto& images = vkCtx->getSwapchainImages();
    bool draw = false;
    if (worldDrawnThisFrame_ && lightingManager && currentImageIndex < images.size()) {
        const float lightGlow = lightingManager->getLightingParams().glow;
        switch (screenEffectState_.kind()) {
            case se::Kind::Death:
                // ffxDeath in the glow's place. An effect is drawn only while
                // its CVar is on: with "ffxDeath" off a ghost sees the world as
                // it is, glow and all gone, as the video panel's box says.
                if (!screen_effect::effectCVarOn(addons::storedCVarValue("ffxDeath", "1"))) break;
                in.mode = ScreenEffects::Mode::Death;
                in.glow = screenGlowEnabled_ ? lightGlow : 0.0f;
                draw = true;
                break;
            case se::Kind::NetherWorld: {
                in.mode = ScreenEffects::Mode::Nether;
                const auto& field = screenEffectState_.nether();
                for (int k = 0; k < se::NetherField::kPoints; ++k) in.netherValues[k] = field.pointValue(k);
                // The world's x axis in the view (the view matrix's first row
                // to the client), its z turned to the client's forward.
                if (camera) {
                    const glm::mat4& v = camera->getViewMatrix();
                    in.netherAngle = field.angle(v[0][0], v[0][1], -v[0][2]);
                }
                in.netherFade = screenEffectState_.netherFade();
                draw = true;
                break;
            }
            case se::Kind::Special: {
                in.mode = ScreenEffects::Mode::Fog;
                const uint32_t c = screenEffectState_.fogColour();
                in.fogColour = glm::vec3(static_cast<float>((c >> 16) & 0xFFu), static_cast<float>((c >> 8) & 0xFFu),
                                         static_cast<float>(c & 0xFFu)) / 255.0f;
                in.fogDecay = screenEffectState_.fogDecay();
                in.fogNoiseRow = screenEffectState_.fogNoiseRow();
                in.fogDesaturate = screenEffectState_.fogDesaturate();
                in.fogBrighten = screenEffectState_.fogBrighten();
                draw = true;
                break;
            }
            default: {
                // ffxGlow: the light's glow, and the blend toward the blur -
                // the camera in liquid, with the wave, or drunk.
                if (!screenGlowEnabled_) break;
                const se::GlowBlend g = se::glowBlend(lightGlow, screenEffectHavePlayer_, screenEffectDrunk_,
                                                      cameraInLiquid_);
                in.mode = ScreenEffects::Mode::Glow;
                in.glow = static_cast<float>(g.glow) / 255.0f;
                in.blend = static_cast<float>(g.blend) / 255.0f;
                in.wave = g.wave;
                in.timeMs = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
                draw = true;
                break;
            }
        }
        // The map is kept out of it where it has been drawn already - not where it comes
        // after, or is hidden: a disc of the bare scene.
        if (minimap && minimap->isShown() && !minimapDrawsInOverlay_ && window && window->getWidth() > 0 &&
            window->getHeight() > 0) {
            in.keepRect = minimap->screenUvRect(window->getWidth(), window->getHeight());
        }
    }
    screenEffects_->record(currentCmd, vkCtx->getCurrentFrame(),
                           draw && currentImageIndex < images.size() ? images[currentImageIndex] : VK_NULL_HANDLE,
                           vkCtx->getSwapchainExtent(), in);
}

void Renderer::recordPreviewComposites() {
    // Here, outside every pass of the scene, and not as a pre-pass ahead of it.
    //
    // A preview draws 4x multisampled into its own target. As a pre-pass it
    // left its pipeline bound when the scene pass opened, and at character
    // select - no world, so no shadow pass and no draw in the scene pass to
    // bind anything else - nothing replaced it. With the scene at 2x, NVIDIA
    // (591.86, RTX 2070 SUPER) then lost the device inside the empty scene
    // pass on every launch: "invalid write at 0x0", the queue last reaching
    // the scene pass and not its end. Leaving the pipeline unbound, drawing
    // the preview at the scene's 2x, or a scene at 1x or 4x, each kept the
    // device; validation has nothing to say, since a pipeline bound across
    // passes is legal until something draws with it. After the scene, the
    // only pass left to open is the single-sampled overlay - which is also
    // the pass that samples the previews, so they are still drawn first.
    if ((activePreviews_.empty() && activeModelFrames_.empty()) || !vkCtx || currentCmd == VK_NULL_HANDLE) return;
    const uint32_t frame = vkCtx->getCurrentFrame();
    for (auto* preview : activePreviews_) {
        if (preview && preview->isModelLoaded()) preview->compositePass(currentCmd, frame);
    }
    for (auto* view : activeModelFrames_) {
        if (view) view->compositePass(currentCmd, frame);
    }
    vkCtx->gpuMark(currentCmd, "character previews");
}

void Renderer::setVolumetricLightQuality(int quality) {
    volumetricLightQuality_ = std::clamp(quality, 0, 2);
    if (volumetricLight_) volumetricLight_->setQuality(volumetric_light::qualityFromIndex(volumetricLightQuality_));
}

void Renderer::setVolumetricLightLampRays(int rays) {
    volumetricLightLampRays_ = std::clamp(rays, 1, volumetric_light::kMaxLampRays);
    if (volumetricLight_) volumetricLight_->setLampRays(volumetricLightLampRays_);
}

bool Renderer::volumetricLightDebugViewShown() const {
    return volumetricLightDebugView_ && volumetricLightQuality_ > 0 && volumetricLight_ && volumetricLight_->usable();
}

void Renderer::recordVolumetricLight() {
    // The lamps the trace handed over are this frame's only.
    const bool fromRt = volumetricLampsFromRtValid();
    volumetricLampsFromRtValid() = false;
    if (!volumetricLight_ || currentCmd == VK_NULL_HANDLE || !vkCtx) return;
    const uint32_t frame = vkCtx->getCurrentFrame();
    VolumetricLight::FrameInputs in;
    const auto& images = vkCtx->getSwapchainImages();
    in.draw = volumetricLightQuality_ > 0 && volumetricLight_->usable() && worldDrawnThisFrame_ && camera &&
              lightingManager && currentImageIndex < images.size() && frame < MAX_FRAMES &&
              perFrameDescSets[frame] != VK_NULL_HANDLE;
    if (in.draw) {
        const auto quality = volumetric_light::qualityFromIndex(volumetricLightQuality_);
        const volumetric_light::Budget budget = volumetric_light::budgetFor(quality);
        const auto& lp = lightingManager->getLightingParams();
        in.view = currentFrameData.view;
        in.projection = currentFrameData.projection;
        in.cameraPos = glm::vec3(currentFrameData.viewPos);
        in.perFrameSet = perFrameDescSets[frame];

        // The traced scene, when the ray traced lighting runs this frame - the
        // same conditions as its water's (RtWaterFrame).
        const bool traced = rtLighting_ && rtLighting_->active() && rtDeferredThisFrame_ && rtScene_ &&
                            rtScene_->descriptorsWritten();
        const bool hardware = traced && rtScene_->backend() == RtScene::Backend::Hardware &&
                              vkCtx->hardwareRayQueryEnabled();
        if (traced) {
            in.sceneSet = rtScene_->descriptorSet();
            in.sceneLayout = rtScene_->descriptorSetLayout();
            in.sceneStorageBuffers = rtScene_->storageBufferCount();
            in.sceneHasContent = rtScene_->hasContent();
            in.hardware = hardware;
        }
        // The shadow atlas, when its pass drew it this frame.
        const bool mapReady = currentFrameData.shadowParams.x > 0.5f && shadowMapReadyThisFrame() &&
                              shadowDepthLayout_ == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (mapReady) in.shadowView = shadowDepthView;

        // How thick the air is (volumetric_light::airFactor): the zone's fog,
        // the morning, the weather. Rain and snow also put a lid over the sky
        // body, as over the sun shafts.
        float rain = 0.0f, snow = 0.0f, cover = 0.0f;
        if (weather) {
            const float w = glm::clamp(weather->getIntensity(), 0.0f, 1.0f);
            if (weather->getWeatherType() == Weather::Type::RAIN) rain = w;
            if (weather->getWeatherType() == Weather::Type::SNOW) snow = w;
            cover = w;
        }
        const float strength = lightingManager->getFogStrength();
        const float authoredEnd = strength > 0.001f ? lp.fogEnd * strength : 0.0f;
        const float air = volumetric_light::airFactor(authoredEnd, lightingManager->getTimeOfDayHours(), rain, snow);
        // Per quality (volumetric_light::scatterFor): faint, Low fainter.
        const volumetric_light::Scatter scatter = volumetric_light::scatterFor(quality);

        // The sky body: the sun while it is up, else the moon while she is
        // (volumetric_light::bodyShares), by the drawn ones' own heights. The
        // mist, when it is built, already has the sun's shafts in it.
        const glm::vec3 sunDir = glm::normalize(lp.sunDir);
        const glm::vec3 moonDir = glm::normalize(lp.moonDir);
        // None where the sky draws no sun or moon (skyBodiesShown_, T670).
        const volumetric_light::BodyShares shares =
            volumetric_light::bodyShares(sunDir.z, moonDir.z, skyBodiesShown_);
        float bodyScatter = scatter.body;
        if (shares.sun > 0.0f && !volumetricThisFrame_) {
            in.bodyDir = sunDir;
            in.bodyShare = shares.sun;
            // The whole lobe whether the disc is seen or not (U23): behind
            // leaves or a roof is where the shafts are, and each sample's
            // own line to the sun says where it is lit.
            in.lobe = 1.0f;
            bodyScatter = volumetric_light::tunedScatter(bodyScatter, lightingTune_.volumetricSun);
        } else if (shares.moon > 0.0f) {
            in.bodyDir = moonDir;
            in.bodyShare = shares.moon;
            in.lobe = 1.0f;
            bodyScatter *= volumetric_light::kMoonScatterShare;
            bodyScatter = volumetric_light::tunedScatter(bodyScatter, lightingTune_.volumetricMoon);
        }
        in.bodyScatter = bodyScatter * air * (1.0f - 0.8f * cover);
        // A lamp's glow fainter by day (volumetric_light::lampDaylight).
        in.lampScatter = volumetric_light::tunedScatter(scatter.lamp, lightingTune_.volumetricLights) * air *
                         volumetric_light::lampDaylight(shares.sun);
        in.bodyColor = glm::vec3(currentFrameData.lightColor);
        // Each sample asks whether the sky body reaches it: a traced ray with
        // ray queries, the shadow map otherwise; with neither, no sky light at
        // all rather than air lit through roofs.
        in.bodyOcclusion = hardware ? VolumetricLight::Occlusion::Traced
                           : mapReady ? VolumetricLight::Occlusion::ShadowMap
                                      : VolumetricLight::Occlusion::None;
        in.lampOcclusion = traced ? VolumetricLight::Occlusion::Traced : VolumetricLight::Occlusion::DepthSteps;

        // The lamps: the trace's own this frame, or gathered here the same
        // way (recordRtLighting) - a model's light only while its flames or
        // its glow show (collectRtLights).
        constexpr float kLampRange = 80.0f;
        const glm::mat4 viewProj = in.projection * in.view;
        static std::vector<rt_lights::PointLight> gathered;
        if (!fromRt) {
            WOWEE_PROFILE_SCOPE("volumetric light: lamps", Cpu);
            gathered.clear();
            if (m2Renderer) m2Renderer->collectRtLights(in.cameraPos, kLampRange, gathered);
            if (wmoRenderer) wmoRenderer->collectRtLights(in.cameraPos, kLampRange, gathered);
            if (characterRenderer) characterRenderer->collectRtLights(in.cameraPos, kLampRange, gathered);
            if (waterRenderer) waterRenderer->collectRtLights(in.cameraPos, kLampRange, gathered);
            rt_lights::keepOneLightPerPlace(gathered);
            for (rt_lights::PointLight& l : gathered) {
                l.color *= rtLightReachShare(glm::length(l.position - in.cameraPos), kLampRange);
                const size_t k = std::min(static_cast<size_t>(l.source), rt_lights::kSourceCount - 1);
                l.color *= std::max(lightingTune_.sourceIntensity[k], 0.0f);
                const float reach = std::max(lightingTune_.sourceReach[k], 0.0f);
                l.attenuationStart *= reach;
                l.attenuationEnd *= reach;
            }
            Frustum frustum;
            frustum.extractFromMatrix(viewProj);
            rt_lights::selectLights(gathered, in.cameraPos, kLampRange, static_cast<size_t>(budget.maxLights) * 2u,
                                    [&](const glm::vec3& p, float r) { return frustum.intersectsSphere(p, r); });
        }
        const std::vector<rt_lights::PointLight>& lamps = fromRt ? volumetricLampsFromRt() : gathered;
        // Not a building's own light (volumetric_light::glowsInAir): it is
        // the room's painted light, no flame to be seen, and its glow was one
        // beige veil over the whole room (T434).
        static std::vector<rt_lights::PointLight> glowing;
        glowing.clear();
        for (const rt_lights::PointLight& l : lamps) {
            if (volumetric_light::glowsInAir(l.source, rt_lights::Source::Building)) glowing.push_back(l);
        }
        vlDiagFromRt_ = fromRt;
        vlDiagOffered_ = lamps.size();
        vlDiagGlowing_ = glowing.size();
        const auto strengthOf = [](const rt_lights::PointLight& l) {
            return std::max(l.color.r, std::max(l.color.g, l.color.b));
        };
        const std::vector<size_t> picked =
            volumetric_light::pickLights(glowing, in.cameraPos, kLampRange, budget.maxLights, strengthOf);
        for (size_t i : picked) in.lamps.push_back(rt_lights::toGpu(glowing[i]));
        vlDiagOffers_.clear();
        if (mcp::gate::serverRunning) {
            std::vector<bool> taken(glowing.size(), false);
            for (size_t i : picked) taken[i] = true;
            for (size_t i = 0; i < glowing.size(); ++i) {
                const rt_lights::PointLight& l = glowing[i];
                const float d = glm::length(l.position - in.cameraPos);
                if (!(l.attenuationEnd > 0.0f) || d - l.attenuationEnd > kLampRange) continue;
                float through = 0.0f;
                constexpr int kSteps = 64;
                for (int k = 0; k < kSteps; ++k) {
                    const float x = (static_cast<float>(k) + 0.5f) / kSteps * l.attenuationEnd;
                    through += 2.0f * volumetric_light::glowFalloff(x, l.attenuationEnd) * (l.attenuationEnd / kSteps);
                }
                vlDiagOffers_.push_back({volumetric_light::glowInView(strengthOf(l), d, l.attenuationEnd),
                                         strengthOf(l) * in.lampScatter * through, d, taken[i]});
            }
        }

        // The minimap, where it was drawn with the scene, is left out: it is
        // interface (T435) - as the screen's glow leaves it (recordScreenEffects).
        if (minimap && minimap->isShown() && !minimapDrawsInOverlay_ && window && window->getWidth() > 0 &&
            window->getHeight() > 0) {
            in.keepRect = minimap->screenUvRect(window->getWidth(), window->getHeight());
        }
        in.debugView = volumetricLightDebugView_;
        in.historyFrames = volumetric_light::clampHistoryFrames(lightingTune_.volumetricHistoryFrames);

        if (postProcessPipeline_ && postProcessPipeline_->getSceneFramebuffer() != VK_NULL_HANDLE) {
            in.depthImage = postProcessPipeline_->getSceneDepthImage();
            in.depthMultisampled = postProcessPipeline_->sceneDepthIsMsaa();
            in.depthLayout = postProcessPipeline_->sceneDepthLayout();
        } else {
            in.depthImage = vkCtx->getDepthCopySourceImage();
            in.depthMultisampled = vkCtx->isDepthCopySourceMsaa();
        }
        const uint64_t ppGen = postProcessPipeline_ ? postProcessPipeline_->targetsGeneration() : 0;
        in.depthGeneration = (vkCtx->swapchainGeneration() << 32) ^ ppGen;
    }
    // Every frame, the off ones included, so the composite knows there is
    // nothing of this frame's to add. Its targets are a fraction of the size
    // the scene is rendered at, not of the display: under an upscaler the
    // light is marched for the render's pixels, as with upscaling off it is
    // for the display's (the same extent then). Everything it reads and
    // writes goes by UV, so only the cost changes with it.
    volumetricLight_->record(currentCmd, frame, sceneRenderExtent(), in);
}

void Renderer::recordSunShafts() {
    if (!sunShafts_ || currentCmd == VK_NULL_HANDLE) return;
    SunShafts::FrameInputs in;
    const auto& images = vkCtx->getSwapchainImages();
    if (sunShaftsEnabled_ && worldDrawnThisFrame_ && camera && lightingManager &&
        currentImageIndex < images.size() &&
        !(passAblation_ && passAblation_->skip(AblationPass::SunShafts))) {
        const auto& lp = lightingManager->getLightingParams();
        // The sun the lens flare draws around: the client's sun curve, not the
        // light's direction.
        const glm::vec3 sunDir = lp.sunDir;
        const SunOnScreen sun = sunScreenPosition(camera->getViewMatrix(),
                                                  camera->getProjectionMatrix(), sunDir);
        if (sun.inFront) {
            // Screen strength: 1 would be the sky's own colour over anything a
            // fully lit walk crosses. Less, because the sky around the sun is
            // already the brightest thing on screen.
            float strength = 0.8f;
            // Up out of the horizon and gone again as it sets. A sun under the
            // ground lights nothing to stream from.
            strength *= glm::smoothstep(-0.02f, 0.1f, sunDir.z);
            // In view, or streaming in from just past an edge, fading out as
            // it goes half a screen beyond one.
            const glm::vec2 past = glm::max(glm::abs(sun.uv - 0.5f) - 0.5f, glm::vec2(0.0f));
            strength *= 1.0f - glm::smoothstep(0.0f, 0.5f, std::max(past.x, past.y));
            // Rain and snow put a lid over it.
            if (weather) strength *= 1.0f - 0.8f * glm::clamp(weather->getIntensity(), 0.0f, 1.0f);
            // Only while the sun can be seen from here, as the lens flare
            // (sampleSunOcclusion, eased in update): the occlusion includes
            // the sun's occlusion query, so a sun behind a tree's crown or a
            // mountain puts them out as a roof does. The rays themselves come
            // from the sky alone - the scene's depth below tells it from the
            // ground (sun_shafts.hpp).
            strength *= 1.0f - glm::clamp(sunScreenOcclusion_, 0.0f, 1.0f);

            // The sun's own colour, kept in hue and not in brightness, and
            // half white: the rays should warm at dusk, not turn orange.
            const glm::vec3 c = lp.diffuseColor;
            const float peak = std::max({c.r, c.g, c.b, 1e-3f});
            in.tint = glm::mix(glm::vec3(1.0f), c / peak, 0.5f);
            in.sunUV = sun.uv;
            in.strength = strength;

            // The scene's depth this frame, as its last pass left it - the
            // same image the water's refraction copy reads.
            if (postProcessPipeline_ && postProcessPipeline_->getSceneFramebuffer() != VK_NULL_HANDLE) {
                in.depthImage = postProcessPipeline_->getSceneDepthImage();
                in.depthMultisampled = postProcessPipeline_->sceneDepthIsMsaa();
                in.depthLayout = postProcessPipeline_->sceneDepthLayout();
            } else {
                in.depthImage = vkCtx->getDepthCopySourceImage();
                in.depthMultisampled = vkCtx->isDepthCopySourceMsaa();
            }
            const uint64_t ppGen = postProcessPipeline_ ? postProcessPipeline_->targetsGeneration() : 0;
            in.depthGeneration = (vkCtx->swapchainGeneration() << 32) ^ ppGen;
        }
    }
    // Called every frame, strength zero included, so the composite knows
    // there is nothing of this frame's to add.
    sunShafts_->record(currentCmd, vkCtx->getCurrentFrame(),
                       currentImageIndex < images.size() ? images[currentImageIndex] : VK_NULL_HANDLE,
                       vkCtx->getSwapchainExtent(), in);
}

std::string Renderer::testWaterProbe(float x, float y, float dx, float dy, float radius) const {
    if (!waterRenderer) return "no water";
    char buf[96];
    std::snprintf(buf, sizeof(buf), "me=%.2f,%.2f,%.3f ", characterPosition.x, characterPosition.y,
                  characterPosition.z);
    return buf + waterRenderer->testWaterProbe(glm::vec2(x, y), glm::vec2(dx, dy), globalTime,
                                               glm::vec2(characterPosition), radius);
}

void Renderer::testLightning(float pinAt) {
    if (pinAt < -1.5f) lightningFlash_.start(lightning_flash::referenceStrike());
    else lightningFlash_.pin(lightning_flash::referenceStrike(), pinAt);
}

void Renderer::setEyeAdaptation(int brighteningPercent, float seconds, int sensitivityPercent) {
    eyeBrighteningPercent_ = brighteningPercent;
    eyeAdaptSeconds_ = seconds;
    eyeSensitivityPercent_ = sensitivityPercent;
    if (eyeAdaptation_) {
        eyeAdaptation_->setParams(eye_adaptation::paramsFor(brighteningPercent, seconds, sensitivityPercent));
    }
}

void Renderer::recordEyeAdaptation() {
    if (!eyeAdaptation_ || currentCmd == VK_NULL_HANDLE) return;
    const auto& images = vkCtx->getSwapchainImages();
    // Only over the world's picture, and only with the ray traced lighting
    // on: off, the frame is left exactly as it was. A login or a loading
    // screen keeps the eye where it was rather than adapting to it.
    const bool rtOn = rtLighting_ && rtLighting_->active() && camera != nullptr;
    if (!rtOn) {
        eyeAdaptation_->record(currentCmd, vkCtx->getCurrentFrame(), VK_NULL_HANDLE, {}, false, 0.0f);
        return;
    }
    if (!worldDrawnThisFrame_) return;
    // Held through a lightning strike (lightning_flash.hpp): the eye reads
    // the picture two frames late and follows into the light five times
    // faster than out of it, so it closed down on each flash and the world
    // sank below its own light for seconds after it - a strike darkened the
    // storm. A flash is too short to adapt to.
    const float eyeDt = lightningFlash_.active() ? 0.0f : lastDeltaTime_;
    eyeAdaptation_->record(currentCmd, vkCtx->getCurrentFrame(),
                           currentImageIndex < images.size() ? images[currentImageIndex] : VK_NULL_HANDLE,
                           vkCtx->getSwapchainExtent(), true, eyeDt);
    vkCtx->gpuMark(currentCmd, "eye adaptation");
}

// Build the per-frame render graph for off-screen pre-passes.
// Declares passes as graph nodes with input/output dependencies.
// compile() performs topological sort; execute() runs them with auto barriers.
void Renderer::buildFrameGraph(game::GameHandler* gameHandler) {
    (void)gameHandler;
    if (!renderGraph_) return;

    renderGraph_->reset();

    auto shadowDepth = renderGraph_->findResource("shadow_depth");

    // Inside a building the minimap is the indoor one, drawn from the WMO
    // groups' own pictures. Asked here, while the frame is built, rather than
    // in the pass.
    if (minimap && minimap->isEnabled() && camera) {
        glm::vec3 minimapCenter = camera->getPosition();
        if (cameraController && cameraController->isThirdPerson())
            minimapCenter = characterPosition;
        loadWmoAreaRows();
        if (wmoRenderer) wmoRenderer->setAreaRows(wmoAreaRows_.empty() ? nullptr : &wmoAreaRows_);
        minimap->setIndoorScene(wmoRenderer
            ? wmoRenderer->indoorMinimapAt(minimapCenter, minimap->insideViewRadius(), playerLinks_)
            : std::nullopt);
        // An entry's indoor state stands until the world around the player
        // is in (Minimap::holdIndoors, V812 (a)).
        if (!minimap->indoorsHeld()) {
            minimapHoldPlaceSince_ = -1.0;
        } else {
            const double now = std::chrono::duration<double>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            const bool tilesPending = terrainManager && terrainManager->getRemainingTileCount() > 0;
            if (minimap_zoom::releaseEntryHold(playerPlace_.known, !playerLinks_.empty(), tilesPending, now,
                                               minimapHoldPlaceSince_))
                minimap->releaseIndoors();
        }
    }

    // Minimap composites (no dependencies - standalone off-screen render target)
    renderGraph_->addPass("minimap_composite", {}, {},
        [this](VkCommandBuffer cmd) {
            if (minimap && minimap->isEnabled() && camera) {
                glm::vec3 minimapCenter = camera->getPosition();
                if (cameraController && cameraController->isThirdPerson())
                    minimapCenter = characterPosition;
                minimap->compositePass(cmd, minimapCenter);
                vkCtx->gpuMark(cmd, "minimap composite");
            }
        });

    // World map composite (standalone)
    renderGraph_->addPass("worldmap_composite", {}, {},
        [this](VkCommandBuffer cmd) {
            if (worldMap) {
                worldMap->compositePass(cmd);
                vkCtx->gpuMark(cmd, "world map composite");
            }
        });

    // The character previews are not a pre-pass: endFrame records them once
    // the scene's passes are closed (recordPreviewComposites says why).

    // The shadow map has no pass here any more: it is drawn into the frame's
    // prologue (planShadowPass), which is submitted ahead of this buffer, so
    // it is complete and readable before anything below reads it. The two
    // passes below still name it as their input, which costs nothing and
    // says what they read.

    // Volumetric fog → reads this frame's shadow map, outputs the fog volume
    // every world shader samples.
    auto fogVolume = renderGraph_->findResource("volumetric_fog");
    renderGraph_->addPass("volumetric_fog", {shadowDepth}, {fogVolume},
        [this](VkCommandBuffer) {
            renderVolumetricFog();
        });
    renderGraph_->setPassEnabled("volumetric_fog", volumetricThisFrame_);

    renderGraph_->compile();
}

} // namespace rendering
} // namespace wowee

namespace wowee {
namespace rendering {

void Renderer::setGroundClutterDensity(float scale) {
    groundClutterDensity_ = scale;
    if (terrainManager) terrainManager->setGroundClutterDensityScale(scale);
}

void Renderer::setGroundClutterDistance(float yards) {
    groundClutterDistance_ = yards;
    if (m2Renderer) m2Renderer->setGroundDetailDistance(yards);
}

}  // namespace rendering
}  // namespace wowee
