#include "rendering/xess_upscaler.hpp"

#include "rendering/vk_context.hpp"
#include "rendering/xess_runtime.hpp"
#include "core/logger.hpp"

#include <cmath>

namespace wowee {
namespace rendering {

XessUpscaler::~XessUpscaler() { destroy(); }

#if WOWEE_HAS_XESS

namespace {

xess_context_handle_t handle(void* p) { return static_cast<xess_context_handle_t>(p); }

// The client's render-scale steps (fsrScaleForChoice) to XeSS's settings,
// with its legacy factors: 1.3 = 77 %, 1.5 = 67 %, 1.7 = 59 %, 2.0 = 50 %,
// and 1.0 - native - its anti-aliasing mode.
xess_quality_settings_t qualityForScale(float scale) {
    if (scale >= 0.99f) return XESS_QUALITY_SETTING_AA;
    if (scale >= 0.72f) return XESS_QUALITY_SETTING_ULTRA_QUALITY;
    if (scale >= 0.63f) return XESS_QUALITY_SETTING_QUALITY;
    if (scale >= 0.545f) return XESS_QUALITY_SETTING_BALANCED;
    return XESS_QUALITY_SETTING_PERFORMANCE;
}

xess_vk_image_view_info viewInfo(VkImage image, VkImageView view, VkFormat format, VkImageAspectFlags aspect,
                                 uint32_t width, uint32_t height) {
    xess_vk_image_view_info info{};
    info.image = image;
    info.imageView = view;
    info.format = format;
    info.subresourceRange = {aspect, 0, 1, 0, 1};
    info.width = width;
    info.height = height;
    return info;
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

void logFromXess(const char* message, xess_logging_level_t level) {
    if (!message) return;
    if (level >= XESS_LOGGING_LEVEL_ERROR) LOG_WARNING("XeSS: ", message);
    else LOG_INFO("XeSS: ", message);
}

}  // namespace

bool XessUpscaler::createContext(VkContext* ctx, uint32_t outputWidth, uint32_t outputHeight, float renderScale,
                                 uint32_t& renderWidth, uint32_t& renderHeight) {
    destroy();
    error_.clear();
    XessRuntime& xess = XessRuntime::get();
    if (!ctx || !ctx->isXessDeviceReady() || !xess.loaded()) {
        error_ = xess.unavailableReason().empty() ? "XeSS is not available" : xess.unavailableReason();
        return false;
    }
    ctx_ = ctx;
    xess_context_handle_t h = nullptr;
    xess_result_t rc = xess.vkCreateContext(ctx->getInstance(), ctx->getPhysicalDevice(), ctx->getDevice(), &h);
    if (rc != XESS_RESULT_SUCCESS || !h) {
        error_ = "context creation failed (" + std::to_string(rc) + ")";
        return false;
    }
    context_ = h;
    xess.setLoggingCallback(h, XESS_LOGGING_LEVEL_WARNING, logFromXess);
    if (xess.isOptimalDriver(h) == XESS_RESULT_WARNING_OLD_DRIVER) {
        LOG_WARNING("XeSS: the GPU driver is older than XeSS recommends");
    }
    xess.forceLegacyScaleFactors(h, true);

    quality_ = qualityForScale(renderScale);
    const xess_2d_t out{outputWidth, outputHeight};
    xess_2d_t optimal{}, minimum{}, maximum{};
    rc = xess.getOptimalInputResolution(h, &out, static_cast<xess_quality_settings_t>(quality_),
                                        &optimal, &minimum, &maximum);
    if (rc != XESS_RESULT_SUCCESS || optimal.x == 0 || optimal.y == 0) {
        error_ = "no render size for " + std::to_string(outputWidth) + "x" + std::to_string(outputHeight) +
                 " (" + std::to_string(rc) + ")";
        destroy();
        return false;
    }
    outputWidth_ = outputWidth;
    outputHeight_ = outputHeight;
    renderWidth_ = renderWidth = optimal.x;
    renderHeight_ = renderHeight = optimal.y;
    return true;
}

bool XessUpscaler::initialize(VkFormat colorFormat) {
    if (!context_ || !ctx_) return false;
    XessRuntime& xess = XessRuntime::get();
    xess_context_handle_t h = handle(context_);

    // Written by its compute shaders through a storage image of the colour's
    // own format, read by the sharpening pass.
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(ctx_->getPhysicalDevice(), colorFormat, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
        error_ = "the GPU cannot write the picture's format from a shader";
        return false;
    }
    output_ = createImage(ctx_->getDevice(), ctx_->getAllocator(), outputWidth_, outputHeight_, colorFormat,
                          VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (!output_.image) {
        error_ = "no memory for the output image";
        return false;
    }

    xess_vk_init_params_t init{};
    init.outputResolution = {outputWidth_, outputHeight_};
    init.qualitySetting = static_cast<xess_quality_settings_t>(quality_);
    init.initFlags = XESS_INIT_FLAG_INVERTED_DEPTH | XESS_INIT_FLAG_LDR_INPUT_COLOR |
                     XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK;
    const xess_result_t rc = xess.vkInit(h, &init);
    if (rc != XESS_RESULT_SUCCESS) {
        error_ = "initialisation failed (" + std::to_string(rc) + ")";
        return false;
    }
    // The vectors are in UV units, current to previous; XeSS takes pixels.
    xess.setVelocityScale(h, static_cast<float>(renderWidth_), static_cast<float>(renderHeight_));
    initialized_ = true;
    LOG_INFO("XeSS: ", renderWidth_, "x", renderHeight_, " to ", outputWidth_, "x", outputHeight_,
             " (quality ", quality_, ")");
    return true;
}

void XessUpscaler::destroy() {
    if (!ctx_) return;
    if (context_ || output_.image) vkDeviceWaitIdle(ctx_->getDevice());
    if (context_) {
        XessRuntime::get().destroyContext(handle(context_));
        context_ = nullptr;
    }
    destroyImage(ctx_->getDevice(), ctx_->getAllocator(), output_);
    output_ = {};
    initialized_ = false;
    ctx_ = nullptr;
}

bool XessUpscaler::record(VkCommandBuffer cmd, const Inputs& in, glm::vec2 jitterPixels, bool resetHistory) {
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

    xess_vk_execute_params_t p{};
    p.colorTexture = viewInfo(in.color->image, in.color->imageView, in.color->format, VK_IMAGE_ASPECT_COLOR_BIT,
                              renderWidth_, renderHeight_);
    p.velocityTexture = viewInfo(in.motion->image, in.motion->imageView, in.motion->format,
                                 VK_IMAGE_ASPECT_COLOR_BIT, renderWidth_, renderHeight_);
    p.depthTexture = viewInfo(in.depthImage, in.depthView, in.depthFormat, depthAspect, renderWidth_, renderHeight_);
    p.responsivePixelMaskTexture = viewInfo(in.reactive->image, in.reactive->imageView, in.reactive->format,
                                            VK_IMAGE_ASPECT_COLOR_BIT, renderWidth_, renderHeight_);
    p.outputTexture = viewInfo(output_.image, output_.imageView, output_.format, VK_IMAGE_ASPECT_COLOR_BIT,
                               outputWidth_, outputHeight_);
    p.jitterOffsetX = jitterPixels.x;
    p.jitterOffsetY = jitterPixels.y;
    p.exposureScale = 1.0f;
    p.resetHistory = resetHistory ? 1u : 0u;
    p.inputWidth = renderWidth_;
    p.inputHeight = renderHeight_;
    const xess_result_t rc = XessRuntime::get().vkExecute(handle(context_), cmd, &p);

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
    if (rc != XESS_RESULT_SUCCESS) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            LOG_WARNING("XeSS: execute failed (", static_cast<int>(rc), ")");
        }
        return false;
    }
    return true;
}

#else

bool XessUpscaler::createContext(VkContext*, uint32_t, uint32_t, float, uint32_t&, uint32_t&) {
    error_ = XessRuntime::get().unavailableReason().empty() ? "this build has no XeSS"
                                                           : XessRuntime::get().unavailableReason();
    return false;
}
bool XessUpscaler::initialize(VkFormat) { return false; }
void XessUpscaler::destroy() {}
bool XessUpscaler::record(VkCommandBuffer, const Inputs&, glm::vec2, bool) { return false; }

#endif

}  // namespace rendering
}  // namespace wowee
