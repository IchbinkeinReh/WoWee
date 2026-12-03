#include "game/world_packets.hpp"
#include "game/protocol_constants.hpp"
#include "game/packet_parsers.hpp"
#include "game/spline_packet.hpp"
#include "game/opcodes.hpp"
#include "game/character.hpp"
#include "auth/crypto.hpp"
#include "core/logger.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <sstream>
#include <iomanip>
#include <zlib.h>

namespace wowee {
namespace game {

network::Packet AttackSwingPacket::build(uint64_t targetGuid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_ATTACKSWING));
    packet.writeUInt64(targetGuid);
    LOG_DEBUG("Built CMSG_ATTACKSWING for target: 0x", std::hex, targetGuid, std::dec);
    return packet;
}

network::Packet AttackStopPacket::build() {
    network::Packet packet(wireOpcode(Opcode::CMSG_ATTACKSTOP));
    LOG_DEBUG("Built CMSG_ATTACKSTOP");
    return packet;
}

network::Packet CancelCastPacket::build(uint32_t spellId, uint8_t castCount, bool wotlkLayout) {
    network::Packet packet(wireOpcode(Opcode::CMSG_CANCEL_CAST));
    // 0x00806200: uint8 cast count, then uint32 spell id. Four bytes of count
    // put the id three bytes late, so the server read another spell and the
    // cast went on.
    if (wotlkLayout) packet.writeUInt8(castCount);
    else packet.writeUInt32(0);
    packet.writeUInt32(spellId);
    LOG_DEBUG("Built CMSG_CANCEL_CAST for spell: ", spellId);
    return packet;
}

// ============================================================
// Random Roll
// ============================================================

network::Packet RandomRollPacket::build(uint32_t minRoll, uint32_t maxRoll) {
    network::Packet packet(wireOpcode(Opcode::MSG_RANDOM_ROLL));
    packet.writeUInt32(minRoll);
    packet.writeUInt32(maxRoll);
    LOG_DEBUG("Built MSG_RANDOM_ROLL: ", minRoll, "-", maxRoll);
    return packet;
}

bool RandomRollParser::parse(network::Packet& packet, RandomRollData& data) {
    // WotLK 3.3.5a format: min(4) + max(4) + result(4) + rollerGuid(8) = 20 bytes.
    // Previously read guid first (treating min|max as a uint64 GUID), producing
    // garbled roller identity and random numbers in /roll chat messages.
    if (!packet.hasRemaining(20)) {
        LOG_WARNING("SMSG_RANDOM_ROLL: packet too small (", packet.getSize(), " bytes)");
        return false;
    }

    data.minRoll = packet.readUInt32();
    data.maxRoll = packet.readUInt32();
    data.result = packet.readUInt32();
    data.rollerGuid = packet.readUInt64();
    data.targetGuid = 0;  // not present in protocol; kept for struct compatibility
    LOG_DEBUG("Parsed SMSG_RANDOM_ROLL: roller=0x", std::hex, data.rollerGuid, std::dec,
              " result=", data.result, " (", data.minRoll, "-", data.maxRoll, ")");
    return true;
}

network::Packet NameQueryPacket::build(uint64_t playerGuid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_NAME_QUERY));
    packet.writeUInt64(playerGuid);
    LOG_DEBUG("Built CMSG_NAME_QUERY: guid=0x", std::hex, playerGuid, std::dec);
    return packet;
}

bool NameQueryResponseParser::parse(network::Packet& packet, NameQueryResponseData& data) {
    // 3.3.5a: packedGuid, uint8 found
    // If found==0: CString name, CString realmName, uint8 race, uint8 gender, uint8 classId
    // Validation: packed GUID (1-8 bytes) + found flag (1 byte minimum)
    if (!packet.hasRemaining(2)) return false; // At least 1 for packed GUID + 1 for found

    size_t startPos = packet.getReadPos();
    data.guid = packet.readPackedGuid();

    // Validate found flag read
    if (!packet.hasRemaining(1)) {
        packet.setReadPos(startPos);
        return false;
    }
    data.found = packet.readUInt8();

    if (data.found != 0) {
        LOG_DEBUG("Name query: player not found for GUID 0x", std::hex, data.guid, std::dec);
        return true; // Valid response, just not found
    }

    // Validate strings: need at least 2 null terminators for empty strings
    if (!packet.hasRemaining(2)) {
        data.name.clear();
        data.realmName.clear();
        return !data.name.empty(); // Fail if name was required
    }

    data.name = packet.readString();
    data.realmName = packet.readString();

    // Validate final 3 uint8 fields (race, gender, classId)
    if (!packet.hasRemaining(3)) {
        LOG_WARNING("Name query: truncated fields after realmName, expected 3 uint8s");
        data.race = 0;
        data.gender = 0;
        data.classId = 0;
        return !data.name.empty();
    }

    data.race = packet.readUInt8();
    data.gender = packet.readUInt8();
    data.classId = packet.readUInt8();

    LOG_DEBUG("Name query response: ", data.name, " (race=", static_cast<int>(data.race),
             " class=", static_cast<int>(data.classId), ")");
    return true;
}

network::Packet CreatureQueryPacket::build(uint32_t entry, uint64_t guid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_CREATURE_QUERY));
    packet.writeUInt32(entry);
    packet.writeUInt64(guid);
    LOG_DEBUG("Built CMSG_CREATURE_QUERY: entry=", entry, " guid=0x", std::hex, guid, std::dec);
    return packet;
}

bool CreatureQueryResponseParser::parse(network::Packet& packet, CreatureQueryResponseData& data) {
    // Validate minimum packet size: entry(4)
    if (packet.getSize() < 4) {
        LOG_ERROR("SMSG_CREATURE_QUERY_RESPONSE: packet too small (", packet.getSize(), " bytes)");
        return false;
    }

    data.entry = packet.readUInt32();

    // High bit set means creature not found
    if (data.entry & 0x80000000) {
        data.entry &= ~0x80000000;
        LOG_DEBUG("Creature query: entry ", data.entry, " not found");
        data.name = "";
        return true;
    }

    // 4 name strings (only first is usually populated)
    data.name = packet.readString();
    packet.readString(); // name2
    packet.readString(); // name3
    packet.readString(); // name4
    data.subName = packet.readString();
    data.iconName = packet.readString();

    // WotLK: 4 fixed fields after iconName (typeFlags, creatureType, family, rank)
    // Validate minimum size for these fields: 4×4 = 16 bytes
    if (!packet.hasRemaining(16)) {
        LOG_WARNING("SMSG_CREATURE_QUERY_RESPONSE: truncated before typeFlags (entry=", data.entry, ")");
        data.typeFlags = 0;
        data.creatureType = 0;
        data.family = 0;
        data.rank = 0;
        return true;  // Have name/sub/icon; base fields are important but optional
    }

    data.typeFlags = packet.readUInt32();
    data.creatureType = packet.readUInt32();
    data.family = packet.readUInt32();
    data.rank = packet.readUInt32();

    // killCredit[2] + displayId[4] = 6 × 4 = 24 bytes
    if (!packet.hasRemaining(24)) {
        LOG_WARNING("SMSG_CREATURE_QUERY_RESPONSE: truncated before displayIds (entry=", data.entry, ")");
        LOG_DEBUG("Creature query response: ", data.name, " (type=", data.creatureType,
                 " rank=", data.rank, ")");
        return true;
    }

    data.killCredit[0] = packet.readUInt32();
    data.killCredit[1] = packet.readUInt32();
    data.displayId[0] = packet.readUInt32();
    data.displayId[1] = packet.readUInt32();
    data.displayId[2] = packet.readUInt32();
    data.displayId[3] = packet.readUInt32();

    // healthMultiplier, powerMultiplier, racialLeader (byte), questItems[6],
    // then movementId (the cache record's +0x58), the CreatureMovementInfo
    // row the model turns by (0x00735f60).
    if (packet.hasRemaining(4 + 4 + 1 + 6 * 4)) {
        data.healthModifier = packet.readFloat();
        data.powerModifier = packet.readFloat();
        data.racialLeader = packet.readUInt8() != 0;
        for (uint32_t& q : data.questItems) q = packet.readUInt32();
        if (packet.hasRemaining(4)) data.movementId = packet.readUInt32();
    }

    LOG_DEBUG("Creature query response: ", data.name, " (type=", data.creatureType,
             " rank=", data.rank, " displayIds=[", data.displayId[0], ",",
             data.displayId[1], ",", data.displayId[2], ",", data.displayId[3], "])");
    return true;
}

// ---- GameObject Query ----

network::Packet GameObjectQueryPacket::build(uint32_t entry, uint64_t guid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_GAMEOBJECT_QUERY));
    packet.writeUInt32(entry);
    packet.writeUInt64(guid);
    LOG_DEBUG("Built CMSG_GAMEOBJECT_QUERY: entry=", entry, " guid=0x", std::hex, guid, std::dec);
    return packet;
}

bool parseGameObjectQueryBody(network::Packet& packet,
                              GameObjectQueryResponseData& data,
                              int extraStrings) {
    // Validate minimum packet size: entry(4)
    if (packet.getSize() < 4) {
        LOG_ERROR("SMSG_GAMEOBJECT_QUERY_RESPONSE: packet too small (", packet.getSize(), " bytes)");
        return false;
    }

    data.entry = packet.readUInt32();

    // High bit set means gameobject not found
    if (data.entry & 0x80000000) {
        data.entry &= ~0x80000000;
        LOG_DEBUG("GameObject query: entry ", data.entry, " not found");
        data.name = "";
        return true;
    }

    // Validate minimum size for fixed fields: type(4) + displayId(4)
    if (!packet.hasRemaining(8)) {
        LOG_ERROR("SMSG_GAMEOBJECT_QUERY_RESPONSE: truncated before names (entry=", data.entry, ")");
        return false;
    }

    data.type = packet.readUInt32();       // GameObjectType
    data.displayId = packet.readUInt32();
    // 4 name strings (only first is usually populated)
    data.name = packet.readString();
    // name2, name3, name4
    packet.readString();
    packet.readString();
    packet.readString();

    // The 2.0.3 block: iconName, castBarCaption, unk1. Vanilla has none of it.
    //
    // This client reads two of the three on TBC and three on WotLK, and that
    // difference is not settled. AzerothCore's QueryHandler writes all three
    // and marks all three "2.0.3", which would make TBC's count one short -
    // and one short does not raise, because the strings are usually empty, so
    // it costs a single NUL and every one of the twenty-four data fields after
    // it shifts by a byte. A chest then reports a lock it does not have.
    //
    // Left as it was rather than changed on one source: the only thing that
    // settles it is a 2.4.3 server's bytes, and guessing wrong breaks TBC
    // either way. test_gameobject_query_layout pins all three counts, so
    // whichever way it is settled, the change is one number and a failing
    // test rather than an archaeology exercise. The alignment check after the
    // data fields below is what asks the server, so one TBC session answers it.
    for (int i = 0; i < extraStrings; ++i) {
        std::string s = packet.readString();
        if (i == 0) data.iconName = std::move(s);
        else if (i == 1) data.castBarCaption = std::move(s);
        else if (i == 2) data.castBarCaption2 = std::move(s);
    }

    // Read 24 type-specific data fields
    size_t remaining = packet.getRemainingSize();
    if (remaining >= 24 * 4) {
        for (uint32_t& field : data.data) {
            field = packet.readUInt32();
        }
        data.hasData = true;
        // Whether the string count above was right, asked without knowing what
        // the tail is on this expansion.
        //
        // Everything past the data fields is four bytes wide - the size float,
        // and the quest item ids where they exist - so a correct count leaves a
        // whole number of them. A count one short leaves the unread string's
        // NUL in front of the data fields instead, every one of the
        // twenty-four is read a byte early, and what is left over stops
        // dividing by four. That is the whole tell, and it does not need the
        // tail's length: only that the tail is made of four-byte fields.
        //
        // This is what settles the TBC count named above. Two strings there
        // against AzerothCore's three is a difference no source on hand can
        // decide, and one short costs nothing visible - the strings are almost
        // always empty, so it is one byte, and a chest simply reports a lock it
        // does not have. Connecting to a 2.4.3 server once now says which it
        // is, in one line.
        // Only when a whole tail was there to measure. A packet cut short
        // inside the tail leaves one, two or three bytes for that reason and
        // not because a string was missed, and the test cannot tell those
        // apart from the leftover alone - test_gameobject_query_layout trims
        // the response to every length and drew this warning at three of them.
        const size_t leftOver = packet.getRemainingSize();
        if (remaining >= 24 * 4 + 4 && leftOver % 4 != 0) {
            LOG_WARNING("SMSG_GAMEOBJECT_QUERY_RESPONSE: ", leftOver,
                        " bytes left after the data fields, which is not a whole"
                        " number of them - the ", extraStrings,
                        " strings read before them is one too few (entry=",
                        data.entry, ")");
        }
        if (packet.hasRemaining(4)) data.size = packet.readFloat();
        for (uint32_t& item : data.questItems)
            if (packet.hasRemaining(4)) item = packet.readUInt32();
    } else if (remaining > 0) {
        // Partial data field; read what we can
        uint32_t fieldsToRead = remaining / 4;
        for (uint32_t i = 0; i < fieldsToRead && i < 24; i++) {
            data.data[i] = packet.readUInt32();
        }
        if (fieldsToRead < 24) {
            LOG_WARNING("SMSG_GAMEOBJECT_QUERY_RESPONSE: truncated in data fields (", fieldsToRead,
                        " of 24 read, entry=", data.entry, ")");
        }
    }

    LOG_DEBUG("GameObject query response: ", data.name, " (type=", data.type, " entry=", data.entry, ")");
    return true;
}

bool GameObjectQueryResponseParser::parse(network::Packet& packet,
                                          GameObjectQueryResponseData& data) {
    return parseGameObjectQueryBody(packet, data, /*extraStrings=*/3);
}

network::Packet PageTextQueryPacket::build(uint32_t pageId, uint64_t guid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_PAGE_TEXT_QUERY));
    packet.writeUInt32(pageId);
    packet.writeUInt64(guid);
    return packet;
}

bool PageTextQueryResponseParser::parse(network::Packet& packet, PageTextQueryResponseData& data) {
    if (!packet.hasRemaining(4)) return false;
    data.pageId = packet.readUInt32();
    data.text = normalizeWowTextTokens(packet.readString());
    if (packet.hasRemaining(4)) {
        data.nextPageId = packet.readUInt32();
    } else {
        data.nextPageId = 0;
    }
    return data.isValid();
}

// ---- Item Query ----

network::Packet ItemQueryPacket::build(uint32_t entry, uint64_t guid) {
    network::Packet packet(wireOpcode(Opcode::CMSG_ITEM_QUERY_SINGLE));
    packet.writeUInt32(entry);
    packet.writeUInt64(guid);
    LOG_DEBUG("Built CMSG_ITEM_QUERY_SINGLE: entry=", entry, " guid=0x", std::hex, guid, std::dec);
    return packet;
}

const char* getItemSubclassName(uint32_t itemClass, uint32_t subClass) {
    if (itemClass == 2) { // Weapon
        switch (subClass) {
            case 0: return "Axe"; case 1: return "Axe";
            case 2: return "Bow"; case 3: return "Gun";
            case 4: return "Mace"; case 5: return "Mace";
            case 6: return "Polearm"; case 7: return "Sword";
            case 8: return "Sword"; case 9: return "Obsolete";
            case 10: return "Staff"; case 13: return "Fist Weapon";
            case 15: return "Dagger"; case 16: return "Thrown";
            case 18: return "Crossbow"; case 19: return "Wand";
            case 20: return "Fishing Pole";
            default: return "Weapon";
        }
    }
    if (itemClass == 4) { // Armor
        switch (subClass) {
            case 0: return "Miscellaneous"; case 1: return "Cloth";
            case 2: return "Leather"; case 3: return "Mail";
            case 4: return "Plate"; case 6: return "Shield";
            default: return "Armor";
        }
    }
    if (itemClass == 1) { // Container (plain bags stay unnamed to avoid "Bag  Bag" tooltips)
        switch (subClass) {
            case 1: return "Soul Bag"; case 2: return "Herb Bag";
            case 3: return "Enchanting Bag"; case 4: return "Engineering Bag";
            case 5: return "Gem Bag"; case 6: return "Mining Bag";
            case 7: return "Leatherworking Bag"; case 8: return "Inscription Bag";
            default: return "";
        }
    }
    if (itemClass == 11) { // Quiver
        switch (subClass) {
            case 3: return "Ammo Pouch";
            default: return "Quiver";
        }
    }
    return "";
}

network::Packet SocketGemsPacket::build(uint64_t itemGuid,
                                        const std::array<uint64_t, 3>& gemGuids) {
    network::Packet packet(wireOpcode(Opcode::CMSG_SOCKET_GEMS));
    packet.writeUInt64(itemGuid);
    for (uint64_t guid : gemGuids) packet.writeUInt64(guid);
    return packet;
}

bool isBandageItem(const ItemQueryResponseData* info) {
    return info && info->valid &&
           info->itemClass == ITEM_CLASS_CONSUMABLE &&
           info->subClass == ITEM_SUBCLASS_BANDAGE;
}

bool ItemQueryResponseParser::parse(network::Packet& packet, ItemQueryResponseData& data) {
    // Validate minimum packet size: entry(4) + item not found check
    if (packet.getSize() < 4) {
        LOG_ERROR("SMSG_ITEM_QUERY_SINGLE_RESPONSE: packet too small (", packet.getSize(), " bytes)");
        return false;
    }

    data.entry = packet.readUInt32();

    // High bit set means item not found
    if (data.entry & 0x80000000) {
        data.entry &= ~0x80000000;
        LOG_DEBUG("Item query: entry ", data.entry, " not found");
        return true;
    }

    // Validate minimum size for fixed fields before reading: itemClass(4) + subClass(4) + soundOverride(4)
    // + 4 name strings + displayInfoId(4) + quality(4) = at least 24 bytes more
    if (!packet.hasRemaining(24)) {
        LOG_ERROR("SMSG_ITEM_QUERY_SINGLE_RESPONSE: truncated before displayInfoId (entry=", data.entry, ")");
        return false;
    }

    uint32_t itemClass = packet.readUInt32();
    uint32_t subClass = packet.readUInt32();
    data.itemClass = itemClass;
    data.subClass = subClass;
    packet.readUInt32(); // SoundOverrideSubclass

    data.subclassName = getItemSubclassName(itemClass, subClass);

    // 4 name strings
    data.name = packet.readString();
    packet.readString(); // name2
    packet.readString(); // name3
    packet.readString(); // name4

    data.displayInfoId = packet.readUInt32();
    data.quality = packet.readUInt32();

    // Flags, Flags2, BuyPrice, SellPrice, InventoryType - 0x0098d910 reads
    // the record so, with no BuyCount, and so do TrinityCore and AzerothCore
    // write it. This used to guess whether a BuyCount was there by scoring
    // both readings; a class-restricted item cheap enough to tie the scores
    // (bought for a silver, sold for a quarter of it) was read with one, and
    // every field from the price on came out one place over.
    if (!packet.hasRemaining(20)) {
        LOG_ERROR("SMSG_ITEM_QUERY_SINGLE_RESPONSE: truncated before flags (entry=", data.entry, ")");
        return false;
    }
    data.itemFlags = packet.readUInt32(); // Flags
    data.itemFlags2 = packet.readUInt32(); // Flags2
    data.buyPrice = packet.readUInt32();  // BuyPrice
    data.sellPrice = packet.readUInt32(); // SellPrice
    data.inventoryType = packet.readUInt32();

    // Validate minimum size for remaining fixed fields before inventoryType through containerSlots: 13×4 = 52 bytes
    if (!packet.hasRemaining(52)) {
        LOG_ERROR("SMSG_ITEM_QUERY_SINGLE_RESPONSE: truncated before statsCount (entry=", data.entry, ")");
        return false;
    }
    // The run every expansion sends identically, read in one place.
    if (!data.readCommonRequirements(packet)) return false;

    // Read statsCount with bounds validation
    if (!packet.hasRemaining(4)) {
        LOG_WARNING("SMSG_ITEM_QUERY_SINGLE_RESPONSE: truncated at statsCount (entry=", data.entry, ")");
        return true;  // Have enough for core fields; stats are optional
    }
    uint32_t statsCount = packet.readUInt32();

    // Cap statsCount to prevent excessive iteration
    constexpr uint32_t kMaxItemStats = 10;
    if (statsCount > kMaxItemStats) {
        LOG_WARNING("SMSG_ITEM_QUERY_SINGLE_RESPONSE: statsCount=", statsCount, " exceeds max ",
                    kMaxItemStats, " (entry=", data.entry, "), capping");
        statsCount = kMaxItemStats;
    }

    // Server sends exactly statsCount stat pairs (not always 10).
    uint32_t statsToRead = std::min(statsCount, 10u);
    for (uint32_t i = 0; i < statsToRead; i++) {
        // Each stat is 2 uint32s (type + value) = 8 bytes
        if (!packet.hasRemaining(8)) {
            LOG_WARNING("SMSG_ITEM_QUERY_SINGLE_RESPONSE: stat ", i, " truncated (entry=", data.entry, ")");
            break;
        }
        uint32_t statType = packet.readUInt32();
        int32_t statValue = static_cast<int32_t>(packet.readUInt32());
        data.applyStat(statType, statValue);
        data.statPairs.push_back({.statType = statType, .statValue = statValue});
    }

    // ScalingStatDistribution and ScalingStatValue
    if (!packet.hasRemaining(8)) {
        LOG_WARNING("SMSG_ITEM_QUERY_SINGLE_RESPONSE: truncated before scaling stats (entry=", data.entry, ")");
        return true;  // Have core fields; scaling is optional
    }
    data.scalingStatDistribution = packet.readUInt32();
    data.scalingStatValue = packet.readUInt32();

    // WotLK 3.3.5a: 2 damage entries (12 bytes each) + armor + 6 resists + delay + ammoType + rangedModRange
    // = 24 + 36 + 4 = 64 bytes minimum. Guard here because the section above
    // returns early on truncation, and every other section has its own guard.
    if (!packet.hasRemaining(64)) {
        LOG_WARNING("SMSG_ITEM_QUERY_SINGLE_RESPONSE: truncated before damage/armor (entry=", data.entry, ")");
        return true;
    }

    // WotLK 3.3.5a: MAX_ITEM_PROTO_DAMAGES = 2
    bool haveWeaponDamage = false;
    for (int i = 0; i < 2; i++) {
        float dmgMin = packet.readFloat();
        float dmgMax = packet.readFloat();
        uint32_t damageType = packet.readUInt32();
        data.damages[static_cast<size_t>(i)] = {dmgMin, dmgMax, damageType};
        if (!haveWeaponDamage && dmgMax > 0.0f) {
            if (damageType == 0 || data.damageMax <= 0.0f) {
                data.damageMin = dmgMin;
                data.damageMax = dmgMax;
                haveWeaponDamage = (damageType == 0);
            }
        }
    }

    data.armor = static_cast<int32_t>(packet.readUInt32());
    data.holyRes   = static_cast<int32_t>(packet.readUInt32()); // HolyRes
    data.fireRes   = static_cast<int32_t>(packet.readUInt32()); // FireRes
    data.natureRes = static_cast<int32_t>(packet.readUInt32()); // NatureRes
    data.frostRes  = static_cast<int32_t>(packet.readUInt32()); // FrostRes
    data.shadowRes = static_cast<int32_t>(packet.readUInt32()); // ShadowRes
    data.arcaneRes = static_cast<int32_t>(packet.readUInt32()); // ArcaneRes
    data.delayMs = packet.readUInt32();
    data.ammoType = packet.readUInt32();
    data.rangedModRange = packet.readFloat();

    // 5 item spells: SpellId, SpellTrigger, SpellCharges, SpellCooldown, SpellCategory, SpellCategoryCooldown
    for (int i = 0; i < 5; i++) {
        if (!packet.hasRemaining(24)) break;
        data.spells[i].spellId = packet.readUInt32();
        data.spells[i].spellTrigger = packet.readUInt32();
        data.spells[i].charges = static_cast<int32_t>(packet.readUInt32());
        data.spells[i].cooldown = static_cast<int32_t>(packet.readUInt32());
        data.spells[i].category = packet.readUInt32();
        data.spells[i].categoryCooldown = static_cast<int32_t>(packet.readUInt32());
    }

    // Bonding type (0=none, 1=BoP, 2=BoE, 3=BoU, 4=BoQ)
    if (packet.hasRemaining(4))
        data.bindType = packet.readUInt32();

    // Flavor/lore text (Description cstring)
    if (packet.hasData())
        data.description = packet.readString();

    // Post-description fields: PageText, LanguageID, PageMaterial, StartQuest
    if (packet.hasRemaining(16)) {
        data.pageTextId = packet.readUInt32(); // PageText
        data.languageId = packet.readUInt32(); // LanguageID
        data.pageMaterial = packet.readUInt32(); // PageMaterial
        data.startQuestId = packet.readUInt32(); // StartQuest
    }

    // WotLK 3.3.5a: additional fields after StartQuest (read up to socket data)
    // LockID(4), Material(4), Sheath(4), RandomProperty(4), RandomSuffix(4),
    // Block(4), ItemSet(4), MaxDurability(4), Area(4), Map(4), BagFamily(4),
    // TotemCategory(4) = 48 bytes before sockets
    constexpr size_t kPreSocketSkip = 48;
    if (packet.getReadPos() + kPreSocketSkip + 28 <= packet.getSize()) {
        // LockID(0), Material(1), Sheath(2), RandomProperty(3), RandomSuffix(4), Block(5)
        data.lockId = packet.readUInt32();
        data.material = packet.readUInt32();
        data.sheath = packet.readUInt32();
        // RandomProperty and RandomSuffix: the link names the one rolled;
        // that there is one to roll is what a template's tooltip says.
        const uint32_t randomProperty = packet.readUInt32();
        const uint32_t randomSuffix = packet.readUInt32();
        data.randomEnchant = randomProperty != 0 || randomSuffix != 0;
        data.block = static_cast<int32_t>(packet.readUInt32());
        data.itemSetId = packet.readUInt32(); // ItemSet(6)
        // MaxDurability(7), Area(8), Map(9)
        packet.readUInt32();
        data.limitArea = packet.readUInt32();
        data.limitMap = packet.readUInt32();
        // BagFamily(10) - kept rather than skipped. GetItemFamily answers from
        // it, and an addon asking what a bag holds gets nil without it.
        data.bagFamily = packet.readUInt32();
        data.totemCategory = packet.readUInt32();  // TotemCategory(11)
        // The three sockets, colour and content together, one socket at a
        // time - `for (s) { << Socket[s].Color; << Socket[s].Content; }`.
        // Read as three colours followed by three contents this took the
        // first socket's *content* as the second socket's colour, and a
        // template's sockets are empty, so that is zero: an item with three
        // sockets showed one, and a two-socket item showed its second colour
        // in the third position. The bonus that landed after them was right
        // only because six reads is six reads either way.
        for (size_t i = 0; i < 3; ++i) {
            data.socketColor[i]   = packet.readUInt32();
            data.socketContent[i] = packet.readUInt32();
        }
        // socketBonus (enchantmentId)
        data.socketBonus = packet.readUInt32();
        // GemProperties.dbc id - non-zero when this item *is* a gem, and how
        // its colour is known. An item carries no socket colour of its own.
        if (packet.hasRemaining(4)) {
            data.gemProperties = packet.readUInt32();
        }
        // RequiredDisenchantSkill, ArmorDamageModifier, Duration, then
        // ItemLimitCategory - GetItemUniqueness's (0x00516ed0).
        if (packet.hasRemaining(16)) {
            data.requiredDisenchantSkill = static_cast<int32_t>(packet.readUInt32());
            data.armorDamageModifier = packet.readFloat();
            data.itemDuration = packet.readUInt32();
            data.itemLimitCategory = packet.readUInt32();
        }
        // HolidayId, the last word.
        if (packet.hasRemaining(4)) data.holidayId = packet.readUInt32();
    }

    data.valid = !data.name.empty();
    return true;
}

// ============================================================
// Creature Movement
// ============================================================

bool MonsterMoveParser::parse(network::Packet& packet, MonsterMoveData& data) {
    // PackedGuid
    data.guid = packet.readPackedGuid();
    if (data.guid == 0) return false;

    // uint8 unk (toggle for MOVEMENTFLAG2_UNK7)
    if (!packet.hasData()) return false;
    packet.readUInt8();

    // Current position (server coords: float x, y, z)
    if (!packet.hasRemaining(12)) return false;
    data.x = packet.readFloat();
    data.y = packet.readFloat();
    data.z = packet.readFloat();

    // uint32 splineId
    if (!packet.hasRemaining(4)) return false;
    data.splineId = packet.readUInt32();

    // uint8 moveType
    {
        bool stopped = false;
        if (!parseMonsterMoveFacing(packet, data, stopped)) return false;
        if (stopped) return true;
    }

    // uint32 splineFlags
    if (!packet.hasRemaining(4)) return false;
    data.splineFlags = packet.readUInt32();

    // Consolidated spline body parser
    {
        SplineBlockData spline;
        if (!parseMonsterMoveSplineBody(packet, spline, data.splineFlags,
                                        glm::vec3(data.x, data.y, data.z),
                                        /*useTbcUncompressedMask=*/false,
                                        SplineFlagSet::Wotlk)) {
            return false;
        }
        data.verticalAcceleration = spline.verticalAcceleration;
        data.parabolicStartTime = spline.parabolicStartTime;
        data.duration = spline.duration;
        if (spline.hasDest) {
            data.destX = spline.destination.x;
            data.destY = spline.destination.y;
            data.destZ = spline.destination.z;
            data.hasDest = true;
        }
        for (const auto& wp : spline.waypoints) {
            data.waypoints.push_back({.x = wp.x, .y = wp.y, .z = wp.z});
        }
    }

    LOG_DEBUG("MonsterMove: guid=0x", std::hex, data.guid, std::dec,
              " type=", static_cast<int>(data.moveType), " dur=", data.duration, "ms",
              " dest=(", data.destX, ",", data.destY, ",", data.destZ, ")");

    return true;
}

bool MonsterMoveParser::parseVanilla(network::Packet& packet, MonsterMoveData& data) {
    data.guid = packet.readPackedGuid();
    if (data.guid == 0) return false;

    if (!packet.hasRemaining(12)) return false;
    data.x = packet.readFloat();
    data.y = packet.readFloat();
    data.z = packet.readFloat();

    // Turtle WoW movement payload uses a spline-style layout after XYZ:
    //   uint32 splineIdOrTick
    //   uint8  moveType
    //   [if moveType 2/3/4] facing payload
    //   uint32 splineFlags
    //   [if Animation] uint8 + uint32
    //   uint32 duration
    //   [if Parabolic] float + uint32
    //   uint32 pointCount
    //   float[3] dest
    //   uint32 packedPoints[pointCount-1]
    if (!packet.hasRemaining(4)) return false;
    /*uint32_t splineIdOrTick =*/ packet.readUInt32();

    if (!packet.hasData()) return false;
    {
        bool stopped = false;
        if (!parseMonsterMoveFacing(packet, data, stopped)) return false;
        if (stopped) return true;
    }

    if (!packet.hasRemaining(4)) return false;
    data.splineFlags = packet.readUInt32();

    // Consolidated Vanilla spline body parser (always compressed)
    {
        SplineBlockData spline;
        if (!parseMonsterMoveSplineBodyVanilla(packet, spline, data.splineFlags,
                                               glm::vec3(data.x, data.y, data.z))) {
            return false;
        }
        data.duration = spline.duration;
        if (spline.hasDest) {
            data.destX = spline.destination.x;
            data.destY = spline.destination.y;
            data.destZ = spline.destination.z;
            data.hasDest = true;
        }
        for (const auto& wp : spline.waypoints) {
            data.waypoints.push_back({.x = wp.x, .y = wp.y, .z = wp.z});
        }
    }

    LOG_DEBUG("MonsterMove(turtle): guid=0x", std::hex, data.guid, std::dec,
              " type=", static_cast<int>(data.moveType), " dur=", data.duration, "ms",
              " dest=(", data.destX, ",", data.destY, ",", data.destZ, ")");

    return true;
}


// ============================================================
// Combat Core
// ============================================================

bool AttackStartParser::parse(network::Packet& packet, AttackStartData& data) {
    if (packet.getSize() < 16) return false;
    data.attackerGuid = packet.readUInt64();
    data.victimGuid = packet.readUInt64();
    LOG_DEBUG("Attack started: 0x", std::hex, data.attackerGuid,
             " -> 0x", data.victimGuid, std::dec);
    return true;
}

bool AttackStopParser::parse(network::Packet& packet, AttackStopData& data) {
    data.attackerGuid = packet.readPackedGuid();
    data.victimGuid = packet.readPackedGuid();
    if (packet.hasData()) {
        data.unknown = packet.readUInt32();
    }
    LOG_DEBUG("Attack stopped: 0x", std::hex, data.attackerGuid, std::dec);
    return true;
}

bool AttackerStateUpdateParser::parse(network::Packet& packet, AttackerStateUpdateData& data) {
    // 0x00755630, field by field. A field the flags do not name is not on the
    // wire: absorbs only under 0x60, resists under 0x180, the blocked amount
    // under 0x2000, the rage under 0x800000, the debug block under 0x1.
    const size_t startPos = packet.getReadPos();
    const auto fail = [&] {
        packet.setReadPos(startPos);
        return false;
    };
    if (!packet.hasRemaining(4)) return fail();
    data.hitInfo = packet.readUInt32();
    if (!packet.hasFullPackedGuid()) return fail();
    data.attackerGuid = packet.readPackedGuid();
    if (!packet.hasFullPackedGuid()) return fail();
    data.targetGuid = packet.readPackedGuid();
    if (!packet.hasRemaining(9)) return fail();
    data.totalDamage = static_cast<int32_t>(packet.readUInt32());
    data.overkill = static_cast<int32_t>(packet.readUInt32());
    data.subDamageCount = packet.readUInt8();

    // School, damage as a float, damage as an integer.
    if (!packet.hasRemaining(static_cast<size_t>(data.subDamageCount) * 12)) return fail();
    data.subDamages.assign(data.subDamageCount, SubDamage{});
    for (auto& sub : data.subDamages) {
        sub.schoolMask = packet.readUInt32();
        sub.damage = packet.readFloat();
        sub.intDamage = packet.readUInt32();
    }
    // HITINFO_FULL_ABSORB | HITINFO_PARTIAL_ABSORB.
    if ((data.hitInfo & 0x60u) != 0) {
        if (!packet.hasRemaining(static_cast<size_t>(data.subDamageCount) * 4)) return fail();
        for (auto& sub : data.subDamages) sub.absorbed = packet.readUInt32();
    }
    // HITINFO_FULL_RESIST | HITINFO_PARTIAL_RESIST.
    if ((data.hitInfo & 0x180u) != 0) {
        if (!packet.hasRemaining(static_cast<size_t>(data.subDamageCount) * 4)) return fail();
        for (auto& sub : data.subDamages) sub.resisted = packet.readUInt32();
    }

    // A byte, then the attacker state and the melee spell.
    if (!packet.hasRemaining(9)) return fail();
    data.victimState = packet.readUInt8();
    packet.readUInt32();  // attacker state (+0x58)
    data.meleeSpellId = packet.readUInt32();  // melee spell (+0x5c)
    data.blocked = 0;
    if ((data.hitInfo & 0x2000u) != 0) {  // HITINFO_BLOCK
        if (!packet.hasRemaining(4)) return fail();
        data.blocked = packet.readUInt32();
    }
    data.rageGained = 0;
    if ((data.hitInfo & 0x800000u) != 0) {  // HITINFO_RAGE_GAIN (+0x64)
        if (!packet.hasRemaining(4)) return fail();
        data.rageGained = static_cast<int32_t>(packet.readUInt32());
    }
    // HITINFO_UNK1: a uint32, eight floats, two pairs of floats, a uint32 -
    // read and kept by nothing that WoWee shows.
    if ((data.hitInfo & 0x1u) != 0) {
        if (!packet.hasRemaining(4 + 8 * 4 + 4 * 4 + 4)) return fail();
        packet.setReadPos(packet.getReadPos() + 4 + 8 * 4 + 4 * 4 + 4);
    }

    LOG_DEBUG("Melee hit: ", data.totalDamage, " damage",
              data.isCrit() ? " (CRIT)" : "",
              data.isMiss() ? " (MISS)" : "");
    return true;
}

bool SpellLogGuidsParser::parse(network::Packet& packet, SpellLogGuidsData& data, bool debugByte) {
    if (!packet.hasRemaining(20u + (debugByte ? 1u : 0u))) return false;
    data.casterGuid = packet.readUInt64();
    data.victimGuid = packet.readUInt64();
    data.spellId = packet.readUInt32();
    data.debug = debugByte ? packet.readUInt8() : 0;
    return true;
}

bool SpellDamageShieldParser::parse(network::Packet& packet, SpellDamageShieldData& data) {
    if (!packet.hasRemaining(32)) return false;
    data.victimGuid = packet.readUInt64();
    data.casterGuid = packet.readUInt64();
    data.spellId = packet.readUInt32();
    data.damage = packet.readUInt32();
    data.overkill = packet.readUInt32();
    data.schoolMask = packet.readUInt32();
    return true;
}

bool SpellLogMissParser::parse(network::Packet& packet, SpellLogMissData& data) {
    if (!packet.hasRemaining(17)) return false;
    data.spellId = packet.readUInt32();
    data.casterGuid = packet.readUInt64();
    data.debug = packet.readUInt8() != 0;
    const uint32_t count = packet.readUInt32();
    const size_t entry = data.debug ? 17u : 9u;
    if (packet.getRemainingSize() / entry < count) return false;
    data.misses.clear();
    data.misses.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        SpellLogMissData::Miss m;
        m.victimGuid = packet.readUInt64();
        m.missInfo = packet.readUInt8();
        if (data.debug) {
            packet.readFloat();
            packet.readFloat();
        }
        data.misses.push_back(m);
    }
    return true;
}

bool DispelFailedParser::parse(network::Packet& packet, DispelFailedData& data) {
    if (!packet.hasRemaining(20)) return false;
    data.casterGuid = packet.readUInt64();
    data.victimGuid = packet.readUInt64();
    data.spellId = packet.readUInt32();
    data.failedSpells.clear();
    while (packet.hasRemaining(4)) data.failedSpells.push_back(packet.readUInt32());
    return true;
}

bool SpellDispelLogParser::parse(network::Packet& packet, SpellDispelLogData& data) {
    if (!packet.hasFullPackedGuid()) return false;
    data.victimGuid = packet.readPackedGuid();
    if (!packet.hasFullPackedGuid()) return false;
    data.casterGuid = packet.readPackedGuid();
    if (!packet.hasRemaining(9)) return false;
    data.spellId = packet.readUInt32();
    packet.readUInt8();
    const uint32_t count = packet.readUInt32();
    if (packet.getRemainingSize() / 5 < count) return false;
    data.auras.clear();
    data.auras.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        SpellDispelLogData::Aura a;
        a.spellId = packet.readUInt32();
        a.flag = packet.readUInt8();
        data.auras.push_back(a);
    }
    return true;
}

bool SpellLogExecuteParser::parse(network::Packet& packet, SpellLogExecuteData& data, bool fullGuids) {
    const auto guid = [&](uint64_t& out) {
        if (fullGuids) {
            if (!packet.hasRemaining(8)) return false;
            out = packet.readUInt64();
            return true;
        }
        if (!packet.hasFullPackedGuid()) return false;
        out = packet.readPackedGuid();
        return true;
    };
    if (!guid(data.casterGuid) || !packet.hasRemaining(8)) return false;
    data.spellId = packet.readUInt32();
    const auto effects = static_cast<int32_t>(packet.readUInt32());
    data.entries.clear();
    for (int32_t e = 0; e < effects; ++e) {
        if (!packet.hasRemaining(8)) return false;
        const uint32_t effect = packet.readUInt32();
        const auto count = static_cast<int32_t>(packet.readUInt32());
        // What the entry carries: a target, then this many uint32s, and the
        // drain's multiplier.
        bool target = true;
        int words = 0;
        bool multiplier = false;
        switch (effect) {
            case 8: case 62: words = 2; multiplier = true; break;      // POWER_DRAIN, POWER_BURN
            case 18: case 113: break;                                  // RESURRECT, RESURRECT_NEW
            case 19: case 68: words = 1; break;                        // ADD_EXTRA_ATTACKS, INTERRUPT_CAST
            case 24: case 59: case 157: case 101:                      // the items, FEED_PET
                target = false; words = 1; break;
            case 28: case 33: case 50: case 56: case 76: case 81:      // the summons, OPEN_LOCK
            case 83: case 102: case 104: case 105: case 106: case 107:
                break;
            case 111: words = 2; break;                                // DURABILITY_DAMAGE
            default: continue;                                         // nothing per entry
        }
        for (int32_t i = 0; i < count; ++i) {
            SpellLogExecuteEntry entry;
            entry.effect = effect;
            if (target && !guid(entry.targetGuid)) return false;
            if (!packet.hasRemaining(static_cast<size_t>(words) * 4 + (multiplier ? 4 : 0))) return false;
            if (words > 0) entry.value1 = packet.readUInt32();
            if (words > 1) entry.value2 = packet.readUInt32();
            if (multiplier) entry.multiplier = packet.readFloat();
            data.entries.push_back(entry);
        }
    }
    return true;
}

namespace {

/// One body, read as its handler reads it. False when the handler would have
/// given up on the whole packet.
bool readReplayBody(network::Packet& p, CombatLogReplay::Kind kind,
                    const std::function<bool(uint32_t)>& spellKnown,
                    const std::function<bool(uint64_t)>& unitKnown) {
    using K = CombatLogReplay::Kind;
    const auto u32s = [&](int n) {
        for (int i = 0; i < n; ++i) p.readUInt32();
    };
    switch (kind) {
        case K::SpellLogMiss: {  // 0x006d3090
            p.readUInt32();
            p.readUInt64();
            const bool debug = p.readUInt8() != 0;
            for (uint32_t n = p.readUInt32(); n != 0; --n) {
                p.readUInt64();
                p.readUInt8();
                if (debug) u32s(2);
            }
            return true;
        }
        case K::HealLog:  // 0x006d3c30
            p.readPackedGuid();
            p.readPackedGuid();
            u32s(4);
            p.readUInt8();
            p.readUInt8();
            return true;
        case K::EnergizeLog:  // 0x006d3df0
            p.readPackedGuid();
            p.readPackedGuid();
            u32s(3);
            return true;
        case K::Execute: {  // 0x006d3220, by 0x006d368c's table
            p.readPackedGuid();
            if (!spellKnown(p.readUInt32())) return false;
            for (auto effects = static_cast<int32_t>(p.readUInt32()); effects > 0; --effects) {
                const uint32_t effect = p.readUInt32();
                for (auto n = static_cast<int32_t>(p.readUInt32()); n > 0; --n) {
                    switch (effect) {
                        case 8: case 62: p.readPackedGuid(); u32s(3); break;
                        case 18: case 113: case 28: case 33: case 50: case 56: case 76: case 81: case 83:
                        case 102: case 104: case 105: case 106: case 107:
                            p.readPackedGuid();
                            break;
                        case 19: case 68: p.readPackedGuid(); u32s(1); break;
                        case 24: case 59: case 101: case 157: u32s(1); break;
                        case 111: p.readPackedGuid(); u32s(2); break;
                        default: break;
                    }
                }
            }
            return true;
        }
        case K::PeriodicAuraLog: {  // 0x007531f0
            const uint64_t victim = p.readPackedGuid();
            p.readPackedGuid();
            const uint32_t spellId = p.readUInt32();
            const auto count = static_cast<int32_t>(p.readUInt32());
            if (!spellKnown(spellId) || !unitKnown(victim)) return false;
            for (int32_t i = 0; i < count; ++i) {
                switch (p.readUInt32()) {
                    case 3: case 89: u32s(5); p.readUInt8(); break;
                    case 8: case 20: u32s(3); p.readUInt8(); break;
                    case 21: case 24: u32s(2); break;
                    case 64: u32s(3); break;
                    default: return false;
                }
            }
            return true;
        }
        case K::NonMeleeDamage: {  // 0x006d3840
            p.readPackedGuid();
            p.readPackedGuid();
            u32s(3);
            p.readUInt8();
            u32s(2);
            p.readUInt8();
            p.readUInt8();
            p.readUInt32();
            const uint32_t hitFlags = p.readUInt32();
            if (p.readUInt8() != 0) {
                if (hitFlags & 1u) u32s(2);
                if (hitFlags & 4u) u32s(2);
                if (hitFlags & 0x20u) u32s(6);
            }
            return true;
        }
        case K::DispelLog:  // 0x006ce2b0
            p.readPackedGuid();
            p.readPackedGuid();
            p.readUInt32();
            p.readUInt8();
            for (uint32_t n = p.readUInt32(); n != 0; --n) {
                p.readUInt32();
                p.readUInt8();
            }
            return true;
        case K::None:
            break;
    }
    return true;
}

}  // namespace

void SendAllCombatLogParser::parse(network::Packet& packet, CombatLogReplay& out,
                                   const std::function<CombatLogReplay::Kind(uint32_t)>& kind,
                                   const std::function<bool(uint32_t)>& spellKnown,
                                   const std::function<bool(uint64_t)>& unitKnown) {
    out.entries.clear();
    const auto count = static_cast<int32_t>(packet.readUInt32());
    const uint32_t now = packet.readUInt32();
    for (int32_t i = 0; i < count && packet.getRemainingSize() > 0; ++i) {
        CombatLogReplay::Entry e;
        e.delayMs = now - packet.readUInt32();
        e.opcode = packet.readUInt32();
        const CombatLogReplay::Kind k = kind(e.opcode);
        // An opcode it has no handler for has nothing read for it: the next
        // entry is read from where its body begins, as the client does.
        if (k == CombatLogReplay::Kind::None) continue;
        const size_t start = packet.getReadPos();
        const bool goOn = readReplayBody(packet, k, spellKnown, unitKnown);
        const size_t end = std::min(packet.getReadPos(), packet.getData().size());
        if (!goOn) break;
        e.body.assign(packet.getData().begin() + static_cast<std::ptrdiff_t>(start),
                      packet.getData().begin() + static_cast<std::ptrdiff_t>(std::max(start, end)));
        out.entries.push_back(std::move(e));
    }
    packet.skipAll();
}

bool SpellDamageLogParser::parse(network::Packet& packet, SpellDamageLogData& data) {
    // Upfront validation:
    // packed GUIDs(1-8 each) + spellId(4) + damage(4) + overkill(4) + schoolMask(1)
    // + absorbed(4) + resisted(4) + periodicLog(1) + unused(1) + blocked(4) + flags(4)
    // = 33 bytes minimum.
    if (!packet.hasRemaining(33)) return false;

    size_t startPos = packet.getReadPos();
    if (!packet.hasFullPackedGuid()) {
        packet.setReadPos(startPos);
        return false;
    }
    data.targetGuid = packet.readPackedGuid();
    if (!packet.hasFullPackedGuid()) {
        packet.setReadPos(startPos);
        return false;
    }
    data.attackerGuid = packet.readPackedGuid();

    // Validate core fields (spellId + damage + overkill + schoolMask + absorbed + resisted = 21 bytes)
    if (!packet.hasRemaining(21)) {
        packet.setReadPos(startPos);
        return false;
    }

    data.spellId = packet.readUInt32();
    data.damage = packet.readUInt32();
    data.overkill = packet.readUInt32();
    data.schoolMask = packet.readUInt8();
    data.absorbed = packet.readUInt32();
    data.resisted = packet.readUInt32();

    // Remaining fields are required for a complete event.
    // Reject truncated packets so we do not emit partial/incorrect combat entries.
    if (!packet.hasRemaining(10)) {
        packet.setReadPos(startPos);
        return false;
    }

    data.periodicLog = packet.readUInt8();
    packet.readUInt8(); // unused
    data.blocked = packet.readUInt32();
    data.hitFlags = packet.readUInt32();  // bit 0x02 = crit
    data.isCrit = (data.hitFlags & 0x02) != 0;

    LOG_DEBUG("Spell damage: spellId=", data.spellId, " dmg=", data.damage,
              data.isCrit ? " CRIT" : "");
    return true;
}

bool SpellHealLogParser::parse(network::Packet& packet, SpellHealLogData& data) {
    // Upfront validation: packed GUIDs(1-8 each) + spellId(4) + heal(4) + overheal(4) + absorbed(4) + critFlag(1) = 21 bytes minimum
    if (!packet.hasRemaining(21)) return false;

    size_t startPos = packet.getReadPos();
    if (!packet.hasFullPackedGuid()) {
        packet.setReadPos(startPos);
        return false;
    }
    data.targetGuid = packet.readPackedGuid();
    if (!packet.hasFullPackedGuid()) {
        packet.setReadPos(startPos);
        return false;
    }
    data.casterGuid = packet.readPackedGuid();

    // Validate remaining fields (spellId + heal + overheal + absorbed + critFlag = 17 bytes)
    if (!packet.hasRemaining(17)) {
        packet.setReadPos(startPos);
        return false;
    }

    data.spellId = packet.readUInt32();
    data.heal = packet.readUInt32();
    data.overheal = packet.readUInt32();
    data.absorbed = packet.readUInt32();
    uint8_t critFlag = packet.readUInt8();
    data.isCrit = (critFlag != 0);

    LOG_DEBUG("Spell heal: spellId=", data.spellId, " heal=", data.heal,
              data.isCrit ? " CRIT" : "");
    return true;
}

// ============================================================
// XP Gain
// ============================================================

bool XpGainParser::parse(network::Packet& packet, XpGainData& data) {
    // Validate minimum packet size: victimGuid(8) + totalXp(4) + type(1)
    if (!packet.hasRemaining(13)) {
        LOG_WARNING("SMSG_LOG_XPGAIN: packet too small (", packet.getSize(), " bytes)");
        return false;
    }

    data.victimGuid = packet.readUInt64();
    data.totalXp = packet.readUInt32();
    data.type = packet.readUInt8();
    // A kill goes on with the experience before the rested bonus (uint32)
    // and the group rate (float), then the Recruit-a-Friend byte
    // (0x0050c720, the rate 1 when not given). The chat line's rested,
    // group and raid forms are chosen from them (game/xp_gain_line.hpp).
    data.restlessXp = 0;
    data.groupRate = 1.0f;
    if (data.type == 0 && packet.hasRemaining(8)) {
        data.restlessXp = packet.readUInt32();
        data.groupRate = packet.readFloat();
    }
    data.referAFriend = packet.hasRemaining(1) && packet.readUInt8() != 0;
    LOG_DEBUG("XP gain: ", data.totalXp, " xp (type=", static_cast<int>(data.type), ")");
    return data.totalXp > 0;
}

// ============================================================
// Spells, Action Bar, Auras
// ============================================================

bool InitialSpellsParser::parse(network::Packet& packet, InitialSpellsData& data,
                                bool vanillaFormat) {
    // Validate minimum packet size for header: talentSpec(1) + spellCount(2)
    if (!packet.hasRemaining(3)) {
        LOG_ERROR("SMSG_INITIAL_SPELLS: packet too small (", packet.getSize(), " bytes)");
        return false;
    }

    data.talentSpec = packet.readUInt8();
    // Every spell the count says, as 12340 reads them (0x006df050 grows its
    // array to the count): a cap left the rest of the list to be read as the
    // cooldowns. A 16-bit count bounds the loop, and each entry is checked
    // against what the packet holds.
    const uint16_t spellCount = packet.readUInt16();

    LOG_DEBUG("SMSG_INITIAL_SPELLS: spellCount=", spellCount,
              vanillaFormat ? " (uint16 spell format)" : " (uint32 spell format)");

    data.spellIds.reserve(spellCount);
    for (uint16_t i = 0; i < spellCount; ++i) {
        // Classic/TBC spell: spellId(2) + slot/unknown(2) = 4 bytes
        // WotLK spell: spellId(4) + unknown(2) = 6 bytes
        size_t spellEntrySize = vanillaFormat ? 4 : 6;
        if (!packet.hasRemaining(spellEntrySize)) {
            LOG_WARNING("SMSG_INITIAL_SPELLS: spell ", i, " truncated (", spellCount, " expected)");
            break;
        }

        uint32_t spellId;
        if (vanillaFormat) {
            spellId = packet.readUInt16();
            packet.readUInt16(); // slot
        } else {
            spellId = packet.readUInt32();
            packet.readUInt16(); // unknown (always 0)
        }
        if (spellId != 0) {
            data.spellIds.push_back(spellId);
        }
    }

    // Validate minimum packet size for cooldownCount (2 bytes)
    if (!packet.hasRemaining(2)) {
        LOG_WARNING("SMSG_INITIAL_SPELLS: truncated before cooldownCount (parsed ", data.spellIds.size(),
                    " spells)");
        return true;  // Have spells; cooldowns are optional
    }

    // All of them as well (0x006df050 has no cap).
    const uint16_t cooldownCount = packet.readUInt16();

    data.cooldowns.reserve(cooldownCount);
    for (uint16_t i = 0; i < cooldownCount; ++i) {
        // Classic/TBC cooldown: spellId(2) + itemId(2) + categoryId(2) + cooldownMs(4) + categoryCooldownMs(4) = 14 bytes
        // WotLK cooldown: spellId(4) + itemId(2) + categoryId(2) + cooldownMs(4) + categoryCooldownMs(4) = 16 bytes
        size_t cooldownEntrySize = vanillaFormat ? 14 : 16;
        if (!packet.hasRemaining(cooldownEntrySize)) {
            LOG_WARNING("SMSG_INITIAL_SPELLS: cooldown ", i, " truncated (", cooldownCount, " expected)");
            break;
        }

        SpellCooldownEntry entry;
        if (vanillaFormat) {
            entry.spellId = packet.readUInt16();
        } else {
            entry.spellId = packet.readUInt32();
        }
        entry.itemId = packet.readUInt16();
        entry.categoryId = packet.readUInt16();
        entry.cooldownMs = packet.readUInt32();
        entry.categoryCooldownMs = packet.readUInt32();
        data.cooldowns.push_back(entry);
    }

    LOG_INFO("Initial spells parsed: ", data.spellIds.size(), " spells, ",
             data.cooldowns.size(), " cooldowns");

    if (!data.spellIds.empty()) {
        std::string first10;
        for (size_t i = 0; i < std::min(size_t(10), data.spellIds.size()); ++i) {
            if (!first10.empty()) first10 += ", ";
            first10 += std::to_string(data.spellIds[i]);
        }
        LOG_DEBUG("Initial spell IDs (first 10): ", first10);
    }

    return true;
}

network::Packet CastSpellPacket::build(uint32_t spellId, uint64_t targetGuid, uint8_t castCount) {
    network::Packet packet(wireOpcode(Opcode::CMSG_CAST_SPELL));
    packet.writeUInt8(castCount);
    packet.writeUInt32(spellId);
    packet.writeUInt8(0x00); // castFlags = 0 for normal cast

    // SpellCastTargets
    if (targetGuid != 0) {
        packet.writeUInt32(0x02); // TARGET_FLAG_UNIT

        // Write packed GUID
        packet.writePackedGuid(targetGuid);
    } else {
        packet.writeUInt32(0x00); // TARGET_FLAG_SELF
    }

    LOG_DEBUG("Built CMSG_CAST_SPELL: spell=", spellId, " target=0x",
              std::hex, targetGuid, std::dec);
    return packet;
}

network::Packet CastSpellPacket::buildGameObjectTarget(uint32_t spellId, uint64_t targetGuid, uint8_t castCount) {
    network::Packet packet(wireOpcode(Opcode::CMSG_CAST_SPELL));
    packet.writeUInt8(castCount);
    packet.writeUInt32(spellId);
    packet.writeUInt8(0x00); // castFlags = 0 for normal cast
    packet.writeUInt32(0x0800); // TARGET_FLAG_GAMEOBJECT
    packet.writePackedGuid(targetGuid);

    LOG_DEBUG("Built CMSG_CAST_SPELL: spell=", spellId, " gameObject=0x",
              std::hex, targetGuid, std::dec);
    return packet;
}

network::Packet CastSpellPacket::buildItemTarget(uint32_t spellId, uint64_t itemGuid,
                                                 uint8_t castCount) {
    network::Packet packet(wireOpcode(Opcode::CMSG_CAST_SPELL));
    packet.writeUInt8(castCount);
    packet.writeUInt32(spellId);
    packet.writeUInt8(0x00); // castFlags = 0 for normal cast
    // Disenchant, Prospecting, Milling and the enchant formulas are cast at an
    // item rather than a unit; the server reads the item out of SpellCastTargets
    // and answers "can't be disenchanted" when there is nothing there.
    packet.writeUInt32(0x10); // TARGET_FLAG_ITEM
    packet.writePackedGuid(itemGuid);

    LOG_DEBUG("Built CMSG_CAST_SPELL: spell=", spellId, " item=0x",
              std::hex, itemGuid, std::dec);
    return packet;
}

network::Packet CastSpellPacket::buildTradeItemTarget(uint32_t spellId, uint8_t castCount) {
    network::Packet packet(wireOpcode(Opcode::CMSG_CAST_SPELL));
    packet.writeUInt8(castCount);
    packet.writeUInt32(spellId);
    packet.writeUInt8(0x00);    // castFlags
    packet.writeUInt32(0x1000); // TARGET_FLAG_TRADE_ITEM
    packet.writePackedGuid(6);  // TRADE_SLOT_NONTRADED
    return packet;
}

network::Packet CastSpellPacket::buildDestination(uint32_t spellId, float x, float y, float z,
                                                  uint8_t castCount, uint64_t transportGuid) {
    // 0x0080ac90: castCount, spell, cast flags (0: no trajectory), then the
    // targets as 0x009ab8b0 writes them - the flags, and for
    // TARGET_FLAG_DEST_LOCATION (0x40) the transport the place is on as a
    // packed guid (none: one zero mask byte) and the position, on a
    // transport in its own frame.
    network::Packet packet(wireOpcode(Opcode::CMSG_CAST_SPELL));
    packet.writeUInt8(castCount);
    packet.writeUInt32(spellId);
    packet.writeUInt8(0x00);
    packet.writeUInt32(0x40);
    packet.writePackedGuid(transportGuid);
    packet.writeFloat(x);
    packet.writeFloat(y);
    packet.writeFloat(z);
    LOG_DEBUG("Built CMSG_CAST_SPELL: spell=", spellId, " at (", x, ", ", y, ", ", z, ")");
    return packet;
}

network::Packet CastSpellPacket::buildTrajectory(uint32_t spellId, uint8_t castCount, uint64_t targetGuid,
                                                 const glm::vec3& launch, const glm::vec3& impact, float pitch,
                                                 float speed, uint64_t moverGuid, const MovementInfo& moverWire,
                                                 bool withMovement) {
    network::Packet packet(wireOpcode(Opcode::CMSG_CAST_SPELL));
    packet.writeUInt8(castCount);
    packet.writeUInt32(spellId);
    packet.writeUInt8(0x02);
    // 0x009ab8b0: the flags, the unit, then the source and destination,
    // each a transport's packed guid (none here) and the point.
    packet.writeUInt32(targetGuid != 0 ? 0x62u : 0x60u);
    if (targetGuid != 0) packet.writePackedGuid(targetGuid);
    packet.writePackedGuid(0);
    packet.writeFloat(launch.x);
    packet.writeFloat(launch.y);
    packet.writeFloat(launch.z);
    packet.writePackedGuid(0);
    packet.writeFloat(impact.x);
    packet.writeFloat(impact.y);
    packet.writeFloat(impact.z);
    packet.writeFloat(pitch);
    packet.writeFloat(speed);
    // 0x0071f060 -> 0x0071ef80: there is movement, its opcode, the mover and
    // its movement - or, a spline carrying the mover, the byte 0 alone.
    if (!withMovement) {
        packet.writeUInt8(0);
        return packet;
    }
    packet.writeUInt8(1);
    packet.writeUInt32(wireOpcode(Opcode::MSG_MOVE_STOP));
    packet.writePackedGuid(moverGuid);
    MovementPacket::writeMovementPayload(packet, moverWire);
    return packet;
}

network::Packet UpdateMissileTrajectoryPacket::build(uint64_t casterGuid, uint32_t spellId, float pitch, float speed,
                                                     const glm::vec3& launch, const glm::vec3& impact,
                                                     uint64_t moverGuid, const MovementInfo& moverWire,
                                                     bool withMovement) {
    // 0x006fd6b0: the guid whole, the spell, the pitch and speed, the
    // launch and impact points.
    network::Packet packet(wireOpcode(Opcode::CMSG_UPDATE_MISSILE_TRAJECTORY));
    packet.writeUInt64(casterGuid);
    packet.writeUInt32(spellId);
    packet.writeFloat(pitch);
    packet.writeFloat(speed);
    packet.writeFloat(launch.x);
    packet.writeFloat(launch.y);
    packet.writeFloat(launch.z);
    packet.writeFloat(impact.x);
    packet.writeFloat(impact.y);
    packet.writeFloat(impact.z);
    // 0x0071f060(unit, 0xb7, packet, 1) -> 0x0071ef80: there is movement,
    // its opcode, the mover and its movement - or, a spline carrying the
    // mover (0x0071ef20), the byte 0 alone.
    if (!withMovement) {
        packet.writeUInt8(0);
        return packet;
    }
    packet.writeUInt8(1);
    packet.writeUInt32(wireOpcode(Opcode::MSG_MOVE_STOP));
    packet.writePackedGuid(moverGuid);
    MovementPacket::writeMovementPayload(packet, moverWire);
    return packet;
}

network::Packet UpdateProjectilePositionPacket::build(uint64_t casterGuid, uint32_t spellId, uint8_t castCount,
                                                      const glm::vec3& point) {
    // 0x00703640: the missile's caster (+0), spell (+0x1c), cast count
    // (+0x20) and where it is (+0x2c).
    network::Packet packet(wireOpcode(Opcode::CMSG_UPDATE_PROJECTILE_POSITION));
    packet.writeUInt64(casterGuid);
    packet.writeUInt32(spellId);
    packet.writeUInt8(castCount);
    packet.writeFloat(point.x);
    packet.writeFloat(point.y);
    packet.writeFloat(point.z);
    return packet;
}

network::Packet CastSpellPacket::asPetCast(uint64_t casterGuid, const network::Packet& cast) {
    // 0x0080ac90: opcode 0x1f0, the caster, then castCount, spell, cast
    // flags and targets as CMSG_CAST_SPELL has them.
    network::Packet packet(wireOpcode(Opcode::CMSG_PET_CAST_SPELL));
    packet.writeUInt64(casterGuid);
    packet.writeBytes(cast.getData().data(), cast.getData().size());
    return packet;
}

network::Packet CancelAuraPacket::build(uint32_t spellId) {
    network::Packet packet(wireOpcode(Opcode::CMSG_CANCEL_AURA));
    packet.writeUInt32(spellId);
    return packet;
}

network::Packet DismissCritterPacket::build(uint64_t critterGuid) {
    // CMSG_DISMISS_CRITTER: critterGuid(8)
    network::Packet packet(wireOpcode(Opcode::CMSG_DISMISS_CRITTER));
    packet.writeUInt64(critterGuid);
    return packet;
}

network::Packet PetActionPacket::build(uint64_t petGuid, uint32_t action, uint64_t targetGuid) {
    // CMSG_PET_ACTION: petGuid(8) + action(4) + targetGuid(8)
    network::Packet packet(wireOpcode(Opcode::CMSG_PET_ACTION));
    packet.writeUInt64(petGuid);
    packet.writeUInt32(action);
    packet.writeUInt64(targetGuid);
    return packet;
}

bool CastFailedParser::parse(network::Packet& packet, CastFailedData& data) {
    // WotLK format: castCount(1) + spellId(4) + result(1) = 6 bytes minimum
    if (!packet.hasRemaining(6)) return false;

    data.castCount = packet.readUInt8();
    data.spellId = packet.readUInt32();
    data.result = packet.readUInt8();
    // 0x00809af0 takes up to two u32s after the result, whatever the result,
    // while the packet has them: the area, focus, reagent, item class, skill
    // and rank 0x00808200 names in the line. Read only for the focus and
    // totem results, a missing reagent or too low a skill said nothing.
    data.miscArgSent = packet.hasRemaining(4);
    data.miscArg = packet.hasRemaining(4) ? packet.readUInt32() : 0;
    data.miscArg2 = packet.hasRemaining(4) ? packet.readUInt32() : 0;
    LOG_INFO("Cast failed: spell=", data.spellId, " result=", static_cast<int>(data.result));
    return true;
}

bool SpellStartParser::parse(network::Packet& packet, SpellStartData& data) {
    data = SpellStartData{};

    // Packed GUIDs are variable-length; only require minimal packet shape up front:
    // two GUID masks + castCount(1) + spellId(4) + castFlags(4) + castTime(4).
    if (!packet.hasRemaining(15)) return false;

    size_t startPos = packet.getReadPos();
    if (!packet.hasFullPackedGuid()) {
        return false;
    }
    data.casterGuid = packet.readPackedGuid();
    if (!packet.hasFullPackedGuid()) {
        packet.setReadPos(startPos);
        return false;
    }
    data.casterUnit = packet.readPackedGuid();

    // Validate remaining fixed fields (castCount + spellId + castFlags + castTime = 13 bytes)
    if (!packet.hasRemaining(13)) {
        packet.setReadPos(startPos);
        return false;
    }

    data.castCount = packet.readUInt8();
    data.spellId = packet.readUInt32();
    data.castFlags = packet.readUInt32();
    data.castTime = packet.readUInt32();

    // SpellCastTargets starts with target flags and is mandatory.
    if (!packet.hasRemaining(4)) {
        LOG_WARNING("Spell start: missing targetFlags");
        packet.setReadPos(startPos);
        return false;
    }

    // SpellCastTargets, as the client reads them here too (0x00806700).
    SpellCastTargetsData targets;
    const bool targetsWhole = readSpellCastTargets(packet, targets);  // best effort: a short tail is kept
    data.targetGuid = targets.objectGuid;
    data.targetFlags = targets.flags;
    // 0x800: the caster's power.
    if (targetsWhole && (data.castFlags & 0x800u) != 0 && packet.hasRemaining(4)) {
        data.hasPower = true;
        data.power = packet.readUInt32();
    }
    // Then, in 0x00806700's order: 0x200000 the runes (what was ready, what
    // is ready now, a byte per rune that went), 0x20 the ammo (two words),
    // and 0x4000000 the caster's school and mechanic immunities.
    bool whole = targetsWhole && ((data.castFlags & 0x800u) == 0 || data.hasPower);
    if (whole && (data.castFlags & 0x200000u) != 0) {
        whole = packet.hasRemaining(2);
        if (whole) {
            const uint8_t had = packet.readUInt8();
            const uint8_t now = packet.readUInt8();
            for (int i = 0; i < 6 && whole; ++i) {
                const uint8_t bit = static_cast<uint8_t>(1u << i);
                if ((had & bit) != 0 && (now & bit) == 0) {
                    whole = packet.hasRemaining(1);
                    if (whole) data.runeProgress[i] = packet.readUInt8();
                }
            }
            if (whole) {
                data.hasRuneList = true;
                data.runesBefore = had;
                data.runesAfter = now;
            }
        }
    }
    if (whole && (data.castFlags & 0x20u) != 0) {
        whole = packet.hasRemaining(8);
        if (whole) {
            data.ammoDisplayId = packet.readUInt32();
            (void)packet.readUInt32();  // inventory type
        }
    }
    if (whole && (data.castFlags & 0x4000000u) != 0 && packet.hasRemaining(8)) {
        data.hasImmunities = true;
        data.schoolImmunity = packet.readUInt32();
        data.mechanicImmunity = packet.readUInt32();
    }

    LOG_DEBUG("Spell start: spell=", data.spellId, " castTime=", data.castTime, "ms");
    return true;
}

} // namespace game
} // namespace wowee
