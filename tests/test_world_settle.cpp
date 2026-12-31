// When the loading screen kept over the world's first frames may go.
#include <catch_amalgamated.hpp>

#include "core/world_settle.hpp"
#include "test_support.hpp"

#include <string>

using namespace wowee::core::world_settle;

TEST_CASE("the loading screen stays until the frames settle", "[world_settle]") {
    CHECK(verdict(0.0f, 0) == nullptr);
    CHECK(verdict(2.0f, kCalmFramesNeeded - 1) == nullptr);
    CHECK(verdict(2.0f, kCalmFramesNeeded) != nullptr);
}

TEST_CASE("a lucky early run of frames is not settled", "[world_settle]") {
    CHECK(verdict(kMinSeconds * 0.5f, kCalmFramesNeeded * 3) == nullptr);
}

TEST_CASE("the screen goes at the cap whatever the frames do", "[world_settle]") {
    CHECK(verdict(kMaxSeconds, 0) != nullptr);
    CHECK(verdict(kMaxSeconds - 0.01f, 0) == nullptr);
}

TEST_CASE("the screen waits for what the world is drawn with", "[world_settle]") {
    // The traced water's pipeline compiles beside the frames: calm ones are
    // not the settled world's yet.
    CHECK(verdict(2.0f, kCalmFramesNeeded, true) == nullptr);
    CHECK(verdict(kMaxSeconds, 0, true) == nullptr);
    CHECK(verdict(kMaxCompileSeconds, 0, true) != nullptr);
}

// The first entry's interface (FrameXML, the AddOns and the login's events to
// them) took most of a second with no frame, and the world's first frame
// behind the loading screen followed at once with its own first-time work:
// together 1.5 to 1.75 s without a frame, reported as a stall and answered by
// letting the mouse go. The loading screen is drawn once between the two.
TEST_CASE("the first entry draws the loading screen between the interface and the first frame",
          "[world_settle]") {
    const std::string loader = wowee::test::slurp("src/core/world_loader.cpp");
    REQUIRE_FALSE(loader.empty());
    const size_t first = loader.find("if (addonManager_ && !app_.addonsLoaded_) {");
    REQUIRE(first != std::string::npos);
    const size_t later = loader.find("} else if (addonManager_ && app_.addonsLoaded_) {", first);
    REQUIRE(later != std::string::npos);
    const std::string firstEntry = loader.substr(first, later - first);
    const size_t loaded = firstEntry.find("addonManager_->loadAllAddons();");
    const size_t drawn = firstEntry.find("app_.presentWorldSettleScreen();");
    REQUIRE(loaded != std::string::npos);
    REQUIRE(drawn != std::string::npos);
    CHECK(drawn > firstEntry.find("setInterfaceLoaded(true)"));

    const std::string app = wowee::test::slurp("src/core/application.cpp");
    const size_t def = app.find("void Application::presentWorldSettleScreen() {");
    REQUIRE(def != std::string::npos);
    const std::string body = app.substr(def, app.find("\n}", def) - def);
    CHECK(body.find("beatWatchdog();") != std::string::npos);
    CHECK(body.find("settleScreen_->render();") != std::string::npos);
    CHECK(body.find("swapBuffers();") != std::string::npos);
}
