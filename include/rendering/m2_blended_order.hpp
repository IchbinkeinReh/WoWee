#pragma once

// The order the M2 renderer's blended pass draws in: back to front, and in
// the sky renderer the sky models in their slots' order. All of them stand at
// the camera, so their distances tie, and two models both partly up at a zone
// border were drawn in whatever order the sort left them - the order they
// were first made in - while the client draws its sky slots one after the
// other, each model whole, first slot first. Two
// blended layers are not the same drawn the other way round.
#include <cstdint>

namespace wowee::rendering {

inline bool m2BlendedDrawsBefore(bool skyMode, float distSqA, uint32_t skyOrderA, float distSqB,
                                 uint32_t skyOrderB) {
    if (skyMode && skyOrderA != skyOrderB) return skyOrderA < skyOrderB;
    return distSqA > distSqB;
}

}  // namespace wowee::rendering
