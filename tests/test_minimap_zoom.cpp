// The minimap's zoom levels as the client has them (0x007f3b60, 0x007f3ae0,
// 0x007f3b90, 0x00a41e04, 0x00a41e1c).
#include <catch_amalgamated.hpp>

#include "rendering/minimap_zoom.hpp"

#include <string>
#include <unordered_map>
#include <vector>

namespace mz = wowee::rendering::minimap_zoom;

TEST_CASE("six levels, starting at 3", "[minimap_zoom]") {
    CHECK(mz::kLevels == 6);
    CHECK(mz::kDefaultLevel == 3);
}

TEST_CASE("outdoors the map reaches half its width in chunks", "[minimap_zoom]") {
    CHECK(mz::radius(0) == Catch::Approx(233.33333f));
    CHECK(mz::radius(1) == Catch::Approx(200.0f));
    CHECK(mz::radius(2) == Catch::Approx(166.66667f));
    CHECK(mz::radius(3) == Catch::Approx(133.33333f));
    CHECK(mz::radius(4) == Catch::Approx(100.0f));
    CHECK(mz::radius(5) == Catch::Approx(66.66667f));
}

TEST_CASE("indoors the levels read their own table", "[minimap_zoom]") {
    CHECK(mz::radius(0, true) == 150.0f);
    CHECK(mz::radius(3, true) == 60.0f);
    CHECK(mz::radius(5, true) == 25.0f);
}

TEST_CASE("a level past 4, or below 0, is kept as 5", "[minimap_zoom]") {
    CHECK(mz::clampLevel(0) == 0);
    CHECK(mz::clampLevel(4) == 4);
    CHECK(mz::clampLevel(5) == 5);
    CHECK(mz::clampLevel(9) == 5);
    CHECK(mz::clampLevel(-1) == 5);
}

namespace {
// The frame's side of it, as the widget keeps it.
struct Frame {
    int level = mz::kDefaultLevel;
    bool indoors = false;
    mz::FrameZoom zoom() { return {level, indoors}; }
};
}  // namespace

TEST_CASE("a /reload indoors keeps the indoor level, with no event of the frame's own (T368)", "[minimap_zoom]") {
    // Gryshka's inn: inside 4, outside 3; the map stays indoors across it.
    bool wasIndoors = true;
    // The frame made anew by the /reload knows neither level nor map; the
    // entry's MINIMAP_UPDATE_ZOOM was said already (0x007f6730), so the frame
    // only follows (0x007f5ba0 says 0xa9 only when the map goes in or out).
    Frame f;
    CHECK_FALSE(mz::syncFrame(f.zoom(), wasIndoors, true, 4));
    CHECK(f.level == 4);  // GetZoom: the indoor level
    CHECK(f.indoors);
    CHECK_FALSE(mz::syncFrame(f.zoom(), wasIndoors, true, 4));
    // Out: the outdoor map's level, and the event.
    CHECK(mz::syncFrame(f.zoom(), wasIndoors, false, 3));
    CHECK(f.level == 3);
    CHECK_FALSE(f.indoors);
}

TEST_CASE("a login indoors says the swap once, as the indoor state starts outside (0x007f5ba0)", "[minimap_zoom]") {
    bool wasIndoors = false;  // DAT_00d39434 starts at 0
    Frame f;
    CHECK(mz::syncFrame(f.zoom(), wasIndoors, true, 2));
    CHECK(f.level == 2);
    CHECK_FALSE(mz::syncFrame(f.zoom(), wasIndoors, true, 2));
}

TEST_CASE("a login outdoors says nothing after the entry's event", "[minimap_zoom]") {
    bool wasIndoors = false;
    Frame f;
    CHECK_FALSE(mz::syncFrame(f.zoom(), wasIndoors, false, 1));
    CHECK(f.level == 1);
}

TEST_CASE("the frame takes the map's level, never the other way (V458)", "[minimap_zoom]") {
    // Minimap:SetZoom sets the map's level in use itself (0x007f3ae0); the
    // frame only follows it, so a level it still holds from the other map
    // never moves this one.
    bool wasIndoors = false;
    Frame f;
    f.level = 4;  // left from the inn
    CHECK_FALSE(mz::syncFrame(f.zoom(), wasIndoors, false, 5));  // the outdoor map, at 5
    CHECK(f.level == 5);
    // Into the inn and out again: each map keeps its own.
    CHECK(mz::syncFrame(f.zoom(), wasIndoors, true, 4));
    CHECK(f.level == 4);
    CHECK(mz::syncFrame(f.zoom(), wasIndoors, false, 5));
    CHECK(f.level == 5);
}

TEST_CASE("an entry's indoor state waits for the world around the player (V812 (a))", "[minimap_zoom]") {
    double since = -1.0;
    // Loading, or settling behind the loading screen: the place is not known.
    CHECK_FALSE(mz::releaseEntryHold(false, false, true, 1.0, since));
    CHECK(since < 0.0);
    // Known, but the player's building not yet in and tiles still coming.
    CHECK_FALSE(mz::releaseEntryHold(true, false, true, 2.0, since));
    CHECK(since == 2.0);
    CHECK_FALSE(mz::releaseEntryHold(true, false, true, 5.0, since));
    // Linked to its group: judged now, inside again - no flip.
    CHECK(mz::releaseEntryHold(true, true, true, 5.5, since));
    // Outdoors: once no tile is left to come.
    double out = -1.0;
    CHECK(mz::releaseEntryHold(true, false, false, 3.0, out));
    // Tiles that never stop coming: at most kEntryHoldSeconds after the place.
    double slow = -1.0;
    CHECK_FALSE(mz::releaseEntryHold(true, false, true, 10.0, slow));
    CHECK_FALSE(mz::releaseEntryHold(true, false, true, 19.0, slow));
    CHECK(mz::releaseEntryHold(true, false, true, 10.0 + mz::kEntryHoldSeconds, slow));

    // Inside -> inside: the frame sees no change while held, nor after.
    bool wasIndoors = true;
    Frame f;
    CHECK_FALSE(mz::syncFrame(f.zoom(), wasIndoors, true, 2));   // held
    CHECK_FALSE(mz::syncFrame(f.zoom(), wasIndoors, true, 2));   // judged inside
}

TEST_CASE("a config from before T348 gives its levels to the client's names (V469)", "[minimap_zoom]") {
    // The tester's config held wowee_minimapinsidezoom=5 and
    // wowee_minimapzoom=0: the maps opened at 5 and 0 while GetCVar answered
    // "3" for both. Now the client's names take them.
    std::unordered_map<std::string, std::string> store{
        {"wowee_minimapinsidezoom", "5"}, {"wowee_minimapzoom", "0"}};
    std::vector<std::string> told;
    mz::adoptLegacyLevels(store, [&](const char* name, const std::string&) { told.push_back(name); });
    CHECK(store["minimapinsidezoom"] == "5");
    CHECK(store["minimapzoom"] == "0");
    CHECK(told.size() == 2);
    // A level already under the client's name is the one that counts.
    std::unordered_map<std::string, std::string> both{
        {"wowee_minimapzoom", "0"}, {"minimapzoom", "2"}};
    mz::adoptLegacyLevels(both, [](const char*, const std::string&) {});
    CHECK(both["minimapzoom"] == "2");
    CHECK(both.count("minimapinsidezoom") == 0);
}
