// A vehicle's aim preview (UnitMissileTrajectory_C): when it shows
// (0x006fda20), which spell's path, the path's points (0x006fcd60's param_8),
// the strip drawn through them (0x006fdfb0) and the ground texture's turn
// (0x007e4370 with the mover's facing).
#include <catch_amalgamated.hpp>

#include <cmath>
#include <vector>

#include "game/missile_trajectory.hpp"
#include "game/vehicle.hpp"
#include "game/vehicle_aim_arc.hpp"
#include "rendering/spell_target_circle.hpp"

namespace va = wowee::game::vehicle_aim_arc;
namespace mt = wowee::game::missile_trajectory;
using Catch::Approx;

namespace {
// Vehicle.dbc 509, the Salvaged Demolisher (Ulduar), in 3.3.5a 12340.
constexpr uint32_t kDemolisherFlags = 0x5f0d9677u;
constexpr va::Lingering kDemolisherLinger{1.5f, 1.5f, 1.0f};
}  // namespace

TEST_CASE("the Salvaged Demolisher's row shows the preview while pitching, turning, steering or casting",
          "[vehicle_aim_arc]") {
    REQUIRE((kDemolisherFlags & va::kShowAny) == 0x0f000000u);
    REQUIRE((kDemolisherFlags & va::kShowAlways) == 0u);
    va::Visibility v;
    va::Inputs idle;
    CHECK(v.update(kDemolisherFlags, kDemolisherLinger, idle, 1000) == 0.0f);
    va::Inputs keys;
    keys.pitchKeys = true;
    CHECK(v.update(kDemolisherFlags, kDemolisherLinger, keys, 1100) == 1.0f);
    va::Inputs asked;
    asked.pitchAsked = true;
    CHECK(v.update(kDemolisherFlags, kDemolisherLinger, asked, 1200) == 1.0f);
    va::Inputs turning;
    turning.turning = true;
    CHECK(v.update(kDemolisherFlags, kDemolisherLinger, turning, 1300) == 1.0f);
    va::Inputs mouse;
    mouse.mouseSteering = true;
    CHECK(v.update(kDemolisherFlags, kDemolisherLinger, mouse, 1400) == 1.0f);
    va::Inputs casting;
    casting.spellWithMissile = true;
    CHECK(v.update(kDemolisherFlags, kDemolisherLinger, casting, 1500) == 1.0f);
    // A row with none of the five bits has no preview at all.
    va::Visibility none;
    CHECK(none.update(0x00000677u, kDemolisherLinger, keys, 1000) == 0.0f);
    // 0x800000 shows it with nothing going on.
    va::Visibility always;
    CHECK(always.update(va::kShowAlways, kDemolisherLinger, idle, 1000) == 1.0f);
}

TEST_CASE("the preview lingers for the reason's time, held and then faded over at most 0.3 s",
          "[vehicle_aim_arc]") {
    va::Visibility v;
    va::Inputs keys;
    keys.pitchKeys = true;
    va::Inputs idle;
    idle.shownBefore = true;
    REQUIRE(v.update(kDemolisherFlags, kDemolisherLinger, keys, 10000) == 1.0f);
    // The keys let go at 10100: the lingering starts that frame.
    CHECK(v.update(kDemolisherFlags, kDemolisherLinger, idle, 10100) == 1.0f);
    // Pitch lingering 1.5 s: held 1.2 s, faded over 0.3 s.
    CHECK(v.update(kDemolisherFlags, kDemolisherLinger, idle, 11299) == 1.0f);
    CHECK(v.update(kDemolisherFlags, kDemolisherLinger, idle, 11300) == Approx(1.0f));
    CHECK(v.update(kDemolisherFlags, kDemolisherLinger, idle, 11450) == Approx(0.5f));
    CHECK(v.update(kDemolisherFlags, kDemolisherLinger, idle, 11600) == 0.0f);
    // Gone: it does not come back until a reason holds again.
    CHECK(v.update(kDemolisherFlags, kDemolisherLinger, idle, 11700) == 0.0f);

    // Turning lingers its own time; a short one fades over half of it.
    va::Visibility t;
    va::Inputs turning;
    turning.turning = true;
    const va::Lingering shortTurn{0.4f, 1.5f, 1.0f};
    REQUIRE(t.update(kDemolisherFlags, shortTurn, turning, 5000) == 1.0f);
    CHECK(t.update(kDemolisherFlags, shortTurn, idle, 5000) == 1.0f);
    CHECK(t.update(kDemolisherFlags, shortTurn, idle, 5200) == Approx(1.0f));
    CHECK(t.update(kDemolisherFlags, shortTurn, idle, 5300) == Approx(0.5f));
    CHECK(t.update(kDemolisherFlags, shortTurn, idle, 5400) == 0.0f);
}

TEST_CASE("the preview does not linger before a path was shown, nor after a cast or the always bit",
          "[vehicle_aim_arc]") {
    va::Visibility v;
    va::Inputs keys;
    keys.pitchKeys = true;
    REQUIRE(v.update(kDemolisherFlags, kDemolisherLinger, keys, 1000) == 1.0f);
    va::Inputs idle;  // shownBefore false: DAT_00ca0ab0 is 0
    CHECK(v.update(kDemolisherFlags, kDemolisherLinger, idle, 1100) == 0.0f);

    va::Visibility c;
    va::Inputs casting;
    casting.spellWithMissile = true;
    idle.shownBefore = true;
    REQUIRE(c.update(kDemolisherFlags, kDemolisherLinger, casting, 1000) == 1.0f);
    CHECK(c.update(kDemolisherFlags, kDemolisherLinger, idle, 1016) == 0.0f);
}

TEST_CASE("the preview's spell: the cast one, else the last shown, else the pet bar's first with a missile",
          "[vehicle_aim_arc]") {
    const auto exists = [](uint32_t id) { return id == 62306 || id == 62308 || id == 62490 || id == 777; };
    const auto missile = [](uint32_t id) -> uint32_t { return id == 62306 || id == 62308 ? 99u : 0u; };
    std::array<uint32_t, 10> bar{};
    bar[0] = 0x81000000u | 777;    // type 1, no missile
    bar[1] = 0xC1000000u | 62490;  // type 1, no missile
    bar[2] = 0x81000000u | 62306;  // type 1, a missile
    bar[3] = 0x81000000u | 62308;
    CHECK(va::pickSpell(62308, 62306, bar, exists, missile) == 62308u);
    CHECK(va::pickSpell(0, 62308, bar, exists, missile) == 62308u);
    CHECK(va::pickSpell(0, 0, bar, exists, missile) == 62306u);
    // A last spell that is not in Spell.dbc falls back to the bar.
    CHECK(va::pickSpell(0, 5, bar, exists, missile) == 62306u);
    // Slot types other than 1 and 8 .. 0x11 are passed over.
    std::array<uint32_t, 10> other{};
    other[0] = 0x07000000u | 62306;
    other[1] = 0x12000000u | 62306;
    other[2] = 0x48000000u | 62308;  // bits 24-29: 8
    CHECK(va::pickSpell(0, 0, other, exists, missile) == 62308u);
    CHECK(va::pickSpell(0, 0, std::array<uint32_t, 10>{}, exists, missile) == 0u);
}

TEST_CASE("the trajectory keeps each step's end and the landing place for the preview", "[vehicle_aim_arc]") {
    mt::MissileRow row;
    row.gravity = 10.0f;
    mt::Aim aim;
    aim.pitch = 0.0f;
    aim.speed = 10.0f;
    aim.launch = {0.0f, 0.0f, 10.0f};
    // The ground at z = 0.
    const mt::SegmentQuery ground = [](const glm::vec3& a, const glm::vec3& b) -> std::optional<float> {
        if (a.z >= 0.0f && b.z < 0.0f) return a.z / (a.z - b.z);
        return std::nullopt;
    };
    std::vector<glm::vec3> path;
    const auto f = mt::fly(row, aim, {0.0f, 0.0f, 5.0f}, ground, &path);
    REQUIRE(path.size() >= 2);
    // The first point is the first step's end, not the launch point.
    CHECK(path.front().x == Approx(1.0f));
    CHECK(path.front().z == Approx(10.0f - 0.05f));
    CHECK(path.back().x == Approx(f.impact.x));
    CHECK(path.back().z == Approx(0.0f).margin(1e-4));
    for (size_t i = 1; i < path.size(); ++i) CHECK(path[i].x > path[i - 1].x);

    // A path that never lands: every step's end, the last once.
    std::vector<glm::vec3> open;
    mt::MissileRow shortRow;
    shortRow.maxDuration = 0.5f;  // five steps
    (void)mt::fly(shortRow, aim, {}, ground, &open);
    CHECK(open.size() == 5u);
    CHECK(open.back().x == Approx(5.0f));

    // A launch point behind a wall: only it.
    std::vector<glm::vec3> blocked;
    (void)mt::fly(row, aim, {0.0f, 0.0f, 5.0f},
                  [](const glm::vec3&, const glm::vec3&) -> std::optional<float> { return 0.5f; }, &blocked);
    REQUIRE(blocked.size() == 1u);
    CHECK(blocked[0].z == Approx(10.0f));
}

TEST_CASE("the strip runs from the launch point through the path, across the facing", "[vehicle_aim_arc]") {
    // Vehicle.dbc 509's strip columns.
    const va::StripStyle style{1.0f, 3.0f, 0.5f, 1.6f};
    const std::vector<glm::vec3> path = {{1, 0, 0}, {2, 0, 0}, {3, 0, -1}};
    const auto v = va::strip({0, 0, 0}, path, 0.0f, style, 1.0f, 0);
    REQUIRE(v.size() == 8u);
    // Facing 0 is +x: across it is +y, half the width either side.
    CHECK(v[0].position.y == Approx(0.8f));
    CHECK(v[1].position.y == Approx(-0.8f));
    CHECK(v[6].position.x == Approx(3.0f));
    CHECK(v[6].position.z == Approx(-1.0f));
    // The launch point's pair is clear; the path's at full alpha.
    CHECK(v[0].alpha == 0.0f);
    CHECK(v[1].alpha == 0.0f);
    for (size_t i = 2; i < v.size(); ++i) CHECK(v[i].alpha == Approx(1.0f));
    // u from 1 by the repeat a point, v 0 left and 1 right.
    CHECK(v[0].uv == glm::vec2(1.0f, 0.0f));
    CHECK(v[1].uv == glm::vec2(1.0f, 1.0f));
    CHECK(v[2].uv.x == Approx(1.5f));
    CHECK(v[6].uv.x == Approx(2.5f));

    // Facing north (+y): across it is -x.
    const auto n = va::strip({0, 0, 0}, path, 1.5707964f, style, 1.0f, 0);
    CHECK(n[0].position.x == Approx(-0.8f));
    CHECK(n[0].position.y == Approx(0.0f).margin(1e-5));

    // The texture slides along at the row's speed: 3 turns a second, so
    // 1/12 s later u starts a quarter of a turn on.
    const auto later = va::strip({0, 0, 0}, path, 0.0f, style, 1.0f, 1000 / 12 + 1);
    CHECK(later[0].uv.x == Approx(0.75f).margin(0.01f));
}

TEST_CASE("the strip fades toward its far end by EndOpacity and with the preview", "[vehicle_aim_arc]") {
    // Vehicle.dbc 24's: EndOpacity 0.67.
    const va::StripStyle style{0.67f, 4.0f, 0.2f, 6.0f};
    std::vector<glm::vec3> path(4, glm::vec3(0.0f));
    const auto v = va::strip({0, 0, 0}, path, 0.0f, style, 1.0f, 0);
    // From 255 to 255 x 0.67 in four steps, the first a step in.
    const float step = (0.67f * 255.0f - 255.0f) / 4.0f;
    for (int i = 0; i < 4; ++i) {
        const float a = 255.0f + step * static_cast<float>(i + 1);
        CHECK(v[2 + i * 2].alpha == Approx(std::floor(a + 0.5f) / 255.0f));
    }
    // Half shown: everything at half.
    const auto half = va::strip({0, 0, 0}, path, 0.0f, va::StripStyle{1.0f, 0.0f, 0.0f, 1.0f}, 0.5f, 0);
    CHECK(half[2].alpha == Approx(128.0f / 255.0f));
    CHECK(va::strip({0, 0, 0}, {}, 0.0f, style, 1.0f, 0).empty());
}

TEST_CASE("the ground texture where the shot lands is turned with the mover", "[vehicle_aim_arc]") {
    namespace stc = wowee::rendering::spell_target_circle;
    const glm::vec3 place(100.0f, 50.0f, 10.0f);
    // No turn is the spell circle's quarter back.
    const auto flat = stc::projectTurned(place, 15.0f, 0.0f);
    const auto circle = stc::project(place, 15.0f);
    REQUIRE(flat);
    REQUIRE(circle);
    const auto uvAt = [](const wowee::rendering::blob_shadow::Projection& p, const glm::vec3& w) {
        return glm::vec2(glm::dot(p.uRow, glm::vec4(w, 1.0f)), glm::dot(p.vRow, glm::vec4(w, 1.0f)));
    };
    for (const glm::vec3& w : {place, place + glm::vec3(5, 0, 0), place + glm::vec3(0, -7, 0)}) {
        CHECK(uvAt(*flat, w).x == Approx(uvAt(*circle, w).x).margin(1e-5));
        CHECK(uvAt(*flat, w).y == Approx(uvAt(*circle, w).y).margin(1e-5));
    }
    // The box is +-r every way, the centre at the middle of the texture.
    CHECK(flat->boxMin == place - glm::vec3(15.0f));
    CHECK(flat->boxMax == place + glm::vec3(15.0f));
    // Facing a quarter round turns the texture with it: a yard ahead of the
    // mover reads where a yard east did at facing 0.
    const auto turned = stc::projectTurned(place, 15.0f, 1.5707964f);
    const glm::vec2 east = uvAt(*flat, place + glm::vec3(1, 0, 0));
    const glm::vec2 ahead = uvAt(*turned, place + glm::vec3(0, 1, 0));
    CHECK(ahead.x == Approx(east.x).margin(1e-5));
    CHECK(ahead.y == Approx(east.y).margin(1e-5));
    CHECK(uvAt(*turned, place).x == Approx(0.5f));
    CHECK(!stc::projectTurned(place, 0.0f, 0.0f));
}

TEST_CASE("vehicle aim: the Demolisher's aim follows the camera's pitch (0x005fbe70)", "[vehicle_aim_arc]") {
    namespace vh = wowee::game::vehicle;
    vh::VehicleRecord row;
    row.flags = kDemolisherFlags;  // 0x40000 and 0x40000000, 0x40 limits
    row.pitchMin = 0.0f;
    row.pitchMax = 1.047f;
    row.mouseLookOffsetPitch = 0.785398f;
    // Flags 0x40000 with 0x40000000: the camera turns, the aim follows.
    CHECK(vh::mouseAim(&row, 0, 0x20) == vh::MouseAim::Camera);
    // Camera level: 45 degrees, the farthest throw.
    CHECK(vh::aimFromCameraPitch(&row, 0.0f) == Approx(0.785398f));
    // Looking down 30 degrees (client pitch down positive): lower, shorter.
    CHECK(vh::aimFromCameraPitch(&row, 0.523599f) == Approx(0.261799f));
    // Looking far down: held at PitchMin; up past the limit: at PitchMax.
    CHECK(vh::aimFromCameraPitch(&row, 1.2f) == Approx(0.0f));
    CHECK(vh::aimFromCameraPitch(&row, -0.6f) == Approx(1.047f));
}

TEST_CASE("vehicle aim: which way the steering mouse aims (0x00756f00, 0x005fa790)", "[vehicle_aim_arc]") {
    namespace vh = wowee::game::vehicle;
    vh::VehicleRecord row;
    // 0x40000 alone: the mouse's up and down go to the aim, not the camera.
    row.flags = 0x40040u;
    CHECK(vh::mouseAim(&row, 0, 0) == vh::MouseAim::Direct);
    // Swimming or flying, the camera's pitch again.
    CHECK(vh::mouseAim(&row, 0x200000u, 0) == vh::MouseAim::Camera);
    CHECK(vh::mouseAim(&row, 0x2000000u, 0) == vh::MouseAim::Camera);
    // Always-pitching on the ground without 0x40000: not by the mouse.
    row.flags = 0x40u;
    CHECK(vh::mouseAim(&row, 0, 0x20) == vh::MouseAim::None);
    CHECK(vh::mouseAim(&row, 0, 0) == vh::MouseAim::Camera);
    CHECK(vh::mouseAim(nullptr, 0, 0) == vh::MouseAim::None);
    // A step down of the mouse lowers the aim, held in the limits.
    row.pitchMin = 0.0f;
    row.pitchMax = 1.0f;
    CHECK(vh::aimAfterMouseStep(&row, 0.5f, 0.1f) == Approx(0.4f));
    CHECK(vh::aimAfterMouseStep(&row, 0.05f, 0.1f) == Approx(0.0f));
}
