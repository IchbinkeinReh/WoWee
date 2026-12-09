#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace wowee::rendering {

// Which skin sections a unit model shows before anything picks its geosets.
//
// The client makes every section of a model visible when it builds the model
// (FUN_00832ea0: each entry of the section array at +0x9c set to 1). Only two
// things hide any of them afterwards: the character component, which hides
// 0..2000 and shows the pieces it dresses (FUN_004ed900, FUN_0082c7c0), and a
// creature display's CreatureGeosetData (FUN_004e7790). A creature model with
// neither shows all it has - the Wretched Thug (CrackElfMale.m2 in
// Creature\CrackElf, display 15513) keeps the upper half of its back in
// section 1501, which is not a cloak at all.
//
// A model the character component dresses is one with a body-skin texture slot
// (type 1), which only the component fills. Such a model drawn before its
// filter is built (or with a filter that matched nothing) keeps the old default:
// no cloak (15xx) and no eye glow (17xx, 18xx), which the component would only
// show on request.
inline bool m2ModelDressedByCharacterComponent(const std::vector<uint32_t>& textureTypes) {
    return std::find(textureTypes.begin(), textureTypes.end(), 1u) != textureTypes.end();
}

// Whether a section is left out of an instance that has no geoset filter.
inline bool m2UnfilteredSectionHidden(bool dressedByCharacterComponent, uint16_t submeshId) {
    if (!dressedByCharacterComponent) return false;
    const uint16_t group = static_cast<uint16_t>(submeshId / 100);
    return group == 15 || group == 17 || group == 18;
}

} // namespace wowee::rendering
