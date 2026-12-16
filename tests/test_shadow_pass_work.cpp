// What the shadow pass does with dynamic shadows on and off
// (rendering/shadow_pass_work.hpp). Off used to draw every cascade and its
// casters anyway, for a map no shader read: 3 to 13 ms a frame on a phone.
#include <catch_amalgamated.hpp>

#include "rendering/shadow_pass_work.hpp"

using wowee::rendering::ShadowPassWork;
using wowee::rendering::shadowPassWork;

TEST_CASE("shadows on draw the casters whatever the slot's layout", "[shadow_pass]") {
    CHECK(shadowPassWork(true, true, true) == ShadowPassWork::DrawCasters);
    CHECK(shadowPassWork(true, true, false) == ShadowPassWork::DrawCasters);
}

TEST_CASE("shadows off draw no casters", "[shadow_pass]") {
    for (bool readable : {false, true}) {
        CHECK(shadowPassWork(true, false, readable) != ShadowPassWork::DrawCasters);
    }
}

TEST_CASE("shadows off clear a slot once, then skip the pass", "[shadow_pass]") {
    // Never drawn or just rebuilt: cleared so it can be bound for sampling.
    CHECK(shadowPassWork(true, false, false) == ShadowPassWork::ClearOnly);
    // Readable already: nothing at all is recorded.
    CHECK(shadowPassWork(true, false, true) == ShadowPassWork::None);
}

TEST_CASE("a map that cannot be drawn this frame records nothing", "[shadow_pass]") {
    for (bool on : {false, true}) {
        for (bool readable : {false, true}) {
            CHECK(shadowPassWork(false, on, readable) == ShadowPassWork::None);
        }
    }
}

TEST_CASE("under the ray traced lighting the sun's map holds only the untraced units", "[shadow_pass]") {
    using wowee::rendering::sunMapCasters;
    // T655 (the user's rule, 2026-12-09): traced, the map is drawn for the
    // units the trace does not pose and for nothing else...
    constexpr auto traced = sunMapCasters(true, true);
    CHECK(traced.used);
    CHECK_FALSE(traced.world);
    CHECK(traced.untracedUnitsOnly);
    // ...and holds everything again the frame the tracing stops.
    constexpr auto plain = sunMapCasters(true, false);
    CHECK(plain.used);
    CHECK(plain.world);
    CHECK_FALSE(plain.untracedUnitsOnly);
    // Dynamic shadows off: no map either way.
    CHECK_FALSE(sunMapCasters(false, false).used);
    CHECK_FALSE(sunMapCasters(false, true).used);
    CHECK_FALSE(sunMapCasters(false, true).untracedUnitsOnly);
}
