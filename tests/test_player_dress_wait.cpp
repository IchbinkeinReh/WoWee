// Another player held back until its first dress is on (T661): the
// visible-item fields (0x006de360) dress the model as it is set up.
#include <catch_amalgamated.hpp>

#include "core/player_dress_wait.hpp"

namespace pdw = wowee::core::player_dress_wait;
using pdw::Decision;

TEST_CASE("a player wearing nothing is shown at once", "[player_dress_wait]") {
    CHECK(pdw::decide({.wearsAnything = false}) == Decision::Show);
    CHECK(pdw::decide({.wearsAnything = false, .itemsAsked = true}) == Decision::Show);
}

TEST_CASE("a dressed player waits for its clothes", "[player_dress_wait]") {
    // Made, its dress still in the queue.
    CHECK(pdw::decide({.wearsAnything = true}) == Decision::Hold);
    // An item it wears not known yet: its answer re-dresses it.
    CHECK(pdw::decide({.wearsAnything = true, .itemsAsked = true, .dressApplied = true,
                       .waitedSeconds = 0.5f}) == Decision::Hold);
    CHECK(pdw::decide({.wearsAnything = true, .itemsAsked = true, .waitedSeconds = 1.0f}) == Decision::Hold);
    CHECK_FALSE(pdw::shown(pdw::decide({.wearsAnything = true})));
}

TEST_CASE("a player is shown once its dress is on", "[player_dress_wait]") {
    CHECK(pdw::decide({.wearsAnything = true, .itemsAsked = false, .dressApplied = true,
                       .waitedSeconds = 0.1f}) == Decision::Show);
}

TEST_CASE("no player waits for its clothes for ever", "[player_dress_wait]") {
    CHECK(pdw::decide({.wearsAnything = true, .itemsAsked = true,
                       .waitedSeconds = pdw::kMaxWaitSeconds}) == Decision::ShowTimedOut);
    CHECK(pdw::decide({.wearsAnything = true, .waitedSeconds = pdw::kMaxWaitSeconds + 1.0f}) ==
          Decision::ShowTimedOut);
    CHECK(pdw::shown(Decision::ShowTimedOut));
}
