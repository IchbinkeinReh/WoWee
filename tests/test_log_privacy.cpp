// The home directory, and so the player's account name, kept out of the log.
//
// Reported with a log that had the name redacted by hand from every path in
// it: the data folder, the config and the integrity-hash search all live under
// the home directory, and each was logged in full.
#include "catch_amalgamated.hpp"
#include "core/log_location.hpp"
#include "core/log_privacy.hpp"
#include "core/logger.hpp"
#include "auth/auth_packets.hpp"
#include "auth/srp.hpp"
#include "game/world_packets.hpp"
#include "core/application.hpp"

#include <string>
#include <vector>

namespace wowee::core {
Application* Application::instance = nullptr;
}

using wowee::core::redactAccount;
using wowee::core::redactHome;

TEST_CASE("the account is written as <account>, in any case, as a whole word", "[log_privacy]") {
    CHECK(redactAccount("LuaEngine: saved variables to 'C:\\cfg\\AddOnsSaved\\ZZACCT\\SavedVariables\\A.lua'",
                        "zzacct") ==
          "LuaEngine: saved variables to 'C:\\cfg\\AddOnsSaved\\<account>\\SavedVariables\\A.lua'");
    CHECK(redactAccount("WTF/Account/ZzAcct/bindings-cache.wtf", "ZZACCT") ==
          "WTF/Account/<account>/bindings-cache.wtf");
    CHECK(redactAccount("zzacctx and xzzacct stay", "zzacct") == "zzacctx and xzzacct stay");
    CHECK(redactAccount("a b", "a") == "a b");
}

TEST_CASE("a path under the home directory is written from ~", "[log_privacy]") {
    CHECK(redactHome("manifest.json not found in: /Users/sam/Library/Application Support/Wowee/Data",
                     "/Users/sam") ==
          "manifest.json not found in: ~/Library/Application Support/Wowee/Data");
    CHECK(redactHome("missing: /Users/sam/twmoa_1180/wow.exe). Set", "/Users/sam") ==
          "missing: ~/twmoa_1180/wow.exe). Set");
}

TEST_CASE("every occurrence goes, and the home itself", "[log_privacy]") {
    CHECK(redactHome("/home/sam/a and /home/sam/b", "/home/sam") == "~/a and ~/b");
    CHECK(redactHome("HOME is /home/sam", "/home/sam") == "HOME is ~");
    CHECK(redactHome("'/home/sam'", "/home/sam/") == "'~'");
}

TEST_CASE("a longer name that starts the same is not a match", "[log_privacy]") {
    CHECK(redactHome("/Users/k/Data and /Users/kelsey/Data", "/Users/k") ==
          "~/Data and /Users/kelsey/Data");
    CHECK(redactHome("/home/sam.old/x", "/home/sam") == "/home/sam.old/x");
}

TEST_CASE("no home, or a root home, changes nothing", "[log_privacy]") {
    CHECK(redactHome("/Users/sam/x", "") == "/Users/sam/x");
    CHECK(redactHome("/Users/sam/x", "/") == "/Users/sam/x");
}

TEST_CASE("either separator matches", "[log_privacy]") {
    CHECK(redactHome("C:/Users/Sam/AppData/Local/Wowee", "C:\\Users\\Sam") ==
          "~/AppData/Local/Wowee");
    CHECK(redactHome("C:\\Users\\Sam\\AppData", "C:\\Users\\Sam") == "~\\AppData");
}

// Where the log goes (core/log_location.hpp): never inside an app bundle -
// under LiveContainer an iOS guest .app is writable and wowee.log landed in
// it, where the Files app does not show it.
TEST_CASE("an app bundle logs to the per-user directory", "[log_privacy][log_location]") {
    using wowee::core::logToPerUserDirectory;
    CHECK(logToPerUserDirectory("", true));   // iOS: always
    CHECK(logToPerUserDirectory("/var/mobile/Containers/Data/Application/X/Documents/Applications/wowee.app/wowee", true));
    CHECK(logToPerUserDirectory("/Applications/Wowee.app/Contents/MacOS/wowee", false));
    CHECK(logToPerUserDirectory("/private/var/containers/Bundle/Application/X/wowee.app/wowee", false));
    CHECK_FALSE(logToPerUserDirectory("/home/sam/wowee/build/bin/wowee", false));
    CHECK_FALSE(logToPerUserDirectory("C:/Games/wowee/wowee.exe", false));
}

// Tester 50 (V688 f): 'Building CMSG_AUTH_SESSION for account: <name>' put
// the account name into every client log. Neither login packet, built at
// the most talkative level, names it.
namespace {
std::vector<std::string>& capturedLines() {
    static std::vector<std::string> lines;
    return lines;
}
void captureLine(int, const std::string& message) { capturedLines().push_back(message); }
}  // namespace

TEST_CASE("the login packets never log the account name", "[log_privacy]") {
    auto& logger = wowee::core::Logger::getInstance();
    logger.setLogLevel(wowee::core::LogLevel::DEBUG);
    capturedLines().clear();
    logger.setTap(&captureLine);
    (void)wowee::auth::LogonChallengePacket::build("zzprivacyacct");
    (void)wowee::game::AuthSessionPacket::build(12340, "zzprivacyacct", 1u,
                                                std::vector<uint8_t>(40, 7), 2u);
    logger.setTap(nullptr);
    REQUIRE_FALSE(capturedLines().empty());
    for (const auto& line : capturedLines()) {
        INFO(line);
        CHECK(line.find("ZZPRIVACYACCT") == std::string::npos);
        CHECK(line.find("zzprivacyacct") == std::string::npos);
        // Nor its bytes, as a packet dump would show them.
        CHECK(line.find("5a 5a 50 52 49 56 41 43 59") == std::string::npos);
        CHECK(line.find("5A 5A 50 52 49 56 41 43 59") == std::string::npos);
    }
}

// V689 (b): the SRP set-up named the account at DEBUG, and every line that
// carries it once it is known - a saved-variables path under
// AddOnsSaved\<ACCOUNT>, a login line - is written with it as <account>.
TEST_CASE("the account is out of the SRP lines and every line after the login", "[log_privacy]") {
    auto& logger = wowee::core::Logger::getInstance();
    logger.setLogLevel(wowee::core::LogLevel::DEBUG);
    capturedLines().clear();
    logger.setTap(&captureLine);
    wowee::auth::SRP srp;
    srp.initialize("zzprivacyacct", "not-a-real-password");
    srp.initializeWithHash("zzprivacyacct", std::vector<uint8_t>(20, 1));
    wowee::core::setLogAccountName("zzprivacyacct");
    LOG_INFO("Starting authentication for user (with hash): ", "zzprivacyacct");
    LOG_INFO("LuaEngine: saved variables to 'C:\\cfg\\AddOnsSaved\\ZZPRIVACYACCT\\SavedVariables\\A.lua' (9 bytes)");
    wowee::core::setLogAccountName("");
    logger.setTap(nullptr);
    REQUIRE(capturedLines().size() >= 4);
    for (const auto& line : capturedLines()) {
        INFO(line);
        CHECK(line.find("ZZPRIVACYACCT") == std::string::npos);
        CHECK(line.find("zzprivacyacct") == std::string::npos);
        CHECK(line.find("not-a-real-password") == std::string::npos);
    }
    CHECK(capturedLines().back().find("AddOnsSaved\\<account>\\SavedVariables") != std::string::npos);
}
