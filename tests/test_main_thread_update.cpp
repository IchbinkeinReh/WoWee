// The main thread's world update with less work each frame (T702): the
// events a unit's model hands on found once per model, the loop sounds read
// from tables loaded once per pass, and the lights folded per source counted
// only when asked. Source checks, as the renderers need a device to run.
#include <catch_amalgamated.hpp>

#include <string>

#include "test_support.hpp"

namespace {

std::string bodyOf(const std::string& text, const std::string& head, std::size_t length) {
    const auto at = text.find(head);
    return at == std::string::npos ? std::string() : text.substr(at, length);
}

}  // namespace

TEST_CASE("a unit's events are stepped from its model's handed-on list", "[character][events]") {
    const std::string source = wowee::test::slurp("src/rendering/character_renderer.cpp");
    REQUIRE(source.size() > 1000);
    // Found at load, by the same test the step asked of every event.
    CHECK(source.find("if (unit_event::handedOn(gpuModel.data().events[e].id)) gpuModel.handedOnEvents.push_back(e);") !=
          std::string::npos);
    const std::string step = bodyOf(source, "void CharacterRenderer::stepInstanceEvents(", 2500);
    REQUIRE_FALSE(step.empty());
    CHECK(step.find("for (const uint32_t e : handedOn)") != std::string::npos);
    CHECK(step.find("unit_event::handedOn(") == std::string::npos);
}

TEST_CASE("the loop sounds read the sound tables once a pass", "[sound][units]") {
    const std::string source = wowee::test::slurp("src/core/entity_spawner_unit_events.cpp");
    REQUIRE(source.size() > 1000);
    const std::string loops = bodyOf(source, "void EntitySpawner::updateUnitLoopSounds()", 4000);
    REQUIRE_FALSE(loops.empty());
    CHECK(loops.find("unitSoundRow(*displays, *models, *sounds, *unit, true)") != std::string::npos);
    // No set of every unit made anew each frame.
    CHECK(loops.find("std::unordered_set<uint64_t> present;") == std::string::npos);
    // The row from the tables at hand is the one the lookup gives.
    CHECK(source.find("return unitSoundRow(*displays, *models, *sounds, unit, petRow);") != std::string::npos);
}

TEST_CASE("the lights folded per source are counted when asked", "[rt][lights]") {
    const std::string source = wowee::test::slurp("src/rendering/renderer.cpp");
    REQUIRE(source.size() > 1000);
    CHECK(source.find("perSourceBefore") == std::string::npos);
    const std::string finish = bodyOf(source, "void Renderer::finishRtLightDiag() const {", 1200);
    REQUIRE_FALSE(finish.empty());
    CHECK(finish.find("for (const uint32_t group : rtLightGroupsBefore_) ++perSource[group];") != std::string::npos);
    CHECK(finish.find("for (const uint32_t group : rtLightGroupsAfter_) --perSource[group];") != std::string::npos);
}
