// Casting at a place on the ground: the cast packet's destination targets
// (0x009ab8b0), the circle's radius (0x008019c0, 0x004f66c0, 0x004f8a40) and
// when a spell waits for a place (0x0080c790).
#include <catch_amalgamated.hpp>

#include "test_support.hpp"
#include "core/application.hpp"
#include "game/ground_target.hpp"
#include "game/spell_mods.hpp"
#include "game/world_packets.hpp"
#include "rendering/spell_target_circle.hpp"

#include <cstring>
#include <string>

namespace wowee {
namespace core {
Application* Application::instance = nullptr;
}
}

using namespace wowee::game;
namespace gt = wowee::game::ground_target;

namespace {
float readF32(const std::vector<uint8_t>& b, size_t at) {
    float f;
    std::memcpy(&f, b.data() + at, 4);
    return f;
}
}  // namespace

TEST_CASE("CMSG_CAST_SPELL carries the destination as the client writes it", "[ground_target][packet]") {
    auto p = CastSpellPacket::buildDestination(10, 1.5f, -2.25f, 30.0f, 7);
    const auto& b = p.getData();
    REQUIRE(b.size() == 1 + 4 + 1 + 4 + 1 + 12);
    CHECK(b[0] == 7);                                // cast count
    CHECK(wowee::test::readU32(b, 1) == 10u);        // spell
    CHECK(b[5] == 0);                                // cast flags
    CHECK(wowee::test::readU32(b, 6) == 0x40u);      // TARGET_FLAG_DEST_LOCATION only
    CHECK(b[10] == 0);                               // no transport: an empty packed guid
    CHECK(readF32(b, 11) == 1.5f);
    CHECK(readF32(b, 15) == -2.25f);
    CHECK(readF32(b, 19) == 30.0f);
}

TEST_CASE("which spells wait for a place", "[ground_target]") {
    CHECK(gt::wantsLocation(gt::requiredTargets(0x40, 16, false)));   // Blizzard, Flamestrike
    CHECK(gt::wantsLocation(gt::requiredTargets(0x20, 0, false)));
    CHECK_FALSE(gt::wantsLocation(gt::requiredTargets(0x0, 22, false)));  // Consecration: at the caster
    CHECK_FALSE(gt::wantsLocation(gt::requiredTargets(0x2, 6, false)));
    CHECK_FALSE(gt::wantsLocation(gt::requiredTargets(0x40, 89, true)));  // a trajectory picks it
    CHECK(gt::locationFilledByClick(0x60) == 0x20);
    CHECK(gt::locationFilledByClick(0x40) == 0x40);
}

TEST_CASE("the circle's radius", "[ground_target]") {
    const float r[2] = {8.0f, 10.0f};
    const float none[2] = {0.0f, 0.0f};
    CHECK(gt::spellRadius(r, none, 80) == 10.0f);
    const float per[2] = {0.5f, 0.0f};
    CHECK(gt::spellRadius(r, per, 10) == 13.0f);
    // Held to 20 where the place is good, the small circle elsewhere or
    // for a spell with no area.
    CHECK(gt::circleRadius(gt::Placement::Acceptable, 8.0f) == 8.0f);
    CHECK(gt::circleRadius(gt::Placement::Acceptable, 30.0f) == 20.0f);
    CHECK(gt::circleRadius(gt::Placement::Acceptable, 0.0f) == Catch::Approx(1.3888888f));
    CHECK(gt::circleRadius(gt::Placement::Unacceptable, 8.0f) == Catch::Approx(1.3888888f));
}

TEST_CASE("the place against the spell's range", "[ground_target]") {
    CHECK(gt::placement(30.0f * 30.0f, 0.0f, 30.0f) == gt::Placement::Acceptable);
    CHECK(gt::placement(31.0f * 31.0f, 0.0f, 30.0f) == gt::Placement::Unacceptable);
    CHECK(gt::placement(4.0f, 5.0f, 30.0f) == gt::Placement::Unacceptable);
    CHECK(gt::placement(121.0f * 121.0f, 0.0f, 30.0f) == gt::Placement::TooFar);
    CHECK(std::string(gt::cursorFor(gt::Placement::Acceptable)) == "Interface\\Cursor\\Cast.blp");
    CHECK(std::string(gt::cursorFor(gt::Placement::TooFar)) == "Interface\\Cursor\\UnableCast.blp");
}

TEST_CASE("the circle's box is +-r across and +-2 up", "[ground_target]") {
    const auto p = wowee::rendering::spell_target_circle::project(glm::vec3(10.0f, 20.0f, 5.0f), 8.0f);
    REQUIRE(p);
    CHECK(p->boxMin == glm::vec3(2.0f, 12.0f, 3.0f));
    CHECK(p->boxMax == glm::vec3(18.0f, 28.0f, 7.0f));
    const glm::vec4 centre(10.0f, 20.0f, 5.0f, 1.0f);
    CHECK(glm::dot(p->uRow, centre) == Catch::Approx(0.5f));
    CHECK(glm::dot(p->vRow, centre) == Catch::Approx(0.5f));
    CHECK(glm::dot(p->hRow, centre) == Catch::Approx(0.5f));
    CHECK(glm::dot(p->hRow, glm::vec4(10.0f, 20.0f, 7.0f, 1.0f)) == Catch::Approx(1.0f));
}

// T587: the circle's second pass lays it on the liquids in its box (0x004f8a40
// -> 0x007e4370 with 0x20000), cell by cell on the terrain's grid.
TEST_CASE("the circle is laid on the liquid's surface in its box", "[ground_target]") {
    namespace stc = wowee::rendering::spell_target_circle;
    // A grid of 4-yard cells counted down from 100; water at 5.0 where x < 92.
    const auto levelAt = [](float x, float, float zLo, float zHi) -> std::optional<float> {
        if (x >= 92.0f || 5.0f < zLo || 5.0f > zHi) return std::nullopt;
        return 5.0f;
    };
    std::vector<glm::vec3> out;
    // Box x 85..95 (cells 84-88, 88-92, 92-96), y 85..87 (cell 84-88).
    stc::gatherLiquid(glm::vec3(85.0f, 85.0f, 3.0f), glm::vec3(95.0f, 87.0f, 7.0f), 4.0f, 100.0f, levelAt, out);
    REQUIRE(out.size() == 2 * 6);  // two watered cells, two triangles each
    for (const auto& v : out) {
        CHECK(v.z == 5.0f);
        CHECK(v.x <= 92.0f);
    }
    // The surface above the box's height is not laid.
    out.clear();
    stc::gatherLiquid(glm::vec3(85.0f, 85.0f, -3.0f), glm::vec3(95.0f, 87.0f, 1.0f), 4.0f, 100.0f, levelAt, out);
    CHECK(out.empty());
}

TEST_CASE("a place on a transport names it before the place", "[ground_target][packet]") {
    auto p = CastSpellPacket::buildDestination(10, 1.0f, 2.0f, 3.0f, 1, 0x1FC0000000000005ull);
    const auto& b = p.getData();
    // Packed guid: a mask with bytes 0, 6 and 7, then 0x05, 0xC0 and 0x1F.
    REQUIRE(b.size() == 1 + 4 + 1 + 4 + 4 + 12);
    CHECK(b[10] == 0xC1);
    CHECK(b[11] == 0x05);
    CHECK(b[12] == 0xC0);
    CHECK(b[13] == 0x1F);
    CHECK(readF32(b, 14) == 1.0f);
}

TEST_CASE("the trajectory missile spares the destination only with its flag", "[ground_target]") {
    CHECK(gt::requiredTargets(0x40, 89, true) == 0);
    CHECK(gt::requiredTargets(0x40, 89, false) == 0x40);
    CHECK(gt::requiredTargets(0x40, 18, true) == 0x40);
}

TEST_CASE("the first ImplicitTargetA adds and takes targets (0x0080c790)", "[ground_target]") {
    CHECK(gt::requiredTargets(0x0, 1, false) == 0);
    CHECK(gt::requiredTargets(0x402, 1, false) == 0x2);
    CHECK(gt::requiredTargets(0x8000, 5, false) == 0);
    CHECK(gt::requiredTargets(0x0, 6, false) == 0x80);
    CHECK(gt::requiredTargets(0x0, 21, false) == 0x100);
    CHECK(gt::requiredTargets(0x0, 23, false) == 0x800);
    CHECK(gt::requiredTargets(0x0, 25, false) == 0x2);
    CHECK(gt::requiredTargets(0x0, 70, false) == 0x2);
    CHECK(gt::requiredTargets(0x0, 26, false) == 0x4000);
    CHECK(gt::requiredTargets(0x0, 35, false) == 0x8);
    CHECK(gt::requiredTargets(0x0, 57, false) == 0x4);
    CHECK(gt::requiredTargets(0x0, 90, false) == 0x10000);
    CHECK(gt::requiredTargets(0x0, 22, false) == 0);
    CHECK(gt::takesNoUnit(16));
    CHECK_FALSE(gt::takesNoUnit(6));
}

TEST_CASE("spell modifiers as 0x007fd970 sums and applies them", "[ground_target][spell_mods]") {
    namespace sm = wowee::game::spell_mods;
    const uint32_t flags[3] = {0x1u, 0x0u, 0x2u};  // bits 0 and 65
    auto table = [](uint8_t bit, uint8_t op) -> std::pair<int32_t, int32_t> {
        if (op != sm::kOpRadius) return {0, 0};
        if (bit == 0) return {2, 0};
        if (bit == 65) return {0, 20};
        if (bit == 1) return {100, 100};  // a bit the spell lacks
        return {0, 0};
    };
    const sm::Sum s = sm::modifiers(7, flags, 0, 7, sm::kOpRadius, table);
    CHECK(s.any);
    CHECK(s.flat == 2);
    CHECK(s.pct == 120);
    CHECK(sm::apply(8.0f, s) == Catch::Approx(12.0f));
    // Another class's family, or AttributesEx3 0x20000000: none.
    CHECK_FALSE(sm::modifiers(7, flags, 0, 4, sm::kOpRadius, table).any);
    CHECK_FALSE(sm::modifiers(7, flags, sm::kAttrEx3NoModifiers, 7, sm::kOpRadius, table).any);
    CHECK(sm::apply(8.0f, sm::Sum{}) == 8.0f);
    // The percentage never goes below nothing.
    auto cut = [](uint8_t, uint8_t) -> std::pair<int32_t, int32_t> { return {0, -150}; };
    CHECK(sm::apply(8.0f, sm::modifiers(7, flags, 0, 7, sm::kOpRange, cut)) == 0.0f);
}

TEST_CASE("the spells that show a game object at the place", "[ground_target]") {
    for (uint32_t e : {50u, 76u, 104u, 105u, 106u, 107u, 81u}) CHECK(gt::summonsObject(e));
    for (uint32_t e : {0u, 2u, 28u, 75u, 103u, 108u}) CHECK_FALSE(gt::summonsObject(e));
}

TEST_CASE("effect 81's model turns a quarter per right click, under a turn", "[ground_target]") {
    float f = 0.0f;
    f = gt::quarterTurn(f);
    CHECK(f == Catch::Approx(1.5707964f));
    f = gt::quarterTurn(gt::quarterTurn(gt::quarterTurn(f)));
    // Four quarters come back to a full turn, which is kept (only past it wraps).
    CHECK(f == Catch::Approx(6.2831855f));
    CHECK(gt::quarterTurn(f) == Catch::Approx(1.5707964f));
}
