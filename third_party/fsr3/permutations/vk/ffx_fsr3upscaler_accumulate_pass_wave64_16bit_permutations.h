#include "ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab.h"
#include "ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9.h"
#include "ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2.h"
#include "ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c.h"

typedef union ffx_fsr3upscaler_accumulate_pass_wave64_16bit_PermutationKey {
    struct {
        uint32_t FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH : 1;
        uint32_t FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING : 1;
    };
    uint32_t index;
} ffx_fsr3upscaler_accumulate_pass_wave64_16bit_PermutationKey;

typedef struct ffx_fsr3upscaler_accumulate_pass_wave64_16bit_PermutationInfo {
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
} ffx_fsr3upscaler_accumulate_pass_wave64_16bit_PermutationInfo;

static const uint32_t g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_IndirectionTable[] = {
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

static const ffx_fsr3upscaler_accumulate_pass_wave64_16bit_PermutationInfo g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_PermutationInfo[] = {
    { g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_size, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_CBVResourceSpaces, 7, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_TextureSRVResourceSpaces, 3, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b245156c0a6468ab_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_size, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_CBVResourceSpaces, 8, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_TextureSRVResourceSpaces, 3, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_2eea4d5831a314b9_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_size, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_CBVResourceSpaces, 7, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_TextureSRVResourceSpaces, 2, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_d80b84406bda09c2_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_size, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_CBVResourceSpaces, 8, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_TextureSRVResourceSpaces, 2, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_3b826c0ab3c0b71c_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
};

