// What SendChatMessage does to a line before sending it (0x0050d170): the
// %t/%f tokens (0x00577d00) and a drunk speaker's slurring (0x00577f60).
#include <catch_amalgamated.hpp>

#include <string>
#include <vector>

#include "game/chat_outgoing.hpp"

namespace co = wowee::game::chat_outgoing;

namespace {
/// Rolls handed out in order, then 0.99 (no) for every roll after them.
struct Rolls {
    std::vector<float> values;
    size_t next = 0;
    float operator()() { return next < values.size() ? values[next++] : 0.99f; }
};
}  // namespace

TEST_CASE("Target and focus tokens become names", "[chat_outgoing]") {
    CHECK(co::replaceTokens("heal %t now", "Bob", "Ann") == "heal Bob now");
    CHECK(co::replaceTokens("%T %n %N", "Bob", "Ann") == "Bob Bob Bob");
    CHECK(co::replaceTokens("sheep %f!", "Bob", "Ann") == "sheep Ann!");
    CHECK(co::replaceTokens("%F", "Bob", "<no focus>") == "<no focus>");
}

TEST_CASE("Other percent signs are kept as written", "[chat_outgoing]") {
    CHECK(co::replaceTokens("100%", "Bob", "Ann") == "100%");
    CHECK(co::replaceTokens("50% off", "Bob", "Ann") == "50% off");
    CHECK(co::replaceTokens("%%t", "Bob", "Ann") == "%Bob");  // the second % is a token
    CHECK(co::replaceTokens("no tokens", "Bob", "Ann") == "no tokens");
}

TEST_CASE("Token replacement stops at 255 bytes", "[chat_outgoing]") {
    const std::string longName(300, 'x');
    CHECK(co::replaceTokens("%t", longName, "") == std::string(255, 'x'));
}

TEST_CASE("A sober roll leaves the line alone", "[chat_outgoing]") {
    Rolls r;
    CHECK(co::slur("so this is it", 0.5f, std::ref(r), nullptr, "%s ...hic!") == "so this is it");
}

TEST_CASE("An s starting a word or ending one before a space gains an h", "[chat_outgoing]") {
    // Rolls: "So" (start), "this" (end, before a space), "is" (end), "stop" - start.
    Rolls r{{0.0f, 0.0f, 0.0f, 0.0f}};
    CHECK(co::slur("So this is stop", 1.0f, std::ref(r), nullptr, "%s ...hic!") == "Sho thish ish shtop");
    // An s ending the line has no space after it, and "ss" does not start
    // one: every roll would say yes, and only the hiccup's is drawn.
    Rolls r2{{0.0f, 0.0f, 0.0f, 0.0f, 0.0f}};
    CHECK(co::slur("ssh yes", 1.0f, std::ref(r2), nullptr, "%s ...hic!") == "ssh yes ...hic!");
    CHECK(r2.next == 1);
}

TEST_CASE("A slurred word the filter would mask keeps its s", "[chat_outgoing]") {
    Rolls r{{0.0f}};
    std::string asked;
    auto profane = [&](const std::string& w) { asked = w; return true; };
    CHECK(co::slur("sit", 1.0f, std::ref(r), profane, "%s") == "sit");
    CHECK(asked == "shit");
}

TEST_CASE("Coloured runs are copied untouched", "[chat_outgoing]") {
    Rolls r{{0.0f}};
    CHECK(co::slur("|cff00ff00|Hitem:1|h[Sword]|h|r s", 1.0f, std::ref(r), nullptr, "%s") ==
          "|cff00ff00|Hitem:1|h[Sword]|h|r sh");
}

TEST_CASE("A quarter of the drunkenness puts the line into SLURRED_SPEECH", "[chat_outgoing]") {
    Rolls hic{{0.1f}};   // the only roll: under 0.5 * 0.25
    CHECK(co::slur("hello", 0.5f, std::ref(hic), nullptr, "%s ...hic!") == "hello ...hic!");
    Rolls noHic{{0.2f}};
    CHECK(co::slur("hello", 0.5f, std::ref(noHic), nullptr, "%s ...hic!") == "hello");
}

TEST_CASE("The outgoing line's UTF-8, line break and escape checks", "[chat_outgoing]") {
    CHECK(co::wellFormedUtf8("plain"));
    CHECK(co::wellFormedUtf8("Gr\xc3\xbc\xc3\x9f"));
    CHECK(co::wellFormedUtf8("\xc0\x80"));          // overlong, taken
    CHECK(co::wellFormedUtf8("cut \xe2\x82"));      // the end cuts it short
    CHECK_FALSE(co::wellFormedUtf8("\x80"));
    CHECK_FALSE(co::wellFormedUtf8("\xff"));
    CHECK_FALSE(co::wellFormedUtf8("\xc3x"));

    std::string a = "one\ntwo";
    co::cutAtLineBreak(a);
    CHECK(a == "one");
    std::string b = "one|ntwo\n";
    co::cutAtLineBreak(b);
    CHECK(b == "one");
    std::string c = "one\rtwo";
    co::cutAtLineBreak(c);
    CHECK(c == "one");
    std::string d = "a\b";
    co::cutAtLineBreak(d);
    CHECK(d == "a\b");

    std::string ok = "a || |cff00ff00|Hitem:1|h[x]|h|r b";
    CHECK(co::escapesAllowed(ok));
    CHECK(ok == "a || |cff00ff00|Hitem:1|h[x]|h|r b");
    std::string open = "keep |cff00ff00 cut";
    CHECK(co::escapesAllowed(open));
    CHECK(open == "keep ");
    std::string bad = "a |Tx|t";
    CHECK_FALSE(co::escapesAllowed(bad));
    std::string stray = "a |r";
    CHECK_FALSE(co::escapesAllowed(stray));
    std::string end = "a |";
    CHECK_FALSE(co::escapesAllowed(end));
}
