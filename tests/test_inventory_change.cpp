// Which bags a change of the inventory is told of (game/inventory_change.hpp):
// every answered item query told all twelve.
#include <catch_amalgamated.hpp>

#include "game/inventory_change.hpp"
#include "test_support.hpp"

#include <string>

using namespace wowee::game;

namespace {

ItemDef item(uint32_t entry, uint64_t guid, const char* name = "") {
    ItemDef d;
    d.itemId = entry;
    d.guid = guid;
    d.name = name;
    return d;
}

Inventory carrying() {
    Inventory inv;
    inv.setBackpackSlot(0, item(6948, 1, "Hearthstone"));
    inv.setBagSize(0, 8);
    inv.setBagSlot(0, 2, item(1179, 2));
    inv.setBagSize(1, 6);
    inv.setBagSlot(1, 5, item(858, 3, "Potion"));
    inv.setEquipSlot(EquipSlot::CHEST, item(6120, 4, "Robe"));
    return inv;
}

}  // namespace

TEST_CASE("nothing changed is nothing told", "[inventory_change]") {
    CHECK_FALSE(inventoryChange(carrying(), carrying()).any());
    CHECK(inventoryChange(carrying(), carrying()).bagNumbers().empty());
}

TEST_CASE("an item's answer is told to the bag it is in", "[inventory_change]") {
    Inventory now = carrying();
    now.setBagSlot(0, 2, item(1179, 2, "Ice Cold Milk"));
    const InventoryChange c = inventoryChange(carrying(), now);
    CHECK(c.bagNumbers() == std::vector<int>{1});
    CHECK_FALSE(c.worn);
}

TEST_CASE("the player's own slots are one container: 0, -2 and -4", "[inventory_change]") {
    Inventory now = carrying();
    ItemDef stone = item(6948, 1, "Hearthstone");
    stone.stackCount = 2;
    now.setBackpackSlot(0, stone);
    CHECK(inventoryChange(carrying(), now).bagNumbers() == std::vector<int>{0, -2, -4});
    now = carrying();
    now.setKeyringSlot(3, item(5396, 9, "Key"));
    CHECK(inventoryChange(carrying(), now).bagNumbers() == std::vector<int>{0, -2, -4});
}

TEST_CASE("what is worn is the character's, with no bag", "[inventory_change]") {
    Inventory now = carrying();
    ItemDef robe = item(6120, 4, "Robe");
    robe.maxDurability = 40;
    robe.curDurability = 12;
    now.setEquipSlot(EquipSlot::CHEST, robe);
    const InventoryChange c = inventoryChange(carrying(), now);
    CHECK(c.worn);
    CHECK(c.bagNumbers().empty());
    // The 3.3.5 layout: a slot change never says "player" - the item's own
    // handlers (placeOfItem) and the visible items do.
    CHECK_FALSE(inventoryChange(carrying(), now, true).worn);
}

TEST_CASE("a bag's contents moving says no 'player' (V889 (b))", "[inventory_change]") {
    // Worn bag -> backpack, backpack -> worn bag, within a worn bag: only the
    // slot fields change (BAG_UPDATE).
    Inventory out = carrying();
    out.setBagSlot(1, 5, ItemDef{});
    out.setBackpackSlot(2, item(858, 3, "Potion"));
    CHECK_FALSE(inventoryChange(carrying(), out, true).worn);
    CHECK(inventoryChange(carrying(), out, true).bagNumbers() == std::vector<int>{0, -2, -4, 2});
    CHECK_FALSE(inventoryChange(out, carrying(), true).worn);
    Inventory within = carrying();
    within.setBagSlot(1, 5, ItemDef{});
    within.setBagSlot(1, 0, item(858, 3, "Potion"));
    CHECK_FALSE(inventoryChange(carrying(), within, true).worn);
}

TEST_CASE("an item's own change says 'player' as the client finds it", "[inventory_change]") {
    Inventory inv = carrying();
    // In a worn bag: found through its bag's slot (19..22).
    CHECK(placeOfItem(inv, 3).worn);
    CHECK(placeOfItem(inv, 2).worn);
    // The backpack (slot 23 on) and the keyring: no.
    CHECK_FALSE(placeOfItem(inv, 1).worn);
    // The ammunition put in, wherever it is carried.
    ItemDef arrows = item(2512, 7, "Arrow");
    inv.setBackpackSlot(3, arrows);
    CHECK_FALSE(placeOfItem(inv, 7).worn);
    CHECK(placeOfItem(inv, 7, 2512).worn);
    CHECK_FALSE(placeOfItem(inv, 7, 2515).worn);
    CHECK(placeOfItem(inv, 7, 2512).bagNumbers() == std::vector<int>{0, -2, -4});
}

TEST_CASE("an item's own change does not repeat the bags the rebuild told", "[inventory_change]") {
    InventoryChange told;
    told.bags[1] = true;
    InventoryChange c = placeOfItem(carrying(), 3);
    c.dropBagsTold(told);
    CHECK(c.bagNumbers().empty());
    CHECK(c.worn);
    InventoryChange stone = placeOfItem(carrying(), 1);
    stone.dropBagsTold(told);
    CHECK(stone.bagNumbers() == std::vector<int>{0, -2, -4});
    told.merge(stone);
    CHECK(told.bagNumbers() == std::vector<int>{0, -2, -4, 2});
}

TEST_CASE("wear, flags and roll are no bag's news on 3.3.5 (row 93)",
          "[inventory_change]") {
    Inventory now = carrying();
    ItemDef potion = item(858, 3, "Potion");
    potion.curDurability = 3;
    potion.maxDurability = 10;
    potion.soulbound = true;
    potion.randomPropertyId = 7;
    potion.suffixFactor = 12;
    now.setBagSlot(1, 5, potion);
    CHECK_FALSE(inventoryChange(carrying(), now, true).any());
    // Older layouts still tell the bag.
    CHECK(inventoryChange(carrying(), now).bagNumbers() == std::vector<int>{2});
    // The count is.
    potion.stackCount = 4;
    now.setBagSlot(1, 5, potion);
    CHECK(inventoryChange(carrying(), now, true).bagNumbers() == std::vector<int>{2});
}

TEST_CASE("an item's own change in the bank says its bank slot", "[inventory_change]") {
    Inventory inv = carrying();
    inv.setBankSlot(4, item(2589, 20, "Linen"));
    inv.setBankBagItem(2, item(4500, 21, "Bag"));
    inv.setBankBagSize(2, 10);
    inv.setBankBagSlot(2, 3, item(2592, 22, "Wool"));
    // A bank slot: 1 to 28, no bag, no 'player'.
    const InventoryChange slot = placeOfItem(inv, 20);
    CHECK(slot.bankSlotNumbers() == std::vector<int>{5});
    CHECK(slot.bagNumbers().empty());
    CHECK_FALSE(slot.worn);
    // In a bank bag: that bag's BAG_UPDATE and its slot, 29 to 35.
    const InventoryChange inBag = placeOfItem(inv, 22);
    CHECK(inBag.bagNumbers() == std::vector<int>{7});
    CHECK(inBag.bankSlotNumbers() == std::vector<int>{31});
    CHECK_FALSE(inBag.worn);
    // The bank bag itself.
    CHECK(placeOfItem(inv, 21).bankSlotNumbers() == std::vector<int>{31});
    // Carried items have none.
    CHECK(placeOfItem(inv, 3).bankSlotNumbers().empty());
    // Not dropped with the bags told.
    InventoryChange told;
    told.bags[6] = true;
    InventoryChange c = inBag;
    c.dropBagsTold(told);
    CHECK(c.bagNumbers().empty());
    CHECK(c.bankSlotNumbers() == std::vector<int>{31});
    CHECK(c.any());
}

TEST_CASE("an item moved is told where it was and where it is", "[inventory_change]") {
    Inventory now = carrying();
    now.setBagSlot(1, 5, ItemDef{});
    now.setBankBagSize(2, 10);
    now.setBankBagSlot(2, 0, item(858, 3, "Potion"));
    CHECK(inventoryChange(carrying(), now).bagNumbers() == std::vector<int>{2, 7});
}

TEST_CASE("a change of the item itself is its bag's", "[inventory_change]") {
    const Inventory inv = carrying();
    CHECK(placeOfItem(inv, 3).bagNumbers() == std::vector<int>{2});
    CHECK(placeOfItem(inv, 1).bagNumbers() == std::vector<int>{0, -2, -4});
    CHECK(placeOfItem(inv, 4).worn);
    CHECK_FALSE(placeOfItem(inv, 99).any());
    CHECK_FALSE(placeOfItem(inv, 0).any());
}

TEST_CASE("an item right-clicked into or out of the bank is locked until the realm answers", "[inventory]") {
    // UseContainerItem with a banker: CMSG_AUTOBANK_ITEM / CMSG_AUTOSTORE_BANK_ITEM,
    // then the item greyed; its new slot or a refusal
    // lets it go.
    const std::string inv = wowee::test::slurp("src/game/inventory_handler.cpp");
    const size_t note = inv.find("static void notePendingMoveAt(");
    REQUIRE(note != std::string::npos);
    const size_t end = inv.find("\n}", note);
    CHECK(inv.find("inv.lockItemUntilRealmAnswers(guid);", note) < end);
    for (const char* fn : {"void InventoryHandler::depositItem(", "void InventoryHandler::withdrawItem("}) {
        const size_t at = inv.find(fn);
        REQUIRE(at != std::string::npos);
        CHECK(inv.find("notePendingMoveAt(*this, owner_, srcBag, srcSlot);", at) < inv.find("\n}", at));
    }
}
TEST_CASE("BankButtonIDToInvSlotID takes a number as its bag flag", "[inventory]") {
    // A bag button when the second argument is a number (0 too),
    // a general slot otherwise (nil, true).
    const std::string api = wowee::test::slurp("src/addons/lua_inventory_api.cpp");
    const size_t fn = api.find("static int lua_BankButtonIDToInvSlotID(");
    REQUIRE(fn != std::string::npos);
    const size_t end = api.find("\n}", fn);
    CHECK(api.find("const bool isBag = lua_isnumber(L, 2) != 0;", fn) < end);
}
