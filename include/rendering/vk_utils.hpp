#pragma once

#include <source_location>

#include <vulkan/vulkan.h>
#include <vk_mem_alloc.h>
#include <cstdint>
#include <limits>
#include <cstdlib>

#include "core/env_flag.hpp"

namespace wowee {
namespace rendering {

class VkContext;

struct AllocatedBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VmaAllocationInfo info{};
};

struct AllocatedImage {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VkImageView imageView = VK_NULL_HANDLE;
    VkExtent2D extent{};
    VkFormat format = VK_FORMAT_UNDEFINED;
};

// Destroying a handle and forgetting it, which the renderers do about two
// hundred and twenty times between them.
//
// Every one of those sites was the same four lines: test the handle, destroy
// it, set it back to VK_NULL_HANDLE. Written out, the last step is easy to
// leave off, and a handle that still holds a destroyed object is a double
// destroy the next time a shutdown runs. Taking the handle by reference makes
// forgetting it part of destroying it.

inline void destroy(VkDevice device, VkPipeline& pipeline) {
    if (pipeline == VK_NULL_HANDLE) return;
    vkDestroyPipeline(device, pipeline, nullptr);
    pipeline = VK_NULL_HANDLE;
}

inline void destroy(VkDevice device, VkPipelineLayout& layout) {
    if (layout == VK_NULL_HANDLE) return;
    vkDestroyPipelineLayout(device, layout, nullptr);
    layout = VK_NULL_HANDLE;
}

inline void destroy(VkDevice device, VkDescriptorSetLayout& layout) {
    if (layout == VK_NULL_HANDLE) return;
    vkDestroyDescriptorSetLayout(device, layout, nullptr);
    layout = VK_NULL_HANDLE;
}

inline void destroy(VkDevice device, VkDescriptorPool& pool) {
    if (pool == VK_NULL_HANDLE) return;
    vkDestroyDescriptorPool(device, pool, nullptr);
    pool = VK_NULL_HANDLE;
}

inline void destroy(VkDevice device, VkSampler& sampler) {
    if (sampler == VK_NULL_HANDLE) return;
    vkDestroySampler(device, sampler, nullptr);
    sampler = VK_NULL_HANDLE;
}

/// A buffer and its allocation go together, and forgetting one of the two is
/// the same fault as forgetting the handle.
inline void destroy(VmaAllocator allocator, VkBuffer& buffer, VmaAllocation& allocation) {
    if (buffer == VK_NULL_HANDLE) return;
    vmaDestroyBuffer(allocator, buffer, allocation);
    buffer = VK_NULL_HANDLE;
    allocation = VK_NULL_HANDLE;
}

/// A pipeline and the layout it was built with.
///
/// They are created together and every renderer releases them together, in
/// the same two calls behind the same null check - seven of them wrote it out.
/// Forgetting the layout leaks it for the run and nothing reports it.
inline void destroyPipeline(VkDevice device, VkPipeline& pipeline,
                            VkPipelineLayout& layout) {
    destroy(device, pipeline);
    destroy(device, layout);
}

/// Everything a particle system holds on the device.
///
/// MountDust and Weather are the same system with different sprites, and each
/// wrote this out: a pipeline, its layout, and one dynamic vertex buffer with
/// its allocation. A teardown that forgets one of the four leaks for the run,
/// and nothing reports it, so the two are better off unable to disagree.
inline void destroyParticleResources(VkDevice device, VmaAllocator allocator,
                                     VkPipeline& pipeline,
                                     VkPipelineLayout& layout,
                                     VkBuffer& vertexBuffer,
                                     VmaAllocation& vertexAllocation) {
    destroyPipeline(device, pipeline, layout);
    destroy(allocator, vertexBuffer, vertexAllocation);
}

// Buffer creation. `pool`: a custom VMA pool to take it from (VK_NULL_HANDLE
// for the default ones). A buffer of kDedicatedBytes or more has memory of its
// own, so freeing it gives the memory back: in a shared block, what the
// streaming placed beside it after it kept the block - some 800 MB of the
// ray tracing's held on after it was switched off.
inline constexpr VkDeviceSize kDedicatedBytes = 32ull << 20;
AllocatedBuffer createBuffer(VmaAllocator allocator, VkDeviceSize size,
    VkBufferUsageFlags usage, VmaMemoryUsage memoryUsage, VmaPool pool = VK_NULL_HANDLE);

void destroyBuffer(VmaAllocator allocator, AllocatedBuffer& buffer);

// Buffers the CPU writes and the GPU reads (VMA_MEMORY_USAGE_CPU_TO_GPU) on a
// GPU with a small host-visible video memory window (the 214-256 MB "BAR"
// heap of a discrete card without resizable BAR). Drivers report that heap as
// wholly used, so VMA sees no budget there and gives every such buffer a
// vkAllocateMemory of its own - some 5400 device-memory objects in Dalaran,
// past the 4096 maxMemoryAllocationCount many drivers report. VkContext then
// makes a custom pool of fixed-size blocks on that same memory type, and
// these take their buffers from it: the same memory, far fewer objects.
struct HostWritePool {
    VmaAllocator allocator = VK_NULL_HANDLE;
    VmaPool pool = VK_NULL_HANDLE;
    uint32_t memoryType = 0;
    VkMemoryPropertyFlags flags = 0;  ///< the memory type's property flags
    VkBufferUsageFlags usage = 0;     ///< buffers of these usages (or fewer) can take the type
    VkDeviceSize blockSize = 0;
    uint32_t maxBlocks = 0;
};
/// Set once the allocator exists (pool VK_NULL_HANDLE: none - the GPU has no
/// such window), and cleared again before the allocator goes.
void setHostWritePool(const HostWritePool& pool);
HostWritePool hostWritePool();
/// How often a buffer found the pool full and it could not grow (the driver
/// refused a block, or the cap); /mem.
uint32_t hostWritePoolGrowthRefusals();

/// vmaCreateBuffer, taking a CPU_TO_GPU buffer from the host-write pool when
/// there is one and the buffer fits it; anything else - and whatever the pool
/// cannot take (full, too big) - goes the default way, as before.
VkResult createVmaBuffer(VmaAllocator allocator, const VkBufferCreateInfo* bufferInfo,
                         const VmaAllocationCreateInfo* allocInfo, ::VkBuffer* buffer,
                         VmaAllocation* allocation, VmaAllocationInfo* info);

/// The last allocation createBuffer or createImage could not make for want
/// of memory (VK_ERROR_OUT_OF_DEVICE_MEMORY or _HOST_MEMORY): which, how many
/// bytes, and a serial that counts them, 0 for none yet. What turns the ray
/// tracing off with a reason rather than leaving it half made.
struct AllocationFailure {
    VkResult result = VK_SUCCESS;
    uint64_t bytes = 0;
    uint64_t serial = 0;
};
AllocationFailure lastAllocationFailure();

/// The same for the uploads alone - a staging buffer, or the buffer or image
/// the data goes into, that could not be made (uploadBuffer, VkTexture's
/// uploads, CubeTexture). An upload that fails leaves its owner without what
/// it draws; the application takes it as the world not fitting in memory and
/// goes back to the login screen rather than carry on with holes in it.
AllocationFailure lastUploadFailure();
void noteUploadFailure(uint64_t bytes);

// Image creation
AllocatedImage createImage(VkDevice device, VmaAllocator allocator,
    uint32_t width, uint32_t height, VkFormat format,
    VkImageUsageFlags usage, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT,
    uint32_t mipLevels = 1,
    /// Defaulted, so the allocation records who asked for it without any call
    /// site having to say. Used only to name the allocation for the shutdown
    /// leak dump.
    std::source_location where = std::source_location::current());

void destroyImage(VkDevice device, VmaAllocator allocator, AllocatedImage& image);

/// Give a Vulkan object a name the validation layer will print.
///
/// The leak report at vkDestroyDevice lists what was never destroyed as bare
/// handles - "VkImage 0x2f7ce000002f7ce" - which says nothing about where it
/// came from. Named, the same line carries the file and line that created it,
/// which is how the VMA allocation names turned the last leak hunt from
/// guesswork into a lookup.
///
/// Does nothing when VK_EXT_debug_utils is absent, so it costs nothing in a
/// build without validation.
void setObjectName(VkDevice device, VkObjectType type, uint64_t handle, const char* name);

/// Set by VkContext once the device exists; nullptr disables naming.
void setObjectNameFn(PFN_vkSetDebugUtilsObjectNameEXT fn);

/// Whether naming resolved, which is true exactly when validation is on.
/// Used to gate logging that only matters while chasing a leak report.
bool isObjectNamingActive();

/// Record a dependency described the synchronization2 way.
///
/// With VK_KHR_synchronization2 present this is vkCmdPipelineBarrier2KHR.
/// Without it the same dependency is lowered to vkCmdPipelineBarrier: the
/// per-barrier stage masks are ORed into the single pair the legacy call
/// takes, which is the only thing a legacy barrier could express anyway.
///
/// Barriers are written once, in the newer form, on both paths.
void cmdPipelineBarrier2(VkCommandBuffer cmd, const VkDependencyInfo& dep);

/// Set by VkContext once the device exists; nullptr selects the legacy path.
/// One device per process, which VkContext already assumes.
void setPipelineBarrier2Fn(PFN_vkCmdPipelineBarrier2KHR fn);

// Image layout transitions
void transitionImageLayout(VkCommandBuffer cmd, VkImage image,
    VkImageLayout oldLayout, VkImageLayout newLayout,
    VkPipelineStageFlags srcStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
    VkPipelineStageFlags dstStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

// Staging upload helper - copies CPU data to a GPU-local buffer
AllocatedBuffer uploadBuffer(VkContext& ctx, const void* data, VkDeviceSize size,
    VkBufferUsageFlags usage);

/// The same, into a buffer that already exists.
///
/// The staging buffer outlives the call. immediateSubmit does not submit while
/// an upload batch is open, so it records the copy and returns; destroying the
/// source at that point frees memory the GPU has not read yet, and what lands
/// in the target is whatever the allocator handed back. The grass field found
/// that one: it came out of the copy in patches that popped in and out as it
/// was rebuilt.
///
/// Inside a batch the staging goes with the batch, as uploadBuffer's does:
/// freed once the batch's own fence has passed, and counted so the batch is
/// submitted at all (a batch holding no staging is dropped unsubmitted). A
/// frame slot's fence was not enough - the streaming finalize submits its
/// batch before beginFrame, which frees the slot's queue after waiting for a
/// frame that came before the batch.
///
/// False when the staging buffer could not be made or mapped, in which case
/// the target is untouched. `targetOffset`: where in the target it lands.
bool uploadIntoBuffer(VkContext& ctx, const void* data, VkDeviceSize size,
    VkBuffer target, VkDeviceSize targetOffset = 0);

// Environment variable utility functions
inline size_t envSizeMBOrDefault(const char* name, size_t defMb) {
    const char* v = std::getenv(name);
    if (!v || !*v) return defMb;
    char* end = nullptr;
    unsigned long long mb = std::strtoull(v, &end, 10);
    if (end == v || mb == 0) return defMb;
    if (mb > (std::numeric_limits<size_t>::max() / (1024ull * 1024ull))) return defMb;
    return static_cast<size_t>(mb);
}

inline size_t envSizeOrDefault(const char* name, size_t defValue) {
    const char* v = std::getenv(name);
    if (!v || !*v) return defValue;
    char* end = nullptr;
    unsigned long long n = std::strtoull(v, &end, 10);
    if (end == v || n == 0) return defValue;
    return static_cast<size_t>(n);
}

// Opt-in rendering diagnostics, read once per process. These exist to bisect a
// visual artifact to the subsystem that draws it: turn one off and see whether
// the artifact survives.
//
// Through the one reader in core/env_flag.hpp. This was a third rule: only the
// exact string "0" disabled, so WOWEE_M2_NO_PARTICLES=off switched the
// suppression on - the opposite of what anyone typing it means, on a flag
// whose whole job is to be turned on and off while chasing an artifact.
inline bool envFlagEnabled(const char* name) {
    return core::envFlagEnabled(name, false);
}

} // namespace rendering
} // namespace wowee
