#pragma once

// The animation a unit is in when nothing else is asked of it: the client's
// code.
//
// The client asks it whenever what a unit does changes - it stops, starts,
// lands, its one-shot ends, its upper body's one-shot ends - and plays what it
// answers as any animation asked. It goes down a list and the first that has a
// say answers: dead, under water, falling, moving, casting, fighting, turning
// on the spot, the stand state, the emote state, and at the end the stand (or
// the swim idle, the stealth stand, the hover). One that has a say but leaves
// what plays answers kKeep.

#include "rendering/animation/upper_body.hpp"

#include <cstdint>
#include <functional>
#include <optional>

namespace wowee {
namespace rendering {
namespace base_animation {

/// 0x1fa: what plays goes on.
inline constexpr uint32_t kKeep = anim::kNoBehavior;

/// +0xa38 0x10, 0x20, 0x40: the mount, the upper body and the body may be given
/// a new animation. The client leaves only the body's set while it asks for
/// what follows a body's one-shot.
inline constexpr uint32_t kMountFree = 0x10;
inline constexpr uint32_t kUpperFree = 0x20;
inline constexpr uint32_t kBodyFree = 0x40;
inline constexpr uint32_t kAllFree = 0x70;

/// What plays: the client's - the upper body's own, else the body's - and the
/// client's, the body's. -1 for nothing.
struct Playing {
    int32_t shown = -1;
    int32_t body = -1;
};

struct Ask {
    uint32_t free = kAllFree;
    /// The flags the client will be asked with: 0x10 from a body's end, 0 from
    /// an upper body's.
    uint32_t flags = 0;
    /// +0xb88: a swing asked over a swing, waiting.
    int32_t queuedAttack = -1;
};

struct Pick {
    uint32_t anim = kKeep;
    /// Played once: the swing that waited, the death's start, a sit-down
    /// still going.
    bool loop = true;
    /// What the cast loop's kit Flags add to the flags the animation pick is
    /// asked with: 0x4 -> 0x2, 0x8 -> 0x4 (neither puts the unit in it by its
    /// tier), 0x10 -> 0x8, 0x100 -> 0x20.
    uint32_t flags = 0;
    /// kKeep for the cast loop that already plays: it goes on from its start
    /// where it has ended, not held on its last frame - a channel's ChannelKit
    /// loop over the CastKit's one play of the same animation (Hellfire's
    /// ChannelCastOmni). Once again, not looped (`loop` false): the base
    /// animation is asked again at each end, so the cast's end is met there.
    /// Played as a loop it never ended, and a cast that finished left it going
    /// for good (a mining swing).
    bool repeats = false;
};

/// What the client reads of an item in a hand: its class and
/// subclass.
struct HandItem {
    uint32_t itemClass = 0;
    uint32_t subClass = 0;
};

/// The combat ready for the weapons in hand - the main hand's, else the off
/// hand's where that is the weapon (class 2): Ready1H, Ready2H (Ready1H for a
/// two-hander with something in the off hand), Ready2HL for a polearm, staff or
/// spear, else ReadyUnarmed.
[[nodiscard]] uint32_t meleeReady(const HandItem* mainHand, const HandItem* offHand);

/// Over everything it is asked from (mask -1). `has` answers whether the model
/// has a sequence of an id; `hasShown` whether it has the one the client puts
/// the unit in for an id. The unit's speed is `unit.speed`.
[[nodiscard]] Pick pick(const anim::AnimationDataTable& data, const upper_body::Unit& unit, const Playing& playing,
                        const Ask& ask, const std::function<bool(uint32_t)>& has,
                        const std::function<bool(uint32_t)>& hasShown);

/// What a body's one-shot that has ended asks of its own before the base
/// animation - a jump's start or loop the loop again out of flight, a fall the
/// fall; a stand state's going down into its loop, or up where the state is
/// gone; a ranged load into its hold, Loot into its hold, Submerge into
/// Submerged, the fishing cast into its loop, a dance again out of a fight.
/// Nothing where the base animation follows.
[[nodiscard]] std::optional<Pick> afterOneShot(const anim::AnimationDataTable& data, const upper_body::Unit& unit,
                                               uint32_t ended);

}  // namespace base_animation
}  // namespace rendering
}  // namespace wowee
