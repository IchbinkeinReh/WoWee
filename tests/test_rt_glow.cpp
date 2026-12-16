// The light of what glows (rt_glow.hpp): a model's glowing triangles gathered
// into a few patches at load, each patch's light, an emitter's particles
// summed into one light, and how much of a lamp's or a glow's light is left
// by day. None of it fails loudly: a patch in the wrong place lights the wrong
// wall, a light that grows without bound washes a city out.
#include <catch_amalgamated.hpp>

#include "rendering/rt_glow.hpp"
#include "test_support.hpp"

#include <glm/gtc/matrix_transform.hpp>

using namespace wowee::rendering::rt_lights;

namespace {

/// A square of side `side` at `at`, lying flat, as two triangles.
void addSquare(GlowBuilder& b, const glm::vec3& at, float side, const glm::vec3& color, uint32_t batch = 0,
               bool animated = false) {
    const glm::vec3 x(side, 0.0f, 0.0f), y(0.0f, side, 0.0f);
    b.addTriangle(at, at + x, at + x + y, color, batch, animated);
    b.addTriangle(at, at + x + y, at + y, color, batch, animated);
}

float brightest(const glm::vec3& c) { return std::max(c.r, std::max(c.g, c.b)); }

}  // namespace

TEST_CASE("A lamp's glass is one patch at its middle, of its colour", "[rt_glow]") {
    GlowBuilder b;
    addSquare(b, glm::vec3(1.0f, 1.0f, 3.0f), 0.5f, glm::vec3(1.0f, 0.8f, 0.4f));
    const auto patches = b.finish();
    REQUIRE(patches.size() == 1);
    CHECK(patches[0].centre.x == Catch::Approx(1.25f));
    CHECK(patches[0].centre.y == Catch::Approx(1.25f));
    CHECK(patches[0].centre.z == Catch::Approx(3.0f));
    CHECK(patches[0].area == Catch::Approx(0.25f));
    CHECK(patches[0].color.g == Catch::Approx(0.8f));
    CHECK(patches[0].animatedBatch == ~0u);
}

TEST_CASE("A long glow becomes a few patches and keeps all its area", "[rt_glow]") {
    GlowBuilder b;
    float total = 0.0f;
    // Twenty squares along a lava flow, sixty yards long.
    for (int i = 0; i < 20; ++i) {
        addSquare(b, glm::vec3(3.0f * float(i), 0.0f, 0.0f), 2.0f, glm::vec3(1.0f, 0.4f, 0.0f));
        total += 4.0f;
    }
    const auto patches = b.finish();
    REQUIRE(patches.size() == kMaxGlowPatches);
    float area = 0.0f;
    for (const auto& p : patches) area += p.area;
    CHECK(area == Catch::Approx(total));
    // Spread along it, not heaped at one end.
    float lo = 1e9f, hi = -1e9f;
    for (const auto& p : patches) {
        lo = std::min(lo, p.centre.x);
        hi = std::max(hi, p.centre.x);
    }
    CHECK(hi - lo > 20.0f);
}

TEST_CASE("What glows too dimly or too little makes no patch", "[rt_glow]") {
    GlowBuilder dim;
    addSquare(dim, glm::vec3(0.0f), 1.0f, glm::vec3(0.05f));
    CHECK(dim.finish().empty());
    GlowBuilder tiny;
    addSquare(tiny, glm::vec3(0.0f), 0.01f, glm::vec3(1.0f));
    CHECK(tiny.finish().empty());
    GlowBuilder none;
    CHECK(none.empty());
    CHECK(none.finish().empty());
}

TEST_CASE("A patch names the batch whose colour moves it", "[rt_glow]") {
    GlowBuilder b;
    addSquare(b, glm::vec3(0.0f), 0.3f, glm::vec3(1.0f), 2, false);
    addSquare(b, glm::vec3(0.5f, 0.0f, 0.0f), 0.4f, glm::vec3(1.0f), 5, true);
    const auto patches = b.finish();
    REQUIRE(patches.size() == 1);
    CHECK(patches[0].animatedBatch == 5u);
}

TEST_CASE("A glow's light grows with it and stays bounded", "[rt_glow]") {
    const glm::vec3 warm(1.0f, 0.6f, 0.2f);
    const PointLight candle = glowLight(glm::vec3(0.0f), warm, 0.01f, Source::Emissive);
    const PointLight lamp = glowLight(glm::vec3(0.0f), warm, 0.3f, Source::Emissive);
    const PointLight lava = glowLight(glm::vec3(0.0f), warm, 400.0f, Source::Emissive);
    CHECK(candle.source == Source::Emissive);
    CHECK(candle.attenuationEnd == Catch::Approx(kGlowMinReach));
    CHECK(lamp.attenuationEnd > candle.attenuationEnd);
    CHECK(lava.attenuationEnd == Catch::Approx(kGlowMaxReach));
    CHECK(brightest(lamp.color) >= brightest(candle.color));
    CHECK(brightest(lava.color) == Catch::Approx(kGlowMaxStrength));
    CHECK(brightest(candle.color) < 0.5f);
    CHECK(lamp.attenuationStart < lamp.attenuationEnd);
    // Its hue is the glow's.
    CHECK(lamp.color.r > lamp.color.g);
    CHECK(lamp.color.g > lamp.color.b);
    // Nothing for nothing, and nothing from a bad area.
    CHECK(brightest(glowLight(glm::vec3(0.0f), glm::vec3(0.0f), 1.0f, Source::Emissive).color) == 0.0f);
    CHECK(brightest(glowLight(glm::vec3(0.0f), warm, 0.0f, Source::Emissive).color) == 0.0f);
    CHECK(brightest(glowLight(glm::vec3(0.0f), warm, NAN, Source::Emissive).color) == 0.0f);
}

TEST_CASE("An emitter's light is its steady state, at the place it is given", "[rt_glow]") {
    const auto orange = [](float) { return glm::vec3(1.0f, 0.5f, 0.0f); };
    const auto opaque = [](float) { return 1.0f; };
    const auto small = [](float) { return 0.1f; };
    // Twenty particles a second living a tenth of a second: two at a time.
    ParticleGlow g = steadyParticleGlow(20.0f, 0.1f, 1.0f, 1.0f, orange, opaque, small);
    CHECK(g.weight == Catch::Approx(2.0f * 4.0f * 0.1f * 0.1f));
    // Nothing while none of its particles is drawn.
    CHECK_FALSE(g.light(glm::vec3(1.0f, 0.0f, 1.0f)).has_value());
    g.shown = 1;
    const auto l = g.light(glm::vec3(1.0f, 0.0f, 1.0f));
    REQUIRE(l.has_value());
    CHECK(l->source == Source::Particle);
    CHECK(l->position.x == Catch::Approx(1.0f));
    CHECK(l->position.z == Catch::Approx(1.0f));
    CHECK(l->color.b == Catch::Approx(0.0f));
    CHECK(l->color.r > l->color.g);
    // However many are drawn this frame, the same light (U28).
    ParticleGlow many = g;
    many.shown = 40;
    CHECK(many.light(glm::vec3(1.0f, 0.0f, 1.0f))->attenuationEnd == l->attenuationEnd);
    CHECK(many.light(glm::vec3(1.0f, 0.0f, 1.0f))->color == l->color);

    // A higher rate, or bigger particles, light more and farther.
    ParticleGlow more = steadyParticleGlow(220.0f, 0.1f, 1.0f, 1.0f, orange, opaque, small);
    more.shown = 1;
    CHECK(more.light(glm::vec3(0.0f))->attenuationEnd > l->attenuationEnd);
    CHECK(more.light(glm::vec3(0.0f))->attenuationEnd <= kGlowMaxReach);
    CHECK(brightest(more.light(glm::vec3(0.0f))->color) <= kParticleGain * kGlowMaxStrength + 1e-4f);
    // Over its life: alpha fading out halves what a whole-life one gives, and
    // its colour is weighted by what of it shows.
    const ParticleGlow fading = steadyParticleGlow(20.0f, 0.1f, 1.0f, 1.0f, orange,
                                                   [](float share) { return 1.0f - share; }, small);
    CHECK(fading.weight == Catch::Approx(0.5f * g.weight));
    const ParticleGlow turning = steadyParticleGlow(
        20.0f, 0.1f, 1.0f, 1.0f, [](float share) { return share < 0.5f ? glm::vec3(1, 0, 0) : glm::vec3(0, 0, 1); },
        [](float share) { return share < 0.5f ? 1.0f : 0.0f; }, small);
    CHECK(turning.weightedColor.b == Catch::Approx(0.0f));
    // Nothing for nothing emitted, nothing lived, nothing blended in.
    CHECK(steadyParticleGlow(0.0f, 1.0f, 1.0f, 1.0f, orange, opaque, small).weight == 0.0f);
    CHECK(steadyParticleGlow(10.0f, 0.0f, 1.0f, 1.0f, orange, opaque, small).weight == 0.0f);
    CHECK(steadyParticleGlow(10.0f, 1.0f, 0.0f, 1.0f, orange, opaque, small).weight == 0.0f);
    CHECK(steadyParticleGlow(NAN, 1.0f, 1.0f, 1.0f, orange, opaque, small).weight == 0.0f);
    // A size spread of s leaves 1 + s^2 / 3 of the area on average.
    CHECK(sizeVaryMeanArea(0.0f) == 1.0f);
    CHECK(sizeVaryMeanArea(0.6f) == Catch::Approx(1.12f));
}

TEST_CASE("The particle pass lights an emitter by its steady state, not its live particles (U28)", "[rt_glow]") {
    const std::string src = wowee::test::slurp("src/rendering/m2_renderer_particles.cpp");
    REQUIRE_FALSE(src.empty());
    const size_t pass = src.find("void M2Renderer::prepareM2Particles()");
    REQUIRE(pass != std::string::npos);
    const std::string body = src.substr(pass);
    // The live particles only say whether it is shown.
    CHECK(body.find("].shown;") != std::string::npos);
    CHECK(body.find("steadyEmitterGlow(inst, gpu, ei, modelAlpha)") != std::string::npos);
    // T475: the steady glow counts none drawn; the frame's count goes with it.
    CHECK(body.find("shownEmitterLight(glow, rtEmitterGlowScratch_[ei].shown, centre, modelScale)") !=
          std::string::npos);
    CHECK(body.find("glow.light(centre") == std::string::npos);
    CHECK(body.find("rtEmitterGlowScratch_[static_cast<size_t>(p.emitterIndex)].add(") == std::string::npos);
}

TEST_CASE("A steady glow shines with the particles drawn this frame (T475)", "[rt_glow]") {
    // About an instance portal's swirl: a few large additive particles.
    const ParticleGlow steady = steadyParticleGlow(
        8.0f, 2.0f, particleGlowWeight(4, true), 1.0f, [](float) { return glm::vec3(0.4f, 0.6f, 1.0f); },
        [](float share) { return share < 0.5f ? 1.0f : 0.5f; }, [](float) { return 2.0f; });
    REQUIRE(steady.weight > 0.0f);
    CHECK(steady.shown == 0);
    CHECK_FALSE(shownEmitterLight(steady, 0, glm::vec3(0.0f)).has_value());
    const auto l = shownEmitterLight(steady, 3, glm::vec3(0.0f));
    REQUIRE(l.has_value());
    CHECK(brightest(l->color) > 0.0f);
    CHECK(l->attenuationEnd > 0.0f);
    CHECK(shownEmitterLight(steady, 50, glm::vec3(0.0f))->color == l->color);
}

TEST_CASE("A model's emitters together are capped at a fire's strength", "[rt_glow]") {
    std::vector<PointLight> lights(3);
    lights[0].color = glm::vec3(5.0f);  // another model's, before the range
    for (size_t i = 1; i < 3; ++i) lights[i].color = glm::vec3(0.4f, 0.2f, 0.0f);
    capTotalStrength(lights, 1, 1.0f);
    CHECK(lights[0].color.r == 5.0f);  // untouched
    CHECK(lights[1].color.r == Catch::Approx(0.4f));  // under the cap: as it was
    for (int i = 0; i < 10; ++i) {
        PointLight l;
        l.color = glm::vec3(0.4f, 0.2f, 0.0f);
        lights.push_back(l);
    }
    capTotalStrength(lights, 1, 1.0f);
    float total = 0.0f;
    for (size_t i = 1; i < lights.size(); ++i) total += lights[i].color.r;
    CHECK(total == Catch::Approx(1.0f));
    CHECK(lights[1].color.g == Catch::Approx(lights[1].color.r * 0.5f));  // hue kept
}

// User decision 2026-11-29: a model's glow patches together at most what its
// emitters may give (kMaxParticleModelStrength). The Halls of Reflection
// portal: four patches of about 0.74 each (BP's measurement) - over the total
// before, at it now; a single small patch is as it was.
TEST_CASE("A model's glow patches are capped together like its emitters", "[rt_glow]") {
    CHECK(kMaxGlowModelStrength == kMaxParticleModelStrength);
    const glm::vec3 purple(0.6f, 0.2f, 1.0f);
    // 2 x sqrt(power) = 0.74: power 0.1369 at brightness 1.
    const float area = 0.1369f;
    std::vector<PointLight> portal;
    for (int i = 0; i < 4; ++i)
        portal.push_back(glowLight(glm::vec3(float(i), 0.0f, 0.0f), purple, area, Source::Emissive));
    float before = 0.0f;
    for (const auto& l : portal) before += std::max(l.color.r, std::max(l.color.g, l.color.b));
    CHECK(before == Catch::Approx(2.96f).margin(0.01f));
    const float reach = portal[0].attenuationEnd;
    capModelGlow(portal, 0);
    float after = 0.0f;
    for (const auto& l : portal) after += std::max(l.color.r, std::max(l.color.g, l.color.b));
    CHECK(after <= kMaxGlowModelStrength + 1e-5f);
    CHECK(after == Catch::Approx(kMaxGlowModelStrength));
    CHECK(portal[0].attenuationEnd == reach);                                  // reach kept
    CHECK(portal[0].color.r == Catch::Approx(portal[0].color.b * 0.6f));       // hue kept

    std::vector<PointLight> candle{glowLight(glm::vec3(0.0f), glm::vec3(1.0f, 0.6f, 0.2f), 0.01f, Source::Emissive)};
    const PointLight was = candle[0];
    capModelGlow(candle, 0);
    CHECK(candle[0].color == was.color);
    CHECK(candle[0].attenuationEnd == was.attenuationEnd);
}

TEST_CASE("The adds give their light, smoke and modulates none", "[rt_glow]") {
    CHECK(particleGlowWeight(4, false) == 1.0f);
    CHECK(particleGlowWeight(3, true) == 1.0f);
    CHECK(particleGlowWeight(2, true) > 0.0f);
    CHECK(particleGlowWeight(2, true) < particleGlowWeight(4, true));
    CHECK(particleGlowWeight(2, false) == 0.0f);
    CHECK(particleGlowWeight(0, false) == 0.0f);
    CHECK(particleGlowWeight(5, true) == 0.0f);
    CHECK(particleGlowWeight(6, true) == 0.0f);
}

TEST_CASE("Lava: a magma grid's drawn tiles become a few lifted lights", "[rt_glow][lava]") {
    // An ADT chunk's liquid: 8 x 8 tiles of 4.1667 yards at height 130.
    const int w = 8, h = 8;
    const float step = 33.333332f / 8.0f;
    std::vector<glm::vec3> pos;
    for (int y = 0; y <= h; ++y)
        for (int x = 0; x <= w; ++x) pos.push_back({x * step, y * step, 130.0f});
    const auto all = liquidGlowPatches(pos, w, h, [](int, int) { return true; });
    REQUIRE(!all.empty());
    // One light a 16-yard cell, by where each triangle's middle falls: a
    // chunk of 33 yards is two by two of them.
    CHECK(all.size() == 4);
    float area = 0.0f;
    for (const auto& p : all) {
        area += p.area;
        CHECK(p.centre.z == Catch::Approx(130.0f + kLavaLightLift));
        CHECK(p.color.r == Catch::Approx(kLavaGlowColor.r));
    }
    // Nothing is lost when the cells merge into the kept patches.
    CHECK(area == Catch::Approx(33.333332f * 33.333332f).epsilon(1e-3));
    // A lava light reaches across a flow, not a city.
    const PointLight l = glowLight(all[0].centre, all[0].color, all[0].area, Source::Emissive);
    CHECK(l.attenuationEnd == Catch::Approx(kGlowMaxReach));

    // Only what is drawn glows; a chunk with no drawn tile gives nothing.
    const auto half = liquidGlowPatches(pos, w, h, [](int x, int) { return x < 4; });
    for (const auto& p : half) CHECK(p.centre.x < 4 * step);
    CHECK(liquidGlowPatches(pos, w, h, [](int, int) { return false; }).empty());
    CHECK(liquidGlowPatches({}, w, h, [](int, int) { return true; }).empty());
}

TEST_CASE("Glow is by material alone: nothing is left out for what it is", "[rt_glow]") {
    const glm::vec3 white(1.0f), dark(0.1f), tint(1.0f);
    // An added batch glows with its texture by what of it shows.
    auto add = batchGlowColor(3, false, false, 1.0f, white, 0.5f, tint);
    REQUIRE(add);
    CHECK(add->r == Catch::Approx(0.5f));
    // An unlit one glows where its texture is bright - a jack-o'-lantern's
    // lit inside, a lit sign - and not where it is dark stone.
    CHECK(batchGlowColor(0, true, false, 1.0f, glm::vec3(0.8f, 0.5f, 0.1f), 1.0f, tint));
    CHECK_FALSE(batchGlowColor(0, true, false, 1.0f, dark, 1.0f, tint));
    // A glow card glows however dim; finish() drops what is too faint.
    CHECK(batchGlowColor(2, false, true, 1.0f, dark, 1.0f, tint));
    // Lit by the world, or a modulate that darkens, or not drawn: no glow.
    CHECK_FALSE(batchGlowColor(0, false, false, 1.0f, white, 1.0f, tint));
    CHECK_FALSE(batchGlowColor(5, true, false, 1.0f, white, 1.0f, tint));
    CHECK_FALSE(batchGlowColor(3, false, false, 0.0f, white, 1.0f, tint));
}

TEST_CASE("A flat glow's light stands off the side it shows", "[rt_glow]") {
    // A window pane in the x-z plane, wound to face +y.
    GlowBuilder b;
    const glm::vec3 c(1.0f, 0.8f, 0.5f);
    b.addTriangle({0, 0, 0}, {1, 0, 1}, {1, 0, 0}, c, 0, false);
    b.addTriangle({0, 0, 0}, {0, 0, 1}, {1, 0, 1}, c, 0, false);
    const auto patches = b.finish();
    REQUIRE(patches.size() == 1);
    const glm::vec3 at = glowStandOff(patches[0]);
    CHECK(at.y == Catch::Approx(kGlowStandOff));
    CHECK(at.x == Catch::Approx(patches[0].centre.x));
    // Faces turned every way (a card drawn from both sides) agree on none:
    // the light stays in the middle.
    GlowBuilder two;
    two.addTriangle({0, 0, 0}, {1, 0, 1}, {1, 0, 0}, c, 0, false);
    two.addTriangle({0, 0, 0}, {1, 0, 0}, {1, 0, 1}, c, 0, false);
    const auto both = two.finish();
    REQUIRE(both.size() == 1);
    CHECK(glm::length(glowStandOff(both[0]) - both[0].centre) == Catch::Approx(0.0f));
}

TEST_CASE("a glow placed larger than its model reaches farther", "[rt_glow]") {
    const glm::vec3 green(0.4f, 1.0f, 0.1f);
    // A crystal's patch at its authored size stops at the ceiling...
    const PointLight one = glowLight(glm::vec3(0.0f), green, 400.0f, Source::Emissive);
    CHECK(one.attenuationEnd == Catch::Approx(kGlowMaxReach));
    // ...and placed at seven times its size reaches farther, by the root.
    const PointLight seven = glowLight(glm::vec3(0.0f), green, 400.0f * 49.0f, Source::Emissive, 7.0f);
    CHECK(seven.attenuationEnd == Catch::Approx(std::sqrt(7.0f) * kGlowMaxReach));
    CHECK(seven.attenuationStart == Catch::Approx(0.15f * seven.attenuationEnd));
    // The strength keeps its ceiling; a smaller instance keeps the authored one.
    CHECK(std::max(seven.color.r, std::max(seven.color.g, seven.color.b)) ==
          Catch::Approx(std::max(one.color.r, std::max(one.color.g, one.color.b))));
    CHECK(glowLight(glm::vec3(0.0f), green, 400.0f, Source::Emissive, 0.5f).attenuationEnd ==
          Catch::Approx(kGlowMaxReach));
    CHECK(glowLight(glm::vec3(0.0f), green, 400.0f, Source::Emissive, NAN).attenuationEnd ==
          Catch::Approx(kGlowMaxReach));
}

TEST_CASE("an emitter's light reaches by the root of its instance's size (T469)", "[rt_glow]") {
    // AQ20's exit portal, instanceportal_green.m2 placed at 5.46 (MDDF): its
    // two emitters' particles, large and bright enough for the ceiling.
    ParticleGlow glow = steadyParticleGlow(
        200.0f, 1.0f, 1.0f, 1.0f, [](float) { return glm::vec3(0.1f, 0.45f, 0.06f); }, [](float) { return 1.0f; },
        [](float) { return 0.97f * 5.46f; });
    glow.shown = 1;
    const auto l = glow.light(glm::vec3(0.0f, 0.0f, 10.0f), 5.46f);
    REQUIRE(l);
    // 16 x sqrt(5.46) = 37.4 yards, not 16 x 5.46 = 87; the 86 seen in the
    // MCP's rt_lights is this times the tester's Debug Glow particle reach
    // slider (dbg_particle_light_reach=230, Renderer's sourceReach).
    CHECK(l->attenuationEnd == Catch::Approx(kGlowMaxReach * std::sqrt(5.46f)));
    CHECK(l->attenuationEnd < 38.0f);
    CHECK(l->source == Source::Particle);
}

// T684: Penance's hands trail glowing ribbons, and a ribbon drawn to glow
// is a visible source like a particle cloud - it lights while its strip is
// drawn, from the strip's middle, by its size and brightness.
#include "rendering/rt_ribbon_glow.hpp"

TEST_CASE("a glowing ribbon lights while its strip is drawn (T684)", "[rt_glow]") {
    using wowee::rendering::client_ribbon::Vertex;
    // A yard-long strip a third of a yard high, yellow, along x at z 1.
    const auto edge = [](float x, uint32_t argb) {
        return std::vector<Vertex>{Vertex{.position = {x, 0.0f, 1.0f - 0.1667f}, .color = argb},
                                   Vertex{.position = {x, 0.0f, 1.0f + 0.1667f}, .color = argb}};
    };
    std::vector<Vertex> strip;
    for (int i = 0; i <= 4; ++i) {
        const auto e = edge(0.25f * static_cast<float>(i), 0xCCFCDC2Au);
        strip.insert(strip.end(), e.begin(), e.end());
    }
    const float additive = particleGlowWeight(4, true);
    RibbonGlow glow;
    glow.addStrip(strip, glm::vec3(0.5f), additive);
    const auto l = glow.light();
    REQUIRE(l.has_value());
    CHECK(l->source == Source::Particle);
    CHECK(l->position.x == Catch::Approx(0.5f).margin(1e-4));
    CHECK(l->position.z == Catch::Approx(1.0f).margin(1e-4));
    CHECK(l->color.r > l->color.b);
    CHECK(l->attenuationEnd > 0.0f);

    // Twice as long, a stronger light.
    std::vector<Vertex> longer = strip;
    for (int i = 5; i <= 8; ++i) {
        const auto e = edge(0.25f * static_cast<float>(i), 0xCCFCDC2Au);
        longer.insert(longer.end(), e.begin(), e.end());
    }
    RibbonGlow more;
    more.addStrip(longer, glm::vec3(0.5f), additive);
    REQUIRE(more.light().has_value());
    CHECK(std::max(more.light()->color.r, more.light()->color.g) >
          std::max(l->color.r, l->color.g));

    // Nothing drawn, a blend that does not glow, or fully transparent: none.
    RibbonGlow none;
    none.addStrip({}, glm::vec3(0.5f), additive);
    CHECK_FALSE(none.light().has_value());
    RibbonGlow modulated;
    modulated.addStrip(strip, glm::vec3(0.5f), particleGlowWeight(5, true));
    CHECK_FALSE(modulated.light().has_value());
    std::vector<Vertex> clear = strip;
    for (auto& v : clear) v.color &= 0x00FFFFFFu;
    RibbonGlow faded;
    faded.addStrip(clear, glm::vec3(0.5f), additive);
    CHECK_FALSE(faded.light().has_value());
}
