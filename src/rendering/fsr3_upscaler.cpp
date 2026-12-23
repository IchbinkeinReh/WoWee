#include "rendering/fsr3_upscaler.hpp"

#include "rendering/vk_context.hpp"
#include "core/logger.hpp"

#include <ffx_fsr3upscaler.h>
#include <ffx_vk.h>
#include <ffx_wowee_fsr3_permutation_set.h>

#include <cstdlib>
#include <cwchar>
#include <string>
#include <vector>

namespace wowee {
namespace rendering {

namespace {

// The context's flags: what the committed permutations were built for.
constexpr uint32_t kContextFlags = FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED;
static_assert(WOWEE_FSR3_ONLY_HDR_COLOR_INPUT == ((kContextFlags & FFX_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE) != 0),
              "the colour range must match the built permutations");
static_assert(WOWEE_FSR3_ONLY_LOW_RESOLUTION_MOTION_VECTORS ==
                  ((kContextFlags & FFX_FSR3UPSCALER_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS) == 0),
              "the motion vectors' size must match the built permutations");
static_assert(WOWEE_FSR3_ONLY_JITTERED_MOTION_VECTORS ==
                  ((kContextFlags & FFX_FSR3UPSCALER_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION) != 0),
              "the motion vectors' jitter must match the built permutations");
static_assert(WOWEE_FSR3_ONLY_INVERTED_DEPTH == ((kContextFlags & FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED) != 0),
              "the depth direction must match the built permutations");

// One world unit is a yard.
constexpr float kMetresPerUnit = 0.9144f;

// The backend reads the device's 16-bit support from what the GPU offers;
// the 16-bit permutations also need it enabled, which VkContext decides. Read
// while the context is made, on this thread.
FfxGetDeviceCapabilitiesFunc g_backendCapabilities = nullptr;
bool g_halfPrecisionEnabled = false;

FfxErrorCode capabilitiesAsEnabled(FfxInterface* backend, FfxDeviceCapabilities* caps) {
    const FfxErrorCode rc = g_backendCapabilities(backend, caps);
    if (rc == FFX_OK && caps) caps->fp16Supported = caps->fp16Supported && g_halfPrecisionEnabled;
    return rc;
}

void messageFromFsr(FfxApiMsgType type, const wchar_t* message) {
    if (!message) return;
    std::string text;
    for (const wchar_t* p = message; *p; ++p) text += (*p < 128) ? static_cast<char>(*p) : '?';
    if (type == FFX_API_MESSAGE_TYPE_ERROR) LOG_WARNING("FSR 3.1: ", text);
    else LOG_INFO("FSR 3.1: ", text);
}

FfxApiResource textureResource(VkImage image, VkFormat format, uint32_t width, uint32_t height,
                               uint32_t usage, uint32_t state) {
    FfxApiResourceDescription desc{};
    desc.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    desc.format = ffxGetSurfaceFormatVK(format);
    desc.width = width;
    desc.height = height;
    desc.depth = 1;
    desc.mipCount = 1;
    desc.flags = FFX_API_RESOURCE_FLAGS_NONE;
    desc.usage = usage;
    return ffxGetResourceVK(reinterpret_cast<void*>(image), desc, nullptr,
                            static_cast<FfxApiResourceState>(state));
}

void imageBarrier(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect,
                  VkImageLayout from, VkImageLayout to,
                  VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                  VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {aspect, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

}  // namespace

struct Fsr3Upscaler::Backend {
    FfxFsr3UpscalerContext context{};
    std::vector<unsigned char> scratch;
    bool contextMade = false;
};

uint32_t Fsr3Upscaler::jitterPhaseCount(uint32_t renderWidth, uint32_t displayWidth) {
    if (renderWidth == 0) return 1;
    const int32_t n = ffxFsr3UpscalerGetJitterPhaseCount(static_cast<int32_t>(renderWidth),
                                                         static_cast<int32_t>(displayWidth));
    return n < 1 ? 1u : static_cast<uint32_t>(n);
}

Fsr3Upscaler::Fsr3Upscaler() = default;
Fsr3Upscaler::~Fsr3Upscaler() { destroy(); }

bool Fsr3Upscaler::initialize(VkContext* ctx, uint32_t renderWidth, uint32_t renderHeight,
                              uint32_t outputWidth, uint32_t outputHeight) {
    destroy();
    error_.clear();
    if (!ctx || renderWidth == 0 || renderHeight == 0 || outputWidth == 0 || outputHeight == 0) {
        error_ = "no device or no size";
        return false;
    }
    // The backend calls Vulkan 1.1's entry points (vkGetPhysicalDeviceFeatures2).
    if (ctx->getInstanceApiVersion() < VK_API_VERSION_1_1) {
        error_ = "needs Vulkan 1.1";
        return false;
    }
    if (!ctx->areStorageImagesWithoutFormatEnabled()) {
        error_ = "the device cannot read and write storage images without a format";
        return false;
    }
    ctx_ = ctx;
    renderWidth_ = renderWidth;
    renderHeight_ = renderHeight;
    outputWidth_ = outputWidth;
    outputHeight_ = outputHeight;

    // Written by its compute shaders as a storage image; 8-bit RGBA is one
    // every Vulkan device must store to. The sharpening pass samples it.
    output_ = createImage(ctx_->getDevice(), ctx_->getAllocator(), outputWidth_, outputHeight_,
                          VK_FORMAT_R8G8B8A8_UNORM,
                          VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (!output_.image) {
        error_ = "no memory for the output image";
        destroy();
        return false;
    }

    // The shared targets, at the render size, in the formats
    // ffxFsr3UpscalerGetSharedResourceDescriptions gives them. Cleared by a
    // transfer on a reset, written and read as storage images.
    const VkImageUsageFlags sharedUsage =
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    dilatedDepth_ = createImage(ctx_->getDevice(), ctx_->getAllocator(), renderWidth_, renderHeight_,
                                VK_FORMAT_R32_SFLOAT, sharedUsage);
    dilatedMotion_ = createImage(ctx_->getDevice(), ctx_->getAllocator(), renderWidth_, renderHeight_,
                                 VK_FORMAT_R16G16_SFLOAT, sharedUsage);
    previousNearestDepth_ = createImage(ctx_->getDevice(), ctx_->getAllocator(), renderWidth_, renderHeight_,
                                        VK_FORMAT_R32_UINT, sharedUsage);
    sharedLaidOut_ = false;
    if (!dilatedDepth_.image || !dilatedMotion_.image || !previousNearestDepth_.image) {
        error_ = "no memory for the shared targets";
        destroy();
        return false;
    }

    backend_ = std::make_unique<Backend>();
    const size_t scratchSize = ffxGetScratchMemorySizeVK(ctx_->getPhysicalDevice(), FFX_FSR3UPSCALER_CONTEXT_COUNT);
    backend_->scratch.assign(scratchSize, 0);
    VkDeviceContext device{};
    device.vkDevice = ctx_->getDevice();
    device.vkPhysicalDevice = ctx_->getPhysicalDevice();
    device.vkDeviceProcAddr = vkGetDeviceProcAddr;

    FfxFsr3UpscalerContextDescription desc{};
    FfxErrorCode rc = ffxGetInterfaceVK(&desc.backendInterface, ffxGetDeviceVK(&device),
                                        backend_->scratch.data(), backend_->scratch.size(),
                                        FFX_FSR3UPSCALER_CONTEXT_COUNT);
    if (rc != FFX_OK) {
        error_ = "the Vulkan backend did not start (" + std::to_string(rc) + ")";
        destroy();
        return false;
    }
    g_backendCapabilities = desc.backendInterface.fpGetDeviceCapabilities;
    g_halfPrecisionEnabled = ctx_->areHalfPrecisionShadersEnabled();
    desc.backendInterface.fpGetDeviceCapabilities = capabilitiesAsEnabled;
    desc.flags = kContextFlags;
    desc.maxRenderSize = {renderWidth_, renderHeight_};
    desc.maxUpscaleSize = {outputWidth_, outputHeight_};
    desc.fpMessage = messageFromFsr;
    rc = ffxFsr3UpscalerContextCreate(&backend_->context, &desc);
    if (rc != FFX_OK) {
        error_ = "context creation failed (" + std::to_string(rc) + ")";
        destroy();
        return false;
    }
    backend_->contextMade = true;
    initialized_ = true;
    LOG_INFO("FSR 3.1.", FFX_FSR3UPSCALER_VERSION_PATCH, ": ", renderWidth_, "x", renderHeight_, " to ",
             outputWidth_, "x", outputHeight_, g_halfPrecisionEnabled ? " (16-bit shaders)" : " (32-bit shaders)");
    return true;
}

void Fsr3Upscaler::destroy() {
    if (!ctx_) return;
    if ((backend_ && backend_->contextMade) || output_.image || dilatedDepth_.image)
        vkDeviceWaitIdle(ctx_->getDevice());
    if (backend_ && backend_->contextMade) ffxFsr3UpscalerContextDestroy(&backend_->context);
    backend_.reset();
    for (AllocatedImage* image : {&output_, &dilatedDepth_, &dilatedMotion_, &previousNearestDepth_}) {
        destroyImage(ctx_->getDevice(), ctx_->getAllocator(), *image);
        *image = {};
    }
    sharedLaidOut_ = false;
    initialized_ = false;
    ctx_ = nullptr;
}

bool Fsr3Upscaler::record(VkCommandBuffer cmd, const Inputs& in, glm::vec2 jitterPixels, const View& view,
                          bool resetHistory) {
    if (!initialized_ || !in.color || !in.motion || !in.reactive || !in.depthImage) return false;
    const VkImageAspectFlags depthAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    const VkPipelineStageFlags compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;

    imageBarrier(cmd, in.color->image, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 compute | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    imageBarrier(cmd, in.depthImage, depthAspect,
                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | compute,
                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                 compute, VK_ACCESS_SHADER_READ_BIT);
    // Its last contents were drawn already; it is written whole.
    imageBarrier(cmd, output_.image, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                 compute, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT);

    // The shared targets once into GENERAL, where FSR 3.1 is told they are
    // and leaves them after every dispatch; what is in them carries over.
    if (!sharedLaidOut_) {
        for (VkImage image : {dilatedDepth_.image, dilatedMotion_.image, previousNearestDepth_.image}) {
            imageBarrier(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, compute | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        }
        sharedLaidOut_ = true;
        resetHistory = true;
    }

    const uint32_t read = FFX_API_RESOURCE_STATE_COMPUTE_READ;
    const uint32_t shared = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
    FfxFsr3UpscalerDispatchDescription d{};
    d.commandList = ffxGetCommandListVK(cmd);
    d.color = textureResource(in.color->image, in.color->format, renderWidth_, renderHeight_,
                              FFX_API_RESOURCE_USAGE_READ_ONLY, read);
    d.depth = textureResource(in.depthImage, in.depthFormat, renderWidth_, renderHeight_,
                              FFX_API_RESOURCE_USAGE_DEPTHTARGET, read);
    d.motionVectors = textureResource(in.motion->image, in.motion->format, renderWidth_, renderHeight_,
                                      FFX_API_RESOURCE_USAGE_READ_ONLY, read);
    d.reactive = textureResource(in.reactive->image, in.reactive->format, renderWidth_, renderHeight_,
                                 FFX_API_RESOURCE_USAGE_READ_ONLY, read);
    d.output = textureResource(output_.image, output_.format, outputWidth_, outputHeight_,
                               FFX_API_RESOURCE_USAGE_UAV, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    d.dilatedDepth = textureResource(dilatedDepth_.image, dilatedDepth_.format, renderWidth_, renderHeight_,
                                     FFX_API_RESOURCE_USAGE_UAV, shared);
    d.dilatedMotionVectors = textureResource(dilatedMotion_.image, dilatedMotion_.format, renderWidth_,
                                             renderHeight_, FFX_API_RESOURCE_USAGE_UAV, shared);
    d.reconstructedPrevNearestDepth = textureResource(previousNearestDepth_.image, previousNearestDepth_.format,
                                                      renderWidth_, renderHeight_, FFX_API_RESOURCE_USAGE_UAV,
                                                      shared);
    // exposure and transparencyAndComposition stay empty: FSR 3.1 has its
    // own defaults for both.
    d.jitterOffset = {jitterPixels.x, jitterPixels.y};
    // The vectors are in UV units; it takes pixels at the render size.
    d.motionVectorScale = {static_cast<float>(renderWidth_), static_cast<float>(renderHeight_)};
    d.renderSize = {renderWidth_, renderHeight_};
    d.upscaleSize = {outputWidth_, outputHeight_};
    d.enableSharpening = false;
    d.sharpness = 0.0f;
    d.frameTimeDelta = view.frameTimeMs;
    d.preExposure = 1.0f;
    d.reset = resetHistory;
    d.cameraNear = view.nearPlane;
    d.cameraFar = view.farPlane;
    d.cameraFovAngleVertical = view.fovYRadians;
    d.viewSpaceToMetersFactor = kMetresPerUnit;
    d.flags = 0;
    const FfxErrorCode rc = ffxFsr3UpscalerContextDispatch(&backend_->context, &d);

    imageBarrier(cmd, output_.image, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 compute, VK_ACCESS_SHADER_WRITE_BIT,
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    imageBarrier(cmd, in.depthImage, depthAspect,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                 compute, VK_ACCESS_SHADER_READ_BIT,
                 VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | compute,
                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT);
    if (rc != FFX_OK) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            LOG_WARNING("FSR 3.1: dispatch failed (", static_cast<int>(rc), ")");
        }
        return false;
    }
    return true;
}

}  // namespace rendering
}  // namespace wowee
