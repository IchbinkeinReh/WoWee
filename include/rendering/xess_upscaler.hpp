#pragma once

// Intel XeSS Super Resolution as one of the temporal upscalers
// (PostProcessPipeline). It reads the scene at the render size - colour,
// depth, the motion vectors and the reactive mask of MotionVectorPass - and
// writes the picture at the display size, which the sharpening pass then
// draws as it does any upscaler's output (with no sharpening: XeSS has none
// of its own to tune, and the option is not offered with it).
//
// Its conventions, against this renderer's:
//   - jitter: a pixel offset in [-0.5, 0.5] of the picture's content, right
//     and down, the same as motion_history's jitterPixels;
//   - motion vectors: pixels at the render size, current to previous. The
//     pass writes UV units, so the velocity scale is the render size;
//   - depth: reversed (XESS_INIT_FLAG_INVERTED_DEPTH);
//   - colour: tone mapped, 0..1 (XESS_INIT_FLAG_LDR_INPUT_COLOR);
//   - the reactive mask is its responsive pixel mask.
// Every input in SHADER_READ_ONLY_OPTIMAL; the output in GENERAL while it
// writes it. The render sizes are its own, legacy scale factors forced so
// that they match this client's render-scale steps (1.3, 1.5, 1.7, 2.0, and
// 1.0 for "native", its anti-aliasing mode).

#include "rendering/vk_utils.hpp"

#include <glm/glm.hpp>
#include <string>
#include <vulkan/vulkan.h>

namespace wowee {
namespace rendering {

class VkContext;

class XessUpscaler {
public:
    XessUpscaler() = default;
    ~XessUpscaler();
    XessUpscaler(const XessUpscaler&) = delete;
    XessUpscaler& operator=(const XessUpscaler&) = delete;

    /// Makes the context and asks it what render size goes with this output
    /// size and render scale (the client's step nearest to one of XeSS's).
    /// False, with the reason in lastError(), where it cannot.
    bool createContext(VkContext* ctx, uint32_t outputWidth, uint32_t outputHeight, float renderScale,
                       uint32_t& renderWidth, uint32_t& renderHeight);
    /// Builds its pipelines and the output image. After createContext; the
    /// colour the scene is drawn in gives the output's format.
    bool initialize(VkFormat colorFormat);
    /// Waits for the device and lets everything go.
    void destroy();
    [[nodiscard]] bool ready() const { return initialized_; }
    [[nodiscard]] const std::string& lastError() const { return error_; }

    struct Inputs {
        const AllocatedImage* color = nullptr;   ///< render size, PRESENT_SRC_KHR after the scene pass
        VkImage depthImage = VK_NULL_HANDLE;     ///< render size, DEPTH_STENCIL_READ_ONLY_OPTIMAL
        VkImageView depthView = VK_NULL_HANDLE;
        VkFormat depthFormat = VK_FORMAT_UNDEFINED;
        const AllocatedImage* motion = nullptr;  ///< SHADER_READ_ONLY_OPTIMAL
        const AllocatedImage* reactive = nullptr;
    };
    /// Records the upscale. Colour ends in SHADER_READ_ONLY_OPTIMAL, depth
    /// back in DEPTH_STENCIL_READ_ONLY_OPTIMAL, the output in
    /// SHADER_READ_ONLY_OPTIMAL for the fragment shader.
    bool record(VkCommandBuffer cmd, const Inputs& in, glm::vec2 jitterPixels, bool resetHistory);
    [[nodiscard]] const AllocatedImage& output() const { return output_; }

private:
#if WOWEE_HAS_XESS
    VkContext* ctx_ = nullptr;
    void* context_ = nullptr;  // xess_context_handle_t
    int quality_ = 0;          // xess_quality_settings_t
    uint32_t outputWidth_ = 0;
    uint32_t outputHeight_ = 0;
    uint32_t renderWidth_ = 0;
    uint32_t renderHeight_ = 0;
#endif
    AllocatedImage output_{};
    bool initialized_ = false;
    std::string error_;
};

}  // namespace rendering
}  // namespace wowee
