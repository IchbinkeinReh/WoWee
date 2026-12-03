#include <catch_amalgamated.hpp>

#include "ui/keyboard_frame.hpp"
#include "ui/region_colour.hpp"
#include "ui/widget_tree.hpp"

#include <algorithm>
#include <limits>
#include <string>
#include <functional>
#include <vector>

using namespace wowee::ui;

// The anchor solver is what every frame's position comes out of, and it is the
// part of a widget system that is wrong in ways nothing reports: a frame lands
// somewhere plausible and only looks wrong against the art it was meant to sit
// on. Pin the rules directly.
//
// Coordinates are WoW's: origin bottom-left, y upward.

namespace {
constexpr float kScreenW = 1024.0f;
constexpr float kScreenH = 768.0f;

// A window as raising knows one: toplevel, with a place of its own.
void asWindow(WidgetTree& tree, uint32_t id) {
    Widget* w = tree.get(id);
    w->topLevel = true;
    w->width = w->height = 100.0f;
    Anchor p;
    p.point = "CENTER";
    p.relativePoint = "CENTER";
    if (w->anchors.empty()) tree.addPoint(id, p);
}
}

TEST_CASE("Anchor point names resolve to rect fractions", "[widget][anchor]") {
    auto p = [](const char* n) { return resolveAnchorPoint(n); };

    REQUIRE(p("BOTTOMLEFT").fx == Catch::Approx(0.0f));
    REQUIRE(p("BOTTOMLEFT").fy == Catch::Approx(0.0f));
    REQUIRE(p("TOPRIGHT").fx == Catch::Approx(1.0f));
    REQUIRE(p("TOPRIGHT").fy == Catch::Approx(1.0f));
    REQUIRE(p("CENTER").fx == Catch::Approx(0.5f));
    REQUIRE(p("CENTER").fy == Catch::Approx(0.5f));

    // The combined names carry both halves; TOP must not be read as "not
    // bottom, therefore centred".
    REQUIRE(p("TOP").fx == Catch::Approx(0.5f));
    REQUIRE(p("TOP").fy == Catch::Approx(1.0f));
    REQUIRE(p("LEFT").fx == Catch::Approx(0.0f));
    REQUIRE(p("LEFT").fy == Catch::Approx(0.5f));

    REQUIRE(p("topleft").fx == Catch::Approx(0.0f));   // case-insensitive
    REQUIRE(p("NONSENSE").fx == Catch::Approx(0.5f));  // unknown falls to CENTER
}

TEST_CASE("UIParent fills the screen", "[widget][layout]") {
    WidgetTree tree;
    tree.layout(kScreenW, kScreenH);
    const Widget* root = tree.get(tree.root());
    REQUIRE(root != nullptr);
    REQUIRE(root->left == Catch::Approx(0.0f));
    REQUIRE(root->bottom == Catch::Approx(0.0f));
    REQUIRE(root->rectW == Catch::Approx(kScreenW));
    REQUIRE(root->rectH == Catch::Approx(kScreenH));
}

TEST_CASE("One anchor plus a size positions the frame", "[widget][layout]") {
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, 0, "F");
    Widget* w = tree.get(f);
    w->width = 100.0f;
    w->height = 50.0f;

    Anchor a;
    a.point = "BOTTOMLEFT";
    a.relativePoint = "BOTTOMLEFT";
    a.x = 10.0f;
    a.y = 20.0f;
    tree.addPoint(f, a);

    tree.layout(kScreenW, kScreenH);
    REQUIRE(w->left == Catch::Approx(10.0f));
    REQUIRE(w->bottom == Catch::Approx(20.0f));
    REQUIRE(w->rectW == Catch::Approx(100.0f));
    REQUIRE(w->rectH == Catch::Approx(50.0f));
}

TEST_CASE("Anchoring by CENTER offsets from the middle of the parent",
          "[widget][layout]") {
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, 0, "F");
    Widget* w = tree.get(f);
    w->width = 200.0f;
    w->height = 100.0f;
    Anchor a;   // defaults are CENTER to CENTER
    tree.addPoint(f, a);

    tree.layout(kScreenW, kScreenH);
    // Its centre lands on the screen centre, so its corner is half its size away.
    REQUIRE(w->left == Catch::Approx(kScreenW * 0.5f - 100.0f));
    REQUIRE(w->bottom == Catch::Approx(kScreenH * 0.5f - 50.0f));
}

TEST_CASE("Two opposing anchors derive the size", "[widget][layout]") {
    // This is what SetAllPoints relies on, and what most of FrameXML's
    // backgrounds and borders use instead of ever stating a size.
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, 0, "F");
    Widget* w = tree.get(f);
    w->width = 1.0f;    // deliberately wrong; the anchors must win
    w->height = 1.0f;

    Anchor tl; tl.point = "TOPLEFT";     tl.relativePoint = "TOPLEFT";     tl.x =  40.0f; tl.y = -30.0f;
    Anchor br; br.point = "BOTTOMRIGHT"; br.relativePoint = "BOTTOMRIGHT"; br.x = -60.0f; br.y =  50.0f;
    tree.addPoint(f, tl);
    tree.addPoint(f, br);

    tree.layout(kScreenW, kScreenH);
    REQUIRE(w->left == Catch::Approx(40.0f));
    REQUIRE(w->bottom == Catch::Approx(50.0f));
    REQUIRE(w->rectW == Catch::Approx(kScreenW - 40.0f - 60.0f));
    REQUIRE(w->rectH == Catch::Approx(kScreenH - 30.0f - 50.0f));
}

TEST_CASE("SetAllPoints matches the target exactly", "[widget][layout]") {
    WidgetTree tree;
    const uint32_t parent = tree.create(WidgetKind::Frame, 0, "P");
    Widget* p = tree.get(parent);
    p->width = 300.0f;
    p->height = 200.0f;
    Anchor pa; pa.point = "BOTTOMLEFT"; pa.relativePoint = "BOTTOMLEFT"; pa.x = 12.0f; pa.y = 34.0f;
    tree.addPoint(parent, pa);

    const uint32_t tex = tree.create(WidgetKind::Texture, parent, "");
    tree.setAllPoints(tex, parent);

    tree.layout(kScreenW, kScreenH);
    const Widget* t = tree.get(tex);
    REQUIRE(t->left == Catch::Approx(p->left));
    REQUIRE(t->bottom == Catch::Approx(p->bottom));
    REQUIRE(t->rectW == Catch::Approx(p->rectW));
    REQUIRE(t->rectH == Catch::Approx(p->rectH));
}

TEST_CASE("A frame can anchor to a sibling, not just its parent", "[widget][layout]") {
    WidgetTree tree;
    const uint32_t a = tree.create(WidgetKind::Frame, 0, "A");
    tree.get(a)->width = 50.0f;
    tree.get(a)->height = 50.0f;
    Anchor aa; aa.point = "BOTTOMLEFT"; aa.relativePoint = "BOTTOMLEFT"; aa.x = 100.0f; aa.y = 100.0f;
    tree.addPoint(a, aa);

    const uint32_t b = tree.create(WidgetKind::Frame, 0, "B");
    tree.get(b)->width = 50.0f;
    tree.get(b)->height = 50.0f;
    Anchor ba;
    ba.point = "LEFT";
    ba.relativeTo = a;
    ba.relativePoint = "RIGHT";
    ba.x = 8.0f;
    tree.addPoint(b, ba);

    tree.layout(kScreenW, kScreenH);
    // Sits just right of A, vertically centred on it.
    REQUIRE(tree.get(b)->left == Catch::Approx(158.0f));
    REQUIRE(tree.get(b)->bottom == Catch::Approx(100.0f));
}

TEST_CASE("Hiding a frame hides everything under it", "[widget][layout]") {
    WidgetTree tree;
    const uint32_t parent = tree.create(WidgetKind::Frame, 0, "P");
    tree.get(parent)->width = 100.0f;
    tree.get(parent)->height = 100.0f;
    tree.addPoint(parent, Anchor{});

    const uint32_t tex = tree.create(WidgetKind::Texture, parent, "");
    tree.get(tex)->texturePath = "Interface\\Buttons\\Button-Backpack-Up.blp";
    tree.setAllPoints(tex, parent);

    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.drawOrder().size() == 1);

    tree.get(parent)->shown = false;
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.drawOrder().empty());
}

TEST_CASE("Draw order runs strata, then level, then layer", "[widget][draworder]") {
    WidgetTree tree;
    auto addTexture = [&](uint32_t parent, DrawLayer layer, const char* name) {
        const uint32_t t = tree.create(WidgetKind::Texture, parent, name);
        Widget* w = tree.get(t);
        w->texturePath = "x.blp";
        w->layer = layer;
        tree.setAllPoints(t, parent);
        return t;
    };

    const uint32_t lowFrame = tree.create(WidgetKind::Frame, 0, "Low");
    tree.get(lowFrame)->strata = FrameStrata::Low;
    tree.get(lowFrame)->strataExplicit = true;
    tree.get(lowFrame)->width = 10.0f;
    tree.get(lowFrame)->height = 10.0f;
    tree.addPoint(lowFrame, Anchor{});

    const uint32_t highFrame = tree.create(WidgetKind::Frame, 0, "High");
    tree.get(highFrame)->strata = FrameStrata::High;
    tree.get(highFrame)->strataExplicit = true;
    tree.get(highFrame)->width = 10.0f;
    tree.get(highFrame)->height = 10.0f;
    tree.addPoint(highFrame, Anchor{});

    // Deliberately created in the wrong order: an OVERLAY in a low stratum must
    // still fall behind a BACKGROUND in a high one.
    const uint32_t highBackground = addTexture(highFrame, DrawLayer::Background, "highBg");
    const uint32_t lowOverlay     = addTexture(lowFrame,  DrawLayer::Overlay,    "lowOver");
    const uint32_t lowBackground  = addTexture(lowFrame,  DrawLayer::Background, "lowBg");

    tree.layout(kScreenW, kScreenH);
    const auto& order = tree.drawOrder();
    REQUIRE(order.size() == 3);

    auto positionOf = [&](uint32_t id) {
        for (size_t i = 0; i < order.size(); ++i) if (order[i]->id == id) return i;
        return order.size();
    };
    REQUIRE(positionOf(lowBackground) < positionOf(lowOverlay));
    REQUIRE(positionOf(lowOverlay) < positionOf(highBackground));
}

TEST_CASE("A child frame draws over its parent", "[widget][draworder]") {
    WidgetTree tree;
    const uint32_t parent = tree.create(WidgetKind::Frame, 0, "P");
    tree.get(parent)->width = 100.0f;
    tree.get(parent)->height = 100.0f;
    tree.addPoint(parent, Anchor{});
    const uint32_t parentArt = tree.create(WidgetKind::Texture, parent, "pa");
    tree.get(parentArt)->texturePath = "p.blp";
    tree.setAllPoints(parentArt, parent);

    const uint32_t child = tree.create(WidgetKind::Frame, parent, "C");
    tree.setAllPoints(child, parent);
    const uint32_t childArt = tree.create(WidgetKind::Texture, child, "ca");
    tree.get(childArt)->texturePath = "c.blp";
    tree.setAllPoints(childArt, child);

    tree.layout(kScreenW, kScreenH);
    const auto& order = tree.drawOrder();
    REQUIRE(order.size() == 2);
    REQUIRE(order[0]->id == parentArt);
    REQUIRE(order[1]->id == childArt);
}

// A texture's alpha is its colour's; what does not blend by it is there at none.
TEST_CASE("what its colour lets nothing be seen of is not drawn", "[widget][draworder]") {
    WidgetTree tree;
    const uint32_t parent = tree.create(WidgetKind::Frame, 0, "P");
    tree.get(parent)->width = 100.0f;
    tree.get(parent)->height = 100.0f;
    tree.addPoint(parent, Anchor{});
    const uint32_t tex = tree.create(WidgetKind::Texture, parent, "");
    tree.get(tex)->texturePath = "Interface\\Buttons\\Button-Backpack-Up.blp";
    tree.setAllPoints(tex, parent);
    const auto drawn = [&] {
        tree.layout(kScreenW, kScreenH);
        return tree.drawOrder().size();
    };
    CHECK(drawn() == 1);
    tree.get(tex)->color[3] = 0.0f;
    CHECK(drawn() == 0);
    tree.get(tex)->blend = TextureBlend::Mod;
    CHECK(drawn() == 1);
    tree.get(tex)->blend = TextureBlend::Blend;
    tree.get(tex)->gradient = true;
    CHECK(drawn() == 1);
}

// 0x0061b040: ANCHOR_NONE takes a tooltip's points away and sets none.
TEST_CASE("a tooltip without a point is nowhere", "[widget][layout]") {
    WidgetTree tree;
    const uint32_t tip = tree.create(WidgetKind::Frame, tree.uiParentId(), "Tip");
    auto* w = tree.get(tip);
    w->objectType = "GameTooltip";
    w->isTooltip = true;
    w->width = 100.0f;
    w->height = 50.0f;
    w->tooltipLines.emplace_back();
    w->tooltipLines.back().left = "x";
    const auto drawn = [&] {
        tree.layout(kScreenW, kScreenH);
        return tree.drawOrder().size();
    };
    tree.get(tip)->tooltipAnchorType = 9;
    CHECK(drawn() == 0);
    CHECK_FALSE(tree.placed(tip));
    // At the cursor its points are on their way.
    tree.get(tip)->tooltipAnchorType = 8;
    CHECK(drawn() == 1);
    CHECK(tree.placed(tip));
    tree.get(tip)->tooltipAnchorType = 9;
    tree.addPoint(tip, Anchor{});
    CHECK(drawn() == 1);
}

// 0x006c7440, 0x006c6c30; 0x00960420, 0x0048bd20.
TEST_CASE("a shadow is never stronger than its words", "[widget]") {
    namespace rc = wowee::ui::region_colour;
    CHECK(rc::shadow(1.0f, 0.5f) == 0.5f);
    CHECK(rc::shadow(0.3f, 0.5f) == 0.3f);
    CHECK(rc::byteOf(rc::part(0.5)) == 128);
    CHECK(rc::byteOf(rc::part(0.1)) == 26);
    CHECK(rc::part(-1.0) == 0.0f);
    CHECK(rc::part(0.0 / 0.0 * 1.0) == 0.0f);
    CHECK(rc::part(7.0) == 1.0f);
}

TEST_CASE("Nothing to draw is not drawn", "[widget][draworder]") {
    WidgetTree tree;
    const uint32_t parent = tree.create(WidgetKind::Frame, 0, "P");
    tree.get(parent)->width = 100.0f;
    tree.get(parent)->height = 100.0f;
    tree.addPoint(parent, Anchor{});

    // A frame is a container and paints nothing itself.
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.drawOrder().empty());

    // A texture with no source, and a font string with no text, likewise.
    const uint32_t empty = tree.create(WidgetKind::Texture, parent, "");
    tree.setAllPoints(empty, parent);
    const uint32_t blank = tree.create(WidgetKind::FontString, parent, "");
    tree.setAllPoints(blank, parent);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.drawOrder().empty());

    // A solid colour counts as a source even with no file behind it.
    tree.get(empty)->solidColor = true;
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.drawOrder().size() == 1);
}

TEST_CASE("A zero-sized region is skipped rather than drawn degenerate",
          "[widget][draworder]") {
    WidgetTree tree;
    const uint32_t parent = tree.create(WidgetKind::Frame, 0, "P");
    tree.get(parent)->width = 100.0f;
    tree.get(parent)->height = 100.0f;
    tree.addPoint(parent, Anchor{});

    const uint32_t tex = tree.create(WidgetKind::Texture, parent, "");
    tree.get(tex)->texturePath = "x.blp";
    tree.addPoint(tex, Anchor{});   // anchored, but never given a size

    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.drawOrder().empty());
}

TEST_CASE("Two anchors at the same point do not blow the rect apart",
          "[widget][layout]") {
    // Anchoring a frame twice at the same point is redundant rather than a size
    // constraint. Solving it as one would divide by a near-zero spread and throw
    // the rect off the screen.
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, 0, "F");
    tree.get(f)->width = 80.0f;
    tree.get(f)->height = 40.0f;

    Anchor a; a.point = "CENTER"; a.relativePoint = "CENTER";
    Anchor b; b.point = "CENTER"; b.relativePoint = "CENTER"; b.x = 5.0f;
    tree.addPoint(f, a);
    tree.addPoint(f, b);

    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(f)->rectW == Catch::Approx(80.0f));
    REQUIRE(tree.get(f)->rectH == Catch::Approx(40.0f));
    REQUIRE(std::abs(tree.get(f)->left) < kScreenW);
}

// ── Hit testing ─────────────────────────────────────────────────────────────

namespace {
uint32_t makeButton(WidgetTree& tree, float x, float y, float w, float h,
                    FrameStrata strata = FrameStrata::Medium) {
    const uint32_t id = tree.create(WidgetKind::Frame, 0, "");
    Widget* f = tree.get(id);
    f->width = w;
    f->height = h;
    f->mouseEnabled = true;
    f->strata = strata;
    f->strataExplicit = true;
    Anchor a; a.point = "BOTTOMLEFT"; a.relativePoint = "BOTTOMLEFT"; a.x = x; a.y = y;
    tree.addPoint(id, a);
    return id;
}
}

TEST_CASE("A frame is only hit inside its rect", "[widget][hittest]") {
    WidgetTree tree;
    const uint32_t b = makeButton(tree, 100.0f, 100.0f, 50.0f, 40.0f);
    tree.layout(kScreenW, kScreenH);

    REQUIRE(tree.hitTest(125.0f, 120.0f) == b);   // middle
    REQUIRE(tree.hitTest(100.0f, 100.0f) == b);   // corner counts
    REQUIRE(tree.hitTest(99.0f, 120.0f) == 0);    // just left
    REQUIRE(tree.hitTest(125.0f, 141.0f) == 0);   // just above
}

TEST_CASE("A frame without the mouse enabled is transparent to clicks",
          "[widget][hittest]") {
    // WoW's default, and the reason a plain Frame used as a container does not
    // steal clicks from whatever is underneath it.
    WidgetTree tree;
    const uint32_t f = makeButton(tree, 0.0f, 0.0f, 100.0f, 100.0f);
    tree.get(f)->mouseEnabled = false;
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.hitTest(50.0f, 50.0f) == 0);
}

TEST_CASE("A hidden frame cannot be clicked", "[widget][hittest]") {
    WidgetTree tree;
    const uint32_t f = makeButton(tree, 0.0f, 0.0f, 100.0f, 100.0f);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.hitTest(50.0f, 50.0f) == f);

    tree.get(f)->shown = false;
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.hitTest(50.0f, 50.0f) == 0);
}

TEST_CASE("The frame drawn on top is the frame that gets the click",
          "[widget][hittest]") {
    // The whole point: what the player can see is what they hit. Overlapping
    // frames must resolve the same way the draw order does, or a click lands on
    // something buried.
    WidgetTree tree;
    const uint32_t low  = makeButton(tree, 0.0f, 0.0f, 100.0f, 100.0f, FrameStrata::Low);
    const uint32_t high = makeButton(tree, 0.0f, 0.0f, 100.0f, 100.0f, FrameStrata::High);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.hitTest(50.0f, 50.0f) == high);

    // With strata equal, the later frame is on top and takes it.
    tree.get(high)->strata = FrameStrata::Low;
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.hitTest(50.0f, 50.0f) == high);
    REQUIRE(low != high);
}

TEST_CASE("A child frame takes the click from its parent", "[widget][hittest]") {
    WidgetTree tree;
    const uint32_t parent = makeButton(tree, 0.0f, 0.0f, 200.0f, 200.0f);
    const uint32_t child = tree.create(WidgetKind::Frame, parent, "");
    tree.get(child)->width = 50.0f;
    tree.get(child)->height = 50.0f;
    tree.get(child)->mouseEnabled = true;
    Anchor a; a.point = "BOTTOMLEFT"; a.relativePoint = "BOTTOMLEFT"; a.x = 10.0f; a.y = 10.0f;
    tree.addPoint(child, a);

    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.hitTest(30.0f, 30.0f) == child);    // over the child
    REQUIRE(tree.hitTest(150.0f, 150.0f) == parent); // parent elsewhere
}

TEST_CASE("A zero-sized frame is never hit", "[widget][hittest]") {
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, 0, "");
    tree.get(f)->mouseEnabled = true;
    tree.addPoint(f, Anchor{});   // anchored but never sized
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.hitTest(kScreenW * 0.5f, kScreenH * 0.5f) == 0);
}

// ── Backdrop and status bar geometry ────────────────────────────────────────

TEST_CASE("A frame with a backdrop draws; a bare frame does not",
          "[widget][backdrop]") {
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, 0, "F");
    tree.get(f)->width = 100.0f;
    tree.get(f)->height = 60.0f;
    tree.addPoint(f, Anchor{});

    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.drawOrder().empty());          // a container paints nothing

    tree.get(f)->hasBackdrop = true;
    tree.get(f)->bgFile = "Interface\\Tooltips\\UI-Tooltip-Background";
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.drawOrder().size() == 1);
    REQUIRE(tree.drawOrder()[0]->id == f);
}

// 0x004a2e00: the ground is a texture in BACKGROUND, the border eight in BORDER.
TEST_CASE("A backdrop's border draws over its frame's BACKGROUND textures", "[widget][backdrop][draworder]") {
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, 0, "F");
    tree.get(f)->width = 100.0f;
    tree.get(f)->height = 60.0f;
    tree.get(f)->hasBackdrop = true;
    tree.get(f)->bgFile = "ground.blp";
    tree.get(f)->edgeFile = "edge.blp";
    tree.get(f)->edgeSize = 16.0f;
    tree.addPoint(f, Anchor{});
    uint32_t art[3];
    const DrawLayer layers[3] = {DrawLayer::Artwork, DrawLayer::Border, DrawLayer::Background};
    for (int i = 0; i < 3; ++i) {
        art[i] = tree.create(WidgetKind::Texture, f, "");
        tree.get(art[i])->texturePath = "x.blp";
        tree.get(art[i])->layer = layers[i];
        tree.setAllPoints(art[i], f);
    }
    tree.layout(kScreenW, kScreenH);
    const auto& order = tree.drawOrder();
    REQUIRE(order.size() == 5);
    using Part = DrawPart;
    const uint32_t ids[5] = {f, art[2], f, art[1], art[0]};
    const Part parts[5] = {Part::Ground, Part::Own, Part::Border, Part::Own, Part::Own};
    for (size_t i = 0; i < 5; ++i) {
        CHECK(order[i]->id == ids[i]);
        CHECK(tree.drawPart(i) == parts[i]);
    }
    // A frame that paints itself does that between the two, or over both.
    tree.get(f)->isEditBox = true;
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.drawOrder().size() == 6);
    CHECK(tree.drawPart(0) == Part::Ground);
    CHECK(tree.drawPart(5) == Part::Own);
    CHECK(tree.drawOrder()[5]->id == f);
    // Without a ground there is the border alone.
    tree.get(f)->isEditBox = false;
    tree.get(f)->bgFile.clear();
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.drawOrder().size() == 4);
    CHECK(tree.drawPart(1) == Part::Border);
}

// V304: the quests' areas are drawn in their frame (0x00590660: by callback, in OVERLAY).
TEST_CASE("The quests' areas are drawn at their frame's level", "[widget][draworder]") {
    WidgetTree tree;
    const auto make = [&](int level) {
        const uint32_t f = tree.create(WidgetKind::Frame, 0, "");
        tree.get(f)->width = tree.get(f)->height = 100.0f;
        tree.setFrameLevel(f, level);
        tree.addPoint(f, Anchor{});
        return f;
    };
    const auto picture = [&](uint32_t frame) {
        const uint32_t t = tree.create(WidgetKind::Texture, frame, "");
        tree.get(t)->texturePath = "x.blp";
        tree.setAllPoints(t, frame);
        return t;
    };
    const uint32_t map = picture(make(88)), areas = make(89), button = picture(make(100));
    tree.get(areas)->isQuestAreas = true;
    tree.layout(kScreenW, kScreenH);
    std::vector<uint32_t> order;
    for (const auto* w : tree.drawOrder()) order.push_back(w->id);
    CHECK(order == std::vector<uint32_t>{map, areas, button});
}

// T603: the minimap's map is the Minimap frame's own drawing at its level - a
// lower frame's texture is under it, its children's regions over it.
TEST_CASE("The minimap's map is drawn at the Minimap frame's level", "[widget][draworder]") {
    WidgetTree tree;
    const auto make = [&](int level, uint32_t parent) {
        const uint32_t f = tree.create(WidgetKind::Frame, parent, "");
        tree.get(f)->width = tree.get(f)->height = 100.0f;
        tree.setFrameLevel(f, level);
        tree.addPoint(f, Anchor{});
        return f;
    };
    const auto picture = [&](uint32_t frame) {
        const uint32_t t = tree.create(WidgetKind::Texture, frame, "");
        tree.get(t)->texturePath = "x.blp";
        tree.setAllPoints(t, frame);
        return t;
    };
    const uint32_t below = picture(make(0, 0));
    const uint32_t minimap = make(2, 0);
    tree.get(minimap)->isMinimap = true;
    const uint32_t ring = picture(make(3, minimap));
    tree.layout(kScreenW, kScreenH);
    std::vector<uint32_t> order;
    for (const auto* w : tree.drawOrder()) order.push_back(w->id);
    CHECK(order == std::vector<uint32_t>{below, minimap, ring});
}

TEST_CASE("A frame's backdrop draws beneath its own regions",
          "[widget][backdrop][draworder]") {
    // The backdrop is the panel; anything the frame owns belongs on top of it.
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, 0, "F");
    tree.get(f)->width = 100.0f;
    tree.get(f)->height = 60.0f;
    tree.get(f)->hasBackdrop = true;
    tree.get(f)->bgFile = "ground.blp";
    tree.addPoint(f, Anchor{});

    const uint32_t art = tree.create(WidgetKind::Texture, f, "");
    tree.get(art)->texturePath = "x.blp";
    tree.setAllPoints(art, f);

    tree.layout(kScreenW, kScreenH);
    const auto& order = tree.drawOrder();
    REQUIRE(order.size() == 2);
    REQUIRE(order[0]->id == f);
    REQUIRE(order[1]->id == art);
}

TEST_CASE("Status bar fill is clamped and survives a degenerate range",
          "[widget][statusbar]") {
    WidgetTree tree;
    const uint32_t b = tree.create(WidgetKind::Frame, 0, "B");
    Widget* w = tree.get(b);
    w->isStatusBar = true;
    w->barMin = 0.0f;
    w->barMax = 100.0f;

    w->barValue = 50.0f;
    REQUIRE(w->barFraction() == Catch::Approx(0.5f));
    w->barValue = 0.0f;
    REQUIRE(w->barFraction() == Catch::Approx(0.0f));
    w->barValue = 100.0f;
    REQUIRE(w->barFraction() == Catch::Approx(1.0f));

    // Out of range clamps rather than overflowing the bar.
    w->barValue = 250.0f;
    REQUIRE(w->barFraction() == Catch::Approx(1.0f));
    w->barValue = -10.0f;
    REQUIRE(w->barFraction() == Catch::Approx(0.0f));

    // A bar whose range was never set, or set backwards, reads empty instead of
    // dividing by nothing - health frames are created before their values are
    // known and would otherwise flash full or NaN on the first frame.
    w->barMin = 0.0f; w->barMax = 0.0f; w->barValue = 5.0f;
    REQUIRE(w->barFraction() == Catch::Approx(0.0f));
    w->barMin = 100.0f; w->barMax = 0.0f;
    REQUIRE(w->barFraction() == Catch::Approx(0.0f));
}

TEST_CASE("A status bar with no texture and no backdrop is not drawn",
          "[widget][statusbar]") {
    WidgetTree tree;
    const uint32_t b = tree.create(WidgetKind::Frame, 0, "B");
    tree.get(b)->isStatusBar = true;
    tree.get(b)->width = 80.0f;
    tree.get(b)->height = 10.0f;
    tree.addPoint(b, Anchor{});
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.drawOrder().empty());

    tree.get(b)->barTexture = "bar.blp";
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.drawOrder().size() == 1);
}

TEST_CASE("The interface is laid out in units, whatever the display is",
          "[widget][layout]") {
    // FrameXML is authored against a virtual screen 768 units tall, so a frame
    // of a given size looks the same on every display. The tree works in those
    // units and the renderer multiplies once. Getting this wrong is not a
    // rounding error: treating units as pixels drew the whole interface at
    // half size on a 1528-tall window.
    //
    // Only the height sets the scale. The width follows from it, which is why
    // a wide display shows more of the world beside the same-sized frames
    // rather than larger ones - and why a portrait display, where the height
    // is the long side, draws the interface bigger. That is what the original
    // client does too.
    //
    // At a UI Scale of 1. With "Use UI Scale" off the client picks its own
    // below 1 for a screen over 768 high (0x0051fb80, see the desktop default
    // scale case below), which shows more units rather than fewer.
    WidgetTree tree;
    tree.setUserScale(1.0f);

    SECTION("a 768-tall display is one unit per pixel") {
        tree.layout(1024.0f, 768.0f);
        REQUIRE(tree.uiScale() == Catch::Approx(1.0f));
        REQUIRE(tree.get(tree.root())->rectW == Catch::Approx(1024.0f));
        REQUIRE(tree.get(tree.root())->rectH == Catch::Approx(768.0f));
    }

    SECTION("a 1440p ultrawide is wider in units, not taller") {
        tree.layout(3440.0f, 1440.0f);
        REQUIRE(tree.uiScale() == Catch::Approx(1440.0f / 768.0f));
        REQUIRE(tree.get(tree.root())->rectH == Catch::Approx(768.0f));
        REQUIRE(tree.get(tree.root())->rectW == Catch::Approx(3440.0f * 768.0f / 1440.0f));
    }

    SECTION("a portrait display is narrow in units and scaled up") {
        // 1080x1920 rotated: the height alone would draw the interface at two
        // and a half times size. Narrower than 4:3, the chosen scale of 1 is
        // held to three quarters of the aspect (0x00518b60), which the floor
        // of 0.64 then lifts (0x00513240), so 1.6 pixels a unit.
        tree.layout(1080.0f, 1920.0f);
        REQUIRE(tree.uiScale() == Catch::Approx(2.5f * 0.64f));
        REQUIRE(tree.get(tree.root())->rectW == Catch::Approx(1080.0f / 1.6f));
        REQUIRE(tree.get(tree.root())->rectH == Catch::Approx(1920.0f / 1.6f));
    }

    SECTION("a frame keeps its authored size in units on every display") {
        const uint32_t f = tree.create(WidgetKind::Frame, tree.uiParentId(), "F");
        tree.get(f)->width = 232.0f;
        tree.get(f)->height = 100.0f;
        tree.addPoint(f, Anchor{"BOTTOMLEFT", 0, "BOTTOMLEFT", 0.0f, 0.0f});
        for (auto wh : {std::pair<float, float>{1024.0f, 768.0f},
                        {2560.0f, 1440.0f},
                        {1080.0f, 1920.0f}}) {
            tree.layout(wh.first, wh.second);
            REQUIRE(tree.get(f)->rectW == Catch::Approx(232.0f));
            REQUIRE(tree.get(f)->rectH == Catch::Approx(100.0f));
        }
    }
}

TEST_CASE("A frame's anchors can be read back as they were set",
          "[widget][anchor]") {
    // FrameXML reads a point and puts it straight back to move something - a
    // dragged chat window, a frame the panel manager shifts aside. Anything
    // less than the anchor it was given means that round trip moves the frame,
    // and a constant means it moves to the same place every time.
    WidgetTree tree;
    const uint32_t a = tree.create(WidgetKind::Frame, tree.root(), "A");
    const uint32_t b = tree.create(WidgetKind::Frame, tree.root(), "B");

    tree.addPoint(b, Anchor{"TOPLEFT", a, "BOTTOMRIGHT", 7.0f, -3.0f});
    tree.addPoint(b, Anchor{"BOTTOMRIGHT", 0, "BOTTOMRIGHT", -4.0f, 5.0f});

    const Widget* w = tree.get(b);
    REQUIRE(w->anchors.size() == 2);
    REQUIRE(w->anchors[0].point == "TOPLEFT");
    REQUIRE(w->anchors[0].relativeTo == a);
    REQUIRE(w->anchors[0].relativePoint == "BOTTOMRIGHT");
    REQUIRE(w->anchors[0].x == Catch::Approx(7.0f));
    REQUIRE(w->anchors[0].y == Catch::Approx(-3.0f));
    // Zero means "my parent" rather than a frame that was never named, which
    // is what SetPoint's own default means too.
    REQUIRE(w->anchors[1].relativeTo == 0);

    // Clearing and re-applying the first anchor must land the frame where it
    // already was, which is the round trip the interface actually performs.
    tree.get(a)->width = 40.0f;
    tree.get(a)->height = 20.0f;
    tree.addPoint(a, Anchor{"BOTTOMLEFT", 0, "BOTTOMLEFT", 0.0f, 0.0f});
    tree.get(b)->width = 10.0f;
    tree.get(b)->height = 10.0f;
    tree.clearPoints(b);
    tree.addPoint(b, Anchor{"TOPLEFT", a, "BOTTOMRIGHT", 7.0f, -3.0f});
    tree.layout(1024.0f, 768.0f);
    const float left = tree.get(b)->left;
    const float bottom = tree.get(b)->bottom;

    const Anchor readBack = tree.get(b)->anchors[0];
    tree.clearPoints(b);
    tree.addPoint(b, readBack);
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(b)->left == Catch::Approx(left));
    REQUIRE(tree.get(b)->bottom == Catch::Approx(bottom));
}

TEST_CASE("A widget knows what type it is", "[widget]") {
    // FrameXML branches on this: whether to treat something as a region it can
    // position, whether a frame is a Button worth clicking. Answering "Frame"
    // for everything makes each of those branches take the wrong side, and
    // silently, because the answer is a plausible string rather than nothing.
    WidgetTree tree;
    const uint32_t button = tree.create(WidgetKind::Frame, tree.root(), "B");
    tree.get(button)->objectType = "Button";
    const uint32_t tex = tree.create(WidgetKind::Texture, button, "T");
    tree.get(tex)->objectType = "Texture";

    REQUIRE(tree.get(button)->objectType == "Button");
    REQUIRE(tree.get(tex)->objectType == "Texture");
    // A widget created without being told keeps the type a plain frame has,
    // which is what CreateFrame's own default argument means.
    REQUIRE(tree.get(tree.root())->objectType == "Frame");
}

TEST_CASE("A scroll frame is a window onto a taller child", "[widget][scroll]") {
    // Scrolling down means seeing content further down the child, which is the
    // child moving up - and up is a larger bottom in these coordinates. The
    // whole feature was absent: SetVerticalScroll did nothing and every getter
    // answered zero, so a scroll bar had nothing to report and nothing to move.
    WidgetTree tree;
    const uint32_t frame = tree.create(WidgetKind::Frame, tree.root(), "S");
    tree.get(frame)->isScrollFrame = true;
    tree.get(frame)->width = 200.0f;
    tree.get(frame)->height = 100.0f;
    tree.addPoint(frame, Anchor{"BOTTOMLEFT", 0, "BOTTOMLEFT", 0.0f, 0.0f});

    const uint32_t child = tree.create(WidgetKind::Frame, frame, "SChild");
    tree.get(child)->width = 200.0f;
    tree.get(child)->height = 300.0f;
    // Anchored so its top sits at the frame's top, as a scroll child is.
    tree.addPoint(child, Anchor{"TOPLEFT", frame, "TOPLEFT", 0.0f, 0.0f});
    tree.get(frame)->scrollChild = child;

    tree.layout(1024.0f, 768.0f);
    const float unscrolled = tree.get(child)->bottom;

    tree.get(frame)->scrollY = 50.0f;
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(child)->bottom == Catch::Approx(unscrolled + 50.0f));

    // Everything under the frame is clipped to it, however deep - a scroll
    // child holds frames of its own.
    const uint32_t grandchild = tree.create(WidgetKind::Frame, child, "SGrand");
    tree.get(grandchild)->width = 10.0f;
    tree.get(grandchild)->height = 10.0f;
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(child)->clipTo == frame);
    REQUIRE(tree.get(grandchild)->clipTo == frame);
    // The frame itself is not clipped by itself.
    REQUIRE(tree.get(frame)->clipTo == 0);
}

TEST_CASE("Only a frame that asked for the wheel takes it", "[widget][scroll]") {
    // As in WoW, where a frame ignores the wheel until EnableMouseWheel is
    // called. It matters in both directions: a frame that did not ask must not
    // swallow the wheel, or the camera stops zooming wherever the interface
    // happens to be; and the frame that did ask is usually not the one under
    // the cursor, since a scroll child fills its parent and takes the hit.
    WidgetTree tree;
    const uint32_t scroll = tree.create(WidgetKind::Frame, tree.root(), "S");
    tree.get(scroll)->isScrollFrame = true;
    tree.get(scroll)->wheelEnabled = true;
    tree.get(scroll)->mouseEnabled = true;
    tree.get(scroll)->width = 100.0f;
    tree.get(scroll)->height = 100.0f;
    tree.addPoint(scroll, Anchor{"BOTTOMLEFT", 0, "BOTTOMLEFT", 0.0f, 0.0f});

    const uint32_t child = tree.create(WidgetKind::Frame, scroll, "SChild");
    tree.get(child)->mouseEnabled = true;
    tree.get(child)->width = 100.0f;
    tree.get(child)->height = 300.0f;
    tree.addPoint(child, Anchor{"TOPLEFT", scroll, "TOPLEFT", 0.0f, 0.0f});

    tree.layout(1024.0f, 768.0f);

    // The child is what the cursor lands on; the scroll frame above it is what
    // should handle the wheel, which is the walk up the dispatch performs.
    // hitTest measures upward from the bottom, as the tree does; the caller
    // is what flips the cursor into it.
    const uint32_t hit = tree.hitTest(50.0f, 50.0f);
    REQUIRE(hit == child);
    REQUIRE_FALSE(tree.get(child)->wheelEnabled);
    REQUIRE(tree.get(tree.get(child)->parent)->wheelEnabled);
}

TEST_CASE("Scrolled out of sight is out of reach", "[widget][scroll][hittest]") {
    // Clipping without this is only half the feature: the part of a scroll
    // child above or below the window is not drawn, so it must not answer
    // clicks either - a quest log that reacts to entries nobody can see is
    // worse than one that does not scroll at all.
    WidgetTree tree;
    const uint32_t scroll = tree.create(WidgetKind::Frame, tree.root(), "S");
    tree.get(scroll)->isScrollFrame = true;
    tree.get(scroll)->width = 100.0f;
    tree.get(scroll)->height = 100.0f;
    tree.addPoint(scroll, Anchor{"BOTTOMLEFT", 0, "BOTTOMLEFT", 0.0f, 200.0f});

    // An entry inside the child, positioned below the window rather than in it.
    const uint32_t child = tree.create(WidgetKind::Frame, scroll, "SChild");
    tree.get(child)->width = 100.0f;
    tree.get(child)->height = 300.0f;
    tree.addPoint(child, Anchor{"TOPLEFT", scroll, "TOPLEFT", 0.0f, 0.0f});
    tree.get(scroll)->scrollChild = child;

    const uint32_t entry = tree.create(WidgetKind::Frame, child, "SEntry");
    tree.get(entry)->mouseEnabled = true;
    tree.get(entry)->width = 100.0f;
    tree.get(entry)->height = 20.0f;
    tree.addPoint(entry, Anchor{"BOTTOMLEFT", child, "BOTTOMLEFT", 0.0f, 0.0f});

    tree.layout(1024.0f, 768.0f);
    // The entry sits at the bottom of a 300-tall child hanging below a 100-tall
    // window, so it is well outside it.
    const Widget* e = tree.get(entry);
    REQUIRE(e->clipTo == scroll);
    REQUIRE(tree.hitTest(50.0f, e->bottom + 10.0f) == 0);

    // Scrolled far enough, the same entry comes into the window and answers.
    tree.get(scroll)->scrollY = 200.0f;
    tree.layout(1024.0f, 768.0f);
    const Widget* moved = tree.get(entry);
    REQUIRE(tree.hitTest(50.0f, moved->bottom + 10.0f) == entry);
}

TEST_CASE("Scroll frames are tracked as they are marked", "[widget][scroll]") {
    // The range has to be re-checked every frame, and walking every widget to
    // find a handful of scroll frames is the kind of cost that does not show
    // up until the interface is large - which, with FrameXML loaded, it is.
    WidgetTree tree;
    const uint32_t a = tree.create(WidgetKind::Frame, tree.root(), "A");
    const uint32_t b = tree.create(WidgetKind::Frame, tree.root(), "B");
    tree.create(WidgetKind::Frame, tree.root(), "C");

    tree.markScrollFrame(a);
    tree.markScrollFrame(b);
    // Marking twice must not list it twice: SetScrollChild and CreateFrame
    // both mark, and the same frame goes through both.
    tree.markScrollFrame(a);

    REQUIRE(tree.scrollFrames().size() == 2);
    REQUIRE(tree.get(a)->isScrollFrame);
    REQUIRE(tree.get(b)->isScrollFrame);
}

TEST_CASE("Visibility is a state to be noticed, not an event to be sent",
          "[widget][layout]") {
    // Hiding a frame hides everything under it, and none of those had Hide
    // called on them - so anything watching for a frame to go away has to
    // compare what layout resolved rather than listen at the point something
    // was hidden three levels up. This is the property that makes it possible.
    WidgetTree tree;
    const uint32_t panel = tree.create(WidgetKind::Frame, tree.root(), "P");
    tree.get(panel)->width = 100.0f;
    tree.get(panel)->height = 100.0f;
    tree.addPoint(panel, Anchor{"CENTER", 0, "CENTER", 0.0f, 0.0f});

    const uint32_t inner = tree.create(WidgetKind::Frame, panel, "PInner");
    tree.get(inner)->width = 50.0f;
    tree.get(inner)->height = 50.0f;
    tree.addPoint(inner, Anchor{"CENTER", panel, "CENTER", 0.0f, 0.0f});

    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(panel)->visible);
    REQUIRE(tree.get(inner)->visible);

    // Only the panel is hidden; the child is still shown in its own right.
    tree.get(panel)->shown = false;
    tree.layout(1024.0f, 768.0f);
    REQUIRE_FALSE(tree.get(panel)->visible);
    REQUIRE_FALSE(tree.get(inner)->visible);
    REQUIRE(tree.get(inner)->shown);

    tree.get(panel)->shown = true;
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(inner)->visible);
}

TEST_CASE("A button shows one state texture, not all of them",
          "[widget][draworder]") {
    // A button carries art for each state and shows one. Drawing all of them
    // puts the disabled art over the normal art with the highlight permanently
    // on top, which is not a subtle fault - every button in the interface
    // looks hovered and wrong at once.
    WidgetTree tree;
    const uint32_t button = tree.create(WidgetKind::Frame, tree.root(), "B");
    tree.get(button)->objectType = "Button";
    tree.get(button)->width = 100.0f;
    tree.get(button)->height = 20.0f;
    tree.addPoint(button, Anchor{"CENTER", 0, "CENTER", 0.0f, 0.0f});

    auto art = [&](const char* name, ButtonArt kind) {
        const uint32_t t = tree.create(WidgetKind::Texture, button, name);
        tree.get(t)->texturePath = "Interface\\Art";
        tree.get(t)->buttonArt = kind;
        if (kind == ButtonArt::Normal) tree.get(button)->artShown.give(ButtonArtShown::Normal);
        if (kind == ButtonArt::Pushed) tree.get(button)->artShown.give(ButtonArtShown::Pushed);
        if (kind == ButtonArt::Disabled) tree.get(button)->artShown.give(ButtonArtShown::Disabled);
        tree.setAllPoints(t, button);
        return t;
    };
    const uint32_t normal    = art("BN", ButtonArt::Normal);
    const uint32_t pushed    = art("BP", ButtonArt::Pushed);
    const uint32_t highlight = art("BH", ButtonArt::Highlight);
    const uint32_t disabled  = art("BD", ButtonArt::Disabled);

    auto drawn = [&](uint32_t id) {
        for (const Widget* w : tree.drawOrder()) if (w->id == id) return true;
        return false;
    };

    // Idle: normal only.
    tree.setInteraction(0);
    tree.layout(1024.0f, 768.0f);
    REQUIRE(drawn(normal));
    REQUIRE_FALSE(drawn(pushed));
    REQUIRE_FALSE(drawn(highlight));
    REQUIRE_FALSE(drawn(disabled));

    // Hovered: the highlight joins it. The cursor lands on the button's own
    // art rather than the button, so hovering a child must count.
    tree.setInteraction(normal);
    tree.layout(1024.0f, 768.0f);
    REQUIRE(drawn(highlight));
    REQUIRE(drawn(normal));

    // Held: pushed replaces normal.
    tree.setInteraction(button);
    tree.get(button)->mouseButtonState(true);
    tree.layout(1024.0f, 768.0f);
    REQUIRE(drawn(pushed));
    REQUIRE_FALSE(drawn(normal));

    // Disabled: only the disabled art, and no highlight however hovered.
    tree.get(button)->setEnabled(false);
    tree.setInteraction(button);
    tree.layout(1024.0f, 768.0f);
    REQUIRE(drawn(disabled));
    REQUIRE_FALSE(drawn(normal));
    REQUIRE_FALSE(drawn(highlight));
}

TEST_CASE("A state the interface asked for outlasts the cursor",
          "[widget][draworder]") {
    // ActionButton_UpdateState holds down the button for an ability that is
    // toggled on, and moving the mouse must not let it back up. A selected tab
    // locks its highlight the same way.
    WidgetTree tree;
    const uint32_t button = tree.create(WidgetKind::Frame, tree.root(), "B");
    tree.get(button)->width = 40.0f;
    tree.get(button)->height = 40.0f;
    tree.addPoint(button, Anchor{"CENTER", 0, "CENTER", 0.0f, 0.0f});

    auto art = [&](const char* name, ButtonArt kind) {
        const uint32_t t = tree.create(WidgetKind::Texture, button, name);
        tree.get(t)->texturePath = "Interface\\Art";
        tree.get(t)->buttonArt = kind;
        if (kind == ButtonArt::Normal) tree.get(button)->artShown.give(ButtonArtShown::Normal);
        if (kind == ButtonArt::Pushed) tree.get(button)->artShown.give(ButtonArtShown::Pushed);
        if (kind == ButtonArt::Disabled) tree.get(button)->artShown.give(ButtonArtShown::Disabled);
        tree.setAllPoints(t, button);
        return t;
    };
    const uint32_t normal    = art("BN", ButtonArt::Normal);
    const uint32_t pushed    = art("BP", ButtonArt::Pushed);
    const uint32_t highlight = art("BH", ButtonArt::Highlight);

    auto drawn = [&](uint32_t id) {
        for (const Widget* w : tree.drawOrder()) if (w->id == id) return true;
        return false;
    };

    // Held down by the interface, with the cursor nowhere near it.
    tree.get(button)->setButtonState(Widget::ButtonState::Pushed, true);
    tree.setInteraction(0);
    tree.layout(1024.0f, 768.0f);
    REQUIRE(drawn(pushed));
    REQUIRE_FALSE(drawn(normal));

    // Released again, and the cursor still elsewhere.
    tree.get(button)->setButtonState(Widget::ButtonState::Normal, false);
    tree.layout(1024.0f, 768.0f);
    REQUIRE(drawn(normal));
    REQUIRE_FALSE(drawn(pushed));

    // A locked highlight stays lit without the cursor; a forced-disabled
    // button puts it out again, since disabled art replaces the lot.
    tree.get(button)->highlightLocked = true;
    tree.layout(1024.0f, 768.0f);
    REQUIRE(drawn(highlight));
    tree.get(button)->setButtonState(Widget::ButtonState::Disabled, false);
    tree.layout(1024.0f, 768.0f);
    REQUIRE_FALSE(drawn(highlight));
}

TEST_CASE("A region with neither size nor anchors fills its parent",
          "[widget][layout]") {
    // WoW's default, and not a rare shorthand: PlayerFrameTexture is the whole
    // of the player frame's art and MinimapBorder is the ring around the
    // minimap, and both are declared with nothing but a file. Laid out to
    // nothing they never reach the draw order, so they are never uploaded
    // either - which reads as missing art rather than as a layout fault.
    WidgetTree tree;
    const uint32_t frame = tree.create(WidgetKind::Frame, tree.root(), "F");
    tree.get(frame)->width = 232.0f;
    tree.get(frame)->height = 100.0f;
    tree.addPoint(frame, Anchor{"BOTTOMLEFT", 0, "BOTTOMLEFT", 10.0f, 20.0f});

    const uint32_t art = tree.create(WidgetKind::Texture, frame, "FArt");
    tree.get(art)->texturePath = "Interface\\Art";

    tree.layout(1024.0f, 768.0f);
    const Widget* a = tree.get(art);
    REQUIRE(a->rectW == Catch::Approx(232.0f));
    REQUIRE(a->rectH == Catch::Approx(100.0f));
    REQUIRE(a->left == Catch::Approx(10.0f));
    REQUIRE(a->bottom == Catch::Approx(20.0f));

    // A stated size still wins: only a region that says nothing gets the
    // parent's rect, or every deliberately small unanchored region would
    // suddenly cover its frame.
    const uint32_t sized = tree.create(WidgetKind::Texture, frame, "FSized");
    tree.get(sized)->texturePath = "Interface\\Art";
    tree.get(sized)->width = 16.0f;
    tree.get(sized)->height = 16.0f;
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(sized)->rectW == Catch::Approx(16.0f));
}

TEST_CASE("A frame knows its level before it is ever laid out",
          "[widget][layout]") {
    // GetFrameLevel answers with this, and FrameXML asks during OnLoad:
    // RaiseFrameLevel is frame:SetFrameLevel(frame:GetFrameLevel() + 1). A
    // frame that had never been laid out answered zero, so the adjustment was
    // computed against nothing and the frame ended up below its own parent -
    // which for the action bar meant the bar took every click aimed at a
    // button sitting on it.
    WidgetTree tree;
    const uint32_t bar = tree.create(WidgetKind::Frame, tree.root(), "Bar");
    const uint32_t art = tree.create(WidgetKind::Frame, bar, "BarArt");
    const uint32_t button = tree.create(WidgetKind::Frame, art, "BarButton");

    // Before any layout at all.
    REQUIRE(tree.get(art)->effLevel == tree.get(bar)->effLevel + 1);
    REQUIRE(tree.get(button)->effLevel == tree.get(art)->effLevel + 1);

    // And the relative adjustment FrameXML performs now lands above the
    // parent rather than at one.
    const int raised = tree.get(art)->effLevel + 1;
    tree.get(art)->level = raised;
    tree.get(art)->levelExplicit = true;
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(art)->effLevel > tree.get(bar)->effLevel);
}

TEST_CASE("A message frame keeps its lines and drops the oldest",
          "[widget][chat]") {
    // Chat is a list that grows at one end and falls off the other, not a
    // single string. AddMessage was a name in the method list and nothing
    // else, so every line the interface handed it went nowhere: the frame
    // received the events, formatted the text, and dropped it.
    WidgetTree tree;
    const uint32_t chat = tree.create(WidgetKind::Frame, tree.root(), "Chat");
    Widget* w = tree.get(chat);
    w->isMessageFrame = true;
    w->maxMessages = 3;
    w->width = 200.0f;
    w->height = 60.0f;
    tree.addPoint(chat, Anchor{"BOTTOMLEFT", 0, "BOTTOMLEFT", 0.0f, 0.0f});

    for (const char* line : {"one", "two", "three", "four"}) {
        w->messages.push_back({line, {1.0f, 1.0f, 1.0f, 1.0f}});
        while (w->messages.size() > w->maxMessages) w->messages.pop_front();
    }
    REQUIRE(w->messages.size() == 3);
    REQUIRE(w->messages.front().text == "two");
    REQUIRE(w->messages.back().text == "four");

    // A frame with lines paints, even though a bare frame does not.
    tree.layout(1024.0f, 768.0f);
    bool drawn = false;
    for (const Widget* d : tree.drawOrder()) if (d->id == chat) drawn = true;
    REQUIRE(drawn);

    // Emptied, it goes back to painting nothing.
    w->messages.clear();
    tree.layout(1024.0f, 768.0f);
    drawn = false;
    for (const Widget* d : tree.drawOrder()) if (d->id == chat) drawn = true;
    REQUIRE_FALSE(drawn);
}

TEST_CASE("A tooltip with lines paints; an empty one does not",
          "[widget][tooltip]") {
    // AddLine was a name in the method list and nothing else, so every tooltip
    // in the interface was shown, positioned, sized - and empty. A tooltip is
    // also a frame, and a frame paints nothing on its own, so having lines has
    // to be what makes it draw.
    WidgetTree tree;
    const uint32_t tip = tree.create(WidgetKind::Frame, tree.root(), "Tip");
    Widget* w = tree.get(tip);
    w->isTooltip = true;
    w->width = 120.0f;
    w->height = 40.0f;
    tree.addPoint(tip, Anchor{"CENTER", 0, "CENTER", 0.0f, 0.0f});

    tree.layout(1024.0f, 768.0f);
    bool drawn = false;
    for (const Widget* d : tree.drawOrder()) if (d->id == tip) drawn = true;
    REQUIRE_FALSE(drawn);

    w->tooltipLines.push_back({"Thunderfury", "", {1,1,1,1}, {1,1,1,1}});
    tree.layout(1024.0f, 768.0f);
    for (const Widget* d : tree.drawOrder()) if (d->id == tip) drawn = true;
    REQUIRE(drawn);
}

TEST_CASE("A tooltip anchored to its owner sits beside it", "[widget][tooltip]") {
    // SetOwner is what every tooltip in the interface calls before filling
    // itself, and it decided nothing - so a tooltip with lines would still
    // have appeared wherever its XML left it rather than beside the button it
    // describes. ANCHOR_RIGHT means the tooltip's left edge meets the owner's
    // right, which is the whole of the mapping.
    WidgetTree tree;
    const uint32_t button = tree.create(WidgetKind::Frame, tree.root(), "B");
    tree.get(button)->width = 40.0f;
    tree.get(button)->height = 40.0f;
    tree.addPoint(button, Anchor{"BOTTOMLEFT", 0, "BOTTOMLEFT", 100.0f, 100.0f});

    const uint32_t tip = tree.create(WidgetKind::Frame, tree.root(), "Tip");
    Widget* w = tree.get(tip);
    w->isTooltip = true;
    w->width = 120.0f;
    w->height = 40.0f;
    w->tooltipLines.push_back({"Fireball", "", {1,1,1,1}, {1,1,1,1}});
    tree.addPoint(tip, Anchor{"LEFT", button, "RIGHT", 0.0f, 0.0f});

    tree.layout(1024.0f, 768.0f);
    // The owner spans x 100..140; the tooltip starts where it ends.
    REQUIRE(tree.get(tip)->left == Catch::Approx(140.0f));
}

TEST_CASE("A frame with no anchor points is not displayed", "[widget][layout]") {
    // WoW's rule, and the reason for it is visible the moment it is missing:
    // FrameXML declares plenty of frames with no anchors - a money frame, a
    // dropdown, a quest reward panel - and every one of them fell to the
    // centre-on-parent default and sat in the middle of the screen looking
    // like a fault in something else.
    WidgetTree tree;
    const uint32_t stray = tree.create(WidgetKind::Frame, tree.root(), "Stray");
    tree.get(stray)->width = 285.0f;
    tree.get(stray)->height = 28.0f;

    tree.layout(1024.0f, 768.0f);
    REQUIRE_FALSE(tree.get(stray)->visible);

    // Anchored, it appears - and so does everything under it.
    const uint32_t child = tree.create(WidgetKind::Frame, stray, "StrayChild");
    tree.get(child)->width = 10.0f;
    tree.get(child)->height = 10.0f;
    tree.addPoint(child, Anchor{"CENTER", stray, "CENTER", 0.0f, 0.0f});
    tree.layout(1024.0f, 768.0f);
    REQUIRE_FALSE(tree.get(child)->visible);

    tree.addPoint(stray, Anchor{"CENTER", 0, "CENTER", 0.0f, 0.0f});
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(stray)->visible);
    REQUIRE(tree.get(child)->visible);

    // A region is different: with no anchors it fills its parent rather than
    // vanishing, which is what the art declared that way relies on.
    const uint32_t art = tree.create(WidgetKind::Texture, stray, "StrayArt");
    tree.get(art)->texturePath = "Interface\\Art";
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(art)->visible);
    REQUIRE(tree.get(art)->rectW == Catch::Approx(285.0f));
}

TEST_CASE("Setting a point that is already set replaces it", "[widget][layout]") {
    // FrameXML repositions frames with a bare SetPoint and no ClearAllPoints,
    // and relies on the second call displacing the first. The durability frame
    // is the case that showed it: the XML anchors it forty units right of the
    // minimap's bottom-right corner, and UIParentManageFramePositions then
    // anchors the same TOPRIGHT point back inside the screen. Keeping both left
    // two constraints on one edge, the first won, and the frame stayed forty
    // units past the right edge of the screen.
    WidgetTree tree;
    const uint32_t cluster = tree.create(WidgetKind::Frame, tree.root(), "Cluster");
    tree.get(cluster)->width = 192.0f;
    tree.get(cluster)->height = 192.0f;
    tree.addPoint(cluster, Anchor{"TOPRIGHT", 0, "TOPRIGHT", 0.0f, 0.0f});

    const uint32_t dur = tree.create(WidgetKind::Frame, tree.root(), "Durability");
    tree.get(dur)->width = 60.0f;
    tree.get(dur)->height = 65.0f;
    tree.addPoint(dur, Anchor{"TOPRIGHT", cluster, "BOTTOMRIGHT", 40.0f, 15.0f});
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(dur)->anchors.size() == 1u);
    REQUIRE(tree.get(dur)->left + tree.get(dur)->rectW == Catch::Approx(1064.0f));

    // The reposition, with the same point named again.
    tree.addPoint(dur, Anchor{"TOPRIGHT", cluster, "BOTTOMRIGHT", -20.0f, 15.0f});
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(dur)->anchors.size() == 1u);
    REQUIRE(tree.get(dur)->left + tree.get(dur)->rectW == Catch::Approx(1004.0f));

    // A different point still adds, because that is how a frame gets sized from
    // two opposing corners.
    tree.addPoint(dur, Anchor{"BOTTOMLEFT", cluster, "BOTTOMLEFT", 0.0f, 0.0f});
    REQUIRE(tree.get(dur)->anchors.size() == 2u);
}

TEST_CASE("A size just set reads back before the next layout", "[widget][layout]") {
    // FrameXML sizes things and measures them in the same breath. The container
    // frames set the height of each piece of their background art and then add
    // those heights up to size the frame itself:
    //
    //     frame:SetHeight(bgTop:GetHeight() + bgBottom:GetHeight() + middle)
    //
    // Answering GetHeight from the last laid-out rect makes that sum the
    // previous frame's numbers, and the art and the buttons anchored inside it
    // then describe two different frames - which is what put the item slots of
    // an opened bag below the art drawn for it.
    WidgetTree tree;
    const uint32_t art = tree.create(WidgetKind::Texture, tree.root(), "Art");
    tree.addPoint(art, Anchor{"TOPLEFT", 0, "TOPLEFT", 0.0f, 0.0f});
    tree.setHeight(art, 40.0f);
    tree.setWidth(art, 100.0f);
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(art)->rectH == Catch::Approx(40.0f));

    // Resized, and read back at once - no layout in between, exactly as
    // ContainerFrame_GenerateFrame does it.
    tree.setHeight(art, 94.0f);
    REQUIRE(tree.get(art)->rectH == Catch::Approx(94.0f));
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(art)->rectH == Catch::Approx(94.0f));

    // Where anchors decide the size, the layout still has the last word.
    const uint32_t stretched = tree.create(WidgetKind::Frame, tree.root(), "Stretched");
    tree.setHeight(stretched, 10.0f);
    tree.addPoint(stretched, Anchor{"TOPLEFT", 0, "TOPLEFT", 0.0f, 0.0f});
    tree.addPoint(stretched, Anchor{"BOTTOMRIGHT", 0, "BOTTOMRIGHT", 0.0f, 0.0f});
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(stretched)->rectH == Catch::Approx(768.0f));
}

TEST_CASE("A moved frame keeps its size and lands where it was dropped",
          "[widget][layout]") {
    // StartMoving has to detach a frame from whatever it was anchored to,
    // otherwise the drag and the anchor fight and the frame springs back. A bag
    // window is anchored to the one beside it, so this is every bag but the
    // first.
    WidgetTree tree;
    const uint32_t anchorFrame = tree.create(WidgetKind::Frame, tree.root(), "Neighbour");
    tree.get(anchorFrame)->width = 100.0f;
    tree.get(anchorFrame)->height = 50.0f;
    tree.addPoint(anchorFrame, Anchor{"BOTTOMLEFT", 0, "BOTTOMLEFT", 0.0f, 0.0f});

    const uint32_t bag = tree.create(WidgetKind::Frame, tree.root(), "Bag");
    tree.get(bag)->width = 200.0f;
    tree.get(bag)->height = 300.0f;
    tree.addPoint(bag, Anchor{"BOTTOMRIGHT", anchorFrame, "BOTTOMLEFT", 0.0f, 0.0f});
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(bag)->left == Catch::Approx(-200.0f));

    // Picked up: pinned where it stands, with its size intact.
    tree.pinToCurrentPosition(bag);
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(bag)->anchors.size() == 1u);
    REQUIRE(tree.get(bag)->left == Catch::Approx(-200.0f));
    REQUIRE(tree.get(bag)->rectW == Catch::Approx(200.0f));
    REQUIRE(tree.get(bag)->rectH == Catch::Approx(300.0f));

    // Dragged, and it stays dragged rather than springing back to the
    // neighbour it used to hang off.
    tree.nudge(bag, 250.0f, 60.0f);
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(bag)->left == Catch::Approx(50.0f));
    REQUIRE(tree.get(bag)->bottom == Catch::Approx(60.0f));
    REQUIRE(tree.get(bag)->rectW == Catch::Approx(200.0f));

    // Moving the neighbour no longer drags it along.
    tree.nudge(anchorFrame, 500.0f, 0.0f);
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(bag)->left == Catch::Approx(50.0f));
}

TEST_CASE("A moved frame gives way when the interface positions it again",
          "[widget][layout]") {
    // The anchor a move leaves behind is on whichever point the frame was
    // picked up by, and the interface re-anchors on its own points without
    // clearing first - updateContainerFrameAnchors sets BOTTOMRIGHT on every
    // bag each time one opens. Keeping both left two constraints on one axis,
    // and the bag opened with no width.
    WidgetTree tree;
    const uint32_t bag = tree.create(WidgetKind::Frame, tree.root(), "Bag");
    tree.get(bag)->width = 192.0f;
    tree.get(bag)->height = 240.0f;
    tree.addPoint(bag, Anchor{"BOTTOMRIGHT", 0, "BOTTOMRIGHT", -10.0f, 20.0f});
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(bag)->rectW == Catch::Approx(192.0f));

    // Dragged somewhere else.
    tree.pinToCurrentPosition(bag);
    tree.nudge(bag, -300.0f, 100.0f);
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(bag)->anchors.size() == 1u);
    REQUIRE(tree.get(bag)->left == Catch::Approx(522.0f));
    REQUIRE(tree.get(bag)->rectW == Catch::Approx(192.0f));

    // The interface positions it again, on a different point and without
    // clearing: the move's anchor gives way rather than fighting it.
    tree.addPoint(bag, Anchor{"BOTTOMRIGHT", 0, "BOTTOMRIGHT", -10.0f, 20.0f});
    tree.layout(1024.0f, 768.0f);
    REQUIRE(tree.get(bag)->anchors.size() == 1u);
    REQUIRE(tree.get(bag)->rectW == Catch::Approx(192.0f));
    REQUIRE(tree.get(bag)->left == Catch::Approx(1024.0f - 10.0f - 192.0f));

    // And an ordinary re-anchor after that still replaces by point, not by
    // clearing everything.
    tree.addPoint(bag, Anchor{"TOPLEFT", 0, "TOPLEFT", 5.0f, -5.0f});
    REQUIRE(tree.get(bag)->anchors.size() == 2u);
}

TEST_CASE("A clamped frame stops at the screen edge", "[widget][layout]") {
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, tree.root(), "Clamped");
    tree.setWidth(f, 200.0f);
    tree.setHeight(f, 100.0f);
    Anchor a; a.point = "BOTTOMLEFT"; a.relativePoint = "BOTTOMLEFT";
    a.x = 10.0f; a.y = 10.0f;
    tree.addPoint(f, a);
    tree.get(f)->clampedToScreen = true;
    tree.layout(kScreenW, kScreenH);

    // Dragged hard toward the bottom-left: it stops at the corner rather than
    // leaving the screen.
    tree.nudge(f, -500.0f, -500.0f);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(f)->left == Catch::Approx(0.0f));
    REQUIRE(tree.get(f)->bottom == Catch::Approx(0.0f));

    // And toward the top-right, where the limit is the far edge less its size.
    tree.nudge(f, 5000.0f, 5000.0f);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(f)->left == Catch::Approx(kScreenW - 200.0f));
    REQUIRE(tree.get(f)->bottom == Catch::Approx(kScreenH - 100.0f));
}

// 0x0048a840
TEST_CASE("A frame let go of hangs at the nearest of the screen's points", "[widget][layout]") {
    struct Case { float left, bottom; const char* point; float x, y; };
    // 100 by 60, at twice its own units.
    const Case cases[] = {
        {10.0f, kScreenH - 70.0f, "TOPLEFT", 5.0f, -5.0f},
        {kScreenW * 0.5f - 45.0f, kScreenH - 62.0f, "TOP", 2.5f, -1.0f},
        {kScreenW - 104.0f, kScreenH - 64.0f, "TOPRIGHT", -2.0f, -2.0f},
        {20.0f, kScreenH * 0.5f - 30.0f, "LEFT", 10.0f, 0.0f},
        {kScreenW * 0.5f - 50.0f, kScreenH * 0.5f - 10.0f, "CENTER", 0.0f, 10.0f},
        {kScreenW - 120.0f, kScreenH * 0.5f - 30.0f, "RIGHT", -10.0f, 0.0f},
        {8.0f, 6.0f, "BOTTOMLEFT", 4.0f, 3.0f},
        {kScreenW * 0.5f - 50.0f, 40.0f, "BOTTOM", 0.0f, 20.0f},
        {kScreenW - 100.0f, 0.0f, "BOTTOMRIGHT", 0.0f, 0.0f},
    };
    for (const Case& k : cases) {
        WidgetTree tree;
        const uint32_t f = tree.create(WidgetKind::Frame, tree.root(), "Moved");
        tree.setWidth(f, 50.0f);
        tree.setHeight(f, 30.0f);
        tree.get(f)->scale = 2.0f;
        Anchor a; a.point = "BOTTOMLEFT"; a.relativePoint = "BOTTOMLEFT";
        a.x = k.left / 2.0f;
        a.y = k.bottom / 2.0f;
        tree.addPoint(f, a);
        tree.layout(kScreenW, kScreenH);
        tree.placeNearest(f);
        REQUIRE(tree.get(f)->anchors.size() == 1);
        const Anchor& now = tree.get(f)->anchors.front();
        CHECK(now.point == k.point);
        CHECK(now.relativePoint == k.point);
        CHECK(now.relativeTo == tree.root());
        CHECK(now.x == Catch::Approx(k.x).margin(0.01));
        CHECK(now.y == Catch::Approx(k.y).margin(0.01));
        // Where it was.
        tree.layout(kScreenW, kScreenH);
        CHECK(tree.get(f)->left == Catch::Approx(k.left).margin(0.01));
        CHECK(tree.get(f)->bottom == Catch::Approx(k.bottom).margin(0.01));
        CHECK(tree.get(f)->rectW == Catch::Approx(100.0f));
    }
}

// 0x004893c0
TEST_CASE("A clamped frame's insets", "[widget][layout]") {
    for (const float scale : {1.0f, 2.0f}) {   // in its own units
        WidgetTree tree;
        const uint32_t f = tree.create(WidgetKind::Frame, tree.root(), "Clamped");
        tree.setWidth(f, 100.0f);
        tree.setHeight(f, 100.0f);
        Anchor a; a.point = "BOTTOMLEFT"; a.relativePoint = "BOTTOMLEFT";
        a.x = a.y = 50.0f;
        tree.addPoint(f, a);
        tree.get(f)->scale = scale;
        tree.get(f)->clampedToScreen = true;
        tree.get(f)->clampInsetL = -10.0f;
        tree.get(f)->clampInsetR = 12.0f;
        tree.get(f)->clampInsetT = 14.0f;
        tree.get(f)->clampInsetB = -16.0f;
        tree.layout(kScreenW, kScreenH);
        tree.nudge(f, -5000.0f, -5000.0f);
        tree.layout(kScreenW, kScreenH);
        CHECK(tree.get(f)->left == Catch::Approx(10.0f * scale));
        CHECK(tree.get(f)->bottom == Catch::Approx(16.0f * scale));
        tree.nudge(f, 5000.0f, 5000.0f);
        tree.layout(kScreenW, kScreenH);
        CHECK(tree.get(f)->left == Catch::Approx(kScreenW - (12.0f + 100.0f) * scale));
        CHECK(tree.get(f)->bottom == Catch::Approx(kScreenH - (14.0f + 100.0f) * scale));
    }
}

TEST_CASE("An unclamped frame is free to leave the screen", "[widget][layout]") {
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, tree.root(), "Free");
    tree.setWidth(f, 200.0f);
    tree.setHeight(f, 100.0f);
    Anchor a; a.point = "BOTTOMLEFT"; a.relativePoint = "BOTTOMLEFT";
    a.x = 10.0f; a.y = 10.0f;
    tree.addPoint(f, a);
    tree.layout(kScreenW, kScreenH);

    tree.nudge(f, -500.0f, 0.0f);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(f)->left == Catch::Approx(-490.0f));
}

TEST_CASE("A clamped frame is brought on-screen wherever it was placed",
          "[widget][layout]") {
    // Saved positions from a larger resolution land frames outside; pinning
    // them where they are would make them unrecoverable, which is the very
    // thing clamping exists to prevent.
    //
    // This used to assert that the layout left it stranded and only a *drag*
    // pulled it back. That was too narrow, and tooltips are what it cost:
    // GameTooltipTemplate is clamped and every tooltip inherits it, but a
    // tooltip is anchored beside its owner and never dragged, so one owned by
    // a frame near an edge ran straight off the screen. A clamped frame is
    // clamped however it got where it is.
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, tree.root(), "Stranded");
    tree.setWidth(f, 200.0f);
    tree.setHeight(f, 100.0f);
    Anchor a; a.point = "BOTTOMLEFT"; a.relativePoint = "BOTTOMLEFT";
    a.x = -300.0f; a.y = 10.0f;
    tree.addPoint(f, a);
    tree.get(f)->clampedToScreen = true;
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(f)->left == Catch::Approx(0.0f));

    // And it stays there: dragging further left cannot push it back out.
    tree.nudge(f, -50.0f, 0.0f);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(f)->left == Catch::Approx(0.0f));
}

TEST_CASE("A clamped tooltip anchored past the right edge is pulled back in",
          "[widget][layout]") {
    // The calendar button sits at the right of the minimap and anchors its
    // tooltip ANCHOR_RIGHT, so the tooltip's left edge starts at the button's
    // right edge - a few pixels from the screen edge, with the whole width of
    // the tooltip still to come.
    WidgetTree tree;
    const uint32_t owner = tree.create(WidgetKind::Frame, tree.root(), "Button");
    tree.setWidth(owner, 32.0f);
    tree.setHeight(owner, 32.0f);
    Anchor oa; oa.point = "BOTTOMRIGHT"; oa.relativePoint = "BOTTOMRIGHT";
    oa.x = 0.0f; oa.y = 400.0f;
    tree.addPoint(owner, oa);

    const uint32_t tip = tree.create(WidgetKind::Frame, tree.root(), "Tip");
    tree.setWidth(tip, 250.0f);
    tree.setHeight(tip, 60.0f);
    Anchor ta; ta.point = "LEFT"; ta.relativeTo = owner; ta.relativePoint = "RIGHT";
    tree.addPoint(tip, ta);
    tree.get(tip)->clampedToScreen = true;
    tree.layout(kScreenW, kScreenH);

    // Fully on screen, and hard against the edge it would otherwise have
    // crossed rather than merely nearer to it.
    REQUIRE(tree.get(tip)->left + tree.get(tip)->rectW <= Catch::Approx(kScreenW));
    REQUIRE(tree.get(tip)->left == Catch::Approx(kScreenW - 250.0f));
}

// 0x004893c0: the left edge first and the right one after it.
TEST_CASE("A frame wider than the screen is held by its right edge", "[widget][layout]") {
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, tree.root(), "Huge");
    tree.setWidth(f, kScreenW + 400.0f);
    tree.setHeight(f, 100.0f);
    Anchor a; a.point = "BOTTOMLEFT"; a.relativePoint = "BOTTOMLEFT";
    a.x = -100.0f; a.y = 10.0f;
    tree.addPoint(f, a);
    tree.get(f)->clampedToScreen = true;
    tree.layout(kScreenW, kScreenH);

    tree.nudge(f, -50.0f, 0.0f);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(f)->left == Catch::Approx(-400.0f));
}

TEST_CASE("Raise puts a frame in front of its strata", "[widget][layout]") {
    WidgetTree tree;
    const uint32_t a = tree.create(WidgetKind::Frame, tree.root(), "A");
    const uint32_t b = tree.create(WidgetKind::Frame, tree.root(), "B");
    Anchor p; p.point = "CENTER"; p.relativePoint = "CENTER";
    tree.addPoint(a, p);
    tree.addPoint(b, p);
    asWindow(tree, a);
    asWindow(tree, b);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(a)->effLevel == tree.get(b)->effLevel);

    tree.raise(a);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(a)->effLevel > tree.get(b)->effLevel);

    // And it survives the next layout, which would otherwise recompute the
    // level from the parent and undo it.
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(a)->effLevel > tree.get(b)->effLevel);

    tree.raise(b);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(b)->effLevel > tree.get(a)->effLevel);
}

TEST_CASE("Raising does not cross a strata boundary", "[widget][layout]") {
    // Strata outrank levels: a raised DIALOG frame still sits under a TOOLTIP
    // one, which is the whole point of having strata.
    WidgetTree tree;
    const uint32_t low  = tree.create(WidgetKind::Frame, tree.root(), "Low");
    const uint32_t high = tree.create(WidgetKind::Frame, tree.root(), "High");
    Anchor p; p.point = "CENTER"; p.relativePoint = "CENTER";
    tree.addPoint(low, p);
    tree.addPoint(high, p);
    tree.get(low)->strata  = FrameStrata::Dialog;
    tree.get(low)->strataExplicit  = true;
    tree.get(high)->strata = FrameStrata::Tooltip;
    tree.get(high)->strataExplicit = true;
    asWindow(tree, low);
    asWindow(tree, high);
    tree.layout(kScreenW, kScreenH);

    tree.raise(low);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(low)->effStrata == FrameStrata::Dialog);
    REQUIRE(tree.get(high)->effStrata == FrameStrata::Tooltip);
}

TEST_CASE("Scale sizes a frame and its offsets, and compounds", "[widget][layout]") {
    WidgetTree tree;
    const uint32_t outer = tree.create(WidgetKind::Frame, tree.root(), "Outer");
    tree.setWidth(outer, 200.0f);
    tree.setHeight(outer, 100.0f);
    Anchor a; a.point = "BOTTOMLEFT"; a.relativePoint = "BOTTOMLEFT";
    a.x = 100.0f; a.y = 50.0f;
    tree.addPoint(outer, a);
    tree.get(outer)->scale = 0.5f;

    // A child at its own scale: the two multiply, as they do in WoW.
    const uint32_t inner = tree.create(WidgetKind::Frame, outer, "Inner");
    tree.setWidth(inner, 100.0f);
    tree.setHeight(inner, 100.0f);
    Anchor b; b.point = "BOTTOMLEFT"; b.relativePoint = "BOTTOMLEFT";
    tree.addPoint(inner, b);
    tree.get(inner)->scale = 0.5f;
    tree.layout(kScreenW, kScreenH);

    REQUIRE(tree.get(outer)->rectW == Catch::Approx(100.0f));   // 200 * 0.5
    REQUIRE(tree.get(outer)->left  == Catch::Approx(50.0f));    // offset scaled too
    REQUIRE(tree.get(inner)->effScale == Catch::Approx(0.25f));
    REQUIRE(tree.get(inner)->rectW == Catch::Approx(25.0f));    // 100 * 0.25
}

TEST_CASE("An unscaled tree lays out exactly as before", "[widget][layout]") {
    // The safety property the whole change rests on: with every scale at 1,
    // each multiplication is by 1 and nothing moves.
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, tree.root(), "Plain");
    tree.setWidth(f, 200.0f);
    tree.setHeight(f, 100.0f);
    Anchor a; a.point = "BOTTOMLEFT"; a.relativePoint = "BOTTOMLEFT";
    a.x = 37.0f; a.y = 11.0f;
    tree.addPoint(f, a);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(f)->effScale == Catch::Approx(1.0f));
    REQUIRE(tree.get(f)->left   == Catch::Approx(37.0f));
    REQUIRE(tree.get(f)->bottom == Catch::Approx(11.0f));
    REQUIRE(tree.get(f)->rectW  == Catch::Approx(200.0f));
    REQUIRE(tree.get(f)->rectH  == Catch::Approx(100.0f));
}

TEST_CASE("Hit rect insets bring the clickable area in", "[widget][input]") {
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, tree.root(), "Panel");
    tree.setWidth(f, 200.0f);
    tree.setHeight(f, 100.0f);
    Anchor a; a.point = "BOTTOMLEFT"; a.relativePoint = "BOTTOMLEFT";
    tree.addPoint(f, a);
    tree.get(f)->mouseEnabled = true;
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.hitTest(190.0f, 90.0f) == f);   // inside, before insets

    // PaperDollFrame's shape: nothing off the left or top, a strip off the
    // right and a deeper one off the bottom.
    tree.get(f)->hitInsetRight  = 30.0f;
    tree.get(f)->hitInsetBottom = 45.0f;
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.hitTest(190.0f, 90.0f) != f);   // now in the inset strip
    REQUIRE(tree.hitTest(150.0f, 90.0f) == f);   // still inside
    REQUIRE(tree.hitTest(150.0f, 20.0f) != f);   // below the bottom inset
    REQUIRE(tree.hitTest(5.0f,  90.0f) == f);    // left edge untouched
}

TEST_CASE("A negative inset reaches outside the frame", "[widget][input]") {
    // WoW's sense: negative expands. Small buttons use it to be clickable
    // beyond their art.
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, tree.root(), "Tiny");
    tree.setWidth(f, 20.0f);
    tree.setHeight(f, 20.0f);
    Anchor a; a.point = "BOTTOMLEFT"; a.relativePoint = "BOTTOMLEFT";
    a.x = 100.0f; a.y = 100.0f;
    tree.addPoint(f, a);
    tree.get(f)->mouseEnabled = true;
    tree.get(f)->hitInsetLeft = -10.0f;
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.hitTest(95.0f, 110.0f) == f);   // outside the rect, inside the hit area
}

TEST_CASE("A frame inset to nothing takes no clicks", "[widget][input]") {
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, tree.root(), "Closed");
    tree.setWidth(f, 40.0f);
    tree.setHeight(f, 40.0f);
    Anchor a; a.point = "BOTTOMLEFT"; a.relativePoint = "BOTTOMLEFT";
    tree.addPoint(f, a);
    tree.get(f)->mouseEnabled = true;
    tree.get(f)->hitInsetLeft = 25.0f;
    tree.get(f)->hitInsetRight = 25.0f;   // overlapping insets
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.hitTest(20.0f, 20.0f) != f);
}

TEST_CASE("Raising a window carries its regions with it", "[widget][layout]") {
    // The shape the character sheet has: a window, a frame inside it, and a
    // label inside that. Raising the window must lift all three, or the label
    // sorts under the window's own art and vanishes.
    WidgetTree tree;
    const uint32_t win = tree.create(WidgetKind::Frame, tree.root(), "Window");
    const uint32_t inner = tree.create(WidgetKind::Frame, win, "Inner");
    const uint32_t label = tree.create(WidgetKind::FontString, inner, "Label");
    Anchor p; p.point = "CENTER"; p.relativePoint = "CENTER";
    tree.addPoint(win, p);
    tree.addPoint(inner, p);
    tree.addPoint(label, p);
    const uint32_t other = tree.create(WidgetKind::Frame, tree.root(), "Other");
    tree.addPoint(other, p);
    asWindow(tree, win);
    asWindow(tree, other);
    tree.layout(kScreenW, kScreenH);

    tree.raise(win);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(win)->effLevel > tree.get(other)->effLevel);
    REQUIRE(tree.get(inner)->effLevel > tree.get(win)->effLevel);
    REQUIRE(tree.get(label)->effLevel > tree.get(inner)->effLevel);
}

TEST_CASE("A child with its own level still follows when the parent is raised",
          "[widget][layout]") {
    // SetFrameLevel makes a child's level explicit, and FrameXML calls it
    // freely - RaiseFrameLevelByTwo alone is used all over. In WoW a child's
    // level is relative to its parent, so raising the parent must carry it.
    WidgetTree tree;
    const uint32_t win = tree.create(WidgetKind::Frame, tree.root(), "Window");
    const uint32_t inner = tree.create(WidgetKind::Frame, win, "Inner");
    Anchor p; p.point = "CENTER"; p.relativePoint = "CENTER";
    tree.addPoint(win, p);
    const uint32_t other = tree.create(WidgetKind::Frame, tree.root(), "Other");
    asWindow(tree, win);
    asWindow(tree, other);
    tree.addPoint(inner, p);
    const uint32_t over = tree.create(WidgetKind::Frame, tree.root(), "Over");
    tree.addPoint(over, p);
    tree.setFrameLevel(over, 9);
    for (const uint32_t f : {win, over}) {
        tree.setWidth(f, 50.0f);
        tree.setHeight(f, 50.0f);
        tree.get(f)->topLevel = true;
    }
    tree.layout(kScreenW, kScreenH);
    // What RaiseFrameLevelByTwo does.
    tree.get(inner)->level = tree.get(inner)->effLevel + 2;
    tree.get(inner)->levelExplicit = true;
    tree.layout(kScreenW, kScreenH);
    tree.raise(win);
    tree.layout(kScreenW, kScreenH);
    // The levels between that no frame has go (0x00495060), the order stays.
    REQUIRE(tree.get(win)->effLevel > tree.get(over)->effLevel);
    REQUIRE(tree.get(inner)->effLevel > tree.get(win)->effLevel);
}

TEST_CASE("An edge and a centre do not resize a frame", "[widget][layout]") {
    // The reputation rows are the case this is about, and they use both rules
    // at once. The XML hangs each row's TOPRIGHT under the row above; then
    // ReputationFrame_SetRowType adds a LEFT anchor to indent it.
    //
    // On x that is a 0 and a 1 - opposite edges - so the row is meant to
    // stretch from its indent to the frame's right edge. On y it is a top edge
    // and a *centre*, which is not a pair WoW sizes from: the row keeps the
    // height its template gave it.
    //
    // Sizing from that pair instead gave twice the gap between the top and the
    // frame's middle, so every row was stretched to most of the frame's height
    // and drawn over the one before it.
    WidgetTree tree;
    const uint32_t frame = tree.create(WidgetKind::Frame, tree.root(), "RepFrame");
    tree.setWidth(frame, 300.0f);
    tree.setHeight(frame, 340.0f);
    Anchor fa; fa.point = "BOTTOMLEFT"; fa.relativePoint = "BOTTOMLEFT";
    tree.addPoint(frame, fa);

    const uint32_t row = tree.create(WidgetKind::Frame, frame, "Row1");
    tree.setWidth(row, 240.0f);
    tree.setHeight(row, 21.0f);
    Anchor top; top.point = "TOPRIGHT"; top.relativeTo = frame;
    top.relativePoint = "TOPRIGHT"; top.x = -8.0f; top.y = -83.0f;
    tree.addPoint(row, top);
    Anchor left; left.point = "LEFT"; left.relativeTo = frame;
    left.relativePoint = "LEFT"; left.x = 44.0f;
    tree.addPoint(row, left);

    tree.layout(kScreenW, kScreenH);
    const Widget* w = tree.get(row);

    // Height untouched by the centre anchor.
    REQUIRE(w->rectH == Catch::Approx(21.0f));
    // Top edge still where the XML anchor put it.
    REQUIRE(w->bottom + w->rectH ==
            Catch::Approx(tree.get(frame)->bottom + 340.0f - 83.0f));
    // Width spans indent to right edge, which is what the two x anchors mean.
    REQUIRE(w->rectW == Catch::Approx(300.0f - 44.0f - 8.0f));
}

TEST_CASE("SetParent moves the frame, not just the answer to GetParent",
          "[widget_tree]") {
    // SetParent used to write a field on the Lua table and nothing else, so a
    // reparented frame kept being laid out, clipped and shown or hidden by the
    // parent it had left. QuestInfo reparents every element of a quest into
    // either the quest giver's panel or the quest log's scroll child each time
    // it displays one, so the quest text was being anchored into a window it
    // did not belong to.
    WidgetTree tree;
    const uint32_t giver = tree.create(WidgetKind::Frame, tree.root(), "Giver");
    const uint32_t log   = tree.create(WidgetKind::Frame, tree.root(), "Log");
    const uint32_t text  = tree.create(WidgetKind::Frame, giver, "QuestText");

    REQUIRE(tree.get(text)->parent == giver);
    REQUIRE(tree.get(giver)->children.size() == 1u);

    tree.setParent(text, log);
    CHECK(tree.get(text)->parent == log);
    // Exactly one parent holds it, or layout draws it twice or not at all.
    CHECK(tree.get(giver)->children.empty());
    CHECK(tree.get(log)->children.size() == 1u);
}

TEST_CASE("a reparented frame inherits the new parent's visibility",
          "[widget_tree]") {
    // The half that made this worth more than tidiness. Visibility is resolved
    // down the parent chain at layout, so a frame moved into a hidden window
    // must go with it - and one moved out of a hidden window must come back.
    WidgetTree tree;
    const uint32_t shown  = tree.create(WidgetKind::Frame, tree.root(), "Shown");
    const uint32_t hidden = tree.create(WidgetKind::Frame, tree.root(), "Hidden");
    for (uint32_t f : {shown, hidden}) {
        Anchor a; a.point = "BOTTOMLEFT"; a.relativePoint = "BOTTOMLEFT";
        tree.addPoint(f, a);
        tree.setWidth(f, 100.0f);
        tree.setHeight(f, 100.0f);
    }
    tree.get(hidden)->shown = false;

    const uint32_t child = tree.create(WidgetKind::Frame, shown, "Child");
    Anchor ca; ca.point = "BOTTOMLEFT"; ca.relativeTo = shown;
    ca.relativePoint = "BOTTOMLEFT";
    tree.addPoint(child, ca);
    tree.setWidth(child, 10.0f);
    tree.setHeight(child, 10.0f);

    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(child)->visible);

    tree.setParent(child, hidden);
    tree.layout(kScreenW, kScreenH);
    CHECK_FALSE(tree.get(child)->visible);

    tree.setParent(child, shown);
    tree.layout(kScreenW, kScreenH);
    CHECK(tree.get(child)->visible);
}

TEST_CASE("a frame cannot be put inside itself", "[widget_tree]") {
    // Layout walks children, so a cycle never returns. Refused rather than
    // clamped: there is no sensible parent to fall back to.
    WidgetTree tree;
    const uint32_t outer = tree.create(WidgetKind::Frame, tree.root(), "Outer");
    const uint32_t inner = tree.create(WidgetKind::Frame, outer, "Inner");

    tree.setParent(outer, inner);
    CHECK(tree.get(outer)->parent == tree.root());
    tree.setParent(outer, outer);
    CHECK(tree.get(outer)->parent == tree.root());
}

TEST_CASE("a frame that asks for a size and resolves to none is distinguishable",
          "[widget_tree]") {
    // The signature the takeover check looks for, pinned here because the
    // check itself only runs in a live client. A zero anywhere up the scale
    // chain leaves a frame laid out, shown, and occupying nothing - which is
    // what a CVar read answering "0" for uiScale did to every dropdown in the
    // interface: built, drawn, invisible.
    //
    // The distinction that keeps the check quiet is between a frame that never
    // asked for a size and one whose size did not survive. Only the second is
    // a fault.
    WidgetTree tree;
    const uint32_t sized = tree.create(WidgetKind::Frame, tree.root(), "Sized");
    Anchor a; a.point = "BOTTOMLEFT"; a.relativePoint = "BOTTOMLEFT";
    tree.addPoint(sized, a);
    tree.setWidth(sized, 200.0f);
    tree.setHeight(sized, 100.0f);

    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(sized)->rectW > 0.0f);
    REQUIRE(tree.get(sized)->rectH > 0.0f);

    // Scaled to nothing: still shown, still asking for 200x100, resolving to
    // nothing at all.
    tree.get(sized)->scale = 0.0f;
    tree.layout(kScreenW, kScreenH);
    const Widget* w = tree.get(sized);
    CHECK(w->visible);
    CHECK(w->width == Catch::Approx(200.0f));
    CHECK(w->rectW == Catch::Approx(0.0f));

    // A frame that never asked for a size must not look the same, or the
    // check reports a page of them every run.
    const uint32_t bare = tree.create(WidgetKind::Frame, tree.root(), "Bare");
    Anchor b; b.point = "BOTTOMLEFT"; b.relativePoint = "BOTTOMLEFT";
    tree.addPoint(bare, b);
    tree.layout(kScreenW, kScreenH);
    CHECK(tree.get(bare)->width == Catch::Approx(0.0f));
    CHECK(tree.get(bare)->height == Catch::Approx(0.0f));
}

TEST_CASE("an unanchored frame is not drawn and is still running",
          "[widget_tree]") {
    // Two questions that look like one. WoW does not draw a frame with no
    // anchors - that is why a stray panel does not land in the middle of the
    // screen - but such a frame is still shown, and its OnUpdate still runs.
    // Eight of FrameXML's drivers are exactly that shape: a CreateFrame that
    // is never positioned and carries nothing but an OnUpdate.
    // frameFadeManager drives every fade in the interface, frameFlashManager
    // every flash, AnimUpdateFrame the animation system.
    //
    // Asking `visible` - which means "would be drawn" - stops all of them.
    WidgetTree tree;
    const uint32_t driver = tree.create(WidgetKind::Frame, tree.root(), "Driver");
    tree.layout(kScreenW, kScreenH);

    const Widget* w = tree.get(driver);
    CHECK(w->visibleChain);        // shown, and the root is shown
    CHECK_FALSE(w->visible);       // but nowhere to be drawn
}

TEST_CASE("a hidden ancestor stops the chain as well as the drawing",
          "[widget_tree]") {
    // The half that must keep working: hiding a window has to stop what is
    // inside it, driver frame or not.
    WidgetTree tree;
    const uint32_t window = tree.create(WidgetKind::Frame, tree.root(), "Window");
    Anchor a; a.point = "BOTTOMLEFT"; a.relativePoint = "BOTTOMLEFT";
    tree.addPoint(window, a);
    tree.setWidth(window, 100.0f);
    tree.setHeight(window, 100.0f);
    const uint32_t driver = tree.create(WidgetKind::Frame, window, "InnerDriver");

    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(driver)->visibleChain);

    tree.get(window)->shown = false;
    tree.layout(kScreenW, kScreenH);
    CHECK_FALSE(tree.get(driver)->visibleChain);
    CHECK_FALSE(tree.get(driver)->visible);
}

// ── Colour picker arithmetic ────────────────────────────────────────────
//
// Pure conversion, and the one part of the picker that can be checked without
// a device: the wheel, the bar and the drag all read hue-saturation-value and
// every one of them has to agree on what that means.

TEST_CASE("hsv and rgb round-trip through each other", "[widget_tree]") {
    // The six corners of the cube plus a middling colour, because the sector
    // arithmetic branches six ways and each boundary is where an off-by-one
    // hides. Blizzard's own defaults live at these corners: chat channel
    // colours are largely saturated primaries.
    const float cases[][3] = {
        {1.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 0.0f}, {0.0f, 1.0f, 0.0f},
        {0.0f, 1.0f, 1.0f}, {0.0f, 0.0f, 1.0f}, {1.0f, 0.0f, 1.0f},
        {0.25f, 0.5f, 0.75f}, {0.6f, 0.6f, 0.6f},
    };
    for (const auto& rgb : cases) {
        float hsv[3], back[3];
        rgbToHsv(rgb, hsv);
        hsvToRgb(hsv, back);
        CHECK(back[0] == Catch::Approx(rgb[0]).margin(0.002));
        CHECK(back[1] == Catch::Approx(rgb[1]).margin(0.002));
        CHECK(back[2] == Catch::Approx(rgb[2]).margin(0.002));
    }
}

TEST_CASE("grey reports no saturation and black no value", "[widget_tree]") {
    // Why the picker keeps its own hue rather than reading it back: these two
    // have no hue to report, and taking the zero would swing the wheel thumb
    // to red every time the value bar reached the bottom.
    float hsv[3];
    const float grey[3] = {0.5f, 0.5f, 0.5f};
    rgbToHsv(grey, hsv);
    CHECK(hsv[1] == Catch::Approx(0.0f));
    CHECK(hsv[2] == Catch::Approx(0.5f));

    const float black[3] = {0.0f, 0.0f, 0.0f};
    rgbToHsv(black, hsv);
    CHECK(hsv[2] == Catch::Approx(0.0f));
}

TEST_CASE("hue wraps rather than running off either end", "[widget_tree]") {
    // The drag computes hue from atan2, which answers in (-pi, pi] - half of
    // the wheel is a negative turn. A hue outside [0,1) has to mean the same
    // colour as the one inside it, or dragging through the six-o'clock
    // position would jump the colour.
    float below[3], above[3];
    const float hsvBelow[3] = {-0.25f, 1.0f, 1.0f};
    const float hsvAbove[3] = {0.75f, 1.0f, 1.0f};
    hsvToRgb(hsvBelow, below);
    hsvToRgb(hsvAbove, above);
    CHECK(below[0] == Catch::Approx(above[0]).margin(0.002));
    CHECK(below[1] == Catch::Approx(above[1]).margin(0.002));
    CHECK(below[2] == Catch::Approx(above[2]).margin(0.002));
}

TEST_CASE("a texture the client renders into is drawn without a file",
          "[widget_tree]") {
    // The player's portrait is a Texture declared with no file, because the
    // picture is a character rendered offscreen and handed over as a live
    // handle. Both halves of the draw path have to agree that "no file" is not
    // "nothing to draw" - the renderer's own copy of this test was the missing
    // half, and the portrait was discarded every frame for four days.
    WidgetTree tree;
    const uint32_t live = tree.create(WidgetKind::Texture, tree.root(), "PlayerPortrait");
    Anchor a; a.point = "CENTER"; a.relativePoint = "CENTER";
    tree.addPoint(live, a);
    tree.setWidth(live, 60.0f);
    tree.setHeight(live, 60.0f);

    tree.layout(kScreenW, kScreenH);
    bool drawn = false;
    for (const Widget* w : tree.drawOrder()) drawn |= (w->id == live);
    CHECK_FALSE(drawn);            // no file and no handle: nothing to draw

    tree.get(live)->externalTexture = 0xABCD;
    tree.layout(kScreenW, kScreenH);
    drawn = false;
    for (const Widget* w : tree.drawOrder()) drawn |= (w->id == live);
    CHECK(drawn);
}

TEST_CASE("a portrait belongs to one unit at a time", "[widget_tree]") {
    // TargetFrame's portrait is asked for "target" and for "player" in turn,
    // as the player targets themselves and then something else. A texture left
    // claimed by both is handed two faces a frame and keeps whichever was
    // written last, which is how a portrait shows the wrong unit.
    WidgetTree tree;
    const uint32_t tex = tree.create(WidgetKind::Texture, tree.root(), "TargetFramePortrait");

    tree.setPortraitUnit(tex, "target");
    CHECK(tree.portraitsFor("target").size() == 1);
    CHECK(tree.portraitsFor("player").empty());

    // Claiming it for someone else releases it from the first, and clears the
    // handle with it: dropping the claim alone would leave the last face on
    // screen until something overwrote it.
    tree.get(tex)->externalTexture = 0x1234;
    tree.setPortraitUnit(tex, "player");
    CHECK(tree.portraitsFor("target").empty());
    CHECK(tree.portraitsFor("player").size() == 1);
    CHECK(tree.get(tex)->externalTexture == 0);

    // An empty unit releases it outright.
    tree.get(tex)->externalTexture = 0x5678;
    tree.setPortraitUnit(tex, "");
    CHECK(tree.portraitsFor("player").empty());
    CHECK(tree.get(tex)->externalTexture == 0);
}

TEST_CASE("claiming the same portrait twice claims it once", "[widget_tree]") {
    // And does not clear the handle on the way, which a release-then-claim
    // would: the draw loop writes the handle once a frame and a claim that
    // zeroed it in between would flicker.
    WidgetTree tree;
    const uint32_t tex = tree.create(WidgetKind::Texture, tree.root(), "P");
    tree.setPortraitUnit(tex, "pet");
    tree.get(tex)->externalTexture = 0x99;
    tree.setPortraitUnit(tex, "pet");
    CHECK(tree.portraitsFor("pet").size() == 1);
    CHECK(tree.get(tex)->externalTexture == 0x99);
}

TEST_CASE("a model frame carries what it has been asked to try on",
          "[widget_tree]") {
    // The dressing room's contents belong to the frame, not to the
    // application: a second one would have its own, and closing this one is
    // what empties it.
    WidgetTree tree;
    const uint32_t model = tree.create(WidgetKind::Frame, tree.root(), "DressUpModel");
    CHECK(tree.get(model)->tryOnItems.empty());

    tree.get(model)->tryOnItems.push_back({1234u, 5u});
    tree.get(model)->tryOnItems.push_back({5678u, 1u});
    CHECK(tree.get(model)->tryOnItems.size() == 2);

    tree.get(model)->tryOnItems.clear();
    CHECK(tree.get(model)->tryOnItems.empty());
}

TEST_CASE("The screen sits above UIParent so a frame can leave it",
          "[widget][layout]") {
    // Hiding UIParent is how FrameXML clears the interface out of the way of a
    // fullscreen panel: uiparent.lua's fullscreen path is UIParent:Hide()
    // followed by frame:Show(). A frame that cannot get out from under
    // UIParent goes down with everything the call was meant to make room for,
    // which is what left the world map hiding the interface and then itself.
    WidgetTree tree;
    REQUIRE(tree.root() != tree.uiParentId());
    REQUIRE(tree.get(tree.uiParentId())->parent == tree.root());

    // A frame with no parent named hangs off UIParent, as almost everything
    // does...
    const uint32_t child = tree.create(WidgetKind::Frame, tree.uiParentId(), "Child");
    tree.setAllPoints(child, tree.uiParentId());
    // ...and SetParent(nil) takes it out to the screen, not back to UIParent.
    // Anchored like the world map is, which is what makes it drawable at all:
    // a frame with no anchor points is not displayed, whoever its parent is.
    const uint32_t loose = tree.create(WidgetKind::Frame, tree.uiParentId(), "Loose");
    tree.setParent(loose, 0);
    tree.setAllPoints(loose, tree.root());
    REQUIRE(tree.get(loose)->parent == tree.root());
    REQUIRE(tree.get(child)->parent == tree.uiParentId());

    // So hiding UIParent takes one down and leaves the other standing.
    tree.get(tree.uiParentId())->shown = false;
    tree.layout(kScreenW, kScreenH);
    CHECK(tree.get(child)->visible == false);
    CHECK(tree.get(loose)->visible == true);
}

TEST_CASE("A rect that is not a number is never hit", "[widget][hittest]") {
    // Every comparison against a nan is false, so a naive range test lets one
    // through at any coordinate: `x < left` and `x > right` are both false and
    // the frame reads as hit wherever the cursor is. One mouse-enabled frame
    // answering every hit test tells the rest of the client the interface owns
    // the mouse, and the camera stops turning anywhere on screen - which is
    // what a chat window whose saved position had gone to nan did.
    WidgetTree tree;
    const uint32_t good = tree.create(WidgetKind::Frame, tree.uiParentId(), "Good");
    Widget* g = tree.get(good);
    g->mouseEnabled = true;
    g->width = 20.0f;
    g->height = 20.0f;
    tree.addPoint(good, Anchor{.point = "BOTTOMLEFT", .relativePoint = "BOTTOMLEFT",
                               .x = 10.0f, .y = 10.0f});
    // Shown by the layout, as every frame is: the hit test looks only among
    // the frames the tree has seen become visible.
    const uint32_t bad = tree.create(WidgetKind::Frame, tree.uiParentId(), "Bad");
    tree.get(bad)->width = 100.0f;
    tree.get(bad)->height = 100.0f;
    tree.addPoint(bad, Anchor{});
    tree.get(bad)->mouseEnabled = false;
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.get(good)->visible);
    REQUIRE(tree.get(good)->left == 10.0f);
    REQUIRE(tree.hitTest(15.0f, 15.0f) == good);
    REQUIRE(tree.hitTest(500.0f, 500.0f) == 0);

    Widget* b = tree.get(bad);
    REQUIRE(b->visible);
    b->mouseEnabled = true;
    b->left = std::numeric_limits<float>::quiet_NaN();
    b->bottom = 0.0f; b->rectW = 100.0f; b->rectH = 100.0f;

    // Nowhere near it, and it must still lose.
    CHECK(tree.hitTest(500.0f, 500.0f) == 0);
    // And it must not take a hit away from a frame that really is there.
    CHECK(tree.hitTest(15.0f, 15.0f) == good);
}

TEST_CASE("An edge anchor positions the frame, not the centre beside it",
          "[widget][layout]") {
    // The talent frame's points bar, which is a common shape: LEFT, RIGHT and
    // BOTTOM together.
    //
    // An anchor constrains both axes whether it meant to or not. LEFT is the
    // left edge and the vertical centre; RIGHT is the right edge and the same
    // centre. So on y this frame has three constraints - two centres that came
    // along with the horizontal pair, and the one that is actually about y.
    //
    // Positioning from the first anchor put the bar at its parent's vertical
    // centre and ignored the bottom edge it was given. The scroll frame above
    // it is anchored to its top, so the talent tree got half the height it
    // should have, was cut off, and would not scroll - it had been made
    // shorter than the content it was showing rather than taller.
    WidgetTree tree;
    const uint32_t frame = tree.create(WidgetKind::Frame, tree.root(), "Panel");
    tree.setWidth(frame, 384.0f);
    tree.setHeight(frame, 512.0f);
    tree.addPoint(frame, Anchor{"BOTTOMLEFT", 0, "BOTTOMLEFT", 0.0f, 0.0f});

    const uint32_t bar = tree.create(WidgetKind::Frame, frame, "PointsBar");
    tree.setWidth(bar, 331.0f);
    tree.setHeight(bar, 26.0f);
    tree.addPoint(bar, Anchor{"LEFT", frame, "LEFT", 16.0f, 0.0f});
    tree.addPoint(bar, Anchor{"RIGHT", frame, "RIGHT", -36.0f, 0.0f});
    tree.addPoint(bar, Anchor{"BOTTOM", frame, "BOTTOM", 0.0f, 81.0f});

    tree.layout(kScreenW, kScreenH);
    const Widget* w = tree.get(bar);
    const Widget* p = tree.get(frame);

    // The bottom edge it was given, not the centre it was not.
    REQUIRE(w->bottom == Catch::Approx(p->bottom + 81.0f));
    REQUIRE(w->bottom != Catch::Approx(p->bottom + (512.0f - 26.0f) * 0.5f));
    // Height untouched: a centre and an edge still do not resize.
    REQUIRE(w->rectH == Catch::Approx(26.0f));
    // Width from the opposite pair, which is what LEFT and RIGHT do mean.
    REQUIRE(w->rectW == Catch::Approx(384.0f - 16.0f - 36.0f));
}

TEST_CASE("The wheel finds a frame that took the wheel and not the mouse",
          "[widget][scroll][hittest]") {
    // EnableMouseWheel and EnableMouse are separate in WoW, and
    // UIPanelScrollFrameTemplate asks for only the first: it declares
    // OnMouseWheel and never enables the mouse. Hit-testing the wheel with the
    // test written for the mouse therefore found no scroll frame in the whole
    // interface, and the wheel fell through to the camera - nothing with a
    // scroll bar scrolled, the talent tree included.
    WidgetTree tree;
    const uint32_t scroll = tree.create(WidgetKind::Frame, tree.root(), "S");
    tree.get(scroll)->isScrollFrame = true;
    tree.get(scroll)->wheelEnabled = true;
    tree.get(scroll)->mouseEnabled = false;   // as the template leaves it
    tree.get(scroll)->width = 100.0f;
    tree.get(scroll)->height = 100.0f;
    tree.addPoint(scroll, Anchor{"BOTTOMLEFT", 0, "BOTTOMLEFT", 0.0f, 0.0f});

    tree.layout(kScreenW, kScreenH);

    // Invisible to the mouse, which is correct and is why it must not be the
    // test the wheel uses.
    REQUIRE(tree.hitTest(50.0f, 50.0f) != scroll);
    REQUIRE(tree.wheelFramesAt(50.0f, 50.0f) == std::vector<uint32_t>{scroll});

    // P51: a list's rows are buttons beside the scroll frame, over it, and
    // take only the mouse. The client's wheel list has no such frame in it
    // (0x00494890); every frame that takes the wheel is, the topmost first.
    const uint32_t row = tree.create(WidgetKind::Frame, tree.root(), "Row");
    tree.get(row)->mouseEnabled = true;
    tree.get(row)->level = 9;
    tree.get(row)->levelExplicit = true;
    tree.get(row)->width = 100.0f;
    tree.get(row)->height = 20.0f;
    tree.addPoint(row, Anchor{"BOTTOMLEFT", 0, "BOTTOMLEFT", 0.0f, 40.0f});
    const uint32_t inner = tree.create(WidgetKind::Frame, scroll, "Inner");
    tree.get(inner)->wheelEnabled = true;
    tree.get(inner)->width = 100.0f;
    tree.get(inner)->height = 100.0f;
    tree.addPoint(inner, Anchor{"BOTTOMLEFT", 0, "BOTTOMLEFT", 0.0f, 0.0f});
    tree.layout(kScreenW, kScreenH);
    CHECK(tree.hitTest(50.0f, 50.0f) == row);
    CHECK(tree.wheelFramesAt(50.0f, 50.0f) == std::vector<uint32_t>{inner, scroll});
}

// P36: a frame is a level above the whole of its parent, so what it paints
// itself is over its parent's regions, OVERLAY among them; a model goes with
// its frame's ARTWORK, after the regions there (0x00960240).
TEST_CASE("What a child frame paints is over its parent's regions", "[widget][draworder]") {
    WidgetTree tree;
    const auto frame = [&](uint32_t parent, const char* name) {
        const uint32_t id = tree.create(WidgetKind::Frame, parent, name);
        tree.get(id)->width = 100.0f;
        tree.get(id)->height = 100.0f;
        tree.addPoint(id, Anchor{"BOTTOMLEFT", 0, "BOTTOMLEFT", 0.0f, 0.0f});
        return id;
    };
    const auto region = [&](uint32_t parent, const char* name, DrawLayer layer) {
        const uint32_t id = tree.create(WidgetKind::Texture, parent, name);
        tree.get(id)->width = 100.0f;
        tree.get(id)->height = 100.0f;
        tree.get(id)->layer = layer;
        tree.get(id)->texturePath = "DressUpBackground-BloodElf1";
        tree.addPoint(id, Anchor{"BOTTOMLEFT", 0, "BOTTOMLEFT", 0.0f, 0.0f});
        return id;
    };
    const uint32_t window = frame(tree.root(), "Window");
    const uint32_t model = frame(window, "Model");
    const uint32_t box = frame(window, "Box");
    tree.get(model)->externalTexture = 1;
    tree.get(box)->hasBackdrop = true;
    const uint32_t picture = region(window, "Picture", DrawLayer::Overlay);
    const uint32_t under = region(model, "Under", DrawLayer::Background);
    const uint32_t beside = region(model, "Beside", DrawLayer::Artwork);
    const uint32_t over = region(model, "Over", DrawLayer::Overlay);
    const uint32_t inBox = region(box, "InBox", DrawLayer::Background);
    const uint32_t button = frame(model, "Button");
    const uint32_t art = region(button, "Art", DrawLayer::Background);
    tree.layout(kScreenW, kScreenH);
    const auto at = [&](uint32_t id) {
        const auto& order = tree.drawOrder();
        for (size_t i = 0; i < order.size(); ++i)
            if (order[i]->id == id) return static_cast<int>(i);
        return -1;
    };
    REQUIRE(at(model) >= 0);
    REQUIRE(at(box) >= 0);
    CHECK(at(picture) < at(model));
    CHECK(at(picture) < at(box));
    CHECK(at(under) < at(model));
    CHECK(at(beside) < at(model));
    CHECK(at(model) < at(over));
    CHECK(at(model) < at(art));
    CHECK(at(box) < at(inBox));
}

// A measurement taken between two moves.
//
// Rects used to be answered only from the once-a-frame pass, so a frame
// anchored inside a handler measured as though it had never been placed - its
// own size sitting at the origin - until the next frame came round. The
// interface is written against a client that answers whenever it is asked: the
// quest tracker anchors each objective line and immediately reads the edge it
// landed on to know how tall the block grew. Every read came back zero, the
// tracker concluded it had nothing to show, and collapsed itself.
//
// Nothing about this is visible in a single pass, which is why it wants
// pinning: lay out, and both the old behaviour and the new one agree.
TEST_CASE("A rect is resolved when it is asked for, not when the frame ends",
          "[widget][anchor][layout]") {
    WidgetTree tree;
    tree.layout(kScreenW, kScreenH);

    const uint32_t a = tree.create(WidgetKind::Frame, tree.uiParentId(), "A");
    tree.setWidth(a, 100.0f);
    tree.setHeight(a, 40.0f);
    Anchor top;
    top.point = "TOPLEFT";
    top.relativeTo = tree.uiParentId();
    top.relativePoint = "TOPLEFT";
    top.x = 10.0f;
    top.y = -20.0f;
    tree.addPoint(a, top);

    // Asked for without a pass in between, exactly as a handler would.
    tree.resolveWidget(a);
    const Widget* wa = tree.get(a);
    REQUIRE(wa != nullptr);
    CHECK(wa->bottom + wa->rectH == Catch::Approx(kScreenH - 20.0f));
    CHECK(wa->left == Catch::Approx(10.0f));

    // And a second frame hung off the first, which is the shape the tracker
    // builds: each line is anchored to the one above it and then measured.
    const uint32_t b = tree.create(WidgetKind::Frame, tree.uiParentId(), "B");
    tree.setWidth(b, 100.0f);
    tree.setHeight(b, 40.0f);
    Anchor under;
    under.point = "TOP";
    under.relativeTo = a;
    under.relativePoint = "BOTTOM";
    under.y = -5.0f;
    tree.addPoint(b, under);

    tree.resolveWidget(b);
    const Widget* wb = tree.get(b);
    REQUIRE(wb != nullptr);
    // A's bottom is 748 - 40 = 708, and B hangs 5 below that.
    CHECK(wb->bottom + wb->rectH == Catch::Approx(kScreenH - 20.0f - 40.0f - 5.0f));

    // The screen and UIParent are placed by the full pass and have no anchors
    // of their own, so a chain that walks onto them must stop rather than run
    // the anchor solver over them - that gave the screen a rect derived from
    // nothing and put everything measured against it in the wrong place.
    const Widget* ui = tree.get(tree.uiParentId());
    REQUIRE(ui != nullptr);
    CHECK(ui->rectH == Catch::Approx(kScreenH));
    CHECK(ui->bottom == Catch::Approx(0.0f));
}

TEST_CASE("Two frames anchored to each other do not resolve for ever",
          "[widget][anchor][layout]") {
    WidgetTree tree;
    tree.layout(kScreenW, kScreenH);
    const uint32_t a = tree.create(WidgetKind::Frame, tree.uiParentId(), "CycleA");
    const uint32_t b = tree.create(WidgetKind::Frame, tree.uiParentId(), "CycleB");
    tree.setWidth(a, 10.0f); tree.setHeight(a, 10.0f);
    tree.setWidth(b, 10.0f); tree.setHeight(b, 10.0f);
    Anchor toB; toB.point = "TOP"; toB.relativeTo = b; toB.relativePoint = "BOTTOM";
    Anchor toA; toA.point = "TOP"; toA.relativeTo = a; toA.relativePoint = "BOTTOM";
    tree.addPoint(a, toB);
    tree.addPoint(b, toA);
    // The rects are whatever they are; what is pinned is that asking returns.
    tree.resolveWidget(a);
    SUCCEED("resolving a cycle terminated");
}

// The other kind of size, measured the moment it is created.
//
// Width can be stated or it can fall out of two opposing anchors, and only the
// second goes through the solver. The achievement rows use it - each gates its
// own layout on `objectives:GetHeight() > 0` and then anchors LEFT and RIGHT to
// its neighbours - so a size that resolves for stated widths and not for solved
// ones would leave that whole panel collapsed while the simpler cases worked.
TEST_CASE("A size that comes out of the solver resolves when asked for too",
          "[widget][anchor][layout]") {
    WidgetTree tree;
    tree.layout(kScreenW, kScreenH);

    const uint32_t parent = tree.create(WidgetKind::Frame, tree.uiParentId(), "P");
    tree.setWidth(parent, 300.0f);
    tree.setHeight(parent, 200.0f);
    Anchor centre;
    centre.point = "CENTER";
    centre.relativeTo = tree.uiParentId();
    centre.relativePoint = "CENTER";
    tree.addPoint(parent, centre);

    const uint32_t child = tree.create(WidgetKind::Frame, parent, "C");
    tree.setHeight(child, 50.0f);
    Anchor l; l.point = "LEFT";  l.relativeTo = parent; l.relativePoint = "LEFT";  l.x =  20.0f;
    Anchor r; r.point = "RIGHT"; r.relativeTo = parent; r.relativePoint = "RIGHT"; r.x = -30.0f;
    tree.addPoint(child, l);
    tree.addPoint(child, r);

    tree.resolveWidget(child);
    const Widget* wc = tree.get(child);
    REQUIRE(wc != nullptr);
    CHECK(wc->rectW == Catch::Approx(300.0f - 20.0f - 30.0f));
    CHECK(wc->rectH == Catch::Approx(50.0f));
}

// Where a status bar's fill draws, relative to the bar's own art.
//
// In the real client the fill is a region of the bar like any other, and
// <StatusBar drawLayer="..."> is that region's layer. Here the bar draws its
// own fill, so the bar has to sort where the fill belongs rather than where a
// frame would - otherwise the fill goes under everything the bar owns whatever
// it asked for, and a bar with a dark backing of its own wears it over the
// fill.
//
// CastingBarFrameTemplate is exactly that shape and is what this reproduces: a
// BACKGROUND backing, a BORDER fill, and ARTWORK border art. Twenty bars in
// the interface declare a layer this way and every one of them was ignored,
// because the declaration is emitted as a call on the bar and the bar is a
// frame.
TEST_CASE("A bar's fill draws in the layer it asked for", "[widget][statusbar][layer]") {
    WidgetTree tree;

    const uint32_t bar = tree.create(WidgetKind::Frame, tree.uiParentId(), "Bar");
    {
        Widget* w = tree.get(bar);
        REQUIRE(w != nullptr);
        w->isStatusBar = true;
        w->barTexture = "Interface\\TargetingFrame\\UI-StatusBar";
        w->barLayer = DrawLayer::Border;
        w->width = 100.0f;
        w->height = 20.0f;
    }
    Anchor at;
    at.point = "TOPLEFT";
    at.relativeTo = tree.uiParentId();
    at.relativePoint = "TOPLEFT";
    tree.addPoint(bar, at);

    // The bar's own regions, in the two layers that bracket the fill.
    auto region = [&](const char* name, DrawLayer layer) {
        const uint32_t id = tree.create(WidgetKind::Texture, bar, name);
        Widget* w = tree.get(id);
        w->layer = layer;
        w->texturePath = "Interface\\Test";
        Anchor a;
        a.point = "TOPLEFT";
        a.relativeTo = bar;
        a.relativePoint = "TOPLEFT";
        tree.addPoint(id, a);
        w->width = 100.0f;
        w->height = 20.0f;
        return id;
    };
    const uint32_t backing = region("Backing", DrawLayer::Background);
    const uint32_t border  = region("BorderArt", DrawLayer::Artwork);

    tree.layout(kScreenW, kScreenH);

    auto indexOf = [&](uint32_t id) {
        const auto& order = tree.drawOrder();
        for (size_t i = 0; i < order.size(); ++i) {
            if (order[i]->id == id) return static_cast<int>(i);
        }
        return -1;
    };
    const int iBacking = indexOf(backing);
    const int iFill    = indexOf(bar);
    const int iBorder  = indexOf(border);

    INFO("backing " << iBacking << ", fill " << iFill << ", border art " << iBorder);
    REQUIRE(iBacking >= 0);
    REQUIRE(iFill >= 0);
    REQUIRE(iBorder >= 0);
    CHECK(iBacking < iFill);    // the backing stays behind the fill
    CHECK(iFill < iBorder);     // and the frame's art stays in front of it
}

TEST_CASE("A bar with no fill still sorts as the frame it is",
          "[widget][statusbar][layer]") {
    // The bump above is for the fill. A bar that has no fill texture has
    // nothing to place, and moving it would shuffle a frame for no reason.
    WidgetTree tree;
    const uint32_t bar = tree.create(WidgetKind::Frame, tree.uiParentId(), "EmptyBar");
    {
        Widget* w = tree.get(bar);
        w->isStatusBar = true;
        w->hasBackdrop = true;          // so it is drawn at all
        w->barLayer = DrawLayer::Overlay;
        w->width = 100.0f;
        w->height = 20.0f;
    }
    Anchor at;
    at.point = "TOPLEFT";
    at.relativeTo = tree.uiParentId();
    at.relativePoint = "TOPLEFT";
    tree.addPoint(bar, at);

    const uint32_t sibling = tree.create(WidgetKind::Texture, bar, "Above");
    {
        Widget* w = tree.get(sibling);
        w->layer = DrawLayer::Background;
        w->texturePath = "Interface\\Test";
        w->width = 10.0f;
        w->height = 10.0f;
    }
    Anchor a;
    a.point = "TOPLEFT";
    a.relativeTo = bar;
    a.relativePoint = "TOPLEFT";
    tree.addPoint(sibling, a);

    tree.layout(kScreenW, kScreenH);
    auto indexOf = [&](uint32_t id) {
        const auto& order = tree.drawOrder();
        for (size_t i = 0; i < order.size(); ++i) {
            if (order[i]->id == id) return static_cast<int>(i);
        }
        return -1;
    };
    // No fill, so the bar keeps its own level and its child draws over it,
    // however the bar's unused fill layer is set.
    CHECK(indexOf(bar) < indexOf(sibling));
}

TEST_CASE("Raise is idempotent", "[widget][level]") {
    // ShowUIPanel raises on every panel open, so a Raise that adds one whether
    // or not anything is above it is a leak measured in panel opens. A quest
    // frame that starts at level 3 was found at 344 after a play session.
    WidgetTree tree;
    Anchor p;
    p.point = "CENTER";
    p.relativePoint = "CENTER";
    const auto window = [&](const char* name) {
        const uint32_t id = tree.create(WidgetKind::Frame, tree.rootId(), name);
        tree.setWidth(id, 50.0f);
        tree.setHeight(id, 50.0f);
        tree.addPoint(id, p);
        tree.get(id)->topLevel = true;
        return id;
    };
    const uint32_t a = window("A"), b = window("B");
    tree.layout(1920.0f, 1080.0f);
    for (int i = 0; i < 9; ++i) {
        tree.raise(a);
        tree.layout(1920.0f, 1080.0f);
    }
    const int aLevel = tree.get(a)->effLevel;
    CHECK(aLevel > tree.get(b)->effLevel);
    CHECK(aLevel <= 2);
    for (int i = 0; i < 99; ++i) {
        tree.raise(i % 2 ? a : b);
        tree.layout(1920.0f, 1080.0f);
    }
    CHECK(tree.get(b)->effLevel > tree.get(a)->effLevel);
    CHECK(tree.get(b)->effLevel <= 3);
}

// 0x004951a0, 0x00494d20, 0x00495060
TEST_CASE("A window raised: over what covers it, with all that is in it", "[widget][level]") {
    WidgetTree tree;
    const auto frame = [&](const char* name, uint32_t parent, float x) {
        const uint32_t id = tree.create(WidgetKind::Frame, parent, name);
        tree.setWidth(id, 50.0f);
        tree.setHeight(id, 50.0f);
        Anchor p;
        p.point = "CENTER";
        p.relativePoint = "CENTER";
        p.x = x;
        tree.addPoint(id, p);
        return id;
    };
    const uint32_t win = frame("Win", tree.rootId(), 0.0f);
    const uint32_t button = frame("Button", win, 0.0f);
    const uint32_t over = frame("Over", tree.rootId(), 20.0f);
    const uint32_t far = frame("Far", tree.rootId(), 400.0f);
    for (int i = 0; i < 3; ++i) tree.setFrameLevel(over, tree.get(over)->effLevel + 100);
    tree.setFrameLevel(far, 120);
    const uint32_t dialog = frame("Dialog", tree.rootId(), 0.0f);
    tree.setFrameStrata(dialog, FrameStrata::Dialog);
    tree.setFrameLevel(dialog, 77);
    tree.layout(kScreenW, kScreenH);
    const auto level = [&](uint32_t id) { return tree.get(id)->effLevel; };
    const int inIt = level(button) - level(win), before = level(win);

    // Nothing that is in no window.
    tree.raise(button);
    CHECK(level(win) == before);
    tree.get(win)->topLevel = true;
    tree.raise(button);
    CHECK(level(win) > level(over));
    CHECK(level(win) < 10);
    CHECK(level(button) - level(win) == inIt);
    CHECK(level(over) > level(far));
    CHECK(level(dialog) == 77);
    tree.layout(kScreenW, kScreenH);
    CHECK(level(button) - level(win) == inIt);

    // One that covers nothing of it, or is hidden, is none to come over.
    tree.setFrameLevel(far, level(win) + 5);
    tree.setFrameLevel(over, level(win) + 5);
    tree.get(over)->shown = false;
    tree.layout(kScreenW, kScreenH);
    const int stays = level(win);
    tree.raise(win);
    CHECK(level(win) == stays);
    tree.get(over)->shown = true;
    tree.layout(kScreenW, kScreenH);
    tree.raise(win);
    CHECK(level(win) > level(over));

    // Up by 128 at most, and what is in it as much (0x004910a0).
    for (int i = 0; i < 150; ++i) {
        const uint32_t one = frame("One", tree.rootId(), 0.0f);
        while (level(one) < level(win) + 10 + i) tree.setFrameLevel(one, level(win) + 10 + i);
    }
    tree.layout(kScreenW, kScreenH);
    tree.raise(win);
    CHECK(level(button) - level(win) == inIt);
    tree.layout(kScreenW, kScreenH);
    CHECK(level(button) - level(win) == inIt);
}

TEST_CASE("A scroll frame clips its scroll child, not its scroll bar",
          "[widget][layout][scroll]") {
    // A scroll frame shows a window onto a taller child, and everything under
    // that child is bounded by the window. Its *own* children are not all that
    // child: the scroll bar is one too, and it sits alongside the window
    // rather than inside it.
    //
    // Clipping every child put each bar entirely outside its own clip rect,
    // which does not trim it - it deletes it. Bar, track, thumb and both
    // buttons were laid out, drawn and cut away to nothing, and the same rect
    // is what the hit test consults, so they could not be clicked either.
    WidgetTree tree;
    const uint32_t panel = tree.create(WidgetKind::Frame, 0, "Panel");
    tree.get(panel)->width = 400.0f;
    tree.get(panel)->height = 400.0f;
    tree.addPoint(panel, Anchor{});

    const uint32_t scroll = tree.create(WidgetKind::Frame, panel, "Scroll");
    tree.markScrollFrame(scroll);
    tree.get(scroll)->width = 300.0f;
    tree.get(scroll)->height = 300.0f;
    tree.addPoint(scroll, Anchor{});

    const uint32_t child = tree.create(WidgetKind::Frame, scroll, "ScrollChild");
    tree.get(scroll)->scrollChild = child;
    tree.get(child)->width = 300.0f;
    tree.get(child)->height = 900.0f;   // taller than the window, as it should be
    tree.addPoint(child, Anchor{});

    const uint32_t bar = tree.create(WidgetKind::Frame, scroll, "ScrollBar");
    tree.get(bar)->width = 16.0f;
    tree.get(bar)->height = 300.0f;
    tree.addPoint(bar, Anchor{});

    // Something inside the scroll child, however deep, is still bounded by the
    // window - that is the whole point of a scroll frame.
    const uint32_t deep = tree.create(WidgetKind::Frame, child, "Deep");
    tree.get(deep)->width = 50.0f;
    tree.get(deep)->height = 50.0f;
    tree.addPoint(deep, Anchor{});

    tree.layout(kScreenW, kScreenH);

    CHECK(tree.get(child)->clipTo == scroll);
    CHECK(tree.get(deep)->clipTo == scroll);
    // The bar inherits whatever clips the scroll frame itself - here, nothing.
    CHECK(tree.get(bar)->clipTo != scroll);
    CHECK(tree.get(bar)->clipTo == tree.get(scroll)->clipTo);
}

TEST_CASE("Button art fills the button on an axis its anchors leave open",
          "[widget][layout][buttonart]") {
    // CharacterFrameTabButtonTemplate's highlight carries a LEFT and a RIGHT
    // anchor and no <Size>. That pair is opposite edges on x, so the width
    // comes out of it; on y both anchors are the same centre, which resizes
    // nothing, and the height came out zero. A region with no height is not
    // drawn, so the highlight behind every tab on the character sheet, the
    // merchant, the mail, the friends list and the auction house was built,
    // positioned and never seen.
    WidgetTree tree;
    const uint32_t button = tree.create(WidgetKind::Frame, 0, "Tab");
    tree.get(button)->width = 120.0f;
    tree.get(button)->height = 32.0f;
    tree.addPoint(button, Anchor{});

    auto edge = [&](uint32_t id, const char* point, float x) {
        Anchor a;
        a.point = point;
        a.relativePoint = point;
        a.relativeTo = button;
        a.x = x;
        tree.addPoint(id, a);
    };

    const uint32_t art = tree.create(WidgetKind::Texture, button, "Highlight");
    tree.get(art)->texturePath = "Interface\\Buttons\\Highlight.blp";
    tree.get(art)->buttonArt = ButtonArt::Highlight;
    edge(art, "LEFT", 10.0f);
    edge(art, "RIGHT", -10.0f);

    // And one that states its own size, which must be left exactly as it is -
    // TabButtonTemplate's highlight says 5 by 32 and means it.
    const uint32_t sized = tree.create(WidgetKind::Texture, button, "SizedArt");
    tree.get(sized)->texturePath = "Interface\\Buttons\\Highlight.blp";
    tree.get(sized)->buttonArt = ButtonArt::Highlight;
    tree.get(sized)->width = 5.0f;
    tree.get(sized)->height = 12.0f;
    tree.addPoint(sized, Anchor{});

    tree.layout(kScreenW, kScreenH);

    // The pair still decides the width; only the empty axis is filled in.
    CHECK(tree.get(art)->rectW == Catch::Approx(100.0f));
    CHECK(tree.get(art)->rectH == Catch::Approx(32.0f));
    CHECK(tree.get(art)->bottom == Catch::Approx(tree.get(button)->bottom));

    CHECK(tree.get(sized)->rectW == Catch::Approx(5.0f));
    CHECK(tree.get(sized)->rectH == Catch::Approx(12.0f));
}

TEST_CASE("Edges that cross give no size rather than a negative one",
          "[widget][layout]") {
    // A scroll bar's middle piece stretches from the top piece's bottom edge to
    // the bottom piece's top edge. On a bar shorter than the two end pieces
    // together those are the wrong way round: the macro frame's bar is 146 tall
    // and its ends are 102 and 106, so the middle solved to minus 55. Retail's
    // art overlaps the same way on a short bar - the overlap is not the fault,
    // carrying the negative onward is.
    //
    // A rect with a negative extent is inverted rather than empty, so every
    // containment test it takes part in answers about a region that is not
    // there: what clips it, what it clips, whether a click landed inside it.
    WidgetTree tree;
    const uint32_t bar = tree.create(WidgetKind::Frame, 0, "Bar");
    tree.get(bar)->width = 31.0f;
    tree.get(bar)->height = 146.0f;
    tree.addPoint(bar, Anchor{});

    auto piece = [&](const char* name, const char* point, float h) {
        const uint32_t id = tree.create(WidgetKind::Texture, bar, name);
        tree.get(id)->texturePath = "Interface\\ScrollBar.blp";
        tree.get(id)->width = 31.0f;
        tree.get(id)->height = h;
        Anchor a;
        a.point = point;
        a.relativePoint = point;
        a.relativeTo = bar;
        tree.addPoint(id, a);
        return id;
    };
    const uint32_t top = piece("Top", "TOP", 102.0f);
    const uint32_t bottom = piece("Bottom", "BOTTOM", 106.0f);

    const uint32_t middle = tree.create(WidgetKind::Texture, bar, "Middle");
    tree.get(middle)->texturePath = "Interface\\ScrollBar.blp";
    tree.get(middle)->width = 31.0f;
    tree.get(middle)->height = 1.0f;
    {
        Anchor a;
        a.point = "TOP"; a.relativePoint = "BOTTOM"; a.relativeTo = top;
        tree.addPoint(middle, a);
        Anchor b;
        b.point = "BOTTOM"; b.relativePoint = "TOP"; b.relativeTo = bottom;
        tree.addPoint(middle, b);
    }

    tree.layout(kScreenW, kScreenH);

    // The two ends really do overlap here - that is the situation, not a bug.
    REQUIRE(tree.get(top)->bottom < tree.get(bottom)->bottom + tree.get(bottom)->rectH);
    CHECK(tree.get(middle)->rectH == Catch::Approx(0.0f));
    CHECK(tree.get(middle)->rectH >= 0.0f);
}

TEST_CASE("Anchors decide a size only when they pin opposite edges",
          "[widget][anchor]") {
    // The rule the layout solves by, asked from the anchors alone so the passes
    // that must know a size *before* the solve get the same answer. A texture
    // sized from its own image must not overrule a pair of anchors, and must
    // still fill in an axis those anchors say nothing about.
    auto at = [](const char* point) {
        Anchor a;
        a.point = point;
        a.relativePoint = point;
        return a;
    };

    CHECK(anchorsSpanAxis({at("LEFT"), at("RIGHT")}, true));
    CHECK_FALSE(anchorsSpanAxis({at("LEFT"), at("RIGHT")}, false));

    CHECK(anchorsSpanAxis({at("TOP"), at("BOTTOM")}, false));
    CHECK_FALSE(anchorsSpanAxis({at("TOP"), at("BOTTOM")}, true));

    // Corners pin both.
    CHECK(anchorsSpanAxis({at("TOPLEFT"), at("BOTTOMRIGHT")}, true));
    CHECK(anchorsSpanAxis({at("TOPLEFT"), at("BOTTOMRIGHT")}, false));

    // An edge and a centre are two different fractions and size nothing -
    // the distinction that kept every reputation row from being stretched.
    CHECK_FALSE(anchorsSpanAxis({at("TOP"), at("CENTER")}, false));
    CHECK_FALSE(anchorsSpanAxis({at("LEFT"), at("CENTER")}, true));

    // One anchor is a position, never a size.
    CHECK_FALSE(anchorsSpanAxis({at("LEFT")}, true));
    CHECK_FALSE(anchorsSpanAxis({}, true));
}

TEST_CASE("A scroll frame's child is visible without anchors of its own",
          "[widget][layout][scroll]") {
    // A scroll child carries no anchors: SetScrollChild positions it, the
    // anchor solver does not. The unanchored-frame rule that hides a frame
    // with nothing to anchor to must not catch it, or it takes every element
    // inside it down with it - which blanked the whole quest dialog while
    // every frame in it measured correct.
    WidgetTree tree;
    const uint32_t panel = tree.create(WidgetKind::Frame, 0, "Panel");
    tree.get(panel)->width = 400.0f;
    tree.get(panel)->height = 400.0f;
    tree.addPoint(panel, Anchor{});

    const uint32_t scroll = tree.create(WidgetKind::Frame, panel, "Scroll");
    tree.markScrollFrame(scroll);
    tree.get(scroll)->width = 300.0f;
    tree.get(scroll)->height = 300.0f;
    tree.addPoint(scroll, Anchor{});

    // No anchors on the child - exactly as SetScrollChild leaves it.
    const uint32_t child = tree.create(WidgetKind::Frame, scroll, "Child");
    tree.get(scroll)->scrollChild = child;
    tree.get(child)->width = 300.0f;
    tree.get(child)->height = 900.0f;

    const uint32_t text = tree.create(WidgetKind::FontString, child, "Text");
    tree.get(text)->text = "Quest description";
    tree.addPoint(text, Anchor{});

    tree.layout(kScreenW, kScreenH);

    CHECK(tree.get(child)->visible);
    CHECK(tree.get(text)->visible);

    // And an ordinary frame with no anchors and no scroll parent is still
    // hidden - the rule this exempts one case from must otherwise hold.
    const uint32_t stray = tree.create(WidgetKind::Frame, panel, "Stray");
    tree.get(stray)->width = 50.0f;
    tree.get(stray)->height = 50.0f;
    tree.layout(kScreenW, kScreenH);
    CHECK_FALSE(tree.get(stray)->visible);
}

// A font string is only re-measured when the text it holds differs from the
// text it was last measured with. So zeroing its height has to clear that mark,
// exactly as zeroing its width already does - otherwise setting the SAME words
// back skips the measure as a no-op and the zero stands, and a region with no
// height is dropped from the draw order entirely.
//
// That is the quest tracker going blank. WatchFrameLineTemplate_Reset ends with
// `self.text:SetHeight(0)`, WatchFrame_ClearDisplay calls it on every line, and
// collapsing the tracker runs ClearDisplay through OnSizeChanged. The rebuild
// wrote each objective back unchanged, so every line measured zero and the
// tracker drew its POI badges over empty rows.
TEST_CASE("Zeroing a font string's height lets it be measured again",
          "[widget][fontstring]") {
    WidgetTree tree;
    const uint32_t fs = tree.create(WidgetKind::FontString, 0, "Label");
    Widget* w = tree.get(fs);

    w->text = "Kobold Vermin slain: 3/8";
    w->measuredText = w->text;   // as though it had already been sized
    w->width = 160.0f;
    w->height = 14.4f;

    tree.setHeight(fs, 0.0f);

    // Cleared, so the next sizing pass measures it even though the text it is
    // about to be given is the text it already had.
    REQUIRE(w->measuredText.empty());
    REQUIRE(w->height == Catch::Approx(0.0f));

    SECTION("a real height leaves the mark alone") {
        Widget* w2 = tree.get(fs);
        w2->measuredText = w2->text;
        tree.setHeight(fs, 20.0f);
        REQUIRE(w2->measuredText == w2->text);
        REQUIRE(w2->rectH == Catch::Approx(20.0f));
    }

    SECTION("a frame is not a font string and keeps its mark") {
        const uint32_t f = tree.create(WidgetKind::Frame, 0, "F");
        Widget* fw = tree.get(f);
        fw->measuredText = "unchanged";
        tree.setHeight(f, 0.0f);
        REQUIRE(fw->measuredText == "unchanged");
    }
}

// A <ThumbTexture> declares a size and no anchors at all - in WoW the slider is
// what places it, at the point along the track its value names. The ordinary
// solve has no anchors to work from and falls through to "centre it on the
// parent", which left every scroll bar in the interface drawing its grip at the
// middle of the track whatever the bar was worth: a scroll bar you cannot drag,
// because the one part that should answer never moves.
//
// Value 0 belongs at the TOP of a vertical bar - it is the top of the content -
// and that has to agree with how a drag reads the cursor back into a value, or
// the grip walks the opposite way from the hand holding it.
TEST_CASE("A slider's thumb sits where its value says", "[widget][slider]") {
    WidgetTree tree;
    const uint32_t bar = tree.create(WidgetKind::Frame, 0, "Bar");
    Widget* b = tree.get(bar);
    b->isSlider = true;
    b->barVertical = true;
    b->width = 16.0f;
    b->height = 277.0f;
    Anchor a;
    a.point = "BOTTOMLEFT";
    a.relativePoint = "BOTTOMLEFT";
    a.x = 0.0f;
    a.y = 272.0f;
    tree.addPoint(bar, a);

    const uint32_t thumb = tree.create(WidgetKind::Texture, bar, "BarThumbTexture");
    Widget* t = tree.get(thumb);
    t->width = 18.0f;
    t->height = 24.0f;
    b->thumbRegion = thumb;

    // Track runs 272..549; the grip travels 277 - 24 = 253 of it.
    b->barMin = 0.0f; b->barMax = 200.0f;

    b->barValue = 0.0f;
    tree.layout(kScreenW, kScreenH);
    REQUIRE(t->bottom == Catch::Approx(525.0f));           // grip top == track top
    REQUIRE(t->bottom + t->rectH == Catch::Approx(549.0f));

    b->barValue = 100.0f;
    tree.layout(kScreenW, kScreenH);
    REQUIRE(t->bottom == Catch::Approx(398.5f));           // dead centre

    b->barValue = 200.0f;
    tree.layout(kScreenW, kScreenH);
    REQUIRE(t->bottom == Catch::Approx(272.0f));           // grip bottom == track bottom

    SECTION("it is centred across the bar, which is narrower than the grip") {
        REQUIRE(t->left == Catch::Approx(-1.0f));          // (16 - 18) / 2
    }

    SECTION("a horizontal slider runs the other axis, minimum at the left") {
        b->barVertical = false;
        b->width = 277.0f;
        b->height = 16.0f;
        t->width = 24.0f;
        t->height = 18.0f;
        b->barValue = 0.0f;
        tree.layout(kScreenW, kScreenH);
        REQUIRE(t->left == Catch::Approx(0.0f));
        b->barValue = 200.0f;
        tree.layout(kScreenW, kScreenH);
        REQUIRE(t->left == Catch::Approx(253.0f));
    }
}

// A scroll child is very often smaller than what is inside it, because nothing
// in the interface resizes it - the client does. The talent tree is the plainest
// case: PlayerTalentFrameScrollChildFrame declares 320x50 and holds eleven rows
// of talents 63 apart, and no line of FrameXML ever gives it a height. Taking
// the declared 50 meant a scroll range of zero and a tree that would not scroll.
TEST_CASE("A scroll child's reach is its contents, not its declared size",
          "[widget][scroll]") {
    WidgetTree tree;
    const uint32_t child = tree.create(WidgetKind::Frame, 0, "Child");
    Widget* c = tree.get(child);
    c->width = 320.0f;
    c->height = 50.0f;
    Anchor ca;
    ca.point = "TOPLEFT";
    ca.relativePoint = "TOPLEFT";
    tree.addPoint(child, ca);

    const uint32_t tall = tree.create(WidgetKind::Frame, child, "Tall");
    Widget* t = tree.get(tall);
    t->width = 300.0f;
    t->height = 600.0f;
    Anchor ta;
    ta.point = "TOPLEFT";
    ta.relativePoint = "TOPLEFT";
    ta.relativeTo = child;
    tree.addPoint(tall, ta);
    tree.layout(kScreenW, kScreenH);

    float w = 0.0f, h = 0.0f;
    tree.scrollContentExtent(child, w, h);
    REQUIRE(h == Catch::Approx(600.0f));

    SECTION("hidden content is not content") {
        // A pool of buttons parked out of the way would otherwise scroll the
        // view into empty space.
        tree.get(tall)->shown = false;
        tree.layout(kScreenW, kScreenH);
        float w2 = 0.0f, h2 = 0.0f;
        tree.scrollContentExtent(child, w2, h2);
        REQUIRE(h2 == Catch::Approx(50.0f));
    }

    SECTION("a child that does size itself keeps its own height") {
        // A HybridScrollFrame sets the child's height from its rows; this may
        // only ever report more room than declared, never less.
        tree.get(tall)->height = 20.0f;
        tree.layout(kScreenW, kScreenH);
        float w3 = 0.0f, h3 = 0.0f;
        tree.scrollContentExtent(child, w3, h3);
        REQUIRE(h3 == Catch::Approx(50.0f));
    }
}

// T426: a book page is a SimpleHTML in a scroll frame, and its paragraphs are
// font strings hanging from its top, as wide as the page (0x0096cc90); the
// scroll range is the union of the child's rect with what is in it
// (0x0096b4c0 -> 0x004913c0). The page's own rect stays as its XML has it.
TEST_CASE("A SimpleHTML's text reaches below its rect into the scroll range",
          "[widget][scroll]") {
    WidgetTree tree;
    const uint32_t page = tree.create(WidgetKind::Frame, 0, "Page");
    Widget* p = tree.get(page);
    p->width = 270.0f;
    p->height = 304.0f;
    p->isSimpleHtml = true;
    Anchor pa;
    pa.point = "TOPLEFT";
    pa.relativePoint = "TOPLEFT";
    tree.addPoint(page, pa);
    tree.layout(kScreenW, kScreenH);

    tree.get(page)->text = "a long page";
    tree.get(page)->htmlTextHeight = 330.0f;
    float w = 0.0f, h = 0.0f;
    tree.scrollContentExtent(page, w, h);
    CHECK(h == Catch::Approx(330.0f));
    CHECK(tree.get(page)->rectH == Catch::Approx(304.0f));

    // Text that fits takes nothing more, and no text is none.
    tree.get(page)->htmlTextHeight = 100.0f;
    tree.scrollContentExtent(page, w, h);
    CHECK(h == Catch::Approx(304.0f));
    tree.get(page)->htmlTextHeight = 330.0f;
    tree.get(page)->text.clear();
    tree.scrollContentExtent(page, w, h);
    CHECK(h == Catch::Approx(304.0f));
}

// An edit box paints its own text and caret, the way a status bar paints its
// fill and a message frame its lines. Dropped from the draw order as "a frame
// with nothing of its own to paint", the chat box still opened, took the focus
// and filled with what was typed - every character going into a widget that was
// never drawn. The bar looked empty rather than missing, because its art is
// child textures and those draw on their own.
TEST_CASE("An edit box is drawn for its own text, not skipped as a container",
          "[widget][draworder][editbox]") {
    WidgetTree tree;
    const uint32_t box = tree.create(WidgetKind::Frame, tree.root(), "Box");
    Widget* b = tree.get(box);
    b->isEditBox = true;
    b->width = 440.0f;
    b->height = 32.0f;
    Anchor a;
    a.point = "BOTTOMLEFT";
    a.relativePoint = "BOTTOMLEFT";
    tree.addPoint(box, a);
    tree.layout(kScreenW, kScreenH);

    auto drawn = [&](uint32_t id) {
        for (const Widget* w : tree.drawOrder()) if (w->id == id) return true;
        return false;
    };

    // No backdrop and no text: the caret still has to show which box is
    // listening, so it is drawn regardless.
    REQUIRE(drawn(box));

    SECTION("and with text in it") {
        tree.get(box)->editText = "hello world";
        tree.layout(kScreenW, kScreenH);
        REQUIRE(drawn(box));
    }

    SECTION("a plain container beside it is still skipped") {
        const uint32_t plain = tree.create(WidgetKind::Frame, tree.root(), "Plain");
        Widget* p = tree.get(plain);
        p->width = 100.0f;
        p->height = 20.0f;
        tree.addPoint(plain, a);
        tree.layout(kScreenW, kScreenH);
        REQUIRE_FALSE(drawn(plain));
    }
}

TEST_CASE("A frame raised takes what is in it along", "[widget][level]") {
    // A dropdown list is raised as it opens, with its item buttons, whose level
    // was set before: left behind, its backdrop painted over them and the hit
    // test answered the list rather than a button.
    WidgetTree tree;
    const uint32_t other = tree.create(WidgetKind::Frame, tree.uiParentId(), "Other");
    tree.setFrameLevel(other, 7);
    const uint32_t list = tree.create(WidgetKind::Frame, tree.uiParentId(), "List");
    const uint32_t item = tree.create(WidgetKind::Frame, list, "ListItem");
    tree.setFrameLevel(item, 4);
    Anchor p;
    p.point = "CENTER";
    p.relativePoint = "CENTER";
    for (const uint32_t f : {other, list}) {
        tree.setWidth(f, 50.0f);
        tree.setHeight(f, 50.0f);
        tree.addPoint(f, p);
        tree.get(f)->topLevel = true;
    }
    tree.layout(1920.0f, 1080.0f);
    tree.raise(list);
    tree.layout(1920.0f, 1080.0f);
    CHECK(tree.get(list)->effLevel > tree.get(other)->effLevel);
    CHECK(tree.get(item)->effLevel > tree.get(list)->effLevel);
}

TEST_CASE("Ordinary children still stack one above their parent", "[widget][level]") {
    WidgetTree tree;
    const uint32_t outer = tree.create(WidgetKind::Frame, tree.uiParentId(), "Outer");
    const uint32_t inner = tree.create(WidgetKind::Frame, outer, "Inner");
    tree.layout(1920.0f, 1080.0f);
    CHECK(tree.get(inner)->effLevel == tree.get(outer)->effLevel + 1);
}

// ── reset ───────────────────────────────────────────────────────────────────

// The interface belongs to the Lua state that built it. Loading a second one
// over the first is how a logout and another login without quitting produced a
// doubled interface: create() appends, so every frame existed twice and both
// copies drew.
TEST_CASE("Reset leaves nothing but the screen and UIParent", "[widget][reset]") {
    WidgetTree tree;
    const uint32_t before = tree.create(WidgetKind::Frame, tree.uiParentId(), "PlayerFrame");
    tree.get(before)->width = 100.0f;
    tree.get(before)->height = 40.0f;
    tree.layout(kScreenW, kScreenH);

    tree.reset();

    // The frame is gone by name as well as by id: findByName is what the client
    // and FrameXML both reach a frame through.
    CHECK(tree.findByName("PlayerFrame") == nullptr);
    CHECK(tree.get(before) == nullptr);

    // And the two the tree is built around are back, in that order, with
    // UIParent inside the screen.
    REQUIRE(tree.root() != 0);
    REQUIRE(tree.uiParentId() != 0);
    CHECK(tree.uiParentId() != tree.root());
    CHECK(tree.get(tree.uiParentId())->parent == tree.root());
    CHECK(tree.findByName("UIParent") == tree.get(tree.uiParentId()));
    // The screen has no name, so nothing in FrameXML can find it.
    CHECK(tree.get(tree.root())->name.empty());
    CHECK(tree.get(tree.root())->children.size() == 1);
}

TEST_CASE("A second load after a reset draws one interface, not two", "[widget][reset]") {
    WidgetTree tree;
    auto buildInterface = [&] {
        const uint32_t f = tree.create(WidgetKind::Frame, tree.uiParentId(), "PlayerFrame");
        Widget* w = tree.get(f);
        w->width = 100.0f;
        w->height = 40.0f;
        tree.addPoint(f, Anchor{});
        const uint32_t art = tree.create(WidgetKind::Texture, f, "PlayerFrameTexture");
        tree.get(art)->texturePath = "Interface\\TargetingFrame\\UI-PlayerFrame.blp";
        tree.setAllPoints(art, f);
        return f;
    };

    const uint32_t first = buildInterface();
    tree.reset();
    const uint32_t second = buildInterface();
    tree.layout(kScreenW, kScreenH);

    CHECK(tree.drawOrder().size() == 1);
    CHECK(tree.findByName("PlayerFrame")->id == second);
    // Reused, because the reset gave the ids back.
    CHECK(second == first);
}

// ── SimpleHTML ──────────────────────────────────────────────────────────────

// A SimpleHTML holds its text on the frame rather than in a font string child,
// which is how FrameXML fills ItemTextFrame's page. A plain frame with nothing
// to paint is culled from the draw order, so one holding a page of text has to
// be kept - otherwise the letter opens blank, which is what it did.
TEST_CASE("A SimpleHTML holding text is drawn", "[widget][simplehtml]") {
    WidgetTree tree;
    const uint32_t page = tree.create(WidgetKind::Frame, tree.uiParentId(), "PageText");
    Widget* w = tree.get(page);
    w->width = 270.0f;
    w->height = 304.0f;
    tree.addPoint(page, Anchor{});
    w->isSimpleHtml = true;

    SECTION("with a page of text it is in the draw order") {
        w->text = "Meet me at the tower when you are able.";
        tree.layout(kScreenW, kScreenH);
        bool found = false;
        for (const Widget* d : tree.drawOrder()) {
            if (d->id == page) { found = true; break; }
        }
        CHECK(found);
    }

    SECTION("empty it is culled like any other bare frame") {
        w->text.clear();
        tree.layout(kScreenW, kScreenH);
        bool found = false;
        for (const Widget* d : tree.drawOrder()) {
            if (d->id == page) { found = true; break; }
        }
        CHECK_FALSE(found);
    }
}

// A frame with a scale of its own lives in two coordinate spaces, and the two
// halves of moving it have to agree about which is which: a drawn rect is in
// screen units, while a declared size and an anchor offset are in the frame's
// own - layoutWidget multiplies the offset by the scale and nothing else.
//
// Dragging read the cursor delta straight into the offset, so a window at 1.25
// travelled a quarter again as far as the hand holding it; pinning wrote the
// drawn position into the offset, so it jumped by its own scale the moment it
// was picked up. Both are the bag window, which Interface > Bags scales.
TEST_CASE("A scaled frame moves with the cursor, not ahead of it",
          "[widget][layout][scale]") {
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, 0, "F");
    Widget* w = tree.get(f);
    w->width = 100.0f;
    w->height = 50.0f;
    w->scale = 1.25f;
    Anchor a;
    a.point = "BOTTOMLEFT";
    a.relativePoint = "BOTTOMLEFT";
    a.x = 100.0f;
    a.y = 100.0f;
    tree.addPoint(f, a);
    tree.layout(kScreenW, kScreenH);

    // The offset is in the frame's units, so the drawn corner is a scale out.
    REQUIRE(w->left == Catch::Approx(125.0f));
    REQUIRE(w->rectW == Catch::Approx(125.0f));

    // Forty pixels of cursor is forty pixels of frame.
    tree.nudge(f, 40.0f, 0.0f);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(w->left == Catch::Approx(165.0f));

    SECTION("and pinning it where it is does not move it") {
        const float left = w->left, bottom = w->bottom;
        const float rectW = w->rectW, rectH = w->rectH;
        tree.pinToCurrentPosition(f);
        tree.layout(kScreenW, kScreenH);
        REQUIRE(w->left == Catch::Approx(left));
        REQUIRE(w->bottom == Catch::Approx(bottom));
        REQUIRE(w->rectW == Catch::Approx(rectW));
        REQUIRE(w->rectH == Catch::Approx(rectH));
    }

    SECTION("and a resize follows the cursor too") {
        tree.resizeBy(f, "BOTTOMRIGHT", 25.0f, 0.0f);
        tree.layout(kScreenW, kScreenH);
        // Twenty-five pixels wider on screen, whatever the frame calls it.
        REQUIRE(w->rectW == Catch::Approx(150.0f));
    }
}

// The colour picker's art is generated, not loaded, so the rule that drops a
// texture with nothing to show must not drop it.
//
// <ColorWheelTexture> and <ColorValueTexture> carry no file because there is no
// file: a wheel of every hue and a bar of every brightness are a function of the
// colour being picked, and the renderer paints them. Dropped from the draw order
// they never reach it, and the picker opens as a frame, two buttons and two
// thumbs over nothing - which is every colour in the interface, a chat window's
// background among them.
TEST_CASE("The colour picker's generated art stays in the draw order",
          "[widget][draworder][colorpicker]") {
    WidgetTree tree;
    const uint32_t picker = tree.create(WidgetKind::Frame, 0, "ColorPickerFrame");
    tree.get(picker)->width = 200.0f;
    tree.get(picker)->height = 200.0f;
    tree.get(picker)->hasBackdrop = true;
    tree.addPoint(picker, Anchor{});

    const uint32_t wheel = tree.create(WidgetKind::Texture, picker, "ColorPickerWheel");
    tree.get(wheel)->width = 128.0f;
    tree.get(wheel)->height = 128.0f;
    tree.get(wheel)->colorRole = Widget::ColorRole::Wheel;
    tree.addPoint(wheel, Anchor{});

    // The same texture with no role and no file is still nothing to draw.
    const uint32_t blank = tree.create(WidgetKind::Texture, picker, "Blank");
    tree.get(blank)->width = 128.0f;
    tree.get(blank)->height = 128.0f;
    tree.addPoint(blank, Anchor{});

    tree.layout(kScreenW, kScreenH);

    bool wheelDrawn = false, blankDrawn = false;
    for (const Widget* w : tree.drawOrder()) {
        if (w->id == wheel) wheelDrawn = true;
        if (w->id == blank) blankDrawn = true;
    }
    CHECK(wheelDrawn);
    CHECK_FALSE(blankDrawn);
}

// A rect read before the first full pass has no screen to be solved against and
// answers zero - and the interface reads its own rects while it builds itself.
// FCF_UpdateButtonSide positions a chat window, asks how far its left edge is
// from the screen's, and puts the scroll buttons on the side with more room; a
// zero there put them on the right of every chat window, where the window's
// background then ran a button's width past the input box below it.
//
// The window's size is known before any of that, so the tree is told it.
TEST_CASE("A rect resolves before the first layout once the screen is known",
          "[widget][layout]") {
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, 0, "F");
    Widget* w = tree.get(f);
    w->width = 100.0f;
    w->height = 50.0f;
    Anchor a;
    a.point = "BOTTOMLEFT";
    a.relativePoint = "BOTTOMLEFT";
    a.x = 35.0f;
    a.y = 115.0f;
    tree.addPoint(f, a);

    // Nothing has laid out and no screen has been named: still nothing to say.
    tree.resolveWidget(f);
    CHECK(w->left == Catch::Approx(0.0f));

    tree.noteScreenSize(kScreenW, kScreenH);
    tree.resolveWidget(f);
    CHECK(w->left == Catch::Approx(35.0f));
    CHECK(w->bottom == Catch::Approx(115.0f));
}

// Laying out a tree whose widgets appear while it is being walked.
//
// layoutWidget used to copy each widget's children out before recursing,
// because resolving a child can create widgets and reallocate the container
// the vector lives in. That was one heap allocation per widget per frame, and
// the interface here holds 28018 of them. It re-fetches the parent by id now,
// which is the same protection for the price of a bounds check - but only if
// it really does survive the reallocation, and only if it still defers a child
// created mid-walk to the next frame the way the copy did.
TEST_CASE("layout survives widgets created while it walks") {
    WidgetTree tree;
    const uint32_t parent = tree.create(WidgetKind::Frame, tree.uiParentId(), "Parent");
    REQUIRE(parent != 0);

    // Enough children that the container reallocates while they are visited.
    std::vector<uint32_t> made;
    for (int i = 0; i < 64; ++i) {
        const uint32_t child = tree.create(WidgetKind::Frame, parent,
                                           "Child" + std::to_string(i));
        REQUIRE(child != 0);
        made.push_back(child);
    }

    tree.layout(1280.0f, 720.0f);

    // Every child that existed at the start was laid out, and the tree is
    // still walkable afterwards.
    for (uint32_t id : made) {
        const Widget* w = tree.get(id);
        REQUIRE(w != nullptr);
        CHECK(w->parent == parent);
    }

    // Growing the tree between layouts is picked up on the next pass.
    const uint32_t late = tree.create(WidgetKind::Frame, parent, "Late");
    REQUIRE(late != 0);
    tree.layout(1280.0f, 720.0f);
    const Widget* lateW = tree.get(late);
    REQUIRE(lateW != nullptr);
    CHECK(lateW->parent == parent);

    const Widget* parentW = tree.get(parent);
    REQUIRE(parentW != nullptr);
    CHECK(parentW->children.size() == made.size() + 1);
}

// A hidden frame's descendants are not placed, and that must not be visible
// from the outside.
//
// The layout pass walks every widget every frame. In a live interface 666 of
// 28018 are visible, so 97% of that walk placed frames nobody can see, which
// was 3.4ms of a 20ms frame. Skipping them is only safe if a hidden frame
// still answers for itself when a script asks: resolveWidget re-derives
// whatever the full pass did not claim, and the skip deliberately leaves
// resolvedGen unstamped so that it will.
TEST_CASE("a hidden subtree is not drawn and not run") {
    WidgetTree tree;
    const uint32_t panel = tree.create(WidgetKind::Frame, tree.uiParentId(), "Panel");
    const uint32_t child = tree.create(WidgetKind::Frame, panel, "PanelChild");
    const uint32_t grandchild = tree.create(WidgetKind::Frame, child, "PanelGrandchild");
    REQUIRE(grandchild != 0);
    tree.setAllPoints(panel, tree.uiParentId());
    tree.setAllPoints(child, panel);
    tree.setAllPoints(grandchild, child);

    tree.layout(1280.0f, 720.0f);
    REQUIRE(tree.get(grandchild)->visible);
    REQUIRE(tree.get(grandchild)->visibleChain);

    // Hiding the top of the chain takes everything under it with it.
    tree.get(panel)->shown = false;
    tree.markLayoutDirty();
    tree.layout(1280.0f, 720.0f);
    for (uint32_t id : {panel, child, grandchild}) {
        CHECK_FALSE(tree.get(id)->visible);
        CHECK_FALSE(tree.get(id)->visibleChain);
    }

    // ...and showing it again brings them all back, placed.
    tree.get(panel)->shown = true;
    tree.markLayoutDirty();
    tree.layout(1280.0f, 720.0f);
    for (uint32_t id : {panel, child, grandchild}) {
        CHECK(tree.get(id)->visible);
        CHECK(tree.get(id)->visibleChain);
        CHECK(tree.get(id)->rectW > 0.0f);
    }
}

TEST_CASE("a hidden frame still answers for its own rect") {
    WidgetTree tree;
    const uint32_t panel = tree.create(WidgetKind::Frame, tree.uiParentId(), "HiddenPanel");
    const uint32_t inner = tree.create(WidgetKind::Frame, panel, "HiddenInner");
    REQUIRE(inner != 0);
    tree.setAllPoints(panel, tree.uiParentId());
    // One anchor point, not setAllPoints: a frame pinned on all four corners
    // takes its size from the anchors and setWidth would not be what is being
    // read back.
    Anchor a;
    a.point = "BOTTOMLEFT";
    a.relativeTo = panel;
    a.relativePoint = "BOTTOMLEFT";
    tree.addPoint(inner, a);
    tree.setWidth(inner, 120.0f);
    tree.setHeight(inner, 40.0f);
    tree.layout(1280.0f, 720.0f);
    REQUIRE(tree.get(inner)->rectW == Catch::Approx(120.0f));

    // Hidden, then resized while hidden. The full pass no longer places it,
    // so the on-demand resolve is the only thing that can answer - which is
    // what leaving resolvedGen unstamped is for.
    tree.get(panel)->shown = false;
    tree.markLayoutDirty();
    tree.layout(1280.0f, 720.0f);

    tree.setWidth(inner, 200.0f);
    tree.setHeight(inner, 60.0f);
    tree.resolveWidget(inner);
    CHECK(tree.get(inner)->rectW == Catch::Approx(200.0f));
    CHECK(tree.get(inner)->rectH == Catch::Approx(60.0f));
}

// The per-frame passes - measuring labels and textures, reporting OnShow and
// OnHide, reporting OnSizeChanged, collecting the draw order - read sets of
// changed widgets instead of walking all 28,000. Each is only as correct as
// the marking behind it: a change that does not mark its widget is a change
// those passes never see. Pin the marks the tree itself is responsible for.
namespace {
std::vector<uint32_t> drain(WidgetTree& tree, uint32_t (WidgetTree::*take)(uint32_t)) {
    std::vector<uint32_t> ids;
    for (uint32_t id = (tree.*take)(1); id != 0; id = (tree.*take)(id + 1)) {
        ids.push_back(id);
    }
    return ids;
}
bool contains(const std::vector<uint32_t>& ids, uint32_t id) {
    return std::find(ids.begin(), ids.end(), id) != ids.end();
}
}  // namespace

TEST_CASE("An id set hands ids back in ascending order", "[widget][dirty]") {
    IdBits bits;
    bits.set(200);
    bits.set(3);
    bits.set(64);
    bits.set(63);
    std::vector<uint32_t> seen;
    for (uint32_t id = bits.takeFrom(1); id != 0; id = bits.takeFrom(id + 1)) {
        seen.push_back(id);
        // Set during the walk, the way a script changes another widget: one
        // further on is reached in this walk, one already passed waits.
        if (id == 63) { bits.set(150); bits.set(10); }
    }
    CHECK(seen == std::vector<uint32_t>{3, 63, 64, 150, 200});
    CHECK(bits.test(10));
    CHECK(bits.takeFrom(1) == 10);
    CHECK(bits.takeFrom(1) == 0);
}

TEST_CASE("Changing what a region is sized from marks it to be measured",
          "[widget][dirty]") {
    WidgetTree tree;
    const uint32_t label = tree.create(WidgetKind::FontString, tree.uiParentId(), "L");
    const uint32_t art = tree.create(WidgetKind::Texture, tree.uiParentId(), "T");
    // New widgets have never been measured.
    auto first = drain(tree, &WidgetTree::takeMeasureDirty);
    CHECK(contains(first, label));
    CHECK(contains(first, art));

    // A layout pass changes nothing a measurement reads.
    tree.layout(kScreenW, kScreenH);
    CHECK(drain(tree, &WidgetTree::takeMeasureDirty).empty());

    tree.setWidth(label, 0.0f);
    tree.addPoint(art, Anchor{});
    auto second = drain(tree, &WidgetTree::takeMeasureDirty);
    CHECK(second == std::vector<uint32_t>{label, art});

    tree.setHeight(label, 10.0f);
    CHECK(drain(tree, &WidgetTree::takeMeasureDirty) == std::vector<uint32_t>{label});
    tree.clearPoints(art);
    CHECK(drain(tree, &WidgetTree::takeMeasureDirty) == std::vector<uint32_t>{art});
    tree.setAllPoints(art, 0);
    CHECK(drain(tree, &WidgetTree::takeMeasureDirty) == std::vector<uint32_t>{art});

    tree.markAllMeasureDirty();
    CHECK(drain(tree, &WidgetTree::takeMeasureDirty).size() == tree.size() - 1);
}

TEST_CASE("A frame that appears or disappears is marked for the visibility pass",
          "[widget][dirty]") {
    WidgetTree tree;
    const uint32_t panel = tree.create(WidgetKind::Frame, tree.uiParentId(), "Panel");
    tree.addPoint(panel, Anchor{});
    tree.setWidth(panel, 100.0f);
    tree.setHeight(panel, 100.0f);
    const uint32_t child = tree.create(WidgetKind::Frame, panel, "Child");
    tree.addPoint(child, Anchor{});
    const uint32_t other = tree.create(WidgetKind::Frame, tree.uiParentId(), "Other");
    tree.addPoint(other, Anchor{});

    tree.layout(kScreenW, kScreenH);
    auto shown = drain(tree, &WidgetTree::takeVisibilityPending);
    CHECK(contains(shown, panel));
    CHECK(contains(shown, child));
    CHECK(contains(shown, other));

    // Nothing changed, nothing owed.
    tree.layout(kScreenW, kScreenH);
    CHECK(drain(tree, &WidgetTree::takeVisibilityPending).empty());

    // Hiding the panel takes its child with it; the frame beside it is
    // untouched and is not marked.
    tree.get(panel)->shown = false;
    tree.layout(kScreenW, kScreenH);
    auto hidden = drain(tree, &WidgetTree::takeVisibilityPending);
    CHECK(hidden == std::vector<uint32_t>{panel, child});
    CHECK_FALSE(tree.get(child)->visible);
}

TEST_CASE("A frame whose rect changes size is marked for OnSizeChanged",
          "[widget][dirty]") {
    WidgetTree tree;
    const uint32_t panel = tree.create(WidgetKind::Frame, tree.uiParentId(), "Panel");
    tree.addPoint(panel, Anchor{});
    tree.setWidth(panel, 100.0f);
    tree.setHeight(panel, 100.0f);
    // Stretched by its anchors, so its size changes without a setter of its own.
    const uint32_t fill = tree.create(WidgetKind::Frame, panel, "Fill");
    tree.setAllPoints(fill, 0);
    const uint32_t still = tree.create(WidgetKind::Frame, tree.uiParentId(), "Still");
    tree.addPoint(still, Anchor{});
    tree.setWidth(still, 10.0f);
    tree.setHeight(still, 10.0f);

    tree.layout(kScreenW, kScreenH);
    // New frames are owed their first report, whatever their size.
    auto first = drain(tree, &WidgetTree::takeResizePending);
    CHECK(contains(first, panel));
    CHECK(contains(first, fill));
    CHECK(contains(first, still));

    tree.layout(kScreenW, kScreenH);
    CHECK(drain(tree, &WidgetTree::takeResizePending).empty());

    tree.setWidth(panel, 150.0f);
    tree.layout(kScreenW, kScreenH);
    CHECK(drain(tree, &WidgetTree::takeResizePending) ==
          std::vector<uint32_t>{panel, fill});
    CHECK(tree.get(fill)->rectW == Catch::Approx(150.0f));

    // Moved but not resized: no size change to report.
    tree.nudge(panel, 5.0f, 5.0f);
    tree.layout(kScreenW, kScreenH);
    CHECK(drain(tree, &WidgetTree::takeResizePending).empty());
}

TEST_CASE("The draw order follows a frame hidden and shown again",
          "[widget][dirty]") {
    WidgetTree tree;
    const uint32_t a = tree.create(WidgetKind::Frame, tree.uiParentId(), "A");
    tree.addPoint(a, Anchor{});
    tree.setWidth(a, 50.0f);
    tree.setHeight(a, 50.0f);
    tree.get(a)->hasBackdrop = true;
    const uint32_t b = tree.create(WidgetKind::Frame, tree.uiParentId(), "B");
    tree.addPoint(b, Anchor{});
    tree.setWidth(b, 50.0f);
    tree.setHeight(b, 50.0f);
    tree.get(b)->hasBackdrop = true;

    const auto drawn = [&] {
        std::vector<uint32_t> ids;
        for (const Widget* w : tree.drawOrder()) ids.push_back(w->id);
        return ids;
    };
    tree.layout(kScreenW, kScreenH);
    CHECK(drawn() == std::vector<uint32_t>{a, b});

    tree.get(a)->shown = false;
    tree.layout(kScreenW, kScreenH);
    CHECK(drawn() == std::vector<uint32_t>{b});

    tree.get(a)->shown = true;
    tree.layout(kScreenW, kScreenH);
    CHECK(drawn() == std::vector<uint32_t>{a, b});
}

// findByName remembers its answers (WidgetTree::nameMemo_); a frame made after
// a lookup, under a name that missed or that an older frame holds, still wins.
TEST_CASE("findByName sees frames made after an earlier lookup", "[widget][name]") {
    WidgetTree tree;
    CHECK(tree.findByName("InspectFrame") == nullptr);
    CHECK(tree.findByName("InspectFrame") == nullptr);
    const uint32_t inspect = tree.create(WidgetKind::Frame, tree.uiParentId(), "InspectFrame");
    REQUIRE(tree.findByName("InspectFrame") != nullptr);
    CHECK(tree.findByName("InspectFrame")->id == inspect);

    const uint32_t older = tree.create(WidgetKind::Frame, tree.uiParentId(), "Dup");
    CHECK(tree.findByName("Dup")->id == older);
    tree.create(WidgetKind::Frame, tree.uiParentId(), "Other");
    const uint32_t newer = tree.create(WidgetKind::Frame, tree.uiParentId(), "Dup");
    CHECK(tree.findByName("Dup")->id == newer);
    CHECK(tree.findByName("Other") != nullptr);
}

// The settings windows are not dragged: the game menu and the options frames
// say movable in their XML, and a window of settings dragged off the screen
// (or out of a headset pointer's reach) cannot be used. Everything else that
// moves still does.
TEST_CASE("Settings windows are fixed in place", "[widget]") {
    for (const char* name : {"GameMenuFrame", "InterfaceOptionsFrame", "VideoOptionsFrame",
                             "AudioOptionsFrame", "KeyBindingFrame", "ChatConfigFrame"}) {
        INFO(name);
        CHECK(isFixedSettingsWindow(name));
    }
    for (const char* name : {"ContainerFrame1", "CharacterFrame", "WorldMapFrame", "", "InterfaceOptionsFrameOkay"}) {
        INFO(name);
        CHECK_FALSE(isFixedSettingsWindow(name));
    }
}

TEST_CASE("With no scale chosen, a phone starts at the largest the frames fit at",
          "[widget][scale]") {
    // A whole 2400x1080 screen: the height decides, 768 / 600.
    REQUIRE(WidgetTree::fitUserScale(2400.0f, 1080.0f, 0, 0, 0, 0) ==
            Catch::Approx(WidgetTree::kFitUserScale));
    // A safe area taking 80 pixels off the bottom takes that share off the scale,
    // so UIParent still holds 600 units.
    const float s = WidgetTree::fitUserScale(2400.0f, 1080.0f, 140, 140, 0, 80);
    REQUIRE(s == Catch::Approx(WidgetTree::kFitUserScale * 1000.0f / 1080.0f));
    REQUIRE((1080.0f - 80.0f) / (1080.0f / WidgetTree::kInterfaceHeight * s) ==
            Catch::Approx(WidgetTree::kMinLayoutHeight));
    // A 4:3 tablet less wide insets: the width decides, 800 units across.
    const float t = WidgetTree::fitUserScale(1024.0f, 768.0f, 60, 60, 0, 0);
    REQUIRE((1024.0f - 120.0f) / (768.0f / WidgetTree::kInterfaceHeight * t) ==
            Catch::Approx(WidgetTree::kMinLayoutWidth));

    WidgetTree tree;
    tree.setFitScaleByDefault(true);
    tree.setSafeArea(140, 140, 0, 80);
    tree.layout(2400.0f, 1080.0f);
    REQUIRE(tree.userScale() == Catch::Approx(s));
    const Widget* ui = tree.get(tree.uiParentId());
    REQUIRE(ui != nullptr);
    REQUIRE(ui->rectH == Catch::Approx(WidgetTree::kMinLayoutHeight));
    // The safe area changing is followed at the next layout.
    tree.setSafeArea(0, 0, 0, 0);
    tree.layout(2400.0f, 1080.0f);
    REQUIRE(tree.userScale() == Catch::Approx(WidgetTree::kFitUserScale));

    // A scale the player chose wins, and stays through a layout.
    tree.setUserScale(1.0f);
    tree.layout(2400.0f, 1080.0f);
    REQUIRE(tree.userScale() == Catch::Approx(1.0f));
    // "Use UI Scale" off again: back to the largest that fits.
    tree.useDefaultUserScale();
    tree.layout(2400.0f, 1080.0f);
    REQUIRE(tree.userScale() == Catch::Approx(WidgetTree::kFitUserScale));
}

TEST_CASE("The interface scale a player chooses reaches 2.0 and no further (user 2026-12-03)",
          "[widget][scale]") {
    REQUIRE(WidgetTree::kMaxUserScale == Catch::Approx(2.0f));
    WidgetTree tree;
    tree.layout(1920.0f, 1080.0f);
    tree.setUserScale(2.0f);
    tree.layout(1920.0f, 1080.0f);
    REQUIRE(tree.userScale() == Catch::Approx(2.0f));
    // Past the frames' fit, which was the old ceiling.
    tree.setUserScale(1.5f);
    REQUIRE(tree.userScale() == Catch::Approx(1.5f));
    tree.setUserScale(2.5f);
    REQUIRE(tree.userScale() == Catch::Approx(2.0f));
    tree.layout(1920.0f, 1080.0f);
    REQUIRE(tree.userScale() == Catch::Approx(2.0f));
    // A screen narrower than 4:3 still holds it to three quarters of its aspect.
    tree.setUserScale(2.0f);
    tree.layout(1280.0f, 1024.0f);
    REQUIRE(tree.userScale() == Catch::Approx(0.9375f));
}

TEST_CASE("On a desktop the default scale is the client's for the screen", "[widget][scale]") {
    // 0x0051fb80: 1 up to 768 high, else 768 / height, never below 0.9.
    WidgetTree tree;
    tree.setFitScaleByDefault(false);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.userScale() == Catch::Approx(1.0f));
    tree.setUserScale(1.2f);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.userScale() == Catch::Approx(1.2f));
    tree.useDefaultUserScale();
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.userScale() == Catch::Approx(1.0f));
    tree.layout(1920.0f, 1080.0f);
    REQUIRE(tree.userScale() == Catch::Approx(0.9f));

    REQUIRE(WidgetTree::defaultUserScale(1366.0f, 800.0f) == Catch::Approx(768.0f / 800.0f));
    REQUIRE(WidgetTree::defaultUserScale(1280.0f, 1024.0f) == Catch::Approx(0.9f));
    REQUIRE(WidgetTree::defaultUserScale(2560.0f, 1440.0f) == Catch::Approx(0.9f));
    REQUIRE(WidgetTree::defaultUserScale(800.0f, 600.0f) == Catch::Approx(1.0f));
}

TEST_CASE("A chosen UI scale is capped on a screen narrower than 4:3", "[widget][scale]") {
    // 0x00518b60 / 0x005237e0 / 0x005240e0: aspect * 3 < 4 holds the chosen
    // scale to three quarters of the aspect.
    REQUIRE(WidgetTree::narrowAspectCap(1.0f, 1280.0f, 1024.0f) == Catch::Approx(0.9375f));
    REQUIRE(WidgetTree::narrowAspectCap(0.8f, 1280.0f, 1024.0f) == Catch::Approx(0.8f));
    REQUIRE(WidgetTree::narrowAspectCap(1.0f, 1024.0f, 768.0f) == Catch::Approx(1.0f));  // 4:3 is not narrower
    REQUIRE(WidgetTree::narrowAspectCap(1.0f, 0.0f, 0.0f) == Catch::Approx(1.0f));
    WidgetTree tree;
    tree.setFitScaleByDefault(false);
    tree.layout(1280.0f, 1024.0f);
    tree.setUserScale(1.0f);
    REQUIRE(tree.userScale() == Catch::Approx(0.9375f));
    // The choice is kept and capped again for each screen.
    tree.layout(1920.0f, 1080.0f);
    REQUIRE(tree.userScale() == Catch::Approx(1.0f));
    tree.layout(1280.0f, 1024.0f);
    REQUIRE(tree.userScale() == Catch::Approx(0.9375f));
}

TEST_CASE("Setting the scale or resizing asks for the floating chat windows", "[widget][scale]") {
    // 0x00513240 and 0x0051fb80 raise UPDATE_FLOATING_CHAT_WINDOWS.
    WidgetTree tree;
    tree.setFitScaleByDefault(false);
    tree.layout(kScreenW, kScreenH);
    REQUIRE_FALSE(tree.takeFloatingChatUpdateDue());
    tree.layout(kScreenW, kScreenH);
    REQUIRE_FALSE(tree.takeFloatingChatUpdateDue());
    tree.layout(1920.0f, 1080.0f);
    REQUIRE(tree.takeFloatingChatUpdateDue());
    REQUIRE_FALSE(tree.takeFloatingChatUpdateDue());
    tree.setUserScale(1.0f);
    REQUIRE(tree.takeFloatingChatUpdateDue());
    tree.useDefaultUserScale();
    REQUIRE(tree.takeFloatingChatUpdateDue());
}

TEST_CASE("A new screen size says DISPLAY_SIZE_CHANGED only without a chosen UI scale", "[widget][scale]") {
    // 0x005240e0: with useUiScale on and the (capped) scale at least 0.64 the
    // scale is set again and no event follows.
    WidgetTree tree;
    tree.setFitScaleByDefault(false);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.screenChangeSaysDisplaySize(1920.0f, 1080.0f));
    tree.setUserScale(0.8f);
    REQUIRE_FALSE(tree.screenChangeSaysDisplaySize(1920.0f, 1080.0f));
    REQUIRE_FALSE(tree.screenChangeSaysDisplaySize(1280.0f, 1024.0f));
    // Capped below 0.64 on a very narrow screen: the event path.
    REQUIRE(tree.screenChangeSaysDisplaySize(600.0f, 800.0f));
    tree.useDefaultUserScale();
    REQUIRE(tree.screenChangeSaysDisplaySize(1920.0f, 1080.0f));
}

// MIRROR_TIMER_STOP hides MirrorTimer1 and lets its timer go in one breath;
// its OnUpdate ran once more that frame, on the visibility the last layout
// left, and raised.
TEST_CASE("A frame hidden since the last layout runs no OnUpdate", "[widget][onupdate]") {
    WidgetTree tree;
    const uint32_t panel = tree.create(WidgetKind::Frame, 0, "Panel");
    const uint32_t driver = tree.create(WidgetKind::Frame, panel, "Driver");
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.runsOnUpdate(driver));

    SECTION("itself") {
        tree.get(driver)->shown = false;
        CHECK(tree.get(driver)->visibleChain);  // the layout knows nothing of it yet
        CHECK_FALSE(tree.runsOnUpdate(driver));
    }
    SECTION("with the frame it is in") {
        tree.get(panel)->shown = false;
        CHECK_FALSE(tree.runsOnUpdate(driver));
        CHECK_FALSE(tree.shownNow(driver));
    }
    SECTION("shown again, it runs") {
        tree.get(panel)->shown = false;
        tree.get(panel)->shown = true;
        CHECK(tree.runsOnUpdate(driver));
    }
}

// enableKeyboard alone took every key: with a death dialog up, whose template
// has it and no script, ENTER opened no chat and no binding ran.
TEST_CASE("A key goes to the topmost frame that has a script for it", "[widget][keyboard]") {
    WidgetTree tree;
    const uint32_t under = tree.create(WidgetKind::Frame, 0, "Under");
    const uint32_t popup = tree.create(WidgetKind::Frame, 0, "Popup");
    for (const uint32_t id : {under, popup}) {
        tree.get(id)->keyboardEnabled = true;
        tree.setWidth(id, 100.0f);
        tree.setHeight(id, 100.0f);
        tree.addPoint(id, Anchor{});
    }
    tree.layout(kScreenW, kScreenH);
    tree.get(popup)->effLevel = tree.get(under)->effLevel + 5;
    const auto anyOf = [](std::vector<uint32_t> ids) {
        return [ids](uint32_t id) { return std::find(ids.begin(), ids.end(), id) != ids.end(); };
    };
    CHECK(topKeyboardFrame(tree, anyOf({})) == 0);
    CHECK(topKeyboardFrame(tree, anyOf({under})) == under);
    CHECK(topKeyboardFrame(tree, anyOf({under, popup})) == popup);
    // Hidden since the last layout, it is out of it.
    tree.get(popup)->shown = false;
    CHECK(topKeyboardFrame(tree, anyOf({under, popup})) == under);
    tree.get(under)->keyboardEnabled = false;
    CHECK(topKeyboardFrame(tree, anyOf({under, popup})) == 0);
}

TEST_CASE("a string without a width reaches as far as its text", "[widgets][fontstring]") {
    using wowee::ui::fontStringReach;
    Anchor a;
    a.point = "LEFT";
    CHECK(fontStringReach({a}, 120.0f).right == 120.0f);
    CHECK(fontStringReach({a}, 120.0f).left == 0.0f);
    a.point = "BOTTOMRIGHT";
    CHECK(fontStringReach({a}, 120.0f).left == 120.0f);
    CHECK(fontStringReach({a}, 120.0f).right == 0.0f);
    a.point = "TOP";
    CHECK(fontStringReach({a}, 120.0f).left == 60.0f);
    CHECK(fontStringReach({}, 120.0f).right == 60.0f);
}

TEST_CASE("A running cooldown is drawn over its button's own art", "[widget][draworder][cooldown]") {
    WidgetTree tree;
    const uint32_t button = tree.create(WidgetKind::Frame, 0, "B");
    tree.get(button)->width = tree.get(button)->height = 36.0f;
    tree.addPoint(button, Anchor{});
    const uint32_t cooldown = tree.create(WidgetKind::Frame, button, "BCooldown");
    tree.setAllPoints(cooldown, button);
    tree.markCooldownFrame(cooldown);
    // Made after it, as a NormalTexture is, and in the layer over the icon's.
    const uint32_t icon = tree.create(WidgetKind::Texture, button, "BIcon");
    tree.setAllPoints(icon, button);
    tree.get(icon)->solidColor = true;
    const uint32_t border = tree.create(WidgetKind::Texture, button, "BBorder");
    tree.setAllPoints(border, button);
    tree.get(border)->solidColor = true;
    tree.get(border)->layer = DrawLayer::Overlay;

    // Until SetCooldown there is nothing to draw.
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.drawOrder().size() == 2);

    cooldown_sweep::set(tree.get(cooldown)->cooldown, 1.0, 1.5);
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.drawOrder().size() == 3);
    REQUIRE(tree.drawOrder().back()->id == cooldown);
    REQUIRE(tree.cooldownFrames() == std::vector<uint32_t>{cooldown});
}

TEST_CASE("A slider's grip given as a file is drawn", "[widget][draworder]") {
    WidgetTree tree;
    const uint32_t slider = tree.create(WidgetKind::Frame, 0, "S");
    tree.get(slider)->width = 16.0f;
    tree.get(slider)->height = 100.0f;
    tree.addPoint(slider, Anchor{});
    tree.get(slider)->isSlider = true;
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.drawOrder().empty());
    tree.get(slider)->thumbTexture = "Interface/Buttons/UI-ScrollBar-Knob";
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.drawOrder().size() == 1);
    // With a grip of its own, that one is what is drawn.
    tree.get(slider)->thumbRegion = tree.create(WidgetKind::Texture, slider, "SThumb");
    tree.layout(kScreenW, kScreenH);
    REQUIRE(tree.drawOrder().empty());
}

TEST_CASE("A cooldown runs, shines for a second and hides", "[cooldown]") {
    using namespace cooldown_sweep;
    State s;
    set(s, 10.0, 1.5);
    REQUIRE_FALSE(update(s, false, 10000));
    REQUIRE(progress(s, false, 10750) == Catch::Approx(0.5f));
    REQUIRE_FALSE(update(s, false, 11499));
    REQUIRE_FALSE(s.flashing);
    REQUIRE(progress(s, false, 11500) < 0.0f);
    REQUIRE_FALSE(update(s, false, 11500));
    REQUIRE(s.flashing);
    REQUIRE_FALSE(update(s, false, 12499));
    REQUIRE(update(s, false, 12500));
    REQUIRE_FALSE(s.flashing);

    // A reversed one stays full and stays shown.
    set(s, 10.0, 1.5);
    REQUIRE_FALSE(update(s, true, 99999));
    REQUIRE_FALSE(s.flashing);
    REQUIRE(progress(s, true, 99999) == Catch::Approx(1499.0f / 1500.0f));

    // Set again while it shines, it is a cooldown again.
    set(s, 10.0, 1.0);
    update(s, false, 11000);
    REQUIRE(s.flashing);
    set(s, 11.2, 5.0);
    REQUIRE_FALSE(s.flashing);
    REQUIRE(s.durationMs == 5000);
}

TEST_CASE("The shade uncovers clockwise from the top", "[cooldown]") {
    using namespace cooldown_sweep;
    std::array<Point, 10> p;
    // Whole: from the top middle all the way round.
    REQUIRE(rim(0.0f, false, p) == 9);
    REQUIRE(p[0].u == Catch::Approx(0.5f));
    REQUIRE(p[1].u == Catch::Approx(1.0f));
    // A quarter gone: the edge is at the right middle, what is left is below
    // and to the left of it.
    const int n = rim(0.25f, false, p);
    REQUIRE(n == 7);
    REQUIRE(p[0].u == Catch::Approx(1.0f));
    REQUIRE(p[0].v == Catch::Approx(0.5f));
    REQUIRE(p[n - 1].u == Catch::Approx(0.5f));
    REQUIRE(p[n - 1].v == Catch::Approx(0.0f));
    // Reversed it is the quarter that has passed.
    const int r = rim(0.25f, true, p);
    REQUIRE(p[0].v == Catch::Approx(0.0f));
    REQUIRE(p[1].u == Catch::Approx(1.0f));
    REQUIRE(p[r - 1].u == Catch::Approx(1.0f));
    REQUIRE(p[r - 1].v == Catch::Approx(0.5f));
    // Along a side it goes evenly: a sixteenth is half of the top's right half.
    rim(1.0f / 16.0f, false, p);
    REQUIRE(p[0].u == Catch::Approx(0.75f));
    REQUIRE(p[0].v == Catch::Approx(0.0f));
    // The edge's line points where the edge is: at a quarter the right side
    // looks up the picture's top.
    const auto uv = turned(edgeAngle(0.25f), 1.0f);
    REQUIRE(uv[1].u == Catch::Approx(0.0f).margin(1e-5));
    REQUIRE(uv[1].v == Catch::Approx(0.0f).margin(1e-5));
    REQUIRE(uv[3].u == Catch::Approx(1.0f));
    REQUIRE(uv[3].v == Catch::Approx(0.0f).margin(1e-5));
    // The star's second.
    REQUIRE(flash(0).alpha == Catch::Approx(0.0f));
    REQUIRE(flash(333).alpha == Catch::Approx(1.0f).margin(0.01));
    REQUIRE(flash(1000).alpha == Catch::Approx(0.0f).margin(0.01));
    REQUIRE(flash(1000).angle == Catch::Approx(-0.7853982f));
}

namespace {

// Show() and Hide() as the interface calls them, with what is told noted.
struct Told {
    WidgetTree& tree;
    std::vector<std::string> log;
    std::function<void(uint32_t, bool)> handler;

    void tell(uint32_t id, bool up) {
        log.push_back((up ? "+" : "-") + tree.get(id)->name);
        if (handler) handler(id, up);
    }
    void show(uint32_t id) {
        if (tree.get(id)->shown) return;
        tree.get(id)->shown = true;
        tree.showNow(id, [this](uint32_t f) { tell(f, true); });
    }
    void hide(uint32_t id) {
        if (!tree.get(id)->shown) return;
        tree.get(id)->shown = false;
        tree.hideNow(id, [this](uint32_t f) { tell(f, false); });
    }
    std::string take() {
        std::string out;
        for (const auto& l : log) out += (out.empty() ? "" : " ") + l;
        log.clear();
        return out;
    }
};

}  // namespace

// 0x004918f0 and 0x00491830: everything that comes up or goes with a frame,
// inside Show() and Hide(), those in a frame before it.
TEST_CASE("A frame shown or hidden is told at once, after the frames in it", "[widget][visibility]") {
    WidgetTree tree;
    Told told{tree, {}, {}};
    const uint32_t panel = tree.create(WidgetKind::Frame, tree.uiParentId(), "Panel");
    const uint32_t first = tree.create(WidgetKind::Frame, panel, "First");
    const uint32_t inner = tree.create(WidgetKind::Frame, first, "Inner");
    const uint32_t second = tree.create(WidgetKind::Frame, panel, "Second");
    const uint32_t art = tree.create(WidgetKind::Texture, panel, "Art");
    tree.get(panel)->shown = false;
    tree.get(second)->shown = false;

    // In a hidden one, nothing: what is in it is told once it comes up.
    told.show(second);
    CHECK(told.take().empty());
    told.show(panel);
    CHECK(told.take() == "+Inner +First +Second +Panel");
    told.show(panel);
    CHECK(told.take().empty());

    // Regions have no handlers.
    told.hide(art);
    told.show(art);
    CHECK(told.take().empty());

    told.hide(first);
    CHECK(told.take() == "-Inner -First");
    told.hide(panel);
    CHECK(told.take() == "-Second -Panel");
    told.show(first);
    CHECK(told.take().empty());

    // "Rebuild yourself": both, in the order they happened.
    told.show(panel);
    told.take();
    told.hide(panel);
    told.show(panel);
    CHECK(told.take() == "-Inner -First -Second -Panel +Inner +First +Second +Panel");

    // The screen's pass has none of it left to tell.
    tree.layout(kScreenW, kScreenH);
    for (const uint32_t id : {panel, first, inner, second}) CHECK(tree.get(id)->toldShown);
}

TEST_CASE("A handler that hides what it is in stops the rest coming up", "[widget][visibility]") {
    WidgetTree tree;
    Told told{tree, {}, {}};
    const uint32_t panel = tree.create(WidgetKind::Frame, tree.uiParentId(), "Panel");
    const uint32_t first = tree.create(WidgetKind::Frame, panel, "First");
    const uint32_t second = tree.create(WidgetKind::Frame, panel, "Second");
    tree.get(panel)->shown = false;
    told.handler = [&](uint32_t id, bool up) {
        if (id == first && up) told.hide(panel);
    };
    told.show(panel);
    // The panel's own is run still, as the client runs it.
    CHECK(told.take() == "+First -First -Panel +Panel");
    CHECK_FALSE(tree.get(panel)->shown);
    CHECK_FALSE(tree.get(panel)->toldShown);
    CHECK_FALSE(tree.get(second)->toldShown);
}

// Hidden by what the pointer leaves and filled and shown by what it enters, in
// one frame: GameTooltip_OnHide, run after that, took the flight map's price.
TEST_CASE("A tooltip's OnHide is run in Hide and not owed again", "[widget][visibility]") {
    WidgetTree tree;
    Told told{tree, {}, {}};
    const uint32_t tip = tree.create(WidgetKind::Frame, tree.uiParentId(), "Tip");
    tree.get(tip)->objectType = "GameTooltip";
    tree.get(tip)->shown = false;
    told.show(tip);
    CHECK(told.take() == "+Tip");
    told.hide(tip);
    CHECK(told.take() == "-Tip");
    told.show(tip);
    CHECK(told.take() == "+Tip");
    CHECK(tree.get(tip)->toldShown);
    // Hidden for good, it is said once, in Hide - and not where it was not up.
    told.hide(tip);
    CHECK(told.take() == "-Tip");
    CHECK_FALSE(tree.get(tip)->toldShown);
    tree.get(tip)->shown = true;
    told.hide(tip);
    CHECK(told.take().empty());
}

TEST_CASE("A frame goes with one that was never told it is up", "[widget][visibility]") {
    WidgetTree tree;
    Told told{tree, {}, {}};
    const uint32_t driver = tree.create(WidgetKind::Frame, tree.uiParentId(), "Driver");
    const uint32_t panel = tree.create(WidgetKind::Frame, driver, "Panel");
    tree.get(panel)->toldShown = true;
    told.hide(driver);
    CHECK(told.take() == "-Panel");
}

TEST_CASE("a region's points are counted by their names", "[widgets]") {
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, tree.rootId(), "F");
    const uint32_t g = tree.create(WidgetKind::Frame, tree.rootId(), "G");
    CHECK(tree.pointAt(f, 0) == nullptr);
    tree.addPoint(f, {"BOTTOMRIGHT", g, "TOPLEFT", 1.0f, 2.0f});
    tree.addPoint(f, {"LEFT", 0, "LEFT", 3.0f, 4.0f});
    tree.addPoint(f, {"TOPLEFT", g, "TOPLEFT", 5.0f, 6.0f});
    REQUIRE(tree.pointAt(f, 0) != nullptr);
    CHECK(tree.pointAt(f, 0)->point == "TOPLEFT");
    CHECK(tree.pointAt(f, -3)->point == "TOPLEFT");
    CHECK(tree.pointAt(f, 1)->point == "LEFT");
    CHECK(tree.pointAt(f, 2)->point == "BOTTOMRIGHT");
    CHECK(tree.pointAt(f, 2)->relativeTo == g);
    CHECK(tree.pointAt(f, 3) == nullptr);
    CHECK(tree.pointAt(9999, 0) == nullptr);
}

TEST_CASE("a new parent leaves the points where they are", "[widgets]") {
    WidgetTree tree;
    const uint32_t a = tree.create(WidgetKind::Frame, tree.rootId(), "A");
    const uint32_t b = tree.create(WidgetKind::Frame, tree.rootId(), "B");
    const uint32_t f = tree.create(WidgetKind::Frame, a, "F");
    tree.addPoint(f, {"CENTER", 0, "CENTER", 0.0f, 0.0f});
    tree.addPoint(f, {"LEFT", b, "LEFT", 0.0f, 0.0f});
    tree.pinPoints(f);
    tree.setParent(f, b);
    CHECK(tree.get(f)->parent == b);
    CHECK(tree.pointAt(f, 1)->relativeTo == a);   // CENTER, set by the parent it had
    CHECK(tree.pointAt(f, 0)->relativeTo == b);
}

// 0x00483fa0, 0x00488d00
TEST_CASE("a label's lines are broken at a width it was given, not between its sides", "[widgets]") {
    WidgetTree tree;
    const uint32_t frame = tree.create(WidgetKind::Frame, tree.rootId(), "Frame");
    const uint32_t label = tree.create(WidgetKind::FontString, frame, "Label");
    tree.get(label)->text = "some words";
    tree.addPoint(label, {"TOPLEFT", 0, "TOPLEFT", 10.0f, 0.0f});
    tree.addPoint(label, {"RIGHT", 0, "RIGHT", -30.0f, 0.0f});
    CHECK(givenWidth(*tree.get(label)) == 0.0f);
    tree.setWidth(label, 70.0f);
    CHECK(givenWidth(*tree.get(label)) == 70.0f);
    // As wide as its text: no width was given.
    tree.get(label)->autoSized = true;
    CHECK(givenWidth(*tree.get(label)) == 0.0f);
    // A height that was set is its own, until it is set to nothing.
    CHECK_FALSE(tree.get(label)->heightGiven);
    tree.get(label)->wrapsBetweenAnchors = true;
    tree.setHeight(label, 32.0f);
    CHECK(tree.get(label)->heightGiven);
    CHECK_FALSE(tree.get(label)->wrapsBetweenAnchors);
    tree.setHeight(label, 0.0f);
    CHECK_FALSE(tree.get(label)->heightGiven);
}

TEST_CASE("a button's states are the mouse's and SetButtonState's", "[widgets]") {
    using S = Widget::ButtonState;
    Widget b;
    CHECK(b.buttonState() == S::Normal);
    b.mouseButtonState(true);
    CHECK(b.buttonState() == S::Pushed);
    b.mouseButtonState(false);
    CHECK(b.buttonState() == S::Normal);
    // What was asked for gives way to the mouse, unless it is locked.
    b.setButtonState(S::Pushed, false);
    b.mouseButtonState(false);
    CHECK(b.buttonState() == S::Normal);
    b.setButtonState(S::Pushed, true);
    b.mouseButtonState(false);
    CHECK(b.buttonState() == S::Pushed);
    b.setButtonState(S::Normal, true);
    b.mouseButtonState(true);
    CHECK(b.buttonState() == S::Normal);
    b.setButtonState(S::Normal, false);
    b.mouseButtonState(true);
    CHECK(b.buttonState() == S::Pushed);
    // Disabled: not by the mouse, and the state given enables it.
    CHECK(b.setEnabled(false));
    CHECK_FALSE(b.setEnabled(false));
    CHECK(b.buttonState() == S::Disabled);
    b.mouseButtonState(true);
    CHECK(b.setEnabled(true));
    CHECK(b.buttonState() == S::Normal);
    b.setButtonState(S::Disabled, false);
    CHECK_FALSE(b.enabled);
    b.setButtonState(S::Normal, false);
    CHECK(b.enabled);
    // A lock ends with the next state, and with Enable and Disable.
    b.setButtonState(S::Pushed, true);
    CHECK(b.setEnabled(false));
    CHECK(b.setEnabled(true));
    b.mouseButtonState(true);
    CHECK(b.buttonState() == S::Pushed);
}

TEST_CASE("a button's click does not nest, nor come of a disabled one", "[widgets]") {
    Widget b;
    CHECK(b.beginClick());
    CHECK_FALSE(b.beginClick());
    b.inClick = false;
    CHECK(b.beginClick());
    b.inClick = false;
    b.setEnabled(false);
    CHECK_FALSE(b.beginClick());
}

TEST_CASE("a double click is a release soon after a click, with a handler for one", "[widgets]") {
    Widget b;
    CHECK_FALSE(b.releaseIsDouble(true, 10.0));
    CHECK(b.releaseIsDouble(true, 10.25));
    // Not the third of three.
    CHECK_FALSE(b.releaseIsDouble(true, 10.28));
    CHECK(b.releaseIsDouble(true, 10.5));
    CHECK_FALSE(b.releaseIsDouble(true, 11.0));
    CHECK_FALSE(b.releaseIsDouble(true, 11.4));   // too late
    CHECK_FALSE(b.releaseIsDouble(false, 11.5));  // without a handler two clicks
    CHECK(b.releaseIsDouble(true, 11.9, 0.5));
}

TEST_CASE("a frame without points has no rect, nor has what is placed by it", "[widgets]") {
    WidgetTree tree;
    const uint32_t f = tree.create(WidgetKind::Frame, tree.rootId(), "F");
    const uint32_t art = tree.create(WidgetKind::Texture, f, "Art");
    const uint32_t child = tree.create(WidgetKind::Frame, f, "Child");
    tree.addPoint(child, {"CENTER", 0, "CENTER", 0.0f, 0.0f});
    const uint32_t other = tree.create(WidgetKind::Frame, tree.rootId(), "Other");
    tree.addPoint(other, {"CENTER", child, "CENTER", 0.0f, 0.0f});
    CHECK(tree.placed(tree.rootId()));
    CHECK(tree.placed(tree.uiParentId()));
    CHECK_FALSE(tree.placed(f));
    CHECK_FALSE(tree.placed(art));
    CHECK_FALSE(tree.placed(child));
    CHECK_FALSE(tree.placed(other));
    tree.addPoint(f, {"CENTER", 0, "CENTER", 0.0f, 0.0f});
    CHECK(tree.placed(f));
    CHECK(tree.placed(art));
    CHECK(tree.placed(other));
    // What the client places itself.
    const uint32_t inner = tree.create(WidgetKind::Frame, f, "Inner");
    CHECK_FALSE(tree.placed(inner));
    tree.get(f)->scrollChild = inner;
    CHECK(tree.placed(inner));
    const uint32_t tip = tree.create(WidgetKind::Frame, tree.rootId(), "Tip");
    tree.get(tip)->isTooltip = true;
    tree.get(tip)->tooltipAnchorType = 8;   // ANCHOR_CURSOR
    CHECK(tree.placed(tip));
    tree.get(tip)->tooltipAnchorType = 9;
    CHECK_FALSE(tree.placed(tip));
    CHECK(Widget().editAutoFocus);
    CHECK(Widget().textInsetLeft == 0.0f);
    CHECK(Widget().textInsetRight == 0.0f);
    CHECK(Widget::kNewMessageLines == 8);
}

TEST_CASE("a frame made in view is shown as it is made", "[widgets]") {
    WidgetTree tree;
    std::vector<uint32_t> told;
    const auto tell = [&](uint32_t id) { told.push_back(id); };
    const uint32_t parent = tree.create(WidgetKind::Frame, tree.rootId(), "Parent");
    tree.noteMade(parent);
    const uint32_t f = tree.create(WidgetKind::Frame, parent, "F");
    tree.noteMade(f);
    // Shown already: Show() is nothing new, Hide() is.
    tree.showNow(f, tell);
    CHECK(told.empty());
    tree.get(f)->shown = false;
    tree.hideNow(f, tell);
    CHECK(told == std::vector<uint32_t>{f});
    told.clear();
    // In one that is hidden, it comes up with that.
    tree.get(parent)->shown = false;
    tree.hideNow(parent, tell);
    told.clear();
    const uint32_t g = tree.create(WidgetKind::Frame, parent, "G");
    tree.noteMade(g);
    CHECK_FALSE(tree.get(g)->toldShown);
    tree.get(parent)->shown = true;
    tree.showNow(parent, tell);
    CHECK(told == std::vector<uint32_t>{g, parent});
    // One whose handlers are owed theirs.
    tree.noteUntold(g);
    CHECK_FALSE(tree.get(g)->toldShown);
    CHECK(tree.takeVisibilityPending(g) == g);
    const uint32_t art = tree.create(WidgetKind::Texture, parent, "Art");
    tree.noteMade(art);
    CHECK_FALSE(tree.get(art)->toldShown);
}

TEST_CASE("a model frame shows its creature once it is known", "[widgets]") {
    Widget w;
    int asked = 0;
    uint32_t known = 0;
    const auto displayOf = [&](uint32_t entry) {
        ++asked;
        return entry == 24369 ? known : 0u;
    };
    CHECK(w.shownDisplay(displayOf) == 0);
    CHECK(asked == 0);
    w.setModelCreature(24369);
    CHECK(w.shownDisplay(displayOf) == 0);
    known = 21974;
    CHECK(w.shownDisplay(displayOf) == 21974);
    CHECK(w.shownDisplay(displayOf) == 21974);
    CHECK(asked == 2);
    w.setModelCreature(1);
    CHECK(w.shownDisplay(displayOf) == 0);
    w.setModelCreature(0);
    CHECK(w.shownDisplay(displayOf) == 0);
    CHECK(asked == 3);
}

TEST_CASE("attributes may be changed for the moment in a frame that allows it", "[widgets]") {
    WidgetTree tree;
    const uint32_t header = tree.create(WidgetKind::Frame, tree.rootId(), "Header");
    const uint32_t child = tree.create(WidgetKind::Frame, header, "Child");
    const uint32_t other = tree.create(WidgetKind::Frame, tree.rootId(), "Other");
    CHECK_FALSE(tree.attributesAllowed(child));
    tree.get(header)->attributesAllowed = true;
    CHECK(tree.attributesAllowed(header));
    CHECK(tree.attributesAllowed(child));
    CHECK_FALSE(tree.attributesAllowed(other));
}

// CharacterModelBase.cpp: 0x005977e0, 0x00597960, 0x00597870, 0x00597210.
TEST_CASE("a model frame shows what it was told last", "[widgets][model]") {
    using Source = Widget::ModelSource;
    WidgetTree tree;
    const uint32_t id = tree.create(WidgetKind::Frame, tree.rootId(), "Any");
    auto& w = *tree.get(id);
    // A frame that is no PlayerModel takes neither.
    tree.showModelUnit(id, 5);
    tree.showModelCreature(id, 4613);
    CHECK(w.modelSource == Source::None);
    CHECK(tree.unitModelFrames().empty());

    w.objectType = "PlayerModel";
    tree.showModelUnit(id, 5);
    CHECK(w.modelSource == Source::Unit);
    CHECK(w.modelUnit == 5);
    CHECK(tree.unitModelFrames().count(id) == 1);
    tree.showModelCreature(id, 4613);
    CHECK(w.modelSource == Source::Creature);
    CHECK(w.modelUnit == 0);
    CHECK(w.modelCreature == 4613);
    tree.setModelFile(id, "Creature/Wolf/Wolf.m2");
    CHECK(w.modelSource == Source::File);
    CHECK(tree.unitModelFrames().empty());
    CHECK(tree.modelFileFrames().count(id) == 1);
    tree.showModelUnit(id, 6);
    CHECK(w.modelFile.empty());
    CHECK(tree.modelFileFrames().empty());
    CHECK(w.modelCreature == 0);
    tree.showModelCreature(id, 0);
    CHECK(w.modelSource == Source::None);
}

TEST_CASE("a model frame's unit is there again as it is shown again", "[widgets][model]") {
    using Source = Widget::ModelSource;
    WidgetTree tree;
    const uint32_t id = tree.create(WidgetKind::Frame, tree.rootId(), "Any");
    auto& w = *tree.get(id);
    w.objectType = "DressUpModel";
    tree.showModelUnit(id, 5);
    w.tryOnItems.push_back({.displayInfoId = 1, .inventoryType = 5});
    w.undressed = true;
    tree.modelFrameVisible(id, false);
    CHECK(w.modelSource == Source::None);
    CHECK(w.modelUnit == 5);
    tree.modelFrameVisible(id, true);
    CHECK(w.modelSource == Source::Unit);
    CHECK(w.tryOnItems.empty());
    CHECK_FALSE(w.undressed);
    // ClearModel is until then.
    tree.clearModel(id);
    CHECK(w.modelSource == Source::None);
    tree.refreshModelUnit(id);
    CHECK(w.modelSource == Source::Unit);
    tree.showModelCreature(id, 4613);
    tree.modelFrameVisible(id, false);
    tree.modelFrameVisible(id, true);
    CHECK(w.modelSource == Source::Creature);
    // RefreshUnit of one with no unit leaves what there is.
    tree.refreshModelUnit(id);
    CHECK(w.modelSource == Source::Creature);
    tree.showModelCreature(id, 0);
    tree.modelFrameVisible(id, true);
    CHECK(w.modelSource == Source::None);
}

TEST_CASE("a model comes to its frame as that stands then", "[widgets][model]") {
    WidgetTree tree;
    const uint32_t id = tree.create(WidgetKind::Frame, tree.rootId(), "Any");
    auto& w = *tree.get(id);
    w.objectType = "PlayerModel";
    w.modelPosition[0] = 1.0f;
    w.modelScale = 2.0f;
    w.modelCamera = 0;
    tree.showModelUnit(id, 5);
    CHECK(w.modelCamera == -1);
    CHECK(w.modelCameAt[0] == 1.0f);
    CHECK(w.modelCameScale == 2.0f);
    // SetCamera after holds until another comes.
    w.modelCamera = 0;
    w.modelPosition[0] = 3.0f;
    CHECK(w.modelCameAt[0] == 1.0f);
    tree.refreshModelUnit(id);
    CHECK(w.modelCamera == -1);
    CHECK(w.modelCameAt[0] == 3.0f);
    // A Model keeps the camera it was given.
    w.objectType = "Model";
    w.modelCamera = 0;
    tree.setModelFile(id, "Creature/Wolf/Wolf.m2");
    CHECK(w.modelCamera == 0);
}

// 0x005970f0: the way SetRotation turns it.
TEST_CASE("a model turns to the side its facing grows or falls", "[widgets][model]") {
    Widget w;
    w.turnModelTo(0.61f);
    CHECK(w.modelTurn == 1);
    CHECK(w.modelFacing == 0.61f);
    w.turnModelTo(0.5f);
    CHECK(w.modelTurn == -1);
    w.turnModelTo(0.5f);
    CHECK(w.modelTurn == 0);
    CHECK(w.modelTurnSerial == 3);
}

// 0x004a2010, 0x004a2240: no points but a template's.
TEST_CASE("a region a script makes is nowhere without a point", "[widgets][points]") {
    WidgetTree tree;
    const uint32_t frame = tree.create(WidgetKind::Frame, tree.rootId(), "Holder");
    tree.setWidth(frame, 100.0f);
    tree.setHeight(frame, 50.0f);
    Anchor a;
    a.point = "CENTER";
    a.relativePoint = "CENTER";
    tree.addPoint(frame, a);
    const uint32_t made = tree.create(WidgetKind::Texture, frame, "Made");
    const uint32_t declared = tree.create(WidgetKind::Texture, frame, "Declared");
    const uint32_t under = tree.create(WidgetKind::Texture, frame, "Under");
    tree.get(made)->needsPoint = true;
    tree.get(under)->needsPoint = true;
    Anchor b;
    b.point = "TOPLEFT";
    b.relativePoint = "TOPLEFT";
    b.relativeTo = made;
    tree.addPoint(under, b);
    tree.layout(800.0f, 600.0f);
    CHECK_FALSE(tree.placed(made));
    CHECK_FALSE(tree.get(made)->visible);
    CHECK(tree.get(made)->visibleChain);
    // What hangs on it is nowhere either.
    CHECK_FALSE(tree.placed(under));
    CHECK(tree.placed(declared));
    CHECK(tree.get(declared)->visible);
    CHECK(tree.get(declared)->rectW == 100.0f);
    tree.addPoint(made, a);
    tree.layout(800.0f, 600.0f);
    CHECK(tree.placed(made));
    CHECK(tree.placed(under));
    CHECK(tree.get(made)->visible);
}

// 0x004836d0.
TEST_CASE("a font string of the XML without points is on the side it is justified to", "[widgets][points]") {
    WidgetTree tree;
    const uint32_t frame = tree.create(WidgetKind::Frame, tree.rootId(), "Holder");
    tree.setWidth(frame, 100.0f);
    tree.setHeight(frame, 50.0f);
    Anchor a;
    a.point = "CENTER";
    a.relativePoint = "CENTER";
    tree.addPoint(frame, a);
    const uint32_t text = tree.create(WidgetKind::FontString, frame, "Text");
    tree.get(text)->width = 40.0f;
    tree.get(text)->height = 12.0f;
    tree.layout(800.0f, 600.0f);
    const float left = tree.get(frame)->left;
    CHECK(tree.get(text)->left == left + 30.0f);
    tree.get(text)->justifyH = "LEFT";
    tree.layout(800.0f, 600.0f);
    CHECK(tree.get(text)->left == left);
    tree.get(text)->justifyH = "RIGHT";
    tree.layout(800.0f, 600.0f);
    CHECK(tree.get(text)->left == left + 60.0f);
    CHECK(tree.get(text)->bottom == tree.get(frame)->bottom + 19.0f);
}

// +0xbc, +0xbd: 0x00491680, 0x0048ea10.
TEST_CASE("a frame's alpha is that of all that is in it", "[widgets][alpha]") {
    WidgetTree tree;
    Anchor a;
    a.point = "CENTER";
    a.relativePoint = "CENTER";
    const auto make = [&](WidgetKind kind, uint32_t parent) {
        const uint32_t id = tree.create(kind, parent, "");
        tree.setWidth(id, 50.0f);
        tree.setHeight(id, 50.0f);
        tree.addPoint(id, a);
        return id;
    };
    const uint32_t frame = make(WidgetKind::Frame, tree.rootId());
    const uint32_t child = make(WidgetKind::Frame, frame);
    const uint32_t icon = make(WidgetKind::Texture, child);
    tree.get(icon)->solidColor = true;
    tree.get(frame)->alpha = 0.5f;
    tree.get(child)->alpha = 0.5f;
    tree.get(icon)->alpha = 0.8f;
    const auto drawn = [&] {
        tree.layout(800.0f, 600.0f);
        for (const auto* w : tree.drawOrder())
            if (w->id == icon) return true;
        return false;
    };
    REQUIRE(drawn());
    CHECK(tree.get(icon)->drawAlpha == Catch::Approx(0.2f));
    CHECK(tree.effectiveAlpha(*tree.get(child)) == Catch::Approx(0.25f));
    tree.get(frame)->alpha = 0.0f;
    CHECK_FALSE(drawn());
    tree.get(frame)->alpha = 1.0f;
    CHECK(drawn());
    CHECK(tree.get(icon)->drawAlpha == Catch::Approx(0.4f));
}

TEST_CASE("the HIGHLIGHT layer is there while the mouse is on its frame", "[widgets][highlight]") {
    WidgetTree tree;
    Anchor a;
    a.point = "CENTER";
    a.relativePoint = "CENTER";
    const uint32_t frame = tree.create(WidgetKind::Frame, tree.rootId(), "");
    tree.setWidth(frame, 50.0f);
    tree.setHeight(frame, 50.0f);
    tree.addPoint(frame, a);
    const uint32_t glow = tree.create(WidgetKind::Texture, frame, "");
    tree.get(glow)->solidColor = true;
    tree.get(glow)->layer = DrawLayer::Highlight;
    const uint32_t art = tree.create(WidgetKind::Texture, frame, "");
    tree.get(art)->solidColor = true;
    const auto drawn = [&](uint32_t id) {
        tree.layout(800.0f, 600.0f);
        for (const auto* w : tree.drawOrder())
            if (w->id == id) return true;
        return false;
    };
    CHECK(drawn(art));
    CHECK_FALSE(drawn(glow));
    // On it, but a frame that does not take the mouse.
    tree.setInteraction(art);
    CHECK_FALSE(drawn(glow));
    tree.get(frame)->mouseEnabled = true;
    CHECK(drawn(glow));
    tree.setInteraction(frame);
    CHECK(drawn(glow));
    tree.setInteraction(0);
    CHECK_FALSE(drawn(glow));
    tree.get(frame)->highlightLocked = true;
    CHECK(drawn(glow));
}

// 0x0096fe30, 0x0096f920
TEST_CASE("a button's state without a picture keeps the one shown", "[widgets][buttonart]") {
    WidgetTree tree;
    Anchor a;
    a.point = "CENTER";
    a.relativePoint = "CENTER";
    const uint32_t button = tree.create(WidgetKind::Frame, tree.rootId(), "");
    tree.setWidth(button, 50.0f);
    tree.setHeight(button, 50.0f);
    tree.addPoint(button, a);
    const auto art = [&](ButtonArt kind, ButtonArtShown::Art shown) {
        const uint32_t id = tree.create(WidgetKind::Texture, button, "");
        tree.get(id)->solidColor = true;
        tree.get(id)->buttonArt = kind;
        tree.get(button)->artShown.give(shown);
        return id;
    };
    const uint32_t normal = art(ButtonArt::Normal, ButtonArtShown::Normal);
    const auto shown = [&] {
        tree.layout(800.0f, 600.0f);
        uint32_t out = 0;
        for (const auto* w : tree.drawOrder()) out = w->id;
        return out;
    };
    using State = Widget::ButtonState;
    const auto is = [&](State state) { tree.get(button)->setButtonState(state, false); };
    // Disabled and up again before it was ever drawn.
    is(State::Disabled);
    CHECK(shown() == normal);
    is(State::Normal);
    is(State::Pushed);
    CHECK(shown() == normal);
    // The picture of the state it is in is shown at once.
    const uint32_t pushed = art(ButtonArt::Pushed, ButtonArtShown::Pushed);
    CHECK(shown() == pushed);
    is(State::Normal);
    CHECK(shown() == normal);
    // Pressed and disabled between two frames.
    tree.get(button)->mouseButtonState(true);
    is(State::Disabled);
    CHECK(shown() == pushed);
    const uint32_t disabled = art(ButtonArt::Disabled, ButtonArtShown::Disabled);
    CHECK(shown() == disabled);
    tree.get(button)->setEnabled(true);
    CHECK(shown() == normal);
    // One without a normal picture shows none of the others when it is up.
    ButtonArtShown none;
    none.give(ButtonArtShown::Pushed);
    CHECK(none.shown() == ButtonArtShown::None);
    none.note(ButtonArtShown::Pushed);
    CHECK(none.shown() == ButtonArtShown::Pushed);
    none.note(ButtonArtShown::Normal);
    CHECK(none.shown() == ButtonArtShown::None);
}

// 0x004910a0, 0x00491020, 0x004911b0
TEST_CASE("a frame's level and strata are those at once, with what is in it", "[widgets][level]") {
    WidgetTree tree;
    const auto frame = [&](uint32_t parent) { return tree.create(WidgetKind::Frame, parent, ""); };
    const uint32_t top = frame(tree.rootId());
    const uint32_t a = frame(top), b = frame(a), other = frame(a);
    const auto level = [&](uint32_t id) { return tree.get(id)->effLevel; };
    const auto strata = [&](uint32_t id) { return tree.get(id)->effStrata; };
    tree.setFrameLevel(top, 3);
    CHECK(level(top) == 3);
    CHECK(level(a) == 4);
    CHECK(level(b) == 5);
    const uint32_t made = frame(top);
    CHECK(level(made) == 4);
    // One in another strata stays where it is.
    tree.setFrameStrata(other, FrameStrata::Low);
    tree.setFrameStrata(made, FrameStrata::Low);
    tree.setFrameLevel(top, 10);
    CHECK(level(b) == 12);
    CHECK(level(other) == 5);
    tree.layout(800.0f, 600.0f);
    CHECK(level(b) == 12);
    CHECK(level(other) == 5);
    CHECK(level(made) == 4);
    // One below what it is in, and raised by no more than 128.
    tree.setFrameLevel(b, 2);
    tree.layout(800.0f, 600.0f);
    CHECK(level(b) == 2);
    tree.setFrameLevel(b, 1000);
    CHECK(level(b) == 130);
    tree.setFrameLevel(b, -5);
    CHECK(level(b) == 0);
    // The strata goes over every frame in it, whatever that had.
    tree.setFrameStrata(top, FrameStrata::Dialog);
    CHECK(strata(a) == FrameStrata::Dialog);
    CHECK(strata(other) == FrameStrata::Dialog);
    tree.layout(800.0f, 600.0f);
    CHECK(strata(other) == FrameStrata::Dialog);
    // Into another frame: its strata, and the level above it.
    const uint32_t low = frame(tree.rootId());
    tree.setFrameStrata(low, FrameStrata::Low);
    tree.setFrameLevel(low, 20);
    tree.setParent(a, low);
    CHECK(strata(a) == FrameStrata::Low);
    CHECK(strata(other) == FrameStrata::Low);
    CHECK(level(a) == 21);
    CHECK(level(other) - level(a) == 5 - 11);
    tree.setParent(a, 0);
    CHECK(strata(a) == FrameStrata::Medium);
    CHECK(level(a) == 0);
}

// 0x00484b00
TEST_CASE("A layer's textures, then its strings, then its models", "[widget][draworder]") {
    WidgetTree tree;
    const auto placed = [&](uint32_t id) {
        tree.setWidth(id, 50.0f);
        tree.setHeight(id, 50.0f);
        Anchor p;
        p.point = "CENTER";
        p.relativePoint = "CENTER";
        tree.addPoint(id, p);
        return id;
    };
    const auto frame = [&](uint32_t parent) { return placed(tree.create(WidgetKind::Frame, parent, "")); };
    const auto texture = [&](uint32_t parent, DrawLayer layer) {
        const uint32_t id = placed(tree.create(WidgetKind::Texture, parent, ""));
        tree.get(id)->solidColor = true;
        tree.get(id)->layer = layer;
        return id;
    };
    const auto text = [&](uint32_t parent, DrawLayer layer) {
        const uint32_t id = placed(tree.create(WidgetKind::FontString, parent, ""));
        tree.get(id)->text = "x";
        tree.get(id)->layer = layer;
        return id;
    };
    const uint32_t window = frame(tree.rootId());
    const uint32_t label = text(window, DrawLayer::Artwork);
    const uint32_t picture = texture(window, DrawLayer::Artwork);
    const uint32_t over = text(window, DrawLayer::Overlay);
    const uint32_t background = texture(window, DrawLayer::Background);
    const uint32_t model = frame(window);
    tree.get(model)->externalTexture = 1;
    const uint32_t modelUnder = texture(model, DrawLayer::Artwork);
    const uint32_t modelOver = text(model, DrawLayer::Overlay);
    const uint32_t chat = frame(tree.rootId());
    const uint32_t chatBack = texture(chat, DrawLayer::Background);
    tree.get(chat)->isMessageFrame = true;
    tree.get(chat)->messages.emplace_back();
    const uint32_t panel = frame(window);
    tree.get(panel)->hasBackdrop = true;
    tree.layout(kScreenW, kScreenH);
    const auto at = [&](uint32_t id) {
        const auto& order = tree.drawOrder();
        int last = -1;   // past its backdrop, where it has one
        for (size_t i = 0; i < order.size(); ++i)
            if (order[i]->id == id) last = static_cast<int>(i);
        return last;
    };
    CHECK(at(background) >= 0);
    CHECK(at(background) < at(picture));
    CHECK(at(picture) < at(label));
    CHECK(at(label) < at(over));
    // What a frame in it draws of its own is over all of the window's.
    CHECK(at(over) < at(panel));
    CHECK(at(over) < at(model));
    CHECK(at(modelUnder) < at(model));
    CHECK(at(model) < at(modelOver));
    tree.get(model)->hasBackdrop = true;
    tree.layout(kScreenW, kScreenH);
    CHECK(at(over) < at(model));
    CHECK(at(modelUnder) < at(model));
    CHECK(at(model) < at(modelOver));
    CHECK(at(chatBack) < at(chat));
}

// 0x005448a0
TEST_CASE("A model held in a frame without a size is drawn about its point", "[widget][draworder]") {
    WidgetTree tree;
    const uint32_t arrow = tree.create(WidgetKind::Frame, tree.rootId(), "Arrow");
    Anchor p;
    p.point = "CENTER";
    p.relativePoint = "CENTER";
    tree.addPoint(arrow, p);
    tree.get(arrow)->externalTexture = 1;
    tree.layout(kScreenW, kScreenH);
    const auto drawn = [&] {
        for (const Widget* w : tree.drawOrder())
            if (w->id == arrow) return true;
        return false;
    };
    CHECK_FALSE(drawn());
    tree.get(arrow)->modelPad = 32.0f;
    tree.layout(kScreenW, kScreenH);
    CHECK(drawn());
}

// 0x0061caf0
TEST_CASE("A tooltip is sized for what it was filled with at once", "[widget][tooltip]") {
    WidgetTree tree;
    const uint32_t tip = tree.create(WidgetKind::Frame, tree.rootId(), "Tip");
    Anchor p;
    p.point = "CENTER";
    p.relativePoint = "CENTER";
    tree.addPoint(tip, p);
    tree.layout(kScreenW, kScreenH);
    tree.setTooltipSizer([](Widget& w) {
        w.width = 5.0f + 20.0f * static_cast<float>(w.tooltipLines.size());
        w.height = 30.0f;
    });
    // Nothing to size it for, and none but a tooltip.
    tree.get(tip)->isTooltip = true;
    tree.sizeTooltip(tip);
    CHECK(tree.get(tip)->width == 0.0f);
    tree.get(tip)->tooltipLines.resize(3);
    tree.get(tip)->isTooltip = false;
    tree.sizeTooltip(tip);
    CHECK(tree.get(tip)->width == 0.0f);
    tree.get(tip)->isTooltip = true;
    tree.sizeTooltip(tip);
    tree.resolveWidget(tip);
    CHECK(tree.get(tip)->rectW == Catch::Approx(65.0f));
    CHECK(tree.get(tip)->rectH == Catch::Approx(30.0f));
}

TEST_CASE("A scroll child's extent is that of what is in it now", "[widget][scroll]") {
    WidgetTree tree;
    const uint32_t frame = tree.create(WidgetKind::Frame, tree.rootId(), "Scroll");
    tree.setWidth(frame, 150.0f);
    tree.setHeight(frame, 100.0f);
    Anchor p;
    p.point = "CENTER";
    p.relativePoint = "CENTER";
    tree.addPoint(frame, p);
    const uint32_t child = tree.create(WidgetKind::Frame, frame, "Child");
    tree.setWidth(child, 150.0f);
    tree.setHeight(child, 400.0f);
    Anchor top;
    top.point = "TOPLEFT";
    top.relativePoint = "TOPLEFT";
    top.relativeTo = frame;
    tree.addPoint(child, top);
    const uint32_t row = tree.create(WidgetKind::Texture, child, "Row");
    tree.setAllPoints(row, child);
    tree.layout(kScreenW, kScreenH);
    const auto extent = [&] {
        float w = 0.0f, h = 0.0f;
        tree.scrollContentExtent(child, w, h);
        return h;
    };
    CHECK(extent() == Catch::Approx(400.0f));
    // Moved, and asked in the same breath.
    tree.get(frame)->anchors[0].y = -200.0f;
    tree.markLayoutDirty();
    CHECK(extent() == Catch::Approx(400.0f));
    tree.setHeight(child, 300.0f);
    CHECK(extent() == Catch::Approx(300.0f));
}

// 0x00489230
TEST_CASE("what has a place of its own is drawn in a frame without one", "[widgets][points]") {
    WidgetTree tree;
    const uint32_t window = tree.create(WidgetKind::Frame, tree.rootId(), "Window");
    Anchor corner;
    corner.point = "BOTTOMLEFT";
    corner.relativePoint = "BOTTOMLEFT";
    tree.addPoint(window, corner);
    tree.setWidth(window, 300.0f);
    tree.setHeight(window, 200.0f);
    const uint32_t holder = tree.create(WidgetKind::Frame, window, "Holder");
    const uint32_t border = tree.create(WidgetKind::Texture, holder, "Border");
    tree.setWidth(border, 64.0f);
    tree.setHeight(border, 64.0f);
    Anchor toWindow;
    toWindow.point = "BOTTOMRIGHT";
    toWindow.relativePoint = "BOTTOMRIGHT";
    toWindow.relativeTo = window;
    tree.addPoint(border, toWindow);
    const uint32_t art = tree.create(WidgetKind::Texture, holder, "Art");   // the holder's own, where it is
    const uint32_t row = tree.create(WidgetKind::Frame, holder, "Row");
    Anchor toBorder;
    toBorder.point = "TOPLEFT";
    toBorder.relativePoint = "TOPLEFT";
    toBorder.relativeTo = border;
    tree.addPoint(row, toBorder);
    const uint32_t below = tree.create(WidgetKind::Frame, holder, "Below");
    Anchor toHolder;
    toHolder.point = "TOP";
    toHolder.relativePoint = "TOP";
    tree.addPoint(below, toHolder);
    tree.layout(kScreenW, kScreenH);
    CHECK_FALSE(tree.get(holder)->visible);
    CHECK(tree.get(holder)->visibleChain);
    CHECK(tree.get(border)->visible);
    CHECK(tree.get(border)->left == Catch::Approx(300.0f - 64.0f));
    CHECK(tree.get(row)->visible);
    CHECK_FALSE(tree.get(art)->visible);
    CHECK_FALSE(tree.get(below)->visible);
    // Hidden with its window, shown with it.
    tree.get(window)->shown = false;
    tree.layout(kScreenW, kScreenH);
    CHECK_FALSE(tree.get(border)->visible);
    tree.get(window)->shown = true;
    tree.layout(kScreenW, kScreenH);
    CHECK(tree.get(border)->visible);
    // Held by two, one of them without a place: neither has it one.
    const uint32_t between = tree.create(WidgetKind::Frame, window, "Between");
    tree.addPoint(between, toBorder);
    Anchor alsoBelow;
    alsoBelow.point = "BOTTOM";
    alsoBelow.relativePoint = "BOTTOM";
    alsoBelow.relativeTo = below;
    tree.addPoint(between, alsoBelow);
    tree.layout(kScreenW, kScreenH);
    CHECK_FALSE(tree.get(between)->visible);
    // Asked anew with each layout, whatever was told of.
    tree.get(between)->anchors.pop_back();
    tree.layout(kScreenW, kScreenH);
    CHECK(tree.get(between)->visible);
    // And what hangs on the holder once it has a place.
    tree.addPoint(holder, corner);
    tree.layout(kScreenW, kScreenH);
    CHECK(tree.get(below)->visible);
    CHECK(tree.get(art)->visible);
}

// 0x004817d0, 0x00481850
TEST_CASE("a texture's size is its picture's until one is set", "[widgets]") {
    WidgetTree tree;
    const uint32_t frame = tree.create(WidgetKind::Frame, tree.rootId(), "Frame");
    const uint32_t art = tree.create(WidgetKind::Texture, frame, "Art");
    float picture = 512.0f;
    int asked = 0;
    tree.setTextureSizer([&](Widget& w) {
        ++asked;
        if (w.width <= 0.0f || w.widthFromImage) {
            w.width = picture;
            w.widthFromImage = true;
        }
    });
    tree.markMeasureDirty(art);
    tree.sizeTexture(art);
    CHECK(tree.get(art)->width == 512.0f);
    picture = 64.0f;
    tree.sizeTexture(art);
    CHECK(tree.get(art)->width == 64.0f);
    // One that was set is none of the picture's.
    tree.setWidth(art, 100.0f);
    CHECK_FALSE(tree.get(art)->widthFromImage);
    tree.sizeTexture(art);
    CHECK(tree.get(art)->width == 100.0f);
    // Not asked while nothing it is measured from has changed.
    (void)tree.takeMeasureDirty(art);
    const int before = asked;
    tree.sizeTexture(art);
    tree.sizeTexture(frame);
    CHECK(asked == before);
}

TEST_CASE("a long list of rows held by two points is placed at once", "[widgets][points]") {
    WidgetTree tree;
    uint32_t before = tree.create(WidgetKind::Frame, tree.rootId(), "First");
    tree.addPoint(before, {"CENTER", 0, "CENTER", 0.0f, 0.0f});
    for (int i = 0; i < 60; ++i) {
        const uint32_t row = tree.create(WidgetKind::Frame, tree.rootId(), "");
        Anchor left, right;
        left.point = "TOPLEFT";
        left.relativePoint = "BOTTOMLEFT";
        right.point = "TOPRIGHT";
        right.relativePoint = "BOTTOMRIGHT";
        left.relativeTo = right.relativeTo = before;
        tree.addPoint(row, left);
        tree.addPoint(row, right);
        before = row;
    }
    CHECK(tree.placed(before));
    tree.layout(kScreenW, kScreenH);
    CHECK(tree.get(before)->visible);
}

// P64: 0x00494af0 puts a level's layer in one batch, 0x00484b00 draws its pictures, then its
// strings, then the models.
TEST_CASE("a layer's strings are over its pictures", "[widget][draworder]") {
    WidgetTree tree;
    const uint32_t win = tree.create(WidgetKind::Frame, tree.root(), "Detail");
    tree.get(win)->width = tree.get(win)->height = 100.0f;
    const uint32_t name = tree.create(WidgetKind::FontString, win, "DetailName");
    const uint32_t paper = tree.create(WidgetKind::Texture, win, "DetailPaper");
    const uint32_t model = tree.create(WidgetKind::Frame, tree.root(), "DetailModel");
    tree.get(name)->text = "Thrallmar";
    tree.get(paper)->texturePath = "paper";
    tree.get(model)->externalTexture = 1;
    for (const uint32_t id : {name, paper, model}) {
        tree.get(id)->layer = DrawLayer::Artwork;
        tree.get(id)->width = tree.get(id)->height = 50.0f;
    }
    for (const uint32_t id : {win, name, paper, model})
        tree.get(id)->anchors.push_back({});
    tree.layout(1024.0f, 768.0f);
    const auto& order = tree.drawOrder();
    const auto at = [&](uint32_t id) {
        return std::find_if(order.begin(), order.end(), [&](const Widget* w) { return w->id == id; }) - order.begin();
    };
    REQUIRE(order.size() == 3);
    CHECK(at(paper) < at(name));
    CHECK(at(name) < at(model));
}

// 0x00962340: the check mark of one that is disabled where there is no disabled one.
TEST_CASE("a disabled check box without a mark of its own keeps the one it has", "[widget][buttonart]") {
    WidgetTree tree;
    const uint32_t box = tree.create(WidgetKind::Frame, tree.uiParentId(), "AtWar");
    const auto art = [&](ButtonArt kind) {
        const uint32_t id = tree.create(WidgetKind::Texture, box, "");
        tree.get(id)->texturePath = "art";
        tree.get(id)->buttonArt = kind;
        tree.get(id)->width = tree.get(id)->height = 30.0f;
        tree.get(id)->anchors.push_back({});
        return id;
    };
    tree.get(box)->width = tree.get(box)->height = 30.0f;
    tree.get(box)->anchors.push_back({});
    tree.get(box)->checked = true;
    const auto shown = [&](uint32_t id) {
        tree.layout(1024.0f, 768.0f);
        const auto& order = tree.drawOrder();
        return std::any_of(order.begin(), order.end(), [&](const Widget* w) { return w->id == id; });
    };
    const uint32_t check = art(ButtonArt::Checked);
    CHECK(shown(check));
    tree.get(box)->enabled = false;
    CHECK(shown(check));
    const uint32_t greyCheck = art(ButtonArt::DisabledChecked);
    CHECK_FALSE(shown(check));
    CHECK(shown(greyCheck));
}
// P66: the breath bar's OnLoad sets it on its frame's own level (LowerFrameLevel), so that the
// word on the frame is over it. Asked before the first layout, the levels were one too high.
TEST_CASE("a frame's level before the first layout is the one after it", "[widget][framelevel]") {
    WidgetTree tree;
    const auto made = [&](WidgetKind kind, uint32_t parent, const char* name) {
        const uint32_t id = tree.create(kind, parent, name);
        tree.get(id)->width = tree.get(id)->height = 20.0f;
        tree.get(id)->anchors.push_back({});
        return id;
    };
    const uint32_t win = made(WidgetKind::Frame, tree.uiParentId(), "MirrorTimer1");
    const uint32_t text = made(WidgetKind::FontString, win, "MirrorTimer1Text");
    tree.get(text)->layer = DrawLayer::Overlay;
    tree.get(text)->text = "Breath";
    const uint32_t bar = made(WidgetKind::Frame, win, "MirrorTimer1StatusBar");
    tree.get(bar)->isStatusBar = true;
    tree.get(bar)->barTexture = "bar";
    const int before = tree.get(win)->effLevel;
    CHECK(before == 1);
    tree.setFrameLevel(bar, tree.get(bar)->effLevel - 1);
    tree.layout(1024.0f, 768.0f);
    CHECK(tree.get(tree.uiParentId())->effLevel == 0);
    CHECK(tree.get(win)->effLevel == before);
    CHECK(tree.get(bar)->effLevel == before);
    const auto& order = tree.drawOrder();
    REQUIRE(order.size() == 2);
    CHECK(order[0]->id == bar);
    CHECK(order[1]->id == text);
}

// And raised twice before a layout, a frame took what is inside further than itself.
TEST_CASE("a frame raised twice before a layout keeps what is inside where it is", "[widget][framelevel]") {
    WidgetTree tree;
    const uint32_t other = tree.create(WidgetKind::Frame, tree.root(), "Other");
    tree.setFrameLevel(other, 40);
    const uint32_t win = tree.create(WidgetKind::Frame, tree.root(), "MirrorTimer1");
    asWindow(tree, other);
    asWindow(tree, win);
    tree.layout(1024.0f, 768.0f);
    const uint32_t bar = tree.create(WidgetKind::Frame, win, "MirrorTimer1StatusBar");
    const uint32_t text = tree.create(WidgetKind::FontString, win, "MirrorTimer1Text");
    tree.setFrameLevel(bar, tree.get(bar)->effLevel - 1);
    CHECK(tree.get(bar)->effLevel == tree.get(win)->effLevel);
    tree.raise(win);
    const int once = tree.get(win)->effLevel;
    CHECK(once > tree.get(other)->effLevel);
    CHECK(tree.get(bar)->effLevel == once);
    tree.raise(win);
    tree.raise(win);
    tree.layout(1024.0f, 768.0f);
    CHECK(tree.get(win)->effLevel > tree.get(other)->effLevel);
    CHECK(tree.get(bar)->effLevel == tree.get(win)->effLevel);
    CHECK(tree.get(text)->effLevel == tree.get(win)->effLevel + 1);
}

// P70: after /reload the objectives were closed for good. WatchFrame_Update asks WatchFrame for its
// top and its bottom as the world is entered, before the new interface's first layout, and what
// hangs between the minimap at the screen's top and something at its bottom had no screen to
// hang in.
TEST_CASE("a rect asked for before the first layout hangs in the screen", "[widget][resolve]") {
    WidgetTree tree;
    for (int interface = 0; interface < 2; ++interface) {
        if (interface == 1) tree.reset();  // /reload
        tree.noteScreenSize(1024.0f, 768.0f);
        const uint32_t cluster = tree.create(WidgetKind::Frame, tree.uiParentId(), "MinimapCluster");
        tree.get(cluster)->width = tree.get(cluster)->height = 192.0f;
        tree.get(cluster)->anchors.push_back({.point = "TOPRIGHT", .relativePoint = "TOPRIGHT"});
        const uint32_t watch = tree.create(WidgetKind::Frame, tree.uiParentId(), "WatchFrame");
        tree.get(watch)->width = 204.0f;
        tree.get(watch)->anchors.push_back(
            {.point = "TOPRIGHT", .relativeTo = cluster, .relativePoint = "BOTTOMRIGHT"});
        tree.get(watch)->anchors.push_back({.point = "BOTTOM", .relativePoint = "BOTTOM", .y = 100.0f});
        tree.resolveWidget(watch);
        const float tall = tree.get(watch)->rectH;
        CHECK(tall == Catch::Approx(768.0f - 192.0f - 100.0f));
        // And the first layout puts it nowhere else.
        tree.layout(1024.0f, 768.0f);
        CHECK(tree.get(watch)->rectH == Catch::Approx(tall));
    }
}

// P66 again: the interface's UIParent is a frame with no parent, as the breath bar is until its
// template's parent is given to it - one level under what the bar was then laid out at.
TEST_CASE("a frame with no parent is at the bottom, and SetParent sets the level at once", "[widget][framelevel]") {
    WidgetTree tree;
    const auto made = [&](WidgetKind kind, uint32_t parent, const char* name) {
        const uint32_t id = tree.create(kind, parent, name);
        tree.get(id)->width = tree.get(id)->height = 20.0f;
        tree.get(id)->anchors.push_back({});
        return id;
    };
    const uint32_t ui = made(WidgetKind::Frame, 0, "UIParent");
    const uint32_t win = made(WidgetKind::Frame, 0, "MirrorTimer1");
    CHECK(tree.get(ui)->effLevel == 0);
    CHECK(tree.get(win)->effLevel == 0);
    tree.setParent(win, ui);
    CHECK(tree.get(win)->effLevel == 1);
    const uint32_t text = made(WidgetKind::FontString, win, "MirrorTimer1Text");
    tree.get(text)->layer = DrawLayer::Overlay;
    tree.get(text)->text = "Breath";
    const uint32_t bar = made(WidgetKind::Frame, win, "MirrorTimer1StatusBar");
    tree.get(bar)->isStatusBar = true;
    tree.get(bar)->barTexture = "bar";
    tree.setFrameLevel(bar, tree.get(bar)->effLevel - 1);  // LowerFrameLevel
    tree.layout(1024.0f, 768.0f);
    CHECK(tree.get(ui)->effLevel == 0);
    CHECK(tree.get(win)->effLevel == 1);
    CHECK(tree.get(bar)->effLevel == 1);
    const auto& order = tree.drawOrder();
    REQUIRE(order.size() == 2);
    CHECK(order[0]->id == bar);
    CHECK(order[1]->id == text);

    // 0x004911b0: at once, what is inside with it, and no level of its own any more.
    const uint32_t deep = made(WidgetKind::Frame, bar, "Deep");
    tree.setFrameLevel(win, 30);
    CHECK(tree.get(deep)->effLevel == 31);
    tree.setParent(win, deep);  // inside itself: refused
    CHECK(tree.get(win)->effLevel == 30);
    const uint32_t other = made(WidgetKind::Frame, ui, "Other");
    tree.setFrameLevel(other, 7);
    tree.setParent(win, other);
    CHECK(tree.get(win)->effLevel == 8);
    CHECK(tree.get(bar)->effLevel == 8);
    CHECK(tree.get(deep)->effLevel == 9);
    tree.setParent(win, 0);
    CHECK(tree.get(win)->effLevel == 0);
    tree.layout(1024.0f, 768.0f);
    CHECK(tree.get(win)->effLevel == 0);
    CHECK(tree.get(bar)->effLevel == 0);
    CHECK(tree.get(deep)->effLevel == 1);
}

// P74: two toplevel windows in one place stood in one another; 0x004918f0 raises one that comes
// up, 0x004951a0 where something covers it (0x00494d20), and Frame:Raise() is the same.
TEST_CASE("a toplevel window comes up in front of what covers it", "[widget][framelevel][raise]") {
    WidgetTree tree;
    tree.noteScreenSize(1024.0f, 768.0f);
    const auto made = [&](uint32_t parent, const char* name, float x, bool topLevel, bool shown) {
        const uint32_t id = tree.create(WidgetKind::Frame, parent, name);
        Widget* w = tree.get(id);
        w->width = w->height = 100.0f;
        w->topLevel = topLevel;
        w->shown = shown;
        Anchor p;
        p.point = "CENTER";
        p.relativePoint = "CENTER";
        p.x = x;
        tree.addPoint(id, p);
        return id;
    };
    const uint32_t ui = made(0, "UIParent", 0.0f, false, true);
    const uint32_t help = made(ui, "HelpFrame", 0.0f, true, true);
    const uint32_t inHelp = made(help, "HelpFrameTab", 0.0f, false, true);
    const uint32_t far = made(ui, "Far", 400.0f, true, false);
    const uint32_t pvp = made(ui, "PVPFrame", 10.0f, true, false);
    const uint32_t inPvp = made(pvp, "PVPFrameTab", 0.0f, true, true);
    const uint32_t plain = made(ui, "Plain", 10.0f, false, false);
    tree.layout(1024.0f, 768.0f);
    const auto level = [&](uint32_t id) { return tree.get(id)->effLevel; };
    std::vector<uint32_t> told;
    const auto show = [&](uint32_t id) {
        tree.get(id)->shown = true;
        tree.showNow(id, [&](uint32_t up) { told.push_back(up); });
    };
    const auto hide = [&](uint32_t id) {
        tree.get(id)->shown = false;
        tree.hideNow(id, [](uint32_t) {});
    };
    show(help);  // already up as made: told, and nothing covers it but what is in it
    REQUIRE(level(help) == 1);

    show(pvp);
    CHECK(level(pvp) > level(inHelp));
    CHECK(level(inPvp) > level(pvp));
    const int front = level(pvp);
    // Nothing covers it now: shown again it stays where it is.
    hide(pvp);
    show(pvp);
    CHECK(level(pvp) == front);
    // Another place, another strata, or no window: none is moved.
    show(far);
    CHECK(level(far) == 1);
    show(plain);
    CHECK(level(plain) == 1);
    tree.raise(plain);
    CHECK(level(plain) == 1);
    tree.get(help)->strata = FrameStrata::Dialog;
    tree.get(help)->strataExplicit = true;
    tree.layout(1024.0f, 768.0f);
    tree.raise(help);
    CHECK(level(help) == 1);
    tree.get(help)->strataExplicit = false;
    tree.layout(1024.0f, 768.0f);
    // A press in what is inside it, or Raise() on that, is the window's.
    tree.raise(inHelp);
    CHECK(level(help) > level(inPvp));
    CHECK(level(inHelp) == level(help) + 1);
    // One that has nowhere to be covers nothing.
    const uint32_t lost = tree.create(WidgetKind::Frame, ui, "Lost");
    tree.setFrameLevel(lost, 90);
    const int now = level(help);
    tree.raise(help);
    CHECK(level(help) == now);
}

// 0x00483f30, 0x00483fa0; each setter has the size worked out anew.
TEST_CASE("what a font string's size comes of", "[widget][fontstring]") {
    WidgetTree tree;
    const uint32_t id = tree.create(WidgetKind::FontString, tree.uiParentId(), "Words");
    const auto w = [&]() -> Widget& { return *tree.get(id); };
    Anchor left, right, bottom;
    left.point = "TOPLEFT";
    right.point = "RIGHT";
    bottom.point = "BOTTOMRIGHT";
    w().anchors = {left};
    CHECK(textSizing(w()) == TextSizing::OwnText);
    // Measured by its text, and then given a width: its text is not its width any more.
    w().autoSized = true;
    w().width = 168.0f;
    w().height = 12.0f;
    CHECK(textSizing(w()) == TextSizing::OwnText);
    const auto before = textLayout(w());
    tree.setWidth(id, 100.0f);
    CHECK(textSizing(w()) == TextSizing::Paragraph);
    CHECK_FALSE(textLayout(w()) == before);
    // And a height: a box, whatever it was before.
    w().wrapsToWidth = true;
    tree.setHeight(id, 12.0f);
    CHECK(textSizing(w()) == TextSizing::Box);
    tree.setHeight(id, 0.0f);
    CHECK(textSizing(w()) == TextSizing::Paragraph);
    tree.setWidth(id, 0.0f);
    CHECK(textSizing(w()) == TextSizing::OwnText);
    w().anchors = {left, right};
    CHECK(textSizing(w()) == TextSizing::BetweenSides);
    w().anchors = {left, bottom};
    CHECK(textSizing(w()) == TextSizing::Held);

    const auto same = textLayout(w());
    w().wordWrap = !w().wordWrap;
    CHECK_FALSE(textLayout(w()) == same);
    w().wordWrap = !w().wordWrap;
    w().nonSpaceWrap = true;
    CHECK_FALSE(textLayout(w()) == same);
    w().nonSpaceWrap = false;
    w().lineSpacing = 8.0f;
    CHECK_FALSE(textLayout(w()) == same);
    w().lineSpacing = 0.0f;
    w().indentedWordWrap = true;
    CHECK_FALSE(textLayout(w()) == same);
    w().indentedWordWrap = false;
    CHECK(textLayout(w()) == same);
}

// 0x00513240 -> 0x0048f580; 0x00510a10, 0x0051aef0
TEST_CASE("the player's scale is UIParent's, and not of what has no parent", "[widget_tree][scale]") {
    WidgetTree tree;
    tree.noteScreenSize(1920.0f, 1080.0f);
    tree.setUserScale(0.8f);
    const uint32_t world = tree.create(WidgetKind::Frame, tree.rootId(), "World");
    const uint32_t in = tree.create(WidgetKind::Frame, tree.uiParentId(), "In");
    for (const uint32_t id : {world, in}) {
        Widget* w = tree.get(id);
        w->width = w->height = 100.0f;
        Anchor p;
        p.point = p.relativePoint = "BOTTOMLEFT";
        p.relativeTo = id == world ? tree.rootId() : tree.uiParentId();
        p.x = p.y = 10.0f;
        tree.addPoint(id, p);
    }
    tree.layout(1920.0f, 1080.0f);
    const auto& ui = *tree.get(tree.uiParentId());
    CHECK(ui.rectH == Catch::Approx(960.0f));
    CHECK(tree.trueScale(ui) == Catch::Approx(0.8f));
    CHECK(tree.trueScale(*tree.get(in)) == Catch::Approx(0.8f));
    CHECK(tree.trueScale(*tree.get(world)) == Catch::Approx(1.0f));
    // On the screen: a hundred of its own units each, which are a 768th of the screen's height
    // for the one and four fifths of that for the other.
    CHECK(tree.get(world)->rectW * tree.uiScale() == Catch::Approx(100.0f * 1080.0f / 768.0f));
    CHECK(tree.get(in)->rectW * tree.uiScale() == Catch::Approx(80.0f * 1080.0f / 768.0f));
    CHECK(tree.get(world)->left * tree.uiScale() == Catch::Approx(10.0f * 1080.0f / 768.0f));
    // UIParent:SetScale, at once, till the player's scale is set again.
    tree.setParentScale(0.5f);
    CHECK(tree.get(tree.uiParentId())->rectH == Catch::Approx(1536.0f));
    CHECK(tree.playerScale() == Catch::Approx(0.8f));
    tree.layout(1920.0f, 1080.0f);
    CHECK(tree.userScale() == Catch::Approx(0.5f));
    CHECK(tree.trueScale(*tree.get(world)) == Catch::Approx(1.0f));
    tree.setUserScale(0.64f);
    CHECK(tree.get(tree.uiParentId())->rectH == Catch::Approx(1200.0f));
    CHECK(tree.playerScale() == Catch::Approx(0.64f));
}
