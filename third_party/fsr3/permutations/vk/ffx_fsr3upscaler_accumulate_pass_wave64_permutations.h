#include "ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35.h"
#include "ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028.h"
#include "ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c.h"
#include "ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371.h"

typedef union ffx_fsr3upscaler_accumulate_pass_wave64_PermutationKey {
    struct {
        uint32_t FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING : 1;
    };
    uint32_t index;
} ffx_fsr3upscaler_accumulate_pass_wave64_PermutationKey;

typedef struct ffx_fsr3upscaler_accumulate_pass_wave64_PermutationInfo {
    const uint32_t       blobSize;
    const unsigned char* blobData;
    const char*          entryName;


    const uint32_t  numConstantBuffers;
    const char**    constantBufferNames;
    const uint32_t* constantBufferBindings;
    const uint32_t* constantBufferCounts;
    const uint32_t* constantBufferSpaces;

    const uint32_t  numSRVTextures;
    const char**    srvTextureNames;
    const uint32_t* srvTextureBindings;
    const uint32_t* srvTextureCounts;
    const uint32_t* srvTextureSpaces;

    const uint32_t  numUAVTextures;
    const char**    uavTextureNames;
    const uint32_t* uavTextureBindings;
    const uint32_t* uavTextureCounts;
    const uint32_t* uavTextureSpaces;

    const uint32_t  numSRVBuffers;
    const char**    srvBufferNames;
    const uint32_t* srvBufferBindings;
    const uint32_t* srvBufferCounts;
    const uint32_t* srvBufferSpaces;

    const uint32_t  numUAVBuffers;
    const char**    uavBufferNames;
    const uint32_t* uavBufferBindings;
    const uint32_t* uavBufferCounts;
    const uint32_t* uavBufferSpaces;

    const uint32_t  numSamplers;
    const char**    samplerNames;
    const uint32_t* samplerBindings;
    const uint32_t* samplerCounts;
    const uint32_t* samplerSpaces;

    const uint32_t  numRTAccelerationStructures;
    const char**    rtAccelerationStructureNames;
    const uint32_t* rtAccelerationStructureBindings;
    const uint32_t* rtAccelerationStructureCounts;
    const uint32_t* rtAccelerationStructureSpaces;
} ffx_fsr3upscaler_accumulate_pass_wave64_PermutationInfo;

static const uint32_t g_ffx_fsr3upscaler_accumulate_pass_wave64_IndirectionTable[] = {
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    1,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    2,
    3,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
};

static const ffx_fsr3upscaler_accumulate_pass_wave64_PermutationInfo g_ffx_fsr3upscaler_accumulate_pass_wave64_PermutationInfo[] = {
    { g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_size, g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_CBVResourceSpaces, 7, g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_TextureSRVResourceSpaces, 3, g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_a78421eeeb1e1b35_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_size, g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_CBVResourceSpaces, 8, g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_TextureSRVResourceSpaces, 3, g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_5afed4d205421028_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_size, g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_CBVResourceSpaces, 7, g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_TextureSRVResourceSpaces, 2, g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_ea57e81dd681bc7c_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_size, g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_CBVResourceSpaces, 8, g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_TextureSRVResourceSpaces, 2, g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_9701a1ecf74ee371_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
};

