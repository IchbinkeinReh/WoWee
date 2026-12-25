// The client's ground movement: walking on, up, into and off things.

#include <catch_amalgamated.hpp>

#include "rendering/collision_walk.hpp"

#include <cmath>
#include <iterator>
#include <vector>

using namespace wowee::rendering::collision;
using Catch::Approx;

namespace {

void addQuad(std::vector<Facet>& out, const glm::vec3& a, const glm::vec3& b, const glm::vec3& c,
             const glm::vec3& d) {
    out.push_back(makeFacet(windingNormal(a, b, c), a, b, c));
    out.push_back(makeFacet(windingNormal(a, c, d), a, c, d));
}

// A floor at height z over x in [x0, x1], y in [-10, 10], facing up.
void addFloor(std::vector<Facet>& f, float x0, float x1, float z) {
    addQuad(f, {x0, -10, z}, {x1, -10, z}, {x1, 10, z}, {x0, 10, z});
}

// A block from x0 on, `h` high: its front face facing -x and its top.
void addBlock(std::vector<Facet>& f, float x0, float h) {
    addQuad(f, {x0, -10, 0}, {x0, -10, h}, {x0, 10, h}, {x0, 10, 0});
    addFloor(f, x0, 20.0f, h);
}

Sweeper sweeperOver(const std::vector<Facet>& world) {
    return Sweeper([&world](const glm::vec3&, const glm::vec3&, std::vector<Facet>& out) {
        out.insert(out.end(), world.begin(), world.end());
    });
}

}  // namespace

TEST_CASE("a walk on level ground goes the whole way and stays on it", "[collision_walk]") {
    std::vector<Facet> world;
    addFloor(world, -20, 20, 0);
    auto s = sweeperOver(world);
    Mover m;
    const WalkResult r = walk(m, {1, 0}, 1.0f, 140, s);
    CHECK_FALSE(r.fell);
    CHECK(m.pos.x == Approx(1.0f).margin(1e-3f));
    CHECK(m.pos.z == Approx(0.0f).margin(1e-3f));
    CHECK(r.groundFacet >= 0);
}

TEST_CASE("a wall stops the walk at the body's side", "[collision_walk]") {
    std::vector<Facet> world;
    addFloor(world, -20, 20, 0);
    addBlock(world, 0.8f, 10.0f);
    auto s = sweeperOver(world);
    Mover m;
    const WalkResult r = walk(m, {1, 0}, 2.0f, 280, s);
    CHECK_FALSE(r.fell);
    CHECK(r.stopped);
    CHECK(m.pos.x == Approx(0.8f - kPlayerHalfWidth).margin(0.01f));
    CHECK(m.pos.z == Approx(0.0f).margin(1e-3f));
    CHECK_FALSE(m.stepping);
}

TEST_CASE("a wall met at an angle is slid along", "[collision_walk]") {
    std::vector<Facet> world;
    addFloor(world, -20, 20, 0);
    addBlock(world, 0.8f, 10.0f);
    auto s = sweeperOver(world);
    Mover m;
    const glm::vec2 dir = glm::normalize(glm::vec2(1, 1));
    walk(m, dir, 2.0f, 280, s);
    CHECK(m.pos.x == Approx(0.8f - kPlayerHalfWidth).margin(0.01f));
    CHECK(m.pos.y > 0.8f);
}

TEST_CASE("a step lower than the step height is climbed", "[collision_walk]") {
    std::vector<Facet> world;
    addFloor(world, -20, 1.0f, 0);
    addBlock(world, 1.0f, 0.5f);
    auto s = sweeperOver(world);
    Mover m;
    // Several frames, as the movement runs them.
    for (int i = 0; i < 12; ++i) walk(m, {1, 0}, 0.25f, 35, s);
    CHECK_FALSE(m.falling);
    CHECK(m.pos.x > 1.5f);
    CHECK(m.pos.z == Approx(0.5f).margin(0.02f));
}

TEST_CASE("a ledge higher than the step height is not climbed", "[collision_walk]") {
    std::vector<Facet> world;
    addFloor(world, -20, 1.0f, 0);
    addBlock(world, 1.0f, 1.5f);
    auto s = sweeperOver(world);
    Mover m;
    for (int i = 0; i < 12; ++i) walk(m, {1, 0}, 0.25f, 35, s);
    CHECK(m.pos.x < 1.0f);
    CHECK(m.pos.z < 1.1f);
}

TEST_CASE("walking off an edge starts a fall", "[collision_walk]") {
    std::vector<Facet> world;
    addFloor(world, -20, 0.5f, 0);
    auto s = sweeperOver(world);
    Mover m;
    bool fell = false;
    for (int i = 0; i < 8 && !fell; ++i) fell = walk(m, {1, 0}, 0.25f, 35, s).fell;
    CHECK(fell);
    CHECK(m.falling);
    CHECK(m.pos.x > 0.5f);
}

TEST_CASE("a slope gentler than 50 degrees is walked up", "[collision_walk]") {
    const float rise = std::tan(glm::radians(30.0f));
    std::vector<Facet> world;
    addFloor(world, -20, 1.0f, 0);
    addQuad(world, {1, -10, 0}, {11, -10, 10 * rise}, {11, 10, 10 * rise}, {1, 10, 0});
    auto s = sweeperOver(world);
    Mover m;
    for (int i = 0; i < 12; ++i) walk(m, {1, 0}, 0.25f, 35, s);
    CHECK_FALSE(m.falling);
    CHECK(m.pos.x > 2.5f);
    CHECK(m.pos.z == Approx((m.pos.x - 1.0f) * rise).margin(0.05f));
}

TEST_CASE("a slope steeper than 50 degrees stops the walk once the step height is used",
          "[collision_walk]") {
    const float rise = std::tan(glm::radians(65.0f));
    std::vector<Facet> world;
    addFloor(world, -20, 1.0f, 0);
    addQuad(world, {1, -10, 0}, {11, -10, 10 * rise}, {11, 10, 10 * rise}, {1, 10, 0});
    auto s = sweeperOver(world);
    Mover m;
    for (int i = 0; i < 30; ++i) walk(m, {1, 0}, 0.25f, 35, s);
    // No higher than a step up it.
    CHECK(m.pos.z <= 1.0f + 0.05f);
    CHECK(m.pos.x < 1.0f + 1.0f / rise + 0.1f);
}

TEST_CASE("walking down a gentle slope keeps to it", "[collision_walk]") {
    const float drop = std::tan(glm::radians(30.0f));
    std::vector<Facet> world;
    addQuad(world, {-1, -10, 0}, {10, -10, -11 * drop}, {10, 10, -11 * drop}, {-1, 10, 0});
    auto s = sweeperOver(world);
    Mover m;
    m.pos = {0.0f, 0.0f, -drop};
    for (int i = 0; i < 12; ++i) {
        const WalkResult r = walk(m, {1, 0}, 0.25f, 35, s);
        REQUIRE_FALSE(r.fell);
    }
    CHECK(m.pos.z == Approx(-(m.pos.x + 1.0f) * drop).margin(0.05f));
}

TEST_CASE("the step budget is the step height less what stepping has climbed",
          "[collision_walk]") {
    Mover m;
    CHECK(stepBudget(m) == Approx(1.0f));
    m.stepping = true;
    m.stepBaseZ = 0.0f;
    m.pos.z = 0.4f;
    CHECK(stepBudget(m) == Approx(0.6f));
    m.pos.z = 1.5f;
    CHECK(stepBudget(m) == 0.0f);
    m.player = false;
    m.stepping = false;
    CHECK(stepBudget(m) == Approx(2.0f));
}

TEST_CASE("a slide pushes off the face and keeps within what is left", "[collision_walk]") {
    // Head on: nothing left but the push-off back.
    glm::vec3 slide = slideAlong({1, 0, 0}, 1.0f, 1.0f, {-1, 0, 0});
    CHECK(slide.x == Approx(-1.001f));
    // At 45 degrees: along the face.
    const glm::vec3 d = glm::normalize(glm::vec3(1, 1, 0));
    slide = slideAlong(d, 1.0f, 1.0f, {-1, 0, 0});
    const glm::vec3 total = d + slide;
    CHECK(total.x == Approx(-0.001f).margin(1e-4f));
    CHECK(total.y == Approx(d.y));
    // A face overhead, more ceiling than wall, does not slide.
    CHECK(slideAlong(d, 1.0f, 1.0f, glm::normalize(glm::vec3(-0.3f, 0, -1))) == glm::vec3(0.0f));
    // A wall leaning over, or facing down by float noise, still does (the
    // spiral stair's column, n.z -3e-6, stopped the walk dead).
    CHECK(slideAlong(d, 1.0f, 1.0f, glm::normalize(glm::vec3(-1, 0, -0.3f))) != glm::vec3(0.0f));
    const glm::vec3 column(-0.803847492f, 0.59483546f, -3.12826614e-06f);
    const glm::vec3 into(0.82799983f, 0.560728431f, 0.0f);
    slide = slideAlong(into, 0.155f, 0.155f, column);
    CHECK(glm::length(glm::vec2(slide)) > 0.01f);
    // What is left goes along the column, not into it.
    CHECK(glm::dot(glm::vec2(into * 0.155f + slide), glm::vec2(column)) > 0.0f);
}

namespace {

// A thin railing along y at x in [x0, x0 + thick], `h` high over the floor at
// z 0: its near face (facing -x), its far face (facing +x) and its top. The
// floor ends at the railing; beyond it the ground is `drop` below.
void addRailingAtEdge(std::vector<Facet>& f, float x0, float thick, float h, float drop) {
    addFloor(f, -20, x0 + thick, 0);
    addQuad(f, {x0, -10, 0}, {x0, -10, h}, {x0, 10, h}, {x0, 10, 0});
    const float x1 = x0 + thick;
    addQuad(f, {x1, 10, 0}, {x1, 10, h}, {x1, -10, h}, {x1, -10, 0});
    addQuad(f, {x0, -10, h}, {x1, -10, h}, {x1, 10, h}, {x0, 10, h});
    addFloor(f, x1, 30, -drop);
}

}  // namespace

// Silvermoon's Court of the Sun: a gold railing, a hand's width thick and about
// a yard high, at the edge of a platform forty yards up. The step-up lifts the
// body by the step height, across, and back down by as much as it rose; on a
// railing that thin the way down meets nothing within the rise, and the client
// takes that as a step (to a fall clear of an edge). The step only lets the
// walk climb the face it met, and no higher than the step height over where the
// stepping began: a railing taller than the body can climb in that holds.
TEST_CASE("a thin railing at a platform's edge is not walked over", "[collision_walk]") {
    std::vector<Facet> world;
    addRailingAtEdge(world, 1.0f, 0.08f, 1.1f, 40.0f);
    auto s = sweeperOver(world);
    Mover m;
    for (int i = 0; i < 60 && !m.falling; ++i) walk(m, {1, 0}, 0.25f, 35, s);
    CHECK_FALSE(m.falling);
    CHECK(m.pos.x < 1.0f);
    CHECK(m.pos.z < 1.2f);
}

TEST_CASE("a thin railing met at an angle is slid along, not crossed", "[collision_walk]") {
    std::vector<Facet> world;
    addRailingAtEdge(world, 1.0f, 0.08f, 1.1f, 40.0f);
    auto s = sweeperOver(world);
    Mover m;
    const glm::vec2 dir = glm::normalize(glm::vec2(1.0f, 0.6f));
    for (int i = 0; i < 60 && !m.falling; ++i) walk(m, dir, 0.25f, 35, s);
    CHECK_FALSE(m.falling);
    CHECK(m.pos.x < 1.0f);
    CHECK(m.pos.y > 2.0f);
}

TEST_CASE("the step down reaches by the move the client makes at once", "[collision_walk]") {
    // A ledge a third of a yard down a yard ahead: walked in one move the
    // step down (1.849399 x the move) reaches the lower floor; the same move
    // split into tenths, each kept to the ground by its own length, falls.
    std::vector<Facet> world;
    addFloor(world, -20, 0.05f, 0);
    addFloor(world, 0.05f, 20, -0.33f);
    auto s = sweeperOver(world);
    Mover whole;
    const WalkResult a = walk(whole, {1, 0}, 1.0f, 140, s);
    CHECK_FALSE(a.fell);
    CHECK(whole.pos.z == Approx(-0.33f).margin(1e-3f));
    Mover split;
    const WalkResult b = walk(split, {1, 0}, 1.0f, 140, s, 0.1f);
    CHECK(b.fell);
}

namespace {
// T634, 'WALK STUCK 1' (tester w8, WOWEE_FLOOR_DEBUG, p-05b8903f0): every face
// within 1.5 yards of Locki where she was held on the Ratchet beach, north of
// the step out of the water - the terrain (0-9), a slanted pier post (10-19,
// WMO 1097 group 0, MOPY 0x60) and the pier deck (20-25, its underside
// 22 / 23 at z 3.15 - 3.77, turned down).
struct DumpedFace {
    glm::vec3 n, a, b, c;
};
const DumpedFace kRatchetPier[] = {
    {{-0.341539979f, -0.448636293f, 0.825878918f}, {-964.583984f, -3764.58398f, 2.83473301f}, {-966.667297f, -3766.66724f, 0.841514587f}, {-962.500671f, -3766.66724f, 2.56461143f}},
    {{-0.344752043f, -0.445679069f, 0.826145411f}, {-964.583984f, -3764.58398f, 2.83473301f}, {-966.667297f, -3762.50073f, 3.08921051f}, {-966.667297f, -3766.66724f, 0.841514587f}},
    {{-0.214617223f, -0.327043772f, 0.92031616f}, {-964.583984f, -3764.58398f, 2.83473301f}, {-962.500671f, -3762.50073f, 4.0608654f}, {-966.667297f, -3762.50073f, 3.08921051f}},
    {{-0.393917948f, -0.699150681f, 0.596671522f}, {-964.583984f, -3768.74927f, -0.224151611f}, {-966.667297f, -3766.66602f, 0.841514587f}, {-966.667297f, -3770.83276f, -4.0408783f}},
    {{-0.290480167f, -0.649799824f, 0.702411115f}, {-964.583984f, -3768.74927f, -0.224151611f}, {-962.500671f, -3766.66602f, 2.5646112f}, {-966.667297f, -3766.66602f, 0.841514587f}},
    {{-0.578503251f, -0.387273818f, 0.717880905f}, {-968.749329f, -3764.58398f, 0.286527634f}, {-966.666016f, -3766.66724f, 0.841514587f}, {-966.666016f, -3762.50073f, 3.08921027f}},
    {{-0.63721323f, -0.475694865f, 0.606361032f}, {-968.749329f, -3764.58398f, 0.286527634f}, {-970.832703f, -3766.66724f, -3.53717756f}, {-966.666016f, -3766.66724f, 0.841514587f}},
    {{-0.475794822f, -0.498807102f, 0.72443825f}, {-968.749329f, -3764.58398f, 0.286527634f}, {-966.666016f, -3762.50073f, 3.08921027f}, {-970.832703f, -3762.50073f, 0.352623463f}},
    {{-0.518491626f, -0.650421083f, 0.555084467f}, {-968.749329f, -3768.74927f, -3.54551363f}, {-966.666016f, -3770.83276f, -4.04087877f}, {-966.666016f, -3766.66602f, 0.841514647f}},
    {{-0.585882664f, -0.588147759f, 0.557515681f}, {-968.749329f, -3768.74927f, -3.54551363f}, {-966.666016f, -3766.66602f, 0.841514647f}, {-970.832703f, -3766.66602f, -3.53717804f}},
    {{-0.82278496f, -0.550483167f, -0.14139691f}, {-964.749878f, -3768.65552f, -24.860157f}, {-963.559631f, -3770.57373f, -24.3182297f}, {-972.118469f, -3766.03247f, 7.80550289f}},
    {{0.231488392f, -0.952811956f, 0.196373731f}, {-963.559631f, -3770.57373f, -24.3182297f}, {-961.504395f, -3769.97021f, -23.8126965f}, {-971.188599f, -3765.75928f, 8.03480625f}},
    {{0.289703697f, 0.957114279f, 0.00201104605f}, {-961.193298f, -3767.60449f, -23.9861374f}, {-963.384888f, -3766.9397f, -24.6689377f}, {-972.046265f, -3764.38599f, 7.67233753f}},
    {{-0.744392693f, 0.619860113f, -0.248300225f}, {-963.384888f, -3766.9397f, -24.6689377f}, {-964.749878f, -3768.65552f, -24.860157f}, {-972.66864f, -3765.15942f, 7.6076231f}},
    {{-0.744431555f, 0.619810045f, -0.248308644f}, {-963.384888f, -3766.9397f, -24.6689377f}, {-972.66864f, -3765.15942f, 7.6076231f}, {-972.046265f, -3764.38599f, 7.67233753f}},
    {{0.311307311f, 0.950255454f, 0.0101144733f}, {-961.193298f, -3767.60449f, -23.9861374f}, {-972.046265f, -3764.38599f, 7.67233753f}, {-971.079529f, -3764.70581f, 7.96523952f}},
    {{0.947627783f, -0.102436759f, 0.302503347f}, {-961.504395f, -3769.97021f, -23.8126965f}, {-961.193298f, -3767.60449f, -23.9861374f}, {-971.079529f, -3764.70581f, 7.96523952f}},
    {{-0.822757781f, -0.550526261f, -0.141387343f}, {-964.749878f, -3768.65552f, -24.860157f}, {-972.118469f, -3766.03247f, 7.80550289f}, {-972.66864f, -3765.15942f, 7.6076231f}},
    {{0.231506005f, -0.95280689f, 0.196377099f}, {-963.559631f, -3770.57373f, -24.3182297f}, {-971.188599f, -3765.75928f, 8.03480625f}, {-972.118469f, -3766.03247f, 7.80550289f}},
    {{0.950837731f, -0.078664057f, 0.299532205f}, {-961.504395f, -3769.97021f, -23.8126965f}, {-971.079529f, -3764.70581f, 7.96523952f}, {-971.188599f, -3765.75928f, 8.03480625f}},
    {{-0.848644435f, 0.521870315f, -0.0863366649f}, {-999.325928f, -3813.77197f, 3.14900303f}, {-999.840881f, -3814.30859f, 4.96707058f}, {-964.033203f, -3756.07959f, 4.96709824f}},
    {{-0.850615978f, 0.522269249f, -0.0607228763f}, {-964.033203f, -3756.07959f, 4.96709824f}, {-963.919006f, -3756.10498f, 3.14902973f}, {-999.325928f, -3813.77197f, 3.14900303f}},
    {{0.0465126f, -0.0285577811f, -0.998509407f}, {-990.18396f, -3820.71313f, 3.77337456f}, {-999.325928f, -3813.77197f, 3.14900303f}, {-963.919006f, -3756.10498f, 3.14902973f}},
    {{0.0464240275f, -0.0285218246f, -0.998514533f}, {-963.919006f, -3756.10498f, 3.14902973f}, {-954.526611f, -3762.67578f, 3.77340126f}, {-990.18396f, -3820.71313f, 3.77337456f}},
    {{-0.0591402799f, 0.039690271f, 0.997460306f}, {-999.840881f, -3814.30859f, 4.96707058f}, {-990.308167f, -3820.58789f, 5.78213501f}, {-954.640869f, -3762.65039f, 5.59146976f}},
    {{-0.0464115404f, 0.0285401084f, 0.998514652f}, {-954.640869f, -3762.65039f, 5.59146976f}, {-964.033203f, -3756.07959f, 4.96709824f}, {-999.840881f, -3814.30859f, 4.96707058f}},
};

std::vector<Facet> ratchetPier(bool withDeckUnderside) {
    std::vector<Facet> out;
    for (size_t i = 0; i < std::size(kRatchetPier); ++i) {
        if (!withDeckUnderside && (i == 22 || i == 23)) continue;
        const auto& f = kRatchetPier[i];
        out.push_back(makeFacet(f.n, f.a, f.b, f.c));
    }
    return out;
}

Mover heldUnderThePier() {
    Mover m;
    m.pos = {-967.041626f, -3765.41821f, 1.21316445f};
    m.halfWidth = 0.305550009f;
    m.height = 2.0309999f;
    m.stepHeight = 1.0f;
    m.stepBaseZ = 0.682360291f;
    return m;
}
}  // namespace

TEST_CASE("T634: up the beach under the Ratchet pier the head meets the deck", "[collision_walk]") {
    // Where she was held the ground (face 5, walkable) rises 0.62 a yard to the
    // north, and the deck's underside is 3.27 up: the 2.031 high body has 0.03
    // yd over its head. The client sweeps the whole body (+0xcc high) as the
    // port does, so the walk north stops at once - the deck, not the step or
    // the post, holds it; back down the beach is free.
    const glm::vec2 north(0.107080571f, 0.994250357f);
    const auto world = ratchetPier(true);
    auto s = sweeperOver(world);
    Mover m = heldUnderThePier();
    const glm::vec3 from = m.pos;
    const WalkResult r = walk(m, north, 0.125968412f, 18, s, 0.251936823f);
    CHECK_FALSE(r.fell);
    CHECK(glm::length(glm::vec2(m.pos - from)) < 0.01f);
    // Without the deck's underside the same walk goes its way up the slope.
    const auto open = ratchetPier(false);
    auto s2 = sweeperOver(open);
    Mover free = heldUnderThePier();
    walk(free, north, 0.125968412f, 18, s2, 0.251936823f);
    CHECK(glm::length(glm::vec2(free.pos - from)) > 0.1f);
    // Back the way she came is not held.
    Mover back = heldUnderThePier();
    walk(back, -north, 0.125968412f, 18, s, 0.251936823f);
    CHECK(glm::length(glm::vec2(back.pos - from)) > 0.1f);
}
