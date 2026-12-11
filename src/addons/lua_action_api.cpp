// lua_action_api.cpp - Action bar, cursor/pickup, keyboard input, key bindings, and pet actions Lua API bindings.
// Extracted from lua_engine.cpp as part of §5.1 (Tame LuaEngine).
#include "game/grey_triviality.hpp"
#include "game/item_text.hpp"
#include "game/equip_slot_fit.hpp"
// For the cursor's own sounds: the coordinator reaches the manager that asks a
// SoundEntries row by name, which is how the client asks them.
#include "audio/audio_coordinator.hpp"
#include "audio/ui_sound_manager.hpp"
#include "addons/binding_sets.hpp"
#include "addons/lua_api_helpers.hpp"
#include "pipeline/asset_manager.hpp"
#include "game/inventory_handler.hpp"
#include "addons/lua_taint.hpp"
#include "addons/override_bindings.hpp"
#include "addons/account_bindings.hpp"
#include "addons/binding_lookup.hpp"
#include "addons/modifier_keys.hpp"
#include "core/application.hpp"
#include "addons/lua_api_registrations.hpp"
// For fireEvent: paging has to reach the frames as well as the addons.
#include "addons/lua_engine.hpp"
#include "game/inventory_slots.hpp"
// For the row complaint ClickSendMailItemButton ends with.
#include "game/server_notices.hpp"
#include "ui/binding_chords.hpp"
#include "ui/framexml_takeover.hpp"
#include "ui/keybinding_manager.hpp"
#include "ui/gamepad_controls.hpp"

#include <span>
#include "core/config_paths.hpp"
#include <array>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include "game/action_drop.hpp"
#include "game/cursor_info.hpp"
#include "game/pet_action.hpp"
#include "game/macro_eval.hpp"
#include "game/shapeshift_forms.hpp"
#include "game/game_utils.hpp"
#include "game/macro_options.hpp"
#include "game/interface_text.hpp"
#include "game/vehicle.hpp"
#include "ui/chat/game_state_adapter.hpp"
#include "imgui.h"
#include <optional>
#include <SDL3/SDL_keyboard.h>

namespace wowee::addons {

// What the interface is holding.
//
// This is the original interface's cursor, and it is not the only one: this
// client's inventory screen keeps a held item of its own. They do not need
// merging, because whichever interface is drawing the bags is the one the
// player can pick anything up from, and that is the cursor in use - with the
// bags owned, as they are by default, this is it.
//
// What that does mean is that CursorHasItem answers for this cursor alone. An
// addon asking while the player is dragging in this client's own bags is told
// no, which is true of the cursor it can see and not of the player's hand.
// MERCHANT is a fifth kind and it is not an item: what the cursor holds is a
// vendor's list index, not something the player owns. FrameXML's merchant
// window puts one there on every left-click - PickupMerchantItem - and buying
// is what happens when it is dropped into a bag, so without it a left-click at
// a vendor did nothing at all and only right-click bought.
//
// EQUIPMENT_SET is the client's cursor type 0xd (0x00520dc0): s_cursorId is the
// set's id (DAT_00ac80a0), which may be 0 - a set, not nothing.
/// AMMO is the ammunition lifted off the paperdoll's ammo slot (the client's
/// cursor type 9): an item to the interface, holding an entry rather than an
/// item, since the ammunition never left the bags.
enum class CursorType { NONE, SPELL, ITEM, MACRO, MERCHANT, MONEY, GUILDBANK, EQUIPMENT_SET, AMMO, PET_ACTION, STABLE_PET };
static CursorType s_cursorType = CursorType::NONE;
static uint32_t   s_cursorId   = 0;    // spellId, itemId, or action slot
static int        s_cursorSlot = 0;    // source slot for placement
/// Which container the cursor's item came out of, and one of the four values
/// game::slots documents: 0 the backpack, 1-4 a worn bag, -1 the paperdoll,
/// kCursorNoSource the action bar. See cursorSourceIsInventory.
static int        s_cursorBag  = -1;
static uint64_t   s_cursorMoney = 0;   // copper, when the cursor carries money
/// The money came out of the guild bank (0x005208f0's source 0xc), not the
/// player's purse: a trade or a letter does not take it.
static bool       s_cursorMoneyGuildBank = false;
/// How much of a guild bank stack the cursor took, or zero for all of it. The
/// wire carries the split on the *withdrawal*, not on the pickup, so the amount
/// has to wait on the cursor until the drop says where it is going.
static uint32_t   s_cursorSplit = 0;
static void setCursorType(lua_State* L, CursorType type);
static void clearCursorItem(lua_State* L);
static int macroIndex(lua_State* L, uint32_t macroId);
/// Where the cursor's item came from, in wire bag/slot space. Declared here
/// because the guild bank pickup above needs it and it is defined further down
/// with the other cursor helpers.
static bool cursorWireSlot(uint8_t& bag, uint8_t& slot);
/// Whether a drop on an inventory slot is a move at all, and puts the cursor
/// down when it is not. See kCursorNoSource: an item off the action bar has
/// nowhere to be moved from, so dropping it in a bag or on the paperdoll does
/// nothing but end the drag, which is what the real client does.
static bool droppedItemFromNowhere(lua_State* L);
/// Sell what the cursor is holding. Defined below, beside the buy it mirrors.
static void soldHeldItem(lua_State* L);

uint64_t cursorMoney() {
    return s_cursorType == CursorType::MONEY ? s_cursorMoney : 0;
}

void pickupStablePetCursor(lua_State* L, int slot, const std::string& icon) {
    clearCursorItem(L);
    s_cursorSlot = slot;
    setCursorType(L, CursorType::STABLE_PET);
    wowee::ui::frameXmlSetCursorItem(icon);
}

std::optional<int> cursorStablePet() {
    if (s_cursorType != CursorType::STABLE_PET) return std::nullopt;
    return s_cursorSlot;
}

void clearCursor(lua_State* L) { clearCursorItem(L); }

void stopSpellTargetingFor(game::GameHandler* gh) {
    if (!gh) return;
    if (!(gh->isGroundTargeting() || gh->isUnitTargeting() || gh->isAwaitingItemTarget() ||
          gh->isAwaitingGlyphTarget()))
        return;
    gh->cancelGroundTargeting();
    if (gh->isAwaitingItemTarget()) gh->cancelItemTargeting();
    gh->cancelGlyphTargeting();
}

size_t parkedEquipMoves(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto* inv = gh ? gh->getInventoryHandler() : nullptr;
    return inv ? inv->pendingMoveCount() : 0;
}

void dropCursorAfterMove(lua_State* L, size_t parkedBefore) {
    if (parkedEquipMoves(L) > parkedBefore) return;
    clearCursorItem(L);
}

/// A trade asked for by dropping an item or money on the player (0x00703cf0
/// with 1, 0x00ca0fe4): what is held goes into it when it opens.
static bool s_tradeDropPending = false;

bool dropCursorMoneyOnTrade(lua_State* L) {
    auto* gh = getGameHandler(L);
    const uint64_t held = cursorMoney();
    if (!gh || held == 0 || cursorMoneyFromGuildBank()) return false;
    const uint64_t total = gh->getMyTradeGold() + held;
    if (total > gh->getMoneyCopper()) return false;
    gh->setTradeGold(total);
    setCursorMoney(L, 0);
    return true;
}

/// 0x00586b50: the held item into the open trade - a bound one (0x00708520)
/// only into the slot that is not traded and only while that is empty, any
/// other into the first free of the six unless it is on the table already -
/// and the cursor put down when it went in.
static void offerCursorItemToOpenTrade(lua_State* L, game::GameHandler* gh, uint8_t bag, uint8_t slot) {
    auto* inv = gh->getInventoryHandler();
    const uint64_t itemGuid = inv ? inv->itemGuidAtWire(bag, slot) : 0;
    if (itemGuid == 0) return;
    // The own side's item guids (0x00bfa620), not the server's echo of them.
    const auto& mine = inv->getMyTradeItemGuids();
    int target = -1;
    if (inv->itemBound(itemGuid)) {
        if (mine[6] == 0) target = 6;
    } else {
        for (int i = 0; i < 6; ++i) {
            if (mine[static_cast<size_t>(i)] == itemGuid) return;
            if (target < 0 && mine[static_cast<size_t>(i)] == 0) target = i;
        }
    }
    if (target < 0) return;
    gh->setTradeItem(static_cast<uint8_t>(target), bag, slot);
    // setTradeItem refuses a bag with anything in it or a worn one; the item
    // is then still held.
    if (inv->itemInTrade(itemGuid)) clearCursorItem(L);
}

bool dropCursorOnPlayer(lua_State* L, uint64_t guid) {
    auto* gh = getGameHandler(L);
    if (!gh || guid == 0 || guid == gh->getPlayerGuid()) return false;
    const auto entity = gh->getEntityManager().getEntity(guid);
    if (!entity || entity->getType() != game::ObjectType::PLAYER) return false;
    // 0x005274f0 acts for an item held from somewhere (0x00bd0768 and its
    // container 0x00bd0760) or the player's money held (0x00bd079c).
    const bool money = cursorMoney() != 0 && !cursorMoneyFromGuildBank();
    uint8_t bag = 0, slot = 0;
    const bool item = !money && s_cursorType == CursorType::ITEM && s_cursorId != 0 && cursorWireSlot(bag, slot);
    if (!money && !item) return false;
    // An item that is a bag: one with anything in it is ERR_TRADE_BAG (0x2f,
    // 0x005125b0), an empty one worn in bag slots 19-22 (0x00754040)
    // ERR_TRADE_EQUIPPED_BAG (0x10); no trade then.
    if (auto* inv = gh->getInventoryHandler(); item && inv) {
        if (const char* key = inv->tradeBagRefusal(bag, slot)) {
            const bool full = std::string_view(key) == "ERR_TRADE_BAG";
            gh->addUIError(game::interfaceString(key, full ? "You can't trade non-empty bags."
                                                          : "You can't trade equipped bags."));
            return true;
        }
    }
    // Not while dead (ERR_PLAYER_DEAD 0x87), only with a player of the own
    // side (0x00729b30, else ERR_PLAYER_WRONG_FACTION 0x10d); no trade window
    // open -> a trade is asked for with the drop flag (0x00703cf0(.., 1));
    // open with this player -> a held item goes onto the table (0x00586b50 -
    // which takes only an item: money stays held); open with another ->
    // ERR_ALREADY_TRADING (0xd3). The click then goes on to the unit
    // (0x00524bf0).
    if (gh->isPlayerDead() || gh->isPlayerGhost()) {
        gh->addUIError(game::interfaceString("ERR_PLAYER_DEAD", "You can't do that when you're dead."));
    } else if (!gh->unitsCooperate(gh->getPlayerGuid(), guid)) {
        gh->addUIError(game::interfaceString("ERR_PLAYER_WRONG_FACTION", "Target is unfriendly."));
    } else if (!gh->isTradeOpen()) {
        // The drop flag only with a request that went out (0x00703cf0 sets
        // 0x00ca0fe4 beside the send; refused or too soon, nothing).
        const bool none = gh->getTradePeerGuid() == 0;
        gh->initiateTrade(guid);
        if (none && gh->getTradePeerGuid() == guid) s_tradeDropPending = true;
    } else if (gh->getTradePeerGuid() == guid) {
        if (item) offerCursorItemToOpenTrade(L, gh, bag, slot);
    } else {
        gh->addUIError(game::interfaceString("ERR_ALREADY_TRADING", "You are already trading."));
    }
    return true;
}

/// The event whose purse the held coins came out of hears of them going onto
/// the cursor and of their being put back: PLAYER_MONEY for the player's own
/// (0x00520880; 0x00519280 case 2), GUILDBANK_UPDATE_MONEY for the guild
/// bank's (0x005a4330 -> 0x005208f0(.., 0xc, 0x21d); 0x00519280 case 0xc). The
/// money frames draw GetMoney() less what is held, so without it the purse
/// shows the coins twice while they are on the cursor.
static void fireCursorMoneyEvent(lua_State* L, bool guildBank) {
    lua_getfield(L, LUA_REGISTRYINDEX, "wowee_lua_engine");
    auto* engine = static_cast<LuaEngine*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (engine) engine->fireEvent(guildBank ? "GUILDBANK_UPDATE_MONEY" : "PLAYER_MONEY", {});
}

static void putMoneyOnCursor(lua_State* L, uint64_t copper, bool guildBank) {
    // Through setCursorType rather than by assignment: it is what fires
    // CURSOR_UPDATE and what shows the action bars' empty slots. Setting the
    // type by hand would put money on the cursor with nothing told about it.
    s_cursorMoney = copper;
    s_cursorMoneyGuildBank = guildBank && copper != 0;
    if (copper == 0) {
        // Spent where it was dropped (a trade: 0x00519280(1, 0)) - no purse
        // event, the coins are not back.
        if (s_cursorType == CursorType::MONEY) {
            setCursorType(L, CursorType::NONE);
            wowee::ui::frameXmlSetCursorItem(std::string());
        }
        return;
    }
    s_cursorId = 0;
    s_cursorSlot = 0;
    s_cursorBag = -1;
    setCursorType(L, CursorType::MONEY);
    // Its picture, as an item has its own (0x005208f0 -> 0x007e7cc0).
    wowee::ui::frameXmlSetCursorItem(coinIconPath(static_cast<int64_t>(copper)));
    fireCursorMoneyEvent(L, guildBank);
}

void setCursorMoney(lua_State* L, uint64_t copper) { putMoneyOnCursor(L, copper, false); }

void setCursorGuildBankMoney(lua_State* L, uint64_t copper) { putMoneyOnCursor(L, copper, true); }

bool cursorMoneyFromGuildBank() {
    return s_cursorType == CursorType::MONEY && s_cursorMoneyGuildBank;
}

uint32_t cursorItemId() {
    return s_cursorType == CursorType::ITEM ? s_cursorId : 0;
}

bool cursorHoldsAmmo() { return s_cursorType == CursorType::AMMO; }

int cursorEquipSlot() {
    // s_cursorBag is -1 only for a pickup off the paperdoll, where s_cursorSlot
    // is the one-based slot the item came out of.
    return (s_cursorType == CursorType::ITEM && s_cursorBag == -1) ? s_cursorSlot : 0;
}

bool cursorItemCameFromInventory() {
    // The same test cursorWireSlot makes before it will name a source, because
    // it is the same question: an item the wire can point at is an item that
    // can be destroyed.
    return s_cursorType == CursorType::ITEM &&
           game::slots::cursorSourceIsInventory(s_cursorBag);
}

game::action_drop::Held cursorHeld() {
    game::action_drop::Held held;
    held.any = s_cursorType != CursorType::NONE;
    held.ownItem = cursorItemCameFromInventory();
    held.byEntry = s_cursorType == CursorType::MERCHANT || s_cursorType == CursorType::GUILDBANK ||
                   s_cursorType == CursorType::AMMO || (s_cursorType == CursorType::ITEM && !held.ownItem);
    held.equipmentSet = s_cursorType == CursorType::EQUIPMENT_SET;
    return held;
}

void askToDeleteCursorItem(lua_State* L) {
    auto* gh = getGameHandler(L);
    uint8_t bag = 0, slot = 0;
    if (!gh || !cursorWireSlot(bag, slot)) return;
    if (auto* inv = gh->getInventoryHandler()) {
        const uint64_t guid = inv->itemGuidAtWire(bag, slot);
        if (guid != 0 && (gh->getItemFieldFlags(guid) & 0x20u) != 0) {
            gh->addUIError(game::interfaceString("ERR_ITEM_CANT_BE_DESTROYED", "That item cannot be destroyed."));
            return;
        }
    }
    // The name and the quality, by which uiparent.lua picks the sterner of
    // its two prompts.
    const auto* info = gh->getItemInfo(s_cursorId);
    if (!info) return;
    gh->fireAddonEvent("DELETE_ITEM_CONFIRM", {info->name, std::to_string(info->quality)});
}

/// Change what the cursor is holding, and say so.
///
/// CURSOR_UPDATE is how the interface learns the cursor picked something up or
/// put it down - action buttons redraw their highlight on it, and the
/// equipment and container frames test the cursor from it. Thirteen places set
/// this and none of them said anything, so the cursor changed silently.
///
/// Every one of those thirteen goes through here. Converting some and not
/// others would give a cursor that announces half its changes, which is harder
/// to reason about than one that announces none.
///
/// Only on an actual change: several of these run on every click of an empty
/// slot, setting NONE over NONE, and the interface would redraw for each.
/// Defined below, beside the rest of the cursor state it clears. Declared here
/// because the sites that put the cursor down come first in the file, and each
/// of them used to clear only part of what a pickup sets.
static void clearCursorItem(lua_State* L);
static void releaseHeldItemLock(lua_State* L);
/// The equipment set of an id, and its icon. Defined beside the set pickup.
static const game::EquipmentSetInfo* equipmentSetById(game::GameHandler* gh, uint32_t setId);
static std::string equipmentSetIcon(const game::EquipmentSetInfo* set);

/// What the cursor sounds like going up and going down.
///
/// The client asks for both by name, and asks them in the routine that moves
/// the cursor rather than in one place it all passes through: every pickup
/// plays INTERFACESOUND_CURSORGRABOBJECT just after it sets the cursor kind
/// (0x00520960:426, 0x00520a80:505, 0x00520be0:527, 0x00520c60:566,
/// 0x00520dc0:614), and ClearCursor plays the sound of the kind it is putting
/// down in its switch over that kind (0x00519280: the item kinds 5, 6, 7 and 9
/// at :7790 and the shared tail at :7818 ask INTERFACESOUND_CURSORDROPOBJECT,
/// while the money cursor asks LOOTWINDOWCOINSOUND at :7771 instead - the same
/// row its pickup asks at 00520000.c:360, the coin being a different sound on
/// both sides; a bag or paperdoll item, kind 1, and a guild bank item, kind
/// 0xb, play only the item's own put-down, :7761 and :7810).
/// All three names are rows of SoundEntries.dbc, which is how they are asked
/// here too.
/// The display of the item on the cursor, for its sound as it is put down.
static uint32_t s_cursorItemDisplay = 0;
static bool s_cursorItemWrapped = false;

static bool cursorHoldsItem(CursorType type) {
    return type == CursorType::ITEM || type == CursorType::MERCHANT || type == CursorType::GUILDBANK ||
           type == CursorType::AMMO;
}

static audio::UiSoundManager* cursorSounds(lua_State* L) {
    // Silent while the interface is building itself, as PlaySound is.
    if (LuaEngine::uiSoundsSuppressed()) return nullptr;
    auto* svc = getLuaServices(L);
    auto* ac = svc ? svc->audioCoordinator : nullptr;
    return ac ? ac->getUiSoundManager() : nullptr;
}

static void askCursorSound(lua_State* L, CursorType type, bool pickedUp) {
    auto* sfx = cursorSounds(L);
    if (!sfx) return;
    if (type == CursorType::MONEY) {
        sfx->playByName("LOOTWINDOWCOINSOUND");
        return;
    }
    if (cursorHoldsItem(type)) {
        // An item makes its own sound (0x004d0090): picked up, its
        // ItemGroupSounds' first - played where the item is known
        // (cursorItemPickedUp) - and nothing more; put down, its second, then
        // the drop for a merchant's item and the ammunition (0x00519280 cases
        // 5, 6, 7 and 9) but not for a bag item (case 1, 0x004d0020(1) alone)
        // or a guild bank item (case 0xb, 0x004d0090(1) alone).
        if (pickedUp) return;
        if (s_cursorItemWrapped) sfx->playByName("(DONOTRENAME)WrappedItemDrop");
        else if (s_cursorItemDisplay != 0) sfx->playItemSound(s_cursorItemDisplay, 1);
        s_cursorItemDisplay = 0;
        s_cursorItemWrapped = false;
        if (type != CursorType::ITEM && type != CursorType::GUILDBANK)
            sfx->playByName("INTERFACESOUND_CURSORDROPOBJECT");
        return;
    }
    sfx->playByName(pickedUp ? "INTERFACESOUND_CURSORGRABOBJECT"
                             : "INTERFACESOUND_CURSORDROPOBJECT");
}

/// The spellbook's own sound for a spell taken out of it or dropped back on
/// it (0x0053baf0, 0x0053bbc0), after the cursor's grab or drop.
static void spellBookIconSound(lua_State* L, bool pickedUp) {
    if (auto* sfx = cursorSounds(L))
        sfx->playByName(pickedUp ? "igSpellBookSpellIconPickup" : "igSpellBookSpellIconDrop");
}

/// The item just put on the cursor: its pick-up sound (0x00520d30,
/// 0x00522fb0), and its display kept for the drop.
static void cursorItemPickedUp(lua_State* L, uint32_t itemId, bool wrapped = false) {
    auto* gh = getGameHandler(L);
    const auto* info = gh && itemId != 0 ? gh->getItemInfo(itemId) : nullptr;
    s_cursorItemDisplay = info ? info->displayInfoId : 0;
    // A wrapped gift sounds as one (0x004d0020) - rows the 3.3.5 sound
    // table leaves without a file, so it is heard as nothing.
    s_cursorItemWrapped = wrapped;
    auto* sfx = cursorSounds(L);
    if (!sfx) return;
    if (wrapped) sfx->playByName("(DONOTRENAME)WrappedItemPickup");
    else if (s_cursorItemDisplay != 0) sfx->playItemSound(s_cursorItemDisplay, 0);
}

void playItemPutDownSound(lua_State* L, uint32_t itemId, bool wrapped) {
    auto* sfx = cursorSounds(L);
    if (!sfx) return;
    if (wrapped) {
        sfx->playByName("(DONOTRENAME)WrappedItemDrop");
        return;
    }
    auto* gh = getGameHandler(L);
    const auto* info = gh && itemId != 0 ? gh->getItemInfo(itemId) : nullptr;
    if (info && info->displayInfoId != 0) sfx->playItemSound(info->displayInfoId, 1);
}

static void setCursorType(lua_State* L, CursorType type) {
    if (s_cursorType == type) return;
    // Putting anything down forgets the guild bank split. It rides on the
    // cursor between the pickup and the drop, and a leftover would be applied
    // to the next withdrawal - a stack the player never asked to divide.
    if (type != CursorType::GUILDBANK) s_cursorSplit = 0;
    const CursorType prevType = s_cursorType;
    const bool wasCarrying = (s_cursorType != CursorType::NONE);
    const bool nowCarrying = (type != CursorType::NONE);
    s_cursorType = type;
    lua_getfield(L, LUA_REGISTRYINDEX, "wowee_lua_engine");
    auto* engine = static_cast<LuaEngine*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    // A guild bank item put down lets its slot go (0x00519280 case 0xb ->
    // 0x005a4ce0) - after a move's send as well: 0x005a5410 and 0x005a50c0
    // end in 0x00519280(1, 1), so no slot waits on the realm's list (T430).
    const bool releasedBankSlot = prevType == CursorType::GUILDBANK && guildBankCursorSlot().tab != 0;
    if (releasedBankSlot) guildBankCursorSlot() = {};
    if (!engine) return;
    if (releasedBankSlot) engine->fireEvent("GUILDBANK_ITEM_LOCK_CHANGED", {});
    // Which side of the announcement the sound sits on follows the client:
    // ClearCursor plays the drop inside its switch and raises CURSOR_UPDATE
    // (event 275) at its tail afterwards (00510000.c:7768-7830), while a
    // pickup's grab comes after the ClearCursor call that made the
    // announcement (00520000.c:523-530). A carried kind changing straight to
    // another carried kind - clicking an action button while a bag item is on
    // the cursor - is the client's ClearCursor followed by a pickup, so it
    // plays both, the old kind's drop before the announcement and the new
    // kind's grab after it.
    if (wasCarrying) askCursorSound(L, prevType, false);
    engine->fireEvent("CURSOR_UPDATE", {});
    if (nowCarrying) askCursorSound(L, type, true);
    // Picking something up shows the empty slots of the bar it can go on, so
    // there is somewhere visible to drop it; putting it down hides them again.
    //
    // Only what a bar takes: an item, a spell, a macro or an equipment set
    // shows the action bars (0x00520770, 0x00520960, 0x00520be0, 0x00520dc0,
    // 0x00522fb0), a pet action the pet bar (0x00520a80 -> PET_BAR_SHOWGRID);
    // money, a merchant's item and a guild bank item show neither. Putting it
    // down hides the one that was shown (0x00519280, flag 0xbd074c).
    //
    // Fired on the change rather than on every set: this function is called
    // with the same type repeatedly and the grid would flicker.
    enum class Grid { None, ActionBar, PetBar };
    auto gridOf = [](CursorType t) {
        switch (t) {
            case CursorType::SPELL: case CursorType::ITEM: case CursorType::MACRO:
            case CursorType::EQUIPMENT_SET: case CursorType::AMMO:
                return Grid::ActionBar;
            case CursorType::PET_ACTION: return Grid::PetBar;
            default: return Grid::None;
        }
    };
    const Grid was = wasCarrying ? gridOf(prevType) : Grid::None;
    const Grid now = nowCarrying ? gridOf(type) : Grid::None;
    if (was == now) return;
    if (was == Grid::ActionBar) engine->fireEvent("ACTIONBAR_HIDEGRID", {});
    else if (was == Grid::PetBar) engine->fireEvent("PET_BAR_HIDEGRID", {});
    if (now == Grid::ActionBar) engine->fireEvent("ACTIONBAR_SHOWGRID", {});
    else if (now == Grid::PetBar) engine->fireEvent("PET_BAR_SHOWGRID", {});
}

/// The pet bar's slot a bonus bar slot (0-based) refers to while the bonus bar
/// holds the pet's actions (0x005d4ad0 -> 0x005ab800): slots 120..131 are
/// 0x10000000 | i for the pet bar's first ten (0x005d3240), the last two
/// empty. The packed pet slot, or nothing for an ordinary slot; an empty pet
/// slot is 0.
struct PetActionRef {
    uint32_t index = 0;
    uint32_t packed = 0;
};
static std::optional<PetActionRef> petActionRef(game::GameHandler* gh, int slot) {
    if (!gh || !gh->petActionsOnBonusBar()) return std::nullopt;
    const int i = slot - game::GameHandler::kBonusPetSlotFirst;
    if (i < 0 || i >= game::GameHandler::PET_ACTION_BAR_SLOTS) return std::nullopt;
    return PetActionRef{static_cast<uint32_t>(i), gh->getPetActionSlot(i)};
}
std::optional<uint32_t> petActionAt(game::GameHandler* gh, int slot) {
    if (const auto ref = petActionRef(gh, slot)) return ref->packed;
    return std::nullopt;
}
using game::pet::petSlotSpell;
/// Whether this pet belongs to a hunter (0x0071b630).
///
/// Asked of the pet, never of the player: the pet's own UNIT_FIELD_PETNUMBER has
/// to be non-zero - that is what makes a pet a pet rather than a guardian to the
/// client - and the unit its UNIT_FIELD_CREATEDBY pair names has to be a player
/// reading class 3 in byte 1 of UNIT_FIELD_BYTES_0. So a warlock's voidwalker,
/// whose master is no hunter, answers false, and so does a pet whose creator this
/// client never got a record for: a failed lookup is false, not unknown.
///
/// Shared because more than one binding asks it - HasPetUI directly,
/// GetPetHappiness through the happiness row lookup at 0x0071f390, which is the
/// same predicate again, and GetUnitHealthModifier/GetUnitPowerModifier, whose
/// answer of exactly one is this test and nothing else - and the happiness icon
/// has to agree with what HasPetUI said about it. Declared in
/// addons/lua_api_helpers.hpp, which is where the other cross-file pet answers
/// live; the definition stays here, beside the pet bindings that started it.
bool hunterPetOf(game::GameHandler* gh, const game::Unit* pet) {
    return gh && pet && gh->isHuntersPet(*pet);
}
/// The global naming a pet command's or stance's icon (0x005a97f0:
/// "PET_%s_TEXTURE"), nothing for anything else.
static const char* petTokenTexture(uint32_t packed) {
    const uint32_t action = game::pet::petActionId(packed);
    switch (game::pet::petActionType(packed)) {
        case game::pet::ActionType::Command:
            switch (action) {
                case game::pet::kStay: return "PET_WAIT_TEXTURE";
                case game::pet::kFollow: return "PET_FOLLOW_TEXTURE";
                case game::pet::kAttack: return "PET_ATTACK_TEXTURE";
                case game::pet::kAbandon: return "PET_DISMISS_TEXTURE";
                default: return nullptr;
            }
        case game::pet::ActionType::Reaction:
            switch (action) {
                case game::pet::kPassive: return "PET_PASSIVE_TEXTURE";
                case game::pet::kDefensive: return "PET_DEFENSIVE_TEXTURE";
                case game::pet::kAggressive: return "PET_AGGRESSIVE_TEXTURE";
                default: return nullptr;
            }
        default:
            return nullptr;
    }
}
/// Uses a pet slot as the pet bar's button does (0x005d4210): at the unit
/// named by `unitArg`, else the target.
/// Whether the unit argument names someone: CastPetAction's 0x0060abf0
/// answers false for a token that names nobody, and then nothing is sent and
/// nothing is heard. No argument at all is not such a token.
static bool petUnitArgResolves(lua_State* L, game::GameHandler* gh, int unitArg) {
    return !gh || unitAskedOrTarget(L, gh, unitArg).has_value();
}

static void castPetSlot(lua_State* L, game::GameHandler* gh, uint32_t packed, int unitArg) {
    // An empty slot does nothing. Not one whose id is 0: that is the passive
    // stance (0x06000000) and the stay command (0x07000000), which 0x005d4210
    // sends like any other - testing the id alone left both buttons dead.
    if (!gh || !gh->hasPet() || packed == 0) return;
    // CGPetInfo::SendPetAction asks the taint check first (0x005d4210, kind
    // 2): a pet's action is refused outright to insecure code.
    if (!taint::allowed(L, 2)) return;
    if (const auto target = unitAskedOrTarget(L, gh, unitArg)) gh->usePetSlot(packed, *target);
}

static int lua_HasAction(lua_State* L) {
    // 0x005a8220
    if (!lua_isnumber(L, 1))
        return luaL_error(L, "Usage: HasAction(slot)");
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnNil(L); }
    int slot = static_cast<int>(luaL_checknumber(L, 1)) - 1; // WoW uses 1-indexed slots
    if (const auto ref = petActionRef(gh, slot)) {
        // 0x005a8160: a command or a stance, or a spell.
        const uint32_t state = (ref->packed >> 24) & 0x3f;
        luaPushOneOrNil(L, ref->packed != 0 && (state == 6 || state == 7 || petSlotSpell(ref->packed) != 0));
        return 1;
    }
    const auto& bar = gh->getActionBar();
    if (slot < 0 || slot >= static_cast<int>(bar.size())) {
        luaPushOneOrNil(L, 0);
        return 1;
    }
    luaPushOneOrNil(L, !bar[slot].isEmpty());
    return 1;
}

// ---- What a macro shows (UIMacros.cpp) ---------------------------------
//
// The spell or item a macro's icon, tooltip and cooldown follow, read out of
// its text the way the client reads it (game::macro_eval): once when the text
// changes (0x00565c40), and again for a macro whose answer can change - a
// conditional, a slot number, a /castsequence - or whose answer named nothing
// yet. The client re-evaluates those on the events that can change them
// (0x00566660, 0x00566160); here they are worked out when asked.
namespace {
struct MacroShown {
    std::string body;
    game::macro_eval::Parsed parsed;
    game::macro_eval::Result result;
    bool read = false;
};
std::unordered_map<uint32_t, MacroShown>& macrosShown() {
    static std::unordered_map<uint32_t, MacroShown> shown;
    return shown;
}
}  // namespace

/// A casting slash command's kind (the table at 0x00ace300): the command's
/// global strings SLASH_CAST1, SLASH_CAST2 ... compared exactly.
static int macroSlashKind(lua_State* L, const std::string& word) {
    static const std::pair<const char*, int> kCommands[] = {
        {"SLASH_CAST", game::macro_eval::kCast},
        {"SLASH_CASTRANDOM", game::macro_eval::kRandom},
        {"SLASH_CASTSEQUENCE", game::macro_eval::kSequence},
        {"SLASH_USE", game::macro_eval::kCast},
        {"SLASH_USERANDOM", game::macro_eval::kRandom},
        {"SLASH_EQUIP", game::macro_eval::kEquip},
        {"SLASH_EQUIP_TO_SLOT", game::macro_eval::kEquipSlot},
    };
    for (const auto& [name, kind] : kCommands) {
        for (int i = 1; i < 10; ++i) {
            const std::string key = std::string(name) + std::to_string(i);
            lua_getglobal(L, key.c_str());
            const char* text = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
            const bool match = text && *text && word == text;
            const bool end = !text || !*text;
            lua_pop(L, 1);
            if (end) break;
            if (match) return kind;
        }
    }
    return 0;
}

namespace {
/// Call a global with string arguments, leaving `results` values on the
/// stack; false (and nothing left) when it is not a function or it raised.
bool callGlobal(lua_State* L, const char* name, std::initializer_list<const char*> args, int results) {
    lua_getglobal(L, name);
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        return false;
    }
    for (const char* a : args) lua_pushstring(L, a);
    if (lua_pcall(L, static_cast<int>(args.size()), results, 0) != 0) {
        lua_pop(L, 1);
        return false;
    }
    return true;
}
bool globalTruth(lua_State* L, const char* name, std::initializer_list<const char*> args = {}) {
    if (!callGlobal(L, name, args, 1)) return false;
    const bool v = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return v;
}
int globalNumber(lua_State* L, const char* name) {
    if (!callGlobal(L, name, {}, 1)) return 0;
    const int v = lua_isnumber(L, -1) ? static_cast<int>(lua_tonumber(L, -1)) : 0;
    lua_pop(L, 1);
    return v;
}
std::string globalString(lua_State* L, const char* name, std::initializer_list<const char*> args = {}) {
    if (!callGlobal(L, name, args, 1)) return {};
    std::string v = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    return v;
}

/// What the macro conditions read (game::macro_options::State), from this
/// client: the unit queries the chat panel's conditions already answer as the
/// client does (GameStateAdapter), and the rest through the interface's own
/// calls where the interface already answers the same question.
class LuaMacroOptionState : public game::macro_options::State {
public:
    LuaMacroOptionState(lua_State* L, game::GameHandler& gh) : L_(L), gh_(gh), units_(gh, nullptr) {}

    uint64_t unitGuid(const std::string& unit) override {
        return unit.empty() ? gh_.getTargetGuid() : resolveUnitOrName(&gh_, unit);
    }
    bool inCombat() override {
        const auto flagged = [this](uint64_t guid) {
            const auto e = guid ? gh_.getEntityManager().getEntity(guid) : nullptr;
            return e && (e->getField(game::fieldIndex(game::UF::UNIT_FIELD_FLAGS)) & 0x80000u) != 0;
        };
        return flagged(gh_.getPlayerGuid()) || flagged(gh_.getPetGuid());
    }
    bool exists(uint64_t unit) override { return units_.entityExists(unit); }
    bool canAssist(uint64_t unit) override { return units_.entityMayAssist(unit); }
    bool canAttack(uint64_t unit) override { return units_.entityMayAttack(unit); }
    bool inPartyAsMember(uint64_t unit) override {
        if (!gh_.isInGroup()) return false;
        const auto& pd = gh_.getPartyData();
        const bool raid = game::groupIsRaid(pd.groupType);
        for (const auto& m : pd.members)
            if (m.guid == unit && (!raid || m.subGroup == pd.subGroup)) return true;
        return false;
    }
    bool inRaidAsMember(uint64_t unit) override {
        if (!inRaid()) return false;
        if (unit == gh_.getPlayerGuid()) return true;
        for (const auto& m : gh_.getPartyData().members)
            if (m.guid == unit) return true;
        return false;
    }
    bool dead(uint64_t unit) override { return units_.entityIsDead(unit); }
    /// 0x005eee70: 0x007261b0 for the clause's unit where there is one,
    /// the area alone where there is not.
    bool flyable(uint64_t unit) override {
        const bool present = unit != 0 && gh_.getEntityManager().getEntity(unit) != nullptr;
        return flyableHere(L_, present ? unit : 0);
    }
    bool outdoors() override { return globalTruth(L_, "IsOutdoors"); }
    bool hasPlayer() override { return gh_.getEntityManager().getEntity(gh_.getPlayerGuid()) != nullptr; }
    // The player's movement flags: SWIMMING 0x200000 and FLYING 0x2000000;
    // mounted (0x005efb00) is a mount display; its +0xa30 0x10000000 is a
    // dismount that waits on the mount, which this client never holds - not the
    // movement flag WATER_WALK, with which a mount on water was none.
    bool swimming() override { return (gh_.getMovementInfo().flags & 0x200000u) != 0; }
    bool flying() override { return (gh_.getMovementInfo().flags & 0x2000000u) != 0; }
    bool mounted() override { return gh_.isMounted(); }
    bool stealthed() override { return units_.isStealthed(); }
    bool inParty() override { return gh_.isInGroup(); }
    bool inRaid() override { return gh_.isInGroup() && game::groupIsRaid(gh_.getPartyData().groupType); }
    // [stance] and [form] (0x005eefb0) ask 0x0053d4b0 with 1: a place on the
    // bar only while the form field is set, so no aura or presence counts.
    int shapeshiftForm() override {
        if (!game::isPreWotlk() && gh_.getShapeshiftFormId() == 0) return 0;
        return globalNumber(L_, "GetShapeshiftForm");
    }
    bool pet(std::string& name, std::string& family) override {
        if (!globalTruth(L_, "UnitExists", {"pet"})) return false;
        name = globalString(L_, "UnitName", {"pet"});
        family = globalString(L_, "UnitCreatureFamily", {"pet"});
        return true;
    }
    bool modifier(const std::string& name) override {
        if (name.empty()) return globalTruth(L_, "IsModifierKeyDown");
        static const std::pair<const char*, const char*> kKeys[] = {
            {"shift", "IsShiftKeyDown"}, {"ctrl", "IsControlKeyDown"}, {"alt", "IsAltKeyDown"},
            {"lshift", "IsLeftShiftKeyDown"}, {"rshift", "IsRightShiftKeyDown"},
            {"lctrl", "IsLeftControlKeyDown"}, {"rctrl", "IsRightControlKeyDown"},
            {"lalt", "IsLeftAltKeyDown"}, {"ralt", "IsRightAltKeyDown"},
        };
        std::string lower = name;
        toLowerInPlace(lower);
        for (const auto& [key, fn] : kKeys)
            if (lower == key) return globalTruth(L_, fn);
        return globalTruth(L_, "IsModifiedClick", {name.c_str()});
    }
    std::string clickButton() override { return currentClickButton(); }
    std::string macroButton() override {
        return runningMacro().running && runningMacro().hasButton ? runningMacro().button : std::string();
    }
    std::string mouseButtonName(int number) override {
        lua_getglobal(L_, "GetMouseButtonName");
        if (!lua_isfunction(L_, -1)) {
            lua_pop(L_, 1);
            return {};
        }
        lua_pushnumber(L_, number);
        if (lua_pcall(L_, 1, 1, 0) != 0) {
            lua_pop(L_, 1);
            return {};
        }
        std::string v = lua_isstring(L_, -1) ? lua_tostring(L_, -1) : "";
        lua_pop(L_, 1);
        return v;
    }
    int actionBarPage() override { return globalNumber(L_, "GetActionBarPage"); }
    int bonusBarOffset() override { return globalNumber(L_, "GetBonusBarOffset"); }
    bool equipped(const std::string& type) override { return globalTruth(L_, "IsEquippedItemType", {type.c_str()}); }
    bool channeling(std::string& spellName) override {
        spellName = globalString(L_, "UnitChannelInfo", {"player"});
        return !spellName.empty();
    }
    int activeSpec() override { return globalNumber(L_, "GetActiveTalentGroup"); }
    bool vehicleUi(uint64_t unit) override {
        const auto* seat = gh_.vehicleRoster().seatOf(unit);
        return seat && (seat->flags & game::vehicle::kSeatFlagHasVehicleUI) != 0;
    }
    bool playerVehicleUi() override { return vehicleUi(gh_.getPlayerGuid()); }
    std::string cursorType() override { return globalString(L_, "GetCursorInfo"); }
    // 0x005f0040 -> 0x005216f0(0x23e): row type 0, a system chat line (T505).
    void unknownOption(const std::string& name) override {
        gh_.addSystemChatMessage(
            game::interfaceFormat("ERR_UNKNOWN_MACRO_OPTION_S", "Unknown macro option: %s", {name}));
    }

private:
    lua_State* L_;
    game::GameHandler& gh_;
    ui::GameStateAdapter units_;
};
}  // namespace

/// What macro evaluation needs from this client.
static game::macro_eval::Hooks macroHooks(lua_State* L, game::GameHandler* gh) {
    game::macro_eval::Hooks h;
    // The conditional parser (0x005f0df0); the applying clause's unit, when
    // it names one (0x0060abf0 with no fallback to the target).
    h.options = [L, gh](const std::string& text, std::string& result, uint64_t& target) {
        LuaMacroOptionState state(L, *gh);
        std::string unit;
        if (!game::macro_options::parse(text, state, result, unit)) return false;
        target = unit.empty() ? 0 : state.unitGuid(unit);
        return true;
    };
    // QueryCastSequence, the interface's own (ChatFrame.lua), as 0x00564900
    // calls it: its item, else its spell.
    h.castSequence = [L](const std::string& sequence) {
        std::string entry;
        lua_getglobal(L, "QueryCastSequence");
        if (!lua_isfunction(L, -1)) {
            lua_pop(L, 1);
            return entry;
        }
        lua_pushstring(L, sequence.c_str());
        if (lua_pcall(L, 1, 2, 0) != 0) {
            lua_pop(L, 1);
            return entry;
        }
        if (lua_isstring(L, -2)) entry = lua_tostring(L, -2);
        else if (lua_isstring(L, -1)) entry = lua_tostring(L, -1);
        lua_pop(L, 2);
        return entry;
    };
    // 0x00709de0: an item link's id, or an item known by its name in the
    // item name table (made item objects only, case-blind).
    h.itemByName = [gh](const std::string& name) -> uint32_t {
        const size_t at = name.find("item:");
        if (at != std::string::npos) return static_cast<uint32_t>(std::strtoul(name.c_str() + at + 5, nullptr, 10));
        return gh->itemEntryByName(name);
    };
    // 0x00540200: "!" dropped; the whole text as a name, else the name before
    // "(" with the rank inside it.
    h.spellByName = [gh](const std::string& text, bool& pet) -> uint32_t {
        // The client's name list: the player's spells it holds (no spell
        // hidden from the book, no recipe), then the pet's book.
        return gh->spellByName(text, &pet);
    };
    h.itemInSlot = [gh](int bag, int slot) -> uint32_t {
        const auto& inv = gh->getInventory();
        const game::ItemSlot* s = nullptr;
        if (bag < 0) {
            s = slot < game::Inventory::NUM_EQUIP_SLOTS ? inventorySlotItem(inv, slot + 1)
                                                       : containerItemSlot(inv, 0, slot - game::Inventory::NUM_EQUIP_SLOTS + 1);
        } else {
            s = containerItemSlot(inv, bag + 1, slot + 1);
        }
        return s ? s->item.itemId : 0;
    };
    return h;
}

/// The macro's state, read again when its text changed and worked out again
/// when its answer can have changed.
static const MacroShown* macroShown(lua_State* L, game::GameHandler* gh, uint32_t id) {
    if (!gh || id == 0) return nullptr;
    const std::string& body = gh->getMacroText(id);
    if (body.empty()) {
        macrosShown().erase(id);
        return nullptr;
    }
    MacroShown& m = macrosShown()[id];
    if (!m.read || m.body != body) {
        m.body = body;
        m.read = true;
        m.parsed = game::macro_eval::parse(body, [L](const std::string& w) { return macroSlashKind(L, w); });
        m.result = game::macro_eval::evaluate(m.parsed, macroHooks(L, gh));
    } else if (m.parsed.dynamic || m.result.spell < 0) {
        m.result = game::macro_eval::evaluate(m.parsed, macroHooks(L, gh));
    }
    return &m;
}

bool macroShownState(lua_State* L, game::GameHandler* gh, uint32_t macroId, MacroShownState& out) {
    const MacroShown* m = macroShown(L, gh, macroId);
    if (!m) return false;
    out.showTooltip = m->parsed.showTooltip;
    out.dynamic = m->parsed.dynamic;
    out.item = m->result.item;
    out.spell = m->result.spell;
    out.petSpell = m->result.petSpell;
    return true;
}

/// 0x00566660, every frame (it is called from the game UI's idle, 0x0052b1c0):
/// each macro on the bars whose answer can change is worked out again, and
/// the bar slots of one whose answer moved redraw (0x005aa920).
static int lua_WoweeUpdateShownMacros(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const auto& bar = gh->getActionBar();
    std::vector<uint32_t> done;
    for (size_t i = 0; i < bar.size(); ++i) {
        if (bar[i].type != game::ActionBarSlot::MACRO) continue;
        const uint32_t id = bar[i].id;
        if (std::find(done.begin(), done.end(), id) != done.end()) continue;
        done.push_back(id);
        const auto it = macrosShown().find(id);
        if (it == macrosShown().end() || !it->second.parsed.dynamic) continue;
        const game::macro_eval::Result before = it->second.result;
        const MacroShown* m = macroShown(L, gh, id);
        if (!m || (m->result.spell == before.spell && m->result.item == before.item &&
                   m->result.target == before.target))
            continue;
        for (size_t j = i; j < bar.size(); ++j) {
            if (bar[j].type == game::ActionBarSlot::MACRO && bar[j].id == id)
                gh->fireAddonEvent("ACTIONBAR_SLOT_CHANGED", {std::to_string(j + 1)});
        }
    }
    return 0;
}

/// The id of the macro a Lua argument names (0x00566df0): by its index in the
/// interface's list, or its name without case (0x00566330). 0 for none.
static uint32_t macroArg(lua_State* L, game::GameHandler* gh, int idx) {
    if (!gh) return 0;
    if (lua_isnumber(L, idx)) return game::macro_list::idAt(gh->macroList(), luaToClientInt(L, idx));
    return lua_isstring(L, idx) ? game::macro_list::byName(gh->macroList(), lua_tostring(L, idx)) : 0;
}

uint32_t macroIdArg(lua_State* L, int idx) { return macroArg(L, getGameHandler(L), idx); }

/// The icon a macro is given (CreateMacro, EditMacro): the name at that index
/// of the macro icons (0x00564d70), or none past them.
static std::optional<std::string> macroIconArg(lua_State* L, int idx) {
    if (!lua_isnumber(L, idx)) return std::nullopt;
    const int index = luaToClientInt(L, idx);
    const auto* lists = macroIconLists(L);
    if (!lists || index < 1 || index > static_cast<int>(lists->macro.size())) return std::nullopt;
    return lists->macro[static_cast<size_t>(index) - 1];
}

/// A macro's texture (0x00566ac0): the icon it was given - unless that is the
/// question mark, which asks for the icon of what the macro shows: its item's,
/// else its spell's (the active icon while the spell's form is in effect), else
/// the question mark after all.
static std::string macroTexture(lua_State* L, game::GameHandler* gh, uint32_t id) {
    static const char* const kQuestionMark = "Interface\\Icons\\INV_Misc_QuestionMark";
    std::string icon = gh->getMacroIcon(id);
    if (!icon.empty() && std::all_of(icon.begin(), icon.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; })) {
        // The macro frame hands CreateMacro an index into the icon list.
        lua_getglobal(L, "GetMacroIconInfo");
        if (lua_isfunction(L, -1)) {
            lua_pushnumber(L, std::atoi(icon.c_str()));
            if (lua_pcall(L, 1, 1, 0) == 0) {
                icon = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
                lua_pop(L, 1);
            } else {
                lua_pop(L, 1);
                icon.clear();
            }
        } else {
            lua_pop(L, 1);
            icon.clear();
        }
    }
    if (!icon.empty() && icon.find('\\') == std::string::npos) icon = "Interface\\Icons\\" + icon;
    // Compared as the client compares it (0x0076e760): the name exactly.
    const size_t slash = icon.find_last_of('\\');
    const std::string name = slash == std::string::npos ? icon : icon.substr(slash + 1);
    if (!icon.empty() && name != "INV_Misc_QuestionMark") return icon;
    const MacroShown* m = macroShown(L, gh, id);
    if (m && m->result.item != 0) {
        const auto* info = gh->getItemInfo(m->result.item);
        const std::string path = info ? gh->getItemIconPath(info->displayInfoId) : std::string();
        if (!path.empty()) return path;
    } else if (m && m->result.spell > 0) {
        const auto spell = static_cast<uint32_t>(m->result.spell);
        const auto it = gh->spellNameCacheRef().find(spell);
        if (it != gh->spellNameCacheRef().end() && it->second.activeIconId != 0 && !m->result.petSpell) {
            for (const uint32_t form : gh->stanceBarSpells()) {
                if (form == spell && gh->formSpellInEffect(spell)) {
                    const std::string active = gh->getIconPath(it->second.activeIconId);
                    if (!active.empty()) return active;
                    break;
                }
            }
        }
        const std::string path = gh->getSpellIconPath(spell);
        if (!path.empty()) return path;
    }
    return kQuestionMark;
}

/// SetMacroSpell / SetMacroItem (0x00567320, 0x005670d0).
static int setMacroShown(lua_State* L, bool item) {
    if (!lua_isstring(L, 1) && !lua_isnumber(L, 1))
        return luaL_error(L, item ? "Usage: SetMacroItem(index or name, item [, target])"
                                  : "Usage: SetMacroSpell(index or name, spell [, target])");
    auto* gh = getGameHandler(L);
    const uint32_t id = macroArg(L, gh, 1);
    MacroShown* m = id ? const_cast<MacroShown*>(macroShown(L, gh, id)) : nullptr;
    if (!m) return 0;
    const char* text = lua_isstring(L, 2) ? lua_tostring(L, 2) : "";
    const auto hooks = macroHooks(L, gh);
    game::macro_eval::Result r;
    if (item) {
        r.item = hooks.itemByName(text);
        r.spell = r.item != 0 ? 0 : -1;
    } else {
        bool pet = false;
        const uint32_t spell = hooks.spellByName(text, pet);
        r.spell = spell != 0 ? static_cast<int32_t>(spell) : -1;
        r.petSpell = spell != 0 && pet;
    }
    if (const char* unit = lua_isstring(L, 3) ? lua_tostring(L, 3) : nullptr; unit && *unit) {
        std::string u(unit);
        toLowerInPlace(u);
        r.target = resolveUnitGuid(gh, u);
    }
    m->result = r;
    // No longer following its conditions (+0x574 cleared).
    m->parsed.dynamic = false;
    // 0x005aa920: every bar slot holding the macro redrawn.
    const auto& bar = gh->getActionBar();
    for (size_t i = 0; i < bar.size(); ++i) {
        if (bar[i].type == game::ActionBarSlot::MACRO && bar[i].id == id)
            gh->fireAddonEvent("ACTIONBAR_SLOT_CHANGED", {std::to_string(i + 1)});
    }
    if (item ? r.item != 0 : r.spell > 0) lua_pushnumber(L, 1);
    else lua_pushnil(L);
    return 1;
}

// GetActionAutocast(slot) (0x005a9290) → autoCastAllowed, autoCastEnabled:
// for a slot whose spell the pet casts - the pet's own on the bonus bar, or
// a macro showing a pet spell (0x005a8c30) - the two top bits of the pet's
// spell list entry for it (0x005d3410); nil, nil for any other.
static int lua_GetActionAutocast(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetActionAutocast(slot)");
    auto* gh = getGameHandler(L);
    const int slot = luaToClientInt(L, 1) - 1;
    uint32_t petSpell = 0;
    if (gh) {
        if (const auto ref = petActionRef(gh, slot)) {
            // A spell the charmer casts (AttributesEx6 0x40000) is not the
            // pet's.
            const uint32_t spell = petSlotSpell(ref->packed);
            const auto it = gh->spellNameCacheRef().find(spell);
            if (spell != 0 && (it == gh->spellNameCacheRef().end() || (it->second.attrEx6 & 0x40000u) == 0))
                petSpell = spell;
        } else if (slot >= 0 && slot < static_cast<int>(gh->getActionBar().size())) {
            const auto& action = gh->getActionBar()[static_cast<size_t>(slot)];
            if (action.type == game::ActionBarSlot::MACRO) {
                const MacroShown* m = macroShown(L, gh, action.id);
                if (m && m->result.item == 0 && m->result.spell > 0 && m->result.petSpell)
                    petSpell = static_cast<uint32_t>(m->result.spell);
            }
        }
    }
    bool known = false;
    if (petSpell != 0) {
        const auto& book = gh->getPetSpells();
        known = std::find(book.begin(), book.end(), petSpell) != book.end();
    }
    if (known && gh->isPetSpellAutocastable(petSpell)) lua_pushnumber(L, 1); else lua_pushnil(L);
    if (known && gh->isPetSpellAutocast(petSpell)) lua_pushnumber(L, 1); else lua_pushnil(L);
    return 2;
}

// GetActionTexture(slot) → texturePath or nil
static int lua_GetActionTexture(lua_State* L) {
    // 0x005a9b30
    if (!lua_isnumber(L, 1))
        return luaL_error(L, "Usage: GetActionTexture(slot)");
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnNil(L); }
    int slot = static_cast<int>(luaL_checknumber(L, 1)) - 1;
    if (const auto ref = petActionRef(gh, slot)) {
        // 0x005a97f0: a pet spell's icon, a command's or a stance's global.
        if (const uint32_t spell = petSlotSpell(ref->packed)) {
            const std::string icon = gh->getSpellIconPath(spell);
            if (icon.empty()) lua_pushnil(L);
            else lua_pushstring(L, icon.c_str());
            return 1;
        }
        const char* token = petTokenTexture(ref->packed);
        if (!token) return luaReturnNil(L);
        lua_getglobal(L, token);
        return 1;
    }
    const auto& bar = gh->getActionBar();
    if (slot < 0 || slot >= static_cast<int>(bar.size()) || bar[slot].isEmpty()) {
        lua_pushnil(L);
        return 1;
    }
    const auto& action = bar[slot];
    if (action.type == game::ActionBarSlot::MACRO) {
        // The macro's texture (0x005a97f0 -> 0x00566ac0).
        if (!gh->macroExists(action.id)) return luaReturnNil(L);
        lua_pushstring(L, macroTexture(L, gh, action.id).c_str());
        return 1;
    }
    if (action.type == game::ActionBarSlot::EQUIPMENT_SET) {
        // The set's icon, empty for one no longer there (0x005a97f0 ->
        // 0x005ae6b0).
        lua_pushstring(L, equipmentSetIcon(equipmentSetById(gh, action.id)).c_str());
        return 1;
    }
    if (action.type == game::ActionBarSlot::SPELL) {
        std::string icon = gh->getShownSpellIcon(action.id);
        if (!icon.empty()) {
            lua_pushstring(L, icon.c_str());
            return 1;
        }
    } else if (action.type == game::ActionBarSlot::ITEM && action.id != 0) {
        const auto* info = gh->getItemInfo(action.id);
        if (info && info->displayInfoId != 0) {
            std::string icon = gh->getItemIconPath(info->displayInfoId);
            if (!icon.empty()) {
                lua_pushstring(L, icon.c_str());
                return 1;
            }
        }
    }
    lua_pushnil(L);
    return 1;
}

// IsCurrentAction(slot) (0x005aad40 -> 0x005aa240): 1 while what the slot
// holds is in use, else nil.
static bool actionIsCurrent(lua_State* L, game::GameHandler* gh, int slot) {
    const auto& bar = gh->getActionBar();
    // A pet's action on the bonus bar (slots 120..131 while it holds the
    // pet's, 0x005a78c0 / 0x005a79a0): a reaction is current while it is the
    // pet's stance (type 6, 0x005a7980), a command while it is the pet's
    // command or, for Attack, while the pet attacks (type 7, DAT_00c234c8
    // byte 1, DAT_00c234dc); a spell by 0x00806030.
    if (const auto pet = petActionRef(gh, slot)) {
        if (pet->packed == 0) return false;
        const uint32_t id = game::pet::petActionId(pet->packed);
        const auto type = game::pet::petActionType(pet->packed);
        if (type == game::pet::ActionType::Reaction) return id == gh->getPetReact();
        if (type == game::pet::ActionType::Command)
            return id == gh->getPetCommand() || (id == game::pet::kAttack && gh->isPetAttacking());
        return gh->isCurrentSpell(game::pet::petSlotSpell(pet->packed));
    }
    if (slot < 0 || slot >= static_cast<int>(bar.size()) || bar[slot].isEmpty()) return false;
    const auto& action = bar[slot];
    switch (action.type) {
        // The item a slot holds, or the item a macro shows (0x005a8070):
        // current while a spell cast from it is in progress (0x00805fc0).
        case game::ActionBarSlot::ITEM:
            return gh->isCurrentItem(action.id);
        case game::ActionBarSlot::MACRO: {
            const MacroShown* m = macroShown(L, gh, action.id);
            if (!m) return false;
            if (m->result.item != 0) return gh->isCurrentItem(m->result.item);
            return m->result.spell > 0 && gh->isCurrentSpell(static_cast<uint32_t>(m->result.spell));
        }
        // A spell (0x005a8c30): Attack by its effect (0x005a96d0, the
        // player's auto-attack target), the rest by 0x00806030.
        case game::ActionBarSlot::SPELL:
            return gh->isCurrentSpell(action.id);
        default:
            return false;
    }
}

static int lua_IsCurrentAction(lua_State* L) {
    auto* gh = getGameHandler(L);
    const int slot = static_cast<int>(luaL_checknumber(L, 1)) - 1;
    luaPushOneOrNil(L, gh && actionIsCurrent(L, gh, slot) ? 1 : 0);
    return 1;
}

/// 0x005a8c30 as the range tests read it; defined below with them.
static uint32_t actionSpell(lua_State* L, game::GameHandler* gh, int slot);

/// The player rides a taxi (UNIT_FIELD_FLAGS 0x100000).
static bool playerOnTaxi(game::GameHandler* gh) {
    const auto self = gh ? gh->getEntityManager().getEntity(gh->getPlayerGuid()) : nullptr;
    return self && self->isUnit() &&
           (static_cast<const game::Unit*>(self.get())->getUnitFlags() & 0x100000u) != 0;
}

/// The item object on the cursor, 0 for none: the client locks it while it
/// is held (+0x394 bit 0x1, 0x00706fe0).
static uint64_t cursorItemGuid(game::GameHandler* gh) {
    if (!gh) return 0;
    const auto& held = cursorItemSlot();
    if (held.bag < 0 && !held.equipped) return 0;
    const auto& inv = gh->getInventory();
    const game::ItemSlot* s = held.equipped ? inventorySlotItem(inv, held.slot)
                                            : containerItemSlot(inv, held.bag, held.slot);
    return s ? s->item.guid : 0;
}

/// An item object locked as the client locks one (+0x394 bit 0x1): held on
/// the cursor, or given to a trade, a letter, an auction or the socketing.
bool itemObjectLocked(game::GameHandler* gh, uint64_t guid) {
    return guid != 0 && (guid == cursorItemGuid(gh) || itemLocked(gh, guid));
}

/// 0x005a9e20's tests of an equipment set slot before the control: the
/// manager on (0x005ad6b0: the equipmentManager CVar, and no swap pending -
/// 0x00c1e956, set by 0x005ada20 until 0x005af710's answer), the set there
/// (0x005ae5c0), none of its items locked (0x005ad940; one sold back does
/// not count) and no locked item worn in a slot the set does not leave alone
/// (0x005ae040, a set's slot of one).
static bool equipmentSetUsable(game::GameHandler* gh, uint32_t setId) {
    if (!gh || storedCVarValue("equipmentManager", "0") == "0") return false;
    if (const auto* inv = gh->getInventoryHandler(); inv && inv->equipmentSwapPending()) return false;
    if (!equipmentSetById(gh, setId)) return false;
    const auto* items = gh->getEquipmentSetItems(setId);
    if (!items) return false;
    const auto& inv = gh->getInventory();
    for (int slot = 0; slot < 19; ++slot) {
        const uint64_t guid = (*items)[static_cast<size_t>(slot)];
        if (guid > 1 && itemObjectLocked(gh, guid)) return false;
        if (guid != 1) {
            const game::ItemSlot* worn = inventorySlotItem(inv, slot + 1);
            if (worn && itemObjectLocked(gh, worn->item.guid)) return false;
        }
    }
    return true;
}

// IsUsableAction(slot) → (1, nil) usable, (nil, 1) its power is short,
// (nil, nil) everything else. Never a pair of no's - see the shapes below.
static UsableState actionUsable(lua_State* L, game::GameHandler* gh, int slot) {
    if (const auto ref = petActionRef(gh, slot)) {
        // 0x005a9e20 for a pet's slot: its spell is cast by the pet
        // (0x005d3390), which must be there and afford it of its own power
        // (0x0080b5d0, 0x008017e0) - a vehicle's steam or energy, not the
        // player's mana. A command or a stance is usable while it is set.
        bool usable = ref->packed != 0;
        bool noPower = false;
        if (const uint32_t spell = petSlotSpell(ref->packed)) {
            const auto pet = std::dynamic_pointer_cast<game::Unit>(
                gh->getEntityManager().getEntity(gh->getPetGuid()));
            if (!pet) {
                usable = false;
            } else {
                auto* sh = gh->getSpellHandler();
                // 0x0080b5d0 of the pet first: a spell whose caster aura is
                // not on it (a demolisher's 'Hurl Passenger', CasterAuraSpell
                // 62340, with no one in the seat) is (nil, nil), shaded as
                // unusable (T675).
                if (sh && !sh->casterAurasLet(spell, gh->getPetGuid())) {
                    usable = false;
                } else if (sh && !sh->enoughPower(spell, *pet)) {
                    // The same test, one answer: the pet affords the spell of
                    // its own power, and enoughPower() is what spells 0x008017e0
                    // in both directions (the pet's runic energy, a vehicle's
                    // steam, health under a -2 cost).
                    usable = false;
                    noPower = true;
                }
            }
        }
        return {usable, noPower};
    }
    const auto& bar = gh->getActionBar();
    if (slot < 0 || slot >= static_cast<int>(bar.size()) || bar[slot].isEmpty()) {
        // The client's third shape: its slot test runs to 144 and an empty or
        // out-of-range slot reads (nil, nil), never a pair of no's.
        return {};
    }
    const auto& action = bar[slot];
    // Not the cooldown. WoW's answer here is about whether the action *could*
    // be used - known, affordable, the right stance - and a spell waiting on a
    // cooldown is all of those. The wait is shown by the sweep over the icon,
    // which is drawn from GetActionCooldown and nothing to do with this.
    //
    // Folding it in here painted the icon dark grey for the whole of every
    // cooldown, because ActionButton_UpdateUsable has three branches and
    // "not usable, mana is fine" is the one that means unusable.
    // The client answers this one without computing anything at all: 0x005a7e60
    // reads two precomputed per-slot arrays - DAT_00c1ded8 (the slot's action is
    // there to be used) and DAT_00c1dc98 (its power is short) - over slots 1 to
    // 144, and turns the pair into exactly three shapes: usable and affordable
    // (1, nil), affordable-but-out-of-power (nil, 1), and everything else - an
    // empty slot, a slot number off the bar, an action that is not there to be
    // used - (nil, nil). No shape is (false, false), and combo points are not
    // among the tests: they gate the *cast* (0x0080b5d0 on AttributesEx
    // 0x100000|0x400000 against 0x00513920's per-target store), which is why a
    // finisher with no points on its target sits bright on the client's bar and
    // only fails when pressed.
    // What the slot holds is tested as 0x005a9e20 tests it: a spell through
    // 0x0080b5d0 - its form, tools, the caster's state - and then the power
    // (0x008017e0); an item as IsUsableItem does (carried, not held, its use
    // spell the same way); a macro by the spell or item it shows. A spell
    // that fails 0x0080b5d0 is grey on the client's bar (nil, nil) whatever
    // the mana, and was bright here - Immolation Aura outside Metamorphosis,
    // a summon with no shard.
    bool usable = true;
    bool noPower = false;
    const auto apply = [&](const UsableState& u) {
        usable = u.usable;
        noPower = !u.usable && u.noMana;
    };
    // The item the slot uses (0x005a8070): its own, or the one a macro shows.
    bool isItem = false;
    if (action.type == game::ActionBarSlot::SPELL) {
        apply(playerSpellUsableState(gh, action.id));
    } else if (action.type == game::ActionBarSlot::ITEM) {
        isItem = true;
        apply(itemUsableState(gh, action.id));
    } else if (action.type == game::ActionBarSlot::MACRO) {
        // A macro the slot names that is not there any more casts nothing
        // and is none of the kinds 0x005a9e20 lets through: (nil, nil).
        if (!gh->macroExists(action.id)) return {};
        if (const MacroShown* m = macroShown(L, gh, action.id)) {
            if (m->result.item != 0) {
                isItem = true;
                apply(itemUsableState(gh, m->result.item));
            } else if (m->result.spell > 0 && !m->result.petSpell) {
                apply(playerSpellUsableState(gh, static_cast<uint32_t>(m->result.spell)));
            }
        }
    } else if (action.type == game::ActionBarSlot::EQUIPMENT_SET) {
        // 0x005a9e20's equipment set (0x20000000): the manager on
        // (0x005ad6b0, the equipmentManager CVar), the set there (0x005ae5c0),
        // none of its items locked (0x005ad940) nor a locked item worn where
        // the set changes the slot (0x005ae040); on a taxi (UNIT_FIELD_FLAGS
        // 0x100000) it is usable as it stands, else as the control says below.
        if (!equipmentSetUsable(gh, action.id)) return {};
        if (playerOnTaxi(gh)) return {true, false};
    }
    // What the slot casts (0x005a8c30): with nothing - a macro showing no
    // spell, an item without a use spell, an equipment set - 0x005a9e20 lets
    // it be used only while the player has control of itself (0x00bcfb8c);
    // feared, charmed or stunned out of control it is (nil, nil). A spell has
    // its own test of the control in 0x0080b5d0 (playerSpellUsableState).
    const uint32_t spell = actionSpell(L, gh, slot);
    if (spell == 0 && usable && !gh->playerInControl()) {
        usable = false;
        noPower = false;
    }
    // 0x005a9e20 under an override bar's row (OverrideSpellData, the low
    // half of PLAYER_FIELD_BYTES2): an item only with its Flags 0x1, the
    // auto attack or an auto-repeating ranged spell (0x005a96d0 Effect[0] 78,
    // 0x005a9760 Attributes 0x2 with AttributesEx2 0x20) only with 0x2, any
    // other spell only with 0x4 or in the row (0x007fe820). A slot casting
    // nothing - a macro showing nothing, an equipment set - is not barred.
    if (const auto& row = gh->overrideSpellRow()) {
        bool autoAttack = false;
        if (spell != 0) {
            gh->getSpellName(spell);
            if (const auto it = gh->spellNameCacheRef().find(spell); it != gh->spellNameCacheRef().end()) {
                const auto& e = it->second;
                autoAttack = e.effectIds[0] == 78 || ((e.attr & 0x2u) != 0 && (e.attrEx2 & 0x20u) != 0);
            }
        }
        bool barred = false;
        if (isItem && (row->flags & 0x1u) == 0) barred = true;
        if (autoAttack && (row->flags & 0x2u) == 0) barred = true;
        if (spell != 0 && !isItem && !autoAttack && (row->flags & 0x4u) == 0 && !row->holds(spell))
            barred = true;
        if (barred) {
            usable = false;
            noPower = false;
        }
    }
    return {usable, !usable && noPower};
}

static int lua_IsUsableAction(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { lua_pushnil(L); lua_pushnil(L); return 2; }
    const int slot = static_cast<int>(luaL_checknumber(L, 1)) - 1;
    const UsableState u = actionUsable(L, gh, slot);
    if (u.usable) {
        lua_pushnumber(L, 1.0);
        lua_pushnil(L);
    } else if (u.noMana) {
        lua_pushnil(L);
        lua_pushnumber(L, 1.0);
    } else {
        lua_pushnil(L);
        lua_pushnil(L);
    }
    return 2;
}

// The client keeps the two flags IsUsableAction reads per slot (DAT_00c1ded8,
// DAT_00c1dc98) and rewrites all 144 whenever the player's state may have
// moved them - an aura, a form, the bags, the target, a spell learned
// (0x0053cf10 -> 0x005aa470) - announcing ACTIONBAR_UPDATE_USABLE (0xb2) when
// any changed. That is the only thing that repaints a button's colour:
// ActionButton_UpdateUsable runs on that event and on a slot or page change.
// WoWee answers IsUsableAction from the live state, so here the 144 answers
// are compared with the last ones instead, and a change is announced the same
// way. Without it a button went grey or bright again only when the power
// changed - entering Metamorphosis left its spells grey.
//
// The answers last announced, one per slot: bit 1 usable, bit 2 its power
// short - the client's DAT_00c1ded8 / DAT_00c1dc98 pair as its three shapes.
static uint8_t s_usableAnnounced[0x90] = {};

static uint8_t usableBits(const UsableState& u) {
    return static_cast<uint8_t>((u.usable ? 1u : 0u) | (u.noMana ? 2u : 0u));
}

bool rescanActionUsability(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return false;
    bool changed = false;
    for (int slot = 0; slot < 0x90; ++slot) {
        const uint8_t now = usableBits(actionUsable(L, gh, slot));
        if (now != s_usableAnnounced[slot]) {
            s_usableAnnounced[slot] = now;
            changed = true;
        }
    }
    return changed;
}

// The power leg alone (0x005a8d30, from every change of the player's or its
// pet's predicted power, 0x0053d1b0): only a slot whose action is there to be
// used (DAT_00c1ded8 set) has its power asked again, against the same store,
// and ACTIONBAR_UPDATE_USABLE goes out when one flipped. A slot that stopped
// being usable for another reason keeps its answer until a rewrite of its own.
bool rescanActionPower(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return false;
    bool changed = false;
    for (int slot = 0; slot < 0x90; ++slot) {
        if (s_usableAnnounced[slot] == 0) continue;
        const uint8_t now = usableBits(actionUsable(L, gh, slot));
        if (now != 0 && now != s_usableAnnounced[slot]) {
            s_usableAnnounced[slot] = now;
            changed = true;
        }
    }
    return changed;
}


// IsActionInRange(slot) → 1 if in range, 0 if out, nil if no range check applicable
/// 0x005a8c30 as the range tests read it: the spell a slot casts - its
/// own, a pet slot's, an item's use spell, or what a macro shows.
static uint32_t actionSpell(lua_State* L, game::GameHandler* gh, int slot) {
    if (!gh || slot < 0 || slot >= 0x90) return 0;
    uint32_t spell = 0;
    if (const auto ref = petActionRef(gh, slot)) {
        spell = petSlotSpell(ref->packed);
    } else {
        const auto& bar = gh->getActionBar();
        if (slot >= static_cast<int>(bar.size())) return 0;
        const auto& action = bar[static_cast<size_t>(slot)];
        uint32_t item = 0;
        if (action.type == game::ActionBarSlot::SPELL) {
            spell = action.id;
        } else if (action.type == game::ActionBarSlot::ITEM) {
            item = action.id;
        } else if (action.type == game::ActionBarSlot::MACRO) {
            if (const MacroShown* m = macroShown(L, gh, action.id)) {
                if (m->result.spell > 0) spell = static_cast<uint32_t>(m->result.spell);
                else item = m->result.item;
            }
        }
        if (item != 0) {
            if (const auto* info = gh->getItemInfo(item)) {
                for (const auto& s : info->spells)
                    if (s.spellId != 0 && s.spellTrigger == 0) { spell = s.spellId; break; }
            }
        }
    }
    return spell;
}

uint32_t actionSlotSpell(lua_State* L, game::GameHandler* gh, int slot) {
    return actionSpell(L, gh, slot);
}

uint32_t actionSlotItem(lua_State* L, game::GameHandler* gh, int slot) {
    if (!gh || slot < 0 || slot >= 0x90 || petActionRef(gh, slot)) return 0;
    const auto& bar = gh->getActionBar();
    if (slot >= static_cast<int>(bar.size())) return 0;
    const auto& action = bar[static_cast<size_t>(slot)];
    if (action.type == game::ActionBarSlot::ITEM) return action.id;
    if (action.type == game::ActionBarSlot::MACRO && gh->macroExists(action.id))
        if (const MacroShown* m = macroShown(L, gh, action.id)) return m->result.item;
    return 0;
}

/// 0x005a95e0: the slot's spell and whether SpellRange gives it a range.
static bool actionHasRange(lua_State* L, int slot) {
    auto* gh = getGameHandler(L);
    const uint32_t spell = actionSpell(L, gh, slot);
    if (spell == 0) return false;
    const auto data = gh->getSpellData(spell);
    return data.minRange != 0.0f || data.maxRange > 0.0f;
}

/// 0x005a94c0 -> 0x00809610 (not said), from the caster the slot casts
/// with, at the target: 1 in reach, 0 out, nil where the spell takes no unit
/// it could be cast at - a destination, a spell on the caster alone - or the
/// target is none it may take. A vehicle's catapult (TARGET_DEST_TRAJ, a
/// minimum range of 10) with the driver or the vehicle targeted is no
/// answer, not out of range (T674).
static int pushActionReach(lua_State* L, game::GameHandler* gh, uint32_t spell, uint64_t caster) {
    auto* sh = gh->getSpellHandler();
    const auto in = sh ? sh->reachAnswer(spell, caster, 0) : std::nullopt;
    if (!in) return luaReturnNil(L);
    lua_pushnumber(L, *in ? 1 : 0);
    return 1;
}

static int lua_IsActionInRange(lua_State* L) {
    auto* gh = getGameHandler(L);
    // A slot that is not a number answers nil (0x005a9d50).
    if (!gh || !lua_isnumber(L, 1)) { return luaReturnNil(L); }
    int slot = static_cast<int>(lua_tonumber(L, 1)) - 1;
    // The pet casts a pet slot's spell, from where it is (0x005a9e20 ->
    // 0x005d3390): its range is measured from the pet.
    if (const auto ref = petActionRef(gh, slot)) {
        const uint32_t spell = petSlotSpell(ref->packed);
        if (spell == 0 || gh->getPetGuid() == 0) return luaReturnNil(L);
        return pushActionReach(L, gh, spell, gh->getPetGuid());
    }
    const auto& bar = gh->getActionBar();
    if (slot < 0 || slot >= static_cast<int>(bar.size()) || bar[slot].isEmpty()) {
        lua_pushnil(L);
        return 1;
    }
    // The spell the slot casts (0x005a94c0 -> 0x005a8c30): an item's use
    // spell and a macro's shown spell or item are measured the same way, not
    // left without an answer - a macro's button stayed grey at any range.
    const uint32_t spellId = actionSpell(L, gh, slot);
    if (spellId == 0) return luaReturnNil(L);
    return pushActionReach(L, gh, spellId, gh->getPlayerGuid());
}

/// A spell by its place, as GetCursorInfo and GetActionInfo say it. `pet`: the
/// pet's book counts too.
static game::cursor_info::Spell spellInfo(game::GameHandler* gh, uint32_t spell, bool pet) {
    std::vector<uint32_t> critters, mounts, book;
    for (const auto& c : gh->getCompanions(false)) critters.push_back(c.spellId);
    for (const auto& c : gh->getCompanions(true)) mounts.push_back(c.spellId);
    for (const auto& tab : gh->getSpellBookTabs()) book.insert(book.end(), tab.spellIds.begin(), tab.spellIds.end());
    return game::cursor_info::spell(spell, critters, mounts, book,
                                    pet ? gh->getPetBookSpells() : std::vector<uint32_t>{});
}

// GetActionInfo(slot) (0x005a8f10) → "spell", place in the book, "spell" or
// "pet", spell; "companion", place, "CRITTER" or "MOUNT", spell; "item", item;
// "macro", index; "equipmentset", name
static int lua_GetActionInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return 0; }
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetActionInfo(slot)");
    int slot = static_cast<int>(lua_tonumber(L, 1)) - 1;
    if (const auto ref = petActionRef(gh, slot)) {
        // 0x005a8f10: "spell", its place in the pet's spellbook, "pet", the
        // spell - for any of the ten, whatever it holds.
        const uint32_t spell = petSlotSpell(ref->packed);
        const auto book = gh->getPetBookSpells();
        const auto at = std::find(book.begin(), book.end(), spell);
        const int index = spell != 0 && at != book.end() ? static_cast<int>(at - book.begin()) : -1;
        lua_pushstring(L, "spell");
        lua_pushnumber(L, index + 1);
        lua_pushstring(L, "pet");
        lua_pushnumber(L, spell);
        return 4;
    }
    const auto& bar = gh->getActionBar();
    if (slot < 0 || slot >= static_cast<int>(bar.size()) || bar[slot].isEmpty()) {
        return 0;
    }
    const auto& action = bar[slot];
    switch (action.type) {
        case game::ActionBarSlot::SPELL: {
            // Its place in the player's book or a companion's among its kind,
            // and the spell (0x005a8f10).
            const auto said = spellInfo(gh, action.id, /*pet=*/false);
            lua_pushstring(L, said.kind);
            lua_pushnumber(L, said.place);
            lua_pushstring(L, said.list);
            lua_pushnumber(L, action.id);
            return 4;
        }
        case game::ActionBarSlot::ITEM:
            lua_pushstring(L, "item");
            lua_pushnumber(L, action.id);
            return 2;
        case game::ActionBarSlot::MACRO:
            lua_pushstring(L, "macro");
            lua_pushnumber(L, macroIndex(L, action.id));   // 0x00564ab0
            return 2;
        case game::ActionBarSlot::EQUIPMENT_SET:
            // "equipmentset" and its name, while it is there (0x005a8f10).
            if (const auto* set = equipmentSetById(gh, action.id)) {
                lua_pushstring(L, "equipmentset");
                lua_pushstring(L, set->name.c_str());
                return 2;
            }
            return 0;
        default:
            return 0;
    }
}

// 0x005a8a60: the count a bar slot using an item shows. How many are carried
// (0x00754d00 with 0x80: worn, bags, keyring, a broken one too); for one
// that does not stack (template +0x5c under 2) whose use spell - else an
// on-use enchantment's (0x005a86b0 -> 0x00706f40) - has charges below nought,
// the charges left on every one held (0x00754d50 over 0x00753f60, T608: a
// mana gem / spellstone shows 3 -> 2 -> 1); else, where that spell takes
// reagents, the casts they pay for (0x007ffa30).
static uint32_t actionItemCount(game::GameHandler* gh, uint32_t itemId) {
    const auto& inv = gh->getInventory();
    const uint32_t held = inv.countCarried(itemId);
    const auto* info = held != 0 ? gh->getItemInfo(itemId) : nullptr;
    if (!info || info->maxStack >= 2) return held;
    int useIndex = -1;
    for (int k = 0; k < 5 && useIndex < 0; ++k) {
        const auto& s = info->spells[static_cast<size_t>(k)];
        if (s.spellId != 0 && s.spellTrigger == 0) useIndex = k;
    }
    int32_t useCharges = 0;
    uint32_t useSpell = 0;
    if (useIndex >= 0) {
        useCharges = info->spells[static_cast<size_t>(useIndex)].charges;
        useSpell = info->spells[static_cast<size_t>(useIndex)].spellId;
    } else if (const auto e = itemEnchantUse(gh, itemId); e.found) {
        useCharges = e.charges;
        useSpell = e.spellId;
    }
    if (useCharges < 0) {
        uint32_t left = 0;
        inv.forEachCarried([&](const game::ItemDef& d) {
            if (d.itemId != itemId || (d.maxDurability != 0 && d.curDurability == 0)) return;
            // The use spell's own charges (0x00707dc0); an enchantment's
            // slot charges are not tracked.
            const int32_t c = useIndex >= 0 ? gh->getItemSpellCharges(d.guid, useIndex) : 0;
            left += static_cast<uint32_t>(c < 0 ? -c : c);
        });
        return left;
    }
    if (useSpell != 0 && spellHasReagents(gh, useSpell))
        return static_cast<uint32_t>(spellReagentCasts(gh, useSpell));
    return held;
}

// GetActionCount(slot) → count (item stack count or 0)
static int lua_GetActionCount(lua_State* L) {
    // 0x005a7d10
    if (!lua_isnumber(L, 1))
        return luaL_error(L, "Usage: GetActionCount(slot)");
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnZero(L); }
    int slot = static_cast<int>(luaL_checknumber(L, 1)) - 1;
    const auto& bar = gh->getActionBar();
    if (slot < 0 || slot >= static_cast<int>(bar.size()) || bar[slot].isEmpty()) {
        lua_pushnumber(L, 0);
        return 1;
    }
    // DAT_00c1e118, written by 0x005aa5c0 / 0x005aa920: the item's count
    // for a slot using an item (its own or its macro's), else how many casts
    // the carried reagents pay for (0x007ffa30) - a spell with a shard as its
    // reagent shows the shards left.
    if (const uint32_t item = actionSlotItem(L, gh, slot)) {
        lua_pushnumber(L, actionItemCount(gh, item));
    } else if (const uint32_t spell = actionSlotSpell(L, gh, slot)) {
        lua_pushnumber(L, spellReagentCasts(gh, spell));
    } else {
        lua_pushnumber(L, 0);
    }
    return 1;
}

// GetActionCooldown(slot) → start, duration, enable (0x005a91c0 ->
// 0x005a8e40): a spell's from the player's history, a pet slot's spell from
// the pet's (0x00809000), an item's as its use spell cast from it
// (0x00809030).
// Nothing there (or an item not known yet, a macro showing nothing): 0, 0, 0
// - 0x005a8e40 zeroes start and duration and the caller's enable starts 0.
static int lua_GetActionCooldown(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto nothing = [L] {
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 0);
        return 3;
    };
    if (!gh) return nothing();
    int slot = static_cast<int>(luaL_checknumber(L, 1)) - 1;
    if (const auto ref = petActionRef(gh, slot)) {
        const uint32_t spell = petSlotSpell(ref->packed);
        return pushHistoryCooldown(L, spell ? gh->petSpellCooldown(spell) : game::spell_history::History::Cooldown{});
    }
    const auto& bar = gh->getActionBar();
    if (slot < 0 || slot >= static_cast<int>(bar.size()) || bar[slot].isEmpty()) return nothing();
    const auto& action = bar[slot];
    if (action.type == game::ActionBarSlot::SPELL) return pushHistoryCooldown(L, gh->playerSpellCooldown(action.id));
    // Its use spell's (trigger 0) as cast from it, 0, 0, 0 without one.
    if (action.type == game::ActionBarSlot::ITEM) return pushItemCooldown(L, gh, action.id);
    if (action.type == game::ActionBarSlot::MACRO) {
        // What the macro shows (0x005a8c30 -> 0x005a89f0): its item's
        // cooldown, else its spell's.
        if (const MacroShown* m = macroShown(L, gh, action.id)) {
            if (m->result.item != 0) return pushHistoryCooldown(L, gh->itemCooldown(m->result.item));
            if (m->result.spell > 0 && !m->result.petSpell)
                return pushHistoryCooldown(L, gh->playerSpellCooldown(static_cast<uint32_t>(m->result.spell)));
        }
    }
    return nothing();
}

// UseAction(slot, unit, button) - activate action bar slot (1-indexed)
//
// "Usage: UseAction(slot, [, target] [, button])" is the client's own line
// (0x005ac000), and both optionals are read: the unit for a spell or item,
// the mouse button for a macro.
//
// The second argument is a unit, and it was once ignored. securetemplates is the
// only caller and it passes what the button's own attributes resolved to:
// nil for an ordinary click, and "player" when the self-cast modifier is
// held - which is the whole of how self-casting works. Dropping it meant
// every action went at the current target, so self-cast did nothing, and a
// unit-frame button carrying its own unit acted on whoever was targeted
// instead.
static game::action_drop::Action heldAction();
static void dropOnAction(lua_State* L, game::GameHandler* gh, int slot);

static int lua_UseAction(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: UseAction(slot, [, target] [, button])");
    int slot = static_cast<int>(lua_tonumber(L, 1)) - 1;
    // What the cursor holds goes into the slot instead (0x005abbc0): a click
    // on a button is a drop, while the button's key is still its use.
    if (game::action_drop::useActionPlaces(slot, heldAction(), bindingRunning())) {
        dropOnAction(L, gh, slot);
        return 0;
    }
    if (const auto ref = petActionRef(gh, slot)) {
        // 0x005abbc0 -> 0x005d4210: the pet bar's slot, used at the target
        // (the unit argument is not passed on), and GAMEABILITYACTIVATE.
        if (ref->packed != 0) {
            castPetSlot(L, gh, ref->packed, 0);
            if (auto* sfx = cursorSounds(L)) sfx->playByName("GAMEABILITYACTIVATE");
        }
        return 0;
    }
    const auto& bar = gh->getActionBar();
    if (slot < 0 || slot >= static_cast<int>(bar.size()) || bar[slot].isEmpty()) return 0;
    const auto& action = bar[slot];
    // The end of the chain a click travels, and the last place it can stop
    // without saying so: an empty slot or a type nothing acts on look the
    // same from the button. At debug level, because pressing a
    // button on the action bar is the most ordinary thing a player does and
    // this was a warning on every one of them.
    LOG_DEBUG("UseAction: slot ", slot + 1, " type=", static_cast<int>(action.type), " id=", action.id);
    if (action.type == game::ActionBarSlot::SPELL) {
        // None is the target, and never another unit's stand-in (0x0060abf0):
        // a unit named that is not there is refused, what is no unit at all
        // does nothing.
        const auto target = unitAskedOrTarget(L, gh, 2);
        // A spell that belongs to an item - a Hearthstone is spell 8690 - has
        // to go as CMSG_USE_ITEM rather than a cast, or the server drops it.
        // This client's own action bar did that and was the only place that
        // did; the bar is FrameXML's now and this is the path its buttons take.
        //
        // Either way through 0x0080cce0, and its taint check (0x005abbc0 ->
        // 0x0053bc40, or UseItem -> 0x0080da40).
        if (!target || !spellCastAllowed(L, gh, action.id)) {
            // Refused, and the interface told (ADDON_ACTION_FORBIDDEN).
        } else if (const uint32_t itemForSpell = gh->getItemIdForSpell(action.id)) {
            gh->useItemById(itemForSpell, *target);
        } else {
            gh->useSpell(action.id, *target);  // 0x005abbc0 -> 0x0080da80
        }
    } else if (action.type == game::ActionBarSlot::ITEM && action.id != 0) {
        const auto unit = unitUsedOn(L, gh, 2);
        if (unit && itemUseAllowed(L, gh, action.id, false)) gh->useItemById(action.id, *unit);
    } else if (action.type == game::ActionBarSlot::EQUIPMENT_SET) {
        // WEAR_EQUIPMENT_SET with the set's name, for the interface to equip
        // it (0x005abbc0 -> 0x005ae660).
        if (const auto* set = equipmentSetById(gh, action.id))
            gh->fireAddonEvent("WEAR_EQUIPMENT_SET", {set->name});
    } else if (action.type == game::ActionBarSlot::MACRO && action.id != 0) {
        // A macro on the bar runs its body: 0x005abbc0 sends a macro slot to
        // 0x005648d0 and then to 0x00566dc0, which is the same entry RunMacro
        // uses and asks the same gate (0x00564db0, kind 3). The keyboard path
        // has always run the bar's macros; the mouse path became the
        // interface's button, and clicking a macro icon did nothing at all.
        auto* svc = getLuaServices(L);
        if (!svc || !svc->runMacroText || !taint::allowed(L, 3)) return 0;
        const std::string body = gh->getMacroText(action.id);
        if (body.empty()) return 0;
        // The button this click came with is the macro's button, which is what
        // GetRunningMacroButton answers and the third argument of this binding
        // (0x00566dc0 forwards it to the gate beside the handle).
        RunningMacroScope running(static_cast<int>(action.id),
                                  lua_isstring(L, 3) ? lua_tostring(L, 3) : nullptr);
        svc->runMacroText(body);
    }
    return 0;
}

// --- Cursor / Drag-Drop System ---
// Tracks what the player is "holding" on the cursor (spell, item, action).


/// The equipment set of that id (0x005ae5c0), or none.
static const game::EquipmentSetInfo* equipmentSetById(game::GameHandler* gh, uint32_t setId) {
    if (!gh) return nullptr;
    for (const auto& set : gh->getEquipmentSets())
        if (set.setId == setId) return &set;
    return nullptr;
}

/// The set's icon (0x005ae6b0): under Interface\Icons, or nothing.
static std::string equipmentSetIcon(const game::EquipmentSetInfo* set) {
    return set && !set->iconName.empty() ? "Interface\\Icons\\" + set->iconName : std::string();
}

/// An equipment set onto the cursor (0x00520dc0): a set that is there, after
/// whatever was held is let go (0x00519280), with its icon on the pointer.
static void pickupEquipmentSet(lua_State* L, game::GameHandler* gh, uint32_t setId) {
    const auto* set = equipmentSetById(gh, setId);
    if (!set) return;
    const std::string icon = equipmentSetIcon(set);
    clearCursorItem(L);
    s_cursorId = setId;
    setCursorType(L, CursorType::EQUIPMENT_SET);
    wowee::ui::frameXmlSetCursorItem(icon);
}

// PickupEquipmentSet(setIndex) (0x005af2c0): the set at that place in the
// list (0x005ae580).
static int lua_PickupEquipmentSet(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: PickupEquipmentSet(setIndex)");
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const long index = static_cast<long>(lua_tonumber(L, 1)) - 1;
    const auto& sets = gh->getEquipmentSets();
    if (index >= 0 && static_cast<size_t>(index) < sets.size())
        pickupEquipmentSet(L, gh, sets[static_cast<size_t>(index)].setId);
    return 0;
}

// PickupEquipmentSetByName(name) (0x005af250): the set of that name
// (0x005ae600), off a set button's drag - after its taint check
// (0x005191c0(0xe), refused to insecure code in combat lockdown).
static int lua_PickupEquipmentSetByName(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: PickupEquipmentSetByName(\"setName\")");
    if (!taint::allowed(L, 0xe)) return 0;
    auto* gh = getGameHandler(L);
    const char* name = lua_tostring(L, 1);
    if (!gh || !name || !*name) return 0;
    for (const auto& set : gh->getEquipmentSets()) {
        if (set.name == name) {
            pickupEquipmentSet(L, gh, set.setId);
            break;
        }
    }
    return 0;
}

static int lua_ClearCursor(lua_State* L) {
    // Everything a pickup set, including the icon drawn on the pointer.
    //
    // This cleared the type, the id, the slot and the bag and left the icon,
    // which is a separate piece of state that only clearCursorItem touches. So
    // cancelling a pickup - Escape, a right-click, a click on nothing, all of
    // which reach this - put the item back and left its picture stuck to the
    // cursor for the rest of the session.
    clearCursorItem(L);
    return 0;
}

/// The interface's index of a macro's id (0x00564ab0), 0 for none.
static int macroIndex(lua_State* L, uint32_t macroId) {
    auto* gh = getGameHandler(L);
    return gh ? game::macro_list::indexOf(gh->macroList(), macroId) : 0;
}

/// The link of the item held: an own one's with all it has on it (0x0061e3a0),
/// any other's by its number alone (0x0061e360); "" where its item is unknown.
static std::string cursorItemLink(game::GameHandler* gh) {
    const auto* info = gh->getItemInfo(s_cursorId);
    if (!info) return {};
    uint8_t bag = 0, slot = 0;
    game::ItemLinkInstance on;
    if (cursorWireSlot(bag, slot)) {
        if (auto* inv = gh->getInventoryHandler()) on = gh->itemLinkInstance(inv->itemGuidAtWire(bag, slot));
    }
    const std::string name =
        on.randomPropertyId != 0 ? gh->itemNameWithProperty(info->name, on.randomPropertyId) : info->name;
    return game::itemChatLink(s_cursorId, info->quality, name, on, gh->getPlayerLevel());
}

// GetCursorInfo() (0x00515200)
static int lua_GetCursorInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    switch (s_cursorType) {
        case CursorType::SPELL: {
            if (!gh) return 0;
            const auto held = spellInfo(gh, s_cursorId, /*pet=*/true);
            lua_pushstring(L, held.kind);
            lua_pushnumber(L, held.place);
            lua_pushstring(L, held.list);
            return 3;
        }
        case CursorType::ITEM:
        // An item out of the guild bank is an item, and the ammunition off the
        // ammo slot (cases 7, 9 and 0xb).
        case CursorType::GUILDBANK:
        case CursorType::AMMO: {
            const std::string link = gh ? cursorItemLink(gh) : std::string();
            if (link.empty()) return 0;
            lua_pushstring(L, "item");
            lua_pushnumber(L, s_cursorId);
            lua_pushstring(L, link.c_str());
            return 3;
        }
        case CursorType::MACRO:
            lua_pushstring(L, "macro");
            lua_pushnumber(L, macroIndex(L, s_cursorId));
            return 2;
        case CursorType::MONEY:
            // containerframe.lua branches on these exact strings to decide that
            // a click in a bag is money being put back, or taken out of the
            // guild bank.
            lua_pushstring(L, s_cursorMoneyGuildBank ? "guildbankmoney" : "money");
            lua_pushnumber(L, static_cast<lua_Number>(s_cursorMoney));
            return 2;
        case CursorType::MERCHANT:
            // containerframe.lua branches on this exact string to decide
            // whether a click in a bag is a purchase.
            lua_pushstring(L, "merchant");
            lua_pushnumber(L, s_cursorId);   // the vendor's list index
            return 2;
        case CursorType::EQUIPMENT_SET:
            // "equipmentset" and the set's name, while the set is there
            // (0x00515200 case 0xd -> 0x005ae5c0).
            if (const auto* set = equipmentSetById(getGameHandler(L), s_cursorId)) {
                lua_pushstring(L, "equipmentset");
                lua_pushstring(L, set->name.c_str());
                return 2;
            }
            return 0;
        default:
            return 0;
    }
}

static int lua_CursorHasItem(lua_State* L) {
    // A guild bank item counts. The bank frame's own OnClick tests this before
    // deciding a click is a drop, so answering no for one would have left the
    // item stuck on the cursor with nowhere that would take it.
    // The ammunition off the ammo slot is an item too (0x00515100 answers 1
    // for cursor type 9 as for type 1).
    luaPushOneOrNil(L, (s_cursorType == CursorType::ITEM ||
                        s_cursorType == CursorType::GUILDBANK ||
                        s_cursorType == CursorType::AMMO) ? 1 : 0);
    return 1;
}

static int lua_CursorHasSpell(lua_State* L) {
    luaPushOneOrNil(L, s_cursorType == CursorType::SPELL ? 1 : 0);
    return 1;
}

// CursorHasMoney() (0x005151c0) / CursorHasMacro() (0x00515180): the
// cursor's type is 2 / 8. 1 or nil.
static int lua_CursorHasMoney(lua_State* L) {
    // Not the guild bank's, which is type 0xc.
    if (s_cursorType == CursorType::MONEY && !s_cursorMoneyGuildBank) lua_pushnumber(L, 1); else lua_pushnil(L);
    return 1;
}
static int lua_CursorHasMacro(lua_State* L) {
    if (s_cursorType == CursorType::MACRO) lua_pushnumber(L, 1); else lua_pushnil(L);
    return 1;
}

// PickupAction(slot) - picks up an action from the action bar
/// What of the cursor an action bar takes (0x005abe70), named as the slots
/// name theirs.
static game::action_drop::Action heldAction() {
    using game::action_drop::Kind;
    switch (s_cursorType) {
        case CursorType::SPELL: return {s_cursorId != 0 ? Kind::Spell : Kind::None, s_cursorId};
        case CursorType::ITEM: return {s_cursorId != 0 ? Kind::Item : Kind::None, s_cursorId};
        case CursorType::MACRO: return {s_cursorId != 0 ? Kind::Macro : Kind::None, s_cursorId};
        case CursorType::EQUIPMENT_SET: return {Kind::EquipmentSet, s_cursorId};
        default: return {};
    }
}

static game::action_drop::Action slotAction(const game::ActionBarSlot& slot) {
    using game::action_drop::Kind;
    switch (slot.type) {
        case game::ActionBarSlot::SPELL: return {slot.id != 0 ? Kind::Spell : Kind::None, slot.id};
        case game::ActionBarSlot::ITEM: return {slot.id != 0 ? Kind::Item : Kind::None, slot.id};
        case game::ActionBarSlot::MACRO: return {slot.id != 0 ? Kind::Macro : Kind::None, slot.id};
        case game::ActionBarSlot::EQUIPMENT_SET: return {Kind::EquipmentSet, slot.id};
        default: return {};
    }
}

/// Whether the slot's macro or equipment set still exists (0x005a7a40,
/// 0x005ae4f0); a spell and an item always do.
static bool slotActionThere(game::GameHandler* gh, const game::action_drop::Action& action) {
    using game::action_drop::Kind;
    switch (action.kind) {
        case Kind::Macro: return gh->macroExists(action.id);
        case Kind::EquipmentSet: return equipmentSetById(gh, action.id) != nullptr;
        default: return true;
    }
}

/// What a slot held, onto the cursor (0x00520960, 0x00520d30, 0x00520be0,
/// 0x00520dc0); a macro or a set that is gone leaves it empty.
static void pickupSlotAction(lua_State* L, game::GameHandler* gh, int slot,
                             const game::action_drop::Action& action) {
    using game::action_drop::Kind;
    if (action.kind == Kind::None || !slotActionThere(gh, action)) {
        clearCursorItem(L);
        return;
    }
    if (action.kind == Kind::EquipmentSet) {
        pickupEquipmentSet(L, gh, action.id);
        return;
    }
    // A bag item held is put down first (the client's ClearCursor before the
    // pickup), and its slot unlocked.
    releaseHeldItemLock(L);
    setCursorType(L, action.kind == Kind::Spell  ? CursorType::SPELL
                     : action.kind == Kind::Item ? CursorType::ITEM
                                                 : CursorType::MACRO);
    s_cursorId = action.id;
    s_cursorSlot = slot + 1;
    // Which button, not which slot of which bag - a fourth numbering, and
    // the reason the source has to say so. An item action carries a real
    // itemId, so without this the cursor was indistinguishable from one
    // lifted off the paperdoll and the button number was spent as an
    // equipment slot. See kCursorNoSource.
    s_cursorBag = game::slots::kCursorNoSource;
    // The shared cursor as well, which is a separate record of the same
    // thing and would otherwise still be naming wherever the *previous*
    // pickup came from: clicking a button while carrying a bag item swaps
    // the two, and the bag slot it left behind stayed on this cursor as
    // the source PutItemInBag would have moved from.
    cursorItemSlot() = {};
    // And on the pointer, or the drag reads as not having started.
    if (action.kind == Kind::Spell) {
        wowee::ui::frameXmlSetCursorItem(gh->getShownSpellIcon(action.id));
    } else if (action.kind == Kind::Item) {
        const auto* info = gh->getItemInfo(action.id);
        wowee::ui::frameXmlSetCursorItem(info ? gh->getItemIconPath(info->displayInfoId) : std::string());
    } else {
        wowee::ui::frameXmlSetCursorItem(macroTexture(L, gh, action.id));
    }
}

/// What the cursor holds into an action slot, 0-based (0x005ab120). The taint
/// check (kind 0xe) refused puts the cursor down.
static void dropOnAction(lua_State* L, game::GameHandler* gh, int slot) {
    using game::action_drop::Kind;
    using game::action_drop::Result;
    const auto& bar = gh->getActionBar();
    if (slot < 0 || slot >= static_cast<int>(bar.size())) return;
    if (!taint::allowed(L, 0xe)) {
        clearCursorItem(L);
        return;
    }
    const auto held = heldAction();
    const auto inSlot = slotAction(bar[static_cast<size_t>(slot)]);
    game::action_drop::Facts facts;
    facts.slotActionThere = slotActionThere(gh, inSlot);
    if (held.kind == Kind::Spell) {
        gh->loadSpellNameCache();
        const auto& cache = gh->spellNameCacheRef();
        if (const auto it = cache.find(held.id); it != cache.end()) {
            facts.spellKnown = true;
            facts.spellPassive = gh->isSpellPassive(held.id);
            facts.spellTotemCategories[0] = it->second.totemCategories[0];
            facts.spellTotemCategories[1] = it->second.totemCategories[1];
        }
    } else if (held.kind == Kind::Item) {
        if (const auto* info = gh->getItemInfo(held.id)) {
            facts.itemKnown = true;
            facts.itemInventoryType = info->inventoryType;
            for (const auto& spell : info->spells)
                if (spell.spellId != 0 && spell.spellTrigger == 0) facts.itemUseSpell = true;
        }
    }
    switch (game::action_drop::drop(slot, held, inSlot, facts)) {
        case Result::Keep:
            return;
        case Result::PutDown:
            clearCursorItem(L);
            return;
        case Result::PassiveSpell:
            gh->addUIError(game::interfaceString("ERR_PASSIVE_ABILITY", "You can't put a passive ability in the action bar."));
            return;
        case Result::WrongTotem: {
            const std::string& name = gh->getTotemCategoryName(game::totem_bar::slotCategory(slot));
            gh->addUIError(game::interfaceFormat("ERR_MULTI_CAST_ACTION_TOTEM_S", "Requires %s", {name}));
            return;
        }
        case Result::Place:
            break;
    }
    // The slot's action comes up before the held one is written over it.
    pickupSlotAction(L, gh, slot, inSlot);
    const auto type = held.kind == Kind::Spell   ? game::ActionBarSlot::SPELL
                      : held.kind == Kind::Item  ? game::ActionBarSlot::ITEM
                      : held.kind == Kind::Macro ? game::ActionBarSlot::MACRO
                                                 : game::ActionBarSlot::EQUIPMENT_SET;
    gh->setActionBarSlot(slot, type, held.id);
}

/// PickupAction(slot) (0x005ac090 -> 0x005abe70): the slot's action onto the
/// cursor and the slot left empty, or - with something a bar takes held - what
/// is held into the slot (dropOnAction). Not the bonus bar's slots.
static int lua_PickupAction(lua_State* L) {
    // 0x005ac090
    if (!lua_isnumber(L, 1))
        return luaL_error(L, "Usage: PickupAction(slot)");
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    int slot = static_cast<int>(luaL_checknumber(L, 1));
    // CGActionBar::PickupAction asks the taint check (0x005abe70, kind 0xe):
    // the bar is not rearranged by insecure code in combat lockdown.
    if (!taint::allowed(L, 0xe)) return 0;
    if (!game::action_drop::slotTakesDrops(slot - 1)) return 0;
    if (heldAction().kind != game::action_drop::Kind::None) {
        dropOnAction(L, gh, slot - 1);
        return 0;
    }
    const auto inSlot = slotAction(gh->getActionBar()[static_cast<size_t>(slot - 1)]);
    if (inSlot.kind == game::action_drop::Kind::None) return 0;
    pickupSlotAction(L, gh, slot - 1, inSlot);
    // The slot empties (0x005aaa90), which is the event that redraws its
    // button.
    gh->setActionBarSlot(slot - 1, game::ActionBarSlot::EMPTY, 0);
    return 0;
}

// PlaceAction(slot) (0x005ab840): what is held into the slot, with nothing a
// bar takes held nothing - and not into the bonus bar's slots. It is what an
// action button's OnReceiveDrag calls.
static int lua_PlaceAction(lua_State* L) {
    if (!lua_isnumber(L, 1))
        return luaL_error(L, "Usage: PlaceAction(slot)");
    auto* gh = getGameHandler(L);
    const int slot = static_cast<int>(lua_tonumber(L, 1)) - 1;
    if (!gh || !game::action_drop::slotTakesDrops(slot)) return 0;
    if (heldAction().kind == game::action_drop::Kind::None) return 0;
    dropOnAction(L, gh, slot);
    return 0;
}

// PickupSpell(bookSlot, bookType) - picks up a spell from the spellbook
static int lua_PickupSpell(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    if (!taint::allowed(L, 0xe)) return 0;   // 0x0053baf0
    // Through the shared resolver, so the book is read as well as the slot:
    // dragging a pet spell out of the book picked up whichever of the player's
    // spells sat at that index.
    const SpellArgs args = spellArgs(L, gh);
    if (!args.named) return 0;
    const uint32_t picked = args.spell;
    // The cursor is put down first, whatever the slot holds (0x00519280(1,1)
    // before anything else). The same spell already held is the drop, with
    // the book's own sound after the cursor's; a different one held is only
    // put down; nothing held picks this one up.
    const uint32_t held = s_cursorType == CursorType::SPELL ? s_cursorId : 0;
    clearCursorItem(L);
    if (picked != 0 && picked == held) {
        spellBookIconSound(L, false);
        return 0;
    }
    if (picked == 0 || held != 0) return 0;
    // Out of the pet's book the cursor holds the pet's action for the spell,
    // its entry in the pet's spell list (0x005d3410 -> 0x00520a80): the spell,
    // type 1, and the autocast bits SMSG_PET_SPELLS gave it.
    if (args.pet) {
        const uint32_t state = 0x01u | (gh->isPetSpellAutocastable(picked) ? 0x80u : 0u) |
                               (gh->isPetSpellAutocast(picked) ? 0x40u : 0u);
        setCursorType(L, CursorType::PET_ACTION);
        s_cursorId = (picked & 0x00ffffffu) | (state << 24);
        wowee::ui::frameXmlSetCursorItem(gh->getSpellIconPath(picked));
        spellBookIconSound(L, true);
        return 0;
    }
    setCursorType(L, CursorType::SPELL);
    s_cursorId = picked;
    // On the pointer as well as in the state, the way every other pickup here
    // does it. Dragging a spell out of the book carried nothing visible, so
    // the drag read as not having started.
    wowee::ui::frameXmlSetCursorItem(gh->getShownSpellIcon(s_cursorId));
    spellBookIconSound(L, true);
    return 0;
}

// PlaceGlyphInSocket(socket) (0x005b75a0) - the glyph the pending spell
// applies put in that socket (0x0080c3e0), and the glyph item used with it:
// 1 when it went, nil when it did not; nothing for a socket outside the six.
// A glyph is not dragged in - using it from a bag holds its spell until a
// socket is clicked.
static int lua_PlaceGlyphInSocket(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: PlaceGlyphInSocket(index)");
    auto* gh = getGameHandler(L);
    const int socket = static_cast<int>(std::lround(lua_tonumber(L, 1)));
    if (!gh || socket < 1 || socket > game::GameHandler::MAX_GLYPH_SLOTS) return 0;
    if (gh->placePendingGlyph(static_cast<uint32_t>(socket - 1))) lua_pushnumber(L, 1);
    else lua_pushnil(L);
    return 1;
}

// PickupGuildBankItem(tab, slot) - both halves of a guild bank drag.
//
// The frame calls this from OnDragStart and from OnReceiveDrag, so one function
// picks up and puts down, the way PickupContainerItem does for bags. It was a
// no-op, so nothing could be moved into or out of the guild bank at all -
// while the packet builder for the move sat verified against the server, and
// AutoStoreGuildBankItem beside it has been using half of it for right-clicks.
//
// The tab and slot are FrameXML's, counted from one; the wire counts from zero,
// which is the shift AutoStoreGuildBankItem already applies.
static int lua_PickupGuildBankItem(lua_State* L) {
    // 0x005a6200: both numbers or the usage line, rounded; tab 1..6, slot
    // 1..98 (as bytes less one) or nothing.
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
        return luaL_error(L, "Usage: PickupGuildBankItem(tab, slot)");
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const uint8_t tab0 = static_cast<uint8_t>(static_cast<uint8_t>(std::lround(lua_tonumber(L, 1))) - 1u);
    const uint8_t slot0 = static_cast<uint8_t>(static_cast<uint8_t>(std::lround(lua_tonumber(L, 2))) - 1u);
    if (tab0 >= 6 || slot0 >= 98) return 0;
    const int tab = tab0 + 1, slot = slot0 + 1;

    if (droppedItemFromNowhere(L)) return 0;

    // Carrying a bag item, so this is the deposit (0x005a50c0).
    uint8_t srcBag = 0, srcSlot = 0;
    if (cursorWireSlot(srcBag, srcSlot)) {
        // Refused, the item stays on the cursor (0x005a50c0 returns first);
        // sent, the cursor is let go with the bag item's lock (0x00519280(1, 1),
        // case 1 -> 0x00513770): the slot is not left grey (T432).
        // The cursor's part of the stack goes with it (T536: 0x005a50c0
        // writes the split for an empty bank slot).
        if (gh->guildBankDepositItem(tab0, slot0, srcBag, srcSlot, s_cursorSplit)) clearCursorItem(L);
        return 0;
    }
    // Carrying a bank item already: a move inside the bank (0x005a5410) -
    // the cursor's entry, its tab and slot and the split it carries.
    if (s_cursorType == CursorType::GUILDBANK) {
        auto* inv = gh->getInventoryHandler();
        if (!inv) return 0;
        using Move = game::InventoryHandler::GuildBankMove;
        const Move m = inv->guildBankMoveItem(tab0, slot0, s_cursorId,
                                              static_cast<uint8_t>(s_cursorBag - 1),
                                              static_cast<uint8_t>(s_cursorSlot - 1), s_cursorSplit);
        if (m == Move::Sent) {
            // The cursor let go with its slot (0x00519280(1, 1)), then
            // GUILDBANKBAGSLOTS_CHANGED (0x21a).
            setCursorType(L, CursorType::NONE);
            gh->fireAddonEvent("GUILDBANKBAGSLOTS_CHANGED", {});
        } else if (m == Move::Dropped) {
            setCursorType(L, CursorType::NONE);
        }
        return 0;
    }

    // Otherwise pick the slot up, if there is anything in it - out of that
    // tab's own slots (0x005a4c10), not the open tab's.
    const auto* it = gh->getGuildBankData().slotAt(tab0, slot0);
    if (!it) return 0;
    const uint32_t entry = it->itemEntry;
    // A spell waiting for a target is put down first (0x007fd620 ->
    // 0x00809a60). (12340 then needs the item's Item.dbc row, 0x0065c290,
    // for the cursor's display - every item has one.)
    stopSpellTargetingFor(gh);
    setCursorType(L, CursorType::GUILDBANK);
    s_cursorId = entry;
    cursorItemPickedUp(L, entry);
    s_cursorBag = tab;
    s_cursorSlot = slot;
    s_cursorSplit = 0;   // the whole stack, unless SplitGuildBankItem says otherwise
    const auto* info = gh->getItemInfo(entry);
    wowee::ui::frameXmlSetCursorItem(
        info ? gh->getItemIconPath(info->displayInfoId) : std::string());
    // The slot is locked while its item is held (0x005137d0).
    guildBankCursorSlot() = {tab, slot};
    gh->fireAddonEvent("GUILDBANK_ITEM_LOCK_CHANGED", {});
    return 0;
}

// SplitGuildBankItem(tab, slot, amount) - take part of a stack.
//
// The stack split dialog calls this instead of PickupGuildBankItem when the
// player asks for fewer than all of them. It is the same pickup with a number
// attached: the wire carries the split on the *withdrawal* rather than on the
// pickup, so the amount rides on the cursor until the drop says where it goes.
static int lua_SplitGuildBankItem(lua_State* L) {
    // 0x005a6600
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2) || !lua_isnumber(L, 3))
        return luaL_error(L, "Usage: SplitGuildBankItem(tab, slot, amount)");
    const int amount = static_cast<int>(luaL_optnumber(L, 3, 0));
    // The player in control or on a taxi (0x00bcfb8c or UNIT_FIELD_FLAGS
    // 0x100000), or nothing is split.
    if (auto* gh = getGameHandler(L); !gh) {
        return 0;
    } else if (!gh->playerHandsFree()) {
        LOG_WARNING("SplitGuildBankItem: the player has no control of itself - nothing done (0x005a6600)");
        return 0;
    }
    lua_settop(L, 2);
    lua_PickupGuildBankItem(L);
    if (s_cursorType == CursorType::GUILDBANK && amount > 0)
        s_cursorSplit = static_cast<uint32_t>(amount);
    return 0;
}

// PickupCompanion(mode, index) - drag a mount or a critter to the bar.
//
// Registered here rather than beside the other companion calls because the
// cursor lives in this file, and because that is what this is: a pickup.
//
// A companion is summoned by a spell, and this client's action bar holds
// spells, so the cursor carries the summon rather than a companion of its own
// kind. What lands on the bar is the same icon casting the same thing; the
// difference is invisible to everyone but the tooltip, which names the spell.
// Modelling a fourth action type to say "companion" would change nothing a
// player can see.
static int lua_PickupCompanion(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    // 0x0053c310: the type and a non-zero index, rounded, or the usage line.
    const int type = companionTypeArg(L, 1);
    const long idx = companionIndexArg(L, 2);
    if (type < 0 || idx == 0) return luaL_error(L, "Usage: PickupCompanion(type, index)");
    if (!taint::allowed(L, 0xe)) return 0;   // 0x0053bbc0
    const int index = static_cast<int>(idx);
    if (index < 1) return 0;
    const auto& list = gh->getCompanions(type == 1);
    if (index > static_cast<int>(list.size())) return 0;
    const uint32_t spellId = list[static_cast<size_t>(index) - 1].spellId;
    // As PickupSpell: put down, then the same summon held is the drop and an
    // empty cursor the pickup, each with the book's sound (0x0053bbc0).
    const uint32_t held = s_cursorType == CursorType::SPELL ? s_cursorId : 0;
    clearCursorItem(L);
    if (spellId == held) {
        if (spellId != 0) spellBookIconSound(L, false);
        return 0;
    }
    if (held != 0 || spellId == 0) return 0;
    setCursorType(L, CursorType::SPELL);
    s_cursorId = spellId;
    wowee::ui::frameXmlSetCursorItem(gh->getSpellIconPath(spellId));
    spellBookIconSound(L, true);
    return 0;
}

// PickupSpellBookItem(bookSlot, bookType) - alias for PickupSpell
static int lua_PickupSpellBookItem(lua_State* L) {
    return lua_PickupSpell(L);
}

// PickupContainerItem(bag, slot) - picks up an item from a bag

/// Where the item on the cursor lives, in the numbering the server uses.
///
/// The server addresses one flat space: equipment is slots 0 to 22, the
/// backpack follows at 23, and a bag's contents are addressed by that bag's own
/// equipment slot together with an index inside it. FrameXML counts bags 0 to 4
/// with 1-based slots instead, so the two have to be translated - the same
/// translation this client's own bag window does before sending a swap.
static bool cursorWireSlot(uint8_t& bag, uint8_t& slot) {
    if (s_cursorType != CursorType::ITEM) return false;
    // Nowhere to move it from. This used to fall into the equipped branch
    // below, because everything negative was the paperdoll - see
    // kCursorNoSource for what that cost.
    if (!game::slots::cursorSourceIsInventory(s_cursorBag)) return false;

    // Minus one is two different places. The paperdoll picks an item up with
    // it, and the interface numbers the bank's own slots BANK_CONTAINER, which
    // is also minus one - so an item lifted out of the bank read as a worn one,
    // and the move that followed named an equipment slot: bank slot five went
    // out as equipment slot four. The flag the cursor already carries is the
    // only thing that tells the two apart, and it was not being read.
    if (cursorItemSlot().equipped) {
        bag = 0xFF;
        slot = static_cast<uint8_t>(s_cursorSlot - 1);
        return true;
    }
    // Everything else through the shared pair, which knows the backpack, the
    // keyring, the bank, its bags and the worn bags. Written out here it knew
    // three of them.
    bag = containerWireBag(s_cursorBag);
    slot = containerWireSlot(s_cursorBag, s_cursorSlot);
    return true;
}

/// An item's lock changing, as 12340 says it (0x00706fe0 / 0x00707020 ->
/// 0x0060bfe0): ITEM_LOCK_CHANGED, then ITEM_LOCKED or ITEM_UNLOCKED, both
/// with the same place - a worn slot alone, else container and slot. The
/// GameUI wrappers around both (0x00513740 / 0x00513770) then rewrite the
/// action bars' usability at once (0x005aa470): ACTIONBAR_UPDATE_USABLE
/// right after, when a slot's answer moved with the lock.
static void announceItemLock(lua_State* L, const CursorItemSlot& at, bool locked) {
    auto* gh = getGameHandler(L);
    if (!gh || at.slot <= 0) return;
    std::vector<std::string> args;
    if (at.equipped) args = {std::to_string(at.slot)};
    else args = {std::to_string(at.bag), std::to_string(at.slot)};
    gh->fireAddonEvent("ITEM_LOCK_CHANGED", args);
    gh->fireAddonEvent(locked ? "ITEM_LOCKED" : "ITEM_UNLOCKED", args);
    if (gh->isInWorld() && rescanActionUsability(L)) gh->fireAddonEvent("ACTIONBAR_UPDATE_USABLE", {});
}

/// The held item a move just went out for (heldItemSent), or 0.
static uint64_t s_heldItemSent = 0;

/// The item on the cursor put down: its slot is free again (ClearCursor
/// 0x00519280 case 1 -> 0x00513770 -> 0x00707020), announced before the
/// cursor's own CURSOR_UPDATE, with the cursor no longer naming the slot.
static void releaseHeldItemLock(lua_State* L) {
    const CursorItemSlot held = cursorItemSlot();
    const uint64_t sent = std::exchange(s_heldItemSent, 0);
    if (s_cursorType != CursorType::ITEM || held.slot <= 0) return;
    cursorItemSlot() = {};
    s_cursorSlot = 0;
    s_cursorBag = -1;
    // Put down after a move went out: 12340 drops the cursor without the
    // unlock (0x006df890 -> ClearCursor(0, 1)) - the item stays locked, now
    // as one waiting for the realm, and nothing is announced.
    auto* gh = getGameHandler(L);
    if (const auto* inv = gh ? gh->getInventoryHandler() : nullptr; inv && inv->itemAwaitsRealm(sent)) {
        lua_getfield(L, LUA_REGISTRYINDEX, "wowee_lua_engine");
        auto* engine = static_cast<LuaEngine*>(lua_touserdata(L, -1));
        lua_pop(L, 1);
        if (engine) engine->adoptItemLock(sent);
        return;
    }
    announceItemLock(L, held, false);
}

/// A move of the held item went out (0x006df890's send): unless it was
/// parked for EQUIP_BIND_CONFIRM, the item waits for the realm's answer
/// locked, and the cursor's put-down does not unlock it.
static void heldItemSent(lua_State* L, uint64_t guid, size_t parkedBefore) {
    if (guid == 0 || parkedEquipMoves(L) > parkedBefore) return;
    auto* gh = getGameHandler(L);
    auto* inv = gh ? gh->getInventoryHandler() : nullptr;
    // Nothing went out without a realm to send it to.
    if (!inv || !gh->isInWorld()) return;
    inv->lockItemUntilRealmAnswers(guid);
    s_heldItemSent = guid;
}

/// The item at a wire bag and slot, for heldItemSent.
static uint64_t itemAtWire(lua_State* L, uint8_t bag, uint8_t slot) {
    auto* gh = getGameHandler(L);
    const auto* inv = gh ? gh->getInventoryHandler() : nullptr;
    return inv ? inv->itemGuidAtWire(bag, slot) : 0;
}

/// Put the cursor down.
static void clearCursorItem(lua_State* L) {
    // 0x00519280 ends gift wrapping too (0x006cef80).
    if (auto* gh = getGameHandler(L)) gh->cancelWrapping();
    releaseHeldItemLock(L);
    // Coins put back are told to their purse inside the switch, before the
    // CURSOR_UPDATE at its tail (0x00519280 cases 2 and 0xc with (.., 1)).
    const bool heldMoney = s_cursorType == CursorType::MONEY && s_cursorMoney != 0;
    const bool heldGuildBankMoney = heldMoney && s_cursorMoneyGuildBank;
    s_cursorMoney = 0;
    s_cursorSplit = 0;
    if (heldMoney) fireCursorMoneyEvent(L, heldGuildBankMoney);
    setCursorType(L, CursorType::NONE);
    s_cursorId = 0;
    s_cursorSlot = 0;
    s_cursorBag = -1;
    wowee::ui::frameXmlSetCursorItem(std::string());
    cursorItemSlot() = {};
}

/// PickupPetAction(slot): the pet bar's drag and drop. Reached by
/// shift-clicking a pet button, dragging one and dropping on one.
/// A pet action dropped on a pet bar slot (0x005d6020): put there, and what
/// the slot held comes up onto the cursor instead.
static void placeHeldPetAction(lua_State* L, game::GameHandler* gh, int slot, uint32_t held) {
    const uint32_t displaced = gh->placePetAction(slot, held);
    if ((displaced & 0x00ffffffu) != 0) {
        setCursorType(L, CursorType::PET_ACTION);
        s_cursorId = displaced;
        if (((displaced >> 24) & 0x3fu) == 1)
            wowee::ui::frameXmlSetCursorItem(gh->getSpellIconPath(displaced & 0x00ffffffu));
    }
}

/// CastPetAction(index, unit) (0x005d67b0). A pet action held on the cursor
/// is dropped on the slot, as on a click while dragging; otherwise the slot
/// is used and the bar's GAMEABILITYACTIVATE plays.
static int lua_CastPetAction(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: CastPetAction(index, target)");
    const int slot = static_cast<int>(std::lround(lua_tonumber(L, 1))) - 1;
    if (slot < 0 || slot > 10) return luaL_error(L, "Invalid slot in CastPetAction");
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const uint32_t held =
        gh->petBarEditable() && s_cursorType == CursorType::PET_ACTION ? s_cursorId : 0;
    if (gh->petBarEditable()) clearCursorItem(L);
    if (held != 0) {
        placeHeldPetAction(L, gh, slot, held);
    } else if (gh->hasPet() && slot < game::GameHandler::PET_ACTION_BAR_SLOTS && petUnitArgResolves(L, gh, 2)) {
        castPetSlot(L, gh, gh->getPetActionSlot(slot), 2);
        if (auto* sfx = cursorSounds(L)) sfx->playByName("GAMEABILITYACTIVATE");
    }
    return 0;
}

static int lua_PickupPetAction(lua_State* L) {
    // 0x005d65c0, slots counted from 1, the index rounded.
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: PickupPetAction(index)");
    const int slot = static_cast<int>(std::nearbyint(lua_tonumber(L, 1))) - 1;
    if (slot < 0 || slot > 10) return luaL_error(L, "Invalid slot in PickupPetAction");
    if (!taint::allowed(L, 0xe)) return 0;
    auto* gh = getGameHandler(L);
    if (!gh || !gh->petBarEditable()) return 0;
    // What the cursor held, before it is put down (0xbd07e4).
    const uint32_t held = s_cursorType == CursorType::PET_ACTION ? s_cursorId : 0;
    clearCursorItem(L);
    if (held != 0) {
        // Put on the slot; what the slot held comes up instead (0x005d6020).
        placeHeldPetAction(L, gh, slot, held);
        return 0;
    }
    // Taken up (0x00520a80); a spell is taken off the bar (0x005d64a0),
    // a command or reaction stays where it is.
    const uint32_t action = slot < game::GameHandler::PET_ACTION_BAR_SLOTS ? gh->getPetActionSlot(slot) : 0;
    if (action == 0) return 0;
    setCursorType(L, CursorType::PET_ACTION);
    s_cursorId = action;
    if (((action >> 24) & 0x3fu) == 1) {
        wowee::ui::frameXmlSetCursorItem(gh->getSpellIconPath(action & 0x00ffffffu));
        gh->clearPetActionSlot(slot);
    }
    return 0;
}

static bool droppedItemFromNowhere(lua_State* L) {
    if (s_cursorType != CursorType::ITEM) return false;
    if (game::slots::cursorSourceIsInventory(s_cursorBag)) return false;
    clearCursorItem(L);
    return true;
}

void pickupMerchantItem(lua_State* L, int index) {
    // Index zero is not a pickup at all: it means "put what the cursor is
    // holding into the merchant's sell slot", which is how 3.3.5 sells from a
    // bag. ContainerFrameItemButton_OnClick picks the item up and calls this
    // with no argument, and luaL_optnumber turns that into the zero below.
    //
    // This returned here, so a right-click at a vendor lifted the item onto
    // the cursor, asked to sell it, was answered with nothing, and left it
    // stuck to the pointer. ShowContainerSellCursor beside this is the other
    // half of the same path and is a no-op for a reason - it only changes the
    // cursor art - which is what made this one look deliberate too.
    //
    // 0x005853a0 asks what the hand holds before it looks at the index: an
    // item held is sold to the open merchant (0x006d2d40) and the cursor put
    // down, whatever index came - which is what a drop on the item list does,
    // MerchantItemButton_OnReceiveDrag -> MerchantItemButton_OnClick ->
    // PickupMerchantItem(n). Taking item n up instead returned the held item
    // to its bag unsold (T353).
    if (index < 1 || s_cursorType == CursorType::ITEM) {
        if (s_cursorType == CursorType::ITEM) {
            soldHeldItem(L);
            return;
        }
        // No index and no item: the cursor put down (0x00519280(1, 1)).
        clearCursorItem(L);
        return;
    }
    // Not one of the merchant's items, or the one already held: put down.
    auto* merchant = getGameHandler(L);
    const int listed = merchant ? static_cast<int>(merchant->getVendorItems().items.size()) : 0;
    if (index > listed || (s_cursorType == CursorType::MERCHANT && s_cursorId == static_cast<uint32_t>(index))) {
        clearCursorItem(L);
        return;
    }
    setCursorType(L, CursorType::MERCHANT);
    s_cursorId = static_cast<uint32_t>(index);
    s_cursorSlot = 0;
    s_cursorBag = -1;
    // Show it on the pointer, as a bag pickup does. Without this the cursor
    // holds something invisible and the click reads as having done nothing.
    if (auto* gh = getGameHandler(L)) {
        const auto& items = gh->getVendorItems().items;
        if (index <= static_cast<int>(items.size())) {
            ui::frameXmlSetCursorItem(
                gh->getItemIconPath(items[index - 1].displayInfoId));
            // Its pick-up sound, by the display the vendor list names
            // (0x00522fb0).
            s_cursorItemDisplay = items[index - 1].displayInfoId;
            if (auto* sfx = cursorSounds(L); sfx && s_cursorItemDisplay != 0)
                sfx->playItemSound(s_cursorItemDisplay, 0);
        }
    }
}

/// Sell whatever the cursor is holding, and put it down either way.
///
/// Bags and the backpack only. An item on the paperdoll can be dragged to a
/// merchant in the real client, but the two sell verbs here are the ones that
/// keep the buyback list, and neither knows an equipment slot - inventing a
/// third path for a case a right-click in a bag cannot reach would be guessing
/// at the bookkeeping rather than restoring behaviour.
static void soldHeldItem(lua_State* L) {
    // A merchant item on the cursor was never taken out of anything, so there
    // is nothing to sell and nothing to put back.
    if (s_cursorType == CursorType::MERCHANT) { clearCursorItem(L); return; }
    if (s_cursorType != CursorType::ITEM) return;
    auto* gh = getGameHandler(L);
    if (!gh) return;
    if (!game::slots::cursorSourceIsInventory(s_cursorBag)) return;

    if (s_cursorBag == 0) {
        gh->sellItemBySlot(s_cursorSlot - 1);
    } else if (s_cursorBag > 0) {
        gh->sellItemInBag(s_cursorBag - 1, s_cursorSlot - 1);
    } else {
        return;   // worn, and held rather than dropped on the floor
    }
    clearCursorItem(L);
}

/// Put the item in a bag slot on the cursor, with everything that goes with it:
/// the icon, the greyed slot, and the record of where it came from.
///
/// Split out of lua_PickupContainerItem so PickupItem can reach it. Writing the
/// cursor twice is how one of them would come to set the icon and the other not.
static void pickupFromContainerSlot(lua_State* L, game::GameHandler* gh,
                                    int bag, int slot) {
    const auto& inv = gh->getInventory();
    // Every container this numbering reaches, not the backpack and the four
    // worn bags alone: the bank's own slots are container -1 and its bags are
    // 5 through 11, and bankframe.lua picks an item up with
    // PickupContainerItem(BANK_CONTAINER, self:GetID()). Missing them, the bank
    // answered "nothing there to pick up" for every square that had something
    // in it.
    const game::ItemSlot* itemSlot = containerItemSlot(inv, bag, slot);
    if (itemSlot && !itemSlot->empty()) {
        setCursorType(L, CursorType::ITEM);
        s_cursorId = itemSlot->item.itemId;
        cursorItemPickedUp(L, itemSlot->item.itemId, itemSlot->item.wrapped);
        s_cursorBag = bag;
        s_cursorSlot = slot;
        uint32_t displayId = itemSlot->item.displayInfoId;
        if (displayId == 0) {
            if (const auto* info = gh->getItemInfo(itemSlot->item.itemId)) {
                displayId = info->displayInfoId;
            }
        }
        wowee::ui::frameXmlSetCursorItem(
            displayId ? gh->getItemIconPath(displayId) : std::string());
        cursorItemSlot() = {bag, slot, false};
        // The slot draws greyed while its item is on the cursor, which is how a
        // bag shows that something has been picked up out of it.
        announceItemLock(L, cursorItemSlot(), true);
        LOG_WARNING("FrameXML pickup: bag ", bag, " slot ", slot,
                    " item ", itemSlot->item.itemId);
    } else {
        LOG_WARNING("FrameXML pickup: bag ", bag, " slot ", slot,
                    " - nothing there to pick up");
    }
}

void pickupSplitFromContainer(lua_State* L, game::GameHandler* gh,
                              int bag, int slot, int count) {
    pickupFromContainerSlot(L, gh, bag, slot);
    // Only if the pickup took: an empty slot leaves the cursor alone, and an
    // amount left on it would ride along with whatever is picked up next.
    if (s_cursorType == CursorType::ITEM && count > 0) {
        s_cursorSplit = static_cast<uint32_t>(count);
    }
}

uint32_t cursorSplitCount() { return s_cursorType == CursorType::ITEM ? s_cursorSplit : 0u; }

int cursorMerchantIndex() { return s_cursorType == CursorType::MERCHANT ? static_cast<int>(s_cursorId) : 0; }


/// PickupItem(id | "name" | link) - put an item on the cursor by naming it
/// rather than by pointing at a slot.
///
/// A macro's own way to pick something up, and the 'item' branch of
/// securehandlers.lua's cursor dispatcher - every other branch there was bound
/// and this one raised.
///
/// The first matching slot wins. WoW picks the first too, and a stack split
/// across two bags is one item as far as this is concerned.
static int lua_ReturnNothing2(lua_State* L) { (void)L; return 0; }

static int lua_PickupItem(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;

    uint32_t wantId = 0;
    std::string wantName;
    if (lua_isnumber(L, 1)) {
        wantId = static_cast<uint32_t>(lua_tonumber(L, 1));
    } else if (const char* text = lua_tostring(L, 1)) {
        // A link carries the id in it - "|Hitem:6948:0:..." - and is what a
        // shift-click puts in a macro, so it is the common case rather than
        // the exotic one.
        const std::string str(text);
        const size_t at = str.find("Hitem:");
        if (at != std::string::npos) {
            wantId = static_cast<uint32_t>(std::strtoul(str.c_str() + at + 6, nullptr, 10));
        } else {
            wantName = str;
        }
    }
    if (wantId == 0 && wantName.empty()) return 0;

    auto matches = [&](const game::ItemSlot& s) {
        if (s.empty()) return false;
        if (wantId != 0) return s.item.itemId == wantId;
        return s.item.name == wantName;
    };

    const auto& inv = gh->getInventory();
    for (int i = 0; i < inv.getBackpackSize(); ++i) {
        if (matches(inv.getBackpackSlot(i))) {
            pickupFromContainerSlot(L, gh, 0, i + 1);
            return 0;
        }
    }
    for (int b = 0; b < game::Inventory::NUM_BAG_SLOTS; ++b) {
        for (int sl = 0; sl < inv.getBagSize(b); ++sl) {
            if (matches(inv.getBagSlot(b, sl))) {
                pickupFromContainerSlot(L, gh, b + 1, sl + 1);
                return 0;
            }
        }
    }
    return 0;
}

static int lua_PickupContainerItem(lua_State* L) {
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2)) return luaL_error(L, "Usage: PickupContainerItem(index, slot)");   // 0x005d7ff0
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    // Without the player, or out of control of it off a taxi (feared,
    // charmed), the click does nothing at all (0x005d7ff0: 0x00bcfb8c or
    // UNIT_FIELD_FLAGS 0x100000) - before the wrap, the repair, the buy.
    if (!gh->playerHandsFree()) {
        LOG_WARNING("PickupContainerItem: the player has no control of itself - nothing done (0x005d7ff0)");
        return 0;
    }
    int bag = static_cast<int>(luaL_checknumber(L, 1));
    int slot = static_cast<int>(luaL_checknumber(L, 2));

    // Same as the paperdoll: a click while something is waiting for an item to
    // be applied to is that choice, not a pickup.
    if (completedItemTarget(L, containerSlotGuid(gh, bag, slot))) return 0;

    // With the repair cursor up, a click on an item is the repair. The real
    // client consumes the click in C for the same reason, which is why
    // containerframe.lua has no branch of its own for it.
    if (repairedHeldItem(gh, containerSlotGuid(gh, bag, slot))) return 0;

    // With wrapping paper taken up, the click wraps the item in this square
    // (0x005d7ff0 -> 0x006dcf20); a locked item (+0x394 bit 0x1) is not
    // wrapped and the paper stays taken up - nothing sent.
    if (s_cursorType == CursorType::NONE && gh->wrappingItem() && containerSlotGuid(gh, bag, slot) != 0) {
        if (!itemObjectLocked(gh, containerSlotGuid(gh, bag, slot))) {
            gh->wrapItemAt(containerWireBag(bag), containerWireSlot(bag, slot));
        }
        return 0;
    }

    // A bag click while the cursor holds a vendor's item is the purchase -
    // into this square (0x005d7ff0 -> 0x006d2ea0, CMSG_BUY_ITEM_IN_SLOT, one).
    if (s_cursorType == CursorType::MERCHANT) {
        const int index = static_cast<int>(s_cursorId);
        const auto& items = gh->getVendorItems().items;
        if (index >= 1 && index <= static_cast<int>(items.size())) {
            const auto& vi = items[static_cast<size_t>(index - 1)];
            gh->buyItemInSlot(gh->getVendorGuid(), vi.itemId, vi.slot,
                              containerWireBag(bag), containerWireSlot(bag, slot), 1);
        }
        clearCursorItem(L);
        return 0;
    }

    // Carrying something out of the guild bank, so this is the withdrawal.
    // The destination is this bag slot rather than the server's choice, which
    // is what dropping on a particular square means.
    if (s_cursorType == CursorType::GUILDBANK) {
        const uint8_t dstBag = containerWireBag(bag);
        const uint8_t dstSlot = containerWireSlot(bag, slot);
        gh->guildBankWithdrawItem(static_cast<uint8_t>(s_cursorBag - 1),
                                  static_cast<uint8_t>(s_cursorSlot - 1),
                                  dstBag, dstSlot, s_cursorSplit);
        setCursorType(L, CursorType::NONE);
        return 0;
    }

    // What lies in a window stays where it is, and nothing takes its place
    // (0x005d7ff0).
    if (itemLocked(gh, containerSlotGuid(gh, bag, slot))) return 0;

    // Carrying something the bags cannot take: the drag ends here and nothing
    // moves. Before cursorWireSlot, which would otherwise answer no and let
    // this fall through to the pickup below - putting the bag's own item on a
    // cursor that is already holding one.
    if (droppedItemFromNowhere(L)) return 0;

    // Already carrying something, so this is the drop rather than the pickup.
    // One function does both halves of a drag in WoW, and without this half a
    // dragged item was picked up and never put down anywhere.
    uint8_t srcBag = 0, srcSlot = 0;
    if (cursorWireSlot(srcBag, srcSlot)) {
        // Through the shared pair rather than written out here. This knew the
        // backpack and treated everything else as a worn bag, so a drop into
        // the bank - container -1 - asked wornBagContainer for container 17 and
        // sent the move to a container that is not one. Nothing in the bank
        // window could be dragged anywhere, including a bag sitting in it.
        const uint8_t dstBag = containerWireBag(bag);
        const uint8_t dstSlot = containerWireSlot(bag, slot);
        // At warning level because it is the outcome of a drag and happens
        // once per drop, and because the log carries nothing below warning -
        // which is why "did the move go out" could not be answered at all.
        LOG_WARNING("FrameXML drop: bag ", s_cursorBag, " slot ", s_cursorSlot,
                    " (wire ", (int)srcBag, "/", (int)srcSlot, ") -> bag ", bag,
                    " slot ", slot, " (wire ", (int)dstBag, "/", (int)dstSlot, ")");
        // Back where it came from: put it down rather than asking the server to
        // swap a slot with itself.
        //
        // The equipped flag counts here too, for the same reason it counts
        // above: a worn item on the cursor carries bag minus one, and so does
        // the bank, so dropping the helm on bank slot one read as putting it
        // back where it came from and quietly did nothing.
        if (s_cursorBag == bag && s_cursorSlot == slot && !cursorItemSlot().equipped) {
            clearCursorItem(L);   // announces the slot unlocked
            return 0;
        }

        // CGPlayer_C::SwapItems asks the taint check (0x006df890, kind 0x16):
        // insecure code moves nothing in combat lockdown.
        if (!taint::allowed(L, 0x16)) return 0;
        // A worn piece dropped on a bind-on-equip one in a bag equips that
        // one, and is parked for EQUIP_BIND: kept in the hand while the
        // question is open (dropCursorAfterMove, T352).
        const size_t parked = parkedEquipMoves(L);
        const uint64_t heldGuid = itemAtWire(L, srcBag, srcSlot);
        // Part of a stack moves as a split rather than a swap: a swap would
        // send the whole thing, which is not what was picked up.
        if (s_cursorSplit > 0) {
            gh->splitItemTo(srcBag, srcSlot, dstBag, dstSlot,
                            s_cursorSplit);
        } else {
            gh->swapContainerItems(srcBag, srcSlot, dstBag, dstSlot);
        }
        heldItemSent(L, heldGuid, parked);
        if (parkedEquipMoves(L) > parked) return 0;
        // Put down: the source's unlock is announced there - a worn slot by
        // its slot alone, as 12340 names an inventory slot's lock
        // (PaperDollItemSlotButton_OnEvent: `not arg2 and arg1 ==
        // self:GetID()`); bag -1 is the bank's container to the interface.
        clearCursorItem(L);
        gh->fireAddonEvent("ITEM_LOCK_CHANGED",
                           {std::to_string(bag), std::to_string(slot)});
        return 0;
    }

    pickupFromContainerSlot(L, gh, bag, slot);
    return 0;
}

// PickupInventoryItem(slot) - picks up an equipped item
// ClickSendMailItemButton(row, isRightClick) - attach what is held to the
// letter, or take an attachment back.
//
// Lives here rather than with the other mail functions because the cursor
// does, and this is entirely about the cursor: an item in hand goes into a row
// of the letter, and an empty hand takes one off it.
//
// The first argument is the button's number, counted from one like the getters
// (mailframe.lua hands self:GetID(), and mailframe.xml numbers the buttons 1 to
// 12). 0x00570550 subtracts one before it rounds - `fsubl 0x9e23f8` (1.0)
// straight after the lua_tonumber at 0x0057056e, the same subtraction
// GetSendMailItem's 0x00570750 makes; the decompile drops it with the x87
// stack. The array is sixteen rows long, twelve of which a letter can hold: no
// argument at all becomes -1, which 0x0056fff0 answers by walking rows from
// zero to the first empty one, and a number is written as that row and only
// that row when it is one of the twelve.
//
// The second argument is which half runs, and it is a Lua truth rather than a
// number (0x0084e0b0 is lua_toboolean) - mailframe.lua spells it
// `button == "RightButton"`, and a left click or a drop simply leaves it nil.
static int lua_ClickSendMailItemButton(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;

    const int row = lua_isnumber(L, 1) ? static_cast<int>(std::lround(lua_tonumber(L, 1) - 1.0)) : -1;
    const bool rightClick = lua_toboolean(L, 2) != 0;
    const auto& rows = gh->getMailAttachments();

    if (rightClick) {
        // A right click hands one row back, and the click reads the row before
        // it hands anything: an empty row - or an index that is not a number,
        // which is not a row either - leaves the letter exactly as it was.  The
        // client reads its sixteen rows but only clears the twelve a letter
        // holds, and rows past those were zeroed with the rest.  Handing the
        // item back over there is an item update for something this model never
        // took away.
        if (row < 0 || row >= static_cast<int>(rows.size())) return 0;
        gh->detachMailAttachment(row);
        return 0;
    }

    if (s_cursorType == CursorType::ITEM) {
        // Something in hand: it goes into that row, or into the first row with
        // room when the caller meant a drop.  The cursor counts the backpack as
        // bag zero and the worn bags from one, with slots from one; the attach
        // functions count both from zero.  What had been in the row would come
        // back out onto the cursor over there (0x00520770 runs after the row is
        // written); an attachment never left its bag square here, so the row
        // simply changes hands and there is nothing to hand over.
        const bool attached = (s_cursorBag == 0)
            ? gh->attachItemFromBackpack(s_cursorSlot - 1, row)
            : (s_cursorBag > 0
                   ? gh->attachItemFromBag(s_cursorBag - 1, s_cursorSlot - 1, row)
                   : false);
        if (attached) {
            clearCursorItem(L);
            // 0x00570550 says MAIL_SEND_INFO_UPDATE once more after
            // 0x0056fff0's own (0x00520770, then 0x196): two for a click.
            gh->fireAddonEvent("MAIL_SEND_INFO_UPDATE", {});
            return 0;
        }
        // "That is not one of the letter's squares", which is what a row
        // outside the twelve and a letter already full both come down to.  Over
        // there that complaint sits past a wall of checks on the item itself,
        // each ending in a row of the error table (0x19, 0x177, 0x178, 0x179,
        // 0x17a, 0x2a6) none of which is asked here, and the cursor over there
        // names an item whatever square it came from.  So the words are said
        // only for the two sources these attach paths can read at all: a
        // backpack square or a bag square, where it is the row and not the item
        // that failed. A row the letter has - the one named, or a free one for
        // a drop - means the item itself was refused (0x0056fff0 has said why
        // and returned): no second line (T565).
        const int limit = game::InventoryHandler::maxSendableMailAttachments();
        bool rowThere = row >= 0 && row < limit;
        for (int r = 0; row < 0 && r < limit && r < static_cast<int>(rows.size()); ++r)
            if (!rows[static_cast<size_t>(r)].occupied()) rowThere = true;
        if (s_cursorBag >= 0 && !rowThere) {
            gh->sayGameError(game::server_notice::kMailInvalidAttachmentSlot);
            gh->playGameErrorSound(game::server_notice::kMailInvalidAttachmentSlot.key);
        }
        return 0;
    }

    // Nothing in hand: the click takes the row's item off the letter and onto
    // the cursor.  Here that is the row emptied and the item picked up out of
    // the bag square it has been standing in the whole time, which is the same
    // two changes in the same two places.
    if (row < 0 || row >= static_cast<int>(rows.size())) return 0;
    const auto& att = rows[static_cast<size_t>(row)];
    if (!att.occupied()) return 0;
    // A row keeps the wire position it came from; the cursor and FrameXML
    // number a bag 0 for the backpack and 1 up for the worn bags, slots from 1.
    const bool fromBackpack = (att.srcBag == 0xFF);
    const int bag = fromBackpack ? 0
                                 : att.srcBag - game::Inventory::FIRST_BAG_EQUIP_SLOT + 1;
    const int slot = fromBackpack ? att.srcSlot - game::Inventory::NUM_EQUIP_SLOTS + 1
                                  : att.srcSlot + 1;
    gh->detachMailAttachment(row);
    pickupFromContainerSlot(L, gh, bag, slot);
    return 0;
}

// --- The petition vendor's turn-in slot (PetitionVendor.cpp) ---
//
// The client keeps one charter in a slot at the petition vendor (0x00c0f7d8):
// ClickPetitionButton drops the cursor's charter into it, or takes the one
// there back onto the cursor, and TurnInPetition hands it in. The slot belongs
// to the vendor window it was filled at - every show of a vendor's window
// empties it (0x005a22a0), the same vendor's again too - so it is kept beside
// that vendor's guid and the show it was filled under.
namespace {
struct PetitionSlot {
    int bag = -1;
    int slot = 0;
    uint64_t guid = 0;
    uint64_t vendor = 0;
    uint32_t shown = 0;
};
PetitionSlot& petitionSlot() {
    static PetitionSlot s;
    return s;
}
bool petitionSlotIsOf(const PetitionSlot& slot, const game::GameHandler& gh) {
    return slot.vendor == gh.getPetitionNpcGuid() && slot.shown == gh.petitionVendorShows();
}
}  // namespace

// ClickPetitionButton() (0x005a2200 -> 0x005a2140): with a petition vendor
// open, the cursor's item goes into the slot if it is a charter (item flag
// 0x2000) and an empty cursor empties the slot; either way PETITION_VENDOR_
// UPDATE, the cursor is cleared, and whatever the slot held before comes back
// onto the cursor. Anything else held is not a charter and is left alone.
static int lua_ClickPetitionButton(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const uint64_t vendor = gh->getPetitionNpcGuid();
    if (vendor == 0) {   // 0x005a2140: no vendor open, nothing done
        LOG_WARNING("ClickPetitionButton: no petition vendor is open");
        return 0;
    }
    auto& slot = petitionSlot();
    if (!petitionSlotIsOf(slot, *gh)) slot = {};
    const PetitionSlot old = slot;

    if (s_cursorType == CursorType::ITEM) {
        if (s_cursorBag < 0) {
            LOG_WARNING("ClickPetitionButton: the held item is not in a bag");
            return 0;
        }
        const uint64_t guid = containerSlotGuid(gh, s_cursorBag, s_cursorSlot);
        const auto* info = gh->getItemInfo(cursorItemId());
        if (guid == 0 || !info || (info->itemFlags & 0x2000u) == 0) {
            LOG_WARNING("ClickPetitionButton: the held item is not a charter (item flag 0x2000)");
            return 0;
        }
        slot = {s_cursorBag, s_cursorSlot, guid, vendor, gh->petitionVendorShows()};
        clearCursorItem(L);
    } else if (s_cursorType == CursorType::NONE) {
        slot = {};
    } else {
        LOG_WARNING("ClickPetitionButton: the cursor holds something that is not an item");
        return 0;
    }
    gh->fireAddonEvent("PETITION_VENDOR_UPDATE", {});
    // The charter that was in the slot, picked up again - still where it was.
    if (old.guid != 0 && !(old.bag == slot.bag && old.slot == slot.slot) &&
        containerSlotGuid(gh, old.bag, old.slot) == old.guid) {
        pickupFromContainerSlot(L, gh, old.bag, old.slot);
    }
    return 0;
}

// TurnInPetition() (0x005a2600): with the vendor open and a charter in its
// slot, CMSG_TURN_IN_PETITION for it, the five tabard words left at -1 - it is
// TurnInArenaPetition that designs a banner.
static int lua_TurnInPetition(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const auto& slot = petitionSlot();
    const uint64_t vendor = gh->getPetitionNpcGuid();
    if (vendor == 0 || slot.guid == 0 || !petitionSlotIsOf(slot, *gh)) return 0;
    gh->turnInPetition(slot.guid, /*blankDesign=*/true);
    return 0;
}

// PickupBagFromSlot(inventorySlot) - pick up or put down a bank bag.
//
// The bank's bag buttons hand over an inventory slot rather than an index:
// BankButtonIDToInvSlotID puts the seven bank bags at sixty-eight upward, and
// the wire counts from zero, so the slot sent is one less. That is the same
// arithmetic PickupInventoryItem does for worn equipment, and the cursor
// carries it the same way - a negative bag means "not in a container", which
// cursorWireSlot turns back into container 0xFF and the slot less one.
//
// Deferred for a long time on the belief that this client had no cursor to
// drop things from. It has had one all along, with both halves of a drag in
// one function, and the wire numbers here are the ones its own bank window
// already sends.
/// The nth worn bag, as Lua numbers inventory slots - the four beside the
/// backpack. BagSlotButton_OnDrag passes exactly these.
static constexpr int kFirstWornBagInventorySlot =
    game::slots::toInventorySlot(game::slots::wornBagContainer(0));

static int lua_PickupBagFromSlot(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    // Only with the player in control - not on a taxi either (0x005ea840 ->
    // 0x005e8c30: 0x00bcfb8c alone).
    if (!gh->playerInControl()) {
        LOG_WARNING("PickupBagFromSlot: the player has no control of itself - nothing done (0x005e8c30)");
        return 0;
    }
    const int slot = static_cast<int>(luaL_optnumber(L, 1, 0));

    const int bankIndex = slot - game::slots::firstBankBagInventorySlot();
    const int wornIndex = slot - kFirstWornBagInventorySlot;
    const bool isBank = bankIndex >= 0 && bankIndex < game::slots::bankBagCount();
    const bool isWorn = wornIndex >= 0 && wornIndex < game::Inventory::NUM_BAG_SLOTS;
    // Only the bank half was handled, so dragging one of the four worn bags did
    // nothing at all - it returned here before doing anything. Latent until the
    // bag bar was handed over, because this client's own bar never called it.
    if (!isBank && !isWorn) return 0;

    if (droppedItemFromNowhere(L)) return 0;

    // Carrying something: this is the drop, into the bag slot.
    uint8_t srcBag = 0, srcSlot = 0;
    if (cursorWireSlot(srcBag, srcSlot)) {
        const int srcWorn = s_cursorSlot - kFirstWornBagInventorySlot;
        const bool fromWorn = s_cursorBag == -1 &&
                              srcWorn >= 0 && srcWorn < game::Inventory::NUM_BAG_SLOTS;
        const size_t parked = parkedEquipMoves(L);
        if (fromWorn && isWorn) {
            // Both are worn bags, which has its own verb: it swaps the bags'
            // contents locally as well as sending the move, so the bags on
            // screen do not have to wait for the server to agree.
            gh->swapBagSlots(srcWorn, wornIndex);
        } else {
            const uint64_t heldGuid = itemAtWire(L, srcBag, srcSlot);
            gh->swapContainerItems(srcBag, srcSlot, 0xFF,
                                   static_cast<uint8_t>(game::slots::toWireSlot(slot)));
            heldItemSent(L, heldGuid, parked);
        }
        // Held while a bind-on-equip bag's question is open (T351).
        dropCursorAfterMove(L, parked);
        return 0;
    }

    const auto& held = isBank
        ? gh->getInventory().getBankBagItem(bankIndex)
        : gh->getInventory().getEquipSlot(static_cast<game::EquipSlot>(
              static_cast<int>(game::EquipSlot::BAG1) + wornIndex));
    if (held.empty()) {
        // Dragging a bag that is plainly in the slot has been reported doing
        // nothing, and every step of the arithmetic checks out on paper: the
        // button's id, the worn index, the equipment slot. So say what the
        // slot actually held when the drag arrived, rather than returning in
        // silence as this has always done for an empty slot.
        LOG_WARNING("PickupBagFromSlot: slot ", slot, " (worn index ", wornIndex,
                    ", bank index ", bankIndex, ") reads as empty - nothing to pick up");
        return 0;
    }
    setCursorType(L, CursorType::ITEM);
    s_cursorId = held.item.itemId;
    cursorItemPickedUp(L, held.item.itemId, held.item.wrapped);
    s_cursorSlot = slot;
    s_cursorBag = -1;
    // The shared cursor as well as this file's own. Everything that receives a
    // drop reads cursorItemSlot(), and a worn bag is an equipped item like any
    // other - PickupInventoryItem below sets exactly this. Without it the bag
    // lifted onto the pointer and then every drop target reported nothing
    // held: PutItemInBag returned false, so BagSlotButton_OnClick fell through
    // to ToggleBag and the bag opened instead of moving.
    cursorItemSlot() = {-1, slot, true};
    // Same omission as the spell above: a bag dragged off its slot was held
    // invisibly. The display id falls back to the item's own, which is where
    // the equipped-item pickup below reads it from when the slot has none.
    uint32_t displayId = held.item.displayInfoId;
    if (displayId == 0) {
        if (const auto* info = gh->getItemInfo(held.item.itemId)) {
            displayId = info->displayInfoId;
        }
    }
    wowee::ui::frameXmlSetCursorItem(
        displayId ? gh->getItemIconPath(displayId) : std::string());
    // And say the slot is locked, as the equipped pickup below does.
    // IsInventoryItemLocked already answers true for it - cursorEquipSlot
    // reads the same s_cursorSlot this just set - but nothing asks again
    // without this, so the square greyed only on the next unrelated redraw.
    // One argument, because the paperdoll's handler tests `not arg2`.
    announceItemLock(L, cursorItemSlot(), true);
    return 0;
}

static int lua_PickupInventoryItem(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    // The player in control or on a taxi, as a bag square's pickup
    // (0x005ea5f0 -> 0x005e85d0: 0x00bcfb8c or UNIT_FIELD_FLAGS 0x100000).
    if (!gh->playerHandsFree()) {
        LOG_WARNING("PickupInventoryItem: the player has no control of itself - nothing done (0x005e85d0)");
        return 0;
    }
    int slot = static_cast<int>(luaL_checknumber(L, 1));

    // The ammo slot, Lua slot 0 (0x005e85d0 with slot -1). The ammunition is a
    // reference to arrows or bullets in the bags, not an item that moves:
    // - the ammunition lifted off it goes back on (CMSG_SET_AMMO, 0x268);
    // - a held item is auto-equipped (0x006dfc40): a projectile becomes the
    //   ammunition, anything else goes to its own slot;
    // - with nothing held, the ammunition comes off onto the cursor - an item
    //   to the interface, as cursor type 9 - and CMSG_SET_AMMO 0 takes it off,
    //   so long as the bags still carry some of it.
    if (slot == 0) {
        if (s_cursorType == CursorType::AMMO) {
            gh->setAmmo(s_cursorId);
            clearCursorItem(L);
            return 0;
        }
        if (s_cursorType == CursorType::ITEM) {
            const size_t parked = parkedEquipMoves(L);
            if (s_cursorBag == 0) {
                gh->autoEquipItemBySlot(s_cursorSlot - 1);
            } else if (s_cursorBag >= 1 && s_cursorBag <= game::Inventory::NUM_BAG_SLOTS) {
                gh->autoEquipItemInBag(s_cursorBag - 1, s_cursorSlot - 1);
            } else {
                LOG_WARNING("PickupInventoryItem(0): the held item is not in a carried bag");
            }
            dropCursorAfterMove(L, parked);
            return 0;
        }
        if (s_cursorType != CursorType::NONE) {
            LOG_WARNING("PickupInventoryItem(0): the cursor holds something that is not an item");
            return 0;
        }
        const uint32_t ammo = gh->getAmmoId();
        if (ammo == 0 || gh->countItemInBags(ammo) == 0) {
            LOG_WARNING("PickupInventoryItem(0): no ammunition is put in, or none is carried");
            return 0;
        }
        setCursorType(L, CursorType::AMMO);
        s_cursorId = ammo;
        cursorItemPickedUp(L, ammo);
        s_cursorSlot = 0;
        s_cursorBag = -1;
        uint32_t displayId = 0;
        if (const auto* info = gh->getItemInfo(ammo)) displayId = info->displayInfoId;
        wowee::ui::frameXmlSetCursorItem(displayId != 0 ? gh->getItemIconPath(displayId) : std::string());
        gh->setAmmo(0);
        return 0;
    }

    // The bank's slots and its bags' slots are inventory slots like the worn
    // ones (0x005e7c00 takes them); 0x005e85d0 refuses them only while no
    // banker is open (DAT_00beb9a0/a4). They are taken up and put down as the
    // bank frame's own PickupContainerItem(-1, n) and PickupBagFromSlot do.
    const int bankGeneral = game::slots::toWireSlot(slot) - game::slots::kBankGeneralFirst;
    const int bankBag = slot - game::slots::firstBankBagInventorySlot();
    if (bankGeneral >= 0 && bankGeneral < game::slots::bankGeneralCount()) {
        if (!gh->isBankOpen()) return 0;
        lua_settop(L, 0);
        lua_pushnumber(L, -1);
        lua_pushnumber(L, bankGeneral + 1);
        return lua_PickupContainerItem(L);
    }
    if (bankBag >= 0 && bankBag < game::slots::bankBagCount()) {
        if (!gh->isBankOpen()) return 0;
        lua_settop(L, 1);
        return lua_PickupBagFromSlot(L);
    }
    if (slot < 1 || slot > 23) return 0;

    // Before the pickup, because the paperdoll has no SpellCanTargetItem branch
    // of its own - a left-click on a worn weapon always arrives here, and while
    // a stone or an oil is waiting for a target that click is the target.
    if (slot <= 19 && completedItemTarget(L, gh->getEquipSlotGuid(slot - 1))) return 0;

    // Worn gear is what usually needs repairing, and the paperdoll has no
    // branch of its own for it either.
    if (slot <= 19 && repairedHeldItem(gh, gh->getEquipSlotGuid(slot - 1))) return 0;

    // The worn item held put back on its own slot: 0x005e85d0 sees the
    // slot's item is the cursor's and puts the cursor down (ClearCursor(1, 1),
    // the unlock) - before it asks the slot's lock, which is the held item's
    // own. Asked first, the lock refused the put-back and the slot stayed
    // locked for good (T420).
    if (s_cursorType == CursorType::ITEM && cursorItemSlot().equipped && s_cursorSlot == slot) {
        clearCursorItem(L);
        return 0;
    }
    if (slot <= 19 && itemLocked(gh, gh->getEquipSlotGuid(slot - 1))) return 0;   // 0x005e85d0

    if (droppedItemFromNowhere(L)) return 0;

    // Carrying something: equip it here, which is the other half of the drag.
    uint8_t srcBag = 0, srcSlot = 0;
    if (cursorWireSlot(srcBag, srcSlot)) {
        if (!taint::allowed(L, 0x16)) return 0;   // SwapItems, 0x006df890
        // A bind-on-equip item onto its slot is parked for EQUIP_BIND, and
        // stays in the hand while the question is open (0x006df890 returns
        // before putting the cursor down). Put down at once, UIParent's
        // CURSOR_UPDATE - no item held - hid the dialog the moment it opened,
        // and its OnHide cancelled the equip (T352).
        const size_t parked = parkedEquipMoves(L);
        const uint64_t heldGuid = itemAtWire(L, srcBag, srcSlot);
        gh->swapContainerItems(srcBag, srcSlot, 0xFF,
                               static_cast<uint8_t>(slot - 1));
        heldItemSent(L, heldGuid, parked);
        dropCursorAfterMove(L, parked);
        return 0;
    }

    const auto& inv = gh->getInventory();
    const auto& eq = inv.getEquipSlot(static_cast<game::EquipSlot>(slot - 1));
    if (!eq.empty()) {
        setCursorType(L, CursorType::ITEM);
        s_cursorId = eq.item.itemId;
        cursorItemPickedUp(L, eq.item.itemId, eq.item.wrapped);
        s_cursorSlot = slot;
        s_cursorBag = -1;
        // The same three things a container pickup does, which this had none
        // of: remember where it came from, put its icon on the pointer, and say
        // the slot is locked. Without them dragging off the character sheet
        // carried nothing visible and left the slot looking untouched.
        cursorItemSlot() = {-1, slot, true};
        uint32_t displayId = eq.item.displayInfoId;
        if (displayId == 0) {
            if (const auto* info = gh->getItemInfo(eq.item.itemId)) {
                displayId = info->displayInfoId;
            }
        }
        wowee::ui::frameXmlSetCursorItem(
            displayId ? gh->getItemIconPath(displayId) : std::string());
        // One argument, not two: the paperdoll's handler is
        // `if ( not arg2 and arg1 == self:GetID() )`, so an equipment lock is
        // the slot alone. A second argument makes that test fail and the square
        // never greys.
        announceItemLock(L, cursorItemSlot(), true);
        LOG_WARNING("FrameXML pickup: equipment slot ", slot,
                    " item ", eq.item.itemId);
    } else {
        LOG_WARNING("FrameXML pickup: equipment slot ", slot,
                    " - nothing equipped there");
    }
    return 0;
}

// DeleteCursorItem() - destroys the item on the cursor.
//
// It only put the cursor down. Nothing was ever destroyed: the item vanished
// from the cursor, the server was never told, and the next bag update put it
// straight back. StaticPopup "DELETE_ITEM" calls this on Accept, so the whole
// drag-an-item-out-to-destroy-it gesture ended in the item reappearing.
//
// cursorWireSlot already converts the held position into the bag and slot the
// server expects, which is the same translation the drop half of a drag uses.
static int lua_DeleteCursorItem(lua_State* L) {
    auto* gh = getGameHandler(L);
    uint8_t bag = 0, slot = 0;
    if (gh && cursorWireSlot(bag, slot)) {
        // One that cannot be destroyed (ITEM_FIELD_FLAGS 0x20) is refused
        // with ERR_ITEM_CANT_BE_DESTROYED and stays on the cursor
        // (0x00522320).
        if (auto* inv = gh->getInventoryHandler()) {
            const uint64_t guid = inv->itemGuidAtWire(bag, slot);
            if (guid != 0 && (gh->getItemFieldFlags(guid) & 0x20u) != 0) {
                gh->addUIError(game::interfaceString("ERR_ITEM_CANT_BE_DESTROYED", "That item cannot be destroyed."));
                return 0;
            }
        }
        // The whole stack: WoW asks about a partial stack before it gets here,
        // and the popup that calls this is the confirmation for all of it.
        gh->destroyItem(bag, slot, 0);
    }
    clearCursorItem(L);
    return 0;
}

// AutoEquipCursorItem() - equip item from cursor
static int lua_AutoEquipCursorItem(lua_State* L) {
    auto* gh = getGameHandler(L);
    // CGPlayer_C::AutoEquipCursorItem asks the taint check (0x006dfc40, kind
    // 0x16) before anything moves.
    if (gh && s_cursorType == CursorType::ITEM && s_cursorId != 0 &&
        !taint::allowed(L, 0x16)) {
        return 0;
    }
    if (!gh) return 0;
    // 0x006dfc40: held ammunition (cursor type 9) is put on (CMSG_SET_AMMO).
    if (s_cursorType == CursorType::AMMO) {
        gh->setAmmo(s_cursorId);
        clearCursorItem(L);
        return 0;
    }
    if (s_cursorType != CursorType::ITEM || s_cursorId == 0) return 0;
    // The item on the cursor, where it is (0x00513680) - not the first of its
    // entry, and not used (T357: it sent CMSG_USE_ITEM of the first item of
    // that id). One the player wears already is just put down.
    if (cursorItemSlot().equipped) {
        clearCursorItem(L);
        return 0;
    }
    // A bind-on-equip piece not yet bound parks the move and asks
    // (AUTOEQUIP_BIND_CONFIRM, 0x110) with the item kept in the hand;
    // else CMSG_AUTOEQUIP_ITEM with its bag and slot.
    const size_t parked = parkedEquipMoves(L);
    if (s_cursorBag == 0) {
        gh->autoEquipItemBySlot(s_cursorSlot - 1);
    } else if (s_cursorBag >= 1 && s_cursorBag <= game::Inventory::NUM_BAG_SLOTS) {
        gh->autoEquipItemInBag(s_cursorBag - 1, s_cursorSlot - 1);
    } else {
        LOG_WARNING("AutoEquipCursorItem: the held item is not in a carried bag");
    }
    dropCursorAfterMove(L, parked);
    return 0;
}

// DropItemOnUnit(unit) (0x0051bdd0): the held item dropped on a unit frame.
// On the player it is worn (AutoEquipCursorItem, 0x006dfc40). On another
// player of the player's side and peaceable (0x00729b30): while trading with
// them it goes into the trade (0x00586b50) - the first free of the six traded
// slots, or the slot that is not traded for a bound item, and nowhere when it
// is already on the table or that slot is taken - and with no trade open one
// is asked for (0x00703cf0). On the player's pet it is fed to it with the
// Feed Pet spell (0x0080dcf0) and the cursor put down.
void onTradeShown(lua_State* L) {
    const bool pending = s_tradeDropPending;
    s_tradeDropPending = false;
    auto* gh = getGameHandler(L);
    // 0x005870a0: money held goes onto the offer (0x00704220) - when the new
    // total is not more than the player has - and the cursor is put down
    // (0x00519280(1, 0)), then PLAYER_TRADE_MONEY and PLAYER_MONEY ahead of
    // TRADE_SHOW. Refused, the money stays on the cursor.
    if (pending && gh && cursorMoney() != 0) {
        if (dropCursorMoneyOnTrade(L)) {
            gh->fireAddonEvent("PLAYER_TRADE_MONEY", {});
            gh->fireAddonEvent("PLAYER_MONEY", {});
        }
        return;
    }
    uint8_t bag = 0, slot = 0;
    // 0x005870a0: an item still held goes into the first slot, or the one
    // not traded when it is bound (0x00708520), and the cursor is put down.
    // 0x005870a0 fills the slot itself (0x007040b0, 0xbfa620): a bound one
    // says TRADE_POTENTIAL_BIND_ENCHANT, but no TRADE_PLAYER_ITEM_CHANGED -
    // that is 0x005869a0's, which this path does not go through.
    if (!pending || !gh || s_cursorType != CursorType::ITEM || !cursorWireSlot(bag, slot)) return;
    auto* inv = gh->getInventoryHandler();
    const uint64_t itemGuid = inv ? inv->itemGuidAtWire(bag, slot) : 0;
    if (itemGuid == 0) return;
    inv->setTradeItem(static_cast<uint8_t>(inv->itemBound(itemGuid) ? 6 : 0), bag, slot, false);
    clearCursorItem(L);
}

static void dropCursorItemOnUnit(lua_State* L, game::GameHandler* gh, uint64_t guid,
                                 const std::shared_ptr<game::Entity>& entity) {
    uint8_t bag = 0, slot = 0;
    const bool fromBags = cursorWireSlot(bag, slot);
    auto* inv = gh->getInventoryHandler();
    const uint64_t itemGuid = fromBags && inv ? inv->itemGuidAtWire(bag, slot) : 0;
    const uint64_t me = gh->getPlayerGuid();
    if (entity->getType() == game::ObjectType::PLAYER && guid == me) {
        lua_AutoEquipCursorItem(L);
        return;
    }
    if (entity->getType() == game::ObjectType::PLAYER && gh->unitsCooperate(me, guid)) {
        if (gh->getTradePeerGuid() == 0) {
            gh->initiateTrade(guid);
            s_tradeDropPending = true;
        } else if (gh->getTradePeerGuid() == guid && fromBags) {
            offerCursorItemToOpenTrade(L, gh, bag, slot);
        }
    }
    if (guid == gh->getPetGuid() && gh->feedPetWithItem(itemGuid)) clearCursorItem(L);
}

static int lua_DropItemOnUnit(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: DropItemOnUnit(\"unit\")");
    auto* gh = getGameHandler(L);
    if (gh && s_cursorType == CursorType::ITEM && s_cursorId != 0) {
        std::string uid(lua_tostring(L, 1));
        toLowerInPlace(uid);
        const uint64_t guid = resolveUnitGuid(gh, uid);
        auto entity = guid != 0 ? gh->getEntityManager().getEntity(guid) : nullptr;
        if (entity && entity->isUnit()) dropCursorItemOnUnit(L, gh, guid, entity);
    }
    return 0;
}

// EquipCursorItem(slot) (0x0051a3d0): the held item into that equipment slot.
// Dropped back where it came from when the slot already holds it, or when it
// came off the paperdoll and does not fit there; otherwise, not fitting, worn
// wherever it does fit, as AutoEquipCursorItem would (0x006dfc40).
static int lua_EquipCursorItem(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: EquipCursorItem(slot)");
    auto* gh = getGameHandler(L);
    if (!gh || s_cursorType != CursorType::ITEM || s_cursorId == 0) {
        LOG_WARNING("EquipCursorItem: no item on the cursor to equip");
        return 0;
    }
    const int slot = luaToClientInt(L, 1);
    if (slot >= 1 && slot <= 19) {
        const CursorItemSlot held = cursorItemSlot();
        if (held.equipped && held.slot == slot) {
            LOG_WARNING("EquipCursorItem: slot ", slot, " already holds it; put back");
            clearCursorItem(L);
            return 0;
        }
        const auto* info = gh->getItemInfo(s_cursorId);
        uint8_t srcBag = 0, srcSlot = 0;
        if (info && game::inventoryTypeFitsSlot(slot, info->inventoryType) &&
            cursorWireSlot(srcBag, srcSlot)) {
            if (!taint::allowed(L, 0x16)) return 0;   // SwapItems, 0x006df890
            const size_t parked = parkedEquipMoves(L);
            const uint64_t heldGuid = itemAtWire(L, srcBag, srcSlot);
            gh->swapContainerItems(srcBag, srcSlot, 0xFF, static_cast<uint8_t>(slot - 1));
            heldItemSent(L, heldGuid, parked);
            dropCursorAfterMove(L, parked);   // T352
            return 0;
        }
        if (held.equipped) {
            LOG_WARNING("EquipCursorItem: worn item does not fit slot ", slot, "; put back");
            clearCursorItem(L);
            return 0;
        }
    }
    LOG_WARNING("EquipCursorItem: slot ", slot, " does not take it; worn where it fits");
    return lua_AutoEquipCursorItem(L);
}

// --- Frame System ---
// Minimal WoW-compatible frame objects with RegisterEvent/SetScript/GetScript.
// Frames are Lua tables with a metatable that provides methods.

// Frame method: frame:RegisterEvent("EVENT")

// The modifier state comes from the keyboard rather than from ImGui, which
// learns it from events this client does not always route there once FrameXML
// owns the mouse, and is the same lua_system_api answers Is*KeyDown with.
static bool shiftHeld() { return (interfaceModifiers() & (kLeftShift | kRightShift)) != 0; }
static bool ctrlHeld()  { return (interfaceModifiers() & (kLeftCtrl | kRightCtrl)) != 0; }
static bool altHeld()   { return (interfaceModifiers() & (kLeftAlt | kRightAlt)) != 0; }


/// What bindings.xml declares for a modified-click action, or empty.
///
/// One list, read once. The emitter keeps every <ModifiedClick action= default=>
/// in __WoweeModifiedClick, which is the same file the key bindings panel is
/// built from - so this cannot drift from what the interface believes.
///
/// It had drifted. A table written out by hand here answered ALT for FOCUSCAST,
/// which bindings.xml declares as NONE, so alt-clicking a spell tried to cast
/// it at the focus when nothing had asked for that; and both flyout actions are
/// declared ALT and fell through to a shift default.
static std::string modifiedClickBinding(lua_State* L, const std::string& action) {
    // The client's own table, kept in C: asking it taints no click handler,
    // whoever set the binding last.
    taint::Quiet quiet;
    lua_getglobal(L, "__WoweeModifiedClick");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return {}; }
    lua_getfield(L, -1, action.c_str());
    const char* value = lua_tostring(L, -1);
    std::string out = value ? value : "";
    lua_pop(L, 2);
    return out;
}

/// Whether the modifiers a binding names are all held.
///
/// A binding is a dash-separated list ending in an optional button -
/// "SHIFT-BUTTON1", "CTRL", "NONE". The button half is the caller's business:
/// it already knows which button was pressed, and every caller here is inside
/// a handler for one.
static bool modifiersHeldFor(const std::string& binding) {
    if (binding.empty() || binding == "NONE") return false;
    bool wantShift = false, wantCtrl = false, wantAlt = false;
    std::string wantButton;
    size_t at = 0;
    while (at <= binding.size()) {
        const size_t dash = binding.find('-', at);
        const std::string part = binding.substr(
            at, dash == std::string::npos ? std::string::npos : dash - at);
        if (part == "SHIFT") wantShift = true;
        else if (part == "CTRL") wantCtrl = true;
        else if (part == "ALT") wantAlt = true;
        // A binding names a button as often as it names a modifier, and the
        // two named actions on the same modifier are told apart by nothing
        // else: CHATLINK is SHIFT-BUTTON1 and SOCKETITEM is SHIFT-BUTTON2.
        // Reading only the modifier made both true on any shift-click, so
        // shift-clicking an item in a bag put the link in chat and opened the
        // socketing window behind it - or, when the link could not be
        // inserted, only the socketing window.
        else if (part == "BUTTON1") wantButton = "LeftButton";
        else if (part == "BUTTON2") wantButton = "RightButton";
        if (dash == std::string::npos) break;
        at = dash + 1;
    }
    if (!wantShift && !wantCtrl && !wantAlt) return false;
    if (!wantButton.empty()) {
        // Only while a click is being dispatched. Asked at any other moment -
        // an OnUpdate deciding what a tooltip should say - the modifier alone
        // is the whole of the question, and the button has not been pressed.
        const std::string& clicking = currentClickButton();
        if (!clicking.empty() && clicking != wantButton) return false;
    }
    return (!wantShift || shiftHeld()) && (!wantCtrl || ctrlHeld()) &&
           (!wantAlt || altHeld());
}

// IsModifiedClick(action) → boolean
static int lua_IsModifiedClick(lua_State* L) {
    const char* action = luaL_optstring(L, 1, "");
    std::string act(action);
    for (char& c : act) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (act.empty()) {
        // No action named means "is this click modified at all", which is how
        // the paperdoll and the bags branch: IsModifiedClick() picks between
        // OnModifiedClick and the plain OnClick. Answering with shift alone
        // sent every ctrl-click down the plain path, so ctrl-clicking a worn
        // item picked it up instead of putting it in the dressing room.
        luaPushOneOrNil(L, (shiftHeld() || ctrlHeld() || altHeld()) ? 1 : 0);
        return 1;
    }
    const std::string binding = modifiedClickBinding(L, act);
    const bool answer = binding.empty() ? shiftHeld() : modifiersHeldFor(binding);
    // The gate the comparison tooltip goes through, said once each way.
    //
    // Shift-hovering an item that differs from the worn one produced no
    // refusal from SetHyperlinkCompareItem at all, which means FrameXML never
    // got as far as calling it - and this is what it asks first. Whether the
    // answer is yes or no, and which binding decided it, is the difference
    // between a modifier this client never sees and a comparison that is
    // refused further along.
    if (act == "COMPAREITEMS") {
        static bool saidYes = false, saidNo = false;
        bool& said = answer ? saidYes : saidNo;
        if (!said) {
            said = true;
            LOG_WARNING("IsModifiedClick(COMPAREITEMS) = ", answer ? "true" : "false",
                        ", binding '", binding.empty() ? "(none - falls back to shift)" : binding,
                        "', shift held ", shiftHeld() ? "yes" : "no");
        }
    }
    luaPushOneOrNil(L, answer ? 1 : 0);
    return 1;
}

// GetModifiedClick(action) → the binding it is on ("SHIFT", "CTRL-BUTTON1", "NONE")
static int lua_GetModifiedClick(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetModifiedClick(\"action\")");   // 0x0055fc20
    const char* action = luaL_optstring(L, 1, "");
    std::string act(action);
    for (char& c : act) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    const std::string binding = modifiedClickBinding(L, act);
    lua_pushstring(L, binding.empty() ? "SHIFT" : binding.c_str());
    return 1;
}

// SetModifiedClick(action, binding) - rebinding one from the options panel.
//
// It wrote nowhere, so the panel accepted a change and the next question about
// that action answered the old value. The table the emitter fills is the same
// one read above, so writing to it is the whole of it.
// GetNumModifiedClickActions() (0x0055dc60) and GetModifiedClickAction(index)
// (0x0055ea70): the modified clicks Bindings.xml declares, in its order.
static int lua_GetNumModifiedClickActions(lua_State* L) {
    double n = 0;
    {
        taint::Quiet quiet;   // see modifiedClickBinding
        lua_getglobal(L, "__WoweeModifiedClickOrder");
        if (lua_istable(L, -1)) n = static_cast<double>(lua_objlen(L, -1));
        lua_pop(L, 1);
    }
    lua_pushnumber(L, n);
    return 1;
}

static int lua_GetModifiedClickAction(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetModifiedClickAction(index)");
    const int index = luaToClientInt(L, 1);
    std::string action;
    {
        taint::Quiet quiet;
        lua_getglobal(L, "__WoweeModifiedClickOrder");
        if (lua_istable(L, -1) && index >= 1) {
            lua_rawgeti(L, -1, index);
            if (lua_isstring(L, -1)) action = lua_tostring(L, -1);
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
    if (action.empty()) lua_pushnil(L); else lua_pushstring(L, action.c_str());
    return 1;
}

// GetMouseButtonName(button) (0x00514ba0): a button's number as the name the
// client gives it - 1 LeftButton, 2 RightButton, 3 MiddleButton, then
// Button4 to Button31, "UNKNOWN" for any other number (0x005eec20,
// 0x0096f530); a string is its own name; anything else nil.
static int lua_GetMouseButtonName(lua_State* L) {
    if (lua_type(L, 1) == LUA_TNUMBER) {
        const int n = luaToClientInt(L, 1);
        std::string name;
        if (n == 1) name = "LeftButton";
        else if (n == 2) name = "RightButton";
        else if (n == 3) name = "MiddleButton";
        else if (n >= 4 && n <= 31) name = "Button" + std::to_string(n);
        else name = "UNKNOWN";
        lua_pushstring(L, name.c_str());
        return 1;
    }
    if (lua_isstring(L, 1)) {
        lua_pushvalue(L, 1);
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

/// A modified-click binding as 0x0055e180 accepts it: none at all, "NONE", or
/// ALT, CTRL and SHIFT in any order, each with or without a '-', ending in
/// nothing or BUTTON and a number.
static bool modifiedClickBindingValid(const char* binding) {
    if (!binding || !*binding) return true;
    std::string b(binding);
    for (char& c : b) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (b == "NONE") return true;
    size_t at = 0;
    for (bool more = true; more;) {
        more = false;
        for (const char* mod : {"ALT", "CTRL", "SHIFT"}) {
            const size_t n = std::strlen(mod);
            if (b.compare(at, n, mod) == 0) {
                at += n;
                if (at < b.size() && b[at] == '-') ++at;
                more = true;
            }
        }
    }
    if (at == b.size()) return true;
    if (b.compare(at, 6, "BUTTON") != 0) return false;
    at += 6;
    if (at == b.size()) return false;
    for (; at < b.size(); ++at)
        if (!std::isdigit(static_cast<unsigned char>(b[at]))) return false;
    return true;
}

// SetModifiedClick("action", "binding") (0x0055fb90): the usage line for an
// action that is no string; "Unknown action (%s) or binding (%s)" for an
// action Bindings.xml did not declare or a binding that is not one.
static int lua_SetModifiedClick(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: SetModifiedClick(\"action\", \"binding\")");
    const char* action = lua_tostring(L, 1);
    const char* given = lua_isstring(L, 2) ? lua_tostring(L, 2) : nullptr;
    std::string act(action);
    for (char& c : act) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    bool known = false;
    {
        taint::Quiet quiet;   // see modifiedClickBinding
        lua_getglobal(L, "__WoweeModifiedClick");
        if (lua_istable(L, -1)) {
            lua_getfield(L, -1, act.c_str());
            known = !lua_isnil(L, -1);
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
    if (!known || !modifiedClickBindingValid(given))
        return luaL_error(L, "SetModifiedClick(): Unknown action (%s) or binding (%s)",
                          action, given ? given : "(null)");
    const char* binding = given ? given : "NONE";
    {
        taint::Quiet quiet;   // see modifiedClickBinding
        lua_getglobal(L, "__WoweeModifiedClick");
        if (!lua_istable(L, -1)) { lua_pop(L, 1); return 0; }
        lua_pushstring(L, binding);
        lua_setfield(L, -2, act.c_str());
        lua_pop(L, 1);
    }
    // And the store, so it comes back next time. Bindings.xml rewrites the
    // table with its defaults at every load, and SaveBindings writes keys,
    // not clicks: nothing else kept the self-cast, focus-cast and auto-loot
    // keys past the session they were set in.
    std::string stored = "modifiedclick_" + act;
    for (char& c : stored) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    setStoredCVar(stored, binding);
    return 0;
}


// --- Trading ---
//
// Placing an item is the only part that needs the cursor, which is why these
// live here. The peer's side is read-only: a trade slot of theirs can be looked
// at and not touched, so clicking one does nothing rather than pretending.

// The two info bindings answer a fixed shape, and the shapes are not the same
// length.  0x00587eb0 (this player's side) answers five values - name, icon,
// count, then a number, then the enchant slot's spell name - and 0x00587c60
// (the partner's side) answers six, with the client's usability answer between
// the number and the enchantment.  FrameXML reads that fourth of ours as
// isUsable on one half of the window and quality on the other
// (tradeframe.lua:68 and :96), but it is the same value both times: the item
// record's quality, which the client reads out of its record cache at +0x14
// through a gate at +0x28 and answers -1 when the gate says there is none.  The
// container binding 0x005d7a90 reads the same pair for the value FrameXML calls
// quality.  Neither half has a usability flag in that place at all.
static void pushTradeItemLead(lua_State* L, game::GameHandler* gh,
                              const game::GameHandler::TradeSlot& slot) {
    const auto* info = gh->getItemInfo(slot.itemId);
    // The name the client shows is the record's with the rolled property beside
    // it: 0x00706d70(buf, size, entry, propertyId) is what both legs call, and
    // the property it takes is the row's own, so an item traded with "of the
    // Bear" on it is named with those words - and coloured, in the link, by the
    // record's quality rather than by anything the roll would suggest.
    const std::string name = info
        ? gh->itemNameWithProperty(info->name, slot.inst.randomPropertyId)
        : std::string{};
    lua_pushstring(L, name.c_str());
    lua_pushstring(L, gh->getItemIconPath(
        info && info->displayInfoId ? info->displayInfoId : slot.displayId).c_str());
    lua_pushnumber(L, slot.stackCount);
    lua_pushnumber(L, info ? static_cast<double>(info->quality) : -1.0);
}

// The enchant slot's text, which only ever answers for the seventh slot.  Both
// legs ask for the *other* side's spell, and the swap is the client's rather
// than a slip in one call site: 0x00704680 writes the packet's side byte
// straight into 0xca0ff0 + side*4, and side 0 is the half whose slots the client
// keeps item objects for (the parser's own-side branch, `local_5 == 0`), while
// 0x00587eb0 reads back index 1 and 0x00587c60 index 0.  The watcher agrees with
// the readers: 0x00586dc0 compares 0x00703c50(0) against 0xbfa668 and fires
// TRADE_TARGET_ITEM_CHANGED for slot 7 when it moves, and 0x00703c50(1) against
// 0xbfa66c for TRADE_PLAYER_ITEM_CHANGED.  Each half of the window names the
// enchantment the other half offered.
static void pushTradeEnchantment(lua_State* L, game::GameHandler* gh, bool ownSide) {
    const uint32_t spell = gh->getTradeEnchantSpell(!ownSide);
    if (spell == 0) { lua_pushnil(L); return; }
    // A spell id with no record answers nothing, which is what 0x004cfd20
    // returning nil leaves the binding to push.
    const std::string& name = gh->getSpellName(spell);
    if (name.empty()) { lua_pushnil(L); return; }
    lua_pushstring(L, name.c_str());
}

// An empty slot - and a bad index, which falls off the end of the client's
// arrays into the same tail - answers its own empty shape and not a lone nil:
// nil, nil, 0, 0 and nil, or nil, nil, 0, 0, nil, nil on the partner's side.
static int pushTradeItemEmpty(lua_State* L, bool partnerSide) {
    lua_pushnil(L);
    lua_pushnil(L);
    lua_pushnumber(L, 0);
    lua_pushnumber(L, 0);
    lua_pushnil(L);
    if (partnerSide) lua_pushnil(L);
    return partnerSide ? 6 : 5;
}

static int lua_GetTradePlayerItemInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const int i = static_cast<int>(luaL_optnumber(L, 1, 0));
    if (i < 1 || i > game::GameHandler::TRADE_SLOT_COUNT) return pushTradeItemEmpty(L, false);
    const auto& slot = gh->getMyTradeSlots()[i - 1];
    if (!slot.occupied || slot.itemId == 0) return pushTradeItemEmpty(L, false);
    pushTradeItemLead(L, gh, slot);
    if (i - 1 == game::GameHandler::TRADE_SLOT_NONTRADED) pushTradeEnchantment(L, gh, true);
    else lua_pushnil(L);
    return 5;
}

static int lua_GetTradeTargetItemInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const int i = static_cast<int>(luaL_optnumber(L, 1, 0));
    if (i < 1 || i > game::GameHandler::TRADE_SLOT_COUNT) return pushTradeItemEmpty(L, true);
    const auto& slot = gh->getPeerTradeSlots()[i - 1];
    if (!slot.occupied || slot.itemId == 0) return pushTradeItemEmpty(L, true);
    pushTradeItemLead(L, gh, slot);
    // The partner's half is the only one with a usability answer, and it is nil
    // and not false when the item fails: 0x00587c60 asks 0x006dc3f0, as a
    // merchant's does, and pushes nothing when it says no.
    const auto* info = gh->getItemInfo(slot.itemId);
    luaPushOneOrNil(L, !info || gh->judgeItemRequirements(*info).usable());
    if (i - 1 == game::GameHandler::TRADE_SLOT_NONTRADED) pushTradeEnchantment(L, gh, false);
    else lua_pushnil(L);
    return 6;
}

static int pushTradeLink(lua_State* L, game::GameHandler* gh,
                         const game::GameHandler::TradeSlot& slot) {
    const auto* info = (gh && slot.occupied) ? gh->getItemInfo(slot.itemId) : nullptr;
    // No item, or one not cached: nothing at all (0x00586d00 / 0x005865f0
    // return 0 values, not a nil).
    if (!info || info->name.empty()) return 0;
    // The row's own instance numbers, not an empty set: 0x0061e290 is handed
    // the enchant, the three gems, the property and the seed from the trade row
    // (0xca0b80 + 0x0c, 0x10, 0x40 and 0x3c), and the tooltip the trade window
    // asks for is built from this link.  A traded item that was enchanted,
    // socketed or rolled would otherwise read as its plain template.
    const std::string name = gh->itemNameWithProperty(info->name, slot.inst.randomPropertyId);
    const std::string link = game::itemChatLink(slot.itemId, static_cast<uint32_t>(info->quality),
                                                name, slot.inst, gh->getPlayerLevel());
    lua_pushstring(L, link.c_str());
    return 1;
}

static int lua_GetTradePlayerItemLink(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetTradePlayerItemLink(index)");   // 0x00586d00
    auto* gh = getGameHandler(L);
    const int i = static_cast<int>(luaL_optnumber(L, 1, 0));
    if (!gh || i < 1 || i > game::GameHandler::TRADE_SLOT_COUNT) return 0;
    return pushTradeLink(L, gh, gh->getMyTradeSlots()[i - 1]);
}

static int lua_GetTradeTargetItemLink(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetTradeTargetItemLink(index)");   // 0x005865f0
    auto* gh = getGameHandler(L);
    const int i = static_cast<int>(luaL_optnumber(L, 1, 0));
    if (!gh || i < 1 || i > game::GameHandler::TRADE_SLOT_COUNT) return 0;
    return pushTradeLink(L, gh, gh->getPeerTradeSlots()[i - 1]);
}

/// What the partner's offer says of an item beside its link, as a held item's
/// (0x0062f1e0 fills the tooltip's record from the offer): who made it, or who
/// gave it where it is wrapped, its charges, its durability. nil without one.
static int lua_WoweeTradeTargetInstance(lua_State* L) {
    auto* gh = getGameHandler(L);
    const int i = static_cast<int>(luaL_optnumber(L, 1, 0));
    if (!gh || i < 1 || i > game::GameHandler::TRADE_SLOT_COUNT) return luaReturnNil(L);
    const auto& slot = gh->getPeerTradeSlots()[i - 1];
    if (!slot.occupied || slot.itemId == 0) return luaReturnNil(L);
    lua_newtable(L);
    const uint64_t who = slot.wrapped != 0 ? slot.giftCreatorGuid : slot.creatorGuid;
    if (who != 0) {
        const std::string& name = gh->lookupName(who);
        if (name.empty()) {
            gh->queryPlayerName(who);
        } else {
            lua_pushstring(L, name.c_str());
            lua_setfield(L, -2, slot.wrapped != 0 ? "wrappedBy" : "creator");
        }
    }
    lua_pushnumber(L, static_cast<lua_Number>(static_cast<int32_t>(slot.charges)));
    lua_setfield(L, -2, "charges0");
    if (slot.maxDurability != 0 && slot.maxDurability != 0xFFFFFFFFu) {
        lua_pushnumber(L, slot.maxDurability);
        lua_setfield(L, -2, "maxDurability");
        lua_pushnumber(L, slot.durability);
        lua_setfield(L, -2, "durability");
    }
    return 1;
}

// ClickTradeButton(slot [, rightButton]) - put what is held into the slot, or
// take back what is already there when nothing is held
static int lua_ClickTradeButton(lua_State* L) {
    // 0x005879d0 (T490): a number or the usage line.
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: ClickTradeButton(index)");
    auto* gh = getGameHandler(L);
    const int i = static_cast<int>(luaL_optnumber(L, 1, 0));
    if (!gh || i < 1 || i > game::GameHandler::TRADE_SLOT_COUNT) return 0;
    // The client answers this one click with two different requests (0x005879d0),
    // and which one it sends is decided by the second argument: tradeframe.xml's
    // OnMouseUp handler hands it `button == "RightButton"`, and staticpopup.lua
    // hands the enchant slot a true.  The test there is on the value and not on
    // whether anything was passed (0x0084e0b0 answers 0 for an absent argument and
    // for a false one alike), so a left click through that same handler takes the
    // first leg, which is what makes this a boolean and not an argument count.
    const bool rightButton = lua_toboolean(L, 2) != 0;
    uint8_t srcBag = 0, srcSlot = 0;
    // Through the same translation as every other send. This passed FrameXML's
    // own numbering straight to the server - bags counted 0 to 4 and slots from
    // one - where the wire wants the flat space GetItemByPos reads: container
    // 255 with an absolute slot, or a worn bag's equipment slot with a 0-based
    // index inside it. The server finds no item at the slot it was given and
    // answers TRADE_STATUS_TRADE_CANCELED, so offering an item ended the trade.
    const auto& myTradeRows = gh->getMyTradeSlots();
    if (rightButton) {
        // A right click takes the offered item back and asks nothing of what the
        // cursor holds: the second leg reads the slot, clears it (0x007041a0,
        // opcode 0x11e with the slot byte) and puts the item away, and never
        // reaches the code that would place the held item.  Which of the two
        // requests went out was all this got wrong - it offered what was held,
        // so right-clicking a filled slot added to the trade instead of taking
        // the slot's occupant back.  It asked whether the slot holds something
        // first, and that gate is deliberately not reproduced: this client's own
        // seven slots are filled from the server's extended update, so a slot it
        // had not heard of yet would answer "nothing to take" and the take-back
        // would never be sent at all.
        //
        // What the leg also does locally - the item leaving its row on the table
        // and the client's own marker on it going away (0x00707020) - is the
        // server's move to make here, and there is no core to compare against:
        // WOWEE_SERVER_SRC is unset, so which core answers which verb stays
        // unobserved either way.
        //
        // The item back in its bag sounds as one put down (0x005879d0 :5438,
        // 0x004d0020(1)) - for a row this client knows to hold one.
        // (Read before the clear empties the row.)
        const uint32_t heldEntry = myTradeRows[static_cast<size_t>(i - 1)].occupied
                                       ? myTradeRows[static_cast<size_t>(i - 1)].itemId : 0u;
        const bool heldWrapped = myTradeRows[static_cast<size_t>(i - 1)].wrapped != 0;
        gh->clearTradeItem(static_cast<uint8_t>(i - 1));
        if (heldEntry != 0) playItemPutDownSound(L, heldEntry, heldWrapped);
        return 0;
    }
    if (s_cursorType == CursorType::ITEM && s_cursorBag >= 0 &&
        cursorWireSlot(srcBag, srcSlot)) {
        // T504: 0x005879d0's refusals for the six traded slots, in its order,
        // each sending nothing: bound and not still tradeable (0x00708b40) -
        // ERR_TRADE_QUEST_ITEM for a quest item (bonding 4, template +0x178),
        // else ERR_TRADE_BOUND_ITEM; bound by an enchantment while still
        // tradeable (0x007073e0) - ERR_TRADE_TEMP_ENCHANT_BOUND; then a bag
        // with anything in it (0x2f) or one worn in a bag slot (0x10), which
        // setTradeItem refuses (InventoryHandler::tradeBagRefusal).
        auto* inv = gh->getInventoryHandler();
        const uint64_t heldGuid = inv ? inv->itemGuidAtWire(srcBag, srcSlot) : 0;
        if (i <= 6 && heldGuid != 0) {
            const char* key = nullptr;
            const char* enUS = nullptr;
            if (inv->itemBoundForTrade(heldGuid)) {
                const auto it = gh->onlineItemsRef().find(heldGuid);
                const auto* info = it != gh->onlineItemsRef().end() ? gh->getItemInfo(it->second.entry) : nullptr;
                const bool quest = info && info->valid && info->bindType == 4;
                key = quest ? "ERR_TRADE_QUEST_ITEM" : "ERR_TRADE_BOUND_ITEM";
                enUS = quest ? "You can't trade a quest item." : "You can't trade a soulbound item.";
            } else if (inv->itemBoundByEnchant(heldGuid)) {
                key = "ERR_TRADE_TEMP_ENCHANT_BOUND";
                enUS = "You can't trade items with a temporary enchantment.";
            }
            if (key) {
                gh->addUIError(game::interfaceString(key, enUS));
                gh->playGameErrorSound(key);
                return 0;
            }
        }
        gh->setTradeItem(static_cast<uint8_t>(i - 1), srcBag, srcSlot);
        clearCursorItem(L);
    } else {
        // The first leg is more than the send: whatever the row held goes onto
        // the cursor afterwards (0x00520770, handed the row's previous item), and
        // on a swap the displaced item rides the cursor as well instead of going
        // back into the bag it came from.  Not reproduced - a trade row has no
        // place in this client's cursor numbering, and nothing behind it sends
        // such an item anywhere once it is let go, so the item would ride the
        // cursor and vanish on the drop instead of going where the server put it.
        gh->clearTradeItem(static_cast<uint8_t>(i - 1));
    }
    return 0;
}

// ClickTargetTradeButton(index) (0x00586c80) - a click on the partner's half.
// Money on the cursor is added to this player's own offer, the same drop as
// AddTradeMoney. Otherwise only the seventh slot answers, the one the partner
// puts an item to be enchanted in: a spell waiting for an item goes on it.
static int lua_ClickTargetTradeButton(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: ClickTargetTradeButton(index)");
    if (cursorMoney() != 0) {
        dropCursorMoneyOnTrade(L);
    } else if (std::lround(lua_tonumber(L, 1)) == 7) {
        auto* gh = getGameHandler(L);
        if (auto* inv = gh ? gh->getInventoryHandler() : nullptr) inv->clickPartnerNonTradedSlot();
    }
    return 0;
}

static int lua_SetTradeMoney(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetTradeMoney(amount)");   // 0x00586870
    // ROUND (fistp, nearest) and the low 32 bits as unsigned: -1 is 0xffffffff,
    // more than any coinage, so 0x007043c0 sends nothing for it.
    const double d = lua_tonumber(L, 1);
    const uint32_t amount = (d > -9.2e18 && d < 9.2e18)
        ? static_cast<uint32_t>(static_cast<uint64_t>(std::llrint(d))) : 0u;
    if (auto* gh = getGameHandler(L)) gh->setTradeGold(amount);
    return 0;
}

static int lua_CloseTrade(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->closeTrade();   // 0x00587940
    return 0;
}

// BeginTrade 0x005109d0: CMSG_BEGIN_TRADE (0x00703e00) and nothing else,
// whatever the state - the realm judges (it was sent only for a request
// this client held as pending).
static int lua_BeginTrade(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->sendBeginTrade();
    return 0;
}

// --- Keybinding API ---
//
// Which commands exist, and in what order, comes from bindings.xml: the emitter
// turns it into __WoweeBindings (the list the UI walks, header rows included)
// and __WoweeBindingScripts (what each one runs). What each is *bound to* lives
// here instead, because it outlives any one Lua state and has to reach a file.

namespace {

/// The live key bindings, per key as 0x00562ed0 keeps them: a command has as
/// many keys as are bound to it (the panel shows the first two).
BindingKeyMap& bindingKeys() {
    static BindingKeyMap keys;
    return keys;
}

/// The input control's cursor bit +0x58 0x2, cleared (0x00562d60).
bool& cursorBitCleared() {
    static bool cleared = false;
    return cleared;
}

/// Where the character's own set is kept, empty while there is no character.
std::string& characterBindingsPath() {
    static std::string path;
    return path;
}

/// The set the keys are of (0x00beadd8's +0x124).
int& currentBindingSet() {
    static int set = 1;
    return set;
}

std::string bindingsFilePath(int set) {
    return set == 2 ? characterBindingsPath() : core::getConfigRoot() + "/bindings.cfg";
}

/// Whether there is anything in a set's file.
bool bindingSetKept(int set) {
    const std::string path = bindingsFilePath(set);
    std::error_code ec;
    return !path.empty() && std::filesystem::file_size(path, ec) > 0 && !ec;
}

/// ImGui spells keys as "C" and "Space"; the interface expects "C" and "SPACE",
/// and compares them as strings everywhere.
std::string wowKeyFromImGui(ImGuiKey key) {
    // An action with nothing bound to it answers "None", which uppercased is a
    // perfectly ordinary-looking key name and would show as one.
    if (key == ImGuiKey_None) return "";
    const char* name = ImGui::GetKeyName(key);
    if (!name || !*name) return "";
    std::string out(name);
    for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

/// The commands the client has a real action behind. Rebinding one of these has
/// to reach the manager, or the list would show the new key while the client
/// went on answering to the old one.
struct LiveBinding {
    const char* command;
    wowee::ui::KeybindingManager::Action action;
};
const LiveBinding kLiveBindings[] = {
    {"TOGGLECHARACTER0",  wowee::ui::KeybindingManager::Action::TOGGLE_CHARACTER_SCREEN},
    {"TOGGLEBACKPACK",    wowee::ui::KeybindingManager::Action::TOGGLE_BAGS},
    {"TOGGLESPELLBOOK",   wowee::ui::KeybindingManager::Action::TOGGLE_SPELLBOOK},
    {"TOGGLETALENTS",     wowee::ui::KeybindingManager::Action::TOGGLE_TALENTS},
    {"TOGGLEQUESTLOG",    wowee::ui::KeybindingManager::Action::TOGGLE_QUESTS},
    {"TOGGLEWORLDMAP",    wowee::ui::KeybindingManager::Action::TOGGLE_WORLD_MAP},
    {"TOGGLEMINIMAP",     wowee::ui::KeybindingManager::Action::TOGGLE_MINIMAP},
    {"TOGGLEACHIEVEMENT", wowee::ui::KeybindingManager::Action::TOGGLE_ACHIEVEMENTS},
    {"TOGGLELFGPARENT",   wowee::ui::KeybindingManager::Action::TOGGLE_DUNGEON_FINDER},
    {"TOGGLESOCIAL",      wowee::ui::KeybindingManager::Action::TOGGLE_GUILD_ROSTER},
    {"TOGGLECHARACTER1",  wowee::ui::KeybindingManager::Action::TOGGLE_SKILLS},
    {"TOGGLECHARACTER4",  wowee::ui::KeybindingManager::Action::TOGGLE_PVP},
};

/// The named key whose name matches, or none. ImGui offers no reverse lookup,
/// and the set is small enough that walking it costs nothing next to the file
/// write that follows a rebind.
ImGuiKey imGuiKeyFromWow(const std::string& name) {
    if (name.empty()) return ImGuiKey_None;
    for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; ++k) {
        if (wowKeyFromImGui(static_cast<ImGuiKey>(k)) == name) {
            return static_cast<ImGuiKey>(k);
        }
    }
    return ImGuiKey_None;
}

/// Hand a binding to the client's own keybinding manager, if it answers that
/// command at all.
///
/// A command may have any number of keys and the manager holds one per
/// action, so what is pushed here is the command's first key. The others stay
/// in the map above. All are kept past the session: SaveBindings writes every
/// key of every command in that map, and LoadBindings reads them back and
/// pushes the first here again.
///
/// A binding for a command not in kLiveBindings does not reach the manager at
/// all. That is intended: those are the commands the interface answers for
/// itself.
void pushBindingToClient(const std::string& command, const std::string& key) {
    for (const auto& live : kLiveBindings) {
        if (command != live.command) continue;
        const ImGuiKey imKey = imGuiKeyFromWow(key);
        wowee::ui::KeybindingManager::getInstance().setKeyForAction(live.action, imKey);
        return;
    }
}

/// The key the client is listening for, when this is a command it acts on.
///
/// Read at the moment it is asked rather than from the copy below, because the
/// client's own settings panel can rebind these too - and then the copy is a
/// second answer to a question the manager already owns, one keystroke out of
/// date and shown on every action button.
std::optional<std::string> liveKeyFor(const std::string& command) {
    for (const auto& live : kLiveBindings) {
        if (command != live.command) continue;
        std::string key =
            wowKeyFromImGui(wowee::ui::KeybindingManager::getInstance()
                                .getKeyForAction(live.action));
        if (key.empty()) return std::nullopt;
        return key;
    }
    return std::nullopt;
}

/// The client's default keys, WTF\\DefaultBindings.wtf of its archives
/// (0x00562b80 loads the default set from it). Empty where there is none.
const BindingKeyMap& shippedBindings() {
    static BindingKeyMap keys;
    static bool read = false;
    auto* am = core::Application::getInstance().getAssetManager();
    if (read || !am || !am->isInitialized()) return keys;
    read = true;
    const auto file = am->readFileOptional("WTF\\DefaultBindings.wtf");
    keys = bindingsFromCacheText({}, std::string(file.begin(), file.end()));
    LOG_INFO("Key bindings: ", keys.size(), " commands bound by default");
    return keys;
}

/// The default keys, with what the manager was told to listen for in place of
/// them.
///
/// A fresh map each time, because it is also what the realm's copy of the
/// bindings is read over (applyAccountBindingsText) and what the copy sent up
/// is written against (accountBindingsText).
BindingKeyMap defaultBindingKeys() {
    BindingKeyMap keys;

    static const struct { const char* command; const char* key; } kDefaults[] = {
        {"MOVEFORWARD", "W"},   {"MOVEBACKWARD", "S"},
        {"TURNLEFT", "A"},      {"TURNRIGHT", "D"},
        {"STRAFELEFT", "Q"},    {"STRAFERIGHT", "E"},
        {"JUMP", "SPACE"},      {"TOGGLEAUTORUN", "NUMLOCK"},
        {"TARGETNEARESTENEMY", "TAB"},
        {"TOGGLEGAMEMENU", "ESCAPE"},
        {"TOGGLESHEATH", "Z"},  {"TOGGLERUN", "NUMPADDIVIDE"},
        {"SCREENSHOT", "PRINTSCREEN"},
        {"ACTIONBUTTON1", "1"}, {"ACTIONBUTTON2", "2"},
        {"ACTIONBUTTON3", "3"}, {"ACTIONBUTTON4", "4"},
        {"ACTIONBUTTON5", "5"}, {"ACTIONBUTTON6", "6"},
        {"ACTIONBUTTON7", "7"}, {"ACTIONBUTTON8", "8"},
        {"ACTIONBUTTON9", "9"}, {"ACTIONBUTTON10", "0"},
        {"ACTIONBUTTON11", "-"},{"ACTIONBUTTON12", "="},
        {"NAMEPLATES", "V"}, {"FRIENDNAMEPLATES", "SHIFT-V"}, {"ALLNAMEPLATES", "CTRL-V"},
    };
    keys = shippedBindings();
    if (keys.empty())
        for (const auto& d : kDefaults) keys.bind(d.key, d.command);

    // Where a command corresponds to something the client itself listens for,
    // the key it listens for is one of the command's - its first.
    auto& manager = wowee::ui::KeybindingManager::getInstance();
    for (const auto& live : kLiveBindings) {
        const std::string key = wowKeyFromImGui(manager.getKeyForAction(live.action));
        if (key.empty()) continue;
        if (keys.hasKey(live.command, key)) continue;
        keys.bind(key, live.command);
        keys.putFirst(key);
    }

    // And the controller's own defaults, as second keys.
    //
    // The pad's scheme was written in C++ and pressed keys directly, so the
    // game's Key Bindings panel showed Action Button 3 on "3" and said
    // nothing about the D-pad: a player who opened the one screen that exists
    // for finding out what a button does saw a controller bound to nothing,
    // and had no way to change any of it.
    //
    // Read off the table that performs the scheme rather than restated here,
    // so the two cannot drift. The rows with no command - the bumper that is
    // only a modifier, the button that raises the pointer, the stick click
    // that sits down - stay the client's own, having nothing in the
    // interface's vocabulary to be.
    //
    // After the keyboard's, so the keyboard's key is still the one shown
    // where only one fits; only where the command has at most one key and the
    // button is on nothing yet, as the panel shows two.
    const auto seedPad = [&keys](std::span<const wowee::ui::PadBinding> rows) {
        for (const wowee::ui::PadBinding& row : rows) {
            const char* command = row.command;
            if (!command || !*command) continue;
            const char* padKey = wowee::ui::padKeyName(row.button);
            if (!padKey || !*padKey) continue;
            keys.addCommand(command);
            if (keys.keysOf(command).size() < 2 && keys.commandOf(padKey).empty()) keys.bind(padKey, command);
        }
    };
    seedPad(wowee::ui::padBindings());
    seedPad(wowee::ui::padExtraBindings());
    return keys;
}

void seedBindingDefaults() {
    auto& keys = bindingKeys();
    if (keys.empty()) keys = defaultBindingKeys();
}

/// The command list the emitter built, or zero if bindings.xml never loaded.
int bindingCount(lua_State* L) {
    lua_getglobal(L, "__WoweeBindings");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return 0; }
    const int n = static_cast<int>(lua_objlen(L, -1));
    lua_pop(L, 1);
    return n;
}

/// The command at a one-based position, empty when out of range.
std::string bindingAt(lua_State* L, int index) {
    lua_getglobal(L, "__WoweeBindings");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return ""; }
    lua_rawgeti(L, -1, index);
    const char* s = lua_tostring(L, -1);
    std::string out = s ? s : "";
    lua_pop(L, 2);
    return out;
}

}  // namespace

bool cursorTurnedOffByBinding() { return cursorBitCleared(); }

bool clientActsOnBinding(const std::string& command) {
    // What the client performs without a binding's script: its panels, asked
    // of the list that keeps their keys in step, and the movement, chat and
    // menu keys it reads every frame. A pad button bound to one presses that
    // key (dispatchPadKey).
    for (const auto& live : kLiveBindings) {
        if (command == live.command) return true;
    }
    static constexpr const char* kClientAnswers[] = {
        "MOVEFORWARD", "MOVEBACKWARD", "TURNLEFT", "TURNRIGHT", "STRAFELEFT", "STRAFERIGHT",
        "JUMP", "SITORSTAND", "TOGGLEAUTORUN", "TOGGLEGAMEMENU", "OPENCHAT", "OPENCHATSLASH",
        "SCREENSHOT", "NAMEPLATES", "FRIENDNAMEPLATES", "ALLNAMEPLATES",
    };
    for (const char* name : kClientAnswers) {
        if (command == name) return true;
    }
    return false;
}

bool clientReadsBindingKey(const std::string& command, const std::string& key) {
    if (const auto live = liveKeyFor(command)) return *live == key;
    return clientReadsKey(command, key);
}

int clientImGuiKeyForBinding(const std::string& command) {
    for (const auto& live : kLiveBindings) {
        if (command != live.command) continue;
        return static_cast<int>(
            wowee::ui::KeybindingManager::getInstance().getKeyForAction(live.action));
    }
    return 0;
}

// This whole family - GetBinding, GetBindingKey, GetBindingAction, SetBinding -
// is called by the binding panel with a mode as its last argument, and the
// client's own line says so: "Usage: GetBinding(index[, mode])" (0x0055e8d0),
// which takes 1..4, clamps it, and defaults to the first when the argument is
// left out. That mode selects one of four binding tables, and this client keeps
// one table for every mode. It can get away with that because the installed
// panel only ever asks for one: the two places that open it set
// KeyBindingFrame.mode = 1 (gamemenuframe.xml:133, macoptionsframe.xml:519) and
// nothing in the tree changes it again, so mode 1 is the only table either
// client is pointed at - and a panel with no way to name another mode cannot
// show the tables this one does not keep.
static int lua_GetBindingKey(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetBindingKey(\"COMMAND\"[, mode])");   // 0x0055e9b0
    seedBindingDefaults();
    const std::string command = luaL_checkstring(L, 1);
    // 0x0055e9b0 pushes each key bound to the command (0x0055e750 by index
    // until none) and nothing else: no value at all for an unbound command,
    // one for a command with one key - not a pair padded with nils - and
    // three for one with three.
    if (auto live = liveKeyFor(command); live && !bindingKeys().hasKey(command, *live)) {
        lua_pushstring(L, live->c_str());
        return 1;
    }
    const std::vector<std::string> keys = bindingKeys().keysOf(command);
    if (!lua_checkstack(L, static_cast<int>(keys.size()))) return 0;
    for (const std::string& key : keys) lua_pushstring(L, key.c_str());
    return static_cast<int>(keys.size());
}

// GetBindingAction(key[, checkOverride]) → command, or "" for a key that
// holds nothing; with checkOverride, its override first.
//
// Empty rather than nil, which is what the real client answers and what the
// interface is written against. Blizzard's key binding panel reads it as
//
//     local oldAction = GetBindingAction(keyPressed, KeyBindingFrame.mode);
//     if ( oldAction ~= "" and oldAction ~= KeyBindingFrame.selected ) then
//         local key1, key2 = GetBindingKey(oldAction, ...)
//
// and nil is not equal to "", so a nil sent the panel into that branch with
// nil in hand: "bad argument #1 to 'GetBindingKey' (string expected, got
// nil)", thrown out of OnKeyDown before the new binding was ever set. Every
// attempt to bind a key that was not already bound to something failed that
// way - a controller button being the case where that is always true.
static int lua_GetBindingAction(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetBindingAction(\"KEY\"[, checkOverride][, mode])");   // 0x00562550
    seedBindingDefaults();
    const std::string key = luaL_checkstring(L, 1);
    // checkOverride (0x00562490): the key's overrides answer first.
    if (luaClientSwitchArg(L, 2, false)) {
        if (const auto over = overrideBindings().lookup(key)) {
            lua_pushstring(L, over->c_str());
            return 1;
        }
    }
    lua_pushstring(L, bindingKeys().commandOf(key).c_str());
    return 1;
}

// GetBindingByKey(key[, mode]) (0x005625f0): the command a key runs, its own
// or the one it has with fewer of its modifiers. StaticPopup_OnKeyDown asks it
// of every key pressed while a popup is up (GetBindingFromClick). This client
// has one set of bindings and the overrides over it, which the mode would pick
// from.
static int lua_GetBindingByKey(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetBindingByKey(\"action\"[, mode])");
    seedBindingDefaults();
    std::string key = lua_tostring(L, 1);
    for (char& c : key) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    for (const std::string& chord : ui::bindingChords(key)) {
        std::string command;
        if (const auto over = overrideBindings().lookup(chord)) command = *over;
        if (command.empty()) command = bindingKeys().commandOf(chord);
        if (command.empty() || (!ui::bindsDirectly(command) && !bindingKeys().knows(command))) continue;
        lua_pushstring(L, command.c_str());
        return 1;
    }
    return 0;
}

// GetNumBindings() → how many rows the list has, headers included
static int lua_GetNumBindings(lua_State* L) {
    lua_pushinteger(L, bindingCount(L));
    return 1;
}

// GetBinding(index) → command, then each of its keys (0x0055e8d0: the
// command, then 0x0055e750 by index until none - no nils padded). A header
// row is a command like "HEADER_MOVEMENT" with no keys, which is how the UI
// tells the two apart.
static int lua_GetBinding(lua_State* L) {
    seedBindingDefaults();
    const int index = static_cast<int>(luaL_checkinteger(L, 1));
    const std::string command = bindingAt(L, index);
    if (command.empty()) { lua_pushnil(L); return 1; }
    lua_pushstring(L, command.c_str());
    if (auto live = liveKeyFor(command); live && !bindingKeys().hasKey(command, *live)) {
        lua_pushstring(L, live->c_str());
        return 2;
    }
    const std::vector<std::string> keys = bindingKeys().keysOf(command);
    if (!lua_checkstack(L, static_cast<int>(keys.size()))) return 1;
    for (const std::string& key : keys) lua_pushstring(L, key.c_str());
    return 1 + static_cast<int>(keys.size());
}

// SetBinding(key, command) → true. A nil command clears whatever holds the key,
// which is how the UI unbinds.
static bool bindKey(lua_State* L, const std::string& key, const char* command);

static int lua_SetBinding(lua_State* L) {
    const std::string key = luaL_checkstring(L, 1);
    const char* command = lua_isnoneornil(L, 2) ? nullptr : luaL_checkstring(L, 2);
    // 0x00563520: 1 when bound, else nil (0x0084e280) - one value either way.
    luaPushOneOrNil(L, bindKey(L, key, command));
    return 1;
}

/// The key to the command, or to nothing (0x00562ed0). False when the taint
/// check refuses, which is the only refusal this client's bindings have.
static bool bindKey(lua_State* L, const std::string& key, const char* command) {
    seedBindingDefaults();
    // 0x00563520 -> 0x00562ed0, which asks the taint check (kind 0xd: not
    // insecure code in combat lockdown).
    if (!taint::allowed(L, 0xd)) return false;

    // A key belongs to one command at a time, so it leaves the one that had it
    // before it joins another (0x00562ed0 keeps the bindings per key); the
    // command it joins gets it as its last key, however many it has
    // (0x0055e7e0) - T593: a third key no longer takes the second's place.
    auto& keys = bindingKeys();
    const std::string previous = keys.commandOf(key);
    const std::string wanted = command ? command : "";
    if (!previous.empty() && previous != wanted) {
        keys.unbind(key);
        // The command that just lost the key has to be told, not only the
        // one that gained it, or the client answers to both. What it
        // answers to now is its first key left.
        pushBindingToClient(previous, keys.firstKeyOf(previous));
    }
    if (command) {
        keys.bind(key, command);
        pushBindingToClient(command, keys.firstKeyOf(command));
    }
    // Six frames wait on this, the action buttons among them: it is what
    // redraws the little key printed in the corner. Without it a rebind takes
    // effect while every button goes on showing the old key.
    if (auto* gh = getGameHandler(L)) gh->fireAddonEvent("UPDATE_BINDINGS", {});
    return true;
}

/// SetBindingSpell, SetBindingItem and SetBindingMacro (0x005635e0,
/// 0x00563700, 0x00563820): the key to "SPELL name", "ITEM name" or
/// "MACRO name" - the commands the binding dispatch casts, uses or runs
/// itself (0x00563150) - and 1, or nil when the binding was refused. The
/// optional mode is the binding set; this client keeps one.
static int setBindingWithPrefix(lua_State* L, const char* prefix, const char* usage) {
    if (!lua_isstring(L, 1) || !lua_isstring(L, 2)) return luaL_error(L, "%s", usage);
    const std::string command = std::string(prefix) + lua_tostring(L, 2);
    if (bindKey(L, lua_tostring(L, 1), command.c_str())) lua_pushnumber(L, 1);
    else lua_pushnil(L);
    return 1;
}
static int lua_SetBindingSpell(lua_State* L) {
    return setBindingWithPrefix(L, "SPELL ", "Usage: SetBindingSpell(\"KEY\", \"spellname\"[, mode])");
}
static int lua_SetBindingItem(lua_State* L) {
    return setBindingWithPrefix(L, "ITEM ", "Usage: SetBindingItem(\"KEY\", \"itemname\"[, mode])");
}
static int lua_SetBindingMacro(lua_State* L) {
    return setBindingWithPrefix(L, "MACRO ",
                                "Usage: SetBindingMacro(\"KEY\", \"macroname\"|macroid[, mode])");
}

/// SetBindingClick(key, buttonName [, mouseButton [, mode]]) (0x00563940):
/// the key to "CLICK buttonName:mouseButton", LeftButton when none is named,
/// so pressing the key clicks that button.
static int lua_SetBindingClick(lua_State* L) {
    if (!lua_isstring(L, 1) || !lua_isstring(L, 2)) {
        return luaL_error(L, "Usage: SetBindingClick(\"KEY\", \"buttonName\"[, \"mouseButton\"][, mode])");
    }
    const char* mouse = lua_isstring(L, 3) ? lua_tostring(L, 3) : "LeftButton";
    const std::string command = std::string("CLICK ") + lua_tostring(L, 2) + ":" + mouse;
    if (bindKey(L, lua_tostring(L, 1), command.c_str())) lua_pushnumber(L, 1);
    else lua_pushnil(L);
    return 1;
}

static void writeBindingsFile(int set, const BindingKeyMap& keys) {
    const std::string path = bindingsFilePath(set);
    if (path.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(
        std::filesystem::path(path).parent_path(), ec);
    std::ofstream out(path, std::ios::trunc);
    if (!out) {
        LOG_WARNING("Could not write the key bindings to ", path);
        return;
    }
    for (const std::string& command : keys.commands()) {
        // Two keys to a line, the second empty when there is no second key,
        // so a command that lost one is recorded as having lost it. A command
        // with more keys goes on with more lines of two: the format files of
        // earlier builds have, which reads them back in order (readBindingSet).
        const std::vector<std::string> bound = keys.keysOf(command);
        size_t at = 0;
        do {
            const std::string first = at < bound.size() ? bound[at] : std::string();
            const std::string second = at + 1 < bound.size() ? bound[at + 1] : std::string();
            out << command << "=" << first << "," << second << "\n";
            at += 2;
        } while (at < bound.size());
    }
}

/// A set as it was saved (binding_sets.hpp), over the default keys.
static BindingKeyMap readBindingSet(int asked) {
    BindingKeyMap keys = defaultBindingKeys();
    const int set = bindingSetRead(asked, bindingSetKept(1), bindingSetKept(2));
    if (set == 0) return keys;
    std::ifstream in(bindingsFilePath(set));
    std::vector<std::array<std::string, 3>> saved;
    std::string line;
    while (in && std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string rest = line.substr(eq + 1);
        // Between the keys; a key of a comma is one too.
        const size_t comma = rest.find(',', rest.rfind(',', 0) == 0 && rest.size() > 1 && rest[1] == ',' ? 1 : 0);
        saved.push_back({line.substr(0, eq), rest.substr(0, comma),
                         comma == std::string::npos ? std::string() : rest.substr(comma + 1)});
    }
    // Written before the default keys were the client's: O stood on the
    // guild's tab, and what is saved of it is that default.
    const bool known = std::any_of(saved.begin(), saved.end(),
                                   [](const auto& row) { return row[0] == "TOGGLESOCIAL"; });
    for (const auto& row : saved) {
        if (!known && row[0] == "TOGGLEGUILDTAB" && row[1] == "O") continue;
        keys.clearCommand(row[0]);
    }
    for (const auto& row : saved) {
        if (!known && row[0] == "TOGGLEGUILDTAB" && row[1] == "O") continue;
        placeBindingKey(keys, row[1], row[0]);
        placeBindingKey(keys, row[2], row[0]);
    }
    return keys;
}

/// The keys from here on.
static void takeBindings(lua_State* L, BindingKeyMap keys) {
    bindingKeys() = std::move(keys);
    // What was loaded is what the client should answer to, not what it started
    // with.
    for (const auto& live : kLiveBindings)
        pushBindingToClient(live.command, bindingKeys().firstKeyOf(live.command));
    if (auto* gh = getGameHandler(L)) gh->fireAddonEvent("UPDATE_BINDINGS", {});
}

// SaveBindings(which) (0x005640c0): the keys as the account's set or the
// character's, which is the one from then on; with the account's the character
// has none of its own. The set is the current one before the copy's taint
// check (0x005640c0 writes +0x124, then 0x00562b80 refuses): a refused save
// still moves GetCurrentBindingSet, it only writes nothing.
static int lua_SaveBindings(lua_State* L) {
    const int set = bindingSetSaved(lua_tonumber(L, 1));
    if (set == 0) return luaL_error(L, "Usage: SaveBindings(1||2)");
    currentBindingSet() = set == 2 && characterBindingsPath().empty() ? 1 : set;
    if (!taint::allowed(L, 0xd)) return 0;   // 0x00562b80
    seedBindingDefaults();
    writeBindingsFile(currentBindingSet(), bindingKeys());
    if (set == 1 && !characterBindingsPath().empty()) {
        std::error_code ec;
        std::filesystem::remove(characterBindingsPath(), ec);
    }
    return 0;
}

// LoadBindings(which) (0x00564070): the default keys (0), or what was saved on
// top of them (0x00562b80).
static int lua_LoadBindings(lua_State* L) {
    const int which = static_cast<int>(lua_tonumber(L, 1));
    if (which > 2) return luaL_error(L, "Usage: LoadBindings(0||1||2)");
    if (!taint::allowed(L, 0xd)) return 0;   // 0x00562b80
    takeBindings(L, readBindingSet(which));
    return 0;
}

void beginBindings(lua_State* L, const std::string& characterPath) {
    characterBindingsPath() = characterPath;
    currentBindingSet() = bindingSetAtLogin(bindingSetKept(2));
    takeBindings(L, readBindingSet(currentBindingSet()));
}

std::string accountBindingsText(bool perCharacter) {
    // bindings-cache.wtf as 0x0055f1b0 writes it: the keys that are not on
    // their default, which is all the original reads back over its defaults.
    // The character's only while it has a set of its own (0x0055f3a0).
    if (perCharacter && (currentBindingSet() != 2 || !bindingSetKept(2))) return {};
    return bindingsCacheText(defaultBindingKeys(), readBindingSet(perCharacter ? 2 : 1));
}

void applyAccountBindingsText(lua_State* L, bool perCharacter, const std::string& text) {
    // The realm's copy replaces the keys here, and is saved as them. Read over
    // the defaults (0x005641c0): the original's copy names only the keys moved
    // off them, and taking it as the whole list unbound everything else - Z
    // among them, which left TOGGLESHEATH on no key at all.
    seedBindingDefaults();
    const int set = perCharacter ? 2 : 1;
    if (perCharacter && characterBindingsPath().empty()) return;
    if (perCharacter && text.empty()) {
        std::error_code ec;
        std::filesystem::remove(characterBindingsPath(), ec);
    } else {
        writeBindingsFile(set, bindingsFromCacheText(defaultBindingKeys(), text));
    }
    currentBindingSet() = bindingSetAtLogin(bindingSetKept(2));
    if (!perCharacter && currentBindingSet() != 1) return;
    BindingKeyMap keys = readBindingSet(currentBindingSet());
    for (const std::string& command : bindingKeys().commands())
        if (!keys.knows(command)) pushBindingToClient(command, "");
    bindingKeys() = std::move(keys);
    for (const std::string& command : bindingKeys().commands())
        pushBindingToClient(command, bindingKeys().firstKeyOf(command));
    // 0x00564310 -> 0x00562d60 once the bindings are in: a key bound to
    // TOGGLEMOUSE (0x0055e750) turns the cursor off.
    if (!bindingKeys().keysOf("TOGGLEMOUSE").empty()) cursorBitCleared() = true;
    if (auto* gh = getGameHandler(L)) gh->fireAddonEvent("UPDATE_BINDINGS", {});
}

/// __WoweeBindDefault(command, key): a Bindings.xml's default (0x00564470 ->
/// 0x00562ed0), where the key is on nothing and the command was never bound.
static int lua_WoweeBindDefault(lua_State* L) {
    seedBindingDefaults();
    auto& keys = bindingKeys();
    const std::string command = luaL_checkstring(L, 1), key = luaL_checkstring(L, 2);
    if (keys.knows(command)) return 0;
    if (!keys.commandOf(key).empty()) return 0;
    keys.bind(key, command);
    return 0;
}

// RunBinding(command, keystate) → runs what bindings.xml says the command does.
//
// 0x0055fad0: "up", whatever its case, is a release; anything else and nothing
// at all a press. 0x0055f860 then runs a release only of a binding declared
// runOnUp (+0x20). The stack splitter runs the binding of each key it does not
// use itself, press and release, and a window's key opened it and closed it.
static int lua_RunBinding(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: RunBinding(\"COMMAND\")");
    const std::string command = lua_tostring(L, 1);
    bool up = false;
    if (lua_isstring(L, 2)) {
        std::string state = lua_tostring(L, 2);
        toLowerInPlace(state);
        up = state == "up";
    }
    if (up) {
        taint::Quiet quiet;
        lua_getglobal(L, "__WoweeBindingRunOnUp");
        bool onUp = false;
        if (lua_istable(L, -1)) {
            lua_getfield(L, -1, command.c_str());
            onUp = lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
        if (!onUp) return 0;
    }

    // Run under the caller's own taint (0x0055fad0 hands 0x0055f860 the
    // running one), the script found without tainting it further.
    const int caller = taint::current();
    {
        taint::Quiet quiet;
        lua_getglobal(L, "__WoweeBindingScripts");
        if (!lua_istable(L, -1)) { lua_pop(L, 1); return 0; }
        lua_getfield(L, -1, command.c_str());
        if (!lua_isfunction(L, -1)) { lua_pop(L, 2); return 0; }
    }
    lua_pushstring(L, up ? "up" : "down");
    int rc = 0;
    {
        taint::Scope binding(caller);
        rc = lua_pcall(L, 1, 0, 0);
    }
    if (rc != 0) {
        LOG_WARNING("Binding ", command, " failed: ",
                    lua_tostring(L, -1) ? lua_tostring(L, -1) : "?");
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return 0;
}
// The override-binding family, none of which this client implements - only
// the Click variant was ever *bound*, and the other four raised. They are
// reached from restrictedframes.lua, the secure-frame machinery behind action
// buttons and unit frames, so a raise there breaks the frame rather than the
// binding. Bound alongside it, doing the same nothing.
//
// What they do ask is the taint check (0x00563480 and 0x005604f0, kind 0xd:
// not insecure code in combat lockdown), and that is kept: its refusal is
// an event the interface hears.
OverrideBindings& overrideBindings() {
    static OverrideBindings store;
    return store;
}

namespace {

/// 0x00563480: the override is put over the key unless the taint check
/// refuses (kind 0xd); a command that is nil or empty takes the owner's away
/// (0x005603d0).
void putOverride(lua_State* L, bool priority, const std::string& command) {
    if (!taint::allowed(L, 0xd)) return;
    overrideBindings().set(lua_topointer(L, 1), priority, lua_tostring(L, 3), command);
}

/// The owner a frame (a table) and the key a string, as each of them asks.
bool overrideArgsOk(lua_State* L) {
    return lua_type(L, 1) == LUA_TTABLE && lua_isstring(L, 3);
}

}  // namespace

/// SetOverrideBinding(owner, isPriority, "KEY"[, "COMMAND"]) (0x00563a90).
static int lua_SetOverrideBinding(lua_State* L) {
    if (!overrideArgsOk(L))
        return luaL_error(L, "Usage: SetOverrideBinding(owner, isPriority, \"KEY\"[, \"COMMAND\"])");
    const char* command = lua_isstring(L, 4) ? lua_tostring(L, 4) : "";
    putOverride(L, luaClientSwitchArg(L, 2, false), command);
    return 0;
}

/// The Spell, Item and Macro forms (0x00563b80, 0x00563cb0, 0x00563de0):
/// the name after its command's prefix; the name is not optional.
template <const char* Prefix, const char* Usage>
static int lua_SetOverrideBindingNamed(lua_State* L) {
    if (!overrideArgsOk(L) || !lua_isstring(L, 4)) return luaL_error(L, "%s", Usage);
    putOverride(L, lua_toboolean(L, 2) != 0, std::string(Prefix) + lua_tostring(L, 4));
    return 0;
}
constexpr char kSpellPrefix[] = "SPELL ";
constexpr char kItemPrefix[] = "ITEM ";
constexpr char kMacroPrefix[] = "MACRO ";
constexpr char kSpellUsage[] = "Usage: SetOverrideBindingSpell(owner, isPriority, \"KEY\", \"spellname\")";
constexpr char kItemUsage[] = "Usage: SetOverrideBindingItem(owner, isPriority, \"KEY\", \"itemname\")";
constexpr char kMacroUsage[] =
    "Usage: SetOverrideBindingMacro(owner, isPriority, \"KEY\", \"macroname\"|macroid)";
static int lua_SetOverrideBindingSpell(lua_State* L) {
    return lua_SetOverrideBindingNamed<kSpellPrefix, kSpellUsage>(L);
}
static int lua_SetOverrideBindingItem(lua_State* L) {
    return lua_SetOverrideBindingNamed<kItemPrefix, kItemUsage>(L);
}
static int lua_SetOverrideBindingMacro(lua_State* L) {
    return lua_SetOverrideBindingNamed<kMacroPrefix, kMacroUsage>(L);
}

/// SetOverrideBindingClick(owner, isPriority, "KEY", "buttonName"[,
/// "mouseButton"]) (0x00563f10): "CLICK button:mouseButton", LeftButton when
/// none is named.
static int lua_SetOverrideBindingClick(lua_State* L) {
    if (!overrideArgsOk(L) || !lua_isstring(L, 4))
        return luaL_error(L, "Usage: SetOverrideBindingClick(owner, isPriority, \"KEY\", \"buttonName\"[, "
                             "\"mouseButton\"])");
    const char* mouse = lua_isstring(L, 5) ? lua_tostring(L, 5) : "LeftButton";
    putOverride(L, lua_toboolean(L, 2) != 0, std::string("CLICK ") + lua_tostring(L, 4) + ":" + mouse);
    return 0;
}

/// SetMouselookOverrideBinding("key", "binding" or nil) (0x005fd550 ->
/// 0x005fd440): what the key runs while the mouse looks, under the taint
/// check (kind 0xd); nil takes it away.
/// IsLoggedIn() (0x0060a450): 1 once this interface has seen the world
/// entered, nil before - while it loads, and after a reload until the world
/// is entered again.
static int lua_IsLoggedIn(lua_State* L) {
    lua_getfield(L, LUA_REGISTRYINDEX, "wowee_logged_in");
    const bool in = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    if (in) lua_pushnumber(L, 1);
    else lua_pushnil(L);
    return 1;
}

/// GetPetActionsUsable() (0x005d53c0): 1 where the pet answers its actions
/// (0x005d3e80), else nil. A stub answering false here greyed out every pet
/// action button however the pet stood.
static int lua_GetPetActionsUsable(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (gh && gh->petActionsUsable()) lua_pushnumber(L, 1);
    else lua_pushnil(L);
    return 1;
}

static int lua_SetMouselookOverrideBinding(lua_State* L) {
    if (!lua_isstring(L, 1))
        return luaL_error(L, "Usage: SetMouselookOverrideBinding(\"key\", \"binding\" or nil)");
    if (!taint::allowed(L, 0xd)) return 0;
    overrideBindings().setMouselook(lua_tostring(L, 1), lua_isstring(L, 2) ? lua_tostring(L, 2) : "");
    return 0;
}

/// ClearOverrideBindings(owner) (0x00560560 -> 0x005604f0).
static int lua_ClearOverrideBindings(lua_State* L) {
    if (lua_type(L, 1) != LUA_TTABLE) return luaL_error(L, "Usage: ClearOverrideBindings(owner)");
    if (!taint::allowed(L, 0xd)) return 0;
    overrideBindings().clear(lua_topointer(L, 1));
    return 0;
}

// Frame methods: SetPoint, SetSize, SetWidth, SetHeight, GetWidth, GetHeight, GetCenter, SetAlpha, GetAlpha

namespace {
lua_State* g_modifiedClickState = nullptr;
}  // namespace

void setModifiedClickState(lua_State* L) { g_modifiedClickState = L; }

bool modifiedClickHeld(const std::string& action) {
    if (!g_modifiedClickState) return false;
    const std::string binding = modifiedClickBinding(g_modifiedClickState, action);
    return binding.empty() ? shiftHeld() : modifiersHeldFor(binding);
}

void registerActionLuaAPI(lua_State* L) {
    setModifiedClickState(L);
    static const struct { const char* name; lua_CFunction func; } api[] = {
                {"HasAction",           lua_HasAction},
                // A macro's name, which only a macro has; ActionButton_Update
                // shows it under the icon and expects nothing for a spell.
                // GetActionText(slot) → the name written under the button.
                //
                // Only a macro has one, which is what the action button draws
                // in its Name font string - so with nil answered for every slot
                // a bar full of macros was a row of nameless icons, all of them
                // the same question mark unless the player had picked an icon.
                // The names were there: GetMacroInfo has been reading them off
                // the same handler all along.
                {"GetActionText", [](lua_State* L) -> int {
            // 0x005a7d90
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: GetActionText(slot)");
            auto* gh = getGameHandler(L);
            const int slot = static_cast<int>(luaL_optnumber(L, 1, 0)) - 1;
            if (!gh || slot < 0) { lua_pushnil(L); return 1; }
            const auto& bar = gh->getActionBar();
            if (slot >= static_cast<int>(bar.size())) { lua_pushnil(L); return 1; }
            const auto& action = bar[static_cast<size_t>(slot)];
            // An equipment set's slot shows the set's name (0x005ae5c0 +0x114).
            if (action.type == game::ActionBarSlot::EQUIPMENT_SET) {
                for (const auto& set : gh->getEquipmentSets()) {
                    if (set.setId == action.id) { lua_pushstring(L, set.name.c_str()); return 1; }
                }
                lua_pushnil(L);
                return 1;
            }
            if (action.type != game::ActionBarSlot::MACRO) { lua_pushnil(L); return 1; }
            const std::string name = gh->getMacroName(action.id);
            if (name.empty()) { lua_pushnil(L); return 1; }
            lua_pushstring(L, name.c_str());
            return 1;
        }},
                // ActionHasRange(slot) (0x005a9cf0 -> 0x005a95e0): 1 when the
                // spell the slot casts - its own, a pet's, an item's use
                // spell or what a macro shows - has a minimum or maximum
                // range, nil otherwise.
                {"ActionHasRange",      [](lua_State* L) -> int {
                    luaPushOneOrNil(L, lua_isnumber(L, 1) && actionHasRange(L, luaToClientInt(L, 1) - 1));
                    return 1;
                }},
                {"GetActionTexture",    lua_GetActionTexture},
                {"GetActionAutocast",   lua_GetActionAutocast},
                {"__WoweeUpdateShownMacros", lua_WoweeUpdateShownMacros},
                {"IsCurrentAction",     lua_IsCurrentAction},
                {"IsUsableAction",      lua_IsUsableAction},
                {"IsActionInRange",     lua_IsActionInRange},
                {"GetActionInfo",       lua_GetActionInfo},
                {"GetActionCount",      lua_GetActionCount},
                {"GetActionCooldown",   lua_GetActionCooldown},
                {"UseAction",           lua_UseAction},
                {"PickupAction",        lua_PickupAction},
                {"PlaceAction",         lua_PlaceAction},
                {"PickupEquipmentSet",  lua_PickupEquipmentSet},
                {"PickupEquipmentSetByName", lua_PickupEquipmentSetByName},
                {"PickupSpell",         lua_PickupSpell},
                {"PickupCompanion",     lua_PickupCompanion},
                {"PickupGuildBankItem", lua_PickupGuildBankItem},
                {"PlaceGlyphInSocket",  lua_PlaceGlyphInSocket},
                {"SplitGuildBankItem",  lua_SplitGuildBankItem},
                {"PickupSpellBookItem", lua_PickupSpellBookItem},
                {"PickupContainerItem", lua_PickupContainerItem},
                {"PickupItem",          lua_PickupItem},
                // The totem bar's summon flyout calls these two from its
                // OnClick and OnLeave, and nothing in this interface defines
                // them - not multicastactionbarframe.lua beside the XML that
                // calls them, not anywhere. An upstream gap rather than one of
                // this client's, but the raise lands here all the same, and it
                // lands on a shaman clicking their own totem bar.
                //
                // Answered with nothing, which makes the button inert. There
                // is no honest alternative: the missing function is what would
                // have decided which totem the flyout chose, and inventing one
                // would summon whatever this guessed.
                {"MultiCastSummonSpellButtonFlyoutButton_OnClick", lua_ReturnNothing2},
                {"MultiCastSummonSpellButtonFlyoutButton_OnLeave", lua_ReturnNothing2},
                {"PickupInventoryItem", lua_PickupInventoryItem},
                {"PickupBagFromSlot",   lua_PickupBagFromSlot},
                {"ClickSendMailItemButton", lua_ClickSendMailItemButton},
                {"ClickPetitionButton", lua_ClickPetitionButton},
                {"TurnInPetition",      lua_TurnInPetition},
                {"ClearCursor",         lua_ClearCursor},
                {"GetCursorInfo",       lua_GetCursorInfo},
                {"PickupPetAction",     lua_PickupPetAction},
                {"CursorHasItem",       lua_CursorHasItem},
                {"CursorHasSpell",      lua_CursorHasSpell},
                {"CursorHasMoney",      lua_CursorHasMoney},
                {"CursorHasMacro",      lua_CursorHasMacro},
                {"DeleteCursorItem",    lua_DeleteCursorItem},
                {"DropItemOnUnit",     lua_DropItemOnUnit},
                {"AutoEquipCursorItem", lua_AutoEquipCursorItem},
                {"EquipCursorItem",     lua_EquipCursorItem},
                {"IsModifiedClick",     lua_IsModifiedClick},
                {"GetModifiedClick",    lua_GetModifiedClick},
                {"SetModifiedClick",    lua_SetModifiedClick},
                {"GetNumModifiedClickActions", lua_GetNumModifiedClickActions},
                {"GetModifiedClickAction", lua_GetModifiedClickAction},
                {"GetMouseButtonName",  lua_GetMouseButtonName},
                // Macros. The client has stored their text all along and
                // persisted it per character; only the interface's way in was
                // missing, so GetNumMacros answered zero and the panel opened
                // empty over a full set.
                //
                // The account's and the character's (macro_list), which is what
                // GetNumMacros reports and what CreateMacro's perCharacter flag
                // chooses between.
                {"GetNumMacros",        [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            int global = 0, perChar = 0;
            if (gh) {
                for (uint32_t id : gh->getMacroIds()) {
                    if (game::macro_list::perCharacter(id)) ++perChar; else ++global;
                }
            }
            lua_pushnumber(L, global);
            lua_pushnumber(L, perChar);
            return 2;
        }},
                // SecureCmdOptionParse("options") (0x00564ae0) → the text of
                // the first clause whose conditions hold and the unit its
                // passing group names (nil for none); nothing when no clause
                // applies. The macro conditions as the client evaluates them
                // (game::macro_options, 0x005f0df0).
                {"SecureCmdOptionParse", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: SecureCmdOptionParse(\"options\")");
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const std::string options = lua_tostring(L, 1);
            LuaMacroOptionState state(L, *gh);
            std::string result, unit;
            if (!game::macro_options::parse(options, state, result, unit)) return 0;
            lua_pushstring(L, result.c_str());
            if (unit.empty()) lua_pushnil(L); else lua_pushstring(L, unit.c_str());
            return 2;
        }},
                // GetMacroBody(index or name) (0x00566f40) → the text.
                {"GetMacroBody",        [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const uint32_t id = macroArg(L, gh, 1);
            if (id == 0) return 0;
            lua_pushstring(L, gh->getMacroText(id).c_str());
            return 1;
        }},
                // GetMacroIndexByName(name) (0x005666a0) → the index of the
                // macro of that name without case, 0 for none.
                {"GetMacroIndexByName", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetMacroIndexByName(name)");
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? macroIndex(L, game::macro_list::byName(gh->macroList(), lua_tostring(L, 1))) : 0);
            return 1;
        }},
                // GetMacroSpell(index or name) (0x00567450) → the name and
                // rank of the spell the macro shows, or nil, nil.
                {"GetMacroSpell",       [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const MacroShown* m = macroShown(L, gh, macroArg(L, gh, 1));
            if (!m) return 0;
            gh->loadSpellNameCache();
            const auto it = m->result.spell > 0
                ? gh->spellNameCacheRef().find(static_cast<uint32_t>(m->result.spell))
                : gh->spellNameCacheRef().end();
            if (it == gh->spellNameCacheRef().end()) {
                lua_pushnil(L);
                lua_pushnil(L);
                return 2;
            }
            lua_pushstring(L, it->second.name.c_str());
            lua_pushstring(L, it->second.rank.c_str());
            return 2;
        }},
                // GetMacroItem(index or name) (0x00567200) → the name and link
                // of the item the macro shows, once the item is known.
                {"GetMacroItem",        [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const MacroShown* m = macroShown(L, gh, macroArg(L, gh, 1));
            if (!m || m->result.item == 0) return 0;
            const auto* info = gh->getItemInfo(m->result.item);
            if (!info || !info->valid) {
                gh->ensureItemInfo(m->result.item);
                return 0;
            }
            // One the player carries is named and linked as that item
            // (0x00754a20 -> 0x00707c20, 0x0061e3a0): its rolled suffix, its
            // enchant and its gems; else the template's (0x00706d70,
            // 0x0061e360).
            const game::ItemDef* carried = nullptr;
            gh->getInventory().forEachCarried([&](const game::ItemDef& d) {
                if (!carried && d.itemId == m->result.item) carried = &d;
            });
            if (carried && carried->guid != 0) {
                game::ItemLinkInstance inst = gh->itemLinkInstance(carried->guid);
                if (inst.randomPropertyId == 0) inst.randomPropertyId = carried->randomPropertyId;
                const std::string name = gh->itemNameWithProperty(info->name, inst.randomPropertyId);
                lua_pushstring(L, name.c_str());
                lua_pushstring(L, game::itemChatLink(m->result.item, info->quality, name, inst,
                                                     gh->getPlayerLevel()).c_str());
                return 2;
            }
            lua_pushstring(L, info->name.c_str());
            lua_pushstring(L, game::buildItemLink(m->result.item, info->quality, info->name,
                                                  gh->getPlayerLevel()).c_str());
            return 2;
        }},
                // SetMacroSpell(index or name, spell [, unit]) (0x00567320) and
                // SetMacroItem(index or name, item [, unit]) (0x005670d0): what
                // the macro shows, set rather than read from its text, and kept
                // until its text is read again - the macro stops following its
                // conditions. 1 when it names something, else nil.
                {"SetMacroSpell",       [](lua_State* L) -> int {
            return setMacroShown(L, false);
        }},
                {"SetMacroItem",        [](lua_State* L) -> int {
            return setMacroShown(L, true);
        }},
                // GetMacroInfo(index or name) (0x00566eb0) → name, icon, body;
                // nothing for no macro.
                {"GetMacroInfo",        [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const uint32_t id = macroArg(L, gh, 1);
            if (id == 0) return 0;
            const std::string name = gh->getMacroName(id);
            // The texture as 0x00566ac0 gives it: the question mark shows
            // what the macro casts.
            const std::string icon = macroTexture(L, gh, id);
            lua_pushstring(L, name.c_str());
            lua_pushstring(L, icon.c_str());
            lua_pushstring(L, gh->getMacroText(id).c_str());
            return 3;
        }},
                // CreateMacro(name, iconIndex, body, perCharacter) (0x00568160)
                // → the new macro's index; raises for no name and for a half
                // that is full.
                {"CreateMacro",         [](lua_State* L) -> int {
            if (!lua_isstring(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: CreateMacro(name, iconIndex, body, perCharacter)");
            // The macro verbs ask the taint check (0x00568160, 0x00566fa0,
            // 0x00566f70: kind 0xc - not insecure code in combat lockdown).
            if (!taint::allowed(L, 0xc)) return 0;
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const std::string name = lua_tostring(L, 1);
            if (name.empty()) return luaL_error(L, "CreateMacro() failed, no name specified");
            const uint32_t id = game::macro_list::newId(gh->macroList(), luaClientSwitchArg(L, 4, false));
            if (id == 0) return luaL_error(L, "CreateMacro() failed, already have %d macros", 36);
            gh->setMacroText(id, lua_isstring(L, 3) ? lua_tostring(L, 3) : "");
            gh->setMacroMeta(id, name, macroIconArg(L, 2).value_or(std::string()));
            // 0x00568020 -> 0x00566240: the lists rebuilt and UPDATE_MACROS.
            gh->fireAddonEvent("UPDATE_MACROS", {});
            lua_pushnumber(L, macroIndex(L, id));
            return 1;
        }},
                // EditMacro(index or name [, name [, iconIndex [, body]]])
                // (0x00566fa0) → the macro's index, which its new name may
                // have moved; 0 for no macro. Each part is optional and nil
                // means "leave it".
                {"EditMacro",           [](lua_State* L) -> int {
            if (!taint::allowed(L, 0xc)) return 0;   // see CreateMacro
            auto* gh = getGameHandler(L);
            const uint32_t id = macroArg(L, gh, 1);
            if (id != 0) {
                const std::string name = lua_isstring(L, 2) ? lua_tostring(L, 2) : gh->getMacroName(id);
                const std::string icon = macroIconArg(L, 3).value_or(gh->getMacroIcon(id));
                if (lua_isstring(L, 4)) gh->setMacroText(id, lua_tostring(L, 4));
                gh->setMacroMeta(id, name, icon);
                gh->fireAddonEvent("UPDATE_MACROS", {});   // 0x00566cd0
                // 0x005aa920: the slots that hold it are drawn again.
                const auto& bar = gh->getActionBar();
                for (size_t i = 0; i < bar.size(); ++i) {
                    if (bar[i].type == game::ActionBarSlot::MACRO && bar[i].id == id)
                        gh->fireAddonEvent("ACTIONBAR_SLOT_CHANGED", {std::to_string(i + 1)});
                }
            }
            lua_pushnumber(L, id != 0 ? macroIndex(L, id) : 0);
            return 1;
        }},
                // DeleteMacro(index or name) (0x00566f70 -> 0x00566d50):
                // silently nothing for no macro. The action slots that held it
                // are emptied, the other macros keep theirs: a slot holds a
                // macro's id, and only the index closes the gap.
                {"DeleteMacro",         [](lua_State* L) -> int {
            if (!taint::allowed(L, 0xc)) return 0;   // see CreateMacro
            auto* gh = getGameHandler(L);
            if (const uint32_t id = macroArg(L, gh, 1)) {
                gh->deleteMacro(id);
                gh->fireAddonEvent("UPDATE_MACROS", {});
            }
            return 0;
        }},
                // Saved as each change is made, so this has nothing to do.
                {"SaveMacros",          [](lua_State* L) -> int { (void)L; return 0; }},
                // PickupMacro(id) - onto the cursor, so it can be dropped on
                // an action slot. The slot type already existed and the packet
                // that sets it already went out for spells and items; a macro
                // was simply never something the cursor could hold.
                {"PickupMacro",         [](lua_State* L) -> int {
            if (!taint::allowed(L, 0xe)) return 0;   // 0x005674f0
            auto* gh = getGameHandler(L);
            const uint32_t id = macroArg(L, gh, 1);
            if (id == 0) return 0;
            clearCursorItem(L);   // 0x00520be0
            setCursorType(L, CursorType::MACRO);
            s_cursorId = id;
            wowee::ui::frameXmlSetCursorItem(macroTexture(L, gh, id));
            return 0;
        }},
                {"GetTradePlayerItemInfo", lua_GetTradePlayerItemInfo},
                {"GetTradeTargetItemInfo", lua_GetTradeTargetItemInfo},
                {"GetTradePlayerItemLink", lua_GetTradePlayerItemLink},
                {"GetTradeTargetItemLink", lua_GetTradeTargetItemLink},
                {"__WoweeTradeTargetInstance", lua_WoweeTradeTargetInstance},
                {"ClickTradeButton",    lua_ClickTradeButton},
                {"ClickTargetTradeButton", lua_ClickTargetTradeButton},
                {"SetTradeMoney",       lua_SetTradeMoney},
                // CancelTradeAccept() - take an acceptance back without
                // closing the trade. The cancel button does this instead of
                // closing while the player has already accepted, so without it
                // the only way out of an accepted trade was to end it.
                {"CancelTradeAccept", [](lua_State* L) -> int {
            // 0x00586730 asks the taint check first (kind 7: insecure code
            // only inside a hardware event).
            if (!taint::allowed(L, 7)) return 0;
            if (auto* gh = getGameHandler(L)) gh->unacceptTrade();
            return 0;
        }},
                {"CloseTrade",          lua_CloseTrade},
                {"BeginTrade",          lua_BeginTrade},
                {"GetBindingKey",       lua_GetBindingKey},
                {"GetBindingAction",    lua_GetBindingAction},
                {"GetNumBindings",      lua_GetNumBindings},
                {"GetBinding",          lua_GetBinding},
                {"SetBinding",          lua_SetBinding},
                {"SetBindingSpell",     lua_SetBindingSpell},
                {"SetBindingItem",      lua_SetBindingItem},
                {"SetBindingMacro",     lua_SetBindingMacro},
                {"SetBindingClick",     lua_SetBindingClick},
                {"GetBindingByKey",     lua_GetBindingByKey},
                // GetQuestGreenRange() (0x005e51a0): how many levels below the
                // player a thing can be before it turns grey.
                {"GetQuestGreenRange", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? game::triviality::greyGap(gh->getPlayerLevel()) : 0);
            return 1;
        }},
                // SetUIVisibility(shown) (0x00517c20): what the world draws
                // with the interface hidden - see GameHandler::isUiVisible.
                {"SetUIVisibility",   [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->setUiVisible(luaClientSwitchArg(L, 1, true));  // 0x00517c20: (L,1,1), nil hides
            return 0;
        }},
                // ConsoleAddMessage(string) (0x00512090): the usage line for
                // anything but a string; a non-empty one goes through the
                // console's line routine (0x007653b0) under "%s", so a '%' in
                // it stays text. Its caller is FrameXML's ConsolePrint. Wowee
                // draws no console window; its console output is the log.
                {"ConsoleAddMessage", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: ConsoleAddMessage(string)");
            const char* line = lua_tostring(L, 1);
            if (line && *line) LOG_INFO("Console: ", line);
            return 0;
        }},
                // GetCurrentBindingSet() (0x0055dc30): 1, or 2 for a character
                // with a set of its own.
                {"GetCurrentBindingSet", [](lua_State* L) -> int {
            lua_pushnumber(L, currentBindingSet());
            return 1;
        }},
                {"__WoweeBindDefault", lua_WoweeBindDefault},
                {"SaveBindings",        lua_SaveBindings},
                {"LoadBindings",        lua_LoadBindings},
                {"RunBinding",          lua_RunBinding},
                {"SetOverrideBindingClick", lua_SetOverrideBindingClick},
                {"SetOverrideBinding",      lua_SetOverrideBinding},
                {"SetOverrideBindingSpell", lua_SetOverrideBindingSpell},
                {"SetOverrideBindingMacro", lua_SetOverrideBindingMacro},
                {"SetOverrideBindingItem",  lua_SetOverrideBindingItem},
                {"ClearOverrideBindings", lua_ClearOverrideBindings},
                {"SetMouselookOverrideBinding", lua_SetMouselookOverrideBinding},
                {"GetPetActionsUsable", lua_GetPetActionsUsable},
                {"IsLoggedIn", lua_IsLoggedIn},
                // Paging lives here, and the getter with it. Both were
                // defined twice - this pair against __WoweeActionBarPage and a
                // bootstrap pair against a local - so whichever won,
                // ChangeActionBarPage could move one number while
                // GetActionBarPage read the other. Removing only the getter
                // made that worse rather than better, which is what happened
                // an hour ago.
                {"GetActionBarPage", [](lua_State* L) -> int {
            // 1 while the bonus bar holds the pet's actions (0x005a7fd0).
            if (auto* gh = getGameHandler(L); gh && (gh->petActionsOnBonusBar() || gh->overrideBarActive())) {
                lua_pushnumber(L, 1);
                return 1;
            }
            // The page is the client's number (0x005a7fd0 pushes it fresh),
            // so whoever turned it last taints no action button reading it.
            lua_Number page = 1;
            {
                taint::Quiet quiet;
                lua_getglobal(L, "__WoweeActionBarPage");
                if (lua_isnumber(L, -1)) page = lua_tonumber(L, -1);
                lua_pop(L, 1);
            }
            lua_pushnumber(L, page);
            return 1;
        }},
                {"ChangeActionBarPage", [](lua_State* L) -> int {
            // 0x005a7f60: the page as the client's integer (lua_tonumber,
            // 0x0088b9c0); outside 1-6 the usage error - it does not clamp -,
            // then the protection (0x005191c0(0xe)), and the page already
            // shown changes nothing and says nothing (DAT_00c1e598).
            const int page = luaToClientInt(L, 1);
            if (page < 1 || page > 6)
                return luaL_error(L, "ChangeActionBarPage() needs a page in the range 1 to %d", 6);
            if (!taint::allowed(L, 0xe)) return 0;
            {
                taint::Quiet quiet;
                lua_getglobal(L, "__WoweeActionBarPage");
                const int shown = lua_isnumber(L, -1) ? static_cast<int>(lua_tonumber(L, -1)) : 1;
                lua_pop(L, 1);
                if (shown == page) return 0;
            }
            lua_pushnumber(L, page);
            lua_setglobal(L, "__WoweeActionBarPage");
            // The number keys are handled client-side against a page of their
            // own, so it has to be told or they go on casting page one.
            if (auto* svc = getLuaServices(L); svc && svc->setActionBarPage) {
                svc->setActionBarPage(page);
            }
            // Through the engine, which delivers to both registries.
            //
            // This walked __WoweeEvents by hand and stopped there. That table
            // is where an addon's RegisterEvent lands; FrameXML registers
            // through frame:RegisterEvent, which fills __WoweeFrameEvents - so
            // the six frames that listen for this, including the one in
            // actionbutton.lua that redraws every button, were never told.
            //
            // The page number moved and nothing else did, which is exactly
            // what the arrows beside the bar looked like: they clicked, they
            // played their sound, and the icons stayed where they were.
            lua_getfield(L, LUA_REGISTRYINDEX, "wowee_lua_engine");
            auto* engine = static_cast<LuaEngine*>(lua_touserdata(L, -1));
            lua_pop(L, 1);
            if (engine) engine->fireEvent("ACTIONBAR_PAGE_CHANGED", {});
            return 0;
        }},
                // Two returns: whether there is a pet interface at all, and
                // whether it is a hunter's. PetFrame_SetHappiness reads the
                // second to decide whether to draw the happiness icon, and one
                // return left it nil.
                //
                // The second is that predicate on the pet handle, and the pet
                // handle is what 0x005d3960 asks it of - not the player.
                //
                // 0x005d3960: the pet record's unit must be in view, not a
                // player (a charmed one), and carry a UNIT_FIELD_PETNUMBER -
                // else nil, nil, whatever the second would have said.
                {"HasPetUI", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const auto entity = gh && gh->getPetGuid() != 0
                ? gh->getEntityManager().getEntity(gh->getPetGuid()) : nullptr;
            const auto* pet = entity && entity->isUnit() && entity->getType() != game::ObjectType::PLAYER
                ? static_cast<const game::Unit*>(entity.get()) : nullptr;
            const uint16_t number = game::fieldIndex(game::UF::UNIT_FIELD_PETNUMBER);
            if (!pet || number == 0xFFFF || pet->getField(number) == 0) {
                lua_pushnil(L);
                lua_pushnil(L);
                return 2;
            }
            lua_pushnumber(L, 1.0);
            luaPushOneOrNil(L, hunterPetOf(gh, pet) ? 1 : 0);
            return 2;
        }},
                // Happiness, for a hunter's pet only. Nil is the honest answer
                // for everyone else and the one PetFrame_SetHappiness guards
                // for - the fallback answering with an object instead made
                // that guard pass and the branch index nothing.
                // GetMirrorTimerInfo(index) → timer, value, maxvalue, scale,
                // paused, label.
                //
                // "UNKNOWN" for a timer that is not running, which is exactly
                // what mirrortimer.lua tests for before using the rest. Absent,
                // the fallback answered with an object, that test passed, and
                // the next line divided a nil by a thousand.
                {"GetMirrorTimerInfo", [](lua_State* L) -> int {
            // 0x0051cc10: a number, one to three, or the same usage line and
            // range error GetMirrorTimerProgress has.
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetMirrorTimerInfo(\"timer\")");
            const int index = static_cast<int>(lua_tonumber(L, 1)) - 1;
            if (index < 0 || index > 2) return luaL_error(L, "ERROR: Invalid timer (Ex: \"BREATH\"");
            auto* gh = getGameHandler(L);
            static const game::GameHandler::MirrorTimer kStopped{};
            const auto& t = gh ? gh->getMirrorTimer(index) : kStopped;
            // The slot as the start left it: "UNKNOWN" and zeros while stopped,
            // which is what mirrortimer.lua tests for before using the rest.
            // The label is the timer's spell, else the interface's
            // "<NAME>_LABEL" ("Atem" on a German client), read before the
            // answers are built so nothing is popped among them.
            const uint32_t k = t.type < 3 ? t.type : 3;
            std::string label;
            if (t.spellId != 0 && gh) label = gh->getSpellName(t.spellId);
            if (label.empty()) {
                lua_getglobal(L, game::GameHandler::kMirrorTimerLabelKeys[k]);
                // "" where the interface has no such string (0x00819d40).
                label = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
                lua_pop(L, 1);
            }
            lua_pushstring(L, k < 3 ? game::GameHandler::kMirrorTimerNames[k] : "UNKNOWN");
            lua_pushnumber(L, t.value);
            lua_pushnumber(L, t.maxValue);
            lua_pushnumber(L, t.scale);
            lua_pushnumber(L, t.paused);
            lua_pushstring(L, label.c_str());
            return 6;
        }},
                // GetPetHappiness() → happiness 1..3, and what it does to damage
                //
                // Both values, and that is not tidiness. The pet frame does
                // format(PET_DAMAGE_PERCENTAGE, damagePercentage) - "Causes %d%%
                // of normal damage" - the moment happiness is anything at all,
                // and %d against nil raises. Answering nil, as this did before,
                // was safe only because the line above it returns early on a nil
                // happiness; filling in the first value alone would have turned
                // a blank indicator into a dead pet frame for every hunter.
                //
                // Happiness is a power like mana, at index 4, running from
                // nothing to its own maximum. The three faces are the thirds of
                // that range, and the damage each is worth - three quarters,
                // normal, a quarter more - is the game's, not a guess.
                //
                // And always two, even for the answer that has no happiness:
                // 0x005d3b00's one failure tail pushes nil and then the double
                // 100.0, so "no happiness" still carries a damage figure - the
                // 100% of an unmeasured pet. PetFrame_SetHappiness never gets
                // that far (it returns on the nil) but the second value is not
                // something the binding withholds.
                //
                // And only a hunter's pet has any: the row this is read out of
                // is fetched through 0x0071f390, which is the hunter-pet
                // predicate again, so a warlock pet - which does carry
                // happiness as a power, the realm sends it - gets the failure
                // answer rather than a level.
                {"GetPetHappiness", [](lua_State* L) -> int {
            auto* pet = resolveUnit(L, "pet");
            if (!pet || !hunterPetOf(getGameHandler(L), pet)) {
                lua_pushnil(L); lua_pushnumber(L, 100); return 2;
            }
            // 0x005d3b00 -> 0x0071f390/0x0071f400: a hunter's pet reads
            // PetPersonality row 1 - its level is how many of the row's
            // HappinessThreshold[1..2] the pet's happiness (power 5) reaches,
            // plus one, and the damage its HappinessDamage of that level.
            auto* gh = getGameHandler(L);
            auto* am = gh ? gh->services().assetManager : nullptr;
            auto dbc = am && am->isInitialized() ? am->loadDBC("PetPersonality.dbc") : nullptr;
            const int32_t row = dbc && dbc->isLoaded() && dbc->getFieldCount() >= 24 ? dbc->findRecordById(1) : -1;
            if (row < 0) { lua_pushnil(L); lua_pushnumber(L, 100); return 2; }
            const auto r = static_cast<uint32_t>(row);
            const int32_t happiness = static_cast<int32_t>(pet->getPowerByType(4));
            uint32_t level = 1;
            while (level < 3 && happiness >= dbc->getInt32(r, 18 + level)) ++level;
            lua_pushnumber(L, level);
            lua_pushnumber(L, static_cast<double>(dbc->getFloat(r, 20 + level)) * 100.0);
            return 2;
        }},
                // Only referenced from commented-out code in 3.3.5, but a
                // temporary pet's timer is nil when there is no timer.
                // GetPetTimeRemaining() (0x005d3180): ms until a timed pet
                // runs out, nil for a permanent one or none.
                {"GetPetTimeRemaining", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const auto end = gh ? gh->petExpiry() : std::chrono::steady_clock::time_point{};
            if (!gh || !gh->hasPet() || end == std::chrono::steady_clock::time_point{}) return luaReturnNil(L);
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
            lua_pushnumber(L, left > 0 ? static_cast<double>(left) : 0.0);
            return 1;
        }},
                // GetPetActionSlotUsable(index) → whether the pet can use it
                //
                // Read as "if usable then draw it normally, else grey it out",
                // so an absent answer greyed out every ability the pet has.
                //
                // What the slot holds decides the test (0x005d5400 ->
                // 0x005d3fd0): the type byte, not the low 24 bits, says whether
                // a slot is a spell at all, and a command or a stance is usable
                // as such as long as there is a pet. Taking the low bits instead
                // greyed out Stay and Passive, whose ids are zero - the same
                // mistake GetPetActionInfo made before it learned to ask
                // petSlotSpell.
                //
                // A slot that holds a spell then goes through the client's own
                // usability read, and the leg of that read this client can
                // answer for a pet is what it costs (0x008017e0), the same leg
                // IsUsableSpell uses for a pet caster. The client asks it of
                // every pet it has and only refuses when all of them fail the
                // same way; with the one pet this client tracks, that is the
                // pet's own answer. Usable is 1, otherwise nothing - the client
                // pushes 1.0 or nil, never false.
                // CancelItemTempEnchantment(hand) - drop a weapon imbue
                //
                // The interface counts the hands from one and the request from
                // zero, which is the only thing between them.
                {"CancelItemTempEnchantment", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // 0x008021d0: once there is a player, anything but a number that
            // truncates to 1 or 2 is the usage line.
            if (gh && gh->isInWorld()) {
                const int slot = lua_isnumber(L, 1) ? static_cast<int>(lua_tonumber(L, 1)) : 0;
                if (slot != 1 && slot != 2) return luaL_error(L, "Usage: CancelItemTempEnchantment(slot)");
            }
            const int hand = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (gh && (hand == 1 || hand == 2)) {
                gh->cancelTempEnchantment(static_cast<uint8_t>(hand - 1));
            }
            return 0;
        }},
                {"GetPetActionSlotUsable", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (!gh || index < 1 || index > game::GameHandler::PET_ACTION_BAR_SLOTS) {
                luaPushOneOrNil(L, 0);
                return 1;
            }
            const uint32_t packed = gh->getPetActionSlot(index - 1);
            auto* pet = resolveUnit(L, "pet");
            auto* sh = gh->getSpellHandler();
            bool usable;
            if (packed == 0)              usable = true;   // nothing in the slot to grey
            else if (pet == nullptr)      usable = false;
            else if (const uint32_t spell = petSlotSpell(packed); spell != 0)
                usable = !sh || (sh->casterAurasLet(spell, gh->getPetGuid()) && sh->enoughPower(spell, *pet));
            else                          usable = true;   // a command or a stance
            if (usable) lua_pushnumber(L, 1); else lua_pushnil(L);
            return 1;
        }},
                // GetPetActionInfo(index) →
                //   name, subtext, texture, isToken, isActive,
                //   autoCastAllowed, autoCastEnabled
                //
                // Six of the pet bar's ten slots are not spells at all: three
                // commands (attack, follow, stay) and three stances. This read
                // every slot as a spell, so the low 24 bits - which for those
                // six are 0, 1 or 2 - were looked up as spell ids. The bar's
                // command buttons were drawn with whatever Spell.dbc has at
                // those numbers, or with "Unknown" and a question mark.
                //
                // isToken says which kind a slot is, and PetActionBar_Update
                // reads name and texture as *global names* when it is set:
                //     petActionIcon:SetTexture(_G[texture])
                // Answering a flat false meant even a correct path would have
                // been used the wrong way round.
                {"GetPetActionInfo", [](lua_State* L) -> int {
            // 0x005d4ec0
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: GetPetActionInfo(index)");
            auto* gh = getGameHandler(L);
            int index = static_cast<int>(luaL_checknumber(L, 1));
            // Empty or invalid: seven nils (0x005d4ec0).
            const auto none = [L]() { for (int i = 0; i < 7; ++i) lua_pushnil(L); return 7; };
            if (!gh || index < 1 || index > game::GameHandler::PET_ACTION_BAR_SLOTS) return none();
            const uint32_t packed = gh->getPetActionSlot(index - 1);
            if (packed == 0) return none();

            const uint32_t action = game::pet::petActionId(packed);
            const uint32_t state = (packed >> 24) & 0x3Fu;

            // A stance (6) or a command (7): the global names "PET_MODE_%s" /
            // "PET_ACTION_%s" and "PET_%s_TEXTURE" from the same word table
            // (PASSIVE DEFENSIVE AGGRESSIVE, WAIT FOLLOW ATTACK DISMISS), no
            // subtext, isToken 1. Checked: the pet's react for a stance; for
            // stay and follow its command (0x00c234c8 byte 1), for attack
            // whether it attacks (0x00c234dc). Never an autocast.
            if (state == 6 || state == 7) {
                const auto token = game::pet::petTokenInfo(packed, gh->getPetReact(), gh->getPetCommand(),
                                                           gh->isPetAttacking());
                if (!token.word) return none();
                const std::string name = std::string(token.mode ? "PET_MODE_" : "PET_ACTION_") + token.word;
                const std::string texture = std::string("PET_") + token.word + "_TEXTURE";
                lua_pushstring(L, name.c_str());    // 1: name - a global's name
                lua_pushnil(L);                     // 2: subtext
                lua_pushstring(L, texture.c_str()); // 3: texture - likewise
                lua_pushnumber(L, 1);               // 4: isToken
                luaPushOneOrNil(L, token.active ? 1 : 0); // 5: isActive
                lua_pushnil(L);                     // 6: autoCastAllowed
                lua_pushnil(L);                     // 7: autoCastEnabled
                return 7;
            }
            // A spell (state 1 or 8..17): its name, rank and icon - the
            // ActiveIconID's while it is in effect on the pet (0x00802cb0) -
            // never a token nor checked; autocast allowed and on are the
            // slot's own top two bits. Anything else, or a spell this client
            // has no record of, answers nils.
            if (!game::pet::petSlotIsSpell(packed) || action == 0) return none();
            gh->loadSpellNameCache();
            const auto it = gh->spellNameCacheRef().find(action);
            if (it == gh->spellNameCacheRef().end()) return none();
            const std::string& name = gh->getSpellName(action);
            const std::string& rank = gh->getSpellRank(action);
            std::string iconPath;
            if (it->second.activeIconId != 0 && gh->petSpellInEffect(action))
                iconPath = gh->getIconPath(it->second.activeIconId);
            if (iconPath.empty()) iconPath = gh->getSpellIconPath(action);
            lua_pushstring(L, name.c_str());
            lua_pushstring(L, rank.c_str());
            if (iconPath.empty()) lua_pushnil(L); else lua_pushstring(L, iconPath.c_str());
            lua_pushnil(L);                                             // isToken
            lua_pushnil(L);                                             // isActive
            luaPushOneOrNil(L, game::pet::petSlotAutocastAllowed(packed) ? 1 : 0);  // autoCastAllowed
            luaPushOneOrNil(L, game::pet::petSlotAutocastOn(packed) ? 1 : 0);       // autoCastEnabled
            return 7;
        }},
                // IsPetAttackAction(index) - which slot is the attack command,
                // so the bar can flash it while the pet is on a target.
                {"IsPetAttackAction", [](lua_State* L) -> int {
            // 0x005d5a10
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: IsPetAttackAction(index)");
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            bool isAttack = false;
            if (gh && index >= 1 && index <= game::GameHandler::PET_ACTION_BAR_SLOTS) {
                const uint32_t packed = gh->getPetActionSlot(index - 1);
                isAttack = game::pet::petActionType(packed) == game::pet::ActionType::Command &&
                           game::pet::petActionId(packed) == game::pet::kAttack;
            }
            lua_pushboolean(L, isAttack ? 1 : 0);
            return 1;
        }},
                // GetPetActionCooldown(index) → start, duration, enable
                //
                // A flat zero, so a pet ability on cooldown was drawn ready and
                // clickable. The client has tracked pet spell cooldowns all
                // along - they arrive on the same packet as the player's.
                //
                // Only the remaining time is kept, not the original duration,
                // so the cooldown is reported as starting now and lasting what
                // is left. That draws exactly the remaining arc, which is the
                // part anyone reads, and it is what the item cooldown beside it
                // does for the same reason.
                {"GetPetActionCooldown", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            // Enable is one, not zero: zero switches the sweep off entirely,
            // and all three go straight into CooldownFrame_SetTimer.
            if (!gh || index < 1 || index > game::GameHandler::PET_ACTION_BAR_SLOTS) {
                lua_pushnumber(L, 0); lua_pushnumber(L, 0); lua_pushnumber(L, 1);
                return 3;
            }
            const uint32_t packed = gh->getPetActionSlot(index - 1);
            // A command or a stance has no cooldown of its own; a spell's is
            // the pet's history's (0x005d5280 -> 0x00809000).
            if (!game::pet::isPetSpellAction(packed)) {
                lua_pushnumber(L, 0); lua_pushnumber(L, 0); lua_pushnumber(L, 1);
                return 3;
            }
            return pushHistoryCooldown(L, gh->petSpellCooldown(game::pet::petActionId(packed)));
        }},
                {"PetAttack", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // Through CGPetInfo::SendPetAction (0x005d4210), kind 2. A unit
            // token or name in the first argument names the victim
            // (0x005d55b0); without one, the target (petAttackAt).
            if (gh && gh->hasPet() && !taint::allowed(L, 2)) return 0;
            if (!gh || !gh->hasPet()) return 0;
            uint64_t victim = 0;
            bool givenName = false;
            if (const char* named = lua_tostring(L, 1); named && *named) {
                givenName = true;
                std::string u(named);
                toLowerInPlace(u);
                victim = resolveUnitGuid(gh, u);
                // Not a token: a unit in view by that name (0x00520190).
                for (const auto& [guid, e] : gh->getEntityManager().getEntities()) {
                    if (victim) break;
                    if (!e || !e->isUnit()) continue;
                    const auto* unit = static_cast<const game::Unit*>(e.get());
                    std::string n = unit->getName();
                    toLowerInPlace(n);
                    if (!n.empty() && n == u) victim = guid;
                }
            }
            // A name that finds nobody is no unit and no target (param_3 1).
            gh->petAttackAt(game::pet::packPetAction(game::pet::ActionType::Command, game::pet::kAttack), victim,
                            givenName);
            return 0;
        }},
                // PetStopAttack() (0x005d5640 -> 0x005d4650): only while the
                // pet is held to be attacking (0x00c234dc).
                {"PetStopAttack", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->petStopAttack();
            return 0;
        }},
                {"PetFollow", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // Through CGPetInfo::SendPetAction (0x005d4210), kind 2.
            if (gh && gh->hasPet() && !taint::allowed(L, 2)) return 0;
            if (gh && gh->hasPet())
                gh->sendPetAction(
                    game::pet::packPetAction(game::pet::ActionType::Command, game::pet::kFollow), 0);
            return 0;
        }},
                {"PetWait", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // Through CGPetInfo::SendPetAction (0x005d4210), kind 2.
            if (gh && gh->hasPet() && !taint::allowed(L, 2)) return 0;
            if (gh && gh->hasPet())
                gh->sendPetAction(
                    game::pet::packPetAction(game::pet::ActionType::Command, game::pet::kStay), 0);
            return 0;
        }},
                {"PetPassiveMode", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // Through CGPetInfo::SendPetAction (0x005d4210), kind 2.
            if (gh && gh->hasPet() && !taint::allowed(L, 2)) return 0;
            if (gh && gh->hasPet())
                gh->sendPetAction(
                    game::pet::packPetAction(game::pet::ActionType::Reaction, game::pet::kPassive), 0);
            return 0;
        }},
                // CastPetAction(action, unit) - the unit is what a click-cast
                // binding on a unit frame passes, and dropping it sent the pet
                // at whatever was targeted instead of what was clicked.
                {"CastPetAction", lua_CastPetAction},
                {"TogglePetAutocast", [](lua_State* L) -> int {
            // 0x005d66f0: slots 1..11 (10 < index-1 is the error), then a pet
            // action held on the cursor is put on the slot instead
            // (0x005d6020); else 0x005d5d20, which asks the taint check
            // (kind 2) and turns the slot's own autocast bit over.
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: TogglePetAutocast(index)");
            const int index = static_cast<int>(std::lround(lua_tonumber(L, 1)));
            if (index < 1 || index > 11) return luaL_error(L, "Invalid slot in TogglePetAutocast");
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            if (s_cursorType == CursorType::PET_ACTION && s_cursorId != 0) {
                if (gh->petBarEditable()) {
                    const uint32_t held = s_cursorId;
                    clearCursorItem(L);
                    placeHeldPetAction(L, gh, index - 1, held);
                }
                return 0;
            }
            if (!taint::allowed(L, 2)) return 0;
            gh->togglePetSlotAutocast(index - 1);
            return 0;
        }},
                // CGPetInfo::PetDismiss (0x005d46f0).
                {"PetDismiss", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->dismissPet();
            return 0;
        }},
                // The other end of the ABANDON_PET dialog, which the pet's
                // unit menu opens. It was built, shown, and raised on accept.
                //
                // Not the same as PetDismiss above, which sends the pet away
                // and can be undone by calling it back. Abandon is permanent,
                // which is what the dialog in front of it is for.
                {"PetAbandon", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->abandonPet();   // 0x005d4900: no pet test
            return 0;
        }},
                // CONFIRM_BUY_STABLE_SLOT's accept, from the stable panel.
                {"BuyStableSlot", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->buyStableSlot();
            return 0;
        }},
                // VOTE_BOOT_PLAYER's two buttons. The dialog is shown from
                // LFG_BOOT_PROPOSAL_UPDATE, which is fired, so a vote to kick
                // reached the player and neither answer went anywhere.
                //
                // Both buttons matter here: declining is a vote, not a
                // dismissal, and OnCancel sends it.
                {"SetLFGBootVote", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->lfgSetBootVote(lua_toboolean(L, 1) != 0);
            return 0;
        }},
                // CONFIRM_RESET_INSTANCES' accept, from /resetinstances and
                // the party menu.
                {"ResetInstances", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->resetInstances();
            return 0;
        }},
                // IsPetAttackActive() (0x005d3160): the attack flag
                // PetStopAttack clears (0x00c234dc).
                {"IsPetAttackActive", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, gh && gh->isPetAttacking() ? 1 : 0);
            return 1;
        }},
                {"PetDefensiveMode", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // Through CGPetInfo::SendPetAction (0x005d4210), kind 2.
            if (gh && gh->hasPet() && !taint::allowed(L, 2)) return 0;
            if (gh && gh->hasPet())
                gh->sendPetAction(
                    game::pet::packPetAction(game::pet::ActionType::Reaction, game::pet::kDefensive), 0);
            return 0;
        }},
                // The third stance, which was a no-op in another file entirely
                // - so a hunter could set a pet passive or defensive and not
                // aggressive, and the button for it did nothing.
                {"PetAggressiveMode", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // Through CGPetInfo::SendPetAction (0x005d4210), kind 2.
            if (gh && gh->hasPet() && !taint::allowed(L, 2)) return 0;
            if (gh && gh->hasPet())
                gh->sendPetAction(
                    game::pet::packPetAction(game::pet::ActionType::Reaction, game::pet::kAggressive), 0);
            return 0;
        }},
    };
    for (const auto& [name, func] : api) {
        lua_pushcfunction(L, func);
        lua_setglobal(L, name);
    }

    // The cursor, for this client's own windows to read. They keep a separate
    // held item of their own, so a drag out of a handed-over bag into a window
    // that is still this client's - the bank, the mailbox, a trade - had no way
    // to know anything had been picked up.
    //
    // Registered here rather than mirrored into the ui layer because this is
    // where the cursor is. Re-registered on every reload, which rebuilds the
    // Lua state, so the captured pointer is the current one; LuaEngine::shutdown
    // takes the bridge back down again.
    ui::frameXmlSetCursorBridge(
        [](uint8_t& bag, uint8_t& slot) { return cursorWireSlot(bag, slot); },
        [L]() { clearCursorItem(L); });
}

} // namespace wowee::addons
