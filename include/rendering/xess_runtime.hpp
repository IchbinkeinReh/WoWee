#pragma once

// Intel's XeSS Super Resolution, loaded at run time (libxess.dll beside the
// executable). Nothing of it is linked: a build without the SDK
// (WOWEE_XESS_SDK_DIR), a machine without the DLL, or a GPU without what it
// needs only makes the "XeSS" choice unavailable, with the reason
// (unavailableReason), and never stops the client.
//
// The DLL is Intel's binary, used unmodified under its licence, which ships
// beside it (LICENSE.txt and third-party-programs.txt, renamed with the
// libxess- prefix). It is Windows x86-64 only.

#include <string>
#include <vector>
#include <vulkan/vulkan.h>

#if WOWEE_HAS_XESS
#include <xess/xess.h>
#include <xess/xess_vk.h>
#endif

namespace wowee {
namespace rendering {

class XessRuntime {
public:
    /// The one runtime, loaded on the first call that needs it.
    static XessRuntime& get();

    /// Loads libxess.dll from the executable's folder and finds its entry
    /// points; false, with the reason, where it cannot. Once.
    bool load();
    [[nodiscard]] bool loaded() const { return loaded_; }

    /// Why XeSS cannot run here, or "" where it can as far as is known.
    [[nodiscard]] const std::string& unavailableReason() const { return reason_; }
    /// Something found later (the device, its features, a failed context)
    /// rules it out: the first reason given stays.
    void markUnavailable(const std::string& why);

    /// The instance extensions XeSS asks for, and the Vulkan version it wants
    /// at least. Empty where it is not loaded.
    std::vector<const char*> requiredInstanceExtensions(uint32_t& minApiVersion);
    /// The device extensions it asks for on this physical device.
    std::vector<const char*> requiredDeviceExtensions(VkInstance instance, VkPhysicalDevice physicalDevice);
    /// The device features it asks for, filled into a chain of the structures
    /// a device here is created with. A structure it adds that is none of
    /// these is named in `unknown`; the caller cannot enable what it does not
    /// know, and so must leave XeSS off.
    struct DeviceFeatures {
        VkPhysicalDeviceFeatures2 core{};
        VkPhysicalDeviceVulkan11Features v11{};
        VkPhysicalDeviceVulkan12Features v12{};
        VkPhysicalDeviceVulkan13Features v13{};
        VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT mutableDescriptor{};
        std::vector<VkStructureType> unknown;
    };
    bool requiredDeviceFeatures(VkInstance instance, VkPhysicalDevice physicalDevice, DeviceFeatures& out);

#if WOWEE_HAS_XESS
    // The entry points, valid while loaded().
    decltype(&xessGetVersion) getVersion = nullptr;
    decltype(&xessVKGetRequiredInstanceExtensions) vkGetRequiredInstanceExtensions = nullptr;
    decltype(&xessVKGetRequiredDeviceExtensions) vkGetRequiredDeviceExtensions = nullptr;
    decltype(&xessVKGetRequiredDeviceFeatures) vkGetRequiredDeviceFeatures = nullptr;
    decltype(&xessVKCreateContext) vkCreateContext = nullptr;
    decltype(&xessVKInit) vkInit = nullptr;
    decltype(&xessVKExecute) vkExecute = nullptr;
    decltype(&xessDestroyContext) destroyContext = nullptr;
    decltype(&xessSetVelocityScale) setVelocityScale = nullptr;
    decltype(&xessSetJitterScale) setJitterScale = nullptr;
    decltype(&xessGetInputResolution) getInputResolution = nullptr;
    decltype(&xessGetOptimalInputResolution) getOptimalInputResolution = nullptr;
    decltype(&xessForceLegacyScaleFactors) forceLegacyScaleFactors = nullptr;
    decltype(&xessSetLoggingCallback) setLoggingCallback = nullptr;
    decltype(&xessIsOptimalDriver) isOptimalDriver = nullptr;
#endif

private:
    XessRuntime() = default;
    bool tried_ = false;
    bool loaded_ = false;
    std::string reason_;
};

}  // namespace rendering
}  // namespace wowee
