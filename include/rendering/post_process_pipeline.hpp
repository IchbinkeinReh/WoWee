#pragma once

#include <functional>

#include <memory>
#include <string>
#include <cstdint>
#include <glm/glm.hpp>
#include <vulkan/vulkan.h>
#include <vk_mem_alloc.h>
#include "rendering/vk_utils.hpp"
#include "rendering/motion_vectors.hpp"
#include "rendering/fsr3_upscaler.hpp"
#include "rendering/xess_upscaler.hpp"

namespace wowee {
namespace rendering {

class VkContext;
class Camera;
class AmdFsr3Runtime;

/// Returned by setTemporalUpscalingEnabled when it needs the Renderer
/// to schedule an MSAA sample-count change (§4.3).
struct MsaaChangeRequest {
    bool requested = false;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
};

/// PostProcessPipeline owns FXAA and the temporal upscalers' (FSR 3.1, XeSS) state and
/// orchestrates post-processing passes between the scene render pass and
/// the final swapchain presentation (§4.3 extraction from Renderer).
class PostProcessPipeline {
public:
    PostProcessPipeline();
    ~PostProcessPipeline();

    void initialize(VkContext* ctx);
    void shutdown();

    // --- Frame-loop integration (called from Renderer::beginFrame) ---

    /// Lazy-create / lazy-destroy FXAA and temporal upscaling resources between frames.
    void manageResources();

    /// Recreate post-process resources after swapchain resize.
    void handleSwapchainResize();

    /// Apply the temporal upscaler's jitter to the camera projection.
    void applyJitter(Camera* camera);

    /// Returns the framebuffer the scene should render into.
    /// If no post-processing is active, returns VK_NULL_HANDLE (use swapchain).
    [[nodiscard]] VkFramebuffer getSceneFramebuffer() const;

    /// Returns the render extent for the active post-process pipeline.
    /// Falls back to swapchain extent if nothing is active.
    [[nodiscard]] VkExtent2D getSceneRenderExtent() const;

    /// The images the passes hold, for /mem: FXAA's scene targets, and the
    /// temporal path's scene targets, upscaler outputs and frame generation
    /// images (all GPU).
    struct TargetBytes {
        uint64_t fxaa = 0, temporal = 0;
    };
    [[nodiscard]] TargetBytes targetBytes() const;
    // The images behind getSceneFramebuffer(), so the scene can be copied for
    // water refraction after it is drawn but before the water goes over it.
    [[nodiscard]] VkImage getSceneColorImage() const;
    [[nodiscard]] VkImage getSceneDepthImage() const;
    [[nodiscard]] bool sceneDepthIsMsaa() const;
    /// The layout getSceneDepthImage() is in once executePostProcessing has
    /// run this frame: the upscaler's passes leave it read-only, everything
    /// else as the scene pass ended it.
    [[nodiscard]] VkImageLayout sceneDepthLayout() const { return sceneDepthLayout_; }
    /// The scene framebuffer's colour attachment 0 (its MSAA image under
    /// MSAA) and depth, as views, and the depth image: what the ray traced
    /// lighting's G-buffer pass draws into beside its own targets. False
    /// without an off-screen scene.
    bool getSceneAttachments(VkImageView& colour, VkImageView& depth, VkImage& depthImage) const;


    /// True when FXAA alone (no temporal upscaler) needs its own off-screen pass.
    [[nodiscard]] bool useFXAAPostPass() const { return fxaa_.enabled; }

    // --- Frame-loop integration (called from Renderer::endFrame) ---

    /// Execute all post-processing passes.  Returns true if an INLINE
    /// render pass was started (affects ImGui recording mode).
    bool executePostProcessing(VkCommandBuffer cmd, uint32_t imageIndex,
                               Camera* camera, float deltaTime);

    // --- MSAA interop (called from Renderer::applyMsaaChange) ---

    /// Destroy FXAA and temporal upscaling resources (they will be lazily recreated).
    void destroyAllResources();

    /// True only where the temporal upscaler cannot share the scene with
    /// multisampling: it needs a single-sampled depth to read, which with MSAA
    /// on is the render pass's depth resolve, and a device without depth
    /// resolve has no such image. Everywhere else the two run together.
    [[nodiscard]] bool isTemporalBlockingMsaa() const;

    /// Counts every time a scene target of this pipeline (the FXAA or
    /// temporal upscaler's colour and depth) is destroyed. What another
    /// system made over those targets - a framebuffer, a view - is stale once
    /// this has moved, even when the new targets' handles have the old values
    /// (generation_keyed_cache.hpp).
    [[nodiscard]] uint64_t targetsGeneration() const { return targetsGeneration_; }

    // --- Public API (delegated from Renderer) ---

    // FXAA
    void setFXAAEnabled(bool enabled);
    [[nodiscard]] bool isFXAAEnabled() const { return fxaa_.enabled; }

    // The temporal path: its render scale and the sharpening of its output
    // (the settings keep their FSR names).
    void setFSRQuality(float scaleFactor);
    void setFSRSharpness(float sharpness);

    // Temporal upscaling (FSR 3.1 or XeSS)
    MsaaChangeRequest setTemporalUpscalingEnabled(bool enabled, Camera* camera);
    [[nodiscard]] bool isTemporalUpscalingEnabled() const { return temporal_.enabled; }
    /// Which temporal upscaler the temporal path's targets feed. Takes effect
    /// at the next frame. A failure to start XeSS turns the path off; one to
    /// start FSR 3.1 leaves it scaling the picture plainly (and sharpening
    /// it). Either says why in the log.
    enum class TemporalUpscaler { Fsr3, Xess };
    void setTemporalUpscaler(TemporalUpscaler upscaler);
    [[nodiscard]] TemporalUpscaler temporalUpscaler() const { return temporalUpscaler_; }
    [[nodiscard]] bool isXessSelected() const { return temporalUpscaler_ == TemporalUpscaler::Xess; }
    [[nodiscard]] bool isXessActive() const { return temporal_.enabled && xess_.ready(); }
    [[nodiscard]] bool isFsr3Active() const { return temporal_.enabled && fsr3_.ready(); }
    /// Whether this frame's scene goes through the temporal path, whose
    /// output pass is open after executePostProcessing: what is drawn there
    /// is at the display's resolution, after the upscaler. The names over
    /// heads go there (WorldTextRenderer::renderAfterUpscale), tested against
    /// the scene's depth, read-only then, at the render size.
    [[nodiscard]] bool scenePassesThroughUpscaler() const { return temporal_.enabled && temporal_.sceneFramebuffer; }
    [[nodiscard]] VkImageView upscalerSceneDepthView() const { return temporalReadDepth().imageView; }
    [[nodiscard]] VkExtent2D upscalerRenderExtent() const { return {temporal_.internalWidth, temporal_.internalHeight}; }
    /// Why FSR 3.1 did not start the last time it was asked to; empty if it did.
    [[nodiscard]] const std::string& fsr3Error() const { return fsr3Error_; }
    /// The texture mip bias the scene's shaders apply, as a scale on their
    /// screen derivatives (2^bias): render / display width while a temporal
    /// upscaler fills in the detail between, 1 otherwise.
    [[nodiscard]] float textureMipScale() const;

    // FSR3 Framegen
    void setAmdFsr3FramegenEnabled(bool enabled);
    [[nodiscard]] bool isAmdFsr3FramegenEnabled() const { return temporal_.amdFsr3FramegenEnabled; }
#if WOWEE_HAS_AMD_FSR3_FRAMEGEN
    bool isAmdFsr3FramegenSdkAvailable() const { return true; }
#else
    [[nodiscard]] bool isAmdFsr3FramegenSdkAvailable() const { return false; }
#endif
    [[nodiscard]] bool isAmdFsr3FramegenRuntimeActive() const { return temporal_.amdFsr3FramegenRuntimeActive; }
    [[nodiscard]] bool isAmdFsr3FramegenRuntimeReady() const { return temporal_.amdFsr3FramegenRuntimeReady; }
    [[nodiscard]] const char* getAmdFsr3FramegenRuntimePath() const;
    [[nodiscard]] const std::string& getAmdFsr3FramegenRuntimeError() const { return temporal_.amdFsr3RuntimeLastError; }
    [[nodiscard]] size_t getAmdFsr3UpscaleDispatchCount() const { return temporal_.amdFsr3UpscaleDispatchCount; }
    [[nodiscard]] size_t getAmdFsr3FramegenDispatchCount() const { return temporal_.amdFsr3FramegenDispatchCount; }
    [[nodiscard]] size_t getAmdFsr3FallbackCount() const { return temporal_.amdFsr3FallbackCount; }

    // Brightness (1.0 = default, <1 darkens, >1 brightens)
    /// The motion vectors and reactive mask the temporal upscaler reads
    /// (MotionVectorPass): made while it is on, nothing while it is off. The
    /// renderer sets its recorder, which draws the renderers' parts.
    [[nodiscard]] MotionVectorPass& motionVectors() { return motion_; }
    [[nodiscard]] bool motionVectorsActive() const { return temporal_.enabled && motion_.ready(); }

    void setBrightness(float b) { brightness_ = b; }
    [[nodiscard]] float getBrightness() const { return brightness_; }

private:
    VkContext* vkCtx_ = nullptr;
    uint64_t targetsGeneration_ = 0;

    // Per-frame state set during executePostProcessing
    VkCommandBuffer currentCmd_ = VK_NULL_HANDLE;
    VkImageLayout sceneDepthLayout_ = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    Camera* camera_ = nullptr;
    float lastDeltaTime_ = 0.0f;

    // Brightness
    float brightness_ = 1.0f;

    MotionVectorPass motion_;
    /// Counts executePostProcessing's calls: a frame the motion vectors were
    /// not made in breaks the upscaler's history.
    uint64_t frameNumber_ = 0;

    [[nodiscard]] bool needsFXAAPass() const { return fxaa_.enabled; }

    // FXAA post-process state
    struct FXAAState {
        bool enabled       = false;
        bool needsRecreate = false;

        // Off-screen scene target (same resolution as swapchain - no scaling)
        AllocatedImage sceneColor{};        // 1x resolved color target
        AllocatedImage sceneDepth{};        // Depth (matches MSAA sample count)
        AllocatedImage sceneMsaaColor{};    // MSAA color target (when MSAA > 1x)
        AllocatedImage sceneDepthResolve{}; // Depth resolve (MSAA + depth resolve)
        VkFramebuffer sceneFramebuffer = VK_NULL_HANDLE;
        VkSampler sceneSampler         = VK_NULL_HANDLE;
        /// sceneColor as a single-sampled colour target of its own. While the
        /// temporal upscaler owns the scene this image is otherwise idle, so
        /// RCAS sharpens into it and FXAA then reads it from its usual
        /// descriptor - the two run in sequence instead of FXAA standing in
        /// for the sharpening.
        VkFramebuffer sharpenFramebuffer = VK_NULL_HANDLE;

        // FXAA fullscreen pipeline
        VkPipeline           pipeline          = VK_NULL_HANDLE;
        VkPipelineLayout     pipelineLayout    = VK_NULL_HANDLE;
        VkDescriptorSetLayout descSetLayout    = VK_NULL_HANDLE;
        VkDescriptorPool     descPool          = VK_NULL_HANDLE;
        // Per-frame descriptor sets to avoid race with in-flight command buffers
        static constexpr uint32_t DESC_SET_COUNT = 2; // matches MAX_FRAMES_IN_FLIGHT
        VkDescriptorSet      descSet[DESC_SET_COUNT] = {};
    };
    FXAAState fxaa_;
    bool initFXAAResources();
    void destroyFXAAResources();
    void renderFXAAPass();

    // The temporal path: the scene drawn smaller, then FSR 3.1 or XeSS (or,
    // where neither starts, plain scaling) and RCAS to the display.
    struct TemporalState {
        bool enabled = false;
        bool needsRecreate = false;
        float scaleFactor = 1.00f;  // Native default
        float sharpness = 1.6f;
        uint32_t internalWidth = 0;
        uint32_t internalHeight = 0;

        // Off-screen scene targets at the internal resolution: with MSAA on,
        // the scene draws into the multisampled pair and the render pass
        // resolves both into the single-sampled pair, which is what the
        // upscaler reads.
        AllocatedImage sceneColor{};        // 1x: the render target, or the resolve target under MSAA
        AllocatedImage sceneDepth{};        // at the scene's sample count
        AllocatedImage sceneMsaaColor{};    // MSAA colour target, only while MSAA is on
        AllocatedImage sceneDepthResolve{}; // 1x depth, only while MSAA is on
        VkFramebuffer sceneFramebuffer = VK_NULL_HANDLE;

        VkSampler linearSampler = VK_NULL_HANDLE;

        // AMD's frame generation runtime (Path A, not decided yet): its
        // upscaled frame and its generated one, only while it is on.
        AllocatedImage framegenUpscaled{};
        AllocatedImage framegenOutput{};
        bool framegenOutputValid = false;

        // RCAS sharpening pass (display resolution)
        VkPipeline sharpenPipeline = VK_NULL_HANDLE;
        VkPipelineLayout sharpenPipelineLayout = VK_NULL_HANDLE;
        VkDescriptorSetLayout sharpenDescSetLayout = VK_NULL_HANDLE;
        VkDescriptorPool sharpenDescPool = VK_NULL_HANDLE;
        VkDescriptorSet sharpenDescSets[2] = {};

        bool needsHistoryReset = true;
        bool amdFsr3FramegenEnabled = false;
        bool amdFsr3FramegenRuntimeActive = false;
        bool amdFsr3FramegenRuntimeReady = false;
        std::string amdFsr3RuntimePath = "Path C";
        std::string amdFsr3RuntimeLastError{};
        size_t amdFsr3UpscaleDispatchCount = 0;
        size_t amdFsr3FramegenDispatchCount = 0;
        size_t amdFsr3FallbackCount = 0;
        std::unique_ptr<AmdFsr3Runtime> amdFsr3Runtime;
    };
    TemporalState temporal_;
    XessUpscaler xess_;
    Fsr3Upscaler fsr3_;
    std::string fsr3Error_;
    TemporalUpscaler temporalUpscaler_ = TemporalUpscaler::Fsr3;
    /// The jitter of this frame in pixels, for the temporal upscaler.
    glm::vec2 upscalerJitter_{0.0f};
    bool initTemporalResources();
    /// The single-sampled depth the upscaler's passes read: the resolve while
    /// MSAA is on, the scene depth itself otherwise.
    [[nodiscard]] const AllocatedImage& temporalReadDepth() const {
        return temporal_.sceneDepthResolve.image != VK_NULL_HANDLE ? temporal_.sceneDepthResolve : temporal_.sceneDepth;
    }
    void destroyTemporalResources();
    /// XeSS's context and its render size, before the targets are made; and
    /// its pipelines and output after. False, with XeSS ruled out and the
    /// reason given (XessRuntime), where either fails; finishXess lets the
    /// targets go again.
    bool startXess(VkExtent2D output);
    bool finishXess();
    /// FSR 3.1 over the made targets. Where it cannot start, the path stays
    /// on and scales plainly, so this is always true; the reason is logged
    /// and kept (fsr3Error).
    bool startFsr3(VkExtent2D output);
#if WOWEE_HAS_AMD_FSR3_FRAMEGEN
    /// AMD's frame generation runtime over the made targets, where it is
    /// asked for and the GPU is AMD's; it stays off where it fails.
    void startFramegenRuntime(VkExtent2D output);
#endif
    void dispatchAmdFsr3Framegen();
    void renderTemporalSharpen();
};

} // namespace rendering
} // namespace wowee
