// The weather in the reactive mask a temporal upscaler reads: rain streaks,
// their splashes, snow and sand move with no motion vectors of their own, so
// without it FSR and XeSS took a streak for flicker and blended it away.
#include <catch_amalgamated.hpp>

#include <string>

#include "test_support.hpp"

TEST_CASE("the weather draws its share of the reactive mask in the motion pass", "[weather_reactive]") {
    const std::string r = wowee::test::slurp("src/rendering/renderer.cpp");
    REQUIRE_FALSE(r.empty());
    const size_t recorder = r.find("motionVectors().setRecorder(");
    REQUIRE(recorder != std::string::npos);
    const size_t end = r.find("});", recorder);
    const size_t call = r.find("weather->recordReactive(ctx);", recorder);
    REQUIRE(call != std::string::npos);
    CHECK(call < end);
}

TEST_CASE("the weather's reactive pipelines are the picture's shapes into the mask", "[weather_reactive]") {
    const std::string w = wowee::test::slurp("src/rendering/weather.cpp");
    REQUIRE_FALSE(w.empty());
    CHECK(w.find("\"assets/shaders/weather_streak.vert.spv\", \"assets/shaders/weather_reactive.frag.spv\"") !=
          std::string::npos);
    CHECK(w.find("\"assets/shaders/weather_splash.vert.spv\", \"assets/shaders/weather_reactive.frag.spv\"") !=
          std::string::npos);
    CHECK(w.find("\"assets/shaders/weather_point.vert.spv\", \"assets/shaders/weather_point_reactive.frag.spv\"") !=
          std::string::npos);
    CHECK(w.find(".setColorBlendAttachments(motionReactiveBlends())") != std::string::npos);
    // The same packets and effects as the picture.
    CHECK(w.find("drawEffect(ctx.cmd, ctx.perFrameSet, streakReactivePipeline_, splashReactivePipeline_, "
                 "pointReactivePipeline_);") != std::string::npos);
    CHECK(w.find("drawEffect(cmd, perFrameSet, streakPipeline_, splashPipeline_, pointPipeline_);") !=
          std::string::npos);
}

TEST_CASE("the reactive shaders write the mask's attachment and hide the dead drops", "[weather_reactive]") {
    const std::string rain = wowee::test::slurp("assets/shaders/weather_reactive.frag.glsl");
    const std::string pts = wowee::test::slurp("assets/shaders/weather_point_reactive.frag.glsl");
    REQUIRE_FALSE(rain.empty());
    REQUIRE_FALSE(pts.empty());
    for (const std::string* s : {&rain, &pts}) {
        CHECK(s->find("layout(location = 1) out float outReactive;") != std::string::npos);
        CHECK(s->find("if (c.a < 1.0 / 255.0) discard;") != std::string::npos);
        CHECK(s->find("* 0.9;") != std::string::npos);
    }
}
