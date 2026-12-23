#include "ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020.h"
#include "ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b.h"
#include "ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae.h"
#include "ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4.h"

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
    { g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_size, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_CBVResourceSpaces, 7, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_TextureSRVResourceSpaces, 3, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_db981dab71ae1020_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_size, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_CBVResourceSpaces, 8, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_TextureSRVResourceSpaces, 3, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_b315117302a61b1b_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_size, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_CBVResourceSpaces, 7, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_TextureSRVResourceSpaces, 2, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_546eae26920e8dae_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
    { g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_size, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_data, "CS", 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_CBVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_CBVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_CBVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_CBVResourceSpaces, 8, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_TextureSRVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_TextureSRVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_TextureSRVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_TextureSRVResourceSpaces, 2, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_TextureUAVResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_TextureUAVResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_TextureUAVResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_TextureUAVResourceSpaces, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_SamplerResourceNames, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_SamplerResourceBindings, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_SamplerResourceCounts, g_ffx_fsr3upscaler_accumulate_pass_wave64_16bit_f151bcb7917686e4_SamplerResourceSpaces, 0, 0, 0, 0, 0, },
};

