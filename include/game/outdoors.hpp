#pragma once

/// Whether the player stands outdoors, as the client answers it for the
/// client's ONLY_INDOORS, ONLY_OUTDOORS and NO_MOUNTS_ALLOWED. Arithmetic only:
/// the renderer finds the place.

#include <cstdint>

namespace wowee::game::outdoors {

/// What the client reads of where the player is.
struct Place {
    bool known = false;      ///< worked out this session (the player's +0xb8 set)
    /// The first building group the player is linked to, with its MOGP flags
    /// (+0x30) and its WMOAreaTable row's Flags where it has one.
    bool inGroup = false;
    uint32_t groupFlags = 0;
    bool hasRow = false;
    uint32_t rowFlags = 0;
    uint32_t groundArea = 0;  ///< The terrain chunk's area under the player
};

/// Whether a building's group is asked for the faces on the line down from the
/// player, by its MOGI flags. Never one with 0x80, 0x10000 or 0x400000; a still
/// building's exterior group (0x8) wherever the line meets its box; an interior
/// group, and any group of a moving building (the map object's 0x400), only
/// while the line starts in its MOGI box (edges included). Without the last
/// test a room's face under the feet linked the player to the room from above
/// its box - from its roof - and called that indoors.
[[nodiscard]] constexpr bool groupAskedAlong(uint32_t mogiFlags, bool moving, bool startInBox) {
    if ((mogiFlags & 0x410080u) != 0) return false;
    if (!moving && (mogiFlags & 0x8u) != 0) return true;
    return startInBox;
}

/// In a building group, its WMOAreaTable row's 0x4 outdoors and 0x2 indoors,
/// else the group's exterior flag (0x8); out of one, the ground's AreaTable
/// Flags - 0x4000000 outdoors, 0x2000000 indoors - and outdoors where they say
/// neither. `areaFlags` are the ground area's.
[[nodiscard]] constexpr bool outdoors(const Place& p, uint32_t areaFlags) {
    if (p.inGroup) {
        if (p.hasRow && (p.rowFlags & 0x4u) != 0) return true;
        if (p.hasRow && (p.rowFlags & 0x2u) != 0) return false;
        return (p.groupFlags & 0x8u) != 0;
    }
    if ((areaFlags & 0x4000000u) != 0) return true;
    return (areaFlags & 0x2000000u) == 0;
}

}  // namespace wowee::game::outdoors
