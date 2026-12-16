#pragma once

// Which units TargetNearestEnemy (and Tab) may pick: the client's filter, case
// 1 (enemies) and case 2 (enemy players).
//
//   1. The player may attack it.
//   2. Not dead: for a unit that is Health <= 0 (UNIT_FIELD_HEALTH).
//   3. Not flagged dead: UNIT_DYNAMIC_FLAGS bit 5, UNIT_DYNFLAG_DEAD (0x20).
//   4. Not lying dead: the stand state - byte 0 of UNIT_FIELD_BYTES_1 (the
//      active player's own reads its local copy) - and 7 is
//      UNIT_STAND_STATE_DEAD.

#include <cstdint>

namespace wowee::game {

inline constexpr uint32_t kNearestEnemyDynFlagDead = 0x20;   // UNIT_DYNFLAG_DEAD
inline constexpr uint8_t  kUnitStandStateDead      = 7;      // UNIT_STAND_STATE_DEAD

[[nodiscard]] constexpr bool nearestEnemyCandidate(bool mayAttack, uint32_t health,
                                                   uint32_t dynamicFlags, uint8_t standState) {
    return mayAttack && health > 0 && (dynamicFlags & kNearestEnemyDynFlagDead) == 0 &&
           standState != kUnitStandStateDead;
}

}  // namespace wowee::game
