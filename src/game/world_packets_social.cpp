#include "game/world_packets.hpp"
#include "game/visible_item_fields.hpp"   // visibleItemEntryField
#include "game/packed_time.hpp"
#include "game/packet_parsers.hpp"
#include "game/opcodes.hpp"
#include "game/character.hpp"
#include "game/game_utils.hpp"
#include "auth/crypto.hpp"
#include "core/logger.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <sstream>
#include <iomanip>
#include <zlib.h>

namespace wowee {
namespace game {

network::Packet MessageChatPacket::build(ChatType type,
                                          ChatLanguage language,
                                          const std::string& message,
                                          const std::string& target) {
    network::Packet packet(wireOpcode(Opcode::CMSG_MESSAGECHAT));

    // Write chat type
    packet.writeUInt32(static_cast<uint32_t>(type));

    // Write language
    packet.writeUInt32(static_cast<uint32_t>(language));

    // Write target (for whispers) or channel name
    if (type == ChatType::WHISPER) {
        packet.writeString(target);
    } else if (type == ChatType::CHANNEL) {
        packet.writeString(target);  // Channel name
    }

    // Write message
    packet.writeString(message);

    LOG_DEBUG("Built CMSG_MESSAGECHAT packet");
    LOG_DEBUG("  Type: ", static_cast<int>(type));
    LOG_DEBUG("  Language: ", static_cast<int>(language));
    LOG_DEBUG("  Message: ", message);

    return packet;
}

bool decodeAddonChatPayload(const MessageChatData& data,
                            std::string& prefix,
                            std::string& payload) {
    prefix.clear();
    payload.clear();

    // 0x00509dd0: a line in the addon language (-1) and no other is addon
    // traffic. Its text is split at the first tab - the prefix before it,
    // the message after; with no tab the whole text is the prefix and the
    // message is empty. A tab in a line of a spoken language is chat.
    if (data.language != ChatLanguage::ADDON) return false;
    const size_t separator = data.message.find('\t');
    if (separator == std::string::npos) {
        prefix = data.message;
        return true;
    }
    prefix = data.message.substr(0, separator);
    payload = data.message.substr(separator + 1);
    return true;
}

const char* addonChatDistribution(ChatType type) {
    // 0x00509dd0's switch on the chat type for CHAT_MSG_ADDON's third value.
    switch (type) {
        case ChatType::PARTY: return "PARTY";
        case ChatType::RAID: return "RAID";
        case ChatType::GUILD: return "GUILD";
        case ChatType::WHISPER:
        case ChatType::WHISPER_FOREIGN:
        case ChatType::BATTLENET: return "WHISPER";
        case ChatType::BATTLEGROUND: return "BATTLEGROUND";
        default: return "UNKNOWN";
    }
}

bool MessageChatParser::parse(network::Packet& packet, MessageChatData& data, bool tbcLayout) {
    // SMSG_MESSAGECHAT format (WoW 3.3.5a):
    // uint8 type
    // uint32 language
    // uint64 senderGuid
    // uint32 unknown (always 0)
    // [type-specific data]
    // uint32 messageLength
    // string message
    // uint8 chatTag

    if (packet.getSize() < 15) {
        LOG_ERROR("SMSG_MESSAGECHAT packet too small: ", packet.getSize(), " bytes");
        return false;
    }

    // Read chat type
    uint8_t typeVal = packet.readUInt8();
    data.type = static_cast<ChatType>(typeVal);

    // Read language
    uint32_t langVal = packet.readUInt32();
    data.language = static_cast<ChatLanguage>(langVal);

    // Read sender GUID
    data.senderGuid = packet.readUInt64();

    // The dword after the guid, which a spam report sends back (0x0050dfd0).
    data.senderFlags = packet.readUInt32();

    // Type-specific data
    // WoW 3.3.5 SMSG_MESSAGECHAT format: after senderGuid+unk, most types
    // have a receiverGuid (uint64). Some types have extra fields before it.
    switch (data.type) {
        case ChatType::MONSTER_SAY:
        case ChatType::MONSTER_YELL:
        case ChatType::MONSTER_EMOTE:
        case ChatType::MONSTER_WHISPER:
        case ChatType::MONSTER_PARTY:
        case ChatType::RAID_BOSS_EMOTE:
        case ChatType::RAID_BOSS_WHISPER:
        case ChatType::BATTLENET: {
            // Length-prefixed, bounds-checked against the packet, terminator stripped.
            packet.readSizedString(data.senderName);
            // Read receiver GUID (NamedGuid: guid + optional name for non-player targets)
            data.receiverGuid = packet.readUInt64();
            {
                // 0x0050be70 (types 0xc-0x10, 0x29, 0x2a, 0x2f): the receiver's
                // name follows for a guid that is not a player's
                // ((hi & 0xF0000000) != 0, or low 0 with hi & 0xF07FFFFF 0)
                // and not a pet's ((hi & 0xF0F00000) == 0xF0400000).
                const uint32_t hi = static_cast<uint32_t>(data.receiverGuid >> 32);
                const uint32_t lo = static_cast<uint32_t>(data.receiverGuid);
                const bool named = data.receiverGuid != 0 &&
                                   ((hi & 0xF0000000u) != 0 || (lo == 0 && (hi & 0xF07FFFFFu) == 0)) &&
                                   (hi & 0xF0F00000u) != 0xF0400000u;
                if (named) {
                    // The receiver's name, which an NPC's $n is filled from.
                    // Bounds-checked: a length past the end walked the read
                    // position off the buffer, and the message length below
                    // then read a clamped zero, passed its own bounds test on
                    // the strength of it, and delivered an empty monster line
                    // that no server ever sent. A name this long is a lie
                    // about the packet, so refuse the packet.
                    const uint32_t recvNameLen = packet.readUInt32();
                    if (recvNameLen > packet.getRemainingSize()) return false;
                    data.receiverName.clear();
                    for (uint32_t i = 0; i < recvNameLen; ++i) {
                        const char c = static_cast<char>(packet.readUInt8());
                        if (c != '\0') data.receiverName.push_back(c);
                    }
                }
            }
            break;
        }

        case ChatType::CHANNEL: {
            // Read channel name, then receiver GUID
            data.channelName = packet.readString();
            data.receiverGuid = packet.readUInt64();
            break;
        }

        case ChatType::ACHIEVEMENT:
        case ChatType::GUILD_ACHIEVEMENT: {
            // Read target GUID
            data.receiverGuid = packet.readUInt64();
            break;
        }

        case ChatType::WHISPER:
        case ChatType::WHISPER_INFORM: {
            // TBC and WotLK both place the receiver GUID directly before
            // messageLen. Names are resolved separately from player GUIDs.
            data.receiverGuid = packet.readUInt64();
            break;
        }

        case ChatType::BG_SYSTEM_NEUTRAL:
        case ChatType::BG_SYSTEM_ALLIANCE:
        case ChatType::BG_SYSTEM_HORDE: {
            if (tbcLayout) {
                // As it was read for 2.4.3, which this does not touch.
                data.type = ChatType::SYSTEM;
                break;
            }
            // 0x0050be70: the target's guid, and its name after it when it
            // is not a player's. Read as nothing, the guid was taken for the
            // message length and every battleground announcement came out
            // empty; and they keep their own type, CHAT_MSG_BG_SYSTEM_*, in
            // their own colours, rather than passing as system lines.
            data.receiverGuid = packet.readUInt64();
            const uint32_t hi = static_cast<uint32_t>(data.receiverGuid >> 32);
            const uint32_t lo = static_cast<uint32_t>(data.receiverGuid);
            if (data.receiverGuid != 0 &&
                ((hi & 0xF0000000u) != 0 || (lo == 0 && (hi & 0xF07FFFFFu) == 0))) {
                if (!packet.readSizedString(data.receiverName)) return false;
            }
            break;
        }

        case ChatType::WHISPER_FOREIGN:
            if (tbcLayout) {
                data.receiverGuid = packet.readUInt64();
                break;
            }
            // The sender's name, then the receiver - and from there on it is
            // a whisper (0x0050be70 makes it type 7).
            if (!packet.readSizedString(data.senderName)) return false;
            data.receiverGuid = packet.readUInt64();
            data.type = ChatType::WHISPER;
            data.foreignWhisper = true;
            break;

        default:
            // SAY, GUILD, PARTY, YELL, WHISPER, WHISPER_INFORM, RAID, etc.
            // All have receiverGuid (typically senderGuid repeated)
            data.receiverGuid = packet.readUInt64();
            break;
    }

    // Read message length.
    //
    // Asked for before it is read, because readUInt32 answers 0 past the end
    // rather than failing - and a zero passes the bounds test below on its own
    // strength, delivering an empty line no server sent. Every field above
    // consumes bytes on the packet's word for how many, so a packet that has
    // run out by here is one that has already been walked off its own end.
    if (!packet.hasRemaining(4)) return false;
    uint32_t messageLen = packet.readUInt32();
    if (messageLen > packet.getRemainingSize()) return false;

    // Read message
    if (messageLen > 0 && messageLen < 8192) {
        data.message.resize(messageLen);
        for (uint32_t i = 0; i < messageLen; ++i) {
            data.message[i] = static_cast<char>(packet.readUInt8());
        }
        // Strip trailing null terminator (servers include it in messageLen)
        if (!data.message.empty() && data.message.back() == '\0') {
            data.message.pop_back();
        }
    }

    // Read chat tag
    data.chatTag = packet.readUInt8();

    // WotLK appends the achievement ID after chatTag. The message itself is a
    // client-format template ("%s has earned the achievement $a"), so dropping
    // this field leaves the client unable to expand $a.
    if ((data.type == ChatType::ACHIEVEMENT ||
         data.type == ChatType::GUILD_ACHIEVEMENT) && packet.hasRemaining(4)) {
        data.achievementId = packet.readUInt32();
    }

    LOG_DEBUG("Parsed SMSG_MESSAGECHAT:");
    LOG_DEBUG("  Type: ", getChatTypeString(data.type));
    LOG_DEBUG("  Language: ", static_cast<int>(data.language));
    LOG_DEBUG("  Sender GUID: 0x", std::hex, data.senderGuid, std::dec);
    if (!data.senderName.empty()) {
        LOG_DEBUG("  Sender name: ", data.senderName);
    }
    if (!data.channelName.empty()) {
        LOG_DEBUG("  Channel: ", data.channelName);
    }
    LOG_DEBUG("  Message: ", data.message);
    LOG_DEBUG("  Chat tag: 0x", std::hex, static_cast<int>(data.chatTag), std::dec);

    return true;
}

bool gmChatCarriesSenderName(uint8_t type) {
    switch (static_cast<ChatType>(type)) {
        case ChatType::MONSTER_SAY: case ChatType::MONSTER_PARTY: case ChatType::MONSTER_YELL:
        case ChatType::MONSTER_WHISPER: case ChatType::MONSTER_EMOTE:
        case ChatType::RAID_BOSS_EMOTE: case ChatType::RAID_BOSS_WHISPER: case ChatType::BATTLENET:
        case ChatType::WHISPER_FOREIGN:
        case ChatType::BG_SYSTEM_NEUTRAL: case ChatType::BG_SYSTEM_ALLIANCE: case ChatType::BG_SYSTEM_HORDE:
        case ChatType::ACHIEVEMENT: case ChatType::GUILD_ACHIEVEMENT:
            return false;
        default:
            return true;
    }
}

const char* getChatTypeString(ChatType type) {
    switch (type) {
        case ChatType::SYSTEM: return "SYSTEM";
        case ChatType::SAY: return "SAY";
        case ChatType::PARTY: return "PARTY";
        case ChatType::RAID: return "RAID";
        case ChatType::GUILD: return "GUILD";
        case ChatType::OFFICER: return "OFFICER";
        case ChatType::YELL: return "YELL";
        case ChatType::WHISPER: return "WHISPER";
        case ChatType::WHISPER_FOREIGN: return "WHISPER_FOREIGN";
        case ChatType::WHISPER_INFORM: return "WHISPER_INFORM";
        case ChatType::EMOTE: return "EMOTE";
        case ChatType::TEXT_EMOTE: return "TEXT_EMOTE";
        case ChatType::MONSTER_SAY: return "MONSTER_SAY";
        case ChatType::MONSTER_PARTY: return "MONSTER_PARTY";
        case ChatType::MONSTER_YELL: return "MONSTER_YELL";
        case ChatType::MONSTER_WHISPER: return "MONSTER_WHISPER";
        case ChatType::MONSTER_EMOTE: return "MONSTER_EMOTE";
        case ChatType::CHANNEL: return "CHANNEL";
        case ChatType::CHANNEL_JOIN: return "CHANNEL_JOIN";
        case ChatType::CHANNEL_LEAVE: return "CHANNEL_LEAVE";
        case ChatType::CHANNEL_LIST: return "CHANNEL_LIST";
        case ChatType::CHANNEL_NOTICE: return "CHANNEL_NOTICE";
        case ChatType::CHANNEL_NOTICE_USER: return "CHANNEL_NOTICE_USER";
        case ChatType::AFK: return "AFK";
        case ChatType::DND: return "DND";
        case ChatType::IGNORED: return "IGNORED";
        case ChatType::SKILL: return "SKILL";
        case ChatType::LOOT: return "LOOT";
        case ChatType::BG_SYSTEM_NEUTRAL: return "BG_SYSTEM_NEUTRAL";
        case ChatType::BG_SYSTEM_ALLIANCE: return "BG_SYSTEM_ALLIANCE";
        case ChatType::BG_SYSTEM_HORDE: return "BG_SYSTEM_HORDE";
        case ChatType::RAID_LEADER: return "RAID_LEADER";
        case ChatType::RAID_WARNING: return "RAID_WARNING";
        case ChatType::RAID_BOSS_EMOTE: return "RAID_BOSS_EMOTE";
        case ChatType::RAID_BOSS_WHISPER: return "RAID_BOSS_WHISPER";
        case ChatType::BATTLEGROUND: return "BATTLEGROUND";
        case ChatType::BATTLEGROUND_LEADER: return "BATTLEGROUND_LEADER";
        case ChatType::MONEY: return "MONEY";
        case ChatType::OPENING: return "OPENING";
        case ChatType::TRADESKILLS: return "TRADESKILLS";
        case ChatType::PET_INFO: return "PET_INFO";
        case ChatType::COMBAT_MISC_INFO: return "COMBAT_MISC_INFO";
        case ChatType::COMBAT_XP_GAIN: return "COMBAT_XP_GAIN";
        case ChatType::COMBAT_HONOR_GAIN: return "COMBAT_HONOR_GAIN";
        case ChatType::COMBAT_FACTION_CHANGE: return "COMBAT_FACTION_CHANGE";
        case ChatType::FILTERED: return "FILTERED";
        case ChatType::RESTRICTED: return "RESTRICTED";
        case ChatType::ACHIEVEMENT: return "ACHIEVEMENT";
        case ChatType::GUILD_ACHIEVEMENT: return "GUILD_ACHIEVEMENT";
        case ChatType::BATTLENET: return "BATTLENET";
        case ChatType::ARENA_POINTS: return "ARENA_POINTS";
        case ChatType::PARTY_LEADER: return "PARTY_LEADER";
        case ChatType::TARGETICONS: return "TARGETICONS";
        default: return "UNKNOWN";
    }
}

// ============================================================
// Text Emotes
// ============================================================

network::Packet TextEmotePacket::build(uint32_t textEmoteId, uint64_t targetGuid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_TEXT_EMOTE));
    packet.writeUInt32(textEmoteId);
    packet.writeUInt32(0);  // emoteNum (unused)
    packet.writeUInt64(targetGuid);
    LOG_DEBUG("Built CMSG_TEXT_EMOTE: emoteId=", textEmoteId, " target=0x", std::hex, targetGuid, std::dec);
    return packet;
}

bool TextEmoteParser::parse(network::Packet& packet, TextEmoteData& data, bool legacyFormat) {
    size_t bytesLeft = packet.getRemainingSize();
    if (bytesLeft < 20) {
        LOG_WARNING("SMSG_TEXT_EMOTE too short: ", bytesLeft, " bytes");
        return false;
    }

    if (legacyFormat) {
        // Classic 1.12: textEmoteId(u32) + emoteNum(u32) + senderGuid(u64)
        data.textEmoteId = packet.readUInt32();
        data.emoteNum    = packet.readUInt32();
        data.senderGuid  = packet.readUInt64();
    } else {
        // TBC/WotLK: senderGuid(u64) + textEmoteId(u32) + emoteNum(u32)
        data.senderGuid  = packet.readUInt64();
        data.textEmoteId = packet.readUInt32();
        data.emoteNum    = packet.readUInt32();
    }

    uint32_t nameLen = packet.readUInt32();
    if (nameLen > 0 && nameLen <= 256) {
        data.targetName = packet.readString();
    } else if (nameLen > 0) {
        // Implausible name length - misaligned read
        return false;
    }
    return true;
}

// ============================================================
// Channel System
// ============================================================

network::Packet JoinChannelPacket::build(const std::string& channelName, const std::string& password,
                                         uint32_t channelId, uint8_t byClient, uint8_t byPlayer) {
    network::Packet packet(wireOpcode(Opcode::CMSG_JOIN_CHANNEL));
    // The id is what makes the server treat the name as its zone channel; a
    // zero joins a channel of the player's own by that name, which is how
    // "General" sent as text made a private channel called General.
    //
    // Then the two bytes 0x00507a80 was handed (its 7th and 8th arguments), in
    // that order: the client's own joins send 1 and 0 and an asked-for one
    // sends 0 and the interface's fourth argument, which the installed tree
    // always spells 1. This wrote 0 for the second of them whoever asked.
    packet.writeUInt32(channelId);
    packet.writeUInt8(byClient);
    packet.writeUInt8(byPlayer);
    packet.writeString(channelName);
    packet.writeString(password);
    LOG_DEBUG("Built CMSG_JOIN_CHANNEL: channel=", channelName);
    return packet;
}

network::Packet LeaveChannelPacket::build(const std::string& channelName, uint32_t channelId) {
    network::Packet packet(wireOpcode(Opcode::CMSG_LEAVE_CHANNEL));
    packet.writeUInt32(channelId);
    packet.writeString(channelName);
    LOG_DEBUG("Built CMSG_LEAVE_CHANNEL: channel=", channelName);
    return packet;
}

bool ChannelNotifyParser::parse(network::Packet& packet, ChannelNotifyData& data) {
    size_t bytesLeft = packet.getRemainingSize();
    if (bytesLeft < 2) {
        LOG_WARNING("SMSG_CHANNEL_NOTIFY too short");
        return false;
    }
    data.notifyType = static_cast<ChannelNotifyType>(packet.readUInt8());
    data.channelName = packet.readString();
    // What follows the name depends on the type, as 0x0050e120 reads it. It
    // used to be "a guid if eight bytes are left", which took YOU_JOINED's
    // flags, channel id and instance for a guid and lost all three - and the
    // channel id is what says which zone channel was joined.
    const auto has = [&](size_t n) { return packet.hasRemaining(n); };
    const auto guid = [&](uint64_t& out) { if (has(8)) out = packet.readUInt64(); };
    switch (static_cast<uint8_t>(data.notifyType)) {
        case 0x02:  // YOU_JOINED: flags, id, instance
            if (has(1)) data.channelFlags = packet.readUInt8();
            if (has(4)) data.zoneChannelId = packet.readUInt32();
            if (has(4)) data.instanceId = packet.readUInt32();
            break;
        case 0x03:  // YOU_LEFT: id, constant
            if (has(4)) data.zoneChannelId = packet.readUInt32();
            if (has(1)) data.constant = packet.readUInt8() != 0;
            break;
        case 0x00: case 0x01:  // PLAYER_JOINED, PLAYER_LEFT
        case 0x07: case 0x08:  // PASSWORD_CHANGED, OWNER_CHANGED
        case 0x0D: case 0x0E: case 0x0F: case 0x10:  // announcements, moderation
        case 0x17: case 0x18:  // PLAYER_ALREADY_MEMBER, INVITE
        case 0x22: case 0x23: case 0x24:  // voice
            guid(data.senderGuid);
            break;
        case 0x0C:  // MODE_CHANGE: who, old flags, new flags
            guid(data.senderGuid);
            // The flags before and after.
            if (has(1)) data.oldMemberFlags = packet.readUInt8();
            if (has(1)) data.newMemberFlags = packet.readUInt8();
            break;
        case 0x12: case 0x14: case 0x15:  // PLAYER_KICKED, PLAYER_BANNED, PLAYER_UNBANNED
            guid(data.senderGuid);
            guid(data.targetGuid);
            break;
        case 0x09: case 0x0B: case 0x16: case 0x1D: case 0x1E:  // named players
            if (has(1)) data.playerName = packet.readString();
            break;
        default:
            break;
    }
    return true;
}

// ============================================================
// Foundation - Targeting, Name Queries
// ============================================================

network::Packet SetSelectionPacket::build(uint64_t targetGuid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_SET_SELECTION));
    packet.writeUInt64(targetGuid);
    LOG_DEBUG("Built CMSG_SET_SELECTION: target=0x", std::hex, targetGuid, std::dec);
    return packet;
}

network::Packet SetActiveMoverPacket::build(uint64_t guid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_SET_ACTIVE_MOVER));
    packet.writeUInt64(guid);
    LOG_DEBUG("Built CMSG_SET_ACTIVE_MOVER: guid=0x", std::hex, guid, std::dec);
    return packet;
}

network::Packet VehiclePackets::requestExit() {
    return network::Packet(wireOpcode(Opcode::CMSG_REQUEST_VEHICLE_EXIT));
}

network::Packet VehiclePackets::requestPrevSeat() {
    return network::Packet(wireOpcode(Opcode::CMSG_REQUEST_VEHICLE_PREV_SEAT));
}

network::Packet VehiclePackets::requestNextSeat() {
    return network::Packet(wireOpcode(Opcode::CMSG_REQUEST_VEHICLE_NEXT_SEAT));
}

network::Packet VehiclePackets::requestSwitchSeat(uint64_t vehicleGuid, uint8_t seat) {
    network::Packet packet(wireOpcode(Opcode::CMSG_REQUEST_VEHICLE_SWITCH_SEAT));
    packet.writePackedGuid(vehicleGuid);  // 0x0076dd00
    packet.writeUInt8(seat);              // 0x0047afe0
    return packet;
}

network::Packet VehiclePackets::ejectPassenger(uint64_t passengerGuid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_CONTROLLER_EJECT_PASSENGER));
    packet.writeUInt64(passengerGuid);  // 0x0047b100
    return packet;
}

network::Packet VehiclePackets::changeSeatsOnControlledVehicle(uint64_t moverGuid, const MovementInfo& wire,
                                                               uint64_t vehicleGuid, uint8_t seat) {
    network::Packet packet(wireOpcode(Opcode::CMSG_CHANGE_SEATS_ON_CONTROLLED_VEHICLE));
    packet.writePackedGuid(moverGuid);                  // 0x0071ef80
    MovementPacket::writeMovementPayload(packet, wire);  // 0x007164b0
    packet.writePackedGuid(vehicleGuid);                // 0x0071f0c0: 0x0076dd00
    packet.writeUInt8(seat);                            // 0x0047afe0
    return packet;
}

network::Packet VehiclePackets::dismissControlledVehicle(uint64_t moverGuid, const MovementInfo& wire) {
    network::Packet packet(wireOpcode(Opcode::CMSG_DISMISS_CONTROLLED_VEHICLE));
    packet.writePackedGuid(moverGuid);
    MovementPacket::writeMovementPayload(packet, wire);
    return packet;
}

network::Packet VehiclePackets::farSight(bool on) {
    network::Packet packet(wireOpcode(Opcode::CMSG_FAR_SIGHT));
    packet.writeUInt8(on ? 1 : 0);  // 0x0047afe0
    return packet;
}

network::Packet InspectPacket::build(uint64_t targetGuid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_INSPECT));
    // A full uint64 in every version: 12340's NotifyInspect (0x00522870)
    // writes the guid with 0x0047b100 (8 bytes), and the realm reads 8 -
    // a packed guid left CMSG_INSPECT unanswered (T551/T552).
    packet.writeUInt64(targetGuid);
    LOG_DEBUG("Built CMSG_INSPECT: target=0x", std::hex, targetGuid, std::dec);
    return packet;
}

network::Packet QueryInspectAchievementsPacket::build(uint64_t targetGuid) {
    // CMSG_QUERY_INSPECT_ACHIEVEMENTS: PackedGuid targetGuid
    network::Packet packet(wireOpcode(Opcode::CMSG_QUERY_INSPECT_ACHIEVEMENTS));
    packet.writePackedGuid(targetGuid);
    LOG_DEBUG("Built CMSG_QUERY_INSPECT_ACHIEVEMENTS: target=0x", std::hex, targetGuid, std::dec);
    return packet;
}

// ============================================================
// Server Info Commands
// ============================================================

network::Packet QueryTimePacket::build() {
    network::Packet packet(wireOpcode(Opcode::CMSG_QUERY_TIME));
    LOG_DEBUG("Built CMSG_QUERY_TIME");
    return packet;
}

bool QueryTimeResponseParser::parse(network::Packet& packet, QueryTimeResponseData& data) {
    // The time alone is the whole packet before WotLK. Turtle's own server
    // builds it four bytes long - WorldPacket(SMSG_QUERY_TIME_RESPONSE, 4)
    // carrying time(nullptr) and nothing else - and the daily-reset countdown
    // beside it is later. Demanding both dropped the response whole, so the
    // client never learned the server's time from the one packet that carries
    // it. Same shape as SMSG_PLAYED_TIME below, and for the same reason.
    if (!packet.hasRemaining(4)) {
        LOG_WARNING("SMSG_QUERY_TIME_RESPONSE: packet too small (", packet.getSize(), " bytes)");
        return false;
    }

    data.serverTime = packet.readUInt32();
    data.timeOffset = packet.hasRemaining(4) ? packet.readUInt32() : 0;
    LOG_DEBUG("Parsed SMSG_QUERY_TIME_RESPONSE: time=", data.serverTime, " offset=", data.timeOffset);
    return true;
}

network::Packet RequestPlayedTimePacket::build(bool sendToChat) {
    network::Packet packet(wireOpcode(Opcode::CMSG_PLAYED_TIME));
    packet.writeUInt8(sendToChat ? 1 : 0);
    LOG_DEBUG("Built CMSG_PLAYED_TIME: sendToChat=", sendToChat);
    return packet;
}

bool PlayedTimeParser::parse(network::Packet& packet, PlayedTimeData& data) {
    // Classic/Turtle may omit the trailing trigger-message byte and send only
    // totalTime(4) + levelTime(4). Later expansions append triggerMsg(1).
    if (!packet.hasRemaining(8)) {
        LOG_WARNING("SMSG_PLAYED_TIME: packet too small (", packet.getSize(), " bytes)");
        return false;
    }

    data.totalTimePlayed = packet.readUInt32();
    data.levelTimePlayed = packet.readUInt32();
    data.triggerMessage = (packet.hasRemaining(1)) && (packet.readUInt8() != 0);
    LOG_DEBUG("Parsed SMSG_PLAYED_TIME: total=", data.totalTimePlayed, " level=", data.levelTimePlayed);
    return true;
}

network::Packet WhoPacket::build(const who_filter::Request& r) {
    network::Packet packet(wireOpcode(Opcode::CMSG_WHO));
    packet.writeUInt32(r.minLevel);
    packet.writeUInt32(r.maxLevel);
    packet.writeString(r.name);
    packet.writeString(r.guild);
    packet.writeUInt32(r.raceMask);
    packet.writeUInt32(r.classMask);
    packet.writeUInt32(static_cast<uint32_t>(r.zones.size()));
    for (uint32_t zone : r.zones) packet.writeUInt32(zone);
    packet.writeUInt32(static_cast<uint32_t>(r.strings.size()));
    for (const auto& s : r.strings) packet.writeString(s);
    LOG_DEBUG("Built CMSG_WHO: levels ", r.minLevel, "-", r.maxLevel, " name=", r.name);
    return packet;
}

bool WhoResultParser::parse(network::Packet& packet, bool hasGender, std::vector<WhoEntry>& rows,
                            uint32_t& displayCount, uint32_t& onlineCount) {
    rows.clear();
    if (!packet.hasRemaining(8)) return false;
    displayCount = packet.readUInt32();
    onlineCount = packet.readUInt32();
    for (uint32_t i = 0; i < displayCount; ++i) {
        if (!packet.hasRemaining(1)) return false;
        WhoEntry e;
        e.name = packet.readString();
        e.guildName = packet.readString();
        if (!packet.hasRemaining(hasGender ? 17 : 16)) return false;
        e.level = packet.readUInt32();
        e.classId = packet.readUInt32();
        e.raceId = packet.readUInt32();
        if (hasGender) e.gender = packet.readUInt8();
        e.zoneId = packet.readUInt32();
        if (rows.size() < kMaxRows) rows.push_back(std::move(e));
    }
    return true;
}

// ============================================================
// Social Commands
// ============================================================

network::Packet AddFriendPacket::build(const std::string& playerName, const std::string& note) {
    network::Packet packet(wireOpcode(Opcode::CMSG_ADD_FRIEND));
    packet.writeString(playerName);
    packet.writeString(note);
    LOG_DEBUG("Built CMSG_ADD_FRIEND: player=", playerName);
    return packet;
}

network::Packet DelFriendPacket::build(uint64_t friendGuid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_DEL_FRIEND));
    packet.writeUInt64(friendGuid);
    LOG_DEBUG("Built CMSG_DEL_FRIEND: guid=0x", std::hex, friendGuid, std::dec);
    return packet;
}

network::Packet SetContactNotesPacket::build(uint64_t friendGuid, const std::string& note) {
    network::Packet packet(wireOpcode(Opcode::CMSG_SET_CONTACT_NOTES));
    packet.writeUInt64(friendGuid);
    packet.writeString(note);
    LOG_DEBUG("Built CMSG_SET_CONTACT_NOTES: guid=0x", std::hex, friendGuid, std::dec);
    return packet;
}

bool FriendStatusParser::parse(network::Packet& packet, FriendStatusData& data) {
    // Validate minimum packet size: status(1) + guid(8)
    if (!packet.hasRemaining(9)) {
        LOG_WARNING("SMSG_FRIEND_STATUS: packet too small (", packet.getSize(), " bytes)");
        return false;
    }

    data.status = packet.readUInt8();
    data.guid = packet.readUInt64();
    // What follows depends on the result, and SocialMgr::SendFriendStatus
    // writes it in two separate switches rather than one:
    //
    //   FRIEND_ADDED_ONLINE / FRIEND_ADDED_OFFLINE  -> the note
    //   FRIEND_ADDED_ONLINE / FRIEND_ONLINE         -> status, area, level, class
    //
    // so an add-while-online carries both, in that order. This used to read a
    // note and one byte when the result was 1 - which is FRIEND_LIST_FULL and
    // carries nothing at all - and read nothing for the two results that
    // actually have a body. A friend coming online brought their area, level
    // and class every time and none of it was taken.
    constexpr uint8_t kFriendOnline = 0x02;
    constexpr uint8_t kFriendAddedOnline = 0x06;
    constexpr uint8_t kFriendAddedOffline = 0x07;
    if (data.status == kFriendAddedOnline || data.status == kFriendAddedOffline) {
        if (packet.hasData()) data.note = packet.readString();
    }
    if (data.status == kFriendAddedOnline || data.status == kFriendOnline) {
        if (packet.hasRemaining(13)) {
            data.chatFlag = packet.readUInt8();
            data.areaId = packet.readUInt32();
            data.level = packet.readUInt32();
            data.classId = packet.readUInt32();
        }
    }
    LOG_DEBUG("Parsed SMSG_FRIEND_STATUS: status=", static_cast<int>(data.status), " guid=0x", std::hex, data.guid, std::dec);
    return true;
}

network::Packet AddIgnorePacket::build(const std::string& playerName) {
    network::Packet packet(wireOpcode(Opcode::CMSG_ADD_IGNORE));
    packet.writeString(playerName);
    LOG_DEBUG("Built CMSG_ADD_IGNORE: player=", playerName);
    return packet;
}

network::Packet DelIgnorePacket::build(uint64_t ignoreGuid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_DEL_IGNORE));
    packet.writeUInt64(ignoreGuid);
    LOG_DEBUG("Built CMSG_DEL_IGNORE: guid=0x", std::hex, ignoreGuid, std::dec);
    return packet;
}

// The name goes out as the client writes it (0x006b62c0 → 0x3db): one string,
// nothing in front of it.
network::Packet AddVoiceIgnorePacket::build(const std::string& playerName) {
    network::Packet packet(wireOpcode(Opcode::CMSG_ADD_VOICE_IGNORE));
    packet.writeString(playerName);
    LOG_DEBUG("Built CMSG_ADD_VOICE_IGNORE: player=", playerName);
    return packet;
}

// And the GUID as a pair of dwords (0x006b7120 → FUN_006b6410 → 0x3dc), which
// is how the client's mute array holds it.
network::Packet DelVoiceIgnorePacket::build(uint64_t muteGuid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_DEL_VOICE_IGNORE));
    packet.writeUInt64(muteGuid);
    LOG_DEBUG("Built CMSG_DEL_VOICE_IGNORE: guid=0x", std::hex, muteGuid, std::dec);
    return packet;
}

network::Packet ComplainPacket::build(uint64_t targetGuid, uint32_t senderFlags, uint32_t chatType,
                                      uint32_t zoneChannelId, uint32_t ageSeconds, const std::string& description) {
    // 0x0050dfd0: 1 (a chat line), the sender, the record's +0x08, +0x17ac
    // (type), +0x17b0 (channel), now less +0x17b8 (age), +0x3c (description).
    network::Packet packet(wireOpcode(Opcode::CMSG_COMPLAIN));
    packet.writeUInt8(1);
    packet.writeUInt64(targetGuid);
    packet.writeUInt32(senderFlags);
    packet.writeUInt32(chatType);
    packet.writeUInt32(zoneChannelId);
    packet.writeUInt32(ageSeconds);
    packet.writeString(description);
    LOG_DEBUG("Built CMSG_COMPLAIN: target=0x", std::hex, targetGuid, std::dec, " type=", chatType);
    return packet;
}

// ============================================================
// Logout Commands
// ============================================================

network::Packet LogoutRequestPacket::build() {
    network::Packet packet(wireOpcode(Opcode::CMSG_LOGOUT_REQUEST));
    LOG_DEBUG("Built CMSG_LOGOUT_REQUEST");
    return packet;
}

network::Packet LogoutCancelPacket::build() {
    network::Packet packet(wireOpcode(Opcode::CMSG_LOGOUT_CANCEL));
    LOG_DEBUG("Built CMSG_LOGOUT_CANCEL");
    return packet;
}

bool LogoutResponseParser::parse(network::Packet& packet, LogoutResponseData& data) {
    // Validate minimum packet size: result(4) + instant(1)
    if (!packet.hasRemaining(5)) {
        LOG_WARNING("SMSG_LOGOUT_RESPONSE: packet too small (", packet.getSize(), " bytes)");
        return false;
    }

    data.result = packet.readUInt32();
    data.instant = packet.readUInt8();
    LOG_DEBUG("Parsed SMSG_LOGOUT_RESPONSE: result=", data.result, " instant=", static_cast<int>(data.instant));
    return true;
}

// ============================================================
// Stand State
// ============================================================

network::Packet StandStateChangePacket::build(uint8_t state) {
    network::Packet packet(wireOpcode(Opcode::CMSG_STANDSTATECHANGE));
    packet.writeUInt32(state);
    LOG_DEBUG("Built CMSG_STANDSTATECHANGE: state=", static_cast<int>(state));
    return packet;
}

network::Packet SetSheathedPacket::build(uint32_t sheathState) {
    network::Packet packet(wireOpcode(Opcode::CMSG_SET_SHEATHED));
    packet.writeUInt32(sheathState);
    return packet;
}

// ============================================================
// Action Bar
// ============================================================

network::Packet SetActionButtonPacket::build(uint8_t button, uint8_t type, uint32_t id, bool isClassic) {
    // Classic/Turtle (1.12): uint8 button + uint16 id + uint8 type + uint8 misc(0)
    //   type encoding: 0=spell, 1=item, 64=macro, 65=character's macro
    // TBC/WotLK:       uint8 button + uint32 packed (type<<24 | id)
    //   type encoding: 0x00=spell, 0x80=item, 0x40=macro, whose id has the
    //   bit over the 24 for one of the character's
    //   packed=0 means clear the slot
    network::Packet packet(wireOpcode(Opcode::CMSG_SET_ACTION_BUTTON));
    packet.writeUInt8(button);
    if (isClassic) {
        // Classic: 16-bit id, 8-bit type code, 8-bit misc
        // Map ActionBarSlot::Type (0=EMPTY,1=SPELL,2=ITEM,3=MACRO) → classic type byte
        uint8_t classicType = 0; // 0 = spell
        if (type == 2 /* ITEM */)  classicType = 1;
        if (type == 3 /* MACRO */) classicType = static_cast<uint8_t>(64 | ((id >> 24) & 1u));
        packet.writeUInt16(static_cast<uint16_t>(id));
        packet.writeUInt8(classicType);
        packet.writeUInt8(0); // misc
        LOG_DEBUG("Built CMSG_SET_ACTION_BUTTON (Classic): button=", static_cast<int>(button),
                  " id=", id, " type=", static_cast<int>(classicType));
    } else {
        // TBC/WotLK: type in bits 24–31, id in bits 0–23; packed=0 clears slot
        uint8_t packedType = 0x00; // spell
        if (type == 2 /* ITEM */)  packedType = 0x80;
        if (type == 3 /* MACRO */) packedType = 0x40;
        // An equipment set is 0x20 over its set id (0x005ab120), and set 0 is
        // a set: the action is not zero for it.
        if (type == 4 /* EQUIPMENT_SET */) packedType = 0x20;
        const bool clears = type == 0 || (id == 0 && type != 4);
        const uint32_t kept = type == 3 ? 0x01FFFFFFu : 0x00FFFFFFu;
        uint32_t packed = clears ? 0 : (static_cast<uint32_t>(packedType) << 24) | (id & kept);
        packet.writeUInt32(packed);
        LOG_DEBUG("Built CMSG_SET_ACTION_BUTTON (TBC/WotLK): button=", static_cast<int>(button),
                  " packed=0x", std::hex, packed, std::dec);
    }
    return packet;
}

// ============================================================
// Display Toggles
// ============================================================

network::Packet ShowingHelmPacket::build(bool show) {
    network::Packet packet(wireOpcode(Opcode::CMSG_SHOWING_HELM));
    packet.writeUInt8(show ? 1 : 0);
    LOG_DEBUG("Built CMSG_SHOWING_HELM: show=", show);
    return packet;
}

network::Packet ShowingCloakPacket::build(bool show) {
    network::Packet packet(wireOpcode(Opcode::CMSG_SHOWING_CLOAK));
    packet.writeUInt8(show ? 1 : 0);
    LOG_DEBUG("Built CMSG_SHOWING_CLOAK: show=", show);
    return packet;
}

// ============================================================
// PvP
// ============================================================

network::Packet TogglePvpPacket::build(std::optional<uint8_t> state) {
    network::Packet packet(wireOpcode(Opcode::CMSG_TOGGLE_PVP));
    if (state) packet.writeUInt8(*state);
    LOG_DEBUG("Built CMSG_TOGGLE_PVP");
    return packet;
}

// ============================================================
// Guild Commands
// ============================================================

network::Packet GuildInfoPacket::build() {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_INFO));
    LOG_DEBUG("Built CMSG_GUILD_INFO");
    return packet;
}

network::Packet GuildRosterPacket::build() {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_ROSTER));
    LOG_DEBUG("Built CMSG_GUILD_ROSTER");
    return packet;
}

network::Packet GuildMotdPacket::build(const std::string& motd) {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_MOTD));
    packet.writeString(motd);
    LOG_DEBUG("Built CMSG_GUILD_MOTD: ", motd);
    return packet;
}

network::Packet GuildPromotePacket::build(const std::string& playerName) {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_PROMOTE));
    packet.writeString(playerName);
    LOG_DEBUG("Built CMSG_GUILD_PROMOTE: ", playerName);
    return packet;
}

network::Packet GuildDemotePacket::build(const std::string& playerName) {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_DEMOTE));
    packet.writeString(playerName);
    LOG_DEBUG("Built CMSG_GUILD_DEMOTE: ", playerName);
    return packet;
}

network::Packet GuildLeavePacket::build() {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_LEAVE));
    LOG_DEBUG("Built CMSG_GUILD_LEAVE");
    return packet;
}

network::Packet GuildInvitePacket::build(const std::string& playerName) {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_INVITE));
    packet.writeString(playerName);
    LOG_DEBUG("Built CMSG_GUILD_INVITE: ", playerName);
    return packet;
}

network::Packet GuildQueryPacket::build(uint32_t guildId) {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_QUERY));
    packet.writeUInt32(guildId);
    LOG_DEBUG("Built CMSG_GUILD_QUERY: guildId=", guildId);
    return packet;
}

network::Packet GuildRemovePacket::build(const std::string& playerName) {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_REMOVE));
    packet.writeString(playerName);
    LOG_DEBUG("Built CMSG_GUILD_REMOVE: ", playerName);
    return packet;
}

network::Packet GuildDisbandPacket::build() {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_DISBAND));
    LOG_DEBUG("Built CMSG_GUILD_DISBAND");
    return packet;
}

network::Packet GuildLeaderPacket::build(const std::string& playerName) {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_LEADER));
    packet.writeString(playerName);
    LOG_DEBUG("Built CMSG_GUILD_LEADER: ", playerName);
    return packet;
}

network::Packet GuildSetPublicNotePacket::build(const std::string& playerName, const std::string& note) {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_SET_PUBLIC_NOTE));
    packet.writeString(playerName);
    packet.writeString(note);
    LOG_DEBUG("Built CMSG_GUILD_SET_PUBLIC_NOTE: ", playerName, " -> ", note);
    return packet;
}

network::Packet GuildSetOfficerNotePacket::build(const std::string& playerName, const std::string& note) {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_SET_OFFICER_NOTE));
    packet.writeString(playerName);
    packet.writeString(note);
    LOG_DEBUG("Built CMSG_GUILD_SET_OFFICER_NOTE: ", playerName, " -> ", note);
    return packet;
}

network::Packet GuildAcceptPacket::build() {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_ACCEPT));
    LOG_DEBUG("Built CMSG_GUILD_ACCEPT");
    return packet;
}

network::Packet GuildDeclineInvitationPacket::build() {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_DECLINE));
    LOG_DEBUG("Built CMSG_GUILD_DECLINE");
    return packet;
}

network::Packet GuildCreatePacket::build(const std::string& guildName) {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_CREATE));
    packet.writeString(guildName);
    LOG_DEBUG("Built CMSG_GUILD_CREATE: ", guildName);
    return packet;
}

network::Packet GuildAddRankPacket::build(const std::string& rankName) {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_ADD_RANK));
    packet.writeString(rankName);
    LOG_DEBUG("Built CMSG_GUILD_ADD_RANK: ", rankName);
    return packet;
}

network::Packet GuildDelRankPacket::build() {
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_DEL_RANK));
    LOG_DEBUG("Built CMSG_GUILD_DEL_RANK");
    return packet;
}

network::Packet PetitionShowlistPacket::build(uint64_t npcGuid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_PETITION_SHOWLIST));
    packet.writeUInt64(npcGuid);
    LOG_DEBUG("Built CMSG_PETITION_SHOWLIST: guid=", npcGuid);
    return packet;
}

network::Packet PetitionQueryPacket::build(uint32_t petitionId, uint64_t petitionGuid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_PETITION_QUERY));
    packet.writeUInt32(petitionId);
    packet.writeUInt64(petitionGuid);
    LOG_DEBUG("Built CMSG_PETITION_QUERY: id=", petitionId, " guid=", petitionGuid);
    return packet;
}

network::Packet PetitionBuyPacket::build(uint64_t npcGuid, const std::string& guildName,
                                         uint32_t clientIndex) {
    // Field for field as HandlePetitionBuyOpcode reads it. The previous layout
    // wrote a uint32 where the server reads a string, and skipped the ten
    // strings it reads before the index - so every field after the name was
    // out of place and clientIndex, which is the whole of what distinguishes a
    // guild charter from a five-person arena one, came off the end of the
    // packet.
    network::Packet packet(wireOpcode(Opcode::CMSG_PETITION_BUY));
    packet.writeUInt64(npcGuid);          // NPC GUID
    packet.writeUInt32(0);
    packet.writeUInt64(0);
    packet.writeString(guildName);        // the name being bought
    packet.writeString("");               // body text, which the client leaves empty
    for (int i = 0; i < 7; ++i) packet.writeUInt32(0);
    packet.writeUInt16(0);
    for (int i = 0; i < 3; ++i) packet.writeUInt32(0);
    // Ten signature slots, empty. The server reads them whatever they hold.
    for (int i = 0; i < 10; ++i) packet.writeString("");
    packet.writeUInt32(clientIndex);      // 1 = guild, arena slot + 1 otherwise
    packet.writeUInt32(0);
    LOG_DEBUG("Built CMSG_PETITION_BUY: npcGuid=", npcGuid, " name=", guildName,
              " index=", clientIndex);
    return packet;
}

bool PetitionShowlistParser::parse(network::Packet& packet, PetitionShowlistData& data) {
    if (packet.getSize() < 12) {
        LOG_ERROR("SMSG_PETITION_SHOWLIST too small: ", packet.getSize());
        return false;
    }
    data.npcGuid = packet.readUInt64();
    // One byte, not four. Reading a uint32 here swallowed the count and three
    // bytes of the first charter's index, so every field after it was three
    // bytes out of place and the cost this client showed was noise.
    const uint8_t count = packet.readUInt8();
    // Six uint32s per charter, the first of which is an index the reader also
    // did not know was there.
    for (uint8_t i = 0; i < count && packet.hasRemaining(24); ++i) {
        PetitionShowlistData::Charter charter;
        charter.index        = packet.readUInt32();
        charter.itemId       = packet.readUInt32();
        charter.displayId    = packet.readUInt32();
        charter.cost         = packet.readUInt32();
        charter.unknown      = packet.readUInt32();
        charter.requiredSigs = packet.readUInt32();
        data.charters.push_back(charter);
    }
    if (!data.charters.empty()) {
        const auto& first = data.charters.front();
        data.itemId       = first.itemId;
        data.displayId    = first.displayId;
        data.cost         = first.cost;
        data.charterType  = first.unknown;
        data.requiredSigs = first.requiredSigs;
    }
    LOG_INFO("Parsed SMSG_PETITION_SHOWLIST: npcGuid=", data.npcGuid, " cost=", data.cost);
    return true;
}

bool TurnInPetitionResultsParser::parse(network::Packet& packet, uint32_t& result) {
    if (packet.getSize() < 4) {
        LOG_ERROR("SMSG_TURN_IN_PETITION_RESULTS too small: ", packet.getSize());
        return false;
    }
    result = packet.readUInt32();
    LOG_INFO("Parsed SMSG_TURN_IN_PETITION_RESULTS: result=", result);
    return true;
}

bool GuildQueryResponseParser::parse(network::Packet& packet, GuildQueryResponseData& data) {
    if (packet.getSize() < 8) {
        LOG_ERROR("SMSG_GUILD_QUERY_RESPONSE too small: ", packet.getSize());
        return false;
    }
    data.guildId = packet.readUInt32();

    // Validate before reading guild name
    if (!packet.hasData()) {
        LOG_WARNING("GuildQueryResponseParser: truncated before guild name");
        data.guildName.clear();
        return true;
    }
    data.guildName = packet.readString();

    // Read 10 rank names with validation
    for (int i = 0; i < 10; ++i) {
        if (!packet.hasData()) {
            LOG_WARNING("GuildQueryResponseParser: truncated at rank name ", i);
            data.rankNames[i].clear();
        } else {
            data.rankNames[i] = packet.readString();
        }
    }

    // Validate before reading emblem fields (5 uint32s = 20 bytes)
    if (!packet.hasRemaining(20)) {
        LOG_WARNING("GuildQueryResponseParser: truncated before emblem data");
        data.emblemStyle = 0;
        data.emblemColor = 0;
        data.borderStyle = 0;
        data.borderColor = 0;
        data.backgroundColor = 0;
        return true;
    }

    data.emblemStyle = packet.readUInt32();
    data.emblemColor = packet.readUInt32();
    data.borderStyle = packet.readUInt32();
    data.borderColor = packet.readUInt32();
    data.backgroundColor = packet.readUInt32();

    if (packet.hasRemaining(4)) {
        data.rankCount = packet.readUInt32();
    }
    LOG_INFO("Parsed SMSG_GUILD_QUERY_RESPONSE: guild=", data.guildName, " id=", data.guildId);
    return true;
}

bool GuildInfoParser::parse(network::Packet& packet, GuildInfoData& data) {
    if (packet.getSize() < 4) {
        LOG_ERROR("SMSG_GUILD_INFO too small: ", packet.getSize());
        return false;
    }
    data.guildName = packet.readString();
    // One packed uint32, not three. Guild::SendInfo writes the creation date
    // with AppendPackedTime, so reading a day, a month and a year took twelve
    // bytes where the server sent four - the date was nonsense and the two
    // counts after it were read from the wrong offset as well.
    // Read and dropped. Nothing shows a guild's founding date since the roster
    // window went to FrameXML, but the four bytes still have to come off the
    // packet or the two counts after them are read from the wrong offset.
    packet.readUInt32();
    data.numMembers = packet.readUInt32();
    data.numAccounts = packet.readUInt32();
    LOG_INFO("Parsed SMSG_GUILD_INFO: ", data.guildName, " members=", data.numMembers);
    return true;
}

bool parseGuildRosterBody(network::Packet& packet, GuildRosterData& data,
                          const GuildRosterLayout& layout) {
    if (packet.getSize() < 4) {
        LOG_ERROR("SMSG_GUILD_ROSTER too small: ", packet.getSize());
        return false;
    }
    uint32_t numMembers = packet.readUInt32();

    // Cap members and ranks to prevent unbounded memory allocation
    const uint32_t MAX_GUILD_MEMBERS = 1000;
    if (numMembers > MAX_GUILD_MEMBERS) {
        LOG_WARNING("GuildRosterParser: numMembers capped (requested=", numMembers, ")");
        numMembers = MAX_GUILD_MEMBERS;
    }

    data.motd = packet.readString();
    data.guildInfo = packet.readString();

    if (!packet.hasRemaining(4)) {
        LOG_WARNING("GuildRosterParser: truncated before rankCount");
        data.ranks.clear();
        data.members.clear();
        return true;
    }

    // Vanilla sends ten ranks and nothing but their rights. Every expansion
    // after it sends a count, and each rank carries a gold withdrawal limit
    // and six pairs of bank tab rights as well.
    uint32_t rankCount = 10;
    if (layout.rankCount) {
        rankCount = packet.readUInt32();
        const uint32_t MAX_GUILD_RANKS = 20;
        if (rankCount > MAX_GUILD_RANKS) {
            LOG_WARNING("GuildRosterParser: rankCount capped (requested=", rankCount, ")");
            rankCount = MAX_GUILD_RANKS;
        }
    }

    data.ranks.resize(rankCount);
    for (uint32_t i = 0; i < rankCount; ++i) {
        // Validate 4 bytes before each rank rights read
        if (!packet.hasRemaining(4)) {
            LOG_WARNING("GuildRosterParser: truncated rank at index ", i);
            break;
        }
        data.ranks[i].rights = packet.readUInt32();
        if (!layout.rankCount) continue;
        if (!packet.hasRemaining(4)) {
            data.ranks[i].goldLimit = 0;
        } else {
            data.ranks[i].goldLimit = packet.readUInt32();
        }
        // 6 bank tab flags + 6 bank tab items per day. Kept rather than read
        // past: the guild bank panel asks what this rank may do with each tab,
        // and the rank editor cannot save without sending them back. The TBC
        // reader read them to stay aligned and dropped them, so a TBC guild's
        // tab permissions were all zero where the same guild's were right on
        // WotLK.
        for (int t = 0; t < 6; ++t) {
            if (!packet.hasRemaining(8)) break;
            data.ranks[i].bankTabRights[t]      = packet.readUInt32();
            data.ranks[i].bankTabSlotsPerDay[t] = packet.readUInt32();
        }
    }

    data.members.resize(numMembers);
    for (uint32_t i = 0; i < numMembers; ++i) {
        // Validate minimum bytes before reading member (guid+online+name at minimum is 9+ bytes)
        if (!packet.hasRemaining(9)) {
            LOG_WARNING("GuildRosterParser: truncated member at index ", i);
            break;
        }
        auto& m = data.members[i];
        m.guid = packet.readUInt64();
        m.statusFlags = packet.readUInt8();
        m.online = m.statusFlags != 0;

        // Validate before reading name string
        if (!packet.hasData()) {
            m.name.clear();
        } else {
            m.name = packet.readString();
        }

        // Validate before reading rank/level/class/gender/zone
        if (!packet.hasRemaining(1)) {
            m.rankIndex = 0;
            m.level = 1;
            m.classId = 0;
            m.gender = 0;
            m.zoneId = 0;
        } else {
            m.rankIndex = packet.readUInt32();
            // The gender byte arrived in WotLK. Reading one where there is
            // none does not fail - it shifts the zone, the last-online float
            // and both notes by one, and every member comes out in the wrong
            // zone carrying somebody else's note.
            const uint32_t tail = layout.gender ? 3u : 2u;
            if (!packet.hasRemaining(tail)) {
                m.level = 1;
                m.classId = 0;
                m.gender = 0;
            } else {
                m.level = packet.readUInt8();
                m.classId = packet.readUInt8();
                m.gender = layout.gender ? packet.readUInt8() : 0;
            }
            if (!packet.hasRemaining(4)) {
                m.zoneId = 0;
            } else {
                m.zoneId = packet.readUInt32();
            }
        }

        // Online status affects next fields
        if (!m.online) {
            if (!packet.hasRemaining(4)) {
                m.lastOnline = 0.0f;
            } else {
                m.lastOnline = packet.readFloat();
            }
        }

        // Read notes
        if (!packet.hasData()) {
            m.publicNote.clear();
            m.officerNote.clear();
        } else {
            m.publicNote = packet.readString();
            if (!packet.hasData()) {
                m.officerNote.clear();
            } else {
                m.officerNote = packet.readString();
            }
        }
    }
    LOG_INFO("Parsed SMSG_GUILD_ROSTER: ", numMembers, " members, motd=", data.motd);
    return true;
}

bool GuildRosterParser::parse(network::Packet& packet, GuildRosterData& data) {
    return parseGuildRosterBody(packet, data, {/*rankCount=*/.rankCount=true, /*gender=*/.gender=true});
}

bool GuildEventParser::parse(network::Packet& packet, GuildEventData& data) {
    if (packet.getSize() < 2) {
        LOG_ERROR("SMSG_GUILD_EVENT too small: ", packet.getSize());
        return false;
    }
    data.eventType = packet.readUInt8();
    data.numStrings = packet.readUInt8();
    for (uint8_t i = 0; i < data.numStrings && i < 3; ++i) {
        data.strings[i] = packet.readString();
    }
    if (packet.hasRemaining(8)) {
        data.guid = packet.readUInt64();
    }
    LOG_INFO("Parsed SMSG_GUILD_EVENT: type=", static_cast<int>(data.eventType), " strings=", static_cast<int>(data.numStrings));
    return true;
}

bool GuildInviteResponseParser::parse(network::Packet& packet, GuildInviteResponseData& data) {
    if (packet.getSize() < 2) {
        LOG_ERROR("SMSG_GUILD_INVITE too small: ", packet.getSize());
        return false;
    }
    data.inviterName = packet.readString();
    data.guildName = packet.readString();
    LOG_INFO("Parsed SMSG_GUILD_INVITE: from=", data.inviterName, " guild=", data.guildName);
    return true;
}

bool GuildCommandResultParser::parse(network::Packet& packet, GuildCommandResultData& data) {
    if (packet.getSize() < 8) {
        LOG_ERROR("SMSG_GUILD_COMMAND_RESULT too small: ", packet.getSize());
        return false;
    }
    data.command = packet.readUInt32();
    data.name = packet.readString();
    data.errorCode = packet.readUInt32();
    LOG_INFO("Parsed SMSG_GUILD_COMMAND_RESULT: cmd=", data.command, " error=", data.errorCode);
    return true;
}

// ============================================================
// Ready Check
// ============================================================

network::Packet ReadyCheckPacket::build() {
    network::Packet packet(wireOpcode(Opcode::MSG_RAID_READY_CHECK));
    LOG_DEBUG("Built MSG_RAID_READY_CHECK");
    return packet;
}

network::Packet ReadyCheckConfirmPacket::build(bool ready) {
    // The answer goes back on MSG_RAID_READY_CHECK, the same opcode that asked.
    // HandleRaidReadyCheckOpcode reads an empty body as "start a ready check"
    // and a body as "this is my answer", and broadcasts the state it finds.
    //
    // MSG_RAID_READY_CHECK_CONFIRM is a real opcode number and the server
    // registers it Handle_NULL - read and discarded - so answering a ready
    // check reached nobody. What made that hard to see is that this client
    // shows its own dialog and clears it on the click, so the answer looked
    // taken; only the rest of the group could tell it never arrived.
    network::Packet packet(wireOpcode(Opcode::MSG_RAID_READY_CHECK));
    packet.writeUInt8(ready ? 1 : 0);
    LOG_DEBUG("Built MSG_RAID_READY_CHECK answer: ready=", ready);
    return packet;
}

// ============================================================
// Duel
// ============================================================

// Both answers name the duel flag. The server reads the guid before anything
// else, and a packet too short for it is dropped unread - sent empty, as they
// were, a duel could be neither accepted nor declined.
network::Packet DuelAcceptPacket::build(uint64_t arbiterGuid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_DUEL_ACCEPTED));
    packet.writeUInt64(arbiterGuid);
    LOG_DEBUG("Built CMSG_DUEL_ACCEPTED");
    return packet;
}

network::Packet DuelCancelPacket::build(uint64_t arbiterGuid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_DUEL_CANCELLED));
    packet.writeUInt64(arbiterGuid);
    LOG_DEBUG("Built CMSG_DUEL_CANCELLED");
    return packet;
}

// ============================================================
// Party/Raid Management
// ============================================================

// The name-addressed kick, which the 12340 client's UninviteUnit does not use.
// It stays as the fallback for the one case the guid verb cannot serve: a name
// this client's own roster does not carry, which the reference client would not
// have sent at all (0x0051a7a0 resolves first and sends nothing when the walk
// answers no guid), and which would otherwise leave a typed /kick doing nothing.
//
// Sending a name under CMSG_GROUP_UNINVITE_GUID is what this used to do, and it
// is not the same packet: the server reads that one as an eight-byte guid and
// then a reason string, so the first eight characters of a name were taken as a
// guid matching nobody, and a name shorter than eight ran the read off the end
// of the buffer and had the whole request dropped. GroupUninviteGuidPacket
// below sends that verb with what it asks for.
network::Packet GroupUninvitePacket::build(const std::string& playerName) {
    network::Packet packet(wireOpcode(Opcode::CMSG_GROUP_UNINVITE));
    packet.writeString(playerName);
    LOG_DEBUG("Built CMSG_GROUP_UNINVITE for player: ", playerName);
    return packet;
}

/// The reason field as 0x0051a7a0 fills it, before the guid is sent beside it.
///
/// The binding zeroes a 256-byte buffer, and only when the argument is a
/// non-empty string does it run 0x007e1830(argument, buffer, 0x40, 0x100, 1):
/// 0x007e17f0 copies at most 255 bytes out of the argument **leaving every '|'
/// behind** - the pipe is the hyperlink marker, so a reason cannot smuggle one -
/// and then the copy is walked counting UTF-8 lead bytes and cut at the 64th.
/// Sixty-four is also the boot-vote box's own limit (`maxLetters = 64`,
/// staticpopup.lua:2774), so the cut is only ever seen coming from an add-on.
///
/// A buffer left empty is sent as an empty string: the packet is built either
/// way, so "no reason given" is a field and not an omission.
static std::string groupKickReason(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if (out.size() >= 0xFF) break;
        if (c != '|') out.push_back(c);
    }
    size_t chars = 0;
    for (size_t i = 0; i < out.size(); ++i) {
        if ((static_cast<unsigned char>(out[i]) & 0xC0) != 0x80) {
            if (chars == 0x40) { out.resize(i); break; }
            ++chars;
        }
    }
    return out;
}

network::Packet GroupUninviteGuidPacket::build(uint64_t guid, const std::string& reason) {
    network::Packet packet(wireOpcode(Opcode::CMSG_GROUP_UNINVITE_GUID));
    packet.writeUInt64(guid);
    packet.writeString(groupKickReason(reason));
    LOG_DEBUG("Built CMSG_GROUP_UNINVITE_GUID, reason: ", reason.empty() ? "(none)" : "given");
    return packet;
}

network::Packet GuildBankSetTabTextPacket::build(uint8_t tab, const std::string& text) {
    network::Packet packet(wireOpcode(Opcode::CMSG_SET_GUILD_BANK_TEXT));
    packet.writeUInt8(tab);
    packet.writeString(text);
    return packet;
}

network::Packet ChannelModerationPacket::build(Opcode op,
                                              const std::string& channelName,
                                              const std::string& targetName) {
    network::Packet packet(wireOpcode(op));
    packet.writeString(channelName);
    packet.writeString(targetName);
    return packet;
}

network::Packet GroupSetLeaderPacket::build(uint64_t guid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_GROUP_SET_LEADER));
    packet.writeUInt64(guid);
    LOG_DEBUG("Built CMSG_GROUP_SET_LEADER for guid: 0x", std::hex, guid, std::dec);
    return packet;
}

network::Packet GroupDisbandPacket::build() {
    network::Packet packet(wireOpcode(Opcode::CMSG_GROUP_DISBAND));
    LOG_DEBUG("Built CMSG_GROUP_DISBAND");
    return packet;
}

network::Packet GroupRaidConvertPacket::build() {
    network::Packet packet(wireOpcode(Opcode::CMSG_GROUP_RAID_CONVERT));
    LOG_DEBUG("Built CMSG_GROUP_RAID_CONVERT");
    return packet;
}

network::Packet SetLootMethodPacket::build(uint32_t method, uint32_t threshold, uint64_t masterLooterGuid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_LOOT_METHOD));
    // Method, master looter, threshold - in that order.
    // HandleLootMethodOpcode reads `lootMethod >> lootMaster >> lootThreshold`,
    // and the threshold was being written where the guid goes: the server took
    // the threshold and the low half of the guid as the master looter, and the
    // high half as the threshold. Setting master loot named nobody, and every
    // other method came with a quality threshold in the millions.
    packet.writeUInt32(method);
    packet.writeUInt64(masterLooterGuid);
    packet.writeUInt32(threshold);
    LOG_DEBUG("Built CMSG_LOOT_METHOD: method=", method, " threshold=", threshold,
              " masterLooter=0x", std::hex, masterLooterGuid, std::dec);
    return packet;
}

network::Packet RaidTargetUpdatePacket::build(uint8_t targetIndex, uint64_t targetGuid) {
    network::Packet packet(wireOpcode(Opcode::MSG_RAID_TARGET_UPDATE));
    packet.writeUInt8(targetIndex);
    packet.writeUInt64(targetGuid);
    LOG_DEBUG("Built MSG_RAID_TARGET_UPDATE, index: ", static_cast<uint32_t>(targetIndex), ", guid: 0x", std::hex, targetGuid, std::dec);
    return packet;
}

bool RaidTargetUpdateParser::parse(network::Packet& packet, RaidTargetUpdateData& data) {
    data = RaidTargetUpdateData{};
    if (!packet.hasRemaining(1)) return false;

    const uint8_t type = packet.readUInt8();
    if (type == 1) {
        // Full list - variable length, only the icons that are set.
        data.fullList = true;
        while (packet.hasRemaining(9)) {
            const uint8_t  icon = packet.readUInt8();
            const uint64_t guid = packet.readUInt64();
            data.marks.emplace_back(icon, guid);
        }
        return true;
    }

    // Single set. WotLK: whoGuid + icon + targetGuid (17 bytes); classic/TBC:
    // icon + targetGuid (9). Size tells them apart, so no expansion check is
    // needed and a server that differs from its era still decodes.
    // The one pair the client reads after it is the mark, and the name of the
    // player who placed it is what the client's own chat line is built from
    // (0x0050b0f0), so it is kept rather than stepped over.
    const size_t remaining = packet.getRemainingSize();
    if (remaining >= 17) {
        data.whoGuid = packet.readUInt64();
    } else if (remaining < 9) {
        return false;
    }
    const uint8_t  icon = packet.readUInt8();
    const uint64_t guid = packet.readUInt64();
    data.marks.emplace_back(icon, guid);
    return true;
}

network::Packet RequestRaidInfoPacket::build() {
    network::Packet packet(wireOpcode(Opcode::CMSG_REQUEST_RAID_INFO));
    LOG_DEBUG("Built CMSG_REQUEST_RAID_INFO");
    return packet;
}

// ============================================================
// Combat and Trade
// ============================================================

network::Packet DuelProposedPacket::build(uint64_t targetGuid) {
    // Duels are initiated via CMSG_CAST_SPELL with spell 7266 (Duel) targeted at the opponent.
    // There is no separate CMSG_DUEL_PROPOSED opcode in WoW.
    auto packet = CastSpellPacket::build(7266, targetGuid, 0);
    LOG_DEBUG("Built duel request (spell 7266) for target: 0x", std::hex, targetGuid, std::dec);
    return packet;
}

network::Packet BeginTradePacket::build() {
    network::Packet packet(wireOpcode(Opcode::CMSG_BEGIN_TRADE));
    LOG_DEBUG("Built CMSG_BEGIN_TRADE");
    return packet;
}

network::Packet CancelTradePacket::build() {
    network::Packet packet(wireOpcode(Opcode::CMSG_CANCEL_TRADE));
    LOG_DEBUG("Built CMSG_CANCEL_TRADE");
    return packet;
}

network::Packet AcceptTradePacket::build(uint32_t traderStateIndex) {
    network::Packet packet(wireOpcode(Opcode::CMSG_ACCEPT_TRADE));
    packet.writeUInt32(traderStateIndex);
    LOG_DEBUG("Built CMSG_ACCEPT_TRADE");
    return packet;
}

network::Packet SetTradeItemPacket::build(uint8_t tradeSlot, uint8_t bag, uint8_t bagSlot) {
    network::Packet packet(wireOpcode(Opcode::CMSG_SET_TRADE_ITEM));
    packet.writeUInt8(tradeSlot);
    packet.writeUInt8(bag);
    packet.writeUInt8(bagSlot);
    LOG_DEBUG("Built CMSG_SET_TRADE_ITEM slot=", static_cast<int>(tradeSlot), " bag=", static_cast<int>(bag), " bagSlot=", static_cast<int>(bagSlot));
    return packet;
}

network::Packet ClearTradeItemPacket::build(uint8_t tradeSlot) {
    network::Packet packet(wireOpcode(Opcode::CMSG_CLEAR_TRADE_ITEM));
    packet.writeUInt8(tradeSlot);
    LOG_DEBUG("Built CMSG_CLEAR_TRADE_ITEM slot=", static_cast<int>(tradeSlot));
    return packet;
}

network::Packet SetTradeGoldPacket::build(uint64_t copper) {
    network::Packet packet(wireOpcode(Opcode::CMSG_SET_TRADE_GOLD));
    // HandleSetTradeGoldOpcode reads a uint32. This wrote eight bytes, and it
    // worked only because little-endian puts the value in the low four - the
    // other four went along as trailing rubbish the server logs and ignores.
    // Money is a uint32 of copper everywhere in 3.3.5, so nothing is lost by
    // saying so; the clamp is there to say it rather than to rely on it.
    packet.writeUInt32(static_cast<uint32_t>(
        std::min<uint64_t>(copper, 0xFFFFFFFFull)));
    LOG_DEBUG("Built CMSG_SET_TRADE_GOLD copper=", copper);
    return packet;
}

network::Packet UnacceptTradePacket::build() {
    network::Packet packet(wireOpcode(Opcode::CMSG_UNACCEPT_TRADE));
    LOG_DEBUG("Built CMSG_UNACCEPT_TRADE");
    return packet;
}

network::Packet InitiateTradePacket::build(uint64_t targetGuid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_INITIATE_TRADE));
    packet.writeUInt64(targetGuid);
    LOG_DEBUG("Built CMSG_INITIATE_TRADE for target: 0x", std::hex, targetGuid, std::dec);
    return packet;
}

bool readInspectEnchantments(network::Packet& packet, std::array<uint32_t, 19>& items,
                             std::array<ItemLinkInstance, 19>& gear) {
    // Read with only the mask and the enchantments, the random property, the
    // creator and the suffix of each item were taken for the next one, and
    // every slot after the first came out of the wrong bytes.
    constexpr int kEquipmentSlots = 19;
    constexpr int kEnchantmentSlots = 12;
    bool sawGear = false;
    if (!packet.hasRemaining(4)) return false;
    const uint32_t slotMask = packet.readUInt32();
    for (int slot = 0; slot < kEquipmentSlots; ++slot) {
        if (!(slotMask & (1u << slot))) continue;
        if (!packet.hasRemaining(6)) break;
        // A negative entry is the item's id with a flag (0x006cdf30 stores
        // the magnitude).
        const int32_t entry = static_cast<int32_t>(packet.readUInt32());
        items[slot] = visibleItemEntryField(entry);
        sawGear = true;
        // The mask is over the item's twelve enchantment **blocks**, not over
        // gems: 0x006cdf30 writes one id per set bit into successive dwords of
        // the record starting at its enchantment slot, so block 0 is the
        // permanent enchant, block 1 the temporary one and blocks 2, 3 and 4
        // the three sockets - the same triples an item object's fields give
        // (blobs 16, 19 and 22/25/28).  A cleared bit moves the next block up
        // one dword all the same, which is why the loop tests bits rather than
        // counting ids.
        const uint16_t enchantMask = packet.readUInt16();
        ItemLinkInstance inst;
        for (int e = 0; e < kEnchantmentSlots; ++e) {
            if (!(enchantMask & (1u << e))) continue;
            if (!packet.hasRemaining(2)) return sawGear;
            const uint16_t enchId = packet.readUInt16();
            if (e == 0)      inst.enchantId = enchId;
            // e == 1 is the temporary enchant - the oil or stone on the item.
            // The record keeps it beside the permanent one, an item link has no
            // number for it, and nothing else has asked for it yet.
            else if (e >= 2 && e <= 4) inst.gems[e - 2] = enchId;
        }
        if (!packet.hasRemaining(2)) break;
        // The random property, as the record holds it: a **word**.  0x005ea270
        // then reads it back with movzwl for the link number, so a prefix - a
        // negative id on the wire - reaches the link as 0xFFxx, while the
        // tooltip feeder 0x0062e050 sign-extends the same word.  Zero-extending
        // here is what makes the number and the name agree with what the client
        // prints: at 65494 there is no property row to name, and the client
        // prints the bare name with that number in the link.
        inst.randomPropertyId = static_cast<int32_t>(packet.readUInt16());
        if (!packet.hasFullPackedGuid()) break;
        packet.readPackedGuid();             // creator
        if (!packet.hasRemaining(4)) break;
        inst.seed = packet.readUInt32();     // suffix factor
        gear[slot] = inst;
    }
    return sawGear;
}

} // namespace game
} // namespace wowee
