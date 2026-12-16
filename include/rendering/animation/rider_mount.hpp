#pragma once

// What the mount under a rider plays.
//
// A unit that rides is asked its animations as any other: its base animation on
// each event of its movement, a jump's JumpStart, a fall far's Fall, a
// landing's JumpEnd or JumpLandRun. The model that shows it is its mount's
// (else its own), and the client hands what is asked to that where it is one of
// a mount's while the rider's own body keeps its pose (+0xb7c). A mount has no
// list of its own: it walks, runs, sprints, backs up, jumps, falls, swims and
// flies as its rider's movement flags have it - so one in water swims, and one
// that falls into it swims from MSG_MOVE_START_SWIM on, which ends the fall and
// asks the base animation. Where its model has no such sequence it plays the
// one AnimationData's Fallbacks lead to: Walk for Swim, Stand for SwimIdle.
//
// A one-shot of the mount's ends as its rider's would, with the mount alone
// free to be given what follows (+0xa38 0x10).

#include "rendering/animation/base_animation.hpp"

#include <cstdint>
#include <functional>
#include <optional>

namespace wowee {
namespace rendering {
namespace rider_mount {

/// Whether the mount takes an animation asked of its rider.
[[nodiscard]] bool takes(const anim::AnimationDataTable& data, uint32_t animation);

/// The base animation asked of the mount alone (+0xa38 0x10), for `rider` whose
/// own body plays its pose: what the mount is left in where what the whole unit
/// is asked is none of a mount's - a combat ready or an emote state, which are
/// the rider's upper body's - once the pass it plays is over. `flags` are those
/// the animation pick is asked with. `has` is the model's, `hasShown` the same
/// for what the client makes of an id.
[[nodiscard]] base_animation::Pick base(const anim::AnimationDataTable& data, upper_body::Unit rider, uint32_t flags,
                                        const std::function<bool(uint32_t)>& has,
                                        const std::function<bool(uint32_t)>& hasShown);

/// What follows the mount's one-shot `ended`.
[[nodiscard]] base_animation::Pick afterOneShot(const anim::AnimationDataTable& data, const upper_body::Unit& rider,
                                                uint32_t ended, const std::function<bool(uint32_t)>& has,
                                                const std::function<bool(uint32_t)>& hasShown);

}  // namespace rider_mount
}  // namespace rendering
}  // namespace wowee
