#include <atomic>
#include "rendering/build_step_timer.hpp"
#include "rendering/parallel_build.hpp"
#include "rendering/depth_convention.hpp"
#include "rendering/placement_transform.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/rt_fire_color.hpp"
#include "rendering/model_memory.hpp"
#include "rendering/rt_bvh.hpp"
#include "rendering/rt_point_lights.hpp"
#include "rendering/rt_rigid_parts.hpp"
#include "rendering/rt_scene.hpp"
#include "core/env_flag.hpp"
#include "core/frame_profiler.hpp"
#include "core/thread_pool.hpp"
#include "rendering/m2_renderer_internal.h"
#include "rendering/m2_blend_mode.hpp"
#include "rendering/m2_texture_combiner.hpp"
#include "rendering/m2_view_distance.hpp"
#include "pipeline/model_bounds.hpp"
#include "rendering/render_constants.hpp"
#include "rendering/m2_model_classifier.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_buffer.hpp"
#include "rendering/vk_texture.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"
#include "rendering/vk_utils.hpp"
#include "rendering/vk_frame_data.hpp"
#include "rendering/camera.hpp"
#include "rendering/frustum.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/blp_loader.hpp"
#include "core/logger.hpp"
#include <chrono>
#include <cctype>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/gtx/quaternion.hpp>
#include <unordered_set>
#include <functional>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <random>
#include <limits>
#include <future>
#include <thread>
#include <set>

#include <string_view>

namespace wowee {
namespace rendering {

void M2Instance::updateModelMatrix() {
    // Doodads and buildings compose this identically, in placement_transform.hpp
    // - the header records what it took to establish the order, and a test
    // pins it. Composing it here as well is how the two came to disagree.
    modelMatrix = placementModelMatrix(position, rotation, scale);
    invModelMatrix = glm::inverse(modelMatrix);
}

void M2Instance::recomputeCachedCullFactors() {
    // Matrix instances (notably ADT tree doodads) can have an offset pivot and
    // arbitrary scale. A sphere centered at the placement origin with the M2
    // header radius can therefore exclude much of the visible canopy. Derive
    // the render-cull sphere from transformed vertex bounds instead. The
    // separate worldBounds fields intentionally remain collision bounds.
    if (cachedModel) {
        glm::vec3 visualMin(std::numeric_limits<float>::max());
        glm::vec3 visualMax(std::numeric_limits<float>::lowest());
        for (int x = 0; x < 2; ++x) {
            for (int y = 0; y < 2; ++y) {
                for (int z = 0; z < 2; ++z) {
                    const glm::vec3 local(
                        x ? cachedModel->boundMax.x : cachedModel->boundMin.x,
                        y ? cachedModel->boundMax.y : cachedModel->boundMin.y,
                        z ? cachedModel->boundMax.z : cachedModel->boundMin.z);
                    const glm::vec3 world = glm::vec3(modelMatrix * glm::vec4(local, 1.0f));
                    visualMin = glm::min(visualMin, world);
                    visualMax = glm::max(visualMax, world);
                }
            }
        }
        cachedCullCenter = (visualMin + visualMax) * 0.5f;
        cachedVisualRadius = glm::length(visualMax - visualMin) * 0.5f;
        cachedVisualExtent = visualMax - visualMin;
    } else {
        cachedCullCenter = position;
        cachedVisualRadius = cachedBoundRadius * scale;
    }

    // The size class by the largest side of the header's vertex box in the
    // world; a model with no header box, by its own vertices.
    if (cachedModel && cachedModel->hasVertexBox) {
        cachedSizeClass = m2DoodadSizeClassOfBox(modelMatrix, cachedModel->vertexBoxMin,
                                                 cachedModel->vertexBoxMax);
    } else if (cachedModel) {
        const glm::vec3 ext = cachedVisualExtent;
        cachedSizeClass = m2DoodadSizeClass(std::max({ext.x, ext.y, ext.z}));
    } else {
        cachedSizeClass = m2DoodadSizeClass(cachedVisualRadius * 2.0f);
    }

    float worldRadius = cachedVisualRadius;
    float cullRadius = worldRadius;
    if (cachedDisableAnimation) cullRadius = std::max(cullRadius, 3.0f);
    cachedPaddedRadius = std::max(cullRadius * rendering::M2_PADDED_RADIUS_SCALE,
                                  cullRadius + rendering::M2_PADDED_RADIUS_MIN_MARGIN);
}

M2Renderer::M2Renderer() {
}

M2Renderer::~M2Renderer() {
    shutdown();
}

std::vector<VkVertexInputAttributeDescription> M2Renderer::particleVertexAttributes() {
    return {
        {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 0},                    // position
        {.location = 1, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 3 * sizeof(float)}, // color
        {.location = 2, .binding = 0, .format = VK_FORMAT_R32_SFLOAT, .offset = 7 * sizeof(float)},          // size
        {.location = 3, .binding = 0, .format = VK_FORMAT_R32_SFLOAT, .offset = 8 * sizeof(float)},          // tile
        {.location = 4, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 9 * sizeof(float)},       // turn: sin, cos
        {.location = 5, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 11 * sizeof(float)},   // flat: X axis
        {.location = 6, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 14 * sizeof(float)},   // flat: Y axis
        {.location = 7, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 17 * sizeof(float)}, // streak, is it
    };
}

/// The nine main-pass pipelines, built once at startup and again after a
/// device loss.
///
/// Both paths used to build them: initialize() here and recreatePipelines() in
/// m2_renderer_instance.cpp, which was a copy of these 190 lines that had
/// drifted only in its comments. Eighty-seven overlapping twelve-line blocks -
/// the largest duplicate in the tree. A change to any blend state, depth mode
/// or vertex layout landed in whichever copy was in front of whoever made it,
/// and the one that did not get it only showed after a device loss.
///
/// The one thing that genuinely differed is the ribbon pipeline layout, which
/// is created here and is now created only when there is not one already: the
/// rebuild destroys pipelines and keeps layouts.
bool M2Renderer::buildMainPassPipelines(VkDescriptorSetLayout perFrameLayout) {
    VkDevice device = vkCtx_->getDevice();

    // --- Load shaders ---
    rendering::VkShaderModule m2Vert, m2Frag;
    rendering::VkShaderModule particleVert, particleFrag;

    (void)m2Vert.loadFromFile(device, "assets/shaders/m2.vert.spv");
    (void)m2Frag.loadFromFile(device, "assets/shaders/m2.frag.spv");
    (void)particleVert.loadFromFile(device, "assets/shaders/m2_particle.vert.spv");
    (void)particleFrag.loadFromFile(device, "assets/shaders/m2_particle.frag.spv");

    if (!m2Vert.isValid() || !m2Frag.isValid()) {
        LOG_ERROR("M2: Missing required shaders, cannot build pipelines");
        return false;
    }

    // The scene's pass, or an off-screen one this renderer was given (a UI
    // model frame's view, ui/model_frame_view).
    VkRenderPass mainPass = renderPassOverride_ ? renderPassOverride_ : vkCtx_->getImGuiRenderPass();
    const VkSampleCountFlagBits passSamples =
        renderPassOverride_ ? samplesOverride_ : vkCtx_->getMsaaSamples();

    BuildStepTimer timer(std::string(skyMode_ ? "M2 sky" : renderPassOverride_ ? "M2 view" : "M2") +
                         " pipelines at " + std::to_string(static_cast<int>(passSamples)) + "x");

    // --- Build M2 model pipelines ---
    // Vertex input: 18 floats = 72 bytes stride
    // loc 0: vec3 pos (0), loc 1: vec3 normal (12), loc 2: vec2 uv0 (24),
    // loc 5: vec2 uv1 (32), loc 3: vec4 boneWeights (40), loc 4: vec4 boneIndices (56)
    VkVertexInputBindingDescription m2Binding{};
    m2Binding.binding = 0;
    m2Binding.stride = 18 * sizeof(float);
    m2Binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    std::vector<VkVertexInputAttributeDescription> m2Attrs = {
        {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 0},                     // position
        {.location = 1, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 3 * sizeof(float)},     // normal
        {.location = 2, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 6 * sizeof(float)},        // texCoord0
        {.location = 5, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 8 * sizeof(float)},        // texCoord1
        {.location = 3, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 10 * sizeof(float)}, // boneWeights
        {.location = 4, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 14 * sizeof(float)}, // boneIndices (float)
    };

    // Pipeline derivatives - opaque is the base, others derive from it for shared state optimization
    auto buildM2Pipeline = [&](VkPipelineColorBlendAttachmentState blendState, bool depthWrite,
                               VkPipelineCreateFlags flags = 0, VkPipeline basePipeline = VK_NULL_HANDLE,
                               bool alphaToCoverage = false,
                               VkCullModeFlags cullMode = VK_CULL_MODE_NONE,
                               bool depthTest = true, bool gbuffer = false) -> VkPipeline {
        auto builder = PipelineBuilder()
            .setShaders(m2Vert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                        m2Frag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
            .setVertexInput({m2Binding}, m2Attrs)
            .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
            .setRasterization(VK_POLYGON_MODE_FILL, cullMode, VK_FRONT_FACE_COUNTER_CLOCKWISE)
            // The sky model tests depth but never writes it. Its vertices are
            // pushed to the far plane, so the test is what lets ground drawn
            // before it occlude it, and a write would put the far plane over
            // everything drawn after.
            .setDepthTest(depthTest, skyMode_ ? false : depthWrite, depth::kNearerOrEqual)
            .setColorBlendAttachment(overNothing_ ? PipelineBuilder::overNothing(blendState) : blendState)
            .setMultisample(passSamples);
        // MSAA alpha-to-coverage dithers the shader's sharpened cutout alpha
        // across samples for smooth foliage/leaf silhouettes. With one sample
        // there are no samples to spread it over: the driver spread the
        // coverage over neighbouring pixels instead, a one-pixel checkerboard
        // along every leaf's edge and over a faded crown. There the key is cut
        // where its ramp crosses half (kHardKey, m2.frag) - the cutout and the
        // faded layers alike, in the G-buffer pass as on screen - which is the
        // client's alpha test.
        if (alphaToCoverage) {
            if (passSamples == VK_SAMPLE_COUNT_1_BIT) builder.setHardAlphaKey(true);
            else builder.setAlphaToCoverage(true);
        }
        if (gbuffer) builder.setGbufferOutputs();
        // A blend by a constant takes it per draw (the faded pipeline's fade).
        std::vector<VkDynamicState> dynamicStates = viewportAndScissorDynamic();
        if (blendState.srcColorBlendFactor == VK_BLEND_FACTOR_CONSTANT_ALPHA)
            dynamicStates.push_back(VK_DYNAMIC_STATE_BLEND_CONSTANTS);
        return builder
            .setLayout(pipelineLayout_)
            .setRenderPass(gbuffer ? vkCtx_->getGbufferRenderPass() : mainPass)
            .setDynamicStates(dynamicStates)
            .setFlags(flags)
            .setBasePipeline(basePipeline)
            .build(device, vkCtx_->getPipelineCache());
    };

    opaquePipeline_ = buildM2Pipeline(PipelineBuilder::blendDisabled(), true,
                                      VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT);
    // Counter-clockwise is the front face for every M2 pipeline: the camera
    // flips Y for Vulkan, which turns the model's outward winding around. The
    // culled variants (see below) rely on it.
    alphaTestPipeline_ = buildM2Pipeline(PipelineBuilder::blendAlpha(), true,
                                         VK_PIPELINE_CREATE_DERIVATIVE_BIT, opaquePipeline_);
    // Every alpha-tested batch - a canopy, a fern, a tuft of clutter - is drawn
    // through this one. Alpha-to-coverage spreads the shader's sharpened alpha
    // across the samples, so a leaf edge is a coverage ramp rather than a
    // binary in-or-out, and the distance fade has somewhere to land: on the
    // opaque pipeline the cutout path used to bind, both were computed and
    // then thrown away, which is why a canopy read as one hard-edged blob and
    // a doodad popped rather than faded. Blending stays off, so it is still an
    // opaque pass: order-independent, depth written, no halo where a leaf
    // drawn early sits over the sky.
    cutoutPipeline_ = buildM2Pipeline(PipelineBuilder::blendDisabled(), true,
                                      VK_PIPELINE_CREATE_DERIVATIVE_BIT, opaquePipeline_,
                                      /*alphaToCoverage=*/true);
    alphaPipeline_ = buildM2Pipeline(PipelineBuilder::blendAlpha(), false,
                                     VK_PIPELINE_CREATE_DERIVATIVE_BIT, opaquePipeline_);
    // A faded instance's opaque and alpha key layers (m2_fade_blend.hpp): the
    // cutout's alpha-to-coverage, so what is covered is what the opaque pass
    // covers at every sample count, and that weighed by the fade.
    const VkPipelineColorBlendAttachmentState fadedKeyBlend = [] {
        VkPipelineColorBlendAttachmentState st = PipelineBuilder::blendAlpha();
        st.srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA;
        st.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        st.srcAlphaBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA;
        st.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        return st;
    }();
    fadedKeyPipeline_ = buildM2Pipeline(fadedKeyBlend, true, VK_PIPELINE_CREATE_DERIVATIVE_BIT, opaquePipeline_,
                                        /*alphaToCoverage=*/true);
    additivePipeline_ = buildM2Pipeline(PipelineBuilder::blendAdditive(), false,
                                        VK_PIPELINE_CREATE_DERIVATIVE_BIT, opaquePipeline_);
    // Colour-only blends; the destination's alpha is left as it is.
    auto colourBlend = [](VkBlendFactor src, VkBlendFactor dst) {
        VkPipelineColorBlendAttachmentState st = PipelineBuilder::blendAdditive();
        st.srcColorBlendFactor = src;
        st.dstColorBlendFactor = dst;
        st.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        st.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        return st;
    };
    noAlphaAddPipeline_ = buildM2Pipeline(colourBlend(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE), false,
                                          VK_PIPELINE_CREATE_DERIVATIVE_BIT, opaquePipeline_);
    modPipeline_ = buildM2Pipeline(colourBlend(VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ZERO), false,
                                   VK_PIPELINE_CREATE_DERIVATIVE_BIT, opaquePipeline_);
    mod2xPipeline_ = buildM2Pipeline(colourBlend(VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_SRC_COLOR), false,
                                     VK_PIPELINE_CREATE_DERIVATIVE_BIT, opaquePipeline_);

    timer.step("bases");

    // The per-batch state the 3.3.5a client sets from an M2 material's flags:
    // back faces culled unless 0x4 (two-sided), depth test off with 0x8, depth
    // write off with 0x10 - for every blend mode alike. Each base above gets
    // one variant per combination; pipelineVariant picks it at draw time. The
    // bases themselves stay as they were for the paths that bind them directly.
    struct VariantSpec {
        VkPipeline base;
        VkPipelineColorBlendAttachmentState blend;
        bool alphaToCoverage;
    };
    const VariantSpec variantSpecs[] = {
        {.base = opaquePipeline_, .blend = PipelineBuilder::blendDisabled(), .alphaToCoverage = false},
        {.base = alphaTestPipeline_, .blend = PipelineBuilder::blendAlpha(), .alphaToCoverage = false},
        {.base = cutoutPipeline_, .blend = PipelineBuilder::blendDisabled(), .alphaToCoverage = true},
        {.base = alphaPipeline_, .blend = PipelineBuilder::blendAlpha(), .alphaToCoverage = false},
        {.base = fadedKeyPipeline_, .blend = fadedKeyBlend, .alphaToCoverage = true},
        {.base = additivePipeline_, .blend = PipelineBuilder::blendAdditive(), .alphaToCoverage = false},
        {.base = noAlphaAddPipeline_, .blend = colourBlend(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE), .alphaToCoverage = false},
        {.base = modPipeline_, .blend = colourBlend(VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ZERO), .alphaToCoverage = false},
        {.base = mod2xPipeline_, .blend = colourBlend(VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_SRC_COLOR), .alphaToCoverage = false},
    };
    // On a few threads (buildInParallel): each variant into its own slot,
    // from its own builder; the shared shader modules, layout and base were
    // made above, and the maps are filled after the join.
    constexpr size_t kSpecCount = std::size(variantSpecs);
    std::array<std::array<VkPipeline, kPipelineVariantCount>, kSpecCount> built{};
    buildInParallel(kSpecCount * kPipelineVariantCount, [&](size_t job) {
        const auto& spec = variantSpecs[job / kPipelineVariantCount];
        const uint32_t v = static_cast<uint32_t>(job % kPipelineVariantCount);
        if (!spec.base) return;
        const bool cull = (v & kVariantCull) != 0;
        const bool noTest = (v & kVariantNoDepthTest) != 0;
        const bool noWrite = (v & kVariantNoDepthWrite) != 0;
        built[job / kPipelineVariantCount][v] =
            buildM2Pipeline(spec.blend, !noWrite, VK_PIPELINE_CREATE_DERIVATIVE_BIT, opaquePipeline_,
                            spec.alphaToCoverage, cull ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE, !noTest);
    });
    for (size_t s = 0; s < kSpecCount; ++s) {
        if (variantSpecs[s].base) pipelineVariants_[variantSpecs[s].base] = built[s];
    }

    timer.step("variants");

    // The opaque half's three - opaque, cutout, ground clutter's - once more,
    // with all their variants, for the ray traced lighting's G-buffer pass
    // (gbufferVariant). The sky's models never draw there, nor does a
    // renderer drawing into a pass of its own (a UI model frame's view): its
    // samples are that pass's, not the G-buffer's, and building against the
    // G-buffer with them is the mismatch the validation layer named at world
    // entry (rasterizationSamples 4 against the scene's 8).
    if (vkCtx_->getGbufferRenderPass() && !skyMode_ && renderPassOverride_ == VK_NULL_HANDLE) {
        const auto inGbuffer = [&](const VariantSpec& spec) {
            return spec.base && (spec.base == opaquePipeline_ || spec.base == alphaTestPipeline_ ||
                                 spec.base == cutoutPipeline_);
        };
        std::array<std::array<VkPipeline, kPipelineVariantCount>, kSpecCount> gbuilt{};
        buildInParallel(kSpecCount * kPipelineVariantCount, [&](size_t job) {
            const auto& spec = variantSpecs[job / kPipelineVariantCount];
            const uint32_t v = static_cast<uint32_t>(job % kPipelineVariantCount);
            if (!inGbuffer(spec)) return;
            gbuilt[job / kPipelineVariantCount][v] =
                buildM2Pipeline(spec.blend, (v & kVariantNoDepthWrite) == 0, 0, VK_NULL_HANDLE,
                                spec.alphaToCoverage,
                                (v & kVariantCull) ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE,
                                (v & kVariantNoDepthTest) == 0, true);
        });
        for (size_t s = 0; s < kSpecCount; ++s) {
            if (inGbuffer(variantSpecs[s])) gbufferVariants_[variantSpecs[s].base] = gbuilt[s];
        }
    }

    timer.step("gbuffer");

    // --- Build particle pipelines ---
    if (particleVert.isValid() && particleFrag.isValid()) {
        VkVertexInputBindingDescription pBind{};
        pBind.binding = 0;
        pBind.stride = kParticleVertexFloats * sizeof(float); // pos3 + color4 + size1 + tile1 + turn2 + axes6 + tail4
        // One record a particle, read per instance: the vertex shader draws each
        // as a camera-facing quad, the way the client does, not as a point
        // sprite - which a driver clamps in size and draws as a square.
        pBind.inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;

        const std::vector<VkVertexInputAttributeDescription> pAttrs = particleVertexAttributes();

        auto buildParticlePipeline = [&](VkPipelineColorBlendAttachmentState blend) -> VkPipeline {
            return PipelineBuilder()
                .setShaders(particleVert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                            particleFrag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
                .setVertexInput({pBind}, pAttrs)
                .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP)
                .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
                .setDepthTest(true, false, depth::kNearerOrEqual)
                .setColorBlendAttachment(overNothing_ ? PipelineBuilder::overNothing(blend) : blend)
                .setMultisample(passSamples)
                .setLayout(particlePipelineLayout_)
                .setRenderPass(mainPass)
                .setDynamicStates(viewportAndScissorDynamic())
                .build(device, vkCtx_->getPipelineCache());
        };

        particlePipeline_ = buildParticlePipeline(PipelineBuilder::blendAlpha());
        particleAdditivePipeline_ = buildParticlePipeline(PipelineBuilder::blendAdditive());
        // The client's blend factors for the rest: type 3 is (one, one); 5 is
        // (destination colour, zero); 6 is (destination colour, source colour).
        const auto customBlend = [](VkBlendFactor src, VkBlendFactor dst) {
            VkPipelineColorBlendAttachmentState state = PipelineBuilder::blendAlpha();
            state.srcColorBlendFactor = src;
            state.dstColorBlendFactor = dst;
            return state;
        };
        particleNoAlphaAddPipeline_ = buildParticlePipeline(
            customBlend(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE));
        particleModPipeline_ = buildParticlePipeline(
            customBlend(VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ZERO));
        particleMod2xPipeline_ = buildParticlePipeline(
            customBlend(VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_SRC_COLOR));
    }

    timer.step("particles");

    // --- Build ribbon pipelines ---
    // Vertex format: pos(3) + color(3) + alpha(1) + uv(2) = 9 floats = 36 bytes
    {
        rendering::VkShaderModule ribVert, ribFrag;
        (void)ribVert.loadFromFile(device, "assets/shaders/m2_ribbon.vert.spv");
        (void)ribFrag.loadFromFile(device, "assets/shaders/m2_ribbon.frag.spv");
        if (ribVert.isValid() && ribFrag.isValid()) {
            // Reuse particleTexLayout_ for set 1 (single texture sampler).
            // Only once: a pipeline layout outlives the pipelines built from
            // it, and a device-loss rebuild destroys the pipelines alone. The
            // rebuild path used to be a copy of this function that simply did
            // not have these six lines, which is the whole reason the two
            // could drift.
            if (ribbonPipelineLayout_ == VK_NULL_HANDLE) {
                VkDescriptorSetLayout ribLayouts[] = {perFrameLayout, particleTexLayout_};
                VkPipelineLayoutCreateInfo lci{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
                lci.setLayoutCount = 2;
                lci.pSetLayouts = ribLayouts;
                // The material's alpha reference, lit and fogged bits.
                VkPushConstantRange pcr{};
                pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
                pcr.size = 4 * sizeof(float);
                lci.pushConstantRangeCount = 1;
                lci.pPushConstantRanges = &pcr;
                vkCreatePipelineLayout(device, &lci, nullptr, &ribbonPipelineLayout_);
            }

            VkVertexInputBindingDescription rBind{};
            rBind.binding = 0;
            rBind.stride = 9 * sizeof(float);
            rBind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

            std::vector<VkVertexInputAttributeDescription> rAttrs = {
                {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 0},                    // pos
                {.location = 1, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 3 * sizeof(float)},    // color
                {.location = 2, .binding = 0, .format = VK_FORMAT_R32_SFLOAT,       .offset = 6 * sizeof(float)},    // alpha
                {.location = 3, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT,    .offset = 7 * sizeof(float)},    // uv
            };

            auto buildRibbonPipeline = [&](VkPipelineColorBlendAttachmentState blend, VkCullModeFlags cull,
                                           bool depthTest, bool depthWrite) -> VkPipeline {
                return PipelineBuilder()
                    .setShaders(ribVert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                                ribFrag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
                    .setVertexInput({rBind}, rAttrs)
                    .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP)
                    .setRasterization(VK_POLYGON_MODE_FILL, cull, VK_FRONT_FACE_COUNTER_CLOCKWISE)
                    .setDepthTest(depthTest, depthWrite, depth::kNearerOrEqual)
                    .setColorBlendAttachment(overNothing_ ? PipelineBuilder::overNothing(blend) : blend)
                    .setMultisample(passSamples)
                    .setLayout(ribbonPipelineLayout_)
                    .setRenderPass(mainPass)
                    .setDynamicStates(viewportAndScissorDynamic())
                    .build(device, vkCtx_->getPipelineCache());
            };
            // Each M2 blend's Gx blend and its factors: opaque and alpha key
            // (one, zero), alpha, add by alpha, no-alpha add (one, one), mod,
            // mod2x.
            const VkPipelineColorBlendAttachmentState ribbonBlends[kRibbonBlends] = {
                PipelineBuilder::blendDisabled(),
                PipelineBuilder::blendDisabled(),
                PipelineBuilder::blendAlpha(),
                colourBlend(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE),
                PipelineBuilder::blendAdditive(),
                colourBlend(VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ZERO),
                colourBlend(VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_SRC_COLOR),
            };
            for (uint32_t b = 0; b < kRibbonBlends; ++b) {
                for (uint32_t v = 0; v < kPipelineVariantCount; ++v) {
                    ribbonPipelines_[b * kPipelineVariantCount + v] = buildRibbonPipeline(
                        ribbonBlends[b], (v & kVariantCull) ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE,
                        (v & kVariantNoDepthTest) == 0, (v & kVariantNoDepthWrite) == 0);
                }
            }
        }
        ribVert.destroy(); ribFrag.destroy();
    }

    timer.step("ribbons");

    // Clean up shader modules
    m2Vert.destroy(); m2Frag.destroy();
    particleVert.destroy(); particleFrag.destroy();

    return true;
}

bool M2Renderer::initialize(VkContext* ctx, VkDescriptorSetLayout perFrameLayout,
                            pipeline::AssetManager* assets) {
    if (initialized_) { assetManager = assets; return true; }
    vkCtx_ = ctx;
    assetManager = assets;

    // Announce the renderer diagnostics this build understands, and which of
    // them are active. A run that logs this line is definitely a build that has
    // them, which takes the guesswork out of "did that binary include the fix?".
    LOG_INFO("M2 render diagnostics available (NO_PARTICLES/NO_RIBBONS/NO_SKINNING): ",
             "particles=", core::envFlagEnabled("WOWEE_M2_NO_PARTICLES") ? "OFF" : "on",
             " ribbons=", core::envFlagEnabled("WOWEE_M2_NO_RIBBONS") ? "OFF" : "on",
             " skinning=", core::envFlagEnabled("WOWEE_M2_NO_SKINNING") ? "OFF" : "on",
             " maxBonesPerInstance=", kMaxBonesPerInstance);

    // Instance storage grows to tens of thousands as a session explores, and
    // each doubling reallocates the whole thing mid-frame: measured at 8.9ms
    // crossing 32k and 18.5ms crossing 64k, doubling again each time. Take that
    // allocation up front, where a stall is invisible.
    instances.reserve(65536);

    const unsigned hc = std::thread::hardware_concurrency();
    const size_t availableCores = (hc > 1u) ? static_cast<size_t>(hc - 1u) : 1ull;
    // Keep headroom for other frame tasks: M2 gets about half of non-main cores by default.
    const size_t defaultAnimThreads = std::max<size_t>(1, availableCores / 2);
    numAnimThreads_ = static_cast<uint32_t>(std::max<size_t>(
        1, envSizeOrDefault("WOWEE_M2_ANIM_THREADS", defaultAnimThreads)));
    LOG_INFO("Initializing M2 renderer (Vulkan, ", numAnimThreads_, " anim threads)...");

    VkDevice device = vkCtx_->getDevice();

    // --- Descriptor set layouts ---

    // Material set layout (set 1): binding 0 = sampler2D, binding 2 = M2Material UBO,
    // binding 3 = the second texture stage's sampler2D
    // (M2Params moved to push constants alongside model matrix)
    {
        VkDescriptorSetLayoutBinding bindings[3] = {};
        bindings[0].binding = 0;
        bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[0].descriptorCount = 1;
        bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        bindings[1].binding = 2;
        bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        bindings[1].descriptorCount = 1;
        bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        bindings[2].binding = 3;
        bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[2].descriptorCount = 1;
        bindings[2].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

        VkDescriptorSetLayoutCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = 3;
        ci.pBindings = bindings;
        vkCreateDescriptorSetLayout(device, &ci, nullptr, &materialSetLayout_);
    }

    // Bone set layout (set 2): binding 0 = STORAGE_BUFFER (bone matrices)
    {
        VkDescriptorSetLayoutBinding binding{};
        binding.binding = 0;
        binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        binding.descriptorCount = 1;
        binding.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;

        VkDescriptorSetLayoutCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = 1;
        ci.pBindings = &binding;
        vkCreateDescriptorSetLayout(device, &ci, nullptr, &boneSetLayout_);
    }

    // Instance data set layout (set 3): binding 0 = STORAGE_BUFFER (per-instance
    // data), 1 = this frame's chunked ground cover list, 2 = the ground cover's
    // static entries (registerDetailChunk), 3 = the client's point lights
    // outside the ray traced lighting (m2_vertex_lights.hpp).
    {
        VkDescriptorSetLayoutBinding bindings[4]{};
        for (uint32_t b = 0; b < 4; ++b) {
            bindings[b].binding = b;
            bindings[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            bindings[b].descriptorCount = 1;
            bindings[b].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        }

        VkDescriptorSetLayoutCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = 4;
        ci.pBindings = bindings;
        vkCreateDescriptorSetLayout(device, &ci, nullptr, &instanceSetLayout_);
    }

    // Particle texture set layout (set 1 for particles): binding 0 = sampler2D
    {
        VkDescriptorSetLayoutBinding binding{};
        binding.binding = 0;
        binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        binding.descriptorCount = 1;
        binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

        VkDescriptorSetLayoutCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = 1;
        ci.pBindings = &binding;
        vkCreateDescriptorSetLayout(device, &ci, nullptr, &particleTexLayout_);
    }

    // --- Descriptor pools ---
    {
        VkDescriptorPoolSize sizes[] = {
            {.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 2 * MAX_MATERIAL_SETS + 256},
            {.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = MAX_MATERIAL_SETS + 256},
        };
        VkDescriptorPoolCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = MAX_MATERIAL_SETS + 256;
        ci.poolSizeCount = 2;
        ci.pPoolSizes = sizes;
        ci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        vkCreateDescriptorPool(device, &ci, nullptr, &materialDescPool_);
    }
    {
        VkDescriptorPoolSize sizes[] = {
            {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = MAX_BONE_SETS},
        };
        VkDescriptorPoolCreateInfo ci{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = MAX_BONE_SETS;
        ci.poolSizeCount = 1;
        ci.pPoolSizes = sizes;
        ci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        vkCreateDescriptorPool(device, &ci, nullptr, &boneDescPool_);
    }

    // Create a small identity-bone SSBO + descriptor set so that non-animated
    // draws always have a valid set 2 bound.  The Intel ANV driver segfaults
    // on vkCmdDrawIndexed when a declared descriptor set slot is unbound.
    {
        // Single identity matrix (bone 0 = identity)
        glm::mat4 identity(1.0f);
        VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = sizeof(glm::mat4);
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo allocInfo{};
        createVmaBuffer(ctx->getAllocator(), &bci, &aci,
                        &dummyBoneBuffer_, &dummyBoneAlloc_, &allocInfo);
        if (allocInfo.pMappedData) {
            memcpy(allocInfo.pMappedData, &identity, sizeof(identity));
        }

        dummyBoneSet_ = allocateBoneSet();
        if (dummyBoneSet_) {
            VkDescriptorBufferInfo bufInfo{};
            bufInfo.buffer = dummyBoneBuffer_;
            bufInfo.offset = 0;
            bufInfo.range = sizeof(glm::mat4);
            VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            write.dstSet = dummyBoneSet_;
            write.dstBinding = 0;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            write.pBufferInfo = &bufInfo;
            vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
        }
    }

    // Mega bone SSBO - consolidates all animated instance bones into one buffer per frame.
    // Slot 0 = identity matrix (for non-animated instances), slots 1..N = animated instances.
    {
        // Each slot starts small and grows on demand (growSlotBuffers).
        const uint32_t boneStart = std::min(boneCapacity_, kBoneStartCapacity);
        const VkDeviceSize megaSize = VkDeviceSize(boneStart) * sizeof(glm::mat4);
        glm::mat4 identity(1.0f);
        for (int i = 0; i < 2; i++) {
            boneSlotCapacity_[i] = boneStart;
            VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = megaSize;
            bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            VmaAllocationCreateInfo aci{};
            aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
            aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
            VmaAllocationInfo allocInfo{};
            createVmaBuffer(ctx->getAllocator(), &bci, &aci,
                            &megaBoneBuffer_[i], &megaBoneAlloc_[i], &allocInfo);
            megaBoneMapped_[i] = allocInfo.pMappedData;

            // Slot 0: identity matrix (for non-animated instances)
            if (megaBoneMapped_[i]) {
                memcpy(megaBoneMapped_[i], &identity, sizeof(identity));
            }

            megaBoneSet_[i] = allocateBoneSet();
            if (megaBoneSet_[i]) {
                VkDescriptorBufferInfo bufInfo{};
                bufInfo.buffer = megaBoneBuffer_[i];
                bufInfo.offset = 0;
                bufInfo.range = megaSize;
                VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                write.dstSet = megaBoneSet_[i];
                write.dstBinding = 0;
                write.descriptorCount = 1;
                write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                write.pBufferInfo = &bufInfo;
                vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
            }
        }

        // Fresh buffers hold no bone data - invalidate any per-instance upload
        // tracking so prepareRender() re-uploads everything (defensive: instances
        // are normally empty when this runs, but re-init must not skip uploads).
        for (auto& inst : instances) {
            inst.megaBoneUploadedSlot[0] = inst.megaBoneUploadedSlot[1] = 0;
        }
    }

    // Instance data SSBO - per-frame buffer holding per-instance transforms, fade, bones.
    // Shader reads instanceData[push.instanceDataOffset + gl_InstanceIndex].
    {
        static_assert(sizeof(M2InstanceGPU) == 192, "M2InstanceGPU must be 192 bytes (std430)");
        // Each slot starts small and grows on demand (growSlotBuffers).
        const uint32_t instanceStart = std::min(instanceCapacity_, kInstanceStartCapacity);
        const VkDeviceSize instBufSize = VkDeviceSize(instanceStart) * sizeof(M2InstanceGPU);
        instanceSlotCapacity_[0] = instanceSlotCapacity_[1] = instanceStart;
        instanceDemandPeak_ = 0;
        instanceShort_ = 0;

        // Descriptor pool for 2 sets (double-buffered), four buffers each
        VkDescriptorPoolSize poolSize{.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 8};
        VkDescriptorPoolCreateInfo poolCi{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolCi.maxSets = 2;
        poolCi.poolSizeCount = 1;
        poolCi.pPoolSizes = &poolSize;
        vkCreateDescriptorPool(device, &poolCi, nullptr, &instanceDescPool_);

        for (int i = 0; i < 2; i++) {
            VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = instBufSize;
            bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            VmaAllocationCreateInfo aci{};
            aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
            aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
            VmaAllocationInfo allocInfo{};
            createVmaBuffer(ctx->getAllocator(), &bci, &aci,
                            &instanceBuffer_[i], &instanceAlloc_[i], &allocInfo);
            instanceMapped_[i] = allocInfo.pMappedData;

            VkDescriptorSetAllocateInfo setAi{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            setAi.descriptorPool = instanceDescPool_;
            setAi.descriptorSetCount = 1;
            setAi.pSetLayouts = &instanceSetLayout_;
            vkAllocateDescriptorSets(device, &setAi, &instanceSet_[i]);

            const VkDescriptorBufferInfo bufInfo{instanceBuffer_[i], 0, instBufSize};
            VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            write.dstSet = instanceSet_[i];
            write.dstBinding = 0;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            write.pBufferInfo = &bufInfo;
            vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);

            // The vertex lights: every entry's set (0, none, to start), then
            // the sets.
            const VkDeviceSize vlSize = VkDeviceSize(MAX_INSTANCE_DATA) * sizeof(int32_t) +
                                        VkDeviceSize(kMaxVertexLightSets) * kVertexLightSetVec4s * sizeof(glm::vec4);
            VkBufferCreateInfo vbci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            vbci.size = vlSize;
            vbci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            VmaAllocationInfo vlInfo{};
            createVmaBuffer(ctx->getAllocator(), &vbci, &aci, &vertexLightBuffer_[i], &vertexLightAlloc_[i], &vlInfo);
            vertexLightMapped_[i] = vlInfo.pMappedData;
            if (vertexLightMapped_[i]) std::memset(vertexLightMapped_[i], 0, static_cast<size_t>(vlSize));
            const VkDescriptorBufferInfo vlBufInfo{vertexLightBuffer_[i], 0, vlSize};
            VkWriteDescriptorSet vlWrite = write;
            vlWrite.dstBinding = 3;
            vlWrite.pBufferInfo = &vlBufInfo;
            vkUpdateDescriptorSets(device, 1, &vlWrite, 0, nullptr);
        }
        // The ground cover's buffers, a slot each until clutter is placed, so
        // bindings 1 and 2 are never left unwritten.
        if (initClutterBuffers()) {
            for (uint32_t i = 0; i < 2; ++i) bindClutterBuffers(i);
        }
    }

    // --- Pipeline layouts ---

    // Main M2 pipeline layout: set 0 = perFrame, set 1 = material, set 2 = bones, set 3 = instances
    // Push constant: int texCoordSet + int isFoliage + int instanceDataOffset
    //              + int clutterList + float clutterDistSq + vec3 centre as floats
    //              + a chunk draw's two texture matrices (80 bytes)
    {
        VkDescriptorSetLayout setLayouts[] = {perFrameLayout, materialSetLayout_, boneSetLayout_, instanceSetLayout_};
        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        pushRange.offset = 0;
        pushRange.size = 80;

        VkPipelineLayoutCreateInfo ci{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        ci.setLayoutCount = 4;
        ci.pSetLayouts = setLayouts;
        ci.pushConstantRangeCount = 1;
        ci.pPushConstantRanges = &pushRange;
        vkCreatePipelineLayout(device, &ci, nullptr, &pipelineLayout_);
    }

    // Particle pipeline layout: set 0 = perFrame, set 1 = particleTex
    // Push constant: vec2 tileCount + int alphaKey (12 bytes)
    {
        VkDescriptorSetLayout setLayouts[] = {perFrameLayout, particleTexLayout_};
        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        pushRange.offset = 0;
        pushRange.size = 20; // vec2 tileCount + int alphaKey + int lit + int fogMode

        VkPipelineLayoutCreateInfo ci{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        ci.setLayoutCount = 2;
        ci.pSetLayouts = setLayouts;
        ci.pushConstantRangeCount = 1;
        ci.pPushConstantRanges = &pushRange;
        vkCreatePipelineLayout(device, &ci, nullptr, &particlePipelineLayout_);
    }

    perFrameLayout_ = perFrameLayout;
    if (!buildMainPassPipelines(perFrameLayout)) return false;

    // --- Create dynamic particle buffers (mapped for CPU writes) ---
    {
        VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;

        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;

        VmaAllocationInfo allocInfo{};

        // M2 particle buffer
        // One per frame in flight (see kDynamicVBSlots): with a single
        // buffer the CPU rewrote what the GPU was still drawing from, and the
        // particles flickered whenever the two overlapped.
        static_assert(kDynamicVBSlots == MAX_FRAMES_IN_FLIGHT);
        for (uint32_t i = 0; i < kDynamicVBSlots; ++i) {
            bci.size = particleCapacity_ * kParticleVertexFloats * sizeof(float);
            createVmaBuffer(vkCtx_->getAllocator(), &bci, &aci, &m2ParticleVB_[i], &m2ParticleVBAlloc_[i], &allocInfo);
            m2ParticleVBMapped_[i] = allocInfo.pMappedData;

        // Ribbon vertex buffer - triangle strip: pos(3)+color(3)+alpha(1)+uv(2)=9 floats/vert
            bci.size = MAX_RIBBON_VERTS * 9 * sizeof(float);
            createVmaBuffer(vkCtx_->getAllocator(), &bci, &aci, &ribbonVB_[i], &ribbonVBAlloc_[i], &allocInfo);
            ribbonVBMapped_[i] = allocInfo.pMappedData;
        }
    }

    // --- Create white fallback texture ---
    {
        uint8_t white[] = {255, 255, 255, 255};
        whiteTexture_ = std::make_unique<VkTexture>();
        whiteTexture_->upload(*vkCtx_, white, 1, 1, VK_FORMAT_R8G8B8A8_UNORM);
        whiteTexture_->createSampler(device, VK_FILTER_LINEAR, VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT);
    }

    textureCacheBudgetBytes_ =
        envSizeMBOrDefault("WOWEE_M2_TEX_CACHE_MB", 4096) * 1024ull * 1024ull;
    modelCacheLimit_ = envSizeMBOrDefault("WOWEE_M2_MODEL_LIMIT", 6000);
    LOG_INFO("M2 texture cache budget: ", textureCacheBudgetBytes_ / (1024 * 1024), " MB");
    LOG_INFO("M2 model cache limit: ", modelCacheLimit_);

    LOG_INFO("M2 renderer initialized (Vulkan)");
    initialized_ = true;
    return true;
}

void M2Renderer::destroyPipelineVariants() {
    if (!vkCtx_) return;
    rendering::destroyPipelineVariants(vkCtx_->getDevice(), pipelineVariants_);
    rendering::destroyPipelineVariants(vkCtx_->getDevice(), gbufferVariants_);
}

void M2Renderer::destroyRibbonPipelines() {
    if (!vkCtx_) return;
    for (VkPipeline& p : ribbonPipelines_) {
        if (p) vkDestroyPipeline(vkCtx_->getDevice(), p, nullptr);
        p = VK_NULL_HANDLE;
    }
}

void M2Renderer::shutdown() {
    LOG_INFO("Shutting down M2 renderer...");
    if (!vkCtx_) return;

    ::wowee::rendering::deviceWaitIdle(vkCtx_->getDevice());
    VkDevice device = vkCtx_->getDevice();
    VmaAllocator alloc = vkCtx_->getAllocator();
    releaseMotion();

    // Delete model GPU resources
    for (auto& [id, model] : models) {
        destroyModelGPU(model);
    }
    models.clear();
    pinnedModelIds_.clear();

    instances.clear();
    shadowCullDirty_ = true;
    spatialGrid.clear();
    instanceIndexById.clear();
    instanceDedup_.clear();
    // Model and bone destruction above is deferred; drain it now while the
    // descriptor pools are still alive.
    vkCtx_->flushDeferredCleanup();

    // Delete cached textures. ~VkTexture is empty by design -- it has no device
    // or allocator to free with -- so clearing the map on its own drops the
    // unique_ptrs and leaks every image, view and allocation behind them.
    for (auto& [path, entry] : textureCache) {
        if (entry.texture) entry.texture->destroy(device, alloc);
    }
    textureCache.clear();
    stripTextures_.clear();
    clientStrips_.clear();
    clientStripSets_.clear();
    // The singletons the cache never held. Same reason as above: a
    // unique_ptr<VkTexture> releases nothing on its own.
    if (whiteTexture_) { whiteTexture_->destroy(device, alloc); whiteTexture_.reset(); }
    textureCacheBytes_ = 0;
    textureCacheCounter_ = 0;
    texturePropsByPtr_.clear();
    failedTextureCache_.clear();
    failedTextureRetryAt_.clear();
    loggedTextureLoadFails_.clear();
    textureLookupSerial_ = 0;
    textureBudgetRejectWarnings_ = 0;
    whiteTexture_.reset();

    // Clean up particle/ribbon buffers
    for (uint32_t i = 0; i < kDynamicVBSlots; ++i) {
        destroy(alloc, m2ParticleVB_[i], m2ParticleVBAlloc_[i]);
        destroy(alloc, ribbonVB_[i], ribbonVBAlloc_[i]);
    }

    // Destroy pipelines
    auto destroyPipeline = [&](VkPipeline& p) { if (p) { vkDestroyPipeline(device, p, nullptr); p = VK_NULL_HANDLE; } };
    destroyPipeline(opaquePipeline_);
    destroyPipeline(cutoutPipeline_);
    destroyPipeline(alphaTestPipeline_);
    destroyPipeline(alphaPipeline_);
    destroyPipeline(fadedKeyPipeline_);
    destroyPipeline(additivePipeline_);
    destroyPipelineVariants();
    destroyPipeline(noAlphaAddPipeline_);
    destroyPipeline(modPipeline_);
    destroyPipeline(mod2xPipeline_);
    destroyPipeline(particlePipeline_);
    destroyPipeline(particleAdditivePipeline_);
    destroyPipeline(particleNoAlphaAddPipeline_);
    destroyPipeline(particleModPipeline_);
    destroyPipeline(particleMod2xPipeline_);
    destroyRibbonPipelines();

    destroy(device, pipelineLayout_);
    destroy(device, particlePipelineLayout_);
    destroy(device, ribbonPipelineLayout_);

    // Destroy descriptor pools and layouts
    destroy(alloc, dummyBoneBuffer_, dummyBoneAlloc_);
    // dummyBoneSet_ is freed implicitly when boneDescPool_ is destroyed
    dummyBoneSet_ = VK_NULL_HANDLE;
    // Mega bone SSBO cleanup (sets freed implicitly with boneDescPool_)
    for (int i = 0; i < 2; i++) {
        destroy(alloc, megaBoneBuffer_[i], megaBoneAlloc_[i]);
        megaBoneMapped_[i] = nullptr;
        megaBoneSet_[i] = VK_NULL_HANDLE;
    }
    destroy(device, materialDescPool_);
    if (boneDescPool_) {
        if (boneDescPoolGeneration_) boneDescPoolGeneration_->fetch_add(1, std::memory_order_relaxed);
        vkDestroyDescriptorPool(device, boneDescPool_, nullptr);
        boneDescPool_ = VK_NULL_HANDLE;
    }
    // Instance data SSBO cleanup (sets freed with instanceDescPool_)
    for (int i = 0; i < 2; i++) {
        destroy(alloc, instanceBuffer_[i], instanceAlloc_[i]);
        instanceMapped_[i] = nullptr;
        destroy(alloc, vertexLightBuffer_[i], vertexLightAlloc_[i]);
        vertexLightMapped_[i] = nullptr;
        instanceSet_[i] = VK_NULL_HANDLE;
    }
    destroy(device, instanceDescPool_);
    destroyClutterBuffers();

    destroy(device, materialSetLayout_);
    destroy(device, boneSetLayout_);
    destroy(device, instanceSetLayout_);
    destroy(device, particleTexLayout_);

    // Destroy shadow resources
    destroyPipeline(shadowPipeline_);
    destroy(device, shadowPipelineLayout_);
    destroyPipeline(shadowInstancedPipeline_);
    destroyPipeline(shadowInstancedDepthOnlyPipeline_);
    destroy(device, shadowInstancedLayout_);
    destroyPipeline(shadowSkinnedPipeline_);
    destroy(device, shadowSkinnedLayout_);
    for (int i = 0; i < 2; i++) {
        destroy(alloc, shadowInstanceBuffer_[i], shadowInstanceAlloc_[i]);
        shadowInstanceMapped_[i] = nullptr;
        shadowInstanceSet_[i] = VK_NULL_HANDLE;  // freed with the pool
    }
    destroy(device, shadowInstanceDescPool_);
    for (auto& pool : shadowTexPool_) { if (pool) { vkDestroyDescriptorPool(device, pool, nullptr); pool = VK_NULL_HANDLE; } }
    destroyShadowParamsSet(device, alloc, shadowParams_);

    initialized_ = false;
}

void M2Renderer::destroyModelGPU(M2ModelGPU& model) {
    if (!vkCtx_) return;
    releaseRtModel(model);
    VmaAllocator alloc = vkCtx_->getAllocator();
    destroy(alloc, model.vertexBuffer, model.vertexAlloc);
    destroy(alloc, model.indexBuffer, model.indexAlloc);
    VkDevice device = vkCtx_->getDevice();
    for (auto& batch : model.batches) {
        if (batch.materialSet) { vkFreeDescriptorSets(device, materialDescPool_, 1, &batch.materialSet); batch.materialSet = VK_NULL_HANDLE; }
        destroy(alloc, batch.materialUBO, batch.materialUBOAlloc);
    }
    // Free pre-allocated particle texture descriptor sets
    for (auto& pSet : model.particleTexSets) {
        if (pSet) { vkFreeDescriptorSets(device, materialDescPool_, 1, &pSet); pSet = VK_NULL_HANDLE; }
    }
    model.particleTexSets.clear();
    // Free ribbon texture descriptor sets
    for (auto& rSet : model.ribbonTexSets) {
        if (rSet) { vkFreeDescriptorSets(device, materialDescPool_, 1, &rSet); rSet = VK_NULL_HANDLE; }
    }
    model.ribbonTexSets.clear();
}

VkDescriptorSet M2Renderer::allocateMaterialSet() {
    VkDescriptorSetAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = materialDescPool_;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &materialSetLayout_;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkResult result = vkAllocateDescriptorSets(vkCtx_->getDevice(), &ai, &set);
    if (result != VK_SUCCESS) {
        LOG_ERROR("M2Renderer: material descriptor set allocation failed (", result, ")");
        return VK_NULL_HANDLE;
    }
    return set;
}

VkDescriptorSet M2Renderer::allocateBoneSet() {
    VkDescriptorSetAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = boneDescPool_;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &boneSetLayout_;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkResult result = vkAllocateDescriptorSets(vkCtx_->getDevice(), &ai, &set);
    if (result != VK_SUCCESS) {
        LOG_ERROR("M2Renderer: bone descriptor set allocation failed (", result, ")");
        return VK_NULL_HANDLE;
    }
    return set;
}

// ---------------------------------------------------------------------------
// M2 collision mesh: build spatial grid + classify triangles
// ---------------------------------------------------------------------------
void M2ModelGPU::CollisionMesh::build() {
    if (indices.size() < 3 || vertices.empty()) return;
    triCount = static_cast<uint32_t>(indices.size() / 3);

    // Bounding box for grid
    glm::vec3 bmin(std::numeric_limits<float>::max());
    glm::vec3 bmax(-std::numeric_limits<float>::max());
    for (const auto& v : vertices) {
        bmin = glm::min(bmin, v);
        bmax = glm::max(bmax, v);
    }
    boundsMin = bmin;
    boundsMax = bmax;

    gridOrigin = glm::vec2(bmin.x, bmin.y);
    gridCellsX = std::max(1, std::min(32, static_cast<int>(std::ceil((bmax.x - bmin.x) / CELL_SIZE))));
    gridCellsY = std::max(1, std::min(32, static_cast<int>(std::ceil((bmax.y - bmin.y) / CELL_SIZE))));

    cellFloorTris.resize(static_cast<size_t>(gridCellsX) * static_cast<size_t>(gridCellsY));
    cellWallTris.resize(static_cast<size_t>(gridCellsX) * static_cast<size_t>(gridCellsY));
    triBounds.resize(triCount);

    for (uint32_t ti = 0; ti < triCount; ti++) {
        uint16_t i0 = indices[ti * 3];
        uint16_t i1 = indices[ti * 3 + 1];
        uint16_t i2 = indices[ti * 3 + 2];
        if (i0 >= vertices.size() || i1 >= vertices.size() || i2 >= vertices.size()) continue;

        const auto& v0 = vertices[i0];
        const auto& v1 = vertices[i1];
        const auto& v2 = vertices[i2];

        triBounds[ti].minZ = std::min({v0.z, v1.z, v2.z});
        triBounds[ti].maxZ = std::max({v0.z, v1.z, v2.z});

        glm::vec3 normal = glm::cross(v1 - v0, v2 - v0);
        float normalLen = glm::length(normal);
        float absNz = (normalLen > 0.001f) ? std::abs(normal.z / normalLen) : 0.0f;
        bool isFloor = (absNz >= 0.35f);  // ~70° max slope (relaxed for steep stairs)
        bool isWall  = (absNz < 0.65f);

        float triMinX = std::min({v0.x, v1.x, v2.x});
        float triMaxX = std::max({v0.x, v1.x, v2.x});
        float triMinY = std::min({v0.y, v1.y, v2.y});
        float triMaxY = std::max({v0.y, v1.y, v2.y});

        int cxMin = std::clamp(static_cast<int>((triMinX - gridOrigin.x) / CELL_SIZE), 0, gridCellsX - 1);
        int cxMax = std::clamp(static_cast<int>((triMaxX - gridOrigin.x) / CELL_SIZE), 0, gridCellsX - 1);
        int cyMin = std::clamp(static_cast<int>((triMinY - gridOrigin.y) / CELL_SIZE), 0, gridCellsY - 1);
        int cyMax = std::clamp(static_cast<int>((triMaxY - gridOrigin.y) / CELL_SIZE), 0, gridCellsY - 1);

        for (int cy = cyMin; cy <= cyMax; cy++) {
            for (int cx = cxMin; cx <= cxMax; cx++) {
                int ci = cy * gridCellsX + cx;
                if (isFloor) cellFloorTris[ci].push_back(ti);
                if (isWall)  cellWallTris[ci].push_back(ti);
            }
        }
    }
}

/// The triangles of one cell array that a query box reaches, deduplicated.
///
/// Floors and walls are asked separately and the two queries differed in one
/// token: which array they read. A triangle spanning several cells is filed
/// under each, so the sort and unique are not tidiness - a caller that tests
/// the same triangle twice counts two hits, and a raycast then reports an even
/// number of crossings where there was one surface.
void M2ModelGPU::CollisionMesh::gatherTrisInRange(
        const std::vector<std::vector<uint32_t>>& cells,
        float minX, float minY, float maxX, float maxY,
        std::vector<uint32_t>& out) const {
    out.clear();
    if (gridCellsX == 0 || gridCellsY == 0) return;

    const int cxMin = std::clamp(static_cast<int>((minX - gridOrigin.x) / CELL_SIZE), 0, gridCellsX - 1);
    const int cxMax = std::clamp(static_cast<int>((maxX - gridOrigin.x) / CELL_SIZE), 0, gridCellsX - 1);
    const int cyMin = std::clamp(static_cast<int>((minY - gridOrigin.y) / CELL_SIZE), 0, gridCellsY - 1);
    const int cyMax = std::clamp(static_cast<int>((maxY - gridOrigin.y) / CELL_SIZE), 0, gridCellsY - 1);

    const size_t cellCount = static_cast<size_t>(cxMax - cxMin + 1) *
                             static_cast<size_t>(cyMax - cyMin + 1);
    out.reserve(cellCount * 8);
    for (int cy = cyMin; cy <= cyMax; cy++) {
        for (int cx = cxMin; cx <= cxMax; cx++) {
            const auto& cell = cells[cy * gridCellsX + cx];
            out.insert(out.end(), cell.begin(), cell.end());
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
}

void M2ModelGPU::CollisionMesh::getFloorTrisInRange(
        float minX, float minY, float maxX, float maxY,
        std::vector<uint32_t>& out) const {
    gatherTrisInRange(cellFloorTris, minX, minY, maxX, maxY, out);
}

void M2ModelGPU::CollisionMesh::getWallTrisInRange(
        float minX, float minY, float maxX, float maxY,
        std::vector<uint32_t>& out) const {
    gatherTrisInRange(cellWallTris, minX, minY, maxX, maxY, out);
}

bool M2Renderer::hasModel(uint32_t modelId) const {
    return models.find(modelId) != models.end();
}

float M2Renderer::getModelVertexRadius(uint32_t modelId) const {
    const auto it = models.find(modelId);
    return it != models.end() ? it->second.vertexRadius : 0.0f;
}

namespace {

} // namespace

void M2Renderer::markModelAsSpellEffect(uint32_t modelId) {
    auto it = models.find(modelId);
    if (it != models.end()) {
        it->second.isSpellEffect = true;
        it->second.isSpellKit = true;
        // Spell effects MUST have bone animation for ribbons/particles to work.
        if (it->second.disableAnimation && it->second.hasAnimation) {
            it->second.disableAnimation = false;
            LOG_INFO("SpellEffect: re-enabled animation for '", it->second.name, "'");
        }
    }
}

void M2Renderer::censusInstance(const M2Instance& instance) {
    static const bool kCensus = std::getenv("WOWEE_M2_CENSUS") != nullptr;
    if (!kCensus) return;
    auto it = models.find(instance.modelId);
    if (it == models.end()) return;
    const M2ModelGPU& gpu = it->second;
    static std::set<std::string> said;
    if (!said.insert(gpu.name).second) return;
    const float authored = gpu.boundMax.z - gpu.boundMin.z;
    LOG_WARNING("M2 census instance: '", gpu.name, "' scale=", instance.scale,
                " authoredH=", authored, " drawnH=", authored * instance.scale,
                " top=", instance.position.z + gpu.boundMax.z * instance.scale);
}

namespace {
// A part of the parse for the loaded model: moved out of it when the caller
// gave it over (`own` is the parse itself), copied otherwise.
template <typename T>
T takePart(const pipeline::M2Model& model, pipeline::M2Model* own, T pipeline::M2Model::*part) {
    if (own) return std::move(own->*part);
    return model.*part;
}
} // namespace

bool M2Renderer::loadModel(const pipeline::M2Model& model, uint32_t modelId) {
    return loadModelFrom(model, nullptr, modelId);
}

bool M2Renderer::loadModel(pipeline::M2Model&& model, uint32_t modelId) {
    const bool loaded = loadModelFrom(model, &model, modelId);
    // The parse is the caller's no longer: what was not moved into the loaded
    // model (vertices, indices, texture names, ...) is let go here, not when
    // the tile or the spawn that held it is done.
    model = pipeline::M2Model{};
    return loaded;
}

bool M2Renderer::loadModelFrom(const pipeline::M2Model& model, pipeline::M2Model* own, uint32_t modelId) {
    // From the copies below on, `model` reads only what was not taken from it:
    // what was is read from gpuModel, which holds the same.
    if (models.find(modelId) != models.end()) {
        // Already loaded
        return true;
    }
    if (models.size() >= modelCacheLimit_) {
        if (modelLimitRejectWarnings_ < 3) {
            LOG_WARNING("M2 model cache full (", models.size(), "/", modelCacheLimit_,
                        "), skipping model load: id=", modelId, " name=", model.name);
        }
        ++modelLimitRejectWarnings_;
        return false;
    }

    // Every model this renderer takes on, named once.
    //
    // Creatures say what they draw through the spawner, and doodads are placed
    // from ADTs that can be read offline - but a spell visual, an attached
    // effect or anything else spawned at runtime appears in no list at all.
    // The Elemental Slave's white sheets are the case: its own model, skins,
    // particles, ribbons, bones and vertex weights were each measured and
    // found correct, which leaves something drawn beside it that nothing names.
    //
    // Cheap enough to leave on - once per model, and a session loads a few
    // hundred - and it is the list every "what is that thing" question starts
    // from.
    // Off unless asked for. This is an inventory, not a fault: it names every
    // model the renderer takes on, which is 197 lines of a 884-line log and
    // the largest single source in it. Worth having - it is what finally
    // showed that an imported override, not the shipped model, was what the
    // client drew - and not worth carrying every session.
    //
    // Two budgets, because one is eaten by the other. A zone's terrain streams
    // in hundreds of doodads within a second or two of arriving, and on the
    // first run of this the four hundred were spent before the creature that
    // prompted it had even spawned. Doodads are placed from ADTs and can be
    // enumerated offline; what cannot is anything spawned at runtime, so that
    // gets the larger share and its own allowance.
    static const bool kLoadDiag = core::envFlagEnabled("WOWEE_M2_LOAD_DIAG", false);
    if (kLoadDiag) {
        const bool placedDoodad = model.name.rfind("WORLD\\", 0) == 0 ||
                                  model.name.rfind("world\\", 0) == 0;
        static core::LogBudget doodadLoadBudget(120, "placed doodad models named at load");
        static core::LogBudget spawnedLoadBudget(600, "spawned models named at load");
        core::LogBudget& budget = placedDoodad ? doodadLoadBudget : spawnedLoadBudget;
        if (budget.take()) {
            LOG_WARNING("M2 load: '", model.name.empty() ? "<unnamed>" : model.name,
                        "' id=", modelId,
                        " verts=", model.vertices.size(),
                        " emitters=", model.particleEmitters.size(),
                        " ribbons=", model.ribbonEmitters.size());
        }
    }

    bool hasGeometry = !model.vertices.empty() && !model.indices.empty();
    bool hasParticles = !model.particleEmitters.empty();
    bool hasRibbons   = !model.ribbonEmitters.empty();
    if (!hasGeometry && !hasParticles && !hasRibbons && model.collisionIndices.empty()) {
        LOG_WARNING("M2 model has no renderable content: id=", modelId,
                    " name=", model.name.empty() ? "<unnamed>" : model.name);
        return false;
    }

    M2ModelGPU gpuModel;
    gpuModel.name = model.name;

    // Use tight bounds from actual vertices for collision/camera occlusion.
    // Header bounds in some M2s are overly conservative.
    glm::vec3 tightMin(0.0f);
    glm::vec3 tightMax(0.0f);
    if (hasGeometry) {
        tightMin = glm::vec3(std::numeric_limits<float>::max());
        tightMax = glm::vec3(-std::numeric_limits<float>::max());
        for (const auto& v : model.vertices) {
            // Skip NaN-positioned vertices - would corrupt the bounds
            // (glm::min on NaN is implementation-defined) and feed NaN
            // into the camera-occlusion / culling AABB.
            if (!std::isfinite(v.position.x) || !std::isfinite(v.position.y) ||
                !std::isfinite(v.position.z)) continue;
            tightMin = glm::min(tightMin, v.position);
            tightMax = glm::max(tightMax, v.position);
        }
        // If all vertices were NaN (very unlikely after the loader scrub
        // but defense in depth), fall back to a unit box around origin.
        if (tightMin.x > tightMax.x) {
            tightMin = glm::vec3(-1.0f);
            tightMax = glm::vec3(1.0f);
        }
    }

    // One of collision without geometry is as large as that.
    if (!hasGeometry && !model.collisionVertices.empty()) {
        tightMin = glm::vec3(std::numeric_limits<float>::max());
        tightMax = glm::vec3(-std::numeric_limits<float>::max());
        for (const glm::vec3& v : model.collisionVertices) {
            tightMin = glm::min(tightMin, v);
            tightMax = glm::max(tightMax, v);
        }
    }

    // Classify model from name and geometry - pure function, no GPU dependencies.
    auto cls = classifyM2Model(model.name, tightMin, tightMax,
                                model.vertices.size(),
                                model.particleEmitters.size());
    const bool isInvisibleTrap   = cls.isInvisibleTrap;
    if (isInvisibleTrap) {
        LOG_INFO("Loading InvisibleTrap model: ", model.name, " (will be invisible, no collision)");
    }

    gpuModel.isInvisibleTrap             = cls.isInvisibleTrap;
    gpuModel.collisionSteppedFountain    = cls.collisionSteppedFountain;
    gpuModel.collisionSteppedLowPlatform = cls.collisionSteppedLowPlatform;
    gpuModel.collisionBridge             = cls.collisionBridge;
    gpuModel.collisionPlanter            = cls.collisionPlanter;
    gpuModel.collisionStatue             = cls.collisionStatue;
    gpuModel.collisionTreeTrunk          = cls.collisionTreeTrunk;
    gpuModel.collisionNarrowVerticalProp = cls.collisionNarrowVerticalProp;
    gpuModel.collisionSmallSolidProp     = cls.collisionSmallSolidProp;
    gpuModel.collisionNoBlock            = cls.collisionNoBlock;
    gpuModel.isGroundDetail              = cls.isGroundDetail;
    gpuModel.isFoliageLike               = cls.isFoliageLike;
    gpuModel.shadowWindFoliage           = cls.shadowWindFoliage;
    gpuModel.isFireflyEffect             = cls.isFireflyEffect;
    gpuModel.isSmallFoliage              = cls.isSmallFoliage;
    gpuModel.isSpellEffect               = cls.isSpellEffect;
    gpuModel.isWaterVegetation           = cls.isWaterVegetation;
    gpuModel.isLanternLike               = cls.isLanternLike;
    gpuModel.isKoboldFlame               = cls.isKoboldFlame;
    gpuModel.isWaterfall                 = cls.isWaterfall;
    gpuModel.isBrazierOrFire             = cls.isBrazierOrFire;
    gpuModel.isTorch                     = cls.isTorch;
    // Named a torch, a lantern by what it is made of: Undercity's hanging
    // Undead_Torch01/02 are glass on a chain with no flame (torchIsLantern).
    // A lamp, then (detectLamp), not a fire.
    if (cls.isTorch && model.lights.empty()) {
        std::vector<std::string> texNames;
        texNames.reserve(model.textures.size());
        for (const auto& t : model.textures) texNames.push_back(t.filename);
        if (torchIsLantern(model.particleEmitters.size(), texNames)) {
            gpuModel.isTorch = false;
            gpuModel.isLanternLike = true;
            gpuModel.torchLantern = true;
        }
    }
    // Data-driven flight-path detection: name tokens miss many flying doodads
    // (buzzards, swallows, bird swarms, ...). A small mesh whose bone animation
    // translates it tens of units is a flight-path doodad - it visibly freezes
    // mid-air whenever distance culling stops its bone updates, so give it the
    // same treatment as named sky birds.
    bool flightPathDoodad = cls.isSkyBird;
    if (!flightPathDoodad) {
        glm::vec3 meshExtent = tightMax - tightMin;
        const bool smallMesh = meshExtent.x < 6.0f && meshExtent.y < 6.0f &&
                               meshExtent.z < 6.0f;
        if (smallMesh) {
            constexpr float kFlightPathRange = 15.0f;
            for (const auto& bone : model.bones) {
                for (const auto& seq : bone.translation.sequences) {
                    for (const auto& v : seq.vec3Values) {
                        if (std::abs(v.x) > kFlightPathRange ||
                            std::abs(v.y) > kFlightPathRange ||
                            std::abs(v.z) > kFlightPathRange) {
                            flightPathDoodad = true;
                            break;
                        }
                    }
                    if (flightPathDoodad) break;
                }
                if (flightPathDoodad) break;
            }
            if (flightPathDoodad) {
                LOG_DEBUG("Flight-path doodad detected (unnamed sky bird): ", model.name);
            }
        }
    }
    gpuModel.isSkyBird                   = flightPathDoodad;
    gpuModel.isLightBeam                 = cls.isLightBeam;
    // WOWEE_M2_CENSUS=1: every model that loads, once, with what it is made
    // of and what the classifier made of it.
    //
    // Gated on the fire classification, this said nothing at all - and that
    // was the answer: hasWord(n, "bonfire") wants "bonfire" delimited, so
    // ORCPVPBONFIRELARGE is not a fire as far as the classifier is concerned,
    // and neither is anything else whose name runs its words together. A
    // screenshot cannot be grepped and guessing at the model has cost two
    // rounds, so this just lists them.
    static const bool kCensus = std::getenv("WOWEE_M2_CENSUS") != nullptr;
    if (kCensus) {
        LOG_WARNING("M2 census: '", gpuModel.name,
                    "' h=", tightMax.z - tightMin.z,
                    " top=", tightMax.z,
                    " verts=", model.vertices.size(),
                    " batches=", model.batches.size(),
                    " emitters=", model.particleEmitters.size(),
                    " ribbons=", model.ribbonEmitters.size(),
                    " bones=", model.bones.size(),
                    " fire=", cls.isBrazierOrFire ? 1 : 0,
                    " torch=", cls.isTorch ? 1 : 0,
                    " spellFx=", cls.isSpellEffect ? 1 : 0);
    }
    gpuModel.isTransportDoodad           = cls.isTransportDoodad;
    gpuModel.boundMin = tightMin;
    gpuModel.boundMax = tightMax;
    gpuModel.vertexBoxMin = model.vertexBoxMin;
    gpuModel.vertexBoxMax = model.vertexBoxMax;
    gpuModel.hasVertexBox = model.hasVertexBox;
    gpuModel.vertexRadius = model.vertexRadius;
    gpuModel.collisionBoxMin = model.boundMin;
    gpuModel.collisionBoxMax = model.boundMax;
    gpuModel.boundRadius = model.boundRadius;
    // Fallback when the M2 header reports 0. Measured from the model origin,
    // like the header value it stands in for: the sphere this feeds is centred
    // there, not on the box. See pipeline/model_bounds.hpp.
    if (gpuModel.boundRadius < 0.01f && !model.vertices.empty()) {
        gpuModel.boundRadius =
            pipeline::modelBoundsOf(model.vertices,
                                    [](const pipeline::M2Vertex& v) {
                                        return v.position;
                                    })
                .radius;
    }
    gpuModel.indexCount = static_cast<uint32_t>(model.indices.size());
    gpuModel.vertexCount = static_cast<uint32_t>(model.vertices.size());

    // Store bone/sequence data for animation
    gpuModel.bones = takePart(model, own, &pipeline::M2Model::bones);
    gpuModel.attachments = takePart(model, own, &pipeline::M2Model::attachments);
    gpuModel.attachmentLookup = takePart(model, own, &pipeline::M2Model::attachmentLookup);
    gpuModel.sequences = takePart(model, own, &pipeline::M2Model::sequences);
    gpuModel.events = takePart(model, own, &pipeline::M2Model::events);
    gpuModel.globalSequenceDurations = takePart(model, own, &pipeline::M2Model::globalSequenceDurations);
    gpuModel.hasAnimation = false;
    for (const auto& bone : gpuModel.bones) {
        // A billboard bone turns toward the camera every frame, so a model
        // that has one is animated even when no track moves anything. Without
        // this the bones were posed once at spawn, and a glow card or a face
        // such as the demon crystal's eyes stayed turned to wherever the
        // camera was then - edge-on, and so invisible, from everywhere else.
        if (bone.translation.hasData() || bone.rotation.hasData() || bone.scale.hasData() ||
            (bone.flags & kM2BoneAnyBillboard) != 0) {
            gpuModel.hasAnimation = true;
            break;
        }
    }
    {
        std::vector<int16_t> parents(gpuModel.bones.size());
        std::vector<bool> billboard(gpuModel.bones.size());
        bool any = false;
        for (size_t b = 0; b < gpuModel.bones.size(); ++b) {
            parents[b] = gpuModel.bones[b].parentBone;
            billboard[b] = (gpuModel.bones[b].flags & kM2BoneAnyBillboard) != 0;
            any = any || billboard[b];
        }
        gpuModel.billboardOwner.clear();
        if (any) gpuModel.billboardOwner = rt_lights::billboardOwners(parents, billboard);
    }

    // Build collision mesh + spatial grid from M2 bounding geometry
    gpuModel.collision.vertices = takePart(model, own, &pipeline::M2Model::collisionVertices);
    gpuModel.collision.indices = takePart(model, own, &pipeline::M2Model::collisionIndices);
    gpuModel.collision.normals = takePart(model, own, &pipeline::M2Model::collisionNormals);
    gpuModel.collision.build();
    if (gpuModel.collision.valid()) {
        core::Logger::getInstance().debug("  M2 collision mesh: ", gpuModel.collision.triCount,
            " tris, grid ", gpuModel.collision.gridCellsX, "x", gpuModel.collision.gridCellsY);
    }


    // Batch all GPU uploads (VB, IB, textures) into a single command buffer
    // submission with one fence wait, instead of one fence wait per upload.
    vkCtx_->beginUploadBatch();

    if (hasGeometry) {
        // Create VBO with interleaved vertex data
        // Format: position (3), normal (3), texcoord0 (2), texcoord1 (2), boneWeights (4), boneIndices (4 as float)
        const size_t floatsPerVertex = 18;
        std::vector<float> vertexData;
        vertexData.reserve(model.vertices.size() * floatsPerVertex);

        for (const auto& v : model.vertices) {
            vertexData.push_back(v.position.x);
            vertexData.push_back(v.position.y);
            vertexData.push_back(v.position.z);
            vertexData.push_back(v.normal.x);
            vertexData.push_back(v.normal.y);
            vertexData.push_back(v.normal.z);
            vertexData.push_back(v.texCoords[0].x);
            vertexData.push_back(v.texCoords[0].y);
            vertexData.push_back(v.texCoords[1].x);
            vertexData.push_back(v.texCoords[1].y);
            float w0 = v.boneWeights[0] / 255.0f;
            float w1 = v.boneWeights[1] / 255.0f;
            float w2 = v.boneWeights[2] / 255.0f;
            float w3 = v.boneWeights[3] / 255.0f;
            vertexData.push_back(w0);
            vertexData.push_back(w1);
            vertexData.push_back(w2);
            vertexData.push_back(w3);
            vertexData.push_back(static_cast<float>(std::min(v.boneIndices[0], uint8_t(127))));
            vertexData.push_back(static_cast<float>(std::min(v.boneIndices[1], uint8_t(127))));
            vertexData.push_back(static_cast<float>(std::min(v.boneIndices[2], uint8_t(127))));
            vertexData.push_back(static_cast<float>(std::min(v.boneIndices[3], uint8_t(127))));
        }

        // Upload vertex buffer to GPU
        {
            // Readable back: the ray traced scene registers the model again
            // from it, keeping no copy of its own (onRtActive).
            auto buf = uploadBuffer(*vkCtx_,
                vertexData.data(), vertexData.size() * sizeof(float),
                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
            gpuModel.vertexBuffer = buf.buffer;
            gpuModel.vertexAlloc = buf.allocation;
        }

        // Upload index buffer to GPU
        {
            auto buf = uploadBuffer(*vkCtx_,
                model.indices.data(), model.indices.size() * sizeof(uint16_t),
                VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
            gpuModel.indexBuffer = buf.buffer;
            gpuModel.indexAlloc = buf.allocation;
        }

        if (!gpuModel.vertexBuffer || !gpuModel.indexBuffer) {
            LOG_ERROR("M2Renderer::loadModel: GPU buffer upload failed for model ", modelId);
        }
    }

    // Load ALL textures from the model into a local vector.
    // textureLoadFailed[i] is true if texture[i] had a named path that failed to load.
    // Such batches are hidden (batchOpacity=0) rather than rendered white.
    std::vector<VkTexture*> allTextures;
    std::vector<bool> textureLoadFailed;
    std::vector<std::string> textureKeysLower;
    if (assetManager) {
        for (size_t ti = 0; ti < model.textures.size(); ti++) {
            const auto& tex = model.textures[ti];
            std::string texPath = tex.filename;
            // Some extracted M2 texture strings contain embedded NUL + garbage suffix.
            // Truncate at first NUL so valid paths like "...foo.blp\0junk" still resolve.
            size_t nul = texPath.find('\0');
            if (nul != std::string::npos) {
                texPath.resize(nul);
            }
            if (!texPath.empty()) {
                std::string texKey = texPath;
                std::replace(texKey.begin(), texKey.end(), '/', '\\');
                std::transform(texKey.begin(), texKey.end(), texKey.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                VkTexture* texPtr = loadTexture(texPath, tex.flags);
                bool failed = (texPtr == whiteTexture_.get());
                if (failed) {
                    static uint32_t loggedModelTextureFails = 0;
                    static bool loggedModelTextureFailSuppressed = false;
                    if (loggedModelTextureFails < 250) {
                        LOG_WARNING("M2 model ", model.name, " texture[", ti, "] failed to load: ", texPath);
                        ++loggedModelTextureFails;
                    } else if (!loggedModelTextureFailSuppressed) {
                        LOG_WARNING("M2 model texture-failure warnings suppressed after ",
                                    loggedModelTextureFails, " entries");
                        loggedModelTextureFailSuppressed = true;
                    }
                }
                if (isInvisibleTrap) {
                    LOG_INFO("  InvisibleTrap texture[", ti, "]: ", texPath, " -> ", (failed ? "WHITE" : "OK"));
                }
                allTextures.push_back(texPtr);
                textureLoadFailed.push_back(failed);
                textureKeysLower.push_back(std::move(texKey));
            } else {
                if (isInvisibleTrap) {
                    LOG_INFO("  InvisibleTrap texture[", ti, "]: EMPTY (using white fallback)");
                }
                // A slot with no filename is one the model expects someone
                // else to fill: a creature skin from CreatureDisplayInfo
                // (types 11-13), a character component, an item texture. When
                // nothing fills it the batch draws the white fallback, flat
                // and unlit, and the only sign is on screen - which is what
                // "glow cards rendered as white 2D meshes" turned out to be
                // every previous time it was reported.
                //
                // Not an error: plenty of these are filled a moment later by
                // setModelTexture or setTextureSlotOverride, and the renderer
                // cannot see that from here. It is worth naming anyway,
                // because when it is not filled nothing else says so and the
                // model has to be guessed at from a screenshot.
                // Type 0 means the model names its own texture, so an empty
                // name is a broken model - and it draws flat white, which
                // reads as a missing texture rather than as a bad file.
                //
                // This was written the other way round at first, warning for
                // types 11-13, where an empty name is how a creature says its
                // skin comes from CreatureDisplayInfo. It never fired once.
                // Meanwhile the Elemental Slave's white sheets were an
                // imported override with three type-0 slots and no names in
                // them, which this would have found in a single run.
                if (tex.type == 0) {
                    static core::LogBudget unnamedSlotBudget(
                        24, "M2 models with an unnamed texture of their own");
                    if (unnamedSlotBudget.take()) {
                        LOG_WARNING("M2 '", model.name, "' texture[", ti,
                                    "] names no file but is type 0, which means it"
                                    " should - it draws white");
                    }
                }
                allTextures.push_back(whiteTexture_.get());
                textureLoadFailed.push_back(false);  // Empty filename = intentional white (type!=0)
                textureKeysLower.emplace_back();
            }
        }
    }

    // Copy particle emitter data and resolve textures
    gpuModel.particleEmitters = takePart(model, own, &pipeline::M2Model::particleEmitters);
    gpuModel.particleSplines.resize(gpuModel.particleEmitters.size());
    for (size_t i = 0; i < gpuModel.particleEmitters.size(); ++i) {
        if (gpuModel.particleEmitters[i].emitterType == 3) {
            gpuModel.particleSplines[i].setPoints(gpuModel.particleEmitters[i].splinePoints);
        }
    }
    gpuModel.particleTextures.resize(gpuModel.particleEmitters.size(), whiteTexture_.get());
    for (size_t ei = 0; ei < gpuModel.particleEmitters.size(); ei++) {
        uint16_t texIdx = gpuModel.particleEmitters[ei].texture;
        if (texIdx < allTextures.size() && allTextures[texIdx] != nullptr) {
            gpuModel.particleTextures[ei] = allTextures[texIdx];
        } else {
            LOG_WARNING("M2 '", model.name, "' particle emitter[", ei,
                        "] texture index ", texIdx, " out of range (", allTextures.size(),
                        " textures) - using white fallback");
        }
    }

    // Pre-allocate one stable descriptor set per particle emitter to avoid per-frame allocation.
    // This prevents materialDescPool_ exhaustion when many emitters are active each frame.
    if (particleTexLayout_ && materialDescPool_ && !gpuModel.particleEmitters.empty()) {
        VkDevice device = vkCtx_->getDevice();
        gpuModel.particleTexSets.resize(gpuModel.particleEmitters.size(), VK_NULL_HANDLE);
        for (size_t ei = 0; ei < gpuModel.particleEmitters.size(); ei++) {
            VkDescriptorSetAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = materialDescPool_;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = &particleTexLayout_;
            if (vkAllocateDescriptorSets(device, &ai, &gpuModel.particleTexSets[ei]) == VK_SUCCESS) {
                // Valid, not merely non-null: descriptorInfo() returns the
                // texture's handles as they are, so one whose upload failed
                // writes a null view and sampler into a live descriptor and
                // declares SHADER_READ_ONLY_OPTIMAL over it.
                VkTexture* tex = gpuModel.particleTextures[ei];
                if (!tex || !tex->isValid()) tex = whiteTexture_.get();
                if (!tex || !tex->isValid()) continue;
                VkDescriptorImageInfo imgInfo = tex->descriptorInfo();
                VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                write.dstSet = gpuModel.particleTexSets[ei];
                write.dstBinding = 0;
                write.descriptorCount = 1;
                write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                write.pImageInfo = &imgInfo;
                vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
            }
        }
    }

    // Copy ribbon emitter data and resolve each texture and material pair: the
    // texture a direct index into the model's textures.
    gpuModel.ribbonEmitters = takePart(model, own, &pipeline::M2Model::ribbonEmitters);
    gpuModel.lights = takePart(model, own, &pipeline::M2Model::lights);
    if (!gpuModel.ribbonEmitters.empty()) {
        VkDevice device = vkCtx_->getDevice();
        gpuModel.ribbonMaterialStart.assign(1, 0u);
        for (size_t ri = 0; ri < gpuModel.ribbonEmitters.size(); ri++) {
            for (const auto& rm : gpuModel.ribbonEmitters[ri].materials) {
                VkTexture* tex = rm.textureIndex < allTextures.size() ? allTextures[rm.textureIndex] : nullptr;
                if (!tex) {
                    LOG_WARNING("M2 '", model.name, "' ribbon emitter[", ri, "] texture ", rm.textureIndex,
                                " of ", allTextures.size(), " missing - using white");
                    tex = whiteTexture_.get();
                }
                VkDescriptorSet set = VK_NULL_HANDLE;
                // A set of its own (particleTexLayout_: a single sampler).
                if (particleTexLayout_ && materialDescPool_) {
                    VkDescriptorSetAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                    ai.descriptorPool = materialDescPool_;
                    ai.descriptorSetCount = 1;
                    ai.pSetLayouts = &particleTexLayout_;
                    VkTexture* bound = (tex && tex->isValid()) ? tex : whiteTexture_.get();
                    if (bound && bound->isValid() &&
                        vkAllocateDescriptorSets(device, &ai, &set) == VK_SUCCESS) {
                        VkDescriptorImageInfo imgInfo = bound->descriptorInfo();
                        VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                        write.dstSet = set;
                        write.dstBinding = 0;
                        write.descriptorCount = 1;
                        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                        write.pImageInfo = &imgInfo;
                        vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
                    }
                }
                gpuModel.ribbonTextures.push_back(tex);
                gpuModel.ribbonTexSets.push_back(set);
                gpuModel.ribbonMaterials.push_back(client_ribbon::materialState(rm.flags, rm.blendMode));
            }
            gpuModel.ribbonMaterialStart.push_back(static_cast<uint32_t>(gpuModel.ribbonTexSets.size()));
        }
        LOG_DEBUG("  Ribbon emitters loaded: ", gpuModel.ribbonEmitters.size());
    }

    // Copy texture transform data for UV animation
    gpuModel.textureTransforms = takePart(model, own, &pipeline::M2Model::textureTransforms);
    gpuModel.textureTransformLookup = takePart(model, own, &pipeline::M2Model::textureTransformLookup);
    gpuModel.colorRGBTracks = takePart(model, own, &pipeline::M2Model::colorRGBTracks);
    gpuModel.colorAlphaTracks = takePart(model, own, &pipeline::M2Model::colorAlphaTracks);
    gpuModel.textureWeightTracks = takePart(model, own, &pipeline::M2Model::textureWeightTracks);
    gpuModel.hasTextureAnimation = false;

    // What of it hides what is behind it from the pointer: the batches that
    // draw opaque, one of them with nothing to draw left out.
    std::vector<std::pair<uint32_t, uint32_t>> hidingRanges;

    // Build per-batch GPU entries
    if (!model.batches.empty()) {
        for (const auto& batch : model.batches) {
            // A submesh that reaches past the model's own indices is not drawn.
            //
            // vkCmdDrawIndexed does not check this and the GPU does not survive
            // it: validation caught a batch starting at index 6,290,784 of a
            // 768-index buffer - an ending offset 25 MB past the end - repeated
            // 46 times over twelve seconds before the device was lost. The same
            // start every time, so it is a submesh read from the wrong offset
            // rather than memory going bad, and this client parses two M2
            // layouts whose skin data does not sit in the same place.
            //
            // Dropping the submesh loses a piece of one doodad. Drawing it
            // loses the device.
            const uint64_t end = static_cast<uint64_t>(batch.indexStart) + batch.indexCount;
            if (end > gpuModel.indexCount) {
                LOG_WARNING("M2 '", gpuModel.name, "': submesh indices ",
                            batch.indexStart, "..", end, " lie past the model's ",
                            gpuModel.indexCount, " - not drawn");
                continue;
            }
            M2ModelGPU::BatchGPU bgpu;
            bgpu.indexStart = batch.indexStart;
            bgpu.indexCount = batch.indexCount;

            // Store texture animation index from batch
            bgpu.textureAnimIndex = batch.textureAnimIndex;
            if (bgpu.textureAnimIndex != 0xFFFF) {
                gpuModel.hasTextureAnimation = true;
            }

            // Store blend mode and flags from material
            if (batch.materialIndex < model.materials.size()) {
                bgpu.blendMode = model.materials[batch.materialIndex].blendMode;
                bgpu.materialFlags = model.materials[batch.materialIndex].flags;
                if (bgpu.blendMode >= 2) gpuModel.hasTransparentBatches = true;
            }

            // Copy LOD level from batch
            bgpu.submeshLevel = batch.submeshLevel;

            // Resolve texture: batch.textureIndex → textureLookup → allTextures
            VkTexture* tex = whiteTexture_.get();
            bool texFailed = false;
            std::string batchTexKeyLower;
            if (batch.textureIndex < model.textureLookup.size()) {
                uint16_t texIdx = model.textureLookup[batch.textureIndex];
                if (texIdx < allTextures.size()) {
                    tex = allTextures[texIdx];
                    texFailed = (texIdx < textureLoadFailed.size()) && textureLoadFailed[texIdx];
                    if (texIdx < textureKeysLower.size()) {
                        batchTexKeyLower = textureKeysLower[texIdx];
                    }
                }
                if (texIdx < model.textures.size()) {
                    bgpu.texFlags = static_cast<uint8_t>(model.textures[texIdx].flags & 0x3);
                }
            } else if (!allTextures.empty()) {
                LOG_WARNING("M2 '", model.name, "' batch textureIndex ", batch.textureIndex,
                            " out of range (textureLookup size=", model.textureLookup.size(),
                            ") - falling back to texture[0]");
                tex = allTextures[0];
                texFailed = !textureLoadFailed.empty() && textureLoadFailed[0];
                if (!textureKeysLower.empty()) {
                    batchTexKeyLower = textureKeysLower[0];
                }
            }

            bgpu.texture = tex;
            const auto tcls = classifyBatchTexture(batchTexKeyLower);
            bgpu.starLayer = tcls.starPointLayer;
            // A flat emissive card: a lantern's glow, or the GLOW32 card a
            // torch, fire pit or brazier pairs with its flame mesh. Both are
            // drawn by their material; this only keeps them out of the ray
            // traced scene, where a card would cast a shadow. The client
            // places no light at them - its WMO light is baked into the
            // vertex colours.
            const bool modelLanternFamily = gpuModel.isLanternLike;
            const bool torchGlowCard = gpuModel.isTorch &&
                tcls.hasGlowToken && tcls.hasGlowCardToken;
            const bool fireGlowCard = gpuModel.isBrazierOrFire &&
                tcls.hasGlowToken && tcls.hasGlowCardToken;
            const bool lanternGlowHint =
                tcls.softGlowSurface ||
                tcls.exactLanternGlowTex ||
                torchGlowCard ||
                fireGlowCard ||
                ((tcls.hasGlowToken || (modelLanternFamily && tcls.hasFlameToken)) &&
                 (tcls.lanternFamily || modelLanternFamily) &&
                 (!tcls.likelyFlame || modelLanternFamily));
            bgpu.glowCardLike = lanternGlowHint &&
                (tcls.hasGlowCardToken || tcls.softGlowSurface);
            if (tex != nullptr && tex != whiteTexture_.get()) {
                auto pit = texturePropsByPtr_.find(tex);
                if (pit != texturePropsByPtr_.end()) {
                    bgpu.hasAlpha = pit->second.hasAlpha;
                    bgpu.alphaIsSilhouette = pit->second.alphaIsSilhouette;
                }
            }
            // The batch's shader: how many textures it combines, by what, and
            // where each one's coordinates come from.
            bool shaderless = false;
            {
                const uint16_t shaderId = m2ShaderIdOf(model, batch);
                const uint16_t firstCoord = batch.textureUnit < model.textureCoordCombos.size()
                    ? model.textureCoordCombos[batch.textureUnit] : 0;
                const M2BatchCombiner comb = m2ResolveCombiner(shaderId, batch.textureCount, firstCoord);
                shaderless = !comb.drawn;
                bgpu.combinerModes = m2PackCombinerModes(comb);
                bgpu.coordSources = m2PackCoordSources(comb);
                if (comb.stages > 1) {
                    // The second texture, through the same lookup.
                    bgpu.texture2 = whiteTexture_.get();
                    const uint32_t li = static_cast<uint32_t>(batch.textureIndex) + 1;
                    if (li < model.textureLookup.size()) {
                        const uint16_t texIdx2 = model.textureLookup[li];
                        if (texIdx2 < allTextures.size() && allTextures[texIdx2]) {
                            bgpu.texture2 = allTextures[texIdx2];
                        }
                    }
                }
            }

            // Start at full opacity; hide only if texture failed to load.
            bgpu.batchOpacity = texFailed ? 0.0f : 1.0f;
            bgpu.priorityPlane = batch.priorityPlane;
            // Shader id 0x8000 gets no shader, and a batch with none is not
            // drawn.
            if (shaderless) bgpu.batchOpacity = 0.0f;

            // And say so, because invisible is indistinguishable from absent.
            //
            // A tree reported as missing its inner bark, with the top floating
            // over a transparent gap, is one batch of two: the trunk drawn at
            // zero opacity while the canopy draws normally. Nothing named it.
            // The texture loader logs where a file fails, but a batch turned
            // invisible three steps later on the strength of that flag said
            // nothing at all, so the search went to the texture files - which
            // were all present and correct - instead of to the batch.
            if (texFailed) {
                static core::LogBudget hiddenBatchBudget(
                    16, "M2 batches hidden because their texture did not load");
                if (hiddenBatchBudget.take()) {
                    LOG_WARNING("M2 batch drawn invisible: '", model.name, "' batch ",
                                gpuModel.batches.size(), " wanted '", batchTexKeyLower,
                                "' and did not get it");
                }
            }

            // The batch's colour and transparency, which the client takes on
            // every draw: a track that moves is sampled per frame at draw time,
            // one that does not is its one value here - zero included, which
            // the client draws as nothing.
            if (bgpu.batchOpacity > 0.0f) {
                if (batch.colorIndex < model.colorRGB.size()) {
                    // The batch's authored colour. A glow card is painted
                    // white and coloured here, so without it every fire in the
                    // world burns white: Orgrimmar's carries (1.0, 0.329, 0.0).
                    bgpu.tint = model.colorRGB[batch.colorIndex];
                }
                // Through the lookup, as the client resolves it: the batch's
                // index names a lookup entry, which names the track.
                uint16_t weightIdx = 0xFFFF;
                if (batch.transparencyIndex < model.textureWeightLookup.size()) {
                    weightIdx = model.textureWeightLookup[batch.transparencyIndex];
                }
                if (batch.colorIndex < gpuModel.colorAlphaTracks.size()) bgpu.colorTrackIndex = batch.colorIndex;
                if (weightIdx < gpuModel.textureWeightTracks.size()) bgpu.weightTrackIndex = weightIdx;

                // A track moves if a sequence has more than one key, two
                // sequences hold keys (each its own value), it runs on a
                // global clock - or some sequences hold a key and others none,
                // since an empty one is the default (1) rather than the key.
                // Dalaran's fountain is that: its water, basin and crystals
                // are keyed to 0 in sequence 149 alone and so visible in
                // Stand, its Tirion statue keyed to 0 in Stand and visible in
                // 149. Taken as still, each batch got the one key there was,
                // 0 for nearly all of it, and the fountain drew as nothing but
                // its particles.
                auto animates = [](const std::vector<pipeline::M2AnimationTrack>& tracks, uint16_t idx) {
                    if (idx >= tracks.size()) return false;
                    const auto& t = tracks[idx];
                    if (t.globalSequence >= 0) return true;
                    int keyed = 0;
                    int empty = 0;
                    for (const auto& seq : t.sequences) {
                        if (seq.timestamps.size() > 1) return true;
                        if (!seq.timestamps.empty()) ++keyed; else ++empty;
                    }
                    return keyed > 1 || (keyed > 0 && empty > 0);
                };
                bgpu.colorAnimated = animates(gpuModel.colorAlphaTracks, bgpu.colorTrackIndex) ||
                                     animates(gpuModel.colorRGBTracks, bgpu.colorTrackIndex) ||
                                     animates(gpuModel.textureWeightTracks, bgpu.weightTrackIndex);

                float staticAlpha = 1.0f;
                if (batch.colorIndex < model.colorAlphas.size()) staticAlpha *= model.colorAlphas[batch.colorIndex];
                if (weightIdx < model.textureWeights.size()) staticAlpha *= model.textureWeights[weightIdx];
                bgpu.staticAlpha = std::clamp(staticAlpha, 0.0f, 1.0f);
                if (!bgpu.colorAnimated && bgpu.staticAlpha < 0.004f) bgpu.batchOpacity = 0.0f;
            }

            // Why a batch of a named model came out the way it did.
            //
            // Set WOWEE_M2_BATCH_DIAG to a substring of the model's name and
            // every batch of every model matching it is printed once, as it is
            // built. A batch that never reaches the screen leaves no other
            // trace: the values that decide its fate are read here and then
            // only compared, so a mesh that vanishes looks the same from the
            // outside as one that was never in the file.
            static const std::string kBatchDiag = [] {
                const char* v = std::getenv("WOWEE_M2_BATCH_DIAG");
                std::string s = v ? v : "";
                std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
                    return static_cast<char>(std::tolower(c));
                });
                return s;
            }();
            if (!kBatchDiag.empty()) {
                std::string lowerName = model.name;
                std::transform(lowerName.begin(), lowerName.end(), lowerName.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (lowerName.find(kBatchDiag) != std::string::npos) {
                    // At warning, because the log carries nothing below it.
                    // Setting WOWEE_M2_BATCH_DIAG is asking for these lines,
                    // and they were being written where nobody could read
                    // them - which is the same as not writing them.
                    LOG_WARNING("M2 BATCH '", model.name, "' #", gpuModel.batches.size(),
                             ": tex='", batchTexKeyLower,
                             "' blend=", static_cast<int>(bgpu.blendMode),
                             " matFlags=0x", std::hex, bgpu.materialFlags, std::dec,
                             " alphaTestWillBe=",
                             m2BatchNeedsAlphaTest(bgpu.blendMode, bgpu.hasAlpha) ? 1 : 0,
                             " hasAlpha=", bgpu.hasAlpha ? "Y" : "N",
                             " alphaIsSilhouette=", bgpu.alphaIsSilhouette ? "Y" : "N",
                             " glowCardLike=", bgpu.glowCardLike ? "Y" : "N",
                             " opacity=", bgpu.batchOpacity,
                             " idxCount=", bgpu.indexCount,
                             " texFailed=", texFailed ? "Y" : "N");
                }
            }

            if (pointer_pick::doodadBatchHides(batch.flags, batch.materialLayer, bgpu.blendMode,
                                               bgpu.materialFlags, bgpu.batchOpacity > 0.0f)) {
                hidingRanges.emplace_back(batch.indexStart, batch.indexCount);
            }
            gpuModel.batches.push_back(bgpu);
        }
        gpuModel.pickMesh = pointer_pick::doodadMesh(model.vertices, model.indices, hidingRanges);
    } else {
        // Fallback: single batch covering all indices with first texture
        M2ModelGPU::BatchGPU bgpu;
        bgpu.indexStart = 0;
        bgpu.indexCount = gpuModel.indexCount;
        bgpu.texture = allTextures.empty() ? whiteTexture_.get() : allTextures[0];
        if (bgpu.texture != nullptr && bgpu.texture != whiteTexture_.get()) {
            auto pit = texturePropsByPtr_.find(bgpu.texture);
            if (pit != texturePropsByPtr_.end()) {
                bgpu.hasAlpha = pit->second.hasAlpha;
                bgpu.alphaIsSilhouette = pit->second.alphaIsSilhouette;
            }
        }
        gpuModel.batches.push_back(bgpu);
    }

    vkCtx_->endUploadBatch();

    // Allocate Vulkan descriptor sets and UBOs for each batch
    for (auto& bgpu : gpuModel.batches) {
        // Create combined UBO for M2Params (binding 1) + M2Material (binding 2)
        // We allocate them as separate buffers for clarity
        VmaAllocationInfo matAllocInfo{};
        {
            VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = sizeof(M2MaterialUBO);
            bci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
            VmaAllocationCreateInfo aci{};
            aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
            aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
            createVmaBuffer(vkCtx_->getAllocator(), &bci, &aci, &bgpu.materialUBO, &bgpu.materialUBOAlloc, &matAllocInfo);

            // Write initial material data (static per-batch - fadeAlpha updated at draw time)
            M2MaterialUBO mat{};
            mat.hasTexture = (bgpu.texture != nullptr && bgpu.texture != whiteTexture_.get()) ? 1 : 0;
            mat.combiners = bgpu.combinerModes;
            mat.alphaTest = m2BatchNeedsAlphaTest(bgpu.blendMode, bgpu.hasAlpha) ? 1 : 0;
            mat.tintR = bgpu.tint.r;
            mat.tintG = bgpu.tint.g;
            mat.tintB = bgpu.tint.b;
            mat.unlit = (bgpu.materialFlags & 0x01) ? 1 : 0;
            mat.unfogged = (bgpu.materialFlags & 0x02) ? 1 : 0;
            mat.blendMode = bgpu.blendMode;
            mat.fadeAlpha = bgpu.staticAlpha;
            mat.specularIntensity = 0.5f;
            mat.emissiveBoost = 1.0f;
            memcpy(matAllocInfo.pMappedData, &mat, sizeof(mat));
            bgpu.materialUBOMapped = matAllocInfo.pMappedData;

            // What the sky model's layers are actually being given, once each.
            //
            // Three fixes have been aimed at this by reading - the colour key,
            // the alpha test's screen-space rescale, the order of the sky
            // early-out - and the flicker survived all three, which means the
            // reading was wrong about which of these values the sky's blended
            // layers carry. Twenty-three of them is too many to hold in the
            // head, and only this says what they are.
            if (skyMode_) {
                LOG_INFO("skyM2 batch ", &bgpu - gpuModel.batches.data(),
                         ": blend=", static_cast<int>(bgpu.blendMode),
                         " alphaTest=", mat.alphaTest,
                         " hasAlpha=", bgpu.hasAlpha ? 1 : 0,
                         " unlit=", mat.unlit,
                         " glowCardLike=", bgpu.glowCardLike ? 1 : 0,
                         " texAnim=", bgpu.textureAnimIndex,
                         " tint=(", bgpu.tint.r, ",", bgpu.tint.g, ",", bgpu.tint.b, ")");
            }
        }

        // Allocate descriptor set and write all bindings
        bgpu.materialSet = allocateMaterialSet();
        // Valid, not merely non-null - the same shape as the particle and
        // ribbon sets below. descriptorInfo() returns the texture's handles as
        // they are, so one whose upload or view creation failed writes
        // VK_NULL_HANDLE into a live descriptor and declares
        // SHADER_READ_ONLY_OPTIMAL over it, which reaches an NVIDIA driver as a
        // graphics engine exception and a lost device. See #123.
        //
        // The set is dropped when even the white fallback is unsampleable, and
        // the render passes already skip a batch with no set: losing a batch
        // costs part of a model, and a null image view costs the device.
        VkTexture* batchTex = (bgpu.texture && bgpu.texture->isValid())
            ? bgpu.texture : whiteTexture_.get();
        if (!batchTex || !batchTex->isValid()) bgpu.materialSet = VK_NULL_HANDLE;
        if (bgpu.materialSet) {
            VkDescriptorImageInfo imgInfo = batchTex->descriptorInfo();

            VkDescriptorBufferInfo matBufInfo{};
            matBufInfo.buffer = bgpu.materialUBO;
            matBufInfo.offset = 0;
            matBufInfo.range = sizeof(M2MaterialUBO);

            // The second stage's texture, white for a batch of one (it is not
            // sampled then) or one that would not load.
            VkTexture* batchTex2 = (bgpu.texture2 && bgpu.texture2->isValid())
                ? bgpu.texture2 : batchTex;
            if (!bgpu.texture2 && whiteTexture_ && whiteTexture_->isValid()) {
                batchTex2 = whiteTexture_.get();
            }
            VkDescriptorImageInfo imgInfo2 = batchTex2->descriptorInfo();

            VkWriteDescriptorSet writes[3] = {};
            // binding 0: texture
            writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[0].dstSet = bgpu.materialSet;
            writes[0].dstBinding = 0;
            writes[0].descriptorCount = 1;
            writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[0].pImageInfo = &imgInfo;
            // binding 2: M2Material UBO
            writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[1].dstSet = bgpu.materialSet;
            writes[1].dstBinding = 2;
            writes[1].descriptorCount = 1;
            writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            writes[1].pBufferInfo = &matBufInfo;
            // binding 3: the second stage's texture
            writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[2].dstSet = bgpu.materialSet;
            writes[2].dstBinding = 3;
            writes[2].descriptorCount = 1;
            writes[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[2].pImageInfo = &imgInfo2;

            vkUpdateDescriptorSets(vkCtx_->getDevice(), 3, writes, 0, nullptr);
        }
    }


    // The lamp's light and what glows first: the ray traced scene leaves the
    // models that give light out of its occluders (registerRtModel).
    if (!skyMode_) {
        detectLamp(gpuModel, model);
        computeGlow(gpuModel, model, whiteTexture_.get());
        computeFlameClouds(gpuModel);
    }
    registerRtModel(gpuModel, model);
    models[modelId] = std::move(gpuModel);
    spatialIndexDirty_ = true;  // Map may have rehashed - refresh cachedModel pointers

    LOG_DEBUG("Loaded M2 model: ", model.name, " (", models[modelId].vertexCount, " vertices, ",
              models[modelId].indexCount / 3, " triangles, ", models[modelId].batches.size(), " batches)");


    return true;
}

} // namespace rendering
} // namespace wowee

namespace wowee {
namespace rendering {

struct M2ModelGPU::RtSkin {
    RtScene::MeshSource bind;
    std::vector<std::array<uint8_t, 4>> boneIdx, boneWgt;  // per position, as the vertices have them
};

// Where the traced lighting takes a point of `model` carried by `bone`
// (rt_lights::steadyBoneCarried): by this frame's pose, but not turned with
// the camera by a billboard bone above it.
static glm::mat4 rtSteadyCarried(const M2ModelGPU& model, const M2Instance& inst, uint32_t bone) {
    const uint32_t owner = bone < model.billboardOwner.size() ? model.billboardOwner[bone] : ~0u;
    const glm::vec3 pivot = owner < model.bones.size() ? model.bones[owner].pivot : glm::vec3(0.0f);
    return rt_lights::steadyBoneCarried(inst.drawMatrix(), inst.boneMatrices, bone, owner, pivot);
}

namespace {
/// What of a model visibly gives off light as it stands now - the rule for
/// every light a model carries while ray tracing (the user's; the client lights
/// nothing with these at runtime): a light shines exactly while its source
/// shows that it emits. Its particles: an emitter on and emitting in the
/// sequence it plays (the on/off track as the particle pass reads it, and a
/// rate above nothing), or flames it emitted still alive. Or its glowing
/// surface: a batch drawn to glow - a glow card, an unlit material (flag 0x01)
/// or an additive one (blend 3, 4) - whose colour and transparency tracks leave
/// it showing. A cold log pile, a goober bonfire before it is lit (Thunder
/// Bluff's G_Bonfire, whose flames are on only in the sequence its game
/// object's state plays), a lamp whose glass is dark by day: nothing burns,
/// nothing lights. Where the model's own glow or emitter follows the hour, its
/// light does with it. No hour of its own.
struct Emission {
    bool emitting = false;  ///< an emitter on and emitting
    bool live = false;      ///< particles still alive
    bool glowing = false;   ///< a glow batch showing
    bool hasSource = false; ///< any emitter or glow batch at all
    bool any() const { return emitting || live || glowing; }
};

bool glowBatch(const M2ModelGPU::BatchGPU& batch) {
    return batch.glowCardLike || (batch.materialFlags & 0x01u) != 0 || batch.blendMode == 3 ||
           batch.blendMode == 4;
}

Emission emission(const M2ModelGPU& model, const M2Instance& inst) {
    Emission e;
    e.hasSource = !model.particleEmitters.empty();
    for (const auto& em : model.particleEmitters) {
        if (!em.enabled) continue;
        if (m2_track::sampleFloat(em.enabledTrack, inst.currentSequenceIndex, inst.animTime,
                                  inst.globalSequenceTime, model.globalSequenceDurations, 1.0f) < 0.5f) {
            continue;
        }
        const float rate = m2_track::sampleFloat(em.emissionRate, inst.currentSequenceIndex, inst.animTime,
                                                 inst.globalSequenceTime, model.globalSequenceDurations, 0.0f);
        if (rate + std::max(0.0f, em.emissionRateVary) > 0.0f) {
            e.emitting = true;
            break;
        }
    }
    e.live = !inst.fxView().particles.empty();
    for (const auto& batch : model.batches) {
        if (!glowBatch(batch) || batch.batchOpacity < 0.01f) continue;
        e.hasSource = true;
        const glm::vec4 mul = m2_internal::batchColorMul(model, batch, inst.currentSequenceIndex, inst.animTime,
                                                         inst.globalSequenceTime);
        if (mul.a < 0.0f || (mul.a > 0.01f && std::max(mul.r, std::max(mul.g, mul.b)) > 0.01f)) {
            e.glowing = true;
            break;
        }
    }
    return e;
}
}  // namespace

namespace {
// Every batch the traced mesh holds (registerRtModel's: not blended, not
// hidden, no star layer) has its colour alpha at zero in the instance's frame:
// the model is not drawn at all, and casts nothing in the traced scene either.
// A destroyed Ulduar storm beacon's collapse (ULDUAR_BUILDING01DFX) ends on
// Stand, every piece's alpha 0, its bones in the bind pose - the whole intact
// tower, unseen, that went on shadowing the ground as the tower (T672).
// One batch unseen in the instance's frame: colour-animated and at alpha
// zero (the main pass draws it so).
bool rtBatchUnseen(const M2ModelGPU& model, const M2Instance& inst, uint16_t index) {
    if (index >= model.batches.size()) return false;
    const auto& batch = model.batches[index];
    if (!batch.colorAnimated) return false;
    return m2_internal::batchColorMul(model, batch, inst.currentSequenceIndex, inst.animTime, inst.globalSequenceTime)
               .a < 0.004f;
}

// Whether any traced batch can fade out by its colour alpha.
bool rtFades(const M2ModelGPU& model) {
    for (const auto& batch : model.batches) {
        if (batch.blendMode >= 2 || batch.batchOpacity < 0.01f || batch.starLayer) continue;
        if (batch.colorAnimated) return true;
    }
    return false;
}

bool rtUnseenWhole(const M2ModelGPU& model, const M2Instance& inst) {
    bool any = false;
    for (const auto& batch : model.batches) {
        if (batch.blendMode >= 2 || batch.batchOpacity < 0.01f || batch.starLayer) continue;
        if (!batch.colorAnimated) return false;
        any = true;
    }
    if (!any) return false;
    for (const auto& batch : model.batches) {
        if (batch.blendMode >= 2 || batch.batchOpacity < 0.01f || batch.starLayer) continue;
        if (m2_internal::batchColorMul(model, batch, inst.currentSequenceIndex, inst.animTime,
                                       inst.globalSequenceTime)
                .a >= 0.004f)
            return false;
    }
    return true;
}
}  // namespace

void M2Renderer::logRtLightDiag(const glm::vec3& eye, float radius) const {
    for (const M2Instance& inst : instances) {
        const M2ModelGPU* model = inst.cachedModel;
        if (!model) continue;
        // Every fixture with a light of its own out to the lights' range;
        // the rest within the radius.
        const bool fixture = !model->lights.empty() || model->isLamp || model->isBrazierOrFire || model->isTorch;
        if (glm::length(inst.position - eye) > (fixture ? std::max(radius, 120.0f) : radius)) continue;
        const bool listed = std::find(rtLitInstances_.begin(), rtLitInstances_.end(), inst.id) != rtLitInstances_.end();
        LOG_WARNING("RT doodad '", model->name, "' at ", glm::length(inst.position - eye), " yd (", inst.position.x, ", ", inst.position.y, ", ", inst.position.z, "): lights ",
                 model->lights.size(), model->isBrazierOrFire ? " fire" : "", model->isTorch ? " torch" : "",
                 model->isLamp ? " lamp" : "", " glow ", model->glowPatches.size(), " emitters ",
                 model->particleEmitters.size(), " live ", inst.fxView().particles.size(),
                 inst.interiorLit ? " interior" : "", listed ? " listed" : "", " lampBone ", model->lampBone, " bones ", inst.boneMatrices.size());
        {
            const Emission e = emission(*model, inst);
            int glowBatches = 0;
            for (const auto& batch : model->batches) glowBatches += glowBatch(batch) && batch.batchOpacity >= 0.01f;
            LOG_WARNING("RT doodad emits: ", e.any() ? "yes" : "NO", " (emitting ", e.emitting, ", live ", e.live,
                        ", glow ", e.glowing, " of ", glowBatches, " glow batches", e.hasSource ? "" : ", no source at all", ")");
        }
        if (model->lights.empty() && model->isLamp) {
            // A lamp with no light of its own (T658): the light collectRtLights
            // makes of it - where, how far, what colour, whether its emission
            // gate lets it shine and whether a WMO interior's bake holds it -
            // and the glass it is tinted by.
            rt_lights::PointLight l = rt_lights::lampLight(model->lampLocal,
                                                           rtSteadyCarried(*model, inst, model->lampBone));
            const float fade = std::clamp(inst.fade, 0.0f, 1.0f);
            l.color *= lampTint(*model) * fade;
            const glm::vec3 glass = model->lampGlass;
            LOG_WARNING("RT doodad lamp light at (", l.position.x, ", ", l.position.y, ", ", l.position.z, ") reach ",
                        l.attenuationEnd, " start ", l.attenuationStart, " colour (", l.color.r, ", ", l.color.g, ", ",
                        l.color.b, ") fade ", fade, " glass (", glass.r, ", ", glass.g, ", ", glass.b, ")",
                        " tint (", lampTint(*model).r, ", ", lampTint(*model).g, ", ", lampTint(*model).b, ") gate ", emission(*model, inst).any() ? "SHINES" : "OFF",
                        inst.interiorLit && !inst.isGameObject ? " baked (shadows only)" : " adds light",
                        listed ? "" : " NOT in the lit list");
        }
        if (model->lights.empty() && (model->isBrazierOrFire || model->isTorch)) {
            const glm::vec3 bmin = model->hasVertexBox ? model->vertexBoxMin : model->boundMin;
            const glm::vec3 bmax = model->hasVertexBox ? model->vertexBoxMax : model->boundMax;
            const rt_lights::PointLight l = rt_lights::fireLight(bmin, bmax, inst.modelMatrix, model->isTorch, 0.0f, 0.0f);
            const auto flame = rt_lights::flameCentre(
                model->particleEmitters, [&](uint32_t bone) { return rtSteadyCarried(*model, inst, bone); }, &model->flameClouds);
            const glm::vec3 at = flame ? *flame : l.position;
            LOG_WARNING("RT doodad fire light at (", at.x, ", ", at.y, ", ", at.z, ")", flame ? " flames" : " box top",
                        " reach ", l.attenuationEnd, " fade ", inst.fade,
                        emission(*model, inst).any() ? " burning" : " NOT burning (no light)");
        }
    }
}

void M2Renderer::computeGlow(M2ModelGPU& gpuModel, const pipeline::M2Model& model, const VkTexture* standIn) {
    gpuModel.glowPatches.clear();
    gpuModel.glowPulseBone = ~0u;
    // The bones are the loaded model's: a parse given over has none left.
    gpuModel.pulsingBones = rt_lights::pulsingBones(gpuModel.bones);
    if (model.vertices.empty() || model.indices.empty()) return;
    const bool anyPulse = std::find(gpuModel.pulsingBones.begin(), gpuModel.pulsingBones.end(), uint8_t{1}) !=
                          gpuModel.pulsingBones.end();
    // What of a glowing batch each vertex's bone carries, by area.
    auto forEachGlowTriangle = [&](auto&& onTriangle) {
        for (uint32_t bi = 0; bi < gpuModel.batches.size(); ++bi) {
            const auto& batch = gpuModel.batches[bi];
            // A batch on the white stand-in says nothing of its colour: a slot
            // somebody else fills (an item's or a creature's skin, which a
            // unit's particle twin never gets - those batches are the character
            // renderer's to draw) or a texture that did not load. Taken as white
            // it gave Perdition's Blade, whose unlit blade is orange, a white
            // light on the ground under it.
            if (!batch.texture || batch.texture == standIn) continue;
            // What it shows (rt_lights::batchGlowColor): the texture's mean over
            // what of it is visible, times the batch's colour - here where it
            // does not move, per frame where it does (collectRtLights).
            const glm::vec3 texel = batch.texture->averageColor();
            const float coverage = batch.texture->alphaCoverage();
            const glm::vec3 tint = batch.colorAnimated ? glm::vec3(1.0f) : batch.tint * batch.staticAlpha;
            const auto glow = rt_lights::batchGlowColor(batch.blendMode, (batch.materialFlags & 0x01u) != 0,
                                                        batch.glowCardLike, batch.batchOpacity, texel, coverage, tint);
            // One that shows nothing - a texture all but transparent, its
            // coverage 0 - glows over none of its area. Counted, its area
            // halved the mean of the glow it shares a cell with: Penance's
            // hand (Holy_Precast_High_Hand) has a yellow card (0.146) and a
            // clear one, and the two at 0.07 fell under kMinGlowBrightness,
            // so the hand gave no glow light at all (T684).
            if (!glow || !(std::max(glow->r, std::max(glow->g, glow->b)) > 0.0f)) continue;
            const size_t end = std::min<size_t>(size_t(batch.indexStart) + batch.indexCount, model.indices.size());
            for (size_t i = batch.indexStart; i + 2 < end; i += 3) {
                const uint16_t a = model.indices[i], b = model.indices[i + 1], c = model.indices[i + 2];
                if (a >= model.vertices.size() || b >= model.vertices.size() || c >= model.vertices.size()) continue;
                // The bone of the triangle's first vertex, heaviest weight.
                const auto& va = model.vertices[a];
                int heaviest = -1;
                for (int k = 0; k < 4; ++k) {
                    if (va.boneWeights[k] > 0 && (heaviest < 0 || va.boneWeights[k] > va.boneWeights[heaviest])) heaviest = k;
                }
                const uint32_t bone = heaviest >= 0 ? va.boneIndices[heaviest] : ~0u;
                onTriangle(bi, batch, *glow, model.vertices[a].position, model.vertices[b].position,
                           model.vertices[c].position, bone);
            }
        }
    };
    // The pulsing bone that carries most glowing area: a lamp's or a torch's
    // card, whose light (given by the model's own light, a lamp's or a
    // fire's) follows its pulse (rt_glow_pulse.hpp).
    if (anyPulse) {
        std::unordered_map<uint32_t, float> areaByBone;
        forEachGlowTriangle([&](uint32_t, const auto&, const glm::vec3&, const glm::vec3& a, const glm::vec3& b,
                                const glm::vec3& c, uint32_t bone) {
            if (bone >= gpuModel.pulsingBones.size() || !gpuModel.pulsingBones[bone]) return;
            areaByBone[bone] += 0.5f * glm::length(glm::cross(b - a, c - a));
        });
        float best = 0.0f;
        for (const auto& [bone, area] : areaByBone) {
            if (area > best) {
                best = area;
                gpuModel.glowPulseBone = bone;
            }
        }
    }
    // A fire's flames that are cards and no particles (fireTint).
    gpuModel.flameCards = glm::vec3(0.0f);
    if (gpuModel.lights.empty() && (gpuModel.isBrazierOrFire || gpuModel.isTorch)) {
        forEachGlowTriangle([&](uint32_t, const auto& batch, const glm::vec3& color, const glm::vec3& a,
                                const glm::vec3& b, const glm::vec3& c, uint32_t) {
            if (batch.blendMode == 3 || batch.blendMode == 4)
                gpuModel.flameCards += color * (0.5f * glm::length(glm::cross(b - a, c - a)));
        });
    }
    // A lamp's glass and glowing cards (lampTint).
    gpuModel.lampGlass = glm::vec3(0.0f);
    gpuModel.lampTint.reset();
    if (gpuModel.isLamp) {
        forEachGlowTriangle([&](uint32_t, const auto&, const glm::vec3& color, const glm::vec3& a,
                                const glm::vec3& b, const glm::vec3& c, uint32_t) {
            gpuModel.lampGlass += color * (0.5f * glm::length(glm::cross(b - a, c - a)));
        });
    }
    // What gives a light already (an M2 light, fireLight, lampLight) - its
    // glow is that light, and a second would light it twice - and a trap the
    // renderer never draws. Nothing else is left out by what it is or what
    // it is called (a crop, a tree, grass, falling water, a beam): whatever
    // has a batch that glows lights, by how bright and how large that glow
    // is (rt_lights::batchGlowColor) - a jack-o'-lantern's candle, a
    // glowing mushroom, a crystal.
    if (!gpuModel.lights.empty() || gpuModel.isLamp || gpuModel.isBrazierOrFire || gpuModel.isTorch ||
        gpuModel.isInvisibleTrap) {
        return;
    }
    rt_lights::GlowBuilder builder;
    forEachGlowTriangle([&](uint32_t bi, const auto& batch, const glm::vec3& color, const glm::vec3& a,
                            const glm::vec3& b, const glm::vec3& c, uint32_t bone) {
        builder.addTriangle(a, b, c, color, bi, batch.colorAnimated, bone);
    });
    gpuModel.glowPatches = builder.finish();
}

glm::vec3 M2Renderer::fireTint(const M2ModelGPU& model) const {
    if (model.fireTint) return *model.fireTint;
    rt_lights::FlameColor flames;
    flames.added = model.flameCards;
    const auto at0 = [&](const pipeline::M2AnimationTrack& t) {
        return interpFloat(t, 0.0f, 0.0f, 0, model.globalSequenceDurations);
    };
    for (size_t i = 0; i < model.particleEmitters.size(); ++i) {
        const pipeline::M2ParticleEmitter& e = model.particleEmitters[i];
        const VkTexture* tex = i < model.particleTextures.size() ? model.particleTextures[i] : nullptr;
        flames.addEmitter(e, at0(e.emissionRate), at0(e.lifespan),
                          tex ? tex->averageColor() * tex->alphaCoverage() : glm::vec3(1.0f));
    }
    const glm::vec3 own = model.isTorch ? rt_lights::kTorchColor : rt_lights::kFireColor;
    model.fireTint = rt_lights::fireColor(model.isTorch, flames.color()) / own;
    return *model.fireTint;
}

glm::vec3 M2Renderer::lampTint(const M2ModelGPU& model) const {
    if (model.lampTint) return *model.lampTint;
    // Its glass and cards, and its flames' particles where it has any (a
    // candle's, a brazier lamp's), summed as a fire's are.
    rt_lights::FlameColor glass;
    glass.added = model.lampGlass;
    const auto at0 = [&](const pipeline::M2AnimationTrack& t) {
        return interpFloat(t, 0.0f, 0.0f, 0, model.globalSequenceDurations);
    };
    for (size_t i = 0; i < model.particleEmitters.size(); ++i) {
        const pipeline::M2ParticleEmitter& e = model.particleEmitters[i];
        const VkTexture* tex = i < model.particleTextures.size() ? model.particleTextures[i] : nullptr;
        glass.addEmitter(e, at0(e.emissionRate), at0(e.lifespan),
                         tex ? tex->averageColor() * tex->alphaCoverage() : glm::vec3(1.0f));
    }
    model.lampTint = rt_lights::lampColor(glass.color()) / rt_lights::kLampColor;
    return *model.lampTint;
}

void M2Renderer::computeFlameClouds(M2ModelGPU& gpuModel) {
    gpuModel.flameClouds.clear();
    if (gpuModel.particleEmitters.empty()) return;
    if (gpuModel.lights.size() > 0 || !(gpuModel.isLamp || gpuModel.isBrazierOrFire || gpuModel.isTorch)) return;
    gpuModel.flameClouds.reserve(gpuModel.particleEmitters.size());
    for (const pipeline::M2ParticleEmitter& em : gpuModel.particleEmitters) {
        const auto at0 = [&](const pipeline::M2AnimationTrack& t) {
            return interpFloat(t, 0.0f, 0.0f, 0, gpuModel.globalSequenceDurations);
        };
        rt_lights::EmitterStart start;
        start.speed = at0(em.emissionSpeed);
        start.verticalRange = at0(em.verticalRange);
        start.horizontalRange = at0(em.horizontalRange);
        start.gravity = at0(em.gravity);
        start.lifespan = at0(em.lifespan);
        start.areaLength = at0(em.emissionAreaLength);
        start.areaWidth = at0(em.emissionAreaWidth);
        start.zSource = at0(em.zSource);
        gpuModel.flameClouds.push_back(rt_lights::particleCloudOffset(em, start, em.drag));
    }
}

void M2Renderer::detectLamp(M2ModelGPU& gpuModel, const pipeline::M2Model& model) {
    if (model.vertices.empty() || model.indices.empty()) return;
    // A lamp with no light of its own gets one at its glowing glass
    // (rt_lights::lampLight) - not a broken one, nor one put out.
    if (gpuModel.lights.empty() && gpuModel.isLanternLike && !gpuModel.isBrazierOrFire && !gpuModel.isTorch) {
        std::string lower = gpuModel.name;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        // Not the classifier's bare "light", which also takes twilight and
        // moonlight; the fixtures by name.
        const bool fixture = lower.find("lamp") != std::string::npos ||
                             lower.find("lantern") != std::string::npos ||
                             lower.find("sconce") != std::string::npos ||
                             lower.find("candle") != std::string::npos ||
                             lower.find("chandelier") != std::string::npos ||
                             gpuModel.torchLantern;
        const bool dark = !fixture || lower.find("broken") != std::string::npos ||
                          (lower.size() >= 3 && lower.compare(lower.size() - 3, 3, "off") == 0) ||
                          lower.find("off.m2") != std::string::npos;
        if (!dark) {
            std::vector<uint8_t> glows(model.indices.size(), 0);
            bool any = false;
            for (const auto& batch : gpuModel.batches) {
                const bool glow = batch.glowCardLike || (batch.materialFlags & 0x01u) != 0 ||
                                  batch.blendMode == 3 || batch.blendMode == 4;
                if (!glow || batch.batchOpacity < 0.01f) continue;
                const size_t end = std::min<size_t>(size_t(batch.indexStart) + batch.indexCount, glows.size());
                for (size_t i = batch.indexStart; i < end; ++i) glows[i] = 1;
                any = true;
            }
            std::vector<glm::vec3> positions;
            positions.reserve(model.vertices.size());
            for (const auto& v : model.vertices) positions.push_back(v.position);
            const glm::vec3 bmin = gpuModel.hasVertexBox ? gpuModel.vertexBoxMin : gpuModel.boundMin;
            const glm::vec3 bmax = gpuModel.hasVertexBox ? gpuModel.vertexBoxMax : gpuModel.boundMax;
            gpuModel.lampLocal = rt_lights::lampGlowCentre(
                positions, model.indices, [&](size_t i) { return any && glows[i] != 0; }, bmin, bmax);
            // The bone that holds the glass, or with none glowing the one
            // that holds most of the lamp.
            gpuModel.lampBone = rt_lights::dominantBone(model.vertices, model.indices,
                                                        [&](size_t i) { return !any || glows[i] != 0; });
            gpuModel.isLamp = true;
            // How wide what is seen glowing is (rt_lights::sizeLampToSource):
            // its glowing batches' box; with none, its flames - a candle's,
            // whose light is its particles alone: each as wide as twice its
            // largest scale (a particle's half size), their mean, across
            // where they start (a chandelier's ring of candles is wide).
            {
                glm::vec3 lo(1e30f), hi(-1e30f);
                for (size_t i = 0; i < model.indices.size(); ++i) {
                    if (!any || glows[i] == 0 || model.indices[i] >= positions.size()) continue;
                    lo = glm::min(lo, positions[model.indices[i]]);
                    hi = glm::max(hi, positions[model.indices[i]]);
                }
                float size = hi.x >= lo.x ? std::max(hi.x - lo.x, std::max(hi.y - lo.y, hi.z - lo.z)) : 0.0f;
                if (!(size > 0.0f)) {
                    glm::vec3 elo(1e30f), ehi(-1e30f);
                    float widths = 0.0f;
                    int count = 0;
                    for (const auto& em : gpuModel.particleEmitters) {
                        if (em.blendingType < 2) continue;
                        float scale = 0.0f;
                        for (float v : em.particleScale.floatValues) scale = std::max(scale, v);
                        if (!(scale > 0.0f)) continue;
                        widths += 2.0f * scale;
                        ++count;
                        elo = glm::min(elo, em.position);
                        ehi = glm::max(ehi, em.position);
                    }
                    if (count > 0) {
                        const glm::vec3 span = ehi - elo;
                        size = widths / static_cast<float>(count) + std::max(span.x, std::max(span.y, span.z));
                    }
                }
                gpuModel.lampSourceSize = size;
            }
            // Its own faces but its glass stop its light, whichever way they
            // face (T664: the cap over Undercity's lanterns let it through
            // onto the wall and ceiling above). Where those faces close the
            // light's point in, the lamp would light nothing: then, as a
            // fire, only its faces turned toward the light stop it. What the
            // ray traced scene holds of it (registerRtModel): not blended,
            // not hidden, and a cutout's holes as open.
            std::vector<uint8_t> solid(model.indices.size(), 0);
            for (const auto& batch : gpuModel.batches) {
                if (batch.blendMode >= 2 || batch.batchOpacity < 0.01f || batch.starLayer) continue;
                if (batch.glowCardLike || (batch.materialFlags & 0x01u) != 0) continue;
                if (m2BatchNeedsAlphaTest(static_cast<uint8_t>(batch.blendMode), batch.hasAlpha)) continue;
                const size_t end = std::min<size_t>(size_t(batch.indexStart) + batch.indexCount, solid.size());
                for (size_t i = batch.indexStart; i < end; ++i) solid[i] = 1;
            }
            const float closed = rt_lights::enclosedShare(positions, model.indices,
                                                          [&](size_t i) { return solid[i] != 0; },
                                                          gpuModel.lampLocal);
            gpuModel.lampEnclosed = closed >= rt_lights::kLampEnclosedShare;
            if (gpuModel.lampEnclosed) {
                LOG_INFO("RT lamp enclosed by its own faces (", static_cast<int>(closed * 100.0f + 0.5f),
                         "% closed): ", gpuModel.name, " - its own fixture stops it only by the faces turned toward it");
            }
        }
    }
}

void M2Renderer::registerRtModel(M2ModelGPU& gpuModel, const pipeline::M2Model& model) {
    // Only while tracing; switched on, every loaded model is registered then
    // (onRtActive).
    if (!rtScene_ || !rtScene_->isActive() || model.vertices.empty() || model.indices.empty()) return;
    // What the renderer never draws, a spell's model and a light shaft cast
    // no shadow (the user's rule for the ray traced lighting: those are
    // effects, not things). Everything else drawn casts while tracing -
    // ground clutter, a bird, a rug - but what is see-through: a blended
    // batch, and an alpha key's cut-away texels (below).
    if (gpuModel.isInvisibleTrap || gpuModel.isSpellKit || gpuModel.isLightBeam) return;
    // An animated model - a door, a chest, a banner, a lantern on its chain -
    // as one mesh would cast its bind pose, not the pose on screen. It is
    // cut into pieces by bone instead, which syncRtScene places by this
    // frame's bones while the instance is near.
    const bool animated = gpuModel.hasAnimation && !gpuModel.disableAnimation && !gpuModel.isTransportDoodad;

    // What gives light from inside itself - a lamp, a lantern, a candelabra
    // (detectLamp), a glowing crystal or lava (glowPatches), a model carrying
    // its own M2 light - casts no shadow of its own light: the light sits in
    // its glass, its flame or its glow, and the model's frame, cap and bars
    // around it took most of its rays and threw them as hard wedges across
    // the room (a hanging lantern in the Goldshire inn lit its floor through
    // the gaps between its bars). So fixed lights pass a fixture by, and it
    // stands in the scene for the sun and for what units carry: left out, a
    // mailbox with a crystal in it cast no shadow from a torch beside it.
    gpuModel.rtFixture = gpuModel.isLamp || !gpuModel.glowPatches.empty() || !gpuModel.lights.empty();


    RtScene::MeshSource src;
    src.positions.reserve(model.vertices.size());
    src.normals.reserve(model.vertices.size());
    for (const auto& v : model.vertices) {
        src.positions.push_back(v.position);
        src.normals.push_back(v.normal);
    }
    src.uvs.assign(model.vertices.size(), glm::vec2(0.0f));
    for (size_t i = 0; i < model.vertices.size(); ++i) src.uvs[i] = model.vertices[i].texCoords[0];
    // Each traced triangle's batch, for the pieces' (RtPiece::batches).
    std::vector<uint16_t> triBatch;
    for (const auto& batch : gpuModel.batches) {
        const auto batchIndex = static_cast<uint16_t>(&batch - gpuModel.batches.data());
        // See-through: blended, or not shown at all.
        if (batch.blendMode >= 2 || batch.batchOpacity < 0.01f || batch.starLayer) {
            continue;
        }
        glm::vec3 albedo = batch.tint;
        float opacity = 1.0f;
        uint32_t mask = RtScene::kInvalid;
        uint32_t detail = RtScene::kInvalid;
        if (batch.texture) {
            albedo *= batch.texture->averageColor();
            // What a traced hit is textured by, at the batch's UVs; an
            // environment-mapped batch has none to read it at.
            const int coordSource = batch.coordSources & 3;  // 0 UV0, 1 UV1, 2 env
            if (batch.texture->rtDetail() && coordSource < 2) {
                detail = rtScene_->addDetail(*batch.texture->rtDetail());
                if (coordSource == 1) {
                    const size_t endUv = std::min<size_t>(size_t(batch.indexStart) + batch.indexCount,
                                                          model.indices.size());
                    for (size_t i = batch.indexStart; i < endUv; ++i) {
                        const uint16_t vi = model.indices[i];
                        if (vi < model.vertices.size()) src.uvs[vi] = model.vertices[vi].texCoords[1];
                    }
                }
            }
            // Cut out where the shadow map cuts it out: an alpha-key batch,
            // and on a model whose shadow is drawn in the foliage pass any
            // batch with alpha (renderShadow's foliage pass binds its
            // texture and tests it at half).
            const bool cutout =
                m2BatchNeedsAlphaTest(static_cast<uint8_t>(batch.blendMode), batch.hasAlpha) ||
                (gpuModel.shadowWindFoliage && batch.hasAlpha);
            if (cutout) {
                opacity = batch.texture->alphaCoverage();
                const int coordSource = batch.coordSources & 3;  // 0 UV0, 1 UV1, 2 env
                if (opacity < 1.0f && batch.texture->alphaMask() && coordSource < 2) {
                    mask = rtScene_->addAlphaMask(*batch.texture->alphaMask());
                    if (coordSource == 1) {
                        const size_t endUv = std::min<size_t>(size_t(batch.indexStart) + batch.indexCount,
                                                              model.indices.size());
                        for (size_t i = batch.indexStart; i < endUv; ++i) {
                            const uint16_t vi = model.indices[i];
                            if (vi < model.vertices.size()) src.uvs[vi] = model.vertices[vi].texCoords[1];
                        }
                    }
                }
            }
        }
        const float surface = packRtSurface(albedo, opacity);
        // Material flag 0x04: two-sided, no front to be behind.
        const uint8_t oneSided = (batch.materialFlags & 0x04u) ? 0 : 1;
        // A lamp's glowing glass - what its light (lampLight) comes out of:
        // the lamp's own light passes it (kRtFaceLampGlass). Cast by its
        // faces turned toward the light (rtFixtureFacesOnly), the glass round
        // the light's point stopped every ray of it with the lights shadowing
        // themselves (the default), and a lantern lit nothing round it - not
        // the wall beside a Stratholme street lamp nor Undercity's walls (T658).
        const uint32_t face = gpuModel.isLamp && glowBatch(batch) ? kRtFaceLampGlass : 0u;
        const size_t end = std::min<size_t>(size_t(batch.indexStart) + batch.indexCount,
                                            model.indices.size());
        for (size_t i = batch.indexStart; i + 2 < end; i += 3) {
            src.indices.push_back(model.indices[i]);
            src.indices.push_back(model.indices[i + 1]);
            src.indices.push_back(model.indices[i + 2]);
            src.surfaces.push_back(surface);
            triBatch.push_back(batchIndex);
            src.oneSided.push_back(oneSided);
            src.masks.push_back(mask);
            src.details.push_back(detail);
            src.roomLight.push_back(face);
        }
    }
    if (gpuModel.rtFixture) src.flags |= RtScene::kMeshFixture;
    if (!animated) {
        gpuModel.rtMesh = rtScene_->addMesh(std::move(src));
        // Instances of it made before its mesh (a model loaded while the
        // tracing was off, then switched on, is done by onRtActive): placed
        // by the next sync.
        for (const auto& [mid, gm] : models) {
            if (&gm == &gpuModel) { rtModelsToResettle_.insert(mid); break; }
        }
        return;
    }
    // The bones are the loaded model's: a parse given over has none left, and
    // onRtActive's read-back carries none.
    if (src.indices.empty() || gpuModel.bones.empty()) return;
    std::vector<std::array<uint8_t, 4>> boneIdx(model.vertices.size()), boneWgt(model.vertices.size());
    for (size_t i = 0; i < model.vertices.size(); ++i) {
        for (int k = 0; k < 4; ++k) {
            boneIdx[i][k] = model.vertices[i].boneIndices[k];
            boneWgt[i][k] = model.vertices[i].boneWeights[k];
        }
    }
    // Skinned - a vertex the casting triangles use hangs on more than one
    // bone: a banner, a flag, cloth - and small enough to skin every frame:
    // traced as drawn, per vertex (syncRtSkinned), not cut into rigid pieces.
    {
        constexpr size_t kMaxSkinnedTriangles = 4000;
        bool blended = false;
        for (uint32_t v : src.indices) {
            int bones = 0;
            for (int k = 0; k < 4; ++k) bones += boneWgt[v][k] != 0 ? 1 : 0;
            if (bones > 1) { blended = true; break; }
        }
        if (blended && src.indices.size() / 3 <= kMaxSkinnedTriangles) {
            auto skin = std::make_shared<M2ModelGPU::RtSkin>();
            skin->bind = std::move(src);
            skin->boneIdx = std::move(boneIdx);
            skin->boneWgt = std::move(boneWgt);
            gpuModel.rtSkin = std::move(skin);
            return;
        }
    }
    std::vector<int16_t> parents(gpuModel.bones.size());
    for (size_t b = 0; b < gpuModel.bones.size(); ++b) parents[b] = gpuModel.bones[b].parentBone;
    constexpr uint32_t kMinPieceTriangles = 16;
    const auto parts = rt_parts::splitByBone(boneIdx, boneWgt, src.indices, parents, kMinPieceTriangles);
    // The parts on bones that never move are the model as it stands in every
    // pose: one mesh, placed with the instance like any unanimated model's
    // and traced at every distance (syncOne). Only the parts that move are
    // pieces, placed by their bones near the camera. Cut all into pieces, a
    // Teldrassil tree - animated for its wisp's turning bone - cast its
    // trunk and its 260-yard canopy only within 60 yards of the camera, and
    // the traced sun came through where the canopy stands (T447).
    std::vector<bool> moves(gpuModel.bones.size(), false);
    for (size_t b = 0; b < gpuModel.bones.size(); ++b) {
        const auto& bone = gpuModel.bones[b];
        moves[b] = bone.translation.hasData() || bone.rotation.hasData() || bone.scale.hasData() ||
                   (bone.flags & kM2BoneAnyBillboard) != 0;
    }
    const std::vector<bool> steady = rt_parts::steadyBones(parents, moves);
    // The still mesh numbers its vertices once across all its parts, so it
    // keeps a numbering of its own; each moving piece starts afresh.
    std::vector<uint32_t> movingRemap(src.positions.size(), RtScene::kInvalid);
    std::vector<uint32_t> stillRemap(src.positions.size(), RtScene::kInvalid);
    RtScene::MeshSource still;
    still.flags = src.flags;
    for (const auto& part : parts) {
        const bool partSteady = part.bone < steady.size() && steady[part.bone];
        RtScene::MeshSource movingPiece;
        movingPiece.flags = src.flags;
        RtScene::MeshSource& piece = partSteady ? still : movingPiece;
        std::vector<uint32_t>& remap = partSteady ? stillRemap : movingRemap;
        for (uint32_t t : part.triangles) {
            for (int c = 0; c < 3; ++c) {
                const uint32_t v = src.indices[t * 3 + c];
                if (remap[v] == RtScene::kInvalid) {
                    remap[v] = static_cast<uint32_t>(piece.positions.size());
                    piece.positions.push_back(src.positions[v]);
                    piece.normals.push_back(src.normals[v]);
                    piece.uvs.push_back(src.uvs[v]);
                }
                piece.indices.push_back(remap[v]);
            }
            piece.surfaces.push_back(src.surfaces[t]);
            piece.oneSided.push_back(src.oneSided[t]);
            piece.masks.push_back(src.masks[t]);
            piece.details.push_back(src.details[t]);
            // A lamp's glass, on a lantern that sways on its chain too (T664).
            if (!src.roomLight.empty()) piece.roomLight.push_back(src.roomLight[t]);
        }
        if (partSteady) continue;
        for (uint32_t t : part.triangles) {
            for (int c = 0; c < 3; ++c) remap[src.indices[t * 3 + c]] = RtScene::kInvalid;
        }
        std::vector<uint16_t> batches;
        for (uint32_t t : part.triangles) {
            if (t < triBatch.size() && std::find(batches.begin(), batches.end(), triBatch[t]) == batches.end())
                batches.push_back(triBatch[t]);
        }
        const uint32_t mesh = rtScene_->addMesh(std::move(piece));
        if (mesh != RtScene::kInvalid) gpuModel.rtPieces.push_back({part.bone, mesh, std::move(batches)});
    }
    if (!still.indices.empty()) {
        gpuModel.rtMesh = rtScene_->addMesh(std::move(still));
        for (const auto& [mid, gm] : models) {
            if (&gm == &gpuModel) { rtModelsToResettle_.insert(mid); break; }
        }
    }
}

void M2Renderer::onRtActive(bool on) {
    if (!rtScene_ || !vkCtx_) return;
    if (!on) {
        releaseRtSkinned();
        for (auto& [id, gm] : models) releaseRtModel(gm);
        for (RtTracking* tr : {&rtStatic_, &rtDynamic_}) {
            const uint32_t bit = tr == &rtDynamic_ ? RtScene::kDynamicBit : 0u;
            for (uint32_t slot : tr->owned) rtScene_->removeInstance(slot | bit);
            *tr = RtTracking{};
        }
        rtDynamicOwnerIds_.clear();
        rtUnsettledIds_.clear();
        rtModelsToResettle_.clear();
        for (auto& inst : instances) {
            inst.rtInstance = RtScene::kInvalid;
            inst.rtPieceInstances.clear();
            inst.rtUnsettled = false;
        }
        return;
    }
    // The models' vertices and indices are on the GPU only: read back in
    // batches of up to 64 MB, through one host buffer each, and registered
    // from that, as at load. Their own uploads first, which may be in flight.
    vkCtx_->waitAllUploads();
    std::vector<M2ModelGPU*> todo;
    for (auto& [id, gm] : models) {
        if (!gm.vertexBuffer || !gm.indexBuffer || gm.vertexCount == 0 || gm.indexCount == 0) continue;
        if (gm.rtMesh != RtScene::kInvalid || !gm.rtPieces.empty() || gm.rtSkin) continue;
        todo.push_back(&gm);
    }
    constexpr VkDeviceSize kVertexBytes = 18 * sizeof(float);  // loadModel's interleaved vertex
    constexpr VkDeviceSize kBatchBytes = 64ull << 20;
    VmaAllocator alloc = vkCtx_->getAllocator();
    size_t next = 0;
    while (next < todo.size()) {
        struct Region {
            M2ModelGPU* gm;
            VkDeviceSize vertexAt, indexAt;
        };
        std::vector<Region> regions;
        VkDeviceSize total = 0;
        while (next < todo.size()) {
            M2ModelGPU* gm = todo[next];
            const VkDeviceSize vb = gm->vertexCount * kVertexBytes;
            const VkDeviceSize ib = (VkDeviceSize(gm->indexCount) * sizeof(uint16_t) + 3) & ~VkDeviceSize(3);
            if (!regions.empty() && total + vb + ib > kBatchBytes) break;
            regions.push_back({gm, total, total + vb});
            total += vb + ib;
            ++next;
        }
        AllocatedBuffer host = createBuffer(alloc, total, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VMA_MEMORY_USAGE_GPU_TO_CPU);
        if (!host.buffer) break;
        VkCommandBuffer cmd = vkCtx_->beginSingleTimeCommands();
        for (const Region& r : regions) {
            const VkBufferCopy v{0, r.vertexAt, r.gm->vertexCount * kVertexBytes};
            vkCmdCopyBuffer(cmd, r.gm->vertexBuffer, host.buffer, 1, &v);
            const VkBufferCopy i{0, r.indexAt, VkDeviceSize(r.gm->indexCount) * sizeof(uint16_t)};
            vkCmdCopyBuffer(cmd, r.gm->indexBuffer, host.buffer, 1, &i);
        }
        vkCtx_->endSingleTimeCommands(cmd);
        void* mapped = nullptr;
        if (vmaMapMemory(alloc, host.allocation, &mapped) == VK_SUCCESS) {
            vmaInvalidateAllocation(alloc, host.allocation, 0, VK_WHOLE_SIZE);
            const auto* bytes = static_cast<const uint8_t*>(mapped);
            for (const Region& r : regions) {
                pipeline::M2Model model;
                model.vertices.resize(r.gm->vertexCount);
                const auto* f = reinterpret_cast<const float*>(bytes + r.vertexAt);
                for (uint32_t k = 0; k < r.gm->vertexCount; ++k, f += 18) {
                    pipeline::M2Vertex& v = model.vertices[k];
                    v.position = glm::vec3(f[0], f[1], f[2]);
                    v.normal = glm::vec3(f[3], f[4], f[5]);
                    v.texCoords[0] = glm::vec2(f[6], f[7]);
                    v.texCoords[1] = glm::vec2(f[8], f[9]);
                    for (int b = 0; b < 4; ++b) {
                        v.boneWeights[b] = static_cast<uint8_t>(std::lround(std::clamp(f[10 + b], 0.0f, 1.0f) * 255.0f));
                        v.boneIndices[b] = static_cast<uint8_t>(std::lround(std::max(f[14 + b], 0.0f)));
                    }
                }
                model.indices.resize(r.gm->indexCount);
                std::memcpy(model.indices.data(), bytes + r.indexAt, model.indices.size() * sizeof(uint16_t));
                registerRtModel(*r.gm, model);
            }
            vmaUnmapMemory(alloc, host.allocation);
        }
        destroyBuffer(alloc, host);
    }
    // Every instance placed afresh (syncRtScene), the lit ones listed.
    rtModelsToResettle_.clear();
    rtLitInstances_.clear();
    for (auto& inst : instances) {
        inst.rtLit = false;
        markRtUnsettled(inst);
        if (inst.cachedModel) noteRtLit(inst, *inst.cachedModel);
    }
}

bool M2Renderer::rtModelLit(const M2ModelGPU& model) {
    return !model.lights.empty() || model.isBrazierOrFire || model.isTorch || model.isLamp ||
           !model.glowPatches.empty();
}

void M2Renderer::noteRtLit(M2Instance& inst, const M2ModelGPU& model) {
    if (inst.rtLit || inst.givesNoLight || !rtModelLit(model)) return;
    inst.rtLit = true;
    rtLitInstances_.push_back(inst.id);
}

void M2Renderer::forgetRtLit(M2Instance& inst) {
    if (!inst.rtLit) return;
    inst.rtLit = false;
    auto it = std::find(rtLitInstances_.begin(), rtLitInstances_.end(), inst.id);
    if (it != rtLitInstances_.end()) {
        *it = rtLitInstances_.back();
        rtLitInstances_.pop_back();
    }
}

void M2Renderer::releaseRtModel(M2ModelGPU& gpuModel) {
    gpuModel.rtSkin.reset();
    if (!rtScene_ || (gpuModel.rtMesh == RtScene::kInvalid && gpuModel.rtPieces.empty())) return;
    // Instances of it are normally gone already; any left are dropped here,
    // and the M2Instance that still names one re-registers on the next sync
    // if its model comes back.
    std::vector<uint32_t> meshes;
    if (gpuModel.rtMesh != RtScene::kInvalid) meshes.push_back(gpuModel.rtMesh);
    for (const auto& piece : gpuModel.rtPieces) meshes.push_back(piece.mesh);
    for (RtTracking* tr : {&rtStatic_, &rtDynamic_}) {
        const uint32_t bit = tr == &rtDynamic_ ? RtScene::kDynamicBit : 0u;
        for (size_t i = 0; i < tr->owned.size();) {
            const uint32_t slot = tr->owned[i];
            if (std::find(meshes.begin(), meshes.end(), tr->meshOf[slot]) != meshes.end()) {
                rtScene_->removeInstance(slot | bit);
                tr->seen[slot] = 0;
                tr->owned[i] = tr->owned.back();
                tr->ownedPos[tr->owned[i]] = static_cast<uint32_t>(i);
                tr->owned.pop_back();
            } else {
                ++i;
            }
        }
    }
    for (uint32_t mesh : meshes) rtScene_->removeMesh(mesh);
    gpuModel.rtMesh = RtScene::kInvalid;
    gpuModel.rtPieces.clear();
}

M2Renderer::RtTracking& M2Renderer::rtTrackingOf(uint32_t rtId) {
    return RtScene::isDynamic(rtId) ? rtDynamic_ : rtStatic_;
}

// A slot of the RtScene this renderer placed, out of the scene and out of the
// tracking now, not at the end of a pass: the event-driven sync has no pass
// over every instance to find what is gone.
void M2Renderer::dropRtSlot(uint32_t rtId) {
    if (rtId == RtScene::kInvalid || !rtScene_) return;
    RtTracking& tr = rtTrackingOf(rtId);
    const uint32_t slot = rtId & ~RtScene::kDynamicBit;
    if (slot >= tr.seen.size() || tr.seen[slot] == 0) return;  // not ours, or gone already
    rtScene_->removeInstance(rtId);
    tr.seen[slot] = 0;
    const uint32_t pos = tr.ownedPos[slot];
    if (pos < tr.owned.size() && tr.owned[pos] == slot) {
        const uint32_t moved = tr.owned.back();
        tr.owned[pos] = moved;
        tr.ownedPos[moved] = pos;
        tr.owned.pop_back();
    }
}

void M2Renderer::trackRtSlot(uint32_t rtId, uint32_t mesh, uint32_t owner) {
    RtTracking& tr = rtTrackingOf(rtId);
    const uint32_t s = rtId & ~RtScene::kDynamicBit;
    if (s >= tr.seen.size()) {
        tr.seen.resize(s + 1, 0);
        tr.meshOf.resize(s + 1, RtScene::kInvalid);
        tr.ownerOf.resize(s + 1, 0);
        tr.ownedPos.resize(s + 1, ~0u);
    }
    if (tr.seen[s] == 0) {
        tr.ownedPos[s] = static_cast<uint32_t>(tr.owned.size());
        tr.owned.push_back(s);
    }
    tr.seen[s] = 1;
    tr.meshOf[s] = mesh;
    tr.ownerOf[s] = owner;
}

bool M2Renderer::ownsRtSlot(uint32_t rtId, uint32_t mesh, uint32_t owner) const {
    const RtTracking& tr = RtScene::isDynamic(rtId) ? rtDynamic_ : rtStatic_;
    const uint32_t s = rtId & ~RtScene::kDynamicBit;
    return s < tr.seen.size() && tr.seen[s] != 0 && tr.meshOf[s] == mesh && tr.ownerOf[s] == owner;
}

uint32_t M2Renderer::rtTrackedMeshOf(uint32_t rtId) const {
    const RtTracking& tr = RtScene::isDynamic(rtId) ? rtDynamic_ : rtStatic_;
    const uint32_t s = rtId & ~RtScene::kDynamicBit;
    return s < tr.meshOf.size() ? tr.meshOf[s] : RtScene::kInvalid;
}

// An instance going: its slots out of the scene at once.
void M2Renderer::releaseRtOf(M2Instance& inst) {
    if (inst.rtInstance != RtScene::kInvalid &&
        ownsRtSlot(inst.rtInstance, rtTrackedMeshOf(inst.rtInstance), inst.id)) {
        dropRtSlot(inst.rtInstance);
    }
    inst.rtInstance = RtScene::kInvalid;
    for (uint32_t id : inst.rtPieceInstances) {
        if (id != RtScene::kInvalid && ownsRtSlot(id, rtTrackedMeshOf(id), inst.id)) dropRtSlot(id);
    }
    inst.rtPieceInstances.clear();
}

void M2Renderer::setSkipGroundDetail(bool skip) {
    if (skip == skipGroundDetail_) return;
    skipGroundDetail_ = skip;
    // The clutter stands settled in the traced scene: looked at again, so it
    // leaves it (syncRtScene) or comes back.
    if (!rtScene_ || !rtScene_->isActive()) return;
    for (auto& inst : instances) {
        if (inst.cachedIsGroundDetail) markRtUnsettled(inst);
    }
}

bool M2Renderer::rtClutterHidden(const M2ModelGPU& model) const {
    return skipGroundDetail_ && model.isGroundDetail;
}

void M2Renderer::markRtUnsettled(M2Instance& inst) {
    if (inst.rtUnsettled) return;
    inst.rtUnsettled = true;
    rtUnsettledIds_.push_back(inst.id);
}

void M2Renderer::syncRtScene() {
    if (!rtScene_ || !rtScene_->isActive()) return;
    // Event-driven. A walk over every instance - 120 000 in a city, a quarter
    // a frame - took 5 to 8 ms in a Mulgore forest at the user's clutter, only
    // to find nearly all of them as they were. An instance is looked at here
    // while it is unsettled (rtUnsettledIds_): created, fading in, moved, its
    // model's traced mesh come, the tracing switched on. Once it stands in the
    // scene as it should, it drops off the list and costs nothing until one
    // of those puts it back (markRtUnsettled). What moves every frame is kept
    // in the dynamic level (rtDynamicOwnerIds_), animated models near the
    // camera in pieces, and an instance that goes takes its slots out at once
    // (releaseRtOf, from removeInstance(s)).
    if (!rtModelsToResettle_.empty()) {
        // A model's traced mesh came (registerRtModel) after instances of it
        // were made: those instances, once.
        for (auto& inst : instances) {
            if (rtModelsToResettle_.count(inst.modelId)) markRtUnsettled(inst);
        }
        rtModelsToResettle_.clear();
    }
    rtAnimatedPieces_ = 0;
    const bool cachedModelsValid = !spatialIndexDirty_;
    auto modelOf = [&](const M2Instance& inst) -> const M2ModelGPU* {
        if (cachedModelsValid) return inst.cachedModel;
        auto it = models.find(inst.modelId);
        return it != models.end() ? &it->second : nullptr;
    };
    auto add = [&](M2Instance& inst, uint32_t mesh, bool dynamic) {
        const glm::mat4 drawn = inst.drawMatrix();
        inst.rtInstance = dynamic ? rtScene_->addDynamicInstance(mesh, drawn) : rtScene_->addInstance(mesh, drawn);
        if (inst.rtInstance == RtScene::kInvalid) return;
        inst.rtMatrix = drawn;
        trackRtSlot(inst.rtInstance, mesh, inst.id);
        if (dynamic) rtDynamicOwnerIds_.push_back(inst.id);
    };
    // One instance brought to where it should stand; whether it is settled -
    // nothing left to wait for (a fade, a slot the scene was out of) - after.
    auto syncOne = [&](M2Instance& inst) -> bool {
        const M2ModelGPU* model = modelOf(inst);
        // A fixture that moves is carried, and its light's rays would meet it.
        if (model && model->rtFixture) {
            if (inst.rtSeen && inst.rtSeenAt != inst.position) inst.rtMoved = true;
            inst.rtSeen = true;
            inst.rtSeenAt = inst.position;
        }
        const uint32_t mesh = model ? model->rtMesh : RtScene::kInvalid;
        // Unseen by its own colour alpha: out, and looked at again each frame
        // until it shows (rtUnseenWhole).
        const bool unseen = mesh != RtScene::kInvalid && model->hasAnimation && rtUnseenWhole(*model, inst);
        // Clutter not drawn casts nothing either (setSkipGroundDetail).
        const bool wanted = mesh != RtScene::kInvalid && inst.fade >= 1.0f && !inst.rtMoved && !unseen &&
                            !rtClutterHidden(*model);
        const bool valid = inst.rtInstance != RtScene::kInvalid && ownsRtSlot(inst.rtInstance, mesh, inst.id);
        if (!wanted) {
            if (valid) dropRtSlot(inst.rtInstance);
            inst.rtInstance = RtScene::kInvalid;
            if (unseen) return false;
            // Fading in: looked at again next frame. No mesh, or a moved
            // fixture: nothing to wait for.
            return !(mesh != RtScene::kInvalid && inst.fade < 1.0f && !inst.rtMoved);
        }
        if (!valid) {
            add(inst, mesh, false);
            return inst.rtInstance != RtScene::kInvalid;
        }
        if (inst.rtMatrix != inst.drawMatrix()) {
            if (RtScene::isDynamic(inst.rtInstance)) {
                rtScene_->setInstanceTransform(inst.rtInstance, inst.drawMatrix());
                inst.rtMatrix = inst.drawMatrix();
            } else {
                // It moves: a transport, or a doodad riding one. Moved in the
                // static set it would rebuild the whole city's top level
                // every frame; it goes to the dynamic one.
                dropRtSlot(inst.rtInstance);
                add(inst, mesh, true);
            }
        }
        return true;
    };
    {
        WOWEE_PROFILE_SCOPE("rt: unsettled", Cpu);
        for (size_t k = 0; k < rtUnsettledIds_.size();) {
            auto it = instanceIndexById.find(rtUnsettledIds_[k]);
            bool drop = it == instanceIndexById.end() || it->second >= instances.size();
            if (!drop) {
                M2Instance& inst = instances[it->second];
                if (syncOne(inst)) {
                    inst.rtUnsettled = false;
                    drop = true;
                }
            }
            if (drop) {
                rtUnsettledIds_[k] = rtUnsettledIds_.back();
                rtUnsettledIds_.pop_back();
            } else {
                ++k;
            }
        }
    }
    // Every frame, what has been seen to move.
    for (size_t k = 0; k < rtDynamicOwnerIds_.size();) {
        auto it = instanceIndexById.find(rtDynamicOwnerIds_[k]);
        if (it == instanceIndexById.end() || it->second >= instances.size() ||
            instances[it->second].rtInstance == RtScene::kInvalid ||
            !RtScene::isDynamic(instances[it->second].rtInstance)) {
            rtDynamicOwnerIds_[k] = rtDynamicOwnerIds_.back();
            rtDynamicOwnerIds_.pop_back();
            continue;
        }
        syncOne(instances[it->second]);
        ++k;
    }

    // The animated models near the camera, piece by piece as their bones
    // hold them this frame. Nearer than this they cast; the bones of those
    // farther are not kept up to date anyway unless they are in view.
    WOWEE_PROFILE_SCOPE("rt: animated doodads", Cpu);
    constexpr float kAnimatedCastRadius = 60.0f;
    constexpr float kFadingCastRadius = 250.0f;
    constexpr uint32_t kMaxAnimatedPieces = 3000;
    // A fixture farther out - a brazier, a lamp post: a model carrying its own
    // light - still stands in the scene, its pieces where its pose last put
    // them (its bind pose if it never had one), placed once and left. Its
    // light reaches as far as the traced lights go, and its own faces stop
    // that light from every distance alike: dropped at 60 yards, the Durotar
    // brazier's light went out past its bowl onto the floor round its post
    // from farther, and under the bowl's shadow nearer (U24).
    constexpr uint32_t kMaxFarFixturePieces = 3000;
    uint32_t farFixturePieces = 0;
    // What each animated instance is this frame - unseen or not, whether its
    // pieces fade, and for one near enough to cast its pieces' matrices and
    // which of them are unseen - worked out first on the frame workers: they
    // read the instance, its model and its bones only. Then, in the same
    // order as before, the scene is told, here - of those it has anything
    // to tell about: of Dalaran's 24 000 animated instances, the few near
    // the camera, the fixtures and those with pieces still out. One after
    // the other here, every one of them, it was 1.5 ms a frame (T697).
    struct AnimatedLook {
        bool unseen = false;
        bool fades = false;
        bool inReach = false;
        std::vector<glm::mat4> pieces;
        std::vector<uint8_t> pieceUnseen;
    };
    // Per instance: whether the pass below does anything with it.
    static std::vector<uint8_t> lookActs;
    static std::vector<AnimatedLook> looks;  // main thread only; kept for its lists
    if (looks.size() < animatedInstanceIndices_.size()) looks.resize(animatedInstanceIndices_.size());
    lookActs.assign(animatedInstanceIndices_.size(), 0);
    {
        auto& pool = core::ThreadPool::frameWorkers();
        constexpr size_t kLookBlock = 64;
        const size_t count = animatedInstanceIndices_.size();
        pool.parallelFor((count + kLookBlock - 1) / kLookBlock, pool.threadCount(), [&](size_t block) {
            for (size_t k = block * kLookBlock; k < std::min(count, (block + 1) * kLookBlock); ++k) {
                AnimatedLook& look = looks[k];
                look.unseen = look.fades = look.inReach = false;
                const size_t idx = animatedInstanceIndices_[k];
                if (idx >= instances.size()) continue;
                const M2Instance& inst = instances[idx];
                const M2ModelGPU* model = modelOf(inst);
                // Pieces still out are let go of below.
                lookActs[k] = !inst.rtPieceInstances.empty();
                if (!model) continue;
                look.unseen = (!model->rtPieces.empty() || model->rtMesh != RtScene::kInvalid) &&
                              rtUnseenWhole(*model, inst);
                look.fades = rtFades(*model);
                const bool placeable = !model->rtPieces.empty() && inst.fade >= 1.0f && !inst.rtMoved &&
                                       !look.unseen && !rtClutterHidden(*model);
                const float castRadius = look.fades ? kFadingCastRadius : kAnimatedCastRadius;
                const glm::vec3 d = inst.position - cachedCamPos_;
                look.inReach = placeable && !inst.boneMatrices.empty() && glm::dot(d, d) < castRadius * castRadius;
                // An unseen one with its still mesh in is unsettled below; a
                // fixture is placed at any distance; one in reach, piece by piece.
                if ((look.unseen && inst.rtInstance != RtScene::kInvalid) || (placeable && model->rtFixture) ||
                    look.inReach) {
                    lookActs[k] = 1;
                }
                if (!look.inReach) continue;
                look.pieces.resize(model->rtPieces.size());
                look.pieceUnseen.assign(model->rtPieces.size(), 0);
                for (size_t i = 0; i < model->rtPieces.size(); ++i) {
                    const auto& piece = model->rtPieces[i];
                    if (look.fades && !piece.batches.empty() &&
                        std::all_of(piece.batches.begin(), piece.batches.end(),
                                    [&](uint16_t b) { return rtBatchUnseen(*model, inst, b); })) {
                        look.pieceUnseen[i] = 1;
                        continue;
                    }
                    look.pieces[i] = rtSteadyCarried(*model, inst, piece.bone);
                }
            }
        });
    }
    for (size_t k = 0; k < animatedInstanceIndices_.size(); ++k) {
        if (!lookActs[k]) continue;
        const size_t idx = animatedInstanceIndices_[k];
        if (idx >= instances.size()) continue;
        M2Instance& inst = instances[idx];
        const M2ModelGPU* model = modelOf(inst);
        const AnimatedLook& look = looks[k];
        // Unseen by its own colour alpha (rtUnseenWhole): no pieces, and its
        // still mesh out by syncOne.
        const bool unseen = model && look.unseen;
        if (unseen && inst.rtInstance != RtScene::kInvalid) markRtUnsettled(inst);
        const bool placeable = model && !model->rtPieces.empty() && inst.fade >= 1.0f && !inst.rtMoved &&
                               !unseen && !rtClutterHidden(*model);
        // A model whose pieces fade - a destroyed building's collapse - is
        // traced as it falls from farther: its own shadow is the event, and
        // a siege engine watches it from catapult range (T672).
        const bool wanted = placeable && look.inReach &&
                            rtAnimatedPieces_ + model->rtPieces.size() <= kMaxAnimatedPieces;
        if (!wanted && placeable && model->rtFixture &&
            farFixturePieces + model->rtPieces.size() <= kMaxFarFixturePieces) {
            inst.rtPieceInstances.resize(model->rtPieces.size(), RtScene::kInvalid);
            for (size_t i = 0; i < model->rtPieces.size(); ++i) {
                const auto& piece = model->rtPieces[i];
                uint32_t& id = inst.rtPieceInstances[i];
                if (id != RtScene::kInvalid && ownsRtSlot(id, piece.mesh, inst.id)) continue;
                id = rtScene_->addDynamicInstance(piece.mesh, rtSteadyCarried(*model, inst, piece.bone));
                if (id != RtScene::kInvalid) trackRtSlot(id, piece.mesh, inst.id);
            }
            farFixturePieces += static_cast<uint32_t>(model->rtPieces.size());
            continue;
        }
        if (!wanted) {
            for (uint32_t id : inst.rtPieceInstances) {
                if (id != RtScene::kInvalid && ownsRtSlot(id, rtTrackedMeshOf(id), inst.id)) dropRtSlot(id);
            }
            inst.rtPieceInstances.clear();
            continue;
        }
        inst.rtPieceInstances.resize(model->rtPieces.size(), RtScene::kInvalid);
        for (size_t i = 0; i < model->rtPieces.size(); ++i) {
            const auto& piece = model->rtPieces[i];
            uint32_t& id = inst.rtPieceInstances[i];
            // A piece whose every batch is at alpha zero this frame is not
            // drawn, and casts nothing (T672: the collapse's pieces fading
            // as they fall).
            if (look.pieceUnseen[i]) {
                if (id != RtScene::kInvalid && ownsRtSlot(id, piece.mesh, inst.id)) dropRtSlot(id);
                id = RtScene::kInvalid;
                continue;
            }
            const glm::mat4& m = look.pieces[i];
            if (id != RtScene::kInvalid && ownsRtSlot(id, piece.mesh, inst.id)) {
                rtScene_->setInstanceTransform(id, m);
            } else {
                id = rtScene_->addDynamicInstance(piece.mesh, m);
                if (id == RtScene::kInvalid) continue;
                trackRtSlot(id, piece.mesh, inst.id);
            }
        }
        rtAnimatedPieces_ += static_cast<uint32_t>(model->rtPieces.size());
    }

    syncRtSkinned();
}

// The skinned models near the camera (M2ModelGPU::rtSkin): each traced in
// this frame's pose, every vertex by its bones as m2.vert draws it, in a mesh
// made for this frame and built before this frame's trace (RtScene::addMesh,
// urgent). The last frame's mesh and instance go as this frame's come, so no
// pose but this frame's is ever in the scene: cut into rigid pieces, a
// banner's pieces stood out of the waving cloth and shadowed it from the deck
// lanterns in hard bands that came and went (the Thundercaller at Tirisfal).
void M2Renderer::syncRtSkinned() {
    ++rtSkinFrame_;
    constexpr float kSkinCastRadius = 60.0f;  // as the rigid pieces'
    constexpr size_t kSkinTrianglesPerFrame = 40000;
    size_t triangles = 0;
    const bool cachedModelsValid = !spatialIndexDirty_;
    const auto modelOf = [&](const M2Instance& inst) -> const M2ModelGPU* {
        if (cachedModelsValid) return inst.cachedModel;
        auto it = models.find(inst.modelId);
        return it != models.end() ? &it->second : nullptr;
    };
    // The ones near enough, in order; each posed into a mesh of its own on
    // the frame workers (it reads the instance, its model and its bones),
    // then added here in that order, within the frame's triangles as before.
    struct Skinning {
        size_t index = 0;
        RtScene::MeshSource src;
    };
    static std::vector<Skinning> skinning;  // main thread only
    size_t skinCount = 0;
    for (size_t idx : animatedInstanceIndices_) {
        if (idx >= instances.size()) continue;
        const M2Instance& inst = instances[idx];
        const M2ModelGPU* model = modelOf(inst);
        if (!model || !model->rtSkin) continue;
        const glm::vec3 d = inst.position - cachedCamPos_;
        if (inst.fade < 1.0f || inst.rtMoved || inst.boneMatrices.empty() ||
            glm::dot(d, d) >= kSkinCastRadius * kSkinCastRadius || rtUnseenWhole(*model, inst)) {
            continue;  // let go below
        }
        if (skinCount == skinning.size()) skinning.emplace_back();
        skinning[skinCount++].index = idx;
    }
    auto& pool = core::ThreadPool::frameWorkers();
    pool.parallelFor(skinCount, pool.threadCount(), [&](size_t k) {
        const M2Instance& inst = instances[skinning[k].index];
        const auto& skin = *modelOf(inst)->rtSkin;
        RtScene::MeshSource& src = skinning[k].src;
        src = skin.bind;
        const size_t boneCount = inst.boneMatrices.size();
        for (size_t v = 0; v < src.positions.size() && v < skin.boneIdx.size(); ++v) {
            glm::mat4 m(0.0f);
            float total = 0.0f;
            for (int j = 0; j < 4; ++j) {
                const float w = static_cast<float>(skin.boneWgt[v][j]) / 255.0f;
                if (w <= 0.0f) continue;
                const size_t b = std::min<size_t>(skin.boneIdx[v][j], boneCount - 1);
                m += inst.boneMatrices[b] * w;
                total += w;
            }
            if (total <= 0.0f) continue;
            src.positions[v] = glm::vec3(m * glm::vec4(src.positions[v], 1.0f));
            if (v < src.normals.size()) {
                const glm::vec3 n = glm::mat3(m) * src.normals[v];
                const float len = glm::length(n);
                if (len > 1e-6f) src.normals[v] = n / len;
            }
        }
    });
    for (size_t k = 0; k < skinCount; ++k) {
        M2Instance& inst = instances[skinning[k].index];
        const size_t tris = modelOf(inst)->rtSkin->bind.indices.size() / 3;
        if (triangles + tris > kSkinTrianglesPerFrame) continue;  // let go below
        const uint32_t mesh = rtScene_->addMesh(std::move(skinning[k].src), /*urgent=*/true);
        if (mesh == RtScene::kInvalid) continue;
        const uint32_t instance = rtScene_->addDynamicInstance(mesh, inst.drawMatrix());
        if (instance == RtScene::kInvalid) {
            rtScene_->removeMesh(mesh);
            continue;
        }
        triangles += tris;
        RtSkinned& entry = rtSkinned_[inst.id];
        // The last frame's pose goes as this frame's comes.
        if (entry.instance != RtScene::kInvalid) rtScene_->removeInstance(entry.instance);
        if (entry.mesh != RtScene::kInvalid) rtScene_->removeMesh(entry.mesh);
        entry.mesh = mesh;
        entry.instance = instance;
        entry.frame = rtSkinFrame_;
    }
    // Not skinned this frame - out of reach, faded, gone: not in the scene.
    for (auto it = rtSkinned_.begin(); it != rtSkinned_.end();) {
        if (it->second.frame == rtSkinFrame_) {
            ++it;
            continue;
        }
        if (it->second.instance != RtScene::kInvalid) rtScene_->removeInstance(it->second.instance);
        if (it->second.mesh != RtScene::kInvalid) rtScene_->removeMesh(it->second.mesh);
        it = rtSkinned_.erase(it);
    }
}

void M2Renderer::releaseRtSkinned() {
    if (rtScene_) {
        for (auto& [id, e] : rtSkinned_) {
            if (e.instance != RtScene::kInvalid) rtScene_->removeInstance(e.instance);
            if (e.mesh != RtScene::kInvalid) rtScene_->removeMesh(e.mesh);
        }
    }
    rtSkinned_.clear();
}



// The note of the source whose lights this thread gathers (collectRtLights),
// written by collectRtLightsOf and pushAlongParticles; none outside it.
static thread_local M2Renderer::RtSourceNote* tl_rtNote = nullptr;

void M2Renderer::pushAlongParticles(const rt_lights::PointLight& light, const M2ModelGPU& model,
                                    const M2Instance& inst, std::vector<rt_lights::PointLight>& out) const {
    // A model's own light - an M2 light, a lamp's, a fire's - shines while
    // its particles emit (emission): it is their light, and it is placed as a
    // particle light is (rt_particle_lights.hpp, the Debug Glow "Point
    // lights per particle light", N): N lights along the mean path of the
    // emitters that are on, spaced evenly from the emitter to the
    // particles' mean end - at N = 1 the one light at the middle of the
    // path, the user's decision - the first the strongest, together the one
    // light's colour. Its flame emitters' paths where it has any (blending 3
    // and 4, as flameCentre takes them) - not its smoke's, which gives no
    // light - else all of them that are on; the light shared out over them
    // equally. A model with no emitter on - a lamp that only glows - keeps
    // its light where the model gives it.
    const int n = particleLightsPerEmitter_;
    if (model.particleEmitters.empty()) {
        out.push_back(light);
        return;
    }
    const auto on = [&](const pipeline::M2ParticleEmitter& em) {
        if (!em.enabled) return false;
        return m2_track::sampleFloat(em.enabledTrack, inst.currentSequenceIndex, inst.animTime,
                                     inst.globalSequenceTime, model.globalSequenceDurations, 1.0f) >= 0.5f;
    };
    bool anyFlame = false;
    for (const auto& em : model.particleEmitters) anyFlame = anyFlame || (on(em) && rt_lights::isFlameEmitter(em));
    std::vector<ParticleMeanPath> paths;
    std::vector<size_t> pathEmitter;
    for (size_t ei = 0; ei < model.particleEmitters.size(); ++ei) {
        const auto& em = model.particleEmitters[ei];
        if (!on(em) || (anyFlame && !rt_lights::isFlameEmitter(em))) continue;
        if (auto path = particleMeanPath(inst, model, ei)) {
            paths.push_back(*path);
            pathEmitter.push_back(ei);
        }
    }
    if (paths.empty()) {
        if (tl_rtNote) tl_rtNote->noEmitterOn = true;
        out.push_back(light);
        return;
    }
    if (tl_rtNote)
        tl_rtNote->flamePaths = std::max(tl_rtNote->flamePaths, static_cast<uint16_t>(paths.size()));
    const std::vector<float> weights = rt_lights::particleLightWeights(n);
    const float share = 1.0f / static_cast<float>(paths.size());
    // Parts in one place are one light, summed (rt_lights::addSplitPart);
    // one too faint for the trace (selectLights) gives its share to its
    // path's first - so all of them together stay the one light.
    const size_t splitFirst = out.size();
    for (size_t pi = 0; pi < paths.size(); ++pi) {
        const ParticleMeanPath& path = paths[pi];
        const auto& em = model.particleEmitters[pathEmitter[pi]];
        // The flame's own size in the world (rt_lights::flameVolumeAt), for a
        // flame's path only: its area by the emitter's world matrix, a
        // particle's half size by it where flagged 0x20 (as the particles
        // are drawn).
        const float frameScale = glm::length(glm::vec3(path.toWorld[0]));
        const float sizeScale = (em.flags & 0x20) ? frameScale : 1.0f;
        const auto track = [&](const pipeline::M2AnimationTrack& t) {
            return m2_track::sampleFloat(t, inst.currentSequenceIndex, inst.animTime, inst.globalSequenceTime,
                                         model.globalSequenceDurations, 0.0f);
        };
        const float areaL = std::fabs(track(em.emissionAreaLength));
        const float areaW = std::fabs(track(em.emissionAreaWidth));
        const float areaHalf = (em.emitterType == 2 ? std::max(areaL, areaW)
                                : em.emitterType == 1 ? 0.5f * std::max(areaL, areaW) : 0.0f) * frameScale;
        const auto halfSize = [&](float age) {
            const float lifeShare = path.life > 0.0f ? age / path.life : 0.0f;
            return rt_lights::overLife(em.particleScale.timestamps, em.particleScale.floatValues, lifeShare, 1.0f) *
                   sizeScale;
        };
        const auto at = [&](float age) { return path.at(age); };
        std::optional<size_t> anchor;
        for (int k = 0; k < static_cast<int>(weights.size()); ++k) {
            rt_lights::PointLight part = light;
            const float age = rt_lights::particleLightAge(k, static_cast<int>(weights.size()), path.life);
            part.position = path.at(age);
            part.color = light.color * (weights[static_cast<size_t>(k)] * share);
            if (rt_lights::isFlameEmitter(em)) {
                const rt_lights::FlameVolume v = rt_lights::flameVolumeAt(at, halfSize, areaHalf, age, path.life);
                part.flameRadius = v.radius;
                part.flameRise = v.rise;
            }
            const size_t before = out.size();
            const size_t at = rt_lights::addSplitPart(out, splitFirst, anchor, part);
            if (tl_rtNote && out.size() == before) ++tl_rtNote->partsSummed;
            if (!anchor) anchor = at;
        }
    }
}

namespace {
/// The lights pushed while it lives, from where it was made on, as one
/// source's (PointLight::group), each with its place among them.
struct SourceTag {
    std::vector<rt_lights::PointLight>& out;
    size_t first;
    uint32_t group;
    SourceTag(std::vector<rt_lights::PointLight>& lights, uint32_t g) : out(lights), first(lights.size()), group(g) {}
    SourceTag(const SourceTag&) = delete;
    SourceTag& operator=(const SourceTag&) = delete;
    ~SourceTag() {
        for (size_t k = first; k < out.size(); ++k) {
            out[k].group = group;
            out[k].groupPart = static_cast<uint32_t>(k - first);
        }
    }
};
}  // namespace

void M2Renderer::collectRtLightsOf(const M2Instance& inst, const M2ModelGPU& model,
                                   std::vector<rt_lights::PointLight>& out) const {
    // Whatever lights this instance gives, one source (U21): the group
    // and each one's place in it, set as this ends.
    const SourceTag tag(out, rt_lights::m2SourceGroup(inst.id));
    const float fade = std::clamp(inst.fade, 0.0f, 1.0f);
    // The pulse of a glow card's bone (rt_glow_pulse.hpp): the area the
    // bone's matrix, with its parents', draws it at this frame.
    const auto pulseOf = [&](uint32_t bone) {
        return bone < inst.boneMatrices.size()
                   ? rt_lights::scaledPulse(rt_lights::boneAreaFactor(inst.boneMatrices[bone]), rtGlowPulseStrength_)
                   : 1.0f;
    };
    // The light a model gives of its own (a lamp's, a fire's, an M2
    // light whose tracks hold still) follows its card's pulse.
    const float cardPulse = model.glowPulseBone != ~0u ? pulseOf(model.glowPulseBone) : 1.0f;
    // Every light here shines only while its source shows that it emits
    // (emission): its particles, or its glowing surface. Glow patches
    // below carry the same rule batch by batch.
    if ((model.isLamp || !model.lights.empty()) && !emission(model, inst).any()) {
        if (tl_rtNote) tl_rtNote->notShown = true;
        return;
    }
    if (model.lights.empty() && model.isLamp) {
        // A lamp with no light of its own (rt_lights::lampLight).
        // Where the bones hold the glass this frame (a lantern swings).
        rt_lights::PointLight l = rt_lights::lampLight(
            model.lampLocal, rtSteadyCarried(model, inst, model.lampBone));
        // As strong and as far as what is seen glowing is wide: a candle
        // less than a street lamp.
        rt_lights::sizeLampToSource(l, model.lampSourceSize * glm::length(glm::vec3(inst.modelMatrix[0])));
        // A lamp with particles - a brazier's flames, a candle's - gives
        // its light among them (rt_lights::particleCloudOffset), its
        // flames' where it has any: Camp Narache's tauren lamp posts lit
        // the ground from their foot.
        if (!model.flameClouds.empty()) {
            if (const auto flame = rt_lights::flameCentre(
                    model.particleEmitters,
                    [&](uint32_t bone) { return rtSteadyCarried(model, inst, bone); },
                    &model.flameClouds)) {
                l.position = *flame;
            }
        }
        // In the colour of its glass and flames (rt_lights::lampColor).
        l.color *= lampTint(model) * fade * cardPulse;
        l.cardPulse = cardPulse;
        l.fixtureFacesOnly = model.lampEnclosed;
        // A lamp of a WMO interior is in the interior's baked colours
        // already: there it only casts its shadows (PointLight::baked).
        // Not a game object's: a server's object (Hallow's End's lit
        // pumpkins in Undercity) was never in the bake, so it adds its light.
        l.baked = inst.interiorLit && !inst.isGameObject;
        pushAlongParticles(l, model, inst, out);
        return;
    }
    if (model.lights.empty() && (model.isBrazierOrFire || model.isTorch)) {
        // A fire with no light of its own (rt_lights::fireLight), while
        // it burns (emission).
        if (!emission(model, inst).any()) {
            if (tl_rtNote) tl_rtNote->notShown = true;
            return;
        }
        const glm::vec3 bmin = model.hasVertexBox ? model.vertexBoxMin : model.boundMin;
        const glm::vec3 bmax = model.hasVertexBox ? model.vertexBoxMax : model.boundMax;
        rt_lights::PointLight l = rt_lights::fireLight(bmin, bmax, inst.modelMatrix, model.isTorch,
                                                       inst.globalSequenceTime,
                                                       rt_lights::lightPhaseRadians(glm::vec3(inst.modelMatrix[3])),
                                                       rtFireFlickerStrength_);
        // In the colour of its own flames (rt_fire_color.hpp), as strong as
        // what of them is drawn this moment (visibleFlameShare: the
        // twinkle's sizes; the user's answer to V417).
        // WOWEE_RT_FLAME_SHARE=0: the share left at 1, to tell whether
        // it is what makes fires' light jump (T443) or fall off near (U24).
        static const bool flameShare = core::envFlagEnabled("WOWEE_RT_FLAME_SHARE", true);
        l.flameShare = flameShare ? rt_lights::visibleFlameShare(model.particleEmitters, inst.fxView().particles) : 1.0f;
        l.color *= fireTint(model) * l.flameShare;
        // At its flames where it has any (rt_lights::flameCentre).
        if (const auto flame = rt_lights::flameCentre(
                model.particleEmitters,
                [&](uint32_t bone) { return rtSteadyCarried(model, inst, bone); },
                &model.flameClouds)) {
            l.position = *flame;
        }
        l.color *= fade * cardPulse;
        l.cardPulse = cardPulse;
        pushAlongParticles(l, model, inst, out);
        return;
    }
    if (model.lights.empty()) {
        // What glows of it (M2ModelGPU::glowPatches): a light at each
        // patch, its colour times its batch's colour and transparency
        // where those move.
        const size_t firstOfInstance = out.size();
        const float scale2 = glm::dot(glm::vec3(inst.modelMatrix[0]), glm::vec3(inst.modelMatrix[0]));
        for (const rt_lights::GlowPatch& patch : model.glowPatches) {
            glm::vec3 color = patch.color * fade;
            if (patch.bone < model.pulsingBones.size() && model.pulsingBones[patch.bone]) {
                color *= pulseOf(patch.bone);
            }
            if (patch.animatedBatch < model.batches.size()) {
                const glm::vec4 mul = batchColorMul(model, model.batches[patch.animatedBatch],
                                                    inst.currentSequenceIndex, inst.animTime,
                                                    inst.globalSequenceTime);
                if (mul.a >= 0.0f) {
                    // Debug Glow, "Glow colour animation strength": the
                    // swing about the tracks' own means scaled.
                    glm::vec4 m = mul;
                    if (rtGlowAnimationStrength_ != 1.0f) {
                        const glm::vec4 mean = batchColorMulMean(model, model.batches[patch.animatedBatch],
                                                                 inst.currentSequenceIndex);
                        m = glm::vec4(rt_lights::scaledAboutMean(glm::vec3(mul), glm::vec3(mean),
                                                                 rtGlowAnimationStrength_),
                                      rt_lights::scaledAboutMean(mul.a, mean.a, rtGlowAnimationStrength_));
                    }
                    color *= glm::vec3(m) * m.a;
                }
            }
            const glm::mat4 carried = rtSteadyCarried(model, inst, patch.bone);
            rt_lights::PointLight l = rt_lights::glowLight(glm::vec3(carried * glm::vec4(patch.centre, 1.0f)), color,
                                                           patch.area * scale2, rt_lights::Source::Emissive,
                                                           std::sqrt(scale2));
            // Inside, the glow is in the baked colours as a lamp's is -
            // a doodad's, not a game object's.
            l.baked = inst.interiorLit && !inst.isGameObject;
            // Patches a bone carries stand where it does: one glow, not
            // several in one place.
            auto same = std::find_if(out.begin() + static_cast<std::ptrdiff_t>(firstOfInstance), out.end(),
                                     [&](const rt_lights::PointLight& o) {
                                         return rt_lights::coincide(o.position, l.position);
                                     });
            if (same != out.end()) {
                if (tl_rtNote) ++tl_rtNote->partsSummed;
                same->color += l.color;
                same->attenuationEnd = std::max(same->attenuationEnd, l.attenuationEnd);
                same->attenuationStart = std::max(same->attenuationStart, l.attenuationStart);
            } else {
                out.push_back(l);
            }
        }
        // The model's patches together no stronger than its emitters may
        // be (user decision 2026-11-29, rt_lights::capModelGlow).
        rt_lights::capModelGlow(out, firstOfInstance);
        return;
    }
    for (const auto& light : model.lights) {
        // On a billboard bone, carried as rtSteadyCarried has it - the
        // pose given as the model's matrix, with no bones to add to it.
        const bool turned = light.bone >= 0 && static_cast<size_t>(light.bone) < model.billboardOwner.size() &&
                            model.billboardOwner[static_cast<size_t>(light.bone)] != ~0u;
        static const std::vector<glm::mat4> kNoBones;
        auto l = rt_lights::evaluateM2Light(
            light, inst.currentSequenceIndex, inst.animTime, inst.globalSequenceTime,
            model.globalSequenceDurations,
            turned ? rtSteadyCarried(model, inst, static_cast<uint32_t>(light.bone)) : inst.modelMatrix,
            turned ? kNoBones : inst.boneMatrices, rtModelFlickerStrength_, inst.animDuration,
            rt_lights::lightPhaseMs(glm::vec3(inst.modelMatrix[3])));
        if (!l) {
            if (tl_rtNote) ++tl_rtNote->lightsOff;
            return;
        }
        l->color *= fade;
        // A light whose own colour and strength hold still pulses with
        // its glow card (rt_glow_pulse.hpp).
        if (cardPulse != 1.0f && !rt_lights::trackMoves(light.diffuseColor) &&
            !rt_lights::trackMoves(light.diffuseIntensity)) {
            l->color *= cardPulse;
            l->cardPulse = cardPulse;
        }
        // Carried: it meets the fixtures, as a character's own lights do.
        l->carried = inst.rtMoved;
        pushAlongParticles(*l, model, inst, out);
    }
}

void M2Renderer::collectRtLights(const glm::vec3& eye, float range,
                                 std::vector<rt_lights::PointLight>& out) const {
    // The lit instances in reach, in their order; each one's lights are then
    // gathered on the frame workers into a list of its own, and the lists
    // joined in that order - the lights and their order as gathered one after
    // the other here, which was 2.7 ms a frame in Dalaran (T697). An
    // instance's lights depend on it and its model alone.
    struct LitWork {
        const M2Instance* inst = nullptr;
        std::vector<rt_lights::PointLight> lights;
        RtSourceNote note;
    };
    static std::vector<LitWork> work;  // main thread only; kept for its lists
    size_t count = 0;
    for (uint32_t id : rtLitInstances_) {
        auto found = instanceIndexById.find(id);
        if (found == instanceIndexById.end() || found->second >= instances.size()) continue;
        const M2Instance& inst = instances[found->second];
        const M2ModelGPU* model = inst.cachedModel;
        if (!model) continue;
        // The model's own reach plus what its lights could add to it.
        const float reach = range + model->boundRadius * inst.scale + 30.0f;
        const glm::vec3 d = inst.position - eye;
        if (glm::dot(d, d) > reach * reach) continue;
        // Its tints are worked out once and kept on the model: here, before
        // the workers could ask for one at once.
        if (model->lights.empty() && model->isLamp && !model->lampTint) lampTint(*model);
        if (model->lights.empty() && (model->isBrazierOrFire || model->isTorch) && !model->fireTint) fireTint(*model);
        if (count == work.size()) work.emplace_back();
        LitWork& w = work[count++];
        w.inst = &inst;
        w.lights.clear();
        w.note = {};
        // The source's note for rt_lights (setRtSourceNotes).
        w.note.position = inst.position;
        w.note.modelLights = static_cast<uint16_t>(model->lights.size());
        if (inst.currentSequenceIndex >= 0 &&
            static_cast<size_t>(inst.currentSequenceIndex) < model->sequences.size()) {
            w.note.animId = model->sequences[static_cast<size_t>(inst.currentSequenceIndex)].id;
        }
        w.note.animMs = inst.animTime;
    }
    auto& pool = core::ThreadPool::frameWorkers();
    pool.parallelFor(count, pool.threadCount(), [&](size_t i) {
        LitWork& w = work[i];
        tl_rtNote = rtNotesOn_ ? &w.note : nullptr;
        collectRtLightsOf(*w.inst, *w.inst->cachedModel, w.lights);
        tl_rtNote = nullptr;
    });
    // Each list into its place in `out`, on the workers too.
    static std::vector<size_t> at;
    at.resize(count);
    size_t total = out.size();
    for (size_t i = 0; i < count; ++i) {
        at[i] = total;
        total += work[i].lights.size();
    }
    out.resize(total);
    pool.parallelFor(count, pool.threadCount(), [&](size_t i) {
        std::copy(work[i].lights.begin(), work[i].lights.end(), out.begin() + static_cast<std::ptrdiff_t>(at[i]));
    });
    if (rtNotesOn_) {
        for (size_t i = 0; i < count; ++i) rtNoteList_.emplace_back(rt_lights::m2SourceGroup(work[i].inst->id), work[i].note);
        rtNotesListed_ = false;
    }
    // The particle emitters' (prepareM2Particles), within the range.
    for (const rt_lights::PointLight& l : rtParticleLights_) {
        if (glm::length(l.position - eye) - l.attenuationEnd > range) continue;
        out.push_back(l);
    }
}

} // namespace rendering
} // namespace wowee

namespace wowee {
namespace rendering {

void M2Renderer::memoryReport(std::vector<MemoryEntry>& out) const {
    VmaAllocator alloc = vkCtx_ ? vkCtx_->getAllocator() : VK_NULL_HANDLE;
    uint64_t gpu = 0, anim = 0, particles = 0, collision = 0, other = 0, ubo = 0;
    size_t ubos = 0;
    for (const auto& [id, m] : models) {
        (void)id;
        gpu += allocationBytes(alloc, m.vertexAlloc) + allocationBytes(alloc, m.indexAlloc);
        for (const auto& b : m.batches) {
            if (b.materialUBOAlloc) {
                ubo += allocationBytes(alloc, b.materialUBOAlloc);
                ++ubos;
            }
        }
        anim += bonesBytes(m.bones) + vectorBytes(m.sequences) + tracksBytes(m.colorRGBTracks) +
                tracksBytes(m.colorAlphaTracks) + tracksBytes(m.textureWeightTracks) +
                vectorBytes(m.globalSequenceDurations) + vectorBytes(m.textureTransforms);
        for (const auto& tt : m.textureTransforms) {
            anim += trackBytes(tt.translation) + trackBytes(tt.rotation) + trackBytes(tt.scale);
        }
        particles += emittersBytes(m.particleEmitters) + vectorBytes(m.ribbonEmitters) +
                     vectorBytes(m.particleSplines);
        for (const auto& r : m.ribbonEmitters) {
            particles += trackBytes(r.colorTrack) + trackBytes(r.alphaTrack) +
                         trackBytes(r.heightAboveTrack) + trackBytes(r.heightBelowTrack) +
                         trackBytes(r.visibilityTrack) + trackBytes(r.texSlotTrack);
        }
        const auto& c = m.collision;
        collision += vectorBytes(m.pickMesh.vertices) + vectorBytes(m.pickMesh.indices);
        collision += vectorBytes(c.vertices) + vectorBytes(c.indices) + vectorBytes(c.normals) +
                     vectorBytes(c.triBounds) + vectorBytes(c.cellFloorTris) + vectorBytes(c.cellWallTris);
        for (const auto& cell : c.cellFloorTris) collision += vectorBytes(cell);
        for (const auto& cell : c.cellWallTris) collision += vectorBytes(cell);
        other += vectorBytes(m.batches) + vectorBytes(m.attachments) + vectorBytes(m.lights) +
                 vectorBytes(m.glowPatches) + vectorBytes(m.rtPieces) + vectorBytes(m.events);
    }
    uint64_t inst = vectorBytes(instances);
    for (const auto& i : instances) inst += vectorBytes(i.boneMatrices) + vectorBytes(i.rtPieceInstances);
    char name[192];
    std::snprintf(name, sizeof(name), "Doodad models (%zu): geometry", models.size());
    out.push_back({name, gpu, 0});
    std::snprintf(name, sizeof(name), "Doodad material buffers (%zu, host-visible)", ubos);
    out.push_back({name, ubo, 0});
    out.push_back({"Doodad models: animation", 0, anim});
    out.push_back({"Doodad models: particles and ribbons", 0, particles});
    out.push_back({"Doodad models: collision", 0, collision});
    out.push_back({"Doodad models: batches and the rest", 0, other});
    std::snprintf(name, sizeof(name), "Doodad instances (%zu)", instances.size());
    out.push_back({name, 0, inst});
    std::snprintf(name, sizeof(name), "Doodad textures (%zu)", textureCache.size());
    out.push_back({name, static_cast<uint64_t>(textureCacheBytes_), 0});
    std::snprintf(name, sizeof(name),
                  "Doodad textures evicted (idle 5+ min) %llu, %.1f MB in all, read again on the main thread %llu",
                  static_cast<unsigned long long>(idleTrimEvicted_), idleTrimEvictedBytes_ / (1024.0 * 1024.0),
                  static_cast<unsigned long long>(idleTrimMainThreadRereads_));
    out.push_back({name, 0, 0});
}

}  // namespace rendering
}  // namespace wowee
