#define VMA_IMPLEMENTATION
#include <set>
#include <thread>
#include <chrono>
#include <mutex>
#include <memory>
#include "rendering/vk_context.hpp"
#include "rendering/xess_runtime.hpp"
#if defined(__ANDROID__)
#include "core/android_gpu_driver.hpp"
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_video.h>
#include <vulkan/vulkan_android.h>
#endif
#include "rendering/gpu_park.hpp"
#include "rendering/host_copy_memory.hpp"
#include "rendering/frame_gpu_ledger.hpp"
#include "core/platform.hpp"

#include <fstream>
#include "rendering/vk_utils.hpp"
#include "rendering/device_recovery.hpp"
#include "core/logger.hpp"
#include "core/env_flag.hpp"
#include "core/frame_profiler.hpp"
#include "pipeline/blp_loader.hpp"
#include <VkBootstrap.h>
#include <SDL3/SDL_vulkan.h>
#include <imgui_impl_vulkan.h>
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <optional>
#include <string>
#ifdef WOWEE_VR
#include "vr/vr_runtime.hpp"
#endif

namespace wowee {
namespace rendering {

// Per-thread immediate submit resources (see beginSingleTimeCommands).
namespace detail {

struct ImmediateSlot {
    VkDevice device = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    uint64_t generation = 0;
    bool open = false;
};

struct ImmediateRegistry {
    std::mutex mutex;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t family = 0;
    // Bumped when the device's slots are destroyed: a thread whose slot is
    // from an older generation makes a new one.
    uint64_t generation = 1;
    // Every live slot, so the device's teardown can destroy them all. The
    // slots themselves belong to their threads.
    std::vector<ImmediateSlot*> slots;
    std::set<std::thread::id> threads;
};

}  // namespace detail

VkContext* VkContext::sInstance_ = nullptr;

// classifyGpuResult takes the code as a plain integer so it can be tested
// without Vulkan; these hold it to the real values.
static_assert(vk_result_code::kSuccess == VK_SUCCESS);
static_assert(vk_result_code::kNotReady == VK_NOT_READY);
static_assert(vk_result_code::kTimeout == VK_TIMEOUT);
static_assert(vk_result_code::kSuboptimal == VK_SUBOPTIMAL_KHR);
static_assert(vk_result_code::kDeviceLost == VK_ERROR_DEVICE_LOST);
static_assert(vk_result_code::kSurfaceLost == VK_ERROR_SURFACE_LOST_KHR);
static_assert(vk_result_code::kOutOfDate == VK_ERROR_OUT_OF_DATE_KHR);

// Hash a VkSamplerCreateInfo into a 64-bit key for the sampler cache.
// FNV-1a chosen for speed and low collision rate on small structured data.
// Constants from: http://www.isthe.com/chongo/tech/comp/fnv/
static constexpr uint64_t kFnv1aOffsetBasis = 14695981039346656037ULL;
static constexpr uint64_t kFnv1aPrime       = 1099511628211ULL;

static uint64_t hashSamplerCreateInfo(const VkSamplerCreateInfo& s) {
    uint64_t h = kFnv1aOffsetBasis;
    auto mix = [&](uint64_t v) {
        h ^= v;
        h *= kFnv1aPrime;
    };
    mix(static_cast<uint64_t>(s.minFilter));
    mix(static_cast<uint64_t>(s.magFilter));
    mix(static_cast<uint64_t>(s.mipmapMode));
    mix(static_cast<uint64_t>(s.addressModeU));
    mix(static_cast<uint64_t>(s.addressModeV));
    mix(static_cast<uint64_t>(s.addressModeW));
    mix(static_cast<uint64_t>(s.anisotropyEnable));
    // Bit-cast floats to uint32_t for hashing
    uint32_t aniso;
    std::memcpy(&aniso, &s.maxAnisotropy, sizeof(aniso));
    mix(static_cast<uint64_t>(aniso));
    uint32_t maxLodBits;
    std::memcpy(&maxLodBits, &s.maxLod, sizeof(maxLodBits));
    mix(static_cast<uint64_t>(maxLodBits));
    uint32_t minLodBits;
    std::memcpy(&minLodBits, &s.minLod, sizeof(minLodBits));
    mix(static_cast<uint64_t>(minLodBits));
    mix(static_cast<uint64_t>(s.compareEnable));
    mix(static_cast<uint64_t>(s.compareOp));
    mix(static_cast<uint64_t>(s.borderColor));
    uint32_t biasBits;
    std::memcpy(&biasBits, &s.mipLodBias, sizeof(biasBits));
    mix(static_cast<uint64_t>(biasBits));
    mix(static_cast<uint64_t>(s.unnormalizedCoordinates));
    return h;
}

static VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    [[maybe_unused]] VkDebugUtilsMessageTypeFlagsEXT type,
    const VkDebugUtilsMessengerCallbackDataEXT* callbackData,
    [[maybe_unused]] void* userData)
{
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        LOG_ERROR("Vulkan: ", callbackData->pMessage);
    } else if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        LOG_WARNING("Vulkan: ", callbackData->pMessage);
    }
    return VK_FALSE;
}

VkContext::~VkContext() {
    shutdown();
}

bool VkContext::initialize(SDL_Window* window) {
    LOG_INFO("Initializing Vulkan context");
    sdlWindow_ = window;
    {
#ifdef WOWEE_MOBILE
        constexpr bool kMobile = true;
#else
        constexpr bool kMobile = false;
#endif
        const uint64_t cap = FrameGpuLedger::defaultCapBytes(kMobile, std::getenv("WOWEE_FRAME_UPLOAD_MB"));
        frameGpuLedger().setCapBytes(cap);
        if (cap != 0) {
            LOG_WARNING("Tile uploads in play: at most ", cap >> 20,
                        " MB started a frame (WOWEE_FRAME_UPLOAD_MB; a started step finishes)");
        }
    }

    if (!createInstance(window)) return false;
    if (!createSurface(window)) return false;
    if (!selectPhysicalDevice()) return false;
    if (!createLogicalDevice()) return false;
    if (!createAllocator()) return false;
#ifdef WOWEE_VR
    if (!vr::Runtime::get().createSession(*this)) return false;
#endif

    // Pipeline cache: try to load from disk, fall back to empty cache.
    // Not fatal - if it fails we just skip caching.
    createPipelineCache();

    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (!createSwapchain(w, h)) return false;

    if (!createCommandPools()) return false;
    if (!createSyncObjects()) return false;
    createGpuQueryPools();
    if (!createImGuiResources()) return false;

    sInstance_ = this;

    LOG_INFO("Vulkan context initialized successfully");
    return true;
}

void VkContext::shutdown() {
    if (!device && !instance) return;  // Already shut down or never initialized
    // A loader held by the background park must get out to be joined.
    gpuPark().unpark();

    LOG_DEBUG("VkContext::shutdown - vkDeviceWaitIdle...");
    if (device) {
        ::wowee::rendering::deviceWaitIdle(device);
    }

    // Clear deferred cleanup queues WITHOUT executing them.  By this point the
    // sub-renderers (which own the descriptor pools/buffers these lambdas
    // reference) have already been destroyed, so running them would call
    // vkFreeDescriptorSets on invalid pools.  vkDestroyDevice reclaims all
    // device-child resources anyway.
    size_t droppedCleanups = 0;
    for (auto& cleanups : deferredCleanup_) {
        droppedCleanups += cleanups.size();
        cleanups.clear();
    }
    // Said out loud, because these are exactly the objects vkDestroyDevice then
    // reports as leaked, and without the count there is no way to tell that
    // report apart from a resource nobody freed at all.
    if (droppedCleanups > 0) {
        LOG_INFO("shutdown: dropped ", droppedCleanups,
                 " deferred destructions unexecuted (their pools are already gone;"
                 " vkDestroyDevice reclaims them and validation counts them as leaked)");
    }

    LOG_DEBUG("VkContext::shutdown - destroyImGuiResources...");
    destroyImGuiResources();
#ifdef WOWEE_VR
    for (auto fb : swapchainFramebuffers) {
        if (fb) vkDestroyFramebuffer(device, fb, nullptr);
    }
    swapchainFramebuffers.clear();
    vr::Runtime::get().shutdown();
    swapchainImageViews.clear();
    swapchainImages.clear();
#endif

    // Destroy sync objects
    if (frameTimeline_) {
        vkDestroySemaphore(device, frameTimeline_, nullptr);
        frameTimeline_ = VK_NULL_HANDLE;
    }
    for (auto& frame : frames) {
        if (frame.inFlightFence) vkDestroyFence(device, frame.inFlightFence, nullptr);
        if (frame.commandPool) vkDestroyCommandPool(device, frame.commandPool, nullptr);
        if (frame.prologuePool) vkDestroyCommandPool(device, frame.prologuePool, nullptr);
        frame = {};
    }
    for (auto& pool : gpuQueryPools_) {
        if (pool) { vkDestroyQueryPool(device, pool, nullptr); pool = VK_NULL_HANDLE; }
    }
    for (auto sem : imageAcquiredSemaphores_) { if (sem) vkDestroySemaphore(device, sem, nullptr); }
    imageAcquiredSemaphores_.clear();
    for (auto sem : renderFinishedSemaphores_) { if (sem) vkDestroySemaphore(device, sem, nullptr); }
    renderFinishedSemaphores_.clear();
    if (nextAcquireSemaphore_) { vkDestroySemaphore(device, nextAcquireSemaphore_, nullptr); nextAcquireSemaphore_ = VK_NULL_HANDLE; }

    // Clean up any in-flight async upload batches. waitAllUploads does the full
    // retirement -- fence, command buffer, VMA staging and the plainly
    // allocated staging -- and the device is already idle above, so its waits
    // return at once. Both command pools it frees from are destroyed below
    // this point, and so is the allocator.
    //
    // This used to destroy only the fence, on the grounds that the allocator
    // was about to be torn down anyway. That was never true of rawStaging,
    // which is vkCreateBuffer/vkAllocateMemory and belongs to no allocator, and
    // stopped being true of the rest once shutdown began destroying the VMA
    // allocator under validation. Every batch left in flight leaked a command
    // buffer, its staging buffers and their memory, which is most of what
    // vkDestroyDevice reported.
    if (!inFlightBatches_.empty() || !batchRawStaging_.empty() || !batchStagingBuffers_.empty()) {
        size_t rawInFlight = 0, vmaInFlight = 0;
        for (const auto& b : inFlightBatches_) {
            rawInFlight += b.rawStaging.size();
            vmaInFlight += b.stagingBuffers.size();
        }
        LOG_INFO("shutdown: retiring ", inFlightBatches_.size(), " upload batches (",
                 rawInFlight, " raw + ", vmaInFlight, " pooled staging), plus ",
                 batchRawStaging_.size(), " raw + ", batchStagingBuffers_.size(),
                 " pooled in the batch still being built");
    }
    waitAllUploads();

    // The batch still being accumulated has never been submitted, so
    // waitAllUploads does not see it. Its staging belongs to this context
    // alone -- no descriptor pool, no sub-renderer -- so unlike the deferred
    // queues above there is nothing here that could already be invalid.
    for (auto& raw : batchRawStaging_) {
        vkDestroyBuffer(device, raw.buffer, nullptr);
        vkFreeMemory(device, raw.memory, nullptr);
    }
    batchRawStaging_.clear();
    for (auto& staging : batchStagingBuffers_) {
        destroyBuffer(allocator, staging);
    }
    batchStagingBuffers_.clear();

    // A batch left open (its owner never ended it) and every thread's
    // immediate pool and fence, all made on this device.
    if (batchPool_) destroyBatchPool();
    releaseImmediateSlots();

    // Persist pipeline cache to disk before tearing down the device - but not
    // a lost device's. What it would write is whatever the driver had when it
    // died, and the next start would build every pipeline from it.
    if (!deviceLost_) savePipelineCache();
    if (pipelineCache_) {
        vkDestroyPipelineCache(device, pipelineCache_, nullptr);
        pipelineCache_ = VK_NULL_HANDLE;
    }

    // Destroy all cached samplers.
    for (auto& [key, sampler] : samplerCache_) {
        if (sampler) vkDestroySampler(device, sampler, nullptr);
    }
    samplerCache_.clear();
    LOG_INFO("Sampler cache cleared");

    sInstance_ = nullptr;

    LOG_DEBUG("VkContext::shutdown - destroySwapchain...");
    destroySwapchain();

    // Normally skip vmaDestroyAllocator: it walks every allocation to free it,
    // which takes many seconds with thousands of loaded textures and models. The
    // driver reclaims all device memory when the device is destroyed and the OS
    // reclaims the rest at process exit, so skipping it makes shutdown instant.
    //
    // Under validation, tear it down properly. Whatever the caches still hold is
    // otherwise reported object by object at vkDestroyDevice - ninety thousand
    // errors in one run - and that flood buries any real problem the layers find.
    // Paying a few seconds on the way out is worth a usable validation signal,
    // and it also means a genuine leak still shows up rather than hiding in the
    // noise. Players never take this path.
    // The host-write pool goes with the allocator: forgotten first, so nothing
    // takes a buffer from it any more, and destroyed where the allocator is.
    if (const HostWritePool hostPool = hostWritePool(); hostPool.pool != VK_NULL_HANDLE) {
        setHostWritePool({});
        if (allocator && validationActive_) {
            VmaPool pool = hostPool.pool;
            vmaDestroyPool(allocator, pool);
        }
    }
    if (allocator) {
        if (validationActive_) {
            // What the allocator still holds, before it is torn down. Anything
            // counted here is a vmaCreateBuffer/Image whose owner never called
            // the matching vmaDestroy, and vmaDestroyAllocator frees the memory
            // blocks without destroying those handles -- so they are what
            // vkDestroyDevice then reports.
            VmaTotalStatistics stats{};
            vmaCalculateStatistics(allocator, &stats);
            LOG_INFO("shutdown: VMA still holds ",
                     stats.total.statistics.allocationCount, " allocations in ",
                     stats.total.statistics.blockCount, " blocks (",
                     stats.total.statistics.allocationBytes / (1024 * 1024), " MB)");
            // The detailed JSON names every surviving allocation's size and
            // memory type, which is what identifies the owner -- a handful of
            // distinctive sizes is usually enough to point at one subsystem.
            if (stats.total.statistics.allocationCount > 0) {
                char* statsJson = nullptr;
                vmaBuildStatsString(allocator, &statsJson, VK_TRUE);
                if (statsJson) {
                    const auto path = std::filesystem::temp_directory_path() / "wowee-vma-leak.json";
                    if (std::ofstream out(path); out) {
                        out << statsJson;
                        LOG_INFO("shutdown: surviving VMA allocations dumped to ", path.string());
                    }
                    vmaFreeStatsString(allocator, statsJson);
                }
            }
            LOG_INFO("Validation active - destroying VMA allocator (slow, but keeps the exit clean)");
            vmaDestroyAllocator(allocator);
        }
        allocator = VK_NULL_HANDLE;
    }

    LOG_DEBUG("VkContext::shutdown - vkDestroyDevice...");
    if (device) { vkDestroyDevice(device, nullptr); device = VK_NULL_HANDLE; }
    if (surface) { vkDestroySurfaceKHR(instance, surface, nullptr); surface = VK_NULL_HANDLE; }

    if (debugMessenger) {
        auto func = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
        if (func) func(instance, debugMessenger, nullptr);
        debugMessenger = VK_NULL_HANDLE;
    }

    if (instance) { vkDestroyInstance(instance, nullptr); instance = VK_NULL_HANDLE; }
#ifdef WOWEE_VR
    vr::Runtime::get().destroyInstance();
#endif

    LOG_DEBUG("Vulkan context shutdown complete");
}

void VkContext::simulateDeviceLoss() {
    if (deviceLost_ || device == VK_NULL_HANDLE) return;
    deviceLost_ = true;
    LOG_WARNING("Device taken for lost on purpose (WOWEE_SIMULATE_DEVICE_LOSS)");
}

bool VkContext::rebuildAfterDeviceLoss() {
    SDL_Window* window = sdlWindow_;
    if (!window) return false;
    const bool background = lifecycle_.inBackground();

    // Everything made from the old instance goes, the instance with it: a
    // physical device that came back from a reset is not promised to be the
    // handle it was, and vkCreateDevice on the old one may answer lost again.
    shutdown();

    // shutdown() releases handles and leaves the bookkeeping around them as
    // the last frame left it. initialize() was only ever run on a fresh
    // object, so that is put back here: no frame half way round the ring, no
    // upload batch open, nothing waiting to be presented.
    currentFrame = 0;
    extraPresents_.clear();
    currentAcquireSemaphore_ = VK_NULL_HANDLE;
    uploadBatchDepth_ = 0;
    inUploadBatch_ = false;
    batchOwner_.store(std::thread::id{});
    batchCmd_ = VK_NULL_HANDLE;
    batchPool_ = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lock(inFlightMutex_);
        inFlightBatches_.clear();
    }
    for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; ++i) {
        gpuMarkCount_[i] = 0;
        gpuMarksPending_[i] = false;
    }
    gpuTimings_.clear();
    swapchainDirty = false;
    // Starting single-sampled, as a first start does: the saved setting is put
    // back afterwards the way it is then, through the renderer's own rebuild
    // (GameScreen::reapplySettingsAfterGpuRebuild).
    msaaSamples_ = VK_SAMPLE_COUNT_1_BIT;
    // A second window keeps semaphores of its own and remakes them when this
    // moves; none of them belong to the new device.
    ++syncResetGeneration_;
    lifecycle_ = SurfaceLifecycle{};
    if (background) lifecycle_.enterBackground();
    deviceLost_ = false;

    if (!initialize(window)) {
        LOG_ERROR("Rebuilding the Vulkan device failed");
        // Torn down, not half built: whatever initialize made before it
        // stopped goes now, and the next attempt starts from nothing again.
        shutdown();
        deviceLost_ = true;
        return false;
    }
    LOG_WARNING("Vulkan device rebuilt on ", gpuName_);
    return true;
}

void VkContext::deferAfterFrameFence(std::function<void()>&& fn) {
    deferredCleanup_[currentFrame].push_back(std::move(fn));
}

void VkContext::deferAfterAllFrameFences(std::function<void()>&& fn) {
    // Shared resources (material descriptor sets, vertex/index buffers) are
    // bound by every in-flight frame's command buffer.  deferAfterFrameFence
    // only waits for ONE slot's fence - the other slot may still be executing.
    // Add to every slot; a shared counter ensures the lambda runs exactly once,
    // after the LAST slot has been fenced.
    auto counter  = std::make_shared<uint32_t>(MAX_FRAMES_IN_FLIGHT);
    auto sharedFn = std::make_shared<std::function<void()>>(std::move(fn));
    for (auto& cleanups : deferredCleanup_) {
        cleanups.emplace_back([counter, sharedFn]() {
            if (--(*counter) == 0) {
                (*sharedFn)();
            }
        });
    }
}

void VkContext::flushDeferredCleanup() {
    // Run every queued destruction now rather than waiting for the frame slots
    // to come around again. Subsystems defer destruction because in-flight
    // command buffers may still reference the resources, but during shutdown no
    // further frames are rendered, so anything queued would otherwise sit there
    // until VkContext::shutdown drops the queues unexecuted - which is how every
    // resident terrain chunk and WMO group ended up outliving the device.
    //
    // Call this while the subsystem's descriptor pools are still alive: the
    // queued lambdas free descriptor sets from them.
    for (uint32_t fi = 0; fi < MAX_FRAMES_IN_FLIGHT; fi++) {
        runDeferredCleanup(fi);
    }
}

void VkContext::runDeferredCleanup(uint32_t frameIndex) {
    auto& q = deferredCleanup_[frameIndex];
    if (q.empty()) return;
    for (auto& fn : q) {
        if (fn) fn();
    }
    q.clear();
}

VkSampler VkContext::getOrCreateSampler(const VkSamplerCreateInfo& info) {
    // Clamp anisotropy if the device doesn't support the feature.
    VkSamplerCreateInfo adjusted = info;
    if (!samplerAnisotropySupported_) {
        adjusted.anisotropyEnable = VK_FALSE;
        adjusted.maxAnisotropy = 1.0f;
    } else if (adjusted.maxAnisotropy > anisotropyLimit_) {
        // ...and to what the player asked for, which is the same kind of
        // ceiling: callers ask for the filtering they want and this is what
        // the client will actually give. Hashed with the rest of the state
        // below, so two requests that differ only above the ceiling now share
        // one sampler rather than making two identical ones.
        adjusted.maxAnisotropy = anisotropyLimit_;
        adjusted.anisotropyEnable = adjusted.maxAnisotropy > 1.0f ? VK_TRUE : VK_FALSE;
    }

    uint64_t key = hashSamplerCreateInfo(adjusted);

    {
        std::lock_guard<std::mutex> lock(samplerCacheMutex_);
        auto it = samplerCache_.find(key);
        if (it != samplerCache_.end()) {
            return it->second;
        }
    }

    // Create a new sampler outside the lock (vkCreateSampler is thread-safe
    // for distinct create infos, but we re-lock to insert).
    VkSampler sampler = VK_NULL_HANDLE;
    if (vkCreateSampler(device, &adjusted, nullptr, &sampler) != VK_SUCCESS) {
        LOG_ERROR("getOrCreateSampler: vkCreateSampler failed");
        return VK_NULL_HANDLE;
    }

    {
        std::lock_guard<std::mutex> lock(samplerCacheMutex_);
        // Double-check: another thread may have inserted while we were creating.
        auto [it, inserted] = samplerCache_.emplace(key, sampler);
        if (!inserted) {
            // Another thread won the race - destroy our duplicate and use theirs.
            vkDestroySampler(device, sampler, nullptr);
            return it->second;
        }
    }

    return sampler;
}

// The window is no longer needed to ask which instance extensions SDL
// wants - SDL3 answers for the process - but the signature is this class's
// own and its caller has the window to hand either way.
bool VkContext::createInstance([[maybe_unused]] SDL_Window* window) {
    // Get required SDL extensions
    unsigned int sdlExtCount = 0;
    // SDL3 hands back its own array rather than filling one in two passes,
    // and the list is not per window any more.
    const char* const* sdlExtNames = SDL_Vulkan_GetInstanceExtensions(&sdlExtCount);
    std::vector<const char*> sdlExts(sdlExtNames, sdlExtNames + sdlExtCount);

#ifdef WOWEE_VR
    // The headset's runtime creates the instance and the device
    // (XR_KHR_vulkan_enable2): vk-bootstrap calls both through this.
    vkb::InstanceBuilder builder{vr::Runtime::get().instanceProcAddr()};
#elif defined(WOWEE_IOS)
    // MoltenVK is linked into the app (an iOS app may load no other code), so
    // there is no libvulkan for vk-bootstrap to open: it is handed MoltenVK's
    // own entry point. The portability enumeration and subset it enables for
    // MoltenVK on its own, as on macOS.
    vkb::InstanceBuilder builder{vkGetInstanceProcAddr};
#elif defined(__ANDROID__)
    // A custom driver the player chose (core/android_gpu_driver.hpp): the
    // instance - and through it the device - comes from that driver's own
    // libvulkan. The calls made through the system libvulkan afterwards
    // dispatch through those handles, which carry the driver's tables.
    const PFN_vkGetInstanceProcAddr customDriver = core::androidCustomVulkanProcAddr();
    vkb::InstanceBuilder builder = customDriver ? vkb::InstanceBuilder{customDriver} : vkb::InstanceBuilder{};
#else
    vkb::InstanceBuilder builder;
#endif
    builder.set_app_name("Wowee")
           .set_app_version(VK_MAKE_VERSION(1, 0, 0))
           // 1.3, which is what synchronization2 and dynamic rendering are
           // core in. The floor was 1.2 because MoltenVK advertised 1.2 with
           // the extensions bolted on, and requiring 1.3 would have dropped
           // the platform this is developed on; MoltenVK reports 1.3 now, so
           // that reason has expired. The cost is hardware that reports only
           // 1.2 - old Mesa, pre-13 Android, old vendor drivers on Windows -
           // which no longer starts, and is told why by
           // reportUnsuitableDevices.
           .require_api_version(1, 3, 0)
           .set_minimum_instance_version(1, 3, 0);

    for (auto ext : sdlExts) {
        builder.enable_extension(ext);
    }

    // XeSS (XessRuntime) is loaded here, before the instance exists, because
    // it names instance extensions of its own. Only those the loader lists
    // are enabled; one missing leaves XeSS unavailable rather than failing
    // the instance.
    if (XessRuntime::get().load()) {
        uint32_t xessApi = 0;
        const auto xessExts = XessRuntime::get().requiredInstanceExtensions(xessApi);
        uint32_t extCount = 0;
        vkEnumerateInstanceExtensionProperties(nullptr, &extCount, nullptr);
        std::vector<VkExtensionProperties> available(extCount);
        vkEnumerateInstanceExtensionProperties(nullptr, &extCount, available.data());
        bool all = XessRuntime::get().unavailableReason().empty();
        for (const char* ext : xessExts) {
            const bool present = std::any_of(available.begin(), available.end(),
                [ext](const VkExtensionProperties& p) { return std::strcmp(p.extensionName, ext) == 0; });
            if (!present) {
                XessRuntime::get().markUnavailable(std::string("the Vulkan driver lacks ") + ext);
                all = false;
            }
        }
        if (xessApi > VK_API_VERSION_1_3) {
            XessRuntime::get().markUnavailable("it needs a newer Vulkan than this client asks for");
            all = false;
        }
        if (all) {
            for (const char* ext : xessExts) builder.enable_extension(ext);
            LOG_INFO("XeSS: ", xessExts.size(), " instance extension(s) enabled for it");
        }
    }

    // Allow turning validation on in a release build via env var, so the
    // Khronos validation layer's messages (e.g. the exact VK error behind an
    // FSR3 pipeline-creation failure) get routed to our log via debugCallback.
    bool enableValidationEffective = enableValidation;
    if (const char* v = std::getenv("WOWEE_VULKAN_VALIDATION")) {
        if (v[0] && v[0] != '0') enableValidationEffective = true;
    }
    if (enableValidationEffective) {
        builder.request_validation_layers(true)
               .set_debug_callback(debugCallback);
        LOG_INFO("Vulkan validation layers requested");

        // WOWEE_VULKAN_GPU_VALIDATION=1 additionally instruments the shaders.
        //
        // The plain layer only checks API calls, so a fault that lives inside a
        // shader - an index past the end of a storage buffer, a descriptor read
        // that was never written - is invisible to it: the log stays clean right
        // up to the device being lost, which says nothing about where. This
        // reports the shader and the instruction instead. It is very slow, which
        // is why it is its own switch rather than part of the one above.
        if (const char* g = std::getenv("WOWEE_VULKAN_GPU_VALIDATION");
            g && g[0] && g[0] != '0') {
            builder.add_validation_feature_enable(VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_EXT);
            builder.add_validation_feature_enable(
                VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_RESERVE_BINDING_SLOT_EXT);
            LOG_INFO("Vulkan GPU-assisted validation requested (expect a large slowdown)");
        }
    }
    validationActive_ = enableValidationEffective;

    auto instRet = builder.build();
    if (!instRet) {
        LOG_ERROR("Failed to create Vulkan instance: ", instRet.error().message());
        return false;
    }

    vkbInstance_ = instRet.value();
    instance = vkbInstance_.instance;
    debugMessenger = vkbInstance_.debug_messenger;

    // Query the actual instance API version for gating core 1.2+ calls
    uint32_t instVer = VK_API_VERSION_1_1;
#if defined(__ANDROID__)
    // Asked of the custom driver's libvulkan when there is one: the system's
    // would load the system driver beside it for this one answer.
    PFN_vkEnumerateInstanceVersion enumerateVersion = vkEnumerateInstanceVersion;
    if (customDriver) {
        enumerateVersion = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
            customDriver(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
    }
    if (!enumerateVersion || enumerateVersion(&instVer) != VK_SUCCESS)
        instVer = VK_API_VERSION_1_1;
#else
    if (vkEnumerateInstanceVersion(&instVer) != VK_SUCCESS)
        instVer = VK_API_VERSION_1_1;
#endif
    instanceApiVersion_ = instVer;
    LOG_INFO("Vulkan instance created (instance API version: ",
             VK_VERSION_MAJOR(instVer), ".", VK_VERSION_MINOR(instVer), ".",
             VK_VERSION_PATCH(instVer), ")");
    return true;
}

bool VkContext::createSurface(SDL_Window* window) {
#if defined(__ANDROID__)
    // With a custom driver the surface is made through its libvulkan too,
    // not through the system one SDL loaded.
    if (const PFN_vkGetInstanceProcAddr customDriver = core::androidCustomVulkanProcAddr()) {
        auto create = reinterpret_cast<PFN_vkCreateAndroidSurfaceKHR>(
            customDriver(instance, "vkCreateAndroidSurfaceKHR"));
        auto* nativeWindow = static_cast<ANativeWindow*>(SDL_GetPointerProperty(
            SDL_GetWindowProperties(window), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr));
        VkAndroidSurfaceCreateInfoKHR info{};
        info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
        info.window = nativeWindow;
        if (!create || !nativeWindow || create(instance, &info, nullptr, &surface) != VK_SUCCESS) {
            LOG_ERROR("Failed to create the Vulkan surface through the custom GPU driver");
            return false;
        }
        return true;
    }
#endif
    // SDL3 takes a host allocator here; nullptr keeps Vulkan's own.
    if (!SDL_Vulkan_CreateSurface(window, instance, nullptr, &surface)) {
        LOG_ERROR("Failed to create Vulkan surface: ", SDL_GetError());
        return false;
    }
    return true;
}

/// Names every device the loader offers and what each one lacks.
///
/// Selection failure otherwise reports "no_suitable_device" and nothing else,
/// which says neither which devices were considered nor what was wanted of
/// them. On a phone, where the answer cannot be read off a desktop driver, that
/// is the whole diagnosis.
void VkContext::reportUnsuitableDevices() const {
    uint32_t count = 0;
    if (vkEnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS || count == 0) {
        LOG_ERROR("  the loader offers no Vulkan device at all.");
        return;
    }
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(instance, &count, devices.data());

    LOG_ERROR("  ", count, " device(s) offered:");
    for (VkPhysicalDevice device : devices) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(device, &props);

        uint32_t familyCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(device, &familyCount, nullptr);
        std::vector<VkQueueFamilyProperties> families(familyCount);
        vkGetPhysicalDeviceQueueFamilyProperties(device, &familyCount, families.data());

        bool graphics = false;
        bool present = false;
        for (uint32_t i = 0; i < familyCount; ++i) {
            if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) graphics = true;
            VkBool32 supported = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(device, i, surface, &supported);
            if (supported) present = true;
        }

        LOG_ERROR("    ", props.deviceName,
                  " - Vulkan ", VK_VERSION_MAJOR(props.apiVersion),
                  ".", VK_VERSION_MINOR(props.apiVersion),
                  ", graphics queue: ", graphics ? "yes" : "NO",
                  ", can present to this surface: ", present ? "yes" : "NO");
    }
}

bool VkContext::selectPhysicalDevice() {
    // Nothing is demanded of the device here beyond a queue that can draw and
    // present. The four features this used to require - samplerAnisotropy,
    // fillModeNonSolid, and the two compute features the retired FSR 2.2 path
    // wanted - each already had a fallback further in: the sampler clamps
    // anisotropy off, the terrain wireframe is a debug view that warns and
    // draws filled, and FSR 3.1 scales plainly without what it needs. Requiring them at selection turned four soft
    // degradations into one hard refusal to start, which is what a Pixel 9a got.
    vkb::PhysicalDeviceSelector selector{vkbInstance_};
    selector.set_surface(surface)
            .set_minimum_version(1, 1)
            .prefer_gpu_device_type(vkb::PreferredDeviceType::discrete);
#ifdef WOWEE_VR
    if (const std::string xrGpu = vr::Runtime::get().physicalDeviceName(instance); !xrGpu.empty()) {
        selector.set_name(xrGpu);
    }
#endif

    auto physRet = selector.select();
    if (!physRet) {
        LOG_ERROR("Failed to select Vulkan physical device: ", physRet.error().message());
        reportUnsuitableDevices();
        return false;
    }

    vkbPhysicalDevice_ = physRet.value();
    physicalDevice = vkbPhysicalDevice_.physical_device;

    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(physicalDevice, &props);
    deviceApiVersion_ = props.apiVersion;
    gpuVendorId_ = props.vendorID;
    // snprintf rather than strncpy: deviceName is the same size as gpuName_,
    // so strncpy copies exactly the buffer length and GCC reports it may not
    // terminate, even with the explicit NUL that followed. snprintf always
    // terminates and truncates on its own.
    std::snprintf(gpuName_, sizeof(gpuName_), "%s", props.deviceName);
    LOG_INFO("GPU: ", gpuName_, " (vendor 0x", std::hex, gpuVendorId_, std::dec, ")");
#if defined(__ANDROID__)
    // Which driver draws: the system's or one the player chose.
    {
        VkPhysicalDeviceDriverProperties driver{};
        driver.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
        VkPhysicalDeviceProperties2 props2{};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &driver;
        vkGetPhysicalDeviceProperties2(physicalDevice, &props2);
        LOG_WARNING("GPU driver: ", driver.driverName, " - ", driver.driverInfo, " (",
                    core::androidCustomVulkanProcAddr() ? "custom" : "system", ")");
    }
#endif

    // What a timestamp tick is worth. Whether the queue can actually write one
    // is asked in createGpuQueryPools, which runs after the queue family has
    // been chosen - it is not known here.
    timestampPeriodNs_ = props.limits.timestampPeriod;
    // How many draws one indirect call may carry. 1 without multiDrawIndirect,
    // and at least 2^16 with it.
    maxDrawIndirectCount_ = props.limits.maxDrawIndirectCount;

    // Each of these has to be enabled before createLogicalDevice constructs the
    // DeviceBuilder, for the reason spelled out at the top of that function.
    // One call per feature: enable_features_if_present is all or nothing, so
    // asking for four at once loses which of them the device actually has.
    auto enableIfPresent = [this](VkBool32 VkPhysicalDeviceFeatures::*field) {
        VkPhysicalDeviceFeatures wanted{};
        wanted.*field = VK_TRUE;
        return vkbPhysicalDevice_.enable_features_if_present(wanted);
    };
    samplerAnisotropySupported_ = enableIfPresent(&VkPhysicalDeviceFeatures::samplerAnisotropy);
    fillModeNonSolidSupported_ = enableIfPresent(&VkPhysicalDeviceFeatures::fillModeNonSolid);
    // Many draws from one buffer of commands in a single call. The terrain
    // shadow pass draws every chunk that casts that way; without it each
    // command is still read from the buffer, one call apiece.
    multiDrawIndirectSupported_ = enableIfPresent(&VkPhysicalDeviceFeatures::multiDrawIndirect);
    // Occlusion queries that count samples rather than answer only whether
    // any passed: how much of the sun's disc is in view (Celestial).
    occlusionQueryPreciseSupported_ = enableIfPresent(&VkPhysicalDeviceFeatures::occlusionQueryPrecise);
    // The ray traced lighting's apply pass blends with a second source
    // (dst * factor + addend), its G-buffer pass writes the G-buffer
    // unblended beside a blended colour, and under MSAA it applies per sample.
    dualSrcBlendSupported_ = enableIfPresent(&VkPhysicalDeviceFeatures::dualSrcBlend);
    independentBlendSupported_ = enableIfPresent(&VkPhysicalDeviceFeatures::independentBlend);
    sampleRateShadingSupported_ = enableIfPresent(&VkPhysicalDeviceFeatures::sampleRateShading);
    // The tessellated water (water.tesc, water.tese): the ray traced water's
    // grid cut finer near the camera. Without it (MoltenVK on some Macs,
    // mobile parts) the water is drawn from its grid as it is.
    tessellationShaderSupported_ = enableIfPresent(&VkPhysicalDeviceFeatures::tessellationShader);
    // The world's vertex programs clip at the far clip (far_clip.glsli).
    if (!enableIfPresent(&VkPhysicalDeviceFeatures::shaderClipDistance)) {
        LOG_WARNING("Vulkan: shaderClipDistance not supported; the world is not clipped at the far clip");
    }
    // The rest of what the ray traced lighting asks of the device, for
    // rt_capability::evaluate: the deferred passes' blending, the G-buffer
    // format at each sample count, and its compute passes' limits.
    {
        rt_capability::Input& rt = rtCapabilityInput_;
        rt.dualSrcBlend = dualSrcBlendSupported_;
        rt.independentBlend = independentBlendSupported_;
        rt.sampleRateShading = sampleRateShadingSupported_;
        rt.maxPerStageStorageBuffers = props.limits.maxPerStageDescriptorStorageBuffers;
        rt.maxPerStageStorageImages = props.limits.maxPerStageDescriptorStorageImages;
        rt.maxComputeWorkGroupInvocations = props.limits.maxComputeWorkGroupInvocations;
        VkImageFormatProperties fp{};
        rt.gbufferSampleCounts =
            vkGetPhysicalDeviceImageFormatProperties(
                physicalDevice, kGbufferFormat, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 0, &fp) == VK_SUCCESS
                ? static_cast<uint32_t>(fp.sampleCounts)
                : 0u;
        VkFormatProperties rgba16f{};
        vkGetPhysicalDeviceFormatProperties(physicalDevice, VK_FORMAT_R16G16B16A16_SFLOAT, &rgba16f);
        const VkFormatFeatureFlags wanted = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        rt.storageImageRgba16f = (rgba16f.optimalTilingFeatures & wanted) == wanted;
    }
    // Each asked for on its own: FSR 3.1's 16-bit shaders want shaderInt16
    // whether or not the device writes storage images without a format.
    const bool writeWithoutFormat =
        enableIfPresent(&VkPhysicalDeviceFeatures::shaderStorageImageWriteWithoutFormat);
    // FSR 3.1's storage images carry no format in its shaders; it reads
    // and writes them through that (Fsr3Upscaler asks for both).
    const bool readWithoutFormat =
        enableIfPresent(&VkPhysicalDeviceFeatures::shaderStorageImageReadWithoutFormat);
    storageImagesWithoutFormat_ = readWithoutFormat && writeWithoutFormat;
    shaderInt16Enabled_ = enableIfPresent(&VkPhysicalDeviceFeatures::shaderInt16);
    // A DXT BLP is handed to the GPU as BC1/BC2/BC3. Mobile parts carry ASTC
    // and ETC2 instead and sample a BC image as nothing at all, which is an
    // untextured wall and a black doodad rather than an error. Told to the
    // loader, which then unpacks to RGBA8.
    blockCompressionSupported_ =
        enableIfPresent(&VkPhysicalDeviceFeatures::textureCompressionBC);
    pipeline::setBlockCompressionSupported(blockCompressionSupported_);
    // Bounds-checked buffer access, on unless asked otherwise. The one device
    // loss this client has ever pinned to a cause was a vertex shader reading
    // past the end of the M2 instance buffer; NVIDIA answers that read with a
    // page fault and a lost device, Metal with zeros. With this on, every
    // driver answers with zeros. Said at warning level because a log of a
    // lost device has to show whether it was on.
    static const bool noRobust = [] {
        const char* v = std::getenv("WOWEE_VK_NO_ROBUST_BUFFERS");
        return v && *v && *v != '0';
    }();
    robustBufferAccessSupported_ =
        !noRobust && enableIfPresent(&VkPhysicalDeviceFeatures::robustBufferAccess);
    LOG_WARNING("Robust buffer access: ",
                robustBufferAccessSupported_ ? "on"
                : (noRobust ? "off (WOWEE_VK_NO_ROBUST_BUFFERS)" : "not offered by this device"));
    LOG_INFO("Sampler anisotropy supported: ", samplerAnisotropySupported_ ? "YES" : "NO");
    LOG_INFO("Wireframe views supported: ", fillModeNonSolidSupported_ ? "YES" : "NO");
    LOG_INFO("Multi-draw indirect supported: ", multiDrawIndirectSupported_ ? "YES" : "NO");
    LOG_INFO("Tessellation shaders supported: ", tessellationShaderSupported_ ? "YES" : "NO");
    LOG_INFO("Storage images without a format (FSR 3.1): ", storageImagesWithoutFormat_ ? "YES" : "NO");
    LOG_INFO("Block compressed textures (BC1/2/3) supported: ",
             blockCompressionSupported_ ? "YES" : "NO");

    VkPhysicalDeviceDepthStencilResolveProperties dsResolveProps{};
    dsResolveProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES;
    VkPhysicalDeviceProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &dsResolveProps;
    vkGetPhysicalDeviceProperties2(physicalDevice, &props2);

    // Gate on instance API version - vkCreateRenderPass2 is core 1.2 and only
    // available when the instance was created with apiVersion >= 1.2.
    // The device may report 1.2+ but a 1.1 instance won't have the function pointer.
    if (instanceApiVersion_ >= VK_API_VERSION_1_2) {
        VkResolveModeFlags modes = dsResolveProps.supportedDepthResolveModes;
        if (modes & VK_RESOLVE_MODE_SAMPLE_ZERO_BIT) {
            depthResolveMode_ = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
            depthResolveSupported_ = true;
        } else if (modes & VK_RESOLVE_MODE_MAX_BIT) {
            // The nearest sample: depth is reversed (depth_convention.hpp).
            depthResolveMode_ = VK_RESOLVE_MODE_MAX_BIT;
            depthResolveSupported_ = true;
        } else if (modes & VK_RESOLVE_MODE_MIN_BIT) {
            depthResolveMode_ = VK_RESOLVE_MODE_MIN_BIT;
            depthResolveSupported_ = true;
        } else if (modes & VK_RESOLVE_MODE_AVERAGE_BIT) {
            depthResolveMode_ = VK_RESOLVE_MODE_AVERAGE_BIT;
            depthResolveSupported_ = true;
        }
    } else {
        depthResolveSupported_ = false;
        depthResolveMode_ = VK_RESOLVE_MODE_NONE;
    }

    // At warning level, so a crash report carries it.
    //
    // A log sent in after a device loss is filtered to warnings and errors, and
    // the adapter was named at info: every report of a lost device arrived with
    // no idea which GPU or driver lost it, which is the first thing anyone
    // would ask. The driver version was not written down at all.
    //
    // Vendors pack that version differently. NVIDIA's is 10/8/8/6 bits rather
    // than Vulkan's 10/10/12, and decoding theirs the standard way prints a
    // number that matches nothing on their download page.
    const uint32_t dv = props.driverVersion;
    char driverStr[64];
    if (props.vendorID == 0x10DE) {  // NVIDIA
        std::snprintf(driverStr, sizeof(driverStr), "%u.%u.%u.%u",
                      (dv >> 22) & 0x3FFu, (dv >> 14) & 0xFFu,
                      (dv >> 6) & 0xFFu, dv & 0x3Fu);
    } else {
        std::snprintf(driverStr, sizeof(driverStr), "%u.%u.%u",
                      VK_VERSION_MAJOR(dv), VK_VERSION_MINOR(dv), VK_VERSION_PATCH(dv));
    }
    LOG_WARNING("Vulkan device: ", props.deviceName,
                " vendor=0x", std::hex, props.vendorID,
                " device=0x", props.deviceID, std::dec,
                " driver=", driverStr,
                " api=", VK_VERSION_MAJOR(props.apiVersion), ".",
                VK_VERSION_MINOR(props.apiVersion), ".",
                VK_VERSION_PATCH(props.apiVersion));
    LOG_INFO("Depth resolve support: ", depthResolveSupported_ ? "YES" : "NO");

    // Probe queue families to see if the graphics family supports multiple queues
    // (used in createLogicalDevice to request a second queue for parallel uploads).
    auto queueFamilies = vkbPhysicalDevice_.get_queue_families();
    for (uint32_t i = 0; i < static_cast<uint32_t>(queueFamilies.size()); i++) {
        if (queueFamilies[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            graphicsQueueFamilyQueueCount_ = queueFamilies[i].queueCount;
            LOG_INFO("Graphics queue family ", i, " supports ", graphicsQueueFamilyQueueCount_, " queue(s)");
            break;
        }
    }

    return true;
}

bool VkContext::useDynamicRendering() const {
    // WOWEE_VK_NO_DYNAMIC_RENDERING=1 keeps the converted passes on their
    // VkRenderPass, the way WOWEE_VK_NO_UPLOAD_BATCH keeps uploads off the
    // batch path. Read once: this is asked per pipeline build and once per
    // pass per frame, and an answer that could change between the two would
    // be a pipeline bound in the wrong kind of scope.
    static const bool disabled = [] {
        const char* v = std::getenv("WOWEE_VK_NO_DYNAMIC_RENDERING");
        return v && *v && *v != '0';
    }();
    return dynamicRenderingSupported_ && !disabled;
}

namespace {

// Sets in `dst` every VkBool32 feature field that is set in `src`: the
// fields of a Vk*Features structure are all VkBool32, after sType and pNext.
template <typename Features>
void orFeatureFields(Features& dst, const Features& src) {
    constexpr std::size_t first = offsetof(Features, pNext) + sizeof(void*);
    constexpr std::size_t count = (sizeof(Features) - first) / sizeof(VkBool32);
    auto* d = reinterpret_cast<VkBool32*>(reinterpret_cast<char*>(&dst) + first);
    const auto* sp = reinterpret_cast<const VkBool32*>(reinterpret_cast<const char*>(&src) + first);
    for (std::size_t i = 0; i < count; ++i) {
        if (sp[i]) d[i] = VK_TRUE;
    }
}

// Whether any field of `f` from byte `first` on, all VkBool32, is set.
template <typename Features>
bool anyFeatureField(const Features& f, std::size_t first) {
    const auto* p = reinterpret_cast<const VkBool32*>(reinterpret_cast<const char*>(&f) + first);
    for (std::size_t i = 0; i < (sizeof(Features) - first) / sizeof(VkBool32); ++i) {
        if (p[i]) return true;
    }
    return false;
}

template <typename Features>
bool anyFeatureField(const Features& f) {
    return anyFeatureField(f, offsetof(Features, pNext) + sizeof(void*));
}

}  // namespace

bool VkContext::enableXessRequirements(VkPhysicalDeviceVulkan11Features& v11,
                                       VkPhysicalDeviceVulkan12Features& v12) {
    XessRuntime& xess = XessRuntime::get();
    if (!xess.loaded() || !xess.unavailableReason().empty()) return false;
    const std::vector<const char*> exts = xess.requiredDeviceExtensions(instance, physicalDevice);
    if (!xess.unavailableReason().empty()) return false;
    for (const char* ext : exts) {
        if (!vkbPhysicalDevice_.is_extension_present(ext)) {
            xess.markUnavailable(std::string("the GPU lacks ") + ext);
            return false;
        }
    }
    XessRuntime::DeviceFeatures f;
    if (!xess.requiredDeviceFeatures(instance, physicalDevice, f)) return false;
    if (!f.unknown.empty()) {
        xess.markUnavailable("it asks for a device feature this client does not know (structure " +
                             std::to_string(static_cast<int>(f.unknown.front())) + ")");
        return false;
    }
    // 1.3's: this device's own structures carry dynamic rendering and
    // synchronization2 (both on whenever 1.3 is), and a Vulkan13Features
    // beside them would name the same features twice. The one XeSS may want
    // besides goes in its own structure.
    VkPhysicalDeviceVulkan13Features rest13 = f.v13;
    rest13.dynamicRendering = VK_FALSE;
    rest13.synchronization2 = VK_FALSE;
    rest13.shaderIntegerDotProduct = VK_FALSE;
    if (anyFeatureField(rest13)) {
        xess.markUnavailable("it asks for a Vulkan 1.3 feature this client does not enable");
        return false;
    }
    // Everything it asked for is known now; the device has to have it. The
    // extensions go last, so a feature missing leaves none of them on.
    if (anyFeatureField(f.core.features, 0) &&
        !vkbPhysicalDevice_.enable_features_if_present(f.core.features)) {
        xess.markUnavailable("the GPU lacks a core feature it needs");
        return false;
    }
    if (f.mutableDescriptor.mutableDescriptorType) {
        VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT m{};
        m.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT;
        m.mutableDescriptorType = VK_TRUE;
        if (!vkbPhysicalDevice_.enable_extension_features_if_present(m)) {
            xess.markUnavailable("the GPU lacks mutableDescriptorType");
            return false;
        }
    }
    if (f.v13.shaderIntegerDotProduct) {
        VkPhysicalDeviceShaderIntegerDotProductFeatures d{};
        d.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES;
        d.shaderIntegerDotProduct = VK_TRUE;
        vkbPhysicalDevice_.enable_extension_features_if_present(d);
    }
    for (const char* ext : exts) vkbPhysicalDevice_.enable_extension_if_present(ext);
    v11 = f.v11;
    v12 = f.v12;
    LOG_INFO("XeSS: device created with its ", exts.size(), " extension(s) and features");
    return true;
}

bool VkContext::createLogicalDevice() {
    // Every enable_extension_if_present has to happen before this line.
    // vkb::DeviceBuilder takes the physical device by value, so a call made
    // after it is constructed changes vkbPhysicalDevice_ and not the copy the
    // builder creates the device from. That is how synchronization2 came to
    // log as enabled while vkCmdPipelineBarrier2KHR would not resolve.
    // Device selection already refused anything below 1.3, so this is a
    // check on a driver that answered one version and behaves like another
    // rather than a branch the build expects to take.
    const bool sync2Available = deviceApiVersion_ >= VK_API_VERSION_1_3 &&
                                instanceApiVersion_ >= VK_API_VERSION_1_3;
    const bool amdCoherentAvailable = vkbPhysicalDevice_.enable_extension_if_present(
        VK_AMD_DEVICE_COHERENT_MEMORY_EXTENSION_NAME);
    // VK_EXT_host_image_copy. Lets pixels go straight into an image from host
    // memory, so a texture upload needs no staging buffer, no transfer
    // submission and no layout barriers around it. Worth most where the two
    // copies were never separate memory to begin with.
    //
    // It depends on two others, and every dependency has to be in the same
    // enabled list: without them vkCreateDevice is out of spec. MoltenVK
    // creates the device anyway and only the validation layer says so, so the
    // three are taken together or not at all.
    //
    // WOWEE_VK_NO_HOST_IMAGE_COPY=1 leaves all three off, the same as a device
    // that never offered them, so every texture takes the staging path.
    static const bool noHostCopy = [] {
        const char* v = std::getenv("WOWEE_VK_NO_HOST_IMAGE_COPY");
        return v && *v && *v != '0';
    }();
    if (noHostCopy) {
        LOG_WARNING("VK_EXT_host_image_copy disabled by WOWEE_VK_NO_HOST_IMAGE_COPY");
    }
    const bool hostCopyDeps = !noHostCopy &&
        vkbPhysicalDevice_.enable_extension_if_present(VK_KHR_COPY_COMMANDS_2_EXTENSION_NAME) &&
        vkbPhysicalDevice_.enable_extension_if_present(VK_KHR_FORMAT_FEATURE_FLAGS_2_EXTENSION_NAME);
    const bool hostImageCopyAvailable =
        hostCopyDeps &&
        vkbPhysicalDevice_.enable_extension_if_present(VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME);
    // Two that only speak after the device is lost. Three logs of a lost
    // device from one reporter end at the same line - the frame's submit
    // answering -4 - and the line cannot say which of the dozen submissions
    // before it actually died, because a lost device is reported at the next
    // call, not the faulting one. The fault extension names the address and
    // whether it was read, written or executed; the checkpoints name the last
    // marker each queue reached. Both are NVIDIA's to offer, which is where
    // every one of those logs came from.
    const bool deviceFaultAvailable =
        vkbPhysicalDevice_.enable_extension_if_present(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
    checkpointsSupported_ = vkbPhysicalDevice_.enable_extension_if_present(
        VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
    // How much of each heap this process may use and does: the budget the
    // ray tracing is measured against before it is switched on, and what
    // /mem shows. Without it VMA's budget is an estimate from the heap sizes.
    memoryBudgetSupported_ =
        vkbPhysicalDevice_.enable_extension_if_present(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);

    // Hardware ray queries for the ray traced lighting. All three extensions
    // and both features, or none: the lighting falls back to its compute
    // tracer, which needs nothing beyond storage buffers. The features are
    // asked before any extension is enabled so a device that lists the
    // extensions but not the features does not end up with them half on.
    // WOWEE_RT_FORCE_SOFTWARE keeps them off on hardware that has them, which
    // is how the fallback is exercised on such a machine.
    VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeatures{};
    asFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
    VkPhysicalDeviceRayQueryFeaturesKHR rayQueryFeatures{};
    rayQueryFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
    {
        rt_capability::Input& rt = rtCapabilityInput_;
        rt.forceSoftware = std::getenv("WOWEE_RT_FORCE_SOFTWARE") != nullptr;
        rt.vulkan12 = instanceApiVersion_ >= VK_API_VERSION_1_2;
        rt.accelerationStructureExt =
            vkbPhysicalDevice_.is_extension_present(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
        rt.rayQueryExt = vkbPhysicalDevice_.is_extension_present(VK_KHR_RAY_QUERY_EXTENSION_NAME);
        rt.deferredHostOpsExt =
            vkbPhysicalDevice_.is_extension_present(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
        if (rt.vulkan12) {
            // The extensions' feature structs only where they are listed: one
            // the device does not know is not to be chained.
            const bool listed = rt.accelerationStructureExt && rt.rayQueryExt;
            VkPhysicalDeviceVulkan12Features f12{};
            f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
            if (listed) {
                asFeatures.pNext = &rayQueryFeatures;
                f12.pNext = &asFeatures;
            }
            VkPhysicalDeviceFeatures2 f2{};
            f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            f2.pNext = &f12;
            vkGetPhysicalDeviceFeatures2(physicalDevice, &f2);
            rt.bufferDeviceAddress = f12.bufferDeviceAddress;
            rt.accelerationStructure = listed && asFeatures.accelerationStructure;
            rt.rayQuery = listed && rayQueryFeatures.rayQuery;
            asFeatures.pNext = nullptr;
        }
        hardwareRayQuery_ = rt_capability::hardwareTracerUsable(rt);
        if (hardwareRayQuery_) {
            vkbPhysicalDevice_.enable_extension_if_present(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
            vkbPhysicalDevice_.enable_extension_if_present(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
            vkbPhysicalDevice_.enable_extension_if_present(VK_KHR_RAY_QUERY_EXTENSION_NAME);
        }
        // The verdict, with what it rests on, is logged once by the renderer
        // when the sample count is known (Renderer::createPerFrameResources).
    }

    // XeSS's extensions and features, which like everything above have to be
    // enabled before the builder takes its copy of the physical device.
    VkPhysicalDeviceVulkan11Features xess11{};
    VkPhysicalDeviceVulkan12Features xess12{};
    xessDeviceReady_ = enableXessRequirements(xess11, xess12);

    vkb::DeviceBuilder deviceBuilder{vkbPhysicalDevice_};

    // Enable optional Vulkan 1.1/1.2 features for FSR 3's compute shaders.
    // shaderFloat16 covers fp16 *arithmetic*; the AMD FSR3 SDK shaders also pack
    // fp16 into storage buffers, which needs the 16-bit *storage* features
    // (storageBuffer16BitAccess / uniformAndStorageBuffer16BitAccess). Without
    // them the FFX Vulkan backend fails to build its compute pipelines and
    // ffxCreateContext returns rc=3 (RUNTIME_ERROR) - "Path C upscale failed".
    VkPhysicalDeviceVulkan11Features enabled11{};
    enabled11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    VkPhysicalDeviceVulkan12Features enabled12{};
    enabled12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    if (instanceApiVersion_ >= VK_API_VERSION_1_2) {
        VkPhysicalDeviceVulkan11Features supported11{};
        supported11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        VkPhysicalDeviceVulkan12Features supported12{};
        supported12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        supported11.pNext = &supported12;
        VkPhysicalDeviceFeatures2 features2{};
        features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features2.pNext = &supported11;
        vkGetPhysicalDeviceFeatures2(physicalDevice, &features2);
        if (supported12.shaderFloat16) {
            enabled12.shaderFloat16 = VK_TRUE;
            shaderFloat16Enabled_ = true;
            LOG_INFO("Enabling shaderFloat16 for FSR 3 compute shaders");
        }
        if (supported12.shaderInt8) {
            enabled12.shaderInt8 = VK_TRUE;
        }
        // The RT scene's set is rewritten when its buffers grow, by which time
        // the frame's secondaries have bound it (RtScene::writeDescriptors).
        rtSetUpdateAfterBind_ = supported12.descriptorBindingStorageBufferUpdateAfterBind &&
                                (!hardwareRayQuery_ || asFeatures.descriptorBindingAccelerationStructureUpdateAfterBind);
        if (rtSetUpdateAfterBind_) enabled12.descriptorBindingStorageBufferUpdateAfterBind = VK_TRUE;
        // Core in 1.2 and required of any 1.2 implementation, but the query
        // costs nothing and this block only runs when the instance reached
        // 1.2 at all -- on a 1.1 instance the frame ring stays on fences.
        if (supported12.timelineSemaphore) {
            enabled12.timelineSemaphore = VK_TRUE;
            timelineSemaphoreSupported_ = true;
            LOG_INFO("Enabling timelineSemaphore for frame synchronisation");
        }
        // The AMD FSR3 SDK backend hardcodes fp16Supported=true and always
        // selects the fp16 shader permutations, whose wave/subgroup reductions
        // operate on 16-bit types - that needs shaderSubgroupExtendedTypes.
        // Without it, ffxCreateContext fails building those pipelines (rc=3).
        if (supported12.shaderSubgroupExtendedTypes) {
            enabled12.shaderSubgroupExtendedTypes = VK_TRUE;
            LOG_INFO("Enabling shaderSubgroupExtendedTypes for FSR3 fp16 wave ops");
        }
        if (supported11.storageBuffer16BitAccess) {
            enabled11.storageBuffer16BitAccess = VK_TRUE;
            LOG_INFO("Enabling 16-bit storage for FSR3 SDK compute shaders");
        }
        if (supported11.uniformAndStorageBuffer16BitAccess) {
            enabled11.uniformAndStorageBuffer16BitAccess = VK_TRUE;
        }
        // Add each struct separately - vk-bootstrap owns the pNext chaining;
        // manually linking them would be overwritten when it appends the next.
        if (hardwareRayQuery_) enabled12.bufferDeviceAddress = VK_TRUE;
        if (xessDeviceReady_) {
            orFeatureFields(enabled11, xess11);
            orFeatureFields(enabled12, xess12);
        }
        deviceBuilder.add_pNext(&enabled11);
        deviceBuilder.add_pNext(&enabled12);
    }
    VkPhysicalDeviceAccelerationStructureFeaturesKHR enabledAs{};
    enabledAs.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
    VkPhysicalDeviceRayQueryFeaturesKHR enabledRayQuery{};
    enabledRayQuery.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
    if (hardwareRayQuery_) {
        enabledAs.accelerationStructure = VK_TRUE;
        enabledAs.descriptorBindingAccelerationStructureUpdateAfterBind =
            rtSetUpdateAfterBind_ ? VK_TRUE : VK_FALSE;
        enabledRayQuery.rayQuery = VK_TRUE;
        deviceBuilder.add_pNext(&enabledAs);
        deviceBuilder.add_pNext(&enabledRayQuery);
    }

    // synchronization2, which is core at the 1.3 this build now requires -
    // so there is no extension to ask for and no legacy device to ask it of.
    // The feature still has to be enabled explicitly, and the entry point is
    // still checked for below, because a driver advertising a version is not
    // the same as one that resolves every symbol in it.
    // Dynamic rendering, core at 1.3 like synchronization2 above. Asked for
    // here so the passes converted to it have the feature on; a pass still
    // using vkCmdBeginRenderPass is unaffected either way, so this can be
    // enabled before anything uses it.
    //
    // It is also what multiview stereo would be built on - VkRenderingInfo
    // carries the viewMask - so this is the first step of that rather than a
    // saving in its own right.
    VkPhysicalDeviceDynamicRenderingFeatures dynamicRenderingFeatures{};
    dynamicRenderingFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES;
    {
        VkPhysicalDeviceDynamicRenderingFeatures supported{};
        supported.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES;
        VkPhysicalDeviceFeatures2 probe{};
        probe.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        probe.pNext = &supported;
        vkGetPhysicalDeviceFeatures2(physicalDevice, &probe);
        if (supported.dynamicRendering) {
            dynamicRenderingFeatures.dynamicRendering = VK_TRUE;
            deviceBuilder.add_pNext(&dynamicRenderingFeatures);
            dynamicRenderingSupported_ = true;
            LOG_INFO("Enabling dynamic rendering (core 1.3)");
        } else {
            // A 1.3 device is required, so this means a driver that reports a
            // version it does not implement. Worth a line rather than a
            // silent fall back to render passes.
            LOG_WARNING("Device reports 1.3 but not dynamicRendering - "
                        "keeping render passes");
        }
    }

    VkPhysicalDeviceSynchronization2FeaturesKHR sync2Features{};
    sync2Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR;
    if (sync2Available) {
        sync2Features.synchronization2 = VK_TRUE;
        deviceBuilder.add_pNext(&sync2Features);
        synchronization2Supported_ = true;
        LOG_INFO("Enabling synchronization2 (core 1.3)");
    } else {
        LOG_INFO("synchronization2 not available - barriers use the legacy entry point");
    }

    VkPhysicalDeviceHostImageCopyFeaturesEXT hostCopyFeatures{};
    hostCopyFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES_EXT;
    if (hostImageCopyAvailable) {
        // Advertising the extension is not the same as having the feature.
        VkPhysicalDeviceHostImageCopyFeaturesEXT supported{};
        supported.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES_EXT;
        VkPhysicalDeviceFeatures2 probe{};
        probe.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        probe.pNext = &supported;
        vkGetPhysicalDeviceFeatures2(physicalDevice, &probe);
        if (supported.hostImageCopy) {
            hostCopyFeatures.hostImageCopy = VK_TRUE;
            deviceBuilder.add_pNext(&hostCopyFeatures);
            hostImageCopySupported_ = true;
            LOG_INFO("Enabling VK_EXT_host_image_copy - textures upload without a staging buffer");
        }
    }

#if defined(VK_EXT_device_fault)
    VkPhysicalDeviceFaultFeaturesEXT faultFeatures{};
    faultFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT;
    if (deviceFaultAvailable) {
        // Advertising the extension is not the same as having the feature.
        VkPhysicalDeviceFaultFeaturesEXT supported{};
        supported.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT;
        VkPhysicalDeviceFeatures2 probe{};
        probe.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        probe.pNext = &supported;
        vkGetPhysicalDeviceFeatures2(physicalDevice, &probe);
        if (supported.deviceFault) {
            faultFeatures.deviceFault = VK_TRUE;
            deviceBuilder.add_pNext(&faultFeatures);
            deviceFaultSupported_ = true;
        }
    }
#else
    (void)deviceFaultAvailable;
#endif

    // Enable AMD device coherent memory feature if the extension was enabled
    // (prevents validation errors when VMA selects memory types with DEVICE_COHERENT_BIT_AMD)
    VkPhysicalDeviceCoherentMemoryFeaturesAMD coherentFeatures{};
    coherentFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COHERENT_MEMORY_FEATURES_AMD;
    if (amdCoherentAvailable) {
        coherentFeatures.deviceCoherentMemory = VK_TRUE;
        deviceBuilder.add_pNext(&coherentFeatures);
        LOG_INFO("Enabling AMD device coherent memory");
    }

    // If the graphics queue family supports >= 2 queues, request a second one
    // for parallel texture/buffer uploads.  Both queues share the same family
    // so no queue-ownership-transfer barriers are needed.
    const bool requestTransferQueue = (graphicsQueueFamilyQueueCount_ >= 2);

    if (requestTransferQueue) {
        // Build a custom queue description list: 2 queues from the graphics
        // family, 1 queue from every other family (so present etc. still work).
        auto families = vkbPhysicalDevice_.get_queue_families();
        uint32_t gfxFamily = UINT32_MAX;
        for (uint32_t i = 0; i < static_cast<uint32_t>(families.size()); i++) {
            if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                gfxFamily = i;
                break;
            }
        }

        std::vector<vkb::CustomQueueDescription> queueDescs;
        for (uint32_t i = 0; i < static_cast<uint32_t>(families.size()); i++) {
            if (i == gfxFamily) {
                // Request 2 queues: [0] graphics, [1] transfer uploads; and
                // where frame generation is built in and the family has them,
                // [2] and [3] for its swap chain's presents and acquires
                // (FrameGeneration::Queues), idle while it is off.
                if (FrameGeneration::compiledIn() && graphicsQueueFamilyQueueCount_ >= 4) {
                    queueDescs.emplace_back(i, std::vector<float>{1.0f, 1.0f, 1.0f, 1.0f});
                } else {
                    queueDescs.emplace_back(i, std::vector<float>{1.0f, 1.0f});
                }
            } else {
                queueDescs.emplace_back(i, std::vector<float>{1.0f});
            }
        }
        deviceBuilder.custom_queue_setup(queueDescs);
    }

    auto devRet = deviceBuilder.build();
    if (!devRet) {
        LOG_ERROR("Failed to create Vulkan logical device: ", devRet.error().message());
        return false;
    }

    auto vkbDevice = devRet.value();
    device = vkbDevice.device;

    // Resolved once here rather than per barrier. The core name, since the
    // instance is 1.3: the KHR alias was needed only while a 1.2 instance
    // might have the extension without the promoted symbol.
    if (synchronization2Supported_) {
        cmdPipelineBarrier2_ = reinterpret_cast<PFN_vkCmdPipelineBarrier2>(
            vkGetDeviceProcAddr(device, "vkCmdPipelineBarrier2"));
        if (cmdPipelineBarrier2_ == nullptr) {
            // Advertised but not loadable. Nothing to do but take the legacy
            // path, which every barrier already falls back to.
            synchronization2Supported_ = false;
            LOG_WARNING("synchronization2 enabled but vkCmdPipelineBarrier2 did "
                        "not resolve - using the legacy entry point");
        }
    }
    setPipelineBarrier2Fn(cmdPipelineBarrier2_);

    // Only present with VK_EXT_debug_utils, which comes with validation. When
    // it is absent naming is a no-op, which is what a release build wants.
    setObjectNameFn(reinterpret_cast<PFN_vkSetDebugUtilsObjectNameEXT>(
        vkGetDeviceProcAddr(device, "vkSetDebugUtilsObjectNameEXT")));

    if (hostImageCopySupported_) {
        copyMemoryToImage_ = reinterpret_cast<PFN_vkCopyMemoryToImageEXT>(
            vkGetDeviceProcAddr(device, "vkCopyMemoryToImageEXT"));
        transitionImageLayoutHost_ = reinterpret_cast<PFN_vkTransitionImageLayoutEXT>(
            vkGetDeviceProcAddr(device, "vkTransitionImageLayoutEXT"));
        if (copyMemoryToImage_ == nullptr || transitionImageLayoutHost_ == nullptr) {
            hostImageCopySupported_ = false;
            LOG_WARNING("VK_EXT_host_image_copy enabled but its entry points did not "
                        "resolve - textures keep the staging buffer path");
        }
    }

#if defined(VK_EXT_device_fault)
    if (deviceFaultSupported_) {
        getDeviceFaultInfo_ = reinterpret_cast<PFN_vkGetDeviceFaultInfoEXT>(
            vkGetDeviceProcAddr(device, "vkGetDeviceFaultInfoEXT"));
        if (getDeviceFaultInfo_ == nullptr) deviceFaultSupported_ = false;
    }
#endif
    if (checkpointsSupported_) {
        cmdSetCheckpoint_ = reinterpret_cast<PFN_vkCmdSetCheckpointNV>(
            vkGetDeviceProcAddr(device, "vkCmdSetCheckpointNV"));
        getQueueCheckpointData_ = reinterpret_cast<PFN_vkGetQueueCheckpointDataNV>(
            vkGetDeviceProcAddr(device, "vkGetQueueCheckpointDataNV"));
        if (cmdSetCheckpoint_ == nullptr || getQueueCheckpointData_ == nullptr) {
            checkpointsSupported_ = false;
        }
    }
    // At warning level: a log of a lost device has to show whether these
    // were armed, or their silence reads as the driver having nothing to say.
    LOG_WARNING("Device-loss diagnostics: fault info ",
                deviceFaultSupported_ ? "on" : "off",
                ", queue checkpoints ", checkpointsSupported_ ? "on" : "off");

    if (requestTransferQueue) {
        // With custom_queue_setup, we must retrieve queues manually.
        auto families = vkbPhysicalDevice_.get_queue_families();
        uint32_t gfxFamily = UINT32_MAX;
        for (uint32_t i = 0; i < static_cast<uint32_t>(families.size()); i++) {
            if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                gfxFamily = i;
                break;
            }
        }
        graphicsQueueFamily = gfxFamily;
        vkGetDeviceQueue(device, gfxFamily, 0, &graphicsQueue);
        vkGetDeviceQueue(device, gfxFamily, 1, &transferQueue_);
        hasDedicatedTransfer_ = true;
        fgPresentQueue_ = VK_NULL_HANDLE;
        fgAcquireQueue_ = VK_NULL_HANDLE;
        if (FrameGeneration::compiledIn() && graphicsQueueFamilyQueueCount_ >= 4) {
            vkGetDeviceQueue(device, gfxFamily, 2, &fgPresentQueue_);
            vkGetDeviceQueue(device, gfxFamily, 3, &fgAcquireQueue_);
        }

        // Present queue: try the graphics family first (most common), otherwise
        // find a family that supports presentation.
        presentQueue = graphicsQueue;
        presentQueueFamily = gfxFamily;

        LOG_INFO("Dedicated transfer queue enabled (family ", gfxFamily, ", queue index 1)");
    } else {
        // Standard path - let vkb resolve queues.
        auto gqRet = vkbDevice.get_queue(vkb::QueueType::graphics);
        if (!gqRet) {
            LOG_ERROR("Failed to get graphics queue");
            return false;
        }
        graphicsQueue = gqRet.value();
        graphicsQueueFamily = vkbDevice.get_queue_index(vkb::QueueType::graphics).value();

        auto pqRet = vkbDevice.get_queue(vkb::QueueType::present);
        if (!pqRet) {
            presentQueue = graphicsQueue;
            presentQueueFamily = graphicsQueueFamily;
        } else {
            presentQueue = pqRet.value();
            presentQueueFamily = vkbDevice.get_queue_index(vkb::QueueType::present).value();
        }
    }

    LOG_INFO("Vulkan logical device created");
    return true;
}

bool VkContext::createAllocator() {
    VmaAllocatorCreateInfo allocInfo{};
    allocInfo.instance = instance;
    allocInfo.physicalDevice = physicalDevice;
    allocInfo.device = device;
    // VMA asserts when handed a version newer than the headers it was compiled
    // against, and the two do not have to agree: the NDK ships Vulkan 1.3
    // headers while a Pixel's loader reports an instance at 1.4. Telling it a
    // version it has no code for is wrong even where the assert is compiled
    // out, so clamp rather than raise the ceiling.
    const uint32_t vmaCeiling = VK_MAKE_API_VERSION(
        0, VMA_VULKAN_VERSION / 1000000, (VMA_VULKAN_VERSION / 1000) % 1000, 0);
    allocInfo.vulkanApiVersion = std::min(instanceApiVersion_, vmaCeiling);
    // Acceleration structure builds take their inputs by device address.
    if (hardwareRayQuery_) allocInfo.flags |= VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
    if (memoryBudgetSupported_) allocInfo.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
    if (instanceApiVersion_ > vmaCeiling) {
        LOG_INFO("Instance is Vulkan ", VK_VERSION_MAJOR(instanceApiVersion_), ".",
                 VK_VERSION_MINOR(instanceApiVersion_), " but VMA was built for ",
                 VK_VERSION_MAJOR(vmaCeiling), ".", VK_VERSION_MINOR(vmaCeiling),
                 "; the allocator is told the lower one");
    }

    if (vmaCreateAllocator(&allocInfo, &allocator) != VK_SUCCESS) {
        LOG_ERROR("Failed to create VMA allocator");
        return false;
    }

    LOG_INFO("VMA allocator created");
    createHostWritePool();
    return true;
}

void VkContext::createHostWritePool() {
    setHostWritePool({});
    if (!allocator) return;
    // Every usage the CPU_TO_GPU buffers have. A buffer with fewer usage bits
    // accepts at least the memory types this one does (Vulkan spec, buffer
    // memory requirements), so the type checked here suits all of them.
    VkBufferCreateInfo probe{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    probe.size = 65536;
    probe.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                  VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                  VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                  VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (hardwareRayQuery_) {
        probe.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                       VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    }
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
    aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    uint32_t type = 0;
    if (vmaFindMemoryTypeIndexForBufferInfo(allocator, &probe, &aci, &type) != VK_SUCCESS) return;
    // The type the default path picks when every type is allowed: if that is
    // another one, some buffers would have gone elsewhere - leave them be.
    uint32_t anyType = 0;
    if (vmaFindMemoryTypeIndex(allocator, UINT32_MAX, &aci, &anyType) != VK_SUCCESS || anyType != type) return;

    const VkPhysicalDeviceMemoryProperties* mp = nullptr;
    vmaGetMemoryProperties(allocator, &mp);
    if (!mp || type >= mp->memoryTypeCount) return;
    const VkMemoryPropertyFlags flags = mp->memoryTypes[type].propertyFlags;
    const uint32_t heap = mp->memoryTypes[type].heapIndex;
    const VkDeviceSize heapSize = mp->memoryHeaps[heap].size;
    // Only a window: device-local and host-visible memory in a device-local
    // heap smaller than another device-local heap. Not on one shared heap
    // (phones, Apple, integrated GPUs) nor with resizable BAR (the type then
    // lies in the whole video memory heap, whose budget the driver reports).
    bool biggerLocalHeap = false;
    for (uint32_t h = 0; h < mp->memoryHeapCount; ++h) {
        if (h != heap && (mp->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) &&
            mp->memoryHeaps[h].size > heapSize)
            biggerLocalHeap = true;
    }
    const bool window = (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
                        (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
                        (mp->memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && biggerLocalHeap;
    if (!window) {
        LOG_INFO("Host-write buffers: memory type ", type, " (heap ", heap, ", ", heapSize >> 20,
                 " MB) is no small video memory window - default allocation");
        return;
    }
    // Fixed-size blocks: VMA checks no budget for a pool with an explicit
    // block size, so the blocks are made although the driver reports the heap
    // full. At most three quarters of the heap in blocks; past that, buffers
    // go the default way as before (createVmaBuffer).
    constexpr VkDeviceSize kBlockSize = 4ull << 20;
    const uint32_t maxBlocks = static_cast<uint32_t>(heapSize * 3 / 4 / kBlockSize);
    if (maxBlocks < 2) return;
    VmaPoolCreateInfo pci{};
    pci.memoryTypeIndex = type;
    pci.blockSize = kBlockSize;
    pci.maxBlockCount = maxBlocks;
    VmaPool pool = VK_NULL_HANDLE;
    if (vmaCreatePool(allocator, &pci, &pool) != VK_SUCCESS || !pool) {
        LOG_WARNING("Host-write buffers: no pool on memory type ", type, " - default allocation");
        return;
    }
    vmaSetPoolName(allocator, pool, "host-write (BAR window)");
    HostWritePool p;
    p.allocator = allocator;
    p.pool = pool;
    p.memoryType = type;
    p.flags = flags;
    p.usage = probe.usage;
    p.blockSize = kBlockSize;
    p.maxBlocks = maxBlocks;
    setHostWritePool(p);
    LOG_INFO("Host-write buffers: pool on memory type ", type, " (heap ", heap, ", ", heapSize >> 20,
             " MB window), blocks of ", kBlockSize >> 20, " MB, at most ", maxBlocks);
}

// ---------------------------------------------------------------------------
// Pipeline cache persistence
// ---------------------------------------------------------------------------

static std::string getPipelineCachePath() {
#if defined(__ANDROID__)
    // No HOME there; the activity gives the app's own config folder.
    if (const char* root = std::getenv("WOWEE_CONFIG_ROOT"); root && *root)
        return std::string(root) + "/pipeline_cache.bin";
    return "./pipeline_cache.bin";
#elif defined(_WIN32)
    if (const char* appdata = std::getenv("APPDATA"))
        return std::string(appdata) + "\\wowee\\pipeline_cache.bin";
    return ".\\pipeline_cache.bin";
#elif defined(__APPLE__)
    if (const char* home = std::getenv("HOME"))
        return std::string(home) + "/Library/Caches/wowee/pipeline_cache.bin";
    return "./pipeline_cache.bin";
#else
    if (const char* home = std::getenv("HOME"))
        return std::string(home) + "/.local/share/wowee/pipeline_cache.bin";
    return "./pipeline_cache.bin";
#endif
}

bool VkContext::createPipelineCache() {
    // NVIDIA drivers have their own built-in pipeline/shader disk cache.
    // Using VkPipelineCache on NVIDIA 590.x causes vkCmdBeginRenderPass to
    // SIGSEGV inside libnvidia-glcore - skip entirely on NVIDIA GPUs.
    if (gpuVendorId_ == 0x10DE) {
        LOG_INFO("Pipeline cache: skipped (NVIDIA driver provides built-in caching)");
        return true;
    }

    std::string path = getPipelineCachePath();

    // Try to load existing cache data from disk.
    std::vector<char> cacheData;
    {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (file.is_open()) {
            auto size = file.tellg();
            if (size > 0) {
                cacheData.resize(static_cast<size_t>(size));
                file.seekg(0);
                file.read(cacheData.data(), size);
                if (!file) {
                    LOG_WARNING("Pipeline cache file read failed, starting with empty cache");
                    cacheData.clear();
                }
            }
        }
    }

    VkPipelineCacheCreateInfo cacheCI{};
    cacheCI.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    cacheCI.initialDataSize = cacheData.size();
    cacheCI.pInitialData = cacheData.empty() ? nullptr : cacheData.data();

    VkResult result = vkCreatePipelineCache(device, &cacheCI, nullptr, &pipelineCache_);
    if (result != VK_SUCCESS) {
        // If loading stale/corrupt data caused failure, retry with empty cache.
        if (!cacheData.empty()) {
            LOG_WARNING("Pipeline cache creation failed with saved data, retrying empty");
            cacheCI.initialDataSize = 0;
            cacheCI.pInitialData = nullptr;
            result = vkCreatePipelineCache(device, &cacheCI, nullptr, &pipelineCache_);
        }
        if (result != VK_SUCCESS) {
            LOG_WARNING("Pipeline cache creation failed - pipelines will not be cached");
            pipelineCache_ = VK_NULL_HANDLE;
            return false;
        }
    }

    if (!cacheData.empty()) {
        LOG_INFO("Pipeline cache loaded from disk (", cacheData.size(), " bytes)");
    } else {
        LOG_INFO("Pipeline cache created (empty)");
    }
    return true;
}

void VkContext::savePipelineCache() {
    if (!pipelineCache_ || !device) return;

    size_t dataSize = 0;
    if (vkGetPipelineCacheData(device, pipelineCache_, &dataSize, nullptr) != VK_SUCCESS || dataSize == 0) {
        LOG_WARNING("Failed to query pipeline cache size");
        return;
    }

    std::vector<char> data(dataSize);
    if (vkGetPipelineCacheData(device, pipelineCache_, &dataSize, data.data()) != VK_SUCCESS) {
        LOG_WARNING("Failed to retrieve pipeline cache data");
        return;
    }

    std::string path = getPipelineCachePath();
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());

    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file.is_open()) {
        LOG_WARNING("Failed to open pipeline cache file for writing: ", path);
        return;
    }

    file.write(data.data(), static_cast<std::streamsize>(dataSize));
    file.close();

    LOG_INFO("Pipeline cache saved to disk (", dataSize, " bytes)");
}

/// Asks for an unrotated swapchain where the surface allows it.
///
/// Android hands a portrait-native panel to a landscape activity by reporting
/// currentTransform as a 90 degree rotation, and vk-bootstrap adopts that when
/// nothing else is asked for. Adopting it is a promise to rotate the rendering
/// to match, which this renderer does not do, so the whole interface came out
/// turned on its side. Asking for identity moves the rotation to the display
/// controller, which costs a composition pass and is what an engine without
/// pre-rotation should do.
///
/// A surface that cannot present unrotated keeps its own transform, and the
/// caller is no worse off than before.
/// Returns true when it asked for a transform the surface is not already using,
/// which makes VK_SUBOPTIMAL_KHR the permanent answer from then on.
static bool requestIdentityTransform(vkb::SwapchainBuilder& builder,
                                     VkPhysicalDevice physicalDevice,
                                     VkSurfaceKHR surface) {
    VkSurfaceCapabilitiesKHR caps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice, surface, &caps) != VK_SUCCESS) {
        return false;
    }
    if (caps.currentTransform == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) return false;
    if (!(caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)) {
        LOG_WARNING("Surface reports transform 0x", std::hex, caps.currentTransform, std::dec,
                    " and cannot present unrotated; the image will be rotated");
        return false;
    }
    builder.set_pre_transform_flags(VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);
    return true;
}

bool VkContext::createSwapchain(int width, int height) {
#ifdef WOWEE_VR
    // No swapchain on the window: each eye is rendered into an image of its
    // own, at the headset's size, and copied into the headset's swapchain at
    // the end of its frame. The window gets a mirror (vr_runtime.cpp).
    (void)width;
    (void)height;
    if (!vr::Runtime::get().createEyeTargets(*this, MAX_FRAMES_IN_FLIGHT, swapchainImages, swapchainImageViews,
                                             swapchainExtent, swapchainFormat)) {
        LOG_ERROR("VR: could not create the eye render targets");
        return false;
    }
    swapchainDirty = false;
    return true;
#endif
    if (frameGenerationWanted_ && createFrameGenerationSwapchain(width, height)) {
        swapchainDirty = false;
        return true;
    }
    vkb::SwapchainBuilder swapchainBuilder{physicalDevice, device, surface};

    auto& builder = swapchainBuilder
        .set_desired_format({.format = VK_FORMAT_B8G8R8A8_UNORM, .colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR})
        .set_desired_extent(static_cast<uint32_t>(width), static_cast<uint32_t>(height))
        .set_image_usage_flags(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
        .set_desired_min_image_count(2)
        .set_old_swapchain(swapchain);

    presentsOffNativeTransform_ = requestIdentityTransform(builder, physicalDevice, surface);

    if (vsync_) {
        builder.set_desired_present_mode(VK_PRESENT_MODE_FIFO_KHR);
    } else {
        builder.set_desired_present_mode(VK_PRESENT_MODE_IMMEDIATE_KHR);
        builder.add_fallback_present_mode(VK_PRESENT_MODE_MAILBOX_KHR);
        builder.add_fallback_present_mode(VK_PRESENT_MODE_FIFO_RELAXED_KHR);
    }

    // Said when it changes, not on every rebuild: a window being dragged
    // rebuilds the swapchain repeatedly and this would bury the log. A
    // present mode is the difference between a frame rate held at the
    // refresh and one that runs past it, so the changes are worth a line.
    if (loggedPresentVsync_ != (vsync_ ? 1 : 0)) {
        loggedPresentVsync_ = vsync_ ? 1 : 0;
        LOG_WARNING("Swapchain present mode now ",
                    vsync_ ? "FIFO (vsync on)" : "IMMEDIATE (vsync off)");
    }

    auto swapRet = builder.build();

    if (!swapRet) {
        LOG_ERROR("Failed to create Vulkan swapchain: ", swapRet.error().message());
        return false;
    }

    // Destroy old swapchain if recreating
    if (swapchain != VK_NULL_HANDLE) {
        destroySwapchain();
    }

    auto vkbSwap = swapRet.value();
    swapchain = vkbSwap.swapchain;
    swapchainFormat = vkbSwap.image_format;
    swapchainExtent = vkbSwap.extent;
    swapchainImages = vkbSwap.get_images().value();
    swapchainImageViews = vkbSwap.get_image_views().value();

    // Create framebuffers for ImGui render pass (created after ImGui resources)
    // Will be created in createImGuiResources or recreateSwapchain

    LOG_INFO("Vulkan swapchain created: ", swapchainExtent.width, "x", swapchainExtent.height,
             " (", swapchainImages.size(), " images)");
    swapchainDirty = false;
    return true;
}

void VkContext::destroySwapchain() {
#ifdef WOWEE_VR
    swapchainImageViews.clear();  // the runtime's, destroyed with its images
#endif
    for (auto fb : swapchainFramebuffers) {
        if (fb) vkDestroyFramebuffer(device, fb, nullptr);
    }
    swapchainFramebuffers.clear();

    for (auto iv : swapchainImageViews) {
        if (iv) vkDestroyImageView(device, iv, nullptr);
    }
    swapchainImageViews.clear();
    swapchainImages.clear();

    if (frameGeneration_.live()) {
        frameGeneration_.destroy();
        swapchain = VK_NULL_HANDLE;
    } else if (swapchain) {
        vkDestroySwapchainKHR(device, swapchain, nullptr);
        swapchain = VK_NULL_HANDLE;
    }
}

// ---- FSR 3 frame generation ------------------------------------------------

void VkContext::setFrameGenerationWanted(bool wanted) {
    if (frameGenerationWanted_ == wanted) return;
    frameGenerationWanted_ = wanted;
    if (!wanted) frameGenerationError_.clear();
    swapchainDirty = true;
}

std::string VkContext::frameGenerationUnavailableReason(bool german) const {
    if (!FrameGeneration::compiledIn()) return FrameGeneration::buildReason(german);
    if (device != VK_NULL_HANDLE && (fgPresentQueue_ == VK_NULL_HANDLE || fgAcquireQueue_ == VK_NULL_HANDLE)) {
        return german ? "Die Grafikkarte hat zu wenige Grafik-Queues dafür (vier nötig)."
                      : "The GPU has too few graphics queues for it (four are needed).";
    }
    if (!frameGenerationError_.empty()) {
        return (german ? "AMDs Bildgenerierung ließ sich nicht starten: "
                       : "AMD's frame generation could not start: ") + frameGenerationError_;
    }
    return {};
}

bool VkContext::createFrameGenerationSwapchain(int width, int height) {
    if (!FrameGeneration::compiledIn() || fgPresentQueue_ == VK_NULL_HANDLE || fgAcquireQueue_ == VK_NULL_HANDLE) {
        return false;
    }
    const auto fail = [&](const std::string& why) {
        frameGenerationError_ = why;
        LOG_WARNING("FSR 3 frame generation: ", why, "; the ordinary swapchain is made instead");
        return false;
    };
    VkSurfaceCapabilitiesKHR caps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice, surface, &caps) != VK_SUCCESS) {
        return fail("the surface could not be asked what it can hold");
    }
    uint32_t formatCount = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &formatCount, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(formatCount);
    vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &formatCount, formats.data());
    const bool formatOffered = std::any_of(formats.begin(), formats.end(), [](const VkSurfaceFormatKHR& f) {
        return f.format == VK_FORMAT_B8G8R8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    });
    if (!formatOffered) return fail("the surface offers no 8-bit BGRA format");
    uint32_t modeCount = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice, surface, &modeCount, nullptr);
    std::vector<VkPresentModeKHR> modes(modeCount);
    vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice, surface, &modeCount, modes.data());
    // As vk-bootstrap is asked for the ordinary swapchain.
    VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
    if (!vsync_) {
        for (VkPresentModeKHR want : {VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR,
                                      VK_PRESENT_MODE_FIFO_RELAXED_KHR}) {
            if (std::find(modes.begin(), modes.end(), want) != modes.end()) {
                presentMode = want;
                break;
            }
        }
    }
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        extent.width = std::clamp(static_cast<uint32_t>(width), caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height =
            std::clamp(static_cast<uint32_t>(height), caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (extent.width == 0 || extent.height == 0) return false;  // minimised: the rebuild waits for a window
    uint32_t imageCount = std::max(caps.minImageCount, 2u);
    if (caps.maxImageCount > 0) imageCount = std::min(imageCount, caps.maxImageCount);

    VkSwapchainCreateInfoKHR ci{};
    ci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    ci.surface = surface;
    ci.minImageCount = imageCount;
    ci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    ci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    ci.imageExtent = extent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                            ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                            : static_cast<VkCompositeAlphaFlagBitsKHR>(caps.supportedCompositeAlpha &
                                                                       (~caps.supportedCompositeAlpha + 1));
    ci.presentMode = presentMode;
    ci.clipped = VK_TRUE;

    // The old swapchain goes first: AMD's makes its own on the same surface.
    if (swapchain != VK_NULL_HANDLE) {
        if (frameGeneration_.live()) {
            frameGeneration_.destroy();
        } else {
            vkDestroySwapchainKHR(device, swapchain, nullptr);
        }
        swapchain = VK_NULL_HANDLE;
    }

    FrameGeneration::Queues queues;
    queues.game = graphicsQueue;
    queues.gameFamily = graphicsQueueFamily;
    queues.present = fgPresentQueue_;
    queues.presentFamily = graphicsQueueFamily;
    queues.acquire = fgAcquireQueue_;
    queues.acquireFamily = graphicsQueueFamily;
    VkSwapchainKHR made = VK_NULL_HANDLE;
    if (!frameGeneration_.create(physicalDevice, device, queues, ci, &made)) {
        return fail(frameGeneration_.lastError());
    }
    uint32_t count = 0;
    frameGeneration_.getImages(made, &count, nullptr);
    std::vector<VkImage> images(count);
    if (count == 0 || frameGeneration_.getImages(made, &count, images.data()) != VK_SUCCESS) {
        frameGeneration_.destroy();
        return fail("its swap chain gave no images");
    }
    std::vector<VkImageView> views(count, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < count; ++i) {
        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = images[i];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = ci.imageFormat;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(device, &vi, nullptr, &views[i]) != VK_SUCCESS) {
            for (VkImageView v : views) {
                if (v) vkDestroyImageView(device, v, nullptr);
            }
            frameGeneration_.destroy();
            return fail("a view of its images could not be made");
        }
    }
    swapchain = made;
    swapchainFormat = ci.imageFormat;
    swapchainExtent = extent;
    swapchainImages = std::move(images);
    swapchainImageViews = std::move(views);
    presentsOffNativeTransform_ = false;
    frameGenerationError_.clear();
    fgUiDrawn_ = false;
    fgHudlessDrawn_ = false;
    LOG_INFO("Vulkan swapchain created by FSR 3 frame generation: ", extent.width, "x", extent.height, " (",
             swapchainImages.size(), " images, ",
             presentMode == VK_PRESENT_MODE_FIFO_KHR ? "vsync on" : "vsync off", ")");
    return true;
}

bool VkContext::createFrameGenerationTargets() {
    destroyFrameGenerationTargets();
    const auto makeImage = [&](VkImageUsageFlags usage, VkImage& image, VmaAllocation& alloc, VkImageView& view) {
        VkImageCreateInfo ii{};
        ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = swapchainFormat;
        ii.extent = {swapchainExtent.width, swapchainExtent.height, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = usage;
        ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VmaAllocationCreateInfo ai{};
        ai.usage = VMA_MEMORY_USAGE_GPU_ONLY;
        if (vmaCreateImage(allocator, &ii, &ai, &image, &alloc, nullptr) != VK_SUCCESS) return false;
        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = swapchainFormat;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        return vkCreateImageView(device, &vi, nullptr, &view) == VK_SUCCESS;
    };
    if (!makeImage(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                   fgUiImage_, fgUiAlloc_, fgUiView_) ||
        !makeImage(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   fgCaptureImage_, fgCaptureAlloc_, fgCaptureView_) ||
        !makeImage(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   fgHudlessImage_, fgHudlessAlloc_, fgHudlessView_)) {
        LOG_ERROR("FSR 3 frame generation: the interface's images could not be made");
        destroyFrameGenerationTargets();
        return false;
    }

    // The interface's passes: the overlay pass's attachment, so its pipelines
    // draw here, left for the swap chain to read.
    VkAttachmentDescription color{};
    color.format = swapchainFormat;
    color.samples = VK_SAMPLE_COUNT_1_BIT;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    color.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;
    // The overlay pass's own dependency, so that the interface's pipelines,
    // made for that pass, are compatible with these (a render pass's
    // dependencies count towards that). The rest is frameGenerationUiBarrier.
    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
    VkRenderPassCreateInfo rp{};
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp.attachmentCount = 1;
    rp.pAttachments = &color;
    rp.subpassCount = 1;
    rp.pSubpasses = &subpass;
    rp.dependencyCount = 1;
    rp.pDependencies = &dep;
    if (vkCreateRenderPass(device, &rp, nullptr, &fgUiClearPass_) != VK_SUCCESS) {
        destroyFrameGenerationTargets();
        return false;
    }
    color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    color.initialLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (vkCreateRenderPass(device, &rp, nullptr, &fgUiLoadPass_) != VK_SUCCESS) {
        destroyFrameGenerationTargets();
        return false;
    }
    VkFramebufferCreateInfo fb{};
    fb.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fb.renderPass = fgUiClearPass_;
    fb.attachmentCount = 1;
    fb.pAttachments = &fgUiView_;
    fb.width = swapchainExtent.width;
    fb.height = swapchainExtent.height;
    fb.layers = 1;
    if (vkCreateFramebuffer(device, &fb, nullptr, &fgUiFramebuffer_) != VK_SUCCESS) {
        destroyFrameGenerationTargets();
        return false;
    }
    fb.renderPass = overlayRenderPass;
    fb.pAttachments = &fgCaptureView_;
    if (vkCreateFramebuffer(device, &fb, nullptr, &fgCaptureFramebuffer_) != VK_SUCCESS) {
        destroyFrameGenerationTargets();
        return false;
    }
    fb.pAttachments = &fgHudlessView_;
    if (vkCreateFramebuffer(device, &fb, nullptr, &fgHudlessFramebuffer_) != VK_SUCCESS) {
        destroyFrameGenerationTargets();
        return false;
    }
    fgUiDrawn_ = false;
    fgHudlessDrawn_ = false;
    return true;
}

void VkContext::frameGenerationImageBarrier(VkCommandBuffer cmd, VkImage image, bool handOver) const {
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (handOver) {
        b.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &b);
    } else {
        // Its last contents are not needed: the frame covers it whole. After
        // the acquire's semaphore, which the frame waits on at this stage.
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    }
}

void VkContext::frameGenerationUiBarrier(VkCommandBuffer cmd, bool beforeDrawing) const {
    // Before: after whatever read the image last - the swap chain's copy of
    // it (a transfer or a compute pass) and the capture's sampling.
    // After: the interface written, for those same readers.
    VkMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    constexpr VkPipelineStageFlags readers =
        VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    if (beforeDrawing) {
        vkCmdPipelineBarrier(cmd, readers, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 0,
                             nullptr);
    } else {
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, readers, 0, 1, &b, 0, nullptr, 0,
                             nullptr);
    }
}

void VkContext::destroyFrameGenerationTargets() {
    if (device == VK_NULL_HANDLE) return;
    for (VkFramebuffer* fb : {&fgUiFramebuffer_, &fgCaptureFramebuffer_, &fgHudlessFramebuffer_}) {
        if (*fb) vkDestroyFramebuffer(device, *fb, nullptr);
        *fb = VK_NULL_HANDLE;
    }
    for (VkRenderPass* pass : {&fgUiClearPass_, &fgUiLoadPass_}) {
        if (*pass) vkDestroyRenderPass(device, *pass, nullptr);
        *pass = VK_NULL_HANDLE;
    }
    for (VkImageView* view : {&fgUiView_, &fgCaptureView_, &fgHudlessView_}) {
        if (*view) vkDestroyImageView(device, *view, nullptr);
        *view = VK_NULL_HANDLE;
    }
    if (fgUiImage_) vmaDestroyImage(allocator, fgUiImage_, fgUiAlloc_);
    if (fgCaptureImage_) vmaDestroyImage(allocator, fgCaptureImage_, fgCaptureAlloc_);
    if (fgHudlessImage_) vmaDestroyImage(allocator, fgHudlessImage_, fgHudlessAlloc_);
    fgUiImage_ = fgCaptureImage_ = fgHudlessImage_ = VK_NULL_HANDLE;
    fgUiAlloc_ = fgCaptureAlloc_ = fgHudlessAlloc_ = VK_NULL_HANDLE;
    fgUiDrawn_ = false;
    fgHudlessDrawn_ = false;
}

bool VkContext::createCommandPools() {
    // Per-frame command pools (resettable)
    for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = graphicsQueueFamily;

        if (vkCreateCommandPool(device, &poolInfo, nullptr, &frames[i].commandPool) != VK_SUCCESS) {
            LOG_ERROR("Failed to create command pool for frame ", i);
            return false;
        }

        VkCommandBufferAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocInfo.commandPool = frames[i].commandPool;
        allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocInfo.commandBufferCount = 1;

        if (vkAllocateCommandBuffers(device, &allocInfo, &frames[i].commandBuffer) != VK_SUCCESS) {
            LOG_ERROR("Failed to allocate command buffer for frame ", i);
            return false;
        }

        // The prologue, from a pool of its own (see FrameData::prologueBuffer).
        if (vkCreateCommandPool(device, &poolInfo, nullptr, &frames[i].prologuePool) != VK_SUCCESS) {
            LOG_ERROR("Failed to create prologue command pool for frame ", i);
            return false;
        }
        allocInfo.commandPool = frames[i].prologuePool;
        if (vkAllocateCommandBuffers(device, &allocInfo, &frames[i].prologueBuffer) != VK_SUCCESS) {
            LOG_ERROR("Failed to allocate prologue command buffer for frame ", i);
            return false;
        }
    }

    // Immediate submits make their pools per thread, on first use
    // (beginSingleTimeCommands); upload batches one per batch. Both from the
    // graphics family, the only one anything here submits to.
    if (!immRegistry_) immRegistry_ = std::make_shared<detail::ImmediateRegistry>();
    {
        std::lock_guard<std::mutex> lock(immRegistry_->mutex);
        immRegistry_->device = device;
        immRegistry_->family = graphicsQueueFamily;
    }

    return true;
}

void VkContext::createGpuQueryPools() {
    // A period of zero means the device does not timestamp; a queue family can
    // report zero valid bits even on a device that does, which MoltenVK and
    // some mobile drivers do. Both have to hold.
    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, families.data());
    const uint32_t validBits = (graphicsQueueFamily < familyCount)
        ? families[graphicsQueueFamily].timestampValidBits : 0;
    gpuTimingSupported_ = (timestampPeriodNs_ > 0.0f) && (validBits > 0);
    if (!gpuTimingSupported_) {
        LOG_WARNING("GPU timing unavailable: timestampPeriod=", timestampPeriodNs_,
                    ", the graphics queue reports ", validBits,
                    " valid timestamp bits - the per-pass GPU breakdown will be empty");
        return;
    }

    VkQueryPoolCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    info.queryCount = kMaxGpuMarks;
    for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; ++i) {
        if (vkCreateQueryPool(device, &info, nullptr, &gpuQueryPools_[i]) != VK_SUCCESS) {
            LOG_WARNING("Could not create the GPU timestamp pool; per-pass GPU "
                        "timings will be empty");
            gpuTimingSupported_ = false;
            return;
        }
    }
    gpuTimingForStageReport_ = core::envFlagEnabled("WOWEE_FRAME_PROFILE", false);
    LOG_INFO("GPU timing available: ", timestampPeriodNs_, "ns per tick, ",
             kMaxGpuMarks, " marks per frame, written while profiling");
}

void VkContext::checkpoint(VkCommandBuffer cmd, const char* label) {
    if (!checkpointsSupported_ || cmdSetCheckpoint_ == nullptr || cmd == VK_NULL_HANDLE) return;
    cmdSetCheckpoint_(cmd, label);
}

void VkContext::noteDeviceLost(const char* where, VkResult result) {
    if (classifyGpuResult(result) != GpuResultClass::DeviceLost) return;
    // The first report is the one that matters: every call after it fails
    // the same way, and a log full of them buries the one that was first.
    if (deviceLost_) return;
    deviceLost_ = true;
    LOG_ERROR("Device lost - first seen by ", where);
    reportDeviceFault();
}

VkResult VkContext::waitIdle(const char* where) {
    if (device == VK_NULL_HANDLE) return VK_SUCCESS;
    const VkResult r = ::wowee::rendering::deviceWaitIdle(device);
    if (r != VK_SUCCESS) LOG_ERROR("vkDeviceWaitIdle failed in ", where, ": ", static_cast<int>(r));
    noteDeviceLost(where, r);
    return r;
}

void VkContext::reportDeviceFault() {
    // What each queue had reached. A checkpoint is the marker most recently
    // executed at a stage, so the pass named here is the one that was running
    // - or the last one that finished, if the fault was in what came after.
    if (checkpointsSupported_ && getQueueCheckpointData_ != nullptr) {
        auto report = [&](VkQueue queue, const char* name) {
            if (queue == VK_NULL_HANDLE) return;
            uint32_t count = 0;
            getQueueCheckpointData_(queue, &count, nullptr);
            if (count == 0) {
                LOG_ERROR("  ", name, " queue: no checkpoint reached");
                return;
            }
            std::vector<VkCheckpointDataNV> data(count);
            for (auto& d : data) d.sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV;
            getQueueCheckpointData_(queue, &count, data.data());
            for (uint32_t i = 0; i < count; ++i) {
                const char* label = static_cast<const char*>(data[i].pCheckpointMarker);
                LOG_ERROR("  ", name, " queue last reached '", label ? label : "?",
                          "' at stage 0x", std::hex,
                          static_cast<uint32_t>(data[i].stage), std::dec);
            }
        };
        report(graphicsQueue, "graphics");
        if (hasDedicatedTransfer_ && transferQueue_ != graphicsQueue) report(transferQueue_, "upload");
    }

#if defined(VK_EXT_device_fault)
    if (!deviceFaultSupported_ || getDeviceFaultInfo_ == nullptr) return;
    VkDeviceFaultCountsEXT counts{};
    counts.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT;
    VkResult r = getDeviceFaultInfo_(device, &counts, nullptr);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
        LOG_ERROR("  vkGetDeviceFaultInfoEXT (counts): ", static_cast<int>(r));
        return;
    }
    std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
    std::vector<VkDeviceFaultVendorInfoEXT> vendor(counts.vendorInfoCount);
    counts.vendorBinarySize = 0;  // the binary blob is for the vendor's tools, not a log
    VkDeviceFaultInfoEXT info{};
    info.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT;
    info.pAddressInfos = addresses.empty() ? nullptr : addresses.data();
    info.pVendorInfos = vendor.empty() ? nullptr : vendor.data();
    r = getDeviceFaultInfo_(device, &counts, &info);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
        LOG_ERROR("  vkGetDeviceFaultInfoEXT: ", static_cast<int>(r));
        return;
    }
    info.description[VK_MAX_DESCRIPTION_SIZE - 1] = '\0';
    LOG_ERROR("  driver says: '", info.description, "'");
    auto kind = [](VkDeviceFaultAddressTypeEXT t) {
        switch (t) {
            case VK_DEVICE_FAULT_ADDRESS_TYPE_NONE_EXT: return "none";
            case VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT: return "invalid read";
            case VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_EXT: return "invalid write";
            case VK_DEVICE_FAULT_ADDRESS_TYPE_EXECUTE_INVALID_EXT: return "invalid execute";
            case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_UNKNOWN_EXT: return "instruction pointer unknown";
            case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_INVALID_EXT: return "instruction pointer invalid";
            case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_FAULT_EXT: return "instruction pointer fault";
            default: return "?";
        }
    };
    if (counts.addressInfoCount == 0) {
        LOG_ERROR("  no faulting address reported - a hang or timeout rather than a bad access");
    }
    for (uint32_t i = 0; i < counts.addressInfoCount; ++i) {
        LOG_ERROR("  fault ", i, ": ", kind(addresses[i].addressType),
                  " at 0x", std::hex, addresses[i].reportedAddress,
                  " (within 0x", addresses[i].addressPrecision, ")", std::dec);
    }
    for (uint32_t i = 0; i < counts.vendorInfoCount; ++i) {
        vendor[i].description[VK_MAX_DESCRIPTION_SIZE - 1] = '\0';
        LOG_ERROR("  vendor ", i, ": '", vendor[i].description,
                  "' code 0x", std::hex, vendor[i].vendorFaultCode,
                  " data 0x", vendor[i].vendorFaultData, std::dec);
    }
#endif
}

void VkContext::gpuMark(VkCommandBuffer cmd, const char* label) {
    // A mark is also a checkpoint, so the two name the same places and a
    // fault report reads against the same labels as the timing overlay.
    checkpoint(cmd, label);
    if (cmd == VK_NULL_HANDLE) return;
    gpuMarkAt(cmd, gpuReserveMarks(1), label);
}

uint32_t VkContext::gpuReserveMarks(uint32_t count) {
    // Pending is set at the top of a frame that records timestamps, which is
    // the whole of "is anyone profiling" as far as recording is concerned.
    if (!gpuMarksPending_[currentFrame]) return kNoGpuMark;
    uint32_t& n = gpuMarkCount_[currentFrame];
    if (count == 0 || n + count > kMaxGpuMarks) return kNoGpuMark;   // the tail of a frame is lost, not the frame
    const uint32_t base = n;
    n += count;
    return base;
}

void VkContext::gpuMarkAt(VkCommandBuffer cmd, uint32_t index, const char* label) {
    if (index == kNoGpuMark || index >= kMaxGpuMarks || cmd == VK_NULL_HANDLE) return;
    // A query that was not reset this frame may not be written.
    if (!gpuMarksPending_[currentFrame]) return;
    gpuMarkLabels_[currentFrame][index] = label;
    // Bottom of pipe: the mark is "everything before this has finished", which
    // is what makes the gap to the next mark the cost of the pass between them.
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                        gpuQueryPools_[currentFrame], index);
}

void VkContext::readGpuTimings(uint32_t slot) {
    const uint32_t n = gpuMarkCount_[slot];
    if (!gpuTimingSupported_ || !gpuMarksPending_[slot]) {
        // Not profiling: say nothing rather than repeat a frame from whenever
        // profiling last stopped.
        gpuTimings_.clear();
        return;
    }
    if (n < 2) return;

    // A value and an availability word per query. A mark reserved for a
    // secondary that was never recorded this frame - its pass was skipped -
    // stays unavailable, and is passed over rather than failing the read.
    uint64_t stamps[kMaxGpuMarks * 2]{};
    // No WAIT bit: this slot's fence has already been waited on by the caller,
    // so the results are there. Asking the driver to wait here would put a
    // second block in the frame for something already finished. NOT_READY
    // only means one of the queries above was never written.
    const VkResult r = vkGetQueryPoolResults(
        device, gpuQueryPools_[slot], 0, n, sizeof(stamps), stamps,
        sizeof(uint64_t) * 2, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    if (r != VK_SUCCESS && r != VK_NOT_READY) return;

    // Marks are reserved in recording order, which is not the order they run:
    // the scene pass's marks are reserved as one block, but with the traced
    // lighting its opaque half runs before the trace and its blended half
    // after it, and the trace's own marks are reserved after the block. Read
    // in index order, the first mark after the trace took everything before
    // it - the G-buffer, the trace, the apply pass - and the marks that ran
    // earlier but sit later in the pool were dropped as "out of order". So
    // each pass is measured from the mark that ran just before it, by time.
    // A stable sort keeps marks with equal stamps (all of one render pass, on
    // a driver that resolves them at the pass's end) in recording order.
    struct Stamp { uint64_t value; const char* label; };
    Stamp ordered[kMaxGpuMarks];
    uint32_t count = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const bool available = stamps[i * 2 + 1] != 0;
        if (!available || gpuMarkLabels_[slot][i] == nullptr) continue;
        ordered[count++] = {stamps[i * 2], gpuMarkLabels_[slot][i]};
    }
    std::stable_sort(ordered, ordered + count,
                     [](const Stamp& a, const Stamp& b) { return a.value < b.value; });

    gpuTimings_.clear();
    if (count < 2) return;
    const uint64_t first = ordered[0].value;
    for (uint32_t i = 1; i < count; ++i) {
        const double ms = static_cast<double>(ordered[i].value - ordered[i - 1].value) *
                          static_cast<double>(timestampPeriodNs_) / 1.0e6;
        // A stamp from a wrapped counter or another frame: drop the whole
        // frame's reading rather than report a pass that took four seconds.
        if (ms > 1000.0) { gpuTimings_.clear(); return; }
        gpuTimings_.emplace_back(ordered[i].label, ms);
    }
    const uint64_t last = ordered[count - 1].value;
    if (last > first) {
        const double frameMs = static_cast<double>(last - first) *
                               static_cast<double>(timestampPeriodNs_) / 1.0e6;
        if (frameMs < 1000.0) core::FrameProfiler::get().addGpuFrame(gpuTimings_, frameMs);
    }
}

bool VkContext::createSyncObjects() {
    VkSemaphoreCreateInfo semInfo{};
    semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT; // Start signaled so first frame doesn't block

    // The timeline starts at 0 and every slot's timelineValue starts at 0, so
    // the first wait on each slot is already satisfied -- the same starting
    // state VK_FENCE_CREATE_SIGNALED_BIT gives the fences below.
    if (timelineSemaphoreSupported_) {
        VkSemaphoreTypeCreateInfo typeInfo{};
        typeInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        typeInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        typeInfo.initialValue = 0;
        VkSemaphoreCreateInfo timelineInfo{};
        timelineInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        timelineInfo.pNext = &typeInfo;
        if (vkCreateSemaphore(device, &timelineInfo, nullptr, &frameTimeline_) != VK_SUCCESS) {
            LOG_WARNING("Could not create the frame timeline semaphore; using fences");
            frameTimeline_ = VK_NULL_HANDLE;
        } else {
            frameTimelineValue_ = 0;
            for (auto& f : frames) f.timelineValue = 0;
        }
    }

    for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
        if (vkCreateFence(device, &fenceInfo, nullptr, &frames[i].inFlightFence) != VK_SUCCESS) {
            LOG_ERROR("Failed to create sync objects for frame ", i);
            return false;
        }
        // The handle, because validation reports a fence by handle and there is
        // no way to tell a frame fence from the upload fence in that message.
        // Two rounds of this went on a fence nobody could identify.
        LOG_WARNING("frame fence ", i, " = 0x", std::hex,
                    reinterpret_cast<uint64_t>(frames[i].inFlightFence), std::dec);
    }

    // Per-swapchain-image semaphores: avoids reuse while the presentation engine
    // still holds a reference.  After acquiring image N we swap the acquire semaphore
    // into imageAcquiredSemaphores_[N], recycling the old one for the next acquire.
    const uint32_t imgCount = static_cast<uint32_t>(swapchainImages.size());
    imageAcquiredSemaphores_.resize(imgCount);
    renderFinishedSemaphores_.resize(imgCount);
    for (uint32_t i = 0; i < imgCount; i++) {
        if (vkCreateSemaphore(device, &semInfo, nullptr, &imageAcquiredSemaphores_[i]) != VK_SUCCESS ||
            vkCreateSemaphore(device, &semInfo, nullptr, &renderFinishedSemaphores_[i]) != VK_SUCCESS) {
            LOG_ERROR("Failed to create per-image semaphores for image ", i);
            return false;
        }
    }
    // One extra acquire semaphore - we need it for the next vkAcquireNextImageKHR
    // before we know which image we'll get.
    if (vkCreateSemaphore(device, &semInfo, nullptr, &nextAcquireSemaphore_) != VK_SUCCESS) {
        LOG_ERROR("Failed to create next-acquire semaphore");
        return false;
    }

    return true;
}

bool VkContext::createDepthBuffer() {
    VkImageCreateInfo imgInfo{};
    imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = depthFormat;
    imgInfo.extent = {.width = swapchainExtent.width, .height = swapchainExtent.height, .depth = 1};
    imgInfo.mipLevels = 1;
    imgInfo.arrayLayers = 1;
    imgInfo.samples = msaaSamples_;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                  | VK_IMAGE_USAGE_SAMPLED_BIT;  // HiZ pyramid reads depth as texture

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_GPU_ONLY;

    if (vmaCreateImage(allocator, &imgInfo, &allocInfo, &depthImage, &depthAllocation, nullptr) != VK_SUCCESS) {
        LOG_ERROR("Failed to create depth image");
        return false;
    }
    setObjectName(device, VK_OBJECT_TYPE_IMAGE, reinterpret_cast<uint64_t>(depthImage), "scene depth");

    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = depthImage;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = depthFormat;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.layerCount = 1;

    if (vkCreateImageView(device, &viewInfo, nullptr, &depthImageView) != VK_SUCCESS) {
        LOG_ERROR("Failed to create depth image view");
        return false;
    }

    return true;
}

void VkContext::destroyDepthBuffer() {
    if (depthImageView) { vkDestroyImageView(device, depthImageView, nullptr); depthImageView = VK_NULL_HANDLE; }
    if (depthImage) { vmaDestroyImage(allocator, depthImage, depthAllocation); depthImage = VK_NULL_HANDLE; depthAllocation = VK_NULL_HANDLE; }
}

bool VkContext::createMsaaColorImage() {
    if (msaaSamples_ == VK_SAMPLE_COUNT_1_BIT) return true; // No MSAA image needed

    // Check if lazily allocated memory is available - only use TRANSIENT when it is.
    // AMD GPUs (especially RDNA4) don't expose lazily allocated memory; using TRANSIENT
    // without it can cause the driver to optimize for tile-only storage, leading to
    // crashes during MSAA resolve when the backing memory was never populated.
    bool hasLazyMemory = false;
    VkPhysicalDeviceMemoryProperties memProps;
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memProps);
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) {
            hasLazyMemory = true;
            break;
        }
    }

    VkImageCreateInfo imgInfo{};
    imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = swapchainFormat;
    imgInfo.extent = {.width = swapchainExtent.width, .height = swapchainExtent.height, .depth = 1};
    imgInfo.mipLevels = 1;
    imgInfo.arrayLayers = 1;
    imgInfo.samples = msaaSamples_;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_GPU_ONLY;

    if (hasLazyMemory) {
        imgInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
        allocInfo.preferredFlags = VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT;
    } else {
        imgInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    }

    if (vmaCreateImage(allocator, &imgInfo, &allocInfo, &msaaColorImage_, &msaaColorAllocation_, nullptr) != VK_SUCCESS) {
        // Retry without TRANSIENT (some drivers reject it at high sample counts)
        imgInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        allocInfo.preferredFlags = 0;
        if (vmaCreateImage(allocator, &imgInfo, &allocInfo, &msaaColorImage_, &msaaColorAllocation_, nullptr) != VK_SUCCESS) {
            LOG_ERROR("Failed to create MSAA color image");
            return false;
        }
    }

    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = msaaColorImage_;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = swapchainFormat;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.layerCount = 1;

    if (vkCreateImageView(device, &viewInfo, nullptr, &msaaColorView_) != VK_SUCCESS) {
        LOG_ERROR("Failed to create MSAA color image view");
        return false;
    }

    return true;
}

void VkContext::destroyMsaaColorImage() {
    if (msaaColorView_) { vkDestroyImageView(device, msaaColorView_, nullptr); msaaColorView_ = VK_NULL_HANDLE; }
    if (msaaColorImage_) { vmaDestroyImage(allocator, msaaColorImage_, msaaColorAllocation_); msaaColorImage_ = VK_NULL_HANDLE; msaaColorAllocation_ = VK_NULL_HANDLE; }
}

bool VkContext::createDepthResolveImage() {
    if (msaaSamples_ == VK_SAMPLE_COUNT_1_BIT || !depthResolveSupported_) return true;

    VkImageCreateInfo imgInfo{};
    imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = depthFormat;
    imgInfo.extent = {.width = swapchainExtent.width, .height = swapchainExtent.height, .depth = 1};
    imgInfo.mipLevels = 1;
    imgInfo.arrayLayers = 1;
    imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                  | VK_IMAGE_USAGE_SAMPLED_BIT;  // HiZ pyramid reads depth as texture

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_GPU_ONLY;

    if (vmaCreateImage(allocator, &imgInfo, &allocInfo, &depthResolveImage, &depthResolveAllocation, nullptr) != VK_SUCCESS) {
        LOG_ERROR("Failed to create depth resolve image");
        return false;
    }
    setObjectName(device, VK_OBJECT_TYPE_IMAGE, reinterpret_cast<uint64_t>(depthResolveImage), "scene depth resolve");

    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = depthResolveImage;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = depthFormat;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.layerCount = 1;
    if (vkCreateImageView(device, &viewInfo, nullptr, &depthResolveImageView) != VK_SUCCESS) {
        LOG_ERROR("Failed to create depth resolve image view");
        return false;
    }

    return true;
}

void VkContext::destroyDepthResolveImage() {
    if (depthResolveImageView) {
        vkDestroyImageView(device, depthResolveImageView, nullptr);
        depthResolveImageView = VK_NULL_HANDLE;
    }
    if (depthResolveImage) {
        vmaDestroyImage(allocator, depthResolveImage, depthResolveAllocation);
        depthResolveImage = VK_NULL_HANDLE;
        depthResolveAllocation = VK_NULL_HANDLE;
    }
}

VkSampleCountFlagBits VkContext::getMaxUsableSampleCount() const {
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(physicalDevice, &props);
    VkSampleCountFlags counts = props.limits.framebufferColorSampleCounts
                               & props.limits.framebufferDepthSampleCounts;
    if (counts & VK_SAMPLE_COUNT_8_BIT) return VK_SAMPLE_COUNT_8_BIT;
    if (counts & VK_SAMPLE_COUNT_4_BIT) return VK_SAMPLE_COUNT_4_BIT;
    if (counts & VK_SAMPLE_COUNT_2_BIT) return VK_SAMPLE_COUNT_2_BIT;
    return VK_SAMPLE_COUNT_1_BIT;
}

void VkContext::setMsaaSamples(VkSampleCountFlagBits samples) {
    // Clamp to max supported
    VkSampleCountFlagBits maxSamples = getMaxUsableSampleCount();
    if (samples > maxSamples) samples = maxSamples;
    msaaSamples_ = samples;
    swapchainDirty = true;
}

// The multisampled scene pass: the MSAA colour and depth, the single-sampled
// resolve target, and with depth resolve the resolved depth. loadScene makes
// the compatible pass that carries on drawing into the same framebuffer after
// the pass was closed (the ray traced lighting's, between its opaque and its
// blended halves), loading what the first one stored. keepColour stores the
// multisampled colour for a pass to load after it: the scene is closed once
// more under the water, for the copy the water reads (Renderer::cutSceneForWater).
// The external dependency into the scene pass, shared by every pass that has
// to stay compatible with it (upstream b8b6242d, 9c399b97). The scene's
// framebuffers share their depth, MSAA colour and depth-resolve images across
// frames: UNDEFINED discards the contents but does not order the new layout
// transition after the previous frame's writes, and depth stores can run in
// LATE_FRAGMENT_TESTS. The old zero source access mask left reuse and the
// depth resolve at vkCmdEndRenderPass with write-after-write hazards.
VkSubpassDependency VkContext::sceneEntryDependency() {
    VkSubpassDependency dependency{};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0;
    dependency.srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    dependency.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                              VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                              VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    return dependency;
}

bool VkContext::createMsaaScenePass(VkRenderPass& out, bool loadScene, bool keepColour) {
    const bool useDepthResolve = (depthResolveImageView != VK_NULL_HANDLE);
    // MSAA render pass: 3 or 4 attachments
    VkAttachmentDescription attachments[4] = {};

    // Attachment 0: MSAA color target
    attachments[0].format = swapchainFormat;
    attachments[0].samples = msaaSamples_;
    attachments[0].loadOp = loadScene ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachments[0].storeOp = keepColour ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[0].initialLayout = loadScene ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
    attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    // Attachment 1: Depth (multisampled)
    attachments[1].format = depthFormat;
    attachments[1].samples = msaaSamples_;
    attachments[1].loadOp = loadScene ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachments[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[1].initialLayout = loadScene ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
    attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    // Attachment 2: Resolve target (swapchain image)
    attachments[2].format = swapchainFormat;
    attachments[2].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[2].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[2].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[2].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[2].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[2].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachments[2].finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    if (useDepthResolve) {
        attachments[3].format = depthFormat;
        attachments[3].samples = VK_SAMPLE_COUNT_1_BIT;
        attachments[3].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachments[3].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachments[3].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachments[3].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachments[3].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        attachments[3].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    }

    if (useDepthResolve) {
        VkAttachmentDescription2 attachments2[4]{};
        for (int i = 0; i < 4; ++i) {
            attachments2[i].sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2;
            attachments2[i].format = attachments[i].format;
            attachments2[i].samples = attachments[i].samples;
            attachments2[i].loadOp = attachments[i].loadOp;
            attachments2[i].storeOp = attachments[i].storeOp;
            attachments2[i].stencilLoadOp = attachments[i].stencilLoadOp;
            attachments2[i].stencilStoreOp = attachments[i].stencilStoreOp;
            attachments2[i].initialLayout = attachments[i].initialLayout;
            attachments2[i].finalLayout = attachments[i].finalLayout;
        }

        VkAttachmentReference2 colorRef2{};
        colorRef2.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
        colorRef2.attachment = 0;
        colorRef2.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        VkAttachmentReference2 depthRef2{};
        depthRef2.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
        depthRef2.attachment = 1;
        depthRef2.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        VkAttachmentReference2 resolveRef2{};
        resolveRef2.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
        resolveRef2.attachment = 2;
        resolveRef2.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        VkAttachmentReference2 depthResolveRef2{};
        depthResolveRef2.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
        depthResolveRef2.attachment = 3;
        depthResolveRef2.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkSubpassDescriptionDepthStencilResolve dsResolve{};
        dsResolve.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE;
        dsResolve.depthResolveMode = depthResolveMode_;
        dsResolve.stencilResolveMode = VK_RESOLVE_MODE_NONE;
        dsResolve.pDepthStencilResolveAttachment = &depthResolveRef2;

        VkSubpassDescription2 subpass2{};
        subpass2.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2;
        subpass2.pNext = &dsResolve;
        subpass2.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass2.colorAttachmentCount = 1;
        subpass2.pColorAttachments = &colorRef2;
        subpass2.pDepthStencilAttachment = &depthRef2;
        subpass2.pResolveAttachments = &resolveRef2;

        VkSubpassDependency2 dep2{};
        dep2.sType = VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2;
        const VkSubpassDependency entry = sceneEntryDependency();
        dep2.srcSubpass = entry.srcSubpass;
        dep2.dstSubpass = entry.dstSubpass;
        dep2.srcStageMask = entry.srcStageMask;
        dep2.dstStageMask = entry.dstStageMask;
        dep2.srcAccessMask = entry.srcAccessMask;
        dep2.dstAccessMask = entry.dstAccessMask;

        VkRenderPassCreateInfo2 rpInfo2{};
        rpInfo2.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2;
        rpInfo2.attachmentCount = 4;
        rpInfo2.pAttachments = attachments2;
        rpInfo2.subpassCount = 1;
        rpInfo2.pSubpasses = &subpass2;
        rpInfo2.dependencyCount = 1;
        rpInfo2.pDependencies = &dep2;

        if (vkCreateRenderPass2(device, &rpInfo2, nullptr, &out) != VK_SUCCESS) {
            LOG_ERROR("Failed to create the MSAA scene pass (depth resolve)");
            return false;
        }
    } else {
        VkAttachmentReference colorRef{};
        colorRef.attachment = 0;
        colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentReference depthRef{};
        depthRef.attachment = 1;
        depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkAttachmentReference resolveRef{};
        resolveRef.attachment = 2;
        resolveRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &colorRef;
        subpass.pDepthStencilAttachment = &depthRef;
        subpass.pResolveAttachments = &resolveRef;

        const VkSubpassDependency dependency = sceneEntryDependency();

        VkRenderPassCreateInfo rpInfo{};
        rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rpInfo.attachmentCount = 3;
        rpInfo.pAttachments = attachments;
        rpInfo.subpassCount = 1;
        rpInfo.pSubpasses = &subpass;
        rpInfo.dependencyCount = 1;
        rpInfo.pDependencies = &dependency;

        if (vkCreateRenderPass(device, &rpInfo, nullptr, &out) != VK_SUCCESS) {
            LOG_ERROR("Failed to create the MSAA scene pass");
            return false;
        }
    }

    return true;
}

bool VkContext::createSwapchainRenderTargets(const char* verb) {
    if (!createDepthBuffer()) return false;

    // Create MSAA color image if needed
    if (!createMsaaColorImage()) return false;
    // Create single-sample depth resolve image for MSAA path (if supported)
    if (!createDepthResolveImage()) return false;

    bool useMsaa = (msaaSamples_ > VK_SAMPLE_COUNT_1_BIT);

    if (useMsaa) {
        const bool useDepthResolve = (depthResolveImageView != VK_NULL_HANDLE);
        if (!createMsaaScenePass(imguiRenderPass, false)) {
            LOG_ERROR("Failed to ", verb, " MSAA render pass");
            return false;
        }
        destroySceneCutPasses();
        if (!createMsaaScenePass(sceneCutOpenRenderPass_, false, true) ||
            !createMsaaScenePass(sceneCutResumeRenderPass_, true, true) ||
            !createMsaaScenePass(sceneCutCloseRenderPass_, true)) {
            LOG_ERROR("Failed to ", verb, " the passes the scene closes in under the water");
            return false;
        }

        // Framebuffers: [msaaColorView, depthView, swapchainView, depthResolveView?]
        swapchainFramebuffers.resize(swapchainImageViews.size());
        for (size_t i = 0; i < swapchainImageViews.size(); i++) {
            VkImageView fbAttachments[4] = {msaaColorView_, depthImageView, swapchainImageViews[i], depthResolveImageView};

            VkFramebufferCreateInfo fbInfo{};
            fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
            fbInfo.renderPass = imguiRenderPass;
            fbInfo.attachmentCount = useDepthResolve ? 4 : 3;
            fbInfo.pAttachments = fbAttachments;
            fbInfo.width = swapchainExtent.width;
            fbInfo.height = swapchainExtent.height;
            fbInfo.layers = 1;

            if (vkCreateFramebuffer(device, &fbInfo, nullptr, &swapchainFramebuffers[i]) != VK_SUCCESS) {
                LOG_ERROR("Failed to ", verb, " MSAA swapchain framebuffer ", i);
                return false;
            }
        }
    } else {
        // Non-MSAA render pass: 2 attachments (color + depth) - original path
        VkAttachmentDescription attachments[2] = {};

        // Color attachment (swapchain image)
        attachments[0].format = swapchainFormat;
        attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
        attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachments[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        attachments[0].finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

        // Depth attachment
        attachments[1].format = depthFormat;
        attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
        attachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        attachments[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachments[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkAttachmentReference colorRef{};
        colorRef.attachment = 0;
        colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentReference depthRef{};
        depthRef.attachment = 1;
        depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &colorRef;
        subpass.pDepthStencilAttachment = &depthRef;

        const VkSubpassDependency dependency = sceneEntryDependency();

        VkRenderPassCreateInfo rpInfo{};
        rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rpInfo.attachmentCount = 2;
        rpInfo.pAttachments = attachments;
        rpInfo.subpassCount = 1;
        rpInfo.pSubpasses = &subpass;
        rpInfo.dependencyCount = 1;
        rpInfo.pDependencies = &dependency;

        if (vkCreateRenderPass(device, &rpInfo, nullptr, &imguiRenderPass) != VK_SUCCESS) {
            LOG_ERROR("Failed to ", verb, " render pass");
            return false;
        }

        // Framebuffers: [swapchainView, depthView]
        swapchainFramebuffers.resize(swapchainImageViews.size());
        for (size_t i = 0; i < swapchainImageViews.size(); i++) {
            VkImageView fbAttachments[2] = {swapchainImageViews[i], depthImageView};

            VkFramebufferCreateInfo fbInfo{};
            fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
            fbInfo.renderPass = imguiRenderPass;
            fbInfo.attachmentCount = 2;
            fbInfo.pAttachments = fbAttachments;
            fbInfo.width = swapchainExtent.width;
            fbInfo.height = swapchainExtent.height;
            fbInfo.layers = 1;

            if (vkCreateFramebuffer(device, &fbInfo, nullptr, &swapchainFramebuffers[i]) != VK_SUCCESS) {
                LOG_ERROR("Failed to ", verb, " swapchain framebuffer ", i);
                return false;
            }
        }
    }

    return true;
}

bool VkContext::createImGuiResources() {
    if (!createSwapchainRenderTargets("create")) return false;

    // Create descriptor pool for ImGui.
    // Budget: ~10 internal ImGui sets + up to 2000 UI icon textures (spells,
    // items, talents, buffs, etc.) that are uploaded and cached for the session.
    static constexpr uint32_t IMGUI_POOL_SIZE = 2048;
    VkDescriptorPoolSize poolSizes[] = {
        {.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = IMGUI_POOL_SIZE},
    };

    VkDescriptorPoolCreateInfo dpInfo{};
    dpInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dpInfo.maxSets = IMGUI_POOL_SIZE;
    dpInfo.poolSizeCount = 1;
    dpInfo.pPoolSizes = poolSizes;

    if (vkCreateDescriptorPool(device, &dpInfo, nullptr, &imguiDescriptorPool) != VK_SUCCESS) {
        LOG_ERROR("Failed to create ImGui descriptor pool");
        return false;
    }

    // One creation site for the overlay pass, shared by both MSAA and non-MSAA
    // configurations. Recreated from recreateSwapchain the same way.
    if (!createOverlayRenderPass()) return false;
    if (!createSceneContinueRenderPass()) return false;
    createDeferredScenePasses();

    return true;
}


// The UI draws in its own pass, after the scene has resolved and after water
// refraction has copied the scene. Keeping it separate means the UI is never
// part of the refraction capture, and deliberately single-sampled: ImGui draws
// axis-aligned rectangles and pre-antialiased glyphs, which MSAA does almost
// nothing for, so multisampling it only costs fill rate. Colour only, loading
// what is already on the swapchain - no depth, no resolve.
bool VkContext::createOverlayRenderPass() {
    destroyOverlayRenderPass();

    VkAttachmentDescription color{};
    color.format = swapchainFormat;
    color.samples = VK_SAMPLE_COUNT_1_BIT;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color.initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentReference colorRef{};
    colorRef.attachment = 0;
    colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;

    // Wait for the scene resolve and for the refraction copy that reads it.
    VkSubpassDependency dependency{};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0;
    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;

    VkRenderPassCreateInfo rpInfo{};
    rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpInfo.attachmentCount = 1;
    rpInfo.pAttachments = &color;
    rpInfo.subpassCount = 1;
    rpInfo.pSubpasses = &subpass;
    rpInfo.dependencyCount = 1;
    rpInfo.pDependencies = &dependency;

    if (vkCreateRenderPass(device, &rpInfo, nullptr, &overlayRenderPass) != VK_SUCCESS) {
        LOG_ERROR("Failed to create overlay (UI) render pass");
        overlayRenderPass = VK_NULL_HANDLE;
        return false;
    }

    // Same attachments, so ImGui's pipelines work in either, but clearing rather
    // than loading. The loading screen draws ImGui with nothing underneath it,
    // and it used to do that inside the scene pass - which stopped being valid
    // once ImGui's pipelines were built single-sampled for the overlay pass.
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateRenderPass(device, &rpInfo, nullptr, &overlayClearRenderPass) != VK_SUCCESS) {
        LOG_ERROR("Failed to create clearing overlay render pass");
        overlayClearRenderPass = VK_NULL_HANDLE;
    }

    overlayFramebuffers.resize(swapchainImageViews.size());
    for (size_t i = 0; i < swapchainImageViews.size(); i++) {
        VkFramebufferCreateInfo fbInfo{};
        fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbInfo.renderPass = overlayRenderPass;
        fbInfo.attachmentCount = 1;
        fbInfo.pAttachments = &swapchainImageViews[i];
        fbInfo.width = swapchainExtent.width;
        fbInfo.height = swapchainExtent.height;
        fbInfo.layers = 1;
        if (vkCreateFramebuffer(device, &fbInfo, nullptr, &overlayFramebuffers[i]) != VK_SUCCESS) {
            LOG_ERROR("Failed to create overlay framebuffer ", i);
            destroyOverlayRenderPass();
            return false;
        }
    }
    if (frameGeneration_.live() && !createFrameGenerationTargets()) {
        destroyOverlayRenderPass();
        return false;
    }
    return true;
}

// Continuation of the scene pass: same attachments as the scene pass (so the
// pipelines built for it work unchanged) but loading what is already drawn
// instead of clearing. Water renders here, after the scene has been copied for
// refraction, which is what keeps the water out of its own refraction source.
// Only built without MSAA - a multisampled continuation would have to resolve a
// second time and could not preserve the first resolve.
bool VkContext::createSceneContinueRenderPass() {
    if (msaaSamples_ > VK_SAMPLE_COUNT_1_BIT) {
        sceneContinueRenderPass = VK_NULL_HANDLE;
        return true;
    }

    VkAttachmentDescription attachments[2]{};
    attachments[0].format = swapchainFormat;
    attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[0].initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    attachments[0].finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    attachments[1].format = depthFormat;
    attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachments[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    VkAttachmentReference colorRef{};
    colorRef.attachment = 0;
    colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkAttachmentReference depthRef{};
    depthRef.attachment = 1;
    depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;
    subpass.pDepthStencilAttachment = &depthRef;

    // Must match the scene pass's dependency exactly. This pass is begun against
    // the scene's own framebuffer, and render pass compatibility is checked
    // against how that framebuffer was created - a dependency that differs makes
    // the begin invalid, which is undefined behaviour and rendered the frame into
    // a corner of the screen on the FXAA path.
    const VkSubpassDependency dependency = sceneEntryDependency();

    VkRenderPassCreateInfo rpInfo{};
    rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpInfo.attachmentCount = 2;
    rpInfo.pAttachments = attachments;
    rpInfo.subpassCount = 1;
    rpInfo.pSubpasses = &subpass;
    rpInfo.dependencyCount = 1;
    rpInfo.pDependencies = &dependency;

    if (vkCreateRenderPass(device, &rpInfo, nullptr, &sceneContinueRenderPass) != VK_SUCCESS) {
        LOG_WARNING("Failed to create scene continuation pass - water stays in the scene pass");
        sceneContinueRenderPass = VK_NULL_HANDLE;
    }
    return true;
}

// The ray traced lighting's scene passes (docs/deferred_rt_design.md). The
// opaque surfaces draw into the G-buffer pass: the scene's colour and depth
// and the two G-buffer targets, all at the scene's sample count, colour and
// depth stored for what follows - there is no resolve here. The blended ones
// then draw in a pass compatible with the scene pass that loads them: the
// continuation pass without MSAA, its multisampled twin with it, which
// resolves as the scene pass does.
//
// Left null where the device cannot render the G-buffer at this sample count
// or blend the way the apply pass does; the ray traced lighting is then
// unavailable.
void VkContext::createDeferredScenePasses() {
    gbufferRenderPass_ = VK_NULL_HANDLE;
    sceneResumeMsaaRenderPass_ = VK_NULL_HANDLE;
    // The blending, the per-sample shading under MSAA and the G-buffer format
    // at this sample count, among the rest (rt_capability::evaluate). The
    // renderer says why, once; the lighting is held off there too.
    if (!rtCapability().available) return;

    const bool msaa = msaaSamples_ > VK_SAMPLE_COUNT_1_BIT;
    VkAttachmentDescription a[4]{};
    a[0].format = swapchainFormat;
    a[0].samples = msaaSamples_;
    a[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    a[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    // As the scene pass leaves it, which is how the passes after it take it.
    a[0].finalLayout = msaa ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    a[1] = a[0];
    a[1].format = depthFormat;
    a[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    for (int i = 2; i < 4; ++i) {
        a[i] = a[0];
        a[i].format = kGbufferFormat;
        a[i].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    const VkAttachmentReference colours[3] = {
        {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        {2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        {3, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
    };
    const VkAttachmentReference depth{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 3;
    subpass.pColorAttachments = colours;
    subpass.pDepthStencilAttachment = &depth;
    VkSubpassDependency deps[2]{};
    // Last frame's trace and apply pass read these images.
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    // The trace and the apply pass read the G-buffer and the depth after it.
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo rp{};
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp.attachmentCount = 4;
    rp.pAttachments = a;
    rp.subpassCount = 1;
    rp.pSubpasses = &subpass;
    rp.dependencyCount = 2;
    rp.pDependencies = deps;
    if (vkCreateRenderPass(device, &rp, nullptr, &gbufferRenderPass_) != VK_SUCCESS) {
        LOG_WARNING("Ray traced lighting: failed to create the G-buffer pass");
        gbufferRenderPass_ = VK_NULL_HANDLE;
        return;
    }
    if (msaa && !createMsaaScenePass(sceneResumeMsaaRenderPass_, true)) {
        vkDestroyRenderPass(device, gbufferRenderPass_, nullptr);
        gbufferRenderPass_ = VK_NULL_HANDLE;
        sceneResumeMsaaRenderPass_ = VK_NULL_HANDLE;
    }
}

void VkContext::destroySceneCutPasses() {
    for (VkRenderPass* pass : {&sceneCutOpenRenderPass_, &sceneCutResumeRenderPass_, &sceneCutCloseRenderPass_}) {
        if (*pass) vkDestroyRenderPass(device, *pass, nullptr);
        *pass = VK_NULL_HANDLE;
    }
}

void VkContext::destroyOverlayRenderPass() {
    destroyFrameGenerationTargets();
    for (VkFramebuffer fb : overlayFramebuffers) {
        if (fb) vkDestroyFramebuffer(device, fb, nullptr);
    }
    overlayFramebuffers.clear();
    if (overlayRenderPass) {
        vkDestroyRenderPass(device, overlayRenderPass, nullptr);
        overlayRenderPass = VK_NULL_HANDLE;
    }
    if (overlayClearRenderPass) {
        vkDestroyRenderPass(device, overlayClearRenderPass, nullptr);
        overlayClearRenderPass = VK_NULL_HANDLE;
    }
    if (sceneContinueRenderPass) {
        vkDestroyRenderPass(device, sceneContinueRenderPass, nullptr);
        sceneContinueRenderPass = VK_NULL_HANDLE;
    }
    if (gbufferRenderPass_) {
        vkDestroyRenderPass(device, gbufferRenderPass_, nullptr);
        gbufferRenderPass_ = VK_NULL_HANDLE;
    }
    if (sceneResumeMsaaRenderPass_) {
        vkDestroyRenderPass(device, sceneResumeMsaaRenderPass_, nullptr);
        sceneResumeMsaaRenderPass_ = VK_NULL_HANDLE;
    }
}

VkContext::SceneTargetBytes VkContext::sceneTargetBytes() const {
    SceneTargetBytes out;
    auto sizeOf = [this](VmaAllocation a) -> VkDeviceSize {
        if (!allocator || !a) return 0;
        VmaAllocationInfo info{};
        vmaGetAllocationInfo(allocator, a, &info);
        return info.size;
    };
    out.depth = sizeOf(depthAllocation);
    out.msaaColor = sizeOf(msaaColorAllocation_);
    out.depthResolve = sizeOf(depthResolveAllocation);
    return out;
}

void VkContext::destroyImGuiResources() {
    // Destroy uploaded UI textures
    for (auto& tex : uiTextures_) {
        if (tex.view) vkDestroyImageView(device, tex.view, nullptr);
        if (tex.image) vkDestroyImage(device, tex.image, nullptr);
        if (tex.memory) vkFreeMemory(device, tex.memory, nullptr);
    }
    uiTextures_.clear();
    uiTextureBytes_ = 0;
    uiTextureSampler_ = VK_NULL_HANDLE; // Owned by sampler cache
    for (auto& sampler : uiTileSamplers_) sampler = VK_NULL_HANDLE;

    // Said here rather than by whoever decided to destroy them, so that the
    // generation cannot disagree with what actually happened to the sets.
    ++uiTextureGeneration_;

    // This context's own UI texture pool, which the sets above were allocated
    // from. Freed with them rather than with ImGui's, which is the whole point
    // of it existing.
    destroy(device, uiTexturePool_);
    destroy(device, uiTextureLayout_);

    destroy(device, imguiDescriptorPool);
    destroyMsaaColorImage();
    destroyDepthResolveImage();
    destroyDepthBuffer();
    // Framebuffers are destroyed in destroySwapchain()
    destroyOverlayRenderPass();
    destroySceneCutPasses();
    if (imguiRenderPass) {
        if (beforePassesDestroyed_) beforePassesDestroyed_();
        vkDestroyRenderPass(device, imguiRenderPass, nullptr);
        imguiRenderPass = VK_NULL_HANDLE;
    }
}

static uint32_t findMemType(VkPhysicalDevice physDev, uint32_t typeFilter, VkMemoryPropertyFlags props) {
    VkPhysicalDeviceMemoryProperties memProps;
    vkGetPhysicalDeviceMemoryProperties(physDev, &memProps);
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((typeFilter & (1 << i)) && (memProps.memoryTypes[i].propertyFlags & props) == props)
            return i;
    }
    LOG_ERROR("VkContext: no suitable memory type found");
    return UINT32_MAX;
}

bool VkContext::ensureUiTextureDescriptorPool() {
    if (uiTexturePool_ != VK_NULL_HANDLE) return true;

    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount = 1;
    layoutInfo.pBindings = &binding;
    if (vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr,
                                    &uiTextureLayout_) != VK_SUCCESS) {
        LOG_ERROR("Could not create the UI texture descriptor layout");
        return false;
    }

    // Sized for the interface with FrameXML loaded, which asks for several
    // hundred distinct files; the old path shared ImGui's pool and inherited
    // whatever that was sized for.
    VkDescriptorPoolSize size{};
    size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    size.descriptorCount = 4096;
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = 4096;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &size;
    LOG_WARNING("UI textures allocate from this context's own descriptor pool, "
                "so they outlive an ImGui backend restart");
    if (vkCreateDescriptorPool(device, &poolInfo, nullptr, &uiTexturePool_) != VK_SUCCESS) {
        LOG_ERROR("Could not create the UI texture descriptor pool");
        vkDestroyDescriptorSetLayout(device, uiTextureLayout_, nullptr);
        uiTextureLayout_ = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

VkDescriptorSet VkContext::uploadImGuiTexture(const uint8_t* rgba, int width, int height, bool repeatU,
                                              bool repeatV) {
    if (!device || !physicalDevice || width <= 0 || height <= 0 || !rgba)
        return VK_NULL_HANDLE;

    VkDeviceSize imageSize = static_cast<VkDeviceSize>(width) * height * 4;

    // Create shared sampler on first call (via sampler cache)
    VkSampler& sampler =
        repeatU || repeatV ? uiTileSamplers_[(repeatU ? 1 : 0) + (repeatV ? 2 : 0) - 1] : uiTextureSampler_;
    if (!sampler) {
        VkSamplerCreateInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        si.magFilter = VK_FILTER_LINEAR;
        si.minFilter = VK_FILTER_LINEAR;
        si.addressModeU = repeatU ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.addressModeV = repeatV ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampler = getOrCreateSampler(si);
        if (!sampler) {
            LOG_ERROR("Failed to create UI texture sampler");
            return VK_NULL_HANDLE;
        }
    }

    // Staging buffer
    VkBuffer stagingBuffer;
    VkDeviceMemory stagingMemory;
    {
        VkBufferCreateInfo bufInfo{};
        bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufInfo.size = imageSize;
        bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(device, &bufInfo, nullptr, &stagingBuffer) != VK_SUCCESS)
            return VK_NULL_HANDLE;

        VkMemoryRequirements memReqs;
        vkGetBufferMemoryRequirements(device, stagingBuffer, &memReqs);

        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = memReqs.size;
        allocInfo.memoryTypeIndex = findMemType(physicalDevice, memReqs.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (vkAllocateMemory(device, &allocInfo, nullptr, &stagingMemory) != VK_SUCCESS) {
            vkDestroyBuffer(device, stagingBuffer, nullptr);
            return VK_NULL_HANDLE;
        }
        vkBindBufferMemory(device, stagingBuffer, stagingMemory, 0);

        void* mapped;
        vkMapMemory(device, stagingMemory, 0, imageSize, 0, &mapped);
        memcpy(mapped, rgba, imageSize);
        vkUnmapMemory(device, stagingMemory);
    }

    // Create image
    VkImage image;
    VkDeviceMemory imageMemory;
    VkDeviceSize imageMemoryBytes = 0;
    {
        VkImageCreateInfo imgInfo{};
        imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imgInfo.imageType = VK_IMAGE_TYPE_2D;
        imgInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
        imgInfo.extent = {.width = static_cast<uint32_t>(width), .height = static_cast<uint32_t>(height), .depth = 1};
        imgInfo.mipLevels = 1;
        imgInfo.arrayLayers = 1;
        imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imgInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(device, &imgInfo, nullptr, &image) != VK_SUCCESS) {
            vkDestroyBuffer(device, stagingBuffer, nullptr);
            vkFreeMemory(device, stagingMemory, nullptr);
            return VK_NULL_HANDLE;
        }

        VkMemoryRequirements memReqs;
        vkGetImageMemoryRequirements(device, image, &memReqs);

        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.allocationSize = memReqs.size;
        allocInfo.memoryTypeIndex = findMemType(physicalDevice, memReqs.memoryTypeBits,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (vkAllocateMemory(device, &allocInfo, nullptr, &imageMemory) != VK_SUCCESS) {
            vkDestroyImage(device, image, nullptr);
            vkDestroyBuffer(device, stagingBuffer, nullptr);
            vkFreeMemory(device, stagingMemory, nullptr);
            return VK_NULL_HANDLE;
        }
        imageMemoryBytes = memReqs.size;
        vkBindImageMemory(device, image, imageMemory, 0);
    }

    // Upload via immediate submit
    immediateSubmit([&](VkCommandBuffer cmd) {
        VkImageMemoryBarrier2 barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        barrier.srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        VkDependencyInfo barrierDep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        barrierDep.dependencyFlags = 0;
        barrierDep.imageMemoryBarrierCount = 1;
        barrierDep.pImageMemoryBarriers = &barrier;
        cmdPipelineBarrier2(cmd, barrierDep);

        VkBufferImageCopy region{};
        region.imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1};
        region.imageExtent = {.width = static_cast<uint32_t>(width), .height = static_cast<uint32_t>(height), .depth = 1};
        vkCmdCopyBufferToImage(cmd, stagingBuffer, image,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        barrier.srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        VkDependencyInfo toReadDep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        toReadDep.imageMemoryBarrierCount = 1;
        toReadDep.pImageMemoryBarriers = &barrier;
        cmdPipelineBarrier2(cmd, toReadDep);
    });

    // Freed now only if the copy has already run. Inside a batch immediateSubmit
    // records and returns without submitting, so destroying the staging here
    // pulls the source out from under a copy that has not happened - the image
    // then contains whatever was left behind, which draws as nothing at all.
    if (isInUploadBatch()) {
        deferRawStagingCleanup(stagingBuffer, stagingMemory);
    } else {
        vkDestroyBuffer(device, stagingBuffer, nullptr);
        vkFreeMemory(device, stagingMemory, nullptr);
    }

    // Create image view
    VkImageView imageView;
    {
        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = image;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
        viewInfo.subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1};
        if (vkCreateImageView(device, &viewInfo, nullptr, &imageView) != VK_SUCCESS) {
            vkDestroyImage(device, image, nullptr);
            vkFreeMemory(device, imageMemory, nullptr);
            return VK_NULL_HANDLE;
        }
    }

    // From this context's own pool rather than ImGui's, so the set survives a
    // backend restart. ImGui only ever binds what ImTextureID points at, and a
    // set built to the same layout binds identically.
    VkDescriptorSet ds = VK_NULL_HANDLE;
    if (ensureUiTextureDescriptorPool()) {
        VkDescriptorSetAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        alloc.descriptorPool = uiTexturePool_;
        alloc.descriptorSetCount = 1;
        alloc.pSetLayouts = &uiTextureLayout_;
        if (vkAllocateDescriptorSets(device, &alloc, &ds) != VK_SUCCESS) {
            ds = VK_NULL_HANDLE;
        } else {
            VkDescriptorImageInfo info{};
            info.sampler = sampler;
            info.imageView = imageView;
            info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            VkWriteDescriptorSet write{};
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = ds;
            write.dstBinding = 0;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            write.pImageInfo = &info;
            vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
        }
    }

    if (!ds) {
        LOG_ERROR("UI descriptor pool exhausted - cannot upload UI texture");
        vkDestroyImageView(device, imageView, nullptr);
        vkDestroyImage(device, image, nullptr);
        vkFreeMemory(device, imageMemory, nullptr);
        return VK_NULL_HANDLE;
    }

    // Track for cleanup
    uiTextures_.push_back({.image = image, .memory = imageMemory, .view = imageView, .bytes = imageMemoryBytes});
    uiTextureBytes_ += imageMemoryBytes;

    return ds;
}

void VkContext::releaseSurface() {
    if (device) {
        if (const VkResult idle = ::wowee::rendering::deviceWaitIdle(device); idle != VK_SUCCESS) {
            LOG_ERROR("Surface release: wait-idle failed (", static_cast<int>(idle), ")");
            noteDeviceLost("releaseSurface", idle);
        }
    }

    for (auto fb : swapchainFramebuffers) {
        if (fb) vkDestroyFramebuffer(device, fb, nullptr);
    }
    swapchainFramebuffers.clear();
    for (auto iv : swapchainImageViews) {
        if (iv) vkDestroyImageView(device, iv, nullptr);
    }
    swapchainImageViews.clear();
    swapchainImages.clear();
    if (swapchain) {
        vkDestroySwapchainKHR(device, swapchain, nullptr);
        swapchain = VK_NULL_HANDLE;
    }
    if (surface) {
        vkDestroySurfaceKHR(instance, surface, nullptr);
        surface = VK_NULL_HANDLE;
    }
    // A frame cut off by the window going - an image acquired and never
    // presented - leaves its acquire semaphore signalled, and handing that to
    // the first acquire on the new swapchain is undefined: drivers answer it
    // by losing the device. The wait above has emptied the queue, so the
    // fences and semaphores can all be remade in the state a first frame
    // expects.
    if (device && !deviceLost_) resetFrameSyncState();
    swapchainDirty = true;
    lifecycle_.surfaceReleased();
    LOG_WARNING("Vulkan surface and swapchain released (",
                lifecycle_.inBackground() ? "in the background" : "lost by the driver", ")");
}

bool VkContext::nativeWindowPresent() const {
    if (!sdlWindow_) return false;
#ifdef __ANDROID__
    // Set by SDL's onNativeSurfaceCreated and cleared by onNativeSurfaceDestroyed,
    // both on the Java UI thread. vkCreateAndroidSurfaceKHR with a null window
    // is undefined, so a restore waits for this rather than trying.
    return SDL_GetPointerProperty(SDL_GetWindowProperties(sdlWindow_),
                                  SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr) != nullptr;
#else
    return true;
#endif
}

bool VkContext::restoreSurface() {
    if (lifecycle_.surfaceLive()) {
        LOG_INFO("Resume with a surface that was never released; nothing to rebuild");
        return true;
    }
    if (!sdlWindow_ || !createSurface(sdlWindow_)) {
        lifecycle_.restoreFailed();
        if (lifecycle_.shouldLogFailedRestore()) {
            LOG_ERROR("Could not recreate the Vulkan surface (attempt ",
                      lifecycle_.failedRestores(), "); trying again next frame");
        }
        return false;
    }
    // The present queue was chosen against the first surface. A new one is
    // the same window on the same display and has always been supported in
    // practice, but a phone that says otherwise is worth knowing about.
    VkBool32 presentable = VK_FALSE;
    if (vkGetPhysicalDeviceSurfaceSupportKHR(physicalDevice, presentQueueFamily, surface,
                                             &presentable) != VK_SUCCESS || !presentable) {
        LOG_WARNING("Rebuilt surface reports no present support on queue family ",
                    presentQueueFamily);
    }
    lifecycle_.surfaceRestored();

    // Only the surface is rebuilt here. The swapchain is left to the renderer's
    // own dirty path, which rebuilds the water passes, the post-process chain
    // and the HiZ pyramid along with it - all of them holding views into the
    // swapchain. Building it here instead left those pointing at images that no
    // longer existed, and beginFrame read through one of them.
    swapchainDirty = true;
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(sdlWindow_, &w, &h);
    LOG_WARNING("Vulkan surface rebuilt (", w, "x", h, "); swapchain to follow");
    return true;
}

void VkContext::enterBackground(const char* why) {
    if (lifecycle_.enterBackground()) {
        LOG_WARNING("App to the background (", why, "): rendering and uploads stop");
#ifdef WOWEE_MOBILE
        // A phone's app is ended in the background rather than shut down,
        // and shutdown is where the pipeline cache is written otherwise.
        savePipelineCache();
#endif
    }
    gpuPark().park();
    (void)syncSurface();
}

void VkContext::enterForeground(const char* why) {
    gpuPark().unpark();
    if (lifecycle_.enterForeground()) {
        LOG_WARNING("App to the foreground (", why, "): native window ",
                    nativeWindowPresent() ? "present" : "not there yet");
    }
    (void)syncSurface();
}

bool VkContext::syncSurface() {
    if (deviceLost_) return false;
    switch (lifecycle_.next(nativeWindowPresent())) {
        case SurfaceLifecycle::Action::Release:
            releaseSurface();
            // Lost by the driver in the foreground: the window it was built on
            // may already have a successor, so try at once rather than a frame
            // late.
            if (lifecycle_.next(nativeWindowPresent()) == SurfaceLifecycle::Action::Restore) {
                (void)restoreSurface();
            }
            break;
        case SurfaceLifecycle::Action::Restore:
            (void)restoreSurface();
            break;
        case SurfaceLifecycle::Action::None:
            break;
    }
    return canRender();
}

bool VkContext::surfaceHasArea() const {
    if (physicalDevice == VK_NULL_HANDLE || surface == VK_NULL_HANDLE) return false;
    VkSurfaceCapabilitiesKHR caps{};
    // A failed query is left to the builder, which reports what went wrong;
    // this only answers the one question of a surface with no area.
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice, surface, &caps) != VK_SUCCESS) {
        return true;
    }
    // UINT32_MAX is a surface that takes its size from the swapchain.
    if (caps.currentExtent.width == UINT32_MAX) return true;
    return caps.currentExtent.width > 0 && caps.currentExtent.height > 0;
}

bool VkContext::recreateSwapchain(int width, int height) {
#ifdef WOWEE_VR
    // The window's size has nothing to do with the eyes': the images stay,
    // and the targets and passes made from them are made again (an MSAA
    // change comes this way).
    (void)width;
    (void)height;
    ::wowee::rendering::deviceWaitIdle(device);
    for (auto fb : swapchainFramebuffers) {
        if (fb) vkDestroyFramebuffer(device, fb, nullptr);
    }
    swapchainFramebuffers.clear();
    destroyMsaaColorImage();
    destroyDepthResolveImage();
    destroyDepthBuffer();
    destroyOverlayRenderPass();
    destroySceneCutPasses();
    if (imguiRenderPass) {
        if (beforePassesDestroyed_) beforePassesDestroyed_();
        vkDestroyRenderPass(device, imguiRenderPass, nullptr);
        imguiRenderPass = VK_NULL_HANDLE;
    }
    swapchainDirty = true;
    if (!createSwapchainRenderTargets("recreate")) return false;
    if (!createOverlayRenderPass()) return false;
    if (!createSceneContinueRenderPass()) return false;
    createDeferredScenePasses();
    swapchainDirty = false;
    ++swapchainGeneration_;
    LOG_INFO("VR: eye targets rebuilt at ", swapchainExtent.width, "x", swapchainExtent.height);
    return true;
#endif
    // Before anything is destroyed. Minimising the window on Windows answers
    // a 0x0 surface, vk-bootstrap builds the swapchain at that size whatever
    // it is asked for, and then the depth buffer, the MSAA and depth-resolve
    // images and every framebuffer failed to create. The rebuild returned
    // with the old ones already gone, the next frame began a render pass with
    // no render pass and no framebuffer, and the driver faulted - which the
    // crash handler turns into exit code 3. Kept dirty and left alone, the
    // first frame with a window again builds it at the real size.
    if (width <= 0 || height <= 0 || !surfaceHasArea()) {
        swapchainDirty = true;
        return false;
    }
    // surfaceHasArea answers true for a surface it could not query, and a
    // released one is not a surface at all.
    if (surface == VK_NULL_HANDLE || !lifecycle_.surfaceLive()) {
        swapchainDirty = true;
        return false;
    }

    // Frame generation's last frames first: AMD's pacing thread submits them
    // after present() has returned, so a device wait before that does not
    // cover them, and they read images destroyed below. Turning frame
    // generation off lost the device here.
    if (frameGeneration_.live()) frameGeneration_.waitForPresents();
    ::wowee::rendering::deviceWaitIdle(device);

    // Destroy old framebuffers
    for (auto fb : swapchainFramebuffers) {
        if (fb) vkDestroyFramebuffer(device, fb, nullptr);
    }
    swapchainFramebuffers.clear();

    // Destroy old image views
    for (auto iv : swapchainImageViews) {
        if (iv) vkDestroyImageView(device, iv, nullptr);
    }
    swapchainImageViews.clear();

    // AMD's swap chain is no Vulkan handle to hand on as the old one: it goes
    // first, whichever is made next.
    if (frameGeneration_.live()) {
        frameGeneration_.destroy();
        swapchain = VK_NULL_HANDLE;
    }
    const bool madeForFrameGeneration = frameGenerationWanted_ && createFrameGenerationSwapchain(width, height);
    if (!madeForFrameGeneration) {
    VkSwapchainKHR oldSwapchain = swapchain;

    vkb::SwapchainBuilder swapchainBuilder{physicalDevice, device, surface};
    auto& builder = swapchainBuilder
        .set_desired_format({.format = VK_FORMAT_B8G8R8A8_UNORM, .colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR})
        .set_desired_extent(static_cast<uint32_t>(width), static_cast<uint32_t>(height))
        .set_image_usage_flags(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
        .set_desired_min_image_count(2)
        .set_old_swapchain(oldSwapchain);

    presentsOffNativeTransform_ = requestIdentityTransform(builder, physicalDevice, surface);

    if (vsync_) {
        builder.set_desired_present_mode(VK_PRESENT_MODE_FIFO_KHR);
    } else {
        builder.set_desired_present_mode(VK_PRESENT_MODE_IMMEDIATE_KHR);
        builder.add_fallback_present_mode(VK_PRESENT_MODE_MAILBOX_KHR);
        builder.add_fallback_present_mode(VK_PRESENT_MODE_FIFO_RELAXED_KHR);
    }

    // Said when it changes, not on every rebuild: a window being dragged
    // rebuilds the swapchain repeatedly and this would bury the log. A
    // present mode is the difference between a frame rate held at the
    // refresh and one that runs past it, so the changes are worth a line.
    if (loggedPresentVsync_ != (vsync_ ? 1 : 0)) {
        loggedPresentVsync_ = vsync_ ? 1 : 0;
        LOG_WARNING("Swapchain present mode now ",
                    vsync_ ? "FIFO (vsync on)" : "IMMEDIATE (vsync off)");
    }

    auto swapRet = builder.build();

    if (!swapRet) {
        // Destroy old swapchain now that we failed (it can't be used either)
        if (oldSwapchain) {
            vkDestroySwapchainKHR(device, oldSwapchain, nullptr);
            swapchain = VK_NULL_HANDLE;
        }
        LOG_ERROR("Failed to recreate swapchain: ", swapRet.error().message());
        // Keep swapchainDirty=true so the next frame retries
        swapchainDirty = true;
        return false;
    }

    // Success - safe to retire the old swapchain
    if (oldSwapchain) {
        vkDestroySwapchainKHR(device, oldSwapchain, nullptr);
    }

    auto vkbSwap = swapRet.value();
    swapchain = vkbSwap.swapchain;
    swapchainFormat = vkbSwap.image_format;
    swapchainExtent = vkbSwap.extent;
    swapchainImages = vkbSwap.get_images().value();
    swapchainImageViews = vkbSwap.get_image_views().value();
    }

    // Resize per-image semaphore arrays if the swapchain image count changed
    {
        const uint32_t newCount = static_cast<uint32_t>(swapchainImages.size());
        const uint32_t oldCount = static_cast<uint32_t>(imageAcquiredSemaphores_.size());
        VkSemaphoreCreateInfo semInfo{};
        semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        // Destroy excess semaphores if shrinking
        for (uint32_t i = newCount; i < oldCount; i++) {
            if (imageAcquiredSemaphores_[i]) vkDestroySemaphore(device, imageAcquiredSemaphores_[i], nullptr);
            if (renderFinishedSemaphores_[i]) vkDestroySemaphore(device, renderFinishedSemaphores_[i], nullptr);
        }
        imageAcquiredSemaphores_.resize(newCount);
        renderFinishedSemaphores_.resize(newCount);
        // Create new semaphores if growing
        for (uint32_t i = oldCount; i < newCount; i++) {
            vkCreateSemaphore(device, &semInfo, nullptr, &imageAcquiredSemaphores_[i]);
            vkCreateSemaphore(device, &semInfo, nullptr, &renderFinishedSemaphores_[i]);
        }
    }

    // Recreate depth buffer + MSAA color image + depth resolve image
    destroyMsaaColorImage();
    destroyDepthResolveImage();
    destroyDepthBuffer();

    // Destroy old render pass (needs recreation if MSAA changed)
    destroyOverlayRenderPass();
    destroySceneCutPasses();
    if (imguiRenderPass) {
        if (beforePassesDestroyed_) beforePassesDestroyed_();
        vkDestroyRenderPass(device, imguiRenderPass, nullptr);
        imguiRenderPass = VK_NULL_HANDLE;
    }

    // Dirty on every early return, so whoever called this - not only the
    // renderer, which marks it first - tries again rather than drawing with
    // the half that was built.
    swapchainDirty = true;
    if (!createSwapchainRenderTargets("recreate")) return false;

    if (!createOverlayRenderPass()) return false;
    if (!createSceneContinueRenderPass()) return false;
    createDeferredScenePasses();

    swapchainDirty = false;
    ++swapchainGeneration_;
    LOG_INFO("Swapchain recreated: ", swapchainExtent.width, "x", swapchainExtent.height);
    return true;
}

void VkContext::addExtraPresent(ExtraPresent present) {
    extraPresents_.push_back(std::move(present));
}

void VkContext::resetFrameSyncState() {
    if (device == VK_NULL_HANDLE) return;
    ++syncResetGeneration_;
    // How many asynchronous upload batches are still outstanding when a
    // rebuild happens. These are submitted without being waited on, one fence
    // each, and FrameXML makes hundreds where this client alone makes almost
    // none - which is the one difference that scales the way the fault does.
    if (!inFlightBatches_.empty()) {
        LOG_WARNING("rebuild with ", inFlightBatches_.size(),
                    " upload batches still in flight (", batchesSubmitted_,
                    " submitted, ", batchesRetired_, " retired)");
    }
    // Checked: if the device is already gone, everything below is theatre and
    // the fence wait in the next frame takes the blame for it.
    if (const VkResult idle = ::wowee::rendering::deviceWaitIdle(device); idle != VK_SUCCESS) {
        LOG_ERROR("wait-idle before a rebuild failed: ", static_cast<int>(idle),
                  " - the device was already lost before this rebuild, not by it");
    }

    // Retire the upload batches now. The wait above means every one of them has
    // finished, so this frees each fence, command buffer and staging buffer
    // while the pools they came from are still alive - the same condition
    // flushDeferredCleanup needs, and for the same reason. Left alone they
    // survived the rebuild holding all three, and the only thing that would
    // ever collect them is a later frame happening to poll.
    pollUploadBatches();

    // Everything queued to be freed later can be freed now, because the wait
    // above says the GPU holds nothing. Left queued, these frees sit against
    // frame slots whose fences are about to be remade signalled - so the next
    // visit to each slot releases them on a fence that reports completion by
    // construction rather than because work finished. The pools they free from
    // are still alive at this point, which is the condition flushDeferredCleanup
    // is documented as needing.
    flushDeferredCleanup();

    // The timeline needs none of the surgery below. vkDeviceWaitIdle above
    // means every submit has completed, so the counter has reached
    // frameTimelineValue_; pointing every slot at that value leaves each one
    // already satisfied, which is the state the first frame expects. Nothing
    // is destroyed and the counter keeps running, so no value is ever reused.
    if (frameTimeline_ != VK_NULL_HANDLE) {
        for (auto& f : frames) {
            f.timelineValue = frameTimelineValue_;
        }
    }

    // Recreated rather than reset: a fence has to end up signalled, and
    // vkResetFences only ever unsignals. Destroying and remaking with
    // VK_FENCE_CREATE_SIGNALED_BIT is the state the first frame expects.
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
        if (frames[i].inFlightFence) {
            vkDestroyFence(device, frames[i].inFlightFence, nullptr);
            frames[i].inFlightFence = VK_NULL_HANDLE;
        }
        if (vkCreateFence(device, &fenceInfo, nullptr, &frames[i].inFlightFence) != VK_SUCCESS) {
            LOG_ERROR("Could not remake frame fence ", i, " after a rebuild");
        }
        if (frames[i].commandBuffer) {
            vkResetCommandBuffer(frames[i].commandBuffer, 0);
        }
        if (frames[i].prologueBuffer) {
            vkResetCommandBuffer(frames[i].prologueBuffer, 0);
        }
    }
    // The semaphores go the same way, and for the same reason the fences do.
    //
    // A binary semaphore cannot be reset, only waited on. An acquire signals
    // one; if the swapchain is rebuilt before the submit that would have
    // waited on it, it stays signalled with nothing left to consume it. The
    // rebuild only ever created or destroyed these when the image *count*
    // changed, so on a rebuild that keeps the same count - which an MSAA or
    // FSR change does - every one of them carried its state across.
    //
    // Handing an already-signalled semaphore to vkAcquireNextImageKHR is
    // undefined, and the driver answers by losing the device. That is the
    // shape of it: a settings change, a rebuild, then the very next frame
    // failing its fence wait with VK_ERROR_DEVICE_LOST.
    //
    // vkDeviceWaitIdle above guarantees nothing is still using them, so
    // destroying and remaking here is safe and leaves every one unsignalled.
    {
        VkSemaphoreCreateInfo semInfo{};
        semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        auto remake = [&](VkSemaphore& sem) {
            if (sem) vkDestroySemaphore(device, sem, nullptr);
            sem = VK_NULL_HANDLE;
            if (vkCreateSemaphore(device, &semInfo, nullptr, &sem) != VK_SUCCESS) {
                LOG_ERROR("Could not remake a swapchain semaphore after a rebuild");
            }
        };
        for (auto& sem : imageAcquiredSemaphores_)  remake(sem);
        for (auto& sem : renderFinishedSemaphores_) remake(sem);
        remake(nextAcquireSemaphore_);
        // Not remade: it is one of the per-image ones above, already replaced.
        // Left dangling it would name a semaphore that no longer exists.
        currentAcquireSemaphore_ = VK_NULL_HANDLE;
    }

    currentFrame = 0;
    LOG_WARNING("Frame synchronisation reset after a rebuild: fences signalled, "
                "command buffers reset, back to slot 0");
}

VkCommandBuffer VkContext::beginFrame(uint32_t& imageIndex) {
    if (deviceLost_) return VK_NULL_HANDLE;
    // Nothing is drawn in the background, nor to a surface the driver has
    // said is gone; syncSurface rebuilds it before the next frame.
    if (!lifecycle_.canRender()) return VK_NULL_HANDLE;
#ifndef WOWEE_VR
    if (swapchain == VK_NULL_HANDLE) return VK_NULL_HANDLE;  // Swapchain lost; recreate pending
#endif
    // A rebuild that failed partway leaves the swapchain with no render pass
    // and no framebuffers behind it. Every caller indexes the framebuffers by
    // the image it is handed, so there is no frame to begin until a rebuild
    // succeeds; the swapchain is still dirty and the next one is tried then.
    // The framebuffers are made in order, so a null last one is a set that
    // stopped short.
    if (imguiRenderPass == VK_NULL_HANDLE || swapchainFramebuffers.empty() ||
        swapchainFramebuffers.back() == VK_NULL_HANDLE) {
        return VK_NULL_HANDLE;
    }

    auto& frame = frames[currentFrame];

    // Wait for this frame's fence (with timeout to detect GPU hangs)
    static int beginFrameCounter = 0;
    beginFrameCounter++;
    VkResult fenceResult;
    const auto fenceWaitStart = std::chrono::steady_clock::now();
    {
        // The number that tells a GPU-bound frame from a CPU-bound one: the GPU
        // still has the frame from two frames ago, and the CPU sits here until it
        // has finished.
        WOWEE_PROFILE_SCOPE("wait: GPU (frame fence)", Wait);
        if (frameTimeline_ != VK_NULL_HANDLE) {
            VkSemaphoreWaitInfo waitInfo{};
            waitInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
            waitInfo.semaphoreCount = 1;
            waitInfo.pSemaphores = &frameTimeline_;
            waitInfo.pValues = &frame.timelineValue;
            fenceResult = vkWaitSemaphores(device, &waitInfo, 5000000000ULL); // 5 second timeout
        } else {
            fenceResult = vkWaitForFences(device, 1, &frame.inFlightFence, VK_TRUE, 5000000000ULL); // 5 second timeout
        }
    }
    if (fenceResult == VK_TIMEOUT) {
        LOG_ERROR("beginFrame[", beginFrameCounter, "] FENCE TIMEOUT (5s) on frame slot ", currentFrame,
                  " (waiting for timeline ", frame.timelineValue, ") - GPU hang detected!");
        return VK_NULL_HANDLE;
    }
    if (fenceResult != VK_SUCCESS) {
        LOG_ERROR("beginFrame[", beginFrameCounter, "] fence wait failed: ", static_cast<int>(fenceResult));
        noteDeviceLost("beginFrame frame-slot wait", fenceResult);
        return VK_NULL_HANDLE;
    }

    const double fenceWaitMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - fenceWaitStart).count();

    // Any work queued for this frame slot is now guaranteed to be unused by the GPU.
    runDeferredCleanup(currentFrame);

    // The wait above is what makes this slot's timestamps readable: the submit
    // that wrote them has completed. Read before the pool is reset below.
    readGpuTimings(currentFrame);

    // Acquire next swapchain image using the free semaphore.
    // After acquiring we swap it into the per-image slot so the old per-image
    // semaphore (now released by the presentation engine) becomes the free one.
#ifdef WOWEE_VR
    // One eye image per frame slot, free once the slot's fence has passed.
    imageIndex = currentFrame;
#else
    VkResult result;
    {
        // Blocks when every image is queued for the display - vsync with
        // the frames already in flight.
        WOWEE_PROFILE_SCOPE("wait: swapchain acquire", Wait);
        result = frameGeneration_.live()
                     ? frameGeneration_.acquire(swapchain, UINT64_MAX, nextAcquireSemaphore_, &imageIndex)
                     : vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, nextAcquireSemaphore_,
                                             VK_NULL_HANDLE, &imageIndex);
    }

    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        swapchainDirty = true;
        return VK_NULL_HANDLE;
    }
    // The native window went out from under the swapchain - Android taking it
    // from an activity on its way to the background, before the lifecycle
    // event says so. Rebuilding the swapchain on the same surface can never
    // work; the surface itself has to go. This was reported as a failed
    // acquire and nothing else, every frame, for good: the black screen.
    if (result == VK_ERROR_SURFACE_LOST_KHR) {
        LOG_WARNING("vkAcquireNextImageKHR: surface lost - releasing it to rebuild");
        lifecycle_.surfaceLostByDriver();
        swapchainDirty = true;
        return VK_NULL_HANDLE;
    }
    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
        LOG_ERROR("Failed to acquire swapchain image: ", static_cast<int>(result));
        noteDeviceLost("vkAcquireNextImageKHR", result);
        return VK_NULL_HANDLE;
    }

    // Swap semaphores: the image's old acquire semaphore is now free (the presentation
    // engine released it when this image was re-acquired).  The semaphore we just used
    // becomes the per-image one for submit/present.
    currentAcquireSemaphore_ = nextAcquireSemaphore_;
    nextAcquireSemaphore_ = imageAcquiredSemaphores_[imageIndex];
    imageAcquiredSemaphores_[imageIndex] = currentAcquireSemaphore_;
#endif

    // A timeline only ever moves forward, so there is nothing to unsignal.
    if (frameTimeline_ == VK_NULL_HANDLE) {
        vkResetFences(device, 1, &frame.inFlightFence);
    }
    vkResetCommandBuffer(frame.commandBuffer, 0);
    vkResetCommandBuffer(frame.prologueBuffer, 0);

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

    vkBeginCommandBuffer(frame.commandBuffer, &beginInfo);
    // What the frame opens with goes into the prologue, which executes first:
    // the shadow pass is recorded into it after this, on another thread, and
    // its timestamps need the reset below ahead of them and its foliage
    // textures the upload barrier.
    vkBeginCommandBuffer(frame.prologueBuffer, &beginInfo);
    // Frame generation's swap chain hands its images back in the layout it
    // reads them in (frameGenerationHandOver); the frame draws over all of
    // it, from PRESENT_SRC_KHR as without it.
    if (frameGenerationLive() && imageIndex < swapchainImages.size()) {
        frameGenerationImageBarrier(frame.prologueBuffer, swapchainImages[imageIndex], false);
    }

    // Reset outside any render pass, which is where this sits, and before the
    // first mark. A pool that is written without being reset returns stale
    // results for the queries that were not rewritten.
    //
    // Only while someone is looking. The reset and the writes are cheap, but
    // not free, and a client nobody is profiling has no reason to make them.
    gpuMarksPending_[currentFrame] = gpuTimingSupported_ &&
        (core::FrameProfiler::enabled() || gpuTimingForStageReport_);
    if (gpuMarksPending_[currentFrame]) {
        vkCmdResetQueryPool(frame.prologueBuffer, gpuQueryPools_[currentFrame],
                            0, kMaxGpuMarks);
        gpuMarkCount_[currentFrame] = 0;
        // Reserved marks that are never written must not keep a label from
        // an earlier frame, or readback would pair it with a stale index.
        std::fill(std::begin(gpuMarkLabels_[currentFrame]),
                  std::end(gpuMarkLabels_[currentFrame]), nullptr);
        gpuMark(frame.prologueBuffer, "frame start");
    }

    // If async upload batches are still in flight (submitted to the transfer queue),
    // wait for their fences and insert a memory barrier so the graphics queue sees
    // the completed layout transitions and transfer writes.
    double uploadWaitMs = 0.0;
    if (!inFlightBatches_.empty()) {
        {
            WOWEE_PROFILE_SCOPE("wait: texture/mesh uploads", Wait);
            const auto uploadWaitStart = std::chrono::steady_clock::now();
            waitAllUploads();
            uploadWaitMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - uploadWaitStart).count();
        }

        VkMemoryBarrier2 memBarrier{};
        memBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        memBarrier.srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
        memBarrier.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        memBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        memBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        VkDependencyInfo memDep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        memDep.memoryBarrierCount = 1;
        memDep.pMemoryBarriers = &memBarrier;
        cmdPipelineBarrier2(frame.prologueBuffer, memDep);
    }

    noteFrameGpuWait(beginFrameCounter, fenceWaitMs, uploadWaitMs);
    return frame.commandBuffer;
}

// What the frames this beginFrame waited on handed the GPU, said when the wait
// was long (frame_gpu_ledger.hpp, U25): a GPU frame of most of a second is how
// the phone's device loss began, and the log could not say what it carried.
void VkContext::noteFrameGpuWait(int frameNo, double fenceWaitMs, double uploadWaitMs) {
    FrameGpuLedger& ledger = frameGpuLedger();
    ledger.closeFrame();
    static const auto start = std::chrono::steady_clock::now();
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (!ledger.shouldReport(fenceWaitMs + uploadWaitMs, now)) return;
    LOG_WARNING("Heavy GPU frame: beginFrame[", frameNo, "] waited ", fenceWaitMs,
                " ms on the frame fence and ", uploadWaitMs, " ms on upload batches (",
                static_cast<int>(msaaSamples_), "x MSAA, ", swapchainExtent.width, "x",
                swapchainExtent.height, "). Handed to the GPU by the last frame: ",
                ledger.lastFrame().describe(), "; by the one before: ",
                ledger.frameBeforeLast().describe(),
                " - said again only if worse or after 30 s");
}

void VkContext::endAbandonedFrame(VkCommandBuffer cmd, uint32_t imageIndex) {
    if (cmd == VK_NULL_HANDLE) return;
    auto& frame = frames[currentFrame];
    // Recording (not pending) both, so a reset is allowed: their pool is made
    // with RESET_COMMAND_BUFFER_BIT.
    vkResetCommandBuffer(frame.prologueBuffer, 0);
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(frame.prologueBuffer, &beginInfo);
    vkBeginCommandBuffer(cmd, &beginInfo);
    // No marks were reset for, so none are read back.
    gpuMarksPending_[currentFrame] = false;
    gpuMarkCount_[currentFrame] = 0;
#ifndef WOWEE_VR
    // The image as the presentation engine takes it, its contents undefined:
    // one frame of nothing in particular, on the way to the login screen.
    if (imageIndex < swapchainImages.size()) {
        VkImageMemoryBarrier toPresent{};
        toPresent.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toPresent.srcAccessMask = 0;
        toPresent.dstAccessMask = 0;
        toPresent.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toPresent.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        toPresent.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toPresent.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toPresent.image = swapchainImages[imageIndex];
        toPresent.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr,
                             1, &toPresent);
    }
#endif
    LOG_WARNING("Frame given up part way; an empty one is presented in its place");
    endFrame(cmd, imageIndex);
}

void VkContext::endFrame(VkCommandBuffer cmd, uint32_t imageIndex) {
    static int endFrameCounter = 0;
    endFrameCounter++;

    auto& frame = frames[currentFrame];

    const VkResult prologueResult = vkEndCommandBuffer(frame.prologueBuffer);
    if (prologueResult != VK_SUCCESS) {
        LOG_ERROR("endFrame[", endFrameCounter, "] vkEndCommandBuffer FAILED for the prologue: ",
                  static_cast<int>(prologueResult));
    }
    // AMD's swap chain reads the image it is given in SHADER_READ_ONLY_OPTIMAL
    // (its optical flow and interface composition), not PRESENT_SRC_KHR.
    if (frameGenerationLive() && imageIndex < swapchainImages.size()) {
        frameGenerationImageBarrier(cmd, swapchainImages[imageIndex], true);
    }
    VkResult endResult = vkEndCommandBuffer(cmd);
    if (endResult != VK_SUCCESS) {
        LOG_ERROR("endFrame[", endFrameCounter, "] vkEndCommandBuffer FAILED: ", static_cast<int>(endResult));
    }

    // Use per-image semaphores: acquire semaphore was swapped into the per-image
    // slot in beginFrame; renderFinished is also indexed by the acquired image.
    VkSemaphore& acquireSem = imageAcquiredSemaphores_[imageIndex];
    VkSemaphore& renderSem = renderFinishedSemaphores_[imageIndex];

    // The main image first in every list, then any second window this frame
    // drew into (see addExtraPresent). One wait and one signal each.
    std::vector<ExtraPresent> extras;
    extras.swap(extraPresents_);
    std::vector<VkSemaphore> waitSemaphores{acquireSem};
    std::vector<VkPipelineStageFlags> waitStages{VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT};
    std::vector<VkSemaphore> signalSemaphores{renderSem};
#ifdef WOWEE_VR
    waitSemaphores.clear();
    waitStages.clear();
    signalSemaphores.clear();
#endif
    for (const ExtraPresent& extra : extras) {
        waitSemaphores.push_back(extra.acquired);
        waitStages.push_back(VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        signalSemaphores.push_back(extra.rendered);
    }

    VkSubmitInfo submitInfo{};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.waitSemaphoreCount = static_cast<uint32_t>(waitSemaphores.size());
    submitInfo.pWaitSemaphores = waitSemaphores.data();
    submitInfo.pWaitDstStageMask = waitStages.data();
    // The prologue first: within one batch the command buffers execute in
    // submission order, so its barriers and passes come before everything
    // the frame's own buffer records.
    const VkCommandBuffer frameBuffers[2] = {frame.prologueBuffer, cmd};
    submitInfo.commandBufferCount = 2;
    submitInfo.pCommandBuffers = frameBuffers;

    // Present still needs the binary renderFinished semaphore -- WSI does not
    // take a timeline. So the submit signals both: the binary one for
    // vkQueuePresentKHR, and the timeline for the CPU wait in beginFrame that
    // used to be a fence. The value paired with a binary semaphore is ignored,
    // but the arrays still have to be the same length.
    std::vector<uint64_t> signalValues(signalSemaphores.size(), 0);
    const std::vector<uint64_t> waitValues(waitSemaphores.size(), 0);
    VkTimelineSemaphoreSubmitInfo timelineSubmit{};

    if (frameTimeline_ != VK_NULL_HANDLE) {
        signalSemaphores.push_back(frameTimeline_);
        signalValues.push_back(++frameTimelineValue_);
        timelineSubmit.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        timelineSubmit.waitSemaphoreValueCount = static_cast<uint32_t>(waitValues.size());
        timelineSubmit.pWaitSemaphoreValues = waitValues.data();
        timelineSubmit.signalSemaphoreValueCount = static_cast<uint32_t>(signalValues.size());
        timelineSubmit.pSignalSemaphoreValues = signalValues.data();
        submitInfo.pNext = &timelineSubmit;
    }
    submitInfo.signalSemaphoreCount = static_cast<uint32_t>(signalSemaphores.size());
    submitInfo.pSignalSemaphores = signalSemaphores.data();

    // On a phone the prologue (the frame's start and the shadow cascades) is
    // a submission of its own. MoltenVK makes one Metal command buffer per
    // submission, and iOS ends a command buffer that holds the GPU too long
    // and loses the device (U25: one frame of ~0.8 s, then the loss); two
    // halves each run shorter. Same queue, same order, nothing else changes:
    // the prologue does not touch the swapchain image, so the acquire wait
    // stays on the second half, which signals what the whole did.
    // WOWEE_SPLIT_FRAME_SUBMIT=0/1 overrides it.
#ifdef WOWEE_MOBILE
    static const bool splitSubmit = core::envFlagEnabled("WOWEE_SPLIT_FRAME_SUBMIT", true);
#else
    static const bool splitSubmit = core::envFlagEnabled("WOWEE_SPLIT_FRAME_SUBMIT", false);
#endif
    VkSubmitInfo submits[2]{};
    uint32_t submitCount = 1;
    submits[0] = submitInfo;
    if (splitSubmit) {
        submits[0] = VkSubmitInfo{};
        submits[0].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submits[0].commandBufferCount = 1;
        submits[0].pCommandBuffers = &frame.prologueBuffer;
        submits[1] = submitInfo;
        submits[1].commandBufferCount = 1;
        submits[1].pCommandBuffers = &cmd;
        submitCount = 2;
    }

    VkResult submitResult;
    {
        WOWEE_PROFILE_SCOPE("submit", Cpu);
        submitResult = queueSubmit(graphicsQueue, submitCount, submits,
                                     frameTimeline_ != VK_NULL_HANDLE ? VK_NULL_HANDLE
                                                                      : frame.inFlightFence);
    }
    if (submitResult == VK_SUCCESS && frameTimeline_ != VK_NULL_HANDLE) {
        // Only once the submit is in: on failure the timeline is never
        // signalled, and a slot left waiting on an unreachable value would
        // hang the next beginFrame for its whole timeout instead of failing.
        frame.timelineValue = signalValues.back();
    }
    if (submitResult != VK_SUCCESS) {
        LOG_ERROR("endFrame[", endFrameCounter, "] vkQueueSubmit FAILED: ", static_cast<int>(submitResult));
        noteDeviceLost("endFrame vkQueueSubmit", submitResult);
        // And no present. renderSem is signalled by the submission that just
        // failed, so presenting on it queues a wait that nothing will ever
        // satisfy - the same trap the timeline value above is withheld to
        // avoid, one semaphore further along. A driver answers that with a
        // hang or a second error, either of which buries the real one.
        //
        // The sync state is remade here rather than left to the rebuild.
        // recreateSwapchain() does wait the device idle, but it only creates or
        // destroys semaphores when the swapchain image *count* changes, so a
        // rebuild that keeps the count carries every one of them across with
        // its state intact - and marking the swapchain dirty is not enough on
        // its own.
        //
        // acquireSem is the one that matters. A failed submit never waits on
        // it, so it stays signalled, and handing an already-signalled semaphore
        // to vkAcquireNextImageKHR is undefined: the driver answers by losing
        // the device, which is the failure this return exists to avoid
        // compounding rather than to cause one frame later.
        //
        // resetFrameSyncState() is what remakes them unsignalled. It also
        // remakes the fences signalled and points every timeline slot at the
        // value the counter has reached, so the next frame begins on a slot
        // that is satisfied by construction. On a device that is already gone
        // it logs its failed wait-idle and carries on, which is the treatment
        // the MSAA rebuild path gives it.
        //
        // It leaves currentFrame at 0 itself, so this path does not advance the
        // slot: after the reset every slot is safe to begin on, which is all
        // advancing past this one was for.
        resetFrameSyncState();
        swapchainDirty = true;
        // Never presented, and their semaphores were remade with everyone
        // else's (see syncResetGeneration).
        for (const ExtraPresent& extra : extras) {
            if (extra.onResult) extra.onResult(VK_NOT_READY);
        }
#ifdef WOWEE_VR
        vr::Runtime::get().afterSubmit();
#endif
        return;
    }

#ifdef WOWEE_VR
    // The headset's images go back to it now the work on them is submitted.
    vr::Runtime::get().afterSubmit();
#else
    VkPresentInfoKHR presentInfo{};
    presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    presentInfo.waitSemaphoreCount = 1;
    presentInfo.pWaitSemaphores = &renderSem;
    presentInfo.swapchainCount = 1;
    presentInfo.pSwapchains = &swapchain;
    presentInfo.pImageIndices = &imageIndex;

    VkResult result;
    {
        // A wait, not work: with FIFO the driver may hold the thread here
        // until a vblank frees an image.
        WOWEE_PROFILE_SCOPE("wait: present", Wait);
        // Under the queue lock, so a worker's upload waits out a vblank
        // here rather than entering the queue alongside the present.
        // AMD's swap chain takes the lock itself around what it submits
        // on the graphics queue (FrameGeneration), and is told first
        // whether this frame can be generated from and where the
        // interface is.
        if (frameGeneration_.live()) {
            {
                WOWEE_PROFILE_SCOPE("frame generation: configure", Cpu);
                frameGeneration_.configure(fgUiDrawn_ ? fgUiImage_ : VK_NULL_HANDLE,
                                           fgHudlessDrawn_ ? fgHudlessImage_ : VK_NULL_HANDLE, swapchainFormat,
                                           swapchainExtent);
            }
            fgUiDrawn_ = false;
            fgHudlessDrawn_ = false;
            WOWEE_PROFILE_SCOPE("frame generation: present (AMD's swap chain)", Cpu);
            result = frameGeneration_.present(graphicsQueue, &presentInfo);
            core::FrameProfiler::get().setShownFrames(frameGeneration_.shownFrames());
        } else {
            result = queuePresent(presentQueue, &presentInfo);
        }
    }
#if defined(__ANDROID__)
    // The first frame on the screen: a custom GPU driver passed its trial.
    if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) core::androidGpuDriverPresented();
#endif
    // Presenting unrotated onto a rotated surface is suboptimal by definition,
    // and says so on every frame for as long as the swapchain lives. Rebuilding
    // on that answer rebuilds every frame, which is what stopped the client
    // dead on the login screen rather than merely making it slow.
    const bool suboptimalIsExpected = presentsOffNativeTransform_;
    if (result == VK_ERROR_OUT_OF_DATE_KHR ||
        (result == VK_SUBOPTIMAL_KHR && !suboptimalIsExpected)) {
        swapchainDirty = true;
    } else if (result == VK_ERROR_SURFACE_LOST_KHR) {
        LOG_WARNING("vkQueuePresentKHR: surface lost - releasing it to rebuild");
        lifecycle_.surfaceLostByDriver();
        swapchainDirty = true;
    } else if (result == VK_ERROR_DEVICE_LOST) {
        noteDeviceLost("vkQueuePresentKHR", result);
    }
#endif

    // Each on its own, after the main image: one call for several swapchains
    // answers for each in pResults, but a window that went out of date would
    // then share a return code with the one that did not.
    for (const ExtraPresent& extra : extras) {
        VkPresentInfoKHR extraInfo{};
        extraInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        extraInfo.waitSemaphoreCount = 1;
        extraInfo.pWaitSemaphores = &extra.rendered;
        extraInfo.swapchainCount = 1;
        extraInfo.pSwapchains = &extra.swapchain;
        extraInfo.pImageIndices = &extra.imageIndex;
        const VkResult extraResult = queuePresent(presentQueue, &extraInfo);
        if (extra.onResult) extra.onResult(extraResult);
    }

    currentFrame = (currentFrame + 1) % MAX_FRAMES_IN_FLIGHT;
}

// ---- Queue access ----------------------------------------------------------
//
// A VkQueue is externally synchronised: no two threads may be inside
// vkQueueSubmit, vkQueuePresentKHR or vkQueueWaitIdle on it at once, and
// vkDeviceWaitIdle counts as access to every queue of the device. The frame
// submits and presents from the main thread while loaders and frame workers
// submit uploads of their own, and nothing ordered the two - so every such
// call goes through this one lock, held around the call alone, with nothing
// else taken under it.
std::mutex& queueAccessMutex() {
    static std::mutex m;
    return m;
}

GpuPark& gpuPark() {
    static GpuPark park;
    return park;
}

FrameGpuLedger& frameGpuLedger() {
    static FrameGpuLedger ledger;
    return ledger;
}

VkResult queueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence) {
    // In the background no thread but the main one submits (gpu_park.hpp):
    // iOS loses the device over a command buffer committed there.
    gpuPark().waitIfParked();
    frameGpuLedger().addSubmit();
    const std::lock_guard<std::mutex> lock{queueAccessMutex()};
    return vkQueueSubmit(queue, count, submits, fence);
}

VkResult queuePresent(VkQueue queue, const VkPresentInfoKHR* info) {
    const std::lock_guard<std::mutex> lock{queueAccessMutex()};
    return vkQueuePresentKHR(queue, info);
}

VkResult deviceWaitIdle(VkDevice device) {
    // Under frame generation AMD's threads submit to its own two queues
    // without this lock: on the main thread its presents are waited for
    // first, so they rest; on any other the game queue is waited for alone
    // (FrameGeneration::beforeDeviceWait). A device wait beside AMD's
    // submits lost the device when a model frame closed with frame
    // generation on.
    const VkQueue gameQueueOnly = FrameGeneration::beforeDeviceWait();
    const std::lock_guard<std::mutex> lock{queueAccessMutex()};
    if (gameQueueOnly != VK_NULL_HANDLE) return vkQueueWaitIdle(gameQueueOnly);
    return vkDeviceWaitIdle(device);
}

void updateImGuiTextures(ImDrawData* drawData) {
    // ImGui's backend uploads a texture with a submit and a queue wait of its
    // own, from inside ImGui_ImplVulkan_RenderDrawData, where no lock reaches.
    // Done here first, each under the queue lock; the render then finds them
    // done. The lock spans the backend's whole update - its allocation and
    // recording as well as the submit - as the submit cannot be wrapped alone.
    if (!drawData || !drawData->Textures) return;
    for (ImTextureData* tex : *drawData->Textures) {
        if (!tex || tex->Status == ImTextureStatus_OK) continue;
        const std::lock_guard<std::mutex> lock{queueAccessMutex()};
        ImGui_ImplVulkan_UpdateTexture(tex);
    }
}

// ---- Immediate submits ------------------------------------------------------
//
// Each thread its own command pool, command buffer and fence, made on its
// first immediate submit and on the first after a device rebuild. One set
// shared between threads let one thread reset the command buffer another was
// recording and the fence another was waiting on - and threads do submit:
// loaders, frame workers, the RT scene's upload.


namespace {

void destroySlotHandles(detail::ImmediateSlot& slot) {
    if (slot.fence) vkDestroyFence(slot.device, slot.fence, nullptr);
    if (slot.pool) vkDestroyCommandPool(slot.device, slot.pool, nullptr);  // frees cmd
    slot.fence = VK_NULL_HANDLE;
    slot.pool = VK_NULL_HANDLE;
    slot.cmd = VK_NULL_HANDLE;
    slot.open = false;
}

struct ThreadImmediate {
    std::weak_ptr<detail::ImmediateRegistry> registry;
    detail::ImmediateSlot* slot = nullptr;
    ~ThreadImmediate() {
        if (!slot) return;
        if (auto reg = registry.lock()) {
            std::lock_guard<std::mutex> lock(reg->mutex);
            auto it = std::find(reg->slots.begin(), reg->slots.end(), slot);
            if (it != reg->slots.end()) {
                destroySlotHandles(*slot);
                reg->slots.erase(it);
            }
        }
        delete slot;
    }
};

thread_local ThreadImmediate t_immediate;
// Begins of upload batches this thread made while another thread's was open,
// so that their ends are not taken for the owner's.
thread_local int t_foreignBatchDepth = 0;

}  // namespace

detail::ImmediateSlot* VkContext::immediateSlot() {
    const std::shared_ptr<detail::ImmediateRegistry> reg = immRegistry_;
    if (!reg) return nullptr;
    ThreadImmediate& t = t_immediate;
    std::lock_guard<std::mutex> lock(reg->mutex);
    if (reg->device == VK_NULL_HANDLE) return nullptr;
    if (t.slot && t.registry.lock() == reg && t.slot->generation == reg->generation && t.slot->pool) {
        return t.slot;
    }
    // None yet, or one whose handles went with an earlier device (the
    // teardown destroyed them and dropped it from the list).
    if (!t.slot) t.slot = new detail::ImmediateSlot();
    t.registry = reg;
    detail::ImmediateSlot& slot = *t.slot;
    slot = detail::ImmediateSlot{};
    slot.device = reg->device;
    slot.generation = reg->generation;

    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = reg->family;
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;
    bool ok = vkCreateCommandPool(slot.device, &poolInfo, nullptr, &slot.pool) == VK_SUCCESS;
    if (ok) {
        allocInfo.commandPool = slot.pool;
        ok = vkAllocateCommandBuffers(slot.device, &allocInfo, &slot.cmd) == VK_SUCCESS;
    }
    ok = ok && vkCreateFence(slot.device, &fenceInfo, nullptr, &slot.fence) == VK_SUCCESS;
    if (!ok) {
        LOG_ERROR("Immediate submit: could not make this thread's command pool, buffer or fence");
        destroySlotHandles(slot);
        return nullptr;
    }
    if (std::find(reg->slots.begin(), reg->slots.end(), t.slot) == reg->slots.end()) {
        reg->slots.push_back(t.slot);
    }
    // Said as each new thread arrives. It used to warn of a shared fence; now
    // each has its own, and the count shows how many threads submit at all.
    if (reg->threads.insert(std::this_thread::get_id()).second && reg->threads.size() > 1) {
        LOG_WARNING("Immediate submits now come from ", reg->threads.size(),
                    " threads - each with its own command pool and fence, the queue taken under its lock");
    }
    return t.slot;
}

void VkContext::releaseImmediateSlots() {
    if (!immRegistry_) return;
    std::lock_guard<std::mutex> lock(immRegistry_->mutex);
    for (detail::ImmediateSlot* slot : immRegistry_->slots) destroySlotHandles(*slot);
    immRegistry_->slots.clear();
    immRegistry_->device = VK_NULL_HANDLE;
    ++immRegistry_->generation;
}

VkCommandBuffer VkContext::beginSingleTimeCommands() {
    detail::ImmediateSlot* slot = immediateSlot();
    if (!slot) return VK_NULL_HANDLE;
    if (slot->open) {
        // One thread, one immediate buffer: a second begin before the end
        // resets the first under whoever recorded it.
        static std::atomic<bool> said{false};
        if (!said.exchange(true)) {
            LOG_ERROR("beginSingleTimeCommands: this thread's immediate buffer is already open - the first"
                      " recording is lost");
        }
    }
    vkResetCommandBuffer(slot->cmd, 0);

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(slot->cmd, &beginInfo);
    checkpoint(slot->cmd, "immediate commands");
    slot->open = true;
    return slot->cmd;
}

void VkContext::endSingleTimeCommands(VkCommandBuffer cmd) {
    detail::ImmediateSlot* slot = t_immediate.slot;
    if (cmd == VK_NULL_HANDLE || !slot || slot->cmd != cmd || !slot->open) {
        // The assertion that the buffers are not shared again: an end must
        // come on the thread that began, with the buffer it was given.
        static std::atomic<bool> said{false};
        if (!said.exchange(true)) {
            LOG_ERROR("endSingleTimeCommands: a command buffer this thread did not begin - nothing submitted."
                      " Immediate submit resources are per thread; one crossed threads.");
        }
        return;
    }
    slot->open = false;
    vkEndCommandBuffer(cmd);

    VkSubmitInfo submitInfo{};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cmd;

    // Checked, because this is where the first sign of trouble goes missing.
    // Said once: if the device is gone, every subsequent call fails the same
    // way and a log full of it buries the first one.
    static std::atomic<bool> reported{false};
    // A whole GPU round trip, synchronously. On the main thread it is frame
    // time spent waiting on the GPU like the frame fence is; anywhere else it
    // is only that thread's.
    const bool onMain = core::FrameProfiler::isMainThread();
    std::optional<core::ProfileScope> immScope;
    if (core::FrameProfiler::enabled()) {
        if (onMain) immScope.emplace("wait: immediate submit (sync upload)", core::ProfileKind::Wait);
        else immScope.emplace("immediate submit (sync upload)", core::ProfileKind::Background);
    }
    const VkResult submitted = queueSubmit(graphicsQueue, 1, &submitInfo, slot->fence);
    if (submitted != VK_SUCCESS && !reported.exchange(true)) {
        LOG_ERROR("immediate submit failed: ", static_cast<int>(submitted),
                  " - this is the first failure, whatever follows is its wake");
    }
    // Not waited on when the submit did not go in: the fence would never
    // signal.
    const VkResult waited = submitted == VK_SUCCESS
        ? vkWaitForFences(device, 1, &slot->fence, VK_TRUE, UINT64_MAX)
        : submitted;
    immScope.reset();
    if (waited != VK_SUCCESS && submitted == VK_SUCCESS && !reported.exchange(true)) {
        LOG_ERROR("immediate wait failed: ", static_cast<int>(waited),
                  " (VK_ERROR_DEVICE_LOST is -4)");
    }
    noteDeviceLost("immediate submit", submitted);
    noteDeviceLost("immediate wait", waited);
    vkResetFences(device, 1, &slot->fence);
    // The buffer stays allocated; the next beginSingleTimeCommands resets it.
}

void VkContext::immediateSubmit(std::function<void(VkCommandBuffer cmd)>&& function) {
    if (isInUploadBatch()) {
        // Record into this thread's batch command buffer - no submit, no
        // fence wait. Opened on demand, so a batch nothing writes to costs
        // nothing.
        ensureBatchCmd();
        if (batchCmd_ != VK_NULL_HANDLE) function(batchCmd_);
        return;
    }
    VkCommandBuffer cmd = beginSingleTimeCommands();
    if (cmd == VK_NULL_HANDLE) return;
    function(cmd);
    endSingleTimeCommands(cmd);
}

bool VkContext::canHostCopyFormat(VkFormat format) {
    if (!hostImageCopySupported_) return false;
    std::lock_guard<std::mutex> lock(hostCopyFormatMutex_);
    if (auto it = hostCopyFormats_.find(format); it != hostCopyFormats_.end()) {
        return it->second;
    }

    // The feature is device-wide but the transfer is per format: a device can
    // take RGBA8 from the host and refuse R8, and an image created with
    // HOST_TRANSFER usage in a format that lacks it fails outright. Both the
    // format feature and the exact usage the upload asks for have to agree.
    VkFormatProperties3 props3{};
    props3.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3;
    VkFormatProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    props2.pNext = &props3;
    vkGetPhysicalDeviceFormatProperties2(physicalDevice, format, &props2);
    bool ok = (props3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT_EXT) != 0;

    if (ok) {
        VkPhysicalDeviceImageFormatInfo2 info{};
        info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
        info.format = format;
        info.type = VK_IMAGE_TYPE_2D;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                     VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT;
        VkImageFormatProperties2 imageProps{};
        imageProps.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
        ok = vkGetPhysicalDeviceImageFormatProperties2(physicalDevice, &info, &imageProps) == VK_SUCCESS;
    }

    // The usage bit must not move the image out of the memory it would have
    // had (host_copy_memory.hpp): asked of two probe images, which need no
    // memory of their own.
    if (ok) {
        const auto typeBits = [&](VkImageUsageFlags usage) -> uint32_t {
            VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ci.imageType = VK_IMAGE_TYPE_2D;
            ci.format = format;
            ci.extent = {64, 64, 1};
            ci.mipLevels = 1;
            ci.arrayLayers = 1;
            ci.samples = VK_SAMPLE_COUNT_1_BIT;
            ci.tiling = VK_IMAGE_TILING_OPTIMAL;
            ci.usage = usage;
            ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            ::VkImage probe = VK_NULL_HANDLE;
            if (vkCreateImage(device, &ci, nullptr, &probe) != VK_SUCCESS) return 0;
            VkMemoryRequirements req{};
            vkGetImageMemoryRequirements(device, probe, &req);
            vkDestroyImage(device, probe, nullptr);
            return req.memoryTypeBits;
        };
        const VkImageUsageFlags plain = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        const uint32_t plainBits = typeBits(plain);
        const uint32_t hostBits = typeBits(plain | VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT);
        VkPhysicalDeviceMemoryProperties mp{};
        vkGetPhysicalDeviceMemoryProperties(physicalDevice, &mp);
        if (!host_copy_memory::keepsMemoryType(plainBits, hostBits, mp)) {
            LOG_WARNING("VK_EXT_host_image_copy: format ", static_cast<int>(format),
                        " would leave video memory with host transfer (memory types 0x", std::hex, hostBits,
                        " instead of 0x", plainBits, std::dec, ") - it keeps the staging path");
            hostCopyFormats_.emplace(format, false);
            return false;
        }
    }

    if (!ok) {
        LOG_WARNING("VK_EXT_host_image_copy: format ", static_cast<int>(format),
                 " has no host transfer - it keeps the staging path");
    }
    hostCopyFormats_.emplace(format, ok);
    return ok;
}

void VkContext::markHostCopyFormatUnusable(VkFormat format) {
    std::lock_guard<std::mutex> lock(hostCopyFormatMutex_);
    auto [it, inserted] = hostCopyFormats_.try_emplace(format, false);
    if (!inserted && it->second) {
        it->second = false;
        LOG_WARNING("VK_EXT_host_image_copy: format ", static_cast<int>(format),
                    " reported host transfer but its image failed to create - "
                    "it keeps the staging path from now on");
    }
}

void VkContext::beginUploadBatch() {
    // WOWEE_VK_NO_UPLOAD_BATCH=1 turns batching off entirely: every
    // immediateSubmit then submits and waits on its own, as it did before the
    // batch path existed.
    //
    // A diagnostic rather than a setting, and here because three device losses
    // in a row have landed within a second of the first batch of the session -
    // at frames 803, 1194 and 8916, so it is the batch and not the frame count
    // - and moving the submit to the graphics queue did not change it. This
    // separates "the batch path is implicated" from "something else at world
    // entry is", which is a question no amount of reading has settled.
    //
    // Slow, because it is the path the batching replaced. Expect a long load.
    static const bool noBatch = [] {
        const char* v = std::getenv("WOWEE_VK_NO_UPLOAD_BATCH");
        return v && *v && *v != '0';
    }();
    if (noBatch) return;

    // One thread's batch at a time. Another thread that opens one meanwhile
    // gets none: its uploads go through its own immediate path, and its end
    // calls are matched off against these begins rather than ending the
    // owner's batch. Recording into one command buffer from two threads, as
    // nesting into whoever's batch was open used to, is not allowed.
    const std::thread::id self = std::this_thread::get_id();
    if (batchOwner_.load() != self) {
        std::thread::id none{};
        if (!batchOwner_.compare_exchange_strong(none, self)) {
            ++t_foreignBatchDepth;
            return;
        }
    }
    uploadBatchDepth_++;
    if (inUploadBatch_) return; // already in a batch (nested call)
    inUploadBatch_ = true;
    // The command buffer is not allocated here.
    //
    // A batch now wraps the whole interface render, which happens every frame
    // and usually uploads nothing at all. Allocating and freeing a command
    // buffer to record nothing into, sixty times a second, is churn the pool
    // does not need. ensureBatchCmd() opens one the first time something
    // actually records, and the end calls treat a null buffer as an empty
    // batch.
}

/// Opens the batch's command buffer if nothing has recorded into one yet.
void VkContext::ensureBatchCmd() {
    if (batchOwner_.load() != std::this_thread::get_id()) {
        // Never by construction (immediateSubmit asks isInUploadBatch); said,
        // so that a path recording into another thread's batch shows itself.
        static std::atomic<bool> said{false};
        if (!said.exchange(true)) {
            LOG_ERROR("Upload batch: a thread that does not own the open batch tried to record into it"
                      " - refused, nothing recorded");
        }
        return;
    }
    if (batchCmd_ != VK_NULL_HANDLE) return;
    // A pool of the batch's own, gone with it. A shared one was recorded into
    // by the batch's thread while another freed retired batches from it, and
    // a command pool is externally synchronised like a queue.
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    poolInfo.queueFamilyIndex = graphicsQueueFamily;
    if (vkCreateCommandPool(device, &poolInfo, nullptr, &batchPool_) != VK_SUCCESS) {
        batchPool_ = VK_NULL_HANDLE;
        return;
    }

    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = batchPool_;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(device, &allocInfo, &batchCmd_) != VK_SUCCESS) {
        batchCmd_ = VK_NULL_HANDLE;
        vkDestroyCommandPool(device, batchPool_, nullptr);
        batchPool_ = VK_NULL_HANDLE;
        return;
    }

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(batchCmd_, &beginInfo);
    checkpoint(batchCmd_, "upload batch");
}

void VkContext::endUploadBatch() {
    if (!endsOwnBatch()) return;
    BatchRelease release{this};

    // Nothing ever recorded, so there is nothing to end, submit or free.
    if (batchCmd_ == VK_NULL_HANDLE) {
        batchStagingBuffers_.clear();
        batchRawStaging_.clear();
        return;
    }

    // Nothing is submitted to a lost device: its fence would never signal, so
    // the batch would sit in inFlightBatches_ until the rebuild with its
    // staging held. Dropped instead; what it carried is uploaded again by the
    // world reload after the rebuild.
    if (deviceLost_) {
        dropUploadBatch();
        return;
    }

    // Submitted whenever something recorded into it, staging or not. A batch
    // with no staging on its lists used to count as empty and was thrown away
    // unsubmitted - twice that dropped real copies (ImGui's raw staging, then
    // uploadIntoBuffer's), and it still dropped every barrier and layout
    // transition recorded on its own. The command buffer is opened only by a
    // recording (ensureBatchCmd), so a batch nothing wrote to never gets here.

    // Submit commands with a NEW fence - don't wait, let GPU work in parallel.
    vkEndCommandBuffer(batchCmd_);

    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    vkCreateFence(device, &fenceInfo, nullptr, &fence);

    VkSubmitInfo submitInfo{};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &batchCmd_;

    // On the graphics queue, not the transfer one, unless asked otherwise.
    //
    // Both queues are in the same family, so no ownership transfer is needed -
    // that much of the setup comment is right. But same family is not same
    // queue: two queues run independently, and nothing here ordered them. The
    // upload was submitted with a fence and no semaphore, the fence only ever
    // used to free staging afterwards, so the graphics queue could sample a
    // texture while the transfer queue was still writing it. Undefined, and on
    // this driver it hangs.
    //
    // Submitting to the same queue the rendering uses makes submission order
    // the execution order, and the layout transitions already recorded in this
    // command buffer do the rest. It costs the parallelism the split was for.
    //
    // Why it surfaced now: this client alone makes almost no async batches, and
    // FrameXML makes hundreds. Both device losses under investigation landed
    // within a second of the *first* batch of the session.
    //
    // WOWEE_VK_ASYNC_UPLOAD_QUEUE=1 restores the old behaviour, for confirming
    // that is what this was rather than taking it on argument.
    static const bool asyncUploadQueue = [] {
        const char* v = std::getenv("WOWEE_VK_ASYNC_UPLOAD_QUEUE");
        return v && *v && *v != '0';
    }();
    VkQueue targetQueue = (hasDedicatedTransfer_ && asyncUploadQueue) ? transferQueue_ : graphicsQueue;
    frameGpuLedger().addUploadBatch();
    noteDeviceLost("async upload batch submit", queueSubmit(targetQueue, 1, &submitInfo, fence));

    // Said once, with the handle, because these are the only fences created
    // after startup - so a validation message naming a high handle is one of
    // these rather than a frame fence or the immediate one. FrameXML makes
    // hundreds of them; without it there are almost none, which is the shape
    // of the difference between the two branches.
    if (batchesSubmitted_ == 0) {
        LOG_WARNING("first async upload batch fence = 0x", std::hex,
                    reinterpret_cast<uint64_t>(fence), std::dec);
    }
    ++batchesSubmitted_;

    // Stash everything for later cleanup when fence signals
    InFlightBatch batch;
    batch.fence = fence;
    batch.pool = batchPool_;
    batch.stagingBuffers = std::move(batchStagingBuffers_);
    batch.rawStaging = std::move(batchRawStaging_);
    {
        std::lock_guard<std::mutex> lock(inFlightMutex_);
        inFlightBatches_.push_back(std::move(batch));
    }

    batchCmd_ = VK_NULL_HANDLE;
    batchPool_ = VK_NULL_HANDLE;
    batchStagingBuffers_.clear();
    batchRawStaging_.clear();
}

void VkContext::endUploadBatchSync() {
    if (!endsOwnBatch()) return;
    BatchRelease release{this};

    // Nothing ever recorded, so there is nothing to end, submit or free.
    if (batchCmd_ == VK_NULL_HANDLE) {
        batchStagingBuffers_.clear();
        batchRawStaging_.clear();
        return;
    }

    // As endUploadBatch: nothing goes to a lost device, and nothing waits on it.
    if (deviceLost_) {
        dropUploadBatch();
        return;
    }

    // As endUploadBatch: recorded means submitted, staging or not.

    // Synchronous path - submit and wait on the target queue.
    //
    // The second queue of the graphics family where there is one, which is
    // every desktop driver and never MoltenVK: Metal exposes one queue per
    // family, so on the platform this is developed on these batches have
    // always gone to the graphics queue, and the second-queue path has only
    // ever run on the machines that report lost devices. Nothing here shares
    // a resource with the frame in flight on the other queue, and the wait
    // below finishes the batch before anything samples what it wrote - but
    // that is an argument, and WOWEE_VK_SYNC_UPLOAD_ON_GRAPHICS=1 is the
    // test of it: the same batches, the same waits, one queue.
    static const bool syncOnGraphics = [] {
        const char* v = std::getenv("WOWEE_VK_SYNC_UPLOAD_ON_GRAPHICS");
        return v && *v && *v != '0';
    }();
    VkQueue targetQueue = (hasDedicatedTransfer_ && !syncOnGraphics) ? transferQueue_ : graphicsQueue;
    static bool saidWhichQueue = false;
    if (!saidWhichQueue) {
        saidWhichQueue = true;
        LOG_WARNING("Synchronous upload batches run on the ",
                    targetQueue == graphicsQueue ? "graphics queue"
                                                 : "second queue of the graphics family");
    }

    vkEndCommandBuffer(batchCmd_);

    VkSubmitInfo submitInfo{};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &batchCmd_;

    // A fence of its own. One shared with the immediate submits was reset
    // by one submitter while another waited on it (validation named it,
    // repeatedly, just before devices were lost); a fence per submit has no
    // such question about it.
    VkFenceCreateInfo batchFenceInfo{};
    batchFenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence batchFence = VK_NULL_HANDLE;
    if (vkCreateFence(device, &batchFenceInfo, nullptr, &batchFence) != VK_SUCCESS) {
        LOG_ERROR("Could not create an upload fence; the batch is dropped");
        dropUploadBatch();
        return;
    }

    // Both checked. These were the only unchecked waits between a world load
    // and the first frame's submit, so a device lost in one of them was first
    // reported by that submit, one stage later and with no name attached.
    frameGpuLedger().addUploadBatch();
    noteDeviceLost("sync upload batch submit", queueSubmit(targetQueue, 1, &submitInfo, batchFence));
    noteDeviceLost("sync upload batch wait",
                   vkWaitForFences(device, 1, &batchFence, VK_TRUE, UINT64_MAX));
    vkDestroyFence(device, batchFence, nullptr);

    destroyBatchPool();

    for (auto& staging : batchStagingBuffers_) {
        destroyBuffer(allocator, staging);
    }
    batchStagingBuffers_.clear();
    // The copies have completed by here, so the sources can go.
    freeRawStaging();
}

void VkContext::pollUploadBatches() {
    // Asked from more than one thread (the renderer's update and the terrain
    // streamer), while the batches' own threads add to the list.
    std::vector<InFlightBatch> done;
    {
        std::lock_guard<std::mutex> lock(inFlightMutex_);
        if (inFlightBatches_.empty()) return;
        for (auto it = inFlightBatches_.begin(); it != inFlightBatches_.end(); ) {
            VkResult result = vkGetFenceStatus(device, it->fence);
            if (result == VK_SUCCESS) {
                done.push_back(std::move(*it));
                it = inFlightBatches_.erase(it);
            } else {
                // VK_NOT_READY is the ordinary answer. Anything else is the device
                // saying so through a fence nobody was going to wait on.
                if (result != VK_NOT_READY) noteDeviceLost("upload batch fence status", result);
                ++it;
            }
        }
    }
    // GPU finished - free resources, outside the lock.
    for (InFlightBatch& batch : done) retireBatch(batch);
}

void VkContext::retireBatch(InFlightBatch& batch) {
    for (auto& raw : batch.rawStaging) {
        vkDestroyBuffer(device, raw.buffer, nullptr);
        vkFreeMemory(device, raw.memory, nullptr);
    }
    for (auto& staging : batch.stagingBuffers) {
        destroyBuffer(allocator, staging);
    }
    // The batch's command buffer goes with its pool.
    if (batch.pool) vkDestroyCommandPool(device, batch.pool, nullptr);
    vkDestroyFence(device, batch.fence, nullptr);
    batch = InFlightBatch{};
    ++batchesRetired_;
}

void VkContext::waitAllUploads() {
    std::vector<InFlightBatch> all;
    {
        std::lock_guard<std::mutex> lock(inFlightMutex_);
        all.swap(inFlightBatches_);
    }
    for (auto& batch : all) {
        noteDeviceLost("waitAllUploads",
                       vkWaitForFences(device, 1, &batch.fence, VK_TRUE, UINT64_MAX));
        // Counted (retireBatch), because the rebuild warning reports submitted
        // against retired and this path used to clear the list without saying
        // so. It read as a hundred and thirty-seven batches outstanding while
        // one was, which is a number that invites exactly the wrong conclusion.
        retireBatch(batch);
    }
}

std::string VkContext::dumpAllocatorJson() const {
    if (!allocator) return {};
    char* statsJson = nullptr;
    vmaBuildStatsString(allocator, &statsJson, VK_TRUE);
    if (!statsJson) return {};
    static int counter = 0;
    const auto path = std::filesystem::temp_directory_path() /
                      ("wowee-vma-" + std::to_string(++counter) + ".json");
    std::string written;
    if (std::ofstream out(path); out) {
        out << statsJson;
        written = path.string();
    }
    vmaFreeStatsString(allocator, statsJson);
    return written;
}

VkContext::UploadStats VkContext::uploadStats() const {
    UploadStats s;
    for (const auto& b : batchStagingBuffers_) {
        s.stagingBytes += b.info.size;
        ++s.stagingBuffers;
    }
    {
        std::lock_guard<std::mutex> lock(inFlightMutex_);
        for (const auto& batch : inFlightBatches_) {
            for (const auto& b : batch.stagingBuffers) {
                s.stagingBytes += b.info.size;
                ++s.stagingBuffers;
            }
        }
        s.batchesInFlight = inFlightBatches_.size();
    }
    for (const auto& q : deferredCleanup_) s.deferredCleanups += q.size();
    return s;
}

void VkContext::deferStagingCleanup(AllocatedBuffer staging) {
    frameGpuLedger().addUploadBytes(staging.info.size);
    batchStagingBuffers_.push_back(staging);
}

void VkContext::deferRawStagingCleanup(VkBuffer buffer, VkDeviceMemory memory) {
    batchRawStaging_.push_back({.buffer = buffer, .memory = memory});
}

void VkContext::dropUploadBatch() {
    vkEndCommandBuffer(batchCmd_);
    destroyBatchPool();
    for (auto& staging : batchStagingBuffers_) {
        destroyBuffer(allocator, staging);
    }
    batchStagingBuffers_.clear();
    freeRawStaging();
}

void VkContext::destroyBatchPool() {
    // Frees the batch's command buffer with it.
    if (batchPool_) vkDestroyCommandPool(device, batchPool_, nullptr);
    batchPool_ = VK_NULL_HANDLE;
    batchCmd_ = VK_NULL_HANDLE;
}

bool VkContext::endsOwnBatch() {
    if (batchOwner_.load() != std::this_thread::get_id()) {
        // The end of a begin that found another thread's batch open.
        if (t_foreignBatchDepth > 0) --t_foreignBatchDepth;
        return false;
    }
    if (uploadBatchDepth_ <= 0) return false;
    uploadBatchDepth_--;
    if (uploadBatchDepth_ > 0) return false;  // still inside an outer batch
    inUploadBatch_ = false;
    return true;
}

bool VkContext::isInUploadBatch() const {
    return inUploadBatch_ && batchOwner_.load() == std::this_thread::get_id();
}

void VkContext::freeRawStaging() {
    for (const RawStaging& s : batchRawStaging_) {
        vkDestroyBuffer(device, s.buffer, nullptr);
        vkFreeMemory(device, s.memory, nullptr);
    }
    batchRawStaging_.clear();
}

} // namespace rendering
} // namespace wowee
