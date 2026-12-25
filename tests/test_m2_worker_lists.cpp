// The M2 worker's per-frame walks: the ribbons drawn from the list of
// the instances that have any rather than from every instance of a city, and
// the particles left out where the view cannot show them. Source checks, as
// M2Renderer needs a device to run.
#include <catch_amalgamated.hpp>

#include <cmath>
#include <string>

#include "rendering/m2_fade_blend.hpp"
#include "test_support.hpp"

namespace {

std::size_t count(const std::string& text, const std::string& what) {
    std::size_t n = 0;
    for (std::size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + what.size())) ++n;
    return n;
}

}  // namespace

TEST_CASE("a fading instance of a model with nothing blended is drawn in the blended pass", "[m2][fade]") {
    // Out of the opaque pass while it fades (M2Instance::fade), it must not be
    // left out of the blended one by its model: the check is per instance.
    const std::string render = wowee::test::slurp("src/rendering/m2_renderer_render.cpp");
    REQUIRE(render.size() > 1000);
    CHECK(render.find("if (!currentModel->hasTransparentBatches && !currentModel->isSpellEffect) continue;") ==
          std::string::npos);
    const auto faded = render.find("const bool instanceFaded = drawnFaded(instance, entry.distSq);");
    const auto skip = render.find(
        "if (!instanceFaded && !model.hasTransparentBatches && !model.isSpellEffect) continue;");
    REQUIRE(faded != std::string::npos);
    REQUIRE(skip != std::string::npos);
    CHECK(skip > faded);
    // ...and the opaque pass leaves it to the blended one.
    CHECK(render.find("if (!faded) out.opaque.push_back(visible);") != std::string::npos);
    CHECK(render.find("const bool rawTransparent = (batch.blendMode >= 2) || instanceFaded;") != std::string::npos);
    // The same question in both lists and in the motion pass: an instance the
    // opaque list leaves out is in the blended one, its distance fade (a tree
    // at the edge of sight) blended like its own fade, not a pattern of dots.
    CHECK(render.find("const bool faded = drawnFaded(instance, distSq);") != std::string::npos);
    CHECK(render.find("return instanceDistanceFade(inst, distSq) < 0.999f;") != std::string::npos);
    CHECK(render.find("instanceFaded && batch.blendMode <= 1 ? instanceFadeAlpha + 2.0f : instanceFadeAlpha") !=
          std::string::npos);
}

TEST_CASE("the ribbon list is kept wherever the particle list is", "[m2][ribbons]") {
    const std::string instance = wowee::test::slurp("src/rendering/m2_renderer_instance.cpp");
    const std::string render = wowee::test::slurp("src/rendering/m2_renderer_render.cpp");
    REQUIRE(instance.size() > 1000);
    REQUIRE(render.size() > 1000);
    // Removal follows the swap in both, and every rebuild clears and fills both.
    CHECK(count(instance, "followSwapRemove(particleInstanceIndices_, idx, last);") ==
          count(instance, "followSwapRemove(ribbonInstanceIndices_, idx, last);"));
    CHECK(count(instance, "particleInstanceIndices_.clear();") == count(instance, "ribbonInstanceIndices_.clear();"));
    CHECK(count(instance, "ribbonInstanceIndices_.push_back(i);") == 2);
    // Both ways an instance is made list it by its model's ribbon emitters.
    CHECK(render.find("if (!mdlRef.ribbonEmitters.empty()) ribbonInstanceIndices_.push_back(idx);") != std::string::npos);
    CHECK(render.find("if (!mdl2.ribbonEmitters.empty()) ribbonInstanceIndices_.push_back(idx);") != std::string::npos);
}

TEST_CASE("the ribbons are drawn from that list, in the instances' order", "[m2][ribbons]") {
    const std::string ribbons = wowee::test::slurp("src/rendering/m2_renderer_ribbons.cpp");
    REQUIRE(ribbons.size() > 1000);
    const auto draw = ribbons.find("void M2Renderer::renderClientRibbons(");
    REQUIRE(draw != std::string::npos);
    const std::string body = ribbons.substr(draw, 2500);
    CHECK(body.find("ribbonDrawOrder_.assign(ribbonInstanceIndices_.begin(), ribbonInstanceIndices_.end());") !=
          std::string::npos);
    CHECK(body.find("std::sort(ribbonDrawOrder_.begin(), ribbonDrawOrder_.end());") != std::string::npos);
    CHECK(body.find("for (const auto& inst : instances)") == std::string::npos);
}

TEST_CASE("a particle outside the view writes nothing but still lights", "[m2][particles]") {
    const std::string particles = wowee::test::slurp("src/rendering/m2_renderer_particles.cpp");
    const std::string render = wowee::test::slurp("src/rendering/m2_renderer_render.cpp");
    REQUIRE(particles.size() > 1000);
    // The view is this frame's, set by renderOpaque and taken once.
    CHECK(render.find("particleViewValid_ = true;") != std::string::npos);
    const auto prepare = particles.find("void M2Renderer::prepareM2Particles() {");
    REQUIRE(prepare != std::string::npos);
    const auto taken = particles.find("particleViewValid_ = false;", prepare);
    const auto firstReturn = particles.find("return;", prepare);
    REQUIRE(taken != std::string::npos);
    CHECK(taken < firstReturn);
    // A culled particle still counts toward its emitter's light.
    const auto cull = particles.find("if (!particleView.intersectsSphere(pWorld, reach)) {");
    REQUIRE(cull != std::string::npos);
    const std::string culled = particles.substr(cull, 500);
    CHECK(culled.find("++rtEmitterGlowScratch_[static_cast<size_t>(p.emitterIndex)].shown;") != std::string::npos);
    // The quad's reach: half its width times more than the square root of two.
    CHECK(particles.find("const float reach = half * 1.5f") != std::string::npos);
}

namespace {

// A coverage rule of the hardware's kind for alpha-to-coverage: n samples,
// as many covered as the alpha reaches, the same rule for both pipelines.
// With one sample it is whatever the opaque pass gets; both go through it.
int covered(float alpha, int samples) {
    int n = 0;
    for (int s = 0; s < samples; ++s)
        if (alpha > (static_cast<float>(s) + 0.5f) / static_cast<float>(samples)) ++n;
    return n;
}

// One pixel: the opaque pass's colour over the background, and the faded
// pass's, averaged over the samples as the resolve does.
float opaquePixel(float key, float leaf, float back, int samples) {
    const int n = covered(key, samples);
    return (static_cast<float>(n) * leaf + static_cast<float>(samples - n) * back) / static_cast<float>(samples);
}

float fadedPixel(float key, float leaf, float back, int samples, float fade) {
    namespace fb = wowee::rendering::m2_fade_blend;
    const float a = fb::fragmentAlpha(true, key);
    const int n = covered(a, samples);
    const float c = fb::blendConstant(fade);
    return (static_cast<float>(n) * fb::blendSample(leaf, back, c) + static_cast<float>(samples - n) * back) /
           static_cast<float>(samples);
}

}  // namespace

TEST_CASE("a fading crown is the opaque crown, paler, at every sample count", "[m2][fade]") {
    // The leaf edge's ramp, the thin end to the full: before, the faded
    // pass blended the ramp itself, so a fragment the opaque pass draws solid
    // came out nearly clear and the crown was full of holes.
    const float keys[] = {0.004f, 0.1f, 0.3f, 0.5f, 0.7f, 0.95f, 1.0f};
    const int sampleCounts[] = {1, 2, 4, 8};
    const float leaf = 0.2f;
    const float back = 0.9f;
    for (int samples : sampleCounts) {
        for (float key : keys) {
            CAPTURE(samples, key);
            const float opaque = opaquePixel(key, leaf, back, samples);
            // Towards a fade of 1 the faded pixel is the opaque one.
            CHECK(std::abs(fadedPixel(key, leaf, back, samples, 0.999f) - opaque) < 0.002f);
            CHECK(std::abs(fadedPixel(key, leaf, back, samples, 1.0f) - opaque) < 1e-6f);
            // Below it the same coverage, paler by the fade: the pixel moves
            // from the background towards the opaque one in step with it.
            for (float fade : {0.25f, 0.5f, 0.75f}) {
                CAPTURE(fade);
                const float expected = back + fade * (opaque - back);
                CHECK(std::abs(fadedPixel(key, leaf, back, samples, fade) - expected) < 1e-5f);
            }
        }
    }
    // An opaque layer of a faded instance is covered whole.
    CHECK(wowee::rendering::m2_fade_blend::fragmentAlpha(false, 0.3f) == 1.0f);
}

TEST_CASE("a fading crown's layers are drawn with the opaque pass's coverage", "[m2][fade]") {
    const std::string pipelines = wowee::test::slurp("src/rendering/m2_renderer.cpp");
    const std::string render = wowee::test::slurp("src/rendering/m2_renderer_render.cpp");
    const std::string frag = wowee::test::slurp("assets/shaders/m2.frag.glsl");
    REQUIRE(pipelines.size() > 1000);
    // Alpha-to-coverage as the cutout has it, blended by a constant.
    CHECK(pipelines.find("fadedKeyPipeline_ = buildM2Pipeline(fadedKeyBlend, true, VK_PIPELINE_CREATE_DERIVATIVE_BIT, "
                         "opaquePipeline_,") != std::string::npos);
    CHECK(pipelines.find("st.srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA;") != std::string::npos);
    CHECK(pipelines.find("{.base = fadedKeyPipeline_, .blend = fadedKeyBlend, .alphaToCoverage = true},") !=
          std::string::npos);
    CHECK(pipelines.find("dynamicStates.push_back(VK_DYNAMIC_STATE_BLEND_CONSTANTS);") != std::string::npos);
    // The faded layers bind it, and take the fade as the constant per draw.
    CHECK(render.find("if (fadedKey) desiredPipeline = fadedKeyPipeline_;") != std::string::npos);
    CHECK(render.find("const float c = m2_fade_blend::blendConstant(instanceFadeAlpha);") != std::string::npos);
    CHECK(render.find("vkCmdSetBlendConstants(cmd, constants);") != std::string::npos);
    // The shader outputs the opaque pass's alpha, not the ramp times the fade.
    CHECK(frag.find("outAlpha = texColor.a * vFadeAlpha;") == std::string::npos);
}

// With one sample the driver spread alpha-to-coverage over neighbouring
// pixels, a one-pixel checkerboard over the faded crown. The faded layers'
// key is cut where its ramp crosses half there; the cutout is left as it is.
// The cutout as well - every alpha key with one sample - and the
// characters' (hair, straps, cloth); with MSAA alpha-to-coverage as before.
TEST_CASE("a faded alpha key with one sample is cut, not dithered", "[m2][fade]") {
    const std::string pipelines = wowee::test::slurp("src/rendering/m2_renderer.cpp");
    const std::string builder = wowee::test::slurp("src/rendering/vk_pipeline.cpp");
    const std::string frag = wowee::test::slurp("assets/shaders/m2.frag.glsl");
    const std::string rt = wowee::test::slurp("assets/shaders/rt_lighting.glsli");
    const std::string chars = wowee::test::slurp("src/rendering/character_renderer.cpp");
    const std::string charFrag = wowee::test::slurp("assets/shaders/character.frag.glsl");
    REQUIRE(pipelines.size() > 1000);
    CHECK(pipelines.find("if (passSamples == VK_SAMPLE_COUNT_1_BIT) builder.setHardAlphaKey(true);") !=
          std::string::npos);
    CHECK(pipelines.find("fadedLayers") == std::string::npos);
    CHECK(chars.find("if (samples == VK_SAMPLE_COUNT_1_BIT) builder.setHardAlphaKey(true);") != std::string::npos);
    CHECK(chars.find("else builder.setAlphaToCoverage(true);") != std::string::npos);
    const auto charKey = charFrag.find("if (kHardKey) {");
    REQUIRE(charKey != std::string::npos);
    CHECK(charFrag.find("if (texColor.a < 0.5) discard;", charKey) < charFrag.find("texColor.a = 1.0;", charKey));
    // Inside the sharpened key's branch, after the ramp is made.
    CHECK(charFrag.find("float aGrad = fwidth(texColor.a);") < charKey);
    CHECK(charKey < charFrag.find("} else if (alphaTest == 2"));
    CHECK(pipelines.find("else builder.setAlphaToCoverage(true);") != std::string::npos);
    CHECK(builder.find("{1, sizeof(VkBool32), sizeof(VkBool32)}") != std::string::npos);
    CHECK(rt.find("layout(constant_id = 1) const bool kHardKey = false;") != std::string::npos);
    const auto at = frag.find("if (kHardKey) {");
    REQUIRE(at != std::string::npos);
    CHECK(frag.find("if (texColor.a < 0.5) discard;", at) < frag.find("texColor.a = 1.0;", at));
    // Ahead of the faded branch's output, so the faded layers are cut alike.
    CHECK(at < frag.find("if (alphaTest != 0 && blendMode <= 1) {"));
}

TEST_CASE("a fading model's layers take no traced light of what lies behind them", "[m2][fade][rt]") {
    // In the transparent pass a faded layer has no texel of its own in the
    // trace: the distance match took the ground behind it, in the model's
    // own shadow, and a rock went nearly black when its fade began.
    const std::string frag = wowee::test::slurp("assets/shaders/m2.frag.glsl");
    const std::string rt = wowee::test::slurp("assets/shaders/rt_lighting.glsli");
    REQUIRE(frag.size() > 1000);
    CHECK(frag.find("RtLight rt = kGbuffer ? rtNeutral() : fadeBlended ? rtLightDebug(rtUntraced()) : "
                    "rtLightAt(FragPos);") != std::string::npos);
    CHECK(rt.find("return RtLight(0.0, 1.0, 1.0, vec3(0.0), vec3(0.0), 1.0, 1.0);") != std::string::npos);
}
