#pragma once

#include <cstdint>

namespace wowee::game {

/// What 0x006dcb40 reads of the player before it asks the server for a stand
/// state (CMSG_STANDSTATECHANGE).
struct StandStateAsker {
    bool present = false;          ///< the active player's object (0x004d3790)
    bool mounted = false;          ///< +0x9c0 (0x0051a230's test)
    uint32_t unitFlags = 0;        ///< UNIT_FIELD_FLAGS
    int32_t health = 0;            ///< UNIT_FIELD_HEALTH
    uint32_t unitFlags2 = 0;       ///< UNIT_FIELD_FLAGS_2
    bool inVehicle = false;        ///< a vehicle's passenger (0x0056c220)
    bool hasControl = true;        ///< 0x00714ac0: +0xa30 0x400
    uint32_t channelSpell = 0;     ///< UNIT_CHANNEL_SPELL
    uint32_t channelAttributes = 0;///< its Spell.dbc Attributes, 0 when unknown
    uint32_t moveFlags = 0;        ///< the movement block's flags (+0xd8 +0x44)
};

/// 0x006dcb40: a state above ten is never asked; nor by a player mounted, on
/// a taxi (UNIT_FIELD_FLAGS 0x100000), dead, feigning death (UNIT_FIELD_FLAGS_2
/// 0x1), in a vehicle or without control; nor while channelling a spell
/// without SPELL_ATTR0_CASTABLE_WHILE_SITTING (0x8000000); nor sitting down or
/// to sleep (1, 3) while turning (0x30), nor any but standing while moving,
/// falling or flying (0x2e0100f).
[[nodiscard]] constexpr bool standStateMayChange(uint8_t state, const StandStateAsker& a) {
    if (state > 10 || !a.present) return false;
    if (a.mounted || (a.unitFlags & 0x100000u) != 0 || a.health <= 0 || (a.unitFlags2 & 0x1u) != 0) return false;
    if (a.inVehicle || !a.hasControl) return false;
    if (a.channelSpell != 0 && (a.channelAttributes & 0x8000000u) == 0) return false;
    if ((a.moveFlags & 0x30u) != 0 && (state == 1 || state == 3)) return false;
    if (state != 0 && (a.moveFlags & 0x2e0100fu) != 0) return false;
    return true;
}

class GameHandler;
/// The player as the handler holds it (game_handler_callbacks.cpp).
StandStateAsker standStateAskerOf(GameHandler& gh);

}  // namespace wowee::game
