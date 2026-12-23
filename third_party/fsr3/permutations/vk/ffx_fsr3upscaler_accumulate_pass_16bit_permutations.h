#include "ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3.h"
#include "ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef.h"
#include "ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce.h"
#include "ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e.h"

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
    { g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_size, g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_CBVResourceSpaces, 7, g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_TextureSRVResourceSpaces, 3, g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_b8fe48e2412102d3_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_size, g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_CBVResourceSpaces, 8, g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_TextureSRVResourceSpaces, 3, g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_90d0d25773cb74ef_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_size, g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_CBVResourceSpaces, 7, g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_TextureSRVResourceSpaces, 2, g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_e97dc259cc7964ce_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_size, g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_CBVResourceSpaces, 8, g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_TextureSRVResourceSpaces, 2, g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_16bit_0bef0e83e75baf3e_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
};

