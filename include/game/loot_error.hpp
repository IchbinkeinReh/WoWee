#pragma once

// A refused loot, as the client shows it.
//
// SMSG_LOOT_RESPONSE with loot type 0 (LOOT_NONE) is a refusal, its reason
// the byte after (the server's LootError). 0x006d53b0 shows it through
// 0x005216f0 - so the character says the line the error has - when the
// response is to the loot the player asked for (+0x18e0, the guid its
// CMSG_LOOT named); a response for anything else is only shown when it is
// an already picked pocket, which is no CMSG_LOOT's.

#include <cstdint>

namespace wowee::game::loot_error {

struct Line {
    const char* key;
    const char* enUS;
};

/// LOOT_ERROR_ALREADY_PICKPOCKETED.
constexpr uint8_t kAlreadyPickpocketed = 15;

/// The game error for a refusal of the player's own loot, by the reason.
constexpr Line forReason(uint8_t reason) {
    switch (reason) {
    case 4: return {"ERR_LOOT_TOO_FAR", "You are too far away to loot that corpse."};
    case 5: return {"ERR_LOOT_BAD_FACING", "You must be facing the corpse to loot it."};
    case 6: return {"ERR_LOOT_LOCKED", "Someone is already looting that corpse."};
    case 8: return {"ERR_LOOT_NOTSTANDING", "You need to be standing up to loot something!"};
    case 9: return {"ERR_LOOT_STUNNED", "You can't loot anything while stunned!"};
    case 10: return {"ERR_LOOT_PLAYER_NOT_FOUND", "Player not found"};
    case 11: return {"ERR_PLAY_TIME_EXCEEDED", "Maximum play time exceeded"};
    case 12: return {"ERR_LOOT_MASTER_INV_FULL", "That player's inventory is full"};
    case 13: return {"ERR_LOOT_MASTER_UNIQUE_ITEM", "Player has too many of that item already"};
    case 14: return {"ERR_LOOT_MASTER_OTHER", "Can't assign item to that player"};
    case 16: return {"ERR_NOT_WHILE_SHAPESHIFTED", "You can't do that while shapeshifted."};
    // DIDNT_KILL and every other - an already picked pocket among them,
    // when it answers a CMSG_LOOT.
    default: return {"ERR_LOOT_DIDNT_KILL", "You don't have permission to loot that corpse."};
    }
}

/// What a refusal of anything else says: only an already picked pocket.
constexpr Line alreadyPickpocketed() {
    return {"ERR_ALREADY_PICKPOCKETED", "Your target has already had its pockets picked"};
}

/// Whether 0x006d53b0 takes a loot answer at all. `asked` is the loot the
/// player asked for (+0x18e0: set by CMSG_LOOT 0x006dad90/0x006dac40, by
/// opening an item 0x006dcd70, by the player's open-lock cast on a chest
/// 0x006d6520). An answer for that guid is taken; with nothing asked, only
/// the kinds no request names - pickpocketing 2, fishing 3, disenchanting 4,
/// skinning 6, prospecting 7, milling 8. Anything else is refused: a loot
/// is released again (CMSG_LOOT_RELEASE for a type other than 0) and the
/// asked guid forgotten.
constexpr bool answerTaken(uint64_t asked, uint64_t guid, uint8_t lootType) {
    if (asked != 0) return guid == asked;
    return lootType == 2 || lootType == 3 || lootType == 4 || lootType == 6 ||
           lootType == 7 || lootType == 8;
}

/// A refusal of the asked loot whose line 0x006d53b0 says and returns at
/// once, keeping +0x18e0 (PLAYER_NOT_FOUND 10, MASTER_INV_FULL 12,
/// MASTER_UNIQUE_ITEM 13, MASTER_OTHER 14, NOT_WHILE_SHAPESHIFTED 16); every
/// other reason forgets it.
constexpr bool refusalKeepsAsked(uint8_t reason) {
    return reason == 10 || reason == 12 || reason == 13 || reason == 14 || reason == 16;
}

}  // namespace wowee::game::loot_error
