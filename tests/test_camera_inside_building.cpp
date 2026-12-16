// Whether the camera counts its unit inside a building, and so leaves the
// terrain out of its collision: only on a building's floor (T659).
#include <catch_amalgamated.hpp>

#include "rendering/camera_inside_building.hpp"

using wowee::rendering::camera_inside::insideBuilding;

TEST_CASE("a box over the whole town does not put a street inside", "[camera]") {
    // Culling of Stratholme: the street at 110.3, the collision model's faces
    // some sixty yards under the ground and its box round the whole town.
    const float startZ = 110.43f;
    REQUIRE_FALSE(insideBuilding(true, startZ, 54.0f, 108.2f));
    // No face of it under the feet at all.
    REQUIRE_FALSE(insideBuilding(true, startZ, std::nullopt, 108.2f));
}

TEST_CASE("a building's floor nearer than the ground is inside", "[camera]") {
    // A floor a storey over the ground.
    REQUIRE(insideBuilding(true, 104.1f, 104.0f, 100.0f));
    // A cave under the terrain: the ground above the start is not counted.
    REQUIRE(insideBuilding(true, 20.1f, 20.0f, 60.0f));
    // A building with no terrain under it.
    REQUIRE(insideBuilding(true, 20.1f, 20.0f, std::nullopt));
    // Out of every box: never.
    REQUIRE_FALSE(insideBuilding(false, 104.1f, 104.0f, 100.0f));
}
