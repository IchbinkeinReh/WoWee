#pragma once

#include <cstdint>
#include <string>

// The results the character screen gets from the world server, as 12340's
// realm connection reads them. Its dispatcher 0x00464f50 hands SMSG_CHAR_CREATE
// (0x00464780), SMSG_CHAR_DELETE (0x004647b0) and SMSG_CHARACTER_LOGIN_FAILED
// (0x00464460) one byte each to the ClientConnection (vtable at 0x00a307f8):
// +0x50 = 0x006b15c0, +0x54 = 0x006b1a10, +0x58 = 0x006b2070. The response
// codes are named by the table at 0x00ad91f0 (0x2f CHAR_CREATE_SUCCESS ...
// 0x56 CHAR_LOGIN_LOCKED_BY_MOBILE_AH).
//
// The texts are WoWee's own (its character screen is its own), one per code
// the original names. The WotLK rules are 12340's; the Classic / TBC ones are
// what WoWee did before, as no client of those builds was read for them.
namespace wowee::game::char_screen_results {

/// 0x006b15c0: success only for 0x2f (CHAR_CREATE_SUCCESS). 0x2e
/// (CHAR_CREATE_IN_PROGRESS) is a result like the errors.
inline bool createSucceeded(uint8_t code, bool wotlk) {
    if (wotlk) return code == 0x2f;
    return code == 0x2f || code == 0x2e;
}

/// 0x006b1a10: success only for 0x47 (CHAR_DELETE_SUCCESS).
inline bool deleteSucceeded(uint8_t code, bool wotlk) {
    if (wotlk) return code == 0x47;
    return code == 0x00 || code == 0x47;
}

/// The text for a delete that did not succeed.
inline std::string deleteFailureText(uint8_t code, bool wotlk) {
    if (wotlk) {
        switch (code) {
            case 0x46: return "Deleting character...";                                     // CHAR_DELETE_IN_PROGRESS
            case 0x48: return "Delete failed.";                                            // CHAR_DELETE_FAILED
            case 0x49: return "Delete failed: the character is locked for a transfer.";    // ..._LOCKED_FOR_TRANSFER
            case 0x4a: return "Delete failed: character is a guild leader. Transfer leadership first.";  // ..._GUILD_LEADER
            case 0x4b: return "Delete failed: character is an arena team captain.";        // ..._ARENA_CAPTAIN
            default: break;
        }
    } else {
        switch (code) {
            case 0x31: return "Delete failed: character is a guild leader. Transfer leadership first.";
            case 0x32: return "Delete failed: character is in an arena team.";
            case 0x3a: return "Delete failed: character has mail. Check mailbox first.";
            default: break;
        }
    }
    return "Delete failed (server error code " + std::to_string(static_cast<int>(code)) + ").";
}

/// 0x006b2070: the packet's byte 1..8 is CHAR_LOGIN_NO_WORLD (0x4e) ..
/// CHAR_LOGIN_LOCKED_BY_MOBILE_AH (0x56), skipping CHAR_LOGIN_FAILED (0x51)
/// between 3 and 4; 0 and every other byte are CHAR_LOGIN_FAILED.
inline const char* loginFailedText(uint8_t reason) {
    switch (reason) {
        case 1: return "World server is down";              // CHAR_LOGIN_NO_WORLD
        case 2: return "Duplicate character";               // CHAR_LOGIN_DUPLICATE_CHARACTER
        case 3: return "No instance servers";               // CHAR_LOGIN_NO_INSTANCES
        case 4: return "Login disabled";                    // CHAR_LOGIN_DISABLED
        case 5: return "Character not found";               // CHAR_LOGIN_NO_CHARACTER
        case 6: return "Locked for transfer";               // CHAR_LOGIN_LOCKED_FOR_TRANSFER
        case 7: return "Locked by billing";                 // CHAR_LOGIN_LOCKED_BY_BILLING
        case 8: return "Locked by the mobile auction house"; // CHAR_LOGIN_LOCKED_BY_MOBILE_AH
        default: return "Login failed";                     // CHAR_LOGIN_FAILED
    }
}

}  // namespace wowee::game::char_screen_results
