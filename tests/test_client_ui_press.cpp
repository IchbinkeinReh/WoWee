// T630: a press on one of this client's own windows is that window's to the
// release. The settings window's 'Back to Game' closed the window on the
// release and the interface behind it heard the press and the release - the
// pet bar's Phase Shift was cast.
#include <catch_amalgamated.hpp>

#include "ui/client_ui_press.hpp"

using wowee::ui::ClientUiPresses;

TEST_CASE("A press over a client window never reaches the interface, even once the window is gone", "[input]") {
    ClientUiPresses p;
    // Down over the window.
    REQUIRE_FALSE(p.interfaceSeesDown(0, true, true));
    REQUIRE(p.anyOwned());
    // Held while the window's button is active and the window closes under it.
    REQUIRE_FALSE(p.interfaceSeesDown(0, true, false));
    // Up: the interface saw the button up the whole time, so no click.
    REQUIRE_FALSE(p.interfaceSeesDown(0, false, false));
    REQUIRE_FALSE(p.anyOwned());
    // The next press, over the interface, is the interface's.
    REQUIRE(p.interfaceSeesDown(0, true, false));
    REQUIRE(p.interfaceSeesDown(0, true, true));
    REQUIRE_FALSE(p.interfaceSeesDown(0, false, true));
}

TEST_CASE("Each button keeps its own owner", "[input]") {
    ClientUiPresses p;
    REQUIRE(p.interfaceSeesDown(1, true, false));   // right on a frame
    REQUIRE_FALSE(p.interfaceSeesDown(0, true, true));  // left on a window
    REQUIRE(p.interfaceSeesDown(1, true, true));    // the right press stays the frame's
    REQUIRE_FALSE(p.interfaceSeesDown(0, true, false));
    REQUIRE_FALSE(p.interfaceSeesDown(1, false, false));
    REQUIRE_FALSE(p.interfaceSeesDown(0, false, false));
    REQUIRE_FALSE(p.anyOwned());
}

TEST_CASE("A button out of range is passed through", "[input]") {
    ClientUiPresses p;
    REQUIRE(p.interfaceSeesDown(7, true, true));
    REQUIRE_FALSE(p.interfaceSeesDown(-1, false, true));
}
