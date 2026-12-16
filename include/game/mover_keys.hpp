#pragma once

#include <cstdint>

namespace wowee::game {

/// Whether a mover's keys may do anything: alive, and not knocked down -
/// AnimationData's only rows with BodyFlags 0x80. Its spline and its seat are
/// asked apart.
[[nodiscard]] constexpr bool keysTakeEffect(int32_t health, uint32_t animation) {
    constexpr uint32_t kKnockdown = 121, kFlyKnockdown = 350;
    return health > 0 && animation != kKnockdown && animation != kFlyKnockdown;
}

/// Whether they may move it: nor stood dead - nor does a dead one jump. Its root
/// (0x800) is asked apart.
[[nodiscard]] constexpr bool keysMayMove(int32_t health, uint8_t standState, uint32_t animation = 0) {
    constexpr uint8_t kStandDead = 7;
    return keysTakeEffect(health, animation) && standState != kStandDead;
}

/// Whether they may turn it: not stunned; and whether the mouse may: nor
/// sitting, kneeling or stood dead.
[[nodiscard]] constexpr bool keysMayTurn(int32_t health, uint32_t unitFlags, uint32_t animation = 0) {
    constexpr uint32_t kUnitFlagStunned = 0x40000;
    return keysTakeEffect(health, animation) && (unitFlags & kUnitFlagStunned) == 0;
}
[[nodiscard]] constexpr bool mouseMayTurn(int32_t health, uint32_t unitFlags, uint8_t standState,
                                          uint32_t animation = 0) {
    return keysMayTurn(health, unitFlags, animation) && standState == 0;
}

/// Whether the player's hands are free for its items: it has control of the
/// character, or it rides a taxi (UNIT_FIELD_FLAGS 0x100000) - feared, charmed
/// or stunned out of control, the item clicks do nothing.
[[nodiscard]] constexpr bool handsFree(bool hasControl, uint32_t unitFlags) {
    constexpr uint32_t kUnitFlagTaxiFlight = 0x100000;
    return hasControl || (unitFlags & kUnitFlagTaxiFlight) != 0;
}

}  // namespace wowee::game
