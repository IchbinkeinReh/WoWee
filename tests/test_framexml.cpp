#include <catch_amalgamated.hpp>
#include "test_support.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include "ui/xml_parser.hpp"
#include "ui/framexml_emitter.hpp"
#include "addons/widget_types.hpp"
#include <cctype>
#include <set>
#include <sstream>

#include <fstream>
#include <iterator>
#include <string>

using namespace wowee::ui;

namespace {
bool has(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}
XmlNode parseOrFail(const std::string& src) {
    XmlNode root;
    std::string err;
    REQUIRE(parseXml(src, root, err));
    INFO(err);
    return root;
}
}

// ── Parser ──────────────────────────────────────────────────────────────────

TEST_CASE("Attributes, nesting and self-closing elements", "[framexml][xml]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name='A' hidden='true'><Size><AbsDimension x='10' y='20'/></Size></Frame></Ui>");
    REQUIRE(root.name == "Ui");
    REQUIRE(root.children.size() == 1);
    const XmlNode& f = root.children[0];
    REQUIRE(f.name == "Frame");
    REQUIRE(f.attrOr("name", "") == "A");
    REQUIRE(f.attrBool("hidden"));
    const XmlNode* dim = f.child("Size")->child("AbsDimension");
    REQUIRE(dim != nullptr);
    REQUIRE(dim->attrFloat("x") == Catch::Approx(10.0f));
    REQUIRE(dim->attrFloat("y") == Catch::Approx(20.0f));
}

TEST_CASE("The declaration and comments are skipped", "[framexml][xml]") {
    XmlNode root = parseOrFail(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!-- a comment, possibly with <tags> inside -->\n"
        "<Ui><!-- another --><Frame name=\"A\"/></Ui>");
    REQUIRE(root.name == "Ui");
    REQUIRE(root.children.size() == 1);
    REQUIRE(root.children[0].attrOr("name", "") == "A");
}

TEST_CASE("CDATA is taken verbatim", "[framexml][xml]") {
    // The reason CDATA matters: this is Lua, and decoding entities inside it
    // would turn every comparison into something that will not compile.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"A\"><Scripts><OnLoad><![CDATA[\n"
        "if a < b and c > d then self:Show() end\n"
        "]]></OnLoad></Scripts></Frame></Ui>");
    const XmlNode* onLoad = root.children[0].child("Scripts")->child("OnLoad");
    REQUIRE(onLoad != nullptr);
    REQUIRE(has(onLoad->text, "a < b and c > d"));
}

TEST_CASE("Entities decode outside CDATA", "[framexml][xml]") {
    XmlNode root = parseOrFail("<Ui><Frame text=\"Fish &amp; Chips &lt;3\"/></Ui>");
    REQUIRE(root.children[0].attrOr("text", "") == "Fish & Chips <3");
}

TEST_CASE("Malformed input is reported, not thrown", "[framexml][xml]") {
    // One bad file among a hundred must not take the rest of the interface down.
    XmlNode root;
    std::string err;
    REQUIRE_FALSE(parseXml("<Ui><Frame></Ui>", root, err));
    REQUIRE_FALSE(err.empty());

    REQUIRE_FALSE(parseXml("", root, err));
    REQUIRE_FALSE(parseXml("<Ui><Frame name=unquoted/></Ui>", root, err));
}

// ── Emitter ─────────────────────────────────────────────────────────────────

// The dropdown lists were UIParent's children, so under the full-screen map,
// which hides UIParent, its menus opened unseen.
TEST_CASE("a top-level frame with no parent has none", "[framexml][emit]") {
    XmlNode root = parseOrFail("<Ui><Button name=\"DropDownList1\"><Frames><Frame name=\"Inner\"/></Frames></Button></Ui>");
    const EmitResult r = emitFrameXml(root);
    CHECK(has(r.lua, "CreateFrame(\"Button\", \"DropDownList1\", nil)"));
    CHECK_FALSE(has(r.lua, "UIParent"));
    CHECK_FALSE(has(r.lua, "\"Inner\", nil)"));
}

TEST_CASE("A frame emits CreateFrame with its type and parent", "[framexml][emit]") {
    XmlNode root = parseOrFail("<Ui><Button name=\"MyButton\" parent=\"UIParent\"/></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "CreateFrame(\"Button\", \"MyButton\", UIParent)"));
}

TEST_CASE("hidden=\"true\" is applied before the children exist", "[framexml][emit]") {
    // The attribute is the frame's state from the moment it exists, not
    // something done to it once built. Emitted last, a frame the interface
    // declares hidden was visible for the whole of its own construction - and
    // FrameXML guards on exactly that. SpellButton_UpdateButton opens with
    // `if ( not this:IsVisible() ) then return end`, and the spell buttons are
    // built and fired before SpellBookFrame_OnLoad has run: on the real client
    // the guard holds, here it did not, and the button ran on into a page
    // number table that the parent's OnLoad fills a step later. That nil
    // arithmetic took spellbookframe.xml down whole on a 1.12 interface.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Outer\" hidden=\"true\" parent=\"UIParent\">"
        "<Frames><Frame name=\"Inner\"/></Frames>"
        "</Frame></Ui>");
    const EmitResult r = emitFrameXml(root);

    const size_t hide = r.lua.find(":Hide()");
    const size_t inner = r.lua.find("\"Inner\"");
    REQUIRE(hide != std::string::npos);
    REQUIRE(inner != std::string::npos);
    CHECK(hide < inner);
}

TEST_CASE("a frame with no hidden attribute is not hidden", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Plain\" parent=\"UIParent\"/></Ui>");
    const EmitResult r = emitFrameXml(root);
    CHECK(r.lua.find(":Hide()") == std::string::npos);
}

// ── The real files ──────────────────────────────────────────────────────────
//
// The cases above emit XML written for them, which proves the emitter handles a
// shape and nothing about whether it handles Blizzard's. characterframe.xml has
// been reported three times as a window that will not open, and every link in
// ToggleCharacter's chain reads correct - so the question worth asking here is
// the one that can be answered without the game: does the frame get built at
// all, and does its first tab get the id ToggleCharacter reads?

namespace {
/// A FrameXML file as shipped, or an empty node when it is not there - the
/// tests using it skip rather than fail, since the interface is data and a
/// checkout without it is not a broken emitter.
XmlNode parseShippedFile(const std::string& name) {
    XmlNode root;
    // Anchored to the source tree rather than the working directory. ctest runs
    // from the build directory, where a relative path finds nothing and the
    // test passes by skipping - which is worse than not having it.
    std::ifstream in(std::string(WOWEE_SOURCE_DIR) +
                     "/Data/interface/framexml/" + name);
    if (!in) return root;
    std::string src((std::istreambuf_iterator<char>(in)),
                    std::istreambuf_iterator<char>());
    std::string err;
    parseXml(src, root, err);
    return root;
}
}  // namespace

// The achievement banner is what these two cost. AlertFrame_AnimateIn plays the
// frame's animIn, then the glow's and the shine's - which are declared on the
// *textures* - and then plays waitAndAnimOut, whose animOut it reaches through
// the group. Losing either meant the third and fourth lines never ran: the
// banner appeared, the fade that hides it was never started, and it sat there
// for the rest of the session. Nothing raised where anyone could see it.
TEST_CASE("a texture may animate itself", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name='Alert'><Layers><Layer level='OVERLAY'>"
        "<Texture name='$parentGlow' parentKey='glow'>"
        "<Animations><AnimationGroup name='$parentAnimIn' parentKey='animIn'>"
        "<Alpha change='1' duration='0.2' order='1'/>"
        "</AnimationGroup></Animations>"
        "</Texture></Layer></Layers></Frame></Ui>");
    const std::string lua = emitFrameXml(root).lua;
    INFO(lua);
    // The group is created on the texture, not on the frame that holds it.
    CHECK(has(lua, ":CreateAnimationGroup(\"$parentAnimIn\")"));
    CHECK(has(lua, ".animIn = "));
    CHECK(has(lua, ":SetDuration(0.2)"));
}

TEST_CASE("an animation's parentKey goes on its group", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name='Alert'><Animations>"
        "<AnimationGroup name='$parentWaitAndAnimOut' parentKey='waitAndAnimOut'>"
        "<Alpha startDelay='4.05' change='-1' duration='1.5' parentKey='animOut'/>"
        "</AnimationGroup></Animations></Frame></Ui>");
    const std::string lua = emitFrameXml(root).lua;
    INFO(lua);
    // The group hangs off the frame and the animation off the group, which is
    // how alertframes.lua reaches it: frame.waitAndAnimOut.animOut.
    const size_t group = lua.find(" = __w[1]:CreateAnimationGroup(");
    REQUIRE(group != std::string::npos);
    const std::string gvar = lua.substr(lua.rfind('\n', group) + 1,
                                        group - lua.rfind('\n', group) - 1);
    CHECK(has(lua, "__w[1].waitAndAnimOut = " + gvar));
    CHECK(has(lua, gvar + ".animOut = "));
    CHECK_FALSE(has(lua, "__w[1].animOut = "));
    CHECK(has(lua, ":SetStartDelay(4.05)"));
}

// A virtual frame's name may be written as an element, and the type comes from
// whatever the element inherits - reported as issue 132.
TEST_CASE("a template's name may be used as an element", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui>"
        "<Button name='LootButton' virtual='true'><Size><AbsDimension x='10' y='10'/></Size></Button>"
        "<LootButton name='LootButton1' id='1'/>"
        "</Ui>");
    const EmitResult r = emitFrameXml(root);
    INFO(r.lua);
    // The template records what kind of frame it makes...
    CHECK(has(r.lua, "__WoweeTemplateTypes[\"LootButton\"] = \"Button\""));
    // ...and the element is created as that kind and inherits it.
    CHECK(has(r.lua, "CreateFrame(__WoweeFrameType(\"LootButton\", \"\")"));
    CHECK(has(r.lua, "__WoweeTemplates[\"LootButton\"]("));
    CHECK(has(r.lua, ":SetID(1)"));
    // And with the template declared in the same file it is not reported: the
    // emitter can see it is a template rather than a typo.
    for (const std::string& w : r.warnings) {
        CHECK(w.find("LootButton") == std::string::npos);
    }
}

// The shape 1.12 actually ships, which is not the one above: nothing declares
// <LootButton> at all. The element is a name the schema never defined, both
// times it is written, and every frame it makes is a Button because
// ItemButtonTemplate is one. Built as a Frame instead - which is what the first
// fix for this did - LootButtonTemplate's own RegisterForClicks and OnClick
// have nothing to act on and a loot row does not answer a click.
TEST_CASE("an unknown element takes the type of what it inherits",
          "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui>"
        "<LootButton name='LootButtonTemplate' inherits='ItemButtonTemplate' virtual='true'>"
        "<Scripts><OnClick>LootFrameItem_OnClick(arg1);</OnClick></Scripts>"
        "</LootButton>"
        "<Frame name='LootFrame'><Frames>"
        "<LootButton name='LootButton1' inherits='LootButtonTemplate' id='1'/>"
        "</Frames></Frame>"
        "</Ui>");
    const EmitResult r = emitFrameXml(root);
    INFO(r.lua);
    // The template cannot say what it makes, so it says where to ask - its own
    // element first, then what it inherits.
    CHECK(has(r.lua, "__WoweeTemplateInherits[\"LootButtonTemplate\"] = "
                     "\"LootButton,ItemButtonTemplate\""));
    // And the frame asks, at creation, so a template declared in a file loaded
    // after this one still answers.
    CHECK(has(r.lua, "CreateFrame(__WoweeFrameType(\"LootButton\", "
                     "\"LootButtonTemplate\"), \"LootButton1\""));
    CHECK(has(r.lua, "__WoweeTemplates[\"LootButtonTemplate\"]("));
    // Nothing here is a guess: the element has an inherits= to be built from,
    // so neither half reports a template of the element's own name as missing.
    CHECK_FALSE(has(r.lua, "__WoweeMissingTemplate(\"LootButton\")"));
    for (const std::string& w : r.warnings) {
        CHECK(w.find("LootButton") == std::string::npos);
    }
}

// virtual= is a top-level declaration. On a frame inside another frame's
// <Frames> it is a mistake, and the real client builds the frame anyway - three
// in 3.3.5 are written that way and three in 1.12, all of them real frames the
// interface then drives by name. BankFramePurchaseButton is the one that shows:
// it is the button that buys a bank bag slot, and it did not exist.
TEST_CASE("virtual on a nested frame is not a template", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui>"
        "<Frame name='BankFramePurchaseInfo'><Frames>"
        "<Button name='BankFramePurchaseButton' virtual='true'/>"
        "</Frames></Frame>"
        "</Ui>");
    const EmitResult r = emitFrameXml(root);
    INFO(r.lua);
    CHECK(has(r.lua, "CreateFrame(\"Button\", \"BankFramePurchaseButton\""));
    CHECK_FALSE(has(r.lua, "__WoweeTemplates[\"BankFramePurchaseButton\"] ="));
}

// And at the top of a file it still is one.
TEST_CASE("virtual at the top level is a template", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Button name='UIPanelButtonTemplate' virtual='true'/></Ui>");
    const EmitResult r = emitFrameXml(root);
    INFO(r.lua);
    CHECK(has(r.lua, "__WoweeTemplates[\"UIPanelButtonTemplate\"] ="));
    CHECK_FALSE(has(r.lua, "CreateFrame(\"Button\", \"UIPanelButtonTemplate\""));
}

TEST_CASE("an unknown element with no name is still reported", "[framexml][emit]") {
    XmlNode root = parseOrFail("<Ui><Nonsense><Frame name='Inner'/></Nonsense></Ui>");
    const EmitResult r = emitFrameXml(root);
    bool said = false;
    for (const std::string& w : r.warnings) {
        if (w.find("Nonsense") != std::string::npos) said = true;
    }
    CHECK(said);
}

TEST_CASE("characterframe.xml builds the frame the C key opens",
          "[framexml][emit][shipped]") {
    XmlNode root = parseShippedFile("characterframe.xml");
    if (root.children.empty()) return;   // interface data not present
    const EmitResult r = emitFrameXml(root);

    REQUIRE(has(r.lua, "CreateFrame(\"Frame\", \"CharacterFrame\", UIParent)"));
    // Hidden in its XML, which is what makes ToggleCharacter take the show
    // branch rather than the hide one on the first press.
    REQUIRE(has(r.lua, ":Hide()"));
}

TEST_CASE("paperdollframe.xml builds the tab and gives it its id",
          "[framexml][emit][shipped]") {
    XmlNode root = parseShippedFile("paperdollframe.xml");
    if (root.children.empty()) return;
    const EmitResult r = emitFrameXml(root);

    REQUIRE(has(r.lua, "\"PaperDollFrame\""));
    // ToggleCharacter reads subFrame:GetID() and hands it to
    // PanelTemplates_SetTab. The XML says id="1"; without it the tab is zero
    // and the wrong one is selected.
    REQUIRE(has(r.lua, ":SetID(1)"));
}

TEST_CASE("A message frame keeps as many lines as it asks for",
          "[framexml][emit]") {
    // Twenty-two frames ask for three. Without this each kept the default of a
    // hundred and twenty-eight and drew far past the box drawn for it.
    XmlNode root = parseOrFail(
        "<Ui><MessageFrame name=\"M\" parent=\"UIParent\" maxLines=\"3\"/></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, ":SetMaxLines(3)"));
}

TEST_CASE("A frame that says nothing about its lines is left alone",
          "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><MessageFrame name=\"M\" parent=\"UIParent\"/></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE_FALSE(has(r.lua, "SetMaxLines"));
}

TEST_CASE("A binding becomes a listed command and a callable body",
          "[framexml][emit][bindings]") {
    XmlNode root = parseOrFail(
        "<Bindings><Binding name=\"JUMP\" header=\"MOVEMENT\">"
        "DoJump();</Binding></Bindings>");
    const EmitResult r = emitFrameXml(root);
    // The header opens a row of its own, before the command that declared it.
    REQUIRE(has(r.lua, "\"HEADER_MOVEMENT\""));
    REQUIRE(has(r.lua, "\"JUMP\""));
    REQUIRE(r.lua.find("HEADER_MOVEMENT") < r.lua.find("+1] = \"JUMP\""));
    REQUIRE(has(r.lua, "__WoweeBindingScripts[\"JUMP\"] = function(keystate, pressure, angle, precision)"));
    REQUIRE(has(r.lua, "DoJump();"));
}

TEST_CASE("A binding there is already is no second one", "[framexml][emit][bindings]") {
    XmlNode root = parseOrFail(
        "<Bindings><Binding name=\"A\" header=\"TST\" default=\"SHIFT-F8\">a()</Binding>"
        "<Binding name=\"A\" header=\"TST\">b()</Binding>"
        "<Binding name=\"C\" header=\"TST\"/>"
        "<Binding name=\"HID\" hidden=\"true\">h()</Binding>"
        "<Binding name=\"DBG\" debug=\"true\">d()</Binding></Bindings>");
    const std::string lua = emitFrameXml(root).lua;
    const std::string twice = lua + "\n" + lua;
    lua_State* L = luaL_newstate();
    lua_pushcfunction(L, luaopen_base);
    lua_call(L, 0, 0);
    REQUIRE(luaL_dostring(L, "bound = '' function __WoweeBindDefault(c, k) bound = bound .. c .. '=' .. k .. ';' end "
                             "said = '' function a() said = said .. 'a' end function b() said = said .. 'b' end "
                             "function h() said = said .. 'h' end") == 0);
    REQUIRE(luaL_dostring(L, twice.c_str()) == 0);
    REQUIRE(luaL_dostring(L, "local list = '' for _, n in ipairs(__WoweeBindings) do list = list .. n .. ' ' end "
                             "__WoweeBindingScripts.A() __WoweeBindingScripts.HID() "
                             "return list .. said .. ' ' .. bound .. tostring(__WoweeBindingScripts.DBG)") == 0);
    CHECK(std::string(lua_tostring(L, -1)) == "HEADER_TST A C ah A=SHIFT-F8;nil");
    lua_close(L);
}

TEST_CASE("A binding without a header adds no row of its own",
          "[framexml][emit][bindings]") {
    XmlNode root = parseOrFail("<Bindings><Binding name=\"JUMP\"/></Bindings>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE_FALSE(has(r.lua, "HEADER"));
    REQUIRE(has(r.lua, "\"JUMP\""));
    // Nothing to run is not the same as a body that does nothing: RunBinding
    // has to be able to tell them apart.
    REQUIRE_FALSE(has(r.lua, "__WoweeBindingScripts[\"JUMP\"]"));
}

TEST_CASE("runOnUp is carried, because a release means something to some",
          "[framexml][emit][bindings]") {
    XmlNode root = parseOrFail(
        "<Bindings><Binding name=\"MOVEFORWARD\" runOnUp=\"true\">go()</Binding>"
        "<Binding name=\"SCREENSHOT\">snap()</Binding></Bindings>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "__WoweeBindingRunOnUp[\"MOVEFORWARD\"] = true"));
    REQUIRE_FALSE(has(r.lua, "__WoweeBindingRunOnUp[\"SCREENSHOT\"]"));
}

TEST_CASE("Modified clicks keep the order Bindings.xml declares them in",
          "[framexml][emit][bindings]") {
    // GetModifiedClickAction(i) is the i-th of them, so the emitter keeps a
    // list beside the map.
    XmlNode root = parseOrFail(
        "<Bindings><ModifiedClick action=\"SELFCAST\" default=\"ALT\"/>"
        "<ModifiedClick action=\"FOCUSCAST\" default=\"NONE\"/></Bindings>");
    const EmitResult r = emitFrameXml(root);
    const size_t self = r.lua.find("__WoweeModifiedClickOrder[#__WoweeModifiedClickOrder+1] = \"SELFCAST\"");
    const size_t focus = r.lua.find("__WoweeModifiedClickOrder[#__WoweeModifiedClickOrder+1] = \"FOCUSCAST\"");
    REQUIRE(self != std::string::npos);
    REQUIRE(focus != std::string::npos);
    REQUIRE(self < focus);
}

TEST_CASE("A bindings file is not reported as the wrong kind of document",
          "[framexml][emit][bindings]") {
    // <Bindings> is a root in its own right. Warning about it would say the
    // file is broken when it is exactly what it should be.
    XmlNode root = parseOrFail("<Bindings><Binding name=\"JUMP\"/></Bindings>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(r.warnings.empty());
}

TEST_CASE("Size and anchors become the same calls a script would make",
          "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"F\">"
        "<Size><AbsDimension x=\"128\" y=\"64\"/></Size>"
        "<Anchors><Anchor point=\"TOPLEFT\" relativePoint=\"BOTTOMRIGHT\">"
        "<Offset><AbsDimension x=\"5\" y=\"-7\"/></Offset></Anchor></Anchors>"
        "</Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, ":SetSize(128"));
    REQUIRE(has(r.lua, "__WoweeXmlSetPoint("));
    REQUIRE(has(r.lua, ", \"TOPLEFT\", "));
    REQUIRE(has(r.lua, "\"BOTTOMRIGHT\""));
    REQUIRE(has(r.lua, "5.000000, -7.000000"));
}

TEST_CASE("$parent expands against the frame that owns the region",
          "[framexml][emit]") {
    // Nearly every region in the original interface is named this way, and
    // getting it wrong means none of them are reachable by name.
    REQUIRE(substituteParent("$parentText", "FooFrame") == "FooFrameText");
    REQUIRE(substituteParent("PlainName", "FooFrame") == "PlainName");
    REQUIRE(substituteParent("", "FooFrame").empty());

    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"FooFrame\"><Layers><Layer level=\"BACKGROUND\">"
        "<Texture name=\"$parentBg\" file=\"Interface\\Foo\" setAllPoints=\"true\"/>"
        "</Layer></Layers></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "CreateTexture(\"FooFrameBg\", \"BACKGROUND\", true)"));
    REQUIRE(has(r.lua, "SetTexture(\"Interface\\\\Foo\""));
    REQUIRE(has(r.lua, "__WoweeXmlSetAllPoints("));
}

TEST_CASE("A colour element reads as the client's colour reader reads it", "[framexml][emit]") {
    // R, g, b default to 0 and a to 1; each is held to 0..1.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"ColFrame\"><Layers><Layer level=\"BACKGROUND\">"
        "<Texture name=\"$parentA\"><Color g=\"0.5\"/></Texture>"
        "<Texture name=\"$parentB\"><Color r=\"2\" g=\"-1\" b=\"0.25\" a=\"-3\"/></Texture>"
        "</Layer></Layers></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    CHECK(has(r.lua, ":SetTexture(0.000000, 0.500000, 0.000000, 1.000000)"));
    CHECK(has(r.lua, ":SetTexture(1.000000, 0.000000, 0.250000, 0.000000)"));
    CHECK_FALSE(has(r.lua, ":SetTexture(1.000000, 0.500000"));
}

TEST_CASE("a texture's colour is its image, or the tint of its file", "[framexml][emit]") {
    // The world map's blackout has a colour and no file; tinted only, it had
    // nothing to draw.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"ColFrame\"><Layers><Layer level=\"BACKGROUND\">"
        "<Texture name=\"$parentA\"><Color r=\"0\" g=\"0\" b=\"0\"/></Texture>"
        "<Texture name=\"$parentB\" file=\"Interface\\Foo\"><Color r=\"1\" g=\"0\" b=\"0\"/></Texture>"
        "<Texture name=\"$parentC\" file=\"Interface\\Bar\"><Color a=\"0\"/></Texture>"
        "<FontString name=\"$parentD\" inherits=\"GameFontNormal\"><Color r=\"0\" g=\"1\" b=\"0\"/></FontString>"
        "</Layer></Layers></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    CHECK(has(r.lua, ":SetTexture(0.000000, 0.000000, 0.000000, 1.000000)"));
    CHECK(has(r.lua, ":SetTexture(\"Interface\\\\Foo\""));
    CHECK(has(r.lua, ":SetVertexColor(1.000000, 0.000000, 0.000000, 1.000000)"));
    CHECK_FALSE(has(r.lua, ":SetVertexColor(0.000000, 0.000000, 0.000000"));
    CHECK(has(r.lua, ":SetTextColor(0.000000, 1.000000, 0.000000, 1.000000)"));
}

TEST_CASE("alphaMode reaches the texture as a blend mode", "[framexml][emit]") {
    // Art declared this way is a glow on black with no alpha channel of its
    // own. Dropping the attribute draws it as an opaque black shape over
    // whatever it was meant to light up.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"FooFrame\"><Layers><Layer level=\"OVERLAY\">"
        "<Texture name=\"$parentGlow\" file=\"Interface\\Glow\" alphaMode=\"ADD\"/>"
        "</Layer></Layers></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, ":SetBlendMode(\"ADD\")"));
}

TEST_CASE("A virtual frame becomes a template rather than a frame",
          "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"MyTemplate\" virtual=\"true\">"
        "<Size><AbsDimension x=\"32\" y=\"32\"/></Size></Frame>"
        "<Frame name=\"Real\" inherits=\"MyTemplate\"/></Ui>");
    const EmitResult r = emitFrameXml(root);

    REQUIRE(has(r.lua, "__WoweeTemplates[\"MyTemplate\"] = function(self)"));
    // The template must not create a frame of its own; that is the whole
    // meaning of virtual.
    REQUIRE_FALSE(has(r.lua, "CreateFrame(\"Frame\", \"MyTemplate\""));
    REQUIRE(has(r.lua, "CreateFrame(\"Frame\", \"Real\""));
    REQUIRE(has(r.lua, "__WoweeTemplates[\"MyTemplate\"]("));
}

TEST_CASE("Inheriting several templates applies them in order", "[framexml][emit]") {
    XmlNode root = parseOrFail("<Ui><Frame name=\"R\" inherits=\"A, B\"/></Ui>");
    const EmitResult r = emitFrameXml(root);
    const size_t a = r.lua.find("__WoweeTemplates[\"A\"](");
    const size_t b = r.lua.find("__WoweeTemplates[\"B\"](");
    REQUIRE(a != std::string::npos);
    REQUIRE(b != std::string::npos);
    REQUIRE(a < b);
}

TEST_CASE("Scripts bind both inline bodies and named functions",
          "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"F\"><Scripts>"
        "<OnLoad><![CDATA[ self:SetAlpha(0.5) ]]></OnLoad>"
        "<OnClick function=\"MyHandler\"/>"
        "</Scripts></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, ":SetScript(\"OnLoad\", function(self, ...)"));
    REQUIRE(has(r.lua, "self:SetAlpha(0.5)"));
    // A named handler is looked up raw and bound only when it is a function,
    // as the client's loader does ("Unknown function %s in element %s" and the
    // frame goes on). A bare global read reaches the missing-API fallback,
    // whose no-op object SetScript refuses - which lost Blizzard_Calendar.xml
    // to CalendarViewEventFrame_OnUpdate, a name 3.3.5 never defines.
    REQUIRE(has(r.lua, "rawget(_G, \"MyHandler\")"));
    REQUIRE(has(r.lua, "type(__fn) == \"function\""));
    REQUIRE(has(r.lua, ":SetScript(\"OnClick\", __fn)"));
    REQUIRE_FALSE(has(r.lua, ":SetScript(\"OnClick\", MyHandler)"));
    REQUIRE(has(r.lua, "Unknown function MyHandler in element OnClick"));
    // OnLoad is expected to run once the frame is built, which is what every
    // handler in FrameXML assumes about itself. Through the engine, which is
    // what puts `this` in scope for an interface written before 3.0.
    REQUIRE(has(r.lua, "__WoweeFireOnLoad("));
}

TEST_CASE("Referenced files are reported rather than loaded", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Script file=\"Foo.lua\"/><Include file=\"Bar.xml\"/></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(r.scriptFiles.size() == 1);
    REQUIRE(r.scriptFiles[0] == "Foo.lua");
    REQUIRE(r.includeFiles.size() == 1);
    REQUIRE(r.includeFiles[0] == "Bar.xml");
}

TEST_CASE("A script runs after the templates declared above it", "[framexml][emit]") {
    // SecureTemplates.xml, cut down: the template, then the two scripts that
    // build their manager frames from it at load.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"SecureFrameTemplate\" protected=\"true\" virtual=\"true\"/>"
        "<Script file=\"SecureStateDriver.lua\"/><Script file=\"SecureHoverDriver.lua\"/>"
        "<Frame name=\"After\"/></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(r.filesInOrder.size() == 2);
    CHECK(r.filesInOrder[0].file == "SecureStateDriver.lua");
    CHECK_FALSE(r.filesInOrder[0].include);
    CHECK(r.filesInOrder[1].file == "SecureHoverDriver.lua");
    // The template is in the Lua before the first script's place in it, and
    // the frame declared after the scripts is not.
    const std::string before = r.lua.substr(0, r.filesInOrder[0].luaOffset);
    CHECK(has(before, "__WoweeTemplates[\"SecureFrameTemplate\"] = function(self)"));
    CHECK_FALSE(has(before, "\"After\""));
    CHECK(has(r.lua.substr(r.filesInOrder[1].luaOffset), "\"After\""));
}

TEST_CASE("QuestPOIFrame is a frame type, not a template", "[framexml][emit]") {
    // WorldMapFrame.xml's quest blob frame.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"WorldMapButton\"><Frames>"
        "<QuestPOIFrame name=\"WorldMapBlobFrame\"/>"
        "</Frames></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    CHECK(has(r.lua, "CreateFrame(\"QuestPOIFrame\""));
    CHECK_FALSE(has(r.lua, "__WoweeMissingTemplate(\"QuestPOIFrame\")"));
}

TEST_CASE("Nested frames are parented to the frame containing them",
          "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Outer\"><Frames>"
        "<Button name=\"$parentBtn\"/>"
        "</Frames></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "CreateFrame(\"Button\", \"OuterBtn\", __w[1])"));
}

TEST_CASE("Strings that reach Lua are escaped", "[framexml][emit]") {
    // Texture paths are full of backslashes, and a quote in label text would
    // otherwise end the string and leave the rest as code.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"F\"><Layers><Layer>"
        "<FontString text=\"He said &quot;hi&quot;\"/>"
        "<Texture file=\"Interface\\Icons\\Foo\"/>"
        "</Layer></Layers></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "\\\"hi\\\""));
    REQUIRE(has(r.lua, "Interface\\\\Icons\\\\Foo"));
}

TEST_CASE("$parent inside a template resolves to the frame that inherits it",
          "[framexml][emit]") {
    // The subtlety that makes templates work at all. A region named $parentBg in
    // a template must become FooFrameBg on the frame inheriting it, not
    // TemplateNameBg - the template's own name is never the answer, and every
    // frame sharing that template would collide on it if it were.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"MyTemplate\" virtual=\"true\"><Layers><Layer>"
        "<Texture name=\"$parentBg\" setAllPoints=\"true\"/>"
        "</Layer></Layers></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);

    REQUIRE(has(r.lua, ":CreateTexture(\"$parentBg\""));
    REQUIRE_FALSE(has(r.lua, "\"MyTemplateBg\""));
}

TEST_CASE("A template installs OnLoad but does not run it", "[framexml][emit]") {
    // A frame is loaded once, when it is finished - not once per template it
    // is built from. Running it per template fired ChatFrameEditBoxTemplate's
    // OnLoad before the edit box's own OnLoad had set self.chatFrame, which is
    // the first thing that handler indexes.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"T\" virtual=\"true\">"
        "<Scripts><OnLoad>DoThing(self)</OnLoad></Scripts>"
        "</Frame>"
        "<Frame name=\"Real\" inherits=\"T\"/></Ui>");
    const EmitResult r = emitFrameXml(root);

    // Once, for the real frame - not inside the template body.
    const std::string fire = "__WoweeFireOnLoad(";
    size_t count = 0;
    for (size_t at = r.lua.find(fire); at != std::string::npos;
         at = r.lua.find(fire, at + 1)) ++count;
    REQUIRE(count == 1);
    REQUIRE(has(r.lua, "SetScript(\"OnLoad\""));
}

TEST_CASE("The elements of a file and the scripts in it are told apart", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"A\"><Scripts><OnLoad>x = 1</OnLoad><OnShow>oops(</OnShow></Scripts></Frame>"
        "<Script file=\"Foo.lua\"/><Script>y = 2</Script><Frame name=\"B\"/></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(r.elements.size() == 4);
    CHECK(r.elements[0].name == "A");
    CHECK(r.elements[1].name == "Script");
    CHECK(r.elements[3].name == "B");
    REQUIRE(r.filesInOrder.size() == 1);
    CHECK(r.filesInOrder[0].element == 1);
    CHECK(r.elements[1].luaOffset == r.elements[2].luaOffset);
    CHECK(r.lua.substr(r.elements[2].luaOffset, r.elements[3].luaOffset - r.elements[2].luaOffset) == "y = 2\n");
    REQUIRE(r.scripts.size() == 2);
    CHECK(r.scripts[1].name == "OnShow");
    const std::string statement = r.lua.substr(r.scripts[1].luaOffset, r.scripts[1].length);
    CHECK(statement.find(r.scripts[1].function) != std::string::npos);
    CHECK(statement.find("x = 1") == std::string::npos);
    CHECK(statement.back() == '\n');
    // A template's, which are written apart.
    XmlNode templates = parseOrFail("<Ui><Frame name=\"T\" virtual=\"true\"><Scripts><OnHide>bad(</OnHide></Scripts></Frame></Ui>");
    const EmitResult t = emitFrameXml(templates);
    REQUIRE(t.scripts.size() == 1);
    CHECK(t.lua.substr(t.scripts[0].luaOffset, t.scripts[0].length).find(t.scripts[0].function) != std::string::npos);
}

TEST_CASE("$parent skips unnamed frames to the nearest named one",
          "[framexml][emit]") {
    // An unnamed frame has no name to lend, so $parent means the nearest
    // ancestor that has one. PartyMemberPetFrameTemplate buries its
    // $parentName two unnamed frames deep and expects
    // PartyMemberFrame1PetFrameName; asking the unnamed frame gave nil and
    // named the region "Name", which nothing was looking for.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"T\" virtual=\"true\"><Frames>"
        "<Frame><Frames><Frame>"
        "<Layers><Layer><FontString name=\"$parentName\"/></Layer></Layers>"
        "</Frame></Frames></Frame>"
        "</Frames></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);

    // Named as it is made, after the first above it that has a name.
    REQUIRE(has(r.lua, ":CreateFontString(\"$parentName\""));
}

TEST_CASE("A frame can fill its parent instead of anchoring", "[framexml][emit]") {
    // Honoured for regions and ignored for frames, which is 139 declarations
    // across 53 files. An unanchored frame falls to the centre-on-parent
    // default with no size, so its centre is the screen's - PlayerFrame's name
    // sat in the middle of the world because two frames above it said
    // setAllPoints and nothing acted on it.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Outer\"><Frames>"
        "<Frame name=\"$parentInner\" setAllPoints=\"true\"/>"
        "</Frames></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, ", __w[1])"));
    REQUIRE(has(r.lua, "__WoweeXmlSetAllPoints("));
}

TEST_CASE("A Font element becomes a font object", "[framexml][emit]") {
    // Not a widget: a named set of type settings that font strings inherit by
    // name, and SetFontObject reads height and colour off it. FrameXML defines
    // 42 of them and every label inherits one.
    XmlNode root = parseOrFail(
        "<Ui>"
        "<Font name=\"Base\" font=\"Fonts\\\\FRIZQT__.TTF\" virtual=\"true\">"
        "<FontHeight><AbsValue val=\"10\"/></FontHeight>"
        "<Color r=\"1\" g=\"0.8\" b=\"0\"/>"
        "</Font>"
        "<Font name=\"Derived\" inherits=\"Base\" virtual=\"true\">"
        "<FontHeight><AbsValue val=\"16\"/></FontHeight>"
        "</Font>"
        "</Ui>");
    const EmitResult r = emitFrameXml(root);

    REQUIRE(has(r.lua, "Base.height = 10"));
    REQUIRE(has(r.lua, "Base.r = 1"));
    // It follows the other, and the height stated here is its own.
    REQUIRE(has(r.lua, "Derived:SetFontObject(base)"));
    REQUIRE(r.lua.find("Derived:SetFontObject(base)") < r.lua.find("Derived.height = 16"));
    REQUIRE(has(r.lua, "Derived.__own = {[1] = true}"));
    REQUIRE(has(r.lua, "Base.__own = {[1] = true, [4] = true}"));
    // A font object is not a frame.
    REQUIRE_FALSE(has(r.lua, "CreateFrame(\"Font\""));
}

TEST_CASE("A slider carries its range, step and grip", "[framexml][emit]") {
    // The range is set before the value, or the value is clamped against a
    // default range it was never meant to sit in. The thumb is a region like
    // button art, handed to the setter afterwards.
    XmlNode root = parseOrFail(
        "<Ui><Slider name=\"S\" minValue=\"0\" maxValue=\"100\" valueStep=\"5\""
        " defaultValue=\"20\" orientation=\"VERTICAL\">"
        "<ThumbTexture name=\"$parentThumb\" file=\"Art\\\\Grip\"/>"
        "</Slider></Ui>");
    const EmitResult r = emitFrameXml(root);

    REQUIRE(has(r.lua, ":SetMinMaxValues("));
    REQUIRE(has(r.lua, ":SetValueStep("));
    REQUIRE(has(r.lua, ":SetOrientation(\"VERTICAL\")"));
    REQUIRE(has(r.lua, ":SetThumbTexture("));
    REQUIRE(r.lua.find(":SetMinMaxValues(") < r.lua.find(":SetValue("));
}

TEST_CASE("A slider that names no step gets 0.001", "[framexml][emit]") {
    // ValueStep defaults to 0.001 for every <Slider> read.
    XmlNode root = parseOrFail("<Ui><Slider name=\"S\"/></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, ":SetValueStep(0.001)"));
}

TEST_CASE("A bar's range is read only when both ends are given", "[framexml][emit]") {
    // StatusBar and Slider read minValue only
    // together with maxValue, and defaultValue only inside that.
    XmlNode root = parseOrFail(
        "<Ui><StatusBar name=\"B\" minValue=\"0\" defaultValue=\"5\"/></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE_FALSE(has(r.lua, ":SetMinMaxValues("));
    REQUIRE_FALSE(has(r.lua, ":SetValue("));
}

TEST_CASE("An edit box's byte limit comes from its font string", "[framexml][emit]") {
    // The client reads bytes= off the <FontString> inside an <EditBox>.
    XmlNode root = parseOrFail(
        "<Ui><EditBox name=\"E\" letters=\"10\"><FontString inherits=\"ChatFontNormal\" bytes=\"64\"/>"
        "</EditBox></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, ":SetMaxLetters(10)"));
    REQUIRE(has(r.lua, ":SetMaxBytes(64)"));
}

TEST_CASE("A frame's id becomes SetID", "[framexml][emit]") {
    // How a frame in a numbered set knows which one it is. FrameXML builds
    // names out of it - PartyMemberFrame_RefreshPetDebuffs reaches for
    // _G["PartyMemberFrame" .. self:GetID() .. "PetFrame"] - and 848 of these
    // are declared across 57 files.
    XmlNode root = parseOrFail("<Ui><Frame name=\"F\" id=\"3\"/></Ui>");
    REQUIRE(has(emitFrameXml(root).lua, ":SetID(3)"));
}

TEST_CASE("parentKey binds a region to a field on its owner", "[framexml][emit]") {
    // How FrameXML's handlers reach their own pieces: QuestHonorFrameTemplate's
    // OnLoad opens with self.icon:SetTexture(...), and the icon is bound only
    // by parentKey="icon" on the texture. Ignoring the attribute left all 242
    // of those fields nil across 31 files.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Panel\">"
        "<Layers><Layer><Texture name=\"$parentIcon\" parentKey=\"icon\"/></Layer></Layers>"
        "<Frames><Frame name=\"$parentBar\" parentKey=\"bar\"/></Frames>"
        "</Frame></Ui>");
    const EmitResult r = emitFrameXml(root);

    REQUIRE(has(r.lua, "[\"icon\"] = "));
    REQUIRE(has(r.lua, "[\"bar\"] = "));
}

TEST_CASE("A template that inherits another applies it too", "[framexml][emit]") {
    // Templates are built from other templates constantly - 217 of FrameXML's
    // virtual frames inherit one - and the virtual branch used to return before
    // inherits was ever emitted. InterfaceOptionsListButtonTemplate silently
    // dropped the OptionsListButtonTemplate it is built on, so it arrived with
    // no highlight texture and no size.
    XmlNode root = parseOrFail(
        "<Ui><Button name=\"Derived\" inherits=\"Base\" virtual=\"true\">"
        "<Scripts><OnClick function=\"Foo\"/></Scripts>"
        "</Button></Ui>");
    const EmitResult r = emitFrameXml(root);

    REQUIRE(has(r.lua, "__WoweeTemplates[\"Derived\"] = function(self)"));
    REQUIRE(has(r.lua, "__WoweeTemplates[\"Base\"](self)"));
    // Before the body, so the template's own settings win over the base's.
    REQUIRE(r.lua.find("__WoweeTemplates[\"Base\"](self)") <
            r.lua.find("SetScript(\"OnClick\""));
}

TEST_CASE("A frame's own $parent anchor means its parent, not itself",
          "[framexml][emit]") {
    // A sibling reference. VideoOptionsFrameCancel anchors to $parentApply,
    // meaning the Apply button beside it on the frame holding both - not a
    // child of the Cancel button. Resolving it against the button's own name
    // produced VideoOptionsFrameCancelApply, which nothing is called, so the
    // anchor silently fell back to the parent and the button sat in the wrong
    // place. Regions are the other way round and must keep working.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Panel\"><Frames>"
        "<Button name=\"$parentCancel\"><Anchors>"
        "<Anchor point=\"BOTTOMRIGHT\" relativeTo=\"$parentApply\"/>"
        "</Anchors></Button>"
        "</Frames><Layers><Layer>"
        "<Texture name=\"$parentBg\"/>"
        "</Layer></Layers></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);

    REQUIRE(has(r.lua, "\"PanelApply\""));
    REQUIRE_FALSE(has(r.lua, "\"PanelCancelApply\""));
    // The region still names itself after the frame that owns it.
    REQUIRE(has(r.lua, "\"PanelBg\""));
}

TEST_CASE("Button art declared outside a Layer is still created",
          "[framexml][emit]") {
    // <NormalTexture> and <ButtonText> are regions like any other, just
    // declared as their own element with an implied layer and a setter. The
    // emitter ignored all of them, so the names they declare never existed -
    // _G["DropDownList1Button1NormalText"] among them, which is what stopped
    // UIDropDownMenu loading. The highlight belongs on its own layer, and the
    // label above the art rather than under it.
    XmlNode root = parseOrFail(
        "<Ui><Button name=\"MyButton\">"
        "<NormalTexture name=\"$parentNormalTexture\" file=\"Art\\\\Face\"/>"
        "<HighlightTexture name=\"$parentHighlight\"/>"
        "<ButtonText name=\"$parentNormalText\"/>"
        "</Button></Ui>");
    const EmitResult r = emitFrameXml(root);

    REQUIRE(has(r.lua, "\"MyButtonNormalTexture\""));
    REQUIRE(has(r.lua, "\"MyButtonNormalText\""));
    REQUIRE(has(r.lua, ":SetNormalTexture("));
    REQUIRE(has(r.lua, ":SetFontString("));
    REQUIRE(has(r.lua, "\"HIGHLIGHT\""));
    REQUIRE(has(r.lua, "\"OVERLAY\""));
    // A font string, not a texture - the element name does not say so.
    REQUIRE(has(r.lua, "CreateFontString(\"MyButtonNormalText\""));
}

TEST_CASE("Button art is made in the file's order, so it can anchor to the label before it",
          "[framexml][emit]") {
    // AuctionSortButtonTemplate declares its label first and the sort
    // arrow after it, anchored to the label's right. Made in a fixed order -
    // the art before the label - the arrow found no $parentText and hung at
    // the button's right edge. The button's loader walks the children as they
    // stand in the file.
    XmlNode root = parseOrFail(
        "<Ui><Button name=\"Sort\">"
        "<ButtonText name=\"$parentText\"/>"
        "<NormalTexture name=\"$parentArrow\">"
        "<Anchors><Anchor point=\"LEFT\" relativeTo=\"$parentText\" relativePoint=\"RIGHT\"/></Anchors>"
        "</NormalTexture>"
        "<HighlightTexture name=\"$parentHighlight\"/>"
        "</Button></Ui>");
    const std::string lua = emitFrameXml(root).lua;
    const size_t text = lua.find("CreateFontString(\"SortText\"");
    const size_t arrow = lua.find("\"SortArrow\"");
    const size_t light = lua.find("\"SortHighlight\"");
    REQUIRE(text != std::string::npos);
    REQUIRE(arrow != std::string::npos);
    REQUIRE(light != std::string::npos);
    CHECK(text < arrow);
    CHECK(arrow < light);
    // The table's order where the file has it so, and one of each.
    XmlNode plain = parseOrFail(
        "<Ui><Button name=\"P\">"
        "<NormalTexture name=\"$parentN\"/><NormalTexture name=\"$parentN2\"/>"
        "<ButtonText name=\"$parentT\"/>"
        "</Button></Ui>");
    const std::string plua = emitFrameXml(plain).lua;
    CHECK(plua.find("\"PN\"") < plua.find("\"PT\""));
    CHECK(plua.find("\"PN2\"") == std::string::npos);
}

TEST_CASE("A nested frame in a template also resolves $parent at replay time",
          "[framexml][emit]") {
    // The same rule as the region above, and it was the region that had it. A
    // child frame named $parentScrollBar was emitted with the template's own
    // name baked in, so every scroll frame in FrameXML created a global called
    // UIPanelScrollFrameTemplateScrollBar and overwrote the last one, while the
    // _G[self:GetName().."ScrollBar"] its handlers look up never existed. That
    // one line accounted for most of the files that would not load.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"MyTemplate\" virtual=\"true\"><Frames>"
        "<Frame name=\"$parentScrollBar\"/>"
        "</Frames></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);

    REQUIRE(has(r.lua, "\"$parentScrollBar\""));
    REQUIRE_FALSE(has(r.lua, "\"MyTemplateScrollBar\""));
}

TEST_CASE("Outside a template $parent is resolved when emitted",
          "[framexml][emit]") {
    // No reason to defer it where the owning frame is already known; a literal
    // keeps the generated code readable.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"FooFrame\"><Layers><Layer>"
        "<Texture name=\"$parentBg\"/></Layer></Layers></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "\"FooFrameBg\""));
    REQUIRE_FALSE(has(r.lua, "$parent"));
}

TEST_CASE("A nested frame anchors to its container, not the screen",
          "[framexml][emit]") {
    // FrameXML nests constantly, and an unqualified anchor means "my parent".
    // Reading it as UIParent puts anything inside a panel somewhere else on the
    // screen entirely.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Outer\"><Frames>"
        "<StatusBar name=\"$parentBar\"><Anchors>"
        "<Anchor point=\"BOTTOMLEFT\" relativePoint=\"BOTTOMLEFT\">"
        "<Offset><AbsDimension x=\"5\" y=\"5\"/></Offset></Anchor>"
        "</Anchors></StatusBar>"
        "</Frames></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "CreateFrame(\"StatusBar\", \"OuterBar\", __w[1])"));
    REQUIRE(has(r.lua, ", \"BOTTOMLEFT\", __w[1],"));
    REQUIRE_FALSE(has(r.lua, ", \"BOTTOMLEFT\", UIParent,"));
}

TEST_CASE("An anchor inside a template resolves its parent at replay time",
          "[framexml][emit]") {
    // The containing frame is not known while emitting a template - it is
    // whichever frame inherits it - so the parent has to be asked for then.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"T\" virtual=\"true\"><Anchors>"
        "<Anchor point=\"CENTER\"/></Anchors></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "self:GetParent()"));
}

TEST_CASE("A FontString's inherits names a font object, not a template",
          "[framexml][emit]") {
    // Frames inherit templates; FontStrings inherit shared font objects, and
    // that is where their size and colour come from. FrameXML does it more than
    // three thousand times, so treating it as a template would leave every
    // label the same size in the same colour.
    //
    // It is not either/or, though: FrameXML declares virtual FontStrings too,
    // and the name alone does not say which kind it is. So the emitted line
    // asks - but a font object must still reach SetFontObject, which is what
    // this checks.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"F\"><Layers><Layer>"
        "<FontString name=\"$parentT\" inherits=\"GameFontNormalLarge\" text=\"Hi\"/>"
        "</Layer></Layers></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, ":SetFontObject(\"GameFontNormalLarge\")"));
    REQUIRE(has(r.lua, "else "));
}

TEST_CASE("A virtual Texture becomes a template a region can inherit",
          "[framexml][emit]") {
    // Twenty-two of these sit at the top level of FrameXML - the dialog
    // button's normal, pushed and highlight art among them. None was emitted,
    // so every button inheriting its art had none.
    XmlNode root = parseOrFail(
        "<Ui>"
        "<Texture name=\"DialogButtonNormalTexture\" file=\"Interface\\Up\" virtual=\"true\"/>"
        "<Frame name=\"F\"><Layers><Layer>"
        "<Texture name=\"$parentArt\" inherits=\"DialogButtonNormalTexture\"/>"
        "</Layer></Layers></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "__WoweeTemplates[\"DialogButtonNormalTexture\"] = function(self)"));
    REQUIRE(has(r.lua, "self:SetTexture(\"Interface\\\\Up\""));
    REQUIRE(has(r.lua, "__WoweeTemplates[\"DialogButtonNormalTexture\"](__w[2])"));
}

TEST_CASE("A Texture's inherits is not treated as a font object",
          "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"F\"><Layers><Layer>"
        "<Texture name=\"$parentTex\" inherits=\"SomeTextureTemplate\"/>"
        "</Layer></Layers></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE_FALSE(has(r.lua, "SetFontObject"));
}

TEST_CASE("Handler bodies get their arguments by name", "[framexml][emit]") {
    // Blizzard's inline scripts use their argument names without declaring
    // them. Passed positionally instead, an OnUpdate body's `elapsed` is nil
    // and the first arithmetic on it fails - which is most of FrameXML's
    // OnUpdate handlers.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"F\"><Scripts>"
        "<OnUpdate><![CDATA[ self.t = (self.t or 0) + elapsed ]]></OnUpdate>"
        "<OnClick><![CDATA[ if button == \"LeftButton\" then self:Hide() end ]]></OnClick>"
        "<OnEvent><![CDATA[ if event == \"PLAYER_LOGIN\" then self:Show() end ]]></OnEvent>"
        "<OnValueChanged><![CDATA[ self:SetAlpha(value) ]]></OnValueChanged>"
        "</Scripts></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);

    REQUIRE(has(r.lua, "function(self, elapsed, ...)"));
    REQUIRE(has(r.lua, "function(self, button, down, ...)"));
    REQUIRE(has(r.lua, "function(self, event,"));
    REQUIRE(has(r.lua, "function(self, value, ...)"));
    REQUIRE_FALSE(has(r.lua, "local arg1, arg2, arg3, arg4 = ..."));
}

// The names are the client's: a body saying any other reads a global, which is
// nil - ScrollingEdit's caret height was, in every multi-line box, and
// OnTextChanged never knew who typed.
TEST_CASE("Handler bodies get the client's argument names", "[framexml][emit]") {
    const std::pair<const char*, const char*> kNames[] = {
        {"OnCursorChanged", "self, x, y, w, h"},
        {"OnTextChanged", "self, userInput"},
        {"OnSizeChanged", "self, w, h"},
        {"PreClick", "self, button, down"},
        {"PostClick", "self, button, down"},
        {"OnDragStart", "self, button"},
        {"OnChar", "self, text"},
        {"OnCharComposition", "self, text"},
        {"OnInputLanguageChanged", "self, language"},
        {"OnAttributeChanged", "self, name, value"},
        {"OnHyperlinkClick", "self, link, text, button"},
        {"OnHyperlinkEnter", "self, link, text"},
        {"OnHyperlinkLeave", "self, link, text"},
        {"OnTooltipAddMoney", "self, cost, maxcost"},
        {"OnMinMaxChanged", "self, min, max"},
        {"OnScrollRangeChanged", "self, xrange, yrange"},
        {"OnStop", "self, requested"},
        {"OnFinished", "self, requested"},
        {"OnLoop", "self, loopState"},
        {"OnMouseWheel", "self, delta"},
    };
    for (const auto& [script, names] : kNames) {
        XmlNode root = parseOrFail(std::string("<Ui><EditBox name=\"F\"><Scripts><") + script +
                                   ">Foo(self)</" + script + "></Scripts></EditBox></Ui>");
        const EmitResult r = emitFrameXml(root);
        INFO(script);
        CHECK(has(r.lua, (std::string("function(") + names + ", ...)").c_str()));
    }
}

TEST_CASE("A handler with no named arguments still takes self",
          "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"F\"><Scripts>"
        "<OnShow><![CDATA[ self:SetAlpha(1) ]]></OnShow>"
        "</Scripts></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "function(self, ...)"));
}

TEST_CASE("Every handler is vararg whatever its named arguments",
          "[framexml][emit]") {
    // A body is free to use `...` whatever handler it belongs to, and a
    // parameter list without it does not merely lose the values - it fails to
    // compile, taking the whole template with it.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"F\"><Scripts>"
        "<OnEvent><![CDATA[ local a, b = ...; self:SetAlpha(1) ]]></OnEvent>"
        "<OnUpdate><![CDATA[ local x = select(1, ...) ]]></OnUpdate>"
        "</Scripts></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "function(self, elapsed, ...)"));
    REQUIRE(has(r.lua, "function(self, event,"));
    // Both signatures end in varargs.
    size_t at = 0, sigs = 0;
    while ((at = r.lua.find(", ...)", at)) != std::string::npos) { ++sigs; at += 5; }
    REQUIRE(sigs >= 2);
}

TEST_CASE("A $parent relativeTo becomes a name, not a bare symbol",
          "[framexml][emit]") {
    // $parentBg is not a Lua identifier. Pasted in as one it is a syntax error,
    // which does not lose the anchor - it loses the whole file.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"FooFrame\"><Layers><Layer>"
        "<Texture name=\"$parentBg\"/>"
        "<Texture name=\"$parentIcon\"><Anchors>"
        "<Anchor point=\"LEFT\" relativeTo=\"$parentBg\" relativePoint=\"RIGHT\"/>"
        "</Anchors></Texture>"
        "</Layer></Layers></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE_FALSE(has(r.lua, "$parent"));
    REQUIRE(has(r.lua, "\"FooFrameBg\""));
}

TEST_CASE("Temporaries do not run into Lua's local-variable limit",
          "[framexml][emit]") {
    // Lua allows 200 locals per function. A large file declares far more
    // widgets than that, and going over does not degrade - the whole chunk
    // refuses to compile. FriendsFrame and InterfaceOptionsPanels both did.
    std::string xml = "<Ui><Frame name=\"Big\"><Layers><Layer>";
    for (int i = 0; i < 300; ++i) {
        xml += "<Texture name=\"$parentT" + std::to_string(i) + "\"/>";
    }
    xml += "</Layer></Layers></Frame></Ui>";
    XmlNode root = parseOrFail(xml);
    const EmitResult r = emitFrameXml(root);

    // One table, not three hundred locals.
    REQUIRE(has(r.lua, "local __w = {}"));
    size_t locals = 0, at = 0;
    while ((at = r.lua.find("local ", at)) != std::string::npos) { ++locals; at += 6; }
    REQUIRE(locals == 1);
}

TEST_CASE("An empty function attribute is not emitted as a handler name",
          "[framexml][emit]") {
    // SetScript("X", ) is a syntax error, so this loses the whole file rather
    // than the one handler.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"F\"><Scripts>"
        "<OnMouseWheel function=\"\"/>"
        "<OnShow function=\"RealHandler\"/>"
        "</Scripts></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE_FALSE(has(r.lua, "SetScript(\"OnMouseWheel\", )"));
    REQUIRE(has(r.lua, "rawget(_G, \"RealHandler\")"));
    REQUIRE(has(r.lua, "SetScript(\"OnShow\", __fn)"));
}

TEST_CASE("$parent follows the parent attribute, not the file structure",
          "[framexml][emit]") {
    // A frame written at the top level with parent="Something" belongs to that
    // frame, and its $parent means it. WorldMapTitleButton is declared this way
    // and anchors to $parentMiniBorderLeft - the world map's own border. Taken
    // from where it sits in the file instead, there is no containing frame to
    // name, so $parent collapsed to the bare suffix and SetPoint looked up a
    // global that nothing has.
    XmlNode root = parseOrFail(
        "<Ui>"
        "<Frame name=\"Panel\"><Layers><Layer>"
        "<Texture name=\"$parentEdge\" file=\"Interface\\Edge\"/>"
        "</Layer></Layers></Frame>"
        "<Button name=\"PanelTitle\" parent=\"Panel\">"
        "<Anchors><Anchor point=\"TOPLEFT\" relativeTo=\"$parentEdge\"/></Anchors>"
        "</Button></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "CreateTexture(\"PanelEdge\""));
    REQUIRE(has(r.lua, ", \"TOPLEFT\", \"PanelEdge\""));
    REQUIRE_FALSE(has(r.lua, "\"Edge\""));
}

TEST_CASE("What an unnamed owner's $parent is, is known as it is made",
          "[framexml][emit]") {
    // Inside a template the owner is not known until replay. If the frame inheriting
    // it has no name, the next one above that has lends its own - never the bare
    // suffix, which published ContainerFrameTemplate's portrait as "Portrait".
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"T\" virtual=\"true\"><Layers><Layer>"
        "<Texture name=\"$parentPortrait\"><Anchors><Anchor point=\"LEFT\" relativeTo=\"$ParentBg\"/></Anchors></Texture>"
        "</Layer></Layers></Frame>"
        "<Frame><Layers><Layer><Texture name=\"$PARENTArt\"/></Layer></Layers>"
        "<Frames><Frame name=\"$parentKid\"><Frames><Frame name=\"$parentOwn\"/></Frames></Frame></Frames></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "\"$parentPortrait\""));
    REQUIRE(has(r.lua, "\"$ParentBg\""));
    REQUIRE(has(r.lua, "\"$PARENTArt\""));
    REQUIRE(has(r.lua, "\"$parentKid\""));
    REQUIRE(has(r.lua, "\"$parentOwn\""));
    REQUIRE_FALSE(has(r.lua, "\"Portrait\""));
    REQUIRE_FALSE(has(r.lua, "\"Kid"));
}

TEST_CASE("A frame with hover handlers takes the mouse without saying so",
          "[framexml][emit]") {
    // Blizzard's StatFrameTemplate carries OnEnter and OnLeave and no
    // enableMouse, and the character sheet's stat tooltips depend on it.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Stat\">"
        "<Scripts><OnEnter>Tip(self)</OnEnter><OnLeave>Hide()</OnLeave></Scripts>"
        "</Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "EnableMouse(true)"));
}

TEST_CASE("An explicit enableMouse=false is not overridden by a hover handler",
          "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Quiet\" enableMouse=\"false\">"
        "<Scripts><OnEnter>Tip(self)</OnEnter></Scripts>"
        "</Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "EnableMouse(false)"));
    REQUIRE_FALSE(has(r.lua, "EnableMouse(true)"));
}

TEST_CASE("A drag handler also asks for the mouse", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Draggable\">"
        "<Scripts><OnMouseDown>Grab(self)</OnMouseDown></Scripts>"
        "</Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "EnableMouse(true)"));
}

TEST_CASE("The wheel is its own switch, not the mouse", "[framexml][emit]") {
    // A scrolling frame takes the wheel without taking clicks: enabling the
    // mouse as well would have it swallow clicks meant for what is under it.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Scroller\">"
        "<Scripts><OnMouseWheel>Scroll(self)</OnMouseWheel></Scripts>"
        "</Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "EnableMouseWheel(true)"));
    REQUIRE_FALSE(has(r.lua, "EnableMouse(true)"));
}

TEST_CASE("An explicit enableMouseWheel is honoured", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"NoScroll\" enableMouseWheel=\"false\">"
        "<Scripts><OnMouseWheel>Scroll(self)</OnMouseWheel></Scripts>"
        "</Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "EnableMouseWheel(false)"));
    REQUIRE_FALSE(has(r.lua, "EnableMouseWheel(true)"));
}

TEST_CASE("A frame with no hover handlers is left alone", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Plain\">"
        "<Scripts><OnShow>Nothing()</OnShow></Scripts>"
        "</Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE_FALSE(has(r.lua, "EnableMouse"));
}

TEST_CASE("A Backdrop element becomes a SetBackdrop call", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Panel\">"
        "<Backdrop bgFile=\"bg.blp\" edgeFile=\"edge.blp\" tile=\"true\">"
        "<BackgroundInsets><AbsInset left=\"11\" right=\"12\" top=\"13\" bottom=\"14\"/></BackgroundInsets>"
        "<TileSize><AbsValue val=\"32\"/></TileSize>"
        "<EdgeSize><AbsValue val=\"16\"/></EdgeSize>"
        "</Backdrop></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "SetBackdrop("));
    REQUIRE(has(r.lua, "bgFile=\"bg.blp\""));
    REQUIRE(has(r.lua, "edgeFile=\"edge.blp\""));
    REQUIRE(has(r.lua, "tile=true"));
    REQUIRE(has(r.lua, "tileSize=32"));
    REQUIRE(has(r.lua, "edgeSize=16"));
    REQUIRE(has(r.lua, "insets={left=11, right=12, top=13, bottom=14}"));
}

TEST_CASE("A Backdrop with only an edge file still emits", "[framexml][emit]") {
    // 17 of the 77 in FrameXML have no bgFile: a border and nothing behind it.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Edged\">"
        "<Backdrop edgeFile=\"edge.blp\" tile=\"false\">"
        "<EdgeSize><AbsValue val=\"8\"/></EdgeSize>"
        "</Backdrop></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "SetBackdrop("));
    REQUIRE(has(r.lua, "edgeSize=8"));
    REQUIRE(has(r.lua, "tile=false"));
    REQUIRE_FALSE(has(r.lua, "bgFile="));
}

TEST_CASE("A Backdrop's Color and BorderColor follow its SetBackdrop", "[framexml][emit]") {
    // The client reads both children; SetBackdrop resets the colours to white,
    // so the setters have to come after it.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Tinted\">"
        "<Backdrop edgeFile=\"edge.blp\">"
        "<Color r=\"0\" g=\"0\" b=\"0\" a=\"0.5\"/>"
        "<BorderColor r=\"0.4\" g=\"0.4\" b=\"0.4\"/>"
        "</Backdrop></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    const size_t backdrop = r.lua.find("SetBackdrop(");
    const size_t colour = r.lua.find("SetBackdropColor(0.000000, 0.000000, 0.000000, 0.500000)");
    const size_t border = r.lua.find("SetBackdropBorderColor(0.400000, 0.400000, 0.400000, 1.000000)");
    REQUIRE(backdrop != std::string::npos);
    REQUIRE(colour != std::string::npos);
    REQUIRE(border != std::string::npos);
    CHECK(colour > backdrop);
    CHECK(border > backdrop);
}

TEST_CASE("A frame with no Backdrop emits no SetBackdrop", "[framexml][emit]") {
    XmlNode root = parseOrFail("<Ui><Frame name=\"Bare\"/></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE_FALSE(has(r.lua, "SetBackdrop"));
}

// A texture's alpha comes after all else; A string's before its colour.
TEST_CASE("a region's alpha is set in its place", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Dim\"><Layers><Layer>"
        "<Texture name=\"A\" file=\"x\" alpha=\"0.25\" inherits=\"T\"><Color r=\"1\" g=\"0\" b=\"0\"/></Texture>"
        "<FontString name=\"B\" alpha=\"0.75\" inherits=\"F\"><Color r=\"0\" g=\"1\" b=\"0\"/></FontString>"
        "</Layer></Layers></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    const auto at = [&](const char* what) {
        const size_t i = r.lua.find(what);
        REQUIRE(i != std::string::npos);
        return i;
    };
    CHECK(at(":SetVertexColor(") < at(":SetAlpha(0.25)"));
    CHECK(at("__WoweeTemplates[\"T\"](") < at(":SetAlpha(0.25)"));
    CHECK(at("SetFontObject(\"F\")") < at(":SetAlpha(0.75)"));
    CHECK(at(":SetAlpha(0.75)") < at(":SetTextColor("));
}

TEST_CASE("A declared alpha reaches SetAlpha", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Dim\" alpha=\"0.5\">"
        "<Layers><Layer><Texture name=\"$parentTex\" alpha=\"0.25\"/></Layer></Layers>"
        "</Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "SetAlpha(0.5)"));
    REQUIRE(has(r.lua, "SetAlpha(0.25)"));
}

TEST_CASE("justifyV reaches the font string", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"F\"><Layers><Layer>"
        "<FontString name=\"$parentTop\" justifyV=\"TOP\" justifyH=\"LEFT\"/>"
        "</Layer></Layers></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "SetJustifyV(\"TOP\")"));
    REQUIRE(has(r.lua, "SetJustifyH(\"LEFT\")"));
}

TEST_CASE("A button's NormalFont reaches its label", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Button name=\"Btn\">"
        "<NormalFont style=\"GameFontNormal\"/>"
        "</Button></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "SetNormalFontObject(\"GameFontNormal\")"));
}

TEST_CASE("HitRectInsets become a SetHitRectInsets call", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Panel\">"
        "<HitRectInsets><AbsInset left=\"0\" right=\"30\" top=\"0\" bottom=\"45\"/></HitRectInsets>"
        "</Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "SetHitRectInsets(0, 30, 0, 45)"));
}

TEST_CASE("A font object's Shadow reaches the table", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Font name=\"Shadowed\" font=\"F.ttf\">"
        "<FontHeight><AbsValue val=\"12\"/></FontHeight>"
        "<Shadow><Offset><AbsDimension x=\"1\" y=\"-1\"/></Offset>"
        "<Color r=\"0\" g=\"0\" b=\"0\" a=\"1\"/></Shadow>"
        "</Font></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "Shadowed.shadowX = 1"));
    REQUIRE(has(r.lua, "Shadowed.shadowY = -1"));
    REQUIRE(has(r.lua, "Shadowed.shadowA = 1"));
}

TEST_CASE("A font object without a Shadow says nothing about one",
          "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Font name=\"Plain\" font=\"F.ttf\">"
        "<FontHeight><AbsValue val=\"12\"/></FontHeight></Font></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE_FALSE(has(r.lua, "shadow"));
}

TEST_CASE("An Animations block becomes group and animation calls",
          "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Pulse\">"
        "<Animations><AnimationGroup name=\"$parentGroup\" looping=\"BOUNCE\">"
        "<Alpha change=\"-0.7\" duration=\"0.75\" order=\"1\" startDelay=\"0.2\"/>"
        "<Translation offsetX=\"10\" offsetY=\"-5\" duration=\"1\"/>"
        "</AnimationGroup></Animations></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "CreateAnimationGroup(\"$parentGroup\")"));
    REQUIRE(has(r.lua, "SetLooping(\"BOUNCE\")"));
    REQUIRE(has(r.lua, "CreateAnimation(\"Alpha\")"));
    REQUIRE(has(r.lua, "SetChange(-0.7)"));
    REQUIRE(has(r.lua, "SetStartDelay(0.2)"));
    REQUIRE(has(r.lua, "CreateAnimation(\"Translation\")"));
    REQUIRE(has(r.lua, "SetOffset(10, -5)"));
    // The vars are table slots, not names: "local __w[3]" would not parse.
    REQUIRE_FALSE(has(r.lua, "local __w["));
}

TEST_CASE("An animation's delays, rotation and path are carried", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"F\"><Animations><AnimationGroup initialOffsetX=\"3\">"
        "<Rotation degrees=\"90\" endDelay=\"0.5\"><Origin point=\"TOP\"/></Rotation>"
        "<Path curve=\"SMOOTH\"><ControlPoints><ControlPoint offsetX=\"10\" order=\"1\"/></ControlPoints></Path>"
        "</AnimationGroup></Animations></Frame></Ui>");
    const std::string lua = emitFrameXml(root).lua;
    REQUIRE(has(lua, ":SetInitialOffset(3, 0)"));
    REQUIRE(has(lua, ":SetEndDelay(0.5)"));
    REQUIRE(has(lua, ":SetDegrees(90)"));
    REQUIRE(has(lua, ":SetOrigin(\"TOP\""));
    REQUIRE(has(lua, ":CreateAnimation(\"Path\")"));
    REQUIRE(has(lua, ":SetCurve(\"SMOOTH\")"));
    REQUIRE(has(lua, ":CreateControlPoint(nil, nil, 1)"));
    REQUIRE(has(lua, ":SetOffset(10, 0)"));
}

TEST_CASE("horizTile= and vertTile= tile a texture", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"F\"><Layers><Layer><Texture name=\"T\" file=\"x\" horizTile=\"true\" vertTile=\"false\"/>"
        "</Layer></Layers></Frame></Ui>");
    const std::string lua = emitFrameXml(root).lua;
    REQUIRE(has(lua, ":SetHorizTile(true)"));
    REQUIRE(has(lua, ":SetVertTile(false)"));
}

TEST_CASE("indented= sets a font string's wrapped lines in", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"F\"><Layers><Layer><FontString name=\"T\" indented=\"true\"/>"
        "</Layer></Layers></Frame></Ui>");
    REQUIRE(has(emitFrameXml(root).lua, ":SetIndentedWordWrap(true)"));
}

TEST_CASE("a message frame's own font takes nonspacewrap and indented (T372)", "[framexml][emit]") {
    // ChatFrameTemplate: <FontString inherits="ChatFontNormal" justifyH="LEFT"
    // indented="true" nonspacewrap="true"/> straight inside the frame - its
    // font instance, which keeps both flags.
    XmlNode root = parseOrFail(
        "<Ui><ScrollingMessageFrame name=\"C\">"
        "<FontString inherits=\"ChatFontNormal\" justifyH=\"LEFT\" indented=\"true\" nonspacewrap=\"true\"/>"
        "</ScrollingMessageFrame></Ui>");
    const std::string lua = emitFrameXml(root).lua;
    // nonspacewrap through the loader's own setter: a ScrollingMessageFrame has
    // no SetNonSpaceWrap method, and calling one left every chat frame unbuilt
    // (T378).
    CHECK(has(lua, "__WoweeXmlSetNonSpaceWrap("));
    CHECK_FALSE(has(lua, ":SetNonSpaceWrap("));
    CHECK(has(lua, ":SetIndentedWordWrap(true)"));
    // Every method the emitted code calls is one a ScrollingMessageFrame has
    // (its type's, Frame's, Region's, Object's - widget_types.hpp).
    std::set<std::string> methods;
    for (const char* type : {"ScrollingMessageFrame", "Frame", "Region", "Object"}) {
        for (const auto& t : wowee::addons::kWidgetTypes) {
            if (std::string(t.name) != type) continue;
            std::istringstream words(t.methods);
            for (std::string w; words >> w;) methods.insert(w);
        }
    }
    for (size_t at = lua.find(':'); at != std::string::npos; at = lua.find(':', at + 1)) {
        size_t end = at + 1;
        while (end < lua.size() && (std::isalnum(static_cast<unsigned char>(lua[end])) || lua[end] == '_')) ++end;
        if (end == at + 1 || end >= lua.size() || lua[end] != '(') continue;
        const std::string name = lua.substr(at + 1, end - at - 1);
        INFO(name);
        CHECK(methods.count(name) == 1);
    }
}

TEST_CASE("A TitleRegion is the frame's own title region", "[framexml][emit]") {
    // The client builds a region and lays it out; a press in it moves the
    // frame. No drag scripts are written for it, and a window that is merely
    // toplevel and movable is not given a body drag.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Loot\" toplevel=\"true\" movable=\"true\">"
        "<TitleRegion setAllPoints=\"true\"/></Frame>"
        "<Frame name=\"Sheet\" toplevel=\"true\" movable=\"true\"/></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, ":CreateTitleRegion()"));
    REQUIRE(has(r.lua, "__WoweeXmlSetAllPoints(__w[1]:GetTitleRegion(), "));
    REQUIRE_FALSE(has(r.lua, "RegisterForDrag(\"LeftButton\")"));
    REQUIRE_FALSE(has(r.lua, "StartMoving()"));
}

TEST_CASE("PushedTextOffset reaches the button", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Button name=\"Btn\">"
        "<PushedTextOffset><AbsDimension x=\"1\" y=\"-1\"/></PushedTextOffset>"
        "</Button></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "SetPushedTextOffset(1, -1)"));
}

TEST_CASE("Element names are matched without regard to case",
          "[framexml][emit]") {
    // Blizzard's own floatingchatframe.xml declares <Fontstring>, and WoW's
    // parser does not care. Addons are written less carefully still.
    XmlNode root = parseOrFail(
        "<Ui><frame name=\"Mixed\"><layers><Layer>"
        "<Fontstring name=\"$parentLabel\" text=\"hi\"/>"
        "</Layer></layers></frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "CreateFrame(\"Frame\", \"Mixed\""));
    REQUIRE(has(r.lua, "CreateFontString"));
    REQUIRE(r.warnings.empty());
}

TEST_CASE("An element nobody knows is still reported", "[framexml][emit]") {
    // Canonicalising must not quietly accept anything: an unknown element is
    // a frame, and everything inside it, that never gets built.
    XmlNode root = parseOrFail("<Ui><Wibble name=\"X\"/></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE_FALSE(r.warnings.empty());
}

TEST_CASE("A button's state fonts reach it", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Button name=\"Btn\">"
        "<NormalFont style=\"GameFontNormal\"/>"
        "<HighlightFont style=\"GameFontHighlight\"/>"
        "<DisabledFont style=\"GameFontDisable\"/>"
        "</Button></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "SetNormalFontObject(\"GameFontNormal\")"));
    REQUIRE(has(r.lua, "SetHighlightFontObject(\"GameFontHighlight\")"));
    REQUIRE(has(r.lua, "SetDisabledFontObject(\"GameFontDisable\")"));
}

TEST_CASE("A key handler asks for the keyboard", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Dialog\">"
        "<Scripts><OnKeyDown>Handle(self, key)</OnKeyDown></Scripts>"
        "</Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "EnableKeyboard(true)"));
}

TEST_CASE("A frame with no key handler does not take the keyboard",
          "[framexml][emit]") {
    // The safety property: nothing listens during ordinary play, so movement
    // keys are never swallowed by a frame that merely exists.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"Quiet\">"
        "<Scripts><OnShow>Nothing()</OnShow></Scripts>"
        "</Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE_FALSE(has(r.lua, "EnableKeyboard"));
}

TEST_CASE("An edit box is built as it was declared", "[framexml][emit]") {
    // Every one of these had a method and a field behind it and no way to
    // reach them from the XML, so a box came out with the defaults whatever
    // it said. SendMailBodyEditBox declares letters="500" multiLine="true",
    // and without them it was a single-line box with no limit - a letter
    // nobody could write a second line in.
    XmlNode root = parseOrFail(
        "<Ui><EditBox name=\"E\" letters=\"500\" multiLine=\"true\"/></Ui>");
    const std::string lua = emitFrameXml(root).lua;
    REQUIRE(has(lua, ":SetMaxLetters(500)"));
    REQUIRE(has(lua, ":SetMultiLine(true)"));
}

TEST_CASE("A password box, its caret's blink and a message frame's fade are carried",
          "[framexml][emit]") {
    // the edit box reads password="" and blinkSpeed="" (never below zero),
    // the scrolling message frame reads fade="", and a maxLines that is not
    // a positive number is left out, as the client skips it.
    XmlNode root = parseOrFail(
        "<Ui><EditBox name=\"P\" password=\"true\" blinkSpeed=\"-2\"/>"
        "<ScrollingMessageFrame name=\"M\" fade=\"false\" maxLines=\"0\"/></Ui>");
    const std::string lua = emitFrameXml(root).lua;
    REQUIRE(has(lua, ":SetPassword(true)"));
    REQUIRE(has(lua, ":SetBlinkSpeed(0.0"));
    REQUIRE(has(lua, ":SetFading(false)"));
    REQUIRE_FALSE(has(lua, ":SetMaxLines"));
}

TEST_CASE("An edit box that says nothing about itself is left alone",
          "[framexml][emit]") {
    // The defaults belong to the widget, not to the emitter: writing
    // SetMultiLine(false) for a box that never mentioned it would override
    // whatever a template had already set.
    XmlNode root = parseOrFail("<Ui><EditBox name=\"E\"/></Ui>");
    const std::string lua = emitFrameXml(root).lua;
    REQUIRE_FALSE(has(lua, ":SetMaxLetters"));
    REQUIRE_FALSE(has(lua, ":SetMultiLine"));
    REQUIRE_FALSE(has(lua, ":SetAutoFocus"));
}

TEST_CASE("autoFocus false is carried, because it is why it is written",
          "[framexml][emit]") {
    // Declared false on nearly every box in FrameXML. A box that takes focus
    // when it appears swallows the keyboard from whatever the player was
    // doing, so the false is the whole point of the attribute.
    XmlNode root = parseOrFail(
        "<Ui><EditBox name=\"E\" autoFocus=\"false\" numeric=\"true\"/></Ui>");
    const std::string lua = emitFrameXml(root).lua;
    REQUIRE(has(lua, ":SetAutoFocus(false)"));
    REQUIRE(has(lua, ":SetNumeric(true)"));
}

TEST_CASE("text= names a global, not a caption", "[framexml][emit]") {
    // CharacterFrameTab1 says text="CHARACTER", and CHARACTER is a global
    // holding the word "Character". Emitting the literal put the key on screen
    // and - because the tab is sized from the width of its own label - made
    // every tab on the character sheet a sliver with the text clipped inside.
    XmlNode root = parseOrFail(
        "<Ui><Button name=\"B\" text=\"CHARACTER\"/></Ui>");
    REQUIRE(has(emitFrameXml(root).lua, ":SetText(_G[\"CHARACTER\"] or \"CHARACTER\")"));
}

TEST_CASE("A caption that is not a name is used as written",
          "[framexml][emit]") {
    // Only a bare key is looked up. Anything with a space or a lower-case
    // letter is the text itself, and _G would answer nil for it.
    XmlNode root = parseOrFail(
        "<Ui><Button name=\"B\" text=\"Click me\"/></Ui>");
    const std::string lua = emitFrameXml(root).lua;
    REQUIRE(has(lua, ":SetText(\"Click me\")"));
    REQUIRE_FALSE(has(lua, "_G["));
}


TEST_CASE("A button gets its font string before its text", "[framexml][emit]") {
    // The character sheet's tabs are the case this is about. The label comes
    // from text= on the tab, but the font string it lands on is declared by
    // the template the tab inherits - so two separate emissions have to happen
    // in the right order, and SetText only forwards to a font string that is
    // already attached. Set the text first and it goes into __text, where
    // nothing draws it and nothing measures it.
    //
    // Both of the tab's symptoms come out of that single ordering: no label,
    // and - because PanelTemplates_TabResize sizes the tab from
    // CharacterFrameTab1Text:GetWidth() - a sliver barely wider than its
    // borders.
    XmlNode root = parseOrFail(
        "<Ui>"
        "<Button name=\"TabTemplate\" virtual=\"true\">"
        "  <ButtonText name=\"$parentText\"/>"
        "</Button>"
        "<Button name=\"Tab1\" inherits=\"TabTemplate\" text=\"CHARACTER\"/>"
        "</Ui>");
    const std::string lua = emitFrameXml(root).lua;

    // The template runs from inherits=, so what has to be ordered here is the
    // inherits call against the tab's own SetText.
    const size_t inherit = lua.find("__WoweeTemplates[\"TabTemplate\"]");
    const size_t setText = lua.find(":SetText(_G[\"CHARACTER\"]");
    REQUIRE(inherit != std::string::npos);
    REQUIRE(setText != std::string::npos);
    REQUIRE(inherit < setText);

    // And the template itself must attach the font string rather than merely
    // create it, or the tab has a named region no button knows about.
    REQUIRE(has(lua, ":SetFontString("));
}

TEST_CASE("OnEvent takes its arguments through the varargs, not by name",
          "[framexml][emit]") {
    // Both spellings are in the interface and both have to work. A body that
    // says `arg1` needs the name; a body that hands `...` to a Lua function
    // needs the varargs - and fifty-three of them do, ContainerFrame among
    // them. Naming arg1..arg9 as parameters served only the first, because
    // every value that arrived was bound to a name and `...` came out empty:
    // ContainerFrame_OnEvent compared a nil arg1 against the bag's own id, so
    // no open bag ever redrew on BAG_UPDATE.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"F\"><Scripts>"
        "<OnEvent><![CDATA[ Handler(self, event, ...) ]]></OnEvent>"
        "</Scripts></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, ":SetScript(\"OnEvent\", function(self, event, ...)"));
    // ...and the names still exist, bound off those same varargs.
    REQUIRE(has(r.lua, "local arg1, arg2, arg3, arg4, arg5, arg6, arg7, arg8, arg9 = ...;"));
    REQUIRE(has(r.lua, "Handler(self, event, ...)"));
}

TEST_CASE("every other handler keeps its named arguments", "[framexml][emit]") {
    // OnEvent is the exception, not the new rule. An OnUpdate body says
    // `elapsed` and does arithmetic with it, and a prelude would be dead
    // weight in front of every one of them.
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"F\"><Scripts>"
        "<OnUpdate><![CDATA[ self.t = self.t + elapsed ]]></OnUpdate>"
        "</Scripts></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, ":SetScript(\"OnUpdate\", function(self, elapsed, ...)"));
    REQUIRE_FALSE(has(r.lua, "local arg1"));
}

TEST_CASE("A virtual AnimationGroup becomes a template a group can inherit", "[framexml][emit]") {
    // CreateAnimationGroup(name, "X") copies the virtual group X; an XML group
    // with inherits="X" does the same, and only asks for it when it is there,
    // as the loader warns and goes on.
    XmlNode root = parseOrFail(
        "<Ui><AnimationGroup name=\"PulseTemplate\" virtual=\"true\" looping=\"BOUNCE\">"
        "<Alpha change=\"-1\" duration=\"0.5\"/></AnimationGroup>"
        "<Frame name=\"Pulser\"><Animations>"
        "<AnimationGroup name=\"$parentPulse\" inherits=\"PulseTemplate\"/>"
        "</Animations></Frame></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, "__WoweeAnimGroupTemplates[\"PulseTemplate\"] = function(__g)"));
    REQUIRE(has(r.lua, "__g:SetLooping(\"BOUNCE\")"));
    REQUIRE(has(r.lua, "__g:CreateAnimation(\"Alpha\")"));
    REQUIRE(has(r.lua, "CreateAnimationGroup(\"$parentPulse\", (__WoweeAnimGroupTemplates and "
                       "__WoweeAnimGroupTemplates[\"PulseTemplate\"] and \"PulseTemplate\" or nil))"));
}

// The send mail box raised an error at every change: its caret's height came
// under a name of our own.
TEST_CASE("a handler's arguments have the client's names", "[framexml][emit]") {
    const auto emitted = [](const std::string& script) {
        XmlNode root = parseOrFail("<Ui><EditBox name=\"E\"><Scripts><" + script + ">f()</" + script +
                                   "></Scripts></EditBox></Ui>");
        return emitFrameXml(root).lua;
    };
    CHECK(has(emitted("OnCursorChanged"), "function(self, x, y, w, h, ...)"));
    CHECK(has(emitted("OnTextChanged"), "function(self, userInput, ...)"));
    CHECK(has(emitted("OnSizeChanged"), "function(self, w, h, ...)"));
    CHECK(has(emitted("OnEnter"), "function(self, motion, ...)"));
}

TEST_CASE("scale= is a model's and no frame's", "[framexml][emit]") {
    // the model is the only reader of the attribute, into the model's scale;
    // the frame's does not know it. dressupframe.xml 185 and
    // worldmapframe.xml 796 are the two that write it.
    const EmitResult model = emitFrameXml(
        parseOrFail("<Ui><DressUpModel name=\"DressUpModel\" scale=\"2.0\"/></Ui>"));
    CHECK(has(model.lua, ":SetModelScale(2.0)"));
    CHECK_FALSE(has(model.lua, ":SetScale("));
    const EmitResult frame = emitFrameXml(parseOrFail("<Ui><Frame name=\"A\" scale=\"2.0\"/></Ui>"));
    CHECK_FALSE(has(frame.lua, "Scale("));
    // "Invalid model scale", and it is left.
    const EmitResult none = emitFrameXml(parseOrFail("<Ui><Model name=\"B\" scale=\"0\"/></Ui>"));
    CHECK_FALSE(has(none.lua, "Scale("));
}

TEST_CASE("a font string's element says how its text is drawn and broken", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui><Frame name=\"F\"><Layers><Layer>"
        "<FontString name=\"A\" inherits=\"GameFontNormal\" nonspacewrap=\"true\" wordwrap=\"false\" spacing=\"3\">"
        "<Shadow><Offset><AbsDimension x=\"2\" y=\"-2\"/></Offset><Color r=\"0\" g=\"0\" b=\"0\"/></Shadow></FontString>"
        "<FontString name=\"B\" font=\"GameFontHighlight\"/>"
        "<FontString name=\"C\" font=\"Fonts/ARIALN.TTF\" outline=\"NORMAL\"><FontHeight><AbsValue val=\"18\"/></FontHeight></FontString>"
        "<Texture name=\"D\" nonspacewrap=\"true\"/>"
        "</Layer></Layers></Frame></Ui>");
    const std::string lua = emitFrameXml(root).lua;
    CHECK(has(lua, ":SetNonSpaceWrap(true)"));
    CHECK(has(lua, ":SetWordWrap(false)"));
    CHECK(has(lua, ":SetSpacing(3.0"));
    CHECK(has(lua, ":SetShadowOffset(2.0"));
    CHECK(has(lua, ":SetShadowColor("));
    CHECK(has(lua, ":SetFontObject(\"GameFontHighlight\")"));
    CHECK(has(lua, ":SetFont(\"Fonts/ARIALN.TTF\", 18.0"));
    CHECK(has(lua, "\"OUTLINE\""));
    // Once: the texture has no text.
    CHECK(lua.find(":SetNonSpaceWrap(") == lua.rfind(":SetNonSpaceWrap("));
}

// "scale" is a model's, whose frame keeps its own.
TEST_CASE("a model's scale is none of its frame's", "[framexml]") {
    XmlNode root = parseOrFail("<Ui><DressUpModel name=\"Dress\" scale=\"2.0\"/><Frame name=\"Plain\" scale=\"3.0\"/></Ui>");
    const EmitResult r = emitFrameXml(root);
    REQUIRE(has(r.lua, ":SetModelScale(2.0)"));
    REQUIRE_FALSE(has(r.lua, ":SetScale("));
}

TEST_CASE("What a frame's XML says besides", "[framexml][emit]") {
    XmlNode root = parseOrFail(
        "<Ui>"
        "<Frame name=\"A\"><ResizeBounds><minResize><AbsDimension x=\"296\" y=\"120\"/></minResize>"
        "<maxResize><AbsDimension x=\"608\" y=\"400\"/></maxResize></ResizeBounds>"
        "<Attributes><Attribute name=\"n\" type=\"nil\"/></Attributes></Frame>"
        "<EditBox name=\"B\"><TextInsets><AbsInset left=\"5\" right=\"6\" top=\"1\" bottom=\"2\"/></TextInsets></EditBox>"
        "<StatusBar name=\"C\" drawLayer=\"OVERLAY\"><BarTexture file=\"x\"/></StatusBar>"
        "<CheckButton name=\"D\" checked=\"true\"/>"
        "<Button name=\"E\" text=\"Los\"><ButtonText name=\"$parentText\"/></Button>"
        "<Frame name=\"F\"><Animations><AnimationGroup><Scripts><OnLoad>G = self</OnLoad></Scripts>"
        "<Alpha change=\"1\" duration=\"1\"/></AnimationGroup></Animations></Frame>"
        "</Ui>");
    const EmitResult r = emitFrameXml(root);
    CHECK(has(r.lua, ":SetMinResize(296"));
    CHECK(has(r.lua, ":SetMaxResize(608"));
    CHECK(has(r.lua, ":SetAttribute(\"n\", nil)"));
    CHECK(has(r.lua, ":SetTextInsets(5, 6, 1, 2)"));
    CHECK(has(r.lua, ":SetStatusBarTexture(\"x\", \"OVERLAY\")"));
    CHECK(has(r.lua, ":SetChecked(true)"));
    // The text goes to the label, and an animation group is told once it is there.
    CHECK(r.lua.find(":SetFontString(") < r.lua.find(":SetText(\"Los\")"));
    CHECK(has(r.lua, "__WoweeRunScriptSlot("));
    CHECK(r.lua.find(":CreateAnimation(") < r.lua.find(":GetScript(\"OnLoad\") if load"));
}
