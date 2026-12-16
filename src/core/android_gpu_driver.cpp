#include "core/android_gpu_driver.hpp"

#if defined(__ANDROID__)

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#include <dlfcn.h>
#include <jni.h>
#include <SDL3/SDL_system.h>
#include <adrenotools/driver.h>

#include "core/logger.hpp"

#ifndef ADRENOTOOLS_DRIVER_CUSTOM
#define ADRENOTOOLS_DRIVER_CUSTOM (1 << 0)
#endif

namespace wowee::core {

namespace {

std::string env(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

std::once_flag gLoadOnce;
PFN_vkGetInstanceProcAddr gProcAddr = nullptr;
std::string gLoadError;
std::atomic<bool> gPresented{false};

void load() {
    const std::string dir = env("WOWEE_GPU_DRIVER_DIR");
    const std::string lib = env("WOWEE_GPU_DRIVER_LIB");
    const std::string name = env("WOWEE_GPU_DRIVER_NAME");
    if (const std::string failed = env("WOWEE_GPU_DRIVER_FAILED"); !failed.empty()) {
        LOG_WARNING("GPU driver: '", failed, "' never presented a frame at the last start - "
                    "back on the system driver");
    }
    if (dir.empty() || lib.empty()) return;
    const std::string hooks = env("WOWEE_NATIVE_LIB_DIR");
    if (hooks.empty()) {
        gLoadError = "no native library directory for the hooks";
    } else {
        // The driver directory and the hooks are the app's own; nothing
        // outside them is opened. No temporary directory: it is only used
        // below API 29, and the app needs 33.
        std::string hookDir = hooks;
        if (hookDir.back() != '/') hookDir += '/';
        void* handle = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, nullptr, hookDir.c_str(),
                                                  dir.c_str(), lib.c_str(), nullptr, nullptr);
        if (!handle) {
            gLoadError = std::string("adrenotools could not open ") + lib;
            if (const char* e = dlerror()) gLoadError += std::string(": ") + e;
        } else {
            gProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(handle, "vkGetInstanceProcAddr"));
            if (!gProcAddr) gLoadError = "the driver's libvulkan has no vkGetInstanceProcAddr";
        }
    }
    if (gProcAddr) {
        LOG_INFO("GPU driver: custom '", name, "' (", lib, ") loaded through adrenotools");
    } else {
        LOG_WARNING("GPU driver: custom '", name, "' not loaded (", gLoadError, ") - using the system driver");
    }
}

/// Calls a method of WoweeActivity; a String result when `stringResult`.
std::string callActivity(const char* method, const char* signature, bool stringResult) {
    std::string out;
    auto* jni = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!jni || !activity) return out;
    jclass cls = jni->GetObjectClass(activity);
    jmethodID id = cls ? jni->GetMethodID(cls, method, signature) : nullptr;
    if (id) {
        if (stringResult) {
            auto s = static_cast<jstring>(jni->CallObjectMethod(activity, id));
            if (s && !jni->ExceptionCheck()) {
                if (const char* chars = jni->GetStringUTFChars(s, nullptr)) {
                    out = chars;
                    jni->ReleaseStringUTFChars(s, chars);
                }
            }
            if (s) jni->DeleteLocalRef(s);
        } else {
            jni->CallVoidMethod(activity, id);
        }
    }
    if (jni->ExceptionCheck()) {
        jni->ExceptionClear();
        LOG_WARNING("GPU driver: WoweeActivity.", method, " failed");
    }
    if (cls) jni->DeleteLocalRef(cls);
    jni->DeleteLocalRef(activity);
    return out;
}

}  // namespace

PFN_vkGetInstanceProcAddr androidCustomVulkanProcAddr() {
    std::call_once(gLoadOnce, load);
    return gProcAddr;
}

void androidGpuDriverPresented() {
    if (gPresented.load(std::memory_order_relaxed) || gPresented.exchange(true)) return;
    const std::string trial = env("WOWEE_GPU_DRIVER_TRIAL");
    if (trial.empty()) return;
    if (std::remove(trial.c_str()) == 0) {
        LOG_INFO("GPU driver: first frame presented - the custom driver stays chosen");
    }
}

AndroidGpuDriverStatus androidGpuDriverStatus() {
    AndroidGpuDriverStatus s;
    s.active = androidCustomVulkanProcAddr() != nullptr;
    if (s.active) s.name = env("WOWEE_GPU_DRIVER_NAME");
    s.failed = env("WOWEE_GPU_DRIVER_FAILED");
    s.loadError = gLoadError;
    s.chosen = callActivity("gpuDriverChoice", "()Ljava/lang/String;", true);
    return s;
}

void androidPickGpuDriver() { callActivity("pickGpuDriver", "()V", false); }

void androidUseSystemGpuDriver() { callActivity("useSystemGpuDriver", "()V", false); }

}  // namespace wowee::core

#endif  // __ANDROID__
