#pragma once

// Whether host image copy keeps a texture where it would be without it.
//
// VK_EXT_host_image_copy lets a single-level texture skip its staging buffer:
// the pixels go into the image from the host. The usage bit it needs can
// narrow the memory types the image may live in. On NVIDIA it does: an RGBA8
// image with HOST_TRANSFER usage may only go to the host-visible types, and the
// device-local one among them is the small window of video memory the CPU can
// map (214 MB here, already over its budget). Every terrain blend map went
// there; once it was full each 16 KB map took memory of its own, and the
// driver's paging of that window held the load's upload waits for 1.5 to 3 s
// with a frame-less loading screen, though the copies themselves took 1 to 3
// ms of GPU time.
//
// So host copy is used for a format only where the type picked for its image
// is the one picked without the usage bit: the same pick VMA makes for a
// GPU-only image (the first device-local type allowed, else the first allowed).
#include <vulkan/vulkan.h>
#include <cstdint>

namespace wowee::rendering::host_copy_memory {

// The memory type a GPU-only image with these allowed types is put in, -1 for
// none.
inline int preferredType(uint32_t typeBits, const VkPhysicalDeviceMemoryProperties& mp) {
    int firstAllowed = -1;
    for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; ++i) {
        if ((typeBits & (1u << i)) == 0) continue;
        if (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) return static_cast<int>(i);
        if (firstAllowed < 0) firstAllowed = static_cast<int>(i);
    }
    return firstAllowed;
}

// True when the image with host transfer usage (hostBits) lands in the type
// the plain one (plainBits) would.
inline bool keepsMemoryType(uint32_t plainBits, uint32_t hostBits, const VkPhysicalDeviceMemoryProperties& mp) {
    const int plain = preferredType(plainBits, mp);
    return plain >= 0 && plain == preferredType(hostBits, mp);
}

}  // namespace wowee::rendering::host_copy_memory
