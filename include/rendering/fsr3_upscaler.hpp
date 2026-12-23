#pragma once

// AMD FSR 3.1 as one of the temporal upscalers (PostProcessPipeline), from
// the SDK files in third_party/fsr3: the upscaler's own functions over the
// Vulkan backend, no provider layer and nothing loaded at run time. It reads
// the scene at the render size - colour, depth, the motion vectors and the
// reactive mask of MotionVectorPass - and writes the picture at the display
// size, which the sharpening pass then draws as it does any upscaler's
// output, with the player's sharpness (FSR 3.1's own sharpening stays off).
//
// Its conventions, against this renderer's (motion_history.hpp):
//   - jitter: a pixel offset in [-0.5, 0.5) of the picture's content, right
//     and down - motion_history's jitterPixels, which is AMD's sequence;
//   - motion vectors: render-size UV units, current to previous, without the
//     jitter; the scale is the render size;
//   - depth: reversed, finite far plane;
//   - colour: tone mapped, 0..1 (no HIGH_DYNAMIC_RANGE flag);
//   - the reactive mask is its reactive input; no transparency mask.
// The SPIR-V permutations are built for exactly those (permutation set in
// third_party/fsr3/compat); the source checks its flags against them.
// Every input in SHADER_READ_ONLY_OPTIMAL; the output in GENERAL while it
// writes it. The render size is the pipeline's own (its render-scale steps).

#include "rendering/vk_utils.hpp"

#include <glm/glm.hpp>
#include <memory>
#include <string>
#include <vulkan/vulkan.h>

namespace wowee {
namespace rendering {

class VkContext;

/// One world unit is a yard: AMD's effects take the view space in metres
/// (viewSpaceToMetersFactor), the upscaler's and frame generation's both.
inline constexpr float kFsrMetresPerUnit = 0.9144f;

class Fsr3Upscaler {
public:
    Fsr3Upscaler();
    ~Fsr3Upscaler();
    Fsr3Upscaler(const Fsr3Upscaler&) = delete;
    Fsr3Upscaler& operator=(const Fsr3Upscaler&) = delete;

    /// Makes the context, its pipelines and the output image for this render
    /// and output size. False, with the reason in lastError(), where the
    /// device cannot run it; the pipeline then scales the picture plainly.
    bool initialize(VkContext* ctx, uint32_t renderWidth, uint32_t renderHeight,
                    uint32_t outputWidth, uint32_t outputHeight);
    /// Waits for the device and lets everything go.
    void destroy();
    [[nodiscard]] bool ready() const { return initialized_; }
    [[nodiscard]] const std::string& lastError() const { return error_; }

    struct Inputs {
        const AllocatedImage* color = nullptr;   ///< render size, PRESENT_SRC_KHR after the scene pass
        VkImage depthImage = VK_NULL_HANDLE;     ///< render size, DEPTH_STENCIL_READ_ONLY_OPTIMAL
        VkFormat depthFormat = VK_FORMAT_UNDEFINED;
        const AllocatedImage* motion = nullptr;  ///< SHADER_READ_ONLY_OPTIMAL
        const AllocatedImage* reactive = nullptr;
    };
    /// The camera's (Camera's own defaults where there is none).
    struct View {
        float nearPlane = 0.2f;
        float farPlane = 30000.0f;
        float fovYRadians = 1.0f;
        float frameTimeMs = 16.7f;
    };
    /// Records the upscale. Colour ends in SHADER_READ_ONLY_OPTIMAL, depth
    /// back in DEPTH_STENCIL_READ_ONLY_OPTIMAL, the output in
    /// SHADER_READ_ONLY_OPTIMAL for the fragment shader.
    bool record(VkCommandBuffer cmd, const Inputs& in, glm::vec2 jitterPixels, const View& view,
                bool resetHistory);
    [[nodiscard]] const AllocatedImage& output() const { return output_; }
    /// AMD's jitter cycle length for this render and display width (8 x the
    /// square of the factor, rounded down), which FSR 3.1 assumes inside.
    [[nodiscard]] static uint32_t jitterPhaseCount(uint32_t renderWidth, uint32_t displayWidth);

private:
    struct Backend;  // the SDK's context and its backend scratch memory
    std::unique_ptr<Backend> backend_;
    VkContext* ctx_ = nullptr;
    uint32_t renderWidth_ = 0;
    uint32_t renderHeight_ = 0;
    uint32_t outputWidth_ = 0;
    uint32_t outputHeight_ = 0;
    AllocatedImage output_{};
    // What FSR 3.1 shares between its passes and across frames, which its
    // dispatch takes from the caller (AMD's provider layer makes them; this
    // renderer calls the upscaler directly): dilated depth and motion, and
    // the previous frame's nearest depth. Kept in GENERAL between frames.
    AllocatedImage dilatedDepth_{};
    AllocatedImage dilatedMotion_{};
    AllocatedImage previousNearestDepth_{};
    bool sharedLaidOut_ = false;
    bool initialized_ = false;
    std::string error_;
};

}  // namespace rendering
}  // namespace wowee
