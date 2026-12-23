// PostProcessPipeline - FXAA and the temporal upscalers (FSR 3.1, XeSS) (§4.3)
// Extracted from Renderer to isolate post-processing concerns.

#include "rendering/post_process_pipeline.hpp"
#include "rendering/xess_runtime.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/camera.hpp"
#include "rendering/amd_fsr3_runtime.hpp"
#include "core/logger.hpp"
#include "core/profiler.hpp"
#include "core/frame_profiler.hpp"
#include <cstdlib>
#include <algorithm>
#include <glm/gtc/matrix_inverse.hpp>

namespace wowee {
namespace rendering {

PostProcessPipeline::PostProcessPipeline() = default;
PostProcessPipeline::~PostProcessPipeline() { shutdown(); }

PostProcessPipeline::TargetBytes PostProcessPipeline::targetBytes() const {
    TargetBytes out;
    if (!vkCtx_ || !vkCtx_->getAllocator()) return out;
    VmaAllocator allocator = vkCtx_->getAllocator();
    auto sizeOf = [allocator](const AllocatedImage& img) -> uint64_t {
        if (!img.allocation) return 0;
        VmaAllocationInfo info{};
        vmaGetAllocationInfo(allocator, img.allocation, &info);
        return info.size;
    };
    out.fxaa = sizeOf(fxaa_.sceneColor) + sizeOf(fxaa_.sceneDepth) + sizeOf(fxaa_.sceneMsaaColor) +
               sizeOf(fxaa_.sceneDepthResolve);
    out.temporal = sizeOf(temporal_.sceneColor) + sizeOf(temporal_.sceneDepth) + sizeOf(temporal_.sceneMsaaColor) +
                   sizeOf(temporal_.sceneDepthResolve) + sizeOf(temporal_.framegenUpscaled) +
                   sizeOf(temporal_.framegenOutput) + sizeOf(xess_.output()) + sizeOf(fsr3_.output());
    return out;
}

void PostProcessPipeline::initialize(VkContext* ctx) {
    vkCtx_ = ctx;
}

void PostProcessPipeline::shutdown() {
    destroyTemporalResources();
    destroyFXAAResources();
    motion_.shutdown();
    vkCtx_ = nullptr;
}

// ========================= Frame-loop integration =========================

void PostProcessPipeline::manageResources() {
    // The temporal path's resources (safe: between frames, no command buffer in flight)
    if (temporal_.needsRecreate && temporal_.sceneFramebuffer) {
        destroyTemporalResources();
        temporal_.needsRecreate = false;
        if (!temporal_.enabled) LOG_INFO("Temporal upscaling: off");
    }
    if (temporal_.enabled && !temporal_.sceneFramebuffer) {
        if (!initTemporalResources()) {
            LOG_ERROR("Temporal upscaling: initialization failed, turning it off");
            temporal_.enabled = false;
        }
    }

    // FXAA resource management - FXAA runs after a temporal upscaler as well.
    // Do not force this pass for ghost mode; keep AA quality strictly user-controlled.
    const bool useFXAA = needsFXAAPass();
    if ((fxaa_.needsRecreate || !useFXAA) && fxaa_.sceneFramebuffer) {
        destroyFXAAResources();
        fxaa_.needsRecreate = false;
        if (!useFXAA) LOG_INFO("FXAA: disabled");
    }
    if (useFXAA && !fxaa_.sceneFramebuffer) {
        if (!initFXAAResources()) {
            LOG_ERROR("FXAA: initialization failed, disabling");
            if (fxaa_.enabled) fxaa_.enabled = false;
        }
    }
}

void PostProcessPipeline::handleSwapchainResize() {
    const bool useFXAA = needsFXAAPass();
    if (temporal_.enabled) {
        destroyTemporalResources();
        initTemporalResources();
    }
    // Recreate FXAA resources for new swapchain dimensions.
    if (useFXAA) {
        destroyFXAAResources();
        initFXAAResources();
    }
}

void PostProcessPipeline::applyJitter(Camera* camera) {
    if (!temporal_.enabled || !temporal_.sceneFramebuffer || !camera) return;

    // Jittered only for a temporal upscaler; the plain scaling would shake.
    // The motion vectors' debug view may ask for the jitter
    // (WOWEE_MOTION_DEBUG_JITTER=1), to check that a still scene's vectors
    // stay at zero under it. FSR 3.1 and the frame generation runtime
    // (AMD's FSR 3 too) take AMD's own phase count.
    static const bool debugJitter = std::getenv("WOWEE_MOTION_DEBUG_JITTER") != nullptr;
    const bool amdPhases = fsr3_.ready() || temporal_.amdFsr3FramegenRuntimeReady;
    if (xess_.ready() || amdPhases || (debugJitter && MotionVectorPass::debugMode() > 0)) {
        const uint32_t display = vkCtx_->getSwapchainExtent().width;
        const uint32_t phases = amdPhases ? Fsr3Upscaler::jitterPhaseCount(temporal_.internalWidth, display)
                                          : motion_history::jitterPhaseCount(temporal_.internalWidth, display);
        const glm::vec2 px = motion_history::jitterPixels(frameNumber_, phases);
        const glm::vec2 off = motion_history::jitterProjectionOffset(px, temporal_.internalWidth, temporal_.internalHeight);
        camera->setJitter(off.x, off.y);
        upscalerJitter_ = px;
    } else {
        camera->setJitter(0.0f, 0.0f);
        upscalerJitter_ = glm::vec2(0.0f);
    }
}

VkFramebuffer PostProcessPipeline::getSceneFramebuffer() const {
    if (temporal_.enabled && temporal_.sceneFramebuffer)
        return temporal_.sceneFramebuffer;
    if (needsFXAAPass() && fxaa_.sceneFramebuffer)
        return fxaa_.sceneFramebuffer;
    return VK_NULL_HANDLE;
}

VkExtent2D PostProcessPipeline::getSceneRenderExtent() const {
    if (temporal_.enabled && temporal_.sceneFramebuffer)
        return { .width = temporal_.internalWidth, .height = temporal_.internalHeight };
    if (needsFXAAPass() && fxaa_.sceneFramebuffer)
        return vkCtx_->getSwapchainExtent();  // native resolution - no downscaling
    return vkCtx_->getSwapchainExtent();
}
VkImage PostProcessPipeline::getSceneColorImage() const {
    if (temporal_.enabled && temporal_.sceneFramebuffer) return temporal_.sceneColor.image;
    if (needsFXAAPass() && fxaa_.sceneFramebuffer) return fxaa_.sceneColor.image;
    return VK_NULL_HANDLE;
}

VkImage PostProcessPipeline::getSceneDepthImage() const {
    // Prefer the resolved depth where MSAA produced one: it is single-sampled and
    // can be copied directly.
    if (temporal_.enabled && temporal_.sceneFramebuffer) return temporalReadDepth().image;
    if (needsFXAAPass() && fxaa_.sceneFramebuffer)
        return fxaa_.sceneDepthResolve.image ? fxaa_.sceneDepthResolve.image : fxaa_.sceneDepth.image;
    return VK_NULL_HANDLE;
}

bool PostProcessPipeline::getSceneAttachments(VkImageView& colour, VkImageView& depth,
                                              VkImage& depthImage) const {
    const bool msaa = vkCtx_ && vkCtx_->getMsaaSamples() > VK_SAMPLE_COUNT_1_BIT;
    const auto take = [&](const AllocatedImage& colour1x, const AllocatedImage& colourMsaa,
                          const AllocatedImage& sceneDepth) {
        colour = msaa ? colourMsaa.imageView : colour1x.imageView;
        depth = sceneDepth.imageView;
        depthImage = sceneDepth.image;
        return colour != VK_NULL_HANDLE && depth != VK_NULL_HANDLE;
    };
    if (temporal_.enabled && temporal_.sceneFramebuffer) return take(temporal_.sceneColor, temporal_.sceneMsaaColor, temporal_.sceneDepth);
    if (needsFXAAPass() && fxaa_.sceneFramebuffer) return take(fxaa_.sceneColor, fxaa_.sceneMsaaColor, fxaa_.sceneDepth);
    return false;
}

bool PostProcessPipeline::isTemporalBlockingMsaa() const {
    return temporal_.enabled && vkCtx_ && !vkCtx_->isDepthResolveSupported();
}

bool PostProcessPipeline::sceneDepthIsMsaa() const {
    if (!vkCtx_ || vkCtx_->getMsaaSamples() == VK_SAMPLE_COUNT_1_BIT) return false;
    if (temporal_.enabled && temporal_.sceneFramebuffer) return temporal_.sceneDepthResolve.image == VK_NULL_HANDLE;
    if (needsFXAAPass() && fxaa_.sceneFramebuffer) return fxaa_.sceneDepthResolve.image == VK_NULL_HANDLE;
    return true;
}
bool PostProcessPipeline::executePostProcessing(VkCommandBuffer cmd, uint32_t imageIndex,
                                                  Camera* camera, float deltaTime) {
    ZoneScopedN("PostProcess::execute");
    currentCmd_ = cmd;
    camera_ = camera;
    lastDeltaTime_ = deltaTime;
    sceneDepthLayout_ = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    bool inlineMode = false;
    ++frameNumber_;

    if (temporal_.enabled && temporal_.sceneFramebuffer) {
        // End the off-screen scene render pass
        vkCmdEndRenderPass(currentCmd_);
        vkCtx_->gpuMark(currentCmd_, "scene pass end (store / resolve)");

        // The depth the passes read, read-only from here: the motion vectors
        // sample it, the upscaler reads it.
        transitionImageLayout(currentCmd_, temporalReadDepth().image,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT);
        sceneDepthLayout_ = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        if (motion_.ready() && camera_) {
            WOWEE_PROFILE_SCOPE("motion vectors: record", Cpu);
            motion_.record(currentCmd_, *camera_, frameNumber_);
            vkCtx_->gpuMark(currentCmd_, "motion vectors");
        }

        if (temporal_.amdFsr3FramegenRuntimeReady) {
            // AMD's frame generation runtime (Path A), which upscales too.
            dispatchAmdFsr3Framegen();
            vkCtx_->gpuMark(currentCmd_, "FSR 3 runtime upscale + frame generation (compute)");
            const AllocatedImage& shown = temporal_.amdFsr3FramegenRuntimeActive && temporal_.framegenOutput.image
                                              ? temporal_.framegenOutput : temporal_.framegenUpscaled;
            transitionImageLayout(currentCmd_, shown.image,
                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            if (&shown == &temporal_.framegenOutput) temporal_.framegenOutputValid = true;
        } else if (xess_.ready()) {
            XessUpscaler::Inputs in;
            in.color = &temporal_.sceneColor;
            in.depthImage = temporalReadDepth().image;
            in.depthView = temporalReadDepth().imageView;
            in.depthFormat = temporalReadDepth().format;
            in.motion = &motion_.motion();
            in.reactive = &motion_.reactive();
            WOWEE_PROFILE_SCOPE("XeSS: record", Cpu);
            xess_.record(currentCmd_, in, upscalerJitter_, motion_.historyCut() || temporal_.needsHistoryReset);
            temporal_.needsHistoryReset = false;
            vkCtx_->gpuMark(currentCmd_, "XeSS upscale (compute)");
        } else if (fsr3_.ready()) {
            Fsr3Upscaler::Inputs in;
            in.color = &temporal_.sceneColor;
            in.depthImage = temporalReadDepth().image;
            in.depthFormat = temporalReadDepth().format;
            in.motion = &motion_.motion();
            in.reactive = &motion_.reactive();
            Fsr3Upscaler::View view;
            if (camera_) {
                view.nearPlane = camera_->getNearPlane();
                view.farPlane = camera_->getFarPlane();
                view.fovYRadians = glm::radians(camera_->getFovDegrees());
            }
            view.frameTimeMs = glm::max(0.001f, lastDeltaTime_ * 1000.0f);
            WOWEE_PROFILE_SCOPE("FSR 3.1: record", Cpu);
            fsr3_.record(currentCmd_, in, upscalerJitter_, view, motion_.historyCut() || temporal_.needsHistoryReset);
            temporal_.needsHistoryReset = false;
            vkCtx_->gpuMark(currentCmd_, "FSR 3.1 upscale (compute)");
        } else {
            transitionImageLayout(currentCmd_, temporal_.sceneColor.image,
                VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        }

        // With FXAA on as well, the two run in sequence: RCAS sharpens the
        // upscaler's output into FXAA's own full-resolution scene image, which
        // is idle while the upscaler owns the scene, and FXAA reads that from
        // its usual descriptor and writes the swapchain. FXAA used to stand in
        // for the sharpening pass instead, with a weak unsharp mask of its own,
        // which gave up the distant detail the temporal upscaler is for.
        const uint32_t fxaaFrameIdx = vkCtx_->getCurrentFrame();
        const bool fxaaAfterSharpen = needsFXAAPass() && fxaa_.pipeline &&
                                      fxaa_.descSet[fxaaFrameIdx] && fxaa_.sharpenFramebuffer &&
                                      fxaa_.sceneColor.image;
        if (fxaaAfterSharpen) {
            VkRenderPassBeginInfo sharpenRp{};
            sharpenRp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            sharpenRp.renderPass = vkCtx_->getOverlayClearRenderPass();
            sharpenRp.framebuffer = fxaa_.sharpenFramebuffer;
            sharpenRp.renderArea.offset = {.x = 0, .y = 0};
            sharpenRp.renderArea.extent = vkCtx_->getSwapchainExtent();
            VkClearValue sharpenClear[1]{};
            sharpenClear[0].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
            sharpenRp.clearValueCount = 1;
            sharpenRp.pClearValues = sharpenClear;
            vkCmdBeginRenderPass(currentCmd_, &sharpenRp, VK_SUBPASS_CONTENTS_INLINE);
            VkExtent2D sharpenExt = vkCtx_->getSwapchainExtent();
            VkViewport sharpenVp{};
            sharpenVp.width = static_cast<float>(sharpenExt.width);
            sharpenVp.height = static_cast<float>(sharpenExt.height);
            sharpenVp.maxDepth = 1.0f;
            vkCmdSetViewport(currentCmd_, 0, 1, &sharpenVp);
            VkRect2D sharpenSc{};
            sharpenSc.extent = sharpenExt;
            vkCmdSetScissor(currentCmd_, 0, 1, &sharpenSc);
            renderTemporalSharpen();
            vkCmdEndRenderPass(currentCmd_);
            vkCtx_->gpuMark(currentCmd_, "FSR sharpen (before FXAA)");
            // The pass leaves it in PRESENT_SRC; FXAA samples it as read-only.
            transitionImageLayout(currentCmd_, fxaa_.sceneColor.image,
                VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        }

        // Begin swapchain render pass at full resolution for sharpening + ImGui
        VkRenderPassBeginInfo rpInfo{};
        rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        // Output goes through the single-sampled overlay pass. The scene pass
        // carries the scene's sample count, and these quads are 1x.
        rpInfo.renderPass = vkCtx_->getOverlayClearRenderPass();
        rpInfo.framebuffer = vkCtx_->getOverlayFramebuffers()[imageIndex];
        rpInfo.renderArea.offset = {.x = 0, .y = 0};
        rpInfo.renderArea.extent = vkCtx_->getSwapchainExtent();

        // The overlay pass has one attachment whatever the scene's MSAA is.
        VkClearValue clearValues[1]{};
        clearValues[0].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
        rpInfo.clearValueCount = 1;
        rpInfo.pClearValues = clearValues;

        inlineMode = true; vkCmdBeginRenderPass(currentCmd_, &rpInfo, VK_SUBPASS_CONTENTS_INLINE);

        VkExtent2D ext = vkCtx_->getSwapchainExtent();
        VkViewport vp{};
        vp.width = static_cast<float>(ext.width);
        vp.height = static_cast<float>(ext.height);
        vp.maxDepth = 1.0f;
        vkCmdSetViewport(currentCmd_, 0, 1, &vp);
        VkRect2D sc{};
        sc.extent = ext;
        vkCmdSetScissor(currentCmd_, 0, 1, &sc);

        if (fxaaAfterSharpen) {
            // Over the sharpened image RCAS just wrote.
            renderFXAAPass();
        } else {
            // RCAS sharpening over what the upscaler made
            renderTemporalSharpen();
        }
        camera_->clearJitter();

    } else if (needsFXAAPass() && fxaa_.sceneFramebuffer) {
        inlineMode = true;
        // End the off-screen scene render pass
        vkCmdEndRenderPass(currentCmd_);
        vkCtx_->gpuMark(currentCmd_, "scene pass end (store / resolve)");

        // Transition resolved scene color: PRESENT_SRC_KHR → SHADER_READ_ONLY
        transitionImageLayout(currentCmd_, fxaa_.sceneColor.image,
            VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

        // Begin swapchain render pass (1x - no MSAA on the output pass)
        VkRenderPassBeginInfo rpInfo{};
        rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        // Output goes through the single-sampled overlay pass. The scene pass
        // carries the scene's sample count, and these quads are 1x.
        rpInfo.renderPass = vkCtx_->getOverlayClearRenderPass();
        rpInfo.framebuffer = vkCtx_->getOverlayFramebuffers()[imageIndex];
        rpInfo.renderArea.offset = {.x = 0, .y = 0};
        rpInfo.renderArea.extent = vkCtx_->getSwapchainExtent();
        VkClearValue fxaaClear[1]{};
        fxaaClear[0].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
        rpInfo.clearValueCount = 1;
        rpInfo.pClearValues = fxaaClear;

        vkCmdBeginRenderPass(currentCmd_, &rpInfo, VK_SUBPASS_CONTENTS_INLINE);

        VkExtent2D ext = vkCtx_->getSwapchainExtent();
        VkViewport vp{};
        vp.width = static_cast<float>(ext.width);
        vp.height = static_cast<float>(ext.height);
        vp.maxDepth = 1.0f;
        vkCmdSetViewport(currentCmd_, 0, 1, &vp);
        VkRect2D sc{};
        sc.extent = ext;
        vkCmdSetScissor(currentCmd_, 0, 1, &sc);

        // Draw FXAA pass
        renderFXAAPass();

    }

    currentCmd_ = VK_NULL_HANDLE;
    camera_ = nullptr;
    return inlineMode;
}

void PostProcessPipeline::destroyAllResources() {
    if (temporal_.sceneFramebuffer) destroyTemporalResources();
    if (fxaa_.sceneFramebuffer) destroyFXAAResources();
}

// ========================= Public API =========================

void PostProcessPipeline::setFXAAEnabled(bool enabled) {
    if (fxaa_.enabled == enabled) return;
    // Not refused under multisampling any more. It used to be, at info level,
    // so the switch in the panel turned on and nothing happened. Over an MSAA
    // resolve FXAA has little left to find and softens what it touches, which
    // is why no preset combines them - but that is the player's to weigh, and
    // a control that says one thing and does another is worse than either.
    fxaa_.enabled = enabled;
    if (!enabled) {
        fxaa_.needsRecreate = true;  // defer destruction to next beginFrame()
    }
}

void PostProcessPipeline::setFSRQuality(float scaleFactor) {
    scaleFactor = glm::clamp(scaleFactor, 0.5f, 1.0f);
    temporal_.scaleFactor = scaleFactor;
    // Don't destroy/recreate mid-frame - mark for lazy recreation in next beginFrame()
    if (temporal_.enabled && temporal_.sceneFramebuffer) {
        temporal_.needsRecreate = true;
        temporal_.needsHistoryReset = true;
    }
}

void PostProcessPipeline::setFSRSharpness(float sharpness) {
    temporal_.sharpness = glm::clamp(sharpness, 0.0f, 2.0f);
}

MsaaChangeRequest PostProcessPipeline::setTemporalUpscalingEnabled(bool enabled, Camera* camera) {
    MsaaChangeRequest req;
    if (temporal_.enabled == enabled) return req;
    temporal_.enabled = enabled;

    if (enabled) {
        static bool initFramegenToggleFromEnv = false;
        if (!initFramegenToggleFromEnv) {
            initFramegenToggleFromEnv = true;
            if (std::getenv("WOWEE_ENABLE_AMD_FSR3_FRAMEGEN_RUNTIME") != nullptr) {
                temporal_.amdFsr3FramegenEnabled = true;
            }
        }
        // The upscaler reads a single-sampled depth. With MSAA on that is the
        // render pass's depth resolve, so multisampling stays as the player
        // set it; only a device that cannot resolve depth has to give it up.
        if (vkCtx_ && vkCtx_->getMsaaSamples() > VK_SAMPLE_COUNT_1_BIT &&
            !vkCtx_->isDepthResolveSupported()) {
            LOG_WARNING("Temporal upscaling: this device cannot resolve depth, so"
                        " multisampling is off while the upscaler is on");
            req.requested = true;
            req.samples = VK_SAMPLE_COUNT_1_BIT;
        }
        temporal_.needsHistoryReset = true;
        motion_.requestReset();
    } else {
        temporal_.needsRecreate = true;
        if (camera) camera->clearJitter();
    }
    return req;
}

void PostProcessPipeline::setTemporalUpscaler(TemporalUpscaler upscaler) {
    if (temporalUpscaler_ == upscaler) return;
    temporalUpscaler_ = upscaler;
    if (temporal_.enabled && temporal_.sceneFramebuffer) {
        temporal_.needsRecreate = true;
        temporal_.needsHistoryReset = true;
    }
    motion_.requestReset();
}

float PostProcessPipeline::textureMipScale() const {
    if (!(isXessActive() || isFsr3Active()) || !vkCtx_) return 1.0f;
    const VkExtent2D out = vkCtx_->getSwapchainExtent();
    if (out.width == 0 || temporal_.internalWidth >= out.width) return 1.0f;
    return static_cast<float>(temporal_.internalWidth) / static_cast<float>(out.width);
}

void PostProcessPipeline::setAmdFsr3FramegenEnabled(bool enabled) {
    if (temporal_.amdFsr3FramegenEnabled == enabled) return;
    temporal_.amdFsr3FramegenEnabled = enabled;
#if WOWEE_HAS_AMD_FSR3_FRAMEGEN
    if (enabled) {
        temporal_.amdFsr3FramegenRuntimeActive = false;
        temporal_.framegenOutputValid = false;
        temporal_.needsRecreate = true;
        temporal_.needsHistoryReset = true;
        temporal_.amdFsr3FramegenRuntimeReady = false;
        temporal_.amdFsr3RuntimePath = "Path C";
        temporal_.amdFsr3RuntimeLastError.clear();
        LOG_INFO("FSR3 framegen requested; runtime will initialize when the temporal path's targets are next made.");
    } else {
        temporal_.amdFsr3FramegenRuntimeActive = false;
        temporal_.amdFsr3FramegenRuntimeReady = false;
        temporal_.framegenOutputValid = false;
        temporal_.needsHistoryReset = true;
        temporal_.needsRecreate = true;
        temporal_.amdFsr3RuntimePath = "Path C";
        temporal_.amdFsr3RuntimeLastError = "disabled by user";
        if (temporal_.amdFsr3Runtime) {
            temporal_.amdFsr3Runtime->shutdown();
            temporal_.amdFsr3Runtime.reset();
        }
        LOG_INFO("FSR3 framegen disabled; the temporal path's targets are made again without it.");
    }
#else
    temporal_.amdFsr3FramegenRuntimeActive = false;
    temporal_.amdFsr3FramegenRuntimeReady = false;
    temporal_.framegenOutputValid = false;
    if (enabled) {
        LOG_WARNING("FSR3 framegen requested, but AMD FSR3 framegen SDK headers are unavailable in this build.");
    }
#endif
}

const char* PostProcessPipeline::getAmdFsr3FramegenRuntimePath() const {
    return temporal_.amdFsr3RuntimePath.c_str();
}

// ========================= Temporal upscaling =========================

bool PostProcessPipeline::initTemporalResources() {
    if (!vkCtx_) return false;

    VkDevice device = vkCtx_->getDevice();
    VmaAllocator alloc = vkCtx_->getAllocator();
    VkExtent2D swapExtent = vkCtx_->getSwapchainExtent();

    temporal_.internalWidth = static_cast<uint32_t>(swapExtent.width * temporal_.scaleFactor);
    temporal_.internalHeight = static_cast<uint32_t>(swapExtent.height * temporal_.scaleFactor);
    temporal_.internalWidth = (temporal_.internalWidth + 1) & ~1u;
    temporal_.internalHeight = (temporal_.internalHeight + 1) & ~1u;
    if (isXessSelected() && !startXess(swapExtent)) return false;

    LOG_INFO("Temporal upscaling: initializing at ", temporal_.internalWidth, "x", temporal_.internalHeight,
             " -> ", swapExtent.width, "x", swapExtent.height,
             " (scale=", temporal_.scaleFactor, ")");
    temporal_.amdFsr3FramegenRuntimeActive = false;
    temporal_.amdFsr3FramegenRuntimeReady = false;
    temporal_.framegenOutputValid = false;
    temporal_.amdFsr3RuntimePath = "Path C";
    temporal_.amdFsr3RuntimeLastError.clear();
    temporal_.amdFsr3UpscaleDispatchCount = 0;
    temporal_.amdFsr3FramegenDispatchCount = 0;
    temporal_.amdFsr3FallbackCount = 0;

    VkFormat colorFmt = vkCtx_->getSwapchainFormat();
    VkFormat depthFmt = vkCtx_->getDepthFormat();
    const VkSampleCountFlagBits msaa = vkCtx_->getMsaaSamples();
    const bool useMsaa = msaa > VK_SAMPLE_COUNT_1_BIT;
    const bool useDepthResolve = vkCtx_->getDepthResolveImageView() != VK_NULL_HANDLE;
    if (useMsaa && !useDepthResolve) {
        // setTemporalUpscalingEnabled turns multisampling off ahead of this on such a device,
        // so reaching here is an ordering bug rather than a configuration.
        LOG_ERROR("Temporal upscaling: multisampling is on but the device has no depth resolve");
        return false;
    }

    // Scene colour, always 1x and always what the upscaler reads: the render
    // target without MSAA, the resolve target with it.
    temporal_.sceneColor = createImage(device, alloc, temporal_.internalWidth, temporal_.internalHeight,
        colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (!temporal_.sceneColor.image) { LOG_ERROR("Temporal upscaling: failed to create scene color"); return false; }

    // Scene depth at the scene's own sample count. Without MSAA this is also
    // what the motion vectors and the upscaler sample.
    temporal_.sceneDepth = createImage(device, alloc, temporal_.internalWidth, temporal_.internalHeight,
        depthFmt, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, msaa);
    if (!temporal_.sceneDepth.image) { LOG_ERROR("Temporal upscaling: failed to create scene depth"); destroyTemporalResources(); return false; }

    if (useMsaa) {
        temporal_.sceneMsaaColor = createImage(device, alloc, temporal_.internalWidth, temporal_.internalHeight,
            colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, msaa);
        if (!temporal_.sceneMsaaColor.image) { LOG_ERROR("Temporal upscaling: failed to create MSAA color"); destroyTemporalResources(); return false; }
        // The single-sampled depth the passes read, resolved by the render pass.
        temporal_.sceneDepthResolve = createImage(device, alloc, temporal_.internalWidth, temporal_.internalHeight,
            depthFmt, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                    | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        if (!temporal_.sceneDepthResolve.image) { LOG_ERROR("Temporal upscaling: failed to create depth resolve"); destroyTemporalResources(); return false; }
    }

    // Frame generation's images only while it is on (user decision
    // 2026-12-03, memory item (8)): the runtime's upscaled frame and its
    // generated one, display-size RGBA16F images nothing reads otherwise.
    // Turning it on or off remakes these resources (setAmdFsr3FramegenEnabled
    // -> needsRecreate), and every use asks the image first.
    if (temporal_.amdFsr3FramegenEnabled) {
        for (AllocatedImage* img : {&temporal_.framegenUpscaled, &temporal_.framegenOutput}) {
            *img = createImage(device, alloc, swapExtent.width, swapExtent.height,
                VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
            if (!img->image) { LOG_ERROR("Temporal upscaling: failed to create a frame generation image"); destroyTemporalResources(); return false; }
        }
    }

    // Scene framebuffer, in the scene render pass's own attachment order:
    //   1x:    [color, depth]
    //   MSAA:  [msaaColor, depth, colorResolve, depthResolve]
    VkImageView fbAttachments[4]{};
    uint32_t fbCount = 2;
    if (useMsaa) {
        fbAttachments[0] = temporal_.sceneMsaaColor.imageView;
        fbAttachments[1] = temporal_.sceneDepth.imageView;
        fbAttachments[2] = temporal_.sceneColor.imageView;
        fbAttachments[3] = temporal_.sceneDepthResolve.imageView;
        fbCount = 4;
    } else {
        fbAttachments[0] = temporal_.sceneColor.imageView;
        fbAttachments[1] = temporal_.sceneDepth.imageView;
    }
    VkFramebufferCreateInfo fbInfo{};
    fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fbInfo.renderPass = vkCtx_->getImGuiRenderPass();
    fbInfo.attachmentCount = fbCount;
    fbInfo.pAttachments = fbAttachments;
    fbInfo.width = temporal_.internalWidth;
    fbInfo.height = temporal_.internalHeight;
    fbInfo.layers = 1;
    if (vkCreateFramebuffer(device, &fbInfo, nullptr, &temporal_.sceneFramebuffer) != VK_SUCCESS) {
        LOG_ERROR("Temporal upscaling: failed to create scene framebuffer");
        destroyTemporalResources();
        return false;
    }

    VkSamplerCreateInfo samplerInfo{};
    samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    temporal_.linearSampler = vkCtx_->getOrCreateSampler(samplerInfo);

#if WOWEE_HAS_AMD_FSR3_FRAMEGEN
    startFramegenRuntime(swapExtent);
#endif

    // --- RCAS Sharpening Pipeline (fragment shader, fullscreen pass) ---
    {
        VkDescriptorSetLayoutBinding binding{};
        binding.binding = 0;
        binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        binding.descriptorCount = 1;
        binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

        VkDescriptorSetLayoutCreateInfo layoutInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        layoutInfo.bindingCount = 1;
        layoutInfo.pBindings = &binding;
        vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &temporal_.sharpenDescSetLayout);

        VkPushConstantRange pc{};
        pc.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        pc.offset = 0;
        pc.size = sizeof(glm::vec4);

        VkPipelineLayoutCreateInfo plCI{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        plCI.setLayoutCount = 1;
        plCI.pSetLayouts = &temporal_.sharpenDescSetLayout;
        plCI.pushConstantRangeCount = 1;
        plCI.pPushConstantRanges = &pc;
        vkCreatePipelineLayout(device, &plCI, nullptr, &temporal_.sharpenPipelineLayout);

        VkShaderModule vertMod, fragMod;
        if (!vertMod.loadFromFile(device, "assets/shaders/postprocess.vert.spv") ||
            !fragMod.loadFromFile(device, "assets/shaders/upscale_sharpen.frag.spv")) {
            LOG_ERROR("Temporal upscaling: failed to load sharpen shaders");
            destroyTemporalResources();
            return false;
        }

        temporal_.sharpenPipeline = PipelineBuilder()
            .setShaders(vertMod.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                        fragMod.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
            .setVertexInput({}, {})
            .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
            .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
            .setNoDepthTest()
            .setColorBlendAttachment(PipelineBuilder::blendDisabled())
            .setMultisample(VK_SAMPLE_COUNT_1_BIT)
            .setLayout(temporal_.sharpenPipelineLayout)
            // The output quad is single-sampled, so it belongs to the overlay
            // pass. getImGuiRenderPass() is the scene pass, which carries the
            // scene's sample count - an 8x pass for a 1x pipeline.
            .setRenderPass(vkCtx_->getOverlayRenderPass())
            .setDynamicStates(viewportAndScissorDynamic())
            .build(device, vkCtx_->getPipelineCache());

        vertMod.destroy();
        fragMod.destroy();

        if (!temporal_.sharpenPipeline) {
            LOG_ERROR("Temporal upscaling: failed to create sharpen pipeline");
            destroyTemporalResources();
            return false;
        }

        // Descriptor pool + sets for sharpen pass (double-buffered to avoid race condition)
        VkDescriptorPoolSize poolSize{.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 2};
        VkDescriptorPoolCreateInfo poolInfo{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.maxSets = 2;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &poolSize;
        vkCreateDescriptorPool(device, &poolInfo, nullptr, &temporal_.sharpenDescPool);

        VkDescriptorSetLayout layouts[2] = {temporal_.sharpenDescSetLayout, temporal_.sharpenDescSetLayout};
        VkDescriptorSetAllocateInfo dsAI{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsAI.descriptorPool = temporal_.sharpenDescPool;
        dsAI.descriptorSetCount = 2;
        dsAI.pSetLayouts = layouts;
        vkAllocateDescriptorSets(device, &dsAI, temporal_.sharpenDescSets);
        // Descriptors updated dynamically each frame to point at the correct history buffer
    }

    // The motion vectors at the render size, over the depth the passes read.
    if (!motion_.initialize(vkCtx_) ||
        !motion_.createTargets(temporal_.internalWidth, temporal_.internalHeight, temporalReadDepth().imageView)) {
        LOG_WARNING("Motion vectors: not available; the upscaler runs without them");
    }
    if (isXessSelected() ? !finishXess() : !startFsr3(swapExtent)) return false;

    temporal_.needsHistoryReset = true;
    LOG_INFO("Temporal upscaling: initialized");
    return true;
}

bool PostProcessPipeline::startXess(VkExtent2D output) {
    // XeSS names the render size for its quality step itself.
    if (xess_.createContext(vkCtx_, output.width, output.height, temporal_.scaleFactor,
                            temporal_.internalWidth, temporal_.internalHeight)) {
        return true;
    }
    LOG_ERROR("XeSS: ", xess_.lastError());
    XessRuntime::get().markUnavailable(xess_.lastError());
    return false;
}

bool PostProcessPipeline::finishXess() {
    if (motion_.ready() && xess_.initialize(temporal_.sceneColor.format)) return true;
    // Ruled out for the session: the setting greys it with this reason.
    const std::string why = motion_.ready() ? xess_.lastError() : "no motion vectors";
    LOG_ERROR("XeSS: ", why);
    XessRuntime::get().markUnavailable(why);
    destroyTemporalResources();
    return false;
}

bool PostProcessPipeline::startFsr3(VkExtent2D output) {
    fsr3Error_.clear();
    if (!motion_.ready()) {
        fsr3Error_ = "no motion vectors";
    } else if (!fsr3_.initialize(vkCtx_, temporal_.internalWidth, temporal_.internalHeight, output.width,
                                 output.height)) {
        fsr3Error_ = fsr3_.lastError();
    }
    if (!fsr3Error_.empty()) LOG_WARNING("FSR 3.1: ", fsr3Error_, "; the picture is scaled plainly");
    return true;  // the path runs either way
}

#if WOWEE_HAS_AMD_FSR3_FRAMEGEN
void PostProcessPipeline::startFramegenRuntime(VkExtent2D output) {
    // AMD's runtime can corrupt Vulkan driver state on NVIDIA GPUs when
    // context creation fails, causing a later vkCmdBeginRenderPass to crash:
    // it is tried on AMD GPUs only. It used to start only once an FSR 2.2
    // context had; it upscales by itself and needs none.
    if (!temporal_.amdFsr3FramegenEnabled || !vkCtx_->isAmdGpu() || !temporal_.framegenUpscaled.image) return;
    if (!temporal_.amdFsr3Runtime) temporal_.amdFsr3Runtime = std::make_unique<AmdFsr3Runtime>();
    AmdFsr3RuntimeInitDesc fgInit{};
    fgInit.physicalDevice = vkCtx_->getPhysicalDevice();
    fgInit.device = vkCtx_->getDevice();
    fgInit.getDeviceProcAddr = vkGetDeviceProcAddr;
    fgInit.maxRenderWidth = temporal_.internalWidth;
    fgInit.maxRenderHeight = temporal_.internalHeight;
    fgInit.displayWidth = output.width;
    fgInit.displayHeight = output.height;
    fgInit.colorFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
    fgInit.hdrInput = false;
    fgInit.depthInverted = true;  // depth_convention.hpp
    fgInit.enableFrameGeneration = true;
    temporal_.amdFsr3FramegenRuntimeReady = temporal_.amdFsr3Runtime->initialize(fgInit);
    if (temporal_.amdFsr3FramegenRuntimeReady) {
        temporal_.amdFsr3RuntimeLastError.clear();
        temporal_.amdFsr3RuntimePath = "Path A";
        LOG_INFO("FSR3 framegen runtime library loaded from ", temporal_.amdFsr3Runtime->loadedLibraryPath(),
                 " (upscale+framegen dispatch enabled)");
    } else {
        temporal_.amdFsr3RuntimePath = "Path C";
        temporal_.amdFsr3RuntimeLastError = temporal_.amdFsr3Runtime->lastError();
        LOG_WARNING("FSR3 framegen toggle is enabled, but runtime initialization failed: ",
                    temporal_.amdFsr3RuntimeLastError.empty() ? "(none)" : temporal_.amdFsr3RuntimeLastError);
    }
}
#endif

void PostProcessPipeline::destroyTemporalResources() {
    if (!vkCtx_) return;
    // Whatever was made over these targets is stale from here, whatever
    // handles the next ones are given (targetsGeneration).
    ++targetsGeneration_;

    VkDevice device = vkCtx_->getDevice();
    VmaAllocator alloc = vkCtx_->getAllocator();
    ::wowee::rendering::deviceWaitIdle(device);
    xess_.destroy();
    fsr3_.destroy();
    motion_.destroyTargets();

    temporal_.amdFsr3FramegenRuntimeActive = false;
    temporal_.amdFsr3FramegenRuntimeReady = false;
    temporal_.framegenOutputValid = false;
    temporal_.amdFsr3RuntimePath = "Path C";
    temporal_.amdFsr3RuntimeLastError.clear();
#if WOWEE_HAS_AMD_FSR3_FRAMEGEN
    if (temporal_.amdFsr3Runtime) {
        temporal_.amdFsr3Runtime->shutdown();
        temporal_.amdFsr3Runtime.reset();
    }
#endif

    destroy(device, temporal_.sharpenPipeline);
    destroy(device, temporal_.sharpenPipelineLayout);
    if (temporal_.sharpenDescPool) { vkDestroyDescriptorPool(device, temporal_.sharpenDescPool, nullptr); temporal_.sharpenDescPool = VK_NULL_HANDLE; temporal_.sharpenDescSets[0] = temporal_.sharpenDescSets[1] = VK_NULL_HANDLE; }
    destroy(device, temporal_.sharpenDescSetLayout);

    if (temporal_.sceneFramebuffer) { vkDestroyFramebuffer(device, temporal_.sceneFramebuffer, nullptr); temporal_.sceneFramebuffer = VK_NULL_HANDLE; }
    temporal_.linearSampler = VK_NULL_HANDLE;  // Owned by VkContext sampler cache

    destroyImage(device, alloc, temporal_.framegenUpscaled);
    destroyImage(device, alloc, temporal_.framegenOutput);
    destroyImage(device, alloc, temporal_.sceneDepthResolve);
    destroyImage(device, alloc, temporal_.sceneMsaaColor);
    destroyImage(device, alloc, temporal_.sceneDepth);
    destroyImage(device, alloc, temporal_.sceneColor);

    temporal_.internalWidth = 0;
    temporal_.internalHeight = 0;
}

void PostProcessPipeline::dispatchAmdFsr3Framegen() {
#if WOWEE_HAS_AMD_FSR3_FRAMEGEN
    if (!temporal_.amdFsr3FramegenEnabled) {
        temporal_.amdFsr3FramegenRuntimeActive = false;
        return;
    }
    if (!temporal_.amdFsr3Runtime || !temporal_.amdFsr3FramegenRuntimeReady) {
        temporal_.amdFsr3FramegenRuntimeActive = false;
        return;
    }
    transitionImageLayout(currentCmd_, temporal_.sceneColor.image,
        VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    transitionImageLayout(currentCmd_, temporal_.framegenUpscaled.image,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    if (temporal_.framegenOutput.image) {
        transitionImageLayout(currentCmd_, temporal_.framegenOutput.image,
            temporal_.framegenOutputValid ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_GENERAL,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    }

    // The motion vectors and the jitter FSR 3.1 is given (MotionVectorPass,
    // applyJitter): the same AMD API conventions.
    AmdFsr3RuntimeDispatchDesc fgDispatch{};
    fgDispatch.commandBuffer = currentCmd_;
    fgDispatch.colorImage = temporal_.sceneColor.image;
    fgDispatch.depthImage = temporalReadDepth().image;
    fgDispatch.motionVectorImage = motion_.motion().image;
    fgDispatch.outputImage = temporal_.framegenUpscaled.image;
    fgDispatch.renderWidth = temporal_.internalWidth;
    fgDispatch.renderHeight = temporal_.internalHeight;
    fgDispatch.outputWidth = vkCtx_->getSwapchainExtent().width;
    fgDispatch.outputHeight = vkCtx_->getSwapchainExtent().height;
    fgDispatch.colorFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
    fgDispatch.depthFormat = vkCtx_->getDepthFormat();
    fgDispatch.motionVectorFormat = motion_.motion().format;
    fgDispatch.outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
    fgDispatch.frameGenOutputImage = temporal_.framegenOutput.image;
    fgDispatch.jitterX = upscalerJitter_.x;
    fgDispatch.jitterY = upscalerJitter_.y;
    fgDispatch.motionScaleX = static_cast<float>(temporal_.internalWidth);
    fgDispatch.motionScaleY = static_cast<float>(temporal_.internalHeight);
    fgDispatch.frameTimeDeltaMs = glm::max(0.001f, lastDeltaTime_ * 1000.0f);
    fgDispatch.cameraNear = camera_ ? camera_->getNearPlane() : 0.1f;
    fgDispatch.cameraFar = camera_ ? camera_->getFarPlane() : 1000.0f;
    fgDispatch.cameraFovYRadians = camera_ ? glm::radians(camera_->getFovDegrees()) : 1.0f;
    fgDispatch.reset = temporal_.needsHistoryReset || motion_.historyCut();
    temporal_.needsHistoryReset = false;


    if (!temporal_.amdFsr3Runtime->dispatchUpscale(fgDispatch)) {
        static bool warnedRuntimeDispatch = false;
        if (!warnedRuntimeDispatch) {
            warnedRuntimeDispatch = true;
            LOG_WARNING("FSR3 runtime upscale dispatch failed; FSR 3.1 takes over from the next frame.");
        }
        temporal_.amdFsr3RuntimeLastError = temporal_.amdFsr3Runtime->lastError();
        temporal_.amdFsr3FallbackCount++;
        temporal_.amdFsr3FramegenRuntimeActive = false;
        temporal_.amdFsr3FramegenRuntimeReady = false;
        return;
    }
    temporal_.amdFsr3RuntimeLastError.clear();
    temporal_.amdFsr3UpscaleDispatchCount++;

    if (!temporal_.amdFsr3FramegenEnabled) {
        temporal_.amdFsr3FramegenRuntimeActive = false;
        return;
    }
    if (!temporal_.amdFsr3Runtime->isFrameGenerationReady()) {
        temporal_.amdFsr3FramegenRuntimeActive = false;
        return;
    }
    if (!temporal_.amdFsr3Runtime->dispatchFrameGeneration(fgDispatch)) {
        static bool warnedFgDispatch = false;
        if (!warnedFgDispatch) {
            warnedFgDispatch = true;
            LOG_WARNING("FSR3 runtime frame generation dispatch failed; using upscaled output only.");
        }
        temporal_.amdFsr3RuntimeLastError = temporal_.amdFsr3Runtime->lastError();
        temporal_.amdFsr3FallbackCount++;
        temporal_.amdFsr3FramegenRuntimeActive = false;
        return;
    }
    temporal_.amdFsr3RuntimeLastError.clear();
    temporal_.amdFsr3FramegenDispatchCount++;
    temporal_.framegenOutputValid = true;
    temporal_.amdFsr3FramegenRuntimeActive = true;
#else
    temporal_.amdFsr3FramegenRuntimeActive = false;
#endif
}

void PostProcessPipeline::renderTemporalSharpen() {
    if (!temporal_.sharpenPipeline || currentCmd_ == VK_NULL_HANDLE) return;

    VkExtent2D ext = vkCtx_->getSwapchainExtent();

    // Use per-frame descriptor set to avoid race with in-flight command buffers
    uint32_t frameIdx = vkCtx_->getCurrentFrame();
    VkDescriptorSet descSet = temporal_.sharpenDescSets[frameIdx];

    // What the upscaler made this frame; the scene itself, scaled plainly,
    // where none runs.
    VkDescriptorImageInfo imgInfo{};
    imgInfo.sampler = temporal_.linearSampler;
    if (temporal_.amdFsr3FramegenRuntimeReady && temporal_.framegenUpscaled.imageView) {
        imgInfo.imageView = (temporal_.amdFsr3FramegenRuntimeActive && temporal_.framegenOutput.imageView)
            ? temporal_.framegenOutput.imageView
            : temporal_.framegenUpscaled.imageView;
    } else if (xess_.ready()) {
        imgInfo.imageView = xess_.output().imageView;
    } else if (fsr3_.ready()) {
        imgInfo.imageView = fsr3_.output().imageView;
    } else {
        imgInfo.imageView = temporal_.sceneColor.imageView;
    }
    imgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = descSet;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &imgInfo;
    vkUpdateDescriptorSets(vkCtx_->getDevice(), 1, &write, 0, nullptr);

    vkCmdBindPipeline(currentCmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, temporal_.sharpenPipeline);
    vkCmdBindDescriptorSets(currentCmd_, VK_PIPELINE_BIND_POINT_GRAPHICS,
        temporal_.sharpenPipelineLayout, 0, 1, &descSet, 0, nullptr);

    // XeSS's output is shown as it comes: it has no sharpening to tune, and
    // the option is not offered with it.
    glm::vec4 params(1.0f / ext.width, 1.0f / ext.height, xess_.ready() ? 0.0f : temporal_.sharpness, 0.0f);
    vkCmdPushConstants(currentCmd_, temporal_.sharpenPipelineLayout,
        VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(glm::vec4), &params);

    vkCmdDraw(currentCmd_, 3, 1, 0, 0);
}

// ========================= FXAA Post-Process =========================

bool PostProcessPipeline::initFXAAResources() {
    if (!vkCtx_) return false;

    VkDevice device = vkCtx_->getDevice();
    VmaAllocator alloc = vkCtx_->getAllocator();
    VkExtent2D ext = vkCtx_->getSwapchainExtent();
    VkSampleCountFlagBits msaa = vkCtx_->getMsaaSamples();
    bool useMsaa = (msaa > VK_SAMPLE_COUNT_1_BIT);
    bool useDepthResolve = (vkCtx_->getDepthResolveImageView() != VK_NULL_HANDLE);

    LOG_INFO("FXAA: initializing at ", ext.width, "x", ext.height,
             " (MSAA=", static_cast<int>(msaa), "x)");

    VkFormat colorFmt = vkCtx_->getSwapchainFormat();
    VkFormat depthFmt = vkCtx_->getDepthFormat();

    // sceneColor: 1x resolved color target - FXAA reads from here
    fxaa_.sceneColor = createImage(device, alloc, ext.width, ext.height,
        colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (!fxaa_.sceneColor.image) {
        LOG_ERROR("FXAA: failed to create scene color image");
        return false;
    }

    // sceneDepth: depth buffer at current MSAA sample count
    fxaa_.sceneDepth = createImage(device, alloc, ext.width, ext.height,
        depthFmt, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, msaa);
    if (!fxaa_.sceneDepth.image) {
        LOG_ERROR("FXAA: failed to create scene depth image");
        destroyFXAAResources();
        return false;
    }

    if (useMsaa) {
        fxaa_.sceneMsaaColor = createImage(device, alloc, ext.width, ext.height,
            colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, msaa);
        if (!fxaa_.sceneMsaaColor.image) {
            LOG_ERROR("FXAA: failed to create MSAA color image");
            destroyFXAAResources();
            return false;
        }
        if (useDepthResolve) {
            fxaa_.sceneDepthResolve = createImage(device, alloc, ext.width, ext.height,
                depthFmt, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                        | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
            if (!fxaa_.sceneDepthResolve.image) {
                LOG_ERROR("FXAA: failed to create depth resolve image");
                destroyFXAAResources();
                return false;
            }
        }
    }

    // Framebuffer - same attachment layout as main render pass
    VkImageView fbAttachments[4]{};
    uint32_t fbCount;
    if (useMsaa) {
        fbAttachments[0] = fxaa_.sceneMsaaColor.imageView;
        fbAttachments[1] = fxaa_.sceneDepth.imageView;
        fbAttachments[2] = fxaa_.sceneColor.imageView;  // resolve target
        fbCount = 3;
        if (useDepthResolve) {
            fbAttachments[3] = fxaa_.sceneDepthResolve.imageView;
            fbCount = 4;
        }
    } else {
        fbAttachments[0] = fxaa_.sceneColor.imageView;
        fbAttachments[1] = fxaa_.sceneDepth.imageView;
        fbCount = 2;
    }

    VkFramebufferCreateInfo fbInfo{};
    fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fbInfo.renderPass = vkCtx_->getImGuiRenderPass();
    fbInfo.attachmentCount = fbCount;
    fbInfo.pAttachments = fbAttachments;
    fbInfo.width = ext.width;
    fbInfo.height = ext.height;
    fbInfo.layers = 1;
    if (vkCreateFramebuffer(device, &fbInfo, nullptr, &fxaa_.sceneFramebuffer) != VK_SUCCESS) {
        LOG_ERROR("FXAA: failed to create scene framebuffer");
        destroyFXAAResources();
        return false;
    }

    // The same image as a colour target of its own, for RCAS to sharpen into
    // when the temporal upscaler and FXAA are both on. Through the overlay
    // clear pass, which is single-sampled and colour-only in this format.
    if (vkCtx_->getOverlayClearRenderPass() != VK_NULL_HANDLE) {
        VkFramebufferCreateInfo sharpenFb{};
        sharpenFb.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        sharpenFb.renderPass = vkCtx_->getOverlayClearRenderPass();
        sharpenFb.attachmentCount = 1;
        sharpenFb.pAttachments = &fxaa_.sceneColor.imageView;
        sharpenFb.width = ext.width;
        sharpenFb.height = ext.height;
        sharpenFb.layers = 1;
        if (vkCreateFramebuffer(device, &sharpenFb, nullptr, &fxaa_.sharpenFramebuffer) != VK_SUCCESS) {
            LOG_WARNING("FXAA: no sharpen target; with the upscaler on, FXAA runs without RCAS");
            fxaa_.sharpenFramebuffer = VK_NULL_HANDLE;
        }
    }

    // Sampler
    VkSamplerCreateInfo samplerInfo{};
    samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    fxaa_.sceneSampler = vkCtx_->getOrCreateSampler(samplerInfo);
    if (fxaa_.sceneSampler == VK_NULL_HANDLE) {
        LOG_ERROR("FXAA: failed to create sampler");
        destroyFXAAResources();
        return false;
    }

    // Descriptor set layout: binding 0 = combined image sampler
    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount = 1;
    layoutInfo.pBindings = &binding;
    vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &fxaa_.descSetLayout);

    constexpr uint32_t setCount = FXAAState::DESC_SET_COUNT;
    VkDescriptorPoolSize poolSize{};
    poolSize.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    poolSize.descriptorCount = setCount;
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = setCount;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;
    vkCreateDescriptorPool(device, &poolInfo, nullptr, &fxaa_.descPool);

    VkDescriptorSetLayout layouts[setCount];
    for (auto& layout : layouts) layout = fxaa_.descSetLayout;
    VkDescriptorSetAllocateInfo dsAllocInfo{};
    dsAllocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsAllocInfo.descriptorPool = fxaa_.descPool;
    dsAllocInfo.descriptorSetCount = setCount;
    dsAllocInfo.pSetLayouts = layouts;
    vkAllocateDescriptorSets(device, &dsAllocInfo, fxaa_.descSet);

    // Bind the resolved 1x sceneColor to all per-frame sets
    VkDescriptorImageInfo imgInfo{};
    imgInfo.sampler = fxaa_.sceneSampler;
    imgInfo.imageView = fxaa_.sceneColor.imageView;
    imgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    for (auto& descSet : fxaa_.descSet) {
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = descSet;
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo = &imgInfo;
        vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    }

    // Pipeline layout - push constant holds vec4(rcpFrame.xy, sharpness, pad)
    VkPushConstantRange pc{};
    pc.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    pc.offset = 0;
    pc.size = 16;  // vec4
    VkPipelineLayoutCreateInfo plCI{};
    plCI.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plCI.setLayoutCount = 1;
    plCI.pSetLayouts = &fxaa_.descSetLayout;
    plCI.pushConstantRangeCount = 1;
    plCI.pPushConstantRanges = &pc;
    vkCreatePipelineLayout(device, &plCI, nullptr, &fxaa_.pipelineLayout);

    // FXAA pipeline - fullscreen triangle into the swapchain render pass
    // Uses VK_SAMPLE_COUNT_1_BIT: it always runs after MSAA resolve.
    VkShaderModule vertMod, fragMod;
    if (!vertMod.loadFromFile(device, "assets/shaders/postprocess.vert.spv") ||
        !fragMod.loadFromFile(device, "assets/shaders/fxaa.frag.spv")) {
        LOG_ERROR("FXAA: failed to load shaders");
        destroyFXAAResources();
        return false;
    }

    fxaa_.pipeline = PipelineBuilder()
        .setShaders(vertMod.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                    fragMod.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
        .setVertexInput({}, {})
        .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
        .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
        .setNoDepthTest()
        .setColorBlendAttachment(PipelineBuilder::blendDisabled())
        .setMultisample(VK_SAMPLE_COUNT_1_BIT)  // the overlay pass is always 1x
        .setLayout(fxaa_.pipelineLayout)
        .setRenderPass(vkCtx_->getOverlayRenderPass())
        .setDynamicStates(viewportAndScissorDynamic())
        .build(device, vkCtx_->getPipelineCache());

    vertMod.destroy();
    fragMod.destroy();

    if (!fxaa_.pipeline) {
        LOG_ERROR("FXAA: failed to create pipeline");
        destroyFXAAResources();
        return false;
    }

    LOG_INFO("FXAA: initialized successfully");
    return true;
}

void PostProcessPipeline::destroyFXAAResources() {
    if (!vkCtx_) return;
    // Whatever was made over these targets is stale from here, whatever
    // handles the next ones are given (targetsGeneration).
    ++targetsGeneration_;
    VkDevice device = vkCtx_->getDevice();
    VmaAllocator alloc = vkCtx_->getAllocator();
    ::wowee::rendering::deviceWaitIdle(device);

    destroy(device, fxaa_.pipeline);
    destroy(device, fxaa_.pipelineLayout);
    if (fxaa_.descPool)       { vkDestroyDescriptorPool(device, fxaa_.descPool, nullptr);       fxaa_.descPool = VK_NULL_HANDLE; for (auto& s : fxaa_.descSet) s = VK_NULL_HANDLE; }
    destroy(device, fxaa_.descSetLayout);
    if (fxaa_.sceneFramebuffer) { vkDestroyFramebuffer(device, fxaa_.sceneFramebuffer, nullptr); fxaa_.sceneFramebuffer = VK_NULL_HANDLE; }
    if (fxaa_.sharpenFramebuffer) { vkDestroyFramebuffer(device, fxaa_.sharpenFramebuffer, nullptr); fxaa_.sharpenFramebuffer = VK_NULL_HANDLE; }
    fxaa_.sceneSampler = VK_NULL_HANDLE; // Owned by VkContext sampler cache
    destroyImage(device, alloc, fxaa_.sceneDepthResolve);
    destroyImage(device, alloc, fxaa_.sceneMsaaColor);
    destroyImage(device, alloc, fxaa_.sceneDepth);
    destroyImage(device, alloc, fxaa_.sceneColor);
}

void PostProcessPipeline::renderFXAAPass() {
    if (!fxaa_.pipeline || currentCmd_ == VK_NULL_HANDLE) return;
    VkExtent2D ext = vkCtx_->getSwapchainExtent();

    uint32_t fi = vkCtx_->getCurrentFrame();
    vkCmdBindPipeline(currentCmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, fxaa_.pipeline);
    vkCmdBindDescriptorSets(currentCmd_, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            fxaa_.pipelineLayout, 0, 1, &fxaa_.descSet[fi], 0, nullptr);

    // Pass rcpFrame + sharpness + effect flag (vec4, 16 bytes). The sharpness
    // slot drove an unsharp mask that stood in for RCAS while FXAA replaced
    // it under the upscaler; RCAS runs ahead of FXAA now, so it stays at zero.
    const float sharpness = 0.0f;
    float pc[4] = {
        1.0f / static_cast<float>(ext.width),
        1.0f / static_cast<float>(ext.height),
        sharpness,
        0.0f
    };
    vkCmdPushConstants(currentCmd_, fxaa_.pipelineLayout,
                       VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, pc);

    vkCmdDraw(currentCmd_, 3, 1, 0, 0);  // fullscreen triangle
}

} // namespace rendering
} // namespace wowee
