// Host image copy only where its usage bit leaves the texture in the memory
// type it would have had (host_copy_memory.hpp). The tables are the memory
// types an NVIDIA desktop driver reports and one shared heap; the type bits
// are the ones its RGBA8 probe images report with and without HOST_TRANSFER.
#include <catch_amalgamated.hpp>

#include "rendering/host_copy_memory.hpp"

using namespace wowee::rendering::host_copy_memory;

namespace {
VkPhysicalDeviceMemoryProperties nvidiaLike() {
    VkPhysicalDeviceMemoryProperties mp{};
    mp.memoryHeapCount = 3;
    mp.memoryHeaps[0] = {8ull << 30, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
    mp.memoryHeaps[1] = {16ull << 30, 0};
    mp.memoryHeaps[2] = {214ull << 20, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
    constexpr VkMemoryPropertyFlags local = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    constexpr VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    mp.memoryTypeCount = 6;
    mp.memoryTypes[0] = {0, 1};
    mp.memoryTypes[1] = {local, 0};
    mp.memoryTypes[2] = {local, 0};
    mp.memoryTypes[3] = {host, 1};
    mp.memoryTypes[4] = {host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 1};
    mp.memoryTypes[5] = {local | host, 2};
    return mp;
}
}  // namespace

TEST_CASE("host copy that would put a texture in the mappable window keeps the staging path",
          "[host_copy_memory]") {
    const auto mp = nvidiaLike();
    // Without the bit the image goes to video memory, with it only the
    // host-visible types are allowed and the window is the device-local one.
    CHECK(preferredType(0x06, mp) == 1);
    CHECK(preferredType(0x38, mp) == 5);
    CHECK_FALSE(keepsMemoryType(0x06, 0x38, mp));
}

TEST_CASE("host copy that changes no memory type is kept", "[host_copy_memory]") {
    const auto mp = nvidiaLike();
    CHECK(keepsMemoryType(0x06, 0x06, mp));
    CHECK(keepsMemoryType(0x06, 0x02, mp));  // fewer types, the same pick

    // One shared heap (integrated GPUs, Apple): every type is device-local.
    VkPhysicalDeviceMemoryProperties shared{};
    shared.memoryHeapCount = 1;
    shared.memoryHeaps[0] = {8ull << 30, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
    shared.memoryTypeCount = 2;
    shared.memoryTypes[0] = {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0};
    shared.memoryTypes[1] = {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0};
    CHECK(keepsMemoryType(0x03, 0x03, shared));
}

TEST_CASE("no allowed type is no host copy", "[host_copy_memory]") {
    const auto mp = nvidiaLike();
    CHECK(preferredType(0, mp) == -1);
    CHECK_FALSE(keepsMemoryType(0, 0, mp));      // the probe image failed
    CHECK_FALSE(keepsMemoryType(0x06, 0, mp));
    // Only host memory allowed: the first allowed type.
    CHECK(preferredType(0x18, mp) == 3);
}
