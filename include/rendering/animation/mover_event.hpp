#pragma once

// What a movement event of the active player's own does to its animation.
//
// The client handles each event of the unit it moves (the keys, a
// jump, the acks of what the server forces on it) as it does each one of
// another unit's packets, and ends it in the same switch: a start, a stop, a
// turn, a dive, a climb, a root or a teleport asks for the unit's base
// animation again; a change of walk or run mode or of a speed asks it only
// while the unit moves; a jump plays JumpStart, a knockback Fall; taking off
// into flight plays JumpStart and landing from it JumpLandRun. A start -
// forward, back, a strafe, a swim, a climb or a dive - and a jump first let go
// of a bow pulled.

#include "game/opcodes.hpp"

#include <cstdint>

namespace wowee {
namespace rendering {
namespace mover_event {

enum class Play : uint8_t {
    Nothing,
    Base,
    JumpStart,    // 0x25
    Fall,         // 0x28
    JumpLandRun,  // 0xbb, down from flight
};

/// The jump's slot asked outright with it, whether or not the seat keeps the
/// animation from it (unit_event::kSlotJumpStart / kSlotJumpEnd).
enum class Sound : uint8_t { None, JumpStart, JumpEnd };

struct Reaction {
    Play play = Play::Nothing;
    /// The bow pulled (+0xa38 0x4000) let go.
    bool releasesBow = false;
    Sound sound = Sound::None;
};

/// For an event of the active player's. `flags` are its movement flags after
/// the event; `fallPlaying` whether Fall is what its body or upper body plays;
/// `seatHolds` whether the seat it rides in keeps it from a jump's animations.
[[nodiscard]] Reaction react(game::Opcode op, uint32_t flags, bool fallPlaying, bool seatHolds);

}  // namespace mover_event
}  // namespace rendering
}  // namespace wowee
