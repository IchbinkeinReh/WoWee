// Which bags a change of the inventory is told of (game/inventory_change.hpp,
// 0x005d7070, 0x005e84c0): every answered item query told all twelve.
#include <catch_amalgamated.hpp>

#include "game/inventory_change.hpp"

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
    // 0x005e84c0: an item in a worn bag is looked up by its bag's slot (19..22),
    // which is below 0x17 - the character's too.
    CHECK(c.worn);
    // In the backpack (a slot of 23 on) it is not.
    now = carrying();
    now.setBackpackSlot(0, item(6948, 1, "Ruhestein"));
    CHECK_FALSE(inventoryChange(carrying(), now).worn);
}

TEST_CASE("the ammunition put in is the character's wherever it is (0x005e84c0)", "[inventory_change]") {
    Inventory was = carrying();
    ItemDef arrows = item(2512, 7, "Arrow");
    arrows.stackCount = 200;
    was.setBackpackSlot(3, arrows);
    Inventory now = was;
    arrows.stackCount = 199;
    now.setBackpackSlot(3, arrows);
    CHECK_FALSE(inventoryChange(was, now).worn);
    CHECK(inventoryChange(was, now, 2512).worn);
    CHECK_FALSE(inventoryChange(was, now, 2515).worn);
    // Shot to the last one: the object is destroyed where it was.
    now.setBackpackSlot(3, ItemDef{});
    CHECK(inventoryChange(was, now, 2512).worn);
    CHECK(placeOfItem(was, 7, 2512).worn);
    CHECK_FALSE(placeOfItem(was, 7).worn);
    CHECK(placeOfItem(was, 7, 2512).bagNumbers() == std::vector<int>{0, -2, -4});
}

TEST_CASE("a move between the player's own slots is the visible items' to tell", "[inventory_change]") {
    // Equipping the robe from the backpack: no field of the item changes
    // (ITEM_FIELD_CONTAINED stays the player), so with the visible-item watcher
    // (0x0060c260) nothing here; without it the worn slot says it.
    Inventory was = carrying();
    was.setEquipSlot(EquipSlot::CHEST, ItemDef{});
    was.setBackpackSlot(5, item(6120, 4, "Robe"));
    const Inventory now = carrying();
    CHECK_FALSE(inventoryChange(was, now, 0, true).worn);
    CHECK(inventoryChange(was, now, 0, false).worn);
    // A worn item's own field still says it.
    Inventory worn = carrying();
    ItemDef robe = item(6120, 4, "Robe");
    robe.curDurability = 3;
    worn.setEquipSlot(EquipSlot::CHEST, robe);
    CHECK(inventoryChange(carrying(), worn, 0, true).worn);
}

TEST_CASE("an item put into a worn bag says it, taken out to the backpack not", "[inventory_change]") {
    // ITEM_FIELD_CONTAINED changes, and 0x005e84c0 looks at where it is now.
    Inventory was = carrying();
    was.setBagSlot(1, 5, ItemDef{});
    was.setBackpackSlot(2, item(858, 3, "Potion"));
    CHECK(inventoryChange(was, carrying(), 0, true).worn);
    CHECK_FALSE(inventoryChange(carrying(), was, 0, true).worn);
    // Within the same bag only its container's slots change.
    Inventory moved = carrying();
    moved.setBagSlot(1, 5, ItemDef{});
    moved.setBagSlot(1, 0, item(858, 3, "Potion"));
    CHECK_FALSE(inventoryChange(carrying(), moved, 0, true).worn);
    CHECK(moved.getBagSlot(1, 0).item.guid == 3);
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
}

TEST_CASE("an item moved is told where it was and where it is", "[inventory_change]") {
    Inventory now = carrying();
    now.setBagSlot(1, 5, ItemDef{});
    now.setBankBagSize(2, 10);
    now.setBankBagSlot(2, 0, item(858, 3, "Potion"));
    CHECK(inventoryChange(carrying(), now).bagNumbers() == std::vector<int>{2, 7});
}

TEST_CASE("a change of the item itself is its bag's (0x00707f50)", "[inventory_change]") {
    const Inventory inv = carrying();
    CHECK(placeOfItem(inv, 3).bagNumbers() == std::vector<int>{2});
    CHECK(placeOfItem(inv, 1).bagNumbers() == std::vector<int>{0, -2, -4});
    CHECK(placeOfItem(inv, 4).worn);
    CHECK_FALSE(placeOfItem(inv, 99).any());
    CHECK_FALSE(placeOfItem(inv, 0).any());
}
