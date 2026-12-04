// Swimming and flying (collision_swim.hpp, 0x00760b40 and 0x00730d10):
// when a unit swims, the surface holding a swimmer three quarters of its
// height under it, the jump out, and the plain sweep a flyer makes.

#include <catch_amalgamated.hpp>

#include "rendering/collision_fall.hpp"
#include "rendering/collision_swim.hpp"

#include <vector>

using namespace wowee::rendering::collision;
using Catch::Approx;

namespace {

void addQuad(std::vector<Facet>& out, const glm::vec3& a, const glm::vec3& b, const glm::vec3& c,
             const glm::vec3& d) {
    out.push_back(makeFacet(windingNormal(a, b, c), a, b, c));
    out.push_back(makeFacet(windingNormal(a, c, d), a, c, d));
}

void addFloor(std::vector<Facet>& f, float z) {
    addQuad(f, {-50, -50, z}, {50, -50, z}, {50, 50, z}, {-50, 50, z});
}

Sweeper sweeperOver(const std::vector<Facet>& world) {
    return Sweeper([&world](const glm::vec3&, const glm::vec3&, std::vector<Facet>& out) {
        out.insert(out.end(), world.begin(), world.end());
    });
}

}  // namespace

TEST_CASE("a unit swims past three quarters of its height and stops a 36th short of it",
          "[collision_swim]") {
    Mover m;
    const float start = kPlayerHeight * 0.75f;
    m.pos.z = 0.0f;
    CHECK_FALSE(updateSwimming(m, start - 0.01f, true, false));
    CHECK_FALSE(m.swimming);
    CHECK(updateSwimming(m, start + 0.01f, true, false));
    CHECK(m.swimming);
    // Between the two marks it goes on swimming.
    CHECK_FALSE(updateSwimming(m, start - 0.02f, true, false));
    CHECK(m.swimming);
    // Under the lower mark it stops, and falls from there.
    CHECK(updateSwimming(m, start - kSwimStopSlack - 0.001f, true, false));
    CHECK_FALSE(m.swimming);
    CHECK(m.falling);
}

TEST_CASE("a swim that ends in a fall carries the swimmer on as its keys moved it (0x0098bff0, T634)",
          "[collision_swim]") {
    std::vector<Facet> world;
    addFloor(world, -10.0f);
    auto solid = sweeperOver(world);
    Mover m;
    m.swimming = true;
    // What an earlier fall left: standing straight down.
    m.fallSpeed = 0.0f;
    m.fallDir = glm::vec2(0.0f);
    const float start = kPlayerHeight * 0.75f;
    REQUIRE(updateSwimming(m, start - kSwimStopSlack - 0.01f, true, false));
    REQUIRE(m.falling);
    keepSwimMotionInFall(m, 4.72f, glm::vec2(2.0f, 0.0f));
    CHECK(m.fallSpeed == Approx(4.72f));
    CHECK(m.fallDir.x == Approx(1.0f));
    CHECK(m.fallDir.y == Approx(0.0f).margin(1e-6f));
    // The fall goes on across the ground, not straight down.
    const float x0 = m.pos.x;
    fallStep(m, 100, m.fallSpeed * 0.1f, m.fallDir, solid);
    CHECK(m.pos.x - x0 == Approx(0.472f).margin(0.01f));
    // No key: it drops where it is.
    Mover still;
    keepSwimMotionInFall(still, 0.0f, glm::vec2(1.0f, 0.0f));
    CHECK(still.fallSpeed == 0.0f);
    keepSwimMotionInFall(still, 4.72f, glm::vec2(0.0f));
    CHECK(still.fallSpeed == 0.0f);
}

TEST_CASE("where a swim starts the fall it came in by is over (0x00989660 -> 0x00988490)", "[collision_swim]") {
    Mover m;
    startFallAt(m, kJumpSpeed);
    m.fallMs = 1400;
    m.fallingFar = true;
    m.pos.z = -kPlayerHeight;
    CHECK(updateSwimming(m, 0.0f, true, false));
    CHECK(m.swimming);
    CHECK_FALSE(m.falling);
    CHECK_FALSE(m.fallingFar);
    // The time it lasted stays (+0x80).
    CHECK(m.fallMs == 1400u);
}

TEST_CASE("a taller body - a rider's on its mount - swims from deeper", "[collision_swim]") {
    // A human on a charger: half of 2.031 and the mount's 1.866 (0x006d7720).
    Mover m;
    m.height = 2.88122f;
    m.pos.z = 0.0f;
    CHECK_FALSE(updateSwimming(m, 2.15f, true, false));
    CHECK(updateSwimming(m, 2.17f, true, false));
    CHECK(m.swimming);
}

TEST_CASE("out of the liquid altogether a swimmer stops, unless it flies", "[collision_swim]") {
    Mover m;
    m.swimming = true;
    m.flying = true;
    CHECK_FALSE(updateSwimming(m, std::nullopt, true, false));
    CHECK(m.swimming);
    m.flying = false;
    CHECK(updateSwimming(m, std::nullopt, true, true));
    CHECK_FALSE(m.swimming);
    // Gravity off: no fall.
    CHECK_FALSE(m.falling);
}

TEST_CASE("a jump on its way up does not start a swim", "[collision_swim]") {
    Mover m;
    startFallAt(m, kJumpSpeed);
    CHECK(risingInJump(m));
    CHECK_FALSE(updateSwimming(m, 3.0f, true, false));
    m.fallMs = 600;  // past the top (0.41 s)
    CHECK_FALSE(risingInJump(m));
    CHECK(updateSwimming(m, 3.0f, true, false));
}

TEST_CASE("the surface holds a swimmer three quarters of a body under it", "[collision_swim]") {
    std::vector<Facet> ground;
    addFloor(ground, -20.0f);
    std::vector<Facet> water;
    std::vector<Facet> up;
    addFloor(up, 0.0f);
    for (const auto& f : up) water.push_back(underside(f));
    REQUIRE(water[0].n.z < 0.0f);
    auto solid = sweeperOver(ground);
    auto liquid = sweeperOver(water);
    Mover m;
    m.swimming = true;
    m.pos = {0, 0, -5};
    // Straight up five yards, not rising on purpose (swimming up by pitch).
    const bool jumped = swimFlyStep(m, 500, 5.0f, {0, 0, 1}, solid, &liquid, false, false);
    CHECK_FALSE(jumped);
    CHECK(m.pos.z + kPlayerHeight * 0.75f == Approx(0.0f).margin(0.01f));
    // Swimming along under it, it keeps that depth.
    swimFlyStep(m, 500, 3.0f, glm::normalize(glm::vec3(1, 0, 0.2f)), solid, &liquid, false, false);
    CHECK(m.pos.z + kPlayerHeight * 0.75f == Approx(0.0f).margin(0.01f));
    CHECK(m.pos.x > 2.5f);
}

TEST_CASE("ascending into the surface jumps out of the water", "[collision_swim]") {
    std::vector<Facet> ground;
    addFloor(ground, -20.0f);
    std::vector<Facet> water;
    std::vector<Facet> up;
    addFloor(up, 0.0f);
    for (const auto& f : up) water.push_back(underside(f));
    auto solid = sweeperOver(ground);
    auto liquid = sweeperOver(water);
    Mover m;
    m.swimming = true;
    m.pos = {0, 0, -2};
    const bool jumped = swimFlyStep(m, 500, 3.0f, {0, 0, 1}, solid, &liquid, false, true);
    CHECK(jumped);
    CHECK_FALSE(m.swimming);
    CHECK(m.falling);
    CHECK(m.fallV0 == Approx(kSwimJumpSpeed));
}

TEST_CASE("rising near the surface while moving along jumps out, whatever is in front", "[collision_swim]") {
    Mover m;
    m.swimming = true;
    const float start = kPlayerHeight * kSwimDepthShare;
    m.pos.z = 0.0f;
    // At the depth it floats at, rising and swimming on.
    CHECK(surfaceJumpDue(m, start, true, true, false));
    // A third of a yard deeper still; past that, not yet.
    CHECK(surfaceJumpDue(m, start + kSurfaceJumpReach - 0.01f, true, true, false));
    CHECK_FALSE(surfaceJumpDue(m, start + kSurfaceJumpReach + 0.01f, true, true, false));
    // Not rising, not moving along, gravity off, or not swimming: no jump.
    CHECK_FALSE(surfaceJumpDue(m, start, false, true, false));
    CHECK_FALSE(surfaceJumpDue(m, start, true, false, false));
    CHECK_FALSE(surfaceJumpDue(m, start, true, true, true));
    Mover dry = m;
    dry.swimming = false;
    CHECK_FALSE(surfaceJumpDue(dry, start, true, true, false));
    // The jump: swimming over, falling up at the swimmer's speed.
    startSwimJump(m);
    CHECK_FALSE(m.swimming);
    CHECK(m.falling);
    CHECK(m.fallV0 == Approx(kSwimJumpSpeed));
}

TEST_CASE("a flyer slides along a wall and keeps its height", "[collision_swim]") {
    std::vector<Facet> world;
    // A wall across x = 1, facing -x; nothing under it.
    addQuad(world, {1, -50, -50}, {1, -50, 50}, {1, 50, 50}, {1, 50, -50});
    auto solid = sweeperOver(world);
    Mover m;
    m.flying = true;
    m.pos = {0, 0, 10};
    swimFlyStep(m, 500, 3.0f, glm::normalize(glm::vec3(1, 1, 0)), solid, nullptr, true, false);
    CHECK(m.pos.x <= 1.0f - kPlayerHalfWidth + 0.01f);
    CHECK(m.pos.y > 1.5f);
    CHECK(m.pos.z == Approx(10.0f).margin(1e-4f));
    CHECK_FALSE(m.falling);
}

namespace {
// T634, 'SWIM DUMP 2' (tester y8, WOWEE_FLOOR_DEBUG, p-7084e4a6f, Ratchet
// south beach, W held into the step out of the water, pitch 0): the terrain
// faces within 2 yards of Locki where her swim stopped (0-11, the beach
// rising north at 35-57 degrees) and the sea's surface at z 0 (12-19).
struct DumpedFace {
    glm::vec3 n, a, b, c;
};
const DumpedFace kRatchetBankSolid[] = {
    {{-0.154925361f, -0.593230486f, 0.789984643f}, {-956.250671f, -3768.74927f, 2.59442735f}, {-958.333984f, -3770.83276f, 0.621285915f}, {-954.167297f, -3770.83276f, 1.43842268f}},
    {{-0.235548362f, -0.533675671f, 0.812223673f}, {-956.250671f, -3768.74927f, 2.59442735f}, {-958.333984f, -3766.66602f, 3.35906887f}, {-958.333984f, -3770.83276f, 0.621285915f}},
    {{-0.203851402f, -0.788141131f, 0.580756485f}, {-956.250671f, -3772.91602f, -1.65942669f}, {-958.333984f, -3774.99927f, -5.21785927f}, {-954.167297f, -3774.99927f, -3.75531006f}},
    {{-0.175357953f, -0.801404417f, 0.571839631f}, {-956.250671f, -3772.91602f, -1.65942669f}, {-958.333984f, -3770.83276f, 0.621285915f}, {-958.333984f, -3774.99927f, -5.21785927f}},
    {{-0.11924199f, -0.784907937f, 0.608030379f}, {-956.250671f, -3772.91602f, -1.65942669f}, {-954.167297f, -3770.83276f, 1.43842268f}, {-958.333984f, -3770.83276f, 0.621285915f}},
    {{-0.203957021f, -0.537583947f, 0.818171799f}, {-960.417297f, -3768.74927f, 1.47092128f}, {-958.333984f, -3770.83276f, 0.621285915f}, {-958.333984f, -3766.66602f, 3.35906887f}},
    {{-0.301928073f, -0.603011131f, 0.738388121f}, {-960.417297f, -3768.74927f, 1.47092128f}, {-962.500671f, -3770.83276f, -1.082479f}, {-958.333984f, -3770.83276f, 0.621285915f}},
    {{-0.254865617f, -0.636875749f, 0.727621377f}, {-960.417297f, -3768.74927f, 1.47092128f}, {-962.500671f, -3766.66602f, 2.5646112f}, {-962.500671f, -3770.83276f, -1.082479f}},
    {{-0.0914770812f, -0.810604751f, 0.578404546f}, {-960.417297f, -3772.91602f, -2.62777138f}, {-958.333984f, -3774.99927f, -5.21785927f}, {-958.333984f, -3770.83276f, 0.621285915f}},
    {{-0.15742135f, -0.827497244f, 0.538949788f}, {-960.417297f, -3772.91602f, -2.62777138f}, {-962.500671f, -3774.99927f, -6.43490314f}, {-958.333984f, -3774.99927f, -5.21785927f}},
    {{-0.316319525f, -0.748583376f, 0.582722008f}, {-960.417297f, -3772.91602f, -2.62777138f}, {-962.500671f, -3770.83276f, -1.082479f}, {-962.500671f, -3774.99927f, -6.43490314f}},
    {{-0.259063274f, -0.729033113f, 0.633559048f}, {-960.417297f, -3772.91602f, -2.62777138f}, {-958.333984f, -3770.83276f, 0.621285915f}, {-962.500671f, -3770.83276f, -1.082479f}},
};
const DumpedFace kRatchetBankLiquid[] = {
    {{0, 0, 1}, {-954.167236f, -3766.66724f, 0}, {-958.333923f, -3766.66724f, 0}, {-958.333923f, -3770.83398f, 0}},
    {{0, 0, 1}, {-954.167236f, -3766.66724f, 0}, {-958.333923f, -3770.83398f, 0}, {-954.167236f, -3770.83398f, 0}},
    {{0, 0, 1}, {-958.333923f, -3766.66724f, 0}, {-962.50061f, -3766.66724f, 0}, {-962.50061f, -3770.83398f, 0}},
    {{0, 0, 1}, {-958.333923f, -3766.66724f, 0}, {-962.50061f, -3770.83398f, 0}, {-958.333923f, -3770.83398f, 0}},
    {{0, 0, 1}, {-954.167236f, -3770.83398f, 0}, {-958.333923f, -3770.83398f, 0}, {-958.333923f, -3775.00073f, 0}},
    {{0, 0, 1}, {-954.167236f, -3770.83398f, 0}, {-958.333923f, -3775.00073f, 0}, {-954.167236f, -3775.00073f, 0}},
    {{0, 0, 1}, {-958.333923f, -3770.83398f, 0}, {-962.50061f, -3770.83398f, 0}, {-962.50061f, -3775.00073f, 0}},
    {{0, 0, 1}, {-958.333923f, -3770.83398f, 0}, {-962.50061f, -3775.00073f, 0}, {-958.333923f, -3775.00073f, 0}},
};
}  // namespace

TEST_CASE("T634: swimming level into the Ratchet bank slides the swimmer up past where swimming stops",
          "[collision_swim]") {
    // The swim step logged just before the swim stopped: level (pitch 0), W
    // only, 20 ms. 0x00760b40 sweeps the body along the move and, on the
    // beach face it meets, goes on along that face (the move less its part
    // into the face, the slide after LAB_00760d66): the beach rises north at
    // some 50 degrees, so most of the step turns upward. 1.530 deep before,
    // 1.485 after - under the 1.523 - 1/36 swimming stops at (0x00730d10),
    // so the swimmer falls, drops back under 1.523 in the next frame and
    // swims again: the flapping, by the same rules as 12340.
    std::vector<Facet> solidFaces, liquidFaces;
    for (const auto& f : kRatchetBankSolid) solidFaces.push_back(makeFacet(f.n, f.a, f.b, f.c));
    for (const auto& f : kRatchetBankLiquid) liquidFaces.push_back(underside(makeFacet(f.n, f.a, f.b, f.c)));
    auto solid = sweeperOver(solidFaces);
    auto liquid = sweeperOver(liquidFaces);
    Mover m;
    m.pos = {-958.649658f, -3772.3335f, -1.53026271f};
    m.halfWidth = 0.305550009f;
    m.height = 2.0309999f;
    m.stepHeight = 1.0f;
    m.swimming = true;
    const glm::vec3 dir(0.0931825414f, 0.99564904f, 0.0f);
    const bool jumped = swimFlyStep(m, 20, 0.0956309289f, dir, solid, &liquid, false, false);
    CHECK_FALSE(jumped);
    // Where the client logged it after the step.
    CHECK(m.pos.x == Approx(-958.647949f).margin(1e-3f));
    CHECK(m.pos.y == Approx(-3772.30225f).margin(1e-3f));
    CHECK(m.pos.z == Approx(-1.48457062f).margin(1e-3f));
    // Up by 0.046 for 0.031 north: the slide along the beach face.
    CHECK(m.pos.z - (-1.53026271f) > 0.04f);
    // And the swim check after it stops the swim (SWIM stop ... falling 1).
    CHECK(updateSwimming(m, 0.0f, true, false));
    CHECK_FALSE(m.swimming);
    CHECK(m.falling);
    // The next frame's fall takes it back past the start mark (SWIM start at
    // depth 1.551): swimming again.
    m.pos.z = -1.551019f;
    CHECK(updateSwimming(m, 0.0f, true, false));
    CHECK(m.swimming);
}

TEST_CASE("a flyer meets the ground like any face and does not keep to it", "[collision_swim]") {
    std::vector<Facet> world;
    addFloor(world, 0.0f);
    auto solid = sweeperOver(world);
    Mover m;
    m.flying = true;
    m.pos = {0, 0, 1};
    // Diving at 45 degrees: stopped by the ground and slid along it.
    swimFlyStep(m, 500, 4.0f, glm::normalize(glm::vec3(1, 0, -1)), solid, nullptr, true, false);
    CHECK(m.pos.z == Approx(0.0f).margin(0.01f));
    CHECK(m.pos.x > 1.5f);
}
