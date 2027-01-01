// Which key binding a press runs (addons/binding_lookup.hpp), and the client's
// default ones as WTF\DefaultBindings.wtf states them.
#include <catch_amalgamated.hpp>

#include "addons/account_bindings.hpp"
#include "addons/binding_lookup.hpp"

#include <map>
#include <utility>

using namespace wowee::addons;
using Keys = std::vector<std::string>;

TEST_CASE("a press is looked up with its modifiers and then without", "[bindings]") {
    // The client's tables.
    CHECK(bindingLookups("W") == Keys{"W"});
    CHECK(bindingLookups("SHIFT-W") == Keys{"SHIFT-W", "W"});
    CHECK(bindingLookups("CTRL-SHIFT-TAB") == Keys{"CTRL-SHIFT-TAB", "SHIFT-TAB", "CTRL-TAB", "TAB"});
    CHECK(bindingLookups("ALT-CTRL-SHIFT-1") == Keys{"ALT-CTRL-SHIFT-1", "CTRL-SHIFT-1", "ALT-SHIFT-1",
                                                     "ALT-CTRL-1", "SHIFT-1", "CTRL-1", "ALT-1", "1"});
}

TEST_CASE("a key of a dash is a key", "[bindings]") {
    CHECK(bindingLookups("-") == Keys{"-"});
    CHECK(bindingLookups("CTRL--") == Keys{"CTRL--", "-"});
}

TEST_CASE("the default bindings are the file's", "[bindings]") {
    // The client began with thirty-seven of its own and had the rest unbound.
    const BindingKeyMap keys = bindingsFromCacheText({}, "bind W MOVEFORWARD\r\n"
                                                         "bind UP MOVEFORWARD\r\n"
                                                         "bind SHIFT-1 ACTIONPAGE1\r\n"
                                                         "bind CTRL-- MASTERVOLUMEDOWN\r\n"
                                                         "bind F12 TOGGLEBACKPACK\r\n");
    CHECK(keys.keysOf("MOVEFORWARD") == Keys{"W", "UP"});
    CHECK(keys.keysOf("ACTIONPAGE1") == Keys{"SHIFT-1"});
    CHECK(keys.keysOf("MASTERVOLUMEDOWN") == Keys{"CTRL--"});
    CHECK(keys.keysOf("TOGGLEBACKPACK") == Keys{"F12"});
}

TEST_CASE("a binding's own modifiers are not held for its script", "[bindings]") {
    constexpr uint32_t all = 0x3f;
    CHECK(modifiersLeftBy(kLeftAlt, "ALT-1") == 0);
    CHECK(modifiersLeftBy(kRightAlt, "ALT-1") == 0);
    // Nothing bound to ALT-1, and 1's binding ran: self cast.
    CHECK(modifiersLeftBy(kLeftAlt, "1") == kLeftAlt);
    CHECK(modifiersLeftBy(all, "CTRL-SHIFT-TAB") == (kLeftAlt | kRightAlt));
    CHECK(modifiersLeftBy(all, "LSHIFT-F") == (all & ~kLeftShift));
    CHECK(modifiersLeftBy(all, "ALT-CTRL-SHIFT--") == 0);
    CHECK(modifiersLeftBy(all, "") == all);
}

TEST_CASE("the client reads its own keys, and a command's script the others", "[bindings]") {
    CHECK(clientReadsKey("TOGGLEGAMEMENU", "ESCAPE"));
    CHECK_FALSE(clientReadsKey("MOVEFORWARD", "NUMPAD8"));
    CHECK_FALSE(clientReadsKey("JUMP", "NUMPAD0"));
    CHECK_FALSE(clientReadsKey("TOGGLEAUTORUN", "BUTTON4"));
    CHECK_FALSE(clientReadsKey("ACTIONBUTTON1", "1"));
    CHECK_FALSE(clientReadsKey("TARGETNEARESTENEMY", "TAB"));
    CHECK(clientReadsKey("FRIENDNAMEPLATES", "SHIFT-V"));
    CHECK_FALSE(clientReadsKey("NAMEPLATES", "SHIFT-V"));
}

TEST_CASE("movement runs by its bindings on every key, the default ones too", "[bindings]") {
    // GitHub issue 1: with W, S, A, D, Q, E and Space read by the client as
    // well, S bound to forward stood still and A bound to strafe still turned.
    for (const auto& [command, key] : {std::pair{"MOVEFORWARD", "W"}, {"MOVEFORWARD", "UP"},
                                       {"MOVEBACKWARD", "S"}, {"MOVEBACKWARD", "DOWN"},
                                       {"TURNLEFT", "A"}, {"TURNLEFT", "LEFT"}, {"TURNRIGHT", "D"},
                                       {"TURNRIGHT", "RIGHT"}, {"STRAFELEFT", "Q"}, {"STRAFERIGHT", "E"},
                                       {"JUMP", "SPACE"}, {"SITORSTAND", "X"}, {"TOGGLEAUTORUN", "NUMLOCK"},
                                       {"MOVEFORWARD", "S"}, {"STRAFELEFT", "A"}}) {
        INFO(command << " on " << key);
        CHECK_FALSE(clientReadsKey(command, key));
    }
}

namespace {
// Keys by their character without modifiers, as a layout gives them; the
// positions are SDL's scancodes (36 = the 7 key, 45 = US '-', 56 = US '/').
using Layout = std::map<int, char32_t>;
const Layout kUs{{36, '7'}, {45, '-'}, {56, '/'}, {84, 0x40000054}};
// German: '-' where US has '/', its sharp s where US has '-', '/' only with Shift-7.
const Layout kGerman{{36, '7'}, {45, 0xDF}, {56, '-'}, {84, 0x40000054}};

int slashKeyOf(const Layout& layout) {
    return keyNamedSlash(512, [&](int key) {
        const auto it = layout.find(key);
        return it == layout.end() ? char32_t{0} : it->second;
    });
}

std::string runs(const BindingKeyMap& keys, const std::string& pressed) {
    for (const std::string& key : bindingLookups(pressed))
        if (std::string command = keys.commandOf(key); !command.empty()) return command;
    return {};
}
}  // namespace

TEST_CASE("the slash chat key is the key whose own character is '/'", "[bindings]") {
    // The client names a key by MapVirtualKey's unshifted character.
    CHECK(slashKeyOf(kUs) == 56);
    // No German key has '/' without Shift; the keypad's divide is its own.
    CHECK(slashKeyOf(kGerman) == -1);
}

TEST_CASE("German Shift-7 and '-' run their default bindings, as the client's", "[bindings]") {
    const BindingKeyMap keys = bindingsFromCacheText({}, "bind / OPENCHATSLASH\r\n"
                                                         "bind 7 ACTIONBUTTON7\r\n"
                                                         "bind - ACTIONBUTTON11\r\n"
                                                         "bind SHIFT-1 ACTIONPAGE1\r\n");
    // US: the '/' key, with or without Shift, is OPENCHATSLASH's.
    CHECK(runs(keys, "/") == "OPENCHATSLASH");
    CHECK(runs(keys, "SHIFT-/") == "OPENCHATSLASH");
    // German: typing '/' is SHIFT-7, which nothing binds, so 7's runs.
    CHECK(runs(keys, "SHIFT-7") == "ACTIONBUTTON7");
    // German: the key at US '/' is '-'.
    CHECK(runs(keys, "-") == "ACTIONBUTTON11");
}
