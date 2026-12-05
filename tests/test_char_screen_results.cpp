// The character screen's results as 12340's ClientConnection reads them
// (0x006b15c0 create, 0x006b1a10 delete, 0x006b2070 login failed).
#include <catch_amalgamated.hpp>

#include "game/char_screen_results.hpp"

#include <string>

using namespace wowee::game::char_screen_results;

TEST_CASE("WotLK: only CHAR_CREATE_SUCCESS creates", "[charscreen]") {
    CHECK(createSucceeded(0x2f, true));
    CHECK_FALSE(createSucceeded(0x2e, true));  // CHAR_CREATE_IN_PROGRESS
    CHECK_FALSE(createSucceeded(0x32, true));  // NAME_IN_USE
    CHECK_FALSE(createSucceeded(0x00, true));
    // Older expansions as before.
    CHECK(createSucceeded(0x2e, false));
    CHECK(createSucceeded(0x2f, false));
}

TEST_CASE("WotLK: only CHAR_DELETE_SUCCESS deletes", "[charscreen]") {
    CHECK(deleteSucceeded(0x47, true));
    CHECK_FALSE(deleteSucceeded(0x00, true));
    CHECK_FALSE(deleteSucceeded(0x46, true));  // IN_PROGRESS
    CHECK_FALSE(deleteSucceeded(0x48, true));  // FAILED
    CHECK(deleteSucceeded(0x00, false));
    CHECK(deleteSucceeded(0x47, false));
}

TEST_CASE("WotLK delete failures name 12340's codes", "[charscreen]") {
    CHECK(deleteFailureText(0x48, true) == "Delete failed.");
    CHECK(deleteFailureText(0x49, true).find("transfer") != std::string::npos);
    CHECK(deleteFailureText(0x4a, true).find("guild leader") != std::string::npos);
    CHECK(deleteFailureText(0x4b, true).find("arena team captain") != std::string::npos);
    // CHAR_CREATE codes are no delete reasons on WotLK.
    CHECK(deleteFailureText(0x31, true) == "Delete failed (server error code 49).");
    CHECK(deleteFailureText(0x3a, true) == "Delete failed (server error code 58).");
    // Older expansions keep their old texts.
    CHECK(deleteFailureText(0x31, false).find("guild leader") != std::string::npos);
}

TEST_CASE("login failed: 1..8 name a result, the rest is CHAR_LOGIN_FAILED", "[charscreen]") {
    CHECK(std::string(loginFailedText(0)) == "Login failed");
    CHECK(std::string(loginFailedText(1)) == "World server is down");
    CHECK(std::string(loginFailedText(4)) == "Login disabled");
    CHECK(std::string(loginFailedText(5)) == "Character not found");
    CHECK(std::string(loginFailedText(8)) == "Locked by the mobile auction house");
    CHECK(std::string(loginFailedText(9)) == "Login failed");
    CHECK(std::string(loginFailedText(255)) == "Login failed");
}
