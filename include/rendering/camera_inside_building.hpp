#pragma once
// Whether the camera treats its unit as inside a building: what decides
// that it leaves the terrain out of its collision and of its floor.
//
// Asked of the WMO groups' boxes alone, a building whose box holds the whole
// place did it everywhere in that place: the Culling of Stratholme lays one
// collision model (CoT_Stratholme_Exterior_Collision.wmo, a single interior
// group, MOGP 0x2005) under the whole town, its box seven hundred yards
// across and a thousand high, and in every street the camera lost the ground
// and went under it (T659, 1615.8 719.5 110.3, 8.5 yards at -8 degrees).
// 12340's camera tests its line against the terrain wherever it is
// (0x00605d60 -> 0x0077f310); the client counts a unit in a building only
// when the floor search under its feet finds one of the building's faces
// and the ground is not nearer (0x007c2a70, 0x007c28f0).
#include <optional>

#include "pipeline/wmo_doodad_light.hpp"

namespace wowee::rendering::camera_inside {

/// `inBox`: a group's box holds the unit. `floorZ`: the nearest building
/// face the search down from `startZ` found, if any. `terrainZ`: the ground
/// there, if any.
inline bool insideBuilding(bool inBox, float startZ, const std::optional<float>& floorZ,
                           const std::optional<float>& terrainZ) {
    if (!inBox || !floorZ) return false;
    return !pipeline::wmo_doodad_light::terrainNearer(startZ, terrainZ, *floorZ);
}

}  // namespace wowee::rendering::camera_inside
