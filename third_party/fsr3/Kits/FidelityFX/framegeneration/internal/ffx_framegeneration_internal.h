// WoWee's, not AMD's: the SDK's frame generation provider includes this file
// from AMD's non-public tree. It holds the descriptions of frame generation
// dispatches from older DirectX 12 swap chains (ABI 1.1.4 to 2.0.0); the
// Vulkan swap chain answers FFX_ABI_VALID, so those branches are compiled but
// never taken. Only the fields the provider copies are given here.
#pragma once

#include "../../api/include/ffx_api_types.h"

#include <cstdint>

struct FfxFrameGenerationInterpolationRectWowee {
    int32_t left;
    int32_t top;
    int32_t width;
    int32_t height;
};

struct FfxFrameGenerationDispatchDescriptionSDK1 {
    void* commandList;
    struct FfxApiResource presentColor;
    struct FfxApiResource outputs[4];
    uint32_t numInterpolatedFrames;
    bool reset;
    uint32_t backBufferTransferFunction;
    float minMaxLuminance[2];
    FfxFrameGenerationInterpolationRectWowee interpolationRect;
    uint64_t frameID;
};

struct FfxFrameGenerationDispatchDescriptionSDK2 : FfxFrameGenerationDispatchDescriptionSDK1 {};

struct FfxPresentCallbackDescriptionSDK1 {
    void* device;
    void* commandList;
    struct FfxApiResource currentBackBuffer;
    struct FfxApiResource currentUI;
    struct FfxApiResource outputSwapChainBuffer;
    bool isInterpolatedFrame;
    uint64_t frameID;
};

struct FfxPresentCallbackDescriptionSDK2 : FfxPresentCallbackDescriptionSDK1 {};
