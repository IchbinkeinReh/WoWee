#include "rendering/vk_utils.hpp"
#include "rendering/slow_allocation.hpp"
#include <atomic>
#include <chrono>
#include <mutex>

#include <cstdio>
#include "rendering/vk_context.hpp"
#include "core/logger.hpp"
#include <cstring>
#include <string>
#include <vector>

namespace wowee {
namespace rendering {

namespace {
std::mutex gFailureMutex;
AllocationFailure gFailure;
void noteFailure(VkResult r, uint64_t bytes) {
    if (r != VK_ERROR_OUT_OF_DEVICE_MEMORY && r != VK_ERROR_OUT_OF_HOST_MEMORY) return;
    std::lock_guard<std::mutex> lock(gFailureMutex);
    gFailure.result = r;
    gFailure.bytes = bytes;
    ++gFailure.serial;
}
}  // namespace

namespace {
std::mutex gSlowMutex;
int64_t gSlowLastMs = INT64_MIN;
// A call that held its thread for a second or more (slow_allocation.hpp):
// its size, whether it has memory of its own, and every heap's use and
// budget. Nothing is asked of the allocator below the threshold.
void noteSlowAllocation(VmaAllocator allocator, VmaAllocation allocation, const char* what,
                        std::chrono::steady_clock::time_point start) {
    const auto now = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(now - start).count();
    if (ms < slow_allocation::kReportFromMs) return;
    {
        std::lock_guard<std::mutex> lock(gSlowMutex);
        const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
        if (!slow_allocation::due(ms, nowMs, gSlowLastMs)) return;
    }
    uint64_t bytes = 0;
    bool dedicated = false;
    if (allocation != VK_NULL_HANDLE) {
        VmaAllocationInfo2 info{};
        vmaGetAllocationInfo2(allocator, allocation, &info);
        bytes = info.allocationInfo.size;
        dedicated = info.dedicatedMemory != VK_FALSE;
    }
    const VkPhysicalDeviceMemoryProperties* mp = nullptr;
    vmaGetMemoryProperties(allocator, &mp);
    std::vector<slow_allocation::HeapUse> heaps;
    if (mp) {
        std::vector<VmaBudget> budgets(mp->memoryHeapCount);
        vmaGetHeapBudgets(allocator, budgets.data());
        for (const VmaBudget& b : budgets) heaps.push_back({b.usage, b.budget});
    }
    LOG_WARNING(slow_allocation::line(what, ms, bytes, dedicated, heaps.data(),
                                      static_cast<uint32_t>(heaps.size())));
}
}  // namespace

AllocationFailure lastAllocationFailure() {
    std::lock_guard<std::mutex> lock(gFailureMutex);
    return gFailure;
}

namespace {
AllocationFailure gUploadFailure;
}  // namespace

AllocationFailure lastUploadFailure() {
    std::lock_guard<std::mutex> lock(gFailureMutex);
    return gUploadFailure;
}

void noteUploadFailure(uint64_t bytes) {
    std::lock_guard<std::mutex> lock(gFailureMutex);
    gUploadFailure.result = gFailure.result != VK_SUCCESS ? gFailure.result : VK_ERROR_OUT_OF_HOST_MEMORY;
    gUploadFailure.bytes = bytes;
    ++gUploadFailure.serial;
}

namespace {
// Written while no renderer allocates (allocator creation / teardown); read
// under the lock, which costs nothing beside a vmaCreateBuffer.
std::mutex gHostWritePoolMutex;
HostWritePool gHostWritePool;
// Set once a buffer found the pool full and no new block came (the driver
// refused it, or the cap): the following ones look only in the blocks there
// are, so none pays a failed vkAllocateMemory on its way to the default path.
// After kPoolGrowRetry such fallbacks one try may make a block again.
constexpr uint32_t kPoolGrowRetry = 256;
std::atomic<bool> gPoolNoGrow{false};
std::atomic<uint32_t> gPoolFallbacks{0};
std::atomic<uint32_t> gPoolGrowRefusals{0};
std::atomic<bool> gPoolRefusalProbed{false};

// Once per run, at the pool's first refused growth: which sizes the driver
// still gives on that memory type (one dedicated try each, freed at once),
// and the heap's budget then. Measurement only - it decides the block size.
void logPoolRefusal(VmaAllocator allocator, const HostWritePool& p, VkResult result) {
    if (gPoolRefusalProbed.exchange(true, std::memory_order_relaxed)) return;
    std::string sizes;
    for (VkDeviceSize size = p.blockSize; size >= (256ull << 10); size /= 2) {
        VkMemoryRequirements req{};
        req.size = size;
        req.alignment = 65536;
        req.memoryTypeBits = 1u << p.memoryType;
        VmaAllocationCreateInfo ci{};
        ci.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        ci.memoryTypeBits = 1u << p.memoryType;
        VmaAllocation a = VK_NULL_HANDLE;
        const VkResult r = vmaAllocateMemory(allocator, &req, &ci, &a, nullptr);
        if (r == VK_SUCCESS) vmaFreeMemory(allocator, a);
        char part[48];
        std::snprintf(part, sizeof(part), "%s%llu KB %s", sizes.empty() ? "" : ", ",
                      static_cast<unsigned long long>(size >> 10), r == VK_SUCCESS ? "ok" : "refused");
        sizes += part;
    }
    const VkPhysicalDeviceMemoryProperties* mp = nullptr;
    vmaGetMemoryProperties(allocator, &mp);
    unsigned long long usage = 0, budget = 0, ours = 0;
    if (mp && p.memoryType < mp->memoryTypeCount) {
        std::vector<VmaBudget> budgets(mp->memoryHeapCount);
        vmaGetHeapBudgets(allocator, budgets.data());
        const VmaBudget& b = budgets[mp->memoryTypes[p.memoryType].heapIndex];
        usage = b.usage >> 20;
        budget = b.budget >> 20;
        ours = b.statistics.blockBytes >> 20;
    }
    LOG_INFO("Host-write pool: first refused block (VkResult ", static_cast<int>(result),
             "); heap ours ", ours, " MB, process uses ", usage, " of ", budget,
             " MB budget; dedicated tries on memory type ", p.memoryType, ": ", sizes);
}
}  // namespace

void setHostWritePool(const HostWritePool& pool) {
    std::lock_guard<std::mutex> lock(gHostWritePoolMutex);
    gHostWritePool = pool;
    gPoolNoGrow.store(false, std::memory_order_relaxed);
    gPoolFallbacks.store(0, std::memory_order_relaxed);
    gPoolGrowRefusals.store(0, std::memory_order_relaxed);
}

uint32_t hostWritePoolGrowthRefusals() {
    return gPoolGrowRefusals.load(std::memory_order_relaxed);
}

HostWritePool hostWritePool() {
    std::lock_guard<std::mutex> lock(gHostWritePoolMutex);
    return gHostWritePool;
}

namespace {
VkResult createVmaBufferUntimed(VmaAllocator allocator, const VkBufferCreateInfo* bufferInfo,
                                const VmaAllocationCreateInfo* allocInfo, ::VkBuffer* buffer,
                                VmaAllocation* allocation, VmaAllocationInfo* info) {
    if (bufferInfo && allocInfo && allocInfo->usage == VMA_MEMORY_USAGE_CPU_TO_GPU &&
        allocInfo->pool == VK_NULL_HANDLE &&
        (allocInfo->flags & (VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT |
                             VMA_ALLOCATION_CREATE_NEVER_ALLOCATE_BIT |
                             VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT)) == 0) {
        const HostWritePool p = hostWritePool();
        // Only what the default path would have put on the same memory type:
        // a usage the pool's type was checked for (a buffer of fewer usage
        // bits accepts at least the same types), no create flags, and no
        // flags asked for that the type lacks. Half a block at most, so a
        // big buffer does not take a block for itself.
        if (p.pool != VK_NULL_HANDLE && p.allocator == allocator && bufferInfo->flags == 0 &&
            (bufferInfo->usage & ~p.usage) == 0 && bufferInfo->size <= p.blockSize / 2 &&
            (allocInfo->requiredFlags & ~p.flags) == 0 && (allocInfo->preferredFlags & ~p.flags) == 0 &&
            (allocInfo->memoryTypeBits == 0 || (allocInfo->memoryTypeBits & (1u << p.memoryType)) != 0)) {
            VmaAllocationCreateInfo pooled = *allocInfo;
            pooled.pool = p.pool;
            const bool noGrow = gPoolNoGrow.load(std::memory_order_relaxed);
            if (noGrow) pooled.flags |= VMA_ALLOCATION_CREATE_NEVER_ALLOCATE_BIT;
            const VkResult pooledResult = vmaCreateBuffer(allocator, bufferInfo, &pooled, buffer, allocation, info);
            if (pooledResult == VK_SUCCESS)
                return VK_SUCCESS;
            // The pool's blocks are full and no new one came (the driver
            // refused it, or the cap): the default path, as before the pool.
            if (!noGrow) {
                gPoolNoGrow.store(true, std::memory_order_relaxed);
                gPoolGrowRefusals.fetch_add(1, std::memory_order_relaxed);
                logPoolRefusal(allocator, p, pooledResult);
            } else if (gPoolFallbacks.fetch_add(1, std::memory_order_relaxed) + 1 >= kPoolGrowRetry) {
                gPoolFallbacks.store(0, std::memory_order_relaxed);
                gPoolNoGrow.store(false, std::memory_order_relaxed);
            }
        }
    }
    return vmaCreateBuffer(allocator, bufferInfo, allocInfo, buffer, allocation, info);
}
}  // namespace

VkResult createVmaBuffer(VmaAllocator allocator, const VkBufferCreateInfo* bufferInfo,
                         const VmaAllocationCreateInfo* allocInfo, ::VkBuffer* buffer,
                         VmaAllocation* allocation, VmaAllocationInfo* info) {
    const auto start = std::chrono::steady_clock::now();
    const VkResult r = createVmaBufferUntimed(allocator, bufferInfo, allocInfo, buffer, allocation, info);
    noteSlowAllocation(allocator, r == VK_SUCCESS && allocation ? *allocation : VK_NULL_HANDLE, "buffer", start);
    return r;
}

AllocatedBuffer createBuffer(VmaAllocator allocator, VkDeviceSize size,
    VkBufferUsageFlags usage, VmaMemoryUsage memoryUsage, VmaPool pool)
{
    AllocatedBuffer result{};

    VkBufferCreateInfo bufInfo{};
    bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufInfo.size = size;
    bufInfo.usage = usage;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = memoryUsage;
    if (memoryUsage == VMA_MEMORY_USAGE_CPU_TO_GPU || memoryUsage == VMA_MEMORY_USAGE_CPU_ONLY) {
        allocInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    }
    allocInfo.pool = pool;
    // A readback buffer (GPU_TO_CPU) lives for one read - the grass cull
    // report, the M2 geometry read when the ray tracing comes on - so it has
    // memory of its own, given back with it: in a shared block VMA keeps the
    // emptied block (32 MB, the first one in the host heap) for good.
    if (pool == VK_NULL_HANDLE && (size >= kDedicatedBytes || memoryUsage == VMA_MEMORY_USAGE_GPU_TO_CPU)) {
        allocInfo.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    }

    if (const VkResult r = createVmaBuffer(allocator, &bufInfo, &allocInfo,
            &result.buffer, &result.allocation, &result.info); r != VK_SUCCESS) {
        LOG_ERROR("Failed to create VMA buffer (size=", size, "): ", static_cast<int>(r));
        noteFailure(r, size);
    }

    return result;
}

void destroyBuffer(VmaAllocator allocator, AllocatedBuffer& buffer) {
    destroy(allocator, buffer.buffer, buffer.allocation);
}

AllocatedImage createImage(VkDevice device, VmaAllocator allocator,
    uint32_t width, uint32_t height, VkFormat format,
    VkImageUsageFlags usage, VkSampleCountFlagBits samples, uint32_t mipLevels,
    std::source_location where) {
    AllocatedImage result{};
    result.extent = {.width = width, .height = height};
    result.format = format;

    VkImageCreateInfo imgInfo{};
    imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = format;
    imgInfo.extent = {.width = width, .height = height, .depth = 1};
    imgInfo.mipLevels = mipLevels;
    imgInfo.arrayLayers = 1;
    imgInfo.samples = samples;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage = usage;
    imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_GPU_ONLY;
    // A render target of a screen's size has memory of its own, for the same
    // reason as a large buffer (createBuffer): freed, it is given back.
    const bool target = (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                  VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) != 0;
    if (target && uint64_t(width) * height * uint32_t(samples) >= (1u << 21)) {
        allocInfo.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    }

    const auto allocStart = std::chrono::steady_clock::now();
    const VkResult imageResult = vmaCreateImage(allocator, &imgInfo, &allocInfo,
                                                &result.image, &result.allocation, nullptr);
    {
        char what[48];
        std::snprintf(what, sizeof(what), "image %ux%u", width, height);
        noteSlowAllocation(allocator, imageResult == VK_SUCCESS ? result.allocation : VK_NULL_HANDLE, what,
                           allocStart);
    }
    if (const VkResult r = imageResult; r != VK_SUCCESS) {
        LOG_ERROR("Failed to create VMA image (", width, "x", height, " fmt=",
                  static_cast<int>(format), " usage=", usage, "): ", static_cast<int>(r));
        // The size is not known without the image; its texels at 8 bytes
        // a sample are near enough for the dialog.
        noteFailure(r, uint64_t(width) * height * uint32_t(samples) * 8);
        return result;
    }

    // Name it by shape, so an allocation that survives shutdown can be traced
    // back from the leak dump to whatever asked for an image this size.
    {
        char name[64];
        const char* file = where.file_name();
        if (const char* slash = std::strrchr(file, '/')) file = slash + 1;
        std::snprintf(name, sizeof(name), "img %ux%u mips=%u fmt=%d from %s:%u",
                      width, height, mipLevels, static_cast<int>(format),
                      file, where.line());
        vmaSetAllocationName(allocator, result.allocation, name);
        setObjectName(device, VK_OBJECT_TYPE_IMAGE,
                      reinterpret_cast<uint64_t>(result.image), name);
    }

    // Create image view
    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = result.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = format;

    // Determine aspect mask from format
    if (format == VK_FORMAT_D32_SFLOAT || format == VK_FORMAT_D16_UNORM ||
        format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_D32_SFLOAT_S8_UINT) {
        viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    } else {
        viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    }
    viewInfo.subresourceRange.baseMipLevel = 0;
    viewInfo.subresourceRange.levelCount = mipLevels;
    viewInfo.subresourceRange.baseArrayLayer = 0;
    viewInfo.subresourceRange.layerCount = 1;

    if (vkCreateImageView(device, &viewInfo, nullptr, &result.imageView) != VK_SUCCESS) {
        LOG_ERROR("Failed to create image view");
    }

    return result;
}

void destroyImage(VkDevice device, VmaAllocator allocator, AllocatedImage& image) {
    if (image.imageView) {
        vkDestroyImageView(device, image.imageView, nullptr);
        image.imageView = VK_NULL_HANDLE;
    }
    if (image.image) {
        vmaDestroyImage(allocator, image.image, image.allocation);
        image.image = VK_NULL_HANDLE;
        image.allocation = VK_NULL_HANDLE;
    }
}

namespace {

/// The device's vkCmdPipelineBarrier2KHR, or nullptr for the legacy path.
PFN_vkCmdPipelineBarrier2KHR gPipelineBarrier2 = nullptr;

/// vkSetDebugUtilsObjectNameEXT, or nullptr when validation is off.
PFN_vkSetDebugUtilsObjectNameEXT gSetObjectName = nullptr;

/// synchronization2 stage and access masks are 64 bits and the legacy ones
/// are 32. The bits above 32 are the stages synchronization2 added and have
/// no legacy spelling, so a mask that uses one is widened to the coarsest
/// legacy equivalent instead. That waits for more than it needs, never less.
VkPipelineStageFlags lowerStages(VkPipelineStageFlags2 stages, bool isSource) {
    if ((stages >> 32) != 0) return VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    if (stages == 0) {
        // VK_PIPELINE_STAGE_2_NONE is legal; a legacy mask of zero is not.
        return isSource ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                        : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    }
    return static_cast<VkPipelineStageFlags>(stages);
}

VkAccessFlags lowerAccess(VkAccessFlags2 access) {
    if ((access >> 32) != 0) {
        return VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    }
    return static_cast<VkAccessFlags>(access);
}

} // namespace

void setPipelineBarrier2Fn(PFN_vkCmdPipelineBarrier2KHR fn) {
    gPipelineBarrier2 = fn;
}

void setObjectNameFn(PFN_vkSetDebugUtilsObjectNameEXT fn) {
    gSetObjectName = fn;
}

bool isObjectNamingActive() { return gSetObjectName != nullptr; }

void setObjectName(VkDevice device, VkObjectType type, uint64_t handle, const char* name) {
    if (gSetObjectName == nullptr || handle == 0) return;
    VkDebugUtilsObjectNameInfoEXT info{};
    info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
    info.objectType = type;
    info.objectHandle = handle;
    info.pObjectName = name;
    gSetObjectName(device, &info);
}

void cmdPipelineBarrier2(VkCommandBuffer cmd, const VkDependencyInfo& dep) {
    if (gPipelineBarrier2 != nullptr) {
        gPipelineBarrier2(cmd, &dep);
        return;
    }

    VkPipelineStageFlags2 srcStages = 0;
    VkPipelineStageFlags2 dstStages = 0;

    std::vector<VkMemoryBarrier> mems;
    mems.reserve(dep.memoryBarrierCount);
    for (uint32_t i = 0; i < dep.memoryBarrierCount; ++i) {
        const VkMemoryBarrier2& b = dep.pMemoryBarriers[i];
        srcStages |= b.srcStageMask;
        dstStages |= b.dstStageMask;
        mems.push_back({.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                        .pNext = nullptr,
                        .srcAccessMask = lowerAccess(b.srcAccessMask),
                        .dstAccessMask = lowerAccess(b.dstAccessMask)});
    }

    std::vector<VkBufferMemoryBarrier> bufs;
    bufs.reserve(dep.bufferMemoryBarrierCount);
    for (uint32_t i = 0; i < dep.bufferMemoryBarrierCount; ++i) {
        const VkBufferMemoryBarrier2& b = dep.pBufferMemoryBarriers[i];
        srcStages |= b.srcStageMask;
        dstStages |= b.dstStageMask;
        bufs.push_back({.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                        .pNext = nullptr,
                        .srcAccessMask = lowerAccess(b.srcAccessMask),
                        .dstAccessMask = lowerAccess(b.dstAccessMask),
                        .srcQueueFamilyIndex = b.srcQueueFamilyIndex,
                        .dstQueueFamilyIndex = b.dstQueueFamilyIndex,
                        .buffer = b.buffer,
                        .offset = b.offset,
                        .size = b.size});
    }

    std::vector<VkImageMemoryBarrier> imgs;
    imgs.reserve(dep.imageMemoryBarrierCount);
    for (uint32_t i = 0; i < dep.imageMemoryBarrierCount; ++i) {
        const VkImageMemoryBarrier2& b = dep.pImageMemoryBarriers[i];
        srcStages |= b.srcStageMask;
        dstStages |= b.dstStageMask;
        imgs.push_back({.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                        .pNext = nullptr,
                        .srcAccessMask = lowerAccess(b.srcAccessMask),
                        .dstAccessMask = lowerAccess(b.dstAccessMask),
                        .oldLayout = b.oldLayout,
                        .newLayout = b.newLayout,
                        .srcQueueFamilyIndex = b.srcQueueFamilyIndex,
                        .dstQueueFamilyIndex = b.dstQueueFamilyIndex,
                        .image = b.image,
                        .subresourceRange = b.subresourceRange});
    }

    vkCmdPipelineBarrier(cmd,
                         lowerStages(srcStages, true),
                         lowerStages(dstStages, false),
                         dep.dependencyFlags,
                         static_cast<uint32_t>(mems.size()), mems.empty() ? nullptr : mems.data(),
                         static_cast<uint32_t>(bufs.size()), bufs.empty() ? nullptr : bufs.data(),
                         static_cast<uint32_t>(imgs.size()), imgs.empty() ? nullptr : imgs.data());
}

void transitionImageLayout(VkCommandBuffer cmd, VkImage image,
    VkImageLayout oldLayout, VkImageLayout newLayout,
    VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage)
{
    // The stage masks are the caller's legacy flags widened. synchronization2
    // defines its first 32 stage and access bits to the same values, so a
    // VK_PIPELINE_STAGE_* constant is already a valid VK_PIPELINE_STAGE_2_*
    // one and no call site has to change.
    VkImageMemoryBarrier2 barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    barrier.srcStageMask = srcStage;
    barrier.dstStageMask = dstStage;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;

    if (newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL ||
        newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    } else {
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    }

    // Set access masks based on layouts
    switch (oldLayout) {
        case VK_IMAGE_LAYOUT_UNDEFINED:
            barrier.srcAccessMask = 0;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            break;
        default:
            barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            break;
    }

    switch (newLayout) {
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
            barrier.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
            barrier.dstAccessMask = 0;
            break;
        default:
            barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
            break;
    }

    VkDependencyInfo dep{};
    dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &barrier;
    cmdPipelineBarrier2(cmd, dep);
}

AllocatedBuffer uploadBuffer(VkContext& ctx, const void* data, VkDeviceSize size,
    VkBufferUsageFlags usage)
{
    // Create staging buffer. Out of memory it is not there to write into:
    // mapping a buffer that was never made was an access violation - the
    // client gone, where an empty buffer is something its callers handle.
    AllocatedBuffer staging = createBuffer(ctx.getAllocator(), size,
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VMA_MEMORY_USAGE_CPU_ONLY);
    if (staging.buffer == VK_NULL_HANDLE) {
        noteUploadFailure(size);
        return {};
    }

    // Copy data to staging
    void* mapped = nullptr;
    if (vmaMapMemory(ctx.getAllocator(), staging.allocation, &mapped) != VK_SUCCESS) {
        destroyBuffer(ctx.getAllocator(), staging);
        noteUploadFailure(size);
        return {};
    }
    std::memcpy(mapped, data, size);
    vmaUnmapMemory(ctx.getAllocator(), staging.allocation);

    // Create GPU buffer
    AllocatedBuffer gpuBuffer = createBuffer(ctx.getAllocator(), size,
        usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VMA_MEMORY_USAGE_GPU_ONLY);
    if (gpuBuffer.buffer == VK_NULL_HANDLE) {
        destroyBuffer(ctx.getAllocator(), staging);
        noteUploadFailure(size);
        return {};
    }

    // Copy staging -> GPU
    ctx.immediateSubmit([&](VkCommandBuffer cmd) {
        VkBufferCopy copyRegion{};
        copyRegion.size = size;
        vkCmdCopyBuffer(cmd, staging.buffer, gpuBuffer.buffer, 1, &copyRegion);
    });

    // Destroy staging buffer (deferred if in batch mode)
    if (ctx.isInUploadBatch()) {
        ctx.deferStagingCleanup(staging);
    } else {
        destroyBuffer(ctx.getAllocator(), staging);
    }

    return gpuBuffer;
}

bool uploadIntoBuffer(VkContext& ctx, const void* data, VkDeviceSize size,
                      VkBuffer target, VkDeviceSize targetOffset) {
    if (target == VK_NULL_HANDLE || size == 0) return false;

    AllocatedBuffer staging = createBuffer(ctx.getAllocator(), size,
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VMA_MEMORY_USAGE_CPU_ONLY);
    if (staging.buffer == VK_NULL_HANDLE) {
        noteUploadFailure(size);
        return false;
    }

    void* mapped = nullptr;
    if (vmaMapMemory(ctx.getAllocator(), staging.allocation, &mapped) != VK_SUCCESS) {
        destroyBuffer(ctx.getAllocator(), staging);
        noteUploadFailure(size);
        return false;
    }
    std::memcpy(mapped, data, size);
    vmaUnmapMemory(ctx.getAllocator(), staging.allocation);

    ctx.immediateSubmit([&](VkCommandBuffer cmd) {
        VkBufferCopy region{};
        region.dstOffset = targetOffset;
        region.size = size;
        vkCmdCopyBuffer(cmd, staging.buffer, target, 1, &region);
    });

    // See the header: in a batch the copy is not submitted yet, so the staging
    // buffer goes with the batch, once its fence has passed. Otherwise the
    // immediate submit above has already been waited on.
    if (ctx.isInUploadBatch()) {
        ctx.deferStagingCleanup(staging);
    } else {
        destroyBuffer(ctx.getAllocator(), staging);
    }
    return true;
}

} // namespace rendering
} // namespace wowee
