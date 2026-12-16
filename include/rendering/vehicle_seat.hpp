#pragma once

// A passenger in its vehicle's seat, as the client draws one in state 3: its
// model hung on the vehicle model's attachment for the seat by a matrix the
// client builds, playing the seat's ride animation, hidden where the seat says
// so.

#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

namespace wowee::rendering::vehicle_seat {

/// VehicleSeat AttachmentID (+8) to the vehicle model's attachment. -1 past the
/// table.
[[nodiscard]] inline int32_t seatModelAttachment(int32_t seatAttachmentId) {
    static constexpr int32_t kTable[22] = {20, 34, 19, 21, 22, 17, 23, 24, 25, 15, 16,
                                           37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 0};
    if (seatAttachmentId < 0 || seatAttachmentId >= 22) return -1;
    return kTable[seatAttachmentId];
}

/// What the client builds the passenger's matrix from.
struct PassengerPose {
    float facing = 0.0f;           ///< the passenger's facing on the vehicle (+0xaa0)
    float seatYaw = 0.0f;          ///< VehicleSeat PassengerYaw (+0x74)
    float seatPitch = 0.0f;        ///< PassengerPitch (+0x78)
    float seatRoll = 0.0f;         ///< PassengerRoll (+0x7c)
    glm::vec3 seatOffset{0.0f};    ///< AttachmentOffset (+0x0c)
    float passengerScale = 1.0f;   ///< the passenger's model scale
    /// The passenger model's PassengerAttachmentID (+0x80) attachment, where
    /// the model has it.
    std::optional<glm::vec3> passengerAttachment;
    /// The vehicle the passenger rides when that vehicle has no model of its
    /// own drawn here (a helper's, InvisibleStalker - a Salvaged Demolisher's
    /// mechanic seat): its own pose in the seat of the vehicle it rides,
    /// through which the passenger hangs. The client draws the helper's model,
    /// unseen, and hangs the passenger on it.
    std::shared_ptr<const PassengerPose> carrier;
};

/// The passenger's matrix in its frame: turned by its facing less the seat's
/// yaw, then the seat's roll and pitch where they are not 0, sized to the
/// passenger's scale over the frame's (the length of the frame's first axis, so
/// the vehicle's own size and its bone's do not reach the passenger), placed so
/// the passenger's attachment lands on the seat's offset. `frameScale` is that
/// length.
[[nodiscard]] inline glm::mat4 passengerLocal(const PassengerPose& pose, float frameScale) {
    glm::mat4 m(1.0f);
    // Row-vector v * Ry * Rx * Rz there, column-vector Rz * Rx * Ry here.
    m = glm::rotate(m, pose.facing - pose.seatYaw, glm::vec3(0.0f, 0.0f, 1.0f));
    if (pose.seatRoll != 0.0f) m = glm::rotate(m, pose.seatRoll, glm::vec3(1.0f, 0.0f, 0.0f));
    if (pose.seatPitch != 0.0f) m = glm::rotate(m, pose.seatPitch, glm::vec3(0.0f, 1.0f, 0.0f));
    const float k = frameScale > 0.0001f ? pose.passengerScale / frameScale : pose.passengerScale;
    m = glm::scale(m, glm::vec3(k));
    glm::vec3 t = pose.seatOffset;
    if (pose.passengerAttachment) t += glm::mat3(m) * -*pose.passengerAttachment;
    m[3] = glm::vec4(t, 1.0f);
    return m;
}

/// The passenger's world matrix: hung on `frame`, the vehicle model's seat
/// attachment in the world, or - where the model lacks it - the vehicle model's
/// own matrix.
[[nodiscard]] inline glm::mat4 passengerWorld(const glm::mat4& frame, const PassengerPose& pose) {
    if (pose.carrier) {
        // The carrier's matrix is the frame its passenger hangs in - its
        // seat attachment, which a model with none to give (the helper's
        // origin, attachment 19 at it) leaves at the model's own.
        const glm::mat4 carried = passengerWorld(frame, *pose.carrier);
        return carried * passengerLocal(pose, glm::length(glm::vec3(carried[0])));
    }
    return frame * passengerLocal(pose, glm::length(glm::vec3(frame[0])));
}

/// A passenger on its way into or out of a seat (states 1): drawn at a place on
/// the straight way from where it began to its end, lifted by the arc's height,
/// facing as it turns - upright, its own size.
struct Flight {
    glm::vec3 from{0.0f};           ///< where it began (+0x84, or +0x90 on its transport)
    std::optional<glm::vec3> to;    ///< where it ends; none for its seat
    float progress = 0.0f;          ///< +0x48
    float height = 0.0f;            ///< the arc's
    float facing = 0.0f;            ///< +0xbc, or +0xb4 while it waits
};

/// The flight's matrix, `target` its end this frame.
[[nodiscard]] inline glm::mat4 flightWorld(const Flight& f, const glm::vec3& target, float scale) {
    const float p = f.progress;
    glm::vec3 at = f.from * (1.0f - p) + target * p;
    at.z += f.height;
    glm::mat4 m = glm::translate(glm::mat4(1.0f), at);
    m = glm::rotate(m, f.facing, glm::vec3(0.0f, 0.0f, 1.0f));
    return glm::scale(m, glm::vec3(scale));
}

/// The ride animation a seated passenger plays: with seat Flags 0x2,
/// RideAnimStart once where it has one, then RideAnimLoop. Nothing (0x1fa)
/// without the flag or either animation: the passenger then animates as itself.
struct RideAnimation {
    std::optional<uint32_t> start;
    std::optional<uint32_t> loop;
    /// Seat Flags 0x4: the upper body's, on upperKeyBone.
    std::optional<uint32_t> upperStart;
    std::optional<uint32_t> upperLoop;
    /// Seated (state 3): what the unit is asked to play goes to its upper body.
    /// On the way in or out it is not played.
    bool seated = false;
};
[[nodiscard]] inline std::optional<RideAnimation> rideAnimation(uint32_t seatFlags, int32_t rideAnimStart,
                                                                int32_t rideAnimLoop) {
    constexpr uint32_t kHasRideAnim = 0x2;
    constexpr int32_t kNoAnimation = 0x1fa;
    if ((seatFlags & kHasRideAnim) == 0) return std::nullopt;
    RideAnimation out;
    if (rideAnimStart >= 0 && rideAnimStart != kNoAnimation) out.start = static_cast<uint32_t>(rideAnimStart);
    if (rideAnimLoop >= 0 && rideAnimLoop != kNoAnimation) out.loop = static_cast<uint32_t>(rideAnimLoop);
    if (!out.start && !out.loop) return std::nullopt;
    return out;
}

/// The key bone a unit's upper body animates from (set as its model loads):
/// SpineLow (4) where the model has it, else the head (6), else none - it has
/// no upper body of its own.
inline constexpr int32_t kNoUpperBody = -1;
[[nodiscard]] inline int32_t upperKeyBone(bool hasSpine, bool hasHead) {
    if (hasSpine) return 4;
    if (hasHead) return 6;
    return kNoUpperBody;
}

}  // namespace wowee::rendering::vehicle_seat
