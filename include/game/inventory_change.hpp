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
#include <unordered_map>
#include <vector>

namespace wowee {
namespace game {

struct InventoryChange {
    /// The interface's own numbers: 0 the backpack, 1 to 4 the worn bags, 5 to
    /// 11 the bank's. The player's own slots - the backpack's, the keyring's,
    /// the tokens' - are one container to the client, told as 0, -2 and -4.
    bool own = false;
    std::array<bool, Inventory::NUM_BAG_SLOTS + Inventory::BANK_BAG_SLOTS> bags{};
    /// UNIT_INVENTORY_CHANGED "player" is owed (0x005e84c0): the item, or the
    /// bag it is in, sits in one of the player's slots 0..22 (worn, a worn bag
    /// or inside one), or it is the ammunition put in (PLAYER_AMMO_ID).
    bool worn = false;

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
[[nodiscard]] inline bool itemChanged(const ItemDef& a, const ItemDef& b) {
    return a.guid != b.guid || a.itemId != b.itemId || a.stackCount != b.stackCount ||
           a.curDurability != b.curDurability || a.maxDurability != b.maxDurability || a.soulbound != b.soulbound ||
           a.wrapped != b.wrapped || a.randomPropertyId != b.randomPropertyId || a.suffixFactor != b.suffixFactor ||
           a.displayInfoId != b.displayInfoId || a.quality != b.quality || a.name != b.name;
}

[[nodiscard]] inline bool slotChanged(const ItemSlot& was, const ItemSlot& now) {
    return itemChanged(was.item, now.item);
}

/// Where each item object is, as 0x005e84c0 reads it: the container its
/// ITEM_FIELD_CONTAINED names (0 the player itself - worn, backpack, keyring,
/// bank; 1 + n a worn bag; 1 + 4 + n a bank bag) and whether it, or its bag,
/// sits in the player's slots 0..22.
struct HeldItem {
    int container = 0;
    bool low = false;
    const ItemDef* item = nullptr;
};

[[nodiscard]] inline std::unordered_map<uint64_t, HeldItem> heldItems(const Inventory& inv) {
    std::unordered_map<uint64_t, HeldItem> out;
    const auto add = [&](const ItemSlot& s, int container, bool low) {
        if (s.item.guid != 0) out[s.item.guid] = HeldItem{container, low, &s.item};
    };
    for (int i = 0; i < Inventory::NUM_EQUIP_SLOTS; ++i) add(inv.getEquipSlot(static_cast<EquipSlot>(i)), 0, true);
    for (int i = 0; i < Inventory::BACKPACK_SLOTS; ++i) add(inv.getBackpackSlot(i), 0, false);
    for (int i = 0; i < Inventory::KEYRING_SLOTS; ++i) add(inv.getKeyringSlot(i), 0, false);
    for (int i = 0; i < Inventory::BANK_SLOTS; ++i) add(inv.getBankSlot(i), 0, false);
    for (int b = 0; b < Inventory::NUM_BAG_SLOTS; ++b)
        for (int i = 0; i < inv.getBagSize(b); ++i) add(inv.getBagSlot(b, i), 1 + b, true);
    for (int b = 0; b < Inventory::BANK_BAG_SLOTS; ++b)
        for (int i = 0; i < inv.getBankBagSize(b); ++i)
            add(inv.getBankBagSlot(b, i), 1 + Inventory::NUM_BAG_SLOTS + b, false);
    return out;
}

/// `ammoId` is PLAYER_AMMO_ID. `visibleItemWatcher`: the player's visible-item
/// fields say an equipment move themselves (0x0060c260, the 3.3.5 layout), so
/// a move between the player's own slots owes nothing here, as in 12340 - only
/// the item object handlers call 0x005e84c0 (0x00707f50 a field of the item,
/// ITEM_FIELD_CONTAINED among them; 0x007078e0 its template; 0x0070afc0 its
/// destruction). Without that watcher every change of a worn slot says it.
[[nodiscard]] inline InventoryChange inventoryChange(const Inventory& was, const Inventory& now,
                                                     uint32_t ammoId = 0, bool visibleItemWatcher = false) {
    InventoryChange c;
    for (int i = 0; i < Inventory::BACKPACK_SLOTS; ++i)
        c.own = c.own || slotChanged(was.getBackpackSlot(i), now.getBackpackSlot(i));
    for (int i = 0; i < Inventory::KEYRING_SLOTS; ++i)
        c.own = c.own || slotChanged(was.getKeyringSlot(i), now.getKeyringSlot(i));
    if (!visibleItemWatcher) {
        for (int i = 0; i < Inventory::NUM_EQUIP_SLOTS; ++i)
            c.worn = c.worn || slotChanged(was.getEquipSlot(static_cast<EquipSlot>(i)),
                                           now.getEquipSlot(static_cast<EquipSlot>(i)));
    }
    const auto owes = [&](const HeldItem& h) { return h.low || (ammoId != 0 && h.item->itemId == ammoId); };
    const auto wasHeld = heldItems(was);
    const auto nowHeld = heldItems(now);
    for (const auto& [guid, n] : nowHeld) {
        const auto w = wasHeld.find(guid);
        // A new object is told by 0x0070aa40 as it is made.
        if (w == wasHeld.end()) continue;
        const bool fields = itemChanged(*w->second.item, *n.item);
        const bool contained = w->second.container != n.container;
        if ((fields || contained) && owes(n)) c.worn = true;
    }
    // Destroyed (0x0070afc0): where it was, as its bag or slot still says.
    for (const auto& [guid, w] : wasHeld)
        if (!nowHeld.count(guid) && owes(w)) c.worn = true;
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

/// Where one item is: the bag its own change is told of, and whether 0x005e84c0
/// says UNIT_INVENTORY_CHANGED "player" for it (worn, a worn bag or in one, or
/// the ammunition put in, wherever it is carried).
[[nodiscard]] inline InventoryChange placeOfItem(const Inventory& inv, uint64_t guid, uint32_t ammoId = 0) {
    InventoryChange c;
    if (guid == 0) return c;
    const auto held = heldItems(inv);
    if (const auto h = held.find(guid); h != held.end())
        c.worn = h->second.low || (ammoId != 0 && h->second.item->itemId == ammoId);
    for (int i = 0; i < Inventory::BACKPACK_SLOTS; ++i) c.own = c.own || inv.getBackpackSlot(i).item.guid == guid;
    for (int i = 0; i < Inventory::KEYRING_SLOTS; ++i) c.own = c.own || inv.getKeyringSlot(i).item.guid == guid;
    for (int i = 0; i < Inventory::NUM_EQUIP_SLOTS; ++i) {
        if (inv.getEquipSlot(static_cast<EquipSlot>(i)).item.guid != guid) continue;
        // What is worn is the player's own container too.
        c.worn = true;
        c.own = true;
    }
    for (int b = 0; b < Inventory::NUM_BAG_SLOTS; ++b)
        for (int i = 0; i < inv.getBagSize(b); ++i)
            if (inv.getBagSlot(b, i).item.guid == guid) c.bags[static_cast<size_t>(b)] = true;
    for (int b = 0; b < Inventory::BANK_BAG_SLOTS; ++b)
        for (int i = 0; i < inv.getBankBagSize(b); ++i)
            if (inv.getBankBagSlot(b, i).item.guid == guid) c.bags[static_cast<size_t>(Inventory::NUM_BAG_SLOTS + b)] = true;
    return c;
}

}  // namespace game
}  // namespace wowee
