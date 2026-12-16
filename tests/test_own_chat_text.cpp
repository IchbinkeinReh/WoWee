// This client's own chat and system lines: German for a deDE client,
// English for any other locale.
#include <catch_amalgamated.hpp>

#include "ui/chat/own_chat_text.hpp"

#include <cstring>
#include <string>

using namespace wowee::ui;

namespace {

int placeholders(const std::string& s) {
    int n = 0;
    for (std::size_t at = s.find("{}"); at != std::string::npos; at = s.find("{}", at + 2)) ++n;
    return n;
}

bool hasGermanLetter(const std::string& s) {
    for (const char* u : {"ä", "ö", "ü", "Ä", "Ö", "Ü", "ß"}) {
        if (s.find(u) != std::string::npos) return true;
    }
    return false;
}

}  // namespace

TEST_CASE("deDE gets the German lines, every other locale the English", "[own_chat_text]") {
    CHECK(chatLocaleGerman("deDE"));
    for (const char* other : {"enUS", "enGB", "frFR", "esES", "ruRU", "koKR", "zhCN", "", "dede"}) {
        CHECK_FALSE(chatLocaleGerman(other));
    }
}

TEST_CASE("every line has both languages, in the enum's order", "[own_chat_text]") {
    const auto count = static_cast<std::size_t>(ChatText::Count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto id = static_cast<ChatText>(i);
        INFO("row " << i);
        CHECK(chatTextRowId(i) == id);
        const std::string en = chatText(id, false);
        const std::string de = chatText(id, true);
        CHECK_FALSE(en.empty());
        CHECK_FALSE(de.empty());
        CHECK(en != de);
        // The English carries no German letters; both take the same arguments.
        CHECK_FALSE(hasGermanLetter(en));
        CHECK(placeholders(en) == placeholders(de));
    }
}

TEST_CASE("the known replies read in both languages", "[own_chat_text]") {
    CHECK(std::string(chatText(ChatText::AddonNotReady, true)) == "Addon-System nicht bereit.");
    CHECK(std::string(chatText(ChatText::AddonNotReady, false)) == "Addon system not ready.");
    CHECK(std::string(chatText(ChatText::FrameXmlCheckLogged, true)) == "FrameXML-Prüfung ins Log geschrieben.");
    CHECK(std::string(chatText(ChatText::FrameXmlCheckLogged, false)) == "FrameXML check written to the log.");
    CHECK(std::string(chatText(ChatText::ProfileOff, true)) == "Bildzeitmessung: aus.");
    CHECK(std::string(chatText(ChatText::ProfileOff, false)) == "Frame timing: off.");
    CHECK(std::string(chatText(ChatText::AblateRunning, true)) == "Pass-Abschaltung: es läuft schon eine.");
    CHECK(std::string(chatText(ChatText::AblateRunning, false)) == "Pass ablation: one is already running.");
    CHECK(std::string(chatText(ChatText::TransportNone, true)) == "Ihr seid auf keinem Transport.");
    CHECK(std::string(chatText(ChatText::TransportNone, false)) == "You are not on a transport.");
}

TEST_CASE("arguments go into the line in order", "[own_chat_text]") {
    CHECK(chatFormat(ChatText::MaxOutQueued, true, {"7", "wotlk"}) ==
          "Max Out: 7 Befehle eingereiht (wotlk). Der Server entscheidet, ob Ihr sie ausführen dürft.");
    CHECK(chatFormat(ChatText::MaxOutQueued, false, {"7", "wotlk"}) ==
          "Max Out: 7 commands queued (wotlk). The server decides whether you may run them.");
    CHECK(chatFormat(ChatText::ZoneIn, true, {"Unterstadt"}) == "Ihr seid in: Unterstadt");
    CHECK(chatFormat(ChatText::ZoneIn, false, {"Undercity"}) == "You are in: Undercity");
    CHECK(chatFormat(ChatText::UsagePlayer, false, {"/ginvite"}) == "Usage: /ginvite <player>");
    CHECK(chatFormat(ChatText::UsagePlayer, true, {"/ginvite"}) == "Aufruf: /ginvite <Spieler>");
    // An argument holding braces is put in as it is, not read again.
    CHECK(chatFormat(ChatText::ProfileError, false, {"{}"}) == "Frame timing: {}");
    // A placeholder with no argument left stays.
    CHECK(chatFormat(ChatText::RecordingAborted, false, {"disk full"}) ==
          "Recording aborted: disk full. What was recorded is saved in {}.");
}

TEST_CASE("the help lists have as many lines in both languages", "[own_chat_text]") {
    for (const ChatHelp which : {ChatHelp::Commands, ChatHelp::Channels, ChatHelp::Macros}) {
        std::size_t en = 0, de = 0;
        const char* const* enLines = chatHelpLines(which, false, en);
        const char* const* deLines = chatHelpLines(which, true, de);
        REQUIRE(enLines);
        REQUIRE(deLines);
        CHECK(en > 0);
        CHECK(en == de);
        CHECK(std::strcmp(enLines[0], deLines[0]) != 0);
        for (std::size_t i = 0; i < en; ++i) CHECK_FALSE(hasGermanLetter(enLines[i]));
    }
}
