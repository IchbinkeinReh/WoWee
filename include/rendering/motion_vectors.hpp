#pragma once

// The motion vectors and the reactive mask a temporal upscaler reads, made at
// the render resolution after the scene pass and only while one is on.
//
//   1. The camera's motion, from the depth buffer: every pixel's point taken
//      to where the previous frame's camera saw it (motion_camera.comp).
//   2. Over that, in one render pass, what moves on its own - an animated or
//      moving doodad, a unit, a transport - drawn again with this frame's and
//      the previous frame's transform and bones (motion_object.frag). A
//      fragment is kept only where it is the surface the depth buffer holds,
//      so what is hidden, cut out or not drawn writes nothing.
//   3. In the same pass, the reactive mask: particles and liquids, which have
//      no vectors of their own, tell the upscaler to trust its history less.
//
// Vectors are in UV, from this frame's position to the previous frame's, y
// down (motion_history.hpp). The renderers draw their part through the
// recorder the renderer sets (MotionDrawContext).

#include <cstdint>
#include <functional>
#include <vector>
#include <glm/glm.hpp>
#include <vulkan/vulkan.h>
#include <vk_mem_alloc.h>

#include "rendering/motion_history.hpp"
#include "rendering/vk_utils.hpp"

namespace wowee {
namespace rendering {

class VkContext;
class Camera;

/// What a renderer draws its part of the motion pass with.
struct MotionDrawContext {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    /// Colour 0 the vectors (RG16F), colour 1 the reactive mask (R8), and the
    /// scene's depth read-only: a reactive draw tests against it, an object
    /// draw compares in its shader (motion_frame.glsli).
    VkRenderPass renderPass = VK_NULL_HANDLE;
    /// Set 0 of an object draw: the frame's matrices and the scene's depth.
    VkDescriptorSetLayout frameLayout = VK_NULL_HANDLE;
    VkDescriptorSet frameSet = VK_NULL_HANDLE;
    /// The scene's per-frame set (view, projection), for the reactive draws
    /// that reuse a renderer's own vertex shader.
    VkDescriptorSet perFrameSet = VK_NULL_HANDLE;
    uint32_t frameSlot = 0;
    /// Counts every frame; a renderer's record of an object from frame n-1
    /// is the previous frame's, anything older is not.
    uint64_t frameNumber = 0;
    /// Where the camera-relative matrices are taken from.
    glm::dvec3 cameraPos{0.0};
    /// This frame's view, for the renderers' own culling.
    glm::mat4 viewProj{1.0f};
    VkExtent2D extent{};
    /// The history starts over this frame: no object has a previous transform.
    bool historyCut = false;
};

/// The two attachments' blends for an object draw (the vector written, the
/// mask left alone) and for a reactive draw (the mask's most, no vector).
std::vector<VkPipelineColorBlendAttachmentState> motionObjectBlends();
std::vector<VkPipelineColorBlendAttachmentState> motionReactiveBlends();

/// A renderer's object pipeline in the motion pass (its own vertex shader,
/// motion_object.frag, no depth test), its layout, and the render pass it was
/// built for - rebuilt when that pass changes, the layout kept.
struct MotionObjectPipeline {
    VkRenderPass pass = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;

    bool builtFor(VkRenderPass renderPass) const { return pass == renderPass && pipeline != VK_NULL_HANDLE; }
    /// Makes the layout once: these sets, and pushBytes of vertex push constants.
    bool ensureLayout(VkDevice device, const VkDescriptorSetLayout* sets, uint32_t setCount, uint32_t pushBytes);
    /// Builds the pipeline for renderPass; false, and none, if it fails.
    bool build(VkContext* ctx, VkRenderPass renderPass, const char* vertexShader,
               const VkVertexInputBindingDescription& binding,
               const std::vector<VkVertexInputAttributeDescription>& attributes);
    void release(VkDevice device);
};

/// A host-visible storage buffer of mat4 for each frame slot, grown as needed,
/// with the descriptor set (one storage buffer at binding 0) that binds it.
/// The object draws put their transforms and previous bones in it.
class MotionUploadRing {
public:
    bool initialize(VkContext* ctx, VkShaderStageFlags stages);
    void shutdown();
    /// The buffers go once every frame in flight is done; the sets stay.
    void releaseBuffers();
    /// Room for `count` matrices in this slot; the slot's last frame is fenced.
    glm::mat4* reserve(uint32_t slot, uint32_t count);
    [[nodiscard]] VkDescriptorSet set(uint32_t slot) const { return slot < 2 ? set_[slot] : VK_NULL_HANDLE; }
    [[nodiscard]] VkDescriptorSetLayout layout() const { return layout_; }

private:
    VkContext* ctx_ = nullptr;
    VkDescriptorSetLayout layout_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    VkDescriptorSet set_[2] = {};
    ::VkBuffer buffer_[2] = {};
    VmaAllocation alloc_[2] = {};
    void* mapped_[2] = {};
    uint32_t capacity_[2] = {};
};

class MotionVectorPass {
public:
    MotionVectorPass() = default;
    ~MotionVectorPass();
    MotionVectorPass(const MotionVectorPass&) = delete;
    MotionVectorPass& operator=(const MotionVectorPass&) = delete;

    bool initialize(VkContext* ctx);
    void shutdown();

    /// The targets at the render size, over the scene's single-sampled depth.
    bool createTargets(uint32_t width, uint32_t height, VkImageView sceneDepthView);
    void destroyTargets();
    [[nodiscard]] bool ready() const { return framebuffer_ != VK_NULL_HANDLE; }

    using Recorder = std::function<void(const MotionDrawContext&)>;
    void setRecorder(Recorder recorder) { recorder_ = std::move(recorder); }
    void setPerFrameSet(VkDescriptorSet set) { perFrameSet_ = set; }

    /// Start the history over at the next frame (a loading screen, the method
    /// switched).
    void requestReset() { resetRequested_ = true; }

    /// Records the camera's vectors and the object pass. The depth must be in
    /// DEPTH_STENCIL_READ_ONLY_OPTIMAL; the vectors and the mask are left in
    /// SHADER_READ_ONLY_OPTIMAL for compute and fragment reads.
    /// `frameNumber` counts every frame, recorded here or not.
    void record(VkCommandBuffer cmd, const Camera& camera, uint64_t frameNumber);

    /// Whether the frame just recorded starts the history over.
    [[nodiscard]] bool historyCut() const { return historyCut_; }
    [[nodiscard]] const AllocatedImage& motion() const { return motion_; }
    [[nodiscard]] const AllocatedImage& reactive() const { return reactive_; }
    [[nodiscard]] VkExtent2D extent() const { return extent_; }

    /// The debug view (WOWEE_MOTION_DEBUG): 1 the vectors, 2 the reactive
    /// mask, drawn over the whole of the current pass (overlayPass, 1x).
    static int debugMode();
    void drawDebug(VkCommandBuffer cmd, VkRenderPass overlayPass, VkExtent2D outputExtent);

    [[nodiscard]] uint64_t targetBytes() const;

private:
    VkContext* ctx_ = nullptr;
    VkRenderPass pass_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout frameLayout_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout targetLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    VkDescriptorSet frameSet_[2] = {};
    VkDescriptorSet targetSet_ = VK_NULL_HANDLE;
    ::VkBuffer ubo_[2] = {};
    VmaAllocation uboAlloc_[2] = {};
    void* uboMapped_[2] = {};
    VkPipelineLayout cameraLayout_ = VK_NULL_HANDLE;
    VkPipeline cameraPipeline_ = VK_NULL_HANDLE;
    VkSampler nearest_ = VK_NULL_HANDLE;

    AllocatedImage motion_{};
    AllocatedImage reactive_{};
    VkFramebuffer framebuffer_ = VK_NULL_HANDLE;
    VkExtent2D extent_{};

    // The debug view.
    VkDescriptorSetLayout debugLayout_ = VK_NULL_HANDLE;
    VkDescriptorSet debugSet_ = VK_NULL_HANDLE;
    VkPipelineLayout debugPipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline debugPipeline_ = VK_NULL_HANDLE;
    VkRenderPass debugPipelinePass_ = VK_NULL_HANDLE;

    Recorder recorder_;
    VkDescriptorSet perFrameSet_ = VK_NULL_HANDLE;

    bool havePrevious_ = false;
    motion_history::HistoryFrame previous_{};
    glm::dmat4 prevUnjitteredViewProj_{1.0};
    bool resetRequested_ = true;
    bool historyCut_ = true;
};

}  // namespace rendering
}  // namespace wowee
