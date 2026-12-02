#pragma once

// Which transport the player is on, decided as the client decides it: by
// what the ground under its feet belongs to.
//
// After a step the client hands the owner of the face its feet stand on to
// 0x006ec7b0 (0x007620f0, 0x00762980; a fall only once it lands on
// something an object owns, 0x007612b0), which makes it the transport
// through 0x006ec400 - but only an object whose GAMEOBJECT_FLAGS have
// GO_FLAG_TRANSPORT (0x0074b3f0 asks vtable +0xec, 0x00712f20). Ground no
// object owns, the world's, takes the mover off its transport, unless the
// transport says the mover is still within it (0x0074b5e0 -> vtable +0xf0
// -> 0x0070b360 -> 0x0077ffb0); ground some other object owns changes
// nothing.

#include <cstdint>
#include <vector>
#include <glm/glm.hpp>

namespace wowee::game::transport_boarding {

// GO_FLAG_TRANSPORT.
constexpr uint32_t kGoFlagTransport = 0x8;

// 0x00762e00: the mover is stepped - and the ground under it looked at -
// only while its movement flags have one of 0x40c0100f (forward, backward,
// strafing, falling, ascending, descending, hovering) and not the root
// (0x800). Turning alone or standing still takes no step.
inline bool stepsMover(uint32_t movementFlags) {
    return (movementFlags & 0x40c0100fu) != 0 && (movementFlags & 0x800u) == 0;
}

// 0x00712f20: (GAMEOBJECT_FLAGS >> 3) & 1.
inline bool isTransportObject(uint32_t gameObjectFlags) {
    return (gameObjectFlags & kGoFlagTransport) != 0;
}

// The transport after a step onto ground `owner` owns (0 for the world's),
// from `current`. `ownerIsTransport` is 0x0074b3f0's answer for the owner;
// `currentStillHolds` the current transport's (0x0070b360) for the mover.
inline uint64_t afterGroundStep(uint64_t current, uint64_t owner, bool ownerIsTransport,
                                bool currentStillHolds) {
    if (owner == 0) return (current != 0 && currentStillHolds) ? current : 0;
    // 0x006ec400 does nothing for an owner that is not a transport.
    return ownerIsTransport ? owner : current;
}

// A step of a fall (0x007618b0) that lands on nothing an object owns: while
// attached it asks 0x006ec7b0(0, 0) to take the mover off, which leaves it
// on only while the transport still holds it (0x0074b5e0 -> vtable +0xf0
// -> 0x0070b360 -> 0x0077ffb0). A fall attaches to nothing new until it
// lands on what an object owns (0x007612b0 -> 0x006ec7b0(owner)).
inline uint64_t afterFallStep(uint64_t current, bool currentStillHolds) {
    return (current != 0 && currentStillHolds) ? current : 0;
}

// 0x0077ffb0 for an M2 transport: the mover's place on it, in its frame,
// inside the model's collision box (the header's +0xbc) with its top raised
// by 1.6404123 + 0.013888889 - room for someone standing on top.
inline bool insideCollisionBox(const glm::vec3& localWire, const glm::vec3& boxMin,
                               const glm::vec3& boxMax) {
    constexpr float kHeadroom = 1.6404123f + 0.013888889f;
    return localWire.x <= boxMax.x && localWire.y <= boxMax.y && localWire.z <= boxMax.z + kHeadroom &&
           localWire.x >= boxMin.x && localWire.y >= boxMin.y && localWire.z >= boxMin.z;
}

// 0x007aea10 for a WMO transport (0x0077ffb0 with the model's flag 0x8):
// the mover's place in the model's own space within the convex volume its
// root's MCVP planes bound - on no plane's outer side (normal . p + d > 0
// is outside). A model with no planes holds everyone.
inline bool insideConvexVolume(const glm::vec3& local, const std::vector<glm::vec4>& planes) {
    for (const glm::vec4& plane : planes) {
        if (plane.x * local.x + plane.z * local.z + plane.y * local.y + plane.w > 0.0f) return false;
    }
    return true;
}

}  // namespace wowee::game::transport_boarding
