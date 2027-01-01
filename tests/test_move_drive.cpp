// Movement from the keyboard by its bindings alone (GitHub issue 1), and from
// everything that is not a keyboard by the controls themselves
// (core/move_drive.hpp).
#include <catch_amalgamated.hpp>

#include "core/move_drive.hpp"
#include "test_support.hpp"

#include <fstream>
#include <regex>
#include <sstream>
#include <string>

using wowee::core::MoveDrive;

TEST_CASE("each source holds its own controls", "[move_drive]") {
    MoveDrive d;
    d.hold(MoveDrive::Pad, MoveDrive::kForward, true);
    d.hold(MoveDrive::Touch, MoveDrive::kForward, true);
    // The stick at rest does not let go of the pad's forward.
    d.hold(MoveDrive::Touch, MoveDrive::kForward, false);
    CHECK(d.held(MoveDrive::kForward));
    d.hold(MoveDrive::Pad, MoveDrive::kForward, false);
    CHECK_FALSE(d.held(MoveDrive::kForward));

    d.hold(MoveDrive::Tool, MoveDrive::kStrafeLeft | MoveDrive::kTurnRight, true);
    CHECK(d.held() == (MoveDrive::kStrafeLeft | MoveDrive::kTurnRight));
    d.release(MoveDrive::Tool);
    CHECK(d.held() == 0);
}

TEST_CASE("jump, sit and autorun go on the press, once", "[move_drive]") {
    MoveDrive d;
    d.hold(MoveDrive::Pad, MoveDrive::kAscend, true);
    CHECK(d.takeJump());
    CHECK_FALSE(d.takeJump());
    // Held on by a second source: no second jump.
    d.hold(MoveDrive::Touch, MoveDrive::kAscend, true);
    CHECK_FALSE(d.takeJump());
    d.hold(MoveDrive::Pad, MoveDrive::kAscend, false);
    d.hold(MoveDrive::Touch, MoveDrive::kAscend, false);
    d.hold(MoveDrive::Touch, MoveDrive::kAscend, true);
    CHECK(d.takeJump());

    d.hold(MoveDrive::Pad, MoveDrive::kDescend, true);
    CHECK(d.takeSitStand());
    CHECK(d.held(MoveDrive::kDescend));
    d.hold(MoveDrive::Pad, MoveDrive::kAutoRun, true);
    CHECK(d.takeAutoRun());
    CHECK_FALSE(d.takeAutoRun());

    d.releaseAll();
    CHECK(d.held() == 0);
    CHECK_FALSE(d.takeJump());
}

TEST_CASE("the schemes written as keys name the controls", "[move_drive]") {
    CHECK(MoveDrive::controlForDefaultKey(SDL_SCANCODE_W) == MoveDrive::kForward);
    CHECK(MoveDrive::controlForDefaultKey(SDL_SCANCODE_S) == MoveDrive::kBackward);
    CHECK(MoveDrive::controlForDefaultKey(SDL_SCANCODE_A) == MoveDrive::kTurnLeft);
    CHECK(MoveDrive::controlForDefaultKey(SDL_SCANCODE_D) == MoveDrive::kTurnRight);
    CHECK(MoveDrive::controlForDefaultKey(SDL_SCANCODE_Q) == MoveDrive::kStrafeLeft);
    CHECK(MoveDrive::controlForDefaultKey(SDL_SCANCODE_E) == MoveDrive::kStrafeRight);
    CHECK(MoveDrive::controlForDefaultKey(SDL_SCANCODE_SPACE) == MoveDrive::kAscend);
    CHECK(MoveDrive::controlForDefaultKey(SDL_SCANCODE_X) == MoveDrive::kDescend);
    CHECK(MoveDrive::controlForDefaultKey(SDL_SCANCODE_NUMLOCKCLEAR) == MoveDrive::kAutoRun);
    CHECK(MoveDrive::controlForDefaultKey(SDL_SCANCODE_1) == 0);
    CHECK(MoveDrive::controlForDefaultKey(SDL_SCANCODE_TAB) == 0);
}

namespace {
std::string sourceText(const char* path) {
    std::ifstream in(std::string(WOWEE_SOURCE_DIR) + "/" + path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}
}  // namespace

// GitHub issue 1: the figure moved on W, S, A, D, Q, E, Space, X, the arrows,
// NumLock and the backquote whatever they were bound to, as well as on the
// keys bound. S bound to forward stood still (forward and back at once), A
// bound to strafe turned as well.
TEST_CASE("no key moves the figure for what it is, only for what it is bound to", "[move_drive]") {
    const std::regex fixedKey(
        R"(isKey(Just)?Pressed\(\s*SDL_SCANCODE_(W|S|A|D|Q|E|SPACE|X|UP|DOWN|LEFT|RIGHT|NUMLOCKCLEAR|GRAVE)\s*\))");
    for (const char* path : {"src/rendering/camera_controller.cpp", "src/mcp/tools_move.cpp", "src/mcp/walk.cpp",
                             "src/mcp/hands.cpp"}) {
        INFO(path);
        const std::string text = sourceText(path);
        REQUIRE_FALSE(text.empty());
        CHECK_FALSE(std::regex_search(text, fixedKey));
    }
    // The MCP server's walking holds controls, not keys the player may have
    // bound to something else.
    const std::regex movementKeyHeld(R"(SDL_SCANCODE_(W|S|A|D|Q|E|SPACE|X)\b)");
    for (const char* path : {"src/mcp/tools_move.cpp", "src/mcp/walk.cpp", "src/mcp/hands.cpp"}) {
        INFO(path);
        CHECK_FALSE(std::regex_search(sourceText(path), movementKeyHeld));
    }
    // Nor does the on-screen stick or the pad hold a movement key.
    const std::regex virtualMoveKey(R"(setVirtualKey\(\s*SDL_SCANCODE_(W|S|A|D|Q|E|SPACE|X)\b)");
    for (const char* path : {"src/ui/touch_controls.cpp", "src/ui/gamepad_controls.cpp", "src/vr/vr_runtime.cpp"}) {
        INFO(path);
        CHECK_FALSE(std::regex_search(sourceText(path), virtualMoveKey));
    }
}
