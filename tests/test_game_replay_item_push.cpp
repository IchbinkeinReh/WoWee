// SMSG_ITEM_PUSH_RESULT through GameHandler's own dispatch, built as
// cmangos's Player::SendNewItem and vmangos's ItemPushResult write it: TBC and
// WotLK end with the count now carried, classic does not. See game_replay.hpp.
#include <catch_amalgamated.hpp>

#include "game_replay.hpp"

#include <string>

using replay::Session;
using wowee::game::Opcode;
using wowee::game::UF;

TEST_CASE("an item push is read in every expansion", "[replay][itempush]") {
    for (const char* expansion : {"wotlk", "tbc", "classic", "turtle"}) {
        CAPTURE(expansion);
        Session s(expansion);
        wowee::network::Packet p(wowee::game::wireOpcode(wowee::game::Opcode::SMSG_ITEM_PUSH_RESULT));
        p.writeUInt64(Session::kPlayerGuid);
        p.writeUInt32(0);    // received
        p.writeUInt32(0);    // created
        p.writeUInt32(1);    // show in chat
        p.writeUInt8(255);   // backpack
        p.writeUInt32(23);   // slot
        p.writeUInt32(2589); // Linen Cloth
        p.writeUInt32(0);    // suffix factor
        p.writeUInt32(0);    // random property
        p.writeUInt32(2);    // count
        const std::string e = expansion;
        if (e == "wotlk" || e == "tbc") p.writeUInt32(5);  // count carried
        s.receive(p);
        // The item's name is not cached in a replay session, so the
        // notification waits for it.
        const auto& pending = s.handler().pendingItemPushNotifsRef();
        CHECK(pending.size() == 1);
        if (pending.empty()) continue;
        CHECK(pending.front().itemId == 2589);
        CHECK(pending.front().count == 2);
        CHECK(pending.front().bagButtonId == 0);
    }
}

// ITEM_PUSH names the bag button by the bag slot + 1, the backpack 0, and a key
// in the keyring (bag 255, slots 86..117) -2.
TEST_CASE("an item pushed into the keyring flashes no bag button", "[replay][itempush]") {
    Session s;
    const auto push = [&](uint8_t bag, uint32_t slot) {
        wowee::network::Packet p(wowee::game::wireOpcode(wowee::game::Opcode::SMSG_ITEM_PUSH_RESULT));
        p.writeUInt64(Session::kPlayerGuid);
        p.writeUInt32(0);
        p.writeUInt32(0);
        p.writeUInt32(1);
        p.writeUInt8(bag);
        p.writeUInt32(slot);
        p.writeUInt32(5396);
        p.writeUInt32(0);
        p.writeUInt32(0);
        p.writeUInt32(1);
        p.writeUInt32(1);
        s.receive(p);
        return s.handler().pendingItemPushNotifsRef().back().bagButtonId;
    };
    CHECK(push(255, 86) == -2);
    CHECK(push(255, 117) == -2);
    CHECK(push(255, 118) == 0);
    CHECK(push(255, 23) == 0);
    CHECK(push(19, 3) == 20);
}

// The client does nothing for a receiver it holds no player object of: a
// party member's "receives loot" line only
// while they are in view. The realm sends the group every member's push.
TEST_CASE("a party member's loot is told only while they are in view", "[replay][itempush]") {
    constexpr uint64_t kNear = 0x101ull;
    constexpr uint64_t kFar = 0x102ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.receive(replay::UpdateObject().create(kNear, wowee::game::ObjectType::PLAYER,
                                            {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}}));
    const auto push = [&](uint64_t who, uint32_t item) {
        wowee::network::Packet p(wowee::game::wireOpcode(wowee::game::Opcode::SMSG_ITEM_PUSH_RESULT));
        p.writeUInt64(who);
        p.writeUInt32(0);    // looted
        p.writeUInt32(0);
        p.writeUInt32(1);    // show in chat
        p.writeUInt8(255);
        p.writeUInt32(23);
        p.writeUInt32(item);
        p.writeUInt32(0);
        p.writeUInt32(0);
        p.writeUInt32(1);
        p.writeUInt32(1);
        s.receive(p);
    };
    const auto answer = [&](uint32_t entry, const char* name) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ITEM_QUERY_SINGLE_RESPONSE));
        p.writeUInt32(entry);
        for (int i = 0; i < 3; ++i) p.writeUInt32(0);
        p.writeString(name);
        for (int i = 0; i < 3; ++i) p.writeString("");
        for (int i = 0; i < 160; ++i) p.writeUInt32(0);
        s.receive(p);
    };
    const auto lootLines = [&] {
        int n = 0;
        for (const auto& m : s.handler().getChatHistory()) n += m.type == wowee::game::ChatType::LOOT;
        return n;
    };
    // Told while the name was not yet known, and once it is.
    push(kNear, 2589);
    push(kFar, 2589);
    answer(2589, "Linen Cloth");
    CHECK(lootLines() == 1);
    push(kNear, 2589);
    CHECK(lootLines() == 2);
    push(kFar, 2589);
    CHECK(lootLines() == 2);
    // This player's own, always.
    push(Session::kPlayerGuid, 2589);
    CHECK(lootLines() == 3);
}
