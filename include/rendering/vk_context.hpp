#pragma once

#include <algorithm>

#include "rendering/vk_utils.hpp"
#include "rendering/surface_lifecycle.hpp"
#include "rendering/rt_capability.hpp"
#include "rendering/frame_generation.hpp"
#include <vulkan/vulkan.h>
#include <vk_mem_alloc.h>
#include <VkBootstrap.h>
#include <SDL3/SDL.h>
#include <vector>
#include <functional>
#include <cstdint>
#include <unordered_map>
#include <mutex>
#include <atomic>
#include <memory>
#include <thread>

struct ImDrawData;

namespace wowee {
namespace rendering {

// Queue access. A VkQueue is externally synchronised, and vkDeviceWaitIdle
// counts as access to every queue of the device: these take one process-wide
// lock around the call alone, so the main thread's frame and the other
// threads' uploads never enter a queue together. Anything that submits,
// presents or waits a queue or the device idle goes through them.
std::mutex& queueAccessMutex();
VkResult queueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence);
VkResult queuePresent(VkQueue queue, const VkPresentInfoKHR* info);
VkResult deviceWaitIdle(VkDevice device);
/// ImGui's pending texture uploads for this draw data, each under the queue
/// lock - called before ImGui_ImplVulkan_RenderDrawData, which would
/// otherwise submit them itself, unlocked.
void updateImGuiTextures(ImDrawData* drawData);

namespace detail {
struct ImmediateSlot;
struct ImmediateRegistry;
}  // namespace detail


static constexpr uint32_t MAX_FRAMES_IN_FLIGHT = 2;

struct FrameData {
    VkCommandPool commandPool = VK_NULL_HANDLE;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    /// Submitted ahead of commandBuffer, in the same batch. It holds what
    /// the frame opens with - the timestamp reset, the first mark, the upload
    /// barrier - and then whatever the renderer records into it from another
    /// thread while the main thread records commandBuffer: the shadow pass,
    /// which everything in commandBuffer reads. Its own pool, because one
    /// pool's buffers may not be recorded from two threads at once.
    VkCommandPool prologuePool = VK_NULL_HANDLE;
    VkCommandBuffer prologueBuffer = VK_NULL_HANDLE;
    /// Signalled by this slot's submit. Unused when the timeline is available.
    VkFence inFlightFence = VK_NULL_HANDLE;
    /// The timeline value this slot's last submit signals. Reaching it means
    /// the GPU is done with the slot. Zero is "never submitted", which the
    /// timeline starts at, so the first wait on each slot returns immediately
    /// -- the same reason the fences are created VK_FENCE_CREATE_SIGNALED_BIT.
    uint64_t timelineValue = 0;
};

class VkContext {
public:
    /// Put frame synchronisation back to the state it starts in.
    ///
    /// After the swapchain and every pipeline are rebuilt, the frame slots are
    /// left mid-cycle: a fence may be unsignalled with no submit coming, and
    /// the slot index points partway through the ring. The next frame then
    /// resets a fence and re-records a command buffer that the GPU has not
    /// finished with, which validation reports as VUID-vkResetFences-01123
    /// and VUID-vkBeginCommandBuffer-00049 and the driver answers by losing
    /// the device.
    ///
    /// Waits for the device, signals every fence, and starts again at slot
    /// zero. Only safe between frames, which is where the rebuild happens.
    void resetFrameSyncState();

    /// Which incarnation of the UI textures is current. Anything holding a
    /// descriptor set from uploadImGuiTexture caches this alongside it and
    /// drops the cache when it moves, because those sets are this context's to
    /// free and are not valid across the free.
    ///
    /// Counted against the destruction rather than against an ImGui backend
    /// restart, which is what it used to key on: the restart was removed, its
    /// only caller went with it, and the check downstream quietly became dead
    /// code that never fired.
    [[nodiscard]] uint32_t uiTextureGeneration() const { return uiTextureGeneration_; }

    VkContext() = default;
    ~VkContext();

    VkContext(const VkContext&) = delete;
    VkContext& operator=(const VkContext&) = delete;

    [[nodiscard]] bool initialize(SDL_Window* window);
    void shutdown();

    // Swapchain management
    /// False without touching anything - the old swapchain and every target
    /// sized from it stay as they were - when the surface has no area to
    /// build at (see surfaceHasArea). The swapchain stays dirty, so the
    /// first frame that has a window again rebuilds it.
    [[nodiscard]] bool recreateSwapchain(int width, int height);

    /// Whether the surface can hold a swapchain at all.
    ///
    /// A minimised window on Windows reports a current extent of 0x0, and so
    /// can one that something has hidden for a moment. vk-bootstrap takes that
    /// extent over the size it is asked for, so a rebuild then builds a 0x0
    /// swapchain and every image sized from it fails to create.
    [[nodiscard]] bool surfaceHasArea() const;

    /// Gives up the swapchain and the surface.
    ///
    /// Android destroys the native window under a backgrounded activity, and
    /// every handle derived from it dies with it. Rendering to them afterwards
    /// is what left the client on a black screen that never came back.
    void releaseSurface();

    /// Builds the surface again against the window's current native window.
    /// The swapchain is left dirty, for the renderer's own rebuild path.
    [[nodiscard]] bool restoreSurface();

    /// The app leaving the foreground and coming back - SDL's
    /// WILL/DID_ENTER_BACKGROUND and DID_ENTER_FOREGROUND. Leaving releases the
    /// surface at once; coming back rebuilds it if the native window is there
    /// already, and syncSurface keeps trying each frame if it is not.
    void enterBackground(const char* why);
    void enterForeground(const char* why);

    /// Carries out whatever SurfaceLifecycle says is due: a release after the
    /// app went away or the driver reported VK_ERROR_SURFACE_LOST_KHR, or a
    /// restore once it is back with a native window. Cheap when there is
    /// nothing to do, and called before every frame by every path that draws
    /// one. Answers canRender().
    bool syncSurface();

    /// Whether a frame can be drawn at all: a live surface, in the
    /// foreground, on a device that is still there.
    [[nodiscard]] bool canRender() const { return lifecycle_.canRender() && !deviceLost_; }
    [[nodiscard]] bool inBackground() const { return lifecycle_.inBackground(); }

    /// True between a release and a restore, when there is nothing to draw to.
    [[nodiscard]] bool isSurfaceLost() const { return !lifecycle_.surfaceLive(); }

    /// Counts successful swapchain rebuilds. Anything holding views of the
    /// swapchain or targets sized from it - the renderer's water, post-process
    /// and HiZ resources, and the descriptor sets that point at them -
    /// compares this against the value it was built for, so a rebuild made by
    /// someone else (the loading screen, a resume) is not missed.
    [[nodiscard]] uint64_t swapchainGeneration() const { return swapchainGeneration_; }

    // Frame operations
    VkCommandBuffer beginFrame(uint32_t& imageIndex);
    void endFrame(VkCommandBuffer cmd, uint32_t imageIndex);
    /// Ends a frame whose recording was given up part way (out of memory in
    /// the middle of it): whatever the frame and its prologue hold - a pass
    /// left open, half a scene - is thrown away, and an empty frame that only
    /// hands the acquired image back for presenting is submitted in its
    /// place, so the image, the acquire semaphore and the frame's timeline
    /// value move on as after any other frame.
    void endAbandonedFrame(VkCommandBuffer cmd, uint32_t imageIndex);
    /// The current frame's prologue (FrameData::prologueBuffer), recording
    /// from beginFrame until endFrame ends it and submits it ahead of the
    /// frame's own buffer. What is recorded into it executes before anything
    /// in that buffer, whenever in the frame it was recorded. A thread that
    /// records into it has to be done before endFrame.
    [[nodiscard]] VkCommandBuffer getFramePrologue() const { return frames[currentFrame].prologueBuffer; }

    /// A second window presented by this frame, recorded into its command buffer.
    ///
    /// The frame is one submit and one fence, and everything that is ringed per
    /// frame - deferred destruction, per-frame descriptor sets, query pools -
    /// relies on that. A second window drawn into the same command buffer is
    /// covered by the same fence, so none of it needs to know the window is
    /// there: the submit waits on its image as well as the main one, signals
    /// its semaphore as well, and endFrame presents it after the main image.
    /// Valid for the frame it is added in; endFrame consumes it.
    struct ExtraPresent {
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        uint32_t imageIndex = 0;
        VkSemaphore acquired = VK_NULL_HANDLE;   ///< signalled by its acquire
        VkSemaphore rendered = VK_NULL_HANDLE;   ///< signalled by the submit
        /// What the present answered, or VK_NOT_READY when the frame's submit
        /// failed and it was never presented.
        std::function<void(VkResult)> onResult;
    };
    void addExtraPresent(ExtraPresent present);
    /// Counts resetFrameSyncState calls. A window with semaphores of its own
    /// remakes them when this moves: the reset exists because a failed submit
    /// leaves semaphores signalled, and that is true of every window's.
    [[nodiscard]] uint64_t syncResetGeneration() const { return syncResetGeneration_; }

    // Single-time command buffer helpers
    VkCommandBuffer beginSingleTimeCommands();
    void endSingleTimeCommands(VkCommandBuffer cmd);

    // Immediate submit for one-off GPU work (descriptor pool creation, etc.)
    void immediateSubmit(std::function<void(VkCommandBuffer cmd)>&& function);

    // Batch upload mode: records multiple upload commands into a single
    // command buffer, then submits with ONE fence wait instead of one per upload.
    void beginUploadBatch();
    /// Opens the batch command buffer on first record, so a batch that
    /// nothing writes to never allocates one.
    void ensureBatchCmd();
    void endUploadBatch();       // Async: submits but does NOT wait for fence
    void endUploadBatchSync();   // Sync: submits and waits (for load screens)
    /// Whether an upload batch is open on the calling thread: only the thread
    /// that opened one records into it.
    [[nodiscard]] bool isInUploadBatch() const;
    /// Hands a plainly-allocated staging buffer to the current batch, which
    /// frees it once its copies have actually run.
    void deferRawStagingCleanup(VkBuffer buffer, VkDeviceMemory memory);
    void freeRawStaging();
    void deferStagingCleanup(AllocatedBuffer staging);
    /// For /mem: staging buffers the upload batches still hold (the one being
    /// built and those in flight), how many batches are in flight, and how
    /// many deferred destructions are queued across the frame slots.
    struct UploadStats {
        uint64_t stagingBytes = 0;
        size_t stagingBuffers = 0;
        size_t batchesInFlight = 0;
        size_t deferredCleanups = 0;
    };
    [[nodiscard]] UploadStats uploadStats() const;
    /// Write the allocator's detailed statistics (every allocation, with its
    /// size and usage) to a JSON file, for /mem dump. Returns the path, or
    /// empty when it could not be written.
    std::string dumpAllocatorJson() const;
    void pollUploadBatches();    // Check completed async uploads, free staging buffers
    void waitAllUploads();       // Block until all in-flight uploads complete
    /// beginFrame's GPU waits, and what the frames waited on carried when
    /// they were long (frame_gpu_ledger.hpp).
    void noteFrameGpuWait(int frameNo, double fenceWaitMs, double uploadWaitMs);

    // Defer resource destruction until it is safe with multiple frames in flight.
    //
    // This queues work to run after the fence for the *current frame slot* has
    // signaled the next time we enter beginFrame() for that slot (i.e. after
    // MAX_FRAMES_IN_FLIGHT submissions). Use this for resources that may still
    // be referenced by command buffers submitted in the previous frame(s),
    // such as descriptor sets and buffers freed during streaming/unload.
    void deferAfterFrameFence(std::function<void()>&& fn);
    // Like deferAfterFrameFence, but waits until ALL in-flight frame slots have
    // been fenced - safe for shared resources bound by multiple frames' command
    // buffers (material descriptor sets, vertex/index buffers, etc.).
    void deferAfterAllFrameFences(std::function<void()>&& fn);

    // Accessors
    [[nodiscard]] VkInstance getInstance() const { return instance; }
    [[nodiscard]] VkPhysicalDevice getPhysicalDevice() const { return physicalDevice; }
    [[nodiscard]] VkDevice getDevice() const { return device; }
    [[nodiscard]] uint32_t getGpuVendorId() const { return gpuVendorId_; }
    [[nodiscard]] const char* getGpuName() const { return gpuName_; }
    [[nodiscard]] bool isAmdGpu() const { return gpuVendorId_ == 0x1002; }
    [[nodiscard]] bool isNvidiaGpu() const { return gpuVendorId_ == 0x10DE; }
    [[nodiscard]] VkQueue getGraphicsQueue() const { return graphicsQueue; }
    [[nodiscard]] uint32_t getGraphicsQueueFamily() const { return graphicsQueueFamily; }
    /// The family every present goes to, a second window's included.
    [[nodiscard]] uint32_t getPresentQueueFamily() const { return presentQueueFamily; }

    // ---- GPU timing ------------------------------------------------------
    //
    // The CPU stage timings say where the *frame* goes and cannot see where the
    // GPU does. A profile showing beginFrame and endFrame taking 45% of a
    // 25ms frame is the CPU blocking on the GPU, and says nothing at all about
    // which pass the GPU spent it in - which is the number that matters once
    // the client is GPU bound, as it measurably is.
    //
    // Markers rather than nested zones: the passes run one after another, so
    // the cost of each is the gap between its mark and the next. Names are
    // string literals held by pointer, never copied - this is per pass per
    // frame and must not allocate.
    /// Record a point in the frame. Does nothing when the device or the queue
    /// cannot timestamp, which is checked once at device selection.
    void gpuMark(VkCommandBuffer cmd, const char* label);
    [[nodiscard]] bool gpuTimingSupported() const { return gpuTimingSupported_; }

    // Marks recorded into secondary command buffers.
    //
    // A pass recorded on a worker thread cannot be marked from the primary:
    // the scene pass is begun with SECONDARY_COMMAND_BUFFERS contents, inside
    // which vkCmdExecuteCommands is the only command the primary may record.
    // The secondary writes its own timestamp instead. Workers record in no
    // particular order, so the main thread reserves the query indices up front
    // in the order the secondaries will execute, and each worker writes into
    // the indices it was handed. Indices then read back in execution order, and
    // the gap between consecutive marks is still the cost of what lies between.
    static constexpr uint32_t kNoGpuMark = UINT32_MAX;
    /// `count` consecutive indices, or kNoGpuMark when nothing is recorded this
    /// frame - timestamps are written only while the frame profiler or
    /// WOWEE_FRAME_PROFILE wants them. Main thread, in execution order
    /// relative to gpuMark.
    uint32_t gpuReserveMarks(uint32_t count);
    /// Writes a reserved index. Any thread; each index from one thread only.
    /// An index that is never written is skipped at readback.
    void gpuMarkAt(VkCommandBuffer cmd, uint32_t index, const char* label);
    /// A named point the driver reports as the last one each queue reached
    /// when the device is lost. Nothing without
    /// VK_NV_device_diagnostic_checkpoints, which is NVIDIA - where every
    /// device loss on record has been. The label must be a string literal:
    /// the driver hands the pointer back, not a copy.
    void checkpoint(VkCommandBuffer cmd, const char* label);
    /// Records that the device is gone and says why, once: the operation that
    /// first saw VK_ERROR_DEVICE_LOST, then what the driver can add - the last
    /// checkpoint each queue reached, and the faulting address and its kind
    /// from VK_EXT_device_fault. Every other result is ignored, so callers
    /// hand it whatever they got back.
    void noteDeviceLost(const char* where, VkResult result);
    /// vkDeviceWaitIdle that names its caller when it fails. Three of these
    /// sat unchecked on the way into the world, so a device already lost
    /// during the load surfaced a frame later as the frame's own submit.
    VkResult waitIdle(const char* where);
    [[nodiscard]] bool robustBufferAccessEnabled() const { return robustBufferAccessSupported_; }
    /// Acceleration structures, ray queries and buffer device addresses are all
    /// enabled. False on MoltenVK, which exposes none of them; the ray traced
    /// lighting then uses its compute-shader tracer instead.
    [[nodiscard]] bool hardwareRayQueryEnabled() const { return hardwareRayQuery_; }
    /// What the device reported for the ray traced lighting, gathered once
    /// when it was chosen (rt_capability.hpp).
    [[nodiscard]] const rt_capability::Input& rtCapabilityInput() const { return rtCapabilityInput_; }
    /// Whether the ray traced lighting can run at the current sample count,
    /// and what the device lacks if not.
    [[nodiscard]] rt_capability::Result rtCapability() const {
        return rt_capability::evaluate(rtCapabilityInput_, static_cast<uint32_t>(msaaSamples_));
    }
    /// The last completed frame's marks, as (label, milliseconds since the
    /// previous mark). Empty until a frame has come round and been read back.
    [[nodiscard]] const std::vector<std::pair<const char*, double>>&
        gpuTimings() const { return gpuTimings_; }
    [[nodiscard]] bool hasDedicatedTransferQueue() const { return hasDedicatedTransfer_; }
    [[nodiscard]] VmaAllocator getAllocator() const { return allocator; }
    [[nodiscard]] bool memoryBudgetSupported() const { return memoryBudgetSupported_; }
    [[nodiscard]] VkSurfaceKHR getSurface() const { return surface; }
    [[nodiscard]] VkPipelineCache getPipelineCache() const { return pipelineCache_; }

    [[nodiscard]] VkSwapchainKHR getSwapchain() const { return swapchain; }
    [[nodiscard]] VkFormat getSwapchainFormat() const { return swapchainFormat; }
    [[nodiscard]] VkExtent2D getSwapchainExtent() const { return swapchainExtent; }
    [[nodiscard]] const std::vector<VkImageView>& getSwapchainImageViews() const { return swapchainImageViews; }
    [[nodiscard]] const std::vector<VkImage>& getSwapchainImages() const { return swapchainImages; }
    [[nodiscard]] uint32_t getSwapchainImageCount() const { return static_cast<uint32_t>(swapchainImages.size()); }

    [[nodiscard]] uint32_t getCurrentFrame() const { return currentFrame; }
    [[nodiscard]] const FrameData& getCurrentFrameData() const { return frames[currentFrame]; }

    // For ImGui
    [[nodiscard]] VkRenderPass getImGuiRenderPass() const { return imguiRenderPass; }
    /// Called before the scene's passes are destroyed, to be made again or for
    /// good: whoever compiles a pipeline against them on a thread of its own
    /// waits for it there.
    void setBeforePassesDestroyed(std::function<void()> fn) { beforePassesDestroyed_ = std::move(fn); }
    // Single-sampled, colour-only pass that loads the swapchain. The UI draws
    // here, after the scene has resolved and after water refraction has copied
    // it, so the capture never contains the UI.
    [[nodiscard]] VkRenderPass getOverlayRenderPass() const { return overlayRenderPass; }
    // The same pass but clearing, for screens that draw the UI with no scene
    // behind it. Shares getOverlayFramebuffers().
    [[nodiscard]] VkRenderPass getOverlayClearRenderPass() const { return overlayClearRenderPass; }
    [[nodiscard]] const std::vector<VkFramebuffer>& getOverlayFramebuffers() const { return overlayFramebuffers; }
    // Compatible with getImGuiRenderPass(), but loads the scene instead of
    // clearing it, so drawing can continue into the same framebuffer after the
    // pass has been closed for a copy. Null under MSAA.
    [[nodiscard]] VkRenderPass getSceneContinueRenderPass() const { return sceneContinueRenderPass; }
    /// The ray traced lighting's opaque phase: the scene's colour and depth at
    /// its sample count, plus the two G-buffer targets (kGbufferFormat),
    /// stored for the trace and the apply pass. Null where the lighting cannot
    /// run (createDeferredScenePasses).
    [[nodiscard]] VkRenderPass getGbufferRenderPass() const { return gbufferRenderPass_; }
    /// The pass the scene resumes in after the G-buffer pass, compatible with
    /// getImGuiRenderPass() and begun on its framebuffers: it loads the colour
    /// and depth, and under MSAA resolves at its end.
    [[nodiscard]] VkRenderPass getSceneResumeRenderPass() const {
        return msaaSamples_ > VK_SAMPLE_COUNT_1_BIT ? sceneResumeMsaaRenderPass_ : sceneContinueRenderPass;
    }
    /// The multisampled scene closed under the water and carried on, all three
    /// compatible with getImGuiRenderPass() on its framebuffers (Renderer::
    /// cutSceneForWater). Open begins a frame's scene and Resume takes it up after
    /// the G-buffer pass, both keeping the colour for Close, which loads it, draws
    /// the water and all that follows it, and resolves. Null without MSAA.
    [[nodiscard]] VkRenderPass getSceneCutOpenRenderPass() const { return sceneCutOpenRenderPass_; }
    [[nodiscard]] VkRenderPass getSceneCutResumeRenderPass() const { return sceneCutResumeRenderPass_; }
    [[nodiscard]] VkRenderPass getSceneCutCloseRenderPass() const { return sceneCutCloseRenderPass_; }
    static constexpr VkFormat kGbufferFormat = VK_FORMAT_R16G16B16A16_UNORM;
    [[nodiscard]] bool isSampleRateShadingSupported() const { return sampleRateShadingSupported_; }
    /// Whether the RT scene's set may be written after it is bound.
    [[nodiscard]] bool rtSetUpdateAfterBind() const { return rtSetUpdateAfterBind_; }
    [[nodiscard]] VkDescriptorPool getImGuiDescriptorPool() const { return imguiDescriptorPool; }
    [[nodiscard]] const std::vector<VkFramebuffer>& getSwapchainFramebuffers() const { return swapchainFramebuffers; }

    [[nodiscard]] bool isSwapchainDirty() const { return swapchainDirty; }
    void markSwapchainDirty() { swapchainDirty = true; }

    // VSync (present mode)
    [[nodiscard]] bool isVsyncEnabled() const { return vsync_; }
    void setVsync(bool enabled) { vsync_ = enabled; }

    // ---- FSR 3 frame generation (frame_generation.hpp) ----
    /// Asks for AMD's frame generation swap chain, from the next swapchain
    /// rebuild on (it marks the swapchain dirty). Where it cannot be made the
    /// ordinary swapchain is made instead and the reason kept.
    void setFrameGenerationWanted(bool wanted);
    [[nodiscard]] bool frameGenerationWanted() const { return frameGenerationWanted_; }
    /// Whether the swapchain is AMD's now.
    [[nodiscard]] bool frameGenerationLive() const { return frameGeneration_.live(); }
    /// Why it cannot run here; empty where it can.
    [[nodiscard]] std::string frameGenerationUnavailableReason(bool german = false) const;
    [[nodiscard]] FrameGeneration& frameGeneration() { return frameGeneration_; }
    [[nodiscard]] const FrameGeneration& frameGeneration() const { return frameGeneration_; }
    /// While it is live: the interface's own image at the swapchain's size and
    /// format, which the swap chain lays over every frame it shows. Begun with
    /// frameGenerationUiPass(false), which clears it to nothing, the interface
    /// drawn premultiplied; (true) loads it, to draw more. Both leave it
    /// SHADER_READ_ONLY_OPTIMAL and are compatible with the overlay pass.
    [[nodiscard]] VkRenderPass frameGenerationUiPass(bool load) const { return load ? fgUiLoadPass_ : fgUiClearPass_; }
    [[nodiscard]] VkFramebuffer frameGenerationUiFramebuffer() const { return fgUiFramebuffer_; }
    [[nodiscard]] VkImage frameGenerationUiImage() const { return fgUiImage_; }
    [[nodiscard]] VkImageView frameGenerationUiView() const { return fgUiView_; }
    /// Said by whoever drew this frame's interface into the image: a frame
    /// without (a loading screen's) has none laid over it.
    void noteFrameGenerationUiDrawn() { fgUiDrawn_ = true; }
    /// Around each pass into the interface's image: beforeDrawing after its
    /// last readers, else for its next ones (the passes carry only the
    /// overlay pass's dependency, to stay compatible with its pipelines).
    void frameGenerationUiBarrier(VkCommandBuffer cmd, bool beforeDrawing) const;
    /// The swap chain image under frame generation: handOver true at the end
    /// of the frame, into the layout AMD's swap chain reads it in
    /// (SHADER_READ_ONLY_OPTIMAL); false at its start, back to PRESENT_SRC_KHR.
    void frameGenerationImageBarrier(VkCommandBuffer cmd, VkImage image, bool handOver) const;
    /// The frame as the player sees it, for a screenshot or a recording: the
    /// backbuffer copied here and the interface laid over it, in the overlay
    /// pass's layout (PRESENT_SRC_KHR) and framebuffer.
    [[nodiscard]] VkImage frameGenerationCaptureImage() const { return fgCaptureImage_; }
    [[nodiscard]] VkFramebuffer frameGenerationCaptureFramebuffer() const { return fgCaptureFramebuffer_; }
    /// The frame without the names over heads, for the swap chain to make the
    /// in-between frames from (its HUD-less colour): the frame copied here
    /// before the names are drawn into it and the screen effects then drawn
    /// over it as over the frame. In the overlay pass's layout
    /// (PRESENT_SRC_KHR) and framebuffer while it is drawn; handed over
    /// SHADER_READ_ONLY_OPTIMAL with noteFrameGenerationHudlessDrawn.
    [[nodiscard]] VkImage frameGenerationHudlessImage() const { return fgHudlessImage_; }
    [[nodiscard]] VkFramebuffer frameGenerationHudlessFramebuffer() const { return fgHudlessFramebuffer_; }
    void noteFrameGenerationHudlessDrawn() { fgHudlessDrawn_ = true; }

    [[nodiscard]] bool isDeviceLost() const { return deviceLost_; }

    /// Whether a device could be built now: in the foreground, with a native
    /// window to make the surface on. Asked before rebuildAfterDeviceLoss.
    [[nodiscard]] bool canRebuildDevice() const {
        return !lifecycle_.inBackground() && nativeWindowPresent();
    }

    /// After VK_ERROR_DEVICE_LOST: destroys the instance, the device and
    /// everything this context made from them, and builds them again on the
    /// same window, as initialize does.
    ///
    /// Everything else made on the old device - every renderer's pipelines,
    /// buffers, images and descriptor sets, and the UI backend's - has to be
    /// released first; see Application::recoverFromDeviceLoss. This object
    /// stays where it is, so the pointers to it held all over the client stay
    /// good. A failure leaves the context torn down and still lost, and it can
    /// be asked again.
    [[nodiscard]] bool rebuildAfterDeviceLoss();
    /// Takes the device for lost without the driver saying so, for
    /// WOWEE_SIMULATE_DEVICE_LOSS: the whole rebuild runs as it would after a
    /// real loss, on a machine whose driver never loses one.
    void simulateDeviceLoss();

    // MSAA
    [[nodiscard]] VkSampleCountFlagBits getMsaaSamples() const { return msaaSamples_; }
    void setMsaaSamples(VkSampleCountFlagBits samples);
    [[nodiscard]] VkSampleCountFlagBits getMaxUsableSampleCount() const;
    [[nodiscard]] VkImage getDepthImage() const { return depthImage; }
    [[nodiscard]] VkImage getDepthCopySourceImage() const {
        return (depthResolveImage != VK_NULL_HANDLE) ? depthResolveImage : depthImage;
    }
    [[nodiscard]] bool isDepthCopySourceMsaa() const {
        return (depthResolveImage == VK_NULL_HANDLE) && (msaaSamples_ > VK_SAMPLE_COUNT_1_BIT);
    }
    [[nodiscard]] VkFormat getDepthFormat() const { return depthFormat; }
    [[nodiscard]] VkImageView getDepthResolveImageView() const { return depthResolveImageView; }
    /// Whether the device can resolve a multisampled depth attachment in the
    /// render pass. Decided at device selection; the view above exists only
    /// while MSAA is on, so this is the question to ask before turning it on.
    [[nodiscard]] bool isDepthResolveSupported() const { return depthResolveSupported_; }
    /// Whether the device was created with everything XeSS asked for
    /// (XessRuntime). False on a build or machine without it; the reason is
    /// XessRuntime::get().unavailableReason().
    [[nodiscard]] bool isXessDeviceReady() const { return xessDeviceReady_; }
    [[nodiscard]] VkImageView getDepthImageView() const { return depthImageView; }
    /// The multisampled colour the swapchain's scene pass draws into under MSAA.
    [[nodiscard]] VkImageView getMsaaColorImageView() const { return msaaColorView_; }

    // Sampler cache: returns a shared VkSampler matching the given create info.
    // Callers must NOT destroy the returned sampler - it is owned by VkContext.
    // Automatically clamps anisotropy if the device doesn't support it.
    VkSampler getOrCreateSampler(const VkSamplerCreateInfo& info);

    // Whether the physical device supports sampler anisotropy.
    [[nodiscard]] bool isSamplerAnisotropySupported() const { return samplerAnisotropySupported_; }
    /// False on hardware without fillModeNonSolid, where a VK_POLYGON_MODE_LINE
    /// pipeline cannot be built and the wireframe views are unavailable.
    [[nodiscard]] bool isWireframeSupported() const { return fillModeNonSolidSupported_; }
    [[nodiscard]] bool isMultiDrawIndirectSupported() const { return multiDrawIndirectSupported_; }
    /// Whether the device has (and was given) tessellation shaders: the
    /// tessellated water's (WaterRenderer). Without, the water is drawn from
    /// its grid as it is.
    [[nodiscard]] bool isTessellationSupported() const { return tessellationShaderSupported_; }
    /// Whether an occlusion query may be asked for an exact sample count.
    [[nodiscard]] bool isOcclusionQueryPreciseSupported() const { return occlusionQueryPreciseSupported_; }
    [[nodiscard]] uint32_t getMaxDrawIndirectCount() const { return maxDrawIndirectCount_; }
    /// Whether shaders may read and write storage images that declare no
    /// format (shaderStorageImageRead/WriteWithoutFormat), which FSR 3.1's do.
    [[nodiscard]] bool areStorageImagesWithoutFormatEnabled() const { return storageImagesWithoutFormat_; }
    /// Whether the device was created with shaderFloat16 and shaderInt16:
    /// what FSR 3.1's 16-bit shader permutations use (Fsr3Upscaler).
    [[nodiscard]] bool areHalfPrecisionShadersEnabled() const {
        return shaderFloat16Enabled_ && shaderInt16Enabled_;
    }
    /// The instance's Vulkan version (VK_API_VERSION_1_x).
    [[nodiscard]] uint32_t getInstanceApiVersion() const { return instanceApiVersion_; }
    /// False on hardware without textureCompressionBC, where a DXT BLP has to
    /// be unpacked to RGBA8 before the GPU can sample it.
    [[nodiscard]] bool isBlockCompressionSupported() const {
        return blockCompressionSupported_;
    }

    /// Whether barriers can be recorded as VkDependencyInfo. False means the
    /// same barriers still record, through the legacy entry point.
    [[nodiscard]] bool isSynchronization2Supported() const { return synchronization2Supported_; }
    /// Whether passes may be recorded with vkCmdBeginRendering rather than a
    /// VkRenderPass. Core at the 1.3 this build requires, so false here means
    /// a driver that reports a version it does not implement.
    [[nodiscard]] bool isDynamicRenderingSupported() const { return dynamicRenderingSupported_; }
    /// Whether the passes that have been converted should actually record
    /// with vkCmdBeginRendering this run.
    ///
    /// Support is not the whole question: WOWEE_VK_NO_DYNAMIC_RENDERING=1
    /// keeps them on their render passes, which is how the two are compared
    /// on a driver that renders one of them wrong. Both halves of a pass have
    /// to ask this and agree - a pipeline built against a VkRenderPass cannot
    /// be bound inside a vkCmdBeginRendering scope, and the reverse is just
    /// as invalid - so it is one answer rather than a decision made twice.
    [[nodiscard]] bool useDynamicRendering() const;
    [[nodiscard]] PFN_vkCmdPipelineBarrier2KHR cmdPipelineBarrier2Fn() const { return cmdPipelineBarrier2_; }

    /// Whether a texture can be uploaded without a staging buffer.
    [[nodiscard]] bool isHostImageCopySupported() const { return hostImageCopySupported_; }
    /// Whether a sampled single-level image in this format can take host
    /// image copy. Asked once per format and remembered.
    [[nodiscard]] bool canHostCopyFormat(VkFormat format);
    /// Stops host copy for a format the driver accepted on paper and then
    /// refused to create.
    void markHostCopyFormatUnusable(VkFormat format);
    [[nodiscard]] PFN_vkCopyMemoryToImageEXT copyMemoryToImageFn() const { return copyMemoryToImage_; }
    [[nodiscard]] PFN_vkTransitionImageLayoutEXT transitionImageLayoutHostFn() const {
        return transitionImageLayoutHost_;
    }

    /// A ceiling on every sampler's anisotropy - the game's Texture Filtering.
    ///
    /// Applied where samplers are made rather than by rebuilding the ones that
    /// exist, because the shipped panel marks this setting gameRestart: the
    /// original client did not apply it live either, and says so in the
    /// control's own tooltip. Textures loaded after it changes take the new
    /// value; the rest follow on the next run.
    void setAnisotropyLimit(float limit) {
        anisotropyLimit_ = std::clamp(limit, 1.0f, 16.0f);
    }
    [[nodiscard]] float anisotropyLimit() const { return anisotropyLimit_; }

    // Global sampler cache accessor (set during VkContext::initialize, cleared on shutdown).
    // Used by VkTexture and other code that only has a VkDevice handle.
    static VkContext* globalInstance() { return sInstance_; }

    // UI texture upload: creates a Vulkan texture from RGBA data and returns
    // a VkDescriptorSet suitable for use as ImTextureID.
    // The caller does NOT need to free the result - resources are tracked and
    // cleaned up when the VkContext is destroyed.
    /// `repeatU`, `repeatV`: past its edges across and down the image goes on
    /// from its other side, rather than its last pixel.
    VkDescriptorSet uploadImGuiTexture(const uint8_t* rgba, int width, int height, bool repeatU = false,
                                       bool repeatV = false);
    /// The UI textures held and their device memory - allocated directly, not
    /// through the allocator, so no Vulkan heap row of /mem's counts them.
    [[nodiscard]] size_t uiTextureCount() const { return uiTextures_.size(); }
    [[nodiscard]] VkDeviceSize uiTextureBytes() const { return uiTextureBytes_; }
    /// The shared scene targets' memory, for /mem: the depth buffer, the MSAA
    /// colour image and the depth resolve image (0 for any not held).
    struct SceneTargetBytes {
        VkDeviceSize depth = 0, msaaColor = 0, depthResolve = 0;
    };
    [[nodiscard]] SceneTargetBytes sceneTargetBytes() const;

public:
    /// Writes the pipeline cache to its file (also done at shutdown, and on
    /// a phone when the app goes to the background). No-op without a cache.
    void savePipelineCache();

private:
    bool createInstance(SDL_Window* window);
    bool createSurface(SDL_Window* window);
    bool selectPhysicalDevice();
    void reportUnsuitableDevices() const;
    bool createLogicalDevice();
    /// Enables the device extensions and core/extension features XeSS asks
    /// for, all of them or none (XessRuntime says why); the 1.1/1.2 fields
    /// it wants are left in `v11`/`v12` to be merged into the device's own.
    bool enableXessRequirements(VkPhysicalDeviceVulkan11Features& v11, VkPhysicalDeviceVulkan12Features& v12);
    bool createAllocator();
    /// The host-write pool on a small device-local host-visible heap (the BAR
    /// window), when the GPU has one (vk_utils.hpp HostWritePool).
    void createHostWritePool();
    bool createSwapchain(int width, int height);
    void destroySwapchain();
    bool createCommandPools();
    bool createSyncObjects();
    bool createPipelineCache();
    /// Depth buffer, MSAA images, the main render pass and the swapchain
    /// framebuffers: everything that depends on the swapchain's size and
    /// sample count.
    ///
    /// Built once at startup and again on every resize, and the two used to
    /// be separate copies of the same two hundred and sixty lines. `verb` is
    /// only the word in the failure messages, so a log still says which of
    /// the two was running.
    bool createSwapchainRenderTargets(const char* verb);

    bool createImGuiResources();
    void destroyImGuiResources();

    // vk-bootstrap objects (kept alive for swapchain recreation etc.)
    vkb::Instance vkbInstance_;
    vkb::PhysicalDevice vkbPhysicalDevice_;

    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT debugMessenger = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VmaAllocator allocator = VK_NULL_HANDLE;

    // Pipeline cache (persisted to disk for faster startup)
    VkPipelineCache pipelineCache_ = VK_NULL_HANDLE;
    uint32_t gpuVendorId_ = 0;
    char gpuName_[256] = {};

    VkQueue graphicsQueue = VK_NULL_HANDLE;
    VkQueue presentQueue = VK_NULL_HANDLE;
    uint32_t graphicsQueueFamily = 0;

    /// One pool per frame slot, read back when that slot comes round again -
    /// by then its fence has been waited on, so the results are ready and the
    /// read never blocks.
    /// Room for every cascade, the scene secondaries' sub-passes and the post
    /// chain with some to spare; a timestamp query costs a few bytes.
    static constexpr uint32_t kMaxGpuMarks = 128;
    VkQueryPool gpuQueryPools_[MAX_FRAMES_IN_FLIGHT]{};
    const char* gpuMarkLabels_[MAX_FRAMES_IN_FLIGHT][kMaxGpuMarks]{};
    uint32_t gpuMarkCount_[MAX_FRAMES_IN_FLIGHT]{};
    /// Whether this slot has been written since the pool was last reset, so a
    /// slot that has never run is not read back as garbage.
    bool gpuMarksPending_[MAX_FRAMES_IN_FLIGHT]{};
    std::vector<std::pair<const char*, double>> gpuTimings_;
    float timestampPeriodNs_ = 0.0f;
    bool gpuTimingSupported_ = false;
    /// WOWEE_FRAME_PROFILE keeps its ten-second GPU breakdown with the
    /// profiler itself off.
    bool gpuTimingForStageReport_ = false;
    void createGpuQueryPools();
    void readGpuTimings(uint32_t slot);
    uint32_t presentQueueFamily = 0;

    // Dedicated transfer queue (second queue from same graphics family)
    VkQueue transferQueue_ = VK_NULL_HANDLE;
    bool hasDedicatedTransfer_ = false;
    uint32_t graphicsQueueFamilyQueueCount_ = 1; // queried in selectPhysicalDevice

    // FSR 3 frame generation: its swap chain, its two queues of its own (the
    // graphics family's third and fourth), and the interface's image.
    FrameGeneration frameGeneration_;
    bool frameGenerationWanted_ = false;
    std::string frameGenerationError_;
    VkQueue fgPresentQueue_ = VK_NULL_HANDLE;
    VkQueue fgAcquireQueue_ = VK_NULL_HANDLE;
    VkImage fgUiImage_ = VK_NULL_HANDLE;
    VmaAllocation fgUiAlloc_ = VK_NULL_HANDLE;
    VkImageView fgUiView_ = VK_NULL_HANDLE;
    VkRenderPass fgUiClearPass_ = VK_NULL_HANDLE;
    VkRenderPass fgUiLoadPass_ = VK_NULL_HANDLE;
    VkFramebuffer fgUiFramebuffer_ = VK_NULL_HANDLE;
    VkImage fgCaptureImage_ = VK_NULL_HANDLE;
    VmaAllocation fgCaptureAlloc_ = VK_NULL_HANDLE;
    VkImageView fgCaptureView_ = VK_NULL_HANDLE;
    VkFramebuffer fgCaptureFramebuffer_ = VK_NULL_HANDLE;
    VkImage fgHudlessImage_ = VK_NULL_HANDLE;
    VmaAllocation fgHudlessAlloc_ = VK_NULL_HANDLE;
    VkImageView fgHudlessView_ = VK_NULL_HANDLE;
    VkFramebuffer fgHudlessFramebuffer_ = VK_NULL_HANDLE;
    bool fgHudlessDrawn_ = false;
    bool fgUiDrawn_ = false;
    /// AMD's swap chain in place of vk-bootstrap's, the old one gone first.
    bool createFrameGenerationSwapchain(int width, int height);
    bool createFrameGenerationTargets();
    void destroyFrameGenerationTargets();

    // Swapchain
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat swapchainFormat = VK_FORMAT_UNDEFINED;
    VkExtent2D swapchainExtent = {.width = 0, .height = 0};
    std::vector<VkImage> swapchainImages;
    std::vector<VkImageView> swapchainImageViews;
    std::vector<VkFramebuffer> swapchainFramebuffers;
    bool swapchainDirty = false;
    SurfaceLifecycle lifecycle_;
    /// The window the surface is built on, kept from initialize so the
    /// surface can be rebuilt without the caller having to hand it back.
    SDL_Window* sdlWindow_ = nullptr;
    uint64_t swapchainGeneration_ = 0;
    /// Whether the window has a native window behind it right now. Always on
    /// a desktop; on Android, only between surfaceCreated and surfaceDestroyed.
    [[nodiscard]] bool nativeWindowPresent() const;
    bool deviceLost_ = false;
    bool vsync_ = true;
    /// The vsync state the present-mode line last reported, so a rebuild
    /// that changes nothing says nothing. -1 until the first swapchain.
    int loggedPresentVsync_ = -1;

    // Per-frame resources
    FrameData frames[MAX_FRAMES_IN_FLIGHT];
    uint32_t currentFrame = 0;
    std::vector<ExtraPresent> extraPresents_;
    uint64_t syncResetGeneration_ = 0;

    /// One timeline semaphore across the whole frame ring, replacing the
    /// per-slot fences. VK_NULL_HANDLE when the device did not offer
    /// timelineSemaphore, in which case every path below falls back to the
    /// fences, which are still created either way.
    ///
    /// This does not touch the swapchain semaphores above it and cannot:
    /// vkAcquireNextImageKHR and vkQueuePresentKHR take binary semaphores
    /// only, so the acquire/renderFinished pair stays exactly as it is. The
    /// timeline replaces the CPU-side "is this slot free yet" question.
    bool timelineSemaphoreSupported_ = false;

    /// VK_KHR_synchronization2, detected rather than required. It is core in
    /// Vulkan 1.3, but MoltenVK advertises 1.2 and offers it as an extension,
    /// so asking for 1.3 would lose the platform this is developed on while
    /// the feature itself is right there. Every barrier goes through
    /// cmdPipelineBarrier2() in vk_utils, which lowers the dependency info
    /// back to a legacy vkCmdPipelineBarrier when this is false.
    bool synchronization2Supported_ = false;
    bool dynamicRenderingSupported_ = false;
    bool xessDeviceReady_ = false;
    /// Whether it came from core 1.3 rather than the extension. Decides which
    PFN_vkCmdPipelineBarrier2KHR cmdPipelineBarrier2_ = nullptr;

    /// VK_EXT_host_image_copy. When present, pixels go from host memory into
    /// the image directly - no staging buffer, no transfer submission, no
    /// barriers around the copy. Detected, so the staging path stays for
    /// devices without it.
    bool hostImageCopySupported_ = false;
    PFN_vkCopyMemoryToImageEXT copyMemoryToImage_ = nullptr;
    PFN_vkTransitionImageLayoutEXT transitionImageLayoutHost_ = nullptr;
    std::mutex hostCopyFormatMutex_;
    std::unordered_map<VkFormat, bool> hostCopyFormats_;

    /// Core robustBufferAccess, on wherever the device offers it. A buffer
    /// read past its descriptor's range returns zero instead of faulting,
    /// and a write is dropped. The one device loss this client has pinned
    /// down was exactly that read, in the M2 instance buffer; two more from
    /// the same reporter died the same way at the same moment without a
    /// cause the log could name. WOWEE_VK_NO_ROBUST_BUFFERS=1 turns it off,
    /// so a crash that stops with it on is known to be an out-of-range read.
    bool robustBufferAccessSupported_ = false;

    /// VK_EXT_device_fault and VK_NV_device_diagnostic_checkpoints, taken
    /// when offered. Neither changes what is drawn; both only speak after the
    /// device is lost, and between them they say which queue was doing what
    /// and what address it touched when it died.
    bool deviceFaultSupported_ = false;
    bool checkpointsSupported_ = false;
    bool memoryBudgetSupported_ = false;  ///< VK_EXT_memory_budget enabled
    bool hardwareRayQuery_ = false;
    rt_capability::Input rtCapabilityInput_;
#if defined(VK_EXT_device_fault)
    PFN_vkGetDeviceFaultInfoEXT getDeviceFaultInfo_ = nullptr;
#endif
    PFN_vkCmdSetCheckpointNV cmdSetCheckpoint_ = nullptr;
    PFN_vkGetQueueCheckpointDataNV getQueueCheckpointData_ = nullptr;
    void reportDeviceFault();

    VkSemaphore frameTimeline_ = VK_NULL_HANDLE;
    /// Last value signalled on frameTimeline_. Monotonic for the life of the
    /// device, so it survives a swapchain rebuild without being reset.
    uint64_t frameTimelineValue_ = 0;

    // Per-swapchain-image semaphores (avoids reuse while presentation engine holds them)
    std::vector<VkSemaphore> imageAcquiredSemaphores_;   // [swapchainImageCount], per-image
    std::vector<VkSemaphore> renderFinishedSemaphores_;  // [swapchainImageCount], per-image
    VkSemaphore nextAcquireSemaphore_ = VK_NULL_HANDLE;  // free semaphore for next acquire
    VkSemaphore currentAcquireSemaphore_ = VK_NULL_HANDLE; // the one used for the current frame

    // Immediate submit resources: a command pool, buffer and fence per
    // thread (detail::ImmediateSlot, made on first use), listed here so the
    // device's teardown can destroy them all.
    std::shared_ptr<detail::ImmediateRegistry> immRegistry_;
    detail::ImmediateSlot* immediateSlot();
    void releaseImmediateSlots();

    /// Ends and frees the open batch's command buffer and staging without
    /// submitting it: the end of a batch recorded against a lost device.
    void dropUploadBatch();
    /// Destroys the open batch's pool, and its command buffer with it.
    void destroyBatchPool();
    /// The end of an upload batch on the calling thread: true when it closes
    /// the batch this thread owns, false for an inner end or for the end of a
    /// begin that found another thread's batch open.
    bool endsOwnBatch();
    /// Gives the batch up at the end of its last end call, whichever way that
    /// returns.
    struct BatchRelease {
        VkContext* ctx;
        ~BatchRelease() { ctx->batchOwner_.store(std::thread::id{}); }
    };

    // Batch upload state (nesting-safe via depth counter). Touched only by
    // the thread in batchOwner_.
    int uploadBatchDepth_ = 0;
    bool inUploadBatch_ = false;
    std::atomic<std::thread::id> batchOwner_{};
    VkCommandPool batchPool_ = VK_NULL_HANDLE;
    VkCommandBuffer batchCmd_ = VK_NULL_HANDLE;
    std::vector<AllocatedBuffer> batchStagingBuffers_;
    /// Staging allocated with plain Vulkan calls rather than the allocator.
    /// A batch only records the copy, so anything it reads from has to outlive
    /// the recording and be freed once the submit has completed.
    struct RawStaging { VkBuffer buffer; VkDeviceMemory memory; };
    std::vector<RawStaging> batchRawStaging_;

    // Async upload: in-flight batches awaiting GPU completion
    struct InFlightBatch {
        VkFence fence = VK_NULL_HANDLE;
        /// The batch's own pool; its command buffer goes with it.
        VkCommandPool pool = VK_NULL_HANDLE;
        std::vector<AllocatedBuffer> stagingBuffers;
        /// Plainly-allocated staging, which has to outlive the submit just as
        /// the allocator's does.
        std::vector<RawStaging> rawStaging;
    };
    std::vector<InFlightBatch> inFlightBatches_;
    /// Guards inFlightBatches_: added to by a batch's thread, retired by
    /// whichever thread polls.
    mutable std::mutex inFlightMutex_;
    void retireBatch(InFlightBatch& batch);

    void runDeferredCleanup(uint32_t frameIndex);
public:
    // Execute all deferred destruction immediately. For shutdown paths, where no
    // further frames will run to drain the queues naturally.
    void flushDeferredCleanup();
private:
    std::vector<std::function<void()>> deferredCleanup_[MAX_FRAMES_IN_FLIGHT];

    // Depth buffer (shared across all framebuffers)
    VkImage depthImage = VK_NULL_HANDLE;
    VkImageView depthImageView = VK_NULL_HANDLE;
    VmaAllocation depthAllocation = VK_NULL_HANDLE;
    VkFormat depthFormat = VK_FORMAT_D32_SFLOAT;

    bool createDepthBuffer();
    void destroyDepthBuffer();

    // MSAA resources
    VkSampleCountFlagBits msaaSamples_ = VK_SAMPLE_COUNT_1_BIT;
    VkImage msaaColorImage_ = VK_NULL_HANDLE;
    VkImageView msaaColorView_ = VK_NULL_HANDLE;
    VmaAllocation msaaColorAllocation_ = VK_NULL_HANDLE;

    bool createMsaaColorImage();
    void destroyMsaaColorImage();
    bool createDepthResolveImage();
    void destroyDepthResolveImage();

    // Actual Vulkan API version the instance was created with (gates core 1.2 calls)
    uint32_t instanceApiVersion_ = VK_API_VERSION_1_1;
    /// What the physical device reports, which is not what the instance was
    /// created with. Used to tell a 1.3 device - where synchronization2 is
    /// core and the extension string may not be advertised at all - from a
    /// 1.2 one that offers it as an extension.
    uint32_t deviceApiVersion_ = VK_API_VERSION_1_0;

    // MSAA depth resolve support (for sampling/copying resolved depth)
    bool depthResolveSupported_ = false;
    VkResolveModeFlagBits depthResolveMode_ = VK_RESOLVE_MODE_NONE;
    VkImage depthResolveImage = VK_NULL_HANDLE;
    VkImageView depthResolveImageView = VK_NULL_HANDLE;
    VmaAllocation depthResolveAllocation = VK_NULL_HANDLE;

    // ImGui resources
    VkRenderPass imguiRenderPass = VK_NULL_HANDLE;
    std::function<void()> beforePassesDestroyed_;
    VkRenderPass overlayRenderPass = VK_NULL_HANDLE;
    VkRenderPass overlayClearRenderPass = VK_NULL_HANDLE;
    std::vector<VkFramebuffer> overlayFramebuffers;
    VkRenderPass sceneContinueRenderPass = VK_NULL_HANDLE;
    bool createOverlayRenderPass();
    bool createSceneContinueRenderPass();
    void createDeferredScenePasses();
    /// The external dependency into the scene pass. Shared by every pass that
    /// has to stay compatible with it.
    static VkSubpassDependency sceneEntryDependency();
    bool createMsaaScenePass(VkRenderPass& out, bool loadScene, bool keepColour = false);
    VkRenderPass gbufferRenderPass_ = VK_NULL_HANDLE;
    VkRenderPass sceneResumeMsaaRenderPass_ = VK_NULL_HANDLE;
    void destroySceneCutPasses();
    bool rtSetUpdateAfterBind_ = false;
    VkRenderPass sceneCutOpenRenderPass_ = VK_NULL_HANDLE;
    VkRenderPass sceneCutResumeRenderPass_ = VK_NULL_HANDLE;
    VkRenderPass sceneCutCloseRenderPass_ = VK_NULL_HANDLE;
    void destroyOverlayRenderPass();
    VkDescriptorPool imguiDescriptorPool = VK_NULL_HANDLE;

    // Shared sampler for UI textures (created on first uploadImGuiTexture call)
    VkSampler uiTextureSampler_ = VK_NULL_HANDLE;
    VkSampler uiTileSamplers_[3] = {};  ///< repeated across, down, both
    /// Bumped whenever the UI textures and the pool their descriptor sets came
    /// from are destroyed.
    ///
    /// Any cache of those sets is dangling from that moment, and drawing with
    /// one is a fault the GPU reports by resetting. Callers that keep sets
    /// compare this against what they last saw and throw their cache away.
    uint32_t uiTextureGeneration_ = 0;
    /// How many asynchronous upload batches have been submitted and retired.
    /// Only used to name the first fence and to say how many are outstanding.
    uint64_t batchesSubmitted_ = 0;
    uint64_t batchesRetired_ = 0;

    /// A descriptor pool and layout this context owns, for UI textures.
    ///
    /// ImGui_ImplVulkan_AddTexture allocates from ImGui's pool, which is
    /// destroyed whenever the backend restarts - and the backend restarts on
    /// every anti-aliasing change, because that is how its render pass is
    /// rebound. Ten different caches around the interface hold sets from that
    /// pool and none of them hear about it. Allocating from a pool owned here
    /// makes the sets outlive the restart; the layout matches the one ImGui
    /// allocates with, so its pipeline binds them just the same.
    VkDescriptorPool uiTexturePool_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout uiTextureLayout_ = VK_NULL_HANDLE;
    bool ensureUiTextureDescriptorPool();

    // Tracked UI textures for cleanup
    struct UiTexture {
        VkImage image;
        VkDeviceMemory memory;
        VkImageView view;
        VkDeviceSize bytes = 0;   ///< the memory's size, for /mem
    };
    std::vector<UiTexture> uiTextures_;
    VkDeviceSize uiTextureBytes_ = 0;

    // Sampler cache - deduplicates VkSamplers by configuration hash.
    std::mutex samplerCacheMutex_;
    std::unordered_map<uint64_t, VkSampler> samplerCache_;
    bool samplerAnisotropySupported_ = false;
    bool dualSrcBlendSupported_ = false;
    bool independentBlendSupported_ = false;
    bool sampleRateShadingSupported_ = false;
    bool fillModeNonSolidSupported_ = false;
    bool multiDrawIndirectSupported_ = false;
    bool occlusionQueryPreciseSupported_ = false;
    bool tessellationShaderSupported_ = false;
    uint32_t maxDrawIndirectCount_ = 1;
    bool shaderInt16Enabled_ = false;
    bool storageImagesWithoutFormat_ = false;
    bool shaderFloat16Enabled_ = false;
    bool blockCompressionSupported_ = false;
    /// True when the swapchain was built with a transform the surface is not
    /// using, which makes VK_SUBOPTIMAL_KHR permanent rather than a signal.
    bool presentsOffNativeTransform_ = false;
    float anisotropyLimit_ = 16.0f;

    static VkContext* sInstance_;

#ifndef NDEBUG
    bool enableValidation = true;
#else
    bool enableValidation = false;
#endif
    // Whether the layers actually came up this run, including via the env var.
    bool validationActive_ = false;
};

} // namespace rendering
} // namespace wowee
