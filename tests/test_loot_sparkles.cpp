// A corpse's loot sparkle: on the creature's attachment 0x13, sized by its
// AttachedEffectScale within the effect's allowed scales.
#include <catch_amalgamated.hpp>

#include "rendering/loot_sparkles.hpp"

#include <glm/gtc/matrix_transform.hpp>

using wowee::rendering::LootSparkles;

namespace {
float scaleOf(const glm::mat4& m) { return glm::length(glm::vec3(m[0])); }
}

TEST_CASE("a corpse's sparkle hangs on the attachment, at the creature's size", "[loot_sparkles]") {
    CHECK(LootSparkles::kCorpseAttachment == 19u);
    // A small wolf (display scale 0.7) lying turned: the attachment's frame
    // carries its place, its turn and its size.
    glm::mat4 attach = glm::translate(glm::mat4(1.0f), glm::vec3(10.0f, 20.0f, 3.0f));
    attach = glm::rotate(attach, 1.0f, glm::vec3(0.0f, 0.0f, 1.0f));
    attach = glm::scale(attach, glm::vec3(0.7f));
    const auto spot = LootSparkles::onCorpse(42u, attach, 1.0f);
    CHECK(spot.guid == 42u);
    CHECK(glm::vec3(spot.frame[3]).x == Catch::Approx(10.0f));
    CHECK(glm::vec3(spot.frame[3]).y == Catch::Approx(20.0f));
    CHECK(glm::vec3(spot.frame[3]).z == Catch::Approx(3.0f));
    CHECK(scaleOf(spot.frame) == Catch::Approx(0.7f));
    // Turned with it.
    const glm::vec3 x = glm::normalize(glm::vec3(spot.frame[0]));
    CHECK(x.x == Catch::Approx(std::cos(1.0f)).margin(1e-5));
    CHECK(x.y == Catch::Approx(std::sin(1.0f)).margin(1e-5));
    // AttachedEffectScale on top.
    CHECK(scaleOf(LootSparkles::onCorpse(1u, attach, 2.0f).frame) == Catch::Approx(1.4f));
    // A huge one: kept within the effect's allowed 100.
    const glm::mat4 giant = glm::scale(glm::mat4(1.0f), glm::vec3(50.0f));
    CHECK(scaleOf(LootSparkles::onCorpse(1u, giant, 4.0f).frame) == Catch::Approx(100.0f));
    // A tiny one: not below 0.01.
    const glm::mat4 tiny = glm::scale(glm::mat4(1.0f), glm::vec3(0.001f));
    CHECK(scaleOf(LootSparkles::onCorpse(1u, tiny, 1.0f).frame) == Catch::Approx(0.01f));
}
