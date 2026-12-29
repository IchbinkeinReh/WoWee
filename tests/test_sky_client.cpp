// The rest of the client's sky and world light (3.3.5a,
// build 12340) that needs no GPU: the sun and moons' sizes and the Blue
// Child's clock, the glare's facing, the cloud dome and its texture's cover,
// the liquid darkening, the WMO interior fog, which sky models hide the
// procedural sky, and the MFOG / MCSH chunks as the loaders read them.
#include <catch_amalgamated.hpp>

#include "pipeline/adt_loader.hpp"
#include "pipeline/wmo_loader.hpp"
#include "rendering/day_night.hpp"
#include "rendering/instance_dedup.hpp"
#include "rendering/lighting_manager.hpp"
#include "rendering/m2_blended_order.hpp"
#include "rendering/underwater_view.hpp"
#include "test_support.hpp"

#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace dn = wowee::rendering::daynight;
using wowee::rendering::LightingManager;
using wowee::rendering::LightingParams;

TEST_CASE("the sun is drawn twice its size at dawn and dusk", "[sky][celestial]") {
    // X2 at 06:00 and 21:00, x1 from 06:45 to 20:15.
    CHECK(dn::sampleCurve(dn::kSunSize, 0.25f) == Catch::Approx(2.0f));
    CHECK(dn::sampleCurve(dn::kSunSize, 0.5f) == Catch::Approx(1.0f));
    CHECK(dn::sampleCurve(dn::kSunSize, 0.875f) == Catch::Approx(2.0f));
    // The White Lady is 1.75 times the curve: 1.75 at midnight, 2.625 by day.
    CHECK(dn::sampleCurve(dn::kMoonSize, 0.0f) * dn::kWhiteLadyScale ==
          Catch::Approx(1.75f).margin(0.01f));
    CHECK(dn::sampleCurve(dn::kMoonSize, 0.5f) * dn::kWhiteLadyScale == Catch::Approx(2.625f));
}

TEST_CASE("the Blue Child runs on a clock 1.7 times slower", "[sky][celestial]") {
    // With the day number the client left at zero.
    CHECK(dn::blueChildTime(0.0f) == Catch::Approx(0.0f));
    CHECK(dn::blueChildTime(0.85f) == Catch::Approx(0.5f));
    // Up just after midnight, low in the north, and set by mid-morning.
    CHECK(dn::blueChildDirection(0.01f).z > 0.3f);
    CHECK(dn::blueChildDirection(0.5f).z < 0.0f);
}

TEST_CASE("the glare grows as the camera turns to face the body", "[sky][glare]") {
    // Nothing past 0.7, all of it looking straight at it.
    CHECK(dn::glareFacing(0.0f) == Catch::Approx(0.0f));
    CHECK(dn::glareFacing(0.7f) == Catch::Approx(0.0f));
    CHECK(dn::glareFacing(0.85f) == Catch::Approx(0.5f));
    CHECK(dn::glareFacing(1.0f) == Catch::Approx(1.0f));
    // The sun's glare shows by day only, the moon's by night only.
    CHECK(dn::sampleCurve(dn::kSunGlare.time, 0.5f) == Catch::Approx(1.0f));
    CHECK(dn::sampleCurve(dn::kSunGlare.time, 0.0f) == Catch::Approx(0.0f));
    CHECK(dn::sampleCurve(dn::kMoonGlare.time, 0.0f) == Catch::Approx(1.0f).margin(0.02f));
    CHECK(dn::sampleCurve(dn::kMoonGlare.time, 0.5f) == Catch::Approx(0.0f));
}

TEST_CASE("a body is cut at the horizon and faded over the 0.4 units above it", "[sky][celestial]") {
    // Well up, the colour's alpha (1 - storm) all over.
    CHECK(dn::celestialQuadAlpha(6.0f, 6.0f, 1.0f, 0.75f) == Catch::Approx(0.75f));
    CHECK(dn::celestialQuadAlpha(5.6f, 6.0f, 1.0f, 0.75f) == Catch::Approx(0.75f));
    // Straddling the 0.4 line: 2.5 x the height below it, 1 on it, the
    // colour's alpha at the top - not 1 - storm all the way down.
    CHECK(dn::celestialQuadAlpha(0.2f, 0.3f, 1.0f, 0.75f) == Catch::Approx(0.5f));
    CHECK(dn::celestialQuadAlpha(0.4f, 0.3f, 1.0f, 0.75f) == Catch::Approx(1.0f));
    CHECK(dn::celestialQuadAlpha(0.6f, 0.3f, 1.0f, 0.75f) == Catch::Approx(0.875f));
    CHECK(dn::celestialQuadAlpha(0.8f, 0.3f, 1.0f, 0.75f) == Catch::Approx(0.75f));
    // All of it under 0.4: 2.5 x the height everywhere.
    CHECK(dn::celestialQuadAlpha(0.1f, 0.15f, 0.3f, 0.75f) == Catch::Approx(0.25f));
    // Below the horizon nothing: under the cut, or the whole quad.
    CHECK(dn::celestialQuadAlpha(-0.1f, 0.3f, 1.0f, 1.0f) < 0.0f);
    CHECK(dn::celestialQuadAlpha(0.0f, -1.0f, 1.0f, 1.0f) < 0.0f);
    // The shader measures the height as the client does, the body's plus
    // the quad's own up offset, and works the alpha out the same way.
    const std::string vert = wowee::test::slurp("assets/shaders/celestial.vert.glsl");
    const std::string frag = wowee::test::slurp("assets/shaders/celestial.frag.glsl");
    REQUIRE(vert.size() > 100);
    REQUIRE(frag.size() > 100);
    CHECK(vert.find("vHeight = push.dirSize.z * 12.0 + aPos.y * push.dirSize.w;") != std::string::npos);
    CHECK(frag.find("bool topLow = top - 0.4 < 0.001;") != std::string::npos);
}

TEST_CASE("the sun's glare darkens the world's light", "[sky][glare]") {
    // The client keeps pow(max(facing, 0.7), 10) x the glare; the client takes
    // 0.35 of it off the ambient and direct light.
    CHECK(dn::sunGlareWorldDim(1.0f, 1.0f) == Catch::Approx(0.35f));
    CHECK(dn::sunGlareWorldDim(1.0f, 0.5f) == Catch::Approx(0.175f));
    CHECK(dn::sunGlareWorldDim(0.0f, 1.0f) == Catch::Approx(0.35f * std::pow(0.7f, 10.0f)));
    CHECK(dn::sunGlareWorldDim(0.9f, 0.0f) == 0.0f);
    const std::string renderer = wowee::test::slurp("src/rendering/renderer.cpp");
    REQUIRE(renderer.size() > 1000);
    CHECK(renderer.find("lp.diffuseColor * glareDim") != std::string::npos);
    CHECK(renderer.find("lp.ambientColor * glareDim") != std::string::npos);
}

TEST_CASE("the sky goes stars, bodies, dome added on, clouds; the glare after the world",
          "[sky][order]") {
    // The stars model, the three bodies (alpha blended), the dome (blend mode
    // 3), the clouds.
    const std::string sky = wowee::test::slurp("src/rendering/sky_system.cpp");
    REQUIRE(sky.size() > 1000);
    const size_t body = sky.find("SkySystem::render(");
    REQUIRE(body != std::string::npos);
    const size_t stars = sky.find("drawStarModel(cmd)", body);
    const size_t bodies = sky.find("celestial_->render(", body);
    const size_t dome = sky.find("skybox_->render(", body);
    const size_t clouds = sky.find("clouds_->render(", body);
    REQUIRE(stars != std::string::npos);
    REQUIRE(bodies != std::string::npos);
    REQUIRE(dome != std::string::npos);
    REQUIRE(clouds != std::string::npos);
    CHECK(stars < bodies);
    CHECK(bodies < dome);
    CHECK(dome < clouds);
    // Under a sky model that hides the procedural sky, the dome goes too.
    const size_t hidden = sky.find("if (params.useOriginalSkybox) return;", body);
    REQUIRE(hidden != std::string::npos);
    CHECK(hidden < dome);
    // The dome adds; the glare adds with no depth test, after the world.
    const std::string skybox = wowee::test::slurp("src/rendering/skybox.cpp");
    CHECK(skybox.find(".setColorBlendAttachment(domeBlend())") != std::string::npos);
    const std::string celestial = wowee::test::slurp("src/rendering/celestial.cpp");
    CHECK(celestial.find(".setDepthTest(!glare, false") != std::string::npos);
    const std::string renderer = wowee::test::slurp("src/rendering/renderer.cpp");
    CHECK(renderer.find("skySystem->renderGlare(cmd, perFrameSet)") != std::string::npos);
    CHECK(renderer.find("skySystem->renderGlare(currentCmd, perFrameSet)") != std::string::npos);
}

TEST_CASE("the cloud dome is solid overhead and gone at the horizon", "[sky][clouds]") {
    CHECK(dn::kCloudDomeRows[0] == 0.0f);
    CHECK(dn::kCloudDomeRows[11] == 0.25f);
    CHECK(dn::kCloudDomeAlpha[0] == 255);
    CHECK(dn::kCloudDomeAlpha[9] == 128);
    CHECK(dn::kCloudDomeAlpha[11] == 0);
    // The texture is laid out by row, not by angle: row i is i/11 of the way.
    CHECK(dn::cloudTextureRadius(0.0f) == Catch::Approx(0.0f));
    CHECK(dn::cloudTextureRadius(0.1f) == Catch::Approx(0.5f * 4.0f / 11.0f));
    CHECK(dn::cloudTextureRadius(0.25f) == Catch::Approx(0.5f));
    // Below the horizon it runs on rather than stopping.
    CHECK(dn::cloudTextureRadius(0.3f) > 0.5f);
}

TEST_CASE("cloud cover is the noise over a threshold the density sets", "[sky][clouds]") {
    // (1 - density) x 255, and 255 - 255 x 0.96^(k x 153/256).
    CHECK(dn::cloudCoverageThreshold(0.0f) == Catch::Approx(255.0f));
    CHECK(dn::cloudCoverageThreshold(1.0f) == Catch::Approx(0.0f));
    CHECK(dn::cloudCoverageThreshold(0.6f) == Catch::Approx(102.0f));
    CHECK(dn::cloudCoverageThreshold(3.0f) == Catch::Approx(0.0f));
    CHECK(dn::cloudCoverageAlpha(-1.0f) == 0.0f);
    CHECK(dn::cloudCoverageAlpha(0.0f) == Catch::Approx(0.0f));
    CHECK(dn::cloudCoverageAlpha(28.3f) == Catch::Approx(0.5f).margin(0.01f));
    CHECK(dn::cloudCoverageAlpha(255.0f) > 0.99f);
    // Lit by the sun from 04:50 to 22:10, by the moon the rest of the night.
    CHECK(dn::cloudsLitBySun(0.5f));
    CHECK_FALSE(dn::cloudsLitBySun(0.1f));
    CHECK_FALSE(dn::cloudsLitBySun(0.95f));
    // Weather flattens and dims that light.
    CHECK(dn::cloudLightHeight(0.0f) == 64.0f);
    CHECK(dn::cloudLightHeight(1.0f) == 256.0f);
    CHECK(dn::cloudGlow(1.0f) == Catch::Approx(0.25f));
}

TEST_CASE("nothing is laid over the view under water but the seam", "[sky][liquid]") {
    namespace uv = wowee::rendering::underwater_view;
    constexpr float kBand = 0.1f;
    // Well under, at any depth: nothing at all - the light's fog is the view.
    for (const float depth : {0.5f, 2.0f, 20.0f, 200.0f}) {
        INFO(depth);
        CHECK_FALSE(uv::seamAt(depth, kBand).draw);
    }
    // Above the water, beside it: nothing.
    CHECK_FALSE(uv::seamAt(-0.5f, kBand).draw);
    CHECK_FALSE(uv::seamAt(-kBand, kBand).draw);
    // The near plane cutting the surface: the meniscus, and no sheet on the
    // side under it.
    for (const float depth : {-0.09f, -0.01f, 0.0f, 0.05f, 0.09f}) {
        INFO(depth);
        const auto s = uv::seamAt(depth, kBand);
        CHECK(s.draw);
        CHECK(s.sheetAlpha == 0.0f);
    }
}

TEST_CASE("an interior's fog takes over 25 yards in", "[sky][mfog]") {
    // The client's sphere weight and the client's 0.04 a yard.
    CHECK(dn::wmoFogSphereWeight(5.0f, 10.0f, 30.0f) == Catch::Approx(1.0f));
    CHECK(dn::wmoFogSphereWeight(20.0f, 10.0f, 30.0f) == Catch::Approx(0.5f));
    CHECK(dn::wmoFogSphereWeight(40.0f, 10.0f, 30.0f) == Catch::Approx(0.0f));
    CHECK(dn::wmoFogBlend(0.0f) == Catch::Approx(0.0f));
    CHECK(dn::wmoFogBlend(12.5f) == Catch::Approx(0.5f));
    CHECK(dn::wmoFogBlend(100.0f) == Catch::Approx(1.0f));
}

TEST_CASE("a WMO's fog under liquid follows the LiquidType's flags", "[sky][mfog]") {
    using C = dn::WmoFogChoice;
    // Out of liquid it is the air fog, whatever the flags.
    CHECK(dn::wmoFogChoice(false, 0x160u, 0u) == C::Air);
    // In liquid, the liquid fog by default.
    CHECK(dn::wmoFogChoice(true, 0u, 0u) == C::Liquid);
    // LiquidType 0x20: only if the fog record has 0x100.
    CHECK(dn::wmoFogChoice(true, 0x20u, 0u) == C::None);
    CHECK(dn::wmoFogChoice(true, 0x20u, 0x100u) == C::Liquid);
    // LiquidType 0x100: not unless the fog record has 0x10.
    CHECK(dn::wmoFogChoice(true, 0x100u, 0u) == C::None);
    CHECK(dn::wmoFogChoice(true, 0x100u, 0x10u) == C::Liquid);
    CHECK(dn::wmoFogChoice(true, 0x120u, 0x10u) == C::None);
    CHECK(dn::wmoFogChoice(true, 0x120u, 0x110u) == C::Liquid);
    // LiquidType 0x40 makes the liquid fog the whole of it, no 25-yard blend.
    CHECK(dn::wmoLiquidFogIsWhole(C::Liquid, 0x40u));
    CHECK_FALSE(dn::wmoLiquidFogIsWhole(C::Liquid, 0u));
    CHECK_FALSE(dn::wmoLiquidFogIsWhole(C::Air, 0x40u));
    CHECK_FALSE(dn::wmoLiquidFogIsWhole(C::None, 0x40u));
}

TEST_CASE("the sky glows at dawn and dusk where HighlightSky says", "[sky][highlight]") {
    // None at 03:00, all at 06:30, none by 07:00; all at 21:30.
    CHECK(dn::skyHighlightStrength(3.0f / 24.0f, 1.0f) == Catch::Approx(0.0f));
    CHECK(dn::skyHighlightStrength(6.5f / 24.0f, 1.0f) == Catch::Approx(1.0f));
    CHECK(dn::skyHighlightStrength(7.0f / 24.0f, 1.0f) == Catch::Approx(0.0f));
    CHECK(dn::skyHighlightStrength(12.0f / 24.0f, 1.0f) == Catch::Approx(0.0f));
    CHECK(dn::skyHighlightStrength(21.5f / 24.0f, 1.0f) == Catch::Approx(1.0f));
    CHECK(dn::skyHighlightStrength(21.0f / 24.0f, 1.0f) == Catch::Approx(0.5f).margin(0.01f));
    // Nothing without the LightParams switch.
    CHECK(dn::skyHighlightStrength(6.5f / 24.0f, 0.0f) == Catch::Approx(0.0f));

    // The azimuth curve starts at atan2(y, x) of the camera's heading, as a
    // turn, plus a quarter.
    CHECK(dn::skyHighlightPhase(glm::vec3(1.0f, 0.0f, 0.0f)) == Catch::Approx(0.25f));
    CHECK(dn::skyHighlightPhase(glm::vec3(0.0f, 1.0f, 0.0f)) == Catch::Approx(0.5f));
    CHECK(dn::skyHighlightPhase(glm::vec3(-1.0f, 0.0f, 0.0f)) == Catch::Approx(0.75f));
    CHECK(dn::skyHighlightPhase(glm::vec3(0.0f, -1.0f, 0.0f)) == Catch::Approx(1.0f));

    // A band at az 1 is itself; at az 0 it is pulled toward ch3 by the
    // strength; below 0 on toward ch2.
    const glm::vec3 band(1.0f, 0.0f, 0.0f), middle(0.0f, 1.0f, 0.0f), top(0.0f, 0.0f, 1.0f);
    const glm::vec3 same = dn::skyHighlightRow(band, middle, top, 1.0f, 1.0f);
    CHECK(same.r == Catch::Approx(1.0f));
    const glm::vec3 pulled = dn::skyHighlightRow(band, middle, top, 1.0f, 0.0f);
    CHECK(pulled.g == Catch::Approx(1.0f));
    CHECK(pulled.r == Catch::Approx(0.0f));
    const glm::vec3 lifted = dn::skyHighlightRow(band, middle, top, 1.0f, -0.7f);
    // ch3, then 0.7 of the way to ch2, 0.7 of that: 0.49 of ch2.
    CHECK(lifted.b == Catch::Approx(0.49f));
    CHECK(lifted.g == Catch::Approx(0.51f));
    // No strength, no glow.
    const glm::vec3 none = dn::skyHighlightRow(band, middle, top, 0.0f, -0.7f);
    CHECK(none.r == Catch::Approx(1.0f));
}

TEST_CASE("the stars are out from 22:30 to 04:30", "[sky][stars]") {
    // The curve times 254, plus one, truncated.
    CHECK(dn::starsAlphaByte(0.0f) == 255);
    CHECK(dn::starsAlphaByte(2.0f / 24.0f) == 255);
    CHECK(dn::starsAlphaByte(4.5f / 24.0f) == 1);
    CHECK(dn::starsAlphaByte(0.5f) == 1);
    CHECK(dn::starsAlphaByte(23.25f / 24.0f) == 128);
    // The client draws them only above 1.
    CHECK(dn::starsAlpha(0.5f) == 0.0f);
    CHECK(dn::starsAlpha(0.0f) == Catch::Approx(1.0f));
    CHECK(std::string(dn::kStarsModelPath) == "Environments\\Stars\\stars.mdl");
}

TEST_CASE("a sky model that followed the camera is made anew where it was first made", "[sky][skybox]") {
    // Shadowmoon's sky was black from the second landing on: the model is made
    // at the camera, follows it, and goes as the light does. Its entry stayed
    // where it was made and gave the next one there an id nothing is drawn for.
    using wowee::rendering::InstanceDedup;
    const glm::vec3 landing{-5098.7f, 505.36f, 84.86f};
    const glm::vec3 further{-5000.0f, 600.0f, 90.0f};
    InstanceDedup there;
    there.file(7, landing, 1);
    CHECK(there.find(7, landing) == 1);
    CHECK(there.find(8, landing) == 0);
    there.move(7, landing, further, 1);
    CHECK(there.find(7, landing) == 0);  // it is not here any more
    CHECK(there.find(7, further) == 1);
    there.forget(7, further, 1);
    CHECK(there.size() == 0);

    // One kept to itself is not given out because it moved, or went.
    there.move(7, landing, further, 2);
    CHECK(there.size() == 0);
    there.file(7, landing, 3);
    there.forget(7, landing, 2);
    CHECK(there.find(7, landing) == 3);
    // Onto a place taken, it is the one there that stays given out.
    there.file(7, further, 4);
    there.move(7, landing, further, 3);
    CHECK(there.find(7, further) == 4);
    CHECK(there.find(7, landing) == 0);

    // Both ways of moving an instance move it, both of removing one forget it.
    const std::string src = wowee::test::slurp("src/rendering/m2_renderer_instance.cpp");
    const auto body = [&src](const std::string& name) {
        const auto at = src.find(name);
        REQUIRE(at != std::string::npos);
        return src.substr(at, src.find("\n}\n", at) - at);
    };
    CHECK(body("void M2Renderer::setInstancePosition(").find("instanceDedup_.move(") != std::string::npos);
    CHECK(body("void M2Renderer::setInstanceTransform(").find("instanceDedup_.move(") != std::string::npos);
    CHECK(body("void M2Renderer::removeInstance(").find("instanceDedup_.forget(") != std::string::npos);
    CHECK(body("void M2Renderer::removeInstances(").find("instanceDedup_.forget(") != std::string::npos);
}

TEST_CASE("a sky model hides the procedural sky only without flag 0x2", "[sky][skybox]") {
    using Layer = LightingManager::SkyboxLayer;
    const auto hides = [](const std::vector<Layer>& layers) {
        return LightingManager::skyboxHidesProceduralSky(layers, [](const Layer&) { return true; });
    };
    // Past 0.99 and not 'combine with the procedural sky'.
    CHECK(hides({Layer{.path = "a", .weight = 1.0f, .flags = 0}}));
    CHECK_FALSE(hides({Layer{.path = "a", .weight = 1.0f,
                             .flags = LightingManager::kSkyboxFlagCombineProcedural}}));
    // Half way up hides nothing: it used to, at 0.5 coverage.
    CHECK_FALSE(hides({Layer{.path = "a", .weight = 0.6f, .flags = 0}}));
    // The death model hides it whatever its flags.
    CHECK(hides({Layer{.path = "d", .weight = 1.0f,
                       .flags = LightingManager::kSkyboxFlagCombineProcedural,
                       .deathOverride = true}}));
    // One that is not there to be drawn takes nothing away: the dome would go
    // and nothing would come.
    CHECK_FALSE(LightingManager::skyboxHidesProceduralSky(
        {Layer{.path = "a", .weight = 1.0f, .flags = 0}}, [](const Layer&) { return false; }));
    CHECK(LightingManager::skyboxHidesProceduralSky(
        {Layer{.path = "a", .weight = 1.0f, .flags = 0}, Layer{.path = "b", .weight = 1.0f, .flags = 0}},
        [](const Layer& l) { return l.path == "b"; }));
    // The glare fades by the heaviest model, or by the death model alone.
    CHECK(LightingManager::skyboxGlareWeight({Layer{.path = "a", .weight = 0.3f},
                                              Layer{.path = "b", .weight = 0.7f}}) ==
          Catch::Approx(0.7f));
    CHECK(LightingManager::skyboxGlareWeight({Layer{.path = "a", .weight = 0.9f},
                                              Layer{.path = "d", .weight = 0.2f,
                                                    .deathOverride = true}}) ==
          Catch::Approx(0.2f));
}

// Shadowmoon Valley at Eclipse Point: the zone's green sky from the default
// light, the red Stratholme sky from the lights there. Up to 0.99 both are up,
// in the lights' order; past it the red one replaces the green, as a full
// model that is not drawn over the procedural sky starts the slots again.
TEST_CASE("a sky model at full weight replaces the ones before it", "[sky][skybox]") {
    using Layer = LightingManager::SkyboxLayer;
    const auto paths = [](const std::vector<Layer>& slots) {
        std::vector<std::string> out;
        for (const auto& l : slots) out.push_back(l.path);
        return out;
    };
    const Layer green{.path = "shadowmoon", .weight = 1.0f, .flags = 0};
    CHECK(paths(LightingManager::skySlots({green, Layer{.path = "red", .weight = 0.96f}})) ==
          std::vector<std::string>{"shadowmoon", "red"});
    CHECK(paths(LightingManager::skySlots({green, Layer{.path = "red", .weight = 1.0f}})) ==
          std::vector<std::string>{"red"});
    CHECK(paths(LightingManager::skySlots({green, Layer{.path = "red", .weight = 0.995f}})) ==
          std::vector<std::string>{"red"});
    // One drawn over the procedural sky (the auroras' flag 0x2) stays on top.
    CHECK(paths(LightingManager::skySlots(
              {green, Layer{.path = "aurora", .weight = 1.0f,
                            .flags = LightingManager::kSkyboxFlagCombineProcedural}})) ==
          std::vector<std::string>{"shadowmoon", "aurora"});
    // The first is never dropped for being full, and a full one after a
    // partial one replaces both; a later partial one is kept after it.
    CHECK(paths(LightingManager::skySlots({green})) == std::vector<std::string>{"shadowmoon"});
    CHECK(paths(LightingManager::skySlots({green, Layer{.path = "a", .weight = 0.5f},
                                           Layer{.path = "b", .weight = 1.0f}})) ==
          std::vector<std::string>{"b"});
    CHECK(paths(LightingManager::skySlots({green, Layer{.path = "b", .weight = 1.0f},
                                           Layer{.path = "c", .weight = 0.3f}})) ==
          std::vector<std::string>{"b", "c"});
    // The manager keeps the slots in this order, not sorted by weight.
    const std::string src = wowee::test::slurp("src/rendering/lighting_manager.cpp");
    CHECK(src.find("skyboxLayers_ = skySlots(named);") != std::string::npos);
    CHECK(src.find("return a.weight > b.weight;") == std::string::npos);
}

TEST_CASE("the new light channels blend with the rest", "[sky][lerp]") {
    LightingParams a;
    LightingParams b;
    a.cloudSunColor = glm::vec3(0.0f);
    b.cloudSunColor = glm::vec3(1.0f);
    a.oceanFarColor = glm::vec3(0.0f);
    b.oceanFarColor = glm::vec3(1.0f);
    a.glow = 0.0f;
    b.glow = 1.0f;
    a.shadowOpacity = 0.0f;
    b.shadowOpacity = 1.0f;
    const LightingParams m = wowee::rendering::lerpLightingParams(a, b, 0.25f);
    CHECK(m.cloudSunColor.r == Catch::Approx(0.25f));
    CHECK(m.oceanFarColor.g == Catch::Approx(0.25f));
    CHECK(m.glow == Catch::Approx(0.25f));
    CHECK(m.shadowOpacity == Catch::Approx(0.25f));
}

namespace {

void put32(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void putF(std::vector<uint8_t>& out, float f) {
    uint32_t v = 0;
    std::memcpy(&v, &f, 4);
    put32(out, v);
}

}  // namespace

TEST_CASE("MFOG is read into the model's fogs", "[wmo][mfog]") {
    std::vector<uint8_t> wmo;
    put32(wmo, 0x4D564552);  // MVER
    put32(wmo, 4);
    put32(wmo, 17);
    put32(wmo, 0x4D464F47);  // MFOG
    put32(wmo, 48);
    put32(wmo, 0x1);                 // flags
    putF(wmo, 1.0f); putF(wmo, 2.0f); putF(wmo, 3.0f);
    putF(wmo, 10.0f); putF(wmo, 30.0f);
    putF(wmo, 120.0f); putF(wmo, 0.25f);
    put32(wmo, 0xFF102030);          // BGRA: r 0x10, g 0x20, b 0x30
    putF(wmo, 50.0f); putF(wmo, 0.5f);
    put32(wmo, 0xFF000080);

    const auto model = wowee::pipeline::WMOLoader::load(wmo);
    REQUIRE(model.fogs.size() == 1);
    const auto& f = model.fogs[0];
    CHECK(f.flags == 0x1u);
    CHECK(f.position.z == Catch::Approx(3.0f));
    CHECK(f.smallRadius == Catch::Approx(10.0f));
    CHECK(f.largeRadius == Catch::Approx(30.0f));
    CHECK(f.endDist == Catch::Approx(120.0f));
    CHECK(f.startFactor == Catch::Approx(0.25f));
    CHECK(f.color1.r == Catch::Approx(0x10 / 255.0f));
    CHECK(f.color1.b == Catch::Approx(0x30 / 255.0f));
    CHECK(f.endDist2 == Catch::Approx(50.0f));
    CHECK(f.color2.b == Catch::Approx(0x80 / 255.0f));
}

TEST_CASE("MODR, the transition batch count and the MOHD flags are read", "[wmo][modr]") {
    std::vector<uint8_t> root;
    put32(root, 0x4D564552);  // MVER
    put32(root, 4);
    put32(root, 17);
    put32(root, 0x4D4F4844);  // MOHD
    put32(root, 64);
    for (int i = 0; i < 7; ++i) put32(root, 0);  // counts
    put32(root, 0x00102030);                     // ambient
    put32(root, 0);                              // wmo id
    for (int i = 0; i < 6; ++i) putF(root, 0.0f);
    put32(root, 0x00010002);                     // flags 0x2, numLod 1
    auto model = wowee::pipeline::WMOLoader::load(root);
    CHECK(model.flags == 0x2u);

    std::vector<uint8_t> group;
    put32(group, 0x4D564552);  // MVER
    put32(group, 4);
    put32(group, 17);
    put32(group, 0x4D4F4750);  // MOGP
    put32(group, 68 + 12 + 4);
    put32(group, 0);
    put32(group, 0);
    put32(group, 0x2000);      // flags
    for (int i = 0; i < 7; ++i) put32(group, 0);   // bounds, portals
    put32(group, 0x00050002);  // 2 transition batches, 5 interior ones
    for (int i = 0; i < 6; ++i) put32(group, 0);   // rest of the header
    put32(group, 0x4D4F4452);  // MODR
    put32(group, 4);
    put32(group, 0x00090003);  // refs 3 and 9
    put32(group, 0);           // padding after it
    model.groups.resize(1);
    // No geometry, so the loader reports the group as empty; the refs are
    // read all the same.
    (void)wowee::pipeline::WMOLoader::loadGroup(group, model, 0);
    CHECK(model.groups[0].flags == 0x2000u);
    // The transition batches' count, whose vertices keep their alpha.
    CHECK(model.groups[0].transBatchCount == 2);
    REQUIRE(model.groups[0].doodadRefs.size() == 2);
    CHECK(model.groups[0].doodadRefs[0] == 3);
    CHECK(model.groups[0].doodadRefs[1] == 9);
}

// T331: the client draws a group's batches; one without any (the Ruby Sanctum's
// collision building) is not drawn, whatever its faces.
TEST_CASE("a group without batches has nothing to draw", "[wmo]") {
    std::vector<uint8_t> group;
    put32(group, 0x4D564552);  // MVER
    put32(group, 4);
    put32(group, 17);
    put32(group, 0x4D4F4750);  // MOGP
    put32(group, 68 + (8 + 8) + (8 + 36));
    for (int i = 0; i < 17; ++i) put32(group, 0);
    put32(group, 0x4D4F5649);  // MOVI
    put32(group, 8);
    put32(group, 0x00010000);  // 0, 1
    put32(group, 0x00000002);  // 2
    put32(group, 0x4D4F5654);  // MOVT
    put32(group, 36);
    for (int i = 0; i < 9; ++i) putF(group, static_cast<float>(i * i % 5));
    wowee::pipeline::WMOModel model;
    model.groups.resize(1);
    (void)wowee::pipeline::WMOLoader::loadGroup(group, model, 0);
    CHECK(model.groups[0].vertices.size() == 3);
    CHECK_FALSE(model.groups[0].indices.empty());
    CHECK(model.groups[0].batches.empty());
}

TEST_CASE("MCSH's bits are read low bit first, edges fixed", "[adt][mcsh]") {
    std::vector<uint8_t> bits(512, 0);
    bits[0] = 0x05;        // texels 0 and 2 of row 0
    bits[62 * 8 + 7] = 0x40;  // texel 62 of row 62
    wowee::pipeline::MapChunk chunk;
    wowee::pipeline::ADTLoader::parseMCSH(bits, true, chunk);
    // Kept as the file's 512 bytes of bits, not one byte a texel.
    REQUIRE(chunk.hasShadowMap());
    CHECK(chunk.shadowBits.size() == 512u);
    CHECK(chunk.shadowedAt(0, 0));
    CHECK_FALSE(chunk.shadowedAt(1, 0));
    CHECK(chunk.shadowedAt(2, 0));
    CHECK(chunk.shadowedAt(62, 62));
    // The last column and row repeat the ones before them.
    CHECK(chunk.shadowedAt(63, 62));
    CHECK(chunk.shadowedAt(62, 63));
    CHECK(chunk.shadowedAt(63, 63));  // row 63's 63 copies column 63's, set just before
    CHECK_FALSE(chunk.shadowedAt(63, 0));
}

TEST_CASE("MCSH without edge fixing keeps the last row and column", "[adt][mcsh]") {
    std::vector<uint8_t> bits(512, 0);
    bits[5 * 8 + 7] = 0x80;  // texel 63 of row 5
    wowee::pipeline::MapChunk chunk;
    wowee::pipeline::ADTLoader::parseMCSH(bits, false, chunk);
    REQUIRE(chunk.hasShadowMap());
    CHECK(chunk.shadowedAt(63, 5));
    CHECK_FALSE(chunk.shadowedAt(62, 5));
    // Too short: none.
    wowee::pipeline::MapChunk shortChunk;
    const std::vector<uint8_t> shortBits(511, 0xFF);
    wowee::pipeline::ADTLoader::parseMCSH(shortBits, true, shortChunk);
    CHECK_FALSE(shortChunk.hasShadowMap());
}

TEST_CASE("MCVP, a transport's convex volume, is read", "[wmo][mcvp]") {
    std::vector<uint8_t> root;
    put32(root, 0x4D564552);  // MVER
    put32(root, 4);
    put32(root, 17);
    put32(root, 0x4D435650);  // MCVP
    put32(root, 32);
    putF(root, 0.0f); putF(root, 0.0f); putF(root, -1.0f); putF(root, 2.04f);
    putF(root, 0.992f); putF(root, 0.111f); putF(root, -0.058f); putF(root, -43.88f);
    const auto model = wowee::pipeline::WMOLoader::load(root);
    REQUIRE(model.convexVolumePlanes.size() == 2);
    CHECK(model.convexVolumePlanes[0].z == Catch::Approx(-1.0f));
    CHECK(model.convexVolumePlanes[0].w == Catch::Approx(2.04f));
    CHECK(model.convexVolumePlanes[1].x == Catch::Approx(0.992f));
    CHECK(model.convexVolumePlanes[1].w == Catch::Approx(-43.88f));
}

// T445: the zone texts' first check waits for the loading screen WoWee keeps
// over a world already drawn (Application::beginWorldSettle); the client has taken
// its loading screen down when the client first runs, and ZoneText.lua's fade
// (GetTime from FadingFrame_Show) ran out unseen behind ours.
TEST_CASE("the area check waits while the loading screen is up (T445)", "[zone][loading]") {
    const std::string renderer = wowee::test::slurp("src/rendering/renderer.cpp");
    REQUIRE(renderer.size() > 1000);
    const size_t underway = renderer.find("loader && loader->isWorldEntryUnderway()");
    REQUIRE(underway != std::string::npos);
    const size_t back = renderer.find("return;", underway);
    REQUIRE(back != std::string::npos);
    CHECK(renderer.substr(underway, back - underway).find("loadingScreenUp()") != std::string::npos);
}

TEST_CASE("an interior's fog and pass start from the camera's groups, not the boxes holding it", "[sky][mfog]") {
    // The client reads the groups the camera is in from its list of them
    // (the interior fog and the interior pass both read it): the room the first
    // face below the camera is of. A room's box reaches past its walls - the
    // Stockade's jail room holds the Stormwind canal beside it - so a box
    // test gave a camera under water there the room's fog, and the figures
    // near it the room's fog colour.
    const std::string wmo = wowee::test::slurp("src/rendering/wmo_renderer.cpp");
    const auto body = [&](const std::string& signature) {
        const size_t at = wmo.find(signature);
        REQUIRE(at != std::string::npos);
        // To the closing brace in the first column.
        return wmo.substr(at, wmo.find("\n}", at) - at);
    };
    for (const std::string& signature : {std::string("WMORenderer::interiorFogAt("),
                                         std::string("void WMORenderer::updateInteriorPass(")}) {
        const std::string fn = body(signature);
        CHECK(fn.find("cameraBuildings(") != std::string::npos);
        CHECK(fn.find("boundingBoxMin") == std::string::npos);
    }
    // The ground that bounds the search for that face is this frame's, set
    // before the fog asks for the groups.
    const std::string renderer = wowee::test::slurp("src/rendering/renderer.cpp");
    const size_t ground = renderer.find("wmoRenderer->setCameraGround(");
    const size_t fog = renderer.find("wmoRenderer->interiorFogAt(camera->getPosition())");
    const size_t pass = renderer.find("wmoRenderer->updateInteriorPass(");
    REQUIRE(ground != std::string::npos);
    REQUIRE(fog != std::string::npos);
    REQUIRE(pass != std::string::npos);
    CHECK(ground < fog);
    CHECK(ground < pass);
}

// Two sky models both partly up - the band at a zone border where one fades
// in over the other - are drawn by the client one after the other in their
// slots' order, each whole. Both stand at the camera, so the blended pass's
// back-to-front sort left them in the order they were first made, and the
// layer that should lie over the other could lie under it.
TEST_CASE("sky models partly up are drawn in their slots' order", "[sky][skybox]") {
    using wowee::rendering::m2BlendedDrawsBefore;
    // Sky renderer: the slot decides, whatever the (tied) distance says.
    CHECK(m2BlendedDrawsBefore(true, 0.0f, 0, 0.0f, 1));
    CHECK_FALSE(m2BlendedDrawsBefore(true, 0.0f, 1, 0.0f, 0));
    CHECK(m2BlendedDrawsBefore(true, 0.0f, 0, 5.0f, 1));
    // Same slot (a model's own layers among themselves) and every other
    // renderer: back to front.
    CHECK(m2BlendedDrawsBefore(true, 9.0f, 2, 4.0f, 2));
    CHECK(m2BlendedDrawsBefore(false, 9.0f, 1, 4.0f, 0));
    CHECK_FALSE(m2BlendedDrawsBefore(false, 4.0f, 0, 9.0f, 1));
    // The renderer hands each layer its slot and the blended pass sorts by it.
    const std::string renderer = wowee::test::slurp("src/rendering/renderer.cpp");
    CHECK(renderer.find("setInstanceSkyOrder(it->instanceId, static_cast<uint32_t>(slot))") != std::string::npos);
    const std::string pass = wowee::test::slurp("src/rendering/m2_renderer_render.cpp");
    CHECK(pass.find("m2BlendedDrawsBefore(skyMode_, a.distSq, instances[a.index].skyOrder") != std::string::npos);
}
