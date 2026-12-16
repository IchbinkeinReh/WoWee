#pragma once

// Which transport the player is on, decided as the client decides it: by
// what the ground under its feet belongs to.
//
// After a step the client hands the owner of the face its feet stand on (a fall
// only once it lands on something an object owns), which makes it the transport
// - but only an object whose GAMEOBJECT_FLAGS have GO_FLAG_TRANSPORT. Ground no
// object owns, the world's, takes the mover off its transport, unless the
// transport says the mover is still within it; ground some other object owns
// changes nothing.

#include <cstdint>
#include <vector>
#include <glm/glm.hpp>

namespace wowee::game::transport_boarding {

// GO_FLAG_TRANSPORT.
constexpr uint32_t kGoFlagTransport = 0x8;

// The mover is stepped - and the ground under it looked at - only while its
// movement flags have one of 0x40c0100f (forward, backward, strafing, falling,
// ascending, descending, hovering) and not the root (0x800). Turning alone or
// standing still takes no step.
inline bool stepsMover(uint32_t movementFlags) {
    return (movementFlags & 0x40c0100fu) != 0 && (movementFlags & 0x800u) == 0;
}

// (GAMEOBJECT_FLAGS >> 3) & 1.
inline bool isTransportObject(uint32_t gameObjectFlags) {
    return (gameObjectFlags & kGoFlagTransport) != 0;
}

// The transport after a step onto ground `owner` owns (0 for the world's), from
// `current`. `ownerIsTransport` is the client's answer for the owner;
// `currentStillHolds` the current transport's for the mover.
inline uint64_t afterGroundStep(uint64_t current, uint64_t owner, bool ownerIsTransport,
                                bool currentStillHolds) {
    if (owner == 0) return (current != 0 && currentStillHolds) ? current : 0;
    // The client does nothing for an owner that is not a transport.
    return ownerIsTransport ? owner : current;
}

// A step of a fall that lands on nothing an object owns: while attached it asks
// for the mover to be taken off, which leaves it on only while the
// transport still holds it. A fall attaches to nothing new until it lands on
// what an object owns.
inline uint64_t afterFallStep(uint64_t current, bool currentStillHolds) {
    return (current != 0 && currentStillHolds) ? current : 0;
}

// The mover's place on it, in its frame, inside the model's collision box (the
// header's +0xbc) with its top raised by 1.6404123 + 0.013888889 - room for
// someone standing on top.
inline bool insideCollisionBox(const glm::vec3& localWire, const glm::vec3& boxMin,
                               const glm::vec3& boxMax) {
    constexpr float kHeadroom = 1.6404123f + 0.013888889f;
    return localWire.x <= boxMax.x && localWire.y <= boxMax.y && localWire.z <= boxMax.z + kHeadroom &&
           localWire.x >= boxMin.x && localWire.y >= boxMin.y && localWire.z >= boxMin.z;
}

// The mover's place in the model's own space within the convex volume its
// root's MCVP planes bound - on no plane's outer side (normal. p + d > 0 is
// outside). A model with no planes holds everyone.
inline bool insideConvexVolume(const glm::vec3& local, const std::vector<glm::vec4>& planes) {
    for (const glm::vec4& plane : planes) {
        if (plane.x * local.x + plane.z * local.z + plane.y * local.y + plane.w > 0.0f) return false;
    }
    return true;
}

}  // namespace wowee::game::transport_boarding
