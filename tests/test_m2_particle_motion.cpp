// A particle's step and the spline emitter's curve.
#include <catch_amalgamated.hpp>

#include "rendering/m2_particle_motion.hpp"

using namespace wowee::rendering::m2_particle;
using Catch::Approx;

TEST_CASE("Particle step: gravity's half-square term, then gravity on the velocity") {
    glm::vec3 pos(0.0f), vel(1.0f, 0.0f, 0.0f);
    StepParams p;
    p.gravity = 2.0f;
    step(pos, vel, 0.0f, 0.5f, p);
    REQUIRE(pos.x == Approx(0.5f));
    REQUIRE(pos.z == Approx(-0.25f));
    REQUIRE(vel.z == Approx(-1.0f));
}

TEST_CASE("Particle step: drag takes dt * drag of the velocity, after the move") {
    glm::vec3 pos(0.0f), vel(4.0f, 0.0f, 0.0f);
    StepParams p;
    p.drag = 0.5f;
    step(pos, vel, 0.0f, 0.5f, p);
    REQUIRE(pos.x == Approx(2.0f));
    REQUIRE(vel.x == Approx(3.0f));
    // Never more than all of it.
    p.drag = 10.0f;
    step(pos, vel, 0.0f, 0.5f, p);
    REQUIRE(vel.x == Approx(0.0f));
}

TEST_CASE("Particle step: the wind blows while the particle is younger than the wind time") {
    StepParams p;
    p.wind = glm::vec3(2.0f, 0.0f, 0.0f);
    p.windTime = 1.0f;
    glm::vec3 pos(0.0f), vel(0.0f);
    step(pos, vel, 0.5f, 0.25f, p);
    REQUIRE(vel.x == Approx(0.5f));
    REQUIRE(pos.x == Approx(0.125f));
    glm::vec3 pos2(0.0f), vel2(0.0f);
    step(pos2, vel2, 1.0f, 0.25f, p);
    REQUIRE(vel2.x == Approx(0.0f));
}

TEST_CASE("zSource: under a thousandth is unset; set, it aims away from the point above") {
    REQUIRE(zSourceValue(0.0005f) == 0.0f);
    REQUIRE(zSourceValue(-2.0f) == -2.0f);
    const glm::vec3 d = zSourceDirection(glm::vec3(3.0f, 0.0f, 0.0f), 4.0f);
    REQUIRE(d.x == Approx(0.6f));
    REQUIRE(d.z == Approx(-0.8f));
}

TEST_CASE("Spline: one segment is a cubic Bezier from end to end") {
    BezierSpline s;
    s.setPoints({{0, 0, 0}, {1, 0, 0}, {2, 0, 0}, {3, 0, 0}});
    REQUIRE(s.segmentCount() == 1);
    REQUIRE(s.position(0.0f).x == Approx(0.0f));
    REQUIRE(s.position(1.0f).x == Approx(3.0f));
    REQUIRE(s.position(0.5f).x == Approx(1.5f));
    REQUIRE(s.totalLength() == Approx(3.0f));
    REQUIRE(s.tangent(0.5f).x == Approx(3.0f));
}

TEST_CASE("Spline: two segments are walked by arc length") {
    BezierSpline s;
    // A straight segment of 1 then one of 3.
    s.setPoints({{0, 0, 0}, {1.0f / 3, 0, 0}, {2.0f / 3, 0, 0}, {1, 0, 0},
                 {2, 0, 0}, {3, 0, 0}, {4, 0, 0}});
    REQUIRE(s.segmentCount() == 2);
    REQUIRE(s.totalLength() == Approx(4.0f));
    // A quarter of the way is the end of the first segment...
    REQUIRE(s.position(0.25f).x == Approx(1.0f).margin(1e-4));
    // ...and half way is half way along the second.
    REQUIRE(s.position(0.625f).x == Approx(2.5f).margin(1e-4));
}

TEST_CASE("Emission distance: all of it to 50 yards, then down to a quarter") {
    REQUIRE(emissionDistanceFactor(0.0f) == Approx(1.0f));
    REQUIRE(emissionDistanceFactor(50.0f) == Approx(1.0f));
    REQUIRE(emissionDistanceFactor(75.0f) == Approx(0.5f));
    REQUIRE(emissionDistanceFactor(87.5f) == Approx(0.25f));
    REQUIRE(emissionDistanceFactor(500.0f) == Approx(0.25f));
}

TEST_CASE("Spline: n points make n / 3 segments; fewer than three make none") {
    BezierSpline s;
    s.setPoints({{0, 0, 0}, {1, 0, 0}});
    REQUIRE(s.empty());
    s.setPoints({{0, 0, 0}, {1, 0, 0}, {2, 0, 0}, {3, 0, 0}, {9, 9, 9}});
    REQUIRE(s.segmentCount() == 1);
    REQUIRE(s.position(1.0f).x == Approx(3.0f));
}

TEST_CASE("Spline direction: up, turned about the tangent") {
    const glm::vec3 up = splineDirection(glm::vec3(1, 0, 0), 0.0f);
    REQUIRE(up.z == Approx(1.0f));
    const glm::vec3 side = splineDirection(glm::vec3(2, 0, 0), 1.5707963f);
    REQUIRE(std::fabs(side.y) == Approx(1.0f));
    REQUIRE(side.z == Approx(0.0f).margin(1e-5));
}

TEST_CASE("Emitter frame: the quarter turn about Z") {
    // R's rows (0,1,0), (-1,0,0), (0,0,1): X to Y, Y to -X, Z kept.
    const glm::vec3 x = emitterToBone(glm::vec3(1, 0, 0));
    REQUIRE(x.x == Approx(0.0f));
    REQUIRE(x.y == Approx(1.0f));
    const glm::vec3 y = emitterToBone(glm::vec3(0, 1, 0));
    REQUIRE(y.x == Approx(-1.0f));
    REQUIRE(y.y == Approx(0.0f));
    REQUIRE(emitterToBone(glm::vec3(0, 0, 2)).z == Approx(2.0f));
}

TEST_CASE("Particle turn: the client's sine and cosine at the quarter turns") {
    const SinCos z = clientSinCos(0.0f);
    REQUIRE(z.s == Approx(0.0f).margin(1e-6));
    REQUIRE(z.c == Approx(1.0f));
    const SinCos q = clientSinCos(1.5707963f);
    REQUIRE(q.s == Approx(1.0f).margin(1e-5));
    REQUIRE(q.c == Approx(0.0f).margin(1e-5));
    const SinCos h = clientSinCos(3.1415927f);
    REQUIRE(h.c == Approx(-1.0f).margin(1e-5));
    const SinCos m = clientSinCos(-1.5707963f);
    REQUIRE(m.s == Approx(-1.0f).margin(1e-5));
    // Between, the cubic: at a sixth of a turn 1 - (6 - 4/3) / 9.
    REQUIRE(clientSinCos(1.0471976f).c == Approx(1.0f - (6.0f - 4.0f / 3.0f) / 9.0f).margin(1e-5));
}

TEST_CASE("Particle turn: none without a rate or its spread, else start plus age times rate") {
    bool turns = true;
    REQUIRE(particleSpinAngle(0.0f, 0.0f, 2.0f, 1.0f, 3.0f, false, turns) == 0.0f);
    REQUIRE_FALSE(turns);
    REQUIRE(particleSpinAngle(5.0f, 0.0f, 2.0f, 1.0f, 5.0f, false, turns) == Approx(11.0f));
    REQUIRE(turns);
    REQUIRE(particleSpinAngle(0.0f, 0.5f, 2.0f, 1.0f, 0.25f, true, turns) == Approx(-1.5f));
}

// The twinkle: a value of the client's table of randoms by the particle's place
// plus its age times the speed; the size that value times the range plus the
// minimum; not drawn while the percent is under 1 and under the value.
// Undercity's scale-4 UndeadFireLarge (min 0, max 1) drew every flame at its
// whole size and burnt the screen white (playtest T340).
TEST_CASE("Twinkle: the size is the table's value times the range plus the minimum") {
    const auto& table = twinkleTable();
    for (float v : table.v) {
        REQUIRE(v >= 0.0f);
        REQUIRE(v < 1.0f);
    }
    // UndeadFireLarge: speed 0.1, percent 1, 0..1. Over a life of a second
    // the age moves no particle to another value.
    double sumArea = 0.0;
    for (uint32_t seed = 0; seed < 128; ++seed) {
        const Twinkle young = twinkle(0.1f, 1.0f, 0.0f, 1.0f, seed, 0.0f);
        const Twinkle old = twinkle(0.1f, 1.0f, 0.0f, 1.0f, seed, 0.9f);
        REQUIRE(young.shown);
        REQUIRE(young.size == Approx(table.v[seed]));
        REQUIRE(old.size == Approx(young.size));
        sumArea += static_cast<double>(young.size) * young.size;
    }
    // A third of the area on the mean, not all of it.
    REQUIRE(sumArea / 128.0 == Approx(1.0 / 3.0).margin(0.08));
    REQUIRE(twinkleMeanArea(1.0f, 0.0f, 1.0f) == Approx(1.0f / 3.0f));
}

TEST_CASE("Twinkle: the client's defaults change nothing; a size of 0..0 draws nothing") {
    for (uint32_t seed = 0; seed < 128; seed += 17) {
        const Twinkle t = twinkle(10.0f, 1.0f, 1.0f, 1.0f, seed, 0.37f);
        REQUIRE(t.shown);
        REQUIRE(t.size == 1.0f);
    }
    REQUIRE(twinkleMeanArea(1.0f, 1.0f, 1.0f) == Approx(1.0f));
    // A fixed size other than one is that size (the table's first value,
    // times no range).
    REQUIRE(twinkle(10.0f, 1.0f, 1.625f, 1.625f, 5, 0.2f).size == Approx(1.625f));
    REQUIRE(twinkle(0.3f, 1.0f, 0.0f, 0.0f, 9, 0.5f).size == 0.0f);
    REQUIRE(twinkleMeanArea(1.0f, 0.0f, 0.0f) == 0.0f);
}

TEST_CASE("Twinkle: under a percent below 1 a particle shows only while its value is at or under it") {
    const auto& table = twinkleTable();
    int shown = 0;
    for (uint32_t seed = 0; seed < 128; ++seed) {
        const Twinkle t = twinkle(5.0f, 0.5f, 1.0f, 1.0f, seed, 0.0f);
        REQUIRE(t.shown == !(table.v[seed] > 0.5f));
        shown += t.shown ? 1 : 0;
    }
    REQUIRE(shown > 40);
    REQUIRE(shown < 88);
    // It changes with the age at the speed: 5 a second moves it one value
    // in a fifth of a second, rounded to the nearest.
    REQUIRE(twinkleIndex(3, 5.0f, 0.0f) == 3u);
    REQUIRE(twinkleIndex(3, 5.0f, 0.21f) == 4u);
    REQUIRE(twinkleIndex(127, 5.0f, 0.21f) == 0u);
    REQUIRE(twinkleMeanArea(0.5f, 1.0f, 1.0f) == Approx(0.5f));
}

TEST_CASE("Particle sphere: straight up only under the file's flag 0x100") {
    // Hellfire's ring, HellFire_Impact_Caster_Base: file flags 0x28009 -
    // 0x8000 set, 0x100 not - flies out across the ground (T671).
    REQUIRE_FALSE(sphereStraightUp(0x28009u));
    REQUIRE(sphereStraightUp(0x100u));
    REQUIRE(sphereStraightUp(0x8109u));
}

TEST_CASE("an emitter with the file's 0x8000 makes its rate at once as it turns on") {
    using wowee::rendering::m2_particle::burstEmitter;
    using wowee::rendering::m2_particle::burstStep;
    REQUIRE(burstEmitter(0x28009u));  // HellFire_Impact_Caster_Base
    REQUIRE_FALSE(burstEmitter(0x9u));
    uint8_t fired = 0;
    // Rate 0 for its first 67 ms: nothing, and still armed.
    REQUIRE(burstStep(fired, false, 0.0f) == 0);
    // Then 200: two hundred at once, and nothing in the frames after.
    REQUIRE(burstStep(fired, true, 200.0f) == 200);
    REQUIRE(burstStep(fired, true, 200.0f) == 0);
    REQUIRE(burstStep(fired, true, 200.0f) == 0);
    // Off again (the next round of its sequence), then on: another ring.
    REQUIRE(burstStep(fired, false, 0.0f) == 0);
    REQUIRE(burstStep(fired, true, 2.5f) == 2);  // ROUND to nearest even
}

TEST_CASE("a tail particle is a streak from it back along its flight") {
    // The Violet Gate's crystal (borean_corrupted_crystals_01): tail only,
    // tail length 0.5, flag 0x400 - the streak no longer than the age.
    REQUIRE(tailSeconds(0.5f, true, 0.2f) == Approx(0.2f));
    REQUIRE(tailSeconds(0.5f, true, 0.7f) == Approx(0.5f));
    REQUIRE(tailSeconds(0.5f, false, 0.2f) == Approx(0.5f));

    // Flying along +x at 2 a second for 0.5 s: the streak runs 1 back
    // along -x, a half width (0.1) either side in y.
    const glm::vec3 centre(3.0f, 4.0f, -10.0f);
    const TailQuad q = tailQuad(centre, glm::vec3(-1.0f, 0.0f, 0.0f), glm::vec2(0.1f));
    REQUIRE(q.streak);
    // The texture's left edge at the particle, its right at the streak's end.
    REQUIRE(q.corner[0].x == Approx(3.0f));
    REQUIRE(q.corner[1].x == Approx(3.0f));
    REQUIRE(q.corner[2].x == Approx(2.0f));
    REQUIRE(q.corner[3].x == Approx(2.0f));
    REQUIRE(std::fabs(q.corner[0].y - q.corner[1].y) == Approx(0.2f));
    REQUIRE(q.uv[0].x == 0.0f);
    REQUIRE(q.uv[2].x == 1.0f);

    // Too short across the view (1/36 or less): the plain quad about it.
    const TailQuad still = tailQuad(centre, glm::vec3(0.01f, 0.0f, 0.5f), glm::vec2(0.1f));
    REQUIRE_FALSE(still.streak);
    REQUIRE(still.corner[0].x == Approx(2.9f));
    REQUIRE(still.corner[0].y == Approx(4.1f));
}
