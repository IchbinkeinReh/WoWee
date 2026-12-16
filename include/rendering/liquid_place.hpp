#pragma once

/// Which liquid a point is in, by the place it is in: the client asks one
/// place only, never whatever liquid there is over or under the point.
///
/// The camera: in a building's group that group's liquid; in none.
///
/// A unit: in a building's interior group (the floor search's) that group's; in
/// none, the same two. The floor search counts a face's group as one the unit
/// is in only when that group is not of the outside: standing on an exterior
/// group's floor - the Sunsail Anchorage basin's paving - the unit is in the
/// liquid of the exterior groups and the ground, the sea over that paving.
///
/// The exterior groups of the buildings whose box holds the point first, then
/// the ground's.
///
/// So a room under a lake is dry: the Coilfang rooms' groups have no liquid,
/// and the lake ninety yards over them is the ground's.

#include <cstdint>
#include <limits>
#include <optional>

namespace wowee::rendering::liquid_place {

/// The level of a group that is liquid throughout: no surface anywhere.
inline constexpr float kFilledLevel = std::numeric_limits<float>::max();

struct Liquid {
    float level = 0.0f;       ///< the surface over the point, world z
    uint32_t liquidType = 0;  ///< the LiquidType row
    bool building = false;    ///< a building group's, not the ground's
    /// Throughout the group: there is no surface to draw on.
    [[nodiscard]] bool filled() const { return level == kFilledLevel; }
};

/// `in`: the group the point is in, if any. `ofGroup(ref)` a group's liquid
/// over the point, `exteriorGroups` those the client asks, `ofGround` the
/// ground's.
template <typename Ref, typename OfGroup, typename ExteriorGroups, typename OfGround>
std::optional<Liquid> liquidOf(const std::optional<Ref>& in, OfGroup&& ofGroup, ExteriorGroups&& exteriorGroups,
                               OfGround&& ofGround) {
    if (in) return ofGroup(*in);
    for (const Ref& ref : exteriorGroups()) {
        if (auto l = ofGroup(ref)) return l;
    }
    return ofGround();
}

/// Whether a unit standing on a building group's face is in that group for its
/// liquid: only if the group is not of the outside (MOGP flag 0x8 clear).
inline bool unitInGroupForLiquid(uint32_t groupFlags) { return (groupFlags & 0x8u) == 0; }

/// Whether a group is liquid throughout: it has a LiquidType (+0x144) and no
/// MLIQ tiles (+0x11c, +0x120) - the underwater caves and the water outside the
/// Deeprun Tram's glass.
inline bool groupFilled(uint32_t liquidType, uint32_t xTiles, uint32_t yTiles) {
    return liquidType != 0 && (xTiles == 0 || yTiles == 0);
}

/// Whether a point can be in any liquid at all, before its place is looked
/// for: it is under the highest surface there, or a group liquid throughout is
/// about.
inline bool mayBeInLiquid(const std::optional<float>& highestSurface, float pointZ, bool filledGroupsLoaded) {
    constexpr float kSlack = 0.01f;
    return filledGroupsLoaded || (highestSurface && pointZ < *highestSurface + kSlack);
}

}  // namespace wowee::rendering::liquid_place
