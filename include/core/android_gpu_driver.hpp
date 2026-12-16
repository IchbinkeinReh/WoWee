#pragma once

// A custom Vulkan driver on Android (user 2026-12-05): a driver package the
// player picked in the settings (e.g. Mesa Turnip for Adreno - a .zip with
// meta.json and the driver .so), loaded through libadrenotools the way the
// emulators load theirs. WoweeActivity unpacks the package into the app's own
// files and names it in the environment before the client starts:
//   WOWEE_GPU_DRIVER_DIR    the unpacked package's directory (ends in '/')
//   WOWEE_GPU_DRIVER_LIB    meta.json's libraryName, inside that directory
//   WOWEE_GPU_DRIVER_NAME   meta.json's name and version, for the log and UI
//   WOWEE_GPU_DRIVER_TRIAL  the marker removed at the first presented frame
//   WOWEE_NATIVE_LIB_DIR    the APK's extracted native libraries (the hooks)
//   WOWEE_GPU_DRIVER_FAILED a driver dropped because the last start with it
//                           never presented a frame
// Everything here is Android only; elsewhere none of it is compiled.

#if defined(__ANDROID__)

#include <string>

#include <vulkan/vulkan.h>

namespace wowee::core {

/// The custom driver's vkGetInstanceProcAddr, loaded on the first call; null
/// when none is chosen or it could not be loaded (the system driver then).
PFN_vkGetInstanceProcAddr androidCustomVulkanProcAddr();

/// Called after every successful present; the first one removes the trial
/// marker, so the next start keeps the custom driver.
void androidGpuDriverPresented();

struct AndroidGpuDriverStatus {
    bool active = false;      ///< this run draws through the custom driver
    std::string name;         ///< its name and version, when active
    std::string failed;       ///< a driver dropped at this start, if any
    std::string loadError;    ///< why the chosen one did not load, if it did not
    std::string chosen;       ///< what the next start will use ("" = system)
};
AndroidGpuDriverStatus androidGpuDriverStatus();

/// Opens the system's document picker for a driver .zip (WoweeActivity).
void androidPickGpuDriver();
/// Forgets the custom driver; the next start uses the system's.
void androidUseSystemGpuDriver();

}  // namespace wowee::core

#endif  // __ANDROID__
