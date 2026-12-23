#include "ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d.h"
#include "ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009.h"
#include "ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a.h"
#include "ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239.h"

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
    { g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_size, g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_CBVResourceSpaces, 7, g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_TextureSRVResourceSpaces, 3, g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_7dd826c9e3c6ae5d_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_size, g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_CBVResourceSpaces, 8, g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_TextureSRVResourceSpaces, 3, g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_9b9b52d6e21b7009_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_size, g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_CBVResourceSpaces, 7, g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_TextureSRVResourceSpaces, 2, g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_177933c40f3c1b6a_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_size, g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_CBVResourceSpaces, 8, g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_TextureSRVResourceSpaces, 2, g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_a28fd4a26ef56239_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
};

