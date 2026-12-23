// Included ahead of every source of AMD's FSR 3.1 upscaler (CMake target
// wowee_fsr3_upscaler) so that the SDK's files build unchanged with GCC and
// Clang: what MSVC gives them without asking.
#pragma once

#include <cmath>     // ffx_vk.cpp's mip counts: floor, log2
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <locale>    // ffx_vk.cpp's wstring_convert outside Windows
#include <mutex>     // ffx_vk.cpp's lock_guard, which libstdc++ brings along
#include <string>

// ffx_message.cpp outside Windows; the same tokens as ffx_util.h's.
#ifndef FFX_UNUSED
#define FFX_UNUSED(x)               ((void)(x))
#endif

// ffx_provider.h's inline provider lookup asks a driver-side provider first.
// Its type lives in AMD's non-public tree and the SDK gives no fallback, so
// here is one that never offers itself. WoWee does not use the provider
// layer (it drives the FSR 3.1 upscaler's own functions); this only lets the
// header compile.
class ffxProvider;
struct ffxProviderExternal {
    ffxProviderExternal(void*, uint64_t) {}
    bool Valid() const { return false; }
    uint64_t GetId() const { return 0; }
    bool CanProvide(uint64_t) const { return false; }
    bool IsSupported(void*) const { return false; }
    const char* GetVersionName() const { return ""; }
    ffxProvider* operator&() { return nullptr; }
};

#ifndef _countof
#define _countof(arr) (sizeof(arr) / sizeof((arr)[0]))
#endif

#if !defined(_WIN32)
#ifndef UNREFERENCED_PARAMETER
#define UNREFERENCED_PARAMETER(x) ((void)(x))
#endif
// The secure CRT's string copies, which glibc and Bionic lack.
inline int wcscpy_s(wchar_t* dst, size_t count, const wchar_t* src) {
    if (!dst || count == 0) return 1;
    std::wcsncpy(dst, src ? src : L"", count);
    dst[count - 1] = L'\0';
    return 0;
}
template <size_t N>
inline int wcscpy_s(wchar_t (&dst)[N], const wchar_t* src) { return wcscpy_s(dst, N, src); }
inline int strcpy_s(char* dst, size_t count, const char* src) {
    if (!dst || count == 0) return 1;
    std::strncpy(dst, src ? src : "", count);
    dst[count - 1] = '\0';
    return 0;
}
template <size_t N>
inline int strcpy_s(char (&dst)[N], const char* src) { return strcpy_s(dst, N, src); }
#ifndef _TRUNCATE
#define _TRUNCATE (static_cast<size_t>(-1))
#endif
inline int strncpy_s(char* dst, size_t size, const char* src, size_t count) {
    if (!dst || size == 0) return 1;
    size_t n = src ? std::strlen(src) : 0;
    if (count != _TRUNCATE && count < n) n = count;
    if (n >= size) n = size - 1;
    if (n) std::memcpy(dst, src, n);
    dst[n] = '\0';
    return 0;
}
#endif
