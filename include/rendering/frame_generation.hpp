#pragma once

// AMD FSR 3 frame generation (FidelityFX SDK 2.4.0, third_party/fsr3): a
// frame made between each two the client draws, shown by AMD's own swap
// chain, which paces the two on threads of its own.
//
// The swap chain stands in for the client's: VkContext makes it here when
// frame generation is on and goes through it to get its images, acquire and
// present. The interface does not go into the picture the frames are made
// from - it is drawn into an image of its own, which the swap chain lays over
// every frame it shows, made or drawn, so the interface stays sharp and still
// (VkContext::frameGenerationUi).
//
// Each frame the scene's depth and motion vectors go to prepare(), recorded
// into the frame's command buffer; configure() says before the present
// whether this frame can be generated from (it can only if prepare ran) and
// where the interface is. A frame without either is shown as drawn.
//
// The swap chain is Windows' own (its pacing thread, events and timer), so
// elsewhere this is compiled out: compiledIn() is false and buildReason()
// says why.

#include <glm/glm.hpp>
#include <cstdint>
#include <memory>
#include <string>
#include <vulkan/vulkan.h>

namespace wowee {
namespace rendering {

class FrameGeneration {
public:
    FrameGeneration();
    ~FrameGeneration();
    FrameGeneration(const FrameGeneration&) = delete;
    FrameGeneration& operator=(const FrameGeneration&) = delete;

    [[nodiscard]] static bool compiledIn();
    /// Why this build has none; empty where it has.
    [[nodiscard]] static std::string buildReason(bool german = false);

    /// The queues the swap chain needs: the one the frames are submitted and
    /// presented on, and two of its own on which it presents and acquires.
    /// All three distinct.
    struct Queues {
        VkQueue game = VK_NULL_HANDLE;
        uint32_t gameFamily = 0;
        VkQueue present = VK_NULL_HANDLE;
        uint32_t presentFamily = 0;
        VkQueue acquire = VK_NULL_HANDLE;
        uint32_t acquireFamily = 0;
    };

    /// AMD's swap chain made from createInfo (its oldSwapchain is ignored:
    /// the caller has let the old one go), and the frame generation context
    /// for it. False with lastError() where either fails; nothing is left.
    bool create(VkPhysicalDevice physicalDevice, VkDevice device, const Queues& queues,
                const VkSwapchainCreateInfoKHR& createInfo, VkSwapchainKHR* swapchain);
    /// Both contexts and the swap chain, after the presents in flight.
    void destroy();
    /// Until AMD's swap chain has handed every frame it holds to the GPU:
    /// its pacing thread submits the in-between frames and the interface
    /// laid over them after present() has returned, reading the depth and
    /// motion images given to prepare(). A device wait alone does not cover
    /// work not yet submitted; call this first before those images go.
    void waitForPresents();
    /// For deviceWaitIdle, before it takes the queue lock: the queue to wait
    /// for in place of the device, or none for a device wait.
    ///
    /// While frame generation is up, its two queues are submitted to by
    /// AMD's own threads outside the client's queue lock, so a device wait
    /// would not be the only access to every queue as Vulkan requires. On the
    /// main thread its presents are waited for here first (after which those
    /// threads rest until the next present, which only the main thread
    /// makes) and none is returned: the device wait is safe. On any other
    /// thread the game queue is returned, to be waited for alone. With no
    /// frame generation up, none.
    static VkQueue beforeDeviceWait();
    [[nodiscard]] bool live() const;

    VkResult getImages(VkSwapchainKHR swapchain, uint32_t* count, VkImage* images);
    VkResult acquire(VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, uint32_t* index);
    VkResult present(VkQueue queue, const VkPresentInfoKHR* info);
    /// Frames the swap chain has put on the screen, made and drawn.
    [[nodiscard]] uint64_t shownFrames() const;
    /// Frames generated since create().
    [[nodiscard]] uint64_t generatedFrames() const;

    struct PrepareInputs {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkImage depth = VK_NULL_HANDLE;  ///< render size, SHADER_READ_ONLY_OPTIMAL
        VkFormat depthFormat = VK_FORMAT_UNDEFINED;
        VkImage motion = VK_NULL_HANDLE;  ///< render size, UV units, SHADER_READ_ONLY_OPTIMAL
        VkFormat motionFormat = VK_FORMAT_UNDEFINED;
        uint32_t renderWidth = 0;
        uint32_t renderHeight = 0;
        glm::vec2 jitterPixels{0.0f};
        float frameTimeMs = 16.7f;
        float nearPlane = 0.2f;
        float farPlane = 30000.0f;
        float fovYRadians = 1.0f;
        bool reset = false;  ///< a cut: the next frame is not made from this one
        glm::vec3 cameraPosition{0.0f};
        glm::vec3 cameraUp{0.0f, 0.0f, 1.0f};
        glm::vec3 cameraRight{1.0f, 0.0f, 0.0f};
        glm::vec3 cameraForward{0.0f, 1.0f, 0.0f};
    };
    /// Records frame generation's preparation for this frame into in.cmd.
    bool prepare(const PrepareInputs& in);
    /// Before the frame's present: generation from it if prepare ran this
    /// frame, and the interface laid over what is shown where ui is given
    /// (premultiplied, SHADER_READ_ONLY_OPTIMAL). Where hudless is given (the
    /// frame without the names over heads, SHADER_READ_ONLY_OPTIMAL) the
    /// in-between frames are made from it, and what the drawn frame has more
    /// than it - the names - is taken into them from the drawn frame as it
    /// is, not moved. Both in the swapchain's format. Moves on to the next
    /// frame.
    void configure(VkImage ui, VkImage hudless, VkFormat format, VkExtent2D extent);

    [[nodiscard]] const std::string& lastError() const { return error_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::string error_;
};

}  // namespace rendering
}  // namespace wowee
