// The client's weather, as the client makes it (3.3.5a,
// build 12340): the density setting, how intensity becomes particles, where a
// drop, flake or grain starts and when it lands, the ground it lands on, and
// the player's movement the box leans with.
//
// The weather used to be 2000 points at most around the camera falling along
// the renderer's y axis - sideways - at a speed it made up, with zone weather
// it also made up when the server sent none.
#include <catch_amalgamated.hpp>

#include "rendering/client_weather.hpp"
#include "test_support.hpp"

#include <cmath>
#include <vector>

namespace cw = wowee::rendering::client_weather;

namespace {

// A fixed sequence, so a spawn can be followed by hand.
struct Sequence {
    std::vector<float> values;
    size_t next = 0;
    float operator()() { return values[next++ % values.size()]; }
};

// A clock that stands still: the fill budget's time is spent only where a
// test says so, however loaded the machine running it is.
double frozenClock() { return 0.0; }

cw::HeightCache flatGround(float height, int* asked = nullptr) {
    cw::HeightCache c;
    c.setClock(frozenClock);
    c.setQuery([height, asked](float, float, float) {
        if (asked) ++*asked;
        return height;
    });
    c.recenter({0.0f, 0.0f});
    return c;
}

}  // namespace

TEST_CASE("weatherDensity is a tenth, a third, two thirds or all", "[weather]") {
    CHECK(cw::densityScale(0) == Catch::Approx(0.1f));
    CHECK(cw::densityScale(1) == Catch::Approx(0.33f));
    CHECK(cw::densityScale(2) == Catch::Approx(0.66f));
    CHECK(cw::densityScale(3) == Catch::Approx(1.0f));
    CHECK(cw::kDefaultDensityLevel == 2);
}

TEST_CASE("the effects start at a quarter of the intensity", "[weather]") {
    CHECK(cw::effectStrength(0.0f) == 0.0f);
    CHECK(cw::effectStrength(0.25f) == 0.0f);
    CHECK(cw::effectStrength(1.0f) == Catch::Approx(1.0f));
    CHECK(cw::effectStrength(0.625f) == Catch::Approx(0.5f));
}

TEST_CASE("intensity eases over ten seconds for the whole range", "[weather]") {
    CHECK(cw::easedIntensity(0.0f, 1.0f, 0.0f) == 0.0f);
    CHECK(cw::easedIntensity(0.0f, 1.0f, 5.0f) == Catch::Approx(0.5f).margin(0.01f));
    CHECK(cw::easedIntensity(0.0f, 1.0f, 11.0f) == 1.0f);
    // Half the way is half the time.
    CHECK(cw::easedIntensity(0.2f, 0.7f, 5.1f) == Catch::Approx(0.7f));
}

TEST_CASE("rates, boxes and packets are the client's", "[weather]") {
    CHECK(cw::spawnRate(cw::Effect::Rain, 0.66f, 1.0f) == Catch::Approx(23100.0f));
    CHECK(cw::spawnRate(cw::Effect::Snow, 1.0f, 0.5f) == Catch::Approx(7000.0f));
    CHECK(cw::spawnRate(cw::Effect::Sand, 1.0f, 1.0f) == Catch::Approx(32000.0f));
    CHECK(cw::boxSize(cw::Effect::Rain) == glm::vec3(130.0f, 130.0f, 75.0f));
    CHECK(cw::boxSize(cw::Effect::Snow) == glm::vec3(90.0f, 90.0f, 60.0f));
    CHECK(cw::boxSize(cw::Effect::Sand) == glm::vec3(40.0f, 40.0f, 25.0f));
    CHECK(cw::kPacketSize == 6144u);
    // A frame counts for a sixtieth at most, and under one makes nothing.
    CHECK(cw::spawnCount(1.0f / 60.0f, 23100.0f) == 385);
    CHECK(cw::spawnCount(0.1f, 23100.0f) == 385);
    CHECK(cw::spawnCount(1.0f / 60.0f, 50.0f) == 0);
}

TEST_CASE("the client's own rotations", "[weather]") {
    // (1, 0) turned by 90 degrees goes to (0, -1).
    const glm::vec3 t = cw::yawRotation(1.5707964f).apply({1.0f, 0.0f, 0.0f});
    CHECK(t.x == Catch::Approx(0.0f).margin(1e-6));
    CHECK(t.y == Catch::Approx(-1.0f));
    // Standing still leans nothing.
    const glm::vec3 up = cw::leanForWind({0.3f, 0.0f}).apply({0.0f, 0.0f, 10.0f});
    CHECK(up.z == Catch::Approx(10.0f));
    // Running along +x at 18 yards a second leans the top of the box 65
    // degrees toward where the player is going.
    const glm::vec3 lean = cw::leanForWind({0.0f, 18.0f}).apply({0.0f, 0.0f, 1.0f});
    CHECK(std::acos(lean.z) == Catch::Approx(1.134464f).margin(1e-4));
    CHECK(lean.x > 0.8f);
    CHECK(std::abs(lean.y) < 1e-4f);
}

TEST_CASE("a rain drop starts at the top of the box and ends on the ground", "[weather]") {
    cw::HeightCache ground = flatGround(-10.0f);
    cw::SpawnContext ctx;
    ctx.strength = 1.0f;
    // Box centre, straight down: no spread, no horizontal speed variation.
    Sequence rnd{{0.5f, 0.5f, 0.5f, 0.5f, 0.5f}};
    const cw::Particle p = cw::spawnRain(std::ref(rnd), ctx, ground, 2.0f);
    // -28 - 4 - 2 * 0.5 yards a second down.
    CHECK(p.velocity.z == Catch::Approx(-33.0f));
    // 9.5 yards a second along -x (the angle is -1.57).
    CHECK(p.velocity.x == Catch::Approx(-9.5f).margin(0.01f));
    // Half the box's height above the camera, back along its path - near
    // enough: the start is worked back from the ground the trace found, which
    // is a cell's sample rather than a point on the path.
    const float half = 37.5f / 33.0f;
    CHECK(p.position.z == Catch::Approx(37.5f).margin(0.5f));
    CHECK(p.position.x == Catch::Approx(9.5f * half).margin(1.0f));
    CHECK(p.start == 2.0f);
    // It falls 47.5 yards to the ground.
    const float landing = p.position.z + p.velocity.z * (p.end - p.start);
    CHECK(landing == Catch::Approx(-10.0f).margin(0.6f));
    REQUIRE(cw::splashes(p, false));
    const cw::Splash s = cw::splashOf(p);
    CHECK(s.position.z == Catch::Approx(-10.0f).margin(0.6f));
    CHECK(s.end - s.start == Catch::Approx(0.25f));
    CHECK(cw::rainGone(p) == Catch::Approx(p.end + 2.0f / 33.0f));
}

TEST_CASE("a drop with no ground within reach is never drawn", "[weather]") {
    cw::HeightCache ground = flatGround(-500.0f);
    cw::SpawnContext ctx;
    ctx.strength = 1.0f;
    Sequence rnd{{0.5f}};
    const cw::Particle p = cw::spawnRain(std::ref(rnd), ctx, ground, 2.0f);
    CHECK(p.start == 0.0f);
    CHECK(p.end == 0.0f);
    CHECK_FALSE(cw::splashes(p, false));
}

TEST_CASE("riding, a drop ends at the box's floor without a splash", "[weather]") {
    cw::HeightCache ground = flatGround(-500.0f);
    cw::SpawnContext ctx;
    ctx.strength = 1.0f;
    ctx.riding = true;
    Sequence rnd{{0.5f}};
    const cw::Particle p = cw::spawnRain(std::ref(rnd), ctx, ground, 1.0f);
    const float landing = p.position.z + p.velocity.z * (p.end - p.start);
    CHECK(landing == Catch::Approx(-37.5f).margin(0.05f));
    CHECK_FALSE(cw::splashes(p, true));
}

TEST_CASE("a dead flake ends a quarter second before it starts", "[weather]") {
    cw::HeightCache ground = flatGround(100.0f);
    cw::SpawnContext ctx;
    ctx.strength = 0.5f;
    Sequence rnd{{0.5f}};
    const cw::Particle p = cw::spawnSnow(std::ref(rnd), ctx, ground, 3.0f);
    CHECK(p.start == 0.0f);
    CHECK(p.end == -0.25f);
}

TEST_CASE("snow falls slowly and lands", "[weather]") {
    cw::HeightCache ground = flatGround(-5.0f);
    cw::SpawnContext ctx;
    ctx.strength = 1.0f;
    Sequence rnd{{0.5f}};
    const cw::Particle p = cw::spawnSnow(std::ref(rnd), ctx, ground, 0.0f);
    CHECK(p.velocity.z == Catch::Approx(-2.0f - 3.5f - 0.5f));
    CHECK(p.position.z == Catch::Approx(30.0f).margin(0.5f));
    const float landing = p.position.z + p.velocity.z * (p.end - p.start);
    CHECK(landing == Catch::Approx(-5.0f).margin(0.6f));
    CHECK(cw::snowGone(p) == Catch::Approx(p.end + 0.25f));
}

TEST_CASE("sand blows in from the far side for about three seconds", "[weather]") {
    cw::HeightCache ground = flatGround(-100.0f);
    cw::SpawnContext ctx;
    Sequence rnd{{0.5f}};
    const cw::Particle p = cw::spawnSand(std::ref(rnd), ctx, ground, 1.0f);
    CHECK(p.position.x == Catch::Approx((0.5f * 0.15f + 0.85f) * 40.0f));
    CHECK(p.velocity.x == Catch::Approx(-18.666666f).margin(0.02f));
    CHECK(p.velocity.z == Catch::Approx(0.8333333f));
    CHECK(p.end - p.start == Catch::Approx(3.2f).margin(0.01f));
}

TEST_CASE("the ground is asked once a cell and only near the camera", "[weather]") {
    int asked = 0;
    cw::HeightCache ground = flatGround(0.0f, &asked);
    CHECK(ground.heightAt({1.0f, 1.0f, 5.0f}) == 0.0f);
    CHECK(ground.heightAt({0.5f, 0.9f, 9.0f}) == 0.0f);
    CHECK(asked == 1);
    // Two blocks either side of the camera's.
    CHECK(ground.heightAt({-60.0f, 0.0f, 0.0f}) == 0.0f);
    CHECK(ground.heightAt({-70.0f, 0.0f, 0.0f}) == std::numeric_limits<float>::max());
    CHECK(ground.heightAt({99.0f, 0.0f, 0.0f}) == 0.0f);
    CHECK(ground.heightAt({101.0f, 0.0f, 0.0f}) == std::numeric_limits<float>::max());
    // A step to the next block keeps what is still in the window.
    const size_t before = ground.cachedCells();
    ground.recenter({34.0f, 0.0f});
    CHECK(ground.cachedCells() == before - 1);
}

TEST_CASE("the cells a frame asks of the world are counted against its budget", "[weather]") {
    int asked = 0;
    cw::HeightCache c = flatGround(10.0f, &asked);
    constexpr float cs = cw::HeightCache::kCellSize;
    const auto centre = [&](size_t x, size_t y) {
        return glm::vec3((static_cast<float>(x) + 0.5f) * cs, (static_cast<float>(y) + 0.5f) * cs, 50.0f);
    };
    c.startFrame();
    CHECK(c.filledThisFrame() == 0);
    for (size_t i = 0; i + 1 < cw::HeightCache::kFillsPerFrame; ++i) c.heightAt(centre(i % 50, i / 50));
    CHECK(c.filledThisFrame() == cw::HeightCache::kFillsPerFrame - 1);
    CHECK_FALSE(c.fillBudgetSpent());
    // A cell already known costs nothing.
    c.heightAt(centre(0, 0));
    CHECK_FALSE(c.fillBudgetSpent());
    c.heightAt(centre(0, 40));
    CHECK(c.fillBudgetSpent());
    CHECK(asked == static_cast<int>(cw::HeightCache::kFillsPerFrame));
    // The next frame starts afresh, its cells still known.
    c.startFrame();
    CHECK_FALSE(c.fillBudgetSpent());
    c.heightAt(centre(0, 0));
    CHECK(c.filledThisFrame() == 0);
}

TEST_CASE("slow cells spend the frame's budget by their time", "[weather]") {
    // A query that takes a millisecond on the cache's clock: the budget's two
    // are gone in two cells, long before the count is.
    double clock = 0.0;
    cw::HeightCache c;
    c.setClock([&clock] { return clock; });
    c.setQuery([&clock](float, float, float z) {
        clock += 0.001;
        return z - 1.0f;
    });
    c.recenter({0.0f, 0.0f});
    c.startFrame();
    size_t asked = 0;
    while (!c.fillBudgetSpent() && asked < 100) {
        c.heightAt({(static_cast<float>(asked) + 0.5f) * cw::HeightCache::kCellSize, 0.5f, 10.0f});
        ++asked;
    }
    CHECK(asked == 2);
    CHECK(c.fillSecondsThisFrame() >= cw::HeightCache::kFillSecondsPerFrame);
    c.startFrame();
    CHECK_FALSE(c.fillBudgetSpent());
    CHECK(c.fillSecondsThisFrame() == 0.0);
}

TEST_CASE("a trace stops at the first surface above it", "[weather]") {
    cw::HeightCache c;
    c.setClock(frozenClock);
    // A wall from x = 10 on.
    c.setQuery([](float x, float, float z) { return x >= 10.0f ? 50.0f : z - 200.0f; });
    c.recenter({0.0f, 0.0f});
    glm::vec3 hit;
    REQUIRE(c.trace({0.0f, 0.0f, 20.0f}, {20.0f, 0.0f, 0.0f}, hit));
    CHECK(hit.x >= 9.0f);
    CHECK(hit.x <= 11.0f);
    CHECK(hit.z == 50.0f);
    // Nothing in the way: false, and the end.
    REQUIRE_FALSE(c.trace({0.0f, 0.0f, 20.0f}, {5.0f, 0.0f, 0.0f}, hit));
    CHECK(hit == glm::vec3(5.0f, 0.0f, 0.0f));
}

// Not the client's (its world is there when asked): ours streams in after the
// camera arrives. A drop over ground not known yet used to take the terrain,
// or nothing, and keep it cached - and fell through the roof of a house that
// came a moment later, for as long as the camera stayed.
TEST_CASE("no drop falls where the ground is not known yet", "[weather]") {
    bool arrived = false;
    int asked = 0;
    cw::HeightCache ground;
    ground.setClock(frozenClock);
    // A roof at 20 over a floor at 0, once the world is there.
    ground.setQuery([&](float, float, float) -> std::optional<float> {
        ++asked;
        if (!arrived) return std::nullopt;
        return 20.0f;
    });
    ground.recenter({0.0f, 0.0f});
    cw::SpawnContext ctx;
    ctx.strength = 1.0f;
    Sequence rnd{{0.5f}};

    ground.startFrame();
    const cw::Particle before = cw::spawnRain(std::ref(rnd), ctx, ground, 2.0f);
    CHECK(before.start == 0.0f);
    CHECK(before.end == 0.0f);
    CHECK_FALSE(cw::splashes(before, false));
    // Nothing kept: the cell is asked again, and counted as unknown.
    CHECK(ground.cachedCells() == 0);
    CHECK(ground.unknownThisFrame() >= 1);
    CHECK(ground.filledThisFrame() == 0);
    CHECK(ground.heightAt({0.0f, 0.0f, 50.0f}) == cw::HeightCache::kUnknown);

    // Nor riding, nor snow, nor sand, nor a mist sheet.
    cw::SpawnContext riding = ctx;
    riding.riding = true;
    CHECK(cw::spawnRain(std::ref(rnd), riding, ground, 2.0f).end == 0.0f);
    const cw::Particle flake = cw::spawnSnow(std::ref(rnd), ctx, ground, 2.0f);
    CHECK(flake.end < flake.start);
    const cw::Particle grain = cw::spawnSand(std::ref(rnd), ctx, ground, 2.0f);
    CHECK(grain.end == grain.start);
    const cw::Mist sheet = cw::spawnMist(std::ref(rnd), cw::mistSpec(cw::Effect::Rain), ctx, ground, 2.0f);
    CHECK_FALSE(sheet.live());

    // The world arrives: the same drop stops on the roof.
    arrived = true;
    const cw::Particle after = cw::spawnRain(std::ref(rnd), ctx, ground, 2.0f);
    REQUIRE(after.end > after.start);
    const float landing = after.position.z + after.velocity.z * (after.end - after.start);
    CHECK(landing == Catch::Approx(20.0f).margin(0.6f));
    CHECK(ground.cachedCells() > 0);
}

TEST_CASE("a trace that meets ground not known yet makes no drop", "[weather]") {
    cw::HeightCache c;
    c.setClock(frozenClock);
    // Known up to x = 10, not yet past it.
    c.setQuery([](float x, float, float z) -> std::optional<float> {
        if (x >= 10.0f) return std::nullopt;
        return z - 200.0f;
    });
    c.recenter({0.0f, 0.0f});
    glm::vec3 hit;
    REQUIRE_FALSE(c.trace({0.0f, 0.0f, 20.0f}, {20.0f, 0.0f, 0.0f}, hit));
    CHECK(hit == glm::vec3(0.0f, 0.0f, 20.0f));

    // A drop that starts over known ground but drifts over ground not known
    // yet before it lands is not made either. Ground at -30 for x >= 0; the
    // drop starts near x = 10.8 and drifts along -x at 9.5 yards a second,
    // crossing x = 0 at about z = 0, well above the ground.
    bool known = false;
    cw::HeightCache g;
    g.setClock(frozenClock);
    g.setQuery([&](float x, float, float) -> std::optional<float> {
        if (x < 0.0f && !known) return std::nullopt;
        return -30.0f;
    });
    g.recenter({0.0f, 0.0f});
    cw::SpawnContext ctx;
    ctx.strength = 1.0f;
    Sequence rnd{{0.5f}};
    const cw::Particle p = cw::spawnRain(std::ref(rnd), ctx, g, 2.0f);
    CHECK(p.start == 0.0f);
    CHECK(p.end == 0.0f);
    // Once known, the same drop lands.
    known = true;
    const cw::Particle q = cw::spawnRain(std::ref(rnd), ctx, g, 2.0f);
    REQUIRE(q.end > q.start);
    CHECK(q.position.z + q.velocity.z * (q.end - q.start) == Catch::Approx(-30.0f).margin(0.6f));
}

TEST_CASE("cells under what came or went are asked again", "[weather]") {
    float roof = -1000.0f;  // nothing yet
    int asked = 0;
    cw::HeightCache c;
    c.setClock(frozenClock);
    c.setQuery([&](float, float, float z) -> std::optional<float> {
        ++asked;
        return roof > -999.0f ? roof : z - 200.0f;
    });
    c.recenter({0.0f, 0.0f});
    CHECK(c.heightAt({5.0f, 5.0f, 30.0f}) == Catch::Approx(-170.0f));
    CHECK(c.heightAt({40.0f, 40.0f, 30.0f}) == Catch::Approx(-170.0f));
    CHECK(asked == 2);
    // A house comes over (0..10, 0..10).
    roof = 20.0f;
    CHECK(c.heightAt({5.0f, 5.0f, 30.0f}) == Catch::Approx(-170.0f));  // still the old one
    c.forget({0.0f, 0.0f}, {10.0f, 10.0f});
    CHECK(c.heightAt({5.0f, 5.0f, 30.0f}) == Catch::Approx(20.0f));
    CHECK(asked == 3);
    // A cell outside it is kept.
    CHECK(c.heightAt({40.0f, 40.0f, 30.0f}) == Catch::Approx(-170.0f));
    CHECK(asked == 3);
    // Far outside the window: nothing to do.
    c.forget({5000.0f, 5000.0f}, {5100.0f, 5100.0f});
    CHECK(c.cachedCells() == 2);
}

TEST_CASE("the player's velocity is the last 150 ms of moves", "[weather]") {
    cw::VelocityWindow w;
    for (int i = 0; i < 20; ++i) w.add({0.07f, 0.0f, 0.0f}, 10);
    // The newest 15 moves make 150 ms: 1.05 yards over 0.151 seconds.
    CHECK(w.velocity().x == Catch::Approx(1.05f / 0.151f));
    const cw::Wind wind = cw::windFor(w.velocity(), 2.0f);
    CHECK(wind.angle == Catch::Approx(0.0f));
    CHECK(wind.speed == Catch::Approx(1.05f / 0.151f));
    // Slower than a yard a second: the way the player faces.
    CHECK(cw::windFor({0.5f, 0.0f, 0.0f}, 2.0f).angle == 2.0f);
    // Going -y wraps to the positive side.
    CHECK(cw::windFor({0.0f, -5.0f, 0.0f}, 0.0f).angle == Catch::Approx(4.712389f));
}

TEST_CASE("a row with no texture takes the effect's own", "[weather]") {
    CHECK(std::string(cw::defaultTexture(cw::Effect::Rain)) == "textures\\Weather\\RainDrop01.blp");
    CHECK(std::string(cw::defaultTexture(cw::Effect::Snow)) == "textures\\Weather\\SnowFlake01.blp");
    CHECK(std::string(cw::defaultTexture(cw::Effect::Sand)).empty());
}

TEST_CASE("mist is made past half strength for rain and snow", "[weather]") {
    CHECK(cw::mistRate(cw::Effect::Rain, 1.0f, 0.5f) == 0.0f);
    CHECK(cw::mistRate(cw::Effect::Rain, 1.0f, 1.0f) == Catch::Approx(38.0f));
    CHECK(cw::mistRate(cw::Effect::Snow, 0.66f, 1.0f) == Catch::Approx(48.0f * 0.66f));
    CHECK(cw::mistRate(cw::Effect::Sand, 1.0f, 0.5f) == Catch::Approx(32.0f));
}

TEST_CASE("a mist sheet sits on the ground and climbs over it", "[weather]") {
    cw::HeightCache ground = flatGround(-3.0f);
    cw::SpawnContext ctx;
    Sequence rnd{{0.5f}};
    cw::Mist m = cw::spawnMist(std::ref(rnd), cw::mistSpec(cw::Effect::Rain), ctx, ground, 10.0f);
    REQUIRE(m.live());
    // Six yards above the higher of the ground and where it was put, which
    // is a second and a half back along its path: half a yard down.
    CHECK(m.position.z == Catch::Approx(5.5f));
    CHECK(m.end - m.start == Catch::Approx(2.7f));
    // 5 yards a second for 2.7 seconds, a cell a step.
    CHECK(m.steps == static_cast<int>(std::lround(5.0f * 2.7f / 1.0416666f)));
    CHECK(m.velocity.z == Catch::Approx(0.33333334f));
    cw::stepMist(m, 10.0f, 10.1f);
    CHECK(m.position.z == Catch::Approx(5.5f + 0.033333f).margin(1e-4));
}

TEST_CASE("a mist sheet reads the ground between the steps it is between", "[weather]") {
    // Four steps over four seconds; 1.6 s in it is 0.4 of the way, between
    // steps 1 and 2, whose ground is the same: held at 6 above 10.
    cw::Mist m;
    m.start = 0.0f;
    m.end = 4.0f;
    m.steps = 4;
    m.ground[0] = 0.0f;
    m.ground[1] = 10.0f;
    m.ground[2] = 10.0f;
    m.ground[3] = 30.0f;
    m.position = {0.0f, 0.0f, 15.0f};
    cw::stepMist(m, 1.6f, 1.8f);
    CHECK(m.position.z == Catch::Approx(16.0f));
    CHECK(m.rise == Catch::Approx(1.6666666f));
    // At 0 s it is at step 0, not half a step back.
    cw::Mist first = m;
    first.position = {0.0f, 0.0f, 0.0f};
    first.rise = 0.0f;
    cw::stepMist(first, 0.0f, 0.1f);
    CHECK(first.position.z == Catch::Approx(3.0f));
}

TEST_CASE("a mist sheet fades in, out, and near the camera", "[weather]") {
    cw::Mist m;
    m.start = 1.0f;
    m.end = 3.7f;
    CHECK(cw::mistAlpha(m, 1.0f, 50.0f) == 0.0f);
    CHECK(cw::mistAlpha(m, 1.2f, 50.0f) == Catch::Approx(0.5f));
    CHECK(cw::mistAlpha(m, 2.0f, 50.0f) == Catch::Approx(1.0f));
    CHECK(cw::mistAlpha(m, 3.5f, 50.0f) == Catch::Approx(0.5f));
    CHECK(cw::mistAlpha(m, 2.0f, 6.0f) == 0.0f);
    CHECK(cw::mistAlpha(m, 2.0f, 12.0f) == Catch::Approx(0.5f));
}

TEST_CASE("the weather's light is its intensity, held to 0.25, times the row's +0xc",
          "[weather]") {
    // Out of clear weather the row's light applies at once and the intensity
    // eases in over ten seconds per 0.25.
    cw::WeatherLight w;
    CHECK(w.value(0.0) == 0.0f);
    w.set(cw::Effect::Rain, 0.8f, 0.6f, false, cw::Effect::None, 100.0);
    CHECK(w.intensityTo == Catch::Approx(0.25f));
    CHECK(w.value(100.0) == Catch::Approx(0.0f));
    CHECK(w.value(105.0) == Catch::Approx(0.125f * 0.6f).epsilon(1e-3));
    CHECK(w.value(200.0) == Catch::Approx(0.25f * 0.6f));
    // A new row eases its light over five seconds per 0.25 it moves.
    w.set(cw::Effect::Rain, 0.8f, 1.0f, false, cw::Effect::Rain, 200.0);
    CHECK(w.value(200.0) == Catch::Approx(0.25f * 0.6f));
    CHECK(w.value(204.0) == Catch::Approx(0.25f * 0.8f).epsilon(1e-3));
    CHECK(w.value(300.0) == Catch::Approx(0.25f));
    // Into clear weather the light stays the old row's; the intensity falls.
    w.set(cw::Effect::None, 0.0f, 1.0f, false, cw::Effect::Rain, 300.0);
    CHECK(w.lightTo == Catch::Approx(1.0f));
    CHECK(w.value(305.0) == Catch::Approx(0.125f).epsilon(2e-3));
    // Abrupt: at once.
    w.set(cw::Effect::Snow, 0.1f, 0.5f, true, cw::Effect::None, 400.0);
    CHECK(w.value(400.0) == Catch::Approx(0.05f));
}

TEST_CASE("a cell's ground is the terrain wherever it stands, the rest within 200 yards",
          "[weather]") {
    // The hill over a cave, 260 yards above where a drop asks from inside it.
    cw::GroundAnswer cave{.askZ = 0.0f};
    cave.terrain(260.0f);
    cave.inSegment(-2.0f);  // the cave's floor
    CHECK(cave.result() == Catch::Approx(260.0f));
    // A roof within the segment over the floor it stands on.
    cw::GroundAnswer house{.askZ = 30.0f};
    house.terrain(0.0f);
    house.inSegment(12.0f);
    CHECK(house.result() == Catch::Approx(12.0f));
    // Something past the segment's 200 yards is not met; the terrain is.
    cw::GroundAnswer far{.askZ = 0.0f};
    far.inSegment(250.0f);
    CHECK_FALSE(far.any());
    CHECK(far.result() == Catch::Approx(-200.0f));
    far.terrain(-450.0f);
    CHECK(far.result() == Catch::Approx(-450.0f));
    // A hole in the terrain gives none.
    cw::GroundAnswer hole{.askZ = 5.0f};
    hole.terrain(std::nullopt);
    CHECK(hole.result() == Catch::Approx(-195.0f));
}

TEST_CASE("no rain falls in a cave: its hill is the drops' ground, not an indoors test", "[weather]") {
    // The camera in a cave 40 yards under the hill's surface: every cell's
    // ground is the hill (the terrain counts however high), so a drop that
    // would start at the top of the box, inside the hill, is never made.
    cw::HeightCache ground;
    ground.setClock(frozenClock);
    ground.setQuery([](float, float, float z) {
        cw::GroundAnswer a{.askZ = z};
        a.terrain(80.0f);    // the hill's top over the cave
        a.inSegment(-1.0f);  // the cave's floor under the camera
        return a.result();
    });
    ground.recenter({0.0f, 0.0f});
    cw::SpawnContext ctx;
    ctx.strength = 1.0f;
    Sequence rnd{{0.5f, 0.5f, 0.5f, 0.5f, 0.5f}};
    const cw::Particle p = cw::spawnRain(std::ref(rnd), ctx, ground, 2.0f);
    CHECK(p.start == 0.0f);
    CHECK(p.end == 0.0f);
    CHECK_FALSE(cw::splashes(p, false));
}

TEST_CASE("the weather clears at once when the world is left", "[weather]") {
    // A storm at full light, then the clear weather the world's end hands it
    // (row 0, nothing, abruptly): the storm light is gone that frame.
    cw::WeatherLight light;
    light.set(cw::Effect::Rain, 1.0f, 1.0f, true, cw::Effect::None, 0.0);
    CHECK(light.value(20.0) > 0.2f);
    light.set(cw::Effect::None, 0.0f, 1.0f, true, cw::Effect::Rain, 20.0);
    CHECK(light.value(20.0) == 0.0f);
    // Every SMSG_NEW_WORLD and the logout reach GameHandler::onLeaveWorld,
    // which hands the renderer that clear weather as a change of its own.
    const std::string handler = wowee::test::slurp("src/game/game_handler.cpp");
    const size_t at = handler.find("void GameHandler::onLeaveWorld(bool worldport) {");
    REQUIRE(at != std::string::npos);
    const std::string body = handler.substr(at, handler.find("\n}", at) - at);
    CHECK(body.find("weatherType_ = 0;") != std::string::npos);
    CHECK(body.find("weatherIntensity_ = 0.0f;") != std::string::npos);
    CHECK(body.find("weatherAbrupt_ = true;") != std::string::npos);
    CHECK(body.find("++weatherSerial_;") != std::string::npos);
}
