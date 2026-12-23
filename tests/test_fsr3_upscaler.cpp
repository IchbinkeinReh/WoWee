// FSR 3.1 from the vendored SDK (third_party/fsr3), without a GPU: the
// jitter this renderer gives it is AMD's own sequence, and every shader the
// upscaler can ask for under WoWee's context flags is there, is SPIR-V, and
// needs nothing of the device beyond what VkContext asks for.

#include <catch_amalgamated.hpp>

#include "rendering/motion_history.hpp"

#include <ffx_fsr3upscaler.h>
#include <ffx_fsr3upscaler_private.h>
#include <ffx_fsr3upscaler_shaderblobs.h>

#include <cstdint>
#include <cstring>
#include <set>
#include <vector>

using namespace wowee::rendering;

namespace {

// SPIR-V capabilities (spirv.h).
constexpr uint32_t kCapShader = 1;
constexpr uint32_t kCapInt16 = 22;
constexpr uint32_t kCapFloat16 = 9;
constexpr uint32_t kCapStorageImageExtendedFormats = 49;
constexpr uint32_t kCapImageQuery = 50;
constexpr uint32_t kCapStorageImageReadWithoutFormat = 55;
constexpr uint32_t kCapStorageImageWriteWithoutFormat = 56;

std::set<uint32_t> capabilities(const FfxShaderBlob& blob, std::set<uint32_t>& extensionsSeen) {
    std::vector<uint32_t> words(blob.size / 4);
    std::memcpy(words.data(), blob.data, words.size() * 4);
    std::set<uint32_t> caps;
    for (size_t i = 5; i < words.size();) {
        const uint32_t op = words[i] & 0xffffu;
        const uint32_t count = words[i] >> 16;
        if (count == 0) break;
        if (op == 17) caps.insert(words[i + 1]);   // OpCapability
        if (op == 10) extensionsSeen.insert(op);   // OpExtension
        i += count;
    }
    return caps;
}

}  // namespace

TEST_CASE("the jitter is AMD's sequence", "[fsr3]") {
    const uint32_t renders[] = {1280, 1478, 1708, 1920, 2560};
    for (uint32_t render : renders) {
        for (uint32_t display : {1920u, 2560u, 3840u}) {
            if (render > display) continue;
            // FSR 3.1 is given AMD's cycle length (Fsr3Upscaler::jitterPhaseCount),
            // which rounds down where motion_history's, for XeSS, rounds up.
            const int32_t amd = ffxFsr3UpscalerGetJitterPhaseCount(static_cast<int32_t>(render),
                                                                   static_cast<int32_t>(display));
            REQUIRE(amd > 0);
            const uint32_t ours = motion_history::jitterPhaseCount(render, display);
            CHECK((static_cast<int32_t>(ours) == amd || static_cast<int32_t>(ours) == amd + 1));
            const auto phases = static_cast<uint32_t>(amd);
            for (uint64_t frame = 0; frame < 2 * phases; ++frame) {
                float x = 0.0f, y = 0.0f;
                REQUIRE(ffxFsr3UpscalerGetJitterOffset(&x, &y, static_cast<int32_t>(frame % phases), amd) == FFX_OK);
                const glm::vec2 px = motion_history::jitterPixels(frame, phases);
                CHECK(px.x == Catch::Approx(x).margin(1e-6));
                CHECK(px.y == Catch::Approx(y).margin(1e-6));
            }
        }
    }
}

TEST_CASE("every pass has its shader under WoWee's flags", "[fsr3]") {
    // What Fsr3Upscaler's context asks for: render-size vectors, reversed depth.
    const uint32_t base = FSR3UPSCALER_SHADER_PERMUTATION_LOW_RES_MOTION_VECTORS |
                          FSR3UPSCALER_SHADER_PERMUTATION_DEPTH_INVERTED;
    const FfxFsr3UpscalerPass passes[] = {
        FFX_FSR3UPSCALER_PASS_PREPARE_INPUTS,     FFX_FSR3UPSCALER_PASS_LUMA_PYRAMID,
        FFX_FSR3UPSCALER_PASS_SHADING_CHANGE_PYRAMID, FFX_FSR3UPSCALER_PASS_SHADING_CHANGE,
        FFX_FSR3UPSCALER_PASS_PREPARE_REACTIVITY, FFX_FSR3UPSCALER_PASS_LUMA_INSTABILITY,
        FFX_FSR3UPSCALER_PASS_ACCUMULATE,         FFX_FSR3UPSCALER_PASS_ACCUMULATE_SHARPEN,
        FFX_FSR3UPSCALER_PASS_RCAS,               FFX_FSR3UPSCALER_PASS_DEBUG_VIEW,
        FFX_FSR3UPSCALER_PASS_GENERATE_REACTIVE,
    };
    const uint32_t variants[] = {
        0u,
        FSR3UPSCALER_SHADER_PERMUTATION_ALLOW_FP16,
        FSR3UPSCALER_SHADER_PERMUTATION_USE_LANCZOS_TYPE,
        FSR3UPSCALER_SHADER_PERMUTATION_ALLOW_FP16 | FSR3UPSCALER_SHADER_PERMUTATION_USE_LANCZOS_TYPE,
    };
    for (FfxFsr3UpscalerPass pass : passes) {
        for (uint32_t variant : variants) {
            uint32_t options = base | variant;
            if (pass == FFX_FSR3UPSCALER_PASS_ACCUMULATE_SHARPEN)
                options |= FSR3UPSCALER_SHADER_PERMUTATION_ENABLE_SHARPENING;
            FfxShaderBlob blob{};
            REQUIRE(fsr3UpscalerGetPermutationBlobByIndex(pass, options, &blob) == FFX_OK);
            INFO("pass " << static_cast<int>(pass) << ", options " << options);
            REQUIRE(blob.data != nullptr);
            REQUIRE(blob.size > 20);
            REQUIRE(blob.size % 4 == 0);
            uint32_t magic = 0;
            std::memcpy(&magic, blob.data, 4);
            CHECK(magic == 0x07230203u);
            REQUIRE(blob.entryName != nullptr);
            CHECK(std::string(blob.entryName) == "CS");

            // Nothing a Vulkan 1.1 device has to be asked for beyond what
            // VkContext enables: storage images without a format (Fsr3Upscaler
            // asks for it), 16-bit only where it enabled both kinds.
            std::set<uint32_t> extensions;
            const std::set<uint32_t> caps = capabilities(blob, extensions);
            CHECK(extensions.empty());
            for (uint32_t cap : caps) {
                const bool allowed = cap == kCapShader || cap == kCapImageQuery ||
                                     cap == kCapStorageImageExtendedFormats ||
                                     cap == kCapStorageImageReadWithoutFormat ||
                                     cap == kCapStorageImageWriteWithoutFormat ||
                                     ((variant & FSR3UPSCALER_SHADER_PERMUTATION_ALLOW_FP16) &&
                                      (cap == kCapInt16 || cap == kCapFloat16));
                INFO("capability " << cap);
                CHECK(allowed);
            }
        }
    }
}
