// /timewarp: the drawn time of day run through in-game days in a few seconds.
#include <catch_amalgamated.hpp>
#include "rendering/time_warp.hpp"

using namespace wowee::rendering::time_warp;

TEST_CASE("/timewarp takes the real time and the in-game days, both optional", "[time_warp]") {
    auto a = parse("");
    REQUIRE(a);
    CHECK(a->seconds == 5.0f);
    CHECK(a->days == 1.0f);
    a = parse("10");
    REQUIRE(a);
    CHECK(a->seconds == 10.0f);
    CHECK(a->days == 1.0f);
    a = parse("  2.5s   3d ");
    REQUIRE(a);
    CHECK(a->seconds == 2.5f);
    CHECK(a->days == 3.0f);
    a = parse("20 0.5");
    REQUIRE(a);
    CHECK(a->days == 0.5f);
    CHECK_FALSE(parse("0"));
    CHECK_FALSE(parse("-5"));
    CHECK_FALSE(parse("5 0"));
    CHECK_FALSE(parse("abc"));
    CHECK_FALSE(parse("5 1 2"));
    CHECK_FALSE(parse("5d"));
    CHECK_FALSE(parse("3601"));
    CHECK_FALSE(parse("5 366"));
    CHECK_FALSE(parse("nan"));
}

TEST_CASE("/timewarp runs evenly from the hour drawn and ends on it after whole days", "[time_warp]") {
    const Warp w = start(18.0f, Args{5.0f, 1.0f});
    CHECK(hoursAt(w, 0.0f) == Catch::Approx(18.0f));
    // A day in five seconds: 4.8 hours a second, past midnight on the way.
    CHECK(hoursAt(w, 1.0f) == Catch::Approx(22.8f));
    CHECK(hoursAt(w, 2.5f) == Catch::Approx(6.0f));
    CHECK(hoursAt(w, 4.999f) == Catch::Approx(18.0f).margin(0.01f));
    CHECK_FALSE(finished(w, 4.9f));
    CHECK(finished(w, 5.0f));
    // Held at the end, never past it.
    CHECK(hoursAt(w, 50.0f) == Catch::Approx(18.0f).margin(1e-4f));

    // Three days in ten seconds: each day in a third of the time.
    const Warp three = start(6.0f, Args{10.0f, 3.0f});
    CHECK(hoursAt(three, 10.0f / 3.0f) == Catch::Approx(6.0f).margin(1e-3f));
    CHECK(hoursAt(three, 10.0f / 6.0f) == Catch::Approx(18.0f).margin(1e-3f));

    // Half a day ends twelve hours on.
    CHECK(hoursAt(start(9.0f, Args{5.0f, 0.5f}), 5.0f) == Catch::Approx(21.0f));
    // A year's warp stays exact.
    CHECK(hoursAt(start(0.0f, Args{3600.0f, 365.0f}), 1800.0f) == Catch::Approx(12.0f).margin(0.01f));
    // The start hour comes in wrapped.
    CHECK(start(25.0f, Args{}).startHours == Catch::Approx(1.0f));
}
