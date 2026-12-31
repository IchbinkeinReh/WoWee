// The names over heads keep their fixed colours under the eye adaptation's
// exposure (eye_fixed_colour.hpp): drawn as colour / exposure, scaled by it
// after. The colours are the 3.3.5a client's name table.
#include <catch_amalgamated.hpp>

#include <array>
#include <cmath>
#include <string>

#include "rendering/eye_fixed_colour.hpp"
#include "test_support.hpp"

using wowee::rendering::eye_fixed_colour::underExposure;
using Rgb = std::array<uint8_t, 3>;

namespace {
Rgb shown(const Rgb& c, float exposure) {
    const Rgb d = underExposure(c, exposure);
    Rgb out{};
    for (int i = 0; i < 3; ++i) out[i] = static_cast<uint8_t>(std::lround(std::min(255.0f, d[i] * exposure)));
    return out;
}
bool near(const Rgb& a, const Rgb& b, int tol) {
    for (int i = 0; i < 3; ++i)
        if (std::abs(int(a[i]) - int(b[i])) > tol) return false;
    return true;
}
}  // namespace

TEST_CASE("a dead unit's grey name stays grey in a dark room", "[eye_fixed_colour]") {
    // Brightening 100 %: up to twice; the grey came out white (254).
    CHECK(underExposure({127, 127, 127}, 2.0f) == Rgb{64, 64, 64});
    CHECK(near(shown({127, 127, 127}, 2.0f), {127, 127, 127}, 1));
    // The group's and the own side's blues, at the Undercity exposure.
    CHECK(near(shown({96, 96, 255}, 1.37f), {96, 96, 255}, 1));
    CHECK(near(shown({170, 170, 255}, 1.37f), {170, 170, 255}, 1));
}

TEST_CASE("no exposure leaves the colour as it is", "[eye_fixed_colour]") {
    CHECK(underExposure({127, 127, 127}, 1.0f) == Rgb{127, 127, 127});
    CHECK(underExposure({127, 127, 127}, 0.0f) == Rgb{127, 127, 127});
    CHECK(underExposure({127, 127, 127}, std::nanf("")) == Rgb{127, 127, 127});
}

TEST_CASE("under a darkening exposure the colour keeps its hue", "[eye_fixed_colour]") {
    // Raised channel by channel, the blue held at full and the rest raised,
    // the own side's blue came out grey.
    const Rgb blue = underExposure({96, 96, 255}, 0.57f);
    CHECK(blue == Rgb{96, 96, 255});
    CHECK(near(shown({100, 100, 100}, 0.8f), {100, 100, 100}, 1));
    CHECK(underExposure({200, 100, 50}, 0.5f) == Rgb{255, 128, 64});
}

TEST_CASE("only the names under the liquid are laid out under the exposure", "[eye_fixed_colour]") {
    // The rest are given back over the exposure from the frame before it;
    // divided, they would come out darkened or brightened the other way.
    const std::string names = wowee::test::slurp("src/ui/game_screen_names.cpp");
    REQUIRE_FALSE(names.empty());
    CHECK(names.find("appRenderer->eyeCompositeExposure()") != std::string::npos);
    CHECK(names.find("job.beforeLiquid ? eyeExposure : 1.0f") != std::string::npos);
    CHECK(names.find("const ImU32 colour = pass < 4 ? shadow : nameColour;") != std::string::npos);
}

namespace {
size_t at(const std::string& text, const std::string& what, size_t from = 0) {
    const size_t p = text.find(what, from);
    REQUIRE(p != std::string::npos);
    return p;
}
}  // namespace

TEST_CASE("the names are given back over the eye's exposure", "[eye_fixed_colour]") {
    // Divided by the exposure, a name could not be raised past a full
    // channel: in a bright place, the exposure under one, it came out dark.
    // Drawn again in its bare colour, it lost the glow over it and jumped
    // where the exposure reached one and the composite stopped.
    const std::string renderer = wowee::test::slurp("src/rendering/renderer.cpp");
    REQUIRE_FALSE(renderer.empty());
    // In the frame's overlay pass, right after the composite, with the depth
    // the composite held readable for it...
    const size_t composite = at(renderer, "eyeAdaptation_->composite(currentCmd, vkCtx->getCurrentFrame());");
    const size_t redraw = at(renderer, "worldText_->renderOverExposure(", composite);
    CHECK(redraw - composite < 1600);
    const size_t before = at(renderer, "eyeAdaptation_->frameBeforeView(vkCtx->getCurrentFrame())", redraw);
    CHECK(before - redraw < 600);
    CHECK(renderer.find("worldText_ != nullptr && camera != nullptr);") < composite);
    // ...and the depth put back once the interface's pass has ended.
    const size_t imgui = at(renderer, "ImGui_ImplVulkan_RenderDrawData(");
    const size_t release = at(renderer, "eyeAdaptation_->releaseDepth(currentCmd);", imgui);
    CHECK(release > redraw);
    // Not into the frame generation's frame without the names.
    const std::string frameGen = wowee::test::slurp("src/rendering/renderer_frame_generation.cpp");
    REQUIRE_FALSE(frameGen.empty());
    CHECK(frameGen.find("renderOverExposure") == std::string::npos);
    // The depth may be multisampled and left unresolved.
    const std::string variants = wowee::test::slurp("cmake/shader_variants.txt");
    const bool restoreLine =
        variants.find("world_text_overlay.frag.glsl|world_text_restore.frag.spv|-DWORLD_TEXT_RESTORE\n") !=
            std::string::npos ||
        variants.find("world_text_overlay.frag.glsl|world_text_restore.frag.spv|-DWORLD_TEXT_RESTORE\r\n") !=
            std::string::npos;
    CHECK(restoreLine);
    CHECK(variants.find("world_text_overlay.frag.glsl|world_text_restore_ms.frag.spv|-DWORLD_TEXT_RESTORE "
                        "-DWORLD_TEXT_MSAA") != std::string::npos);
    // The pixel from the frame before, by the text's coverage.
    const std::string shader = wowee::test::slurp("assets/shaders/world_text_overlay.frag.glsl");
    CHECK(shader.find("outColor = vec4(texelFetch(uFrameBefore, ivec2(gl_FragCoord.xy), 0).rgb, c.a);") !=
          std::string::npos);
    const std::string text = wowee::test::slurp("src/rendering/world_text_renderer.cpp");
    CHECK(text.find("noteDrawnAfterLiquid(staged.first, staged.count, fontTexture);") != std::string::npos);
}
