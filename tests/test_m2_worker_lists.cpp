// The M2 worker's per-frame walks: the ribbons drawn from the list of
// the instances that have any rather than from every instance of a city, and
// the particles left out where the view cannot show them. Source checks, as
// M2Renderer needs a device to run.
#include <catch_amalgamated.hpp>

#include <string>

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
