#include "ffx_fsr3upscaler_accumulate_pass_63f26f814328adee.h"
#include "ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348.h"
#include "ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0.h"
#include "ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d.h"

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
    { g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_size, g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_CBVResourceSpaces, 7, g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_TextureSRVResourceSpaces, 3, g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_63f26f814328adee_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_size, g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_CBVResourceSpaces, 8, g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_TextureSRVResourceSpaces, 3, g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_f3378f05aeb6f348_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_size, g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_CBVResourceSpaces, 7, g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_TextureSRVResourceSpaces, 2, g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_f3b5ca4de40abac0_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_size, g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_CBVResourceSpaces, 8, g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_TextureSRVResourceSpaces, 2, g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_51c6b4fe6579b53d_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
};

