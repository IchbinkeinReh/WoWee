#include "ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957.h"
#include "ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957.h"
#include "ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1.h"
#include "ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360.h"

typedef union ffx_fsr3upscaler_accumulate_pass_PermutationKey {
    struct {
        uint32_t FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING : 1;
    };
    uint32_t index;
} ffx_fsr3upscaler_accumulate_pass_PermutationKey;

typedef struct ffx_fsr3upscaler_accumulate_pass_PermutationInfo {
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
} ffx_fsr3upscaler_accumulate_pass_PermutationInfo;

static const uint32_t g_ffx_fsr3upscaler_accumulate_pass_IndirectionTable[] = {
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

static const ffx_fsr3upscaler_accumulate_pass_PermutationInfo g_ffx_fsr3upscaler_accumulate_pass_PermutationInfo[] = {
    { g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_size, g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_CBVResourceSpaces, 7, g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_TextureSRVResourceSpaces, 3, g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_29a1e98b14f14957_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_size, g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_CBVResourceSpaces, 8, g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_TextureSRVResourceSpaces, 3, g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_c7116fbe0d3fd957_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_size, g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_CBVResourceSpaces, 7, g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_TextureSRVResourceSpaces, 2, g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_fe382e8b5e078fe1_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_size, g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_CBVResourceSpaces, 8, g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_TextureSRVResourceSpaces, 2, g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_7ea84ff7495bd360_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
};

