// The key bindings the realm keeps (account data 2, bindings-cache.wtf): read
// over the defaults as 0x005641c0 reads them, written as the keys moved off
// them as 0x0055f1b0 writes them.
#include <catch_amalgamated.hpp>

#include "addons/account_bindings.hpp"

using wowee::addons::BindingKeyMap;
using wowee::addons::bindingsCacheText;
using wowee::addons::bindingsFromCacheText;
using Keys = std::vector<std::string>;

namespace {

BindingKeyMap defaults() {
    return {
        {"TOGGLESHEATH", {"Z", ""}},
        {"TARGETSELF", {"F1", ""}},
        {"ACTIONBUTTON1", {"1", "PAD3"}},
        {"RAIDTARGET8", {"", ""}},
    };
}

}  // namespace

TEST_CASE("the original's copy leaves every other key on its default", "[account_bindings]") {
    // A realm copy as Wow.exe 12340 writes it after one rebind: F1 moved to
    // a raid target icon, and nothing else said.
    const BindingKeyMap keys = bindingsFromCacheText(defaults(), "BINDINGMODE 0\r\nbind F1 RAIDTARGET8\r\n");
    CHECK(keys.keysOf("TOGGLESHEATH") == Keys{"Z"});
    CHECK(keys.keysOf("RAIDTARGET8") == Keys{"F1"});
    CHECK(keys.keysOf("TARGETSELF").empty());
    CHECK(keys.knows("TARGETSELF"));
    CHECK(keys.keysOf("ACTIONBUTTON1") == Keys{"1", "PAD3"});
}

TEST_CASE("NONE takes a key off its command", "[account_bindings]") {
    const BindingKeyMap keys = bindingsFromCacheText(defaults(), "BINDINGMODE 0\nbind Z NONE\n");
    CHECK(keys.keysOf("TOGGLESHEATH").empty());
    CHECK(keys.commandOf("Z").empty());
    CHECK(keys.keysOf("TARGETSELF") == Keys{"F1"});
}

// T593: 12340 keeps the bindings per key (0x00562ed0), so a command has as
// many keys as are bound to it; GetBindingKey (0x0055e9b0) walks them by
// their place (0x0055e750), which is the count the command had when the key
// came (0x0055e7e0), and a key that leaves moves the later ones up
// (0x0055f430).
TEST_CASE("a command keeps every key bound to it (T593)", "[account_bindings]") {
    BindingKeyMap keys{{"TOGGLEBACKPACK", {"B", "F12"}}};
    keys.bind("CTRL-F12", "TOGGLEBACKPACK");
    CHECK(keys.keysOf("TOGGLEBACKPACK") == Keys{"B", "F12", "CTRL-F12"});
    // A key already on the command keeps its place.
    keys.bind("B", "TOGGLEBACKPACK");
    CHECK(keys.keysOf("TOGGLEBACKPACK") == Keys{"B", "F12", "CTRL-F12"});
    // F12 to another command: the keys after it move up, the new one is last.
    keys.bind("F12", "TOGGLEWORLDMAP");
    CHECK(keys.keysOf("TOGGLEBACKPACK") == Keys{"B", "CTRL-F12"});
    CHECK(keys.commandOf("F12") == "TOGGLEWORLDMAP");
    keys.bind("F12", "TOGGLEBACKPACK");
    CHECK(keys.keysOf("TOGGLEBACKPACK") == Keys{"B", "CTRL-F12", "F12"});
    // Unbound (SetBinding(key) / "NONE"): the command stays named.
    keys.bind("CTRL-F12", "");
    keys.bind("B", "NONE");
    CHECK(keys.keysOf("TOGGLEBACKPACK") == Keys{"F12"});
    CHECK(keys.knows("TOGGLEBACKPACK"));
    keys.bind("B", "TOGGLEBACKPACK");
    keys.putFirst("B");
    CHECK(keys.keysOf("TOGGLEBACKPACK") == Keys{"B", "F12"});
    CHECK(keys.firstKeyOf("TOGGLEBACKPACK") == "B");
    keys.clearCommand("TOGGLEBACKPACK");
    CHECK(keys.keysOf("TOGGLEBACKPACK").empty());
    CHECK(keys.knows("TOGGLEBACKPACK"));
    CHECK(keys.commandOf("B").empty());
}

TEST_CASE("a third key goes to and comes back from the realm's copy", "[account_bindings]") {
    BindingKeyMap three = defaults();
    three.bind("CTRL-Z", "TOGGLESHEATH");
    three.bind("SHIFT-Z", "TOGGLESHEATH");
    const std::string text = bindingsCacheText(defaults(), three);
    CHECK(text == "BINDINGMODE 0\r\nbind CTRL-Z TOGGLESHEATH\r\nbind SHIFT-Z TOGGLESHEATH\r\n");
    CHECK(bindingsFromCacheText(defaults(), text).keysOf("TOGGLESHEATH") == Keys{"Z", "CTRL-Z", "SHIFT-Z"});
}

TEST_CASE("a copy with no bind lines is the defaults", "[account_bindings]") {
    CHECK(bindingsFromCacheText(defaults(), "") == defaults());
    CHECK(bindingsFromCacheText(defaults(), "BINDINGMODE 0\r\n") == defaults());
}

TEST_CASE("a full list, as earlier builds sent up, reads back as itself", "[account_bindings]") {
    const std::string full =
        "BINDINGMODE 0\nbind 1 ACTIONBUTTON1\nbind PAD3 ACTIONBUTTON1\nbind F1 TARGETSELF\nbind Z TOGGLESHEATH\n";
    CHECK(bindingsFromCacheText(defaults(), full) == defaults());
}

TEST_CASE("only the keys off their default are written", "[account_bindings]") {
    CHECK(bindingsCacheText(defaults(), defaults()).empty());

    BindingKeyMap moved = defaults();
    moved.clearCommand("TARGETSELF");
    moved.bind("F1", "RAIDTARGET8");
    moved.clearCommand("TOGGLESHEATH");
    const std::string text = bindingsCacheText(defaults(), moved);
    CHECK(text == "BINDINGMODE 0\r\nbind F1 RAIDTARGET8\r\nbind Z NONE\r\n");
    // And the original's reading of it gives the same keys back.
    CHECK(bindingsFromCacheText(defaults(), text) == moved);
}
