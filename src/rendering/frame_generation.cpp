#include "rendering/frame_generation.hpp"

#include "core/frame_profiler.hpp"
#include "core/logger.hpp"
#include "rendering/fsr3_upscaler.hpp"
#include "rendering/vk_context.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>

#if WOWEE_HAS_FSR3_FRAMEGEN
#include <ffx_api.h>
#include <ffx_framegeneration.h>
#include <vk/ffx_api_vk.h>
#include <vk/ffx_api_framegeneration_vk.h>
#include <ffx_wowee_fsr3_framegen_permutation_set.h>

// Patched into AMD's FrameInterpolationSwapchainVK_UiComposition.cpp.
void ffxWoweeReleaseUiComposition(const VkAllocationCallbacks* pAllocator);
#endif

namespace wowee {
namespace rendering {

#if WOWEE_HAS_FSR3_FRAMEGEN

namespace {

// The context's flags: what the committed permutations were built for
// (tools/fsr3/build_fsr3_framegen_permutations.py). Motion vectors at the
// render size, without the jitter in them, and depth from 1 near to 0 far.
constexpr uint32_t kContextFlags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;
static_assert(WOWEE_FSR3_ONLY_FRAMEINTERPOLATION_LOW_RES_MOTION_VECTORS ==
                  ((kContextFlags & FFX_FRAMEGENERATION_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS) == 0),
              "the motion vectors' size must match the built permutations");
static_assert(WOWEE_FSR3_ONLY_FRAMEINTERPOLATION_JITTER_MOTION_VECTORS ==
                  ((kContextFlags & FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION) != 0),
              "the motion vectors' jitter must match the built permutations");
static_assert(WOWEE_FSR3_ONLY_FRAMEINTERPOLATION_INVERTED_DEPTH ==
                  ((kContextFlags & FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED) != 0),
              "the depth direction must match the built permutations");
static_assert(WOWEE_FSR3_ONLY_OPTICALFLOW_HDR_COLOR_INPUT ==
                  ((kContextFlags & FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE) != 0),
              "the colour range must match the built permutations");

void messageFromFsr(uint32_t type, const wchar_t* message) {
    if (!message) return;
    std::string text;
    for (const wchar_t* p = message; *p; ++p) text += (*p < 128) ? static_cast<char>(*p) : '?';
    if (type == FFX_API_MESSAGE_TYPE_ERROR) LOG_WARNING("FSR 3 frame generation: ", text);
    else LOG_INFO("FSR 3 frame generation: ", text);
}

// The game queue is the client's own graphics queue, which its loaders
// submit to as well: the swap chain's submits there go through the same lock
// (queueSubmit). Its own two queues are its alone.
VkQueue g_gameQueue = VK_NULL_HANDLE;
// The one that is up, for beforeDeviceWait.
std::atomic<FrameGeneration*> g_live{nullptr};
VkResult submitOnGameQueue(uint32_t count, const VkSubmitInfo* submits, VkFence fence) {
    return queueSubmit(g_gameQueue, count, submits, fence);
}

std::atomic<uint64_t> g_generated{0};

ffxReturnCode_t generate(ffxDispatchDescFrameGeneration* params, void* user) {
    // Called by the swap chain's present, on the thread presenting.
    WOWEE_PROFILE_SCOPE("frame generation: record the in-between frame", Cpu);
    const ffxReturnCode_t rc = ffxDispatch(static_cast<ffxContext*>(user), &params->header);
    if (rc == FFX_API_RETURN_OK) g_generated.fetch_add(params->numGeneratedFrames, std::memory_order_relaxed);
    return rc;
}

FfxApiResource textureResource(VkImage image, VkFormat format, uint32_t width, uint32_t height, uint32_t usage,
                               uint32_t state) {
    FfxApiResourceDescription desc{};
    desc.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    desc.format = ffxApiGetSurfaceFormatVK(format);
    desc.width = width;
    desc.height = height;
    desc.depth = 1;
    desc.mipCount = 1;
    desc.flags = FFX_API_RESOURCE_FLAGS_NONE;
    desc.usage = usage;
    return ffxApiGetResourceVK(reinterpret_cast<void*>(image), desc, state);
}

std::string codeText(const char* what, ffxReturnCode_t rc) {
    return std::string(what) + " (" + std::to_string(rc) + ")";
}

}  // namespace

struct FrameGeneration::Impl {
    VkDevice device = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    ffxContext swapchainContext = nullptr;
    ffxContext generationContext = nullptr;
    ffxQueryDescSwapchainReplacementFunctionsVK fns{};
    VkExtent2D extent{};
    uint64_t frameId = 1;
    uint64_t preparedFrameId = 0;
    std::chrono::steady_clock::time_point lastResetLogged{};
};

FrameGeneration::FrameGeneration() = default;
FrameGeneration::~FrameGeneration() { destroy(); }

bool FrameGeneration::compiledIn() { return true; }
std::string FrameGeneration::buildReason(bool) { return {}; }

bool FrameGeneration::live() const { return impl_ && impl_->swapchain != VK_NULL_HANDLE; }

bool FrameGeneration::create(VkPhysicalDevice physicalDevice, VkDevice device, const Queues& queues,
                             const VkSwapchainCreateInfoKHR& createInfo, VkSwapchainKHR* swapchain) {
    destroy();
    error_.clear();
    if (!swapchain || queues.game == VK_NULL_HANDLE || queues.present == VK_NULL_HANDLE ||
        queues.acquire == VK_NULL_HANDLE) {
        error_ = "the GPU has too few queues for it";
        return false;
    }
    impl_ = std::make_unique<Impl>();
    impl_->device = device;
    impl_->extent = createInfo.imageExtent;
    g_gameQueue = queues.game;
    g_generated.store(0, std::memory_order_relaxed);

    ffxConfigureDescGlobalDebug debug{};
    debug.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG;
    debug.fpMessage = messageFromFsr;
    debug.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
    ffxConfigure(nullptr, &debug.header);

    ffxCreateContextDescFrameGenerationSwapChainVK scDesc{};
    scDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK;
    scDesc.physicalDevice = physicalDevice;
    scDesc.device = device;
    VkSwapchainKHR made = VK_NULL_HANDLE;
    scDesc.swapchain = &made;
    scDesc.createInfo = createInfo;
    scDesc.createInfo.oldSwapchain = VK_NULL_HANDLE;
    scDesc.gameQueue = {queues.game, queues.gameFamily, submitOnGameQueue};
    scDesc.asyncComputeQueue = {VK_NULL_HANDLE, queues.gameFamily, nullptr};
    scDesc.presentQueue = {queues.present, queues.presentFamily, nullptr};
    scDesc.imageAcquireQueue = {queues.acquire, queues.acquireFamily, nullptr};
    ffxCreateContextDescFrameGenerationSwapChainVersionVK scVersion{};
    scVersion.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_VK;
    scVersion.version = FFX_FRAMEGENERATION_SWAPCHAIN_VK_VERSION;
    scDesc.header.pNext = &scVersion.header;
    ffxReturnCode_t rc = ffxCreateContext(&impl_->swapchainContext, &scDesc.header, nullptr);
    if (rc != FFX_API_RETURN_OK || made == VK_NULL_HANDLE) {
        error_ = codeText("its swap chain could not be made", rc);
        impl_->swapchainContext = nullptr;
        impl_.reset();
        return false;
    }
    impl_->swapchain = made;

    impl_->fns.header.type = FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_FUNCTIONS_VK;
    rc = ffxQuery(&impl_->swapchainContext, &impl_->fns.header);
    if (rc != FFX_API_RETURN_OK || !impl_->fns.pOutAcquireNextImageKHR || !impl_->fns.pOutQueuePresentKHR ||
        !impl_->fns.pOutGetSwapchainImagesKHR || !impl_->fns.pOutDestroySwapchainFFXAPI) {
        error_ = codeText("its swap chain gave no functions", rc);
        destroy();
        return false;
    }

    ffxCreateContextDescFrameGeneration fgDesc{};
    fgDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    fgDesc.flags = kContextFlags;
    fgDesc.displaySize = {createInfo.imageExtent.width, createInfo.imageExtent.height};
    fgDesc.maxRenderSize = fgDesc.displaySize;
    fgDesc.backBufferFormat = ffxApiGetSurfaceFormatVK(createInfo.imageFormat);
    ffxCreateBackendVKDesc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    backend.deviceContext.vkDevice = device;
    backend.deviceContext.vkPhysicalDevice = physicalDevice;
    backend.deviceContext.vkDeviceProcAddr = vkGetDeviceProcAddr;
    ffxCreateContextDescFrameGenerationVersion fgVersion{};
    fgVersion.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    fgVersion.version = FFX_FRAMEGENERATION_VERSION;
    fgDesc.header.pNext = &backend.header;
    backend.header.pNext = &fgVersion.header;
    rc = ffxCreateContext(&impl_->generationContext, &fgDesc.header, nullptr);
    if (rc != FFX_API_RETURN_OK) {
        error_ = codeText("its context could not be made", rc);
        impl_->generationContext = nullptr;
        destroy();
        return false;
    }

    *swapchain = made;
    g_live.store(this);
    LOG_WARNING("FSR 3 frame generation: on, ", createInfo.imageExtent.width, "x", createInfo.imageExtent.height,
                " (AMD FidelityFX SDK 2.4.0, frame generation ", FFX_FRAMEGENERATION_VERSION_MAJOR, ".",
                FFX_FRAMEGENERATION_VERSION_MINOR, ".", FFX_FRAMEGENERATION_VERSION_PATCH, ")");
    return true;
}

void FrameGeneration::waitForPresents() {
    if (!impl_ || !impl_->swapchainContext) return;
    ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK wait{};
    wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK;
    ffxDispatch(&impl_->swapchainContext, &wait.header);
}

VkQueue FrameGeneration::beforeDeviceWait() {
    FrameGeneration* live = g_live.load();
    if (!live) return VK_NULL_HANDLE;
    if (!core::FrameProfiler::isMainThread()) return g_gameQueue;
    live->waitForPresents();
    return VK_NULL_HANDLE;
}

void FrameGeneration::destroy() {
    if (!impl_) return;
    g_live.store(nullptr);
    waitForPresents();
    // And for what those presents submitted: the caller's own device wait
    // came before them, and the images they read go next.
    if (impl_->device) ::wowee::rendering::deviceWaitIdle(impl_->device);
    if (impl_->generationContext) {
        // Generation off and its callback gone before the context is.
        ffxConfigureDescFrameGeneration off{};
        off.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        off.swapChain = impl_->swapchain;
        off.frameGenerationEnabled = false;
        off.frameID = impl_->frameId;
        ffxConfigure(&impl_->generationContext, &off.header);
        ffxDestroyContext(&impl_->generationContext, nullptr);
        impl_->generationContext = nullptr;
    }
    if (impl_->swapchainContext) {
        ffxDestroyContext(&impl_->swapchainContext, nullptr);
        impl_->swapchainContext = nullptr;
    }
    if (impl_->swapchain != VK_NULL_HANDLE && impl_->fns.pOutDestroySwapchainFFXAPI) {
        impl_->fns.pOutDestroySwapchainFFXAPI(impl_->device, impl_->swapchain, nullptr, nullptr);
    }
    // The swap chain's interface composition keeps its pipelines across swap
    // chains, for the device; freed here while the device still stands.
    ::ffxWoweeReleaseUiComposition(nullptr);
    impl_.reset();
    g_gameQueue = VK_NULL_HANDLE;
    core::FrameProfiler::get().setShownFrames(0);
}

VkResult FrameGeneration::getImages(VkSwapchainKHR swapchain, uint32_t* count, VkImage* images) {
    if (!live()) return VK_ERROR_INITIALIZATION_FAILED;
    return impl_->fns.pOutGetSwapchainImagesKHR(impl_->device, swapchain, count, images);
}

VkResult FrameGeneration::acquire(VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore,
                                  uint32_t* index) {
    if (!live()) return VK_ERROR_OUT_OF_DATE_KHR;
    return impl_->fns.pOutAcquireNextImageKHR(impl_->device, swapchain, timeout, semaphore, VK_NULL_HANDLE, index);
}

VkResult FrameGeneration::present(VkQueue queue, const VkPresentInfoKHR* info) {
    if (!live()) return VK_ERROR_OUT_OF_DATE_KHR;
    return impl_->fns.pOutQueuePresentKHR(queue, info);
}

uint64_t FrameGeneration::shownFrames() const {
    if (!live() || !impl_->fns.pOutGetLastPresentCountFFXAPI) return 0;
    return impl_->fns.pOutGetLastPresentCountFFXAPI(impl_->swapchain);
}

uint64_t FrameGeneration::generatedFrames() const { return g_generated.load(std::memory_order_relaxed); }

bool FrameGeneration::prepare(const PrepareInputs& in) {
    if (!live() || !impl_->generationContext || in.cmd == VK_NULL_HANDLE || !in.depth || !in.motion) return false;
    ffxDispatchDescFrameGenerationPrepareV2 d{};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    d.frameID = impl_->frameId;
    d.flags = 0;
    d.commandList = in.cmd;
    d.renderSize = {in.renderWidth, in.renderHeight};
    d.jitterOffset = {in.jitterPixels.x, in.jitterPixels.y};
    // The vectors are in UV units; it takes pixels at the render size.
    d.motionVectorScale = {static_cast<float>(in.renderWidth), static_cast<float>(in.renderHeight)};
    d.frameTimeDelta = in.frameTimeMs;
    d.reset = in.reset;
    d.cameraNear = in.nearPlane;
    d.cameraFar = in.farPlane;
    d.cameraFovAngleVertical = in.fovYRadians;
    d.viewSpaceToMetersFactor = kFsrMetresPerUnit;
    d.depth = textureResource(in.depth, in.depthFormat, in.renderWidth, in.renderHeight,
                              FFX_API_RESOURCE_USAGE_DEPTHTARGET, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.motionVectors = textureResource(in.motion, in.motionFormat, in.renderWidth, in.renderHeight,
                                      FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    const glm::vec3* vectors[] = {&in.cameraPosition, &in.cameraUp, &in.cameraRight, &in.cameraForward};
    float* targets[] = {d.cameraPosition, d.cameraUp, d.cameraRight, d.cameraForward};
    for (int i = 0; i < 4; ++i) {
        for (int c = 0; c < 3; ++c) targets[i][c] = (*vectors[i])[c];
    }
    const ffxReturnCode_t rc = ffxDispatch(&impl_->generationContext, &d.header);
    if (rc != FFX_API_RETURN_OK) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            LOG_WARNING("FSR 3 frame generation: preparing failed (", rc, ")");
        }
        return false;
    }
    impl_->preparedFrameId = impl_->frameId;
    // A cut (teleport, loading screen, camera jump): the frame made before
    // this one repeats it rather than blending across the cut. Said at most
    // every two seconds - a fast turn can cut on frame after frame.
    if (in.reset) {
        const auto now = std::chrono::steady_clock::now();
        if (now - impl_->lastResetLogged > std::chrono::seconds(2)) {
            impl_->lastResetLogged = now;
            LOG_WARNING("FSR 3 frame generation: history reset (a cut) at frame ", impl_->frameId);
        }
    }
    return true;
}

void FrameGeneration::configure(VkImage ui, VkImage hudless, VkFormat uiFormat, VkExtent2D extent) {
    if (!live()) return;
    ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceVK uiDesc{};
    uiDesc.header.type = FFX_API_CONFIGURE_DESC_TYPE_FGSWAPCHAIN_REGISTERUIRESOURCE_VK;
    if (ui != VK_NULL_HANDLE) {
        uiDesc.uiResource = textureResource(ui, uiFormat, extent.width, extent.height,
                                            FFX_API_RESOURCE_USAGE_READ_ONLY,
                                            FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        // Copied by the swap chain when the frame is presented, so the next
        // frame may draw into it while this one is still being shown.
        uiDesc.flags = FFX_FRAMEGENERATION_UI_COMPOSITION_FLAG_USE_PREMUL_ALPHA |
                       FFX_FRAMEGENERATION_UI_COMPOSITION_FLAG_ENABLE_INTERNAL_UI_DOUBLE_BUFFERING;
    }
    ffxConfigure(&impl_->swapchainContext, &uiDesc.header);

    ffxConfigureDescFrameGeneration config{};
    config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    config.swapChain = impl_->swapchain;
    config.frameGenerationCallback = generate;
    config.frameGenerationCallbackUserContext = &impl_->generationContext;
    config.frameGenerationEnabled = impl_->preparedFrameId == impl_->frameId;
    config.allowAsyncWorkloads = false;
    config.flags = 0;
    // WOWEE_FG_ONLY_GENERATED: only the in-between frames shown, so that what
    // they look like can be seen and captured from the screen.
    static const bool onlyGenerated = std::getenv("WOWEE_FG_ONLY_GENERATED") != nullptr;
    config.onlyPresentGenerated = onlyGenerated;
    config.generationRect = {0, 0, static_cast<int32_t>(impl_->extent.width),
                             static_cast<int32_t>(impl_->extent.height)};
    config.frameID = impl_->frameId;
    // Read on the game queue by the generation this frame's present records
    // (allowAsyncWorkloads off), before the next frame's commands.
    if (hudless != VK_NULL_HANDLE) {
        config.HUDLessColor = textureResource(hudless, uiFormat, extent.width, extent.height,
                                              FFX_API_RESOURCE_USAGE_READ_ONLY,
                                              FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    }
    const ffxReturnCode_t rc = ffxConfigure(&impl_->generationContext, &config.header);
    if (rc != FFX_API_RETURN_OK) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            LOG_WARNING("FSR 3 frame generation: configuring failed (", rc, ")");
        }
    }
    ++impl_->frameId;
}

#else  // !WOWEE_HAS_FSR3_FRAMEGEN

struct FrameGeneration::Impl {};

FrameGeneration::FrameGeneration() = default;
FrameGeneration::~FrameGeneration() = default;

bool FrameGeneration::compiledIn() { return false; }
std::string FrameGeneration::buildReason(bool german) {
    return german ? "AMDs Swapchain für die Bildgenerierung gibt es nur unter Windows auf x86-64."
                  : "AMD's frame generation swap chain runs on Windows x86-64 only.";
}
bool FrameGeneration::create(VkPhysicalDevice, VkDevice, const Queues&, const VkSwapchainCreateInfoKHR&,
                             VkSwapchainKHR*) {
    error_ = buildReason();
    return false;
}
void FrameGeneration::destroy() {}
void FrameGeneration::waitForPresents() {}
VkQueue FrameGeneration::beforeDeviceWait() { return VK_NULL_HANDLE; }
bool FrameGeneration::live() const { return false; }
VkResult FrameGeneration::getImages(VkSwapchainKHR, uint32_t*, VkImage*) { return VK_ERROR_INITIALIZATION_FAILED; }
VkResult FrameGeneration::acquire(VkSwapchainKHR, uint64_t, VkSemaphore, uint32_t*) {
    return VK_ERROR_INITIALIZATION_FAILED;
}
VkResult FrameGeneration::present(VkQueue, const VkPresentInfoKHR*) { return VK_ERROR_INITIALIZATION_FAILED; }
uint64_t FrameGeneration::shownFrames() const { return 0; }
uint64_t FrameGeneration::generatedFrames() const { return 0; }
bool FrameGeneration::prepare(const PrepareInputs&) { return false; }
void FrameGeneration::configure(VkImage, VkImage, VkFormat, VkExtent2D) {}

#endif

}  // namespace rendering
}  // namespace wowee
