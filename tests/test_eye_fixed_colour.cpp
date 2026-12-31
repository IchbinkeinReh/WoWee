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

TEST_CASE("the names are laid out in their colour under the exposure", "[eye_fixed_colour]") {
    const std::string names = wowee::test::slurp("src/ui/game_screen_names.cpp");
    REQUIRE_FALSE(names.empty());
    CHECK(names.find("appRenderer->eyeCompositeExposure()") != std::string::npos);
    CHECK(names.find("const ImU32 colour = pass < 4 ? shadow : nameColour;") != std::string::npos);
}
