#include "ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2.h"
#include "ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278.h"
#include "ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37.h"
#include "ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6.h"

typedef union ffx_fsr3upscaler_accumulate_pass_16bit_PermutationKey {
    struct {
        uint32_t FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING : 1;
    };
    uint32_t index;
} ffx_fsr3upscaler_accumulate_pass_16bit_PermutationKey;

typedef struct ffx_fsr3upscaler_accumulate_pass_16bit_PermutationInfo {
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
} ffx_fsr3upscaler_accumulate_pass_16bit_PermutationInfo;

static const uint32_t g_ffx_fsr3upscaler_accumulate_pass_16bit_IndirectionTable[] = {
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

static const ffx_fsr3upscaler_accumulate_pass_16bit_PermutationInfo g_ffx_fsr3upscaler_accumulate_pass_16bit_PermutationInfo[] = {
    { g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_size, g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_CBVResourceSpaces, 7, g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_TextureSRVResourceSpaces, 3, g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_d0226df0baece1b2_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_size, g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_CBVResourceSpaces, 8, g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_TextureSRVResourceSpaces, 3, g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_a521eea38efd6278_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_size, g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_CBVResourceSpaces, 7, g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_TextureSRVResourceSpaces, 2, g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_d621cfe8292d1e37_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_size, g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_CBVResourceSpaces, 8, g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_TextureSRVResourceSpaces, 2, g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_b777afc9d712a2f6_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
};

