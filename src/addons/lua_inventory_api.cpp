// lua_inventory_api.cpp - Items, containers, merchant, loot, equipment, trading, auction, and mail Lua API bindings.
// Extracted from lua_engine.cpp as part of §5.1 (Tame LuaEngine).
#include "ui/unit_look.hpp"
#include "game/mail_text.hpp"
#include "game/packed_time.hpp"
#include "game/item_text.hpp"
#include "game/interface_text.hpp"
#include "addons/lua_api_helpers.hpp"
#include "game/dressing_room.hpp"
#include "game/text_tokens.hpp"
#include "addons/lua_taint.hpp"
#include "addons/lua_engine.hpp"
#include "addons/lua_api_registrations.hpp"
#include "core/application.hpp"
#include "game/inventory_slots.hpp"
#include "game/inventory_handler.hpp"
#include "game/equip_slot_fit.hpp"
#include "game/known_currencies.hpp"
#include "game/currency_categories.hpp"
#include "game/update_field_table.hpp"
#include "game/game_utils.hpp"
#include "game/stationery.hpp"
#include "game/auction_filters.hpp"
#include "game/auction_deposit.hpp"
#include "ui/framexml_takeover.hpp"
#include "core/logger.hpp"
#include "core/config_paths.hpp"
#include "pipeline/item_visual.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_layout.hpp"
#include "game/item_requirements.hpp"
#include "game/item_stat_text.hpp"
#include "game/heirloom_scaling.hpp"
#include "game/item_tooltip_rules.hpp"
#include "game/reputation_standing.hpp"
#include "game/server_notices.hpp"
#include "game/name_rules.hpp"
#include <algorithm>
#include <cstdint>
#include <optional>
#include <array>
#include <cmath>
#include <ctime>
#include <deque>
#include <cstdio>
#include <fstream>
#include <filesystem>
#include <ranges>
#include <sstream>
#include <map>
#include <set>
#include <string_view>
#include <unordered_map>

namespace wowee::addons {

// The game-error rows below are named bare, as they are inside game/.
namespace server_notice = game::server_notice;

static std::string itemClassDisplayName(game::GameHandler* gh, uint32_t itemClass);
static std::string itemSubclassDisplayName(game::GameHandler* gh, uint32_t itemClass, uint32_t subClass,
                                           bool verbose);

/// One row of StringLookups.dbc, as 0x00634910 hands back its string (+4);
/// empty for a row that is not there.
static std::string stringLookup(game::GameHandler* gh, uint32_t id) {
    auto* am = gh ? gh->services().assetManager : nullptr;
    if (!am || !am->isInitialized()) return {};
    auto dbc = am->loadDBC("StringLookups.dbc");
    if (!dbc || !dbc->isLoaded() || dbc->getFieldCount() < 2) return {};
    const int32_t row = dbc->findRecordById(id);
    if (row < 0) return {};
    return dbc->getString(static_cast<uint32_t>(row), 1);
}

/// What each side has staked in the open trade.
///
/// These answered zero alongside the cursor, on the reasoning that there is no
/// trade open when the money frame first reads them. That much is true, and it
/// is why they must answer a number - but it is only true at load. The client
/// tracks both amounts for the whole trade, and answering zero throughout meant
/// the trade window showed each side offering nothing however much gold was
/// actually on the table. Someone would accept a trade believing no gold was
/// coming, or that none was going.
static int lua_GetPlayerTradeMoney(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushnumber(L, gh ? static_cast<double>(gh->getMyTradeGold()) : 0.0);
    return 1;
}

static int lua_GetTargetTradeMoney(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushnumber(L, gh ? static_cast<double>(gh->getPeerTradeGold()) : 0.0);
    return 1;
}

/// Prices FrameXML reads straight into a money frame at load, before any
/// server has told us anything. Nil is not an option there: TabardFrame does
/// MoneyFrame_Update(frame, GetTabardCreationCost()) in its OnLoad, and the
/// update divides that by the copper-per-gold constants immediately.
static int lua_GetTabardCreationCost(lua_State* L) {
    lua_pushnumber(L, 100000.0);   // ten gold
    return 1;
}

static int lua_GetSendMailPrice(lua_State* L);  // with the letter's state, below

/// Uncommon, which is the default a fresh group starts on. Concatenated
/// straight into a global name - "ITEM_QUALITY" .. threshold .. "_DESC" - so
/// it has to be a number rather than nothing.
/// GetLootThreshold() → the quality at which group loot rules kick in.
///
/// It answered a constant uncommon, which is only the default. The party data
/// carries the real threshold and GetLootMethod beside it has been reading its
/// half of the same packet all along - so the loot dropdown showed uncommon
/// for a group that had set anything else, and setting it appeared not to
/// take.
///
/// Uncommon when there is nothing to read: a threshold of zero is what an
/// ungrouped player has, and the dropdown has no entry for it.
static int lua_GetLootThreshold(lua_State* L) {
    auto* gh = getGameHandler(L);
    // 0x0052c2a0: as the group list gave it, Poor (0) included; Uncommon
    // outside a group.
    lua_pushnumber(L, gh ? gh->getPartyData().lootThreshold : 2);
    return 1;
}

static int lua_GetMoney(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushnumber(L, gh ? static_cast<double>(gh->getMoneyCopper()) : 0.0);
    return 1;
}

// --- Merchant/Vendor API ---


// ── Bags ───────────────────────────────────────────────────────────────────

/// GetInventoryAlertStatus(index) (0x005e7fa0) → 0 fine, 1 low, 2 broken:
/// the alert the last pass held for the entry, in durabilityframe.lua's
/// INVENTORY_ALERT_STATUS_SLOTS order - eight armour slots, the three
/// weapons and the ammunition (inventory_alerts.hpp).
/// UpdateInventoryAlertStatus() runs that pass (0x005eaf30 -> 0x005e90d0).
static int lua_UpdateInventoryAlertStatus(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->updateInventoryAlerts();
    return 0;
}

static int lua_GetInventoryAlertStatus(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetInventoryAlertStatus(index)");
    auto* gh = getGameHandler(L);
    lua_pushnumber(L, gh ? gh->inventoryAlert(static_cast<int>(lua_tonumber(L, 1))) : 0);
    return 1;
}

// GetBankSlotCost(slotsOwned) → what the next bank bag slot costs, in copper.
//
// The bank compares it against the player's money the line after it asks -
//
//     local cost = GetBankSlotCost(numSlots);
//     if( GetMoney() >= cost ) then
//
// - so nil is a comparison against nothing and takes the frame down as it
// opens. Only reached while the bank window is handed over, since the events
// that lead here are registered in its OnShow and a suppressed frame never
// runs one, but that is the case this branch exists to make work.
//
// The prices are the game's own fixed schedule for the seven buyable slots,
// not a guess and not something the server quotes: ten silver, then a gold,
// then ten, twenty-five, fifty, a hundred and two hundred and fifty. Past the
// last one there is nothing left to sell, and zero is what the real client
// answers there.
// (0x0057bb30) The next slot's: BankBagSlotPrices.dbc's Cost for the row one
// past the player's own count of bought slots (PLAYER_BYTES_2 byte 2) -
// whatever is passed in, which the client reads not at all. 0 past the
// table's end.
// BankBagSlotPrices.dbc's price for the next slot after those bought, 0
// past the table (0x0057ba30).
static uint32_t nextBankSlotPrice(game::GameHandler* gh) {
    static std::unordered_map<uint32_t, uint32_t> prices;
    static bool loaded = false;
    if (!loaded && gh) {
        if (auto* am = gh->services().assetManager; am && am->isInitialized()) {
            loaded = true;
            if (auto dbc = am->loadDBC("BankBagSlotPrices.dbc"); dbc && dbc->isLoaded() && dbc->getFieldCount() >= 2)
                for (uint32_t i = 0; i < dbc->getRecordCount(); ++i)
                    prices[dbc->getUInt32(i, 0)] = dbc->getUInt32(i, 1);
        }
    }
    const uint32_t next = gh ? gh->getInventory().getPurchasedBankBagSlots() + 1u : 1u;
    const auto it = prices.find(next);
    return it != prices.end() ? it->second : 0u;
}

static int lua_GetBankSlotCost(lua_State* L) {
    lua_pushnumber(L, static_cast<double>(nextBankSlotPrice(getGameHandler(L))));
    return 1;
}

// GetNumBankSlots() → how many bank bag slots are bought, and whether that is
// all of them.
//
// The count comes off the player's own update field and this client has had it
// all along - the bank window draws its bag row from exactly this number. Only
// the binding was missing, so the interface fell through to the stub that
// answers zero for anything named GetNum*, and zero is not a harmless wrong
// answer here: bankframe.lua tints every bag button past numSlots red for
// "purchase", so a player with all seven bought was shown seven for sale.
//
// The second return is WoW's own convention - 1 when there is nothing left to
// buy, nil rather than false otherwise, which is the same thing to the `if`
// that reads it.
static int lua_GetNumBankSlots(lua_State* L) {
    auto* gh = getGameHandler(L);
    const int owned = gh ? static_cast<int>(gh->getInventory().getPurchasedBankBagSlots()) : 0;
    // Seven buyable slots, the same schedule GetBankSlotCost prices.
    constexpr int kNumBuyable = 7;
    lua_pushnumber(L, owned);
    if (owned >= kNumBuyable) lua_pushnumber(L, 1);
    else lua_pushnil(L);
    return 2;
}

/// GetContainerItemCooldown(bag, slot) → start, duration, enable
/// (0x005d7d90): the item there as its use spell cast from it (0x008090c0),
/// 0, 0, 1 without one; no item, 0, 0, 0.
static int lua_GetContainerItemCooldown(lua_State* L) {
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2)) return luaL_error(L, "Usage: GetContainerItemCooldown(index, slot)");   // 0x005d7d90
    auto* gh = getGameHandler(L);
    const int bag = static_cast<int>(luaL_optnumber(L, 1, -1));
    const int slot = static_cast<int>(luaL_optnumber(L, 2, 0));
    if (gh && slot >= 1) {
        const auto& inv = gh->getInventory();
        // Through the shared resolver, so the bank and the keyring answer too:
        // BankFrame_UpdateCooldown asks this for every one of its slots.
        const game::ItemSlot* s = containerItemSlot(inv, bag, slot);
        // 0x008090c0 on the slot's copy: its use spell or its used
        // enchantment's, 0, 0, 1 with neither.
        if (s && !s->empty()) return pushItemCopyCooldown(L, gh, s->item.itemId, s->item.guid, /*noneIsOff=*/false);
    }
    lua_pushnumber(L, 0);
    lua_pushnumber(L, 0);
    lua_pushnumber(L, 0);
    return 3;
}

/// GetContainerItemQuestInfo(bag, slot) → isQuestItem, questId, isActive.
/// The border a quest item draws in the bags comes from this; false is the
/// answer for an ordinary item and is what nearly every slot holds.
static int lua_GetContainerItemQuestInfo(lua_State* L) {
    // 0x005d9400
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
        return luaL_error(L, "Usage: GetContainerItemQuestInfo(index, slot)");
    // isQuestItem - true for a quest-bound template (bonding 4) - then the
    // quest it starts and whether that quest is in the log; nil where not
    // (0x005d9400).
    auto* gh = getGameHandler(L);
    const auto* s = gh ? containerItemSlot(gh->getInventory(), luaToClientInt(L, 1), luaToClientInt(L, 2)) : nullptr;
    const auto* info = (s && !s->empty()) ? gh->getItemInfo(s->item.itemId) : nullptr;
    if (!info) { lua_pushnil(L); lua_pushnil(L); lua_pushnil(L); return 3; }
    if (info->bindType == 4) lua_pushboolean(L, 1); else lua_pushnil(L);
    if (info->startQuestId == 0) { lua_pushnil(L); lua_pushnil(L); return 3; }
    lua_pushnumber(L, info->startQuestId);
    const auto& log = gh->getQuestLog();
    const bool active = std::any_of(log.begin(), log.end(),
                                    [&](const auto& q) { return q.questId == info->startQuestId; });
    lua_pushboolean(L, active ? 1 : 0);
    return 3;
}

/// KeyRingButtonIDToInvSlotID(id) → the inventory slot a keyring button maps
/// to. The keyring holds nothing here, and the identity is the least
/// surprising mapping for code that indexes with the result.
static int lua_KeyRingButtonIDToInvSlotID(lua_State* L) {
    // 0x005e7700
    if (!lua_isnumber(L, 1))
        return luaL_error(L, "Usage: KeyRingButtonIDToInvSlotID(buttonID)");
    // The keyring starts at inventory slot 87 (0x005e7700 adds 86).
    lua_pushnumber(L, luaToClientInt(L, 1) + 86);
    return 1;
}

/// SpellCanTargetItem() - whether something is waiting to be applied to an item.
///
/// This client does have the notion after all: a sharpening stone, an oil, an
/// enchanting scroll and a disenchant all park the use and wait for the player
/// to pick a target. Answering a flat false is what made containerframe.lua
/// take the pickup branch instead of the targeting one on every click, so
/// there was no way to finish any of them once the bags were handed over.
static int lua_SpellCanTargetItem(lua_State* L) {
    auto* gh = getGameHandler(L);
    luaPushOneOrNil(L, gh && gh->isAwaitingItemTarget());
    return 1;
}

// ── Merchant: buyback and repair ───────────────────────────────────────────
//
// MerchantFrame reads all of these and this client already tracks what they
// want - items sold back, the cost to repair everything - so answering them
// with real numbers costs nothing beyond saying so.

/// GetBuybackItemInfo(index) → name, texture, price, quantity, numAvailable,
/// isUsable. Oldest first, as WoW numbers it: the most recent sale is at
/// GetNumBuybackItems(), which is the index merchantframe.lua reads for the
/// "buy back the last thing you sold" slot on the merchant tab. The client
/// gets that order by sorting the ring slots by their own timestamp fields
/// (0x00584bb0), which is what reconcileBuybackSlots now does to the mirror.
static int lua_GetBuybackItemInfo(lua_State* L) {
    // 0x00585070: a number, else its usage line; the slot rounded.
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetBuybackItemInfo(slot)");
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(std::lround(lua_tonumber(L, 1)));
    if (!gh) { return luaReturnNil(L); }
    const auto* row = index < 1 ? nullptr : gh->buybackRowAt(static_cast<uint32_t>(index - 1));
    if (!row) {
        // Out of range answers, rather than returning nil: nil, nil, 0, 1, 0,
        // true is what 0x00585070's failure tail pushes - no name, no icon,
        // nothing to pay, one of them, none in stock, usable.  merchantframe.lua
        // only asks for rows it counted, so this is what a row number that went
        // stale leaves in the button; clicking it sends nothing, because
        // BuybackItem (0x005855c0) looks the row up in the same list and sends
        // no packet when it finds no ring slot there.
        lua_pushnil(L);
        lua_pushnil(L);
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 1);
        lua_pushnumber(L, 0);
        luaPushOneOrNil(L, 1);
        return 6;
    }
    const auto& bi = *row;

    // The ring slot's item object names it (0x00707c20 -> 0x00706d70): its
    // rolled property (ITEM_FIELD_RANDOM_PROPERTIES_ID) in the name, as in
    // GetBuybackItemLink below. The template name alone dropped the suffix
    // ("des Ebers", T545).
    // An item whose record is not held yet is asked for with the callback
    // 0x005840b0 - one more per call (0x0067ca30 last argument 0), each
    // raising MERCHANT_UPDATE when the record comes.
    if (auto* inv = gh->getInventoryHandler()) inv->askMerchantRecord(bi.item.itemId, false);
    {
        const game::ItemLinkInstance inst = gh->itemLinkInstance(bi.item.guid);
        const int32_t property = inst.randomPropertyId != 0 ? inst.randomPropertyId
                                                            : bi.item.randomPropertyId;
        const std::string name = gh->itemNameWithProperty(bi.item.name, property);
        lua_pushstring(L, name.c_str());
    }
    std::string iconPath;
    if (bi.item.displayInfoId != 0) iconPath = gh->getItemIconPath(bi.item.displayInfoId);
    if (!iconPath.empty()) lua_pushstring(L, iconPath.c_str());
    else lua_pushnil(L);
    // The realm's price for that ring slot, which is the number the client
    // shows: 0x00584b00 reads PLAYER_FIELD_BUYBACK_PRICE_1 + (slot - 74) and
    // 0x00585070 pushes that, never the item record's sell price.  What the
    // sale was worth is only what a layout naming no such field has to show -
    // the client would have no row at all there, a zero price keeping the ring
    // slot out of its list.
    const uint32_t fieldPrice = gh->buybackFieldPrice(bi.wireSlot);
    lua_pushnumber(L, fieldPrice ? static_cast<double>(fieldPrice)
                                 : static_cast<double>(bi.item.sellPrice) * bi.count);
    lua_pushnumber(L, bi.count);
    // numAvailable: the client pushes a hard zero (0x00585070). A buyback row
    // is not the merchant's stock, so there is no stock figure for it.
    lua_pushnumber(L, 0);
    // isUsable, as for a merchant's own items (0x00585070 asks 0x006dc3f0).
    const auto* binfo = gh->getItemInfo(bi.item.itemId);
    luaPushOneOrNil(L, !binfo || gh->judgeItemRequirements(*binfo).usable());
    return 6;
}

// GetBuybackItemLink(index) → the row's item link, or **no values at all**
/// 0x005852c0 reads the published (timestamp-sorted) row list exactly as
/// GetBuybackItemInfo does - `(&DAT_00bf90f8)[index-1]` behind a count test
/// against DAT_00bfa3f4 - and then asks the player's own store for the item
/// standing in that ring slot: the slot has to be below the item count at
/// object+0x18f0 and one half of the guid pair at +0x18f4 + slot*8 non-zero,
/// which is what makes a row here a row at all.  The link is the item
/// **object**'s (0x00754390 → 0x0061e3a0), pushed by FUN_0084e350.
///
/// Every other path out of that function **returns without pushing**, and so
/// does its argument test: FUN_0084df20 failing leaves "Usage:
/// GetBuybackItemLink(slot)" printed and no values on the stack.  WoWee
/// answered nil instead, which is a value - and inside another call the two
/// are not the same thing: `f(GetBuybackItemLink(i))` passes nil, or passes no
/// argument, and `select('#', ...)` counts one or zero.  merchantframe.lua:432
/// is the only reader in the shipped interface
/// (`HandleModifiedItemClick(GetBuybackItemLink(self:GetID()))`, the click
/// path that links the item in chat), where nil and nothing behave alike, but
/// an addon testing `if GetBuybackItemLink(i) then` or counting the returns
/// reads WoWee's nil as an answer the client never gave.  Its sibling
/// GetBuybackItemInfo *does* answer - six values, the failure tail 0x00585070
/// pushes - so the two are not interchangeable in either client.
///
/// The index conversion is truncation toward zero, not nearest: what
/// `ROUND((float10)FUN_0084e030(...))` in the decompile really is is an
/// `fnstcw / or $0xc00 / fldcw / fistpll` sequence at 0x00585311 - control-word
/// bits 10-11 set to 11, the x87 chop mode - which is luaToClientInt's
/// `_ftol2` semantics spelled out inline.  Do not read Ghidra's `ROUND` as
/// round-to-nearest; look for the control-word write in front of it.
static int lua_GetBuybackItemLink(lua_State* L) {
    // FUN_0084df20 first: no number, the usage line, and no values.
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetBuybackItemLink(slot)");
    auto* gh = getGameHandler(L);
    const int index = luaToClientInt(L, 1);
    if (!gh || index < 1) { return 0; }
    const auto* row = gh->buybackRowAt(static_cast<uint32_t>(index - 1));
    if (!row) { return 0; }
    const auto& bi = *row;
    const int q = static_cast<int>(bi.item.quality);
    // The ring slot holds a real item object, and the client's link for it is
    // the same one GetInventoryItemLink answers: 0x00754390(slot) →
    // 0x0061e3a0, the object builder, so the enchant and the rolled property
    // are part of what the row is called - and the property goes into the
    // link's text through ITEM_SUFFIX_TEMPLATE, for the reason written out by
    // GetInventoryItemLink's own tail.
    // One value feeds both the number and the words beside it: 0x0061e290 hands
    // the property it puts at position seven straight to 0x00706d70, which is
    // what builds the name.  The object's own fields are what the client's link
    // is made of - gems and seed included - and the row's copy is only a
    // fallback, for a ring slot whose item object never arrived.
    game::ItemLinkInstance inst = gh->itemLinkInstance(bi.item.guid);
    const int32_t property = inst.randomPropertyId != 0 ? inst.randomPropertyId
                                                        : bi.item.randomPropertyId;
    inst.randomPropertyId = property;
    std::string name = bi.item.name;
    name = gh->itemNameWithProperty(name, property);
    const std::string link = game::itemChatLink(bi.item.itemId, static_cast<uint32_t>(q),
                                                name, inst, gh->getPlayerLevel());
    lua_pushstring(L, link.c_str());
    return 1;
}

static int lua_BuybackItem(lua_State* L) {
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(luaL_checknumber(L, 1));
    if (gh && index >= 1) gh->buyBackItem(static_cast<uint32_t>(index - 1));
    return 0;
}

/// GetRepairAllCost() → cost, canRepair (0x00585990): without a merchant
/// that repairs 0 alone; else the cost less the merchant's discount and 1
/// where anything is damaged, nil where nothing is - not whether it can be
/// afforded. MerchantFrame greys the button by the second.
static int lua_GetRepairAllCost(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto all = gh ? gh->repairAllCost() : std::nullopt;
    if (!all) {
        lua_pushnumber(L, 0);
        return 1;
    }
    lua_pushnumber(L, all->cost);
    luaPushOneOrNil(L, all->damaged ? 1 : 0);
    return 2;
}

static int lua_CloseMerchant(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->closeVendor();
    return 0;
}

/// GetMerchantItemMaxStack(index) → the largest stack that can be bought at
/// once. The item's own stack limit, which is what it means.
static int lua_GetMerchantItemMaxStack(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetMerchantItemMaxStack(index)");   // 0x005842d0
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(luaL_checknumber(L, 1));
    if (!gh || index < 1) { lua_pushnumber(L, 1); return 1; }
    const auto& items = gh->getVendorItems().items;
    if (index > static_cast<int>(items.size())) { lua_pushnumber(L, 1); return 1; }
    // 0x005842d0: only a row sold one at a time (its count, +0x18, under 2)
    // answers the template's stack size (+0x5c); a bundle answers 1.
    if (items[index - 1].stackCount >= 2) { lua_pushnumber(L, 1); return 1; }
    const auto* info = gh->getItemInfo(items[index - 1].itemId);
    lua_pushnumber(L, info ? info->maxStack : 1);
    return 1;
}

/// The extended cost behind a vendor slot, or null when it is bought with coin.
///
/// The badges, marks and honour some vendors charge instead of money. Parsed
/// from the vendor inventory - which not every server sends, so the field is
/// read conditionally - and looked up through getExtendedCost.
///
/// The two lines that used to open this comment said it was not tracked and
/// that zero meant "this one costs money". Both were true once and neither
/// was true of the function they sat on, which returns the entry.
static const game::GameHandler::ExtendedCostEntry* merchantCost(lua_State* L, int index) {
    auto* gh = getGameHandler(L);
    if (!gh || index < 1) return nullptr;
    const auto& items = gh->getVendorItems().items;
    if (index > static_cast<int>(items.size())) return nullptr;
    const uint32_t costId = items[index - 1].extendedCost;
    return costId ? gh->getExtendedCost(costId) : nullptr;
}

/// _GetMerchantItemArenaRequirement(index) → rating, bracket, met - the
/// arena rating a vendor item's extended cost asks for, its bracket (0 two,
/// 1 three, 2 five, held to 0..3 as 0x006277f0 holds it) and whether one of
/// the player's teams reaches it (0x005a37b0); nothing when it asks none.
/// The tooltip's ITEM_REQ_ARENA_RATING line, for the merchant item it is
/// built for.
static int lua_GetMerchantItemArenaRequirement(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto* cost = merchantCost(L, static_cast<int>(luaL_optnumber(L, 1, 0)));
    if (!gh || !cost || cost->requiredArenaRating == 0) return 0;
    const uint32_t bracket = cost->arenaBracket > 3 ? 3u : cost->arenaBracket;
    lua_pushnumber(L, cost->requiredArenaRating);
    lua_pushnumber(L, bracket);
    lua_pushboolean(L, gh->meetsArenaRating(cost->requiredArenaRating, bracket) ? 1 : 0);
    return 3;
}

/// _GetMerchantItemPurchaseGroup(index) → name, met - the ItemPurchaseGroup a
/// vendor item's extended cost names (+0x3c) and whether the player owns one
/// of its eight items (0x006277f0 asks 0x00754a20 with flag 8: the carried
/// set plus the bank, a broken item not counting). Nothing when it names none.
static int lua_GetMerchantItemPurchaseGroup(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto* cost = merchantCost(L, static_cast<int>(luaL_optnumber(L, 1, 0)));
    if (!gh || !cost || cost->purchaseGroup == 0) return 0;
    auto* am = gh->services().assetManager;
    if (!am || !am->isInitialized()) return 0;
    auto dbc = am->loadDBC("ItemPurchaseGroup.dbc");
    if (!dbc || !dbc->isLoaded() || dbc->getFieldCount() < 10) return 0;
    const int32_t row = dbc->findRecordById(cost->purchaseGroup);
    if (row < 0) return 0;
    const auto r = static_cast<uint32_t>(row);
    std::array<uint32_t, 8> wanted{};
    for (uint32_t i = 0; i < 8; ++i) wanted[i] = dbc->getUInt32(r, 1 + i);
    bool met = false;
    auto look = [&](const game::ItemDef& d) {
        if (d.maxDurability > 0 && d.curDurability == 0) return;
        for (uint32_t w : wanted) if (w != 0 && d.itemId == w) met = true;
    };
    const auto& inv = gh->getInventory();
    inv.forEachCarried(look);
    for (int i = 0; i < game::Inventory::BANK_SLOTS; ++i)
        if (const auto& s = inv.getBankSlot(i); !s.empty()) look(s.item);
    for (int b = 0; b < game::Inventory::BANK_BAG_SLOTS; ++b) {
        if (const auto& bag = inv.getBankBagItem(b); !bag.empty()) look(bag.item);
        for (int i = 0; i < inv.getBankBagSize(b); ++i)
            if (const auto& s = inv.getBankBagSlot(b, i); !s.empty()) look(s.item);
    }
    lua_pushstring(L, dbc->getString(r, 9).c_str());
    lua_pushboolean(L, met ? 1 : 0);
    return 2;
}

// GetMerchantItemCostInfo(index) → honorPoints, arenaPoints, itemCount
//
// Three values, not one. The merchant frame reads all three and then tests
// `itemCount > 0` - against nil that is an error rather than a false, and it
// runs for every slot the vendor shows.
static int lua_GetMerchantItemCostInfo(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetMerchantItemCostInfo(index)");   // 0x005846e0
    const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
    const auto* cost = merchantCost(L, index);
    if (!cost) {
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 0);
        return 3;
    }
    int items = 0;
    for (int j = 0; j < 5; ++j) {
        if (cost->itemId[j] != 0) ++items;   // 0x005846e0: the non-zero ids
    }
    lua_pushnumber(L, cost->honorPoints);
    lua_pushnumber(L, cost->arenaPoints);
    lua_pushnumber(L, items);
    return 3;
}

// GetMerchantItemCostItem(index, i) → itemTexture, itemValue, itemLink
//
// The i-th thing a vendor wants for a slot besides coin. Counts only the filled
// entries, so the second cost is the second one shown rather than whatever sits
// in the second of five fixed fields.
static int lua_GetMerchantItemCostItem(lua_State* L) {
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2)) return luaL_error(L, "Usage: GetMerchantItemCostItem(index, itemIndex)");   // 0x00584820
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
    const int which = static_cast<int>(luaL_optnumber(L, 2, 0));
    const auto* cost = merchantCost(L, index);
    // 0x00584820: nil and 0 where the merchant row, its cost or the item'th
    // cost item is not there; the cost items counted over the non-zero ids
    // of ItemExtendedCost (+0x10..), their counts (+0x24..) as they are.
    const auto none = [L](uint32_t count) {
        lua_pushnil(L);
        lua_pushnumber(L, count);
        return 2;
    };
    if (!gh || !cost || which < 1) return none(0);

    int seen = 0;
    for (int j = 0; j < 5; ++j) {
        if (cost->itemId[j] == 0) continue;
        if (++seen != which) continue;

        // Asked for by id, because a cost item is often one the player has
        // never seen and so was never sent with the vendor list - with the
        // callback 0x005840b0 (MERCHANT_UPDATE when it comes), joined to one
        // already waiting.
        if (auto* inv = gh->getInventoryHandler()) inv->askMerchantRecord(cost->itemId[j], true);
        else gh->ensureItemInfo(cost->itemId[j]);
        const auto* info = gh->getItemInfo(cost->itemId[j]);
        // Not cached yet: nil and the count.
        if (!info) return none(cost->itemCount[j]);
        lua_pushstring(L, gh->getItemIconPath(info->displayInfoId).c_str());
        lua_pushnumber(L, cost->itemCount[j]);
        if (info && !info->name.empty()) {
    const std::string link = game::itemChatLink(cost->itemId[j], static_cast<uint32_t>(info->quality), info->name,
                                 {}, gh->getPlayerLevel());
            lua_pushstring(L, link.c_str());
        } else {
            lua_pushnil(L);
        }
        return 3;
    }
    return none(0);
}



static int lua_GetMerchantNumItems(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnZero(L); }
    lua_pushnumber(L, gh->getVendorItems().items.size());
    return 1;
}

// GetMerchantItemInfo(index) → name, texture, price, stackCount, numAvailable, isUsable
static int lua_GetMerchantItemInfo(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetMerchantItemInfo(index)");   // 0x00584e10
    auto* gh = getGameHandler(L);
    int index = static_cast<int>(luaL_checknumber(L, 1));
    if (!gh || index < 1) { return luaReturnNil(L); }
    const auto& items = gh->getVendorItems().items;
    if (index > static_cast<int>(items.size())) { return luaReturnNil(L); }
    const auto& vi = items[index - 1];
    const auto* info = gh->getItemInfo(vi.itemId);
    // No name before the item is known (0x00584e10); the picture is the list's
    // own (its display id, 0x0070a910).
    if (info) lua_pushstring(L, info->name.c_str());    // name
    else {
        if (auto* inv = gh->getInventoryHandler()) inv->askMerchantItem(vi.itemId);
        lua_pushnil(L);
    }
    // texture
    const uint32_t display = vi.displayInfoId != 0 ? vi.displayInfoId : info ? info->displayInfoId : 0u;
    const std::string iconPath = display != 0 ? gh->getItemIconPath(display) : std::string();
    if (!iconPath.empty()) lua_pushstring(L, iconPath.c_str());
    else lua_pushnil(L);
    lua_pushnumber(L, vi.buyPrice);                     // price (copper)
    lua_pushnumber(L, vi.stackCount > 0 ? vi.stackCount : 1); // stackCount
    lua_pushnumber(L, vi.maxCount == -1 ? -1 : vi.maxCount);  // numAvailable (-1=unlimited)
    // isUsable: whether the player may use it (0x006dc3f0) - level, class,
    // race, the armour or weapon type, skill, spell, reputation. The merchant
    // frame tints the icon red where it is false. Usable while the item is
    // not known yet, as the client answers for an entry it has no record of.
    // And the arena rating its cost asks for, in a bracket there is.
    const auto* cost = vi.extendedCost != 0 ? gh->getExtendedCost(vi.extendedCost) : nullptr;
    const bool rated = !cost || cost->requiredArenaRating == 0 ||
                       (cost->arenaBracket < 3 && gh->meetsArenaRating(cost->requiredArenaRating, cost->arenaBracket));
    luaPushOneOrNil(L, rated && (!info || gh->judgeItemRequirements(*info).usable()));
    // Whether it costs tokens, honour or arena points, which merchantframe
    // reads as `if ( extendedCost and (price <= 0) )` to decide whether to
    // show a token price instead of a coin one: 1 or nil (0x00584e10).
    luaPushOneOrNil(L, cost != nullptr);
    return 7;
}

// GetMerchantItemLink(index) → item link
static int lua_GetMerchantItemLink(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetMerchantItemLink(index)");   // 0x00584200
    auto* gh = getGameHandler(L);
    int index = static_cast<int>(luaL_checknumber(L, 1));
    if (!gh || index < 1) { return luaReturnNil(L); }
    const auto& items = gh->getVendorItems().items;
    if (index > static_cast<int>(items.size())) { return luaReturnNil(L); }
    const auto& vi = items[index - 1];
    const auto* info = gh->getItemInfo(vi.itemId);
    if (!info) { return luaReturnNil(L); }

    const std::string link = game::itemChatLink(vi.itemId, static_cast<uint32_t>(info->quality), info->name,
                                 {}, gh->getPlayerLevel());
    lua_pushstring(L, link.c_str());
    return 1;
}

// ── The vendor cursors ─────────────────────────────────────────────────────
//
// Three bindings put the coin bag - `Buy.blp` - under the pointer where the
// player is about to pay coin, and the same bag with its "cannot" art where
// they cannot pay. They are reached from a tooltip, not from a click:
// merchantframe.xml calls ShowMerchantSellCursor from the frame's OnUpdate for
// as long as `MerchantFrame.itemHover` is set, and containerframe.lua's
// ContainerFrameItemButton_OnEnter calls ShowContainerSellCursor when the
// merchant window is open on its sell tab. What is on show is therefore
// re-decided on every hover, which is the point: the hand changes the moment a
// coin lands or a bag fills up.
//
// The name says "sell" and the test is buying. The cursor is over the
// merchant's shelf, and the coin bag is the client's way of saying "coin moves
// the other way from what you usually see".

/// The two guards all three open with (0x005856d0, 0x00585890 and 0x005d8bd0
/// each start the same way), and the reason they return rather than fall back:
/// with a guard down the reference touches nothing at all, leaving whatever
/// cursor was there.
///
/// The first guard is that nothing is being carried - `FUN_007fd620`, the
/// engine's pickup record, which is also what `CursorHasItem` reads. The
/// second is that the **base** cursor is still the plain glove
/// (`FUN_00616260() == 1`): the global `ResetCursor` restores, not the current
/// one. The client replaces that base in exactly two situations, and neither
/// is a sell cursor. One is the repair hand at a vendor - cursor 17 - which
/// `ShowRepairCursor` and `InRepairMode` already model as `repairCursorUp()`;
/// the click paths agree, testing the base against that same 0x11 to decide a
/// click at a bag is a repair (0x005d0000.c:6798, 0x005d0000.c:7031). The
/// other is a spell being targeted, which is cursor 2.
static bool sellCursorAllowed(game::GameHandler* gh) {
    if (!gh) return false;
    if (!ui::frameXmlCursorItem().empty()) return false;
    if (repairCursorUp()) return false;
    if (gh->isGroundTargeting() || gh->isUnitTargeting()) return false;
    return true;
}

/// The player's side of the two PvP counters, read the way the currency tab
/// reads them: out of PLAYER_FIELD_HONOR_CURRENCY and
/// PLAYER_FIELD_ARENA_CURRENCY.Absent answers zero, which is also what the
/// reference's own blob dword holds until a realm writes it - and the extended
/// cost then fails its test, as it does there.
static std::pair<uint32_t, uint32_t> pvpCounterBalances(game::GameHandler* gh) {
    const auto player = gh->getEntityManager().getEntity(gh->getPlayerGuid());
    auto read = [player](game::UF field) -> uint32_t {
        if (!player) return 0;
        const uint16_t idx = fieldIndex(field);
        return idx == 0xFFFF ? 0u : player->getField(idx);
    };
    return {read(game::UF::PLAYER_FIELD_HONOR_CURRENCY), read(game::UF::PLAYER_FIELD_ARENA_CURRENCY)};
}

/// Whether the vendor would let this player take the item in `vi`: coin, then
/// the extended cost's honour, arena points, reagent items and arena rating.
///
/// The chain is 0x005856d0's, and it is narrower than the sixth value of
/// GetMerchantItemInfo, which answers `isUsable`: that one walks level, class,
/// race, proficiency, skill, spell and reputation
/// (`game/item_requirements.hpp`); the cursor walks money, the item's required
/// reputation, and the cost row - and nothing else. An item the player is too
/// low a level for still wears the plain coin bag, and one they can pay for but
/// have no reagents for does not.
static bool vendorPurchasePossible(game::GameHandler* gh, const game::VendorItem& vi) {
    if (gh->getMoneyCopper() < vi.buyPrice) return false;

    // The item's own reputation standing, which is the one test the reference
    // makes off the item record (`+0x50`/`+0x54` of the record 0x0067ca30
    // resolves for the entry, against the rank floors at 0x00a2d2fc).
    if (const auto* info = gh->getItemInfo(vi.itemId)) {
        if (info->requiredReputationFaction != 0) {
            const uint32_t rank = info->requiredReputationRank < 8 ? info->requiredReputationRank : 7u;
            if (gh->getFactionStanding(info->requiredReputationFaction) <
                static_cast<int32_t>(game::kItemRepRankFloor[rank])) return false;
        }
    }

    const auto* cost = gh->getExtendedCost(vi.extendedCost);
    if (!cost) return true;   // no cost row at all: coin was the only test, and it passed

    const auto [honor, arena] = pvpCounterBalances(gh);
    if (cost->honorPoints > honor || cost->arenaPoints > arena) return false;

    // Each thing the row wants besides coin. The reference tests an entry only
    // when both halves are filled, and counts the item the same way
    // GetItemCount does (0x00754d00 with no mode).
    // That is the mask 0x247 (0x007546f0): worn, the bags and what they hold,
    // the backpack, the keyring and the currency-token slots (0x200, slots
    // 0x76..0x95 - where the emblems a row asks for are kept), no broken item.
    const auto held = [&](uint32_t id) {
        uint32_t n = 0;
        gh->getInventory().forEachCarried([&](const game::ItemDef& d) {
            if (d.itemId != id || (d.maxDurability != 0 && d.curDurability == 0)) return;
            n += d.stackCount > 0 ? d.stackCount : 1;
        });
        return n + gh->currencyTokenCount(id);
    };
    for (int j = 0; j < 5; ++j) {
        if (cost->itemId[j] == 0 || cost->itemCount[j] == 0) continue;
        if (held(cost->itemId[j]) < cost->itemCount[j]) return false;
    }

    // The arena gate: a rating asked (row +0x38) for a bracket the row names at
    // all (row +0xc, 0 two, 1 three, 2 five - the same pair
    // GetMerchantItemArenaRequirement answers with).
    if (cost->requiredArenaRating != 0 && cost->arenaBracket < 3 &&
        !gh->meetsArenaRating(cost->requiredArenaRating, cost->arenaBracket)) return false;
    return true;
}

// ShowMerchantSellCursor(index) - the coin bag over a vendor's shelf slot.
//
// Out of range, or an entry with no item behind it, leaves the pointer alone:
// 0x005856d0 tests the record and returns without calling the setter at all.
static int lua_ShowMerchantSellCursor(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: ShowMerchantSellCursor(index)");
    auto* gh = getGameHandler(L);
    if (!sellCursorAllowed(gh)) return 0;
    const int index = luaToClientInt(L, 1);
    const auto& items = gh->getVendorItems().items;
    if (index < 1 || index > static_cast<int>(items.size())) return 0;
    const auto& vi = items[index - 1];
    if (vi.itemId == 0) return 0;
    ui::frameXmlSetScriptCursor(vendorPurchasePossible(gh, vi)
                                    ? ui::kCursorKindBuy : ui::kCursorKindBuyError);
    return 0;
}

// ShowBuybackSellCursor(index) - the same pair over the buyback list.
//
// One test, and it is the realm's price for that ring slot rather than the
// price the sale was worth: 0x00585890 reads PLAYER_FIELD_BUYBACK_PRICE_1 +
// (slot - 74) exactly as GetBuybackItemInfo does, and compares it against the
// money with `price <= money`. A layout naming no such field answers 0, which
// reads as affordable - there too.
static int lua_ShowBuybackSellCursor(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: ShowBuybackSellCursor(index)");
    auto* gh = getGameHandler(L);
    if (!sellCursorAllowed(gh)) return 0;
    const int index = luaToClientInt(L, 1);
    const auto* row = index < 1 ? nullptr : gh->buybackRowAt(static_cast<uint32_t>(index - 1));
    if (!row) return 0;
    const uint32_t price = gh->buybackFieldPrice(row->wireSlot);
    ui::frameXmlSetScriptCursor(gh->getMoneyCopper() >= price
                                    ? ui::kCursorKindBuy : ui::kCursorKindBuyError);
    return 0;
}

// ShowContainerSellCursor(bag, slot) - the coin bag, with no test of its own.
//
// Selling an item from the bags gives coin whatever else is true of it, so
// 0x005d8bd0 asks nothing about price or requirements: it resolves the slot,
// and puts the bag cursor up unless the item carries one flag.
//
// That flag is byte +0x394 bit 0 of the item **object**, and it is not a
// condition the client reads off the wire: it is worked out once, when the
// object is filled in, from two dwords of the record hanging at object +0xd0
// (0x00590000.c:7241). Every binding that acts on an item tests it and
// refuses when it is set - PickupContainerItem (0x005d0000.c:6782),
// SplitContainerItem (0x005d0000.c:6943), UseContainerItem (0x005d0000.c:7015),
// SocketContainerItem (0x005d0000.c:7164), GetItemGem, and this one - so it
// marks an item the player cannot do anything with at all, which is what a
// keyring's contents are in this expansion. This client keeps no such flag on
// an item, so the container the interface named is what is tested here: the
// keyring is the one it addresses as a container and cannot act on. Note that
// containerframe.lua already takes the keyring branch before it ever gets here
// (it shows a tooltip and calls CursorUpdate instead), so what the rule guards
// against is an addon asking directly.
static int lua_ShowContainerSellCursor(lua_State* L) {
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
        return luaL_error(L, "Usage: ShowContainerSellCursor(index, slot)");
    auto* gh = getGameHandler(L);
    if (!sellCursorAllowed(gh)) return 0;
    const int container = luaToClientInt(L, 1);
    const int slot = luaToClientInt(L, 2);
    if (container == kKeyringContainer) return 0;
    const auto* itemSlot = containerItemSlot(gh->getInventory(), container, slot);
    if (!itemSlot || itemSlot->empty()) return 0;
    ui::frameXmlSetScriptCursor(ui::kCursorKindBuy);
    return 0;
}

static int lua_CanMerchantRepair(lua_State* L) {
    auto* gh = getGameHandler(L);
    luaPushOneOrNil(L, gh && gh->getVendorItems().canRepair ? 1 : 0);
    return 1;
}

// UnitStat(unit, statIndex) → base, effective, posBuff, negBuff

/// The instance numbers of an "item:" link as 0x0050f630 reads them: the
/// enchant, the first three gems, the suffix and the seed (the unique id).
struct LinkedInstance {
    uint32_t enchant = 0;
    uint32_t gems[3] = {0, 0, 0};
    int32_t suffix = 0;
    uint32_t seed = 0;
};

static bool linkedInstance(const std::string& text, LinkedInstance& out) {
    const auto pos = text.find("item:");
    if (pos == std::string::npos) return false;
    // id:enchant:gem1:gem2:gem3:gem4:suffix:unique
    long v[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    const char* p = text.c_str() + pos + 5;
    for (int i = 0; i < 8; ++i) {
        char* end = nullptr;
        v[i] = std::strtol(p, &end, 10);
        if (*end != ':') break;
        p = end + 1;
    }
    out.enchant = static_cast<uint32_t>(v[1]);
    out.gems[0] = static_cast<uint32_t>(v[2]);
    out.gems[1] = static_cast<uint32_t>(v[3]);
    out.gems[2] = static_cast<uint32_t>(v[4]);
    out.suffix = static_cast<int32_t>(v[6]);
    out.seed = static_cast<uint32_t>(v[7]);
    return true;
}

/// An item id from an id, an "item:" link or the name of an item whose
/// object was made, compared without case (0x00709de0: the name table, not
/// the item cache - T560) - what every one of these functions is documented
/// to accept.
static uint32_t itemIdFromArg(lua_State* L, int index) {
    if (lua_isnumber(L, index)) {
        return static_cast<uint32_t>(lua_tonumber(L, index));
    }
    if (lua_isstring(L, index)) {
        const char* s = lua_tostring(L, index);
        std::string str(s ? s : "");
        const auto pos = str.find("item:");
        if (pos != std::string::npos) {
            return static_cast<uint32_t>(std::strtoul(str.c_str() + pos + 5, nullptr, 10));
        }
        auto* gh = getGameHandler(L);
        return gh ? gh->itemEntryByName(str) : 0u;
    }
    return 0;
}

// The icon of a display as 0x0070a910 names it: StringLookups row 3, a
// backslash and ItemDisplayInfo's icon, INV_Misc_QuestionMark when the
// display has none ("%s%s%s" in GetItemIcon 0x00517020 and GetItemInfo
// 0x00516c60).
static std::string itemIconTexture(game::GameHandler* gh, uint32_t displayId) {
    std::string path = displayId ? gh->getItemIconPath(displayId) : std::string();
    if (path.empty()) path = "Interface\\Icons\\INV_Misc_QuestionMark";
    const std::string dir = stringLookup(gh, 3);
    if (!dir.empty()) {
        // The resolver answers under Interface\Icons; the client builds the
        // same path from the lookup row.
        const auto slash = path.find_last_of('\\');
        path = dir + "\\" + path.substr(slash == std::string::npos ? 0 : slash + 1);
    }
    return path;
}

// GetItemIcon(item) (0x00517020): the icon of Item.dbc's display (+0x14) for
// the item - a number, or an "item:" link or the name of a cached item
// (0x00709de0, names compared without case) - as StringLookups row 3, a
// backslash and ItemDisplayInfo's icon, INV_Misc_QuestionMark when that has
// none (0x0070a910). Nothing at all, not even nil, for an id Item.dbc lacks.
static int lua_GetItemIcon(lua_State* L) {
    auto* gh = getGameHandler(L);
    const int32_t itemId = static_cast<int32_t>(itemIdFromArg(L, 1));
    auto* am = gh ? gh->services().assetManager : nullptr;
    if (itemId <= 0 || !am || !am->isInitialized()) return 0;
    auto items = am->loadDBCOptional("Item.dbc");
    if (!items || !items->isLoaded() || items->getFieldCount() < 6) return 0;
    const int32_t row = items->findRecordById(static_cast<uint32_t>(itemId));
    if (row < 0) return 0;
    const uint32_t displayId = items->getUInt32(static_cast<uint32_t>(row), 5);
    lua_pushstring(L, itemIconTexture(gh, displayId).c_str());
    return 1;
}

// IsDressableItem(item) → whether the dress-up model can wear or hold it
//
// Armour and weapons only: everything else has no display slot, and the frame
// opens an empty preview for anything that answers yes.
/// 0x005980d0: a recipe is what it makes, and one not known yet waits for the
/// server's answer (0x005980b0).
/// `enchants` are the link's or the item's; what comes later, or is made by a recipe, has none.
static void tryOnItem(ui::Widget& w, game::GameHandler& gh, uint32_t itemId, std::span<const uint32_t> enchants = {},
                      int depth = 0) {
    namespace room = game::dressing_room;
    if (itemId == 0 || depth > 4) return;
    const auto* info = gh.getItemInfo(itemId);
    if (!info) {
        if (std::find(w.tryOnAsked.begin(), w.tryOnAsked.end(), itemId) == w.tryOnAsked.end())
            w.tryOnAsked.push_back(itemId);
        gh.ensureItemInfo(itemId);
        return;
    }
    if (info->displayInfoId == 0) return;
    if (const uint32_t made = gh.itemMadeByRecipe(*info)) {
        tryOnItem(w, gh, made, {}, depth + 1);
        return;
    }
    const uint8_t type = static_cast<uint8_t>(info->inventoryType);
    switch (room::tryOnKind(type)) {
        case room::TryOn::Worn: {
            auto* assets = gh.services().assetManager;
            const bool any = std::any_of(enchants.begin(), enchants.end(), [](uint32_t id) { return id != 0; });
            const uint32_t visual = any && assets && assets->isInitialized()
                                        ? pipeline::itemVisualOf(*assets, info->displayInfoId, enchants)
                                        : 0u;
            w.tryOnItems.push_back({info->displayInfoId, type, itemId, visual});
            break;
        }
        case room::TryOn::NothingToShow: break;
        case room::TryOn::NotEquippable: gh.sayGameError(game::server_notice::kNotEquippable); break;
    }
}

void tryOnAskedItems(ui::Widget& w, game::GameHandler* gh) {
    if (!gh || w.tryOnAsked.empty()) return;
    const std::vector<uint32_t> asked = std::exchange(w.tryOnAsked, {});
    for (const uint32_t itemId : asked) tryOnItem(w, *gh, itemId);
}

/// __WoweeTryOn(frame, itemLinkOrId) - put an item on a model frame.
///
/// DressUpModel:TryOn(link) is the "try on" every item link and auction row
/// offers. The list belongs to the frame rather than to the application: a
/// second dressing room would have its own, and closing one is what empties it.
///
/// What it takes the place of is the figure's to say (game/dressing_room.hpp).
static int lua_WoweeTryOn(lua_State* L) {
    auto* gh = getGameHandler(L);
    auto* tree = getWidgetTree(L);
    if (!gh || !tree || !lua_istable(L, 1)) return 0;
    lua_getfield(L, 1, "__wid");
    const uint32_t id = static_cast<uint32_t>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    auto* w = tree->get(id);
    if (!w) return 0;

    // What 0x00598830 accepts: a number is an item id; a string holding
    // "item:" is a link; one holding "enchant:" names a trade spell
    // (Attributes 0x20) whose first effect makes an item (EffectItemType[0]),
    // which is what is tried on; any other string is the name of an item the
    // player carries (0x00754c30, the carried set 0x247). Anything else, or a
    // spell or name that finds nothing, is ERR_NOT_EQUIPPABLE.
    uint32_t itemId = 0;
    std::array<uint32_t, 5> enchants{};
    bool found = false;
    if (lua_isnumber(L, 2)) {
        itemId = static_cast<uint32_t>(lua_tonumber(L, 2));
        found = true;
    } else if (lua_isstring(L, 2)) {
        const std::string arg = lua_tostring(L, 2);
        if (const auto at = arg.find("item:"); at != std::string::npos) {
            itemId = static_cast<uint32_t>(std::strtoul(arg.c_str() + at + 5, nullptr, 10));
            // Its enchant and its four gems' (0x0050f630).
            enchants = game::itemLinkEnchants(arg);
            found = true;
        } else if (const auto en = arg.find("enchant:"); en != std::string::npos) {
            const long spellId = std::strtol(arg.c_str() + en + 8, nullptr, 10);
            if (spellId > 0) {
                gh->loadSpellNameCache();
                const auto& cache = gh->spellNameCacheRef();
                const auto sp = cache.find(static_cast<uint32_t>(spellId));
                if (sp != cache.end() && (sp->second.attr & 0x20u) != 0 &&
                    sp->second.effectItemType0 != 0) {
                    itemId = sp->second.effectItemType0;
                    found = true;
                }
            }
        } else if (!arg.empty()) {
            std::string wanted = arg;
            toLowerInPlace(wanted);
            gh->getInventory().forEachCarried([&](const game::ItemDef& item) {
                if (found) return;
                std::string name = item.name;
                if (name.empty()) {
                    if (const auto* known = gh->getItemInfo(item.itemId)) name = known->name;
                }
                toLowerInPlace(name);
                if (!name.empty() && name == wanted) {
                    itemId = item.itemId;
                    found = true;
                }
            });
            if (found) std::tie(enchants[0], enchants[1]) = gh->carriedItemEnchants(itemId);   // 0x00708040
        }
    }
    if (!found) {
        gh->sayGameError(game::server_notice::kNotEquippable);
        return 0;
    }
    tryOnItem(*w, *gh, itemId, enchants);
    return 0;
}

/// __WoweeSetModelCreature(frame, entry) - what a model frame is showing.
///
/// The companion preview names a creature this way, by its entry. The id is
/// written onto the frame rather than acted on here, because
/// building the model needs the offscreen view and those live in the render
/// loop; zero clears it.
static int lua_WoweeSetModelCreature(lua_State* L) {
    if (!lua_isnumber(L, 2)) return luaL_error(L, "Usage: SetCreature(creatureID)");   // 0x00597960
    auto* tree = getWidgetTree(L);
    if (!tree || !lua_istable(L, 1)) return 0;
    lua_getfield(L, 1, "__wid");
    const uint32_t id = static_cast<uint32_t>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    tree->showModelCreature(id, static_cast<uint32_t>(lua_tointeger(L, 2)));
    return 0;
}

/// Model:Undress (0x00597e90 -> 0x00597ba0) empties every item slot and both
/// hands, what was tried on included. Dress (0x00597ed0) and RefreshUnit
/// (0x00597b00) build the figure from its unit again (0x005977e0), which takes
/// off what was tried on and puts back what Undress removed.
/// __WoweeUndress(frame).
static int lua_WoweeUndress(lua_State* L) {
    auto* tree = getWidgetTree(L);
    if (auto* w = tree ? tree->get(calledWidget(L)) : nullptr) {
        w->tryOnItems.clear();
        w->undressed = true;
    }
    return 0;
}

/// __WoweeRedress(frame).
static int lua_WoweeRedress(lua_State* L) {
    auto* tree = getWidgetTree(L);
    if (!tree) return 0;
    const uint32_t id = calledWidget(L);
    tree->refreshModelUnit(id);
    if (auto* w = tree->get(id); w && w->modelSource == ui::Widget::ModelSource::Unit)
        takeUnitAlpha(getGameHandler(L), *w);
    return 0;
}

// IsDressableItem(item) (0x00517530): an item that goes on a slot, or one
// whose spell teaches (effect 36) a spell whose first effect makes (24) such
// an item - a pattern or a plan. The taught spell is the effect's own, or else
// the item's spell triggered on learning (6). Each item asked about has to be
// cached; nothing is queried.
static int lua_IsDressableItem(lua_State* L) {
    auto* gh = getGameHandler(L);
    const uint32_t itemId = itemIdFromArg(L, 1);
    const auto* info = (gh && itemId) ? gh->getItemInfo(itemId) : nullptr;
    const auto wearable = [](const game::ItemQueryResponseData* i) {
        return i && i->valid && i->inventoryType != 0;
    };
    bool dressable = wearable(info);
    if (!dressable && info && info->valid) {
        gh->loadSpellNameCache();
        const auto& cache = gh->spellNameCacheRef();
        for (const auto& sp : info->spells) {
            if (sp.spellId == 0) continue;
            const auto own = cache.find(sp.spellId);
            if (own == cache.end() || own->second.effectIds[0] != 36) continue;
            uint32_t taught = own->second.effectTriggerSpell[0];
            if (taught == 0) {
                for (const auto& other : info->spells)
                    if (other.spellTrigger == 6) { taught = other.spellId; break; }
            }
            const auto made = cache.find(taught);
            if (made == cache.end() || made->second.effectIds[0] != 24) continue;
            if (wearable(gh->getItemInfo(made->second.effectItemType0))) { dressable = true; break; }
        }
    }
    luaPushOneOrNil(L, dressable ? 1 : 0);
    return 1;
}

/// GetItemFamily(itemIdOrLink) - which specialised bag an item belongs in.
///
/// A mask, and zero for anything an ordinary bag holds, which is most items.
/// On a bag it says what that bag accepts, which is what an addon asks it for:
/// Bagnon's BagSlotInfo:GetBagType hands the answer straight to bit.band, so an
/// unbound GetItemFamily returned nil and took down every item slot it was
/// drawing - the bag frame opened and stayed empty.
///
/// Zero rather than nil when the item is not cached yet. The callers do
/// arithmetic on this without checking, exactly as they do against the real
/// client, where the answer is always a number.
static int lua_GetItemFamily(lua_State* L) {
    auto* gh = getGameHandler(L);
    const uint32_t itemId = itemIdFromArg(L, 1);
    const auto* info = (gh && itemId) ? gh->getItemInfo(itemId) : nullptr;
    // 0x00510f20: nothing at all for an item not in the cache.
    if (!info || !info->valid) return 0;
    lua_pushnumber(L, info->bagFamily);
    return 1;
}

/// GetItemCooldown(item) → start, duration, enable (0x00510fc0): an id or a
/// link; the item's use spell as cast from it (0x00809030), 0, 0, 0 with none.
static int lua_GetItemCooldown(lua_State* L) {
    auto* gh = getGameHandler(L);
    return pushItemCooldown(L, gh, itemIdFromArg(L, 1));
}

static int lua_GetItemInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnNil(L); }

    const uint32_t itemId = itemIdFromArg(L, 1);
    if (itemId == 0) { return luaReturnNil(L); }

    // 0x00516c60 asks the item cache without a callback (0x0067ca30 with
    // none): an item not cached is nothing, and nothing is queried. Whoever
    // shows an item asks for it the way 12340's own caller does - the
    // tooltip builder (0x006277f0, callback 0x00626650: _WoweePopulateItemTooltip
    // and showItemRetrieving), the loot, merchant, quest, auction and mail
    // handlers on their lists.
    const auto* info = gh->getItemInfo(itemId);
    if (!info) return luaReturnNil(L);

    // 0x00516c60 reads a link whole (0x0050f630): the enchant, three gems, the
    // random property and the unique id go into the link it answers
    // (0x0061e290, the fourth gem written 0, the level the player's own), and
    // the property names the item in both (0x00706d70: ITEM_SUFFIX_TEMPLATE
    // with ItemRandomProperties' name, a negative id ItemRandomSuffix's). An id
    // or a name has none of them.
    game::ItemLinkInstance inst;
    LinkedInstance linked;
    if (!lua_isnumber(L, 1) && lua_isstring(L, 1) && linkedInstance(lua_tostring(L, 1), linked)) {
        inst.enchantId = linked.enchant;
        for (size_t i = 0; i < 3; ++i) inst.gems[i] = linked.gems[i];
        inst.randomPropertyId = linked.suffix;
        inst.seed = linked.seed;
    }
    const std::string name = gh->itemNameWithProperty(info->name, inst.randomPropertyId);
    lua_pushstring(L, name.c_str());                 // 1: name
    const std::string link = game::itemChatLink(itemId, static_cast<uint32_t>(info->quality), name,
                                 inst, gh->getPlayerLevel());
    lua_pushstring(L, link.c_str());                 // 2: link
    lua_pushnumber(L, info->quality);                // 3: quality
    lua_pushnumber(L, info->itemLevel);              // 4: iLevel
    lua_pushnumber(L, info->requiredLevel);          // 5: requiredLevel
    // 6: class (type string) - map itemClass to display name
    {
        static constexpr const char* kItemClasses[] = {
            "Consumable", "Bag", "Weapon", "Gem", "Armor", "Reagent", "Projectile",
            "Trade Goods", "Generic", "Recipe", "Money", "Quiver", "Quest", "Key",
            "Permanent", "Miscellaneous", "Glyph"
        };
        // The interface's own (localized) name from ItemClass.dbc, as the
        // client answers it; the English table only where there is none.
        std::string cls = itemClassDisplayName(gh, info->itemClass);
        if (cls.empty()) cls = info->itemClass < 17 ? kItemClasses[info->itemClass] : "Miscellaneous";
        lua_pushstring(L, cls.c_str());
    }
    // 7: subclass - ItemSubClass's VerboseName, else its DisplayName
    // (0x00516c60), else the name the item query left.
    {
        std::string sub = itemSubclassDisplayName(gh, info->itemClass, info->subClass, true);
        if (sub.empty()) sub = info->subclassName;
        lua_pushstring(L, sub.c_str());
    }
    lua_pushnumber(L, info->maxStack > 0 ? info->maxStack : 1); // 8: maxStack
    // 9: equipSlot - WoW inventoryType to INVTYPE string
    {
        // One table for both directions of this fact - see kLuaInvTypes.
        uint32_t invType = info->inventoryType;
        lua_pushstring(L, invType < kNumInvTypes ? kLuaInvTypes[invType] : "");
    }
    // 10: texture - always a path, the question mark for a display without
    // an icon (0x0070a910).
    lua_pushstring(L, itemIconTexture(gh, info->displayInfoId).c_str());
    lua_pushnumber(L, info->sellPrice);              // 11: vendorPrice
    return 11;
}

// GetItemQualityColor(quality) → r, g, b, hex
// Quality: 0=Poor(gray), 1=Common(white), 2=Uncommon(green), 3=Rare(blue),
//          4=Epic(purple), 5=Legendary(orange), 6=Artifact(gold), 7=Heirloom(gold)
static int lua_GetItemQualityColor(lua_State* L) {
    // 0x00510e20: rounded; anything past 7 is Common (0x0061a510). The
    // channels are the table's bytes over 255, and the code is the whole
    // "|cff..." prefix (0x0061a530). Heirloom carries Artifact's colour in
    // this build.
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetItemQualityColor(index)");
    auto q = static_cast<uint32_t>(std::llround(lua_tonumber(L, 1)));
    if (q > 7) q = 1;
    static constexpr uint8_t kRgb[8][3] = {
        {0x9d, 0x9d, 0x9d}, {0xff, 0xff, 0xff}, {0x1e, 0xff, 0x00}, {0x00, 0x70, 0xdd},
        {0xa3, 0x35, 0xee}, {0xff, 0x80, 0x00}, {0xe6, 0xcc, 0x80}, {0xe6, 0xcc, 0x80}};
    static constexpr const char* kCode[8] = {
        "|cff9d9d9d", "|cffffffff", "|cff1eff00", "|cff0070dd",
        "|cffa335ee", "|cffff8000", "|cffe6cc80", "|cffe6cc80"};
    for (int c = 0; c < 3; ++c) lua_pushnumber(L, kRgb[q][c] * (1.0 / 255.0));
    lua_pushstring(L, kCode[q]);
    return 4;
}

// GetItemCount(itemId [, includeBank]) → count
// ---- Money frame ----
//
// Shared by the quest giver, the merchant, the bank, the mail frame and the
// quest tracker, so one gap here is five elements' worth. None of it showed up
// in a scan of any of those frames: they reach it through the money frame's own
// file, which they pull in rather than declare.

/// GetCoinText(amount [, separator]) -> "12 Gold, 30 Silver, 45 Copper"
/// (0x00510c60 -> 0x007e7d80).
///
/// Gold, silver and copper (0x007e7c70), each through its global string -
/// GOLD_AMOUNT, SILVER_AMOUNT, COPPER_AMOUNT - joined by the separator, ", "
/// unless given. A denomination of zero is left out, so no money at all is
/// the empty string. It was an alias of GetCoinTextureString, which draws the
/// coin icons this one spells out in words.
/// One denomination as 0x007e7d80 writes it: SStrPrintf (0x0076f070) into a
/// 0x400 buffer with the global string as the format and the count as its one
/// argument. The format is the interface's to set, so it is not handed to
/// printf here: each integer conversion (d i u o x X c, with its flags, width
/// and precision) is formatted on its own, the first taking the count; "%%"
/// is a percent sign; anything else - a %s, %f, %n, or a second conversion,
/// which in the client read past the one argument - writes nothing.
static std::string formatCoinAmount(const char* format, int32_t count) {
    std::string out;
    bool used = false;
    for (const char* p = format; *p && out.size() < 0x3ff; ++p) {
        if (*p != '%') { out += *p; continue; }
        const char* start = p++;
        std::string spec = "%";
        while (*p && std::strchr("-+ #0", *p)) spec += *p++;
        int digits = 0;
        while (*p >= '0' && *p <= '9') { if (++digits <= 3) spec += *p; ++p; }
        if (*p == '.') {
            spec += *p++;
            digits = 0;
            while (*p >= '0' && *p <= '9') { if (++digits <= 3) spec += *p; ++p; }
        }
        while (*p && std::strchr("hlLqjzt", *p)) ++p;  // length modifiers
        if (!*p) break;
        if (*p == '%' && p == start + 1) { out += '%'; continue; }
        if (!std::strchr("diuoxXc", *p) || used) continue;
        used = true;
        spec += *p;
        char piece[64];
        if (*p == 'c') std::snprintf(piece, sizeof(piece), spec.c_str(), static_cast<int>(static_cast<unsigned char>(count)));
        else if (*p == 'd' || *p == 'i') std::snprintf(piece, sizeof(piece), spec.c_str(), static_cast<int>(count));
        else std::snprintf(piece, sizeof(piece), spec.c_str(), static_cast<unsigned>(count));
        out += piece;
    }
    if (out.size() > 0x3ff) out.resize(0x3ff);
    return out;
}

static int lua_GetCoinText(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetCoinText(amount [,separator])");
    const char* separator = luaL_optstring(L, 2, ", ");
    auto amount = static_cast<int32_t>(std::lround(lua_tonumber(L, 1)));
    static constexpr std::array<std::pair<const char*, int32_t>, 3> kCoins{{
        {"GOLD_AMOUNT", 10000}, {"SILVER_AMOUNT", 100}, {"COPPER_AMOUNT", 1}}};
    std::string out;
    for (const auto& [token, unit] : kCoins) {
        // 0x007e7c70: gold and silver only from an amount at least their
        // size; copper is whatever is left, a negative amount included.
        const int32_t count = unit == 1 ? amount : (amount < unit ? 0 : amount / unit);
        if (count != 0 && unit != 1) amount %= unit;
        if (count == 0) continue;
        lua_getglobal(L, token);
        const char* format = lua_isstring(L, -1) ? lua_tostring(L, -1) : token;
        const std::string piece = formatCoinAmount(format, count);
        lua_pop(L, 1);
        if (!out.empty()) out += separator;
        out += piece;
    }
    lua_pushstring(L, out.c_str());
    return 1;
}

// Moving money with the cursor: picking an amount up, dropping it into a trade,
// a mail, a mail's cash-on-delivery box, or the guild bank.
//
// Kept for the two money types this client cannot move - the guild bank's and
// the auction's - where the gesture exists in the interface and there is
// nowhere for it to land. Trade and mail have their own now: the cursor does
// carry money, and the comment that used to sit here saying otherwise was
// written before PickupPlayerMoney and setCursorMoney were.
static int lua_MoneyCursorNoop(lua_State* L) { (void)L; return 0; }

/// The drop half of the money gesture, for the trade window.
///
/// MoneyTypeInfo["PLAYER_TRADE"].DropFunc calls this with **no argument**: the
/// amount is whatever is on the cursor, which is the whole design the cursor
/// helper describes - the frame it is dropped on reads the amount, puts it
/// where it belongs and clears the cursor. A no-op meant dragging gold onto a
/// trade did nothing, and there is no other way to offer money in this panel.
///
/// AddTradeMoney (0x00586d90) asks no taint check: the one at 0x00586930 is
/// the trade update's, where it guards taking both acceptances back.
static int lua_AddTradeMoney(lua_State* L) {
    dropCursorMoneyOnTrade(L);
    return 0;
}

/// The pick-up half: take money back off the trade onto the cursor
/// (0x00586810 -> 0x00704320): only an amount above nothing and no more than
/// is offered; the trade is left at the rest and the amount goes on the
/// cursor. Any other amount does nothing at all.
static int lua_PickupTradeMoney(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: PickupTradeMoney(amount)");   // 0x00586810
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const uint64_t offered = gh->getMyTradeGold();
    const int32_t amount = luaToClientInt(L, 1);
    if (amount <= 0 || static_cast<uint64_t>(amount) > offered) {
        LOG_WARNING("PickupTradeMoney(", amount, "): not between 1 and the ", offered,
                    " offered, ignored as the client ignores it");
        return 0;
    }
    const uint64_t take = static_cast<uint64_t>(amount);
    gh->setTradeGold(offered - take);
    setCursorMoney(L, take);
    return 0;
}


/// Which item the three refund verbs mean, in either of the two spellings they
/// accept for one argument pair.
///
/// All three read one more argument than these took: 0x0084e030 followed by
/// 0x0088b9c0 turns arg 3 - arg 4 for the item getter - into the isEquipped
/// flag, and when it is set the *second* argument stops being a slot in a bag
/// and becomes a slot of the character pane. The client's own guard is
/// `0x12 < slot - 1U`, so 1..19, the same Lua numbering the equip verbs in
/// lua_action_api.cpp use. The first argument is still read and still has to
/// be a number; the equipped branch simply never uses it.
///
/// The interface reaches that branch from the character pane rather than the
/// bags: paperdollframe.lua:1241 hands the paperdoll button to
/// MerchantFrame_SetRefundItem(self, 1), and merchantframe.lua:387 then asks
/// the price question about what is being worn. A worn item carries a purchase
/// record exactly like a bagged one, because the record hangs off the item and
/// not off where it is kept.
///
/// Two gates the two getters apply to the item itself are not modelled: both
/// pass it through 0x00708ac0, which asks whether bit 0xd of one of its
/// properties is set - the same bit GetContainerItemGems gates a gem reading
/// on, and what the bit names is not pinned here - and compare its guid
/// against a pair the merchant path fills as the out-parameter of its own item
/// lookups. Neither decides an answer when only one item can match the
/// arguments.
static uint64_t refundItemGuid(game::GameHandler* gh, int bag, int slot, bool isEquipped) {
    if (!gh) return 0;
    if (!isEquipped) return containerSlotGuid(gh, bag, slot);
    if (slot < 1 || slot > 19) return 0;
    return gh->getEquipSlotGuid(slot - 1);
}

// GetContainerItemPurchaseInfo(bag, slot, isEquipped) →
//   money, honorPoints, arenaPoints, itemCount, refundSec
//
// What an item could be handed back for, and how long is left to do it.
static int lua_GetContainerItemPurchaseInfo(lua_State* L) {
    // money, honorPoints, arenaPoints, itemCount, refundSeconds.
    //
    // The item's refund record (item +0x3d4) as SMSG_ITEM_REFUND_INFO_RESPONSE
    // left it; 0x005d8d80 asks nothing itself (T561: it sent
    // CMSG_ITEM_REFUND_INFO for every item clicked at a merchant). The record
    // is asked for as a refundable item's object is made (0x0070aa40 ->
    // 0x007089e0).
    //
    // containerframe.lua treats a nil fifth return as "not refundable" and
    // stops. The reference (0x005d8d80)
    // answers *no values at all* for every refusal it makes - no local player,
    // no item at the place named, no record on it, window run down - and the
    // branches below follow it. Unpacked into containerframe.lua:632's five
    // locals, no values and five nils both leave refundSec nil, so what the
    // change buys is the argument the refusal was made of.
    auto* gh = getGameHandler(L);
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
        return luaL_error(L, "Usage: GetContainerItemPurchaseInfo(index, slot[, isEquipped])");
    if (!gh) return 0;
    const uint64_t guid = refundItemGuid(gh,
                                         static_cast<int>(lua_tonumber(L, 1)),
                                         static_cast<int>(lua_tonumber(L, 2)),
                                         lua_toboolean(L, 3) != 0);
    if (guid == 0) return 0;

    const auto* info = gh->getItemRefundInfo(guid);
    if (!info) {
        return 0;
    }

    // Two hours of played time, which is what the server counts down. Past it
    // there is no window left, and the answer is nothing.
    const uint32_t left = gh->itemRefundLeft(guid);
    if (left == 0) return 0;

    // Not a sum of the quantities. The client walks the five cost slots at
    // record+0x20 and counts the ones holding anything - `0 < piVar1[8]`
    // through `piVar1[0xc]` - because what the count feeds is a loop over
    // entries: containerframe.lua:658 runs `for i=1, itemCount` and asks the
    // getter for entry i each time. Summing the units instead counted the
    // badges, not the entries: a purchase whose third cost was three of one
    // badge reported three entries and the loop went asking two that name
    // nothing.
    uint32_t itemCount = 0;
    for (const auto& cost : info->items) if (cost.second > 0) ++itemCount;

    lua_pushnumber(L, info->money);
    lua_pushnumber(L, info->honor);
    lua_pushnumber(L, info->arena);
    lua_pushnumber(L, itemCount);
    lua_pushnumber(L, left);
    return 5;
}

// GetContainerItemPurchaseItem(bag, slot, index, isEquipped) →
//   texture, quantity, link
//
// The items that would come back with a refund - a badge or a mark, whatever
// the vendor charged besides money. Reached only once the call above reports a
// live window, which it does now.
//
// Three values and not the four this pushed: 0x005d8f70 answers an icon path
// (nil when it cannot name one), the quantity that entry carries, and a link
// built from the entry's item id - the link alone is nil when the record
// lookup fails, after the question has been asked. containerframe.lua:659
// unpacks exactly those three; the fourth here was a name the link already
// holds.
//
// The index counts entries rather than naming a slot. The client walks the
// five ids at record+0xc, steps over the ones that name no item, and stops
// when its running count reaches `index - 1` - so index 2 is the second entry
// with something in it, which is the same item slot 2 only while the record
// arrives packed.
static int lua_GetContainerItemPurchaseItem(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2) || !lua_isnumber(L, 3))
        return luaL_error(L, "Usage: ContainerItemPurchaseItem(bag, slot, itemIndex[, isEquipped])");
    if (!gh) return 0;
    const uint64_t guid = refundItemGuid(gh,
                                         static_cast<int>(lua_tonumber(L, 1)),
                                         static_cast<int>(lua_tonumber(L, 2)),
                                         lua_toboolean(L, 4) != 0);
    const auto* info = guid ? gh->getItemRefundInfo(guid) : nullptr;
    if (!info) return 0;
    // The same window test as the call above, and the same answer once it has
    // run out: nothing at all.
    if (gh->itemRefundLeft(guid) == 0) return 0;
    const int wanted = static_cast<int>(lua_tonumber(L, 3)) - 1;
    for (size_t entry = 0, seen = 0; entry < info->items.size(); ++entry) {
        if (info->items[entry].first == 0) continue;
        if (static_cast<int>(seen++) != wanted) continue;
        const uint32_t itemId = info->items[entry].first;
        const auto* item = gh->getItemInfo(itemId);
        if (!item || !item->valid) {
            gh->ensureItemInfo(itemId);
            lua_pushnil(L);
            lua_pushnumber(L, info->items[entry].second);
            lua_pushnil(L);
            return 3;
        }
        lua_pushstring(L, gh->getItemIconPath(item->displayInfoId).c_str());
        lua_pushnumber(L, info->items[entry].second);
        lua_pushstring(L, game::buildItemLink(itemId, item->quality, item->name, gh->getPlayerLevel()).c_str());
        return 3;
    }
    return 0;   // the walk found no entry with that ordinal
}

// ---- Currency tab (Blizzard_TokenUI) ----
//
// In 3.3.5a a currency is a CurrencyTypes.dbc row pointing at an item, and the
// amount held is that item counted among what the character carries - which is how
// the client works it out too, apart from the two it stops and takes from the
// player object instead (see kArenaPointsItem below, for what 0x005b0680 and
// 0x005b0a90 compare before they count anything). There is no separate store of
// amounts to read, which is why this is assembled here rather than tracked in the
// handler.
//
// The interface also asks which of those currencies the character chose to watch,
// and takes back a name, an amount, an extra type, an icon and an item id for each
// one it can place beside the bags. Both halves of that are here: the choice is
// stored as the pair of masks the client stores it as, and read back in the order
// the client walks the DBC in.
//
// What the realm sends is which currencies the character has met, as a pair
// of bitmasks in PLAYER_FIELD_KNOWN_CURRENCIES, and that is what decides which
// rows the tab draws: a currency once earned keeps its row at a count of zero
// after it has been spent down, and one never earned has no row even if its item
// happens to be sitting in the bags. A layout or a realm that has never named
// that pair leaves the held currencies as the only answer that can be given, and
// that fallback is what the tab had before - it beat an empty tab, not the pair.
//
// The rows are not a flat list: they are filed under categories (CurrencyCategory
// .dbc), and the client's list is a walk of those categories in its store's own
// order - a header for each one some known currency reaches, then that category's
// rows sorted by name, with the last category reserved for the currencies marked
// unused. The order and the two membership rules are in currency_categories.hpp;
// what is kept here is the state that walk reads - which categories are collapsed,
// and which currencies are marked unused - neither of which the client keeps any
// more persistently than its own store does.
namespace {
/// The guild bank item sitting in a tab and slot, or nullptr for an empty one.
///
/// Two bindings ask this, for the icon and for the hyperlink, and both had
/// their own copy of the tab rule: the tab currently open is the one the
/// server keeps up to date, and any other answers from whatever the last full
/// update left behind. Tabs and slots are 1-based from Lua and 0-based here.
const game::GuildBankItemSlot* guildBankItemAt(game::GameHandler* gh, int tab, int slot) {
    if (!gh) return nullptr;
    const auto& data = gh->getGuildBankData();

    const std::vector<game::GuildBankItemSlot>* items = nullptr;
    if (tab - 1 == data.tabId) {
        items = &data.tabItems;
    } else if (tab >= 1 && tab <= static_cast<int>(data.tabs.size())) {
        items = &data.tabs[tab - 1].items;
    }
    if (!items) return nullptr;

    for (const auto& entry : *items) {
        if (entry.slotId + 1 == slot) return &entry;
    }
    return nullptr;
}


struct CurrencyRow {
    std::string name;
    uint32_t    itemId = 0;
    uint32_t    currencyId = 0;
    // A header row - the category's own name, no item behind it, and the only row
    // whose expanded flag means anything: 0x005b0030 writes the store's flag into
    // the header it emits and leaves every row's at zero, which is why
    // GetCurrencyListInfo answers false for isExpanded below the headers and
    // ExpandCurrencyList (0x005afcb0) refuses to touch a row that is not one.
    bool        isHeader = false;
    bool        expanded = false;
    // A header's own category, which is what the collapsed set is keyed by. A row
    // carries the category its record names, and nothing asks: the header above it
    // is what the interface knows the group by.
    uint32_t    categoryId = 0;
    uint32_t    count = 0;
    // 0 for an ordinary currency, 1 for arena points, 2 for honor points - the
    // third of what GetBackpackCurrencyInfo returns and the seventh of what
    // GetCurrencyListInfo returns, and the reason TokenFrame draws those two rows
    // with the PvP art instead of the item's (blizzard_tokenui.lua:183-195).
    uint32_t    extraType = 0;
    std::string icon;
    // Whether there is an item entry behind the row at all. The client's row
    // comparator (0x005aff10) resolves both rows' names out of their items first
    // and sends a row it cannot resolve last, rather than sorting it by a name it
    // would have to invent.
    bool        unresolved = false;
};

/// The two currencies this client does not count out of the bags.
///
/// Both bindings stop and ask the player object for these two item ids before they
/// count anything: 43307 is answered from PLAYER_FIELD_ARENA_CURRENCY and marked
/// 1, and 43308 from PLAYER_FIELD_HONOR_CURRENCY and marked 2 (0x005b0680 and
/// 0x005b0a90 each compare the row's item against those two entries, and each
/// reads the field at blob +0x11a8 / +0x11a4 - the pair the currency watchers were
/// built on). Everything else is counted.
constexpr uint32_t kArenaPointsItem = 43307;   // 0xa92b
constexpr uint32_t kHonorPointsItem = 43308;   // 0xa92c
static_assert(kArenaPointsItem == 0xa92b && kHonorPointsItem == 0xa92c, "the items 0x005b0680 compares against");

uint32_t countItemInBags(game::GameHandler* gh, uint32_t itemId) {
    return gh->getInventory().countItem(itemId);
}

/// A currency item's amount: the first of the player's currency-token slots
/// holding it (0x005b0680 / 0x005b0a90 walk slots 0x76..0x95 and read that
/// item's stack), which is where the realms keep them. Bags and backpack only
/// where no token slot holds it - a layout before WotLK has none.
uint32_t currencyItemCount(game::GameHandler* gh, uint32_t itemId) {
    if (const uint32_t inSlots = gh->currencyTokenCount(itemId); inSlots != 0) return inSlots;
    return countItemInBags(gh, itemId);
}

/// A row's amount and its extra currency type. A layout that names no PvP
/// counter falls back to the item, which is the only figure left.
std::pair<uint32_t, uint32_t> currencyAmount(game::GameHandler* gh, uint32_t itemId) {
    const auto player = gh->getEntityManager().getEntity(gh->getPlayerGuid());
    if (itemId == kArenaPointsItem) {
        const uint16_t idx = fieldIndex(game::UF::PLAYER_FIELD_ARENA_CURRENCY);
        return {(player && idx != 0xFFFF) ? player->getField(idx)
                                          : currencyItemCount(gh, itemId), 1};
    }
    if (itemId == kHonorPointsItem) {
        const uint16_t idx = fieldIndex(game::UF::PLAYER_FIELD_HONOR_CURRENCY);
        return {(player && idx != 0xFFFF) ? player->getField(idx)
                                          : currencyItemCount(gh, itemId), 2};
    }
    return {currencyItemCount(gh, itemId), 0};
}

/// The realm's known-currency pair, when it has named one.
///
/// False means there is no mask to trust - either the layout names no such field
/// or the player's block has never carried it - which is what keeps the currencies
/// held as the answer instead of an empty tab.
bool knownCurrencyPair(game::GameHandler* gh, uint32_t& low, uint32_t& high) {
    low = high = 0;
    const uint16_t idx = fieldIndex(game::UF::PLAYER_FIELD_KNOWN_CURRENCIES);
    if (idx == 0xFFFF) return false;
    const auto player = gh->getEntityManager().getEntity(gh->getPlayerGuid());
    if (!player || !player->hasField(idx)) return false;
    low  = player->getField(idx);
    // The pair's other half is the next dword, which is how the client reads it
    // as well (blob +0x790 then +0x794).
    high = player->getField(static_cast<uint16_t>(idx + 1));
    return true;
}

/// The three per-character choices of the token frame - which currencies sit
/// beside the bags, which are marked unused, which categories are collapsed -
/// for the character they were loaded for.
///
/// The client keeps the first two as pairs of masks it writes through its
/// settings store under currencyTokensBackpack1/2 and currencyTokensUnused1/2,
/// CVars registered stored-with-character (flag 0x20): another character has
/// its own. This client's CVar store is one per install, so each character's
/// pair is kept under the CVar's name and the character's guid, read when the
/// character comes in and written as it changes. The collapsed categories are
/// the store loader's (0x005afd90), which starts every category expanded at
/// each login - so a new character starts with none collapsed.
struct CurrencyChoices {
    uint64_t character = 0;
    game::CurrencyWatch watched;
    game::CurrencyWatch unused;
    std::set<uint32_t> collapsed;
};

std::string currencyChoiceKey(const char* cvar, uint64_t character) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), ".%016llx", static_cast<unsigned long long>(character));
    return std::string(cvar) + buf;
}

uint32_t storedMaskHalf(const char* cvar, uint64_t character) {
    return static_cast<uint32_t>(
        std::strtoul(storedCVarValue(currencyChoiceKey(cvar, character), "0").c_str(), nullptr, 10));
}

CurrencyChoices& currencyChoices() {
    static CurrencyChoices choices;
    auto* gh = core::Application::getInstance().getGameHandler();
    const uint64_t character = gh ? gh->getPlayerGuid() : 0;
    if (character != choices.character) {
        choices = CurrencyChoices{};
        choices.character = character;
        if (character != 0) {
            choices.watched.low = storedMaskHalf("currencyTokensBackpack1", character);
            choices.watched.high = storedMaskHalf("currencyTokensBackpack2", character);
            choices.unused.low = storedMaskHalf("currencyTokensUnused1", character);
            choices.unused.high = storedMaskHalf("currencyTokensUnused2", character);
        }
    }
    return choices;
}

/// The currencies the character has asked to see beside its bags (0x005b0590
/// sets and clears one bit). The interface counts these itself -
/// GetNumWatchedTokens counts what GetBackpackCurrencyInfo answers, and
/// MAX_WATCHED_TOKENS is its cap - so nothing here enforces a limit.
game::CurrencyWatch& currencyWatched() { return currencyChoices().watched; }

/// The currencies the character has marked as not wanting to see (0x005b0440,
/// DAT_00bd09f4/0x00bd09f8). Marking one moves its row out of its category and
/// into the last one (currency_categories.hpp), and GetCurrencyListInfo reads
/// the bit back as its fourth answer.
game::CurrencyWatch& currencyUnusedSet() { return currencyChoices().unused; }

/// Written through as it changes, as the client writes its settings store.
void saveCurrencyChoices() {
    const CurrencyChoices& c = currencyChoices();
    if (c.character == 0) return;
    setStoredCVar(currencyChoiceKey("currencyTokensBackpack1", c.character), std::to_string(c.watched.low));
    setStoredCVar(currencyChoiceKey("currencyTokensBackpack2", c.character), std::to_string(c.watched.high));
    setStoredCVar(currencyChoiceKey("currencyTokensUnused1", c.character), std::to_string(c.unused.low));
    setStoredCVar(currencyChoiceKey("currencyTokensUnused2", c.character), std::to_string(c.unused.high));
}

/// Which categories the character has collapsed this session (0x005afcb0).
std::set<uint32_t>& currencyCollapsed() { return currencyChoices().collapsed; }

// Rebuilt per call rather than cached: the tab is opened rarely and the counts
// change with every loot, so a cache here would be one more thing to
// invalidate. The client works the same way - 0x005b0030 fills its row store from
// scratch on every change that could move a row, which is what the raises added at
// those change sites announce.
std::vector<CurrencyRow> buildCurrencyList(lua_State* L) {
    std::vector<CurrencyRow> rows;
    auto* gh = getGameHandler(L);
    if (!gh) return rows;

    uint32_t knownLow = 0, knownHigh = 0;
    const bool named = knownCurrencyPair(gh, knownLow, knownHigh);
    const game::CurrencyWatch& unused = currencyUnusedSet();
    const auto& currencies = gh->getCurrencyTypes();
    const auto& categories = gh->getCurrencyCategories();

    // Whether the realm counts this currency as one the character has met. Where no
    // pair is named at all, the item being carried is the only answer left to give.
    auto knownHere = [&](const game::GameHandler::CurrencyType& c) {
        return named ? game::currencyIsKnown(knownLow, knownHigh, c.id)
                     : currencyAmount(gh, c.itemId).first != 0;
    };

    // Category by category, in the store's order (0x005b0030). Two things the flat
    // list could not say: a currency whose category names no category is reached by
    // nothing, so it has no row at all; and a category no known currency reaches
    // gets no header, which is the same question 0x005afe30 asks before a header is
    // emitted.
    for (size_t ci = 0; ci < categories.size(); ++ci) {
        const auto& cat = categories[ci];
        const bool last = ci + 1 == categories.size();
        const bool expanded = currencyCollapsed().count(cat.id) == 0;

        bool drawn = false;
        for (const auto& c : currencies) {
            if (game::categoryIsDrawn(c.categoryId == cat.id, knownHere(c), last, unused.has(c.id))) {
                drawn = true;
                break;
            }
        }
        if (!drawn) continue;

        rows.push_back(CurrencyRow{.name = cat.name,
                                   .isHeader = true,
                                   .expanded = expanded,
                                   .categoryId = cat.id});
        // The header goes out either way; the rows under it only while the flag
        // says open. A collapsed category keeps its heading and shows nothing below.
        if (!expanded) continue;

        std::vector<CurrencyRow> group;
        for (const auto& c : currencies) {
            const auto [count, extraType] = currencyAmount(gh, c.itemId);
            const bool here = named ? game::currencyIsKnown(knownLow, knownHigh, c.id)
                                    : count != 0;
            if (!here) continue;
            if (!game::currencyBelongsHere(last, c.categoryId, cat.id, unused.has(c.id))) continue;

            CurrencyRow r;
            r.currencyId = c.id;
            r.itemId     = c.itemId;
            r.categoryId = c.categoryId;
            r.count      = count;
            r.extraType  = extraType;
            // The name is the item's own, with no stand-in behind it: the client's
            // builder stores the localized name pointer itself (0x004fd200 hands
            // back obj + 0x1f4 plus the locale index, falling back to the enUS
            // slot), so a row whose item is missing or nameless carries a null name
            // and GetCurrencyListInfo answers nil for it. Inventing "Item #12345"
            // kept such a row in the list where the client shows an empty one.
            if (const auto* info = gh->getItemInfo(c.itemId)) {
                r.name = info->name;
            } else {
                r.unresolved = true;
                // And asked for, as the client asks for it (0x0067ca30 with
                // 0x005b0660 as the callback): the answer raises
                // CURRENCY_DISPLAY_UPDATE, and the row is drawn named.
                gh->ensureItemInfo(c.itemId);
            }
            group.push_back(std::move(r));
        }
        std::sort(group.begin(), group.end(), [](const CurrencyRow& a, const CurrencyRow& b) {
            // 0x005aff10 resolves the name of each row out of the item behind it
            // and sends a row it cannot - no entry at all, or an entry whose name
            // slot is empty - to the end. The comparison it then makes is the
            // client's locale collation (0x0076ec80), and a byte compare here gives
            // the same order for names that differ in their first letters. Sorting
            // happens inside the category, after the header, which is what the
            // client's qsort does too.
            const bool aLast = a.unresolved || a.name.empty();
            const bool bLast = b.unresolved || b.name.empty();
            if (aLast != bLast) return !aLast;
            return a.name < b.name;
        });
        rows.insert(rows.end(),
                    std::make_move_iterator(group.begin()),
                    std::make_move_iterator(group.end()));
    }
    return rows;
}

}  // namespace

namespace {

/// FrameXML's name for a bank log line, which is what its own branches compare
/// against. AzerothCore's GuildBankEventLogTypes on one side, and the four
/// strings blizzard_guildbankui.lua tests for on the other.
/// An item tab's log line type (0x005a6dc0).
const char* bankLogTypeName(uint8_t type) {
    switch (type) {
        case 1:         return "deposit";
        case 2:         return "withdraw";
        case 3: case 7: return "move";
        default:        return "unknown";
    }
}

/// A name from the cache, or nil for a player not known (0x0067d770).
void pushNameOrNil(lua_State* L, const std::string& name) {
    if (name.empty()) lua_pushnil(L);
    else lua_pushstring(L, name.c_str());
}

/// A money log line's type (0x005a4e50).
const char* bankMoneyLogTypeName(uint8_t type) {
    switch (type) {
        case 4:  return "deposit";
        case 5:  return "withdraw";
        case 8:  return "withdrawForTab";
        case 9:  return "buyTab";
        default: return "repair";
    }
}

/// The log line's item link, "" for an item not yet known (0x0061e360).
void pushItemLinkOrEmpty(lua_State* L, game::GameHandler* gh, uint32_t itemId) {
    const auto* info = itemId ? gh->getItemInfo(itemId) : nullptr;
    if (!info || info->name.empty()) { lua_pushstring(L, ""); return; }
    const uint32_t quality = info->quality < 8 ? info->quality : 1u;
    const std::string link = game::itemChatLink(itemId, quality, info->name, {}, gh->getPlayerLevel());
    lua_pushstring(L, link.c_str());
}

/// years, months, days, hours - each counted *ago*, which is how
/// RecentTimeDate reads them: it takes the largest that is not zero and says
/// "N days ago". The server sends one number of seconds, so they are derived
/// from it rather than from a calendar.
/// A guild bank log line's age now (0x005a4e50: time() less its stamp).
uint32_t bankLogAgeNow(const game::GuildBankLogEntry& e) {
    if (e.receivedAt == 0) return e.secondsAgo;
    const int64_t since = static_cast<int64_t>(std::time(nullptr)) - e.receivedAt;
    return e.secondsAgo + static_cast<uint32_t>(since > 0 ? since : 0);
}

void pushTimeAgo(lua_State* L, uint32_t secondsAgo) {
    constexpr uint32_t kHour = 3600, kDay = 24 * kHour;
    constexpr uint32_t kMonth = 30 * kDay, kYear = 365 * kDay;
    lua_pushnumber(L, secondsAgo / kYear);
    lua_pushnumber(L, (secondsAgo % kYear) / kMonth);
    lua_pushnumber(L, (secondsAgo % kMonth) / kDay);
    lua_pushnumber(L, (secondsAgo % kDay) / kHour);
}

/// Where the money log lives, matching SocialHandler's own numbering.
constexpr uint8_t kGuildBankMoneyTab = 6;

}  // namespace

uint32_t currencyListItemId(lua_State* L, int index) {
    const auto rows = buildCurrencyList(L);
    if (index < 1 || index > static_cast<int>(rows.size())) return 0;
    return rows[static_cast<size_t>(index) - 1].itemId;
}

uint32_t backpackCurrencyItemId(lua_State* L, int index) {
    auto* gh = getGameHandler(L);
    if (!gh || index < 1) return 0;
    uint32_t knownLow = 0, knownHigh = 0;
    const bool named = knownCurrencyPair(gh, knownLow, knownHigh);
    const game::CurrencyWatch& watch = currencyWatched();
    for (int seen = 0; const auto& c : gh->getCurrencyTypes()) {
        if (named && !game::currencyIsKnown(knownLow, knownHigh, c.id)) continue;
        if (!watch.has(c.id)) continue;
        if (++seen == index) return c.itemId;
    }
    return 0;
}

// GetItemCount(item[, includeBank[, includeCharges]]) (0x0051c2e0): the item
// by id, link or name, counted where the client's searches look - worn,
// carried, the worn bags and the keyring - and the bank when asked, a broken
// item left out unless the charges are asked for too (0x00754d00).
static int lua_GetItemCount(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnZero(L); }
    const uint32_t itemId = itemIdFromArg(L, 1);
    const bool bank = luaClientSwitchArg(L, 2, false);
    const bool withCharges = luaClientSwitchArg(L, 3, false);
    const auto& inv = gh->getInventory();
    // 0x00754d00 with 8 for the bank and 0x80, the charges switch, for a
    // broken item too.
    const auto countOf = [&](uint32_t id, bool withBank, bool withBroken) {
        uint32_t n = 0;
        const auto add = [&](const game::ItemDef& d) {
            if (d.itemId != id) return;
            if (!withBroken && d.maxDurability != 0 && d.curDurability == 0) return;
            n += d.stackCount > 0 ? d.stackCount : 1;
        };
        inv.forEachCarried(add);
        if (withBank) inv.forEachBanked(add);
        // The mask is never short of 0x247 (0x007546f0), whose 0x200 takes
        // the currency-token slots 0x76..0x95 (0x00753a50) - emblems,
        // marks, badges held there count too.
        return n + gh->currencyTokenCount(id);
    };
    uint32_t count = countOf(itemId, bank, withCharges);
    // With the charges asked for, an item that does not stack (template +0x5c,
    // the stack size, under 2) whose use spell spends charges counts them: the
    // charges left on every one held (0x00754d50 over 0x00753f60) where its
    // template's are below nought, and the casts its reagents allow
    // (0x00801770 -> 0x007ffa30: the least of held / needed) where it has any.
    // An item whose template has no use spell takes the one an on-use
    // enchantment on a held one gives, with that row's charges (0x005a86b0 ->
    // 0x00706f40 / 0x00707c60).
    const auto* info = count != 0 && withCharges ? gh->getItemInfo(itemId) : nullptr;
    if (info && info->maxStack < 2) {
        const auto use = std::find_if(info->spells.begin(), info->spells.end(),
                                      [](const auto& s) { return s.spellId != 0 && s.spellTrigger == 0; });
        int32_t useCharges = 0;
        uint32_t useSpell = 0;
        if (use != info->spells.end()) {
            useCharges = use->charges;
            useSpell = use->spellId;
        } else if (const auto e = itemEnchantUse(gh, itemId); e.found) {
            useCharges = e.charges;
            useSpell = e.spellId;
        }
        if (useSpell != 0) {
            if (useCharges < 0) {
                uint32_t left = 0;
                inv.forEachCarried([&](const game::ItemDef& d) {
                    if (d.itemId != itemId || (d.maxDurability != 0 && d.curDurability == 0)) return;
                    // The use spell's own charges (0x00707dc0: +0x28 + its
                    // index * 4), not always the first spell's (T439).
                    const int32_t c = use != info->spells.end()
                                          ? gh->getItemSpellCharges(d.guid, static_cast<int>(use - info->spells.begin()))
                                          : 0;   // an enchantment's: its slot's charges, not tracked
                    left += static_cast<uint32_t>(c < 0 ? -c : c);
                });
                count = left;
            }
            gh->loadSpellNameCache();
            if (const auto se = gh->spellNameCacheRef().find(useSpell); se != gh->spellNameCacheRef().end()) {
                uint32_t casts = 0x7fffffffu;
                for (const auto& r : se->second.reagents) {
                    if (r.itemId == 0 || r.itemId == 0xfffffffeu || static_cast<int32_t>(r.count) <= 0) continue;
                    casts = std::min(casts, countOf(r.itemId, false, false) / r.count);
                }
                if (casts != 0x7fffffffu && casts != 0) count = casts;
            }
        }
    }
    lua_pushnumber(L, count);
    return 1;
}

// SplitContainerItem(bag, slot, count) - take part of a stack onto the cursor
//
// The interface counts containers from zero for the backpack and one to four
// for the bags, with slots starting at one. The wire counts neither way: the
// backpack is 0xFF with its slots offset past the equipment, and a bag is
// nineteen plus its index with slots from zero. The mapping is the one this
// client's own inventory uses, taken from there rather than restated.
static int lua_SplitContainerItem(lua_State* L) {
    // 0x005d84f0
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2) || !lua_isnumber(L, 3))
        return luaL_error(L, "Usage: SplitContainerItem(index, slot, amount)");
    auto* gh = getGameHandler(L);
    const int bag = static_cast<int>(luaL_checknumber(L, 1));
    const int slot = static_cast<int>(luaL_checknumber(L, 2));
    const int count = static_cast<int>(luaL_optnumber(L, 3, 1));
    if (!gh || slot < 1 || count < 1) return 0;
    // The player, in control or on a taxi (0x005d84f0: 0x00bcfb8c or
    // UNIT_FIELD_FLAGS 0x100000), or nothing is split.
    if (!gh->playerHandsFree()) {
        LOG_WARNING("SplitContainerItem: the player has no control of itself - nothing done (0x005d84f0)");
        return 0;
    }

    // Every container the interface can name, through the one mapping.
    // bankframe splits from BANK_CONTAINER, which this could not name before.
    const auto* from = containerItemSlot(gh->getInventory(), bag, slot);
    if (!from || itemLocked(gh, from->item.guid)) return 0;

    // WoW's SplitContainerItem picks the split portion up rather than moving
    // it: the stack-split dialog calls this, and the player then drops what
    // they are carrying wherever they meant it to go. This sent the split to
    // the first free bag slot instead, so a stack could only ever be broken in
    // half where it already was - the drop had nothing to carry and moving part
    // of a stack anywhere else was impossible through the interface.
    //
    // The guild bank already worked this way: the amount rides on the cursor
    // and the drop names the destination.
    //
    // 0x005d84f0: only an amount from one to the whole stack; the hand is
    // emptied first, and the whole stack is taken as a plain pickup.
    const int stack = static_cast<int>(from->item.stackCount ? from->item.stackCount : 1);
    if (count > stack) return 0;
    clearCursor(L);
    pickupSplitFromContainer(L, gh, bag, slot, count == stack ? 0 : count);
    return 0;
}

// BankButtonIDToInvSlotID(buttonID, isBag) → the equipment slot a bank button
// stands for
//
// Arithmetic, not state: the twenty-eight general bank slots follow the
// equipment at forty, and the seven bank bag slots at sixty-eight.
static int lua_BankButtonIDToInvSlotID(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: BankButtonIDToInvSlotID(buttonID)");   // 0x0057b940
    // Both from the interface's own constants: the general slots start one past
    // the offset, and the bank bags start one past the last of them. Written as
    // the sum rather than as sixty-seven so the arithmetic is visible.
    const int buttonId = static_cast<int>(luaL_checknumber(L, 1));
    const bool isBag = lua_toboolean(L, 2) != 0;
    // The general buttons count from one, so the nth is the (n-1)th wire slot.
    //
    // A bag button does not. Its id is the container number the interface gives
    // that bank bag - five through eleven, following the four worn bags - and
    // bankframe.lua says so itself: it greys out an unbought slot by testing
    // (button:GetID() - 4) > GetNumBankSlots(). Counting it from one put the
    // whole bag row four slots along, so the first four buttons addressed the
    // last three bank bags and then ran off the end: a bag sitting in the first
    // slot had no button showing its icon, and dropping one on a button aimed
    // at a slot that was not the one under the cursor.
    const int wire = isBag
        ? game::slots::bankBagWireSlot(buttonId - (game::slots::kWornBagCount + 1))
        : game::slots::bankGeneralWireSlot(buttonId - 1);
    lua_pushnumber(L, game::slots::toInventorySlot(wire));
    return 1;
}



// --- The mailbox ---
//
// The client had every piece of this and no way in: the inbox, each mail's
// attachments, and the requests to take money, take an item, delete and send.
// Indices are the interface's, counting from one.
namespace {

const game::MailMessage* mailAt(game::GameHandler* gh, int index) {
    if (!gh || index < 1) return nullptr;
    const auto& inbox = gh->getMailInbox();
    if (index > static_cast<int>(inbox.size())) return nullptr;
    return &inbox[index - 1];
}

/// The attachment at stack position `arg`, counted from one - the first there
/// is when it is no number (0x0056d420).
const game::MailAttachment* attachmentArg(lua_State* L, const game::MailMessage* mail, int arg) {
    if (!mail) return nullptr;
    return game::mail_text::attachment(
        *mail, lua_isnumber(L, arg) ? std::optional<int>(luaToClientInt(L, arg)) : std::nullopt);
}

/// The invoice a letter is (0x0056f520), its item known.
bool mailIsInvoice(game::GameHandler* gh, const game::MailMessage& mail) {
    game::AuctionMailSubject auction;
    const bool known = mail.messageType == game::mail_text::kAuction &&
                       game::parseAuctionMailSubject(mail.subject, auction) &&
                       gh->getItemInfo(auction.itemEntry) != nullptr;
    return game::mail_text::isInvoice(mail, known);
}

}  // namespace

// GetInboxItem(index [, slot]) (0x00570f10) → name, texture, count, quality,
// canUse; nil, nil, 0, 0, nil where there is none, UNKNOWNOBJECT and the
// question mark with the rest of those for an item not known yet.
static int lua_GetInboxItem(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetInboxItem(messageIndex, attachIndex)");
    auto* gh = getGameHandler(L);
    const auto* att = attachmentArg(L, mailAt(gh, luaToClientInt(L, 1)), 2);
    const auto* info = att ? gh->getItemInfo(att->itemId) : nullptr;
    if (!info) {
        if (att) {
            gh->ensureItemInfo(att->itemId);
            lua_pushstring(L, game::interfaceString("UNKNOWNOBJECT", "Unknown").c_str());
            lua_pushstring(L, "Interface\\Icons\\INV_Misc_QuestionMark");
        } else {
            lua_pushnil(L);
            lua_pushnil(L);
        }
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 0);
        lua_pushnil(L);
        return 5;
    }
    lua_pushstring(L, gh->itemNameWithProperty(info->name, static_cast<int32_t>(att->randomPropertyId)).c_str());
    lua_pushstring(L, gh->getItemIconPath(info->displayInfoId).c_str());
    lua_pushnumber(L, att->stackCount);
    // 0x00570f10: -1 for an item that is no equipment (cache +0x28, InventoryType 0).
    lua_pushnumber(L, info->inventoryType == 0 ? -1.0 : static_cast<double>(info->quality));
    luaPushOneOrNil(L, gh->judgeItemRequirements(*info).usable() ? 1 : 0);   // 0x006dc3f0
    return 5;
}

// GetInboxItemLink(index [, slot]) (0x0056eca0) → the attachment's link, or
// no value at all.
static int lua_GetInboxItemLink(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetInboxItemLink(messageIndex, attachIndex)");
    auto* gh = getGameHandler(L);
    const auto* att = attachmentArg(L, mailAt(gh, luaToClientInt(L, 1)), 2);
    const auto* info = att ? gh->getItemInfo(att->itemId) : nullptr;
    if (!info || info->name.empty()) {
        if (att) gh->ensureItemInfo(att->itemId);
        return 0;
    }
    game::ItemLinkInstance inst;
    inst.enchantId = att->enchantId;
    inst.gems = att->gems;
    inst.randomPropertyId = static_cast<int32_t>(att->randomPropertyId);
    inst.seed = att->randomSuffix;
    const std::string link = game::itemChatLink(att->itemId, static_cast<uint32_t>(info->quality),
                                                gh->itemNameWithProperty(info->name, inst.randomPropertyId), inst,
                                                gh->getPlayerLevel());
    lua_pushstring(L, link.c_str());
    return 1;
}

// TakeInboxItem(index [, slot]) (0x005711c0) - an attachment is asked for by
// its own id, not by where it sits in the list; with less money than the
// letter's COD, ERR_NOT_ENOUGH_MONEY.
static int lua_TakeInboxItem(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: TakeInboxItem(messageIndex, attachIndex)");
    auto* gh = getGameHandler(L);
    const auto* mail = mailAt(gh, luaToClientInt(L, 1));
    const auto* att = attachmentArg(L, mail, 2);
    if (!att) {
        LOG_WARNING("TakeInboxItem: there is no letter ", lua_tostring(L, 1), " with an attachment at that place");
        return 0;
    }
    // Nothing while a mail request is unanswered (0x005711c0: DAT_00beb1e4).
    if (auto* inv = gh->getInventoryHandler(); inv && inv->mailBusy()) return 0;
    if (gh->getMoneyCopper() < mail->cod) {
        gh->addUIError(game::interfaceString("ERR_NOT_ENOUGH_MONEY", "You don't have enough money."));
        gh->playGameErrorSound("ERR_NOT_ENOUGH_MONEY");
        return 0;
    }
    gh->mailTakeItem(mail->messageId, att->itemGuidLow);
    return 0;
}

static int lua_TakeInboxMoney(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: TakeInboxMoney(index)");   // 0x0056edf0
    auto* gh = getGameHandler(L);
    const auto* mail = mailAt(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
    // 0x0056edf0: only a letter with money, and not while a request is out.
    auto* inv = gh ? gh->getInventoryHandler() : nullptr;
    if (gh && mail && mail->money != 0 && inv && !inv->mailBusy()) gh->mailTakeMoney(mail->messageId);
    return 0;
}

static int lua_DeleteInboxItem(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: DeleteInboxItem(index)");   // 0x0056f140
    auto* gh = getGameHandler(L);
    const auto* mail = mailAt(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
    if (gh && mail) gh->mailDelete(mail->messageId);
    return 0;
}

// InboxItemCanDelete(index) (0x0056f280) - 1, or nil when the letter is a
// player's (message type 0), was not sent back (flags 0x2, 0x200) nor carries
// the 0x8 flag, and still holds money or an attachment: the inbox offers
// Return rather than Delete for those. Nil for an index past the inbox too.
static int lua_InboxItemCanDelete(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: InboxItemCanDelete(index)");   // 0x0056f280
    const auto* mail = mailAt(getGameHandler(L), static_cast<int>(std::lround(lua_tonumber(L, 1))));
    if (!mail) { lua_pushnil(L); return 1; }
    const bool keep = (mail->flags & 0x20au) == 0 && mail->messageType == 0 &&
                      (!mail->attachments.empty() || mail->money != 0);
    luaPushOneOrNil(L, keep ? 0 : 1);
    return 1;
}

// AutoLootMailItem(index) - the coin first, then every attachment
static int lua_AutoLootMailItem(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: AutoLootMailItem(index)");   // 0x00571450
    auto* gh = getGameHandler(L);
    const auto* mail = mailAt(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
    if (!gh || !mail) return 0;
    // The money, then the attachments one at a time as each is answered,
    // and none while the player cannot pay the COD (0x00570410, 0x00570270).
    gh->autoLootMail(mail->messageId);
    return 0;
}

// GetSendMailItem(slot) → name, texture, stackCount, quality
//
// What is attached to the letter being written, and an empty slot is most of
// them: the compose frame walks all twelve every time it updates.
//
// An empty one answers nil, nil, 0, nil - a count of zero rather than no
// count. SendMailFrame_Update writes `if ( stackCount <= 1 )` with nothing in
// front of it, so a nil there is not an empty slot but a comparison against
// nothing, which raises on the first slot and takes the rest of the frame with
// it. Opening the Send Mail tab did exactly that, so the compose frame could
// never be built.
//
// The other three stay nil, which is what the frame wants: the name is tested
// before use, and a nil texture is how a region is told it has nothing to
// draw.
static int lua_GetSendMailItem(lua_State* L) {
    auto* gh = getGameHandler(L);
    // Every early exit answers the empty slot rather than answering nothing,
    // for the reason above. Only the shape of the answer is different from a
    // filled slot, never the number of values.
    auto emptySlot = [](lua_State* s) {
        lua_pushnil(s);            // name
        lua_pushnil(s);            // texture
        lua_pushnumber(s, 0);      // stackCount, and it is compared unguarded
        lua_pushnumber(s, 0);      // quality: 0 (0x00570750's empty answer)
        return 4;
    };
    // No argument reads the first row (0x00570750: uVar5 = 0).
    const int slot = lua_isnumber(L, 1) ? static_cast<int>(std::llround(lua_tonumber(L, 1))) : 1;
    if (!gh || slot < 1) { return emptySlot(L); }
    const auto& attachments = gh->getMailAttachments();
    if (slot > static_cast<int>(attachments.size())) { return emptySlot(L); }
    const auto& att = attachments[slot - 1];
    if (!att.occupied()) { return emptySlot(L); }

    const auto* info = gh->getItemInfo(att.item.itemId);
    // An item the cache does not hold is asked for, and its answer raises
    // MAIL_SEND_INFO_UPDATE (0x0056d490); until then the empty answer.
    if (!info || !info->valid) {
        askItemForEvent(gh, att.item.itemId, "MAIL_SEND_INFO_UPDATE");
        return emptySlot(L);
    }
    lua_pushstring(L, info->name.c_str());
    lua_pushstring(L, gh->getItemIconPath(
        info->displayInfoId ? info->displayInfoId : att.item.displayInfoId).c_str());
    lua_pushnumber(L, att.item.stackCount);
    // -1 for an item that is no equipment (cache +0x28, InventoryType 0).
    lua_pushnumber(L, info->inventoryType == 0 ? -1.0 : static_cast<double>(info->quality));
    return 4;
}

// GetSendMailItemLink([slot]) (0x0056e3a0): the link of what is attached in
// that slot of the letter being written, the first when none is named; nothing
// at all for an empty slot or one past the sixteen the client has.
static int lua_GetSendMailItemLink(lua_State* L) {
    auto* gh = getGameHandler(L);
    const int64_t slot = lua_isnumber(L, 1) ? std::llround(lua_tonumber(L, 1)) : 1;
    if (!gh || slot < 1 || slot > 16) return 0;
    const auto& attachments = gh->getMailAttachments();
    if (slot > static_cast<int64_t>(attachments.size())) return 0;
    const auto& att = attachments[static_cast<size_t>(slot) - 1];
    if (!att.occupied()) return 0;
    const auto* info = gh->getItemInfo(att.item.itemId);
    std::string name = info ? info->name : ("Item #" + std::to_string(att.item.itemId));
    // The attachment is a real item object, so its link is the object builder's
    // answer and carries what the object says - enchant, gems, property, seed -
    // with the mail record's property as the fallback for an attachment whose
    // fields never arrived.  One property feeds the number and the words, the
    // way 0x0061e290 hands its position-seven value to 0x00706d70.
    game::ItemLinkInstance inst = gh->itemLinkInstance(att.itemGuid);
    const int32_t property = inst.randomPropertyId != 0 ? inst.randomPropertyId
                                                        : att.item.randomPropertyId;
    inst.randomPropertyId = property;
    name = gh->itemNameWithProperty(name, property);
    const std::string link = game::itemChatLink(att.item.itemId, info ? info->quality : 0, name,
                                                inst, gh->getPlayerLevel());
    lua_pushstring(L, link.c_str());
    return 1;
}

// ReturnInboxItem(index) - send a letter back where it came from, with
// whatever is still attached to it.
//
// The one inbox action that was missing: taking the money, taking an
// attachment and deleting were all here, and returning was not, so a letter
// that should have gone back could only be deleted - which destroys whatever
// came with it.
// GetCoinIcon(copper) → the coin to draw for an amount.
//
// The letter's money attachment is drawn with SetItemButtonTexture, and a nil
// texture reads as an empty slot to FrameXML - so a letter carrying gold showed
// nothing attached at all. Gold above a gold, silver above a silver, copper
// below: the three icon paths are the ones globalstrings names in
// GOLD_AMOUNT_TEXTURE and its pair, so this is the interface's own artwork
// rather than a path invented to fill the gap.
static int lua_GetCoinIcon(lua_State* L) {
    // 0x00510bd0 -> 0x007e7cc0: a pile of coins sized by the amount.
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetCoinIcon(amount)");
    const auto amount = static_cast<int32_t>(std::llround(lua_tonumber(L, 1)));
    lua_pushstring(L, coinIconPath(amount).c_str());
    return 1;
}

// GetCoinTextureString(amount [, fontHeight]) (0x00510d00 -> 0x007e7e10):
// gold, silver, copper, each that is not zero, through GOLD_AMOUNT_TEXTURE
// and its siblings with (count, height, height), joined by one space. Zero
// is COPPER_AMOUNT_TEXTURE with 0. The height is 14 unless given. The usage
// line is the client's, naming GetCoinText.
std::string coinTextureText(lua_State* L, int32_t amount, int height) {
    const auto piece = [L, height](const char* key, int32_t count) {
        lua_getglobal(L, "string");
        lua_getfield(L, -1, "format");
        lua_remove(L, -2);
        lua_getglobal(L, key);
        if (!lua_isstring(L, -1)) { lua_pop(L, 2); return std::string(); }
        lua_pushnumber(L, count);
        lua_pushnumber(L, height);
        lua_pushnumber(L, height);
        if (lua_pcall(L, 4, 1, 0) != 0) { lua_pop(L, 1); return std::string(); }
        std::string out = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
        lua_pop(L, 1);
        return out;
    };
    if (amount == 0) return piece("COPPER_AMOUNT_TEXTURE", 0);
    static constexpr std::pair<const char*, int32_t> kCoins[3] = {
        {"GOLD_AMOUNT_TEXTURE", 10000}, {"SILVER_AMOUNT_TEXTURE", 100}, {"COPPER_AMOUNT_TEXTURE", 1}};
    std::string out;
    for (const auto& [key, unit] : kCoins) {
        int32_t count = unit == 1 ? amount : 0;  // copper: what is left, negative too (0x007e7c70)
        if (unit != 1 && amount >= unit) { count = amount / unit; amount %= unit; }
        if (count == 0) continue;
        if (!out.empty()) out += ' ';
        out += piece(key, count);
    }
    return out;
}

static int lua_GetCoinTextureString(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetCoinText(amount, fontHeight)");
    const int height = lua_isnumber(L, 2) ? static_cast<int>(lua_tonumber(L, 2)) : 14;
    lua_pushstring(L, coinTextureText(L, static_cast<int32_t>(std::llround(lua_tonumber(L, 1))), height).c_str());
    return 1;
}

static int lua_ReturnInboxItem(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: ReturnInboxItem(index)");   // 0x0056f000
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
    if (!gh || index < 1) return 0;
    const auto& mail = gh->getMailInbox();
    if (index > static_cast<int>(mail.size())) return 0;
    gh->mailReturnToSender(mail[static_cast<size_t>(index - 1)].messageId);
    return 0;
}

static int lua_CheckInbox(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->checkInbox();
    return 0;
}

// --- Money attached to the letter being written ---
//
// SendMail carries an amount and a cash-on-delivery charge, and the compose
// frame sets them before it sends: it reads the copper out of its own money
// input, then calls SetSendMailMoney or SetSendMailCOD depending on which of
// the two buttons is checked. Neither of those existed, so the amount the
// player typed reached nothing and every letter was sent with SendMail's money
// and COD arguments hard-coded to zero.
//
// That failure is quiet in the worst way. Nothing raises and nothing is logged;
// the letter simply arrives empty, and the sender has no reason to think it did
// not work until whoever received it says so.
//
// The amount belongs here rather than on the game handler because it is not
// game state - the server is told it once, as an argument to the send. It is
// cleared after a send and when the mailbox closes so that a figure typed and
// then abandoned cannot attach itself to the next letter.
namespace {
/// The letter's money and COD, kept with the rest of the letter in the
/// inventory handler (0x00beb1bc, 0x00beb1c0): cleared only by a send the
/// realm took, ClearSendMail or the mailbox closing (0x0056d4d0).
uint32_t& sendMailMoney(lua_State* L) {
    static uint32_t none = 0;
    auto* gh = getGameHandler(L);
    auto* inv = gh ? gh->getInventoryHandler() : nullptr;
    if (!inv) { none = 0; return none; }
    return inv->sendMailMoneyRef();
}
uint32_t& sendMailCOD(lua_State* L) {
    static uint32_t none = 0;
    auto* gh = getGameHandler(L);
    auto* inv = gh ? gh->getInventoryHandler() : nullptr;
    if (!inv) { none = 0; return none; }
    return inv->sendMailCODRef();
}

/// Copper from Lua, refusing negatives rather than wrapping them into a huge
/// unsigned amount.
uint32_t copperArg(lua_State* L, int index) {
    const double v = luaL_optnumber(L, index, 0);
    if (!(v > 0)) return 0;  // also catches NaN
    return static_cast<uint32_t>(v);
}
} // namespace

// ClearSendMail() (0x0056d5c0 -> 0x0056d4d0): the letter being written
// emptied - its attachments let go, its money and charge cleared - and the
// compose frame told all three ways.
static int lua_ClearSendMail(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (auto* inv = gh ? gh->getInventoryHandler() : nullptr) inv->clearSendMail(true);
    return 0;
}

static int lua_CloseMail(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->closeMailbox();
    return 0;
}

/// SetSendMailMoney(copper) (0x005706c0 -> 0x0056fda0): taken, with
/// SEND_MAIL_MONEY_CHANGED, and 1 answered when the player has that much;
/// otherwise ERR_NOT_ENOUGH_MONEY and nil (staticpopup.lua's SEND_MONEY then
/// sends nothing).
static int lua_SetSendMailMoney(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetSendMailMoney(amount)");   // 0x005706c0
    auto* gh = getGameHandler(L);
    const uint32_t amount = static_cast<uint32_t>(static_cast<int64_t>(std::llround(lua_tonumber(L, 1))));
    if (gh && amount <= gh->getMoneyCopper()) {
        sendMailMoney(L) = amount;
        gh->fireAddonEvent("SEND_MAIL_MONEY_CHANGED", {});
        luaPushOneOrNil(L, 1);
        return 1;
    }
    if (gh) {
        gh->addUIError(game::interfaceString("ERR_NOT_ENOUGH_MONEY", "You don't have enough money."));
        gh->playGameErrorSound("ERR_NOT_ENOUGH_MONEY");
    }
    lua_pushnil(L);
    return 1;
}

/// SetSendMailCOD(copper) (0x0056d610): kept only while something is
/// attached (0x0056d3c0), then SEND_MAIL_COD_CHANGED.
static int lua_SetSendMailCOD(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetSendMailCOD(amount)");   // 0x0056d610
    auto* gh = getGameHandler(L);
    if (gh && gh->getMailAttachmentCount() > 0) {
        sendMailCOD(L) = static_cast<uint32_t>(static_cast<int64_t>(std::llround(lua_tonumber(L, 1))));
        gh->fireAddonEvent("SEND_MAIL_COD_CHANGED", {});
    }
    return 0;
}

// The coin pickup frame adds to what is already attached rather than replacing
// it, so these are not the setters under another name.
// Called bare by the money frame's DropFunc, so an absent argument means the
// cursor's whole amount rather than nothing - which is what `+= copperArg` came
// to, leaving dragged gold out of the letter without a word.
static int lua_AddSendMailMoney(lua_State* L) {
    const uint32_t named = copperArg(L, 1);
    if (named > 0) { sendMailMoney(L) += named; return 0; }
    const uint64_t held = cursorMoney();
    if (held == 0 || cursorMoneyFromGuildBank()) return 0;
    sendMailMoney(L) += static_cast<uint32_t>(held);
    setCursorMoney(L, 0);
    return 0;
}

/// Take the money back off the letter and onto the cursor.
static int lua_PickupSendMailMoney(lua_State* L) {
    uint64_t take = static_cast<uint64_t>(luaL_optnumber(L, 1, 0));
    if (sendMailMoney(L) == 0) return 0;
    if (take == 0 || take > sendMailMoney(L)) take = sendMailMoney(L);
    sendMailMoney(L) -= static_cast<uint32_t>(take);
    setCursorMoney(L, take);
    return 0;
}

static int lua_AddSendMailCOD(lua_State* L) {
    sendMailCOD(L) += copperArg(L, 1);
    return 0;
}

/// Package.dbc as the mail packages read it (0x00ad42f4 rows of 16 bytes):
/// the id, the icon, the price and the name - the first of its locale
/// columns that holds one.
namespace {
struct MailPackage {
    uint32_t id = 0;
    std::string icon;
    uint32_t cost = 0;
    std::string name;
};
const std::vector<MailPackage>& mailPackages() {
    static std::vector<MailPackage> rows;
    static bool loaded = false;
    if (loaded) return rows;
    auto* am = core::Application::getInstance().getAssetManager();
    auto dbc = am ? am->loadDBCOptional("Package.dbc") : nullptr;
    if (!dbc) return rows;  // asked again once the data is there
    loaded = true;
    for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) {
        MailPackage p;
        p.id = dbc->getUInt32(r, 0);
        if (dbc->getFieldCount() > 1) p.icon = dbc->getString(r, 1);
        if (dbc->getFieldCount() > 2) p.cost = dbc->getUInt32(r, 2);
        for (uint32_t f = 3; f < dbc->getFieldCount() && f < 19 && p.name.empty(); ++f) p.name = dbc->getString(r, f);
        rows.push_back(std::move(p));
    }
    return rows;
}
}  // namespace

/// GetNumPackages() (0x0056e1e0): the rows of Package.dbc.
static int lua_GetNumPackages(lua_State* L) {
    lua_pushnumber(L, static_cast<double>(mailPackages().size()));
    return 1;
}

/// GetPackageInfo(index) (0x0056e210) → name, texture, cost: the row's name,
/// its icon under StringLookups row 3 (Interface\Icons), and its price;
/// nil, nil, 0 for an index past the rows.
static int lua_GetPackageInfo(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetPackageInfo(index)");
    const int index = static_cast<int>(lua_tonumber(L, 1)) - 1;
    const auto& rows = mailPackages();
    if (index < 0 || index >= static_cast<int>(rows.size())) {
        lua_pushnil(L);
        lua_pushnil(L);
        lua_pushnumber(L, 0);
        return 3;
    }
    const auto& row = rows[static_cast<size_t>(index)];
    lua_pushstring(L, row.name.c_str());
    lua_pushstring(L, ("Interface\\Icons\\" + row.icon).c_str());
    lua_pushnumber(L, row.cost);
    return 3;
}

/// SelectPackage(index) (0x0056e310): that row's id for the letter, or none
/// for an index past the rows.
static int lua_SelectPackage(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SelectPackage(index)");
    const int index = static_cast<int>(lua_tonumber(L, 1)) - 1;
    const auto& rows = mailPackages();
    auto* gh = getGameHandler(L);
    auto* inv = gh ? gh->getInventoryHandler() : nullptr;
    if (inv) inv->selectPackage(index >= 0 && index < static_cast<int>(rows.size()) ? rows[static_cast<size_t>(index)].id : 0);
    return 0;
}

/// GetSendMailPrice() (0x00571b00): 30 copper a letter, 30 an attachment once
/// there is more than one - max(30, attachments x 30) - plus the money set to
/// go with it (SetSendMailMoney, 0x00beb1bc). The chosen stationery adds the
/// paper's buy price where it is one of the offered rows the player is not
/// carrying and its template is known (0x00beb1cc in the list at 0x00beb1f8,
/// template +0x20), and the chosen package its own (Package.dbc +8).
/// It was a flat 30 whatever was attached, so a letter with twelve items showed
/// thirty copper of postage and cost three hundred and sixty.
static int lua_GetSendMailPrice(lua_State* L) {
    uint32_t attached = 0;
    uint64_t paper = 0;
    if (auto* gh = getGameHandler(L)) {
        for (const auto& slot : gh->getMailAttachments()) {
            if (slot.occupied()) ++attached;
        }
        if (auto* inv = gh->getInventoryHandler(); inv && inv->selectedStationery() != 0) {
            for (const auto& row : inv->stationeryOptions()) {
                if (row.id != inv->selectedStationery()) continue;
                if (row.hasCost) paper = row.cost;
                break;
            }
        }
        if (auto* inv = gh->getInventoryHandler(); inv && inv->selectedPackage() != 0) {
            for (const auto& row : mailPackages()) {
                if (row.id == inv->selectedPackage()) paper += row.cost;
            }
        }
    }
    const uint64_t postage = std::max<uint64_t>(30, uint64_t{attached} * 30) + paper;
    lua_pushnumber(L, static_cast<double>(postage + sendMailMoney(L)));
    return 1;
}

static int lua_GetSendMailMoney(lua_State* L) {
    lua_pushnumber(L, static_cast<double>(sendMailMoney(L)));
    return 1;
}

static int lua_GetSendMailCOD(lua_State* L) {
    lua_pushnumber(L, static_cast<double>(sendMailCOD(L)));
    return 1;
}

// SendMail(recipient, subject, body) - the money and the cash-on-delivery were
// set separately by the interface before this was called.
// 0x00570910: the target must be a string (else the usage error); a missing
// subject or body is no subject or an empty body. The letter's money, COD
// and items stay until the realm answers (0x005717b0).
static int lua_SendMail(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: SendMail(target, subject, body)");
    auto* gh = getGameHandler(L);
    const char* to = lua_tostring(L, 1);
    const char* subject = lua_isstring(L, 2) ? lua_tostring(L, 2) : "";
    const char* body = lua_isstring(L, 3) ? lua_tostring(L, 3) : "";
    if (gh) gh->sendMail(to, subject, body, sendMailMoney(L), sendMailCOD(L));
    return 0;
}

// --- Equipment sets ---
//
// These live on the server: it sends the list, and saving, using and deleting
// are requests. This client already receives and keeps all of it - the names,
// the icons, the item in each slot and the slots a set was told to ignore - so
// these read that rather than keeping a second set of sets on this side. A
// local copy would not be the character's sets, and anything saved through it
// would not exist for anyone else.
namespace {

constexpr int kEquipSlots = static_cast<int>(game::EquipSlot::BAG1);

const game::EquipmentSetInfo* equipmentSetByName(game::GameHandler* gh,
                                                 const std::string& name) {
    if (!gh) return nullptr;
    for (const auto& set : gh->getEquipmentSets()) {
        if (set.name == name) return &set;
    }
    return nullptr;
}

/// Slots the player marked to leave alone before the next save. A choice about
/// the save to come rather than part of any set, so it is kept here.
std::set<int>& pendingIgnoredSlots() {
    static std::set<int> slots;
    return slots;
}

/// A set name as 0x007e1830 takes one (32 characters, 128 bytes, one line),
/// or nothing when it refuses it: the argument well-formed UTF-8
/// (0x007e0ec0); then the copy without any '|' (0x007e17f0, 127 bytes)
/// holds no line break - "\r", "\n" or an escaped "\\n" (0x007e1640) - and
/// fewer than 32 characters, the 32nd being where it cuts and refuses. The
/// set gets that copy: a '|' never reaches the name ("|n" is an 'n').
std::optional<std::string> equipmentSetNameTaken(const std::string& name) {
    for (size_t i = 0; i < name.size();) {
        const auto c = static_cast<unsigned char>(name[i]);
        const size_t len = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3
                         : (c & 0xf8) == 0xf0 ? 4 : 0;
        if (len == 0 || i + len > name.size()) return std::nullopt;
        for (size_t k = 1; k < len; ++k) {
            if ((static_cast<unsigned char>(name[i + k]) & 0xc0) != 0x80) return std::nullopt;
        }
        i += len;
    }
    const std::string stripped = game::clientTextCopy(name, SIZE_MAX, 0x80, false);
    const std::string kept = game::clientTextCopy(name, 0x20, 0x80, true);
    if (kept != stripped) return std::nullopt;   // cut at a line break or the 32nd character
    return kept;
}

/// The marked slots as the save sends them: bit i for equipment slot i + 1.
uint32_t pendingIgnoredSlotMask() {
    uint32_t mask = 0;
    for (int slot : pendingIgnoredSlots()) {
        if (slot >= 1 && slot <= 19) mask |= 1u << (slot - 1);
    }
    return mask;
}

}  // namespace

static int lua_GetNumEquipmentSets(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushnumber(L, gh ? static_cast<double>(gh->getEquipmentSets().size()) : 0.0);
    return 1;
}

// GetEquipmentSetInfo(index) → name, icon, setID (0x005af120): the icon as a
// path SetTexture takes, under the directory every one of them lives in.
static int lua_GetEquipmentSetInfo(lua_State* L) {
    const int index = luaToClientInt(L, 1);
    if (index < 1 || index > 10) return luaL_error(L, "Usage: GetEquipmentSetInfo(setIndex)");
    auto* gh = getGameHandler(L);
    if (!gh || index > static_cast<int>(gh->getEquipmentSets().size())) return 0;
    const auto& set = gh->getEquipmentSets()[static_cast<size_t>(index) - 1];
    lua_pushstring(L, set.name.c_str());
    lua_pushstring(L, ("Interface\\Icons\\" + set.iconName).c_str());
    lua_pushnumber(L, set.setId);
    return 3;
}

// GetEquipmentSetInfoByName(name) → icon, setID (0x005af1d0): the icon as the
// server named it, without the directory, and nothing for no such set.
static int lua_GetEquipmentSetInfoByName(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetEquipmentSetInfoByName(\"setName\")");
    auto* gh = getGameHandler(L);
    const auto* set = equipmentSetByName(gh, lua_tostring(L, 1));
    if (!set) return 0;
    lua_pushstring(L, set->iconName.c_str());
    lua_pushnumber(L, set->setId);
    return 2;
}

// GetEquipmentSetItemIDs(name) → one entry per slot, walked with ipairs
static int lua_GetEquipmentSetItemIDs(lua_State* L) {
    // 0x005aef90
    if (!lua_isstring(L, 1))
        return luaL_error(L, "Usage: GetEquipmentSetItemIDs(\"setName\" [, returnTable])");
    auto* gh = getGameHandler(L);
    const auto* set = equipmentSetByName(gh, luaL_optstring(L, 1, ""));
    const auto* guids = (gh && set) ? gh->getEquipmentSetItems(set->setId) : nullptr;
    const uint32_t ignoreMask = (gh && set) ? gh->getEquipmentSetIgnoreMask(set->setId) : 0u;
    // An unknown set answers nothing; the second argument, when a table, is
    // filled instead of a new one (0x005aef90).
    if (!set) return 0;
    if (lua_istable(L, 2)) lua_pushvalue(L, 2);
    else lua_newtable(L);
    for (int i = 0; i < kEquipSlots; ++i) {
        // Dense from one: the interface reads this with ipairs and would stop
        // at the first hole. An ignored slot is one, which is what the
        // interface reads as EQUIPMENT_SET_IGNORED_SLOT.
        lua_pushnumber(L, i + 1);
        if (ignoreMask & (1u << i)) {
            lua_pushnumber(L, 1);
        } else {
            lua_pushnumber(L, guids ? gh->getItemIdByGuid((*guids)[i]) : 0);
        }
        lua_settable(L, -3);
    }
    return 1;
}

// SaveEquipmentSet(name, iconIndex) - asks the server to keep it
static int lua_SaveEquipmentSet(lua_State* L) {
    // 0x005af9c0: nothing at all - not even the usage line - until the
    // session's set list has come (0x00c1e955).
    {
        auto* gh = getGameHandler(L);
        const auto* inv = gh ? gh->getInventoryHandler() : nullptr;
        if (!inv || !inv->equipmentSetListReceived()) return 0;
    }
    if (!lua_isstring(L, 1) || !lua_isnumber(L, 2))
        return luaL_error(L, "Usage: SaveEquipmentSet(\"setName\", iconIndex)");
    auto* gh = getGameHandler(L);
    const auto taken = equipmentSetNameTaken(luaL_optstring(L, 1, ""));
    if (!gh) return 0;
    if (!taken) return luaL_error(L, "Invalid string for setName");
    const std::string& name = *taken;

    // The icon arrives as a position in the same list the macro picker shows,
    // and the server wants its name rather than its path.
    std::string iconName;
    const int iconIndex = luaToClientInt(L, 2);
    if (iconIndex < 0) {
        // A negative index -n is the icon of the item worn in slot n - 1
        // (0x005af9c0, slots 0-18).
        const int slot = -iconIndex - 1;
        if (slot <= 18) {
            if (const auto* worn = inventorySlotItem(gh->getInventory(), slot + 1)) {
                const auto* info = gh->getItemInfo(worn->item.itemId);
                const uint32_t display = worn->item.displayInfoId ? worn->item.displayInfoId
                                                                   : (info ? info->displayInfoId : 0);
                const std::string path = display ? gh->getItemIconPath(display) : std::string();
                const size_t slash = path.find_last_of("\\/");
                iconName = slash == std::string::npos ? path : path.substr(slash + 1);
            }
        }
    } else if (const auto* lists = macroIconLists(L); lists && iconIndex >= 1) {
        // The macro icon list (0x00564d70): Ability_ and Spell_ icons.
        if (iconIndex <= static_cast<int>(lists->macro.size()))
            iconName = lists->macro[static_cast<size_t>(iconIndex - 1)];
    }
    if (iconName.empty()) iconName = "INV_Misc_QuestionMark";
    // Overwriting one keeps its guid, which is how the server knows it is the
    // same set rather than a new one with the same name. A new one needs a
    // free place among the ten.
    if (!equipmentSetByName(gh, name) && gh->getEquipmentSets().size() >= 10)
        return luaL_error(L, "Too many sets! You can only have %d sets", 10);
    gh->saveEquipmentSet(name, iconName, pendingIgnoredSlotMask());
    return 0;
}

// RenameEquipmentSet("oldName", "newName") (0x005af910): a name no set has
// yet, at most 31 characters on one line, given to the set - which is saved
// again as 0x005ade50 saves one, from what is worn now with the marked slots
// left out - and EQUIPMENT_SETS_CHANGED raised (0x005af400).
static int lua_RenameEquipmentSet(lua_State* L) {
    if (!lua_isstring(L, 1) || !lua_isstring(L, 2)) {
        return luaL_error(L, "Usage: RenameEquipmentSet(\"oldName\", \"newName\")");
    }
    const auto newName = equipmentSetNameTaken(lua_tostring(L, 2));
    if (!newName) return luaL_error(L, "Invalid string for setName");
    if (auto* gh = getGameHandler(L)) gh->renameEquipmentSet(lua_tostring(L, 1), *newName, pendingIgnoredSlotMask());
    return 0;
}

// GetEquipmentSetLocations("setName" [, returnTable]) (0x005ae860): where each
// of the set's items is now, by slot, packed as the equipment manager unpacks
// it - worn, in the backpack or a bag, and with the bank open in the bank or a
// bank bag. 0 for a slot the set leaves empty, 1 for one it ignores, -1 for an
// item that is nowhere to be found.
static int lua_GetEquipmentSetLocations(lua_State* L) {
    if (!lua_isstring(L, 1) || (lua_type(L, 2) > LUA_TNIL && !lua_istable(L, 2))) {
        return luaL_error(L, "Usage: GetEquipmentSetLocations(\"setName\" [, returnTable])");
    }
    auto* gh = getGameHandler(L);
    const auto* set = equipmentSetByName(gh, lua_tostring(L, 1));
    const auto* guids = (gh && set) ? gh->getEquipmentSetItems(set->setId) : nullptr;
    if (!guids) return 0;
    if (lua_istable(L, 2)) lua_pushvalue(L, 2); else lua_newtable(L);
    const int table = lua_gettop(L);
    auto put = [&](int slot, double location) {
        lua_pushnumber(L, slot + 1);
        lua_pushnumber(L, location);
        lua_settable(L, table);
    };
    std::vector<int> wanted;
    for (int i = 0; i < kEquipSlots; ++i) {
        const uint64_t guid = (*guids)[static_cast<size_t>(i)];
        if (guid <= 1) put(i, static_cast<double>(guid));
        else wanted.push_back(i);
    }
    // The first slot still looking for this guid takes the location.
    auto offer = [&](uint64_t guid, uint32_t location) {
        if (guid == 0) return;
        for (auto it = wanted.begin(); it != wanted.end(); ++it) {
            if ((*guids)[static_cast<size_t>(*it)] != guid) continue;
            put(*it, location);
            wanted.erase(it);
            return;
        }
    };
    constexpr uint32_t kPlayer = 0x00100000, kBags = 0x00200000, kBank = 0x00400000;
    for (int i = 0; i < kEquipSlots && !wanted.empty(); ++i)
        offer(gh->getEquipSlotGuid(i), kPlayer | static_cast<uint32_t>(i + 1));
    for (int i = 0; i < 16 && !wanted.empty(); ++i)
        offer(gh->getBackpackItemGuid(i), kPlayer | kBags | static_cast<uint32_t>(i + 1));
    for (int bag = 0; bag < game::Inventory::NUM_BAG_SLOTS && !wanted.empty(); ++bag) {
        for (int i = 0; i < 36; ++i) {
            offer(gh->getBagItemGuid(bag, i), kPlayer | kBags |
                  (static_cast<uint32_t>(bag + 1) << 8) | static_cast<uint32_t>(i + 1));
        }
    }
    if (gh->isBankOpen()) {
        for (int i = 0; i < 28 && !wanted.empty(); ++i)
            offer(gh->getBankSlotGuid(i), kBank | static_cast<uint32_t>(i + 1));
        // A bank bag counts from one here; the manager adds the four carried
        // bags when it unpacks it.
        for (int bag = 0; bag < 7 && !wanted.empty(); ++bag) {
            for (int i = 0; i < 36; ++i) {
                offer(gh->getBankBagItemGuid(bag, i), kBank | kBags |
                      (static_cast<uint32_t>(bag + 1) << 8) | static_cast<uint32_t>(i + 1));
            }
        }
    }
    for (int slot : wanted) put(slot, -1);
    return 1;
}

static int lua_DeleteEquipmentSet(lua_State* L) {
    // 0x005ae800
    if (!lua_isstring(L, 1))
        return luaL_error(L, "Usage: DeleteEquipmentSet(\"setName\")");
    if (auto* gh = getGameHandler(L)) gh->deleteEquipmentSet(lua_tostring(L, 1));
    return 0;
}

// UseEquipmentSet("setName") (0x005af380 -> 0x005ada20): true when the set's
// items were asked for, nil when that was refused, and nothing for a set there
// is none of. EQUIPMENT_SWAP_PENDING goes out with the request and
// EQUIPMENT_SWAP_FINISHED with the server's answer (0x005af710), which is when
// the manager refreshes.
static int lua_UseEquipmentSet(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: UseEquipmentSet(\"setName\")");
    auto* gh = getGameHandler(L);
    const auto* set = equipmentSetByName(gh, lua_tostring(L, 1));
    if (!set) return 0;
    if (storedCVarValue("equipmentManager", "0") == "0") {
        gh->addUIError(game::interfaceString("EQUIPMENT_MANAGER_IS_DISABLED", "The equipment manager is disabled."));
        lua_pushnil(L);
        return 1;
    }
    const std::string name = set->name;
    if (gh->useEquipmentSet(name, cursorItemCameFromInventory())) lua_pushboolean(L, 1);
    else lua_pushnil(L);
    return 1;
}

// EquipmentSetContainsLockedItems(name)
static int lua_EquipmentSetContainsLockedItems(lua_State* L) {
    // 0x005af320 -> 0x005ad940: true when one of the set's items is locked -
    // held on the cursor, or given to a trade, a letter, an auction or the
    // socketing (+0x394 bit 0x1) - nothing otherwise.
    if (!lua_isstring(L, 1))
        return luaL_error(L, "Usage: EquipmentSetContainsLockedItems(\"setName\")");
    auto* gh = getGameHandler(L);
    const auto* set = equipmentSetByName(gh, lua_tostring(L, 1));
    const auto* guids = (gh && set) ? gh->getEquipmentSetItems(set->setId) : nullptr;
    if (!guids) return 0;
    for (const uint64_t guid : *guids) {
        if (guid > 1 && itemObjectLocked(gh, guid)) {
            lua_pushboolean(L, 1);
            return 1;
        }
    }
    return 0;
}

static int lua_EquipmentManagerIgnoreSlotForSave(lua_State* L) {
    // 0x005ad770
    if (static_cast<uint32_t>(luaToClientInt(L, 1)) - 1u >= 19u)
        return luaL_error(L, "Usage: EquipmentManagerIgnoreSlotForSave(slot)");
    pendingIgnoredSlots().insert(static_cast<int>(luaL_optnumber(L, 1, 0)));
    return 0;
}
static int lua_EquipmentManagerUnignoreSlotForSave(lua_State* L) {
    // 0x005ad830
    if (static_cast<uint32_t>(luaToClientInt(L, 1)) - 1u >= 19u)
        return luaL_error(L, "Usage: UpdatePendingEquipmentSetSlot(slot)");
    pendingIgnoredSlots().erase(static_cast<int>(luaL_optnumber(L, 1, 0)));
    return 0;
}
// EquipmentManagerIsSlotIgnoredForSave(slot) (0x005ad7c0).
static int lua_EquipmentManagerIsSlotIgnoredForSave(lua_State* L) {
    const int slot = luaToClientInt(L, 1);
    if (slot < 1 || slot > kEquipSlots) {
        return luaL_error(L, "Usage: EquipmentSetIsSlotIgnoredForSave(slot)");
    }
    lua_pushboolean(L, pendingIgnoredSlots().count(slot) ? 1 : 0);
    return 1;
}
static int lua_EquipmentManagerClearIgnoredSlotsForSave(lua_State* L) {
    (void)L;
    pendingIgnoredSlots().clear();
    return 0;
}

// GetInventoryItemsForSlot(slotId, table) - everything that could go in a slot
//
// Fills the caller's table with location -> itemID, where the location is packed
// the way the equipment manager unpacks it: a flag for where it is, and for a
// bag the bag index shifted left eight with the slot in the low bits. The
// interface subtracts the slot id from the equipped entry to recognise and drop
// it, so the equipped item has to be in there too.
static int lua_GetInventorySlotInfo(lua_State* L);
static int lua_GetInventoryItemsForSlot(lua_State* L) {
    // 0x005e95c0: a slot number, or a slot's name PaperDollItemFrame.dbc
    // numbers other than 0; anything else is the usage error.
    if (!lua_isnumber(L, 1)) {
        int named = 0;
        if (lua_isstring(L, 1)) {
            lua_pushcfunction(L, lua_GetInventorySlotInfo);
            lua_pushvalue(L, 1);
            if (lua_pcall(L, 1, 1, 0) == 0 && lua_isnumber(L, -1))
                named = static_cast<int>(lua_tonumber(L, -1));
            lua_pop(L, 1);
        }
        if (named == 0)
            return luaL_error(L, "Usage: GetInventoryItemsForSlot(slot [, returnTable])");
        lua_pushnumber(L, named);
        lua_replace(L, 1);
    }
    auto* gh = getGameHandler(L);
    const int slotId = static_cast<int>(std::lround(lua_tonumber(L, 1)));
    if (slotId < 1 || slotId > kEquipSlots) return 0;
    // The table given, else a new one; either is what comes back.
    if (!lua_istable(L, 2)) {
        lua_settop(L, 1);
        lua_newtable(L);
    }
    lua_settop(L, 2);
    if (!gh) return 1;

    constexpr uint32_t kLocationPlayer = 0x00100000;
    constexpr uint32_t kLocationBags   = 0x00200000;
    constexpr int      kBagBitOffset   = 8;

    // An item is offered where its inventory type fits the slot (0x00708500)
    // and the player could put it on (0x005e9250): the required level, the
    // armour or weapon proficiency (0x006cde90), Dual Wield for a one-handed
    // or off-hand weapon in the off hand (0x006ceb00), and the class and race
    // masks. T605: this offered plate and two-handed maces to a warlock.
    auto fits = [&](int slot, uint32_t itemId) {
        const auto* info = gh->getItemInfo(itemId);
        if (!info || !game::inventoryTypeFitsSlot(slot, info->inventoryType)) return false;
        const game::ItemRequirementVerdict v = gh->judgeItemRequirements(*info);
        if (!v.levelOk || !v.subclassOk || !v.classOk || !v.raceOk) return false;
        constexpr uint32_t kInvTypeWeapon = 13;
        return slot != 17 || (info->inventoryType != kInvTypeWeapon &&
                              info->inventoryType != game::kInvTypeWeaponOffHand) ||
               gh->playerCanDualWield();
    };
    auto offer = [&](uint32_t location, uint32_t itemId) {
        lua_pushnumber(L, static_cast<double>(location));
        lua_pushnumber(L, static_cast<double>(itemId));
        lua_settable(L, 2);
    };

    const auto& inv = gh->getInventory();
    // Every worn item that would fit, not only this slot's (a ring worn on
    // the other finger, a one-hander from the other hand).
    for (int i = 0; i < kEquipSlots; ++i) {
        const auto& worn = inv.getEquipSlot(static_cast<game::EquipSlot>(i));
        if (worn.empty() || !fits(slotId, worn.item.itemId)) continue;
        offer(kLocationPlayer + static_cast<uint32_t>(i + 1), worn.item.itemId);
    }
    // Bag zero is the backpack, and slots count from one, which is how the
    // interface reads them back out with GetContainerItemInfo. A carried
    // item is the player's too (0x300000 | bag << 8 | slot).
    for (int i = 0; i < inv.getBackpackSize(); ++i) {
        const auto& sl = inv.getBackpackSlot(i);
        if (sl.empty() || !fits(slotId, sl.item.itemId)) continue;
        offer(kLocationPlayer | kLocationBags | static_cast<uint32_t>(i + 1), sl.item.itemId);
    }
    for (int bag = 0; bag < game::Inventory::NUM_BAG_SLOTS; ++bag) {
        for (int i = 0; i < inv.getBagSize(bag); ++i) {
            const auto& sl = inv.getBagSlot(bag, i);
            if (sl.empty() || !fits(slotId, sl.item.itemId)) continue;
            const uint32_t location = kLocationPlayer | kLocationBags |
                (static_cast<uint32_t>(bag + 1) << kBagBitOffset) |
                static_cast<uint32_t>(i + 1);
            offer(location, sl.item.itemId);
        }
    }
    // With a banker open (DAT_00beb9a0) the bank too: its own slots by their
    // inventory index (0x400000 + 40..67), its bags as bank bags one to seven
    // (0x600000 | bag << 8 | slot), which EquipmentManager_UnpackLocation
    // turns back into containers 5-11.
    if (gh->isBankOpen()) {
        constexpr uint32_t kLocationBank = 0x00400000;
        constexpr uint32_t kFirstBankInvSlot = 40;
        for (int i = 0; i < game::Inventory::BANK_SLOTS; ++i) {
            const auto& sl = inv.getBankSlot(i);
            if (sl.empty() || !fits(slotId, sl.item.itemId)) continue;
            offer(kLocationBank + kFirstBankInvSlot + static_cast<uint32_t>(i), sl.item.itemId);
        }
        for (int bag = 0; bag < game::Inventory::BANK_BAG_SLOTS; ++bag) {
            for (int i = 0; i < inv.getBankBagSize(bag); ++i) {
                const auto& sl = inv.getBankBagSlot(bag, i);
                if (sl.empty() || !fits(slotId, sl.item.itemId)) continue;
                const uint32_t location = kLocationBank | kLocationBags |
                    (static_cast<uint32_t>(bag + 1) << kBagBitOffset) |
                    static_cast<uint32_t>(i + 1);
                offer(location, sl.item.itemId);
            }
        }
    }
    return 1;
}


// --- Items named rather than pointed at ---
//
// /use and /equip take what the player typed, so these accept a name or a link
// and look through what is carried. A link is preferred when given, because two
// items can share a name and only the link says which.

/// The first carried item whose id or name matches, or zero.
/// Where a carried item is: its entry, and a backpack index (bag -1) or a
/// bag and slot.
struct CarriedItem {
    uint32_t itemId = 0;
    int bag = -1;
    int slot = -1;
};

/// 0x007545d0: a carried item answers a link when each number the link
/// names - enchant, gems, suffix, seed - is the item's own. An item whose
/// field flag 0x8 is up has none of them (GameHandler::itemLinkInstance), so
/// only a link naming none answers for it.
static bool itemAnswersLink(game::GameHandler* gh, uint64_t guid, const LinkedInstance& link) {
    const game::ItemLinkInstance have = gh->itemLinkInstance(guid);
    if (link.enchant != 0 && link.enchant != have.enchantId) return false;
    for (int i = 0; i < 3; ++i) {
        if (link.gems[i] != 0 && link.gems[i] != have.gems[static_cast<size_t>(i)]) return false;
    }
    if (link.suffix != 0 && link.suffix != have.randomPropertyId) return false;
    if (link.seed != 0 && link.seed != have.seed) return false;
    return true;
}

static CarriedItem carriedItemMatching(game::GameHandler* gh, lua_State* L, int arg) {
    if (!gh) return {};
    const uint32_t byId = itemIdFromArg(L, arg);
    std::string byName = lua_isstring(L, arg) ? lua_tostring(L, arg) : "";
    // A link names one item, its enchant, gems, suffix and seed as well
    // (0x00754c30 -> 0x007545d0); an id or a name only the entry.
    LinkedInstance link;
    const bool isLink = !lua_isnumber(L, arg) && linkedInstance(byName, link);
    // A link parsed to an id above; treat the text as a name only otherwise.
    if (byId != 0) byName.clear();

    const auto& inv = gh->getInventory();
    auto matches = [&](const game::ItemSlot& sl) {
        const uint32_t itemId = sl.item.itemId;
        if (itemId == 0) return false;
        if (byId != 0) return itemId == byId && (!isLink || itemAnswersLink(gh, sl.item.guid, link));
        if (byName.empty()) return false;
        const auto* info = gh->getItemInfo(itemId);
        return info && info->name == byName;
    };
    for (int i = 0; i < inv.getBackpackSize(); ++i) {
        const auto& sl = inv.getBackpackSlot(i);
        if (!sl.empty() && matches(sl)) return {sl.item.itemId, -1, i};
    }
    for (int bag = 0; bag < game::Inventory::NUM_BAG_SLOTS; ++bag) {
        for (int i = 0; i < inv.getBagSize(bag); ++i) {
            const auto& sl = inv.getBagSlot(bag, i);
            if (!sl.empty() && matches(sl)) return {sl.item.itemId, bag, i};
        }
    }
    return {};
}

// The pair both durability bindings answer, and the one gate the client puts in
// front of it (0x00584ac0 current, 0x00584ae0 maximum - one test each, and the
// container binding 0x005d7ef0 inlines the same two reads at item+0xd4 blob
// +0x3c/+0xd8/+0xdc instead of calling them):
//
//   bit 3 of ITEM_FIELD_FLAGS answers *zero for both*, and a maximum of zero
//   makes both bindings return **no values at all** - not nil, not two nils.
//   So an item carrying that bit reports no durability however full the server
//   says it is, which is the shape the durability frame keys on when it decides
//   a slot is not worth drawing. This is the same gate the hyperlink applies to
//   the six instance numbers and the property (GameHandler::itemLinkInstance) -
//   what the bit is called is still not pinned, but two independent readers
//   treat it as "this item has no durability and no rolled detail".
//
// Both legs read the item's own fields, worn or carried alike, so the answer is
// the same either way - the pair is parsed for every tracked item object
// (entity_controller.cpp:2102), not only the equipped ones.
//
// A predicate, and deliberately not a push-and-return helper: a binding whose
// own body never says `return 2` reads to tools/framexml_short_returns.py as
// answering nothing against a call site unpacking two.
static bool answersDurability(game::GameHandler* gh, const game::ItemSlot* sp) {
    if (sp->empty()) return false;
    if ((gh->getItemFieldFlags(sp->item.guid) & 0x8u) != 0) return false;
    return sp->item.maxDurability != 0;
}

// GetInventoryItemDurability(slot) → current, maximum (0x005ea170)
//
// Absent for an item that cannot be damaged, and the client answers that by
// returning no values rather than a nil, so a caller's `local a, b = ...` sees
// the same either way but a count of returns does not.
//
// It is not the equipment array alone: 0x005e7c00 accepts the same slot lists
// GetInventoryItemGems gets (see below), which is how the bank's slots reach
// this. And slot 0 is refused outright - unlike the count and texture bindings,
// which answer that one out of PLAYER_AMMO_ID - because 0x005e7c00's -1 is
// tested before the player is even fetched.
static int lua_GetInventoryItemDurability(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetInventoryItemDurability(slot)");
    const int slotId = static_cast<int>(lua_tonumber(L, 1));
    if (slotId == 0) return 0;
    if (!gh) return 0;
    const game::ItemSlot* sp = inventorySlotItem(gh->getInventory(), slotId);
    if (!sp || !answersDurability(gh, sp)) return 0;
    lua_pushnumber(L, sp->item.curDurability);
    lua_pushnumber(L, sp->item.maxDurability);
    return 2;
}

// UseItemByName(item) - what /use does
static int lua_UseItemByName(lua_State* L) {
    auto* gh = getGameHandler(L);
    const CarriedItem found = carriedItemMatching(gh, L, 1);
    const auto unit = unitUsedOn(L, gh, 2);
    if (gh && unit && found.itemId != 0 && itemUseAllowed(L, gh, found.itemId, false)) {
        // The item found, not merely the first of its entry: a link may name
        // one of several by its enchant or gems.
        if (found.bag < 0) gh->useItemBySlot(found.slot, false, *unit);
        else gh->useItemInBag(found.bag, found.slot, false, *unit);
    }
    return 0;
}

// SpellTargetItem(item) (0x008007e0): while a spell waits for an item target
// (0x005191c0(2) - the taint check - first, then a pending spell whose target
// flags take an item, DAT_00d3f4e0 & 0x4010) the player's own item the
// argument names is handed to it as a click on that item would be
// (0x005210d0). A number is an id (0x00754a20: the item's entry), a string a
// link (0x00754af0 -> 0x007545d0: the link's enchant, gems, suffix, seed) or a
// name (0x00753b20: compared case-blind over the argument's characters, so a
// name's beginning names it). Worn items count (0x007546f0's walk with
// 0x247), the bank does not. Anything else raises the usage error; it answers
// nothing, matched or not (T356: it answered false and did nothing).
static int lua_SpellTargetItem(lua_State* L) {
    if (!taint::allowed(L, 2)) return 0;
    auto* gh = getGameHandler(L);
    if (!gh || !gh->isAwaitingItemTarget()) return 0;
    const bool byNumber = lua_isnumber(L, 1) != 0;
    if (!byNumber && !lua_isstring(L, 1))
        return luaL_error(L, "Usage: SpellTargetItem(itemID|\"name\"|\"itemlink\")");
    const std::string text = byNumber ? std::string() : std::string(lua_tostring(L, 1));
    const uint32_t wantId = byNumber ? static_cast<uint32_t>(lua_tonumber(L, 1)) : 0;
    LinkedInstance link;
    const bool isLink = !byNumber && text.find("item:") != std::string::npos && linkedInstance(text, link);
    const uint32_t linkId = isLink ? static_cast<uint32_t>(std::strtoul(text.c_str() + text.find("item:") + 5, nullptr, 10)) : 0;
    auto fold = [](std::string v) {
        for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return v;
    };
    const std::string wantName = fold(text);
    auto matches = [&](const game::ItemSlot& sl) {
        if (sl.empty() || sl.item.itemId == 0) return false;
        if (byNumber) return sl.item.itemId == wantId;
        if (isLink) return sl.item.itemId == linkId && itemAnswersLink(gh, sl.item.guid, link);
        if (wantName.empty()) return false;
        const auto* info = gh->getItemInfo(sl.item.itemId);
        return info && fold(info->name).compare(0, wantName.size(), wantName) == 0;
    };
    const auto& inv = gh->getInventory();
    uint64_t guid = 0;
    for (int i = 0; i < inv.getBackpackSize() && guid == 0; ++i)
        if (matches(inv.getBackpackSlot(i))) guid = inv.getBackpackSlot(i).item.guid;
    for (int b = 0; b < game::Inventory::NUM_BAG_SLOTS && guid == 0; ++b)
        for (int i = 0; i < inv.getBagSize(b) && guid == 0; ++i)
            if (matches(inv.getBagSlot(b, i))) guid = inv.getBagSlot(b, i).item.guid;
    for (int e = 0; e < game::Inventory::NUM_EQUIP_SLOTS && guid == 0; ++e) {
        const auto& sl = inv.getEquipSlot(static_cast<game::EquipSlot>(e));
        if (matches(sl)) guid = sl.item.guid;
    }
    for (int i = 0; i < inv.getKeyringSize() && guid == 0; ++i)
        if (matches(inv.getKeyringSlot(i))) guid = inv.getKeyringSlot(i).item.guid;
    if (guid != 0) gh->completeItemUseOnItem(guid);
    return 0;
}

// EquipItemByName(item) - what /equip does
/// EquipItemByName(item [, slot]) - wear it, optionally in a named slot.
///
/// The second argument was read by nothing, so `/equipslot 12 Some Trinket`
/// picked whichever trinket slot the server preferred and the number the player
/// typed did nothing. It is the interface's one-based inventory slot; the wire
/// counts equipment slots from zero, which is also what this client's EquipSlot
/// enum does.
static int lua_EquipItemByName(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const CarriedItem found = carriedItemMatching(gh, L, 1);
    const uint32_t itemId = found.itemId;
    if (itemId == 0) return 0;
    // 0x0051cdb0 -> 0x006dff90 / AutoEquipItem, which ask the taint check
    // (kind 0x16).
    if (!taint::allowed(L, 0x16)) return 0;
    const int wantSlot = static_cast<int>(luaL_optnumber(L, 2, 0));
    // Zero is "no slot named", not slot zero - the interface's own numbering
    // starts at one, so there is no ambiguity to resolve.
    const auto& inv = gh->getInventory();
    if (wantSlot >= 1 && wantSlot <= game::Inventory::NUM_EQUIP_SLOTS) {
        const auto& held = found.bag < 0 ? inv.getBackpackSlot(found.slot) : inv.getBagSlot(found.bag, found.slot);
        const uint64_t guid = held.item.guid != 0 ? held.item.guid : gh->resolveOnlineItemGuid(itemId);
        if (guid != 0) {
            gh->equipItemToSlot(guid, static_cast<uint8_t>(wantSlot - 1));
            return 0;
        }
        // No guid for it - fall through and let the server choose, which is
        // better than doing nothing at all.
    }
    // The item found, not the first of its entry (0x00754c30 -> 0x007545d0).
    if (found.bag < 0) gh->autoEquipItemBySlot(found.slot);
    else gh->autoEquipItemInBag(found.bag, found.slot);
    return 0;
}

// IsEquippableItem(item) - whether it has a slot to go in at all
static int lua_IsEquippableItem(lua_State* L) {
    auto* gh = getGameHandler(L);
    const uint32_t itemId = itemIdFromArg(L, 1);
    const auto* info = (gh && itemId) ? gh->getItemInfo(itemId) : nullptr;
    // Zero is "nowhere to wear it" - reagents, food, quest items.
    luaPushOneOrNil(L, (info && info->inventoryType != 0) ? 1 : 0);
    return 1;
}

// IsEquippedItem(item) - whether it is being worn right now
static int lua_IsEquippedItem(lua_State* L) {
    auto* gh = getGameHandler(L);
    const uint32_t itemId = itemIdFromArg(L, 1);
    bool worn = false;
    if (gh && itemId != 0) {
        const auto& inv = gh->getInventory();
        for (int i = 0; i < kEquipSlots && !worn; ++i) {
            const auto& sl = inv.getEquipSlot(static_cast<game::EquipSlot>(i));
            worn = !sl.empty() && sl.item.itemId == itemId;
        }
    }
    luaPushOneOrNil(L, worn ? 1 : 0);
    return 1;
}

// Whether insecure code may use `itemId` (UseItem, 0x00708c20): wearing it is
// CGPlayer_C::AutoEquipItem's check (kind 0x16, not in combat lockdown);
// anything else is the cast of its use spell (0x0080da40 -> 0x0080cce0). An
// item already worn is only ever used. An item with neither asks nothing.
bool itemUseAllowed(lua_State* L, game::GameHandler* gh, uint32_t itemId, bool worn) {
    const auto* info = gh ? gh->getItemInfo(itemId) : nullptr;
    if (!info || !info->valid) return true;
    if (!worn && info->inventoryType != 0 && info->itemClass != game::ITEM_CLASS_QUEST)
        return taint::allowed(L, 0x16);
    for (const auto& spell : info->spells) {
        if (spell.spellId != 0 && spell.spellTrigger == 0)
            return spellCastAllowed(L, gh, spell.spellId);
    }
    return true;
}

// UseInventoryItem(slot) - use what is equipped in a slot
//
// How a trinket is clicked on the character sheet. The slot numbers are the
// interface's, one-based.
//
// 0x005e7c00 reads the slot: a number truncated, less one, or a slot name
// (GetInventorySlotInfo's); anything else - nil, an unknown name - leaves
// its 0, the head. It takes the worn slots and bags 0-22, the bank 39-66, the
// bank bags 67-73 and the key ring 86-117 (0-based), and -1 (slot 0) as a
// slot that does nothing; the backpack and the buyback slots are refused.
// 0x005ea630: then the unit argument (0x0060abf0; a word naming no unit does
// nothing at all), then 0x005e8a60: the cursor put down (0x00519280(1, 1)),
// the slot's item (0x00754390) - a spell waiting for an item takes it
// (0x005210d0), the repair cursor at a vendor repairs it (CMSG_REPAIR_ITEM),
// and only else is it used (0x00708c20), where it lies.
static int lua_UseInventoryItem(lua_State* L) {
    auto* gh = getGameHandler(L);
    int index = 0;
    if (lua_isnumber(L, 1)) {
        const double d = lua_tonumber(L, 1);
        index = d > -1e9 && d < 1e9 ? static_cast<int>(d) - 1 : -2;
    } else if (lua_isstring(L, 1)) {
        lua_pushcfunction(L, lua_GetInventorySlotInfo);
        lua_pushvalue(L, 1);
        if (lua_pcall(L, 1, 1, 0) == 0 && lua_isnumber(L, -1))
            index = static_cast<int>(lua_tonumber(L, -1)) - 1;
        lua_pop(L, 1);
    }
    const bool worn = index >= 0 && index <= 0x16;
    const bool bank = index >= 0x27 && index <= 0x49;
    const bool keyring = index >= 0x56 && index <= 0x75;
    if (!gh || !(worn || bank || keyring)) return 0;
    const auto unit = unitUsedOn(L, gh, 2);
    if (!unit) return 0;
    clearCursor(L);
    const auto& inv = gh->getInventory();
    const int keyringIndex = index - game::slots::keyringFirst();
    const game::ItemSlot* slot = nullptr;
    if (!keyring) slot = inventorySlotItem(inv, index + 1);
    else if (keyringIndex >= 0 && keyringIndex < inv.getKeyringSize()) slot = &inv.getKeyringSlot(keyringIndex);
    if (!slot || slot->empty()) return 0;
    const uint64_t guid = worn ? gh->getEquipSlotGuid(index) : slot->item.guid;
    // A weapon that is worn is as good a target as one in a bag, and the
    // paperdoll's right-click arrives here.
    if (completedItemTarget(L, guid)) return 0;
    if (repairedHeldItem(gh, guid)) return 0;
    if (!itemUseAllowed(L, gh, slot->item.itemId, worn)) return 0;
    // Used where it lies: by its id it was the first copy in the bags.
    if (worn) gh->useEquippedItem(index, false, *unit);
    else if (keyring) gh->useKeyringItem(keyringIndex, false, *unit);
    // An item in the bank: 0x00708c20 would send the use, which the realm
    // refuses for a bank slot; WoWee sends nothing.
    return 0;
}

// CloseBankFrame() - tell the server the bank is done with
static int lua_CloseBankFrame(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (gh) gh->closeBank();
    return 0;
}

// UseContainerItem(bag, slot) - use/equip an item from a bag
/// 0x00707c60 asked with each of 0x35 (enchant), 0x36 (temporary enchant),
/// 0x9c (prismatic socket) and 0x21 (open lock), as 0x005d8650 does: an
/// on-use template spell (trigger 0) with such an effect - else, for any of
/// them, the spell of an on-use enchantment (SpellItemEnchantment Effect 7)
/// in the item's twelve slots.
static bool tradeEnchantingItem(game::GameHandler* gh, uint64_t itemGuid, uint32_t itemId) {
    if (const auto* info = gh->getItemInfo(itemId); info && info->valid) {
        gh->loadSpellNameCache();
        const auto& cache = gh->spellNameCacheRef();
        for (const auto& spell : info->spells) {
            if (spell.spellId == 0 || spell.spellTrigger != 0) continue;
            const auto it = cache.find(spell.spellId);
            if (it == cache.end()) continue;
            for (const uint32_t effect : it->second.effectIds)
                if (effect == 0x35 || effect == 0x36 || effect == 0x9c || effect == 0x21) return true;
        }
    }
    const auto item = gh->onlineItemsRef().find(itemGuid);
    if (itemGuid == 0 || item == gh->onlineItemsRef().end()) return false;
    auto* am = gh->services().assetManager;
    auto ench = am && am->isInitialized() ? am->loadDBCOptional("SpellItemEnchantment.dbc") : nullptr;
    if (!ench || !ench->isLoaded() || ench->getFieldCount() < 14) return false;
    for (const uint32_t id : item->second.enchantIds) {
        const int32_t row = id != 0 ? ench->findRecordById(id) : -1;
        if (row < 0) continue;
        for (uint32_t k = 0; k < 3; ++k)
            if (ench->getUInt32(static_cast<uint32_t>(row), 2 + k) == 7 &&
                ench->getUInt32(static_cast<uint32_t>(row), 11 + k) != 0)
                return true;
    }
    return false;
}

static void useIntoAuctionSellBox(game::GameHandler* gh, int bag, int slot, const game::ItemSlot& item);

static int lua_UseContainerItem(lua_State* L) {
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2)) return luaL_error(L, "Usage: UseContainerItem(index, slot[, target])");   // 0x005d8650
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    int bag = static_cast<int>(luaL_checknumber(L, 1));
    int slot = static_cast<int>(luaL_checknumber(L, 2));
    // The click that picks what a stone or an oil is applied to. FrameXML
    // routes it here rather than to the pickup when SpellCanTargetItem says a
    // spell is waiting for one.
    if (completedItemTarget(L, containerSlotGuid(gh, bag, slot))) return 0;
    const auto& inv = gh->getInventory();
    // The keyring counts here too: right-clicking a key is how a locked box or
    // a quest door is opened, and the branch this replaced could not name it.
    const game::ItemSlot* itemSlot = containerItemSlot(inv, bag, slot);
    if (!itemSlot || itemSlot->empty() || itemLocked(gh, itemSlot->item.guid)) return 0;

    // Right-clicking an item in a bag is three different messages depending on
    // what the item is, and only the last of them was sent from here. Taken
    // from this client's own bag window, which is where the distinction was
    // already drawn and which is handed over.
    //
    // Openable is an item flag rather than an item-class guarantee - some
    // fishing containers are miscellaneous items - so both the flag and the
    // container class count, or those fall through to a CMSG_USE_ITEM the
    // server silently ignores.
    constexpr uint32_t kItemFlagOpenable = 0x00000004u;
    const auto* info = gh->getItemInfo(itemSlot->item.itemId);
    const bool readable = info && info->valid && info->pageTextId != 0;
    const bool openable = info && info->valid &&
                          ((info->itemFlags & kItemFlagOpenable) != 0 ||
                           info->itemClass == 1);

    // What an open window makes a right-click mean, in the order this client's
    // own bag window decided it - mail, bank, guild bank, merchant - because
    // that window is the specification and it is the one being suppressed. The
    // real client reads UseContainerItem the same way and containerframe.lua
    // has no branch for any of them: line 733 routes every right-click here and
    // the C function decides.
    //
    // Each of these verbs had exactly one caller, in the window handed over, so
    // handing the bags to FrameXML left no way to attach mail, bank an item or
    // stock a guild bank at all - and a right-click ran on to the branches
    // below and *used* the item instead.
    //
    // Trade (T504): 0x005d8650 with a trade going hands the item to 0x005877b0,
    // below with the other windows.
    // A key, before any of the window branches below. Those read the container
    // as a worn bag - attachItemFromBag(bag - 1, ...) and sellItemInBag do -
    // and a key cannot be mailed, sold or banked in any case: the keyring is
    // the only place one can live, so using it is the only thing a right-click
    // can mean.
    if (bag == kKeyringContainer) {
        gh->useKeyringItem(slot - 1);
        return 0;
    }

    const int wireSlot = containerWireSlot(bag, slot);
    const uint8_t wireBag = containerWireBag(bag);

    if (gh->isMailComposeOpen()) {
        const bool attached = (bag == 0) ? gh->attachItemFromBackpack(slot - 1)
                                         : gh->attachItemFromBag(bag - 1, slot - 1);
        // Into the letter, the item's put-down (0x0056fff0 :13754).
        if (attached) playItemPutDownSound(L, itemSlot->item.itemId, itemSlot->item.wrapped);
        return 0;
    }

    // 0x005d8650 (005d0000.c:7061-7075): at an auctioneer with the Auctions
    // tab showing (SetAuctionsTabShowing, 0x00c0f3f5) the item goes into the
    // sell box - unless 0x0059d0b0 refuses it, said.
    if (gh->isAuctionHouseOpen() && gh->getAuctionActiveTab() == 2 && !isBankBagContainer(bag) &&
        bag != kBankContainer) {
        useIntoAuctionSellBox(gh, bag, slot, *itemSlot);
        return 0;
    }

    // depositItem sends CMSG_AUTOBANK_ITEM, so the server finds the first free
    // slot across the main bank and every purchased bank bag rather than this
    // choosing one.
    if (gh->isBankOpen()) {
        // Which way depends on which side the item is already on. A
        // right-click in a bank bag takes it out; anywhere else puts it in.
        const bool fromBank = isBankBagContainer(bag) || bag == kBankContainer;
        if (fromBank) gh->withdrawItem(wireBag, static_cast<uint8_t>(wireSlot));
        else          gh->depositItem(wireBag, static_cast<uint8_t>(wireSlot));
        return 0;
    }

    // A bank bag with the bank shut cannot be reached - CloseBankBagFrames
    // shuts all seven on BANKFRAME_CLOSED - and every branch past here reads
    // the container as a worn bag. Refusing is the honest answer to a state
    // that should not arise, and it is what kept the keyring out of them.
    if (isBankBagContainer(bag) || bag == kBankContainer) return 0;

    if (gh->isGuildBankOpen()) {
        gh->guildBankDepositFromInventory(wireBag, static_cast<uint8_t>(wireSlot));
        return 0;
    }

    // SellContainerItem is this client's own invention and FrameXML has never
    // heard of it, so the sell verbs sat behind a name nothing calls.
    // containerframe.lua has already returned early for the buyback tab and for
    // anything needing a price confirmation before it reaches here.
    if (gh->isVendorWindowOpen()) {
        if (bag == 0) gh->sellItemBySlot(slot - 1);
        else          gh->sellItemInBag(bag - 1, slot - 1);
        return 0;
    }

    // T504: with a trade going, 0x005d8650 first asks whether the partner has
    // an item in the slot that is not traded (its entry, 0xbfa5d8) and this
    // one enchants or unlocks (0x00707c60 for effects 0x35, 0x36, 0x9c,
    // 0x21): then it is used, with no target, so its spell waits for the
    // partner's item, and it stays locked (0x00586c00). Otherwise 0x005877b0
    // offers it: one not bound (0x00708520) goes into the first free of the
    // six own slots (none free: nothing); a bound one into the seventh while
    // it is free - a quest item (bonding 4) refused with ERR_TRADE_QUEST_ITEM;
    // then the bag refusals (setTradeItem).
    if (gh->isTradeOpen()) {
        auto* inv = gh->getInventoryHandler();
        const uint64_t itemGuid = containerSlotGuid(gh, bag, slot);
        if (inv && gh->getPeerTradeSlots()[6].itemId != 0 &&
            tradeEnchantingItem(gh, itemGuid, itemSlot->item.itemId)) {
            inv->setTradeEnchantItem(0);
            if (bag == 0) gh->useItemBySlot(slot - 1);
            else          gh->useItemInBag(bag - 1, slot - 1);
            inv->setTradeEnchantItem(itemGuid);
            return 0;
        }
        const auto& mine = gh->getMyTradeSlots();
        int tradeSlot = -1;
        if (!(inv ? inv->itemBound(itemGuid) : itemSlot->item.soulbound)) {
            for (int t = 0; t < 6 && tradeSlot < 0; ++t)
                if (!mine[static_cast<size_t>(t)].occupied) tradeSlot = t;
        } else if (itemSlot->item.bindType == 4) {
            gh->addUIError(game::interfaceString("ERR_TRADE_QUEST_ITEM", "You can't trade a quest item."));
            gh->playGameErrorSound("ERR_TRADE_QUEST_ITEM");
            return 0;
        } else if (!mine[6].occupied) {
            tradeSlot = 6;
        }
        if (tradeSlot >= 0) {
            // Offered, the item's put-down (0x005877b0 :5297) - not for a bag
            // the offer refuses.
            const bool refused = inv && inv->tradeBagRefusal(wireBag, static_cast<uint8_t>(wireSlot)) != nullptr;
            gh->setTradeItem(static_cast<uint8_t>(tradeSlot), wireBag, static_cast<uint8_t>(wireSlot));
            if (!refused) playItemPutDownSound(L, itemSlot->item.itemId, itemSlot->item.wrapped);
        }
        return 0;
    }

    // Something with an equip slot is equipped by a right-click, not used.
    // That is a different message - CMSG_AUTOEQUIP_ITEM rather than
    // CMSG_USE_ITEM - and this only ever sent the second, so right-clicking
    // gear in a bag did nothing at all. It holds for a trinket too: one in a
    // bag is equipped, and only one already worn is used.
    //
    // A lockbox and its kind have no equip slot, so they still open; a bag has
    // one, so it goes into a bag slot the way it should.
    //
    // Never a quest item, whatever INVTYPE it carries - and some carry one.
    // A right-click on one of those sent CMSG_AUTOEQUIP_ITEM and the realm
    // answered ERR_NOT_EQUIPPABLE, so the item could not be used at all and the
    // only sign of why was an error about equipping something nobody had asked
    // to equip. Class 12 is the quest item and there is no equipment in it.
    const bool equippable = info && info->valid && info->inventoryType != 0 &&
                            info->itemClass != game::ITEM_CLASS_QUEST;

    // An item that begins a quest offers it, and that is not a use at all.
    // AzerothCore starts an item quest from CMSG_QUESTGIVER_QUERY_QUEST naming
    // the *item's* guid - HandleQuestgiverQueryQuestOpcode accepts TYPEMASK_ITEM
    // - and does nothing with CMSG_USE_ITEM for one. This client's own bag
    // window checked it first for that reason and was the only caller, so with
    // the bags handed over a quest item answered a right-click with nothing at
    // all.
    if (itemSlot->item.startQuestId != 0) {
        const uint64_t itemGuid = containerSlotGuid(gh, bag, slot);
        if (itemGuid != 0) {
            gh->offerQuestFromItem(itemGuid, itemSlot->item.startQuestId);
            return 0;
        }
    }

    // Equipping and using ask the taint check; reading and opening do not
    // (0x005d8650: AutoEquipItem 0x006dfee0, UseItem 0x00708c20).
    if (!readable && !openable && !itemUseAllowed(L, gh, itemSlot->item.itemId, false))
        return 0;
    const auto unit = unitUsedOn(L, gh, 3);
    // Equipping wants the player in control or on a taxi, as the pickup does
    // (0x005d8650 before AutoEquipItem 0x006dfee0: 0x00bcfb8c or 0x100000).
    const bool handsFree = gh->playerHandsFree();

    // By slot rather than by item id: the id searches the bags for a match and
    // can find a different stack of the same thing than the one clicked.
    if (bag == 0) {
        const int idx = slot - 1;
        if (readable)         gh->readItemBySlot(idx);
        else if (equippable) { if (handsFree) gh->autoEquipItemBySlot(idx); }
        else if (openable)    gh->openItemBySlot(idx);
        else if (unit)        gh->useItemBySlot(idx, false, *unit);
    } else {
        if (readable)         gh->readItemInBag(bag - 1, slot - 1);
        else if (equippable) { if (handsFree) gh->autoEquipItemInBag(bag - 1, slot - 1); }
        else if (openable)    gh->openItemInBag(bag - 1, slot - 1);
        else if (unit)        gh->useItemInBag(bag - 1, slot - 1, false, *unit);
    }
    return 0;
}

// ── The auction panel's column sort ────────────────────────────────────────
//
// The server sends a list; the client sorts it. There is no re-query, which is
// why all four of these used to be no-ops and nothing looked obviously broken:
// the rows were there, just always in the order they arrived.
//
// What was missing was visible, though. AuctionFrame_OnClickSortColumn reads
// GetAuctionSort to decide whether a second click on the same header should
// reverse, and SortButton_UpdateArrow reads it to decide which header shows an
// arrow and which way it points. With nothing to read, no header ever showed
// an arrow and every click sorted the same way.
//
// FrameXML builds a sort as a *sequence*: SortAuctionClearSort, then one
// SortAuctionSetSort per column from least significant to most, then
// SortAuctionApplySort. GetAuctionSort(table, 1) asks for the primary, which
// is therefore the one set last.

namespace {

struct AuctionSortKey { std::string column; bool reverse = false; };

/// Per list - "list", "owner", "bidder" - because each tab sorts on its own.
std::unordered_map<std::string, std::vector<AuctionSortKey>>& auctionSortState() {
    static std::unordered_map<std::string, std::vector<AuctionSortKey>> s;
    return s;
}

/// The browse tab's ordering, as the wire wants it.
///
/// The columns FrameXML names and the ones the server sorts on are the same
/// set under different names, so this is the whole of the translation. Any
/// column with no counterpart is dropped rather than guessed at: the server
/// discards a search whose sort block it cannot read, so an invented id costs
/// the entire result rather than one column of ordering.
///
/// Order is reversed on the way out. FrameXML pushes keys least significant
/// first - GetAuctionSort(table, 1) is the one set *last* - and the server
/// walks its vector from the front, taking the first as primary.
std::vector<game::AuctionSortKey> wireAuctionSort(std::string_view which) {
    static const std::unordered_map<std::string, uint8_t> kColumns = {
        {"level",        0},   // AUCTION_SORT_MINLEVEL
        {"quality",      1},   // AUCTION_SORT_RARITY
        {"buyout",       2},   // AUCTION_SORT_BUYOUT
        {"duration",     3},   // AUCTION_SORT_TIMELEFT
        {"name",         5},   // AUCTION_SORT_ITEM
        {"minbidbuyout", 6},   // AUCTION_SORT_MINBIDBUY
        {"seller",       7},   // AUCTION_SORT_OWNER
        {"bid",          8},   // AUCTION_SORT_BID
        {"quantity",     9},   // AUCTION_SORT_STACK
    };
    const auto& keys = auctionSortState()[std::string(which)];
    std::vector<game::AuctionSortKey> out;
    out.reserve(keys.size());
    for (const auto& key : std::views::reverse(keys)) {
        auto found = kColumns.find(key.column);
        if (found == kColumns.end()) continue;
        out.push_back({found->second, key.reverse});
    }
    return out;
}

game::AuctionListResult* auctionListForSort(game::GameHandler* gh,
                                            std::string_view which) {
    if (!gh) return nullptr;
    if (which == "owner")  return &gh->auctionOwnerResultsRef();
    if (which == "bidder") return &gh->auctionBidderResultsRef();
    return &gh->auctionBrowseResultsRef();
}

/// Orders two rows on one column.
///
/// Every row gets a defined key, including one whose item template has not
/// arrived - it falls back to exactly what GetAuctionItemInfo displays for it
/// ("Item #1234", level 0, quality 1), so the order matches what is on screen.
///
/// That is not tidiness. The first version answered "cannot compare" for a row
/// with no template and let the caller treat the pair as equal, which makes
/// the comparator not a strict weak ordering: an unknown row is equivalent to
/// every known one, while the known ones order among themselves. std::sort and
/// std::stable_sort are undefined on such a comparator - not merely wrong.
bool auctionLess(game::GameHandler* gh, const std::string& column,
                 const game::AuctionEntry& a, const game::AuctionEntry& b) {
    if (column == "quantity") return a.stackCount < b.stackCount;
    if (column == "duration") return a.timeLeftMs < b.timeLeftMs;
    if (column == "bid") {
        // What the row shows: the running bid where there is one, the opening
        // price where there is not.
        const uint32_t av = a.currentBid ? a.currentBid : a.startBid;
        const uint32_t bv = b.currentBid ? b.currentBid : b.startBid;
        return av < bv;
    }
    if (column == "minbidbuyout") return a.buyoutPrice < b.buyoutPrice;
    if (column == "status") return a.bidderGuid < b.bidderGuid;
    if (column == "seller") return a.ownerGuid < b.ownerGuid;

    const auto* ia = gh ? gh->getItemInfo(a.itemEntry) : nullptr;
    const auto* ib = gh ? gh->getItemInfo(b.itemEntry) : nullptr;
    if (column == "name") {
        const std::string na = ia ? ia->name : "Item #" + std::to_string(a.itemEntry);
        const std::string nb = ib ? ib->name : "Item #" + std::to_string(b.itemEntry);
        return na < nb;
    }
    if (column == "level") {
        return (ia ? ia->requiredLevel : 0u) < (ib ? ib->requiredLevel : 0u);
    }
    if (column == "quality") {
        return (ia ? ia->quality : 1u) < (ib ? ib->quality : 1u);
    }
    // A column this does not know orders nothing, which is a valid ordering:
    // every row is equivalent, so a stable sort leaves the list alone.
    return false;
}

/// Re-sort a list by its keys, least significant first, each pass stable.
void applyAuctionSort(game::GameHandler* gh, const std::string& which) {
    auto* list = auctionListForSort(gh, which);
    if (!list) return;
    for (const auto& key : auctionSortState()[which]) {
        std::stable_sort(list->auctions.begin(), list->auctions.end(),
                         [&](const game::AuctionEntry& a, const game::AuctionEntry& b) {
            return key.reverse ? auctionLess(gh, key.column, b, a)
                               : auctionLess(gh, key.column, a, b);
        });
    }
}

/// The auction list a SortAuctionItems or IsAuctionSortReversed type names -
/// "owner", "bidder" or "list", in any case - or empty for any other.
std::string auctionSortList(const char* type) {
    std::string t = type ? type : "";
    toLowerInPlace(t);
    return (t == "owner" || t == "bidder" || t == "list") ? t : std::string();
}

/// A sort column as 0x0059a850 accepts it, folded to lower case, or empty.
std::string auctionSortColumn(const char* sort) {
    static constexpr const char* kColumns[] = {
        "quality", "level", "duration", "status", "bid", "name",
        "minbidbuyout", "seller", "buyoutthenbid", "quantity", "buyout",
    };
    std::string s = sort ? sort : "";
    toLowerInPlace(s);
    for (const char* c : kColumns) {
        if (s == c) return s;
    }
    return {};
}

}  // namespace

namespace {
/// ItemClass.dbc's and ItemSubClass.dbc's names, as the client has them
/// (localized): the class's name (field 3), and per class and subclass its
/// DisplayName (10) and VerboseName (27). Read once.
struct ItemClassNames {
    bool loaded = false;
    std::map<uint32_t, std::string> classes;
    std::map<std::pair<uint32_t, uint32_t>, std::pair<std::string, std::string>> subclasses;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> subclassDisplayFlags;   // field 5
};

const ItemClassNames& itemClassNames(game::GameHandler* gh) {
    static ItemClassNames t;
    if (t.loaded || !gh) return t;
    auto* am = gh->services().assetManager;
    if (!am || !am->isInitialized()) return t;
    t.loaded = true;
    if (auto dbc = am->loadDBCOptional("ItemClass.dbc"); dbc && dbc->isLoaded() && dbc->getFieldCount() > 3) {
        for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) t.classes[dbc->getUInt32(r, 0)] = dbc->getString(r, 3);
    }
    if (auto dbc = am->loadDBCOptional("ItemSubClass.dbc"); dbc && dbc->isLoaded() && dbc->getFieldCount() > 27) {
        for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) {
            t.subclasses[{dbc->getUInt32(r, 0), dbc->getUInt32(r, 1)}] = {dbc->getString(r, 10), dbc->getString(r, 27)};
            t.subclassDisplayFlags[{dbc->getUInt32(r, 0), dbc->getUInt32(r, 1)}] = dbc->getUInt32(r, 5);
        }
    }
    return t;
}
}  // namespace

namespace {
/// ItemSubClass.dbc's rows in record order, as the auction house walks them
/// (0x0059c480, 0x0059c590, 0x0059bcf0): ids, flags, display flags and the
/// listed name - VerboseName, else DisplayName. The built-in copy stands in
/// for a client without the file. Read once.
struct AuctionSubClassTable {
    bool loaded = false;
    std::deque<std::string> names;   // owns what rows[i].label points at
    std::vector<game::AuctionSubClassRow> rows;
};

const std::vector<game::AuctionSubClassRow>& auctionSubClassTable(game::GameHandler* gh) {
    static AuctionSubClassTable t;
    static const std::vector<game::AuctionSubClassRow> fallback(
        std::begin(game::kItemSubClassFallback), std::end(game::kItemSubClassFallback));
    if (t.loaded) return t.rows;
    auto* am = gh ? gh->services().assetManager : nullptr;
    if (!am || !am->isInitialized()) return fallback;
    t.loaded = true;
    auto dbc = am->loadDBCOptional("ItemSubClass.dbc");
    if (!dbc || !dbc->isLoaded() || dbc->getFieldCount() <= 27) {
        t.rows = fallback;
        return t.rows;
    }
    for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) {
        std::string name = dbc->getString(r, 27);
        if (name.empty()) name = dbc->getString(r, 10);
        t.names.push_back(std::move(name));
        t.rows.push_back({dbc->getUInt32(r, 0), dbc->getUInt32(r, 1), dbc->getUInt32(r, 4),
                          dbc->getUInt32(r, 5), t.names.back().c_str()});
    }
    return t.rows;
}

/// The subclass rows listed under a 1-based class index; empty for a class
/// that is not divided (Quest) or an index outside the twelve.
std::vector<const game::AuctionSubClassRow*> auctionListedSubClasses(game::GameHandler* gh, int classIndex) {
    const auto* cls = game::auctionClassAt(classIndex);
    if (!cls || !cls->hasSubClasses) return {};
    const auto& rows = auctionSubClassTable(gh);
    return game::auctionSubClassRows(rows.data(), rows.size(), cls->classId);
}
}  // namespace

/// GetItemInfo's class (0x00516c60): ItemClass's name; empty where unknown.
static std::string itemClassDisplayName(game::GameHandler* gh, uint32_t itemClass) {
    const auto& t = itemClassNames(gh);
    const auto it = t.classes.find(itemClass);
    return it != t.classes.end() ? it->second : std::string();
}

/// The subclass's name: GetItemInfo's is the VerboseName, or the DisplayName
/// without one ("Einhandstreitkolben"); the tooltip's type line uses the
/// DisplayName ("Streitkolben", 0x006277f0).
static std::string itemSubclassDisplayName(game::GameHandler* gh, uint32_t itemClass, uint32_t subClass, bool verbose) {
    const auto& t = itemClassNames(gh);
    const auto it = t.subclasses.find({itemClass, subClass});
    if (it == t.subclasses.end()) return {};
    if (verbose && !it->second.second.empty()) return it->second.second;
    return it->second.first;
}

std::string itemSubclassVerboseName(game::GameHandler* gh, uint32_t itemClass, uint32_t subClass) {
    return itemSubclassDisplayName(gh, itemClass, subClass, true);
}

/// ItemSubClass.dbc's display flags (field 5) for a class and subclass; zero
/// where the row is unknown.
static uint32_t itemSubclassDisplayFlags(game::GameHandler* gh, uint32_t itemClass, uint32_t subClass) {
    const auto& t = itemClassNames(gh);
    const auto it = t.subclassDisplayFlags.find({itemClass, subClass});
    return it != t.subclassDisplayFlags.end() ? it->second : 0u;
}

namespace {
/// ChrRaces' and ChrClasses' names, as the tooltip's restriction lines name
/// them (0x006277f0 reads the localized Name of each row; a race whose flag
/// 0x1 is set is not playable and never named). Read once; empty where the
/// layout does not say where the name is.
struct RestrictionNameTables {
    bool loaded = false;
    std::vector<game::ItemRestrictionName> races;
    std::vector<game::ItemRestrictionName> classes;
};

const RestrictionNameTables& restrictionNames(game::GameHandler* gh) {
    static RestrictionNameTables t;
    if (t.loaded || !gh) return t;
    auto* am = gh->services().assetManager;
    const auto* layouts = pipeline::getActiveDBCLayout();
    if (!am || !am->isInitialized() || !layouts) return t;
    t.loaded = true;
    auto read = [&](const char* file, const char* layoutName, bool raceFlags,
                    std::vector<game::ItemRestrictionName>& out) {
        const auto* layout = layouts->getLayout(layoutName);
        if (!layout) return;
        const uint32_t idF = layout->tryField("ID");
        const uint32_t nameF = layout->tryField("Name");
        const uint32_t flagsF = raceFlags ? layout->tryField("Flags") : 0xFFFFFFFFu;
        if (idF == 0xFFFFFFFFu || nameF == 0xFFFFFFFFu) return;
        auto dbc = am->loadDBCOptional(file);
        if (!dbc || !dbc->isLoaded() || nameF >= dbc->getFieldCount()) return;
        for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) {
            game::ItemRestrictionName n;
            n.id = dbc->getUInt32(r, idF);
            n.name = dbc->getString(r, nameF);
            n.playable = flagsF == 0xFFFFFFFFu || (dbc->getUInt32(r, flagsF) & 1u) == 0;
            out.push_back(std::move(n));
        }
    };
    read("ChrRaces.dbc", "ChrRaces", true, t.races);
    read("ChrClasses.dbc", "ChrClasses", false, t.classes);
    return t;
}

/// ScalingStatDistribution.dbc's MaxLevel (+0x54) by id, the top of an
/// heirloom's level range (0x006277f0, 0x0061e740). Read once; zero for an id
/// the file does not have, or where the layout does not say where it is.
uint32_t scalingStatMaxLevel(game::GameHandler* gh, uint32_t ssdId) {
    static std::unordered_map<uint32_t, uint32_t> maxLevel;
    static bool loaded = false;
    if (!loaded && gh) {
        auto* am = gh->services().assetManager;
        const auto* layouts = pipeline::getActiveDBCLayout();
        if (am && am->isInitialized() && layouts) {
            loaded = true;
            if (const auto* layout = layouts->getLayout("ScalingStatDistribution")) {
                const uint32_t idF = layout->tryField("ID");
                const uint32_t maxF = layout->tryField("MaxLevel");
                auto dbc = am->loadDBCOptional("ScalingStatDistribution.dbc");
                if (dbc && dbc->isLoaded() && idF != 0xFFFFFFFFu && maxF != 0xFFFFFFFFu &&
                    maxF < dbc->getFieldCount()) {
                    for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) {
                        maxLevel[dbc->getUInt32(r, idF)] = dbc->getUInt32(r, maxF);
                    }
                }
            }
        }
    }
    const auto it = maxLevel.find(ssdId);
    return it != maxLevel.end() ? it->second : 0u;
}

void pushStringList(lua_State* L, const std::vector<std::string>& v) {
    lua_newtable(L);
    for (size_t i = 0; i < v.size(); ++i) {
        lua_pushstring(L, v[i].c_str());
        lua_rawseti(L, -2, static_cast<int>(i) + 1);
    }
}

/// What the item asks of the player and whether it is met, into the tooltip
/// data at the top of the stack (the red lines, 0x006277f0).
void pushItemRequirements(lua_State* L, game::GameHandler* gh, const game::ItemQueryResponseData& info) {
    const game::ItemRequirementVerdict v = gh->judgeItemRequirements(info);
    auto flag = [&](const char* key, bool b) { lua_pushboolean(L, b ? 1 : 0); lua_setfield(L, -2, key); };
    flag("subclassOk", v.subclassOk);
    flag("offHandOk", v.offHandOk);
    flag("levelOk", v.levelOk);
    flag("usable", v.usable());

    const auto& names = restrictionNames(gh);
    const game::ItemRestrictionLines lines = game::itemRestrictionLines(
        info.allowableClass, info.allowableRace, gh->getPlayerRace(), gh->getPlayerClass(), names.races,
        names.classes);
    if (lines.hasOnly) {
        lua_pushstring(L, lines.onlyNames.c_str());
        lua_setfield(L, -2, "raceClassOnly");
        flag("raceClassOnlyOk", lines.onlyOk);
    }
    if (!lines.races.empty()) {
        pushStringList(L, lines.races);
        lua_setfield(L, -2, "races");
        flag("racesOk", lines.racesOk);
    }
    if (!lines.classes.empty()) {
        pushStringList(L, lines.classes);
        lua_setfield(L, -2, "classes");
        flag("classesOk", lines.classesOk);
    }
    // The skill: "Requires %s (%d)", or "Requires %s" without a rank; not
    // for an item that only says it can be prospected or milled.
    if (info.requiredSkill != 0 &&
        (info.itemFlags & (game::kItemFlagProspectable | game::kItemFlagMillable)) == 0) {
        const std::string& skill = gh->getSkillName(info.requiredSkill);
        lua_pushstring(L, skill.empty() ? "UNKNOWN" : skill.c_str());
        lua_setfield(L, -2, "requiredSkillName");
        lua_pushnumber(L, info.requiredSkillRank);
        lua_setfield(L, -2, "requiredSkillRank");
        flag("skillOk", v.skillOk);
    } else if (info.requiredSkill != 0) {
        // One that can be prospected or milled says so in the skill line's
        // place - ITEM_PROSPECTABLE, else ITEM_MILLABLE - and only to a
        // player with the skill at all; white once the rank is reached, red
        // short of it (0x0062b2a0).
        const auto& skills = gh->getPlayerSkills();
        const auto known = skills.find(info.requiredSkill);
        const int have = known != skills.end() && known->second.value != 0 ? known->second.effectiveValue() : 0;
        if (const char* key = game::item_tooltip::processKey(info.itemFlags); key && have >= 1) {
            lua_pushstring(L, key);
            lua_setfield(L, -2, "processKey");
            flag("processOk", have >= static_cast<int>(info.requiredSkillRank));
        }
    }
    // A recipe whose spell is already known: "Already known" in red, after the
    // skill line and before the required spell (0x006277f0).
    if (gh->itemSpellAlreadyKnown(info)) flag("spellKnown", true);
    if (info.requiredSpell != 0) {
        const std::string& spell = gh->getSpellName(info.requiredSpell);
        if (!spell.empty()) {
            lua_pushstring(L, spell.c_str());
            lua_setfield(L, -2, "requiredSpellName");
            flag("spellOk", v.spellOk);
        }
    }
    if (info.requiredReputationFaction != 0) {
        const std::string& faction = gh->getFactionNamePublic(info.requiredReputationFaction);
        lua_pushstring(L, faction.empty() ? "UNKNOWN" : faction.c_str());
        lua_setfield(L, -2, "requiredFactionName");
        // FACTION_STANDING_LABEL<rank + 1>
        lua_pushnumber(L, (info.requiredReputationRank < 8 ? info.requiredReputationRank : 7) + 1);
        lua_setfield(L, -2, "requiredFactionStanding");
        flag("reputationOk", v.reputationOk);
    }
}
}  // namespace

// _GetItemTooltipData(itemId) → table with armor, bind, stats, damage, description
// Returns a Lua table with detailed item info for tooltip building
// _WoweeContainerItemInstance(bag, slot) - what one held item is beside its
// template, for the item tooltip (_WoweePopulateItemTooltip's `inst`). nil
// for an empty slot. The same table every other held item's tooltip gets: it
// gave the soulbound flag, the durability, the gems and the price alone, so a
// clam in the bags never said <Right Click to Open>, a letter never
// <Right Click to Read>, and no bag item named its maker or its charges left.
static int lua_WoweeContainerItemInstance(lua_State* L) {
    auto* gh = getGameHandler(L);
    const int bag = static_cast<int>(luaL_optnumber(L, 1, -1));
    const int slot = static_cast<int>(luaL_optnumber(L, 2, 0));
    const game::ItemSlot* s = gh ? containerItemSlot(gh->getInventory(), bag, slot) : nullptr;
    if (!s || s->empty()) { lua_pushnil(L); return 1; }
    pushTooltipItemInstance(L, gh, s->item, s->item.itemId);
    // What is left of its cooldown, which the tooltip of a container's item
    // says alone (0x0062f420 -> +0x47c).
    const auto cooldown = gh->itemCooldown(s->item.itemId);
    if (cooldown.enabled && cooldown.start != 0 && cooldown.duration != 0) {
        const int64_t left = static_cast<int64_t>(cooldown.start) + static_cast<int64_t>(cooldown.duration) -
                             static_cast<int64_t>(std::llround(luaGetTimeNow() * 1000.0));
        if (left > 0) {
            lua_pushnumber(L, static_cast<lua_Number>(left));
            lua_setfield(L, -2, "cooldownLeft");
        }
    }
    return 1;
}

/// A DBC the item tooltip reads a row of, loaded; null where there is none.
static std::shared_ptr<pipeline::DBCFile> tooltipDbc(game::GameHandler* gh, const char* name) {
    auto* am = gh ? gh->services().assetManager : nullptr;
    if (!am || !am->isInitialized()) return nullptr;
    auto file = am->loadDBCOptional(name);
    return file && file->isLoaded() ? file : nullptr;
}

/// One ItemSet.dbc row: the set's name, its seventeen item ids, its eight
/// bonuses and the thresholds they come at, and the skill it may ask for
/// (WotLK: Name 1, Item 18-34, Spell 35-42, Threshold 43-50, skill 51-52).
struct ItemSetRow {
    std::string name;
    std::array<uint32_t, 17> items{};
    std::array<uint32_t, 8> spells{};
    std::array<uint32_t, 8> thresholds{};
    uint32_t skill = 0;
    uint32_t skillRank = 0;
};

static const ItemSetRow* itemSetRow(game::GameHandler* gh, uint32_t setId) {
    static std::unordered_map<uint32_t, ItemSetRow> rows;
    static bool loaded = false;
    if (!loaded && gh) {
        auto* am = gh->services().assetManager;
        const auto* layouts = pipeline::getActiveDBCLayout();
        const auto* l = layouts ? layouts->getLayout("ItemSet") : nullptr;
        if (am && am->isInitialized() && l) {
            loaded = true;
            if (auto dbc = am->loadDBC("ItemSet.dbc"); dbc && dbc->isLoaded()) {
                const auto col = [&](const std::string& k) { return l->tryField(k); };
                for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) {
                    const uint32_t id = dbc->getUInt32(r, col("ID"));
                    if (id == 0) continue;
                    ItemSetRow row;
                    row.name = dbc->getString(r, col("Name"));
                    for (size_t i = 0; i < row.items.size(); ++i)
                        row.items[i] = dbc->getUInt32(r, col("Item" + std::to_string(i)));
                    for (size_t i = 0; i < row.spells.size(); ++i) {
                        row.spells[i] = dbc->getUInt32(r, col("Spell" + std::to_string(i)));
                        row.thresholds[i] = dbc->getUInt32(r, col("Threshold" + std::to_string(i)));
                    }
                    row.skill = dbc->getUInt32(r, col("RequiredSkill"));
                    row.skillRank = dbc->getUInt32(r, col("RequiredSkillRank"));
                    rows[id] = std::move(row);
                }
            }
        }
    }
    const auto it = rows.find(setId);
    return it == rows.end() ? nullptr : &it->second;
}

std::vector<uint32_t> missingSetPieces(game::GameHandler* gh, uint32_t itemId) {
    std::vector<uint32_t> missing;
    const auto* info = gh ? gh->getItemInfo(itemId) : nullptr;
    const ItemSetRow* set = info && info->valid && info->itemSetId != 0 ? itemSetRow(gh, info->itemSetId) : nullptr;
    if (!set) return missing;
    // The pieces the item-name cache has no record of (0x0067c3e0).
    for (const uint32_t item : set->items)
        if (item != 0 && !gh->getItemNameRecord(item)) missing.push_back(item);
    return missing;
}

std::optional<ItemPlace> placeOfItem(game::GameHandler* gh, uint64_t guid) {
    if (!gh || guid == 0) return std::nullopt;
    const auto& inv = gh->getInventory();
    const auto is = [guid](const game::ItemSlot& slot) { return !slot.empty() && slot.item.guid == guid; };
    for (int i = 0; i < inv.getBackpackSize(); ++i)
        if (const auto& slot = inv.getBackpackSlot(i); is(slot))
            return ItemPlace{.item = &slot.item, .bag = 0, .slot = i + 1, .worn = false};
    for (int bag = 0; bag < game::Inventory::NUM_BAG_SLOTS; ++bag)
        for (int i = 0; i < inv.getBagSize(bag); ++i)
            if (const auto& slot = inv.getBagSlot(bag, i); is(slot))
                return ItemPlace{.item = &slot.item, .bag = bag + 1, .slot = i + 1, .worn = false};
    for (int i = 0; i < static_cast<int>(game::EquipSlot::NUM_SLOTS); ++i)
        if (const auto& slot = inv.getEquipSlot(static_cast<game::EquipSlot>(i)); is(slot))
            return ItemPlace{.item = &slot.item, .bag = -1, .slot = i + 1, .worn = true};
    return std::nullopt;
}

const game::ItemDef* heldItem(game::GameHandler* gh, uint64_t guid) {
    const auto place = placeOfItem(gh, guid);
    return place ? place->item : nullptr;
}

/// The item set block of an item's tooltip (0x006277f0): the set's name with
/// how many of its pieces the player wears out of how many there are, the
/// skill it may require, each piece by name - lit when worn, grey when not -
/// and its bonuses by threshold, green once reached and grey with the
/// threshold in front until then.
static void pushItemSet(lua_State* L, game::GameHandler* gh, uint32_t setId) {
    const ItemSetRow* set = itemSetRow(gh, setId);
    if (!set || set->name.empty()) return;
    const auto& inv = gh->getInventory();
    std::vector<uint32_t> worn;
    uint32_t count = 0;
    for (int s = 0; s < 19; ++s) {
        const auto& slot = inv.getEquipSlot(static_cast<game::EquipSlot>(s));
        if (slot.empty()) continue;
        worn.push_back(slot.item.itemId);
        if (const auto* w = gh->getItemInfo(slot.item.itemId); w && w->valid && w->itemSetId == setId) ++count;
    }
    // Out of how many: each slot once (0x0062ba00, item_tooltip_rules.hpp),
    // of the pieces the item-name cache holds - the others are asked for
    // with the tooltip's callback and count once they come (0x0067c3e0 with
    // 0x00626650), never through the item cache.
    std::vector<uint32_t> slots;
    for (const uint32_t item : set->items) {
        const auto* p = item != 0 ? gh->getItemNameRecord(item) : nullptr;
        if (item != 0 && !p) gh->queryItemName(item);
        slots.push_back(p ? p->inventoryType : 0u);
    }
    const uint32_t total = game::item_tooltip::setPieceTotal(slots);
    // Its bonuses are all grey while the skill it asks for is short
    // (0x006dc550).
    bool setSkillOk = true;

    lua_newtable(L);
    lua_pushstring(L, set->name.c_str());
    lua_setfield(L, -2, "name");
    lua_pushnumber(L, count);
    lua_setfield(L, -2, "count");
    lua_pushnumber(L, total);
    lua_setfield(L, -2, "total");
    if (set->skill != 0) {
        const std::string& skill = gh->getSkillLineName(set->skill);
        lua_pushstring(L, skill.empty() ? "UNKNOWN" : skill.c_str());
        lua_setfield(L, -2, "skillName");
        if (set->skillRank != 0) {
            lua_pushnumber(L, set->skillRank);
            lua_setfield(L, -2, "skillRank");
        }
        const auto& skills = gh->getPlayerSkills();
        const auto known = skills.find(set->skill);
        const bool ok = known != skills.end() && known->second.effectiveValue() >= set->skillRank;
        setSkillOk = ok;
        lua_pushboolean(L, ok ? 1 : 0);
        lua_setfield(L, -2, "skillOk");
    }
    lua_newtable(L);
    int pieces = 0;
    for (const uint32_t item : set->items) {
        if (item == 0) continue;
        // A worn piece by the item cache's name, any other by the item-name
        // cache's, asking neither (0x0067ca30 / 0x0067c3e0 with no callback).
        const bool on = std::find(worn.begin(), worn.end(), item) != worn.end();
        const std::string* name = nullptr;
        if (on) {
            if (const auto* info = gh->getItemInfo(item); info && info->valid) name = &info->name;
        } else if (const auto* record = gh->getItemNameRecord(item)) {
            name = &record->name;
        }
        if (!name) continue;
        lua_newtable(L);
        lua_pushstring(L, name->c_str());
        lua_setfield(L, -2, "name");
        lua_pushboolean(L, on ? 1 : 0);
        lua_setfield(L, -2, "equipped");
        lua_rawseti(L, -2, ++pieces);
    }
    lua_setfield(L, -2, "pieces");
    // By threshold, then by place (0x0061a600).
    std::array<size_t, 8> order{};
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return set->thresholds[a] < set->thresholds[b];
    });
    lua_newtable(L);
    int bonuses = 0;
    for (const size_t i : order) {
        if (set->spells[i] == 0) continue;
        const std::string text = gh->formatSpellDescription(set->spells[i], gh->getSpellDescription(set->spells[i]));
        if (text.empty()) continue;
        lua_newtable(L);
        lua_pushstring(L, text.c_str());
        lua_setfield(L, -2, "text");
        lua_pushnumber(L, set->thresholds[i]);
        lua_setfield(L, -2, "threshold");
        lua_pushboolean(L, setSkillOk && count >= set->thresholds[i] ? 1 : 0);
        lua_setfield(L, -2, "active");
        lua_rawseti(L, -2, ++bonuses);
    }
    lua_setfield(L, -2, "bonuses");
    lua_setfield(L, -2, "itemSet");
}

static int lua_GetItemTooltipData(lua_State* L) {
    auto* gh = getGameHandler(L);
    uint32_t itemId = static_cast<uint32_t>(luaL_checknumber(L, 1));
    if (!gh || itemId == 0) { return luaReturnNil(L); }
    const auto* info = gh->getItemInfo(itemId);
    if (!info) {
        // Same miss, same request - this is the path a tooltip takes for its
        // stats, and it was the one leaving rings reading "Miscellaneous".
        gh->queryItemInfo(itemId, 0);
        return luaReturnNil(L);
    }

    lua_newtable(L);
    // How many slots a bag has, which is the whole of what its tooltip says
    // about it. The real client prints CONTAINER_SLOTS - "%d Slot %s" - from
    // its own tooltip builder, and this one had no way to reach the number, so
    // every bag in the game described itself as "Container" and nothing else.
    if (info->containerSlots > 0) {
        lua_pushnumber(L, info->containerSlots);
        lua_setfield(L, -2, "containerSlots");
    }
    // The uniqueness line (0x006277f0, item_tooltip_rules.hpp): its key,
    // and what the key takes - MaxCount, or the ItemLimitCategory's name and
    // quantity (Name 1, Quantity 18, Flags 19).
    {
        bool hasCategory = false;
        uint32_t categoryFlags = 0;
        std::string categoryName;
        int32_t categoryQuantity = 0;
        if (info->itemLimitCategory != 0) {
            if (auto f = tooltipDbc(gh, "ItemLimitCategory.dbc"); f && f->getFieldCount() > 19) {
                if (const int32_t r = f->findRecordById(info->itemLimitCategory); r >= 0) {
                    hasCategory = true;
                    categoryName = f->getString(static_cast<uint32_t>(r), 1);
                    categoryQuantity = f->getInt32(static_cast<uint32_t>(r), 18);
                    categoryFlags = f->getUInt32(static_cast<uint32_t>(r), 19);
                }
            }
        }
        const auto u = game::item_tooltip::uniqueLine(info->itemClass, info->itemFlags, info->maxCount, hasCategory,
                                                      categoryFlags);
        if (u.key) {
            lua_pushstring(L, u.key);
            lua_setfield(L, -2, "uniqueKey");
            if (u.count) {
                lua_pushnumber(L, info->maxCount);
                lua_setfield(L, -2, "uniqueCount");
            } else if (u.category) {
                lua_pushstring(L, categoryName.c_str());
                lua_setfield(L, -2, "uniqueName");
                lua_pushnumber(L, categoryQuantity);
                lua_setfield(L, -2, "uniqueCount");
            }
        }
    }
    if (info->itemFlags & 0x8) { lua_pushboolean(L, 1); lua_setfield(L, -2, "isHeroic"); }
    // A glyph's kind under its name, in place of the type line (0x006277f0
    // at 0x006286f0): for each of its spells' APPLY_GLYPH effects, the
    // GlyphProperties row's TypeFlags - MAJOR_GLYPH for zero, MINOR_GLYPH else.
    if (info->itemClass == 16) {
        gh->loadSpellNameCache();
        const auto& spells = gh->spellNameCacheRef();
        auto glyphs = tooltipDbc(gh, "GlyphProperties.dbc");
        lua_newtable(L);
        int n = 0;
        for (const auto& sp : info->spells) {
            const auto it = spells.find(sp.spellId);
            if (sp.spellId == 0 || it == spells.end() || !glyphs || glyphs->getFieldCount() < 3) continue;
            for (int e = 0; e < 3; ++e) {
                if (it->second.effectIds[e] != game::item_tooltip::kSpellEffectApplyGlyph) continue;
                const int32_t r = glyphs->findRecordById(it->second.effectMiscValues[e]);
                if (r < 0) continue;
                lua_pushstring(L, game::item_tooltip::glyphKey(glyphs->getUInt32(static_cast<uint32_t>(r), 2)));
                lua_rawseti(L, -2, ++n);
            }
        }
        if (n > 0) lua_setfield(L, -2, "glyphLines");
        else lua_pop(L, 1);
    }
    // Bind type
    lua_pushnumber(L, info->bindType);
    lua_setfield(L, -2, "bindType");
    // Bound to the account (item flag 0x8000000), an heirloom: its bind line
    // is ITEM_BIND_TO_ACCOUNT, and ITEM_ACCOUNTBOUND once bound (0x006277f0).
    if (info->itemFlags & 0x8000000u) { lua_pushboolean(L, 1); lua_setfield(L, -2, "accountBound"); }
    lua_pushnumber(L, info->itemClass);
    lua_setfield(L, -2, "itemClass");
    // Armor
    lua_pushnumber(L, info->armor);
    lua_setfield(L, -2, "armor");
    // Damage
    lua_pushnumber(L, info->damageMin);
    lua_setfield(L, -2, "damageMin");
    lua_pushnumber(L, info->damageMax);
    lua_setfield(L, -2, "damageMax");
    lua_pushnumber(L, info->delayMs);
    lua_setfield(L, -2, "speed");
    // Both damage entries as sent - minimum, maximum and school - which the
    // tooltip says one line each (0x006277f0), and the shield's block.
    lua_newtable(L);
    int damageEntries = 0;
    for (const auto& d : info->damages) {
        lua_newtable(L);
        lua_pushnumber(L, d.min);
        lua_setfield(L, -2, "min");
        lua_pushnumber(L, d.max);
        lua_setfield(L, -2, "max");
        lua_pushnumber(L, d.type);
        lua_setfield(L, -2, "school");
        lua_rawseti(L, -2, ++damageEntries);
    }
    lua_setfield(L, -2, "damages");
    if (info->block > 0) {
        lua_pushnumber(L, info->block);
        lua_setfield(L, -2, "block");
    }
    // Armour beyond the base (ArmorDamageModifier above zero): its line is
    // green (0x006277f0).
    if (info->armorDamageModifier > 0.0f) {
        lua_pushboolean(L, 1);
        lua_setfield(L, -2, "armorBonus");
    }
    // The holiday it is for, as a requirement in white: Holidays.dbc's
    // HolidayNameID (49), HolidayNames.dbc's name (0x005b9430).
    if (info->holidayId != 0) {
        auto holidays = tooltipDbc(gh, "Holidays.dbc");
        auto names = tooltipDbc(gh, "HolidayNames.dbc");
        const int32_t r = holidays && holidays->getFieldCount() > 49 ? holidays->findRecordById(info->holidayId) : -1;
        const int32_t n = r >= 0 && names ? names->findRecordById(holidays->getUInt32(static_cast<uint32_t>(r), 49)) : -1;
        if (n >= 0) {
            const std::string name = names->getString(static_cast<uint32_t>(n), 1);
            if (!name.empty()) {
                lua_pushstring(L, name.c_str());
                lua_setfield(L, -2, "holidayName");
            }
        }
    }
    // Where it works, if only somewhere: the zone (AreaTable) and the
    // instance (Map) it is limited to, by name.
    if (info->limitArea != 0) {
        const std::string area = gh->getAreaName(info->limitArea);
        if (!area.empty()) { lua_pushstring(L, area.c_str()); lua_setfield(L, -2, "limitArea"); }
    }
    if (info->limitMap != 0) {
        const std::string map = gh->getMapName(info->limitMap);
        if (!map.empty()) { lua_pushstring(L, map.c_str()); lua_setfield(L, -2, "limitMap"); }
    }
    // A lock (LockID): whether one of the player's spells opens its kind,
    // that spell's value and what the lock wants - the colour of the
    // LOCKED line - and whether it is encrypted (0x007086b0).
    if (info->lockId != 0) {
        if (const auto lock = gh->itemLockShown(info->lockId, static_cast<int32_t>(info->itemLevel))) {
            lua_newtable(L);
            lua_pushboolean(L, lock->hasSpell ? 1 : 0);
            lua_setfield(L, -2, "hasSpell");
            lua_pushboolean(L, lock->encrypted ? 1 : 0);
            lua_setfield(L, -2, "encrypted");
            lua_pushnumber(L, lock->value);
            lua_setfield(L, -2, "value");
            lua_pushnumber(L, lock->required);
            lua_setfield(L, -2, "required");
            lua_setfield(L, -2, "lock");
        }
    }
    // Conjured (flag 0x2): ITEM_CONJURED.
    if ((info->itemFlags & 0x2u) != 0) {
        lua_pushboolean(L, 1);
        lua_setfield(L, -2, "conjured");
    }
    if ((info->itemFlags & 0x2000u) != 0) {
        lua_pushboolean(L, 1);
        lua_setfield(L, -2, "signable");
    }
    if (info->randomEnchant) {
        lua_pushboolean(L, 1);
        lua_setfield(L, -2, "randomEnchant");
    }
    if (info->itemDuration > 0) {
        lua_pushnumber(L, info->itemDuration);
        lua_setfield(L, -2, "duration");
    }
    // A druid sees what a weapon is worth in a feral form (0x0061a8f0): for
    // a one-hand, two-hand, main or off hand weapon (inventory types whose
    // mask at 0x00a2d288 has 0x8000) of more than 54.81 damage per second,
    // (DPS - 54.81) x 14, rounded - FERAL_DRUID_ITEM_AP.
    constexpr uint8_t kClassDruid = 11;
    if (gh->getPlayerClass() == kClassDruid && info->itemClass == 2 && info->delayMs > 0) {
        const uint32_t inv = info->inventoryType;
        if (inv == 13 || inv == 17 || inv == 21 || inv == 22) {
            float total = 0.0f;
            for (const auto& d : info->damages) total += (d.min + d.max) * 0.5f;
            const float dps = total / (static_cast<float>(info->delayMs) * 0.001f);
            if (dps > 54.81f) {
                const int ap = static_cast<int>(std::floor((dps - 54.81f) * 14.0f + 0.5f));
                if (ap > 0) {
                    lua_pushnumber(L, ap);
                    lua_setfield(L, -2, "feralAttackPower");
                }
            }
        }
    }
    // Primary stats
    if (info->stamina != 0) { lua_pushnumber(L, info->stamina); lua_setfield(L, -2, "stamina"); }
    if (info->strength != 0) { lua_pushnumber(L, info->strength); lua_setfield(L, -2, "strength"); }
    if (info->agility != 0) { lua_pushnumber(L, info->agility); lua_setfield(L, -2, "agility"); }
    if (info->intellect != 0) { lua_pushnumber(L, info->intellect); lua_setfield(L, -2, "intellect"); }
    if (info->spirit != 0) { lua_pushnumber(L, info->spirit); lua_setfield(L, -2, "spirit"); }
    // Description
    if (!info->description.empty()) {
        lua_pushstring(L, info->description.c_str());
        lua_setfield(L, -2, "description");
    }
    // Required level
    lua_pushnumber(L, info->requiredLevel);
    lua_setfield(L, -2, "requiredLevel");
    // An item that scales with its wearer (ScalingStatValue set, with its
    // ScalingStatDistribution row): "Requires level %d to %d (%d)" in place
    // of the plain level - the required level, the row's MaxLevel and the
    // level it is shown at, which is the player's held between the two
    // (0x0061e740); red below the range or above it (0x006277f0).
    // The stats as the tooltip shows them, in the item's order: the
    // template's pairs as sent, or an heirloom's at its level.
    std::vector<std::pair<uint32_t, int32_t>> stats;
    for (const auto& st : info->statPairs) stats.emplace_back(st.statType, st.statValue);
    if (info->statPairs.empty()) {
        // A parser that keeps no pairs (vanilla, TBC): the five, then the rest.
        stats = {{3, info->agility}, {4, info->strength}, {5, info->intellect}, {6, info->spirit}, {7, info->stamina}};
        for (const auto& es : info->extraStats) stats.emplace_back(es.statType, es.statValue);
    }
    int32_t heirloomSpellPower = 0;
    if (info->scalingStatValue != 0) {
        const uint32_t ssdMax = scalingStatMaxLevel(gh, info->scalingStatDistribution);
        const int req = static_cast<int>(info->requiredLevel);
        // The third shopping tooltip at a merchant (0x00631850 offset 3 ->
        // 0x006277f0 with its 15th argument 1): 0x0061e740 takes level 1 in
        // place of the player's, so the item shows at its lowest level.
        lua_getglobal(L, "__WoweeTooltipAtMerchantLevel");
        const bool atMerchant = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        const int player = atMerchant ? 1 : static_cast<int>(gh->getPlayerLevel());
        int shown = player;
        if (ssdMax != 0) {
            const int top = static_cast<int>(ssdMax);
            shown = player < req ? req : player;
            if (shown > top) shown = top;
            lua_pushnumber(L, top);
            lua_setfield(L, -2, "levelRangeMax");
            lua_pushnumber(L, shown < 1 ? 1 : shown);
            lua_setfield(L, -2, "levelRangeCurrent");
            lua_pushboolean(L, (player >= req && player <= top) ? 1 : 0);
            lua_setfield(L, -2, "levelRangeOk");
        }
        if (shown < 1) shown = 1;
        // The numbers at that level (0x006277f0 with ScalingStatValues row
        // level - 1 and the ScalingStatDistribution row): the damage, the
        // armour, the stats and the spell power; heirloom_scaling.hpp.
        namespace hl = game::heirloom;
        const uint32_t ssv = info->scalingStatValue;
        std::array<int32_t, hl::kScalingStatValuesColumns> row{};
        bool haveRow = false;
        if (auto values = tooltipDbc(gh, "ScalingStatValues.dbc");
            values && values->getFieldCount() >= row.size() &&
            static_cast<uint32_t>(shown) <= values->getRecordCount()) {
            for (size_t c = 0; c < row.size(); ++c)
                row[c] = values->getInt32(static_cast<uint32_t>(shown - 1), static_cast<uint32_t>(c));
            haveRow = true;
        }
        auto dist = tooltipDbc(gh, "ScalingStatDistribution.dbc");
        const int32_t distRow =
            dist && dist->getFieldCount() > 21 ? dist->findRecordById(info->scalingStatDistribution) : -1;
        if (haveRow && hl::scalesDamage(ssv)) {
            float lo = 0.0f, hi = 0.0f;
            hl::damage(row.data(), row.size(), ssv, info->delayMs, lo, hi);
            lua_newtable(L);
            lua_pushnumber(L, std::nearbyint(lo));
            lua_setfield(L, -2, "lo");
            lua_pushnumber(L, std::nearbyint(hi));
            lua_setfield(L, -2, "hi");
            const float swing = static_cast<float>(info->delayMs) * 0.001f;
            lua_pushnumber(L, swing > 0.0f ? (lo + hi) * 0.5f / swing : 0.0f);
            lua_setfield(L, -2, "dps");
            lua_setfield(L, -2, "scaledDamage");
        }
        if (hl::scalesArmour(ssv)) {
            lua_pushnumber(L, haveRow ? hl::armour(row.data(), row.size(), ssv) : 0);
            lua_setfield(L, -2, "scaledArmor");
        }
        stats.clear();
        if (distRow >= 0) {
            const int32_t budget = haveRow ? hl::statBudget(row.data(), row.size(), ssv) : 0;
            for (uint32_t k = 0; k < 10; ++k) {
                const int32_t stat = dist->getInt32(static_cast<uint32_t>(distRow), 1 + k);
                const int32_t mod = dist->getInt32(static_cast<uint32_t>(distRow), 11 + k);
                if (mod != 0) stats.emplace_back(static_cast<uint32_t>(stat), hl::scaledStat(mod, budget));
            }
        }
        if (haveRow) heirloomSpellPower = hl::spellPower(row.data(), row.size(), ssv);
    }
    pushItemRequirements(L, gh, *info);
    // The type line's name: the subclass's DisplayName (0x006277f0) - as
    // subclassName always (a bag's slot line names it), and as typeSubclass
    // only where the type line shows it: not for a row whose display flag
    // 0x1 is set (junk, cloth, potions, recipes - every one of them would
    // otherwise name its kind), and not for a cloak.
    {
        std::string sub = itemSubclassDisplayName(gh, info->itemClass, info->subClass, false);
        const bool known = !sub.empty();
        if (sub.empty()) sub = info->subclassName;
        if (!sub.empty()) {
            lua_pushstring(L, sub.c_str());
            lua_setfield(L, -2, "subclassName");
            constexpr uint32_t kHideOnTooltip = 0x1, kInvTypeCloak = 16;
            const uint32_t flags = known ? itemSubclassDisplayFlags(gh, info->itemClass, info->subClass) : 0;
            if ((flags & kHideOnTooltip) == 0 && info->inventoryType != kInvTypeCloak) {
                lua_pushstring(L, sub.c_str());
                lua_setfield(L, -2, "typeSubclass");
            }
        }
    }
    // Whether the item level line may show (0x0062b1ad).
    if (game::item_tooltip::showsItemLevel(info->itemClass)) {
        lua_pushboolean(L, 1);
        lua_setfield(L, -2, "showItemLevel");
    }
    pushGemItemProperty(L, gh, *info);
    // The stat and resistance lines, in the client's order and words
    // (item_stat_text.hpp): white primaries, green "Equip:" ratings.
    {
        auto lines = game::itemStatLines(stats, game::interfaceString);
        // An heirloom's spell power, after its other green lines and worded
        // with the figure alone (0x006277f0).
        if (heirloomSpellPower != 0) {
            const std::string fmt = game::interfaceString("ITEM_MOD_SPELL_POWER", "Increases spell power by %d.");
            if (!fmt.empty()) {
                lines.push_back({game::interfaceString("ITEM_SPELL_TRIGGER_ONEQUIP", "Equip:") + " " +
                                     game::chat_channels::luaFormat(fmt, {std::to_string(heirloomSpellPower)}),
                                 true});
            }
        }
        lua_newtable(L);
        for (size_t i = 0; i < lines.size(); ++i) {
            lua_newtable(L);
            lua_pushstring(L, lines[i].text.c_str());
            lua_setfield(L, -2, "text");
            lua_pushboolean(L, lines[i].equip ? 1 : 0);
            lua_setfield(L, -2, "equip");
            lua_rawseti(L, -2, static_cast<int>(i) + 1);
        }
        lua_setfield(L, -2, "statLines");
        const int32_t res[6] = {info->holyRes, info->fireRes, info->natureRes,
                                info->frostRes, info->shadowRes, info->arcaneRes};
        pushStringList(L, game::itemResistLines(res, game::interfaceString));
        lua_setfield(L, -2, "resistLines");
    }
    // Extra stats (hit, crit, haste, AP, SP, etc.) as array of {type, value} pairs
    if (!info->extraStats.empty()) {
        lua_newtable(L);
        for (size_t i = 0; i < info->extraStats.size(); ++i) {
            lua_newtable(L);
            lua_pushnumber(L, info->extraStats[i].statType);
            lua_setfield(L, -2, "type");
            lua_pushnumber(L, info->extraStats[i].statValue);
            lua_setfield(L, -2, "value");
            lua_rawseti(L, -2, static_cast<int>(i) + 1);
        }
        lua_setfield(L, -2, "extraStats");
    }
    // Resistances
    if (info->fireRes != 0) { lua_pushnumber(L, info->fireRes); lua_setfield(L, -2, "fireRes"); }
    if (info->natureRes != 0) { lua_pushnumber(L, info->natureRes); lua_setfield(L, -2, "natureRes"); }
    if (info->frostRes != 0) { lua_pushnumber(L, info->frostRes); lua_setfield(L, -2, "frostRes"); }
    if (info->shadowRes != 0) { lua_pushnumber(L, info->shadowRes); lua_setfield(L, -2, "shadowRes"); }
    if (info->arcaneRes != 0) { lua_pushnumber(L, info->arcaneRes); lua_setfield(L, -2, "arcaneRes"); }
    // Item spell effects (Use: / Equip: / Chance on Hit:)
    {
        lua_newtable(L);
        int spellCount = 0;
        for (int i = 0; i < 5; ++i) {
            if (info->spells[i].spellId == 0) continue;
            ++spellCount;
            lua_newtable(L);
            lua_pushnumber(L, info->spells[i].spellId);
            lua_setfield(L, -2, "spellId");
            lua_pushnumber(L, info->spells[i].spellTrigger);
            lua_setfield(L, -2, "trigger");
            // Its place among the five, and the template's charges: the line
            // after it counts them unless they are 0 or -1 (0x006277f0).
            lua_pushnumber(L, i);
            lua_setfield(L, -2, "slot");
            // A Use spell's cooldown, said at the end of its line
            // (ITEM_COOLDOWN_TOTAL): the template's when it is above zero;
            // when it and the category's are both under zero, the spell's.
            if (info->spells[i].spellTrigger == 0) {
                int32_t cd = info->spells[i].cooldown;
                if (cd < 0 && info->spells[i].categoryCooldown < 0) {
                    gh->loadSpellNameCache();
                    const auto* sh = gh->getSpellHandler();
                    cd = sh ? sh->itemUseCooldownMs(info->spells[i].spellId) : 0;
                }
                if (cd > 0) {
                    lua_pushnumber(L, cd);
                    lua_setfield(L, -2, "cooldown");
                }
            }
            if (info->spells[i].charges != 0 && info->spells[i].charges != -1) {
                lua_pushnumber(L, info->spells[i].charges);
                lua_setfield(L, -2, "charges");
            }
            // Get spell name for display
            const std::string& sName = gh->getSpellName(info->spells[i].spellId);
            if (!sName.empty()) { lua_pushstring(L, sName.c_str()); lua_setfield(L, -2, "name"); }
            // Get description
            // Formatted, not raw: an item's spell carries the same $-token
            // template a spell does, and handing it over untouched put
            // "$s1 damage" on the tooltip.
            const std::string sDesc = gh->formatSpellDescription(
                info->spells[i].spellId,
                gh->getSpellDescription(info->spells[i].spellId));
            if (!sDesc.empty()) { lua_pushstring(L, sDesc.c_str()); lua_setfield(L, -2, "description"); }
            // A recipe (trigger 6), or a spell whose first effect teaches one
            // (36): its line is "Use:" with the item's description. Where what
            // it teaches makes an item - a first effect of 24, 157 or 59 with
            // an item - the line is white, that item's tooltip follows it and
            // then what making it takes: each reagent by name, its count after
            // it from two up, all known or none (0x0062c21f..0x0062c4f0).
            {
                gh->loadSpellNameCache();
                const auto& cache = gh->spellNameCacheRef();
                const auto own = cache.find(info->spells[i].spellId);
                uint32_t teach = 0;
                if (info->spells[i].spellTrigger == 6 && own != cache.end()) {
                    teach = info->spells[i].spellId;
                    lua_pushboolean(L, 1);
                    lua_setfield(L, -2, "recipe");
                } else if (own != cache.end() && own->second.effectIds[0] == 36) {
                    teach = own->second.effectTriggerSpell[0];
                }
                const auto taught = teach != 0 ? cache.find(teach) : cache.end();
                if (taught != cache.end()) {
                    const uint32_t e0 = taught->second.effectIds[0];
                    const uint32_t made = taught->second.effectItemType0;
                    if ((e0 == 24 || e0 == 157 || e0 == 59) && made != 0) {
                        lua_pushnumber(L, made);
                        lua_setfield(L, -2, "createdItem");
                        std::string list;
                        bool any = false, missing = false;
                        for (const auto& r : taught->second.reagents) {
                            if (static_cast<int32_t>(r.itemId) <= 0) continue;
                            const auto* ri = gh->getItemInfo(r.itemId);
                            if (!ri || !ri->valid) {
                                gh->ensureItemInfo(r.itemId);
                                missing = true;
                                continue;
                            }
                            if (any) list += ", ";
                            any = true;
                            list += r.count < 2 ? ri->name : ri->name + " (" + std::to_string(r.count) + ")";
                        }
                        if (any && !missing) {
                            lua_pushstring(L, list.c_str());
                            lua_setfield(L, -2, "reagents");
                        }
                    }
                }
            }
            lua_rawseti(L, -2, spellCount);
        }
        if (spellCount > 0) lua_setfield(L, -2, "itemSpells");
        else lua_pop(L, 1);
    }
    if (info->itemSetId != 0) pushItemSet(L, gh, info->itemSetId);
    // While Disenchant waits on the cursor for an item (0x00d3f4e4, effect
    // 99), what disenchanting this one takes: RequiredDisenchantSkill under
    // zero cannot be disenchanted, zero takes any skill, otherwise that rank
    // of Enchanting.
    if (auto* inv = gh->getInventoryHandler()) {
        if (const uint32_t pending = inv->getPendingItemTargetSpellId(); pending != 0) {
            const auto& cache = gh->spellNameCacheRef();
            const auto sp = cache.find(pending);
            constexpr uint32_t kEffectDisenchant = 99;
            constexpr uint32_t kSkillEnchanting = 333;
            if (sp != cache.end() && std::find(std::begin(sp->second.effectIds), std::end(sp->second.effectIds),
                                               kEffectDisenchant) != std::end(sp->second.effectIds)) {
                lua_newtable(L);
                lua_pushnumber(L, info->requiredDisenchantSkill);
                lua_setfield(L, -2, "rank");
                const std::string& skill = gh->getSkillLineName(kSkillEnchanting);
                lua_pushstring(L, skill.empty() ? "UNKNOWN" : skill.c_str());
                lua_setfield(L, -2, "skill");
                const auto& skills = gh->getPlayerSkills();
                const auto known = skills.find(kSkillEnchanting);
                const int have = known != skills.end() ? known->second.effectiveValue() : -1;
                lua_pushboolean(L, have >= info->requiredDisenchantSkill ? 1 : 0);
                lua_setfield(L, -2, "met");
                lua_setfield(L, -2, "disenchant");
            }
        }
    }
    // Gem sockets (WotLK/TBC)
    int numSockets = 0;
    for (int i = 0; i < 3; ++i) {
        if (info->socketColor[i] != 0) ++numSockets;
    }
    if (numSockets > 0) {
        lua_newtable(L);
        for (int i = 0; i < 3; ++i) {
            if (info->socketColor[i] != 0) {
                lua_newtable(L);
                lua_pushnumber(L, info->socketColor[i]);
                lua_setfield(L, -2, "color");
                lua_rawseti(L, -2, i + 1);
            }
        }
        lua_setfield(L, -2, "sockets");
    }
    // The socket bonus, as ITEM_SOCKET_BONUS words it (the enchant's name).
    if (info->socketBonus != 0) {
        const std::string bonus = gh->getEnchantName(info->socketBonus);
        if (!bonus.empty()) {
            lua_pushstring(L, bonus.c_str());
            lua_setfield(L, -2, "socketBonus");
        }
    }
    // Item set
    if (info->itemSetId != 0) {
        lua_pushnumber(L, info->itemSetId);
        lua_setfield(L, -2, "itemSetId");
    }
    // Quest-starting item
    if (info->startQuestId != 0) {
        lua_pushboolean(L, 1);
        lua_setfield(L, -2, "startsQuest");
    }
    return 1;
}

// --- Locale/Build/Realm info ---


static int lua_GetContainerNumSlots(lua_State* L) {
    // 0x005d74a0: a number or 12340's usage line; 0 without the player.
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetContainerNumSlots(index)");
    auto* gh = getGameHandler(L);
    int container = static_cast<int>(luaL_checknumber(L, 1));
    if (!gh || !gh->getEntityManager().getEntity(gh->getPlayerGuid())) { return luaReturnZero(L); }
    // Through containerSlotCount, which knows the keyring. Answering zero for
    // KEYRING_CONTAINER made GetKeyRingSize loop zero times, so the keyring
    // frame was generated with no slots and opened empty - while the keys were
    // being tracked out of PLAYER_FIELD_KEYRING_SLOT_1 the whole time.
    // Container -4, the currency tokens' (PLAYER_FIELD_CURRENCYTOKEN_SLOT),
    // is 32 slots as the keyring is (0x005d74a0).
    constexpr int kCurrencyTokenContainer = -4;
    constexpr int kCurrencyTokenSlots = 32;
    lua_pushnumber(L, container == kCurrencyTokenContainer ? kCurrencyTokenSlots
                                                           : containerSlotCount(gh->getInventory(), container));
    return 1;
}

// GetKeyRingSize() → how many keys fit.
//
// Answered zero, from the list of counts that are zero because the thing
// counted cannot exist here - which the keyring can. PutKeyInKeyRing walks
// `for i=1, GetKeyRingSize()` looking for a free slot and, finding none,
// tells the player there are no empty keyring slots: dropping a key on the
// keyring button failed every time, with an error saying the ring was full.
//
// The same count GetContainerNumSlots gives for KEYRING_CONTAINER, through the
// same helper rather than beside it. Those two disagreeing is how this came
// about: the container path was taught about the keyring and this one was not.
static int lua_GetKeyRingSize(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnZero(L); }
    lua_pushnumber(L, containerSlotCount(gh->getInventory(), kKeyringContainer));
    return 1;
}

// GetContainerItemInfo(container, slot) → texture, count, locked, quality, readable, lootable, link
// GetLatestThreeSenders() - who the waiting mail is from.
//
// The minimap's mail icon builds its tooltip from these: with a name it says
// "You have mail from", with none just "You have mail". This client has had
// the inbox and the sender names all along and the tooltip only ever managed
// the second, shorter sentence.
//
// From the server's list of letters on their way rather than the inbox, which
// is only there at a mailbox; a sender leaves it once their letters are read.
static std::string mailSenderName(game::GameHandler* gh, const game::MailMessage& mail);

static int lua_GetLatestThreeSenders(lua_State* L) {
    // 0x0056f3a0: one value per letter that has arrived from the server's
    // latest three, named as the inbox names it (0x0056d960) - nil for a
    // sender not known (yet), never a made-up name; none at all when there
    // are none.
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const auto letters = gh->latestMailLetters();
    for (const auto& letter : letters) {
        const std::string name = mailSenderName(gh, letter);
        if (name.empty()) lua_pushnil(L);
        else lua_pushstring(L, name.c_str());
    }
    return static_cast<int>(letters.size());
}

// GetContainerItemDurability(bag, slot) → current, maximum (0x005d7ef0)
//
// Answered nil, nil for as long as the durability pair was blamed on the
// equipment-only parse - but entity_controller.cpp:2102 fills the pair from the
// field block of *every* tracked item object, and inventory_handler.cpp:5924
// maps that same block into the backpack, bag, keyring and bank slots. So the
// pair was sitting on the slot all along and only the binding was missing.
//
// The client's own bag resolve (0x005d7380) and item lookup (0x00754390) both
// failing means *no values*, which is not how this binding's gems neighbour
// behaves - GetContainerItemGems answers three nils for the same missing item.
// That asymmetry is in the original, and both halves are kept.
static int lua_GetContainerItemDurability(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
        return luaL_error(L, "Usage: GetContainerItemDurability(index, slot)");
    if (!gh) return 0;
    const game::ItemSlot* sp = containerItemSlot(gh->getInventory(),
                                                 static_cast<int>(lua_tonumber(L, 1)),
                                                 static_cast<int>(lua_tonumber(L, 2)));
    if (!sp || !answersDurability(gh, sp)) return 0;
    lua_pushnumber(L, sp->item.curDurability);
    lua_pushnumber(L, sp->item.maxDurability);
    return 2;
}

// GetInventoryItemGems(slot) (0x005ea4f0) and GetContainerItemGems(bag, slot)
// (0x005d9300) - the gems in an item's three sockets, as item entries.
//
// EquipmentManager_GetItemInfoByLocation reads them into gem1, gem2 and gem3
// (equipmentmanager.lua:280/290) and returns them after the twelve values
// paperdollframe.lua:1970 unpacks - so nothing on screen draws them today, and
// what they are had to come from the binding. The socket fields hold no entry;
// what one holds is an enchantment id, in the same 0xc-spaced triples the
// hyperlink reads its gems out of (item blob +0x58/+0x64/+0x70). Both bindings
// put that id through one lookup before pushing anything: the store at
// DAT_00ad48c0..DAT_00ad48bc indexed by DAT_00ad48d0 - min id, max id and the
// id-to-row pointer array of one of the client's DBC stores - and then take
// row+0x44 of whatever it names. That row is the SpellItemEnchantment row this
// client already reaches for the socketing panel: its +0x38 is a localized
// name, which 0x005198a0 formats into a two-name message, and its +0x44 is the
// Src_ItemID column detectEnchantmentGemItemField finds, which getEnchantGemItem
// already answers GetExistingSocketInfo from. That column is an item entry and
// not merely a number because other readers of the same row hand it to the item
// record cache at 0x0067ca30 (0x006de4d0). Three sockets, one number each, nil
// for a socket whose id is out of that store or whose row names no item - an
// empty socket has no id at all.
//
// The shapes are the client's, and the two differ:
//
//   * GetInventoryItemGems prints "Usage: GetInventoryItemGems(slot)" and
//     returns *no values* when the argument is not a number. 0x005e7c00 then
//     stores the argument minus one and accepts internal 0..0x16, 0x27..0x42,
//     0x43..0x49 and 0x56..0x75 besides that -1, which is why the bank is named
//     at forty and up; a slot outside those lists takes the same usage path.
//     The list is not copied here: what the two top ranges name is not pinned,
//     and they are wider than the slots this client resolves through
//     GetInventoryItem* at all. An unresolvable slot therefore falls to the
//     empty-slot answer below - the same number of values the refusal gives,
//     differing only in the printed line.
//   * Slot 0 arrives as the -1 the client refuses before its player check, with
//     nothing at all.
//   * A slot that is named but empty is refused the same way: 0x00754400
//     (Bag::GetItem, .\Bag_C.cpp:0x2da) answers nothing and the binding returns
//     nothing. Only when there is no local player at all does it answer three
//     without looking.
//   * GetContainerItemGems wants two numbers or it prints its own usage line,
//     and a bag or slot that names no item still returns three nils rather than
//     nothing.
//
// The inventory leg reaches its three ids through 0x00518b30, which walks
// 0x0040-anchored triples off the object's block, and the container leg reads
// +0x58/+0x64/+0x70 of the item's own block directly - the same three the link
// is built from. Why those two bases are twelve dwords apart is not pinned
// here; that both hand an enchantment id to the same lookup is what the code
// rests on, and it is what WoWee's own socket panel already assumes.
static int pushSocketGems(lua_State* L, game::GameHandler* gh, uint64_t itemGuid) {
    const auto enchants = gh->getItemSocketEnchantIds(itemGuid);
    for (int i = 0; i < 3; ++i) {
        const uint32_t gem = gh->getEnchantGemItem(enchants[static_cast<size_t>(i)]);
        if (gem == 0) lua_pushnil(L);
        else lua_pushnumber(L, gem);
    }
    return 3;
}

static int lua_GetInventoryItemGems(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetInventoryItemGems(slot)");
    const int slotId = static_cast<int>(lua_tonumber(L, 1));
    // Lua's slot 0, the -1 the client stores and then refuses before its
    // player check: no values, not three nils.
    if (slotId == 0) return 0;
    if (!gh) { lua_pushnil(L); lua_pushnil(L); lua_pushnil(L); return 3; }
    const game::ItemSlot* sp = inventorySlotItem(gh->getInventory(), slotId);
    if (!sp || sp->empty()) return 0;
    return pushSocketGems(L, gh, sp->item.guid);
}

static int lua_GetContainerItemGems(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
        return luaL_error(L, "Usage: GetContainerItemGems(bag, slot)");
    if (!gh) { lua_pushnil(L); lua_pushnil(L); lua_pushnil(L); return 3; }
    const game::ItemSlot* sp = containerItemSlot(gh->getInventory(),
                                                 static_cast<int>(lua_tonumber(L, 1)),
                                                 static_cast<int>(lua_tonumber(L, 2)));
    if (!sp || sp->empty()) { lua_pushnil(L); lua_pushnil(L); lua_pushnil(L); return 3; }
    return pushSocketGems(L, gh, sp->item.guid);
}

// GetContainerFreeSlots(container [, table]) → the empty slots in that bag.
//
// Fills a table the caller supplies rather than building one, which is how the
// equipment manager uses it: it wipes a work table, calls this, then walks the
// result. The table is returned as well, so `if (GetContainerFreeSlots(i, t))`
// passes - an empty bag gives an empty table, and walking that does nothing,
// which is the right outcome rather than a branch skipped.
//
// Only the backpack and the four bags. The bank containers in the caller's
// loop are not tracked per slot here, and answering an empty table for them
// says "nothing free" rather than inventing space that is not there.
static int lua_GetContainerFreeSlots(lua_State* L) {
    // 0x005d7820
    if (!lua_isnumber(L, 1))
        return luaL_error(L, "Usage: GetContainerFreeSlots(index [, returnTable])");
    auto* gh = getGameHandler(L);
    const int container = static_cast<int>(luaL_checknumber(L, 1));
    // Reuse the caller's table when given one; otherwise make the result.
    if (lua_istable(L, 2)) lua_pushvalue(L, 2);
    else lua_newtable(L);
    if (!gh) return 1;

    const auto& inv = gh->getInventory();
    int next = 1;
    auto addIfEmpty = [&](const game::ItemSlot& sl, int slotIndex) {
        if (!sl.empty()) return;
        lua_pushnumber(L, slotIndex);          // WoW slots are 1-based
        lua_rawseti(L, -2, next++);
    };
    const int slots = containerSlotCount(inv, container);
    for (int i = 1; i <= slots; ++i) {
        if (const game::ItemSlot* sl = containerItemSlot(inv, container, i))
            addIfEmpty(*sl, i);
    }
    return 1;
}

// GetContainerItemID(container, slot) → the item's entry id, or nil.
//
// The same walk GetContainerItemInfo does, answering the one number rather
// than the row. Callers use it to identify an item without caring what it
// looks like - the character sheet asks it of every bag slot when looking for
// something to equip - so it is the cheapest of the container queries and was
// the only one of them missing.
static int lua_GetContainerItemID(lua_State* L) {
    // 0x005d7d00
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
        return luaL_error(L, "Usage: GetContainerItemID(index, slot)");
    auto* gh = getGameHandler(L);
    const int container = static_cast<int>(luaL_checknumber(L, 1));
    const int slot = static_cast<int>(luaL_checknumber(L, 2));
    if (!gh) { return luaReturnNil(L); }

    const auto& inv = gh->getInventory();
    // One lookup for every container the interface can name, the keyring
    // included: this branched on 0 and 1-4 and let KEYRING_CONTAINER fall
    // through, so the keyring frame opened with nothing in it.
    const game::ItemSlot* itemSlot = containerItemSlot(inv, container, slot);
    // An empty slot has no id, and nil is how that is said - zero would be an
    // item, and the callers test the result rather than compare it.
    // An empty slot answers nothing (0x005d7d00).
    if (!itemSlot || itemSlot->empty()) { return 0; }
    lua_pushnumber(L, itemSlot->item.itemId);
    return 1;
}

// The link of a bag slot's item, as 0x0061e3a0 builds it for both
// GetContainerItemLink and GetContainerItemInfo's seventh value.
static std::string containerItemLink(game::GameHandler* gh, int container, int slot,
                                     const game::ItemSlot& itemSlot) {
    const auto* info = gh->getItemInfo(itemSlot.item.itemId);
    std::string name = info ? info->name : ("Item #" + std::to_string(itemSlot.item.itemId));
    uint32_t q = info ? info->quality : 0;
    // The suffix is part of the name a player reads, and part of what the link
    // says the item is. Both were dropped: a link to "Bracers of Arcane
    // Protection" named plain bracers and carried a random-property id of zero,
    // so anything reading the link back - a shift-click into chat, a comparison
    // tooltip - described a different item from the one in the slot.
    // The enchant on it goes in the link too, for the same reason the guild
    // bank's does: a link written without one shows an enchanted item as plain.
    // And it comes from the item object now, along with the gems in its sockets
    // and the seed of its rolled property - the same block 0x0061e3a0 reads.
    // The temporary enchant is deliberately out: an oil or a sharpening stone is
    // not a property of the item, and the client has no slot for it in a link.
    game::ItemLinkInstance inst =
        gh->itemLinkInstance(containerSlotGuid(gh, container, slot));
    const int32_t property = inst.randomPropertyId != 0 ? inst.randomPropertyId
                                                        : itemSlot.item.randomPropertyId;
    inst.randomPropertyId = property;
    name = gh->itemNameWithProperty(name, property);
    return game::itemChatLink(itemSlot.item.itemId, q, name, inst, gh->getPlayerLevel());
}

static int lua_GetContainerItemInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    int container = static_cast<int>(luaL_checknumber(L, 1));
    int slot = static_cast<int>(luaL_checknumber(L, 2));
    if (!gh) { return luaReturnNil(L); }

    const auto& inv = gh->getInventory();
    // One lookup for every container the interface can name, the keyring
    // included: this branched on 0 and 1-4 and let KEYRING_CONTAINER fall
    // through, so the keyring frame opened with nothing in it.
    const game::ItemSlot* itemSlot = containerItemSlot(inv, container, slot);

    if (!itemSlot || itemSlot->empty()) { return luaReturnNil(L); }

    // Get item info for quality/icon
    const auto* info = gh->getItemInfo(itemSlot->item.itemId);

    // Texture. Returning nil here is what made FrameXML's bag look empty while
    // it held items: ContainerFrame_Update passes this straight to
    // SetItemButtonTexture, so every occupied slot drew no icon and read as a
    // free one. The resolver has been on GameHandler all along - it is what
    // this client's own bag draws from.
    // The slot carries a display id from the update fields; where it does not,
    // the item's own record has one, which is the source the vendor and loot
    // bindings beside this one use.
    uint32_t displayId = itemSlot->item.displayInfoId;
    if (displayId == 0 && info) displayId = info->displayInfoId;
    const std::string icon = displayId ? gh->getItemIconPath(displayId) : std::string();
    lua_pushstring(L, icon.empty() ? "Interface\\Icons\\INV_Misc_QuestionMark"
                                   : icon.c_str());
    lua_pushnumber(L, itemSlot->item.stackCount);  // count
    // Locked while its item is on the cursor or in a window: ContainerFrame_
    // UpdateLockedItem greys the slot from this, which is what shows the item has
    // been picked up out of it rather than still sitting there.
    const auto& held = cursorItemSlot();
    luaPushOneOrNil(L, (!held.equipped && held.bag == container && held.slot == slot) ||
                           itemLocked(gh, itemSlot->item.guid));
    // quality, -1 while the template is not known (0x005d7a90).
    lua_pushnumber(L, info ? static_cast<double>(info->quality) : -1.0);
    // readable: the item has a page to read, or its ITEM_FIELD_FLAGS 0x200.
    constexpr uint32_t kItemFieldReadable = 0x200;
    const uint32_t pageText = itemSlot->item.pageTextId ? itemSlot->item.pageTextId : (info ? info->pageTextId : 0);
    luaPushOneOrNil(L, pageText != 0 || (gh->getItemFieldFlags(itemSlot->item.guid) & kItemFieldReadable));
    // lootable: the template's flag 0x4 (HAS_LOOT - clams, lockboxes). The
    // accessor at item+0xd0 (0x00707390) answers the item cache record's
    // +0x18, the template Flags; nil while the template is not known.
    constexpr uint32_t kTemplateHasLoot = 0x4;
    luaPushOneOrNil(L, info && (info->itemFlags & kTemplateHasLoot) != 0);
    // The same link GetContainerItemLink answers (0x0061e3a0 in both, T626).
    const std::string link = containerItemLink(gh, container, slot, *itemSlot);
    lua_pushstring(L, link.c_str());  // link
    return 7;
}

// GetContainerItemLink(container, slot) → item link string
static int lua_GetContainerItemLink(lua_State* L) {
    // 0x005d7c80
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
        return luaL_error(L, "Usage: GetContainerItemLink(index, slot)");
    auto* gh = getGameHandler(L);
    int container = static_cast<int>(luaL_checknumber(L, 1));
    int slot = static_cast<int>(luaL_checknumber(L, 2));
    if (!gh) { return 0; }

    const auto& inv = gh->getInventory();
    // One lookup for every container the interface can name, the keyring
    // included: this branched on 0 and 1-4 and let KEYRING_CONTAINER fall
    // through, so the keyring frame opened with nothing in it.
    const game::ItemSlot* itemSlot = containerItemSlot(inv, container, slot);

    // An empty slot answers nothing (0x005d7c80).
    if (!itemSlot || itemSlot->empty()) { return 0; }
    const std::string link = containerItemLink(gh, container, slot, *itemSlot);
    lua_pushstring(L, link.c_str());
    return 1;
}

// GetContainerNumFreeSlots(container) → numFreeSlots, bagType
// GetContainerNumFreeSlots(container) (0x005d7590): the free slots and the
// bag's family (its template's BagFamily) for the backpack (family 0), a
// worn or banked bag, and the bank while a banker is open; one 0 for
// anything else - no bag there, the bank shut, the keyring.
static int lua_GetContainerNumFreeSlots(lua_State* L) {
    // 0x005d7590's own line, under the name it gives the function.
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetContainerFreeSlots(index)");
    auto* gh = getGameHandler(L);
    const int container = static_cast<int>(lua_tonumber(L, 1));
    if (!gh) return luaReturnZero(L);
    const auto& inv = gh->getInventory();
    // The bag in a worn or bank bag slot, which a bag container must have.
    const game::ItemSlot* bag = nullptr;
    if (container >= 1 && container <= 4)
        bag = &inv.getEquipSlot(static_cast<game::EquipSlot>(static_cast<int>(game::EquipSlot::BAG1) + container - 1));
    else if (isBankBagContainer(container))
        bag = &inv.getBankBagItem(container - kFirstBankBagContainer);
    const bool answers = container == 0 || (container == kBankContainer && gh->isBankOpen()) ||
                         (bag && !bag->empty());
    if (!answers) return luaReturnZero(L);
    int freeSlots = 0;
    const int total = containerSlotCount(inv, container);
    for (int i = 1; i <= total; ++i) {
        const game::ItemSlot* sl = containerItemSlot(inv, container, i);
        if (sl && sl->empty()) ++freeSlots;
    }
    uint32_t family = 0;
    if (bag) {
        if (const auto* info = gh->getItemInfo(bag->item.itemId)) family = info->bagFamily;
    }
    lua_pushnumber(L, freeSlots);
    lua_pushnumber(L, family);
    return 2;
}

// --- Equipment Slot API ---
// WoW inventory slot IDs: 1=Head,2=Neck,3=Shoulders,4=Shirt,5=Chest,
// 6=Waist,7=Legs,8=Feet,9=Wrists,10=Hands,11=Ring1,12=Ring2,
// 13=Trinket1,14=Trinket2,15=Back,16=MainHand,17=OffHand,18=Ranged,19=Tabard

// GetInventorySlotInfo("slotName") → slotId, textureName, checkRelic
// GetInventorySlotInfo(name) -> slot, icon, checkRelic.
static int lua_GetInventorySlotInfo(lua_State* L) {
    // 0x005e7d60: PaperDollItemFrame.dbc (ItemButtonName, SlotIcon,
    // SlotNumber), the name matched without regard to case - the slot, its
    // icon as the file names it, and 1 for the ranged slot (18) else nil.
    // A name the file does not have - or no name at all - is the client's
    // error.
    if (!lua_isstring(L, 1)) return luaL_error(L, "Invalid inventory slot in GetInventorySlotInfo");
    const char* name = lua_tostring(L, 1);
    auto* gh = getGameHandler(L);
    auto* am = gh ? gh->services().assetManager : nullptr;
    auto dbc = am && am->isInitialized() ? am->loadDBC("PaperDollItemFrame.dbc") : nullptr;
    if (dbc && dbc->isLoaded() && dbc->getFieldCount() >= 3) {
        for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
            const std::string row = dbc->getString(i, 0);
            const std::string_view want(name);
            if (row.empty() || row.size() != want.size() ||
                !std::equal(row.begin(), row.end(), want.begin(), [](char x, char y) {
                    return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
                }))
                continue;
            const uint32_t slot = dbc->getUInt32(i, 2);
            lua_pushnumber(L, slot);
            lua_pushstring(L, dbc->getString(i, 1).c_str());
            if (slot == 18) lua_pushnumber(L, 1);
            else lua_pushnil(L);
            return 3;
        }
    }
    return luaL_error(L, "Invalid inventory slot in GetInventorySlotInfo");
}

/// ShowInventorySellCursor(slot) (0x005ea930): the coin bag over one of the
/// player's inventory slots holding an item, under the same guards as the
/// container's. The slot is a number from 1 or a slot name (0x005e7c00);
/// one outside the equipment, bag, bank and key ring ranges does nothing.
static int lua_ShowInventorySellCursor(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!sellCursorAllowed(gh)) return 0;
    int slotId = 0;
    if (lua_type(L, 1) == LUA_TNUMBER) {
        slotId = luaToClientInt(L, 1);
    } else if (lua_type(L, 1) == LUA_TSTRING) {
        lua_pushcfunction(L, lua_GetInventorySlotInfo);
        lua_pushvalue(L, 1);
        if (lua_pcall(L, 1, 1, 0) != 0) {
            lua_pop(L, 1);
            return 0;
        }
        if (lua_isnumber(L, -1)) slotId = static_cast<int>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }
    const game::ItemSlot* item = slotId >= 1 ? inventorySlotItem(gh->getInventory(), slotId) : nullptr;
    if (!item || item->empty()) return 0;
    ui::frameXmlSetScriptCursor(ui::kCursorKindBuy);
    return 0;
}

/// The list an auctionListIndex names: 0 the browse results, 1 the owner's,
/// 2 the bidder's; any other an empty one (0x0059da40 finds no row).
static const game::AuctionListResult& auctionListFor(game::GameHandler* gh, int which) {
    static const game::AuctionListResult kNone{};
    if (which == 0) return gh->getAuctionBrowseResults();
    if (which == 1) return gh->getAuctionOwnerResults();
    if (which == 2) return gh->getAuctionBidderResults();
    return kNone;
}

/// Which of the three lists a type names, as SetSelectedAuctionItem and
/// GetSelectedAuctionItem compare it (0x0059c830, 0x0059c920): "list" 0,
/// "owner" 1, "bidder" 2, anything else -1. Case-insensitive, as 0x0076e780.
static int auctionListIndex(const char* type) {
    std::string t = type ? type : "";
    for (char& c : t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (t == "owner") return 1;
    if (t == "bidder") return 2;
    if (t == "list") return 0;
    return -1;
}

/// The item sitting in the sell box, as the flat (container, slot) pair the
/// cursor speaks in. Kept in that form rather than as a backpack index so a
/// worn bag can hold the item too - the send takes a guid, and every container
/// can produce one. Held by the inventory handler (0x00c0f3f8), which lets it
/// go itself at a multisell's end, the house closing and the house opening
/// (0x0059a560); without one, an empty box.
using AuctionSellSlot = game::InventoryHandler::AuctionSellBox;
static AuctionSellSlot& auctionSellSlot(game::GameHandler* gh) {
    if (auto* inv = gh ? gh->getInventoryHandler() : nullptr) return inv->auctionSellBox();
    static AuctionSellSlot none;
    none = AuctionSellSlot{};
    return none;
}

/// Say the sell slot changed.
///
/// AuctionSellItemButton_OnEvent is the only thing that draws that slot, and it
/// runs on this event alone: it sets the button's texture, its name, and the
/// stackCount and totalCount fields. Nothing fired it, so an item dropped on
/// the slot was held here and never appeared - and Create Auction stayed
/// greyed out, because ValidateAuction reads those same two fields and reads
/// nil as zero.
static void fireAuctionSellUpdate(game::GameHandler* gh) {
    if (gh) gh->fireAddonEvent("NEW_AUCTION_UPDATE", {});
}

/// 0x0059a560, the end of every path out of StartAuction: the box let go,
/// NEW_AUCTION_UPDATE when it held an item.
static void releaseSellBox(game::GameHandler* gh) {
    if (auto* inv = gh ? gh->getInventoryHandler() : nullptr) inv->releaseAuctionSellSlot();
}

/// The item a wire (container, slot) pair names, and its guid. Null when the
/// pair names nothing this client is holding.
/// One of the auction house's refusals, as a row of the game error table.
struct AuctionRefusal {
    const char* key;
    const char* enUS;
};

static void sayAuctionRefusal(game::GameHandler* gh, const AuctionRefusal& r) {
    gh->playGameErrorSound(r.key);
    gh->addUIError(game::interfaceString(r.key, r.enUS));
}

/// A worn item that is not gift wrapped (ITEM_FIELD_FLAGS 0x8) is repaired
/// before it is sold: its durability (+0xd8 of the item object's descriptor)
/// short of its maximum (+0xdc) is refused.
static bool auctionItemWorn(game::GameHandler* gh, const game::ItemSlot& slot, uint64_t guid,
                            bool wrappedExempt = true) {
    constexpr uint32_t kItemWrapped = 0x8;
    if (wrappedExempt && (gh->getItemFieldFlags(guid) & kItemWrapped)) return false;
    // Read off the item object itself, not the bag's copy, which can lag
    // behind a values update (lead 3 of tester session 15: 'must repair' once
    // for a whole item).
    uint32_t cur = slot.item.curDurability;
    uint32_t max = slot.item.maxDurability;
    if (const auto obj = guid ? gh->getEntityManager().getEntity(guid) : nullptr) {
        const uint16_t curIdx = game::fieldIndex(game::UF::ITEM_FIELD_DURABILITY);
        const uint16_t maxIdx = game::fieldIndex(game::UF::ITEM_FIELD_MAXDURABILITY);
        if (curIdx != 0xFFFF && maxIdx != 0xFFFF) {
            cur = obj->getField(curIdx);
            max = obj->getField(maxIdx);
        }
    }
    return max != 0 && cur < max;
}

/// An item whose template's first spell is set (+0x100) and whose
/// ITEM_FIELD_SPELL_CHARGES is no longer that spell's charges (+0x128).
static bool auctionChargesUsed(game::GameHandler* gh, const game::ItemQueryResponseData& info, uint64_t guid) {
    return info.spells[0].spellId != 0 && gh->getItemSpellCharges(guid) != info.spells[0].charges;
}

constexpr AuctionRefusal kAuctionRepairItem{"ERR_AUCTION_REPAIR_ITEM", "You must repair that item before you can auction it."};
constexpr AuctionRefusal kAuctionUsedCharges{"ERR_AUCTION_USED_CHARGES", "You cannot auction an item with used charges."};

/// Whether an item may go up for auction (0x0059d0b0), and if not the row it
/// is refused with, in the reference's order: no template (0x19), worn (400),
/// used charges (0x191), bound - by ITEM_FIELD_FLAGS 0x1 or, unless the
/// template carries 0x2000, by an enchant whose SpellItemEnchantment Flags
/// has 1 (0x00708520, 0x007073e0) - which is a quest item's refusal (0x184)
/// for bond 4 (+0x178) and a bound one's (0x185) otherwise, conjured
/// (template 0x2, 0x186), of limited duration (template 0x10000 with a
/// duration +0x1e8, a holiday +0x1f0, or ITEM_FIELD_DURATION; 0x187), tied to
/// an area or a map (+0x1b0, +0x1b4; 0x186 again), a bag with something in it
/// (0x18a), gift wrapped (ITEM_FIELD_FLAGS 0x8; 0x188) and one that holds loot
/// (template 0x4; 0x189). Null when it may.
static const AuctionRefusal* auctionRefusal(game::GameHandler* gh, const game::ItemSlot& slot, uint64_t guid) {
    static constexpr AuctionRefusal kNotFound{"ERR_ITEM_NOT_FOUND", "The item was not found."};
    static constexpr AuctionRefusal kQuest{"ERR_AUCTION_QUEST_ITEM", "You cannot auction a quest item."};
    static constexpr AuctionRefusal kBound{"ERR_AUCTION_BOUND_ITEM", "You cannot auction a soulbound item."};
    static constexpr AuctionRefusal kConjured{"ERR_AUCTION_CONJURED_ITEM", "You cannot auction a conjured item."};
    static constexpr AuctionRefusal kLimited{"ERR_AUCTION_LIMITED_DURATION_ITEM",
                                             "You cannot auction an item with a limited duration."};
    static constexpr AuctionRefusal kWrapped{"ERR_AUCTION_WRAPPED_ITEM", "You cannot auction a wrapped item."};
    static constexpr AuctionRefusal kLoot{"ERR_AUCTION_LOOT_ITEM", "You can't auction an item that contains loot."};
    const auto* info = gh->getItemInfo(slot.item.itemId);
    if (!info || !info->valid) {
        // The template lookup (0x0067ca30) asks the realm for one it lacks.
        gh->ensureItemInfo(slot.item.itemId);
        return &kNotFound;
    }
    const uint32_t fieldFlags = gh->getItemFieldFlags(guid);
    if (auctionItemWorn(gh, slot, guid)) return &kAuctionRepairItem;
    if (auctionChargesUsed(gh, *info, guid)) return &kAuctionUsedCharges;
    bool bound = (fieldFlags & 0x1u) != 0;
    if (!bound && (info->itemFlags & 0x2000u) == 0) {
        const auto& online = gh->onlineItemsRef();
        if (const auto it = online.find(guid); it != online.end())
            for (uint32_t enchant : it->second.enchantIds)
                if (enchant != 0 && gh->enchantSoulbinds(enchant)) bound = true;
    }
    if (bound) return info->bindType == 4 ? &kQuest : &kBound;
    if (info->itemFlags & 0x2u) return &kConjured;
    if (((info->itemFlags & 0x10000u) && info->itemDuration > 0) || info->holidayId != 0) return &kLimited;
    if (gh->getItemDurationByGuid(guid) != 0) return &kLimited;
    if (info->limitArea != 0 || info->limitMap != 0) return &kConjured;
    // A bag with something in it (0x005125b0, ERR_AUCTION_BAG) is one worn in a bag slot, and
    // the sell box takes nothing from there; the backpack's and the bags'
    // own squares never hold a bag that holds anything.
    if (fieldFlags & 0x8u) return &kWrapped;
    if (info->itemFlags & 0x4u) return &kLoot;
    return nullptr;
}

static const game::ItemSlot* auctionSellItemSlot(game::GameHandler* gh,
                                                 uint64_t* guidOut = nullptr);

const game::ItemSlot* auctionSellHeldItem(game::GameHandler* gh) {
    return auctionSellItemSlot(gh);
}

static const game::ItemSlot* auctionSellItemSlot(game::GameHandler* gh,
                                                 uint64_t* guidOut) {
    if (guidOut) *guidOut = 0;
    // The sell box empties with the house (0x0059f150 -> 0x0059a560, done
    // by the inventory handler); one never in an open house holds nothing.
    if (gh && !gh->isAuctionHouseOpen() && auctionSellSlot(gh).held) auctionSellSlot(gh) = AuctionSellSlot{};
    const AuctionSellSlot& sel = auctionSellSlot(gh);
    if (!gh || !sel.held) return nullptr;
    const auto& inv = gh->getInventory();
    if (sel.bag == 0xFF) {
        const int index = static_cast<int>(sel.slot) - game::slots::backpackWireSlot(0);
        if (index < 0 || index >= inv.getBackpackSize()) return nullptr;
        const auto& s = inv.getBackpackSlot(index);
        if (s.empty()) return nullptr;
        if (guidOut) *guidOut = gh->getBackpackItemGuid(index);
        return &s;
    }
    for (int b = 0; b < game::Inventory::NUM_BAG_SLOTS; ++b) {
        if (sel.bag != static_cast<uint8_t>(game::slots::wornBagContainer(b))) continue;
        if (sel.slot >= inv.getBagSize(b)) return nullptr;
        const auto& s = inv.getBagSlot(b, sel.slot);
        if (s.empty()) return nullptr;
        if (guidOut) *guidOut = gh->getBagItemGuid(b, sel.slot);
        return &s;
    }
    return nullptr;
}

std::vector<uint64_t> lockedItems(game::GameHandler* gh) {
    std::vector<uint64_t> locked;
    if (!gh) return locked;
    const auto add = [&locked](uint64_t guid) {
        if (guid != 0) locked.push_back(guid);
    };
    if (gh->isTradeOpen())
        for (const auto& slot : gh->getMyTradeSlots()) add(slot.itemGuid);
    for (const auto& attached : gh->getMailAttachments()) add(attached.itemGuid);
    uint64_t selling = 0;
    auctionSellItemSlot(gh, &selling);
    add(selling);
    // T411: a multisell's sources, from its start to its end (0x0059aaa0).
    if (const auto* inv = gh->getInventoryHandler()) {
        for (const uint64_t guid : inv->auctionMultisellSourceGuids()) add(guid);
        // The item used on the partner's non-traded slot (0x00586c00).
        add(inv->tradeEnchantItem());
        // The wrapping paper taken up (0x006d67e0 -> 0x00513740), until
        // wrapping ends (0x006cef80 -> 0x00513770) - T568.
        add(inv->wrapPaperGuid());
        // Put down by a move the realm has not answered (0x006df890).
        for (const uint64_t guid : inv->itemsAwaitingRealm())
            if (placeOfItem(gh, guid)) add(guid);
    }
    if (gh->isSocketingOpen()) {
        add(gh->getSocketItemGuid());
        for (int i = 0; i < 3; ++i) add(gh->getSocketPendingGemGuid(i));
    }
    std::sort(locked.begin(), locked.end());
    return locked;
}

/// UseContainerItem's auction branch (0x005d8650): refused by 0x0059d0b0
/// with its reason said; else the boxed item let go (0x00513770), this one
/// locked into the box (0x00513740, 0x0059a280) and NEW_AUCTION_UPDATE.
static void useIntoAuctionSellBox(game::GameHandler* gh, int bag, int slot, const game::ItemSlot& item) {
    const uint64_t guid = containerSlotGuid(gh, bag, slot);
    if (guid == 0) return;
    if (const auto* refusal = auctionRefusal(gh, item, guid)) {
        sayAuctionRefusal(gh, *refusal);
        return;
    }
    auctionSellSlot(gh) = AuctionSellSlot{.held = true,
                                          .bag = containerWireBag(bag),
                                          .slot = containerWireSlot(bag, slot)};
    fireAuctionSellUpdate(gh);
}

bool itemLocked(game::GameHandler* gh, uint64_t guid) {
    if (guid == 0) return false;
    const auto locked = lockedItems(gh);
    return std::binary_search(locked.begin(), locked.end(), guid);
}

/// One bag object an auction can draw from: its guid and how many it holds.
struct AuctionSource {
    uint64_t guid = 0;
    uint32_t count = 0;
};

/// The items StartAuction draws its stacks from (0x0059f640 walking the bags
/// with 0x0059f5a0): every carried item of that id, in the walk's order -
/// the backpack, then the bags - until they hold `needed`. At most 200, as
/// the reference keeps them.
static std::vector<AuctionSource> auctionSources(game::GameHandler* gh, uint32_t itemId,
                                                 uint64_t needed) {
    std::vector<AuctionSource> out;
    uint64_t total = 0;
    const auto& inv = gh->getInventory();
    auto take = [&](const game::ItemSlot& s, uint64_t guid) {
        if (total >= needed || out.size() >= 200) return;
        if (s.empty() || s.item.itemId != itemId || guid == 0) return;
        // Only what may be sold counts (0x0059d0b0, said nothing).
        if (auctionRefusal(gh, s, guid)) return;
        const uint32_t count = s.item.stackCount ? s.item.stackCount : 1;
        out.push_back({guid, count});
        total += count;
    };
    for (int i = 0; i < inv.getBackpackSize(); ++i)
        take(inv.getBackpackSlot(i), gh->getBackpackItemGuid(i));
    for (int b = 0; b < game::Inventory::NUM_BAG_SLOTS; ++b)
        for (int s = 0; s < inv.getBagSize(b); ++s) take(inv.getBagSlot(b, s), gh->getBagItemGuid(b, s));
    return out;
}

/// GetInventoryItemCount(unit, slot) → how many are in that equipped slot.
///
/// Stackable equipped things - thrown weapons - and the bank window's own bag
/// buttons, which print the count on the button face. Answering nothing left
/// every one of those blank. The ammunition is counted differently; see the
/// slot 0 branch below.
static int lua_GetInventoryItemCount(lua_State* L) {
    auto* gh = getGameHandler(L);
    const char* uid = luaL_optstring(L, 1, "player");
    // As above: optnumber defaults on nil but still raises on a boolean, and
    // the same line of SaveBag asks this one about the same false slot.
    if (!lua_isnumber(L, 2) && !lua_isnoneornil(L, 2)) {
        lua_pushnumber(L, 0);
        return 1;
    }
    const int slotId = static_cast<int>(luaL_optnumber(L, 2, 0));
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    // Slot 0 is the ammunition, and its number is not a stack sitting in a slot.
    //
    // 0x005e7c00 reads the slot argument and hands back the number **less one**,
    // which is what makes INVSLOT_AMMO = 0 arrive as the client's own index -1 -
    // the one index its range test waves through as valid, and the one every
    // GetInventoryItem* binding answers out of PLAYER_AMMO_ID instead of out of
    // the equipment array (which has no ammo slot in this layout at all).  Here
    // 0x005e9e40 takes that field's entry to 0x00754d00, whose accumulator
    // (0x00754560) adds each instance's stack count as the bag walk at
    // 0x007546f0 hands it items - the mask its caller forces on that walk is
    // 0x247, and 0x00753a50 reads it as the equipment, the four worn bags and
    // what they and the backpack hold, but never the bank's 0x8.  So the number
    // printed on the ammo square is how much of the loaded entry is still
    // carried to be consumed, and Inventory::countCarried is that walk.  Nothing
    // loaded counts as nothing carried, which is what the client answers for a
    // unit it is not the local player.
    if (slotId == 0) {
        const uint32_t entry = (gh && uidStr == "player") ? gh->getAmmoId() : 0u;
        lua_pushnumber(L, entry ? gh->getInventory().countCarried(entry) : 0u);
        return 1;
    }
    // Not 1..19: the bank is addressed through this too - bankframe.lua asks
    // GetInventoryItemCount("player", BankButtonIDToInvSlotID(id)) for every
    // one of its twenty-eight slots, and those ids start at forty.
    if (!gh || uidStr != "player" || !inventorySlotItem(gh->getInventory(), slotId)) {
        lua_pushnumber(L, 0);
        return 1;
    }
    const auto& inv = gh->getInventory();
    const auto& slot = *inventorySlotItem(inv, slotId);
    // 0x005e9e40: a slot with no item object (0x00754390 none) falls through
    // to the one; the interface never shows it - every caller asks only where
    // GetInventoryItemTexture names something.
    if (slot.empty()) { lua_pushnumber(L, 1); return 1; }
    // A container (the object's type mask 0x4) is no stack: 0, so the bag bar
    // and the bank's bag row print no number (T406). One of the four worn bag
    // slots (index below 0x17) whose ItemSubClass row has DisplayFlags 0x4 - a
    // quiver, an ammunition pouch - answers what it holds (0x00754d00 with the
    // id -1 over that bag, every stack counted), 0 when empty.
    const auto* info = gh->getItemInfo(slot.item.itemId);
    const bool container = slot.item.bagSlots > 0 || (info && info->containerSlots > 0);
    if (container) {
        uint32_t held = 0;
        if (slotId >= 20 && slotId <= 23 && info) {
            const auto& flags = itemClassNames(gh).subclassDisplayFlags;
            const auto it = flags.find({info->itemClass, info->subClass});
            if (it != flags.end() && (it->second & 0x4u) != 0) {
                const int bag = slotId - 20;
                for (int i = 0; i < inv.getBagSize(bag); ++i)
                    if (const auto& s = inv.getBagSlot(bag, i); !s.empty()) held += s.item.stackCount;
            }
        }
        lua_pushnumber(L, held);
        return 1;
    }
    // A single item reports a stack of one rather than zero, which is how the
    // count is drawn: zero would print nothing where the client prints nothing
    // for one either, but the two mean different things to a caller.
    lua_pushnumber(L, slot.item.stackCount > 0 ? slot.item.stackCount : 1);
    return 1;
}

/// The item entry worn in an equipment slot by a unit that is not the player.
///
/// Everything about another player's gear arrives through inspect, and it
/// arrives as bare item entries with no inventory behind them. The three
/// GetInventoryItem* bindings answered nil for any unit but "player", which the
/// interface reads as an empty slot - so the inspect paperdoll drew every
/// square blank however well equipped the target was.
///
/// Only the inspect target answers (0x005e7a00, DAT_00c24220): its inspect
/// record where one came for it, else its visible-item fields (0x006de360).
/// Zero for anyone else, as 12340 has no gear for a unit not inspected.
static uint32_t inspectedItemEntry(game::GameHandler* gh, const std::string& uid, int slotId) {
    if (!gh || slotId < 1 || slotId > 19) return 0;
    const uint64_t guid = resolveUnitGuid(gh, uid);
    if (!guid || !gh->inventoryReadableFor(guid)) return 0;
    auto& cache = gh->inspectedPlayerItemEntriesRef();
    auto it = cache.find(guid);
    uint32_t entry = 0;
    if (it != cache.end()) {
        entry = it->second[static_cast<size_t>(slotId - 1)];
    } else {
        game::ItemLinkInstance row;
        if (!gh->visibleItemRecord(guid, slotId - 1, entry, row)) entry = 0;
    }
    // The name and icon come from the item cache, which will not have an entry
    // this client has never seen; asking queues the query.
    if (entry) gh->ensureItemInfo(entry);
    return entry;
}

static int lua_GetInventoryItemLink(lua_State* L) {
    auto* gh = getGameHandler(L);
    const char* uid = luaL_optstring(L, 1, "player");
    // A slot that is not a number is not an error, it is no slot.
    //
    // The real client answers nil and addons lean on that, because the idiom
    // for "this bag has an equipment slot only if it is not the backpack" is
    //
    //     local equipSlot = bag > 0 and ContainerIDToInventoryID(bag)
    //
    // which hands this `false` for the backpack. Bagnon_Forever's SaveBag does
    // exactly that, and luaL_checknumber raised inside its event handler - so
    // the cache that feeds every bag frame it draws never ran.
    if (!lua_isnumber(L, 2)) return luaReturnNil(L);
    int slotId = static_cast<int>(lua_tonumber(L, 2));
    // The bank is named through these too, at forty and up.
    if (!gh) { return luaReturnNil(L); }
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    // Slot 0 again, this time through 0x005ea270: the loaded entry goes to the
    // item record for the **entry** (0x0067ca30 asked with no guid), and the link
    // builder it then calls - 0x0061e360(entry, record+0x14, 0, 0, 0) - is handed
    // no guid either.  So the ammo square's link names an item the character is
    // not holding as a particular instance, which is what a link the sheet
    // rebuilds from a field has to look like, and it is nil when the records have
    // never seen the entry.
    if (slotId == 0) {
        const uint32_t ammo = uidStr == "player" ? gh->getAmmoId() : 0u;
        if (ammo == 0) return luaReturnNil(L);
        gh->ensureItemInfo(ammo);
        const auto* info = gh->getItemInfo(ammo);
        if (!info) return luaReturnNil(L);
        const uint32_t qi = info->quality < 8 ? info->quality : 1u;
        // No instance numbers - this is the link the client builds from the
        // record, through 0x0061e360, which is handed zeros for all six - but
        // the level at the end is not the item's, and 0x0061e290 appends its own
        // player's level to that link just as much as to an instance one.
        lua_pushstring(L, game::itemChatLink(ammo, qi, info->name, {},
                                             gh->getPlayerLevel()).c_str());
        return 1;
    }
    uint32_t itemId = 0;
    std::string name;
    uint32_t q = 1;
    // What the link says the item is wearing, which the client takes off the
    // item **object** rather than off its template: FUN_0061e3a0 hands the
    // builder entry = OBJECT_FIELD_ENTRY, the record's quality, then
    // 0x0061e290's format "%s|Hitem:%d:%d:%d:%d:%d:%d:%d:%d:%d|h[%s]|h%s" -
    // entry, enchant, three gems, a hard zero, property, seed, and a level.  The
    // enchant is item blob +0x40, ITEM_FIELD_ENCHANTMENT_1_1; the three gems are
    // +0x58/+0x64/+0x70, one per 0xc-spaced triple, which the descriptor records
    // at 0x00ac4800 name ENCHANTMENT_3_1, _4_1 and _5_1 - the very three sockets
    // entity_controller already reads, three triples past the enchant; the two
    // numbers after the zero are +0xd4 RANDOM_PROPERTIES_ID and +0xd0
    // PROPERTY_SEED, which WoWee keeps as randomPropertyId and suffixFactor.  All
    // six are read only while bit 3 of the flags at blob +0x3c is clear, and the
    // level is the viewer's own (0x0061e290 reads it off its own player object,
    // at unit blob +0xc0 = UNIT_FIELD_LEVEL).  GameHandler::itemLinkInstance
    // collects the six from the fields WoWee was sent; the record's property is
    // kept as a fallback for a slot whose item object never arrived.
    int32_t recordPropertyId = 0;
    uint64_t itemGuid = 0;
    // The instance numbers for a unit that is not this character come out of the
    // client's **record**, and which record depends on which unit it is: the one
    // in the inspect window has a row the inspect block wrote (0x006cdf30 -
    // entry, enchant, gems, property and seed in one run), and every other
    // player in range gets the row 0x006de360 builds straight out of the
    // visible-item fields, which names the entry and the permanent enchant and
    // nothing beyond that.  WoWee had only the first - and only its entry - so a
    // passing player's gear answered nil until an inspect had actually come back.
    game::ItemLinkInstance record;
    if (uidStr == "player") {
        const auto& inv = gh->getInventory();
        const game::ItemSlot* sp = inventorySlotItem(inv, slotId);
        if (!sp) { return luaReturnNil(L); }
        const auto& slot = *sp;
        if (slot.empty()) { return luaReturnNil(L); }
        itemId = slot.item.itemId;
        const auto* info = gh->getItemInfo(itemId);
        name = info ? info->name : slot.item.name;
        q = info ? info->quality : static_cast<uint32_t>(slot.item.quality);
        recordPropertyId = slot.item.randomPropertyId;
        itemGuid = slot.item.guid;
        // The temporary enchant is deliberately out of all of this: an oil or a
        // sharpening stone is not a property of the item, and the client's link
        // has no slot for it.
    } else {
        const uint64_t guid = resolveUnitGuid(gh, uidStr);
        // 0x005e7a00: the inspect target only.
        if (!gh->inventoryReadableFor(guid)) return luaReturnNil(L);
        itemId = gh->inspectedItemRecord(guid, slotId - 1, record);
        if (itemId) {
            // The name and the colour come from the item cache, which will not
            // have an entry this client has never seen; asking queues the query.
            // Nil until it answers is what the client does too - its leg calls
            // 0x0067ca30 for the item record and returns nothing when that has
            // no row for the entry yet.
            gh->ensureItemInfo(itemId);
        } else if (!gh->visibleItemRecord(guid, slotId - 1, itemId, record)) {
            return luaReturnNil(L);
        }
        const auto* info = gh->getItemInfo(itemId);
        if (!info) { return luaReturnNil(L); }
        name = info->name;
        q = info->quality;
        // The other units' leg is the six-argument builder 0x0061e290, and every
        // number past the entry comes out of that record: the enchant at +0x0c,
        // the three socket gems at +0x14/+0x18/+0x1c, then +0x3c read back as a
        // word (movzwl, which is why a prefix id reaches the link as 655xx) and
        // +0x40.  What the record holds is what the row carried, which is all of
        // it for inspected gear and entry plus enchant for a player the fields
        // alone named.
    }

    // The link's *text* is the record's name put through ITEM_SUFFIX_TEMPLATE:
    // 0x00706d70(out, size, entry, randomPropertyId) takes the localized name
    // at record+0x1f4, looks the property up - a positive id in the row range
    // DAT_00ad3ec4..DAT_00ad3ec0 reading column +0x1c, a negative one in
    // -DAT_00ad3ee4..DAT_00ad3ee8 reading +0x4 - and formats
    // "%1$s %2$s".  So the property string goes second, with a space, whether
    // the DBC calls it a prefix or a suffix; an empty row leaves the bare name.
    // One property value feeds both the number and the words: 0x0061e290 passes
    // the position-seven value straight to 0x00706d70, so a link cannot name one
    // roll of an item and carry another in its numbers.
    // The item object answers for this character's own gear; a unit that is not
    // this character was answered from the record above, and mixing the two -
    // taking an enchant from one row and a property from another - is not a
    // thing the client has a way to do.
    game::ItemLinkInstance inst = itemGuid != 0 ? gh->itemLinkInstance(itemGuid) : record;
    const int32_t property = inst.randomPropertyId != 0 ? inst.randomPropertyId
                                                        : recordPropertyId;
    inst.randomPropertyId = property;
    name = gh->itemNameWithProperty(name, property);

    uint32_t qi = q < 8 ? q : 1u;
    const std::string link = game::itemChatLink(itemId, qi, name, inst,
                                                gh->getPlayerLevel());
    lua_pushstring(L, link.c_str());
    return 1;
}

static int lua_GetInventoryItemID(lua_State* L) {
    auto* gh = getGameHandler(L);
    const char* uid = luaL_optstring(L, 1, "player");
    int slotId = static_cast<int>(luaL_checknumber(L, 2));
    // The bank is named through these too, at forty and up.
    if (!gh) { return luaReturnNil(L); }
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    if (uidStr != "player") {
        const uint32_t entry = inspectedItemEntry(gh, uidStr, slotId);
        if (!entry) { return luaReturnNil(L); }
        lua_pushnumber(L, entry);
        return 1;
    }

    // Slot 0 of the local player is the ammunition, and 0x005ea3e0 answers it
    // with nothing more than the field: internal slot -1 (see the note at
    // lua_GetInventoryItemCount) goes to 0x005e8300 - the blob's PLAYER_AMMO_ID
    // dword - and the entry it holds is the answer, with no item query in front
    // of it and no record behind it.  Zero in the field is nil, which is how the
    // sheet reads an empty square.
    if (slotId == 0) {
        const uint32_t ammo = gh->getAmmoId();
        if (ammo == 0) { return luaReturnNil(L); }
        lua_pushnumber(L, ammo);
        return 1;
    }

    const game::ItemSlot* sp = inventorySlotItem(gh->getInventory(), slotId);
    if (!sp || sp->empty()) { return luaReturnNil(L); }
    const auto& slot = *sp;
    lua_pushnumber(L, slot.item.itemId);
    return 1;
}

/// GetInventoryItemQuality(unit, slot) (0x005ea040): of the player, or
/// the unit inspected, the quality of the item in the slot - -1 for one
/// that is not equipment (InventoryType 0); the ammunition put in for
/// slot 0, the player's only. Nil where there is none or it is not in the
/// cache.
static int lua_GetInventoryItemQuality(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetInventoryItemQuality(\"unit\", slot)");
    std::string uid = lua_tostring(L, 1);
    toLowerInPlace(uid);
    if (!gh || !lua_isnumber(L, 2)) return luaReturnNil(L);
    const int slotId = static_cast<int>(lua_tonumber(L, 2));
    const bool self = resolveUnitGuid(gh, uid) == gh->getPlayerGuid();
    uint32_t entry = 0;
    if (slotId == 0) {
        const uint16_t ammo = game::fieldIndex(game::UF::PLAYER_AMMO_ID);
        const auto player = gh->getEntityManager().getEntity(gh->getPlayerGuid());
        if (self && player && ammo != 0xFFFF) entry = player->getField(ammo);
        if (entry != 0) gh->ensureItemInfo(entry);
    } else if (self) {
        const game::ItemSlot* sp = inventorySlotItem(gh->getInventory(), slotId);
        entry = sp && !sp->empty() ? sp->item.itemId : 0;
    } else {
        entry = inspectedItemEntry(gh, uid, slotId);
    }
    const auto* info = entry != 0 ? gh->getItemInfo(entry) : nullptr;
    // Asked for when not cached; the answer raises UNIT_INVENTORY_CHANGED for
    // the player whichever unit asked (0x005e7660).
    if (entry != 0 && (!info || !info->valid)) askItemForEvent(gh, entry, "UNIT_INVENTORY_CHANGED", {"player"});
    if (!info) return luaReturnNil(L);
    lua_pushnumber(L, info->inventoryType == 0 ? -1 : static_cast<int>(info->quality));
    return 1;
}

static int lua_GetInventoryItemTexture(lua_State* L) {
    auto* gh = getGameHandler(L);
    const char* uid = luaL_optstring(L, 1, "player");
    // A slot that is not a number is not an error, it is no slot.
    //
    // The real client answers nil and addons lean on that, because the idiom
    // for "this bag has an equipment slot only if it is not the backpack" is
    //
    //     local equipSlot = bag > 0 and ContainerIDToInventoryID(bag)
    //
    // which hands this `false` for the backpack. Bagnon_Forever's SaveBag does
    // exactly that, and luaL_checknumber raised inside its event handler - so
    // the cache that feeds every bag frame it draws never ran.
    if (!lua_isnumber(L, 2)) return luaReturnNil(L);
    int slotId = static_cast<int>(lua_tonumber(L, 2));
    // 1..19 is head through tabard; 20..23 are the four bag slots. The bag bar
    // buttons ask about those four, and stopping at 19 answered "no bag" for
    // every one of them.
    // Equipment and the bank both. bankframe.lua draws its twenty-eight slots
    // with GetInventoryItemTexture("player", BankButtonIDToInvSlotID(id)), and
    // those ids land at forty and up - so a bound of NUM_SLOTS answered nil for
    // every one and the bank read as empty while bankSlots_ held the items.
    if (!gh) { return luaReturnNil(L); }
    std::string uidStr(uid);
    toLowerInPlace(uidStr);
    // Slot 0 is the ammunition, and 0x005e9bc0 needs three things before it
    // answers with an icon: the field non-zero, the entry **carried** non-zero -
    // the same 0x00754d00 walk the count binding does, so a hunter who has run
    // out of arrows gets a blank square even with the entry still loaded - and a
    // record for the entry, whose icon is then formatted under the icon prefix.
    // No record answers nil, which is also how PaperDollItemSlotButton_Update
    // reads "no item"; an unresolved icon texture falls back to the question mark
    // the rest of this family uses, because the client's own tail still returns a
    // string there and the square counts as holding something either way.
    if (slotId == 0) {
        const uint32_t ammo = uidStr == "player" ? gh->getAmmoId() : 0u;
        if (ammo == 0 || gh->getInventory().countCarried(ammo) == 0) return luaReturnNil(L);
        gh->ensureItemInfo(ammo);
        const auto* info = gh->getItemInfo(ammo);
        if (!info) return luaReturnNil(L);
        const std::string path = info->displayInfoId ? gh->getItemIconPath(info->displayInfoId)
                                                     : std::string();
        lua_pushstring(L, path.empty() ? "Interface\\Icons\\INV_Misc_QuestionMark"
                                       : path.c_str());
        return 1;
    }
    if (!inventorySlotItem(gh->getInventory(), slotId)) { return luaReturnNil(L); }
    if (uidStr != "player") {
        const uint32_t entry = inspectedItemEntry(gh, uidStr, slotId);
        const auto* info = entry ? gh->getItemInfo(entry) : nullptr;
        if (!info || !info->displayInfoId) { return luaReturnNil(L); }
        const std::string path = gh->getItemIconPath(info->displayInfoId);
        lua_pushstring(L, path.empty() ? "Interface\\Icons\\INV_Misc_QuestionMark"
                                       : path.c_str());
        return 1;
    }

    const auto& inv = gh->getInventory();
    const auto& slot = *inventorySlotItem(inv, slotId);
    if (slot.empty()) { return luaReturnNil(L); }

    // Nil here means "empty slot" to the interface: PaperDollItemSlotButton_Update
    // draws the slot's background art instead of an item. Returning it for a
    // slot that holds something is why every equipped item - the bags on the
    // bag bar, and every square of the character sheet - looked unequipped.
    uint32_t displayId = slot.item.displayInfoId;
    if (displayId == 0) {
        if (const auto* info = gh->getItemInfo(slot.item.itemId)) displayId = info->displayInfoId;
    }
    const std::string icon = displayId ? gh->getItemIconPath(displayId) : std::string();
    lua_pushstring(L, icon.empty() ? "Interface\\Icons\\INV_Misc_QuestionMark"
                                   : icon.c_str());
    return 1;
}

/// ContainerIDToInventoryID(bagID) → the equipment slot that bag is worn in.
///
/// Bags 1 through 4 are inventory slots 20 through 23. The bag portrait button
/// asks for this to put the bag's own tooltip on itself, and left undefined the
/// call answered nil, which asked for the tooltip of no slot at all.
static int lua_ContainerIDToInventoryID(lua_State* L) {
    // 0x005d6f60: a number, and one naming a bag (1-11).
    if (!lua_isnumber(L, 1))
        return luaL_error(L, "Usage: ContainerIDToInventoryID(containerID)");
    if (static_cast<uint32_t>(luaToClientInt(L, 1)) - 1u >= 11u)
        return luaL_error(L, "ContainerIDToInventoryID(): invalid container ID");
    // Bags 1-4 sit in slots 20-23, the bank's 5-11 in 68-74.
    const int bag = luaToClientInt(L, 1);
    lua_pushnumber(L, bag <= 4 ? bag + 19 : bag + 63);
    return 1;
}

/// GetBagName(bagID) → the name of the bag in that slot, or nil for an empty
/// one. The container frame's title is this, and so is the bag button's
/// tooltip.
///
/// 0x005d8c70: the backpack (0) is the global string BACKPACK_TOOLTIP, looked
/// up like any other (0x00819d40) - "Rucksack" in a German client. Bags 1 to
/// 11, the four worn and the seven in the bank, are the name of the item in
/// that slot, from the item cache; no item there, or one not answered yet, is
/// nil. This answered the English "Backpack" for the first and the literal
/// "Bag" for every worn bag, so a German backpack was titled in English and
/// every bag was called "Bag"; the bank's bags had no name at all.
static int lua_GetBagName(lua_State* L) {
    // 0x005d8c70: the backpack's BACKPACK_TOOLTIP, else the name of the bag
    // in that slot - the four worn and the seven in the bank - or nil while
    // the bag or its template is not known.
    if (!lua_isnumber(L, 1))
        return luaL_error(L, "Usage: GetBagName(index)");
    auto* gh = getGameHandler(L);
    const int bag = luaToClientInt(L, 1);
    if (bag == 0) {
        lua_getglobal(L, "BACKPACK_TOOLTIP");
        if (!lua_isstring(L, -1)) { lua_pop(L, 1); lua_pushstring(L, "Backpack"); }
        return 1;
    }
    if (!gh || bag < 1 || bag > 11) { return luaReturnNil(L); }
    const auto& inv = gh->getInventory();
    const game::ItemSlot& item = bag <= 4 ? inv.getEquipSlot(static_cast<game::EquipSlot>(
                                                static_cast<int>(game::EquipSlot::BAG1) + bag - 1))
                                          : inv.getBankBagItem(bag - 5);
    const auto* info = item.empty() ? nullptr : gh->getItemInfo(item.item.itemId);
    if (!info || !info->valid) { return luaReturnNil(L); }
    lua_pushstring(L, info->name.c_str());
    return 1;
}

/// SetBagPortraitTexture(texture, bagID) - the bag's own icon on the frame
/// that opens it.
///
/// The backpack has no item behind it and keeps the pack icon. Bags 1 to 4 are
/// worn in equipment slots 20 to 23, so the icon is the equipped bag's own -
/// which is why every open bag used to wear the same generic pack.
static int lua_SetBagPortraitTexture(lua_State* L) {
    // 0x005d7180: the slot as a number; one past the eleven bags is an error,
    // one below them does nothing.
    if (!lua_isnumber(L, 2))
        return luaL_error(L, "Usage: SetBagPortraitTexture(texture, slot)");
    if (luaToClientInt(L, 2) - 1 >= 11)
        return luaL_error(L, "Invalid slot in SetBagPortraitTexture");
    if (!lua_istable(L, 1)) return 0;
    const int bag = static_cast<int>(luaL_optnumber(L, 2, 0));

    std::string icon = "Interface\\Buttons\\Button-Backpack-Up";
    if (bag >= 1 && bag <= 4) {
        if (auto* gh = getGameHandler(L)) {
            const auto& slot = gh->getInventory().getEquipSlot(
                static_cast<game::EquipSlot>(static_cast<int>(game::EquipSlot::BAG1) + bag - 1));
            if (!slot.empty()) {
                uint32_t displayId = slot.item.displayInfoId;
                if (displayId == 0) {
                    if (const auto* info = gh->getItemInfo(slot.item.itemId)) {
                        displayId = info->displayInfoId;
                    }
                }
                const std::string resolved =
                    displayId ? gh->getItemIconPath(displayId) : std::string();
                if (!resolved.empty()) icon = resolved;
            }
        }
    }

    lua_getfield(L, 1, "SetTexture");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return 0; }
    lua_pushvalue(L, 1);
    lua_pushstring(L, icon.c_str());
    lua_call(L, 2, 0);
    return 0;
}

/// Where the cursor's item sits, in the numbering the server uses. The same
/// translation the pickup bindings do; here so the two "put it in a container"
/// calls below can reach it.
static bool heldWireSlot(uint8_t& bag, uint8_t& slot) {
    const auto& held = cursorItemSlot();
    if (held.equipped) {
        bag = 0xFF;
        slot = static_cast<uint8_t>(held.slot - 1);
        return true;
    }
    if (held.bag == 0) {   // the backpack
        bag = 0xFF;
        slot = static_cast<uint8_t>(game::slots::backpackWireSlot(held.slot - 1));
        return true;
    }
    if (held.bag >= 1 && held.bag <= game::slots::kWornBagCount) {
        bag = static_cast<uint8_t>(game::slots::wornBagContainer(held.bag - 1));
        slot = static_cast<uint8_t>(held.slot - 1);
        return true;
    }
    // The bank, which this knew nothing about: it named the backpack, the
    // four worn bags and the paperdoll, and answered no to everything else.
    //
    // So a bag picked up in the bank and dropped on a bank bag slot was
    // refused before anything looked at where it was going, and the button
    // fell through to opening whatever was already there. Every route in was
    // affected - PutItemInBag, PutItemInBackpack - which is why a bag could
    // be dragged out of the bank and not into it.
    //
    // The bank's own squares are player inventory slots, so they go as the
    // equipment container and a wire slot, the same shape the backpack uses.
    // A bank bag is a container of its own, like a worn one.
    //
    // Tested on the slot as well as the container: an empty cursor is
    // recorded as container -1 with slot 0, and the bank is container -1
    // with a slot from one up, so the container alone cannot tell an item
    // taken from the bank from no item at all.
    if (held.bag == kBankContainer && held.slot >= 1) {
        bag = 0xFF;
        slot = static_cast<uint8_t>(game::slots::bankGeneralWireSlot(held.slot - 1));
        return true;
    }
    if (isBankBagContainer(held.bag)) {
        bag = static_cast<uint8_t>(
            game::slots::bankBagContainer(held.bag - kFirstBankBagContainer));
        slot = static_cast<uint8_t>(held.slot - 1);
        return true;
    }
    // An empty cursor, or an item with no source a swap can name - one
    // picked up off an action bar, which is a reference rather than the item.
    return false;
}

/// PutItemInBag(inventoryID) - put what the cursor is holding into that bag.
///
/// The bag buttons along the bottom bar call this before deciding what a click
/// meant: an empty cursor answers false and the button opens the bag instead,
/// which is why a no-op behaved correctly for a plain click and did nothing at
/// all for a click that was carrying something.
static int lua_PutItemInBag(lua_State* L) {
    auto* gh = getGameHandler(L);
    const int inventoryId = static_cast<int>(luaL_optnumber(L, 1, 0));
    uint8_t srcBag = 0, srcSlot = 0;
    // The bank's bag row as well as the worn one. BankFrameItemButtonBag_OnClick
    // opens with PutItemInBag(self:GetInventorySlot()) and falls through to
    // ToggleBag when it answers false, so a bank bag slot refused here meant a
    // bag on the cursor clicked onto one did nothing but open whatever was
    // already in it. The drag path handled them all along; the click did not.
    const int wornIndex = inventoryId - 20;                                    // 0-3
    const int bankIndex = inventoryId - game::slots::firstBankBagInventorySlot();  // 0-6
    const bool isWorn = wornIndex >= 0 && wornIndex < game::Inventory::NUM_BAG_SLOTS;
    const bool isBank = bankIndex >= 0 && bankIndex < game::slots::bankBagCount();
    // 0x005e8d30: the player in control (0x00bcfb8c; a taxi does not do).
    if (gh && !gh->playerInControl()) {
        LOG_WARNING("PutItemInBag: the player has no control of itself - nothing done (0x005e8d30)");
        lua_pushboolean(L, 0);
        return 1;
    }
    // 0x005e8d30: a bank bag slot (0x43..0x49) only while a banker is open.
    if (!gh || (!isWorn && !isBank) || (isBank && !gh->isBankOpen())) {
        lua_pushboolean(L, 0);
        return 1;
    }
    const int bagIndex = isWorn ? wornIndex : bankIndex;
    const auto& inv = gh->getInventory();
    const int targetContainer = isWorn ? game::slots::wornBagContainer(bagIndex)
                                       : game::slots::bankBagContainer(bagIndex);
    const uint64_t targetBagGuid =
        gh->getInventoryHandler() ? gh->getInventoryHandler()->containerGuid(static_cast<uint8_t>(targetContainer)) : 0;
    // 0x005e8d30 with a bag in the slot and no item on the cursor but a
    // vendor's (cursor type 5): bought into that bag (0x005e79d0 ->
    // 0x006d2ea0, CMSG_BUY_ITEM_IN_SLOT, slot 255, one), the cursor put
    // down, and false - the button goes on to its own click.
    if (targetBagGuid != 0 && !itemObjectLocked(gh, targetBagGuid)) {
        if (const int merchantIndex = cursorMerchantIndex(); merchantIndex > 0) {
            const auto& items = gh->getVendorItems().items;
            if (gh->getVendorGuid() != 0 && merchantIndex <= static_cast<int>(items.size())) {
                const auto& vi = items[static_cast<size_t>(merchantIndex - 1)];
                gh->buyItemInSlot(gh->getVendorGuid(), vi.itemId, vi.slot, static_cast<uint8_t>(targetContainer),
                                  0xFF, 1);
            }
            clearCursor(L);
            lua_pushboolean(L, 0);
            return 1;
        }
    }
    if (!heldWireSlot(srcBag, srcSlot)) {
        lua_pushboolean(L, 0);
        return 1;
    }
    // 0x005ea780 -> 0x005e8d30 -> SwapItems (0x006df890, kind 0x16).
    if (!taint::allowed(L, 0x16)) return 0;
    // 0x005e8d30: a bag in the slot that is locked (+0x394 bit 0x1) - the
    // one on the cursor itself among them - takes nothing: the cursor is put
    // back (0x00519280(1, 1)) and the click counts as done.
    if (targetBagGuid != 0 && itemObjectLocked(gh, targetBagGuid)) {
        clearCursor(L);
        lua_pushboolean(L, 1);
        return 1;
    }

    // A bag dropped on a bag slot changes places with what is worn there, it
    // does not go inside it. Without this the loop below found a free slot in
    // the target bag and posted the held bag into it, so replacing one bag
    // with another was not expressible: the only outcomes were equipping into
    // an empty slot or being swallowed by a full one.
    const auto& cursor = cursorItemSlot();
    // Both ends worn: that pair has its own verb, which moves the bags locally
    // as well as sending the swap. A worn bag onto a bank slot, or either way
    // round with the bank, is the ordinary item move below.
    const bool holdingWornBag = cursor.equipped && cursor.slot >= 20 && cursor.slot <= 23;
    if (holdingWornBag && isWorn) {
        const int fromIndex = cursor.slot - 20;
        if (fromIndex != bagIndex) {
            gh->swapBagSlots(fromIndex, bagIndex);
        }
        // The whole cursor put down (0x00519280): GetCursorInfo and
        // CursorHasItem read the cursor's kind, which clearing this slot
        // alone left holding the item (T351).
        clearCursor(L);
        lua_pushboolean(L, 1);
        return 1;
    }

    const int size = isWorn ? inv.getBagSize(bagIndex) : inv.getBankBagSize(bagIndex);
    // An empty bag slot equips the held bag rather than swallowing it.
    //
    // getBagSize is zero when nothing is worn in this slot, so the loop below
    // - which finds a free content slot inside the equipped bag - had nothing
    // to iterate and fell straight through, doing nothing. Dropping a bag onto
    // an empty bag slot therefore looked dead. This is the equip: swap the held
    // item into the worn-bag equipment slot, the same move PickupBagFromSlot's
    // own drop makes, with 0xFF for the equipment container.
    if (size == 0) {
        // A bind-on-equip bag is parked for EQUIP_BIND and stays in the hand
        // until the answer (dropCursorAfterMove); EquipPendingItem puts it down.
        const size_t parked = parkedEquipMoves(L);
        gh->swapContainerItems(srcBag, srcSlot, 0xFF,
                               static_cast<uint8_t>(game::slots::toWireSlot(inventoryId)));
        dropCursorAfterMove(L, parked);
        lua_pushboolean(L, 1);
        return 1;
    }
    // 0x005e8d30: an item already inside this bag is only put back
    // (0x00519280(1, 1)).
    if (srcBag == static_cast<uint8_t>(targetContainer)) {
        clearCursor(L);
        lua_pushboolean(L, 1);
        return 1;
    }
    // A bag on the cursor (the item object a container, OBJECT_FIELD_TYPE
    // 0x4) changes places with the worn one (0x006df890), as one from the
    // bag bar does - it does not go inside.
    if (const auto* held = gh->getItemInfo(cursorItemId()); held && held->containerSlots > 0) {
        const size_t parked = parkedEquipMoves(L);
        gh->swapContainerItems(srcBag, srcSlot, 0xFF,
                               static_cast<uint8_t>(game::slots::toWireSlot(inventoryId)));
        dropCursorAfterMove(L, parked);
        lua_pushboolean(L, 1);
        return 1;
    }
    // Part of a stack on the cursor (0x00bd0770): CMSG_SPLIT_ITEM into the
    // bag at slot 255 with the amount (0x006db9d0, T563).
    if (const uint32_t part = cursorSplitCount(); part > 0) {
        gh->splitItemTo(srcBag, srcSlot, static_cast<uint8_t>(targetContainer), 0xFF, part);
        clearCursor(L);
        lua_pushboolean(L, 1);
        return 1;
    }
    // Into the bag, wherever the server puts it: CMSG_AUTOSTORE_BAG_ITEM
    // (0x005e8d30 -> 0x006dbae0), source bag and slot and the bag. A slot
    // chosen here and swapped into never joined a stack already in the bag,
    // and a full bag said nothing where the server says it is full.
    if (game::wireOpcode(game::Opcode::CMSG_AUTOSTORE_BAG_ITEM) != 0xFFFF) {
        const int container = isWorn ? game::slots::wornBagContainer(bagIndex)
                                     : game::slots::bankBagContainer(bagIndex);
        network::Packet packet(game::wireOpcode(game::Opcode::CMSG_AUTOSTORE_BAG_ITEM));
        packet.writeUInt8(srcBag);
        packet.writeUInt8(srcSlot);
        packet.writeUInt8(static_cast<uint8_t>(container));
        gh->sendInterfaceRequest(packet);
        clearCursor(L);
        lua_pushboolean(L, 1);
        return 1;
    }
    // Held, but nowhere to put it - still "had an item", so the button does not
    // fall through to opening the bag.
    lua_pushboolean(L, 1);
    return 1;
}

/// PutItemInBackpack() - the same, for the backpack.
static int lua_PutItemInBackpack(lua_State* L) {
    auto* gh = getGameHandler(L);
    uint8_t srcBag = 0, srcSlot = 0;
    // 0x005ea7f0 -> 0x005e8d30: the player in control (0x00bcfb8c; a taxi
    // does not do), or nil.
    if (gh && !gh->playerInControl()) {
        LOG_WARNING("PutItemInBackpack: the player has no control of itself - nothing done (0x005e8d30)");
        luaPushOneOrNil(L, 0);
        return 1;
    }
    if (!gh || !heldWireSlot(srcBag, srcSlot)) {
        luaPushOneOrNil(L, 0);
        return 1;
    }
    // 0x005e8d30(0xff): an item already in the backpack (slots 23-38) is
    // only put back (0x00519280(1, 1)).
    if (srcBag == 0xFF && srcSlot >= 23 && srcSlot <= 38) {
        clearCursor(L);
        luaPushOneOrNil(L, 1);
        return 1;
    }
    // Part of a stack on the cursor (0x00bd0770) is split into the backpack,
    // the realm choosing the slot: CMSG_SPLIT_ITEM to 255/255 with the
    // amount (0x006db9d0) - not the whole stack stored (T563).
    if (const uint32_t part = cursorSplitCount(); part > 0) {
        gh->splitItemTo(srcBag, srcSlot, 0xFF, 0xFF, part);
        clearCursor(L);
        luaPushOneOrNil(L, 1);
        return 1;
    }
    // Anything else goes as CMSG_AUTOSTORE_BAG_ITEM to bag 255 (0x006dbae0):
    // the realm stacks it or finds the slot, and says when there is none -
    // this picked a free slot itself and swapped into it, silent when full.
    if (game::wireOpcode(game::Opcode::CMSG_AUTOSTORE_BAG_ITEM) != 0xFFFF) {
        network::Packet packet(game::wireOpcode(game::Opcode::CMSG_AUTOSTORE_BAG_ITEM));
        packet.writeUInt8(srcBag);
        packet.writeUInt8(srcSlot);
        packet.writeUInt8(0xFF);
        gh->sendInterfaceRequest(packet);
    }
    // 0x00519280(0, 1): the cursor emptied.
    clearCursor(L);
    luaPushOneOrNil(L, 1);
    return 1;
}

/// ResetCursor() - hand the pointer back from whatever cursor a script put on
/// it (SetCursor). Nothing to do with the item the cursor is carrying: the
/// binding is FUN_00616920, which only restores the cursor kind, and it is the
/// very call SetCursor(nil) makes (`call 0x616920` at 0x0051086c).
///
/// The interface calls it constantly - after every drag (containerframe, bank,
/// trade, loot), after every tooltip (gametooltip, merchantframe, paperdoll),
/// and from uiparent.lua's CursorUpdate as the other half of a pair with
/// SetCursor("INSPECT_CURSOR").
static int lua_ResetCursor(lua_State* L) {
    (void)L;
    wowee::ui::frameXmlSetScriptCursor(wowee::ui::kCursorKindNone);
    return 0;
}

/// Coin as words, for the name of the money slot: GOLD_AMOUNT, SILVER_AMOUNT
/// and COPPER_AMOUNT, one to a line (0x00588430 -> 0x007e7d80 with "\n"), so
/// a German client reads "20 Silber" where this wrote "20 Silver". Empty
/// denominations are left out.
static std::string lootCoinText(uint32_t copper) {
    return game::interface_text::moneyText(copper, [](const char* key, const char* enUS) {
        return game::interfaceString(key, enUS);
    }, "\n");
}

/// Money occupies a loot slot in the interface but not on the wire.
///
/// The real client shows coin as the first slot when there is any, with the
/// items after it, and the loot frame asks LootSlotIsCoin which one it is
/// looking at. The server numbers only the items, so every slot here is
/// translated before it is sent - which LootSlot already did by carrying
/// LootItem::slotIndex rather than the display position.
static bool lootHasCoin(game::GameHandler* gh) {
    return gh && gh->isLootWindowOpen() && gh->getCurrentLoot().hasCoinSlot();
}

/// The item behind a display slot, or null when the slot is the coin or past
/// the end.
static const game::LootItem* lootItemAtSlot(game::GameHandler* gh, int slot) {
    if (!gh || !gh->isLootWindowOpen() || slot < 1) return nullptr;
    const auto& loot = gh->getCurrentLoot();
    const int itemIndex = lootHasCoin(gh) ? slot - 1 : slot;   // 1-based already
    if (itemIndex < 1 || itemIndex > static_cast<int>(loot.items.size())) return nullptr;
    const auto& item = loot.items[itemIndex - 1];
    return item.looted ? nullptr : &item;
}

// LootSlotIsCoin(slot) → whether this slot is the money
static int lua_LootSlotIsCoin(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: LootSlotIsCoin(slot)");   // 0x00588810
    auto* gh = getGameHandler(L);
    const int slot = static_cast<int>(luaL_optnumber(L, 1, 0));
    // 0x00588810 asks for money still there (`0 < money`): once taken, the
    // slot keeps its place but is no longer coin - the loot frame would
    // otherwise ask GetLootSlotInfo for a quality the empty slot lacks.
    const bool coinLeft = gh && gh->isLootWindowOpen() && gh->getCurrentLoot().goldLeft();
    luaPushOneOrNil(L, (coinLeft && slot == 1) ? 1 : 0);
    return 1;
}

// LootSlotIsItem(slot) → whether this slot is a real item
static int lua_LootSlotIsItem(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: LootSlotIsItem(slot)");   // 0x00588750
    luaPushOneOrNil(L, lootItemAtSlot(getGameHandler(L),
                                      static_cast<int>(luaL_optnumber(L, 1, 0))) ? 1 : 0);
    return 1;
}

// IsFishingLoot() → whether this came out of the water
static int lua_IsFishingLoot(lua_State* L) {
    auto* gh = getGameHandler(L);
    // 0x005888e0: the loot type SMSG_LOOT_RESPONSE carried (0x006d53b0 reads
    // the byte after the guid and 0x005896b0 keeps it, 0x00bfa68c) is 3,
    // LOOT_FISHING. 2 is pickpocketing: a pickpocket's loot frame took the
    // fishing look and sound, a catch the plain one.
    const bool fishing = gh && gh->isLootWindowOpen() &&
                         gh->getCurrentLoot().lootType == 3;
    luaPushOneOrNil(L, fishing ? 1 : 0);
    return 1;
}

static int lua_GetNumLootItems(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh || !gh->isLootWindowOpen()) { return luaReturnZero(L); }
    // Coin counts as a slot, which is what the loot frame iterates over.
    // The items up to the last one still there (0x00588190: the highest
    // slot holding an item, plus one) - taking the last items lowers it.
    const auto& items = gh->getCurrentLoot().items;
    size_t last = 0;
    for (size_t i = 0; i < items.size(); ++i)
        if (!items[i].looted) last = i + 1;
    lua_pushnumber(L, static_cast<lua_Number>(last + (lootHasCoin(gh) ? 1 : 0)));
    return 1;
}

// GetLootSlotInfo(slot) → texture, name, quantity, quality, locked
//
// 0x00588570 always answers five values: the slot's icon (0x00588380, nil for
// none), its name (0x00588430, "" for none), the count, the quality
// (0x00588310) and 1 where the slot is locked (type 3). A slot of the table
// with no item - taken, or past the last - has quality -1 (the item cache
// answers nothing for entry 0), as has an item not in the cache, whose name is
// "" (0x00706d70); past the table's 18 rows, or with no loot, the quality is 0.
// The coin slot, once taken (money -1), is nil, "", 0, 0, nil.
static int lua_GetLootSlotInfo(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetLootSlotInfo(slot)");   // 0x00588570
    auto* gh = getGameHandler(L);
    const long long slot = std::llround(lua_tonumber(L, 1)); // 1-indexed
    const auto none = [L](double quality) {
        lua_pushnil(L);
        lua_pushstring(L, "");
        lua_pushnumber(L, 0);
        lua_pushnumber(L, quality);
        lua_pushnil(L);
        return 5;
    };
    if (!gh || !gh->isLootWindowOpen()) return none(0);
    const auto& loot = gh->getCurrentLoot();
    if (lootHasCoin(gh) && slot == 1) {
        // Taken: the slot stays, empty (0x00589140 sets the money to -1).
        if (loot.goldLooted) return none(0);
        // The coin slot describes itself (0x00588570): an icon by the amount
        // (0x007e7cc0), the amount as the name, one unit to a line
        // (0x007e7d80 with "\n"), and quantity and quality both zero - the
        // loot frame draws a count over anything above one, and the copper
        // amount was drawn there.
        lua_pushstring(L, coinIconPath(static_cast<int64_t>(loot.gold)).c_str());
        lua_pushstring(L, lootCoinText(loot.gold).c_str());
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 0);
        luaPushOneOrNil(L, 0);
        return 5;
    }
    const long long row = slot - (lootHasCoin(gh) ? 2 : 1);
    if (row < 0 || row >= 18) return none(0);
    const auto* itemPtr = lootItemAtSlot(gh, static_cast<int>(slot));
    if (!itemPtr) return none(-1);
    const auto& item = *itemPtr;
    const auto* info = gh->getItemInfo(item.itemId);
    if (info && !info->valid) info = nullptr;

    // texture - the icon of the slot's own display id (0x00588380 reads the
    // row's, not the cache's), INV_Misc_QuestionMark where it has none.
    std::string icon = item.displayInfoId != 0 ? gh->getItemIconPath(item.displayInfoId) : std::string();
    if (icon.empty() && info && info->displayInfoId != 0) icon = gh->getItemIconPath(info->displayInfoId);
    if (icon.empty()) icon = "Interface\\Icons\\INV_Misc_QuestionMark";
    lua_pushstring(L, icon.c_str());

    // name - with what the item rolled: 0x00588430 names it by 0x00706d70
    // with the slot's random property (SMSG_LOOT_RESPONSE's fifth dword), so a
    // green 'of the Bear' reads so in the loot window. "" while not cached.
    if (info && !info->name.empty())
        lua_pushstring(L, gh->itemNameWithProperty(info->name, static_cast<int32_t>(item.randomPropertyId)).c_str());
    else lua_pushstring(L, "");

    lua_pushnumber(L, item.count);                           // quantity
    lua_pushnumber(L, info ? static_cast<double>(info->quality) : -1.0);   // quality
    // locked - the row the loot window draws in red. SMSG_LOOT_RESPONSE's slot
    // type is stored raw, and 0x00588570 answers 1 for LOCKED (3)
    // alone. A roll still running (1) and a master looter's item (2) draw as
    // ordinary loot; LootSlot answers those with their own line or the
    // candidate menu.
    constexpr uint8_t kLocked = 3;
    luaPushOneOrNil(L, item.lootSlotType == kLocked ? 1 : 0);
    return 5;
}

// GetLootSlotLink(slot) → itemLink
static int lua_GetLootSlotLink(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetLootSlotLink(slot)");   // 0x005886d0
    auto* gh = getGameHandler(L);
    int slot = static_cast<int>(luaL_checknumber(L, 1));
    if (!gh || !gh->isLootWindowOpen()) { return luaReturnNil(L); }
    const auto* itemPtr = lootItemAtSlot(gh, slot);
    if (!itemPtr) { return luaReturnNil(L); }   // coin has no link
    const auto& item = *itemPtr;
    const auto* info = gh->getItemInfo(item.itemId);
    if (!info || info->name.empty()) { return luaReturnNil(L); }

    uint32_t qi = info->quality < 8 ? info->quality : 1u;
    // 0x005884a0: the link carries the slot's random property and its seed
    // (the fifth and fourth dwords of the slot in SMSG_LOOT_RESPONSE) - its
    // tooltip is the item that dropped, not the bare template.
    game::ItemLinkInstance rolled;
    rolled.randomPropertyId = static_cast<int32_t>(item.randomPropertyId);
    rolled.seed = item.randomSuffix;
    const std::string link = game::itemChatLink(
        item.itemId, qi, gh->itemNameWithProperty(info->name, rolled.randomPropertyId), rolled, gh->getPlayerLevel());
    lua_pushstring(L, link.c_str());
    return 1;
}

// LootSlot(slot) - take item from loot
static int lua_LootSlot(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: LootSlot(slot)");   // 0x00589520
    auto* gh = getGameHandler(L);
    int slot = static_cast<int>(luaL_checknumber(L, 1));
    if (!gh || !gh->isLootWindowOpen()) return 0;
    if (lootHasCoin(gh) && slot == 1) {
        // 0x00589140: CMSG_LOOT_MONEY, and the money is -1 at once - the
        // coin slot empty, LOOT_SLOT_CLEARED 1, the loot closed when nothing
        // is left - without waiting for SMSG_LOOT_CLEAR_MONEY.
        if (gh->getCurrentLoot().goldLeft()) gh->lootMoney();
        return 0;
    }
    if (const auto* item = lootItemAtSlot(gh, slot)) {
        // 0x00589140: by the slot's type in the loot response - a roll still
        // going (1) and a locked slot (3) are refused with their lines, and a
        // master looter's slot (2) opens the candidate menu rather than take
        // the item.
        switch (item->lootSlotType) {
            case 1:
                gh->playGameErrorSound("ERR_LOOT_ROLL_PENDING");
                gh->addUIError(game::interfaceString("ERR_LOOT_ROLL_PENDING",
                                                     "That item is still being rolled for"));
                return 0;
            case 3:
                gh->playGameErrorSound("ERR_LOOT_CANT_LOOT_THAT");
                gh->addUIError(game::interfaceString("ERR_LOOT_CANT_LOOT_THAT",
                                                     "You can't loot that item."));
                return 0;
            case 2:
                gh->fireAddonEvent("OPEN_MASTER_LOOT_LIST", {});
                return 0;
            default: break;
        }
        // An item the cache does not know is not taken (0x00589140: no
        // template, nothing sent).
        if (const auto* info = gh->getItemInfo(item->itemId); !info || !info->valid) return 0;
        // The server's own slot number, not the position on screen.
        gh->lootItem(item->slotIndex);
    }
    return 0;
}

// CloseLoot() - close loot window
// CloseLoot(noUI) (0x005888b0 -> 0x00523640): the argument is the interface
// saying its loot frame could not be shown - LootFrame answers LOOT_OPENED
// with CloseLoot(1) when it stays hidden - and, read by 0x00815500 as a
// truth (a number counts when it is not zero), it has the release said as
// ERR_LOOT_NO_UI. Only for loot that was open: with none, nothing is said.
static int lua_CloseLoot(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const bool noUI = lua_type(L, 1) == LUA_TNUMBER ? lua_tonumber(L, 1) != 0
                                                    : luaClientSwitchArg(L, 1, false);
    if (noUI && gh->isLootWindowOpen()) {
        gh->playGameErrorSound("ERR_LOOT_NO_UI");
        gh->addUIError(game::interfaceString("ERR_LOOT_NO_UI", "You can't loot right now."));
    }
    gh->closeLoot();
    return 0;
}

// --- Group loot rolls ---
//
// The roll window opens on START_LOOT_ROLL, which this client fires, and then
// asked three questions it had no answer to: what is being rolled for, how long
// is left, and - when a button was pressed - nothing happened, because
// RollOnLoot did not exist. So the window appeared over a roll the player could
// watch and not take part in, and passed by default when the timer ran out on
// the server.
//
// All of it was already here. SMSG_LOOT_START_ROLL is parsed into a
// LootRollEntry with the item, the quality, the countdown and the mask of which
// buttons the server will accept, and sendLootRoll addresses the reply by the
// object and slot the roll came from.
//
// One roll at a time is all this client keeps, which is the same limit its own
// window has. The roll id is the loot slot plus one - stable for the length of
// the roll, never zero, and checked rather than trusted, so a frame left over
// from a previous roll is told there is nothing there and hides itself instead
// of answering about the wrong item.
namespace {

/// The roll a Lua roll id refers to, or null if that roll has closed.
///
/// Every open roll is kept now. This used to compare the id against the one
/// roll the client held - so with two windows up, one of them was asking about
/// the other's item, and the answer was either the wrong item or nothing.
const game::LootRollEntry* rollFor(game::GameHandler* gh, int rollId) {
    return gh ? gh->getLootRoll(rollId) : nullptr;
}

// Which buttons the server said it would accept: the roll packet's vote
// mask as 0x005889d0 reads it (0x01 is pass, always offered).
constexpr uint8_t kRollNeed       = 0x02;
constexpr uint8_t kRollGreed      = 0x04;
constexpr uint8_t kRollDisenchant = 0x08;

} // namespace

// GetLootRollItemInfo(rollId) → texture, name, count, quality, bindOnPickUp,
//   canNeed, canGreed, canDisenchant, reasonNeed, reasonGreed,
//   reasonDisenchant, deSkillRequired
//
// All twelve, as 0x005889d0 gives them: the stack the roll packet carried,
// the template's quality, bind-on-pickup and the three offers as 1 or nil,
// the three reasons worked out when the roll arrived (0x006fa7a0), and the
// template's disenchanting skill. Nothing for an item not yet known.
static int lua_GetLootRollItemInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto* roll = rollFor(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
    if (!roll) { return luaReturnNil(L); }

    const auto* info = gh->getItemInfo(roll->itemId);
    if (!info || !info->valid) return 0;
    lua_pushstring(L, gh->getItemIconPath(info->displayInfoId).c_str());
    lua_pushstring(L, gh->itemNameWithProperty(roll->itemName, roll->randomPropertyId).c_str());   // 0x00706d70
    lua_pushnumber(L, roll->itemCount);
    lua_pushnumber(L, info->quality);
    luaPushOneOrNil(L, info->bindType == 1);
    luaPushOneOrNil(L, (roll->voteMask & kRollNeed) != 0);
    luaPushOneOrNil(L, (roll->voteMask & kRollGreed) != 0);
    luaPushOneOrNil(L, (roll->voteMask & kRollDisenchant) != 0);
    lua_pushnumber(L, roll->reasonNeed);
    lua_pushnumber(L, roll->reasonGreed);
    lua_pushnumber(L, roll->reasonDisenchant);
    lua_pushnumber(L, info->requiredDisenchantSkill);
    return 12;
}

static int lua_GetLootRollItemLink(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetLootRollItemLink(id)");   // 0x00588c00
    auto* gh = getGameHandler(L);
    const auto* roll = rollFor(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
    if (!roll) { return luaReturnNil(L); }
    // 0x00588c00 -> 0x0061e360 with the roll's property and seed.
    game::ItemLinkInstance inst;
    inst.randomPropertyId = roll->randomPropertyId;
    inst.seed = roll->randomSuffix;
    lua_pushstring(L, game::itemChatLink(roll->itemId, roll->itemQuality,
                                         gh->itemNameWithProperty(roll->itemName, roll->randomPropertyId), inst,
                                         gh->getPlayerLevel()).c_str());
    return 1;
}

// GetLootRollTimeLeft(rollId) → milliseconds still to answer in.
//
// Answered zero before, from the list of counts that are genuinely nothing.
// It is not nothing here: the bar under the item is drawn from it, so it sat
// empty for the whole roll.
static int lua_GetLootRollTimeLeft(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetLootRollTimeLeft(id)");   // 0x00588cc0
    auto* gh = getGameHandler(L);
    const auto* roll = rollFor(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
    if (!roll) { lua_pushnumber(L, 0); return 1; }
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - roll->rollStartedAt).count();
    const auto left = static_cast<int64_t>(roll->rollCountdownMs) - elapsed;
    lua_pushnumber(L, left > 0 ? static_cast<double>(left) : 0.0);
    return 1;
}

// RollOnLoot(rollId, rollType) - 0 pass, 1 need, 2 greed, 3 disenchant, which
// is both the order the buttons carry as their id and the order the server
// expects.
static int lua_RollOnLoot(lua_State* L) {
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2)) return luaL_error(L, "Usage: RollOnLoot(id, rollType)");   // 0x00588d60
    auto* gh = getGameHandler(L);
    const int rollId = static_cast<int>(luaL_optnumber(L, 1, 0));
    const auto* roll = rollFor(gh, rollId);
    // A roll already answered takes no second answer (0x006fbc70: +0x42).
    if (!roll || roll->answered) return 0;
    const int type = static_cast<int>(luaL_optnumber(L, 2, 0));
    if (type < 0 || type > 3) return 0;

    // Both bindings land in one client routine, 0x006fbc70: RollOnLoot hands it
    // (rollId, rollType, 0) and ConfirmLootRoll the same with the last one a 1,
    // which is how it knows the asking has already happened. A roll of anything
    // but a pass asks first, and what it asks *about* is the type:
    //
    //   need/greed  the item binds as it changes hands - the entry's binding
    //               type (+0x178) is 1.
    //   disenchant  the item is rare or better - the entry's quality (+0x14) is
    //               over 2. Green and grey are only ever worth their dust, so
    //               disenchanting one is not a decision; a blue or a purple
    //               could have been kept, and it is gone either way.
    //
    // Both events feed one popup - uiparent.lua:842 and :853 show
    // CONFIRM_LOOT_ROLL with LOOT_NO_DROP and CONFIRM_DISENCHANT_ROLL with
    // LOOT_NO_DROP_DISENCHANT - both carrying (rollId, rollType) behind a "%d
    // %d" (0x009e0e64), and its OK button calls ConfirmLootRoll, which is the
    // same routine with the asking turned off. Nothing raised either event
    // here before, so Need on a bind-on-pickup item bound it with no warning.
    //
    // The comment that stood here said disenchant "yields the shard and
    // passing yields nothing, so neither asks" and left type 3 out, which the
    // routine contradicts: it asks for disenchant too, on quality rather than
    // on binding. That is the one mistake on this path a player cannot take
    // back. The quality is the same number the tooltip colours by - the item
    // tip at 0x006277f0 indexes the quality colour table with this same
    // +0x14 and fills "ITEM_QUALITY%d_DESC" with it.
    if (type != 0) {
        const auto* info = gh->getItemInfo(roll->itemId);
        if (info && info->valid) {
            if (type == 3) {
                if (info->quality > 2) {
                    gh->fireAddonEvent("CONFIRM_DISENCHANT_ROLL",
                                       {std::to_string(rollId), std::to_string(type)});
                    return 0;
                }
            } else if (info->bindType == 1) {
                gh->fireAddonEvent("CONFIRM_LOOT_ROLL",
                                   {std::to_string(rollId), std::to_string(type)});
                return 0;
            }
        }
    }

    gh->sendLootRoll(roll->objectGuid, roll->slot, static_cast<uint8_t>(type));
    return 0;
}

// ConfirmLootRoll(rollId, rollType) - the answer to the popup above, which is
// the only caller. Sends without asking again, because this *is* the asking.
static int lua_ConfirmLootRoll(lua_State* L) {
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2)) return luaL_error(L, "Usage: ConfirmLootRoll(id, rollType)");   // 0x00588dd0
    auto* gh = getGameHandler(L);
    const auto* roll = rollFor(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
    if (!roll) return 0;
    const int type = static_cast<int>(luaL_optnumber(L, 2, 0));
    if (type < 0 || type > 3) return 0;
    gh->sendLootRoll(roll->objectGuid, roll->slot, static_cast<uint8_t>(type));
    return 0;
}

// GiveMasterLoot(slot, candidate) - hand an item to someone, as master looter.
//
// The candidate is a position in the list the server sent with the loot, not a
// guid: the menu is built by walking that list, and the entry clicked is the
// number passed back. Checked against the list rather than trusted, since a
// menu left open while the loot changed would otherwise name whoever now
// happens to sit at that position.
static int lua_GiveMasterLoot(lua_State* L) {
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2)) return luaL_error(L, "Usage: GiveMasterLoot(slot, index)");   // 0x00589600
    auto* gh = getGameHandler(L);
    const int slot = static_cast<int>(luaL_optnumber(L, 1, 0));
    const int candidate = static_cast<int>(luaL_optnumber(L, 2, 0));
    if (!gh || slot < 1 || candidate < 1) return 0;

    const auto& candidates = gh->getMasterLootCandidates();
    // 0x006fa770: an empty place of the table names nobody.
    if (candidate > static_cast<int>(candidates.size()) || candidates[static_cast<size_t>(candidate - 1)] == 0)
        return 0;
    // 0x005893a0: only a slot holding an item, one of the first eighteen
    // after the coin, whose loot slot type is 2 - the master looter's to
    // hand out - and by the server's own slot number, not the display's.
    const game::LootItem* item = lootItemAtSlot(gh, slot);
    const int itemRow = lootHasCoin(gh) ? slot - 2 : slot - 1;
    if (!item || itemRow >= 0x12 || item->itemId == 0 || item->lootSlotType != 2 ||
        gh->getCurrentLoot().lootGuid == 0) {
        LOG_WARNING("GiveMasterLoot(", slot, "): not an item the master looter hands out, ignored");
        return 0;
    }
    gh->lootMasterGive(item->slotIndex, candidates[static_cast<size_t>(candidate - 1)]);
    return 0;
}

/// The sender of a letter as the inbox names it (0x0056d960). A player's
/// (types 0 and 5) is the name cache's, asked for when it has none - the
/// answer raises MAIL_INBOX_UPDATE and UPDATE_PENDING_MAIL when it found the
/// name (0x0056d460) - except a letter on the GM stationery (61), which is
/// GM_EMAIL_NAME. An auction house's is its AuctionHouse.dbc name, a
/// creature's and an object's their cached names. Empty - nil - otherwise.
static std::string mailSenderName(game::GameHandler* gh, const game::MailMessage& mail) {
    switch (mail.messageType) {
        case 0:
        case 5: {
            if (mail.stationeryId == 61) return game::interfaceString("GM_EMAIL_NAME", "Game Master");
            if (!mail.senderName.empty()) return mail.senderName;
            // A calendar letter's sender is in its subject (0x00571c50).
            const uint64_t from = mail.messageType == 5 ? game::mail_text::calendarSubject(mail.subject).remover
                                                        : mail.senderGuid;
            if (from == 0) return {};
            const std::string name = gh->lookupName(from);
            if (!name.empty()) return name;
            // 0x0056d460: MAIL_INBOX_UPDATE queued (0x00615020, the frame's
            // end), UPDATE_PENDING_MAIL at once.
            gh->askNameThen(from, "mail sender", [gh](bool found, const std::string&) {
                if (!found) return;
                gh->queueAddonEvent("MAIL_INBOX_UPDATE");
                gh->fireAddonEvent("UPDATE_PENDING_MAIL", {});
            });
            return {};
        }
        case 2: {
            auto* am = gh->services().assetManager;
            auto dbc = am && am->isInitialized() ? am->loadDBC("AuctionHouse.dbc") : nullptr;
            const int32_t row = dbc && dbc->isLoaded() ? dbc->findRecordById(mail.senderEntry) : -1;
            return row >= 0 ? dbc->getString(static_cast<uint32_t>(row), 4) : std::string();
        }
        case 3:
        case 4: {
            // The creature's or the object's cached name; one not cached yet
            // is asked for, and the found answer redraws the inbox.
            const std::string name = gh->getMailSenderName(mail);
            if (name != "Unknown") return name;
            // The same callback, 0x0056d460 (0x0067b6a0 / 0x0067bd40).
            gh->askEntryThen(mail.messageType == 4, mail.senderEntry, "mail sender", [gh](bool found) {
                if (!found) return;
                gh->queueAddonEvent("MAIL_INBOX_UPDATE");
                gh->fireAddonEvent("UPDATE_PENDING_MAIL", {});
            });
            return {};
        }
        default:
            return {};
    }
}

/// A packed date as a calendar letter says it (0x005b7e50): FULLDATE_AND_TIME
/// of FULLDATE - weekday, month, day, year - and the clock, by
/// timeMgrUseMilitaryTime.
static std::string packedDateAndTime(lua_State* L, uint32_t packed) {
    static constexpr std::array<std::pair<const char*, const char*>, 12> kMonths = {{
        {"FULLDATE_MONTH_JANUARY", "January"}, {"FULLDATE_MONTH_FEBRUARY", "February"},
        {"FULLDATE_MONTH_MARCH", "March"}, {"FULLDATE_MONTH_APRIL", "April"},
        {"FULLDATE_MONTH_MAY", "May"}, {"FULLDATE_MONTH_JUNE", "June"},
        {"FULLDATE_MONTH_JULY", "July"}, {"FULLDATE_MONTH_AUGUST", "August"},
        {"FULLDATE_MONTH_SEPTEMBER", "September"}, {"FULLDATE_MONTH_OCTOBER", "October"},
        {"FULLDATE_MONTH_NOVEMBER", "November"}, {"FULLDATE_MONTH_DECEMBER", "December"}}};
    static constexpr std::array<std::pair<const char*, const char*>, 7> kDays = {{
        {"WEEKDAY_SUNDAY", "Sunday"}, {"WEEKDAY_MONDAY", "Monday"}, {"WEEKDAY_TUESDAY", "Tuesday"},
        {"WEEKDAY_WEDNESDAY", "Wednesday"}, {"WEEKDAY_THURSDAY", "Thursday"}, {"WEEKDAY_FRIDAY", "Friday"},
        {"WEEKDAY_SATURDAY", "Saturday"}}};
    const game::WowDate when = game::unpackWowPackedTime(packed);
    const auto& month = kMonths[static_cast<size_t>(std::clamp(when.month, 1, 12) - 1)];
    const auto& day = kDays[static_cast<size_t>(std::clamp(when.weekday, 0, 6))];
    const std::string date = game::interfaceFormat(
        "FULLDATE", "%1$s, %2$s %3$d, %4$d",
        {game::interfaceString(day.first, day.second), game::interfaceString(month.first, month.second),
         std::to_string(when.day), std::to_string(when.fullYear())});
    int hour = when.hour;
    std::string clock;
    lua_getglobal(L, "GetCVarBool");
    lua_pushstring(L, "timeMgrUseMilitaryTime");
    const bool military = lua_pcall(L, 1, 1, 0) == 0 && lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    if (military) {
        clock = game::interfaceString("TIME_TWENTYFOURHOURS", "%d:%02d");
    } else {
        const bool afternoon = hour >= 12;
        if (hour == 0) hour = 12;
        else if (hour > 12) hour -= 12;
        clock = afternoon ? game::interfaceString("TIME_TWELVEHOURPM", "%d:%02d PM")
                          : game::interfaceString("TIME_TWELVEHOURAM", "%d:%02d AM");
    }
    return game::interfaceFormat("FULLDATE_AND_TIME", "%1$s, %2$s",
                                 {date, game::mail_text::clockTime(clock, hour, when.minute)});
}

// GetMasterLootCandidate(index) → the name of whoever can be given this loot.
//
// The list the server sends with the loot, which GiveMasterLoot has been
// reading all along - only the call that *builds* the menu from it was a stub.
// So a master looter got an empty "Give loot" submenu over a list the client
// had, and the function that would have acted on a choice was finished and
// unreachable.
//
// Nil for an index past the end, which is how GroupLootDropDown_Initialize
// stops: it walks five at a time and adds a button only `if ( candidate )`.
static int lua_GetMasterLootCandidate(lua_State* L) {
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
    if (!gh || index < 1) return luaReturnNil(L);
    const auto& candidates = gh->getMasterLootCandidates();
    if (index > static_cast<int>(candidates.size())) return luaReturnNil(L);

    const uint64_t guid = candidates[static_cast<size_t>(index) - 1];
    if (guid == 0) return luaReturnNil(L);  // an empty place (0x006fa770)
    // A name this client has not learned yet answers nil, and is asked for:
    // the answer raises UPDATE_MASTER_LOOT_LIST when it found the name
    // (0x00588920 -> 0x00588150), which redraws the menu with it.
    const std::string name = gh->nameOrAsk(guid, "UPDATE_MASTER_LOOT_LIST", true);
    if (name.empty()) return luaReturnNil(L);
    lua_pushstring(L, name.c_str());
    return 1;
}

// GetLootMethod() → "freeforall"|"roundrobin"|"master"|"group"|"needbeforegreed", partyLoot, raidLoot
// GetLootMethod() (0x0052cd90) → method, the master looter's party index,
// and their raid index. The party index is 0 for the player and 1 to 4 for
// the party slots; the raid index is their place in the raid roster. Either
// is nil where the master looter is not there, and both are nil with no
// master looter.
static int lua_GetLootMethod(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { lua_pushstring(L, kLootMethodTokens[3]); lua_pushnil(L); lua_pushnil(L); return 3; }
    const auto& pd = gh->getPartyData();
    lua_pushstring(L, pd.lootMethod < kNumLootMethods
                          ? kLootMethodTokens[pd.lootMethod]
                          : kLootMethodTokens[0]);
    int partyIndex = -1;
    int raidIndex = -1;
    if (pd.looterGuid != 0) {
        if (pd.looterGuid == gh->getPlayerGuid()) {
            partyIndex = 0;
        } else {
            for (int slot = 1; slot <= 4; ++slot)
                if (game::partySlotGuid(pd, gh->getPlayerGuid(), slot) == pd.looterGuid) { partyIndex = slot; break; }
        }
        if (const int n = gh->raidRosterIndex(pd.looterGuid)) raidIndex = n;
    }
    if (partyIndex >= 0) lua_pushnumber(L, partyIndex); else lua_pushnil(L);
    if (raidIndex >= 0) lua_pushnumber(L, raidIndex); else lua_pushnil(L);
    return 3;
}

// --- Additional WoW API ---

// GetSpellLink(spellIdOrName) → "|cFFxxxxxx|Hspell:ID|h[Name]|h|r"

void registerInventoryLuaAPI(lua_State* L) {
    static const struct { const char* name; lua_CFunction func; } api[] = {
                {"GetMoney",      lua_GetMoney},
                // The money cursor. A drag of money is routed entirely by the
                // interface - the frame it lands on reads the amount, puts it
                // where it belongs, and clears the cursor - so the client's
                // whole part is holding the number. It held nothing, so money
                // could not be dragged into a mail, a trade, a guild bank
                // deposit or an auction bid.
                {"GetCursorMoney", [](lua_State* L) -> int {
            lua_pushnumber(L, static_cast<lua_Number>(cursorMoney()));
            return 1;
        }},
                {"DropCursorMoney", [](lua_State* L) -> int {
            // 0x00522950: money on the cursor (0xbd079c, kind 2) and the
            // player in control (0xbcfb8c) - the cursor put down with the
            // coins given back (0x00519280(1, 1): PLAYER_MONEY). The guild
            // bank's coins (kind 0xc) are not touched.
            auto* gh = getGameHandler(L);
            if (cursorMoney() == 0 || cursorMoneyFromGuildBank() || !gh || !gh->playerInControl()) return 0;
            clearCursor(L);
            return 0;
        }},
                {"GetPlayerTradeMoney", lua_GetPlayerTradeMoney},
                {"GetTargetTradeMoney", lua_GetTargetTradeMoney},
                {"GetMerchantNumItems",  lua_GetMerchantNumItems},
                {"GetMerchantItemInfo",  lua_GetMerchantItemInfo},
                {"GetMerchantItemLink",  lua_GetMerchantItemLink},
                {"ShowMerchantSellCursor", lua_ShowMerchantSellCursor},
                {"CanMerchantRepair",    lua_CanMerchantRepair},
                {"GetContainerItemCooldown",  lua_GetContainerItemCooldown},
                {"GetItemCooldown",           lua_GetItemCooldown},
                {"GetBankSlotCost",        lua_GetBankSlotCost},
                {"GetNumBankSlots",        lua_GetNumBankSlots},
                {"GetInventoryAlertStatus",   lua_GetInventoryAlertStatus},
                {"UpdateInventoryAlertStatus", lua_UpdateInventoryAlertStatus},
                {"GetContainerItemQuestInfo", lua_GetContainerItemQuestInfo},
                {"KeyRingButtonIDToInvSlotID", lua_KeyRingButtonIDToInvSlotID},
                // The "you can't do that when you're dead" line, which
                // containerframe.lua and uiparent.lua raise when a panel is
                // asked for while dead. A no-op meant the bags simply refused
                // to open with nothing said about why. The client's is game
                // error 0x87, ERR_PLAYER_DEAD, a UI_ERROR_MESSAGE (0x00522f90);
                // this raised it in English.
                {"NotWhileDeadError", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) {
                gh->addUIError(game::interfaceString("ERR_PLAYER_DEAD", "You can't do that when you're dead."));
            }
            return 0;
        }},
                {"ShowContainerSellCursor", lua_ShowContainerSellCursor},
                {"ShowInventorySellCursor", lua_ShowInventorySellCursor},
                {"GetNumPackages", lua_GetNumPackages},
                {"GetPackageInfo", lua_GetPackageInfo},
                {"SelectPackage", lua_SelectPackage},
                {"ShowBuybackSellCursor", lua_ShowBuybackSellCursor},
                // A left-click on a vendor's item goes here, and it was a
                // no-op - so at a merchant only right-click bought anything.
                // The cursor state lives in lua_action_api.cpp with everything
                // else that picks up and puts down, so this hands off to it.
                {"PickupMerchantItem", [](lua_State* L) -> int {
            pickupMerchantItem(L, static_cast<int>(luaL_optnumber(L, 1, 0)));
            return 0;
        }},
                // SocketInventoryItem and SocketContainerItem used to answer
                // false here, on the reading that per-item socket contents were
                // not tracked so the panel was better left shut than opened
                // empty. They are tracked - the item's enchantment fields carry
                // them - and both live in lua_socket_api.cpp now with the rest
                // of the socketing surface. Two registrations of one name would
                // be settled by load order.
                {"SpellCanTargetItem",    lua_SpellCanTargetItem},
                // CanGuildBankRepair() - 1 when the player is in a guild and
                // their rank holds the repair right (0x40000), nil otherwise
                // (0x005cc200). Nothing about what is in the bank.
                {"CanGuildBankRepair", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            constexpr uint32_t kWithdrawRepair = 0x00040000u;
            if (gh && gh->isInGuild() && (gh->getPlayerGuildRankRights() & kWithdrawRepair))
                lua_pushnumber(L, 1);
            else
                lua_pushnil(L);
            return 1;
        }},
                {"GetBuybackItemInfo",      lua_GetBuybackItemInfo},
                {"GetBuybackItemLink",      lua_GetBuybackItemLink},
                {"BuybackItem",             lua_BuybackItem},
                {"GetRepairAllCost",        lua_GetRepairAllCost},
                {"CloseMerchant",           lua_CloseMerchant},
                {"GetMerchantItemMaxStack", lua_GetMerchantItemMaxStack},
                {"_GetMerchantItemArenaRequirement", lua_GetMerchantItemArenaRequirement},
                {"_GetMerchantItemPurchaseGroup", lua_GetMerchantItemPurchaseGroup},
                {"GetMerchantItemCostInfo", lua_GetMerchantItemCostInfo},
                {"GetMerchantItemCostItem", lua_GetMerchantItemCostItem},
                {"GetItemInfo",       lua_GetItemInfo},
                {"GetItemIcon",       lua_GetItemIcon},
                {"__WoweeTryOn",   lua_WoweeTryOn},
                {"__WoweeSetModelCreature", lua_WoweeSetModelCreature},
                {"__WoweeUndress", lua_WoweeUndress},
                {"__WoweeRedress", lua_WoweeRedress},
                {"IsDressableItem",   lua_IsDressableItem},
                {"GetItemQualityColor", lua_GetItemQualityColor},
                {"_GetItemTooltipData", lua_GetItemTooltipData},
                // 0x00631850, offset 3: an item that scales with its wearer
                // (template +0xbc, ScalingStatValue) while a merchant is open
                // (0x00bfa3e8).
                {"__WoweeScalesAtMerchant", [](lua_State* L) -> int {
                    auto* gh = getGameHandler(L);
                    const auto id = static_cast<uint32_t>(lua_tonumber(L, 1));
                    const auto* info = gh && id != 0 ? gh->getItemInfo(id) : nullptr;
                    lua_pushboolean(L, info && info->scalingStatValue != 0 && gh->isVendorWindowOpen());
                    return 1;
                }},
                // 0x00584150: the open merchant's first slot selling this
                // item id (1-based), for 0x006277f0's merchant-owner lines.
                {"__WoweeMerchantIndexOfItem", [](lua_State* L) -> int {
                    auto* gh = getGameHandler(L);
                    const auto id = static_cast<uint32_t>(lua_tonumber(L, 1));
                    if (!gh || id == 0 || !gh->isVendorWindowOpen()) return 0;
                    const auto& items = gh->getVendorItems().items;
                    for (size_t i = 0; i < items.size(); ++i) {
                        if (items[i].itemId == id) {
                            lua_pushnumber(L, static_cast<double>(i + 1));
                            return 1;
                        }
                    }
                    return 0;
                }},
                {"_WoweeContainerItemInstance", lua_WoweeContainerItemInstance},
                // GetItemSpell(item) → spellName, spellRank
                //
                // The "Use:" spell on an item, which is what /use and the chat
                // macro parser look for to tell a usable item from an inert
                // one. Trigger 0 is on-use; equip and proc effects are not what
                // is being asked for.
                // GetItemSpell(item) (0x00517100): name and rank, or nil, nil.
                {"GetItemSpell", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) { lua_pushnil(L); lua_pushnil(L); return 2; }
            // Either an item id or a name, as everywhere else an item is named.
            uint32_t itemId = 0;
            if (lua_isnumber(L, 1)) {
                itemId = static_cast<uint32_t>(lua_tonumber(L, 1));
            } else if (const char* s = lua_tostring(L, 1)) {
                std::string str(s);
                // An item link carries the id; a bare name has to be matched.
                const auto pos = str.find("item:");
                if (pos != std::string::npos) {
                    itemId = static_cast<uint32_t>(std::strtoul(str.c_str() + pos + 5, nullptr, 10));
                } else {
                    itemId = gh->itemEntryByName(str);   // 0x00709de0
                }
            }
            if (itemId == 0) { lua_pushnil(L); lua_pushnil(L); return 2; }
            // 0x005a86b0: the item's use spell (0x00706b90), else a worn
            // copy's used enchantment (0x00707c60) - an engineer's tinker.
            const uint32_t spell = itemUseSpell(gh, itemId);
            const std::string name = spell ? gh->getSpellName(spell) : std::string();
            if (!name.empty()) {
                lua_pushstring(L, name.c_str());
                // The spell's rank subtext, the same string the spellbook shows
                // - empty for the many item spells that carry no rank, the real
                // "Rank N" for those that do.
                lua_pushstring(L, gh->getSpellRank(spell).c_str());
                return 2;
            }
            { lua_pushnil(L); lua_pushnil(L); return 2; }
        }},
                // ---- Currency tab ----
                {"GetContainerItemPurchaseInfo", lua_GetContainerItemPurchaseInfo},
                {"GetContainerItemPurchaseItem", lua_GetContainerItemPurchaseItem},
                // ContainerRefundItemPurchase(bag, slot, isEquipped) - the
                // Accept on "hand this back for what you paid". It sat on a
                // popup that could not be raised, because the call above
                // answered nil.
                {"ContainerRefundItemPurchase", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // 0x005d91b0 wants two numbers before anything else, and reads the
            // same third argument the two getters read.
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: ContainerRefundItemPurchase(index, slot[, isEquipped])");
            if (!gh) return 0;
            const uint64_t guid = refundItemGuid(gh,
                                                 static_cast<int>(lua_tonumber(L, 1)),
                                                 static_cast<int>(lua_tonumber(L, 2)),
                                                 lua_toboolean(L, 3) != 0);
            // Three things have to hold for the packet to go out: an item at
            // that place, a purchase record on it, and a merchant standing
            // open to hand it back to. The client's third test is its own
            // merchant guid pair (DAT_00bfa3e8/ec), filled when the window
            // opens and cleared when it closes, which is what WoWee keeps as
            // the vendor list's guid.
            auto* inv = gh->getInventoryHandler();
            if (guid != 0 && gh->getItemRefundInfo(guid) != nullptr && inv
                    && inv->getVendorGuid() != 0) {
                gh->refundItem(guid);
                return 0;
            }
            // Every refusal above ends the same way, with row 0xc said out loud
            // - including an argument pair that names nothing, which is what
            // the argument check cannot catch.
            gh->sayGameError(server_notice::kInternalBagError);
            gh->playGameErrorSound(server_notice::kInternalBagError.key);
            return 0;
        }},
                // PickupPlayerMoney(amount) - the coin pickup dialog's Okay.
                // Clamped to what the player has: the dialog does not check,
                // and a cursor carrying more than the purse would be spent by
                // whatever it was dropped on.
                // PickupPlayerMoney(amount) (0x00522980): the amount rounded;
                // nothing for none, and nothing for more than is held.
                {"PickupPlayerMoney", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: PickupPlayerMoney(amount)");
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const auto want = static_cast<uint32_t>(std::llround(lua_tonumber(L, 1)));
            if (want != 0 && want <= gh->getMoneyCopper()) setCursorMoney(L, want);
            return 0;
        }},
                {"PickupTradeMoney",        lua_PickupTradeMoney},
                {"PickupSendMailMoney",     lua_PickupSendMailMoney},
                {"PickupSendMailCOD",       lua_MoneyCursorNoop},
                {"PickupGuildBankMoney",    [](lua_State* L) -> int {
            // 0x005a4330
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: PickupGuildBankMoney(amount)");
            // A non-zero amount no larger than the bank holds goes on the
            // cursor as guild bank money.
            auto* gh = getGameHandler(L);
            const auto want = static_cast<uint64_t>(std::llround(lua_tonumber(L, 1)));
            if (gh && want != 0 && want <= gh->getGuildBankData().money) setCursorGuildBankMoney(L, want);
            return 0;
        }},
                {"AddTradeMoney",           lua_AddTradeMoney},
                {"GetCurrencyListSize", [](lua_State* L) -> int {
            lua_pushnumber(L, static_cast<lua_Number>(buildCurrencyList(L).size()));
            return 1;
        }},
                // GetCurrencyListInfo(index) → name, isHeader, isExpanded,
                //   isUnused, isWatched, count, extraCurrencyType, icon, itemID
                {"GetCurrencyListInfo", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int idx = static_cast<int>(luaL_optnumber(L, 1, 0));
            const auto rows = buildCurrencyList(L);
            if (idx < 1 || idx > static_cast<int>(rows.size())) return luaReturnNil(L);
            const auto& r = rows[static_cast<size_t>(idx) - 1];
            // 1: name. The row carries the item's name (or the category's), and the
            // client stores that name as a pointer which is null when there is
            // none - so an entry with no name and a category with an empty column
            // both answer nil, and the interface draws the row with no text.
            if (r.name.empty()) lua_pushnil(L);
            else lua_pushstring(L, r.name.c_str());   // 1: name
            lua_pushboolean(L, r.isHeader ? 1 : 0);               // 2: isHeader
            // A header answers its category's flag; a row answers false, because
            // the client's builder writes the expanded flag into the header alone
            // and leaves every row's dword at zero (0x005b0030).
            lua_pushboolean(L, r.expanded ? 1 : 0);               // 3: isExpanded
            // 0x005b04f0 asks two different questions depending on the row. For a
            // header it compares the row's category against the last category in
            // the store, so a header is "unused" exactly when it is the bucket that
            // flag defines. For a row it reads the row's own bit out of the unused
            // pair, which is the pair SetCurrencyUnused writes.
            const bool unusedBucket =
                r.isHeader && gh && !gh->getCurrencyCategories().empty() &&
                gh->getCurrencyCategories().back().id == r.categoryId;
            lua_pushboolean(L, (unusedBucket ||
                                (!r.isHeader && currencyUnusedSet().has(r.currencyId))) ? 1 : 0);  // 4: isUnused
            // This is the flag the token window's "Show in your bag" tick reads
            // back, so answering false left the box unticked however many times
            // it was clicked - and blizzard_tokenui.lua keeps its own count of
            // what is watched (GetNumWatchedTokens) to refuse a fourth. The client
            // bakes it into the row when it builds the list (row +0x14) rather than
            // asking the mask here; the list is rebuilt whenever the mask changes,
            // which is what makes the two answers the same.
            lua_pushboolean(L, currencyWatched().has(r.currencyId) ? 1 : 0);  // 5: isWatched
            lua_pushnumber(L, r.count);          // 6: count
            lua_pushnumber(L, r.extraType);      // 7: extraCurrencyType
            // A nil texture is an empty slot to the interface, and
            // TokenFrame_Update draws the row's icon from this - so every
            // currency was listed with a blank square beside its name. The
            // icon is the item's, which is where a currency's art lives.
            //
            // A row with no item entry behind it at all answers nil, not a
            // fallback: 0x005b0680 asks for the item's handle before it builds the
            // path, and when that lookup fails it pushes nil and then the item id.
            // A header is such a row - it carries no item - which is why the
            // interface draws a heading with no art beside it. The question-mark
            // path stays for an item that exists but names no icon, which is where
            // the client's own path-building ends up.
            const auto* info = (!r.unresolved && r.itemId && gh)
                ? gh->getItemInfo(r.itemId) : nullptr;
            if (!info) lua_pushnil(L);
            else {
                const std::string icon = info->displayInfoId
                    ? gh->getItemIconPath(info->displayInfoId) : std::string();
                if (icon.empty()) lua_pushstring(L, "Interface\\Icons\\INV_Misc_QuestionMark");
                else              lua_pushstring(L, icon.c_str());
            }                                                        // 8: icon
            lua_pushnumber(L, r.itemId);         // 9: itemID (0 for a header)
            return 9;
        }},
                // GetBackpackCurrencyInfo(index) → name, count, extraCurrencyType,
                //   icon, itemID
                //
                // The interface calls this once per slot up to MAX_WATCHED_TOKENS
                // (three in this one) and drops a slot whose name comes back nil,
                // which is the whole of how the row of currencies beside the bags
                // gets filled. Answering nil for every slot left that row empty
                // however many currencies were picked out in the token window.
                //
                // The client takes the index-th row that is both known and watched
                // out of CurrencyTypes.dbc in the DBC's own order (0x005b0340) - not
                // in the order the currencies were chosen - and then reads the
                // amount, the PvP marker and the icon (0x005b0a90), including the
                // two counters it takes from the player object instead of the bags.
                // Its name comes back nil only when the item behind the row has no
                // name string (see the +0x1f4 test below), with the other four still
                // answered; when there is no item entry at all nothing is answered
                // for the row, and all five are nil.
                {"GetBackpackCurrencyInfo", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int asked = static_cast<int>(luaL_optnumber(L, 1, 0));
            auto answerNil = [](lua_State* L) {
                for (int i = 0; i < 5; ++i) lua_pushnil(L);
                return 5;
            };
            const uint32_t itemId = backpackCurrencyItemId(L, asked);
            if (!gh || itemId == 0) return answerNil(L);
            {
                const auto* info = gh->getItemInfo(itemId);
                if (!info) return answerNil(L);
                const auto [shown, extraType] = currencyAmount(gh, itemId);
                // The name is not gated on whether the character is holding the
                // item. The client asks for the item's handle and then tests the
                // dword at handle +0x1f4, which is the first slot of that item's
                // localized name array: 0x004fd200 returns obj + 0x1f4 + index*4
                // and falls back to +0x1f4 when the asked-for slot is null or
                // empty. So the name is nil only for an item with no name string
                // at all. A watched currency spent down therefore keeps its name
                // beside the bags with a zero beside it, which is what gating on
                // the count undid - the slot drew a number with nothing next to it,
                // and the two PvP counters never had one at all.
                if (!info->name.empty()) lua_pushstring(L, info->name.c_str());
                else                     lua_pushnil(L);
                lua_pushnumber(L, shown);              // 2: count
                lua_pushnumber(L, extraType);          // 3: extraCurrencyType
                const std::string icon = info->displayInfoId
                    ? gh->getItemIconPath(info->displayInfoId) : std::string();
                if (icon.empty()) lua_pushstring(L, "Interface\\Icons\\INV_Misc_QuestionMark");
                else              lua_pushstring(L, icon.c_str());   // 4: icon
                lua_pushnumber(L, itemId);             // 5: itemID
                return 5;
            }
        }},
                // The three that change how the list is displayed.
                //
                // The index here is a position in the visible list, not a currency
                // id: blizzard_tokenui.lua:136 keeps the row's index as
                // TokenFrame.selectedID and hands that over, and 0x005b0590 checks
                // it against the visible row count, takes that row's currency id
                // out, and flips that id's bit in the watched pair. The client hands
                // the pair to its settings store, which is why the choice survives a
                // session there; here it lasts as long as the client does.
                {"SetCurrencyBackpack", [](lua_State* L) -> int {
            // 0x005b0a20
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: SetCurrencyBackpack(index,backpack)");
            auto* gh = getGameHandler(L);
            const int idx = static_cast<int>(luaL_optnumber(L, 1, 0));
            // A number: 0 is off (0x005b0a20).
            const bool on = luaToClientInt(L, 2) != 0;
            if (!gh) return 0;
            const auto rows = buildCurrencyList(L);
            if (idx < 1 || idx > static_cast<int>(rows.size())) return 0;
            currencyWatched().set(rows[static_cast<size_t>(idx) - 1].currencyId, on);
            saveCurrencyChoices();
            return 0;
        }},
                // Two that have nothing in this client for them to change. The list
                // here is flat, so there is no category to expand and no category to
                // hide behind the client's second pair of masks; both are accepted
                // and dropped rather than left to raise an error in the interface.
                // ExpandCurrencyList(index, expand) - the index is a row of the
                // visible list, and 0x005afcb0 ignores it unless that row is a
                // header: it looks the header's category up in the store by the id
                // the header carries and writes the flag into that record. The
                // default is open, which is what the store loader initialises (it
                // puts 1 in the flag for every category), and a collapsed category
                // keeps its header while its rows stop being walked.
                {"ExpandCurrencyList", [](lua_State* L) -> int {
            // 0x005b0940
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: ExpandCurrencyList(index,expand)");
            const int idx = static_cast<int>(luaL_optnumber(L, 1, 0));
            const bool on = luaL_optnumber(L, 2, 0) != 0;
            const auto rows = buildCurrencyList(L);
            if (idx < 1 || idx > static_cast<int>(rows.size())) return 0;
            const auto& r = rows[static_cast<size_t>(idx) - 1];
            if (!r.isHeader) return 0;
            auto& collapsed = currencyCollapsed();
            if (on) collapsed.erase(r.categoryId);
            else    collapsed.insert(r.categoryId);
            return 0;
        }},
                // SetCurrencyUnused(index, unused) - a row, never a header, which
                // is the same guard 0x005b0440 runs before it touches the mask. The
                // bit is the row's currency in the third pair; marking a currency
                // moves its row out of the category its record names and into the
                // bucket, and unmarking it puts it back where it came from.
                {"SetCurrencyUnused", [](lua_State* L) -> int {
            // 0x005b09b0
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: SetCurrencyUnused(index,unused)");
            const int idx = static_cast<int>(luaL_optnumber(L, 1, 0));
            const bool on = luaL_optnumber(L, 2, 0) != 0;
            const auto rows = buildCurrencyList(L);
            if (idx < 1 || idx > static_cast<int>(rows.size())) return 0;
            const auto& r = rows[static_cast<size_t>(idx) - 1];
            if (r.isHeader) return 0;
            currencyUnusedSet().set(r.currencyId, on);
            saveCurrencyChoices();
            return 0;
        }},
                {"GetItemCount",      lua_GetItemCount},
                {"GetItemFamily",     lua_GetItemFamily},
                {"UseContainerItem",  lua_UseContainerItem},
                // WoweeSortBags() - merge partial stacks, then order every bag
                // slot.
                //
                // Not a 3.3.5 function, and under a name of its own: a later
                // client's SortBags would tell an addon it is in that one. It
                // is here for the bundled all-bags addon, and it is the same
                // sort this client's own bag window has always had rather than
                // a second implementation of it.
                {"WoweeSortBags", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->sortBags();
            return 0;
        }},
                // Whether that sort is still sending its moves, so a button can
                // say so rather than looking dead while dozens of swaps go out
                // a tick at a time.
                {"WoweeIsSortingBags", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, (gh && gh->isSortingItems()) ? 1 : 0);
            return 1;
        }},
                {"GetContainerNumSlots",    lua_GetContainerNumSlots},
                {"GetKeyRingSize",          lua_GetKeyRingSize},
                // PurchaseSlot() - buying the next bank bag slot, which the
                // confirmation dialog's Okay calls. Unbound, so the dialog
                // asked, took the answer and bought nothing. GetBankSlotCost
                // and GetNumBankSlots beside it were both already bound, which
                // is what let the dialog price the slot it could not buy.
                // 0x0057bbc0: only with the player there, the bank open and
                // fewer than seven slots bought (PLAYER_BYTES_2's byte 2); with
                // less money than the next slot's price, the game error
                // ERR_BANKSLOT_INSUFFICIENT_FUNDS and nothing sent.
                {"PurchaseSlot", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            // 0x0057bbc0: the player there and in control (0x00bcfb8c).
            if (!gh->playerInControl()) {
                LOG_WARNING("PurchaseSlot: the player has no control of itself - nothing done (0x0057bbc0)");
                return 0;
            }
            if (!gh->getEntityManager().getEntity(gh->getPlayerGuid()) || !gh->isBankOpen()) {
                LOG_WARNING("PurchaseSlot: no bank open, ignored");
                return 0;
            }
            if (gh->getInventory().getPurchasedBankBagSlots() >= 7) {
                LOG_WARNING("PurchaseSlot: every bank bag slot is bought, ignored");
                return 0;
            }
            if (gh->getMoneyCopper() < nextBankSlotPrice(gh)) {
                gh->playGameErrorSound("ERR_BANKSLOT_INSUFFICIENT_FUNDS");
                gh->addUIError(game::interfaceString("ERR_BANKSLOT_INSUFFICIENT_FUNDS", "You can't afford that bank slot."));
                return 0;
            }
            gh->buyBankSlot();
            return 0;
        }},
                {"ContainerIDToInventoryID", lua_ContainerIDToInventoryID},
                {"PutItemInBackpack",       lua_PutItemInBackpack},
                {"GetBagName",              lua_GetBagName},
                {"SetBagPortraitTexture",   lua_SetBagPortraitTexture},
                {"PutItemInBag",            lua_PutItemInBag},
                {"ResetCursor",             lua_ResetCursor},
                {"GetContainerItemID",    lua_GetContainerItemID},
                {"GetContainerFreeSlots", lua_GetContainerFreeSlots},
                {"GetLatestThreeSenders", lua_GetLatestThreeSenders},
                {"GetContainerItemDurability", lua_GetContainerItemDurability},
                // The sockets of a worn or carried item, three item entries.
                // Both were registered against one stub that answered three
                // nils, which is why equipmentmanager.lua's
                // EquipmentManager_GetItemInfo has been passing nothing to
                // GetItemInfo for gems: the ids the fields hold are
                // enchantments, and one SpellItemEnchantment hop stands
                // between them and an entry - the same hop the socketing panel
                // was built on.
                {"GetContainerItemGems",  lua_GetContainerItemGems},
                {"GetInventoryItemGems",  lua_GetInventoryItemGems},
                {"GetContainerItemInfo",    lua_GetContainerItemInfo},
                {"GetContainerItemLink",    lua_GetContainerItemLink},
                {"GetContainerNumFreeSlots", lua_GetContainerNumFreeSlots},
                {"GetInventorySlotInfo",    lua_GetInventorySlotInfo},
                {"GetInventoryItemLink",    lua_GetInventoryItemLink},
                {"GetInventoryItemCount",   lua_GetInventoryItemCount},
                // How many rows the buyback tab has. The merchant window walks
                // this to build the tab, and without it the tab was empty even
                // with items sitting in the buyback ring the client tracks.
                // The rows, not the sale mirror: 0x005843f0 counts the list the
                // other three bindings read from, and answers none unless a
                // merchant is open.  merchantframe.lua iterates 1..this, so a
                // row counted here is a row it draws.
                {"GetNumBuybackItems", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? static_cast<lua_Number>(gh->buybackRowCount()) : 0);
            return 1;
        }},
                {"GetInventoryItemID",      lua_GetInventoryItemID},
                {"GetInventoryItemQuality", lua_GetInventoryItemQuality},
                {"GetInventoryItemTexture", lua_GetInventoryItemTexture},
                {"GetNumLootItems",     lua_GetNumLootItems},
                {"GetLootSlotInfo",     lua_GetLootSlotInfo},
                {"GetLootSlotLink",     lua_GetLootSlotLink},
                {"LootSlot",            lua_LootSlot},
                // ConfirmLootSlot(slot) - the Accept on "this will bind to
                // you", raised from LOOT_BIND_CONFIRM.
                //
                // Not LootSlot again: LootSlot is what raises the prompt, so
                // answering it that way asks the same question forever. The
                // held request is sent instead, and the slot the dialog passes
                // is not read - only one can be waiting.
                {"ConfirmLootSlot", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: LootSlot(slot)");   // 0x00589590
            // 0x00589300: only for the slot that asked (0x00acee24), the
            // coin slot counted, and only while its item is still there.
            auto* gh = getGameHandler(L);
            if (!gh || !gh->isLootWindowOpen()) return 0;
            const int slot = static_cast<int>(std::llround(lua_tonumber(L, 1)));
            const auto* item = lootItemAtSlot(gh, slot);
            if (!item || (lootHasCoin(gh) && slot == 1)) return 0;
            if (auto* inv = gh->getInventoryHandler(); inv && inv->pendingLootSlot() == item->slotIndex)
                gh->confirmPendingLoot();
            return 0;
        }},
                // The answer to "this item will bind to you".
                //
                // Both dialogs - EQUIP_BIND for a drop onto a slot,
                // AUTOEQUIP_BIND for a right-click - call these two, and both
                // pass the slot the event carried. Only one equip can be
                // waiting at a time (FrameXML's dialog is exclusive and this
                // client's is modal), so the held request is enough on its own
                // and the slot is not read back.
                //
                // OnHide calls CancelPendingEquip as well as OnCancel, so
                // cancelling twice has to be harmless - it is: the second
                // clears an already-empty request.
                // ConfirmBindOnUse() - the Accept on "using this will bind
                // it". USE_BIND carries no slot, so the held request is the
                // only record of which item was being used.
                // ReplaceEnchant() - the Yes on "do you want to replace X
                // with Y?". The enchant stays parked until this arrives, so
                // the answer still has the item it was aimed at.
                //
                // TRADE_REPLACE_ENCHANT shares this button. That prompt is the
                // one raised while an enchant is on the trade window, which
                // this client does not put there - so it is never fired, and
                // the shared verb costs nothing.
                // BindEnchant() - the Okay on "enchanting this will bind it".
                // The same held request ReplaceEnchant answers, but not the
                // same answer: BindEnchant (0x00522f70) runs the checks again
                // as 0x005210d0(item, 1), so REPLACE_ENCHANT can still follow,
                // while ReplaceEnchant (0x005167a0) casts at once (0x0080bc80).
                {"BindEnchant", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->bindEnchant();
            return 0;
        }},
                {"ReplaceEnchant", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->replaceEnchant();
            return 0;
        }},
                // EndRefund(n) (0x00523370) - the Okay on END_REFUND: 1
                // runs the held enchant's checks again (0x005210d0 with 1:
                // the replace question still asked), 2 the socketing frame's
                // gems (0x005c4ff0).
                {"EndRefund", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return 0;
            auto* gh = getGameHandler(L);
            const int which = static_cast<int>(lua_tonumber(L, 1));
            if (gh && which == 1) gh->bindEnchant();
            else if (gh && which == 2) gh->acceptSockets();
            return 0;
        }},
                // EndBoundTradeable(type) (0x005233d0) - the Okay on
                // END_BOUND_TRADEABLE: "itemenchant" and "spellenchant" apply
                // the held enchant, "gem" the socketing frame's gems.
                {"EndBoundTradeable", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1))
                return luaL_error(L, "Usage: EndBoundTradeable(\"type\")");
            std::string type = lua_tostring(L, 1);
            toLowerInPlace(type);
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            // "itemenchant" is 0x005210d0(item, 1) as BindEnchant.
            if (type == "itemenchant") gh->bindEnchant();
            // "spellenchant" casts the held weapon spell again, answered
            // (0x0080da40(spell, 0, item, 1)), and only with one held.
            else if (type == "spellenchant") gh->endBoundTradeableSpell();
            else if (type == "gem") gh->acceptSockets();
            return 0;
        }},
                // The Okay on "Disenchanting X will destroy it", which is this
                // client's own dialog - the real client asks nothing there, and
                // the question it was asking instead was about binding an item
                // that is about to be dust. Under the internal prefix because
                // no interface has ever called it and none should.
                //
                // The same parked cast the two enchant prompts answer: only one
                // item spell can be waiting on a target.
                {"__WoweeConfirmItemSpell", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->replaceEnchant();
            return 0;
        }},
                // RespondMailLockSendItem(slot, keep) - the answer to "this
                // item can still be handed back; posting it ends that". Keep
                // it attached, or take it off again.
                //
                // MAIL_UNLOCK_SEND_ITEMS either way: the lock is the dialog
                // being up, and it comes down whichever button was pressed.
                // Only while that question waits (0x00beb1b8); any other
                // call does nothing.
                {"RespondMailLockSendItem", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: RespondMailLockSendItem(slot, keepItem)");   // 0x0056f410
            auto* gh = getGameHandler(L);
            const int slot = static_cast<int>(luaL_optnumber(L, 1, 0));
            const bool keep = luaClientSwitchArg(L, 2, false);
            if (!gh) return 0;
            auto* inv = gh->getInventoryHandler();
            if (!inv || !inv->takeMailLockQuestion()) return 0;
            // Not kept: the row emptied and MAIL_SEND_INFO_UPDATE whatever the
            // row held (0x0056d8a0, then 0x196 unconditionally).
            if (!keep && !(slot >= 1 && gh->detachMailAttachment(slot - 1)))
                gh->fireAddonEvent("MAIL_SEND_INFO_UPDATE", {});
            gh->fireAddonEvent("MAIL_UNLOCK_SEND_ITEMS", {});
            return 0;
        }},
                {"ConfirmBindOnUse", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->confirmBindOnUse();
            return 0;
        }},
                // Both through CGPlayer_C::ClearPendingEquip (0x006e01a0),
                // whose swap and equip ask the taint check (kind 0x16).
                // EquipPendingItem(index) / CancelPendingEquip(index)
                // (0x0051a530, 0x0051a5c0): the queue entry the prompt's event
                // named, the index rounded, or the usage line.
                {"EquipPendingItem", [](lua_State* L) -> int {
            if (!taint::allowed(L, 0x16)) return 0;
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: EquipPendingItem(index)");
            if (auto* gh = getGameHandler(L)) {
                // The replayed move puts the cursor down as any made move does
                // (0x006e01a0 -> 0x006df890 ... 0x00519280): the item held
                // while the question was open is worn now (T351).
                const size_t parked = parkedEquipMoves(L);
                gh->equipPendingItem(static_cast<int>(std::lround(lua_tonumber(L, 1))));
                if (parkedEquipMoves(L) < parked) clearCursor(L);
            }
            return 0;
        }},
                {"CancelPendingEquip", [](lua_State* L) -> int {
            if (!taint::allowed(L, 0x16)) return 0;
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: CancelPendingEquip(index)");
            if (auto* gh = getGameHandler(L))
                gh->cancelPendingEquip(static_cast<int>(std::lround(lua_tonumber(L, 1))));
            return 0;
        }},
                {"SplitContainerItem",  lua_SplitContainerItem},
                {"BankButtonIDToInvSlotID", lua_BankButtonIDToInvSlotID},
                {"CloseBankFrame",      lua_CloseBankFrame},
                {"GetInboxItem",        lua_GetInboxItem},
                {"GetInboxItemLink",    lua_GetInboxItemLink},
                {"TakeInboxItem",       lua_TakeInboxItem},
                {"TakeInboxMoney",      lua_TakeInboxMoney},
                {"DeleteInboxItem",     lua_DeleteInboxItem},
                {"InboxItemCanDelete",  lua_InboxItemCanDelete},
                {"AutoLootMailItem",    lua_AutoLootMailItem},
                {"GetSendMailItem",     lua_GetSendMailItem},
                {"CheckInbox",          lua_CheckInbox},
                {"ReturnInboxItem",      lua_ReturnInboxItem},
                {"GetCoinIcon",          lua_GetCoinIcon},
                {"GetCoinTextureString", lua_GetCoinTextureString},
                {"GetCoinText",          lua_GetCoinText},
                {"CloseMail",           lua_CloseMail},
                {"SendMail",            lua_SendMail},
                {"GetSendMailItemLink", lua_GetSendMailItemLink},
                {"ClearSendMail",       lua_ClearSendMail},
                {"SetSendMailMoney",    lua_SetSendMailMoney},
                {"SetSendMailCOD",      lua_SetSendMailCOD},
                {"AddSendMailMoney",    lua_AddSendMailMoney},
                {"AddSendMailCOD",      lua_AddSendMailCOD},
                {"GetSendMailMoney",    lua_GetSendMailMoney},
                {"GetSendMailCOD",      lua_GetSendMailCOD},
                {"UseInventoryItem",    lua_UseInventoryItem},
                {"GetInventoryItemDurability", lua_GetInventoryItemDurability},
                {"UseItemByName",       lua_UseItemByName},
                {"SpellTargetItem",     lua_SpellTargetItem},
                {"EquipItemByName",     lua_EquipItemByName},
                {"IsEquippableItem",    lua_IsEquippableItem},
                {"IsEquippedItem",      lua_IsEquippedItem},
                {"GetInventoryItemsForSlot", lua_GetInventoryItemsForSlot},
                {"GetNumEquipmentSets", lua_GetNumEquipmentSets},
                {"GetEquipmentSetInfo", lua_GetEquipmentSetInfo},
                {"GetEquipmentSetInfoByName", lua_GetEquipmentSetInfoByName},
                {"GetEquipmentSetItemIDs", lua_GetEquipmentSetItemIDs},
                {"SaveEquipmentSet",    lua_SaveEquipmentSet},
                {"DeleteEquipmentSet",  lua_DeleteEquipmentSet},
                {"UseEquipmentSet",     lua_UseEquipmentSet},
                {"EquipmentSetContainsLockedItems", lua_EquipmentSetContainsLockedItems},
                {"EquipmentManagerIgnoreSlotForSave",   lua_EquipmentManagerIgnoreSlotForSave},
                {"EquipmentManagerUnignoreSlotForSave", lua_EquipmentManagerUnignoreSlotForSave},
                {"EquipmentManagerClearIgnoredSlotsForSave", lua_EquipmentManagerClearIgnoredSlotsForSave},
                {"EquipmentManagerIsSlotIgnoredForSave", lua_EquipmentManagerIsSlotIgnoredForSave},
                {"RenameEquipmentSet",  lua_RenameEquipmentSet},
                {"GetEquipmentSetLocations", lua_GetEquipmentSetLocations},
                {"LootSlotIsCoin",      lua_LootSlotIsCoin},
                {"LootSlotIsItem",      lua_LootSlotIsItem},
                {"IsFishingLoot",       lua_IsFishingLoot},
                {"CloseLoot",           lua_CloseLoot},
                {"GiveMasterLoot",      lua_GiveMasterLoot},
                {"GetLootRollItemInfo", lua_GetLootRollItemInfo},
                {"GetLootRollItemLink", lua_GetLootRollItemLink},
                {"GetLootRollTimeLeft", lua_GetLootRollTimeLeft},
                {"RollOnLoot",          lua_RollOnLoot},
                {"ConfirmLootRoll",     lua_ConfirmLootRoll},
                {"GetLootMethod",       lua_GetLootMethod},
                {"GetMasterLootCandidate", lua_GetMasterLootCandidate},
                {"GetLootThreshold",    lua_GetLootThreshold},
                {"GetTabardCreationCost", lua_GetTabardCreationCost},
                {"GetSendMailPrice",    lua_GetSendMailPrice},
                {"BuyMerchantItem", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: BuyMerchantItem(index)");   // 0x005854c0
            auto* gh = getGameHandler(L);
            // Only with the player's object (0x004d4db0 type 0x10); then the
            // cursor is put down before anything else (0x00519280(1, 1)).
            if (!gh) return 0;
            if (!gh->getEntityManager().getEntity(gh->getPlayerGuid())) {
                LOG_WARNING("BuyMerchantItem: no player object - nothing done (0x005854c0)");
                return 0;
            }
            clearCursor(L);
            const lua_Integer index = lua_tointeger(L, 1);
            // The quantity only when it is a number above 0, else 1; at most
            // 255 - it goes on as a byte (0x006d2de0's count).
            uint32_t count = 1;
            if (lua_isnumber(L, 2)) {
                const lua_Integer asked = lua_tointeger(L, 2);
                if (asked > 0) count = asked > 0xFF ? 0xFFu : static_cast<uint32_t>(asked);
            }
            const auto& items = gh->getVendorItems().items;
            // A row of the open merchant's list with an item (+4 non-zero).
            const bool row = index >= 1 && index <= static_cast<lua_Integer>(items.size()) &&
                             gh->getVendorGuid() != 0 &&
                             items[static_cast<size_t>(index - 1)].itemId != 0;
            if (!row) {
                LOG_WARNING("BuyMerchantItem(", index, "): no such row of an open merchant - nothing sent");
                return 0;
            }
            const auto& vi = items[static_cast<size_t>(index - 1)];
            gh->buyItem(gh->getVendorGuid(), vi.itemId, vi.slot, count);
            return 0;
        }},
                {"RepairAllItems", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh && gh->getVendorItems().canRepair) {
                bool useGuildBank = luaClientSwitchArg(L, 1, false);
                gh->repairAll(gh->getVendorGuid(), useGuildBank);
            }
            return 0;
        }},
                {"AcceptTrade", [](lua_State* L) -> int {
            // Asked of the taint check first (0x005866e0, kind 7): insecure
            // code accepts a trade only inside a hardware event.
            if (!taint::allowed(L, 7)) return 0;
            auto* gh = getGameHandler(L);
            if (gh) gh->acceptTrade();
            return 0;
        }},
                {"CancelTrade", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // 0x005109e0 -> 0x00704040: the packet, whatever the state.
            if (gh) gh->sendCancelTrade();
            return 0;
        }},
                {"InitiateTrade", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* uid = luaL_checkstring(L, 1);
            if (gh) {
                uint64_t guid = resolveUnitGuid(gh, std::string(uid));
                if (guid != 0) gh->initiateTrade(guid);
            }
            return 0;
        }},
                // ---- Guild bank -----------------------------------------
                //
                // The client opens it, queries a tab, moves items and money in
                // and out, and holds what came back. None of it reached the
                // interface.
                {"GetGuildBankMoney", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? static_cast<double>(
                gh->getGuildBankData().money) : 0.0);
            return 1;
        }},
                // What MSG_GUILD_BANK_MONEY_WITHDRAWN last said, as it said
                // it: -1 is no limit, which the panel tests for itself
                // (`withdrawLimit >= 0`) to show "Unlimited" (0x005a44a0).
                // Not the bank list's allowance, which counts the tab's items.
                {"GetGuildBankWithdrawMoney", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? static_cast<double>(gh->getGuildBankWithdrawMoney()) : 0.0);
            return 1;
        }},
                // 1 when the player is in a guild and their rank may withdraw
                // gold (GR_RIGHT_WITHDRAW_GOLD, 0x80000), nil otherwise
                // (0x005a5f60) - the rank's right, not how much is left.
                {"CanWithdrawGuildBankMoney", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            constexpr uint32_t kWithdrawGold = 0x00080000u;
            if (gh && gh->isInGuild() && (gh->getPlayerGuildRankRights() & kWithdrawGold)) {
                lua_pushnumber(L, 1);
            } else {
                lua_pushnil(L);
            }
            return 1;
        }},
                // 0x005a4410: the current tab byte 0x00c1dc0d plus one.
                {"GetCurrentGuildBankTab", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? (gh->getGuildBankActiveTab() + 1) : 1);
            return 1;
        }},
                {"SetCurrentGuildBankTab", [](lua_State* L) -> int {
            // 0x005a43c0
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: SetCurrentTab(tab)");
            auto* gh = getGameHandler(L);
            const int tab = static_cast<int>(luaL_optnumber(L, 1, 1));
            // Tabs 1..6 only (tab - 1 < 6 unsigned); any other leaves the
            // current one (0x00c1dc0d) as it was.
            if (gh && tab >= 1 && tab <= 6) {
                gh->setGuildBankActiveTab(static_cast<uint8_t>(tab - 1));
            }
            return 0;
        }},
                {"QueryGuildBankTab", [](lua_State* L) -> int {
            // 0x005a5ce0
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: QueryGuildBankTab(tab)");
            // 0x005a5ce0: tabs 1..6 only.
            auto* gh = getGameHandler(L);
            const int tab = static_cast<int>(lua_tonumber(L, 1));
            if (gh && tab >= 1 && tab <= 6) gh->queryGuildBankTab(static_cast<uint8_t>(tab - 1));
            return 0;
        }},
                // How many tabs the guild has bought (0x005a44d0 pushes
                // 0x00c1dc0c): what the bank list's tab names said, what
                // MSG_GUILD_PERMISSIONS said, one more for each bought since.
                // blizzard_guildbankui compares a tab against it to offer the
                // buy screen.
                {"GetNumGuildBankTabs", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? static_cast<lua_Number>(gh->getGuildBankTabCount()) : 0);
            return 1;
        }},
                // GetGuildBankTabInfo(tab) → name, icon, viewable, canDeposit,
                //                            numWithdrawals, remaining
                // (0x005a67f0). Nothing at all without the player. A tab past
                // the count bought, or past six, is nil, nil, nil, nil, 0, 0.
                // Otherwise the name (GUILDBANK_TAB_NUMBER for none), the
                // icon as a path, then off the row of the player's
                // PLAYER_GUILDRANK (0x005a41c0, 0x005a41f0): 1 or nil for view
                // (0x01) and for deposit (0x02), the items a day, and the bank
                // list's allowance, -1 for no limit (0x00c1dc30).
                {"GetGuildBankTabInfo", [](lua_State* L) -> int {
            // T490: the client's usage line (0x00a1615c), not luaL's.
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetGuildBankTabInfo(tab)");
            auto* gh = getGameHandler(L);
            const uint32_t rank = gh ? gh->getPlayerGuildRankField() : 0xFFFFFFFFu;
            if (rank == 0xFFFFFFFFu) return 0;
            const int tab = static_cast<int>(std::lround(luaL_checknumber(L, 1))) - 1;
            if (tab < 0 || tab >= 6 || tab >= gh->getGuildBankTabCount()) {
                lua_pushnil(L);
                lua_pushnil(L);
                lua_pushnil(L);
                lua_pushnil(L);
                lua_pushnumber(L, 0);
                lua_pushnumber(L, 0);
                return 6;
            }
            const auto& tabs = gh->getGuildBankData().tabs;
            const auto* t = static_cast<size_t>(tab) < tabs.size() ? &tabs[static_cast<size_t>(tab)] : nullptr;
            if (t && !t->tabName.empty()) {
                lua_pushstring(L, t->tabName.c_str());
            } else {
                lua_pushstring(L, wowee::game::interfaceFormat("GUILDBANK_TAB_NUMBER", "Tab %d",
                                                               {std::to_string(tab + 1)}).c_str());
            }
            // The tab's icon, INV_Misc_QuestionMark when it has none (the
            // client writes that into the tab), behind StringLookups row 3 -
            // "Interface\\Icons" - and a backslash; with no prefix, neither
            // (0x00634910(3), "%s%s%s" with 0x009e4f88 or 0x009e14ff).
            const std::string icon = (t && !t->tabIcon.empty()) ? t->tabIcon
                                                                : std::string("INV_Misc_QuestionMark");
            const std::string prefix = stringLookup(gh, 3);
            lua_pushstring(L, (prefix + (prefix.empty() ? "" : "\\") + icon).c_str());
            uint32_t flags = 0;
            int32_t perDay = 0;
            if (const auto* row = gh->getGuildRankRow(rank)) {
                flags = row->bankTabRights[static_cast<size_t>(tab)];
                perDay = static_cast<int32_t>(row->bankTabSlotsPerDay[static_cast<size_t>(tab)]);
            }
            if (flags & 0x01u) lua_pushnumber(L, 1); else lua_pushnil(L);
            if (flags & 0x02u) lua_pushnumber(L, 1); else lua_pushnil(L);
            lua_pushnumber(L, perDay);
            lua_pushnumber(L, static_cast<double>(gh->getGuildBankData().withdrawAmount));
            return 6;
        }},
                // GetGuildBankItemInfo(tab, slot) → texture, count, locked
                {"GetGuildBankItemInfo", [](lua_State* L) -> int {
            // 0x005a6000
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: GetGuildBankItemInfo(tab, slot)");
            auto* gh = getGameHandler(L);
            const int tab  = static_cast<int>(luaL_optnumber(L, 1, 0));
            const int slot = static_cast<int>(luaL_optnumber(L, 2, 0));
            // An empty slot or an item not yet known: nil, 0, nil.
            const auto none = [L]() { lua_pushnil(L); lua_pushnumber(L, 0); lua_pushnil(L); return 3; };
            if (!gh) return none();
            const auto* found = guildBankItemAt(gh, tab, slot);
            if (!found) return none();
            const auto& it = *found;
            gh->ensureItemInfo(it.itemEntry);
            const auto* info = gh->getItemInfo(it.itemEntry);
            const std::string icon =
                info ? gh->getItemIconPath(info->displayInfoId) : std::string();
            if (icon.empty()) return none();
            lua_pushstring(L, icon.c_str());
            lua_pushnumber(L, it.stackCount);
            // Locked while its item is on the cursor (0x005137d0 sets +0x24,
            // 0x005a4c40 reads it); the drop lets it go, a move's as well
            // (0x005a5410 ends in 0x00519280(1, 1) -> 0x005a4ce0).
            const auto& held = guildBankCursorSlot();
            luaPushOneOrNil(L, held.tab == tab && held.slot == slot ? 1 : 0);
            return 3;
        }},
                // GetGuildBankItemLink(tab, slot) → hyperlink
                {"GetGuildBankItemLink", [](lua_State* L) -> int {
            // 0x005a4d30
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: GetGuildBankItemLink(tab, slot)");
            auto* gh = getGameHandler(L);
            const int tab  = static_cast<int>(luaL_optnumber(L, 1, 0));
            const int slot = static_cast<int>(luaL_optnumber(L, 2, 0));
            if (!gh) return 0;
            const auto* found = guildBankItemAt(gh, tab, slot);
            if (!found) return 0;   // empty slot: nothing
            const auto& it = *found;
            gh->ensureItemInfo(it.itemEntry);
            const auto* info = gh->getItemInfo(it.itemEntry);
            if (!info) return 0;
            // The same shape GetContainerItemLink builds, so a link from
            // the guild bank behaves like one from a bag everywhere it is
            // handed on to.
            // Named with what it rolled (0x0061e290 -> 0x00706d70).
            const std::string link = game::itemChatLink(
                it.itemEntry, info->quality,
                gh->itemNameWithProperty(info->name, static_cast<int32_t>(it.randomPropertyId)), game::ItemLinkInstance{
                    it.enchantId, {}, static_cast<int32_t>(it.randomPropertyId), 0},
                gh->getPlayerLevel());
            lua_pushstring(L, link.c_str());
            return 1;
        }},
                // Moving an item within the bank needs a cursor that can hold
                // a guild bank slot, which this client does not model - the
                // withdraw and deposit packets move an item straight to or
                // from a bag. AutoStoreGuildBankItem does that and works;
                // these two say nothing rather than half-moving something.
                {"CloseGuildBankFrame", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->closeGuildBank();
            return 0;
        }},
                {"DepositGuildBankMoney", [](lua_State* L) -> int {
            // 0x005a5e20: the amount ROUNDed (fistp) and taken unsigned.
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: DepositGuildBankMoney(money)");
            auto* gh = getGameHandler(L);
            if (gh) gh->depositGuildBankMoney(
                static_cast<uint32_t>(static_cast<int64_t>(std::nearbyint(lua_tonumber(L, 1)))));
            return 0;
        }},
                {"WithdrawGuildBankMoney", [](lua_State* L) -> int {
            // 0x005a5ef0, rounded as the deposit.
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: WithdrawGuildBankMoney(money)");
            auto* gh = getGameHandler(L);
            if (gh) gh->withdrawGuildBankMoney(
                static_cast<uint32_t>(static_cast<int64_t>(std::nearbyint(lua_tonumber(L, 1)))));
            return 0;
        }},
                {"AutoStoreGuildBankItem", [](lua_State* L) -> int {
            // 0x005a63f0: both numbers or the usage line; nothing without the
            // player or a banker; tab 1..6 and slot 1..98 rounded; then the
            // cursor let go (0x00519280) before the slot is looked at.
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: AutoStoreGuildBankItem(tab, slot)");
            auto* gh = getGameHandler(L);
            auto* inv = gh ? gh->getInventoryHandler() : nullptr;
            if (!inv || gh->getPlayerGuildRankField() == 0xFFFFFFFFu || inv->getGuildBankerGuid() == 0) return 0;
            const uint8_t tab0 = static_cast<uint8_t>(static_cast<uint8_t>(std::lround(lua_tonumber(L, 1))) - 1u);
            const uint8_t slot0 = static_cast<uint8_t>(static_cast<uint8_t>(std::lround(lua_tonumber(L, 2))) - 1u);
            if (tab0 >= 6 || slot0 >= 98) return 0;
            clearCursor(L);
            // A spell waiting for a target put down when the slot holds an
            // item (0x005a63f0: 0x007fd620 -> 0x00809a60).
            if (gh->getGuildBankData().slotAt(tab0, slot0)) stopSpellTargetingFor(gh);
            inv->guildBankAutoStore(tab0, slot0);
            return 0;
        }},
                // Rank *is* in what this client parses - the roster carries a
                // rankIndex per member and the chat handler has been reading
                // the player's own to decide whether to show officer chat. The
                // comment that used to sit here said otherwise, and answering
                // no meant a guild master was offered none of what is theirs.
                // Rank zero is the guild master; an unknown rank is not.
                {"IsGuildLeader", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            luaPushOneOrNil(L, gh && gh->getPlayerGuildRankIndex() == 0 ? 1 : 0);
            return 1;
        }},
                // The transaction log, the tab text and the tabard are not in
                // what this client parses. Each answers empty rather than
                // inventing a history nobody made.
                // The log tab asks for a tab's history and then walks it.
                // This accepted the ask and sent nothing, so the walk below
                // always found none - an empty page over a log the server
                // keeps. Tab seven in FrameXML's numbering is the money log.
                {"QueryGuildBankLog", [](lua_State* L) -> int {
            // 0x005a6d50
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: QueryGuildBankLog(tab)");
            // 0x005a6d50 -> 0x005a58c0: rounded, the byte less one, at a banker.
            auto* gh = getGameHandler(L);
            const auto tab = static_cast<uint8_t>(static_cast<uint8_t>(std::lround(lua_tonumber(L, 1))) - 1u);
            if (gh) gh->requestGuildBankLog(tab);
            return 0;
        }},
                // Ask for a tab's info text. The panel calls this when a tab is
                // opened and reads the answer with GetGuildBankText below.
                {"QueryGuildBankText",  [](lua_State* L) -> int {
            // 0x005a7110
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: QueryGuildBankLog(tab)");
            // 0x005a7110 -> 0x005a5940: rounded, the byte less one; asked at a
            // banker while stale, else GUILDBANK_UPDATE_TEXT at once.
            auto* gh = getGameHandler(L);
            const auto tab = static_cast<uint8_t>(static_cast<uint8_t>(std::lround(lua_tonumber(L, 1))) - 1u);
            if (gh) gh->queryGuildBankText(tab);
            return 0;
        }},
                // A purchased tab's text, "" when it has none; nil for a tab
                // the bank does not have (0x005a45e0).
                {"GetGuildBankText",    [](lua_State* L) -> int {
            // 0x005a45e0
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: GetGuildBankText(tab)");
            auto* gh = getGameHandler(L);
            const int tab = static_cast<int>(std::lround(lua_tonumber(L, 1)));
            if (gh && tab >= 1 && tab <= 6 && tab <= static_cast<int>(gh->getGuildBankData().tabs.size())) {
                lua_pushstring(L, gh->getGuildBankTabText(static_cast<uint8_t>(tab - 1)).c_str());
                return 1;
            }
            lua_pushnil(L);
            return 1;
        }},
                // SetGuildBankText(tab, text) - the info panel on a guild
                // bank tab. The opcode existed and nothing built it, so the
                // edit box saved nothing. FrameXML counts tabs from one and
                // the wire counts from zero, the same offset
                // GetCurrentGuildBankTab already applies in reverse.
                {"SetGuildBankText", [](lua_State* L) -> int {
            // 0x005a7180
            if (!lua_isnumber(L, 1) || !lua_isstring(L, 2))
                return luaL_error(L, "Usage: SetGuildBankText(tab, text)");
            // Rounded, the byte less one (0x005a7180 -> 0x005a5c40).
            auto* gh = getGameHandler(L);
            const auto tab = static_cast<uint8_t>(static_cast<uint8_t>(std::lround(lua_tonumber(L, 1))) - 1u);
            const char* text = luaL_optstring(L, 2, "");
            // 0x007e1830 with 0x800 and 0x2000: every '|' left behind, cut
            // where its 2048th character starts (2047 kept).
            const std::string kept = game::clientTextCopy(text ? text : "", 0x800, 0x2000, false);
            if (gh) gh->setGuildBankTabText(tab, kept);
            return 0;
        }},
                {"GetNumGuildBankTransactions", [](lua_State* L) -> int {
            // 0x005a4520
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: GetNumGuildBankTransactions(tab)");
            auto* gh = getGameHandler(L);
            // Rounded; tabs 1..6 and 7, the money log (0x00c1dbf0 + 4 * (tab - 1)).
            const long tab = std::lround(lua_tonumber(L, 1));
            lua_pushnumber(L, (gh && tab >= 1 && tab <= 7)
                ? static_cast<lua_Number>(gh->getGuildBankLog(static_cast<uint8_t>(tab - 1)).size())
                : 0);
            return 1;
        }},
                // 0x005a45b0: the money log's count 0x00c1dc08.
                {"GetNumGuildBankMoneyTransactions", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh
                ? static_cast<lua_Number>(gh->getGuildBankLog(kGuildBankMoneyTab).size())
                : 0);
            return 1;
        }},
                // type, name, itemLink, count, tab1, tab2, year, month, day, hour
                {"GetGuildBankTransaction", [](lua_State* L) -> int {
            // 0x005a6dc0
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: GetGuildBankTransaction(tab, index)");
            auto* gh = getGameHandler(L);
            // Both rounded, as 0x005a6dc0 reads them.
            const int tab = static_cast<int>(std::lround(lua_tonumber(L, 1)));
            const int index = static_cast<int>(std::lround(lua_tonumber(L, 2)));
            if (!gh || tab < 1 || index < 1) return 0;
            const auto& log = gh->getGuildBankLog(static_cast<uint8_t>(tab - 1));
            if (index > static_cast<int>(log.size())) return 0;
            const auto& e = log[static_cast<size_t>(index) - 1];

            lua_pushstring(L, bankLogTypeName(e.type));
            pushNameOrNil(L, gh->lookupName(e.playerGuid));
            pushItemLinkOrEmpty(L, gh, e.itemId);
            lua_pushnumber(L, e.count);
            // A move out of this tab (3) is (this tab, the other); a move into
            // it (7) the other way round; anything else nil, nil.
            if (e.type == 3) { lua_pushnumber(L, tab); lua_pushnumber(L, e.otherTab + 1); }
            else if (e.type == 7) { lua_pushnumber(L, e.otherTab + 1); lua_pushnumber(L, tab); }
            else { lua_pushnil(L); lua_pushnil(L); }
            pushTimeAgo(L, bankLogAgeNow(e));
            return 10;
        }},
                // type, name, amount, year, month, day, hour
                {"GetGuildBankMoneyTransaction", [](lua_State* L) -> int {
            // 0x005a4e50
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: GetGuildBankMoneyTransaction(index)");
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(std::lround(lua_tonumber(L, 1)));   // rounded
            if (!gh || index < 1) return 0;
            const auto& log = gh->getGuildBankLog(kGuildBankMoneyTab);
            if (index > static_cast<int>(log.size())) return 0;
            const auto& e = log[static_cast<size_t>(index) - 1];

            lua_pushstring(L, bankMoneyLogTypeName(e.type));
            pushNameOrNil(L, gh->lookupName(e.playerGuid));
            lua_pushnumber(L, e.count);              // copper
            pushTimeAgo(L, bankLogAgeNow(e));
            return 7;
        }},
                // The six textures a guild tabard is drawn from, in the order
                // the guild bank unpacks them: background upper and lower,
                // emblem upper and lower, border upper and lower.
                //
                // This answered nothing, and the data was in hand the whole
                // time - SMSG_GUILD_QUERY_RESPONSE carries the emblem style
                // and colour, the border style and colour and the background
                // colour, and handleGuildQueryResponse keeps the whole struct.
                // A grep for the field names does not see that, because it is
                // assigned wholesale as `guildQueryData_ = data`.
                //
                // The names are built rather than looked up: the install has
                // 6118 of these and they are named by index -
                // background_<colour>, emblem_<style>_<colour>,
                // border_<style>_<colour>, each in an upper and a lower half.
                // Ranges measured from the files present rather than guessed,
                // and the guess was wrong both ways: 51 backgrounds, 170 emblem
                // styles - not 100 - of 17 colours each, and 10 border styles
                // of which the first six have 17 colours and the last four have
                // only 4.
                //
                // Out of range answers nothing rather than naming a file that
                // is not there, which is what the server sends for a guild with
                // no emblem chosen. The guild bank guards for that and falls
                // back to its own default background - so a wrong name would be
                // worse than no name, since a non-nil one stops that fallback.
                {"GetGuildTabardFileNames", [](lua_State* L) -> int {
            // No tabard: six nils (0x005a6ba0).
            const auto none = [L]() { for (int i = 0; i < 6; ++i) lua_pushnil(L); return 6; };
            auto* gh = getGameHandler(L);
            if (!gh) return none();
            const auto& g = gh->getGuildQueryData();
            if (g.guildId == 0) return none();
            const uint32_t kBorderColors = (g.borderStyle <= 5) ? 16u : 3u;
            if (g.backgroundColor > 50 || g.emblemStyle > 169 ||
                g.emblemColor > 16 || g.borderStyle > 9 ||
                g.borderColor > kBorderColors) {
                return none();
            }
            auto push = [&](const char* kind, uint32_t a, int b, const char* half) {
                char buf[128];
                if (b < 0) {
                    std::snprintf(buf, sizeof(buf),
                                  "Textures\\GuildEmblems\\%s_%02u_%s_U", kind, a, half);
                } else {
                    std::snprintf(buf, sizeof(buf),
                                  "Textures\\GuildEmblems\\%s_%02u_%02d_%s_U",
                                  kind, a, b, half);
                }
                lua_pushstring(L, buf);
            };
            push("Background", g.backgroundColor, -1, "TU");
            push("Background", g.backgroundColor, -1, "TL");
            push("Emblem", g.emblemStyle, static_cast<int>(g.emblemColor), "TU");
            push("Emblem", g.emblemStyle, static_cast<int>(g.emblemColor), "TL");
            push("Border", g.borderStyle, static_cast<int>(g.borderColor), "TU");
            push("Border", g.borderStyle, static_cast<int>(g.borderColor), "TL");
            return 6;
        }},
                // CanEditGuildTabInfo(tab) - 1 when the player's rank may
                // update that tab's text (0x04 of its flags on the rank's
                // row), nil otherwise; a tab past six has no flags
                // (0x005cc290).
                {"CanEditGuildTabInfo", [](lua_State* L) -> int {
            // T490: the client's usage line (0x00a19e50), not luaL's.
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: CanEditGuildTabInfo(tab)");
            auto* gh = getGameHandler(L);
            const int tab = static_cast<int>(std::lround(luaL_checknumber(L, 1))) - 1;
            uint32_t flags = 0;
            if (gh && tab >= 0 && tab < 6) {
                if (const auto* row = gh->getGuildRankRow(gh->getPlayerGuildRankField()))
                    flags = row->bankTabRights[static_cast<size_t>(tab)];
            }
            if (flags & 0x04u) lua_pushnumber(L, 1); else lua_pushnil(L);
            return 1;
        }},
                // SetGuildBankTabInfo(tab, name, icon) - the rename popup's
                // Okay. The tab is FrameXML's, counted from one.
                {"SetGuildBankTabInfo", [](lua_State* L) -> int {
            // 0x005a6a00
            if (!lua_isnumber(L, 1) || !lua_isstring(L, 2) || !lua_isnumber(L, 3))
                return luaL_error(L, "Usage: SetGuildBankTabInfo(tab, name, iconIndex)");
            auto* gh = getGameHandler(L);
            // The third argument is an index into the icon list the macro
            // frame offers (0x00564d90); its icon's name is what is sent.
            const int tab = static_cast<int>(std::lround(lua_tonumber(L, 1)));
            const char* name = lua_tostring(L, 2);
            lua_getglobal(L, "GetMacroIconInfo");
            lua_pushvalue(L, 3);
            std::string icon;
            if (lua_pcall(L, 1, 1, 0) == 0 && lua_isstring(L, -1)) icon = lua_tostring(L, -1);
            lua_pop(L, 1);
            // The list holds full paths; the bank keeps the bare icon name.
            if (const auto slash = icon.find_last_of('\\'); slash != std::string::npos) icon.erase(0, slash + 1);
            // The name as 0x005a5a00 takes it (0x007e1830: 16 characters,
            // one line, no '|').
            const std::string kept = game::clientTextCopy(name ? name : "", 0x10, 0x40, true);
            // An index past the icon list: nothing (0x005a6a00). Then the
            // name rules (0x007e1fb0): a refused name is worded on the error
            // line (0x005218c0) and nothing is sent.
            if (icon.empty()) return 0;
            if (const uint32_t reason = game::name_rules::checkGuildBankTabName(kept)) {
                if (gh) gh->showNameError(reason);
                return 0;
            }
            if (gh && tab >= 1 && !icon.empty())
                gh->setGuildBankTabInfo(static_cast<uint8_t>(tab - 1), kept.c_str(), icon.c_str());
            return 0;
        }},
                // What the next tab costs, in copper, or nil once all six are
                // bought - and nil is the load-bearing part: the panel does
                // `if ( not tabCost )` to decide the guild has them all, and
                // zero is true in Lua, so answering zero kept the buy screen up
                // for a guild with nothing left to buy and priced it at nothing.
                //
                // BuyGuildBankTab does send, so this was not a dead number on a
                // dead screen: it offered a real purchase at a made-up price.
                // The six are the client's own constants in WoW rather than
                // anything the server sends, and AzerothCore's defaults are the
                // same figures - 100g, 250g, 500g, 1000g, 2500g, 5000g - though
                // Guild.BankTabCost0-5 can be configured away from them.
                {"GetGuildBankTabCost", [](lua_State* L) -> int {
            constexpr const auto& kTabCost = game::InventoryHandler::kGuildBankTabCost;
            auto* gh = getGameHandler(L);
            // Indexed by the count bought (0x005a6b20).
            const size_t owned = gh ? gh->getGuildBankTabCount() : 0;
            if (owned >= kTabCost.size()) { lua_pushnil(L); return 1; }
            lua_pushnumber(L, static_cast<lua_Number>(kTabCost[owned]));
            return 1;
        }},
                // ---- Auction house, the acting half ---------------------
                //
                // The listing half was already here; these are the calls that
                // search, bid, sell and cancel, all of which the client can
                // send and none of which the interface could reach.
                {"CanSendAuctionQuery", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // Two returns (0x0059c740): whether the list named - the search's
            // without a name - may be asked for, and whether a getAll sweep
            // may be: the same, and fifteen minutes since the last this session.
            int list = 0;
            if (lua_isstring(L, 1)) {
                std::string which(lua_tostring(L, 1));
                toLowerInPlace(which);
                list = which == "list" ? 0 : which == "bidder" ? 1 : which == "owner" ? 2 : 3;
            }
            // No test of an open auction house (T472): 1 after the close
            // and before any was opened, by the throttle alone.
            const auto* inv = gh ? gh->getInventoryHandler() : nullptr;
            const bool may = inv && inv->auctionListThrottleAllows(list);
            luaPushOneOrNil(L, may);
            luaPushOneOrNil(L, may && inv && inv->auctionGetAllAllowed());
            return 2;
        }},
                // QueryAuctionItems(name, minLevel, maxLevel, invType, class,
                //                   subclass, page, isUsable, quality)
                {"QueryAuctionItems", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            // Any query, not a getAll alone (0x0059bcf0): with an auctioneer,
            // no search answer still due and the realm's wait since the last
            // one passed - otherwise nothing goes and nothing is said.
            if (!gh->auctionListMayBeAsked(0)) return 0;
            const char* name = luaL_optstring(L, 1, "");
            // Every argument here is a widget's own output, handed over
            // untouched by AuctionFrameBrowse_SearchHelper - so the level
            // bounds arrive as the text of an edit box. An empty box gives ""
            // rather than nil, which luaL_optnumber does not treat as absent
            // but as a string that will not convert, and raises on. The level
            // boxes start empty, so the commonest search of all - type a name,
            // press Search - died here before a single byte went out.
            const uint8_t lo  = static_cast<uint8_t>(luaOptNumberText(L, 2, 0));
            const uint8_t hi  = static_cast<uint8_t>(luaOptNumberText(L, 3, 0));
            // The three filters arrive as positions in the lists above, not as
            // the ids the wire wants - and nil, for "not filtered", arrives as
            // zero. Zero is a real item class, so this used to ask the server
            // for Consumables whenever nobody had picked a category: a plain
            // search by name found nothing but food. Row zero of each shared
            // list is "All", so the lookup turns both cases into the right
            // answer at once.
            //
            // As 0x0059bcf0 reads them: the slot is a row of all fourteen,
            // whatever the class - FrameXML numbers it by its pair position in
            // GetAuctionInvTypes' answer, hidden rows included. The subclass
            // is the n-th listed ItemSubClass row of the class, read only
            // when a class was given.
            const int invIdx = static_cast<int>(luaOptNumberText(L, 4, 0));
            const int clsIdx = static_cast<int>(luaOptNumberText(L, 5, 0));
            const int subIdx = static_cast<int>(luaOptNumberText(L, 6, 0));
            const auto* clsRow = game::auctionClassAt(clsIdx);
            const uint32_t cls = clsRow ? clsRow->classId : game::kAuctionAny;
            const uint32_t inv = game::auctionInvTypeIdAt(invIdx);
            uint32_t sub = game::kAuctionAny;
            if (clsRow && subIdx > 0) {
                const auto& rows = auctionSubClassTable(gh);
                const auto listed = game::auctionSubClassRows(rows.data(), rows.size(), cls);
                if (subIdx <= static_cast<int>(listed.size())) sub = listed[subIdx - 1]->subId;
            }
            const uint32_t page = static_cast<uint32_t>(luaOptNumberText(L, 7, 0));
            const uint8_t usable = lua_toboolean(L, 8) ? 1 : 0;
            // The rarity dropdown's "All" is -1, not nil, and casting a
            // negative double straight to uint32_t is undefined - it happens to
            // land on the 0xFFFFFFFF the server reads as "any quality" on the
            // machines this has run on, which is not the same as meaning to.
            const int qualityIdx = static_cast<int>(luaOptNumberText(L, 9, -1));
            const uint32_t quality = qualityIdx < 0
                ? game::kAuctionAny : static_cast<uint32_t>(qualityIdx);
            // The page is a page; the wire wants the row it starts at.
            //
            // The ordering travels with the query rather than being applied to
            // what comes back. That is the browse tab's own design: clicking a
            // column header calls AuctionFrameBrowse_Search, not
            // SortAuctionApplySort, so nothing sorts the browse list locally
            // and a query that leaves the sort block empty leaves the headers
            // inert.
            // The tenth, a boolean, asks for every auction at once; refused
            // without a word inside fifteen minutes of the last one, or while
            // a search may not go (0x0059bcf0).
            const bool getAll = lua_isboolean(L, 10) && lua_toboolean(L, 10);
            if (getAll) {
                const auto* handler = gh->getInventoryHandler();
                if (gh->getAuctionSearchDelay() > 0.0f || !handler || !handler->auctionGetAllAllowed())
                    return 0;
            }
            gh->auctionSearch(name, lo, hi, quality, cls, sub, inv, usable,
                              page * 50, wireAuctionSort("list"), getAll);
            return 0;
        }},
                {"GetOwnerAuctionItems", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->requestOwnerAuctions();
            return 0;
        }},
                {"GetBidderAuctionItems", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->requestBidderAuctions(static_cast<uint32_t>(
                    std::clamp(std::llround(luaL_optnumber(L, 1, 0)), 0LL, 1000000LL)));
            return 0;
        }},
                // PlaceAuctionBid(list, index, bid) - a bid equal to the
                // buyout is a buyout, which is how the panel asks for one
                // (0x0059da40; the checks are GameHandler::auctionBid's).
                {"PlaceAuctionBid", [](lua_State* L) -> int {
            // 0x0059da40: a text and two numbers, else the usage line; the
            // index and the bid rounded; the list named case-insensitively
            // (0x0076e780), and none for any other name.
            if (!lua_isstring(L, 1) || !lua_isnumber(L, 2) || !lua_isnumber(L, 3))
                return luaL_error(L, "Usage: PlaceAuctionBid(\"type\", index, bid)");
            auto* gh = getGameHandler(L);
            const int which = auctionListIndex(lua_tostring(L, 1));
            const int64_t index = std::llround(lua_tonumber(L, 2));
            const uint32_t bid = static_cast<uint32_t>(std::llround(lua_tonumber(L, 3)));
            if (!gh) return 0;
            // 0x0059da40 asks the taint check (kind 8: a hardware event).
            if (!taint::allowed(L, 8)) return 0;
            const auto& res = auctionListFor(gh, which);
            if (index < 1 || index > static_cast<int64_t>(res.auctions.size())) return 0;
            gh->auctionBid(res.auctions[static_cast<size_t>(index - 1)], bid);
            return 0;
        }},
                {"CancelAuction", [](lua_State* L) -> int {
            // 0x0059ddf0 (its usage line names SetSelectedAuctionItem, as
            // 12340's does): an owner row that is no pending sale (+0x9c);
            // with a bid on it the player must have 5% of the bid
            // (round(bid * 0.05)), else ERR_NOT_ENOUGH_MONEY.
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetSelectedAuctionItem(index)");
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(std::llround(lua_tonumber(L, 1)));
            if (!gh) return 0;
            if (!taint::allowed(L, 8)) return 0;   // 0x0059ddf0, as PlaceAuctionBid
            const auto& res = gh->getAuctionOwnerResults();
            if (index < 1 || index > static_cast<int>(res.auctions.size())) return 0;
            const auto& row = res.auctions[static_cast<size_t>(index - 1)];
            if (row.pendingSale) return 0;
            if (row.currentBid != 0 &&
                gh->getMoneyCopper() < static_cast<uint64_t>(std::llround(static_cast<float>(row.currentBid) * 0.05f))) {
                gh->addUIError(game::interfaceString("ERR_NOT_ENOUGH_MONEY", "You don't have enough money."));
                gh->playGameErrorSound("ERR_NOT_ENOUGH_MONEY");
                return 0;
            }
            gh->auctionCancelItem(row.auctionId);
            return 0;
        }},
                {"CanCancelAuction", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: CanCancelAuction(index)");   // 0x0059c9f0
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            const auto* res = gh ? &gh->getAuctionOwnerResults() : nullptr;
            // Only one that has not been bid on: cancelling after a bid costs
            // a fee this client does not model, and the server refuses anyway.
            const bool ok = res && index >= 1 &&
                            index <= static_cast<int>(res->auctions.size()) &&
                            res->auctions[index - 1].currentBid == 0;
            luaPushOneOrNil(L, ok ? 1 : 0);
            return 1;
        }},
                // StartAuction(minBid, buyout, duration, stackSize, numStacks)
                {"StartAuction", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // 0x0059f990: the first three must be numbers.
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2) || !lua_isnumber(L, 3))
                return luaL_error(L, "Usage: StartAuction(minBid, buyoutPrice, runTime, count)");
            // Each read rounded and taken as an unsigned word, as its fistp does.
            const auto word = [L](int i) {
                return static_cast<uint32_t>(static_cast<int64_t>(std::nearbyint(lua_tonumber(L, i))));
            };
            if (!gh) return 0;
            uint64_t guid = 0;
            const auto* item = auctionSellItemSlot(gh, &guid);
            if (!item || guid == 0) return 0;
            // No template, nothing posted and nothing said.
            const auto* itemInfo = gh->getItemInfo(item->item.itemId);
            if (!itemInfo || !itemInfo->valid) return 0;
            // Its own two refusals, said (rows 400 and 0x191); the worn test
            // here has no exemption for a wrapped item.
            if (auctionItemWorn(gh, *item, guid, false)) {
                sayAuctionRefusal(gh, kAuctionRepairItem);
                return 0;
            }
            if (auctionChargesUsed(gh, *itemInfo, guid)) {
                sayAuctionRefusal(gh, kAuctionUsedCharges);
                return 0;
            }
            const uint32_t bid = word(1);
            uint32_t buy = word(2);
            // A buyout under the bid is raised to it; none stays none.
            if (buy != 0 && buy < bid) buy = bid;
            // runTime 1, 2 and 3 are twelve, twenty-four and forty-eight hours
            // (0x00a15248); anything else is twenty-four (0x5a0 minutes).
            const uint32_t dur = game::auctionDurationMinutes(
                static_cast<uint32_t>(static_cast<int64_t>(std::nearbyint(lua_tonumber(L, 3) - 1.0))) + 1u);
            // The fourth argument is the size of one stack and the fifth is how
            // many such stacks to post: there is no multisell opcode, each
            // auction is an ordinary CMSG_AUCTION_SELL_ITEM naming its sources.
            // An absent fourth is 0, written into the request as it is; an
            // absent fifth is 1.
            const uint32_t stack = lua_isnumber(L, 4) ? word(4) : 0u;
            const uint32_t stacks = lua_isnumber(L, 5) ? word(5) : 1u;
            // One auction the held item covers goes out from that item alone,
            // whatever else of it is carried.
            const uint32_t held = item->item.stackCount ? item->item.stackCount : 1;
            if (stack <= held && stacks < 2) {
                gh->auctionSellItems({{guid, stack}}, bid, buy, dur);
                releaseSellBox(gh);
                return 0;
            }
            // The sources: every stack of that item the player carries, not the
            // one in the slot - five stacks of twenty herbs post as five
            // auctions of twenty, each drawn from whichever bags hold them.
            std::vector<AuctionSource> sources =
                auctionSources(gh, item->item.itemId, uint64_t(stack) * stacks);
            uint64_t carried = 0;
            for (const auto& s : sources) carried += s.count;
            // Asked for nothing, the walk (0x0059f5a0) never reaches its count.
            if (uint64_t(stack) * stacks == 0 || uint64_t(stack) * stacks > carried) {
                // Row 0x2d4, said before any of them go out - the reference
                // (0x0059f640) asks whether the source items cover
                // stacks*stackSize and posts nothing when they do not. What it
                // then does is the part that was not obvious: it empties the
                // pending item anyway, through 0x0059a560, the routine every
                // path out of StartAuction ends in. So the player who typed
                // "5 stacks" beside a stack of twenty has to put the item back,
                // and the two calls below are that routine's pair - the raise it
                // makes is script event 0x1a1, NEW_AUCTION_UPDATE, with no
                // arguments.
                gh->sayGameError(server_notice::kAuctionNotEnoughItems);
                releaseSellBox(gh);
                return 0;
            }
            std::vector<std::pair<uint64_t, uint32_t>> walk;
            walk.reserve(sources.size());
            for (const auto& src : sources) walk.emplace_back(src.guid, src.count);
            if (stacks > 1) {
                // 0x0059f990: AUCTION_MULTISELL_START and the first post; the
                // rest go one by one as the realm takes each (0x0059ffb0 ->
                // 0x0059ba80), and the box stays filled until the end.
                gh->auctionMultisellStart(std::move(walk), stack, stacks, bid, buy, dur);
                return 0;
            }
            // One auction from several sources: posted (0x0059ba80 from the
            // end of the walk), then the box let go (0x0059a560).
            std::vector<std::pair<uint64_t, uint32_t>> parts;
            uint32_t left = stack;
            while (left > 0 && !walk.empty()) {
                auto& src = walk.back();
                const uint32_t used = std::min(left, src.second);
                parts.emplace_back(src.first, used);
                src.second -= used;
                left -= used;
                if (src.second == 0) walk.pop_back();
            }
            gh->auctionSellItems(parts, bid, buy, dur);
            releaseSellBox(gh);
            return 0;
        }},
                // The sell slot: the item the player dropped on it, held here
                // because it is the panel's own state until StartAuction sends
                // it.
                {"ClickAuctionSellItemButton", [](lua_State* L) -> int {
            // 0x0059d410: the item carried is offered. One that may not be
            // sold is refused with its reason said (0x0059d0b0) and stays in
            // the hand; the item already in the box put down again where it
            // came from; anything else takes the box, and what the box held
            // comes up onto the cursor in its place - with nothing carried,
            // a click lifts the boxed item out. NEW_AUCTION_UPDATE when the
            // box changed.
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            AuctionSellSlot candidate{};
            if (uint8_t bag = 0, slot = 0; wowee::ui::frameXmlCursorWireSlot(bag, slot)) {
                candidate = {.held = true, .bag = bag, .slot = slot};
                const AuctionSellSlot previous = auctionSellSlot(gh);
                auctionSellSlot(gh) = candidate;
                uint64_t guid = 0;
                const auto* offered = auctionSellItemSlot(gh, &guid);
                auctionSellSlot(gh) = previous;
                // Equipment and the bank produce wire pairs too, and neither
                // can be auctioned from here.
                if (!offered || guid == 0) return 0;
                if (const auto* refusal = auctionRefusal(gh, *offered, guid)) {
                    sayAuctionRefusal(gh, *refusal);
                    return 0;
                }
            }
            const AuctionSellSlot previous = auctionSellSlot(gh);
            const bool previousHeld = auctionSellItemSlot(gh) != nullptr;
            if (candidate.held == previousHeld &&
                (!candidate.held || (candidate.bag == previous.bag && candidate.slot == previous.slot))) {
                clearCursor(L);
                return 0;
            }
            auctionSellSlot(gh) = candidate;
            clearCursor(L);
            if (previousHeld) {
                // The wire pair back to the interface's (bag, slot).
                int bag = -1, slot = 0;
                if (previous.bag == 0xFF) {
                    bag = 0;
                    slot = static_cast<int>(previous.slot) - game::slots::backpackWireSlot(0) + 1;
                } else {
                    for (int b = 0; b < game::Inventory::NUM_BAG_SLOTS; ++b)
                        if (previous.bag == static_cast<uint8_t>(game::slots::wornBagContainer(b))) {
                            bag = b + 1;
                            slot = previous.slot + 1;
                        }
                }
                if (bag >= 0) pickupSplitFromContainer(L, gh, bag, slot, 0);
            }
            fireAuctionSellUpdate(gh);
            return 0;
        }},
                {"CancelSell", [](lua_State* L) -> int {
            // 0x0059b040: only a multisell under way (0x00c0f434) is ended;
            // with none, the sell box keeps its item.
            auto* gh = getGameHandler(L);
            if (auto* inv = gh ? gh->getInventoryHandler() : nullptr) inv->cancelAuctionMultisell();
            return 0;
        }},
                {"GetAuctionSellItemInfo", [](lua_State* L) -> int {
            // name, texture, count, quality, canUse, price, pricePerUnit,
            // stackCount, totalCount - what the sell tab draws in its slot and
            // what its deposit and stack controls are figured from.
            //
            // The last three were missing, and the tab does `if totalCount > 1`
            // the moment an item is dropped in, so it raised on a nil rather
            // than showing a slot without stack controls. stackCount is the
            // item's maximum stack and totalCount is how many the player holds:
            // UpdateMaximumButtons caps the stack size at min(totalCount,
            // stackCount) and the number of stacks at totalCount / stackSize.
            auto* gh = getGameHandler(L);
            const auto* held = auctionSellItemSlot(gh);
            if (!held) {
                // An empty slot is not a bare nil (0x0059f760): no name or
                // texture, a count of 1, quality -1, no canUse, and zeros.
                // The sell tab's NEW_AUCTION_UPDATE handler indexes
                // ITEM_QUALITY_COLORS with the quality, which has a -1 row
                // and no nil one - so after a post emptied the slot it raised
                // "attempt to index local 'color'".
                auctionSellSlot(gh) = AuctionSellSlot{};
                lua_pushnil(L);
                lua_pushnil(L);
                lua_pushnumber(L, 1);
                lua_pushnumber(L, -1);
                lua_pushnil(L);
                for (int i = 0; i < 4; ++i) lua_pushnumber(L, 0);
                return 9;
            }
            const auto& s = *held;
            const auto* info = gh->getItemInfo(s.item.itemId);
            // NEW_AUCTION_UPDATE when an item not cached yet is answered
            // (0x0059a3e0).
            if (!info || !info->valid) askItemForEvent(gh, s.item.itemId, "NEW_AUCTION_UPDATE");
            const uint32_t inStack = s.item.stackCount ? s.item.stackCount : 1;
            // price is the vendor value of the whole stack and pricePerUnit of
            // one of them - the tab offers a starting bid of one or the other
            // depending on which way the price dropdown is set, so sending the
            // per-unit figure as both had it suggest a stack for the price of
            // a single item.
            const uint32_t unitPrice = (info && info->valid) ? info->sellPrice : 0;
            lua_pushstring(L, (info && info->valid && !info->name.empty())
                                  ? info->name.c_str() : s.item.name.c_str());
            lua_pushstring(L, gh->getItemIconPath(s.item.displayInfoId).c_str());
            lua_pushnumber(L, inStack);
            lua_pushnumber(L, info && info->valid ? info->quality
                                  : static_cast<uint32_t>(s.item.quality));
            // 0x0059f760: canUse by CanUseItem (0x006dc3f0), as above (T382).
            luaPushOneOrNil(L, !(info && info->valid) || gh->judgeItemRequirements(*info).usable() ? 1 : 0);
            lua_pushnumber(L, static_cast<lua_Number>(unitPrice) * inStack);
            lua_pushnumber(L, unitPrice);
            lua_pushnumber(L, (info && info->valid && info->maxStack > 0)
                                  ? static_cast<lua_Number>(info->maxStack) : 1);
            lua_pushnumber(L, countItemInBags(gh, s.item.itemId));
            return 9;
        }},
                {"CloseAuctionHouse", [](lua_State* L) -> int {
            // 0x0059f750 -> 0x0059f150: AUCTION_HOUSE_CLOSED, then the sell box
            // let go with NEW_AUCTION_UPDATE (0x0059a560) when it held an item
            // - both in closeAuctionHouse, as for any other close.
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            gh->closeAuctionHouse();
            return 0;
        }},
                // SetAuctionsTabShowing(showing) - a *boolean*, not a tab index.
                //
                // It is the last statement in each branch of
                // AuctionFrameTab_OnClick, and it was reading its argument with
                // optnumber: `SetAuctionsTabShowing(false)` raised "number
                // expected, got boolean" on every click of the Browse and Bids
                // tabs, and the interface's own handler ended there.
                //
                // The name says what it means. It is not "which tab" but
                // "is the Auctions tab the one on screen" - the interface calls
                // it with false from Browse and from Bids, and true only from
                // Auctions. So false cannot say which of the other two it is,
                // and nothing here may pretend otherwise: the one reader is
                // this client's own auction window, which is not drawn at all
                // while the interface owns the panel.
                //
                // A number is still accepted, because an addon written against
                // the older shape of this binding would otherwise start raising
                // where it used to work.
                {"SetAuctionsTabShowing", [](lua_State* L) -> int {
            if (lua_type(L, 1) != LUA_TBOOLEAN) return luaL_error(L, "Usage: SetAuctionsTabShowing(bool)");   // 0x0059b0b0
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            if (lua_isboolean(L, 1)) {
                gh->setAuctionActiveTab(lua_toboolean(L, 1) ? 2 : 0);
            } else if (lua_isnumber(L, 1)) {
                gh->setAuctionActiveTab(static_cast<int>(lua_tonumber(L, 1)));
            } else if (lua_isnoneornil(L, 1)) {
                gh->setAuctionActiveTab(0);
            }
            return 0;
        }},
                {"SetSelectedAuctionItem", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1) || !lua_isnumber(L, 2)) return luaL_error(L, "Usage: SetSelectedAuctionItem(\"type\", index)");   // 0x0059c830
            // Kept per list, as the auction's id: the row's, or none past
            // the list's end; an unknown type does nothing.
            auto* gh = getGameHandler(L);
            auto* inv = gh ? gh->getInventoryHandler() : nullptr;
            const int list = auctionListIndex(lua_tostring(L, 1));
            const int row = static_cast<int>(std::lround(lua_tonumber(L, 2))) - 1;
            if (inv && list >= 0) inv->setAuctionSelectedRow(list, row);
            return 0;
        }},
                {"GetSelectedAuctionItem", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetSelectedAuctionItem(\"type\")");   // 0x0059c920
            // The row holding that list's selected auction, from 1; 0 when
            // it is in none of the rows; 1 for a type that names no list.
            auto* gh = getGameHandler(L);
            const auto* inv = gh ? gh->getInventoryHandler() : nullptr;
            const int list = auctionListIndex(lua_tostring(L, 1));
            if (list < 0) { lua_pushnumber(L, 1); return 1; }
            lua_pushnumber(L, (inv ? inv->auctionSelectedRow(list) : -1) + 1);
            return 1;
        }},
                // CalculateAuctionDeposit(runTime [, count]) → copper, as
                // 0x0059d270 works it: 0 without the open house's
                // AuctionHouse.dbc row, an item in the sell slot or its
                // template; else 0x0076dde0 over the row's DepositRate, the
                // template's sell price times the count (the slot's stack
                // when none is given) and the run time's minutes.
                {"CalculateAuctionDeposit", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: CalculateAuctionDeposit(runTime)");   // 0x0059d270
            auto* gh = getGameHandler(L);
            double result = 0.0;
            auto* am = gh ? gh->services().assetManager : nullptr;
            auto dbc = am && am->isInitialized() ? am->loadDBC("AuctionHouse.dbc") : nullptr;
            const int32_t row = dbc && dbc->isLoaded() ? dbc->findRecordById(gh->getAuctionHouseId()) : -1;
            const auto* held = row >= 0 ? auctionSellItemSlot(gh) : nullptr;
            const auto* info = held ? gh->getItemInfo(held->item.itemId) : nullptr;
            if (held && !(info && info->valid)) {
                // The template asked for with 0x0059a3e0, which says
                // NEW_AUCTION_UPDATE when the answer found it.
                gh->askItemThen(held->item.itemId, "auction deposit", [gh](bool found) {
                    if (found) gh->fireAddonEvent("NEW_AUCTION_UPDATE", {});
                });
            }
            if (info && info->valid) {
                const uint32_t minutes = game::auction_deposit::minutesForRunTime(lua_tonumber(L, 1));
                const uint32_t count = lua_isnumber(L, 2)
                    ? static_cast<uint32_t>(static_cast<int64_t>(std::nearbyint(lua_tonumber(L, 2))))
                    : held->item.stackCount;
                const uint32_t depositRate = dbc->getUInt32(static_cast<uint32_t>(row), 2);
                result = game::auction_deposit::deposit(depositRate, info->sellPrice * count, minutes);
            }
            lua_pushnumber(L, result);
            return 1;
        }},
                // Sorting is the panel's own, applied to what the server sent.
                {"SortAuctionSetSort", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1) || !lua_isstring(L, 2)) return luaL_error(L, "Usage: SortAuctionAddSort(\"type\", \"sort\", \"reverse\")");   // 0x0059af10
            const std::string which = luaL_optstring(L, 1, "list");
            const char* column = luaL_optstring(L, 2, "");
            if (!column || !*column) return 0;
            auctionSortState()[which].push_back({column, lua_toboolean(L, 3) != 0});
            return 0;
        }},
                {"SortAuctionClearSort", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: SortAuctionClearSort(\"type\")");   // 0x0059ae70
            auctionSortState()[luaL_optstring(L, 1, "list")].clear();
            return 0;
        }},
                // GetAuctionSort(table, index) → column, reverse.
                //
                // Index one is the primary, and the primary is the key set
                // *last* - FrameXML pushes them least significant first.
                {"GetAuctionSort", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1) || !lua_isnumber(L, 2)) return luaL_error(L, "Usage: GetAuctionSort(\"type\", \"index\")");   // 0x0059ad40
            const auto& keys = auctionSortState()[luaL_optstring(L, 1, "list")];
            const int index = static_cast<int>(luaL_optnumber(L, 2, 1));
            if (index < 1 || index > static_cast<int>(keys.size())) return 0;
            const auto& k = keys[keys.size() - static_cast<size_t>(index)];
            lua_pushstring(L, k.column.c_str());
            luaPushOneOrNil(L, k.reverse ? 1 : 0);
            return 2;
        }},
                // Applied least significant first, each pass stable, which is
                // how a multi-column sort is built out of single-column ones.
                {"SortAuctionApplySort", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: SortAuctionApplySort(\"type\")");   // 0x0059cab0
            applyAuctionSort(getGameHandler(L), luaL_optstring(L, 1, "list"));
            return 0;
        }},
                // SortAuctionItems(type, sort) (0x0059dd00): the column
                // becomes the list's primary key (0x0059a5e0 moves it to the
                // front of at most twelve), reversed when it already was the
                // primary and not reversed; the list is sorted again and its
                // update event raised (0x0059cf90, 0x0059cff0, 0x0059d050).
                {"SortAuctionItems", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1) || !lua_isstring(L, 2)) {
                return luaL_error(L, "Usage: SortAuctionItems(\"type\", \"sort\")");
            }
            const std::string column = auctionSortColumn(lua_tostring(L, 2));
            const std::string which = auctionSortList(lua_tostring(L, 1));
            if (column.empty() || which.empty()) return 0;
            auto& keys = auctionSortState()[which];
            const bool reverse = !keys.empty() && keys.back().column == column &&
                                 !keys.back().reverse;
            std::erase_if(keys, [&](const AuctionSortKey& k) { return k.column == column; });
            keys.push_back({column, reverse});
            constexpr size_t kMaxSortKeys = 12;
            if (keys.size() > kMaxSortKeys) keys.erase(keys.begin());
            auto* gh = getGameHandler(L);
            applyAuctionSort(gh, which);
            if (gh) {
                gh->fireAddonEvent(which == "owner"    ? "AUCTION_OWNED_LIST_UPDATE"
                                   : which == "bidder" ? "AUCTION_BIDDER_LIST_UPDATE"
                                                       : "AUCTION_ITEM_LIST_UPDATE", {});
            }
            return 0;
        }},
                // GetAuctionHouseDepositRate() (0x0059bc90): the open house's
                // deposit rate, its AuctionHouse.dbc row's third column - 5 at
                // a faction house, 25 at a neutral one - or 0 with none open.
                {"GetAuctionHouseDepositRate", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            auto* am = gh ? gh->services().assetManager : nullptr;
            double rate = 0;
            if (am && am->isInitialized() && gh->getAuctionHouseId() != 0) {
                auto houses = am->loadDBCOptional("AuctionHouse.dbc");
                const int32_t row = houses && houses->isLoaded() && houses->getFieldCount() > 2
                                        ? houses->findRecordById(gh->getAuctionHouseId()) : -1;
                if (row >= 0) rate = houses->getInt32(static_cast<uint32_t>(row), 2);
            }
            lua_pushnumber(L, rate);
            return 1;
        }},
                // IsAuctionSortReversed(type, sort) → reversed, sorted
                // (0x0059ab90): 1 or nil for the direction, and 1, while the
                // column is one the list sorts by; nil and nil otherwise.
                {"IsAuctionSortReversed", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1) || !lua_isstring(L, 2)) {
                return luaL_error(L, "Usage: IsAuctionSortReversed(\"type\", \"sort\")");
            }
            const std::string column = auctionSortColumn(lua_tostring(L, 2));
            if (column.empty()) return 0;
            const std::string which = auctionSortList(lua_tostring(L, 1));
            if (!which.empty()) {
                for (const auto& key : auctionSortState()[which]) {
                    if (key.column != column) continue;
                    if (key.reverse) lua_pushnumber(L, 1); else lua_pushnil(L);
                    lua_pushnumber(L, 1);
                    return 2;
                }
            }
            lua_pushnil(L);
            lua_pushnil(L);
            return 2;
        }},
                // The browse tab's filter column, which was empty: it is built
                // from whatever GetAuctionItemClasses returns -
                // AuctionFrameBrowse_InitClasses copies the varargs straight
                // into CLASS_FILTERS - so answering nothing left the whole left
                // pane blank and the auction house searchable by name only.
                //
                // Row zero of kAuctionClasses is "All" and is not returned
                // here, so FrameXML's 1-based index lands on the right row and
                // an unselected filter arrives as zero and reads as "any".
                //
                // The names are ItemClass.dbc's (0x0059c420 pushes field 3 of
                // each class's row), so a German client reads Waffe, Rüstung,
                // Behälter - the table's English is only for a class the file
                // does not have.
                {"GetAuctionItemClasses", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            for (int i = 1; i < game::kNumAuctionClasses; ++i) {
                const std::string name = itemClassDisplayName(gh, game::kAuctionClasses[i].classId);
                lua_pushstring(L, name.empty() ? game::kAuctionClasses[i].label : name.c_str());
            }
            return game::kNumAuctionClasses - 1;
        }},
                // Every ItemSubClass.dbc row of the class that is not hidden
                // (display flag 0x2), in record order (0x0059c480) - eleven of
                // the twelve classes are divided, Quest alone is not. The
                // position is the index QueryAuctionItems is handed back.
                {"GetAuctionItemSubClasses", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetAuctionItemSubClasses(index)");   // 0x0059c480
            const int ci = static_cast<int>(luaL_optnumber(L, 1, 0));
            const auto listed = auctionListedSubClasses(getGameHandler(L), ci);
            if (listed.empty() || !lua_checkstack(L, static_cast<int>(listed.size()))) return 0;
            for (const auto* row : listed) lua_pushstring(L, row->label);
            return static_cast<int>(listed.size());
        }},
                // The third tier of the filter tree: where an item is worn
                // (0x0059c590). Only a subclass flagged 0x200 has one -
                // armour's Miscellaneous, Cloth, Leather, Mail and Plate.
                //
                // Pairs, which is the shape AuctionFrameFilters_UpdateInvTypes
                // reads: the name of a global string, then 1 where the row is
                // offered and nil where it is not. All fourteen rows come back
                // either way, because FrameXML numbers a row by its pair
                // position and QueryAuctionItems reads the same fourteen at
                // that position.
                {"GetAuctionInvTypes", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2)) return luaL_error(L, "Usage: GetAuctionInvTypes(classIndex, subClassIndex)");   // 0x0059c590
            const int ci = static_cast<int>(luaL_optnumber(L, 1, 0));
            const int si = static_cast<int>(luaL_optnumber(L, 2, 0)) - 1;
            const auto* cls = game::auctionClassAt(ci);
            if (!cls || !cls->hasSubClasses) return 0;
            const auto listed = auctionListedSubClasses(getGameHandler(L), ci);
            // A listed subclass without the flag has no tier; an index past
            // the list is not refused, as in the original.
            if (si >= 0 && si < static_cast<int>(listed.size()) &&
                (listed[si]->flags & game::kAuctionSubClassHasSlots) == 0) {
                return 0;
            }
            if (!lua_checkstack(L, game::kNumAuctionInvTypes * 2)) return 0;
            for (int i = 0; i < game::kNumAuctionInvTypes; ++i) {
                lua_pushstring(L, game::kAuctionInvTypes[i].token);
                if (game::auctionInvTypeOffered(cls->classId, si, i)) lua_pushnumber(L, 1);
                else lua_pushnil(L);
            }
            return game::kNumAuctionInvTypes * 2;
        }},
                {"GetNumAuctionItems", [](lua_State* L) -> int {
            // 0x0059c1a0: the type is required, named as in the other
            // auction calls (case does not matter).
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetNumAuctionItems(\"type\")");
            auto* gh = getGameHandler(L);
            const int list = auctionListIndex(lua_tostring(L, 1));
            const game::AuctionListResult* r = !gh ? nullptr
                                             : list == 0 ? &gh->getAuctionBrowseResults()
                                             : list == 1 ? &gh->getAuctionOwnerResults()
                                             : list == 2 ? &gh->getAuctionBidderResults() : nullptr;
            lua_pushnumber(L, r ? r->auctions.size() : 0);
            // The owner's list answers its own rows twice, the pending sales
            // among them.
            if (list == 1) lua_pushnumber(L, r ? r->auctions.size() : 0);
            else lua_pushnumber(L, r ? r->totalCount : 0);
            return 2;
        }},
                {"GetAuctionItemInfo", [](lua_State* L) -> int {
            // GetAuctionItemInfo(type, index) → name, texture, count, quality,
            // canUse, level, minBid, minIncrement, buyoutPrice, bidAmount,
            // highBidder, owner, saleStatus
            //
            // 3.3.5's thirteen, in 3.3.5's order. This answered Cataclysm's
            // seventeen - levelColHeader after level, and bidderFullName and
            // ownerFullName around owner - and the interface reading it is
            // 3.3.5's:
            //
            //   name, texture, count, quality, canUse, level, minBid,
            //   minIncrement, buyoutPrice, bidAmount, highBidder, owner
            //
            // so every value from the seventh on landed one place early. minBid
            // received the empty levelColHeader, minIncrement received minBid,
            // buyoutPrice received minIncrement - which is why no row showed a
            // buyout - bidAmount received the buyout, and owner received a
            // boolean. Bidding and buying read the prices they were given, so
            // both were computed from the wrong number and refused.
            auto* gh = getGameHandler(L);
            const char* listType = luaL_checkstring(L, 1);
            int index = static_cast<int>(luaL_checknumber(L, 2));
            // No such row, an unknown list or an item not in the cache: the
            // thirteen values of an empty row (0x0059d5e0's tail).
            const auto emptyRow = [L]() {
                lua_pushnil(L);
                lua_pushnil(L);
                lua_pushnumber(L, 1);
                lua_pushnumber(L, -1);
                lua_pushnil(L);
                for (int i = 0; i < 5; ++i) lua_pushnumber(L, 0);
                lua_pushnil(L);
                lua_pushnil(L);
                lua_pushnumber(L, 0);
                return 13;
            };
            if (!gh || index < 1) return emptyRow();
            std::string t(listType);
            const game::AuctionListResult* r = nullptr;
            if (t == "list") r = &gh->getAuctionBrowseResults();
            else if (t == "owner") r = &gh->getAuctionOwnerResults();
            else if (t == "bidder") r = &gh->getAuctionBidderResults();
            if (!r || index > static_cast<int>(r->auctions.size())) return emptyRow();
            const auto& a = r->auctions[index - 1];
            const auto* info = gh->getItemInfo(a.itemEntry);
            if (!info || !info->valid) return emptyRow();
            std::string name = info->name;
            // With the suffix it rolled. The row was named from the item id
            // alone, and a suffixed item's id is its plain base - so a whole
            // page of "Ring" gave no way to tell one from another, and the
            // stats that tell them apart are the suffix's.
            if (info)
                name = gh->itemNameWithProperty(name, static_cast<int32_t>(a.randomPropertyId));
            std::string icon = (info && info->displayInfoId != 0) ? gh->getItemIconPath(info->displayInfoId) : "";
            uint32_t quality = info ? info->quality : 1;
            lua_pushstring(L, name.c_str());        // name
            lua_pushstring(L, icon.empty() ? "Interface\\Icons\\INV_Misc_QuestionMark" : icon.c_str()); // texture
            lua_pushnumber(L, a.stackCount);        // count
            lua_pushnumber(L, quality);             // quality
            // canUse: 0x0059d5e0 asks CanUseItem (0x006dc3f0) - nil for an
            // item the player cannot use, whose icon the browse list draws
            // red (T382). The level is the required level, 1 where it is 0.
            luaPushOneOrNil(L, !info || gh->judgeItemRequirements(*info).usable() ? 1 : 0);
            lua_pushnumber(L, info && info->requiredLevel > 0 ? info->requiredLevel : 1); // level
            lua_pushnumber(L, a.startBid);          // minBid
            lua_pushnumber(L, a.minBidIncrement);   // minIncrement
            lua_pushnumber(L, a.buyoutPrice);       // buyoutPrice
            lua_pushnumber(L, a.currentBid);        // bidAmount
            // Whether *this player* holds the high bid, which is not the same
            // question as whether anybody does. It answered the second, so
            // every row with a bid on it - most of them - was labelled "Your
            // Bid", printed over the price it sits in front of.
            // On the owner list, for this player's own auction, the
            // bidder's name instead (nil with no bidder or no name yet).
            if (t == "owner" && a.ownerGuid == gh->getPlayerGuid()) {
                const std::string bidder = a.bidderGuid ? gh->lookupName(a.bidderGuid) : std::string();
                if (bidder.empty()) lua_pushnil(L);
                else lua_pushstring(L, bidder.c_str());
            } else {
                const bool isHighBidder =
                    a.bidderGuid != 0 && a.bidderGuid == gh->getPlayerGuid();
                luaPushOneOrNil(L, isHighBidder ? 1 : 0); // highBidder
            }
            // The seller column, which was two empty strings. The names are
            // asked for when the list arrives (handleAuctionListResult queries
            // every owner guid it does not know), so by the time a row is
            // drawn twice this has an answer; before that it is empty, which
            // is what an unknown seller looks like anyway.
            const std::string ownerName =
                a.ownerGuid ? gh->lookupName(a.ownerGuid) : std::string();
            if (ownerName.empty()) lua_pushnil(L);  // owner: nil until known (0x0067d770)
            else lua_pushstring(L, ownerName.c_str());
            // 1 for a sale still to pay out (+0x9c, 0x0059d5e0).
            lua_pushnumber(L, a.pendingSale ? 1 : 0);  // saleStatus
            return 13;
        }},
                {"GetAuctionItemTimeLeft", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1) || !lua_isnumber(L, 2)) return luaL_error(L, "Usage: GetAuctionItemTimeLeft(\"type\", index)");   // 0x0059fd60
            // 0x0059fd60: counted down from when the row came (its expiry
            // +0x8c against the clock) - 1 short, 2 medium, 3 long, 4 very
            // long by 30 min / 2 h / 12 h (0x00a15238); a sale waiting to pay
            // out says its seconds. A row run out says 1, and one 10 s past
            // its end, or a waiting sale at its end, is dropped from the lists
            // (0x0059f2f0). No such row: 0.
            auto* gh = getGameHandler(L);
            const int list = auctionListIndex(lua_tostring(L, 1));
            const int index = static_cast<int>(std::nearbyint(lua_tonumber(L, 2)));
            auto* inv = gh ? gh->getInventoryHandler() : nullptr;
            const game::AuctionListResult* r = !gh ? nullptr
                                             : list == 0 ? &gh->getAuctionBrowseResults()
                                             : list == 1 ? &gh->getAuctionOwnerResults()
                                             : list == 2 ? &gh->getAuctionBidderResults() : nullptr;
            if (!inv || !r || index < 1 || index > static_cast<int>(r->auctions.size())) {
                lua_pushnumber(L, 0);
                return 1;
            }
            const auto& row = r->auctions[static_cast<size_t>(index - 1)];
            const int64_t left = inv->auctionMsLeft(row);
            if (left <= 0) {
                lua_pushnumber(L, 1);
                if (row.pendingSale || -left >= 10001) inv->forgetAuction(row.auctionId);
                return 1;
            }
            if (row.pendingSale) {
                lua_pushnumber(L, static_cast<lua_Number>(left / 1000));
                return 1;
            }
            static constexpr int64_t kBounds[3] = {1800000, 7200000, 43200000};
            int cat = 4;
            for (int i = 0; i < 3; ++i)
                if (left < kBounds[i]) { cat = i + 1; break; }
            lua_pushnumber(L, cat);
            return 1;
        }},
                {"GetAuctionItemLink", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1) || !lua_isnumber(L, 2)) return luaL_error(L, "Usage: GetAuctionItemLink(\"type\", index)");   // 0x0059c2d0
            auto* gh = getGameHandler(L);
            const char* listType = luaL_checkstring(L, 1);
            int index = static_cast<int>(luaL_checknumber(L, 2));
            // No values at all where there is no such row or the item is not
            // cached; the link carries the row's enchant, its three sockets,
            // its random property and seed (0x0059c2d0 -> 0x0061e290).
            if (!gh || index < 1) return 0;
            std::string t(listType);
            const game::AuctionListResult* r = nullptr;
            if (t == "list") r = &gh->getAuctionBrowseResults();
            else if (t == "owner") r = &gh->getAuctionOwnerResults();
            else if (t == "bidder") r = &gh->getAuctionBidderResults();
            if (!r || index > static_cast<int>(r->auctions.size())) return 0;
            const auto& row = r->auctions[static_cast<size_t>(index - 1)];
            const auto* info = gh->getItemInfo(row.itemEntry);
            if (!info || !info->valid) return 0;
            game::ItemLinkInstance inst;
            inst.enchantId = row.enchantId;
            inst.gems = row.gems;
            inst.randomPropertyId = static_cast<int32_t>(row.randomPropertyId);
            inst.seed = row.suffixFactor;
            const std::string link = game::itemChatLink(row.itemEntry, static_cast<uint32_t>(info->quality),
                                                        gh->itemNameWithProperty(info->name, inst.randomPropertyId),
                                                        inst, gh->getPlayerLevel());
            lua_pushstring(L, link.c_str());
            return 1;
        }},
                // Two values: how many are in the inbox, and how many the
                // server has in total. InboxFrame_Update compares them bare -
                // `if ( totalItems > numItems )`, to say more mail is waiting
                // than fits - so one value was an error every time mail
                // arrived. They are equal here: this client holds every mail it
                // has been sent, so none is waiting out of view.
                {"GetInboxNumItems", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // 0x0056d6d0: the letters shown, then all the mailbox holds.
            lua_pushnumber(L, gh ? static_cast<double>(gh->getMailInbox().size()) : 0.0);
            lua_pushnumber(L, gh ? static_cast<double>(gh->getMailTotalCount()) : 0.0);
            return 2;
        }},
                {"GetInboxHeaderInfo", [](lua_State* L) -> int {
            // GetInboxHeaderInfo(index) → packageIcon, stationeryIcon, sender, subject, money, COD, daysLeft, hasItem, wasRead, wasReturned, textCreated, canReply, isGM
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetInboxHeaderInfo(index)");   // 0x0056e520
            auto* gh = getGameHandler(L);
            const auto* letter = mailAt(gh, luaToClientInt(L, 1));
            if (!letter) {
                // No such letter: money, COD and the days left are 0, the rest nil.
                lua_settop(L, 0);
                for (int i = 1; i <= 14; ++i) {
                    if (i >= 5 && i <= 7) lua_pushnumber(L, 0);
                    else lua_pushnil(L);
                }
                return 14;
            }
            const auto& mail = *letter;
            // packageIcon and stationeryIcon, as the client builds them
            // (0x0056e520).  Both were answered with the same hardcoded
            // INV_Letter_15, so every row of the inbox carried one and the same
            // picture whatever was in the letter.
            //
            // The client tries a Package.dbc row first - a delivery with an icon
            // of its own, which is how a COD parcel is drawn.  That half cannot
            // be done here: which wire dword becomes the record's package id is
            // not established (the record's tail is packageId, stationeryId,
            // money, COD, flags, days - not the order they arrive in), and the
            // Package.dbc in the local dumps is the single test row this table
            // shipped with (id 2, icon INV_BOX_04), so there would be nothing to
            // check the answer against either way.  What the code says about the
            // rest is not in doubt, and is what runs below:
            //
            //     more than one attachment -> one fixed display id, 0x1ee9,
            //     exactly one            -> that item's own icon,
            //     none                   -> nothing at all, which is what makes
            //                               InboxFrame hide the icon instead of
            //                               leaving a placeholder on the row.
            //
            // A display row with no icon of its own still answers the question
            // mark: that fallback lives inside the client's resolver (0x0070a910),
            // and nothing is answered only when the record lookup fails.
            const auto mailIcon = [gh](uint32_t displayId) {
                if (displayId == 0) return std::string();
                std::string path = gh->getItemIconPath(displayId);
                if (path.empty()) path = "Interface\\Icons\\INV_Misc_QuestionMark";
                return path;
            };
            std::string packageIcon;
            if (mail.attachments.size() > 1) {
                packageIcon = mailIcon(0x1ee9);
            } else if (mail.attachments.size() == 1) {
                // By id, not from anything sent with the mail: an attachment is
                // an item this client may never have seen.
                const uint32_t entry = mail.attachments[0].itemId;
                gh->ensureItemInfo(entry);
                const auto* info = gh->getItemInfo(entry);
                if (info) packageIcon = mailIcon(info->displayInfoId);
            }
            if (packageIcon.empty()) lua_pushnil(L);
            else lua_pushstring(L, packageIcon.c_str());
            // The other one is the letter the envelope holds, not its contents:
            // the Stationery row's item, and that item's icon.  The same seven
            // rows as GetInboxText's letterhead, and a different value from it -
            // see game::stationeryItemId.
            std::string stationeryIcon;
            const uint32_t stamp = game::stationeryItemId(mail.stationeryId);
            if (stamp != 0) {
                gh->ensureItemInfo(stamp);
                const auto* info = gh->getItemInfo(stamp);
                if (info) stationeryIcon = mailIcon(info->displayInfoId);
            }
            if (stationeryIcon.empty()) lua_pushnil(L);
            else lua_pushstring(L, stationeryIcon.c_str());
            // Through getMailSenderName, which is what turns a player's guid
            // into a name once the query comes back, and names the auction
            // house, a creature or an object for the other message types. The
            // raw field is empty for player mail until then.
            const std::string sender = mailSenderName(gh, mail);
            if (sender.empty()) lua_pushnil(L);
            else lua_pushstring(L, sender.c_str());                // sender
            // A COD payment's letter is titled COD_PAYMENT (mail flag 0x8).
            std::string subject = gh->getMailDisplaySubject(mail);
            if ((mail.flags & 0x8u) != 0)
                subject = game::interfaceFormat("COD_PAYMENT", "COD Payment: %s", {subject});
            lua_pushstring(L, subject.c_str());                   // subject
            lua_pushnumber(L, mail.money);                        // money (copper)
            lua_pushnumber(L, mail.cod);                          // COD
            lua_pushnumber(L, mail.expirationTime);              // daysLeft (server sends days)
            // A *count*, not a flag. InboxFrame_Update assigns it to both
            // button.hasItem and button.itemCount, and the tooltip then does
            //     MAIL_MULTIPLE_ITEMS.." ("..self.itemCount..")"
            // - concatenating a boolean raises, and `itemCount == 1` is never
            // true for one, so a single attachment took the multiple branch
            // and hovering any mail with something in it took the tooltip
            // down. Nil when empty, because zero is true in Lua and every
            // caller here tests it for truth.
            if (mail.attachments.empty()) lua_pushnil(L);
            else lua_pushnumber(L, static_cast<lua_Number>(mail.attachments.size()));
            luaPushOneOrNil(L, mail.read ? 1 : 0);               // wasRead
            // Returned (mail flag 0x2) or sent back unopened (0x200).
            luaPushOneOrNil(L, (mail.flags & 0x202u) != 0 ? 1 : 0); // wasReturned
            // textCreated: a copy of the letter's text was made (mail flag
            // 0x4, COPIED; 0x0056e520), not whether it has a text.
            luaPushOneOrNil(L, (mail.flags & 0x4u) != 0 ? 1 : 0);
            // A player's letter, unless on the GM's stationery (61), which is
            // a GM's and says so instead (0x0056e520).
            constexpr uint32_t kGmStationery = 0x3d;
            const bool fromGm = mail.stationeryId == kGmStationery;
            luaPushOneOrNil(L, mail.messageType == 0 && !fromGm ? 1 : 0); // canReply
            luaPushOneOrNil(L, fromGm ? 1 : 0);                   // isGM
            // How many of the attachment there are, which is what the inbox
            // button prints in its corner - only for a letter with exactly
            // one, nil otherwise (0x0056e520).
            if (mail.attachments.size() == 1) lua_pushnumber(L, static_cast<lua_Number>(mail.attachments[0].stackCount));
            else lua_pushnil(L);
            return 14;
        }},
                // body, stationery texture, isTakeable, isInvoice
                //
                // The third decides whether the frame offers to take anything,
                // so a letter with coin or attachments in it needs to say so.
                //
                // The stationery used to be answered with nothing, on the
                // reasoning that an empty background beats a wrong one. It
                // does not: the mail font is a dark brown meant for parchment,
                // so an empty background is that text on black, which is the
                // letter unreadable. The id is in the letter and the art is
                // named for it in Stationery.dbc.
                // Reading a letter is what marks it read, and nothing did it.
                //
                // mailMarkAsRead had one caller - this client's own mail
                // window - and that window is not drawn once mail is handed
                // over. So a letter opened through the interface was never
                // marked, the envelope stayed bold, and HasNewMail answered
                // true for the rest of the session however much was read.
                //
                // Here rather than on the click, because this is the call that
                // means "the body is being shown": OpenMail_Update asks for it
                // as the letter opens, and the real client marks read at the
                // same point.
                {"GetInboxText", [](lua_State* L) -> int {
            // 0x00570bd0. The third answer is whether the text can be taken
            // as a letter of one's own, the fourth whether it is an invoice -
            // OpenMail_Update asks here first and only then for the invoice.
            namespace mt = game::mail_text;
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetInboxText(index)");
            auto* gh = getGameHandler(L);
            const auto* mail = mailAt(gh, luaToClientInt(L, 1));
            if (!mail) {
                for (int i = 0; i < 4; ++i) lua_pushnil(L);
                return 4;
            }
            if (!mail->read && mail->messageId != 0) gh->mailMarkAsRead(mail->messageId);
            const auto* row = game::mailTemplate(gh->services().assetManager, mail->mailTemplateId);
            switch (mt::body(*mail, row != nullptr)) {
                case mt::Body::None:
                    lua_pushnil(L);
                    break;
                case mt::Body::Template:
                    lua_pushstring(L, game::resolveTextTokens(row->body, *gh).c_str());
                    break;
                case mt::Body::Tokens:
                    lua_pushstring(L, game::resolveTextTokens(mail->body, *gh).c_str());
                    break;
                case mt::Body::Plain: {
                    std::string text = mail->body;
                    gh->filterMatureLanguage(text);
                    lua_pushstring(L, text.c_str());
                    break;
                }
                case mt::Body::Calendar: {
                    const bool invite = (mail->flags & mt::kFlagCalendarInvite) != 0;
                    const auto subject = mt::calendarSubject(mail->subject);
                    lua_pushstring(L, game::interfaceFormat(
                        invite ? "CALENDAR_INVITE_REMOVED_MAIL_BODY" : "CALENDAR_EVENT_REMOVED_MAIL_BODY",
                        invite ? "%s removed you from \"%s\". (%s)" : "%s cancelled %s. (%s)",
                        {mailSenderName(gh, *mail), subject.title,
                         packedDateAndTime(L, static_cast<uint32_t>(std::strtoul(mail->body.c_str(), nullptr, 10)))}).c_str());
                    break;
                }
            }
            lua_pushstring(L, game::stationeryTexture(mail->stationeryId, mail->messageType));
            const bool invoice = mailIsInvoice(gh, *mail);
            luaPushOneOrNil(L, mt::textTakeable(*mail, invoice) ? 1 : 0);
            luaPushOneOrNil(L, invoice ? 1 : 0);
            return 4;
        }},
                // Whether there is unread mail waiting, which is what the
                // envelope on the minimap reports.
                //
                // The server's flag first, because the inbox is only ever
                // filled while standing at a mailbox: away from one this list
                // is empty, and scanning it alone answered no to the only
                // question the envelope exists to ask. SMSG_RECEIVED_MAIL and
                // the next-mail-time poll are how a player standing in a field
                // finds out at all.
                //
                // The list still gets a look, for the other direction: at the
                // mailbox the flag is cleared on arrival, and what is unread
                // there is what the letters themselves say.
                {"HasNewMail", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) { return luaReturnNil(L); }
            // 0x0056f350: the time to the next letter has run out.
            luaPushOneOrNil(L, gh->hasNewMail() ? 1 : 0);
            return 1;
        }},
    };
    for (const auto& [name, func] : api) {
        lua_pushcfunction(L, func);
        lua_setglobal(L, name);
    }
}

} // namespace wowee::addons
