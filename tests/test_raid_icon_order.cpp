// The raid icons over the names drawn farthest first, so of two that overlap
// the nearer lies on top, as the client's draw list has them; laid out by the
// units nearest first, the farther one used to cover the nearer.
#include <catch_amalgamated.hpp>

#include <string>

#include "test_support.hpp"

TEST_CASE("raid icons are kept and drawn farthest first after the names", "[raid_icon_order]") {
    const std::string n = wowee::test::slurp("src/ui/game_screen_names.cpp");
    REQUIRE_FALSE(n.empty());
    const size_t kept = n.find("raidIconJobs.push_back(");
    const size_t sorted = n.find("return a.distance > b.distance; });", kept);
    const size_t drawn = n.find("for (const RaidIconJob& icon : raidIconJobs) {", sorted);
    REQUIRE(kept != std::string::npos);
    REQUIRE(sorted != std::string::npos);
    REQUIRE(drawn != std::string::npos);
    // Not drawn where each unit's name is laid out any more.
    const size_t loopEnd = n.find("// The raid icons, farthest first");
    REQUIRE(loopEnd != std::string::npos);
    const size_t firstDraw = n.find("AddImage((ImTextureID)(uintptr_t)");
    CHECK(firstDraw > loopEnd);
    // Still faded in from the camera.
    CHECK(n.find(".alpha = un::raidIconAlpha(distance),") != std::string::npos);
}

TEST_CASE("a raid icon stands a text line over the name, on the anchor without one", "[raid_icon_order]") {
    const std::string n = wowee::test::slurp("src/ui/game_screen_names.cpp");
    REQUIRE_FALSE(n.empty());
    // Its bottom one text height (px) over the name's block, not on it.
    CHECK(n.find("keepRaidIcon(guid, anchor, *at, clipW, at->y - size.y - px);") != std::string::npos);
    CHECK(n.find("const float top = at->y - size.y - iconPx;") == std::string::npos);
    // With the name off it still shows, on the anchor: for the player's own
    // unit and for the others without a plate.
    CHECK(n.find("if (un::ownNameShown(nameMask)) drawOverheadName(place, *entityPtr, *unit, true);\n"
                 "            else raidIconOnly(place);") != std::string::npos);
    CHECK(n.find("if (un::nameShown(facts, nameMask, isTarget, false)) drawOverheadName(place, *entityPtr, *unit, isPlayer);\n"
                 "            else raidIconOnly(place);") != std::string::npos);
    CHECK(n.find("keepRaidIcon(place.guid, anchor, *at, clipW, at->y);") != std::string::npos);
}
