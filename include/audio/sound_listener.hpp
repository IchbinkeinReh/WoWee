#pragma once

/// Where the world frame puts the sound listener each frame (after the camera's
/// update): with Sound_ListenerAtCharacter on (its default, "1"), behind and
/// above the listener object, facing the way it faces; otherwise at the camera,
/// facing the camera's way. Arithmetic only: the object and the camera are the
/// caller's.

#include <cmath>
#include <optional>

#include <glm/glm.hpp>

namespace wowee::audio::sound_listener {

/// Sound_ListenerBackDist and Sound_ListenerUpDist, which the client looks up
/// but the client never registers: their fallbacks, 2 and 4, always apply.
inline constexpr float kBackDist = 2.0f;
inline constexpr float kUpDist = 4.0f;

struct Placement {
    glm::vec3 position{0.0f};
    glm::vec3 forward{0.0f, 1.0f, 0.0f};
    glm::vec3 up{0.0f, 0.0f, 1.0f};
};

/// The listener object as the client reads it: where it stands, and for a unit
/// the way it faces. Anything else - a far sight's dynamic object - faces the
/// camera's way.
struct Anchor {
    glm::vec3 position{0.0f};
    std::optional<glm::vec3> facing;
};

/// The facing the client builds from a yaw: (cos, sin, 0).
[[nodiscard]] inline glm::vec3 levelFacing(float yawRadians) {
    return {std::cos(yawRadians), std::sin(yawRadians), 0.0f};
}

/// At the character, two yards back along its facing and four up; else at the
/// camera.
[[nodiscard]] inline Placement place(const std::optional<Anchor>& anchor, const glm::vec3& cameraPosition,
                                     const glm::vec3& cameraForward) {
    Placement p;
    if (!anchor) {
        p.position = cameraPosition;
        p.forward = cameraForward;
        return p;
    }
    p.forward = anchor->facing ? *anchor->facing : cameraForward;
    p.position = anchor->position - p.forward * kBackDist + glm::vec3(0.0f, 0.0f, kUpDist);
    return p;
}

}  // namespace wowee::audio::sound_listener
