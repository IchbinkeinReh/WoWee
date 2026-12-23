#include "rendering/xess_runtime.hpp"

#include "core/logger.hpp"

#include <algorithm>
#include <iterator>
#include <type_traits>

#if WOWEE_HAS_XESS && defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace wowee {
namespace rendering {

XessRuntime& XessRuntime::get() {
    static XessRuntime runtime;
    return runtime;
}

void XessRuntime::markUnavailable(const std::string& why) {
    if (reason_.empty()) {
        reason_ = why;
        LOG_WARNING("XeSS unavailable: ", why);
    }
}

#if WOWEE_HAS_XESS && defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))

bool XessRuntime::load() {
    if (tried_) return loaded_;
    tried_ = true;

    // Only from the executable's own folder, by its full path: never the
    // search path, where any folder could stand in a DLL of that name.
    wchar_t exePath[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        markUnavailable("the executable's folder could not be found");
        return false;
    }
    std::wstring dir(exePath, n);
    const std::size_t slash = dir.find_last_of(L"\\/");
    dir = slash == std::wstring::npos ? std::wstring() : dir.substr(0, slash + 1);
    const std::wstring dll = dir + L"libxess.dll";
    if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) {
        markUnavailable("libxess.dll is not beside the executable");
        return false;
    }
    HMODULE module = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module) {
        markUnavailable("libxess.dll could not be loaded (error " + std::to_string(GetLastError()) +
                        "; it needs the Microsoft Visual C++ runtime)");
        return false;
    }

    bool all = true;
    const auto find = [&](auto& fn, const char* name) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(
            reinterpret_cast<void*>(GetProcAddress(module, name)));
        if (!fn) {
            LOG_WARNING("XeSS: libxess.dll has no ", name);
            all = false;
        }
    };
    find(getVersion, "xessGetVersion");
    find(vkGetRequiredInstanceExtensions, "xessVKGetRequiredInstanceExtensions");
    find(vkGetRequiredDeviceExtensions, "xessVKGetRequiredDeviceExtensions");
    find(vkGetRequiredDeviceFeatures, "xessVKGetRequiredDeviceFeatures");
    find(vkCreateContext, "xessVKCreateContext");
    find(vkInit, "xessVKInit");
    find(vkExecute, "xessVKExecute");
    find(destroyContext, "xessDestroyContext");
    find(setVelocityScale, "xessSetVelocityScale");
    find(setJitterScale, "xessSetJitterScale");
    find(getInputResolution, "xessGetInputResolution");
    find(getOptimalInputResolution, "xessGetOptimalInputResolution");
    find(forceLegacyScaleFactors, "xessForceLegacyScaleFactors");
    find(setLoggingCallback, "xessSetLoggingCallback");
    find(isOptimalDriver, "xessIsOptimalDriver");
    if (!all) {
        FreeLibrary(module);
        markUnavailable("libxess.dll lacks entry points this client calls (an older XeSS?)");
        return false;
    }
    xess_version_t version{};
    if (getVersion(&version) == XESS_RESULT_SUCCESS) {
        LOG_INFO("XeSS: libxess.dll ", version.major, ".", version.minor, ".", version.patch, " loaded");
    }
    loaded_ = true;
    return true;
}

std::vector<const char*> XessRuntime::requiredInstanceExtensions(uint32_t& minApiVersion) {
    std::vector<const char*> out;
    minApiVersion = 0;
    if (!loaded_) return out;
    uint32_t count = 0;
    const char* const* names = nullptr;
    if (vkGetRequiredInstanceExtensions(&count, &names, &minApiVersion) != XESS_RESULT_SUCCESS) {
        markUnavailable("it did not say which instance extensions it needs");
        return out;
    }
    for (uint32_t i = 0; i < count && names; ++i) out.push_back(names[i]);
    return out;
}

std::vector<const char*> XessRuntime::requiredDeviceExtensions(VkInstance instance, VkPhysicalDevice physicalDevice) {
    std::vector<const char*> out;
    if (!loaded_) return out;
    uint32_t count = 0;
    const char* const* names = nullptr;
    const xess_result_t rc = vkGetRequiredDeviceExtensions(instance, physicalDevice, &count, &names);
    if (rc != XESS_RESULT_SUCCESS) {
        markUnavailable("it does not run on this GPU (device extensions: " + std::to_string(rc) + ")");
        return out;
    }
    for (uint32_t i = 0; i < count && names; ++i) out.push_back(names[i]);
    return out;
}

bool XessRuntime::requiredDeviceFeatures(VkInstance instance, VkPhysicalDevice physicalDevice,
                                         DeviceFeatures& out) {
    out = DeviceFeatures{};
    if (!loaded_) return false;
    // Handed over as a chain of our own, all zero, which XeSS fills in: the
    // fields it needs set, structures it needs and we did not offer appended.
    out.core.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    out.v11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    out.v12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    out.v13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    out.mutableDescriptor.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT;
    out.core.pNext = &out.v11;
    out.v11.pNext = &out.v12;
    out.v12.pNext = &out.v13;
    out.v13.pNext = &out.mutableDescriptor;
    void* chain = &out.core;
    const xess_result_t rc = vkGetRequiredDeviceFeatures(instance, physicalDevice, &chain);
    if (rc != XESS_RESULT_SUCCESS) {
        markUnavailable("it does not run on this GPU (device features: " + std::to_string(rc) + ")");
        return false;
    }
    // Whatever it linked in that is not ours, wherever in the chain (the
    // library owns those).
    const void* ours[] = {&out.core, &out.v11, &out.v12, &out.v13, &out.mutableDescriptor};
    int guard = 0;
    for (auto* node = static_cast<const VkBaseInStructure*>(chain); node && guard < 64;
         node = node->pNext, ++guard) {
        if (std::find(std::begin(ours), std::end(ours), node) == std::end(ours)) {
            out.unknown.push_back(node->sType);
        }
    }
    out.core.pNext = out.v11.pNext = out.v12.pNext = out.v13.pNext = out.mutableDescriptor.pNext = nullptr;
    return true;
}

#else

bool XessRuntime::load() {
    if (!tried_) {
        tried_ = true;
#if !WOWEE_HAS_XESS
        markUnavailable("this build has no XeSS (built without WOWEE_XESS_SDK_DIR)");
#else
        markUnavailable("XeSS runs on Windows x86-64 only");
#endif
    }
    return false;
}

std::vector<const char*> XessRuntime::requiredInstanceExtensions(uint32_t& minApiVersion) {
    minApiVersion = 0;
    return {};
}

std::vector<const char*> XessRuntime::requiredDeviceExtensions(VkInstance, VkPhysicalDevice) { return {}; }

bool XessRuntime::requiredDeviceFeatures(VkInstance, VkPhysicalDevice, DeviceFeatures& out) {
    out = DeviceFeatures{};
    return false;
}

#endif

}  // namespace rendering
}  // namespace wowee
