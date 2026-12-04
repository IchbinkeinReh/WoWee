#pragma once

// Which of the interface's bags a change of the inventory reaches.
//
// The client raises BAG_UPDATE for the container an item is in (0x005d7320 ->
// 0x005d7070) and UNIT_INVENTORY_CHANGED where the item is worn (0x005e84c0),
// as it is created, changes, moves, or its template arrives (0x007078e0).
// Every bag and both events went out for each of them here: an item query
// answered was twelve bags redrawn, and arriving in a town thirty answers.

#include "game/inventory.hpp"

#include <algorithm>
#include <array>
#include <vector>

namespace wowee {
namespace game {

struct InventoryChange {
    /// The interface's own numbers: 0 the backpack, 1 to 4 the worn bags, 5 to
    /// 11 the bank's. The player's own slots - the backpack's, the keyring's,
    /// the tokens' - are one container to the client, told as 0, -2 and -4.
    bool own = false;
    std::array<bool, Inventory::NUM_BAG_SLOTS + Inventory::BANK_BAG_SLOTS> bags{};
    /// UNIT_INVENTORY_CHANGED "player" is owed.
    bool worn = false;

    /// Leaves out the bags `told` already named (the rebuild's diff just
    /// before an item's own change: 12340 says BAG_UPDATE once per handler).
    void dropBagsTold(const InventoryChange& told) {
        own = own && !told.own;
        for (size_t i = 0; i < bags.size(); ++i) bags[i] = bags[i] && !told.bags[i];
    }
    /// Adds what `other` names.
    void merge(const InventoryChange& other) {
        own = own || other.own;
        worn = worn || other.worn;
        for (size_t i = 0; i < bags.size(); ++i) bags[i] = bags[i] || other.bags[i];
    }

    [[nodiscard]] bool any() const {
        return own || worn || std::any_of(bags.begin(), bags.end(), [](bool b) { return b; });
    }
    /// BAG_UPDATE's arguments, in the client's order.
    [[nodiscard]] std::vector<int> bagNumbers() const {
        std::vector<int> out;
        if (own) out = {0, -2, -4};
        for (size_t i = 0; i < bags.size(); ++i)
            if (bags[i]) out.push_back(static_cast<int>(i) + 1);
        return out;
    }
};

/// Whether a slot shows something else: another item, or another count, wear,
/// state, roll or - its template come - name of it.
[[nodiscard]] inline bool slotChanged(const ItemSlot& was, const ItemSlot& now) {
    const ItemDef &a = was.item, &b = now.item;
    return a.guid != b.guid || a.itemId != b.itemId || a.stackCount != b.stackCount ||
           a.curDurability != b.curDurability || a.maxDurability != b.maxDurability || a.soulbound != b.soulbound ||
           a.wrapped != b.wrapped || a.randomPropertyId != b.randomPropertyId || a.suffixFactor != b.suffixFactor ||
           a.displayInfoId != b.displayInfoId || a.quality != b.quality || a.name != b.name;
}

/// `visibleItemWatcher`: the 3.3.5 layout, where UNIT_INVENTORY_CHANGED
/// "player" never comes from a slot change. 12340 says it from the item
/// object's own handlers only - its stack count (0x00707720), enchantments
/// (0x00708bd0 -> 0x00707f50), entry / template (0x00707960 -> 0x007078e0),
/// making (0x0070aa40) and end (0x0070afc0) - and from the player's visible
/// items (0x0060c260, an equipment move). No watcher is put on
/// ITEM_FIELD_CONTAINED / _OWNER (0x00709440), and a bag's own slot fields
/// go to 0x005d9600 (BAG_UPDATE of that bag, 0x005d7070) and the player's
/// slot fields to 0x005d9790 - neither reaches 0x005e84c0. Without that
/// watcher (older layouts) a worn slot's change still says it here.
[[nodiscard]] inline InventoryChange inventoryChange(const Inventory& was, const Inventory& now,
                                                     bool visibleItemWatcher = false) {
    InventoryChange c;
    for (int i = 0; i < Inventory::BACKPACK_SLOTS; ++i)
        c.own = c.own || slotChanged(was.getBackpackSlot(i), now.getBackpackSlot(i));
    for (int i = 0; i < Inventory::KEYRING_SLOTS; ++i)
        c.own = c.own || slotChanged(was.getKeyringSlot(i), now.getKeyringSlot(i));
    for (int i = 0; i < Inventory::NUM_EQUIP_SLOTS && !visibleItemWatcher; ++i)
        c.worn = c.worn || slotChanged(was.getEquipSlot(static_cast<EquipSlot>(i)),
                                       now.getEquipSlot(static_cast<EquipSlot>(i)));
    for (int b = 0; b < Inventory::NUM_BAG_SLOTS; ++b) {
        bool changed = was.getBagSize(b) != now.getBagSize(b);
        for (int i = 0; i < std::max(was.getBagSize(b), now.getBagSize(b)); ++i)
            changed = changed || slotChanged(was.getBagSlot(b, i), now.getBagSlot(b, i));
        c.bags[static_cast<size_t>(b)] = changed;
    }
    for (int b = 0; b < Inventory::BANK_BAG_SLOTS; ++b) {
        bool changed = was.getBankBagSize(b) != now.getBankBagSize(b);
        for (int i = 0; i < std::max(was.getBankBagSize(b), now.getBankBagSize(b)); ++i)
            changed = changed || slotChanged(was.getBankBagSlot(b, i), now.getBankBagSlot(b, i));
        c.bags[static_cast<size_t>(Inventory::NUM_BAG_SLOTS + b)] = changed;
    }
    return c;
}

/// Where one item is: the bag its own change is told of (0x005d7320), and
/// whether 0x005e84c0 says UNIT_INVENTORY_CHANGED "player" for it. That one
/// looks the item up in the player's slot array (0x00589c00), or, not found
/// there, its bag's slot (ITEM_FIELD_CONTAINED): slots 0..22 - worn, a worn
/// bag, or an item INSIDE a worn bag - say it; elsewhere only the ammunition
/// put in (entry == PLAYER_AMMO_ID, `ammoId`; 0x005e8300).
[[nodiscard]] inline InventoryChange placeOfItem(const Inventory& inv, uint64_t guid, uint32_t ammoId = 0) {
    InventoryChange c;
    if (guid == 0) return c;
    const auto ammo = [&](const ItemSlot& s) { return ammoId != 0 && s.item.itemId == ammoId; };
    for (int i = 0; i < Inventory::BACKPACK_SLOTS; ++i) {
        if (inv.getBackpackSlot(i).item.guid != guid) continue;
        c.own = true;
        c.worn = c.worn || ammo(inv.getBackpackSlot(i));
    }
    for (int i = 0; i < Inventory::KEYRING_SLOTS; ++i) {
        if (inv.getKeyringSlot(i).item.guid != guid) continue;
        c.own = true;
        c.worn = c.worn || ammo(inv.getKeyringSlot(i));
    }
    for (int i = 0; i < Inventory::NUM_EQUIP_SLOTS; ++i) {
        if (inv.getEquipSlot(static_cast<EquipSlot>(i)).item.guid != guid) continue;
        // What is worn is the player's own container too.
        c.worn = true;
        c.own = true;
    }
    for (int b = 0; b < Inventory::NUM_BAG_SLOTS; ++b)
        for (int i = 0; i < inv.getBagSize(b); ++i) {
            if (inv.getBagSlot(b, i).item.guid != guid) continue;
            c.bags[static_cast<size_t>(b)] = true;
            c.worn = true;
        }
    for (int b = 0; b < Inventory::BANK_BAG_SLOTS; ++b)
        for (int i = 0; i < inv.getBankBagSize(b); ++i) {
            if (inv.getBankBagSlot(b, i).item.guid != guid) continue;
            c.bags[static_cast<size_t>(Inventory::NUM_BAG_SLOTS + b)] = true;
            c.worn = c.worn || ammo(inv.getBankBagSlot(b, i));
        }
    for (int i = 0; i < Inventory::BANK_SLOTS; ++i)
        if (inv.getBankSlot(i).item.guid == guid) c.worn = c.worn || ammo(inv.getBankSlot(i));
    return c;
}

}  // namespace game
}  // namespace wowee
