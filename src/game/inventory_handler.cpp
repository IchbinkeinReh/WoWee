#include "game/replace_enchant.hpp"
#include "game/quest_handler.hpp"
#include "game/inventory_handler.hpp"
#include "game/spell_unit_target.hpp"
#include "game/mail_ignore.hpp"
#include "game/stationery.hpp"
#include "game/text_tokens.hpp"
#include "game/tutorials.hpp"
#include "game/totem_bar.hpp"
#include "game/spell_handler.hpp"
#include "game/auction_pending_sales.hpp"
#include "addons/lua_api_registrations.hpp"
#include "addons/lua_api_helpers.hpp"
#include "game/spell_classification.hpp"
#include "game/glyph_socket.hpp"
#include "game/item_text.hpp"
#include "game/loot_error.hpp"
#include "game/interface_text.hpp"
#include "game/inventory_slots.hpp"
#include "game/player_display_flags.hpp"
#include "core/app_clock.hpp"
#include "game/game_handler.hpp"
#include "game/game_utils.hpp"
#include "game/entity.hpp"
#include <set>
#include "game/packet_parsers.hpp"
#include "rendering/renderer.hpp"
#include "audio/audio_coordinator.hpp"
#include "audio/ui_sound_manager.hpp"
#include "core/application.hpp"
#include "core/logger.hpp"
#include "game/sell_count.hpp"
#include "game/go_interaction_anim.hpp"
#include "network/world_socket.hpp"
#include "network/packet.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_loader.hpp"
#include "pipeline/dbc_layout.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <sstream>
#include <utility>

namespace wowee {
namespace game {

// formatCopperAmount was forward-declared here, across translation units,
// to reach a file-scope copy in game_handler.cpp. It is in item_text.hpp now.

InventoryHandler::InventoryHandler(GameHandler& owner)
    : owner_(owner) {}

namespace {
/// The interface's strings, for the interface_text choosers.
std::string uiText(const char* key, const char* enUS) { return interfaceString(key, enUS); }

/// One of the client's game errors: a GlobalStrings key and its enUS words.
/// The real client keeps these in a table (0x00ac8af0) that also says where
/// each one goes - nearly all of these are UI_ERROR_MESSAGE, the red line.
struct GameErrorText {
    const char* key = nullptr;
    const char* enUS = nullptr;
};

/// SMSG_INVENTORY_CHANGE_FAILURE's code as 0x00753bb0 turns it into a game
/// error. Codes 0, 81 (a bind confirmation) and 83 have none.
GameErrorText inventoryChangeError(uint8_t code);
}  // namespace

std::string InventoryHandler::wrongBagFamilyName(uint8_t slot) const {
    // The bag in that inventory slot: one worn (19..22) or one in the bank's
    // bag slots (67..73).
    const Inventory& inv = owner_.getInventory();
    const ItemSlot* bag = nullptr;
    if (slot >= 19 && slot <= 22) bag = &inv.getEquipSlot(static_cast<EquipSlot>(slot));
    else if (slot >= 67 && slot < 67 + Inventory::BANK_BAG_SLOTS) bag = &inv.getBankBagItem(slot - 67);
    if (!bag || bag->empty()) return {};
    const auto* info = owner_.getItemInfo(bag->item.itemId);
    if (!info || info->bagFamily == 0) return {};
    const int row = static_cast<int>(std::lround(std::log2(static_cast<double>(info->bagFamily)))) + 1;
    auto* am = owner_.services().assetManager;
    auto dbc = am && am->isInitialized() ? am->loadDBC("ItemBagFamily.dbc") : nullptr;
    if (!dbc || !dbc->isLoaded()) return {};
    const int32_t r = dbc->findRecordById(static_cast<uint32_t>(row));
    return r < 0 ? std::string() : dbc->getString(static_cast<uint32_t>(r), 1);
}

namespace {
GameErrorText inventoryChangeError(uint8_t code) {
    switch (code) {
        case 0: case 81: case 83: return {};
        case 1:  return {"ERR_CANT_EQUIP_LEVEL_I", "You must reach level %d to use that item."};
        case 2:  return {"ERR_CANT_EQUIP_SKILL", "You aren't skilled enough to use that item."};
        case 3:  return {"ERR_WRONG_SLOT", "That item doesn't go in that slot."};
        case 5:  return {"ERR_BAG_IN_BAG", "Can't put non-empty bags in other bags."};
        case 6:  return {"ERR_TRADE_EQUIPPED_BAG", "You can't trade equipped bags."};
        case 7:  return {"ERR_AMMO_ONLY", "Only ammo can go there."};
        case 8:  return {"ERR_PROFICIENCY_NEEDED", "You do not have the required proficiency for that item."};
        case 9: case 12: case 18:
                 return {"ERR_NO_SLOT_AVAILABLE", "No equipment slot is available for that item."};
        case 10: case 11:
                 return {"ERR_CANT_EQUIP_EVER", "You can never use that item."};
        case 13: return {"ERR_2HANDED_EQUIPPED", "Cannot equip that with a two-handed weapon."};
        case 14: return {"ERR_2HSKILLNOTFOUND", "You cannot dual-wield"};
        case 15: case 16:
                 return {"ERR_WRONG_BAG_TYPE", "That item doesn't go in that container."};
        case 17: return {"ERR_ITEM_MAX_COUNT", "You can't carry any more of those items."};
        case 19: case 55:
                 return {"ERR_CANT_STACK", "This item cannot stack."};
        case 20: return {"ERR_NOT_EQUIPPABLE", "This item cannot be equipped."};
        case 21: return {"ERR_CANT_SWAP", "These items can't be swapped."};
        case 22: return {"ERR_SLOT_EMPTY", "That slot is empty."};
        case 23: case 54:
                 return {"ERR_ITEM_NOT_FOUND", "The item was not found."};
        case 24: return {"ERR_DROP_BOUND_ITEM", "You can't drop a soulbound item."};
        case 25: return {"ERR_OUT_OF_RANGE", "Out of range."};
        case 26: return {"ERR_TOO_FEW_TO_SPLIT", "Tried to split more than number in stack."};
        case 27: return {"ERR_SPLIT_FAILED", "Couldn't split those items."};
        case 28: return {"ERR_SPELL_FAILED_REAGENTS_GENERIC", "Missing reagent"};
        case 29: return {"ERR_NOT_ENOUGH_MONEY", "You don't have enough money."};
        case 30: return {"ERR_NOT_A_BAG", "Not a bag."};
        case 31: return {"ERR_DESTROY_NONEMPTY_BAG", "You can only do that with empty bags."};
        case 32: return {"ERR_NOT_OWNER", "You don't own that item."};
        case 33: return {"ERR_ONLY_ONE_QUIVER", "You can only equip one quiver."};
        case 34: return {"ERR_NO_BANK_SLOT", "You must purchase that bag slot first"};
        case 35: return {"ERR_NO_BANK_HERE", "You are too far away from a bank."};
        case 36: return {"ERR_ITEM_LOCKED", "Item is locked."};
        case 37: return {"ERR_GENERIC_STUNNED", "You are stunned"};
        case 38: return {"ERR_PLAYER_DEAD", "You can't do that when you're dead."};
        case 39: return {"ERR_CLIENT_LOCKED_OUT", "You can't do that right now."};
        case 40: case 73:
                 return {"ERR_INTERNAL_BAG_ERROR", "Internal Bag Error"};
        case 41: return {"ERR_ONLY_ONE_BOLT", "You can only equip one quiver."};
        case 42: return {"ERR_ONLY_ONE_AMMO", "You can only equip one ammo pouch."};
        case 43: return {"ERR_CANT_WRAP_STACKABLE", "Stackable items can't be wrapped."};
        case 44: return {"ERR_CANT_WRAP_EQUIPPED", "Equipped items can't be wrapped."};
        case 45: return {"ERR_CANT_WRAP_WRAPPED", "Wrapped items can't be wrapped."};
        case 46: return {"ERR_CANT_WRAP_BOUND", "Bound items can't be wrapped."};
        case 47: return {"ERR_CANT_WRAP_UNIQUE", "Unique items can't be wrapped."};
        case 48: return {"ERR_CANT_WRAP_BAGS", "Bags can't be wrapped."};
        case 49: return {"ERR_LOOT_GONE", "Already looted"};
        case 50: return {"ERR_INV_FULL", "Inventory is full."};
        case 51: return {"ERR_BANK_FULL", "Your bank is full"};
        case 52: case 57:
                 return {"ERR_VENDOR_SOLD_OUT", "That item is currently sold out."};
        case 58: return {"ERR_OBJECT_IS_BUSY", "That object is busy."};
        // 0x3b -> game error 0x182, ERR_CANT_BE_DISENCHANTED - a name the
        // interface's GlobalStrings do not carry, so 0x00819d40 answers ""
        // and 0x005216f0 says no line (the sound only). No English stand-in.
        case 59: return {"ERR_CANT_BE_DISENCHANTED", nullptr};
        case 60: return {"ERR_NOT_IN_COMBAT", "You can't do that while in combat"};
        case 61: return {"ERR_NOT_WHILE_DISARMED", "You can't do that while disarmed"};
        case 63: return {"ERR_CANT_EQUIP_RANK", "You don't have the required rank for that item"};
        case 64: return {"ERR_CANT_EQUIP_REPUTATION", "You don't have the required reputation for that item"};
        case 65: return {"ERR_TOO_MANY_SPECIAL_BAGS", "You cannot equip another bag of that type"};
        case 66: return {"ERR_LOOT_CANT_LOOT_THAT_NOW", "You can't loot that item now."};
        case 67: return {"ERR_ITEM_UNIQUE_EQUIPPABLE", "You cannot equip more than one of those."};
        case 68: return {"ERR_VENDOR_MISSING_TURNINS", "You do not have the required items for that purchase"};
        case 69: return {"ERR_NOT_ENOUGH_HONOR_POINTS", "You don't have enough honor points"};
        case 70: return {"ERR_NOT_ENOUGH_ARENA_POINTS", "You don't have enough arena points"};
        case 71: return {"ERR_ITEM_MAX_COUNT_SOCKETED", "You have the maximum number of those gems in your inventory or socketed into items."};
        case 72: return {"ERR_MAIL_BOUND_ITEM", "You can't mail soulbound items."};
        case 75: return {"ERR_ITEM_MAX_COUNT_EQUIPPED_SOCKETED", "You have the maximum number of those gems socketed into equipped items."};
        case 76: return {"ERR_ITEM_UNIQUE_EQUIPPABLE_SOCKETED", "You cannot socket more than one of those gems into a single item."};
        case 77: return {"ERR_TOO_MUCH_GOLD", "At gold limit"};
        case 78: return {"ERR_NOT_DURING_ARENA_MATCH", "You can't do that while in an arena match"};
        case 79: return {"ERR_TRADE_BOUND_ITEM", "You can't trade a soulbound item."};
        case 80: return {"ERR_CANT_EQUIP_RATING", "You don't have the personal, team, or battleground rating required to buy that item"};
        case 82: return {"ERR_NOT_SAME_ACCOUNT", "Account-bound items can only be given to your own characters."};
        case 84: return {"ERR_ITEM_MAX_LIMIT_CATEGORY_COUNT_EXCEEDED_IS", "You can only carry %d %s"};
        case 85: return {"ERR_ITEM_MAX_LIMIT_CATEGORY_SOCKETED_EXCEEDED_IS", "You can only equip %d |4item:items in the %s category"};
        case 86: return {"ERR_SCALING_STAT_ITEM_LEVEL_EXCEEDED", "Your level is too high to use that item"};
        case 87: return {"ERR_PURCHASE_LEVEL_TOO_LOW", "You must reach level %d to purchase that item."};
        case 88: return {"ERR_CANT_EQUIP_NEED_TALENT", "You do not have the required talent to equip that."};
        case 89: return {"ERR_ITEM_MAX_LIMIT_CATEGORY_EQUIPPED_EXCEEDED_IS", "You can only equip %d |4item:items in the %s category"};
        case 90: return {"ERR_SHAPESHIFT_FORM_CANNOT_EQUIP", "Cannot equip item in this form"};
        case 91: return {"ERR_ITEM_INVENTORY_FULL_SATCHEL", "Your inventory is full. Your satchel has been delivered to your mailbox."};
        // Everything else - 4 and the server's other bag-full codes among
        // them - is ERR_BAG_FULL, the switch's default.
        default: return {"ERR_BAG_FULL", "That bag is full."};
    }
}

/// SMSG_SEND_MAIL_RESULT's error as 0x005717b0 turns it into a game error.
/// 1 carries an inventory code of its own and 20 says nothing.
GameErrorText mailError(uint32_t error) {
    switch (error) {
        case 2:  return {"ERR_MAIL_TO_SELF", "You can't send mail to yourself."};
        case 3:  return {"ERR_NOT_ENOUGH_MONEY", "You don't have enough money."};
        case 4:  return {"ERR_MAIL_TARGET_NOT_FOUND", "Cannot find mail recipient."};
        case 5:  return {"ERR_PLAYER_WRONG_FACTION", "Target is unfriendly."};
        case 14: return {"ERR_RESTRICTED_ACCOUNT", "Starter Edition accounts can't perform that action"};
        case 15: return {"ERR_MAIL_REACHED_CAP", "You have reached the maximum number of mail recipients in-game"};
        case 16: return {"ERR_MAIL_WRAPPED_COD", "You can't send wrapped items COD."};
        case 17: return {"ERR_USER_SQUELCHED", "Your mail and chat privileges have been suspended pending a review by a Game Master."};
        case 18: return {"ERR_MAIL_TOO_MANY_ATTACHMENTS", "Too many attachments in mail."};
        case 19: return {"ERR_MAIL_INVALID_ATTACHMENT", "Invalid attachment in mail."};
        case 21: return {"ERR_MAIL_ATTACHMENT_EXPIRED", "That item has expired."};
        default: return {"ERR_MAIL_DATABASE_ERROR", "Internal mail database error."};
    }
}

/// ItemLimitCategory.dbc's name and quantity for a limit category, which the
/// "you can only carry N of these" errors name (0x006e2e90 reads them from the
/// client's copy of the table). Empty where the table or the row is missing.
std::pair<std::string, uint32_t> itemLimitCategory(GameHandler& owner, uint32_t id) {
    auto* am = owner.services().assetManager;
    if (!am || !am->isInitialized() || id == 0) return {};
    auto dbc = am->loadDBC("ItemLimitCategory.dbc");
    // ID, Name (16 locales + flags), Quantity, Flags.
    if (!dbc || !dbc->isLoaded() || dbc->getFieldCount() < 19) return {};
    const int32_t row = dbc->findRecordById(id);
    if (row < 0) return {};
    return {dbc->getString(static_cast<uint32_t>(row), 1),
            dbc->getUInt32(static_cast<uint32_t>(row), 18)};
}

/// The name of the player this client last asked to trade, which the busy and
/// ignoring refusals name (0x005873e0 names the trade target). Here rather
/// than in the trade state, which holds a peer only once a trade begins.
std::string& tradeRequestName() {
    static std::string name;
    return name;
}

/// An auction line waiting on its item's name, as the real client parks one
/// (0x0059a400) - ERR_AUCTION_*_S names the item, so it can only be printed
/// once the item query has answered. There is one InventoryHandler.
struct PendingAuctionLine {
    uint32_t itemEntry = 0;
    int32_t randomProp = 0;
    const char* key = nullptr;
    const char* enUS = nullptr;
};
std::vector<PendingAuctionLine>& pendingAuctionLines() {
    static std::vector<PendingAuctionLine> lines;
    return lines;
}

/// ERR_AUCTION_SOLD_S, _EXPIRED_S, _OUTBID_S, _WON_S and _REMOVED_S, which
/// the game error table sends as system chat - now if the item's name is
/// known, else when its query answers.
void auctionItemLine(GameHandler& owner, uint32_t itemEntry, int32_t randomProp,
                     const char* key, const char* enUS) {
    const ItemQueryResponseData* info = owner.getItemInfo(itemEntry);
    if (info && !info->name.empty()) {
        owner.addSystemChatMessage(interfaceFormat(key, enUS,
            {owner.itemNameWithProperty(info->name, randomProp)}));
        return;
    }
    pendingAuctionLines().push_back({itemEntry, randomProp, key, enUS});
    owner.ensureItemInfo(itemEntry);
}

constexpr uint32_t kConsumableSubclassItemEnhancement = 6;
// SpellCastTargetFlags bit set by Spell.dbc for spells cast onto another item.
constexpr uint32_t kSpellTargetFlagItem = 0x10;
constexpr uint32_t kBuybackWireSlotStart = 74;
constexpr uint32_t kBuybackWireSlotCount = 12;
constexpr uint32_t kBuybackWireSlotEnd =
    kBuybackWireSlotStart + kBuybackWireSlotCount;

void synchronizeStationaryBandageCast(GameHandler& owner) {
    // Bandages are cast through CMSG_USE_ITEM and therefore bypass
    // SpellHandler::castSpell(), which normally sends a stop before a timed cast.
    // Explicitly synchronize the stationary state so the server cannot retain a
    // stale start-forward/strafe/turn state after the character has visually stopped.
    auto& movement = owner.movementInfoRef();
    const uint32_t horizontalMask =
        static_cast<uint32_t>(MovementFlags::FORWARD) |
        static_cast<uint32_t>(MovementFlags::BACKWARD) |
        static_cast<uint32_t>(MovementFlags::STRAFE_LEFT) |
        static_cast<uint32_t>(MovementFlags::STRAFE_RIGHT);
    const uint32_t turnMask =
        static_cast<uint32_t>(MovementFlags::TURN_LEFT) |
        static_cast<uint32_t>(MovementFlags::TURN_RIGHT);
    movement.flags &= ~(horizontalMask | turnMask);

    owner.sendMovement(Opcode::MSG_MOVE_STOP);
    owner.sendMovement(Opcode::MSG_MOVE_STOP_STRAFE);
    owner.sendMovement(Opcode::MSG_MOVE_STOP_TURN);
    owner.sendMovement(Opcode::MSG_MOVE_HEARTBEAT);
}

bool usesVisibleItemDisplayIds() {
    return false;
}

constexpr int kTbcVisibleItemStride = 16;

int tbcVisibleItemBaseFallback() {
    const uint16_t invSlotHead = fieldIndex(UF::PLAYER_FIELD_INV_SLOT_HEAD);
    constexpr int kVisibleSlots = 19;
    const int visibleBytes = kVisibleSlots * kTbcVisibleItemStride;
    if (invSlotHead != 0xFFFF && invSlotHead >= visibleBytes) {
        return static_cast<int>(invSlotHead) - visibleBytes;
    }
    return 346;
}

bool visibleEquipmentFieldDiagEnabled() {
    static const bool enabled = [] {
        const char* raw = std::getenv("WOWEE_VISIBLE_EQUIP_FIELD_DIAG");
        if (!raw || raw[0] == '\0') return false;
        std::string value(raw);
        std::transform(value.begin(), value.end(), value.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return value != "0" && value != "false" && value != "off";
    }();
    return enabled;
}

std::array<uint8_t, 19> inferredVisibleInventoryTypes() {
    return {
        InvType::HEAD,
        InvType::NECK,
        InvType::SHOULDERS,
        InvType::SHIRT,
        InvType::CHEST,
        InvType::WAIST,
        InvType::LEGS,
        InvType::FEET,
        InvType::WRISTS,
        InvType::HANDS,
        InvType::FINGER,
        InvType::FINGER,
        InvType::TRINKET,
        InvType::TRINKET,
        InvType::BACK,
        InvType::MAIN_HAND,
        InvType::SHIELD,
        InvType::RANGED_BOW,
        InvType::TABARD,
    };
}

/// Who an item's spell is being used on.
///
/// The item's class used to decide this, and the answer for every consumable
/// was the player. So an item whose spell is meant to land on something you
/// have selected - a treat fed to a particular creature, a quest item used on
/// an NPC - was sent at the player who used it and refused, while an item that
/// was not a consumable at all was sent with no target whatsoever.
///
/// The spell says what it wants and is already read a few lines up for the
/// item case, so it answers this too. TARGET_FLAG_UNIT is 0x02 and
/// TARGET_FLAG_UNIT_ALLY 0x100, both as AzerothCore's SpellInfo.h has them;
/// the ally flag is not sent, it only says whether the selected target is an
/// allowed one. That is what keeps a bandage used with an enemy selected on
/// the player rather than sending it at the enemy to be refused.
/// Whether an item's spell has to be aimed at somebody.
///
/// Spell.dbc has a Targets column that looks like the answer and is not:
/// measured over the shipped file it is zero for every bandage rank, so a
/// client that asks it is told no spell ever needs a target. What carries it
/// is EffectImplicitTargetA, which reads 21 - ally - for those same spells.
///
/// Look those spells up by id and not by name. Spell.dbc holds two rows per
/// bandage: the tradeskill recipe that makes one is called "Runecloth Bandage"
/// and reads effect 24, CREATE_ITEM, aimed at the caster - while the spell the
/// item actually casts is one of the twelve called "First Aid" (746, 1159,
/// 3267, 3268, 7926, 7927, 10838, 10839, 18608, 18610, 27030, 27031), effect 6
/// aimed at an ally. Reading the recipe instead says a bandage lands on the
/// caster and can never be used on anyone else, which is not true of either row.
bool spellNeedsAUnit(uint32_t implicitTargetA) {
    // Every friendly aim, not just 21: a scroll or a bandage whose spell reads
    // 45 or 57 needs somebody picked exactly as one reading 21 does, and asking
    // about the one value sent those at whatever was selected.
    return spellclass::requiresFriendlyTarget(implicitTargetA) ||
           implicitTargetA == spellclass::kImplicitTargetEnemy ||
           implicitTargetA == spellclass::kImplicitTargetAny;
}

uint64_t targetGuidForUseItem(GameHandler& owner, const ItemQueryResponseData* info,
                              uint32_t useSpellId) {
    const uint32_t aim = useSpellId != 0 ? owner.getSpellImplicitTargetA(useSpellId) : 0;

    // When the client has no basis to decide, defer to what the player picked.
    //
    // Two ways that happens, and a private core's custom content produces both
    // routinely: the item declares no use spell, or it declares one this
    // install's Spell.dbc has never heard of. Either way the aim reads zero,
    // which is indistinguishable from "aims at the caster" - so a treat meant
    // for a particular creature was sent at the player who used it, with the
    // creature selected on screen the whole time.
    //
    // Only when something is actually selected, and only when the spell is
    // genuinely unknown: a spell the client does know and that says caster is
    // still sent at the caster.
    const bool aimUnknown = useSpellId == 0 || !owner.isSpellKnownToClient(useSpellId);
    if (aimUnknown) {
        const uint64_t target = owner.getTargetGuid();
        if (target != 0 && target != owner.getPlayerGuid()) return target;
    }

    if (spellNeedsAUnit(aim)) {
        const uint64_t target = owner.getTargetGuid();
        if (target != 0 && target != owner.getPlayerGuid()) {
            bool allowed = true;
            auto entity = owner.getEntityManager().getEntity(target);
            if (auto unit = std::dynamic_pointer_cast<Unit>(entity)) {
                // The player helping it (0x007293d0) or attacking it (0x00729740).
                const uint64_t me = owner.getPlayerGuid();
                if (spellclass::requiresFriendlyTarget(aim))      allowed = owner.unitMayAssist(me, target);
                else if (aim == spellclass::kImplicitTargetEnemy) allowed = owner.unitMayAttack(me, target);
            }
            if (allowed) return target;
        }
        // Nothing selected, or nothing this spell may be used on. The player is
        // the fallback for a friendly spell - a bandage with no target goes on
        // you - and the caller arms a cursor for the rest.
        return owner.getPlayerGuid();
    }

    if (!info || !info->valid || info->itemClass != ITEM_CLASS_CONSUMABLE) return 0;
    if (info->subClass == kConsumableSubclassItemEnhancement) return 0;
    return owner.getPlayerGuid();
}
} // namespace

// ============================================================
// Opcode Registration
// ============================================================

/// Says what was looted, once per loot.
///
/// Both paths that learn about looted money end here - the server's notify and
/// the fallback timer for servers that do not send one - so the line and the
/// coin cannot differ between them.
void InventoryHandler::announceLootMoney(uint64_t lootGuid, uint32_t amount, bool soleLooter) {
    if (amount == 0) return;
    auto it = localLootState_.find(lootGuid);
    if (it != localLootState_.end()) {
        if (it->second.moneyTaken) return;
        it->second.moneyTaken = true;
    }
    // YOU_LOOT_MONEY, or LOOT_MONEY_SPLIT for a share, with the amount in
    // GOLD_AMOUNT/SILVER_AMOUNT/COPPER_AMOUNT, as CHAT_MSG_MONEY (0x006ceca0)
    // - "Ihr plündert 5 Kupfer". This printed "Looted: 5c" as a system line.
    owner_.addLocalChatLine(ChatType::MONEY,
                            interface_text::lootMoneyLine(amount, soleLooter, uiText));
    if (lootGuid != 0) recentLootMoneyAnnounceCooldowns_[lootGuid] = 1.5f;
}

void InventoryHandler::tickLootMoneyFallback(float deltaTime) {
    if (pendingLootMoneyNotifyTimer_ <= 0.0f) return;
    pendingLootMoneyNotifyTimer_ -= deltaTime;
    if (pendingLootMoneyNotifyTimer_ > 0.0f) return;
    pendingLootMoneyNotifyTimer_ = 0.0f;
    announceLootMoney(pendingLootMoneyGuid_, pendingLootMoneyAmount_);
    pendingLootMoneyGuid_ = 0;
    pendingLootMoneyAmount_ = 0;
}

void InventoryHandler::registerOpcodes(DispatchTable& table) {
    // ---- Item query response ----
    table[Opcode::SMSG_ITEM_QUERY_SINGLE_RESPONSE] = [this](network::Packet& packet) { handleItemQueryResponse(packet); };
    table[Opcode::SMSG_ITEM_QUERY_MULTIPLE_RESPONSE] = [this](network::Packet& packet) { handleItemQueryMultipleResponse(packet); };
    // 0x39b goes to the single answer's handler too (0x006b0b80(0x39b,
    // 0x006354d0): 0x0067cbd0(data, 1), one record).
    table[Opcode::SMSG_CHEAT_DUMP_ITEMS_DEBUG_ONLY_RESPONSE] = [this](network::Packet& packet) { handleItemQueryResponse(packet); };

    // ---- Loot ----
    table[Opcode::SMSG_LOOT_RESPONSE] = [this](network::Packet& packet) { handleLootResponse(packet); };
    table[Opcode::SMSG_LOOT_RELEASE_RESPONSE] = [this](network::Packet& packet) { handleLootReleaseResponse(packet); };
    table[Opcode::SMSG_LOOT_REMOVED] = [this](network::Packet& packet) { handleLootRemoved(packet); };
    table[Opcode::SMSG_LOOT_ROLL] = [this](network::Packet& packet) { handleLootRoll(packet); };
    table[Opcode::SMSG_LOOT_ROLL_WON] = [this](network::Packet& packet) { handleLootRollWon(packet); };
    table[Opcode::SMSG_LOOT_MASTER_LIST] = [this](network::Packet& packet) {
        // 0x006fa690: a table of 40 (0x00ca0550), emptied, then filled. In a
        // party in the order sent; in a raid each candidate takes the first
        // free place of its subgroup's five (0x00549670 +0x8, places 5g..5g+4),
        // one not in the raid none - the menu walks the raid by groups of
        // five (GroupLootDropDown_Initialize), GetMasterLootCandidate answers
        // nil for an empty place.
        masterLootCandidates_.assign(40, 0);
        if (!packet.hasRemaining(1)) return;
        uint8_t mlCount = packet.readUInt8();
        const auto& party = owner_.getPartyData();
        const bool raid = groupIsRaid(party.groupType);
        for (uint8_t i = 0; i < mlCount; ++i) {
            if (!packet.hasRemaining(8)) break;
            const uint64_t guid = packet.readUInt64();
            if (!raid) {
                if (i < masterLootCandidates_.size()) masterLootCandidates_[i] = guid;
                continue;
            }
            std::optional<uint8_t> subGroup;
            if (guid == owner_.getPlayerGuid()) {
                subGroup = party.subGroup;
            } else {
                for (const auto& m : party.members)
                    if (m.guid == guid) { subGroup = m.subGroup; break; }
            }
            if (!subGroup) continue;
            for (size_t place = *subGroup * 5u; place < *subGroup * 5u + 5u && place < 40u; ++place) {
                if (masterLootCandidates_[place] != 0) continue;
                masterLootCandidates_[place] = guid;
                break;
            }
        }
        // Kept and nothing more (0x006fa690). The menu that assigns an item
        // is opened by LootSlot on a master looter's slot (0x00589140); a
        // list arriving with the loot is not an item picked.
    };

    // ---- Loot money / misc consume ----
    table[Opcode::SMSG_LOOT_MONEY_NOTIFY] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(4)) return;
        uint32_t amount = packet.readUInt32();
        bool soleLooter = true;
        if (packet.hasRemaining(1)) soleLooter = packet.readUInt8() != 0;
        // 0x006ceca0: the line and nothing else - every notify, a share as
        // much as a whole purse. The money itself comes with the coinage
        // field (PLAYER_MONEY from its watcher), the coin slot goes with
        // SMSG_LOOT_CLEAR_MONEY. This added the amount to the money itself,
        // raised a PLAYER_MONEY of its own, cleared the coin of whatever loot
        // was open when the amount matched, and printed one line per loot -
        // a party member's share arriving over the player's own taken corpse
        // was swallowed.
        // (Kept for the coinage field's index detection only.)
        owner_.pendingMoneyDeltaRef() = amount;
        owner_.pendingMoneyDeltaTimerRef() = 2.0f;
        // The fallback line for a realm that sends no notify is not wanted
        // now: this is the line.
        const uint64_t notifyGuid = pendingLootMoneyGuid_ != 0 ? pendingLootMoneyGuid_ : currentLoot_.lootGuid;
        pendingLootMoneyGuid_ = 0;
        pendingLootMoneyAmount_ = 0;
        pendingLootMoneyNotifyTimer_ = 0.0f;
        if (amount == 0) return;
        if (auto it = localLootState_.find(notifyGuid); it != localLootState_.end()) it->second.moneyTaken = true;
        owner_.addLocalChatLine(ChatType::MONEY, interface_text::lootMoneyLine(amount, soleLooter, uiText));
        if (notifyGuid != 0) recentLootMoneyAnnounceCooldowns_[notifyGuid] = 1.5f;
    };
    table[Opcode::SMSG_LOOT_CLEAR_MONEY] = [this](network::Packet& /*packet*/) {
        clearLootMoney();
    };

    // ---- Read item (books) (moved from GameHandler) ----
    table[Opcode::SMSG_READ_ITEM_OK] = [this](network::Packet& packet) {
        // 0x006d5d90 (0xae): the item is marked read (0x00707060) - nothing
        // more without its object - and its page drawn again if it is the one
        // being read (0x00589e90 with 1).
        if (!packet.hasRemaining(8)) return;
        const uint64_t itemGuid = packet.readUInt64();
        if (!owner_.markItemRead(itemGuid)) return;
        owner_.refreshReadItemPage(itemGuid);
    };
    table[Opcode::SMSG_READ_ITEM_FAILED] = [this](network::Packet& packet) {
        // No words: 0x006d5d90 answers a refusal with ITEM_TEXT_TRANSLATION or
        // ITEM_TEXT_CLOSED and nothing on screen. This printed "You cannot
        // read this item." twice, red and in chat.
        //
        // The item's guid and a reason. 0 draws the item's page again, as
        // SMSG_READ_ITEM_OK does but without marking it read. 1 is a text in
        // a language still being worked out: the page drawn, then ITEM_TEXT_TRANSLATION with the
        // uint32 after it in seconds ("%f" of milliseconds * 0.001), which is
        // what runs the frame's progress bar. Anything else closes the reading
        // window, if it is this item's.
        if (!packet.hasRemaining(9)) return;
        const uint64_t itemGuid = packet.readUInt64();
        switch (server_notice::readItemFailure(packet.readUInt8())) {
            case server_notice::ReadItemFailure::Readable:
                owner_.refreshReadItemPage(itemGuid);
                break;
            case server_notice::ReadItemFailure::Translate: {
                // The page drawn at no skill in its language first (0x00589e90 with 0).
                owner_.refreshReadItemPage(itemGuid, false);
                if (!packet.hasRemaining(4)) return;
                char seconds[32];
                std::snprintf(seconds, sizeof(seconds), "%f",
                              static_cast<double>(static_cast<float>(static_cast<int32_t>(packet.readUInt32())) * 0.001f));
                owner_.fireAddonEvent("ITEM_TEXT_TRANSLATION", {seconds});
                break;
            }
            case server_notice::ReadItemFailure::Close:
                if (itemGuid != 0 && itemGuid == owner_.getBookObject())
                    owner_.fireAddonEvent("ITEM_TEXT_CLOSED", {});
                break;
        }
    };

    // ---- Loot roll start / notifications ----
    table[Opcode::SMSG_LOOT_START_ROLL] = [this](network::Packet& packet) {
        // objectGuid(8) + mapId(4) (WotLK) + lootSlot(4) + itemId(4) +
        // randSuffix(4) + randProp(4) + itemCount(4) + countdown(4) + voteMask(1)
        //
        // itemCount - "items in stack" - was missing, so the countdown was read
        // from it and the vote mask from the countdown's first byte. The
        // countdown drives the bar that times the roll out and the mask decides
        // which of need, greed and disenchant are even offered.
        //
        // Chosen by the length rather than by the expansion: WotLK is verified
        // against Group::SendLootStartRoll, and rather than guess whether a
        // pre-WotLK realm sends the field, take it when the packet is long
        // enough to hold it.
        const bool hasMapId = isActiveExpansion("wotlk");
        const size_t baseSz = hasMapId ? 33 : 29;
        if (packet.getRemainingSize() < baseSz) return;
        const bool hasItemCount = packet.getRemainingSize() >= baseSz + 4;
        uint64_t objectGuid = packet.readUInt64();
        // 0x006fb2c0: a roll for loot on another map than the player's is
        // dropped unopened.
        if (hasMapId && packet.readUInt32() != owner_.getCurrentMapId()) {
            packet.skipAll();
            return;
        }
        uint32_t lootSlot = packet.readUInt32();
        uint32_t itemId   = packet.readUInt32();
        const uint32_t randomSuffix = packet.readUInt32();
        const auto randomProperty = static_cast<int32_t>(packet.readUInt32());
        const uint32_t itemCount = hasItemCount ? packet.readUInt32() : 1;
        uint32_t countdown = packet.readUInt32();
        uint8_t  voteMask  = packet.readUInt8();

        // Resolve item name from cache
        owner_.ensureItemInfo(itemId);
        auto* info = owner_.getItemInfo(itemId);
        std::string itemName = (info && !info->name.empty()) ? info->name : ("Item #" + std::to_string(itemId));
        uint8_t quality = info ? static_cast<uint8_t>(info->quality) : 1;

        // Its own entry, kept alongside whatever else is being rolled for.
        // A boss puts four of these up at once and there was one slot to hold
        // them, so the last to arrive answered for all of them.
        LootRollEntry& roll = beginLootRoll(objectGuid, lootSlot);
        roll.itemId = itemId;
        roll.itemName = itemName;
        roll.randomPropertyId = randomProperty;
        roll.randomSuffix = randomSuffix;
        roll.itemQuality = quality;
        roll.rollCountdownMs = countdown;
        roll.voteMask = voteMask;
        roll.itemCount = itemCount;
        roll.rollStartedAt = std::chrono::steady_clock::now();
        // No line: the original opens the roll window and says nothing
        // (0x006fb2c0). "Loot roll started for ..." was this client's own.
        // The roll id the interface will ask every later question by. Its own
        // number: the slot plus one was unique only while one roll was open,
        // and two corpses both rolling their first item shared it.
        //
        // Only once the item is known (0x006fb2c0 asks the item cache with
        // 0x006fb1f0): an item not cached yet is asked for, the found answer
        // opens the frame, and one that found nothing drops the roll unseen.
        if (info && info->valid) {
            assessLootRoll(roll, *info);
            openLootRollFrame(roll.rollId);
        } else {
            const int rollId = roll.rollId;
            owner_.askItemThen(itemId, "start loot roll " + std::to_string(rollId),
                               [this, rollId](bool found) {
                for (auto it = lootRolls_.begin(); it != lootRolls_.end(); ++it) {
                    if (it->rollId != rollId) continue;
                    if (!found) {
                        lootRolls_.erase(it);
                        return;
                    }
                    if (const auto* got = owner_.getItemInfo(it->itemId)) {
                        it->itemName = got->name;
                        it->itemQuality = static_cast<uint8_t>(got->quality);
                        assessLootRoll(*it, *got);
                    }
                    openLootRollFrame(rollId);
                    return;
                }
            });
        }
    };

    table[Opcode::SMSG_LOOT_ALL_PASSED] = [this](network::Packet& packet) {
        // objectGuid(8) + lootSlot(4) + itemId(4) + randProp(4) + randSuffix(4):
        // 0x006fb600 reads the property before the seed (record +0x20, then
        // +0x24), the other way round from START_ROLL, ROLL and ROLL_WON.
        if (!packet.hasRemaining(24)) return;
        const uint64_t passedGuid = packet.readUInt64();
        const uint32_t passedSlot = packet.readUInt32();
        uint32_t itemId     = packet.readUInt32();
        const int32_t randProp = static_cast<int32_t>(packet.readUInt32());
        const uint32_t randSuffix = packet.readUInt32();
        // LOOT_ROLL_ALL_PASSED as CHAT_MSG_LOOT (0x006fb470), its link with
        // the item's random property and seed (0x0061e360) - once the item is
        // known (0x0067ca30 with 0x006fb560; nothing for one not found).
        const auto print = [this, itemId, randProp, randSuffix]() {
            owner_.addLocalChatLine(ChatType::LOOT, interfaceFormat("LOOT_ROLL_ALL_PASSED", "Everyone passed on: %s",
                {rollItemLink(itemId, randProp, randSuffix)}));
        };
        if (owner_.getItemInfo(itemId) && owner_.getItemInfo(itemId)->valid) {
            print();
        } else {
            owner_.askItemThen(itemId, "loot all passed " + std::to_string(passedGuid) + ":" + std::to_string(passedSlot),
                               [print](bool found) { if (found) print(); });
        }
        endLootRoll(passedGuid, passedSlot);
        // The open loot's slot is free to take (0x006dc770).
        lootSlotRollDecided(passedGuid, passedSlot);
    };

    table[Opcode::SMSG_LOOT_ITEM_NOTIFY] = [](network::Packet& packet) {
        // Read and dropped, as the original does (0x006ced80): the line about
        // an item is SMSG_ITEM_PUSH_RESULT's. This printed "You receive loot:"
        // a second time, in English, for every item.
        packet.skipAll();
    };

    table[Opcode::SMSG_LOOT_SLOT_CHANGED] = [this](network::Packet& packet) {
        // 0x006d58d0: the loot object's guid and the slot, then - only for the
        // loot open now - the item, its display, suffix, property and count,
        // which take the row of that slot or else the first empty one
        // (0x00589a30). Read the slot first before, so the guid's low byte
        // was taken for it and the item was never put in.
        if (!packet.hasRemaining(9)) { packet.skipAll(); return; }
        const uint64_t lootGuid = packet.readUInt64();
        const uint8_t slotIdx = packet.readUInt8();
        if (!lootWindowOpen_ || lootGuid != currentLoot_.lootGuid || !packet.hasRemaining(20)) {
            packet.skipAll();
            return;
        }
        LootItem changed;
        changed.slotIndex = slotIdx;
        changed.itemId = packet.readUInt32();
        changed.displayInfoId = packet.readUInt32();
        changed.randomSuffix = packet.readUInt32();
        changed.randomPropertyId = packet.readUInt32();
        changed.count = packet.readUInt32();
        auto& items = currentLoot_.items;
        auto row = std::find_if(items.begin(), items.end(), [&](const LootItem& it) {
            return !it.looted && it.slotIndex == slotIdx;
        });
        if (row == items.end())
            row = std::find_if(items.begin(), items.end(), [](const LootItem& it) { return it.looted; });
        if (row == items.end()) {
            if (items.size() >= 18) return;
            items.push_back(LootItem{});
            row = items.end() - 1;
        }
        changed.lootSlotType = row->lootSlotType;
        *row = changed;
        const size_t rowIndex = static_cast<size_t>(row - items.begin());
        LOG_DEBUG("SMSG_LOOT_SLOT_CHANGED: slot=", (int)slotIdx);
        // 0x00589a30: the row's item is asked of the item cache (0x0067ca30)
        // with 0x00589460 to call. One it does not hold is counted with the
        // loot's other awaited items and marked (0xfb); its answer raises
        // the row's LOOT_SLOT_CHANGED, and the last answer the loot's
        // LOOT_OPENED 0 again (or the auto loot). LOOT_SLOT_CHANGED is raised
        // here only while nothing is awaited - a known item changed while
        // others are still asked for is drawn by that LOOT_OPENED. The
        // interface's slot is the row's place in the list, after the coin
        // when there is one, not the server's number.
        const int coin = currentLoot_.hasCoinSlot() ? 1 : 0;
        const auto* info = changed.itemId != 0 ? owner_.getItemInfo(changed.itemId) : nullptr;
        if (changed.itemId != 0 && (!info || !info->valid) && rowIndex < lootRowsChangedUnknown_.size()) {
            lootRowsChangedUnknown_[rowIndex] = true;
            ++lootItemsAwaited_;
            const uint64_t lootGuid = currentLoot_.lootGuid;
            const uint32_t itemId = changed.itemId;
            owner_.askItemThen(itemId, "loot slot " + std::to_string(lootGuid) + " " + std::to_string(rowIndex),
                               [this, lootGuid, itemId](bool found) {
                if (!found || !lootWindowOpen_ || currentLoot_.lootGuid != lootGuid) return;
                const int coinSlots = currentLoot_.hasCoinSlot() ? 1 : 0;
                for (size_t i = 0; i < currentLoot_.items.size() && i < lootRowsChangedUnknown_.size(); ++i) {
                    if (!lootRowsChangedUnknown_[i] || currentLoot_.items[i].itemId != itemId) continue;
                    lootRowsChangedUnknown_[i] = false;
                    if (owner_.addonEventCallbackRef())
                        owner_.addonEventCallbackRef()("LOOT_SLOT_CHANGED",
                                                       {std::to_string(coinSlots + static_cast<int>(i) + 1)});
                }
                if (--lootItemsAwaited_ != 0) return;
                lootReady();
            });
        } else if (lootItemsAwaited_ == 0 && owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("LOOT_SLOT_CHANGED",
                                           {std::to_string(coin + static_cast<int>(rowIndex) + 1)});
        }
    };

    // ---- Item push result ----
    table[Opcode::SMSG_ITEM_PUSH_RESULT] = [this](network::Packet& packet) {
        // guid(8)+received(4)+created(4)+displayInChat(4)+bagSlot(1)
        //   +slot(4)+itemId(4)+suffixFactor(4)+randomPropertyId(4)+count(4)
        // TBC and WotLK then add countInInventory(4); classic does not.
        if (!packet.hasRemaining(41)) return;
        uint64_t guid = packet.readUInt64();
        const bool self = guid == owner_.getPlayerGuid();
        const bool received   = packet.readUInt32() != 0;
        const bool created    = packet.readUInt32() != 0;
        const bool showInChat = packet.readUInt32() != 0;
        const uint8_t bagSlot = packet.readUInt8();
        const uint32_t slot = packet.readUInt32();
        uint32_t itemId = packet.readUInt32();
        /*uint32_t suffixFactor  =*/ packet.readUInt32();
        int32_t randomProp = static_cast<int32_t>(packet.readUInt32());
        uint32_t count = packet.readUInt32();
        const uint32_t totalCount = packet.readUInt32();

        // A party member's push is a line in chat and nothing else (0x00523900):
        // "X bekommt Beute: ..." for loot, "X stellt her: ..." for a creation.
        // This dropped them unread.
        interface_text::ItemPush push{.self = self, .received = received, .created = created,
                                      .showInChat = showInChat, .count = count};
        const std::string who = self ? std::string() : owner_.lookupName(guid);

        auto* info = owner_.getItemInfo(itemId);
        // Which bag button the item landed in, in the numbering the interface
        // uses. Item::GetBagSlot answers the container's own inventory slot -
        // 19 to 22 for the four worn bags - or INVENTORY_SLOT_BAG_0, 255, for
        // the backpack. FrameXML's buttons take their ids from
        // GetInventorySlotInfo("Bag0Slot") and friends, which are 20 to 23,
        // with MainMenuBarBackpackButton declared id="0" in the XML. So the
        // worn bags are one apart and the backpack is a special case. A key
        // pushed into the keyring (bag 255, slots 86 to 117) is -2, which no
        // bag button has (0x00523900: 255 -> -3 for those slots, else -1,
        // then + 1) - before, the backpack flashed for it.
        const int bagButtonId = bagSlot != 255 ? static_cast<int>(bagSlot) + 1
                                : (slot >= 86 && slot < 118) ? -2 : 0;

        if (!info || info->name.empty()) {
            // Item info not yet cached - defer notification
            owner_.pendingItemPushNotifsRef().push_back({.itemId = itemId, .count = count,
                .bagButtonId = bagButtonId, .self = self, .received = received,
                .created = created, .showInChat = showInChat, .randomProp = randomProp, .who = who,
                .receiver = guid, .bagSlot = bagSlot, .slot = slot, .totalCount = totalCount});
            owner_.ensureItemInfo(itemId);
            return;
        }
        std::string itemName = owner_.itemNameWithProperty(info->name, randomProp);
        uint32_t quality = info->quality;
        std::string link = buildItemLink(itemId, quality, itemName, owner_.getPlayerLevel());
        // Before the line (0x00523900).
        if (self && owner_.addonEventCallbackRef()) {
            fireBagUpdates();
            // ITEM_PUSH(bagSlot, icon), which is what the bag button's flash
            // animation reads: mainmenubarbagbuttons compares its own GetID
            // against the first and calls ReplaceIconTexture with the second.
            // This sent the item id and the stack count instead - two numbers
            // where a bag id and a texture were meant - so the comparison
            // never matched and the animation has never once played.
            owner_.addonEventCallbackRef()("ITEM_PUSH",
                    {std::to_string(bagButtonId),
                     owner_.getItemIconPath(info->displayInfoId)});
        }
        // LOOT_ITEM_SELF, LOOT_ITEM_PUSHED_SELF or LOOT_ITEM_CREATED_SELF (and
        // their _MULTIPLE) as CHAT_MSG_LOOT, as 0x00523900 picks them from the
        // packet's flags - and none when the server says not to show it. This
        // printed "Received item: [x] x2" as a system line for all of them.
        owner_.addLocalChatLine(ChatType::LOOT, interface_text::itemPushLine(push, link, who, uiText));
        triggerItemPushTutorials(guid, *info, bagSlot, slot);
        if (!self) return;
        if (auto* qh = owner_.getQuestHandler())
            qh->announceQuestItemPushed(itemId, count, totalCount, info->name);
        if (owner_.itemLootCallbackRef())
            owner_.itemLootCallbackRef()(itemId, count, quality, itemName);
    };

    // ---- Open container ----
    //
    // The realm names a container, never a slot, and 0x005d7110 is what turns
    // that name into a window: if the guid is the local player's own it raises
    // BAG_OPEN with 0, because the player object *is* the backpack's container;
    // otherwise it walks the eleven containers the player carries and raises
    // BAG_OPEN with that container's number for each one the guid matches.  The
    // number is the interface's own - worn bags from one, the purchased bank bags
    // straight after them, the same numbering fireBagUpdates below uses for
    // BAG_UPDATE - and ContainerFrame_OnEvent answers it with `self:Show()` when
    // it is the frame's own GetID.  That is how a bag the realm has just put on
    // the character opens a window by itself, and how each bank bag opens with
    // the bank.
    //
    // WoWee read the guid and logged it, so no window ever came from this
    // packet: bags had to be asked for by hand, one click at a time, and a bag
    // bought at a vendor stayed windowless until the bag key was pressed.  The
    // counterpart notice, BAG_CLOSED, has been sent since the bag-swap fix -
    // which made the gap worse than it looks, because a swap hides two windows
    // and nothing here brings either back.
    table[Opcode::SMSG_OPEN_CONTAINER] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(8)) return;
        const uint64_t containerGuid = packet.readUInt64();
        LOG_DEBUG("SMSG_OPEN_CONTAINER: guid=0x", std::hex, containerGuid, std::dec);

        int bagId = -1;
        if (containerGuid == owner_.getPlayerGuid()) {
            bagId = 0;  // the player object is the backpack's container
        } else {
            for (int i = 0; i < game::Inventory::NUM_BAG_SLOTS; ++i) {
                const uint64_t worn =
                    owner_.equipSlotGuidsRef()[game::Inventory::FIRST_BAG_EQUIP_SLOT + i];
                if (worn != 0 && worn == containerGuid) { bagId = i + 1; break; }
            }
            if (bagId < 0) {
                for (int i = 0; i < effectiveBankBagSlots_; ++i) {
                    const uint64_t bankBag = bankBagSlotGuids_[static_cast<size_t>(i)];
                    if (bankBag != 0 && bankBag == containerGuid) {
                        bagId = game::Inventory::NUM_BAG_SLOTS + 1 + i;
                        break;
                    }
                }
            }
        }
        // A guid matching no container of ours asks for a window nothing here
        // can number - a bag the client has not been told about yet, which the
        // client itself leaves unopened.
        if (bagId < 0) return;
        if (auto& fire = owner_.addonEventCallbackRef()) fire("BAG_OPEN", {std::to_string(bagId)});
    };

    // ---- Sell / Buy / Inventory ----
    table[Opcode::SMSG_SELL_ITEM] = [this](network::Packet& packet) {
        if ((packet.getRemainingSize()) >= 17) {
            uint64_t vendorGuid = packet.readUInt64();
            uint64_t itemGuid = packet.readUInt64();
            uint8_t result = packet.readUInt8();
            LOG_INFO("SMSG_SELL_ITEM: vendorGuid=0x", std::hex, vendorGuid,
                     " itemGuid=0x", itemGuid, std::dec,
                     " result=", static_cast<int>(result));
            if (result == 0) {
                auto pending = pendingSellToBuyback_.find(itemGuid);
                if (pending != pendingSellToBuyback_.end()) {
                    pendingSellToBuyback_.erase(pending);
                    reconcileBuybackSlots();
                } else {
                    LOG_WARNING("Successful sale had no pending buyback entry: itemGuid=0x",
                                std::hex, itemGuid, std::dec);
                }
                // No PLAYER_MONEY: 0x006d1540 raises nothing for a sale; the
                // price comes with the coinage field (0x006da070).
                if (owner_.addonEventCallbackRef()) fireBagUpdates();
            } else {
                auto it = pendingSellToBuyback_.find(itemGuid);
                if (it != pendingSellToBuyback_.end()) {
                    pendingSellToBuyback_.erase(it);
                }
                const auto rejected = std::find_if(
                    buybackItems_.begin(), buybackItems_.end(),
                    [itemGuid](const BuybackItem& item) {
                        return item.itemGuid == itemGuid;
                    });
                if (rejected != buybackItems_.end()) {
                    // A row the interface showed (ring slot known) going away
                    // is news; the hidden one of this sale is not.
                    const bool shown = rejected->wireSlot != 0;
                    buybackItems_.erase(rejected);
                    if (shown) notifyBuybackChanged();
                }
                // The game error 0x006d1540 picks for the code, on screen
                // only. This printed "Sell failed: Can't sell item" in
                // English, red and in chat both; 5 and anything past 9 say
                // nothing at all.
                GameErrorText err;
                switch (result) {
                    case 1: err = {"ERR_ITEM_NOT_FOUND", "The item was not found."}; break;
                    case 2: err = {"ERR_VENDOR_NOT_INTERESTED", "The merchant doesn't want that item."}; break;
                    case 3: err = {"ERR_VENDOR_HATES_YOU", "That merchant doesn't like you."}; break;
                    case 4: err = {"ERR_NOT_OWNER", "You don't own that item."}; break;
                    case 6: err = {"ERR_DESTROY_NONEMPTY_BAG", "You can only do that with empty bags."}; break;
                    case 7: err = {"ERR_VENDOR_DOESNT_BUY", "You can't sell items to that merchant."}; break;
                    case 8: err = {"ERR_MUST_REPAIR_DURABILITY", "You must repair that item's durability to use it."}; break;
                    case 9: err = {"ERR_INTERNAL_BAG_ERROR", "Internal Bag Error"}; break;
                    default: break;
                }
                // Said only while the vendor is a unit in sight (0x004d4db0
                // mask 8); the item is let go either way (0x00513770).
                if (!owner_.getUnitByGuid(vendorGuid)) err = {};
                std::erase(awaitingRealm_, itemGuid);
                const char* msg = err.key ? err.key : "no error text";
                if (err.key) owner_.addUIError(uiText(err.key, err.enUS));
                if (err.key) owner_.playGameErrorSound(err.key);
                LOG_WARNING("SMSG_SELL_ITEM error: ", (int)result, " (", msg,
                            ") itemGuid=0x", std::hex, itemGuid,
                            " vendorGuid=0x", vendorGuid, std::dec);
            }
        }
    };

    table[Opcode::SMSG_INVENTORY_CHANGE_FAILURE] = [this](network::Packet& packet) {
        if (packet.getRemainingSize() < 1) return;
        uint8_t error = packet.readUInt8();
        if (error == 0) return;

        LOG_WARNING("SMSG_INVENTORY_CHANGE_FAILURE: error=", (int)error);
        // Two item guids and a bag byte, then what this error names: the
        // level wanted (1, 87) or the ItemLimitCategory (84, 85, 89) -
        // 0x006e2e90 reads them in that order.
        uint32_t arg = 0;
        uint8_t bagSlot = 0xFF;
        uint64_t item = 0;
        uint64_t other = 0;
        if (packet.hasRemaining(17)) {
            item = packet.readUInt64();
            other = packet.readUInt64();
            bagSlot = packet.readUInt8();
            if ((error == 1 || error == 87 || error == 84 || error == 85 || error == 89) &&
                packet.hasRemaining(4))
                arg = packet.readUInt32();
        }
        // Code 81 (EQUIP_ERR_EVENT_AUTOEQUIP_BIND_CONFIRM) would go on with a
        // container guid, a slot and a second container guid and park that
        // swap behind AUTOEQUIP_BIND_CONFIRM (0x006e1a70); a realm of this
        // client writes nothing after the bag byte for it, so it stays
        // silent here (it says no error line in 12340 either).

        // The game error 0x00753bb0 picks for the code, on screen only and in
        // the interface's words. This had its own English for each code -
        // "Cannot loot item: Inventory is full.", "Inventory error (N)." -
        // and wrote every one to the chat log as well.
        [&] {
            const GameErrorText err = inventoryChangeError(error);
            if (!err.key) return;
            std::string msg;
            const char* shownKey = err.key;
            if (error == 1 || error == 87) {
                msg = interfaceFormat(err.key, err.enUS, {std::to_string(arg)});
            } else if (error == 84 || error == 85 || error == 89) {
                // The category's quantity and name, in that order. The real
                // client cannot be without the row (0x006e2e90 stops the game
                // there); without it here there is nothing to say.
                const auto [name, quantity] = itemLimitCategory(owner_, arg);
                if (name.empty()) return;
                msg = interfaceFormat(err.key, err.enUS, {std::to_string(quantity), name});
            } else if (const std::string family = error == 16 ? wrongBagFamilyName(bagSlot) : std::string();
                       !family.empty()) {
                // 0x006d6720: the bag the item was put in names what it holds -
                // ItemBagFamily round(log2(its BagFamily)) + 1, in its own words.
                msg = interfaceFormat("ERR_WRONG_BAG_TYPE_SUBCLASS", "Only %s can be placed in that bag.", {family});
                shownKey = "ERR_WRONG_BAG_TYPE_SUBCLASS";
            } else {
                msg = uiText(err.key, err.enUS);
            }
            // 0x005216f0 raises UI_ERROR_MESSAGE only for a line that has
            // words; the sound comes either way.
            if (!msg.empty()) owner_.addUIError(msg);
            // And the line the game error speaks, where the client's table
            // gives it one (0x005216f0): a full bag's for every code that ends
            // in ERR_BAG_FULL, a missing proficiency's own, none for a full bank.
            owner_.playGameErrorSound(shownKey);
        }();

        const bool player = owner_.getPlayerGuid() != 0;
        if (item != 0 && player) {
            // The item the player asked to loot (+0x18e0 - an opened item)
            // refused: the open loot is let go (0x00523640(1, 0, 0)).
            if (item == pendingLootGuid_ && lootWindowOpen_) closeLoot();
            // And each cast the item began is cancelled (0x00806390).
            if (auto* spells = owner_.getSpellHandler()) spells->cancelCastsOfItem(item);
        }
        // Both items named are let go (0x006e2e90 -> 0x00513770 twice).
        if (item != 0) std::erase(awaitingRealm_, item);
        if (other != 0) std::erase(awaitingRealm_, other);
        // A loot still waiting to be taken at once (+0x18e8 - its items not
        // all known yet) is shown instead: event 0xf9 with 1.
        if (lootWindowOpen_ && autoLoot_ && player && owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("LOOT_OPENED", {"1"});
    };

    table[Opcode::SMSG_BUY_FAILED] = [this](network::Packet& packet) {
        if (packet.hasRemaining(13)) {
            uint64_t vendorGuid = packet.readUInt64();
            uint32_t itemIdOrSlot = packet.readUInt32();
            uint8_t errCode = packet.readUInt8();
            LOG_INFO("SMSG_BUY_FAILED: vendorGuid=0x", std::hex, vendorGuid, std::dec,
                     " item/slot=", itemIdOrSlot,
                     " err=", static_cast<int>(errCode),
                     " pendingBuybackSlot=", pendingBuybackSlot_,
                     " pendingBuybackWireSlot=", pendingBuybackWireSlot_,
                     " pendingBuyItemId=", pendingBuyItemId_,
                     " pendingBuyItemSlot=", pendingBuyItemSlot_);
            if (pendingBuybackSlot_ >= 0) {
                if (errCode == 0) {
                    // A missing slot is stale local state.  Never scan adjacent
                    // slots: another item may legitimately occupy them.
                    const auto stale = std::find_if(
                        buybackItems_.begin(), buybackItems_.end(),
                        [this](const BuybackItem& item) {
                            return item.wireSlot == pendingBuybackWireSlot_;
                        });
                    if (stale != buybackItems_.end()) {
                        buybackItems_.erase(stale);
                        notifyBuybackChanged();
                    }
                    pendingBuybackSlot_ = -1;
                    pendingBuybackWireSlot_ = 0;
                    if (currentVendorItems_.vendorGuid != 0 && owner_.getSocket() && owner_.getState() == WorldState::IN_WORLD) {
                        auto pkt = ListInventoryPacket::build(currentVendorItems_.vendorGuid);
                        owner_.getSocket()->send(pkt);
                    }
                    // Code 0 is ERR_ITEM_NOT_FOUND for a buyback as for a
                    // purchase (0x006cdba0) - this said "That buyback item
                    // is no longer available." in English.
                    owner_.addUIError(uiText("ERR_ITEM_NOT_FOUND", "The item was not found."));
                    owner_.playGameErrorSound("ERR_ITEM_NOT_FOUND");
                    return;
                }
                pendingBuybackSlot_ = -1;
                pendingBuybackWireSlot_ = 0;
            }
            // Sold out (1) at the open merchant: 0x006cdba0 looks the number
            // up among the list's row numbers (+0 of each 0x20-byte row at
            // 0x00c9d7d0, not the item id at +4), and each row that has it is
            // left with none and raises MERCHANT_UPDATE (0x005840e0). A realm
            // naming the item id here matches no row: no change, no event.
            if (errCode == 1 && vendorGuid != 0 && vendorGuid == currentVendorItems_.vendorGuid) {
                for (auto& vi : currentVendorItems_.items) {
                    if (vi.slot != itemIdOrSlot) continue;
                    vi.maxCount = 0;
                    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("MERCHANT_UPDATE", {});
                }
            }
            // The game error 0x006cdba0 picks for the code, on screen only.
            // This had English of its own for five codes - two of them on
            // the wrong numbers - and "Purchase failed." for the rest, in
            // chat as well; 6 says nothing.
            GameErrorText err;
            switch (errCode) {
                case 1: case 7: err = {"ERR_VENDOR_SOLD_OUT", "That item is currently sold out."}; break;
                case 2:  err = {"ERR_NOT_ENOUGH_MONEY", "You don't have enough money."}; break;
                case 4:  err = {"ERR_VENDOR_HATES_YOU", "That merchant doesn't like you."}; break;
                case 5:  err = {"ERR_VENDOR_TOO_FAR", "You are too far away."}; break;
                case 6:  break;
                case 8:  err = {"ERR_ITEM_MAX_COUNT", "You can't carry any more of those items."}; break;
                case 11: err = {"ERR_CANT_EQUIP_RANK", "You don't have the required rank for that item"}; break;
                case 12: err = {"ERR_CANT_EQUIP_REPUTATION", "You don't have the required reputation for that item"}; break;
                default: err = {"ERR_ITEM_NOT_FOUND", "The item was not found."}; break;
            }
            if (!err.key) return;
            owner_.addUIError(uiText(err.key, err.enUS));
            owner_.playGameErrorSound(err.key);
        }
    };

    table[Opcode::SMSG_BUY_ITEM] = [this](network::Packet& packet) {
        if (packet.hasRemaining(20)) {
            const uint64_t vendorGuid = packet.readUInt64();
            const uint32_t vendorSlot = packet.readUInt32();   // 1-based, as the list numbers them
            const uint32_t newCount   = packet.readUInt32();   // 0xFFFFFFFF for an unlimited item
            /*uint32_t itemCount =*/ packet.readUInt32();

            // The stock left, said now rather than at the next reopen.
            //
            // The slot and the remaining count were read off this packet and
            // dropped. For a limited item - a recipe the vendor has one of, a
            // faction reward - that meant the count beside it never changed
            // when it was bought: MERCHANT_UPDATE redrew from the list the
            // window opened with, which still had the old number, and only
            // closing and reopening the vendor pulled a fresh one. The server
            // numbers the slot the same way here and in the list, so the two
            // match directly; 0xFFFFFFFF is its way of saying unlimited, which
            // is -1 here. Only the open merchant's (0x006cdd10 compares the
            // guid with DAT_00c9ea90), and MERCHANT_UPDATE only for it, once
            // (0x005840e0) - this raised it for any merchant's packet.
            const bool atMerchant = vendorGuid != 0 && vendorGuid == currentVendorItems_.vendorGuid;
            for (auto& vi : currentVendorItems_.items) {
                if (!atMerchant) break;
                if (vi.slot != vendorSlot) continue;
                vi.maxCount = (newCount == 0xFFFFFFFFu)
                                  ? -1 : static_cast<int32_t>(newCount);
                break;
            }
            // Successful buyback: remove the entry from the local buyback list.
            // Without this the pending slot lingered and a later unrelated
            // SMSG_BUY_FAILED could misread it as a buyback retry.
            if (pendingBuybackSlot_ >= 0) {
                const auto bought = std::find_if(
                    buybackItems_.begin(), buybackItems_.end(),
                    [this](const BuybackItem& item) {
                        return item.wireSlot == pendingBuybackWireSlot_;
                    });
                // No line: 0x006cdd10 only updates the merchant's stock. This
                // printed "Bought back: [item]" in English; the item's own
                // SMSG_ITEM_PUSH_RESULT line is what the real client shows.
                if (bought != buybackItems_.end()) buybackItems_.erase(bought);
                pendingBuybackSlot_ = -1;
                pendingBuybackWireSlot_ = 0;
                if (owner_.addonEventCallbackRef()) {
                    if (atMerchant) owner_.addonEventCallbackRef()("MERCHANT_UPDATE", {});
                    fireBagUpdates();
                }
                return;
            }
            // Nor for a purchase - "Purchased: [item] xN" was this client's
            // own English; the push result says what arrived.
            pendingBuyItemId_   = 0;
            pendingBuyItemSlot_ = 0;
            if (owner_.addonEventCallbackRef()) {
                if (atMerchant) owner_.addonEventCallbackRef()("MERCHANT_UPDATE", {});
                fireBagUpdates();
            }
        }
    };

    // ---- Vendor / Trainer ----
    table[Opcode::SMSG_LIST_INVENTORY] = [this](network::Packet& packet) { handleListInventory(packet); };
    table[Opcode::SMSG_TRAINER_LIST] = [this](network::Packet& packet) { handleTrainerList(packet); };

    // ---- Mail ----
    table[Opcode::SMSG_SHOW_MAILBOX] = [this](network::Packet& packet) { handleShowMailbox(packet); };
    table[Opcode::SMSG_MAIL_LIST_RESULT] = [this](network::Packet& packet) { handleMailListResult(packet); };
    table[Opcode::SMSG_SEND_MAIL_RESULT] = [this](network::Packet& packet) { handleSendMailResult(packet); };
    table[Opcode::SMSG_RECEIVED_MAIL] = [this](network::Packet& packet) { handleReceivedMail(packet); };
    table[Opcode::MSG_QUERY_NEXT_MAIL_TIME] = [this](network::Packet& packet) { handleQueryNextMailTime(packet); };

    // ---- Bank ----
    table[Opcode::SMSG_SHOW_BANK] = [this](network::Packet& packet) { handleShowBank(packet); };
    table[Opcode::SMSG_BUY_BANK_SLOT_RESULT] = [this](network::Packet& packet) { handleBuyBankSlotResult(packet); };

    // ---- Guild Bank ----
    table[Opcode::SMSG_GUILD_BANK_LIST] = [this](network::Packet& packet) { handleGuildBankList(packet); };
    // The money the player may still take today, an int32 (-1 no limit), and
    // GUILDBANK_UPDATE_WITHDRAWMONEY (0x005a4ab0).
    table[Opcode::MSG_GUILD_BANK_MONEY_WITHDRAWN] = [this](network::Packet& packet) {
        if (GuildBankMoneyWithdrawnParser::parse(packet, guildBankWithdrawMoney_)) {
            if (owner_.addonEventCallbackRef())
                owner_.addonEventCallbackRef()("GUILDBANK_UPDATE_WITHDRAWMONEY", {});
        }
        packet.skipAll();
    };
    // The reply shares its opcode with the request: a tab id and its text.
    table[Opcode::MSG_QUERY_GUILD_BANK_TEXT] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(1)) return;
        const uint8_t tabId = packet.readUInt8();
        // Kept as 0x005a4ae0 keeps it (0x007e1830: 2048 characters, no '|').
        std::string text = clientTextCopy(packet.readString(), 0x800, 0x2000, false);
        if (tabId < guildBankTabText_.size()) guildBankTabText_[tabId] = std::move(text);
        // The panel asked for this text and was never told it arrived, so the
        // info box kept whatever it was drawn with. Its handler reads the tab
        // back with GetGuildBankText, counting tabs from one.
        if (owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("GUILDBANK_UPDATE_TEXT", {std::to_string(tabId + 1)});
    };

    // ---- Auction House ----
    table[Opcode::MSG_AUCTION_HELLO] = [this](network::Packet& packet) { handleAuctionHello(packet); };
    table[Opcode::SMSG_AUCTION_LIST_RESULT] = [this](network::Packet& packet) { handleAuctionListResult(packet); };
    table[Opcode::SMSG_AUCTION_OWNER_LIST_RESULT] = [this](network::Packet& packet) { handleAuctionOwnerListResult(packet); };
    table[Opcode::SMSG_AUCTION_LIST_PENDING_SALES] = [this](network::Packet& packet) { handleAuctionPendingSales(packet); };
    table[Opcode::SMSG_AUCTION_BIDDER_LIST_RESULT] = [this](network::Packet& packet) { handleAuctionBidderListResult(packet); };
    table[Opcode::SMSG_AUCTION_COMMAND_RESULT] = [this](network::Packet& packet) { handleAuctionCommandResult(packet); };

    table[Opcode::SMSG_AUCTION_OWNER_NOTIFICATION] = [this](network::Packet& packet) {
        // SendAuctionOwnerNotification writes:
        //   auctionId(4) bid(4) unk(4) unkGuid(8) item_template(4) unk(4)
        //   unkTime(float 4) = 32 bytes.
        // Sent only when an owned auction SELLS - expiry and outbids arrive on
        // their own opcodes (SMSG_AUCTION_REMOVED_NOTIFICATION /
        // SMSG_AUCTION_BIDDER_NOTIFICATION).
        //
        // The item entry is at offset 20 and reading field 3 made every "sold"
        // line say "Item #0". That was fixed by counting six uint32s to reach
        // twenty, which lands in the right place and describes the packet
        // wrongly: the twelve bytes in the middle are one eight-byte guid and
        // one word, not three words. Written out properly here so the next
        // person to add a field does not count from a layout that is not the
        // one on the wire.
        //
        // 0x005a0790 speaks only when the guid is zero, and then by the bid:
        // ERR_AUCTION_SOLD_S for a sale, ERR_AUCTION_EXPIRED_S for none -
        // system chat, the item named plainly. A non-zero guid is a new
        // bidder on one of the player's auctions, which only updates the
        // list. This printed "Your auction of [item] has sold!" in English
        // for every one of them.
        if (packet.hasRemaining(28)) {
            const uint32_t auctionId = packet.readUInt32();
            const uint32_t bid = packet.readUInt32();
            const uint32_t increment = packet.readUInt32();
            const uint64_t bidderGuid = packet.readUInt64();
            const uint32_t itemEntry = packet.readUInt32();
            const int32_t randomProp = static_cast<int32_t>(packet.readUInt32());
            const float delay = packet.hasRemaining(4) ? packet.readFloat() : 0.0f;
            if (bidderGuid == 0) {
                if (bid != 0)
                    auctionItemLine(owner_, itemEntry, randomProp, "ERR_AUCTION_SOLD_S",
                                    "A buyer has been found for your auction of %s.");
                else
                    auctionItemLine(owner_, itemEntry, randomProp, "ERR_AUCTION_EXPIRED_S",
                                    "Your auction of %s has expired.");
                // 0x005a0790 -> 0x005704d0: the mail is looked at again, a
                // sale's money after the packet's delay, an expired item's
                // return at once; then the auction is in no list any more
                // (0x0059f2f0). Both were left out: the mail icon waited for
                // the next mail-time answer and the sold row stayed listed.
                checkForMail(bid != 0 ? delay : 0.0f);
                forgetAuction(auctionId);
            } else if (auctioneerGuid_ != 0) {
                // A new bid on an own auction while a house is open: its own
                // row and the search's take it (0x005a0790; AC never sends).
                auctionBidIs(auctionId, bid, increment, bidderGuid, /*inSearch=*/true, /*ownAuction=*/true);
            }
        }
        packet.skipAll();
    };

    table[Opcode::SMSG_AUCTION_BIDDER_NOTIFICATION] = [this](network::Packet& packet) {
        // WotLK format: auctionHouseId(4) + auctionId(4) + bidderGuid(8) +
        // bidAmount(4) + outbidAmount(4) + itemEntry(4) + randomPropertyId(4) = 32 bytes.
        // Previously read auctionHouseId as auctionId and auctionId as itemEntry,
        // so outbid messages always referenced the wrong item.
        if (!packet.hasRemaining(32)) { packet.skipAll(); return; }
        const uint32_t auctionHouseId = packet.readUInt32();
        const uint32_t auctionId = packet.readUInt32();
        const uint64_t bidderGuid = packet.readUInt64();
        const uint32_t bidAmount = packet.readUInt32();
        const uint32_t outbidAmount = packet.readUInt32();
        uint32_t itemEntry = packet.readUInt32();
        int32_t bidRandProp = static_cast<int32_t>(packet.readUInt32());
        // 0x005a0480: a bid of zero is an auction won, ERR_AUCTION_WON_S;
        // anything else is ERR_AUCTION_OUTBID_S - system chat, the item named
        // plainly. This said "You have been outbid on [item]." in English
        // for both, so a won auction read as a lost one.
        if (bidAmount == 0)
            auctionItemLine(owner_, itemEntry, bidRandProp, "ERR_AUCTION_WON_S",
                            "You won an auction for %s");
        else
            auctionItemLine(owner_, itemEntry, bidRandProp, "ERR_AUCTION_OUTBID_S",
                            "You have been outbid on %s.");
        // Won, it is in no list any more; outbid, it is kept for the next
        // asking, and its rows are told - only while that house is the one
        // open (0x005a0480 compares 0x00c0f3f0 with the packet's house).
        if (bidAmount == 0) {
            forgetAuction(auctionId);
        } else {
            const std::pair outbid{auctionHouseId, auctionId};
            if (std::find(auctionsOutbid_.begin(), auctionsOutbid_.end(), outbid) == auctionsOutbid_.end())
                auctionsOutbid_.push_back(outbid);
            if (auctionHouseId_ != 0 && auctionHouseId_ == auctionHouseId)
                auctionBidIs(auctionId, bidAmount, outbidAmount, bidderGuid, /*inSearch=*/true);
        }
        packet.skipAll();
        // Either way the mail is looked at again (0x005704d0(0)): asked with
        // MSG_QUERY_NEXT_MAIL_TIME and UPDATE_PENDING_MAIL, or once the mailbox
        // closes - the won item or the returned bid comes by mail.
        checkForMail(0.0f);
    };

    table[Opcode::SMSG_AUCTION_REMOVED_NOTIFICATION] = [this](network::Packet& packet) {
        if (packet.hasRemaining(12)) {
            const uint32_t auctionId = packet.readUInt32();
            uint32_t itemEntry = packet.readUInt32();
            int32_t itemRandom = static_cast<int32_t>(packet.readUInt32());
            forgetAuction(auctionId);
            // ERR_AUCTION_REMOVED_S, system chat (0x005a0ac0) - the seller
            // took the auction down. This said "Your auction of [item] has
            // expired." in English, which is a different line.
            auctionItemLine(owner_, itemEntry, itemRandom, "ERR_AUCTION_REMOVED_S",
                            "Your auction of %s has been cancelled by the seller.");
        }
        packet.skipAll();
    };

    // ---- Equipment Sets ----
    table[Opcode::SMSG_EQUIPMENT_SET_LIST] = [this](network::Packet& packet) { handleEquipmentSetList(packet); };
    table[Opcode::SMSG_EQUIPMENT_SET_SAVED] = [this](network::Packet& packet) {
        // index(4) then the set's guid, PACKED - the server writes it with
        // appendPackGUID, not as a plain uint64.
        //
        // Read as eight flat bytes it was neither the guid nor eight bytes:
        // a packed guid is a one-byte mask and only the non-zero bytes after
        // it, so a new set's guid came out as the mask plus whatever followed
        // the packet. The guid is what every later request names the set by -
        // updating it, deleting it, wearing it - so each one addressed a set
        // the server does not have, and the local list grew a duplicate row
        // every time a set was saved. Nothing about that reads as a parse
        // fault: a guid is a number and a wrong one is still a number.
        //
        // The old guard wanted twelve bytes for a packet whose shortest valid
        // form is five, so an all-zero guid was dropped rather than read.
        //
        // No line and no event: 0x005ae760 only stores the guid, or takes the
        // set the server would not keep (a guid of none) off the list. What
        // the save changed was told as it was sent.
        if (!packet.hasRemaining(5)) return;
        const uint32_t setIndex = packet.readUInt32();
        const uint64_t setGuid = packet.readPackedGuid();
        equipment_sets::saved(equipmentSets_, setIndex, setGuid);
        rebuildEquipmentSetInfo();
        LOG_INFO("SMSG_EQUIPMENT_SET_SAVED: index=", setIndex, " guid=", setGuid);
    };

    table[Opcode::SMSG_EQUIPMENT_SET_USE_RESULT] = [this](network::Packet& packet) {
        if (packet.hasRemaining(1)) {
            uint8_t result = packet.readUInt8();
            equipmentSwapPending_ = false;
            // 0x005af710: EQUIPMENT_SWAP_FINISHED - 1 for a swap that went
            // through, 0 for one that did not - with the set's name.
            std::string setName = kEventNil;
            for (const auto& es : equipmentSets_) {
                if (es.setId == pendingUseSetId_) { setName = es.name; break; }
            }
            pendingUseSetId_ = 0;
            // 0x005af710: the event, the bags-full line for 4, then the bars'
            // usability rewrite (0x005aa470) - after the line, so the engine
            // waits for it (equipmentSwapErrorFollows).
            equipmentSwapErrorFollows_ = result == 4;
            if (owner_.addonEventCallbackRef())
                owner_.addonEventCallbackRef()("EQUIPMENT_SWAP_FINISHED", {result == 0 ? "1" : "0", setName});
            // 0x005af710 has words for one failure only - bags too full to
            // take what comes off, EQUIPMENT_MANAGER_BAGS_FULL on screen - and
            // none for the rest. This printed "Failed to equip item set."
            // in English, red and in chat, for every one.
            if (result == 4)
                owner_.addUIError(uiText("EQUIPMENT_MANAGER_BAGS_FULL",
                                         "Equipment swap failed. Inventory is full."));
            equipmentSwapErrorFollows_ = false;
        }
    };

    // ---- Item text ----
    table[Opcode::SMSG_ITEM_TEXT_QUERY_RESPONSE] = [this](network::Packet& packet) { handleItemTextQueryResponse(packet); };

    // ---- Trade ----
    table[Opcode::SMSG_TRADE_STATUS] = [this](network::Packet& packet) { handleTradeStatus(packet); };
    table[Opcode::SMSG_TRADE_STATUS_EXTENDED] = [this](network::Packet& packet) { handleTradeStatusExtended(packet); };

    // ---- Trainer buy ----
    table[Opcode::SMSG_TRAINER_BUY_SUCCEEDED] = [this](network::Packet& p) { handleTrainerBuySucceeded(p); };
    table[Opcode::SMSG_TRAINER_BUY_FAILED] = [this](network::Packet& p) { handleTrainerBuyFailed(p); };
}

// ============================================================
// Loot
// ============================================================

void InventoryHandler::lootTarget(uint64_t targetGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    currentLoot_.items.clear();
    pendingLootGuid_ = targetGuid;
    LOG_INFO("Looting target 0x", std::hex, targetGuid, std::dec);
    auto packet = LootPacket::build(targetGuid);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::lootItem(uint8_t slotIndex, bool confirmed) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;

    if (!confirmed) {
        // 0x00589140: a bind-on-pickup item better than common that is not
        // party loot (template flag 0x800), in a slot that is not the
        // player's own (4), is asked about - once one more of it can be
        // owned; when it cannot, that is said and nothing is taken. The slot
        // the event carries is the one on screen, not the server's:
        // uiparent.lua answers it with GetLootSlotInfo, which counts the coin
        // as a slot of its own and the items after it.
        const auto& loot = owner_.getCurrentLoot();
        int display = loot.hasCoinSlot() ? 1 : 0;
        for (const auto& item : loot.items) {
            ++display;
            if (item.slotIndex != slotIndex) continue;
            const auto* info = owner_.getItemInfo(item.itemId);
            if (info && info->valid && info->bindType == 1 && info->quality > 1 &&
                (info->itemFlags & 0x800u) == 0 && item.lootSlotType != 4) {
                if (!canOwnMore(*info, item.count, true)) return;
                pendingLootActive_ = true;
                pendingLootSlot_ = slotIndex;
                if (owner_.addonEventCallbackRef())
                    owner_.addonEventCallbackRef()("LOOT_BIND_CONFIRM",
                                                   {std::to_string(display)});
                return;
            }
            break;
        }
    }

    pendingLootActive_ = false;
    // The item's pick-up sound as it is taken (0x00589140, 0x00589300).
    for (const auto& item : owner_.getCurrentLoot().items) {
        if (item.slotIndex != slotIndex) continue;
        if (const auto* info = owner_.getItemInfo(item.itemId); info && info->valid)
            playItemSound(info->displayInfoId, 0);
        break;
    }
    auto packet = AutostoreLootItemPacket::build(slotIndex);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::confirmPendingLoot() {
    if (!pendingLootActive_) return;
    const uint8_t slot = pendingLootSlot_;
    pendingLootActive_ = false;
    lootItem(slot, true);
}

void InventoryHandler::lootMoney() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = LootMoneyPacket::build();
    owner_.getSocket()->send(packet);
    // 0x00589140 empties the coin slot at once (money -1, LOOT_SLOT_CLEARED,
    // the loot closed when nothing is left); SMSG_LOOT_CLEAR_MONEY then finds
    // nothing to clear.
    clearLootMoney();
}

void InventoryHandler::cancelTempEnchantment(uint8_t handIndex) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (handIndex > 1) return;      // only the two weapon hands carry one
    // 0x008021d0 -> 0x006d7120: the hand's equipment slot, 15 the main hand
    // and 16 the off hand, and only where a weapon there has a temporary
    // enchant. The hand's 0 or 1 was the head's slot to the realm, which
    // left the enchant on (T344).
    const int slot = static_cast<int>(EquipSlot::MAIN_HAND) + handIndex;
    const uint64_t guid = owner_.getEquipSlotGuid(slot);
    if (guid == 0 || owner_.getItemEnchantIds(guid).second == 0) return;
    const uint16_t wireOp = wireOpcode(Opcode::CMSG_CANCEL_TEMP_ENCHANTMENT);
    if (wireOp == 0xFFFF) return;
    network::Packet packet(wireOp);
    packet.writeUInt32(static_cast<uint32_t>(slot));
    owner_.getSocket()->send(packet);
}

void InventoryHandler::clearLootMoney() {
    if (!currentLoot_.goldLeft()) return;
    // Marked rather than zeroed: the coin is display slot one, and dropping it
    // would move every item button onto the item after its own.
    currentLoot_.goldLooted = true;
    auto it = localLootState_.find(currentLoot_.lootGuid);
    if (it != localLootState_.end()) it->second.data.goldLooted = true;
    // Display slot one, which is where the coin sits whenever there is one.
    if (lootWindowOpen_ && owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("LOOT_SLOT_CLEARED", {"1"});
    }
    // A corpse that held only money is empty now.
    if (lootWindowOpen_ && currentLoot_.nothingLeft()) closeLoot();
}

void InventoryHandler::closeLoot(bool takeRest) {
    if (!lootWindowOpen_) return;
    // 0x00523640: a disenchanted, prospected or milled item's loot (the loot
    // type 0xbfa68c is 4, 7 or 8) with anything left in it (0x00588eb0) is
    // taken at once (0x00588f90(1)) before the release - the realm destroys
    // the item on release and with it whatever was not taken. Not when the
    // close comes from moving (0x00523640(1, 1, 0)).
    if (const uint8_t type = currentLoot_.lootType;
        takeRest && (type == 4 || type == 7 || type == 8) && !currentLoot_.nothingLeft())
        autoTakeLoot(true);
    const uint64_t lootGuid = currentLoot_.lootGuid;
    if (owner_.getState() == WorldState::IN_WORLD && owner_.getSocket()) {
        auto packet = LootReleasePacket::build(lootGuid);
        owner_.getSocket()->send(packet);
    }
    lootWindowOpen_ = false;
    // 0x00523640 -> 0x006cedd0: the asked loot is let go with the open one.
    pendingLootGuid_ = 0;
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("LOOT_CLOSED", {});
    // Do NOT locally despawn a gather node on loot-close. Node lifetime is
    // server-authoritative: a mineral vein / herb can still hold charges for another
    // gatherer, and the server sends SMSG_DESTROY_OBJECT when it is truly depleted.
    // Predicting the despawn here removed the node after a single loot, so it couldn't
    // be shared or re-mined (it looked like one player "mined it all").
    currentLoot_ = LootResponseData{};
}

void InventoryHandler::lootMasterGive(uint8_t lootSlot, uint64_t targetGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_LOOT_MASTER_GIVE));
    pkt.writeUInt64(currentLoot_.lootGuid);
    pkt.writeUInt8(lootSlot);
    pkt.writeUInt64(targetGuid);
    owner_.getSocket()->send(pkt);
}

void InventoryHandler::handleLootResponse(network::Packet& packet) {
    // A refusal - loot type 0 and the reason after it - as 0x006d53b0 shows
    // it: by its game error, with its sound, for the loot the player asked
    // for; for anything else only an already picked pocket. The parse
    // below finds nothing in it and goes no further.
    //
    // Before anything, whether the answer is taken at all (0x006d53b0's
    // first test, loot_error::answerTaken): one for a loot the player did
    // not ask for is released again (CMSG_LOOT_RELEASE unless it is a
    // refusal), and the asked loot forgotten.
    if (const size_t start = packet.getReadPos(); packet.hasRemaining(9)) {
        const uint64_t guid = packet.readUInt64();
        const uint8_t lootType = packet.readUInt8();
        const bool asked = loot_error::answerTaken(pendingLootGuid_, guid, lootType);
        if (!asked) {
            if (lootType == 0) {
                if (packet.hasRemaining(1) && packet.readUInt8() == loot_error::kAlreadyPickpocketed) {
                    const loot_error::Line line = loot_error::alreadyPickpocketed();
                    owner_.addUIError(uiText(line.key, line.enUS));
                    owner_.playGameErrorSound(line.key);
                }
            } else if (owner_.getState() == WorldState::IN_WORLD && owner_.getSocket()) {
                LOG_INFO("SMSG_LOOT_RESPONSE for loot not asked for: guid=0x", std::hex, guid, std::dec,
                         " type=", static_cast<int>(lootType), " - released");
                owner_.getSocket()->send(LootReleasePacket::build(guid));
            }
            pendingLootGuid_ = 0;
            std::erase(awaitingRealm_, guid);
            packet.skipAll();
            return;
        }
        if (lootType == 0) {
            const uint8_t reason = packet.hasRemaining(1) ? packet.readUInt8() : 0;
            const loot_error::Line line = loot_error::forReason(reason);
            owner_.addUIError(uiText(line.key, line.enUS));
            owner_.playGameErrorSound(line.key);
            if (!loot_error::refusalKeepsAsked(reason)) {
                pendingLootGuid_ = 0;
                std::erase(awaitingRealm_, guid);
            }
            packet.skipAll();
            return;
        }
        // A loot of something not in sight (0x004d4db0 mask 1) is the
        // DIDNT_KILL line and released again.
        if (!owner_.getEntityManager().getEntity(guid) &&
            owner_.onlineItemsRef().find(guid) == owner_.onlineItemsRef().end()) {
            const loot_error::Line line = loot_error::forReason(0);
            owner_.addUIError(uiText(line.key, line.enUS));
            owner_.playGameErrorSound(line.key);
            if (owner_.getState() == WorldState::IN_WORLD && owner_.getSocket())
                owner_.getSocket()->send(LootReleasePacket::build(guid));
            packet.skipAll();
            return;
        }
        // Taken: it is the asked loot from now on, until it is let go.
        pendingLootGuid_ = guid;
        packet.setReadPos(start);
    }
    if (!LootResponseParser::parse(packet, currentLoot_)) return;
    LOG_INFO("SMSG_LOOT_RESPONSE: guid=0x", std::hex, currentLoot_.lootGuid, std::dec,
             " items=", currentLoot_.items.size(), " gold=", currentLoot_.gold);
    lootWindowOpen_ = true;
    auto& localLoot = localLootState_[currentLoot_.lootGuid];
    localLoot.data = currentLoot_;
    // Only once every item in it is known (0x005896b0): each the item cache
    // does not hold is asked for and counted (0x00bfa688), and the answer that
    // found it takes one off the count, the last making the loot ready
    // (0x00589460).
    // An answer that found nothing leaves it counted, as there.
    std::vector<uint32_t> unknown;
    for (const auto& item : currentLoot_.items) {
        const auto* info = owner_.getItemInfo(item.itemId);
        if (item.itemId != 0 && (!info || !info->valid) &&
            std::find(unknown.begin(), unknown.end(), item.itemId) == unknown.end()) {
            unknown.push_back(item.itemId);
        }
    }
    lootItemsAwaited_ = static_cast<int>(unknown.size());
    // The rows the opening asks for are marked 1, not 0xfb: their answers
    // raise no LOOT_SLOT_CHANGED, only the LOOT_OPENED of the last one.
    lootRowsChangedUnknown_ = {};
    if (unknown.empty()) {
        lootReady();
    } else {
        const uint64_t lootGuid = currentLoot_.lootGuid;
        for (uint32_t itemId : unknown) {
            owner_.askItemThen(itemId, "loot open " + std::to_string(lootGuid),
                               [this, lootGuid](bool found) {
                if (!found || !lootWindowOpen_ || currentLoot_.lootGuid != lootGuid) return;
                if (--lootItemsAwaited_ != 0) return;
                lootReady();
            });
        }
    }
}

void InventoryHandler::lootReady() {
    // 0x005896b0 / 0x00589460: taken at once where this loot is auto looted
    // (the player's +0x18e8, set by what began it), else LOOT_OPENED with a 0.
    //
    // The argument is a number, not text: the client fires LOOT_OPENED (249)
    // with "%d", and LootFrame_OnEvent's `autoLoot == 0` compares it as one.
    if (autoLoot_) {
        autoTakeLoot();
        return;
    }
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("LOOT_OPENED", {"0"});
}

void InventoryHandler::setAutoLoot(bool enabled) {
    autoLoot_ = enabled;
    if (enabled && lootWindowOpen_ && currentLoot_.lootGuid != 0) autoTakeLoot();
}

void InventoryHandler::autoTakeLoot(bool closing) {
    // 0x00588f90, once every item is known: the coin (0x006d4b90), then each
    // slot the player may take - free (type 0) or the player's own (4). A
    // bind-on-pickup item better than common that is not party loot (template
    // flag 0x800), in a free slot, is asked about instead - the first such
    // only, LOOT_BIND_CONFIRM with its slot on screen - and the rest are
    // stored (CMSG_AUTOSTORE_LOOT_ITEM, 0x006d2c20). The loot is then no
    // longer auto looted; with nothing in it at all it is let go
    // (0x00523640), else it opens with a 1.
    if (lootItemsAwaited_ != 0) return;
    if (!lootWindowOpen_ || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) {
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("LOOT_OPENED", {"1"});
        return;
    }
    if (currentLoot_.goldLeft()) {
        // A realm of 12340 always tells the money taken (SMSG_LOOT_MONEY_NOTIFY,
        // the only line 0x006ceca0 prints); the stand-in line is for the older
        // realms that may not.
        bool suppressFallback = !isPreWotlk();
        auto cooldownIt = recentLootMoneyAnnounceCooldowns_.find(currentLoot_.lootGuid);
        if (cooldownIt != recentLootMoneyAnnounceCooldowns_.end() && cooldownIt->second > 0.0f)
            suppressFallback = true;
        pendingLootMoneyGuid_ = suppressFallback ? 0 : currentLoot_.lootGuid;
        pendingLootMoneyAmount_ = suppressFallback ? 0 : currentLoot_.gold;
        pendingLootMoneyNotifyTimer_ = suppressFallback ? 0.0f : 0.4f;
        owner_.getSocket()->send(LootMoneyPacket::build());
    }
    bool asked = false;
    int display = currentLoot_.hasCoinSlot() ? 1 : 0;
    for (const auto& item : currentLoot_.items) {
        ++display;
        if (item.looted || (item.lootSlotType != 0 && item.lootSlotType != 4)) continue;
        const auto* info = owner_.getItemInfo(item.itemId);
        const bool confirm = info && info->valid && info->bindType == 1 && info->quality > 1 &&
                             (info->itemFlags & 0x800u) == 0 && item.lootSlotType != 4;
        if (confirm) {
            if (!asked) {
                asked = true;
                pendingLootActive_ = true;
                pendingLootSlot_ = item.slotIndex;
                if (owner_.addonEventCallbackRef())
                    owner_.addonEventCallbackRef()("LOOT_BIND_CONFIRM", {std::to_string(display)});
            }
            continue;
        }
        // Its pick-up sound, then the take (0x00588f90).
        if (info && info->valid) playItemSound(info->displayInfoId, 0);
        owner_.getSocket()->send(AutostoreLootItemPacket::build(item.slotIndex));
    }
    autoLoot_ = false;
    // Called by the close itself (argument 1): it lets the loot go next.
    if (closing) return;
    if (!currentLoot_.hasCoinSlot() && currentLoot_.items.empty()) {
        closeLoot();
        return;
    }
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("LOOT_OPENED", {"1"});
}

void InventoryHandler::handleLootReleaseResponse(network::Packet& packet) {
    // The server's answer to a release - which this client has usually already
    // acted on: CloseLoot let the loot go and said LOOT_CLOSED. The original
    // says it once, from the call that sets or clears the loot object (0x005896b0
    // fires 0xfc only while one is set), so an answer for loot no longer open
    // - or for other loot than what is open now - closes nothing.
    const uint64_t released = packet.hasRemaining(8) ? packet.readUInt64() : 0;
    const uint8_t releasedOk = packet.hasRemaining(1) ? packet.readUInt8() : 0;
    packet.skipAll();
    // 0x006d59e0: a release of the asked loot (its byte set) forgets it.
    if (releasedOk != 0 && released == pendingLootGuid_) pendingLootGuid_ = 0;
    if (released != 0) localLootState_.erase(released);
    if (!lootWindowOpen_ || (released != 0 && released != currentLoot_.lootGuid)) return;
    const uint64_t lootGuid = currentLoot_.lootGuid;
    localLootState_.erase(lootGuid);
    lootWindowOpen_ = false;
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("LOOT_CLOSED", {});
    // Node lifetime is server-authoritative - see closeLoot(). The server despawns a
    // depleted gather node via SMSG_DESTROY_OBJECT; don't predict it here or a node the
    // server keeps (still holding charges for another gatherer) disappears locally.
    currentLoot_ = LootResponseData{};
}

void InventoryHandler::handleLootRemoved(network::Packet& packet) {
    uint8_t slotIndex = packet.readUInt8();
    for (auto it = currentLoot_.items.begin(); it != currentLoot_.items.end(); ++it) {
        if (it->slotIndex == slotIndex) {
            // SMSG_ITEM_PUSH_RESULT is the authoritative inventory receipt and
            // emits the single "Received item" notification. Slot removal only
            // updates the open loot window; announcing here duplicated chat and
            // the loot sound for the same item.
            it->looted = true;
            // The slot the interface knows, not the server's (0x00589920):
            // the item's place in the list, after the coin when there is one.
            // The server's number skips slots the player is not shown, and
            // with coin on the corpse it named the button before the item's -
            // taking the first item hid the money and left the item drawn.
            const int display = static_cast<int>(it - currentLoot_.items.begin()) + 1 +
                                (currentLoot_.hasCoinSlot() ? 1 : 0);
            if (owner_.addonEventCallbackRef())
                owner_.addonEventCallbackRef()("LOOT_SLOT_CLEARED", {std::to_string(display)});
            break;
        }
    }
    // An emptied corpse closes itself.
    //
    // The interface's loot window opens on LOOT_OPENED and closes on
    // LOOT_CLOSED and nothing else - LOOT_SLOT_CLEARED only hides the one
    // button. Autoloot sends an autostore for every slot at once, the server
    // clears them one by one, and when the last one goes there is nothing left
    // to loot but no close was ever sent: the window sat open and empty, which
    // is what "autoloot doesn't close the bag" is. Money is grabbed and zeroed
    // in the same breath at open, so items empty with no gold left is a corpse
    // with nothing on it. Retail closes it here too, for a manual last-item
    // loot as much as an automatic one.
    if (lootWindowOpen_ && currentLoot_.nothingLeft()) {
        closeLoot();
    }
}

// ============================================================
// Loot Roll
// ============================================================

/// A new roll, with the id the interface will know it by.
///
/// Any roll already open on the same item of the same corpse is replaced: the
/// server restates a roll when its countdown is reset, and two windows for one
/// item is worse than none.
LootRollEntry& InventoryHandler::beginLootRoll(uint64_t objectGuid, uint32_t slot) {
    for (auto& roll : lootRolls_) {
        if (roll.objectGuid == objectGuid && roll.slot == slot) {
            const int keptId = roll.rollId;
            roll = LootRollEntry{};
            roll.rollId = keptId;
            roll.objectGuid = objectGuid;
            roll.slot = slot;
            return roll;
        }
    }
    LootRollEntry roll;
    roll.rollId = nextLootRollId_++;
    roll.objectGuid = objectGuid;
    roll.slot = slot;
    lootRolls_.push_back(roll);
    return lootRolls_.back();
}

/// The roll on one item of one corpse, which is how every later packet names
/// it - the roll id is this client's own and the server has never seen it.
LootRollEntry* InventoryHandler::findLootRoll(uint64_t objectGuid, uint32_t slot) {
    for (auto& roll : lootRolls_) {
        if (roll.objectGuid == objectGuid && roll.slot == slot) return &roll;
    }
    return nullptr;
}

/// 0x006fa7a0: why a button the roll's mask leaves out is out - need (0x02)
/// because one more cannot be owned (2) or the item refuses a need roll
/// (Flags2 0x100: 5) or else the class (1); greed (0x04) 2; disenchant
/// (0x08) because the item has a disenchanting skill (4) or none (3).
void InventoryHandler::assessLootRoll(LootRollEntry& roll, const ItemQueryResponseData& item) {
    constexpr uint8_t kNeed = 0x02, kGreed = 0x04, kDisenchant = 0x08;
    constexpr uint32_t kNoNeedRoll = 0x100;
    if (roll.voteMask & kNeed) roll.reasonNeed = 0;
    else if (!canOwnMore(item, roll.itemCount, false)) roll.reasonNeed = 2;
    else roll.reasonNeed = (item.itemFlags2 & kNoNeedRoll) ? 5 : 1;
    roll.reasonGreed = (roll.voteMask & kGreed) ? 0 : 2;
    if (roll.voteMask & kDisenchant) roll.reasonDisenchant = 0;
    else roll.reasonDisenchant = item.requiredDisenchantSkill >= 0 ? 4 : 3;
}

/// Close one roll and take its window down with it.
void InventoryHandler::openLootRollFrame(int rollId) {
    for (auto& roll : lootRolls_) {
        if (roll.rollId != rollId) continue;
        roll.started = true;
        if (lootRollFramesUp_ >= 4) {
            roll.queued = true;
            return;
        }
        ++lootRollFramesUp_;
        roll.queued = false;
        // ...and the time to roll in, which the packet carried all along and
        // this read past. GroupLootFrame_OpenNewFrame takes it as the second
        // argument and sizes the countdown bar from it; without one the bar
        // had no length and the window could not time out.
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("START_LOOT_ROLL",
                                           {std::to_string(roll.rollId),
                                            std::to_string(roll.rollCountdownMs)});
        }
        return;
    }
}

void InventoryHandler::endLootRoll(uint64_t objectGuid, uint32_t slot) {
    for (auto it = lootRolls_.begin(); it != lootRolls_.end(); ++it) {
        if (it->objectGuid != objectGuid || it->slot != slot) continue;
        const int rollId = it->rollId;
        // An answered roll's window went down with the answer (0x006fb470
        // skips the cancel and the frame count when +0x42 is set).
        const bool started = it->started && !it->answered;
        const bool answered = it->answered;
        lootRolls_.erase(it);
        if (answered) {
            for (auto& next : lootRolls_) {
                if (lootRollFramesUp_ >= 4) break;
                if (next.queued) openLootRollFrame(next.rollId);
            }
            return;
        }
        // Named, so the window that closes is the one this roll opened. It was
        // the slot plus one here as well, which closed a different roll's
        // window whenever two were up. Only for a roll whose start was
        // raised - queued ones as well, which count off the frames the same
        // way in the client (0x006fb470) - and then the next queued roll takes
        // the frame (0x006fb180).
        if (!started) return;
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("CANCEL_LOOT_ROLL",
                                           {std::to_string(rollId)});
        }
        if (lootRollFramesUp_ > 0) --lootRollFramesUp_;
        for (auto& next : lootRolls_) {
            if (lootRollFramesUp_ >= 4) break;
            if (next.queued) openLootRollFrame(next.rollId);
        }
        return;
    }
}

void InventoryHandler::sendLootRoll(uint64_t objectGuid, uint32_t slot, uint8_t rollType) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    LootRollEntry* roll = findLootRoll(objectGuid, slot);
    // 0x006fbc70: once per roll (+0x42), and only a choice the realm offered
    // - the vote mask of SMSG_LOOT_START_ROLL (+0x48) has the type's bit;
    // anything else is dropped without a word and the window stays.
    if (!roll || roll->answered || rollType > 7 || (roll->voteMask & (1u << rollType)) == 0) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_LOOT_ROLL));
    pkt.writeUInt64(objectGuid);
    pkt.writeUInt32(slot);
    pkt.writeUInt8(rollType);
    owner_.getSocket()->send(pkt);
    // Its window comes down (CANCEL_LOOT_ROLL, one frame less, the next
    // queued roll up - 0x006fb180), but the roll stays until it is decided.
    roll->answered = true;
    const int rollId = roll->rollId;
    if (roll->started && !roll->queued) {
        if (owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("CANCEL_LOOT_ROLL", {std::to_string(rollId)});
        if (lootRollFramesUp_ > 0) --lootRollFramesUp_;
    }
    for (auto& next : lootRolls_) {
        if (lootRollFramesUp_ >= 4) break;
        if (next.queued) openLootRollFrame(next.rollId);
    }
}

void InventoryHandler::passLootRollsForWorldport() {
    // A roll answered has already gone from the list (sendLootRoll), so all
    // that are left are the unanswered ones the client passes. Each window
    // this client shows comes down by its id, as 0x006fafd0 says it for a
    // window shown (+0x41 clear).
    const std::vector<LootRollEntry> rolls = std::move(lootRolls_);
    lootRolls_.clear();
    lootRollFramesUp_ = 0;
    for (const LootRollEntry& roll : rolls) {
        if (roll.answered) continue;
        if (owner_.getState() == WorldState::IN_WORLD && owner_.getSocket()) {
            network::Packet pkt(wireOpcode(Opcode::CMSG_LOOT_ROLL));
            pkt.writeUInt64(roll.objectGuid);
            pkt.writeUInt32(roll.slot);
            pkt.writeUInt8(0);  // pass
            owner_.getSocket()->send(pkt);
        }
        if (roll.started && !roll.queued && owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("CANCEL_LOOT_ROLL", {std::to_string(roll.rollId)});
        }
    }
    // Every frame is down (0x006fafd0 zeroes 0x00ca0694).
    lootRollFramesUp_ = 0;
}

void InventoryHandler::handleLootRoll(network::Packet& packet) {
    // objectGuid(8) + lootSlot(4) + playerGuid(8) + itemId(4) + itemRandSuffix(4) +
    // itemRandProp(4) + rollNumber(1) + rollType(1) + autoPass(1)
    if (!packet.hasRemaining(35)) return;
    uint64_t objectGuid = packet.readUInt64();
    uint32_t lootSlot   = packet.readUInt32();
    uint64_t playerGuid = packet.readUInt64();
    uint32_t itemId     = packet.readUInt32();
    const uint32_t randSuffix = packet.readUInt32();
    const int32_t randProp = static_cast<int32_t>(packet.readUInt32());
    uint8_t rollNumber  = packet.readUInt8();
    uint8_t rollType    = packet.readUInt8();
    const bool autoPass = packet.readUInt8() != 0;

    // Resolve player name
    std::string playerName;
    auto nit = owner_.getPlayerNameCache().find(playerGuid);
    if (nit != owner_.getPlayerNameCache().end()) playerName = nit->second;
    if (playerName.empty()) playerName = owner_.lookupName(playerGuid);

    if (LootRollEntry* roll = findLootRoll(objectGuid, lootSlot)) {
        LootRollEntry::PlayerRollResult result;
        result.playerName = playerName;
        result.rollNum = rollNumber;
        result.rollType = rollType;
        roll->playerRolls.push_back(result);
    }

    // The interface's LOOT_ROLL_* line as CHAT_MSG_LOOT, chosen the way
    // 0x006fa840 chooses it: a choice (need, greed, disenchant, pass) or a die
    // cast, this player's own or someone else's, and only an automatic pass of
    // one's own without showLootSpam. This printed "X rolled Need - 85".
    interface_text::LootRoll r;
    r.self = playerGuid == owner_.getPlayerGuid();
    r.rollNumber = static_cast<int8_t>(rollNumber);
    r.rollType = rollType;
    r.autoPass = autoPass;
    r.lootSpam = addons::storedCVarValue("showLootSpam", "1") != "0";
    if (auto ent = owner_.getEntityManager().getEntity(playerGuid)) {
        if (ent->getType() == ObjectType::PLAYER) {
            // UNIT_FIELD_BYTES_0's third byte, 1 for female.
            const uint32_t bytes0 = ent->getField(fieldIndex(UF::UNIT_FIELD_BYTES_0));
            r.female = ((bytes0 >> 16) & 0xFF) == 1;
        }
    }
    // Printed once the item and the roller are both known (0x006fbb10: the
    // item cache with 0x006fba60, then the name cache with 0x006fb9b0, and
    // 0x006fb700 only when both have answered): either one not known yet is
    // asked for and the line waits on it. An answer that found nothing lets
    // the line go.
    const auto print = [this, r, itemId, randProp, randSuffix](const std::string& name) {
        owner_.addLocalChatLine(ChatType::LOOT,
                                interface_text::lootRollLine(r, rollItemLink(itemId, randProp, randSuffix), name, uiText));
    };
    const std::string key = "loot roll " + std::to_string(objectGuid) + ":" + std::to_string(lootSlot) +
                            ":" + std::to_string(playerGuid) + ":" + std::to_string(rollType) +
                            ":" + std::to_string(rollNumber);
    const auto withName = [this, playerGuid, print, key]() {
        if (const std::string& name = owner_.lookupName(playerGuid); !name.empty()) {
            print(name);
            return;
        }
        owner_.askNameThen(playerGuid, key, [print](bool found, const std::string& name) {
            if (found && !name.empty()) print(name);
        });
    };
    if (owner_.getItemInfo(itemId) && owner_.getItemInfo(itemId)->valid) {
        withName();
    } else {
        owner_.askItemThen(itemId, key, [withName](bool found) {
            if (found) withName();
        });
    }
}

std::string InventoryHandler::rollItemLink(uint32_t itemId, int32_t randomProp, uint32_t seed) {
    owner_.ensureItemInfo(itemId);
    auto* info = owner_.getItemInfo(itemId);
    // The link's own text, so through the client's name builder rather than a
    // joined space: a rolled property is put beside the name by
    // ITEM_SUFFIX_TEMPLATE, which is how 0x00706d70 does it for every link and
    // chat line that knows the id.
    std::string itemName = owner_.itemNameWithProperty(
        (info && !info->name.empty()) ? info->name : ("Item #" + std::to_string(itemId)),
        randomProp);
    // The link itself carries the property and its seed (0x006fb700 and
    // 0x006fb470 hand both to 0x0061e360), so its tooltip is the item that
    // dropped rather than the bare template.
    ItemLinkInstance rolled;
    rolled.randomPropertyId = randomProp;
    rolled.seed = seed;
    const uint32_t quality = info ? info->quality : 1u;
    return itemChatLink(itemId, quality < 8 ? quality : 1u, itemName, rolled, owner_.getPlayerLevel());
}

void InventoryHandler::handleLootRollWon(network::Packet& packet) {
    // objectGuid(8) + lootSlot(4) + itemId(4) + itemSuffix(4) + itemProp(4) + playerGuid(8) + rollNumber(1) + rollType(1)
    if (!packet.hasRemaining(34)) return;
    const uint64_t wonGuid = packet.readUInt64();
    const uint32_t wonSlot = packet.readUInt32();
    uint32_t itemId     = packet.readUInt32();
    const uint32_t wonRandSuffix = packet.readUInt32();
    int32_t wonRandProp = static_cast<int32_t>(packet.readUInt32());
    uint64_t winnerGuid = packet.readUInt64();
    uint8_t rollNumber  = packet.readUInt8();
    uint8_t rollType    = packet.readUInt8();


    // LOOT_ROLL_WON / LOOT_ROLL_YOU_WON, or their _NO_SPAM lines naming the
    // winning roll without showLootSpam, as CHAT_MSG_LOOT (0x006fb700). This
    // printed "X won [item] (Need - 85)" in English.
    // Waits for the item and the winner the way the roll line does
    // (0x006fae40: 0x006facd0's callbacks before 0x006fb700).
    const bool self = winnerGuid == owner_.getPlayerGuid();
    const bool spam = addons::storedCVarValue("showLootSpam", "1") != "0";
    const auto print = [this, self, rollNumber, rollType, spam, itemId, wonRandProp, wonRandSuffix](const std::string& name) {
        owner_.addLocalChatLine(ChatType::LOOT, interface_text::lootRollWonLine(
            self, rollNumber, rollType, spam, rollItemLink(itemId, wonRandProp, wonRandSuffix), name, uiText));
    };
    const std::string key = "loot won " + std::to_string(wonGuid) + ":" + std::to_string(wonSlot);
    const auto withName = [this, winnerGuid, print, key]() {
        if (const std::string& name = owner_.lookupName(winnerGuid); !name.empty()) {
            print(name);
            return;
        }
        owner_.askNameThen(winnerGuid, key, [print](bool found, const std::string& name) {
            if (found && !name.empty()) print(name);
        });
    };
    if (owner_.getItemInfo(itemId) && owner_.getItemInfo(itemId)->valid) {
        withName();
    } else {
        owner_.askItemThen(itemId, key, [withName](bool found) {
            if (found) withName();
        });
    }
    endLootRoll(wonGuid, wonSlot);
    // The open loot's slot is no longer rolled for (0x006dc770).
    lootSlotRollDecided(wonGuid, wonSlot);
}

void InventoryHandler::lootSlotRollDecided(uint64_t lootGuid, uint32_t slot) {
    // 0x006dc770: for the loot the player asked for (+0x18e0), the slot's
    // type in the loot table (0x00c9d354 + slot * 0x18) becomes 0 - no roll
    // pending, LootSlot takes it (0x00589140). Nothing is raised.
    if (slot >= 0x12 || lootGuid == 0 || currentLoot_.lootGuid != lootGuid) return;
    for (auto& item : currentLoot_.items)
        if (item.slotIndex == slot) item.lootSlotType = 0;
}

// ============================================================
// Vendor
// ============================================================

void InventoryHandler::openVendor(uint64_t npcGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = ListInventoryPacket::build(npcGuid);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::askMerchantItem(uint32_t itemId) {
    if (itemId == 0 || owner_.getItemInfo(itemId)) return;
    merchantWaits_.insert(itemId);
    owner_.ensureItemInfo(itemId);
}

void InventoryHandler::askMerchantRecord(uint32_t itemId, bool join) {
    if (itemId == 0 || owner_.getItemInfo(itemId)) return;
    int& waiting = merchantRecordWaits_[itemId];
    if (!join || waiting == 0) ++waiting;
    owner_.ensureItemInfo(itemId);
}

void InventoryHandler::merchantItemAnswered(uint32_t itemId) {
    // 0x005840b0, once per callback askMerchantRecord left for the item.
    if (const auto rec = merchantRecordWaits_.find(itemId); rec != merchantRecordWaits_.end()) {
        const int calls = rec->second;
        merchantRecordWaits_.erase(rec);
        if (owner_.addonEventCallbackRef())
            for (int i = 0; i < calls; ++i) owner_.addonEventCallbackRef()("MERCHANT_UPDATE", {});
    }
    if (merchantWaits_.erase(itemId) == 0 || !merchantWaits_.empty() || !vendorWindowOpen_) return;
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("MERCHANT_UPDATE", {});
}

void InventoryHandler::closeVendor() {
    bool wasOpen = vendorWindowOpen_;
    vendorWindowOpen_ = false;
    merchantWaits_.clear();
    currentVendorItems_ = ListInventoryData{};
    // Keep buybackItems_ and pendingSellToBuyback_: buyback slots live on the
    // player server-side (wire slots 74-85) and persist across vendor windows,
    // so the local mirror must too - clearing here made the buyback list
    // vanish when the vendor was reopened. The mirror resets on world entry.
    pendingBuybackSlot_ = -1;
    pendingBuybackWireSlot_ = 0;
    pendingBuyItemId_ = 0;
    pendingBuyItemSlot_ = 0;
    if (wasOpen && owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("MERCHANT_CLOSED", {});
}

void InventoryHandler::clearBuybackState() {
    buybackItems_.clear();
    pendingSellToBuyback_.clear();
    buybackSlotGuids_.fill(0);
    // The ring's prices and timestamps go with it: they describe that ring, and
    // the next character's block fills them in again from its own first update.
    buybackPrices_.fill(0);
    buybackTimestamps_.fill(0);
    pendingBuybackSlot_ = -1;
    pendingBuybackWireSlot_ = 0;
}

void InventoryHandler::notifyBuybackChanged() {
    // Only while the window is up. The ring lives on the player and outlives
    // any one vendor, so it changes at times nothing is drawing it.
    if (!vendorWindowOpen_) return;
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("MERCHANT_UPDATE", {});
    }
}

// Whether a mirror row is one of the interface's rows at all: its ring slot has
// to be known, which is the server having said that slot holds the item.  The
// original client tests that slot's price as well when it admits a row
// (0x00584bb0); this does not, because the layouts naming no
// PLAYER_FIELD_BUYBACK_PRICE_1 have no prices to test, and their sales are real
// rows priced from the mirror instead.
bool inBuybackRing(uint32_t wireSlot) {
    return wireSlot >= kBuybackWireSlotStart && wireSlot < kBuybackWireSlotEnd;
}

void InventoryHandler::reconcileBuybackSlots(bool notify) {
    // What the list looked like before, so this can say whether it changed.
    // The server owns the ring, and this is where a sale becomes a real
    // buyback row and where a purchase takes one away - both of which the
    // window has to be told about, and neither of which it was.
    std::vector<std::pair<uint64_t, uint32_t>> before;
    before.reserve(buybackItems_.size());
    for (const auto& item : buybackItems_) before.emplace_back(item.itemGuid, item.wireSlot);

    for (auto it = buybackItems_.begin(); it != buybackItems_.end();) {
        const auto slot = std::find(buybackSlotGuids_.begin(),
                                    buybackSlotGuids_.end(), it->itemGuid);
        if (slot != buybackSlotGuids_.end()) {
            it->wireSlot = kBuybackWireSlotStart +
                static_cast<uint32_t>(std::distance(buybackSlotGuids_.begin(), slot));
            pendingSellToBuyback_.erase(it->itemGuid);
            ++it;
        } else if (it->wireSlot != 0) {
            // A previously confirmed item disappeared from the server-owned
            // buyback fields (purchase or ring replacement).
            it = buybackItems_.erase(it);
        } else {
            // SMSG_SELL_ITEM and the player-field delta may arrive in either
            // order. Keep the just-sold entry hidden from clicks until mapped.
            ++it;
        }
    }

    // A ring slot the realm filled that this session never sold.  The client
    // builds its rows out of the ring - the guid pairs, the prices and the
    // timestamps - and never out of a memory of the sale, so it shows what a
    // previous session sold: clearBuybackState drops the mirror on world entry
    // and the realm's ring does not.  What stands behind such a guid is an item
    // object the client already has, which is where the entry, the stack and the
    // durability come from - the same table the tooltips answer from.
    {
        const auto& online = owner_.onlineItemsRef();
        for (size_t i = 0; i < buybackSlotGuids_.size(); ++i) {
            const uint64_t guid = buybackSlotGuids_[i];
            if (guid == 0) continue;
            const uint32_t wire = kBuybackWireSlotStart + static_cast<uint32_t>(i);
            const bool taken = std::any_of(buybackItems_.begin(), buybackItems_.end(),
                                           [guid, wire](const BuybackItem& row) {
                return row.itemGuid == guid || row.wireSlot == wire;
            });
            if (taken) continue;
            const auto found = online.find(guid);
            if (found == online.end()) continue;   // the instance itself is not known yet
            const auto& oi = found->second;
            if (!owner_.getItemInfo(oi.entry)) {
                // Nothing to name the row with.  Ask, and let the answer run
                // this scan again (handleItemQueryResponse) - the client's row
                // has no name either until its own query comes back, but it has
                // asked long before the tab is drawn.
                owner_.ensureItemInfo(oi.entry);
                continue;
            }
            BuybackItem row;
            row.itemGuid = guid;
            row.wireSlot = wire;
            row.count = oi.stackCount ? oi.stackCount : 1u;
            row.item = buildItemDef(oi.entry, row.count, oi.curDurability, oi.maxDurability,
                                    guid, oi.flags, oi.randomPropertyId, oi.suffixFactor);
            buybackItems_.push_back(row);
        }
    }

    // A ring slot can only identify one entry. Remove any stale duplicate that
    // may remain after a replacement update.
    for (uint32_t wire = kBuybackWireSlotStart; wire < kBuybackWireSlotEnd; ++wire) {
        bool kept = false;
        for (auto it = buybackItems_.begin(); it != buybackItems_.end();) {
            if (it->wireSlot != wire) {
                ++it;
                continue;
            }
            if (!kept) {
                kept = true;
                ++it;
            } else {
                it = buybackItems_.erase(it);
            }
        }
    }

    // Row order, as the client publishes it.  The row builder sorts the ring
    // slots ascending by their timestamp field (see the members above), so the
    // oldest sale is row 1 and the newest is the one merchantframe.lua's
    // "sell your last sale" button reaches by asking for
    // GetNumBuybackItems().  This mirror is appended in sale order, which
    // matches for one continuous session - the point at which it did not was a
    // reconnect, where the ring survives and the mirror does not.  Stable, so
    // a realm that sent no timestamps keeps the order rows were appended in.
    std::stable_sort(buybackItems_.begin(), buybackItems_.end(),
                     [this](const BuybackItem& a, const BuybackItem& b) {
        // A row whose ring slot is not known yet has nothing to sort on - and
        // the client has no row for it at all - so it stays behind the real
        // ones rather than drifting among them.
        const bool aMapped = inBuybackRing(a.wireSlot), bMapped = inBuybackRing(b.wireSlot);
        if (aMapped != bMapped) return aMapped;
        if (!aMapped) return false;
        return buybackTimestamps_[a.wireSlot - kBuybackWireSlotStart] <
               buybackTimestamps_[b.wireSlot - kBuybackWireSlotStart];
    });

    std::vector<std::pair<uint64_t, uint32_t>> after;
    after.reserve(buybackItems_.size());
    for (const auto& item : buybackItems_) after.emplace_back(item.itemGuid, item.wireSlot);
    if (notify && after != before) notifyBuybackChanged();
}

uint32_t InventoryHandler::buybackFieldPrice(uint32_t wireSlot) const {
    // 0x00584b00 answers 0 for an index past eleven; the same here, so a row
    // that never had a ring slot reads as free rather than as someone else's
    // price.
    if (!inBuybackRing(wireSlot)) return 0u;
    return buybackPrices_[wireSlot - kBuybackWireSlotStart];
}

uint32_t InventoryHandler::buybackRowCount() const {
    // The merchant guid pair the client tests is simply "a merchant is open"
    // (0x005843f0 reads it before its count; MerchantFrame.cpp's repair cost
    // reads the same globals).  Nothing is drawing the tab otherwise.
    if (!vendorWindowOpen_) return 0;
    uint32_t rows = 0;
    for (const auto& item : buybackItems_)
        if (inBuybackRing(item.wireSlot)) ++rows;
    return rows;
}

const InventoryHandler::BuybackItem* InventoryHandler::buybackRow(uint32_t row) const {
    // The rows are the confirmed ones in publish order, which is the order
    // reconcileBuybackSlots left the mirror in - so this walks the mirror and
    // skips what never made it into the ring.
    for (const auto& item : buybackItems_) {
        if (!inBuybackRing(item.wireSlot)) continue;
        if (row == 0) return &item;
        --row;
    }
    return nullptr;
}

void InventoryHandler::buyItem(uint64_t vendorGuid, uint32_t itemId, uint32_t slot, uint32_t count) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    LOG_INFO("Buy request: vendorGuid=0x", std::hex, vendorGuid, std::dec,
             " itemId=", itemId, " slot=", slot, " count=", count,
             " wire=0x", std::hex, wireOpcode(Opcode::CMSG_BUY_ITEM), std::dec);
    pendingBuyItemId_ = itemId;
    pendingBuyItemSlot_ = slot;
    network::Packet packet(wireOpcode(Opcode::CMSG_BUY_ITEM));
    packet.writeUInt64(vendorGuid);
    packet.writeUInt32(itemId);
    packet.writeUInt32(slot);
    packet.writeUInt32(count);
    const bool isWotLk = isActiveExpansion("wotlk");
    if (isWotLk) {
        // BuyMerchantItem's one call of 0x006d2de0 passes 1 for this byte.
        packet.writeUInt8(1);
    }
    owner_.getSocket()->send(packet);
}

void InventoryHandler::wrapItemAt(uint8_t wireBag, uint8_t wireSlot) {
    // 0x006dcf20: the paper's place, then the item's, each a bag and a slot
    // byte; then wrapping ends (0x006cef80).
    if (wrapPaperGuid_ == 0) return;
    if (owner_.getState() == WorldState::IN_WORLD && owner_.getSocket() &&
        wireOpcode(Opcode::CMSG_WRAP_ITEM) != 0xFFFF) {
        network::Packet packet(wireOpcode(Opcode::CMSG_WRAP_ITEM));
        packet.writeUInt8(wrapPaperBag_);
        packet.writeUInt8(wrapPaperSlot_);
        packet.writeUInt8(wireBag);
        packet.writeUInt8(wireSlot);
        owner_.getSocket()->send(packet);
    }
    wrapPaperGuid_ = 0;
}

uint64_t InventoryHandler::containerGuid(uint8_t wireBag) const {
    if (wireBag == slots::kNoContainer) return owner_.getPlayerGuid();
    const int bank = static_cast<int>(wireBag) - slots::bankBagFirst();
    if (bank >= 0 && bank < static_cast<int>(bankBagSlotGuids_.size())) return bankBagSlotGuids_[static_cast<size_t>(bank)];
    return owner_.getEquipSlotGuid(wireBag);
}

void InventoryHandler::buyItemInSlot(uint64_t vendorGuid, uint32_t itemId, uint32_t vendorSlot,
                                     uint8_t wireBag, uint8_t wireSlot, uint32_t count) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (wireOpcode(Opcode::CMSG_BUY_ITEM_IN_SLOT) == 0xFFFF) return;
    const uint64_t bagGuid = containerGuid(wireBag);
    if (bagGuid == 0) return;
    pendingBuyItemId_ = itemId;
    pendingBuyItemSlot_ = vendorSlot;
    network::Packet packet(wireOpcode(Opcode::CMSG_BUY_ITEM_IN_SLOT));
    packet.writeUInt64(vendorGuid);
    packet.writeUInt32(itemId);
    packet.writeUInt32(vendorSlot);
    packet.writeUInt64(bagGuid);
    packet.writeUInt8(wireSlot);
    packet.writeUInt32(count);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::sellItem(uint64_t vendorGuid, uint64_t itemGuid, uint32_t count) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    LOG_INFO("Sell request: vendorGuid=0x", std::hex, vendorGuid,
             " itemGuid=0x", itemGuid, std::dec,
             " count=", count, " wire=0x", std::hex, wireOpcode(Opcode::CMSG_SELL_ITEM), std::dec);
    auto packet = SellItemPacket::build(vendorGuid, itemGuid, count);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::sellItemBySlot(int backpackIndex) {
    if (backpackIndex < 0 || backpackIndex >= owner_.inventoryRef().getBackpackSize()) return;
    const auto& slot = owner_.inventoryRef().getBackpackSlot(backpackIndex);
    if (slot.empty()) return;

    uint32_t sellPrice = slot.item.sellPrice;
    if (sellPrice == 0) {
        if (auto* info = owner_.getItemInfo(slot.item.itemId); info && info->valid) {
            sellPrice = info->sellPrice;
        }
    }
    // No price is no reason not to ask: 12340's sell (right click 0x005d8650
    // -> 0x006d2d40, CMSG_SELL_ITEM) has no price test, and the realm's
    // SELL_ERR_CANT_SELL_ITEM is what 0x006d1540 shows as
    // ERR_VENDOR_NOT_INTERESTED. Such a sale only gets no early buyback row.

    uint64_t itemGuid = slot.item.guid;
    if (itemGuid == 0) itemGuid = owner_.backpackSlotGuidsRef()[backpackIndex];
    if (itemGuid == 0) itemGuid = owner_.resolveOnlineItemGuid(slot.item.itemId);
    LOG_DEBUG("sellItemBySlot: slot=", backpackIndex,
              " item=", slot.item.name,
              " itemGuid=0x", std::hex, itemGuid, std::dec,
              " vendorGuid=0x", std::hex, currentVendorItems_.vendorGuid, std::dec);
    if (itemGuid != 0 && currentVendorItems_.vendorGuid != 0) {
        const uint32_t count = sellCountForStack(slot.item.stackCount);
        if (sellPrice != 0) {
            BuybackItem sold;
            sold.itemGuid = itemGuid;
            sold.item = slot.item;
            sold.count = count;
            pendingSellToBuyback_[itemGuid] = sold;
            buybackItems_.push_back(sold);
            // No MERCHANT_UPDATE here: the row is no row of the interface's
            // until its ring slot is known, and 12340 raises the event only
            // from the player's field change (0x006da4a0 -> 0x005840c0,
            // 006d0000.c:7949) - reconcileBuybackSlots does, once it lands.
        }
        sellItem(currentVendorItems_.vendorGuid, itemGuid, count);
    } else if (itemGuid == 0) {
        // This client's own bookkeeping failing, which the real one has no
        // words for; logged, not shown. Nor is selling with no merchant
        // open, which 0x005d8650 simply does not do.
        LOG_WARNING("Sell failed: missing item GUID for slot ", backpackIndex);
    }
}

void InventoryHandler::sellItemInBag(int bagIndex, int slotIndex) {
    if (bagIndex < 0 || bagIndex >= owner_.inventoryRef().NUM_BAG_SLOTS) return;
    if (slotIndex < 0 || slotIndex >= owner_.inventoryRef().getBagSize(bagIndex)) return;
    const auto& slot = owner_.inventoryRef().getBagSlot(bagIndex, slotIndex);
    if (slot.empty()) return;

    uint32_t sellPrice = slot.item.sellPrice;
    if (sellPrice == 0) {
        if (auto* info = owner_.getItemInfo(slot.item.itemId); info && info->valid) {
            sellPrice = info->sellPrice;
        }
    }
    // No price test, as above (0x006d2d40 asks; the realm refuses).

    uint64_t itemGuid = slot.item.guid;
    uint64_t bagGuid = owner_.equipSlotGuidsRef()[Inventory::FIRST_BAG_EQUIP_SLOT + bagIndex];
    if (itemGuid == 0 && bagGuid != 0) {
        auto it = owner_.containerContentsRef().find(bagGuid);
        if (it != owner_.containerContentsRef().end() && slotIndex < static_cast<int>(it->second.numSlots)) {
            itemGuid = it->second.slotGuids[slotIndex];
        }
    }
    if (itemGuid == 0) {
        itemGuid = owner_.resolveOnlineItemGuid(slot.item.itemId);
    }

    if (itemGuid != 0 && currentVendorItems_.vendorGuid != 0) {
        const uint32_t count = sellCountForStack(slot.item.stackCount);
        if (sellPrice != 0) {
            BuybackItem sold;
            sold.itemGuid = itemGuid;
            sold.item = slot.item;
            sold.count = count;
            pendingSellToBuyback_[itemGuid] = sold;
            buybackItems_.push_back(sold);
            // No MERCHANT_UPDATE yet, as above.
        }
        sellItem(currentVendorItems_.vendorGuid, itemGuid, count);
    } else if (itemGuid == 0) {
        // As above: nothing the real client could say.
        LOG_WARNING("Sell failed: missing item GUID for bag ", bagIndex, " slot ", slotIndex);
    }
}

void InventoryHandler::buyBackItem(uint32_t row) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || currentVendorItems_.vendorGuid == 0) return;
    // The row the interface numbered, not a slot in the mirror: 0x005855c0
    // looks its slot up in the published list too, and sends the ring slot it
    // found there - so a row that is not in the ring cannot be clicked here
    // any more than it can be clicked there.
    const BuybackItem* item = buybackRow(row);
    if (!item) {
        LOG_WARNING("Buyback request rejected: no row ", row);
        return;
    }
    const uint32_t wireSlot = item->wireSlot;
    pendingBuyItemId_ = 0;
    pendingBuyItemSlot_ = 0;
    LOG_INFO("Buyback request: vendorGuid=0x", std::hex, currentVendorItems_.vendorGuid,
             std::dec, " uiRow=", row, " wireSlot=", wireSlot);
    // The row number, kept only as "a buyback is waiting" plus the log: both
    // replies find the row by its wire slot, so a row number that moved under
    // it - which the publish order can do - costs nothing.
    pendingBuybackSlot_ = static_cast<int>(row);
    pendingBuybackWireSlot_ = wireSlot;
    // Use the expansion-agnostic packet builder so the opcode resolves from
    // the active expansion's JSON mapping rather than a hardcoded WotLK value.
    owner_.getSocket()->send(BuybackItemPacket::build(currentVendorItems_.vendorGuid, wireSlot));
}

void InventoryHandler::repairItem(uint64_t vendorGuid, uint64_t itemGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;

    uint32_t cost = estimateItemRepairCost(itemGuid);
    if (cost > 0 && owner_.getMoneyCopper() < cost) {
        // ERR_NOT_ENOUGH_MONEY, as the repair cursor checks it (0x005d8650).
        owner_.addUIError(uiText("ERR_NOT_ENOUGH_MONEY", "You don't have enough money."));
        owner_.playGameErrorSound("ERR_NOT_ENOUGH_MONEY");
        return;
    }
    // The anvil, as the request goes (0x005d8650, 0x005e85d0).
    if (auto* ac = owner_.services().audioCoordinator)
        if (auto* sfx = ac->getUiSoundManager()) sfx->playByName("ITEM_REPAIR");

    network::Packet packet(wireOpcode(Opcode::CMSG_REPAIR_ITEM));
    packet.writeUInt64(vendorGuid);
    packet.writeUInt64(itemGuid);
    if (!isClassicLikeExpansion()) packet.writeUInt8(0);
    owner_.getSocket()->send(packet);
    // Nothing more: 12340 (0x005d8650 :7031-7048) changes neither the money
    // nor the durability here - the server's field updates do, and they raise
    // the alerts (entity_controller.cpp, durabilityChanged).
}

void InventoryHandler::repairAll(uint64_t vendorGuid, bool useGuildBank) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;

    uint32_t totalCost = estimateRepairAllCost();

    if (!useGuildBank && totalCost > 0 && owner_.getMoneyCopper() < totalCost) {
        // ERR_NOT_ENOUGH_MONEY, as RepairAllItems checks it (0x00585c90).
        owner_.addUIError(uiText("ERR_NOT_ENOUGH_MONEY", "You don't have enough money."));
        owner_.playGameErrorSound("ERR_NOT_ENOUGH_MONEY");
        return;
    }

    network::Packet packet(wireOpcode(Opcode::CMSG_REPAIR_ITEM));
    packet.writeUInt64(vendorGuid);
    packet.writeUInt64(0);
    if (!isClassicLikeExpansion()) packet.writeUInt8(useGuildBank ? 1 : 0);
    owner_.getSocket()->send(packet);
    // Nothing more, as RepairAllItems (00580000.c ~4060-4085: the money check
    // without the guild flag, then 0x2a8): money and durability change only
    // with the server's field updates.
}

namespace {

/// SpellItemEnchantment `enchantId` gives a use spell: an Effect 7 with its
/// EffectArg (+0x2c) set, as 0x005210d0 and 0x00706ec0 read the row
/// (types fields 2-4, args 11-13).
bool enchantGivesUseSpell(GameHandler& owner, uint32_t enchantId) {
    if (enchantId == 0) return false;
    auto* am = owner.services().assetManager;
    if (!am || !am->isInitialized()) return false;
    auto dbc = am->loadDBC("SpellItemEnchantment.dbc");
    if (!dbc || !dbc->isLoaded() || dbc->getFieldCount() < 14) return false;
    const int32_t row = dbc->findRecordById(enchantId);
    if (row < 0) return false;
    for (uint32_t k = 0; k < 3; ++k) {
        if (dbc->getUInt32(static_cast<uint32_t>(row), 2 + k) == 7 &&
            dbc->getUInt32(static_cast<uint32_t>(row), 11 + k) != 0)
            return true;
    }
    return false;
}

/// T572: the bind prompt is asked only for an item CanUseItem (0x006dc3f0)
/// passes - 0x006dfc40 (auto equip), 0x006dff90 (equip to a slot) and
/// 0x006df890 (a swap onto the character) all test it after the bond type.
/// One the player may not use goes to the realm unasked, and the realm
/// refuses it with its own error (ERR_PROFICIENCY_NEEDED and the like).
bool usableForBindPrompt(const GameHandler& owner, uint32_t itemId) {
    const auto* info = owner.getItemInfo(itemId);
    return !info || !info->valid || owner.judgeItemRequirements(*info).usable();
}

}  // namespace

bool InventoryHandler::equipWouldBindFromBackpack(int backpackIndex) const {
    const auto& inv = owner_.getInventory();
    if (backpackIndex < 0 || backpackIndex >= inv.getBackpackSize()) return false;
    const auto& slot = inv.getBackpackSlot(backpackIndex);
    return !slot.empty() && slot.item.wouldBindOnEquip() && usableForBindPrompt(owner_, slot.item.itemId);
}

bool InventoryHandler::equipWouldBindFromBag(int bagIndex, int slotIndex) const {
    const auto& inv = owner_.getInventory();
    if (bagIndex < 0 || bagIndex >= Inventory::NUM_BAG_SLOTS) return false;
    if (slotIndex < 0 || slotIndex >= inv.getBagSize(bagIndex)) return false;
    const auto& slot = inv.getBagSlot(bagIndex, slotIndex);
    return !slot.empty() && slot.item.wouldBindOnEquip() && usableForBindPrompt(owner_, slot.item.itemId);
}

// Equip a specific item into a specific equipment slot, rather than letting the
// server pick. CMSG_AUTOEQUIP_ITEM_SLOT has been in the opcode enum with
// nothing building it, so /equipslot could name a slot and never reach one.
//
// The wire is the item's guid and a one-byte destination - ItemPackets.cpp
// reads exactly that - and the destination is the server's own 0-based
// equipment slot, which is what this client's EquipSlot enum counts in too.
// The interface counts from one, so the caller takes the one off.
void InventoryHandler::equipItemToSlot(uint64_t itemGuid, uint8_t equipSlot, bool confirmed) {
    if (itemGuid == 0) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // Refused above the equipment slots rather than sent: AzerothCore drops the
    // packet outright when the destination is not an equipment position, and a
    // dropped request is indistinguishable from one that was never built.
    if (equipSlot >= static_cast<uint8_t>(Inventory::FIRST_BAG_EQUIP_SLOT)) return;
    // An item on the trade table is not put on (0x006dff90, 0x005864d0).
    if (itemInTrade(itemGuid)) {
        owner_.playGameErrorSound("ERR_EQUIP_TRADE_ITEM");
        owner_.addUIError(interfaceString("ERR_EQUIP_TRADE_ITEM", "You can't equip an item you are trading."));
        return;
    }

    // Asked before the packet is built, so a bind-on-equip item named into a
    // slot no longer binds itself without the player saying so. EquipItemByName
    // (0x0051cdb0) reaches 0x006dff90 / AutoEquipItem, which holds the item's
    // record and asks two things of it: that the bond type the record caches at
    // +0x178 be 2 - bind when equipped - and that 0x006dc3f0 say it is not
    // already bound. Then the request is parked in the client's queue of
    // pending equips (DAT_00c9eb6c, 0x20 bytes an entry, at the first free
    // index 0x006df850 hands out) and nothing goes on the wire; EQUIP_BIND_CONFIRM
    // (0x10f) is fired with that index as its one argument, which is what
    // FrameXML's uiparent.lua:590 turns into the EQUIP_BIND popup and hands back
    // to EquipPendingItem / CancelPendingEquip - the client's own usage strings
    // read "Usage: EquipPendingItem(index)", so the number is the queue index
    // and never the slot. WoWee holds one pending equip, so its index is 0.
    //
    // The client gates the prompt on one more thing, 0x00708520, which says no
    // for an item sitting in a container of its own rather than in the player's
    // bags - a guild bank, a keyring. Nothing can name such an item here: the
    // guid comes out of the carried-item search, which looks only in the
    // backpack and the player's own bags.
    if (!confirmed) {
        const uint32_t entry = owner_.getItemEntryByGuid(itemGuid);
        const auto* info = entry ? owner_.getItemInfo(entry) : nullptr;
        if (info && info->bindType == 2 && !owner_.isItemSoulbound(itemGuid) &&
            usableForBindPrompt(owner_, entry)) {
            parkPendingMove({.equip = PendingEquip{.active = true, .fromBag = false, .toSlot = true,
                                                   .wireSlot = equipSlot, .itemGuid = itemGuid}},
                            "EQUIP_BIND_CONFIRM");
            return;
        }
    }

    const uint32_t wire = wireOpcode(Opcode::CMSG_AUTOEQUIP_ITEM_SLOT);
    if (wire == 0xFFFF) return;
    network::Packet pkt(static_cast<uint16_t>(wire));
    pkt.writeUInt64(itemGuid);
    pkt.writeUInt8(equipSlot);
    owner_.getSocket()->send(pkt);
}

void InventoryHandler::setAmmo(uint32_t itemId) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() ||
        wireOpcode(Opcode::CMSG_SET_AMMO) == 0xFFFF) {
        return;
    }
    network::Packet packet(wireOpcode(Opcode::CMSG_SET_AMMO));
    packet.writeUInt32(itemId);
    owner_.getSocket()->send(packet);
}

bool InventoryHandler::setAmmoInstead(uint32_t itemId) {
    const auto* info = owner_.getItemInfo(itemId);
    if (!info || !info->valid || info->itemClass != ITEM_CLASS_PROJECTILE) return false;
    if (owner_.getState() == WorldState::IN_WORLD && owner_.getSocket() &&
        wireOpcode(Opcode::CMSG_SET_AMMO) != 0xFFFF) {
        network::Packet packet(wireOpcode(Opcode::CMSG_SET_AMMO));
        packet.writeUInt32(itemId);
        owner_.getSocket()->send(packet);
    }
    return true;
}

void InventoryHandler::autoEquipItemBySlot(int backpackIndex, bool confirmed) {
    if (backpackIndex < 0 || backpackIndex >= owner_.inventoryRef().getBackpackSize()) return;
    const auto& slot = owner_.inventoryRef().getBackpackSlot(backpackIndex);
    if (slot.empty()) return;
    if (setAmmoInstead(slot.item.itemId)) return;

    const uint8_t wireSlot = static_cast<uint8_t>(Inventory::NUM_EQUIP_SLOTS + backpackIndex);
    if (itemInTrade(itemGuidAtWire(0xFF, wireSlot))) {   // 0x006dff90
        owner_.playGameErrorSound("ERR_EQUIP_TRADE_ITEM");
        owner_.addUIError(interfaceString("ERR_EQUIP_TRADE_ITEM", "You can't equip an item you are trading."));
        return;
    }
    if (!confirmed && equipWouldBindFromBackpack(backpackIndex)) {
        // The auto-equip form of the prompt: right-clicking an item rather
        // than dropping it on a slot. FrameXML hides whichever of the two is
        // already up before showing the other, so firing the wrong one leaves
        // both on screen. The argument is the pending queue's index, as it is
        // for EQUIP_BIND_CONFIRM - 0x006dfc40 fires 0x110 with 0x006df850's
        // free entry, not with the slot.
        parkPendingMove({.equip = PendingEquip{.active = true, .fromBag = false, .bag = 0,
                                               .slot = backpackIndex, .wireSlot = wireSlot}},
                        "AUTOEQUIP_BIND_CONFIRM");
        return;
    }

    if (owner_.getState() == WorldState::IN_WORLD && owner_.getSocket()) {
        auto packet = AutoEquipItemPacket::build(0xFF, wireSlot);
        owner_.getSocket()->send(packet);
    }
}

void InventoryHandler::autoEquipItemInBag(int bagIndex, int slotIndex, bool confirmed) {
    if (bagIndex < 0 || bagIndex >= owner_.inventoryRef().NUM_BAG_SLOTS) return;
    if (slotIndex < 0 || slotIndex >= owner_.inventoryRef().getBagSize(bagIndex)) return;
    if (const auto& bagSlot = owner_.inventoryRef().getBagSlot(bagIndex, slotIndex);
        !bagSlot.empty() && setAmmoInstead(bagSlot.item.itemId))
        return;
    if (itemInTrade(itemGuidAtWire(static_cast<uint8_t>(Inventory::FIRST_BAG_EQUIP_SLOT + bagIndex),
                                   static_cast<uint8_t>(slotIndex)))) {   // 0x006dff90
        owner_.playGameErrorSound("ERR_EQUIP_TRADE_ITEM");
        owner_.addUIError(interfaceString("ERR_EQUIP_TRADE_ITEM", "You can't equip an item you are trading."));
        return;
    }

    if (!confirmed && equipWouldBindFromBag(bagIndex, slotIndex)) {
        // The same queue-index argument as the backpack form above.
        parkPendingMove({.equip = PendingEquip{.active = true, .fromBag = true, .bag = bagIndex,
                                               .slot = slotIndex,
                                               .wireSlot = static_cast<uint8_t>(slotIndex)}},
                        "AUTOEQUIP_BIND_CONFIRM");
        return;
    }

    if (owner_.getState() == WorldState::IN_WORLD && owner_.getSocket()) {
        auto packet = AutoEquipItemPacket::build(
            static_cast<uint8_t>(Inventory::FIRST_BAG_EQUIP_SLOT + bagIndex), static_cast<uint8_t>(slotIndex));
        owner_.getSocket()->send(packet);
    }
}

void InventoryHandler::parkPendingMove(const PendingMove& move, const char* event) {
    // 0x006df850: the first entry with nothing in it, the queue grown by one
    // when there is none.
    size_t index = 0;
    while (index < pendingMoves_.size() && pendingMoves_[index].active()) ++index;
    if (index == pendingMoves_.size()) pendingMoves_.emplace_back();
    pendingMoves_[index] = move;
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()(event, {std::to_string(index)});
}

void InventoryHandler::equipPendingItem(int index) {
    // 0x006e01a0 with 1: an index past the queue does nothing; the entry is
    // taken and emptied, then replayed with the question already answered -
    // 0x006e0000.c:53 for an exchange, :60 for a named slot, :48 for the
    // auto-equip one.
    if (index < 0 || static_cast<size_t>(index) >= pendingMoves_.size()) return;
    const PendingMove move = pendingMoves_[static_cast<size_t>(index)];
    pendingMoves_[static_cast<size_t>(index)] = PendingMove{};
    if (move.swap.active) {
        const auto& held = move.swap;
        swapContainerItems(held.fromBag, held.fromSlot, held.toBag, held.toSlot,
                           held.applyLocally, true);
        return;
    }
    const auto& pending = move.equip;
    if (!pending.active) return;
    if (pending.toSlot)       equipItemToSlot(pending.itemGuid, pending.wireSlot, true);
    else if (pending.fromBag) autoEquipItemInBag(pending.bag, pending.slot, true);
    else                      autoEquipItemBySlot(pending.slot, true);
}

void InventoryHandler::cancelPendingEquip(int index) {
    // 0x006e01a0 with 0: the entry let go. The dialog cancels on OnCancel and
    // on OnHide both, so one dismissed with Escape equips nothing.
    if (index < 0 || static_cast<size_t>(index) >= pendingMoves_.size()) return;
    pendingMoves_[static_cast<size_t>(index)] = PendingMove{};
}

// Dispatches CMSG_USE_ITEM for an item already located at (wowBag, wowSlot).
// Spells that enchant another item (sharpening stones, weightstones, weapon oils)
// cannot be sent immediately: they need the target item's GUID, so the use is
// parked and completed by completeItemUseOnItem() once the player picks a target.
// ConfirmBindOnUse (0x00510db0 -> 0x007093f0): the item held (0x00ca1138)
// used with the unit kept beside it, confirmed, if it is still there; the
// held item let go either way.
void InventoryHandler::confirmBindOnUse() {
    const PendingUse pending = pendingUse_;
    pendingUse_ = PendingUse{};
    if (!pending.active) return;
    if (pending.itemGuid != 0 && owner_.onlineItemsRef().count(pending.itemGuid) == 0) return;
    dispatchUseItem(pending.wowBag, pending.wowSlot, pending.itemGuid, pending.item, true, pending.unitTarget);
}

void InventoryHandler::dispatchUseItem(uint8_t wowBag, uint8_t wowSlot, uint64_t itemGuid,
                                       const ItemDef& item, bool confirmed,
                                       uint64_t unitTarget) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;

    // T583: an item that begins a quest (its record's StartQuest, +0x18c) is
    // not used but asked about - 0x00708c20 -> 0x006d4c10, the item's guid as
    // the giver - before CanUseItem and any spell, for every way an item is
    // used (bag click, UseItemByName, /use, an action button). Only the bag
    // click did it, so /use sent CMSG_USE_ITEM and the realm said nothing.
    if (item.startQuestId != 0 && itemGuid != 0) {
        owner_.offerQuestFromItem(itemGuid, item.startQuestId);
        return;
    }

    // T482: 0x00708c20 asks 0x006dc3f0 (CanUseItem) before anything goes out
    // - a wrapper (ItemFlags 0x200) aside - and stops with its game error:
    // level, class or race, then the proficiency (8, ERR_PROFICIENCY_NEEDED),
    // then skill and rank, spell, honor rank, city rank and reputation (0xa9,
    // ERR_CANT_USE_ITEM). Before it, on an arena map, its arena test (0xaa,
    // ERR_CANT_USE_ITEM_IN_ARENA; itemRefusedInArena). Nothing sent, no
    // UNIT_SPELLCAST_SENT.
    if (const auto* need = owner_.getItemInfo(item.itemId);
        need && need->valid && (need->itemFlags & 0x200u) == 0) {
        if (owner_.itemRefusedInArena(*need, itemGuid)) {
            owner_.playGameErrorSound("ERR_CANT_USE_ITEM_IN_ARENA");
            owner_.addUIError(interfaceString("ERR_CANT_USE_ITEM_IN_ARENA", "You can't use that item in an arena."));
            return;
        }
        const ItemRequirementVerdict v = owner_.judgeItemRequirements(*need);
        const bool first = v.levelOk && v.classOk && v.raceOk;
        if (!v.usable()) {
            const bool proficiency = first && !v.subclassOk;
            const char* key = proficiency ? "ERR_PROFICIENCY_NEEDED" : "ERR_CANT_USE_ITEM";
            owner_.playGameErrorSound(key);
            owner_.addUIError(interfaceString(key, proficiency
                                                       ? "You do not have the required proficiency for that item."
                                                       : "You can't use that item."));
            return;
        }
    }

    if (itemGuid == 0) {
        LOG_WARNING("useItem: itemGuid=0 for item='", item.name, "' entry=", item.itemId,
                    " - cannot use");
        // This client not knowing the item's guid, which the real one always
        // does - nothing it could have said. Logged, not shown.
        return;
    }

    const auto* itemInfo = owner_.getItemInfo(item.itemId);
    // 0x00708c20: a wrapper (ItemFlags 0x200) is no spell. A wrapped gift
    // (ITEM_FIELD_FLAGS 0x8) is opened, CMSG_OPEN_ITEM (0x006dce70); paper is
    // taken up to wrap the next item clicked (0x006d67e0).
    constexpr uint32_t kItemFlagWrapper = 0x200;
    constexpr uint32_t kItemFieldFlagWrapped = 0x8;
    if (itemInfo && itemInfo->valid && (itemInfo->itemFlags & kItemFlagWrapper) != 0) {
        if ((owner_.getItemFieldFlags(itemGuid) & kItemFieldFlagWrapped) != 0) {
            beginOpenItem(0);
            // The paper torn, as the request goes (0x006dce70).
            if (auto* ac = owner_.services().audioCoordinator)
                if (auto* sfx = ac->getUiSoundManager()) sfx->playByName("UnwrapGift");
            owner_.getSocket()->send(OpenItemPacket::build(wowBag, wowSlot));
        } else {
            wrapPaperGuid_ = itemGuid;
            wrapPaperBag_ = wowBag;
            wrapPaperSlot_ = wowSlot;
        }
        return;
    }
    // A charter (ItemFlags 0x2000, ITEM_FLAG_PETITION) is read, not cast:
    // CMSG_PETITION_SHOW_SIGNATURES with its guid (0x00708c20 ->
    // 0x006d6e00), answered with the signatures it carries.
    constexpr uint32_t kItemFlagPetition = 0x2000;
    if (itemInfo && itemInfo->valid && (itemInfo->itemFlags & kItemFlagPetition) != 0) {
        if (wireOpcode(Opcode::CMSG_PETITION_SHOW_SIGNATURES) != 0xFFFF) {
            network::Packet packet(wireOpcode(Opcode::CMSG_PETITION_SHOW_SIGNATURES));
            packet.writeUInt64(itemGuid);
            owner_.getSocket()->send(packet);
        }
        return;
    }
    uint32_t useSpellId = 0;
    if (itemInfo) {
        for (const auto& sp : itemInfo->spells) {
            if (sp.spellId != 0 && (sp.spellTrigger == 0 || sp.spellTrigger == 5)) {
                useSpellId = sp.spellId;
                break;
            }
        }
    }
    LOG_DEBUG("useItem: bag=", (int)wowBag, " slot=", (int)wowSlot, " entry=", item.itemId,
              " spellId=", useSpellId);
    // T602: an item with nothing to use - no use spell of its own or of an
    // enchantment (0x00707c60(0)), no text to read (+0x180), no loot (ItemFlags
    // 0x4) - is no cast: 0x00708c20 returns there (0x00709106) and sends
    // nothing. With the player's control lost (0x00bcfb8c 0) it says game error
    // 0x88, ERR_CLIENT_LOCKED_OUT, first. Flour sent CMSG_USE_ITEM with spell 0.
    constexpr uint32_t kItemFlagHasLoot = 0x4;
    if (useSpellId == 0 && itemInfo && itemInfo->valid && itemInfo->pageTextId == 0 &&
        (itemInfo->itemFlags & kItemFlagHasLoot) == 0 &&
        owner_.itemCopyEnchantUseSpell(item.itemId, itemGuid) == 0) {
        if (!owner_.isServerMovementAllowed()) {
            owner_.playGameErrorSound("ERR_CLIENT_LOCKED_OUT");
            owner_.addUIError(interfaceString("ERR_CLIENT_LOCKED_OUT", "You can't do that right now."));
        }
        return;
    }
    if (useSpellId != 0 && itemInfo && itemInfo->valid &&
        !itemUseAllowed(wowBag, wowSlot, itemGuid, *itemInfo, useSpellId))
        return;
    // Bind-on-use (Bonding 3) and not yet bound (0x00708520): 0x00708c20
    // asks USE_BIND_CONFIRM (0x111) only here, after its own refusals - the
    // wrapper, a charter, nothing to use, something worn, a form - and
    // before the cast routine (0x0080da40). It was asked right after
    // CanUseItem, so a confirmed use could still be refused by those.
    if (!confirmed && item.bindType == 3 && !item.soulbound) {
        pendingUse_ = PendingUse{.active = true, .wowBag = wowBag, .wowSlot = wowSlot, .itemGuid = itemGuid,
                                 .item = item, .unitTarget = unitTarget};
        if (owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("USE_BIND_CONFIRM", {});
        return;
    }
    // T478: the use goes through the cast routine (0x00708c20 -> 0x0080cce0),
    // whose checks refuse a spell still in the history - its own cooldown,
    // its category's (the item's template may give it one), the global one,
    // and the equip cooldown the realm puts on the item (SMSG_ITEM_COOLDOWN)
    // - and nothing is sent. With an item the check is 0x00739650's item leg
    // (0x008090c0 -> 0x00807980 with the item's entry), whose result is
    // SPELL_FAILED_ITEM_NOT_READY (0x2d: ERR_ITEM_COOLDOWN, or the potion's
    // / food's), not the spell's NOT_READY (0x43, T624).
    if (useSpellId != 0 && owner_.getSpellHandler() &&
        owner_.getSpellHandler()->historyCooldown(useSpellId, item.itemId, false).running) {
        constexpr uint8_t kSpellFailedItemNotReady = 0x2d;
        owner_.getSpellHandler()->reportLocalCastFailure(useSpellId, kSpellFailedItemNotReady);
        return;
    }
    // T486: the use goes through the cast routine, whose vehicle seat test
    // refuses it as it would the spell (0xad), nothing sent.
    if (useSpellId != 0 && owner_.getSpellHandler() &&
        owner_.getSpellHandler()->vehicleSeatRefuses(useSpellId)) {
        constexpr uint8_t kSpellFailedCantDoThatRightNow = 0xad;
        owner_.getSpellHandler()->reportLocalCastFailure(useSpellId, kSpellFailedCantDoThatRightNow);
        return;
    }
    // 0x0080ac90 (0x0080b252): something worn (0x00707280) is used only from
    // the equipment slots 0-18. One in a bag-bar slot (19-22) - a bag with a
    // use - passes the checks above and fails its cast here with 0x1c,
    // nothing sent.
    if (useSpellId != 0 && itemInfo && itemInfo->valid && itemInfo->inventoryType != 0 && wowBag == 0xFF &&
        wowSlot > 18 && wowSlot <= 22 && owner_.getSpellHandler()) {
        constexpr uint8_t kSpellFailedEquippedItem = 0x1c;   // SPELL_FAILED_EQUIPPED_ITEM
        owner_.getSpellHandler()->reportLocalCastFailure(useSpellId, kSpellFailedEquippedItem);
        return;
    }

    // Pre-WotLK mounts are items, so the same rule applies to them: using the
    // one you are riding dismounts you rather than re-summoning it.
    if (useSpellId != 0 && owner_.isMounted() &&
        (useSpellId == owner_.getMountAuraSpellId() ||
         owner_.playerCarriesAura(useSpellId))) {
        owner_.dismount();
        LOG_INFO("Dismount via mount item: entry=", item.itemId, " spell=", useSpellId);
        return;
    }
    if (useSpellId != 0 && !owner_.isMounted() && owner_.getSpellHandler()) {
        owner_.getSpellHandler()->noteGroundCastSpell(useSpellId);
    }
    // The item's use sound, where a spell cast plays GAMESPELLACTIVATE
    // (0x0080cce0 -> 0x004d0020(2)).
    if (useSpellId != 0 && itemInfo && itemInfo->valid) playItemSound(itemInfo->displayInfoId, 2);

    // A glyph opens the glyph frame (USE_GLYPH, 0x005d8650 for an item of
    // class 16) and its spell waits for a socket (Targets 0x20000) rather
    // than going out.
    constexpr uint32_t kItemClassGlyph = 16;
    if (itemInfo && itemInfo->valid && itemInfo->itemClass == kItemClassGlyph &&
        owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("USE_GLYPH", {});
    }
    if (useSpellId != 0 &&
        (owner_.getSpellTargetFlags(useSpellId) & glyph_socket::kTargetFlagGlyph) != 0) {
        pendingItemTarget_.reset();
        pendingUnitTarget_.reset();
        pendingGlyphTarget_ = PendingItemTarget{.bag = wowBag, .slot = wowSlot, .itemGuid = itemGuid,
                                                .spellId = useSpellId, .itemId = item.itemId,
                                                .itemName = item.name};
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("CURSOR_UPDATE", {});
        return;
    }

    if (useSpellId != 0 &&
        (owner_.getSpellTargetFlags(useSpellId) & kSpellTargetFlagItem) != 0) {
        pendingItemTarget_ = PendingItemTarget{.bag = wowBag, .slot = wowSlot, .itemGuid = itemGuid, .spellId = useSpellId,
                                               .itemId = item.itemId, .itemName = item.name};
        // The real client turns the cursor into the spell's and says nothing;
        // "Choose an item to apply X to." was this client's own English.
        return;
    }

    // T622: a spell that wants a place on the ground (Raw Dynamite, spell
    // 4054) goes through the cast routine as a spell's does (0x00708c20 ->
    // 0x0080cce0 -> 0x0080c790): the cursor holds the cast with its item
    // until the world is clicked, and only then is CMSG_USE_ITEM sent, at
    // that place. It went at once with no place and was used up for nothing.
    if (useSpellId != 0 && owner_.getSpellHandler() &&
        owner_.getSpellHandler()->armGroundTargetForItem(useSpellId, wowBag, wowSlot, itemGuid)) {
        pendingUnitTarget_.reset();
        return;
    }

    // A spell that must land on a unit, with nothing selected: WoW gives the
    // player a targeting cursor rather than refusing. The use is parked until
    // they click someone, which is what "right-click the treat, then click the
    // dog" means - and without it the item did nothing at all.
    {
        // An unknown spell counts as wanting one: with nothing selected there is
        // no way to tell the client what the item is for, so the cursor asks.
        const bool wantsUnit =
            (useSpellId != 0 && spellNeedsAUnit(owner_.getSpellImplicitTargetA(useSpellId))) ||
            (useSpellId != 0 && !owner_.isSpellKnownToClient(useSpellId));
        // T625: the cursor holds the cast with its item as it does a spell's
        // (0x00708c20 -> 0x0080cce0, 0x00d3f4e4): SpellIsTargeting, the cast
        // cursor (CURSOR_UPDATE), SpellTargetUnit / a click sends it,
        // SpellStopTargeting puts it down. A spell Spell.dbc does not give
        // is parked here as before.
        const auto holdForUnit = [&] {
            if (auto* spells = owner_.getSpellHandler();
                spells && spells->armUnitTargetForItem(useSpellId, wowBag, wowSlot, itemGuid, item.itemId)) {
                pendingUnitTarget_.reset();
                return;
            }
            pendingUnitTarget_ = PendingItemTarget{.bag = wowBag, .slot = wowSlot, .itemGuid = itemGuid, .spellId = useSpellId,
                                                   .itemId = item.itemId, .itemName = item.name, .fromSpell = false};
        };
        // A unit named that is not there, and "none": as a spell's
        // (0x0080cce0).
        if (unit_target::askedNoUnit(unitTarget)) {
            if (wantsUnit && unitTarget == unit_target::kAskedNobody) {
                if (auto* spells = owner_.getSpellHandler())
                    spells->reportLocalCastFailure(useSpellId, unit_target::kFailedNoTarget);
                return;
            }
            if (wantsUnit) {
                holdForUnit();
                return;
            }
            unitTarget = 0;
        }
        const uint64_t chosen = unitTarget != 0
            ? unitTarget : targetGuidForUseItem(owner_, itemInfo, useSpellId);
        // With no unit asked and nothing targeted, 0x0080c790 takes the player
        // only with autoSelfCast on, and only where the spell takes the
        // player (0x0080bc80) - a bandage or a scroll does, a treat for a
        // beast does not; otherwise 0x0080cce0's cursor (V877 (b): a bandage
        // went on the player with autoSelfCast 0). A spell Spell.dbc does not
        // give is told by the item: bandages and scrolls go on the player.
        // Food, drink and potions never reach here - their spells aim at the
        // caster, so spellNeedsAUnit is already false for them.
        const bool selfIsImplicit =
            isBandageItem(itemInfo) ||
            (itemInfo && itemInfo->valid &&
             itemInfo->itemClass == ITEM_CLASS_CONSUMABLE &&
             itemInfo->subClass == ITEM_SUBCLASS_SCROLL);
        const auto* spells = owner_.getSpellHandler();
        const bool selfTaken =
            owner_.isAutoSelfCast() &&
            (spells && owner_.isSpellKnownToClient(useSpellId)
                 ? spells->itemSpellTakesUnit(useSpellId, owner_.getPlayerGuid())
                 : selfIsImplicit);
        if (wantsUnit && !selfTaken && chosen == owner_.getPlayerGuid() &&
            owner_.getTargetGuid() == 0) {
            // The targeting cursor, without words - as for the item target.
            holdForUnit();
            return;
        }
    }

    // A unit the caller named wins over the default the item's class implies.
    // Only the interface's /use handling passes one, and it is the whole of
    // what `/use [target=Bob] <bandage>` means - targetGuidForUseItem answers
    // the player for every consumable, so without this the bandage went on
    // whoever asked for it rather than on whoever was named.
    const uint64_t useTarget = unitTarget != 0 ? unitTarget : targetGuidForUseItem(owner_, itemInfo, useSpellId);
    // T623: the use goes through the cast routine's checks as a spell's
    // does (0x00708c20 -> 0x0080cce0 with the item): the unit held to the
    // spell's reach (0x00809610) and 0x00739650 - on the move a spell with
    // a cast time (a bandage, the hearthstone) is refused (0x33). Refused
    // there, it is said and nothing is sent; it went to the realm instead.
    if (useSpellId != 0 && owner_.getSpellHandler() &&
        !owner_.getSpellHandler()->itemUseChecksPass(useSpellId, useTarget, itemGuid))
        return;
    if (isBandageItem(itemInfo)) synchronizeStationaryBandageCast(owner_);
    sendUseItem(wowBag, wowSlot, itemGuid, useSpellId, useTarget, 0);
}

void InventoryHandler::sendUseItem(uint8_t wowBag, uint8_t wowSlot, uint64_t itemGuid,
                                   uint32_t spellId, uint64_t targetGuid, uint64_t itemTargetGuid) {
    // T580: the use goes out through 0x0080ac90 as a cast does, so the player
    // stands, gets down (autoDismount, unless the spell has Attributes
    // 0x1000000) and leaves a form first - a hearthstone from the saddle.
    // Mounted, only where the cast check lets it get down (autoDismount /
    // autoDismountFlying, 0x00739650); else it goes as before and the realm
    // refuses it.
    bool mayReady = !owner_.isMounted();
    if (!mayReady) {
        const auto me = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
        const auto* unit = me && me->isUnit() ? static_cast<const Unit*>(me.get()) : nullptr;
        mayReady = unit && unit_target::wouldDismount(unit->getUnitFlags(), owner_.isPlayerFlying(),
                                                      addons::storedCVarValue("autoDismount", "1") != "0",
                                                      addons::storedCVarValue("autoDismountFlying", "0") != "0");
    }
    if (spellId != 0 && mayReady && owner_.getSpellHandler()) owner_.getSpellHandler()->readyPlayerForCast(spellId);
    // 0x0080b2ad: the use carries the pending cast's count, the counter the
    // spell casts step (0x00805010).
    const uint8_t castCount = owner_.getSpellHandler() ? owner_.getSpellHandler()->nextCastCount() : 0;
    auto packet = owner_.getPacketParsers()
        ? owner_.getPacketParsers()->buildUseItem(wowBag, wowSlot, itemGuid, spellId,
                                                  targetGuid, itemTargetGuid, castCount)
        : UseItemPacket::build(wowBag, wowSlot, itemGuid, spellId, targetGuid, itemTargetGuid,
                               0, 0, 0, castCount);
    // The unit target and how it was decided, because "the item did nothing"
    // is a question about exactly this and the packet is where it is answered.
    // WOWEE_LOG_LEVEL=info opens it.
    LOG_INFO("Sending CMSG_USE_ITEM: bag=", (int)wowBag, " slot=", (int)wowSlot,
             " spell=", spellId,
             " known=", (spellId != 0 && owner_.isSpellKnownToClient(spellId)) ? 1 : 0,
             " aim=", spellId != 0 ? owner_.getSpellImplicitTargetA(spellId) : 0,
             " unitTarget=0x", std::hex, targetGuid,
             " itemTarget=0x", itemTargetGuid, std::dec,
             " selected=", owner_.getTargetGuid() != 0 ? 1 : 0,
             " packetSize=", packet.getSize());
    owner_.getSocket()->send(packet);
    // The use is a pending cast of that count with its item (Spell_C +0x8),
    // which 0x00806390 cancels when the item is refused or gone.
    if (auto* spells = owner_.getSpellHandler()) spells->itemUseSent(castCount, spellId, targetGuid, itemGuid);
    // T423: the use goes out through the cast routine (0x0080ac90 builds
    // CMSG_USE_ITEM and jumps to the tail CMSG_CAST_SPELL shares), which
    // ends with UNIT_SPELLCAST_SENT ("player", the spell's name and rank,
    // the unit target's name or ""). The cast-sequence manager advances on
    // it, so a /castsequence holding an item's spell never moved past it.
    if (spellId != 0 && owner_.addonEventCallbackRef()) {
        // A spell aimed at its caster (TARGET_UNIT_CASTER) carries no unit
        // in its targets, so its SENT names nobody, as a spell's does.
        const bool atCaster = targetGuid == owner_.getPlayerGuid() && owner_.getSpellImplicitTargetA(spellId) == 1;
        const std::string targetName =
            targetGuid != 0 && !atCaster ? owner_.lookupName(targetGuid) : std::string();
        owner_.addonEventCallbackRef()("UNIT_SPELLCAST_SENT",
            {"player", owner_.getSpellName(spellId), owner_.getSpellRank(spellId), targetName});
    }
    // Then 0x00805330's close (0x0053b480): ACTIONBAR_UPDATE_STATE,
    // CURRENT_SPELL_CAST_CHANGED.
    if (auto* spells = owner_.getSpellHandler(); spells && spellId != 0)
        spells->sayCurrentCastChanged(owner_.getPlayerGuid(), castCount);
}

bool InventoryHandler::isAwaitingUnitTarget() const {
    if (!pendingUnitTarget_) return false;
    // Same rule as the item version: leaving the world abandons it, because the
    // slot and GUID would be stale for the next character.
    if (owner_.getState() != WorldState::IN_WORLD) {
        pendingUnitTarget_.reset();
        return false;
    }
    return true;
}

uint32_t InventoryHandler::getPendingUnitTargetSourceItemId() const {
    return isAwaitingUnitTarget() ? pendingUnitTarget_->itemId : 0;
}

void InventoryHandler::cancelUnitTargeting() {
    pendingUnitTarget_.reset();
}

void InventoryHandler::completeItemUseOnUnit(uint64_t targetUnitGuid) {
    if (!isAwaitingUnitTarget()) return;
    const PendingItemTarget pending = *pendingUnitTarget_;
    pendingUnitTarget_.reset();
    useItemOnClickedUnit(pending.bag, pending.slot, pending.itemGuid, pending.spellId, pending.itemId,
                         targetUnitGuid);
}

void InventoryHandler::useItemOnClickedUnit(uint8_t bag, uint8_t slot, uint64_t itemGuid, uint32_t spellId,
                                            uint32_t itemId, uint64_t targetUnitGuid) {
    if (targetUnitGuid == 0) return;
    // T623: the unit clicked goes through the cast routine's checks as the
    // use does (0x0080cce0 with the item: the reach 0x00809610, 0x00739650).
    if (spellId != 0 && owner_.getSpellHandler() &&
        !owner_.getSpellHandler()->itemUseChecksPass(spellId, targetUnitGuid, itemGuid))
        return;
    const auto* itemInfo = owner_.getItemInfo(itemId);
    if (isBandageItem(itemInfo)) synchronizeStationaryBandageCast(owner_);
    sendUseItem(bag, slot, itemGuid, spellId, targetUnitGuid, 0);
}

uint32_t InventoryHandler::getPendingItemTargetSpellId() const {
    return isAwaitingItemTarget() && pendingItemTarget_->fromSpell ? pendingItemTarget_->spellId : 0u;
}

bool InventoryHandler::isAwaitingItemTarget() const {
    if (!pendingItemTarget_) return false;
    // Leaving the world abandons the pending use - the slot and GUID would be
    // stale for the next character.
    if (owner_.getState() != WorldState::IN_WORLD) {
        pendingItemTarget_.reset();
        return false;
    }
    return true;
}

uint32_t InventoryHandler::getPendingItemTargetSourceItemId() const {
    return pendingItemTarget_ ? pendingItemTarget_->itemId : 0;
}

void InventoryHandler::cancelItemTargeting() {
    pendingItemTarget_.reset();
    // One spell waits at a time (0x00d3f4e4): putting the cursor down drops
    // whichever it was.
    pendingGlyphTarget_.reset();
}

void InventoryHandler::beginSpellItemTargeting(uint32_t spellId, const std::string& spellName) {
    PendingItemTarget pending;
    pending.spellId = spellId;
    pending.itemName = spellName;
    pending.fromSpell = true;
    pendingItemTarget_ = pending;
    // The targeting cursor, without words: "Choose an item to use X on." was
    // this client's own English.
}

void InventoryHandler::replaceEnchant(bool askReplace) {
    const PendingEnchant pending = pendingEnchant_;
    pendingEnchant_ = PendingEnchant{};
    if (!pending.active) return;
    // Put the request back only to answer it, so a refusal leaves nothing
    // waiting for a target.
    pendingItemTarget_ = pending.request;
    completeItemUseOnItem(pending.targetItemGuid, true, askReplace);
}

void InventoryHandler::clickPartnerNonTradedSlot() {
    if (!isAwaitingItemTarget()) return;
    const PendingItemTarget& pending = *pendingItemTarget_;
    const auto& cache = owner_.spellNameCacheRef();
    if (auto it = cache.find(pending.spellId); it != cache.end()) {
        const uint32_t existing = peerTradeSlots_[TRADE_SLOT_NONTRADED].inst.enchantId;
        for (int i = 0; i < 3; ++i) {
            if (it->second.effectIds[i] != 53 || existing == 0) continue;
            // Both enchants have to be rows of SpellItemEnchantment for the
            // question to be asked; without either the spell just goes.
            const std::string oldName = owner_.getEnchantName(existing);
            const std::string newName = owner_.getEnchantName(it->second.effectMiscValues[i]);
            if (oldName.empty() || newName.empty()) continue;
            owner_.fireAddonEvent("TRADE_REPLACE_ENCHANT", {oldName, newName});
            return;
        }
    }
    castPendingAtTradeSlot();
}

bool InventoryHandler::castPendingAtTradeSlot(bool endOnceSent) {
    if (!isAwaitingItemTarget() || !owner_.getSocket()) return false;
    const PendingItemTarget pending = *pendingItemTarget_;
    pendingItemTarget_.reset();
    // The targets 0x009ab8b0 writes for it: the mask, then a packed guid that
    // is the trade slot rather than an item - TrinityCore and its kin look the
    // item up in the partner's half by that number.
    constexpr uint32_t kTargetFlagTradeItem = 0x1000;
    auto* spells = owner_.getSpellHandler();
    uint8_t castCount = 0;
    if (pending.fromSpell) {
        // The waiting spell's record (0x00d3f4e4) is sent by 0x0080ac90 as any
        // cast: its own count, pending, UNIT_SPELLCAST_SENT (was count 0 and
        // nothing kept, so the realm's answer matched no pending cast).
        if (spells) {
            spells->castSpellAtTradeSlot(pending.spellId);
            castCount = spells->lastCastCount();
        } else {
            owner_.getSocket()->send(CastSpellPacket::buildTradeItemTarget(pending.spellId, 0));
        }
    } else {
        // An item's use carries the same targets after its own header; the
        // builder writes the mask alone when nothing else is named, and the
        // slot follows it.
        castCount = spells ? spells->nextCastCount() : 0;
        network::Packet packet = UseItemPacket::build(pending.bag, pending.slot, pending.itemGuid,
                                                      pending.spellId, 0, 0, 0, 0,
                                                      kTargetFlagTradeItem, castCount);
        packet.writePackedGuid(static_cast<uint64_t>(TRADE_SLOT_NONTRADED));
        owner_.getSocket()->send(packet);
        // A pending cast with its item (0x0080ac90, Spell_C +0x8), as sendUseItem.
        if (spells) spells->itemUseSent(castCount, pending.spellId, 0, pending.itemGuid);
        if (spells) spells->sayCurrentCastChanged(owner_.getPlayerGuid(), castCount);  // 0x0053b480
    }
    LOG_INFO("Casting ", pending.itemName, " (spell ", pending.spellId,
             ") at the trade window's untraded slot");
    // ReplaceTradeEnchant's 0x0080c5f0 then ends the cast it sent:
    // 0x00806200(cast, 0, 0, 0x1b) - no CMSG_CANCEL_CAST, the trade skill
    // repeat left alone, UNIT_SPELLCAST_FAILED_QUIET for the player
    // (0x007fecc0) and the pending cast gone (0x008054f0).
    if (endOnceSent && spells) {
        spells->raiseCastEnd(owner_.getPlayerGuid(), castCount, pending.spellId, 0x1b);
        spells->pendingCastEnded(castCount);
    }
    return true;
}

void InventoryHandler::completeItemUseOnItem(uint64_t targetItemGuid, bool confirmed, bool askReplace) {
    if (!isAwaitingItemTarget()) return;
    const PendingItemTarget pending = *pendingItemTarget_;

    if (targetItemGuid == 0 || !owner_.getSocket()) {
        pendingItemTarget_.reset();
        owner_.raiseUiError(uiText("SPELL_FAILED_BAD_TARGETS", "Invalid target"));
        return;
    }

    // A spell that takes the item apart rather than changing it - disenchant,
    // prospecting, milling. Neither enchant warning applies to one: nothing is
    // enchanted, and an enchant already on the item goes with it. Both were
    // asked anyway, so disenchanting a bind-on-equip item put "Enchanting this
    // item will bind it to you" in front of a cast that turns it into dust.
    bool destroysTarget = false;
    bool isDisenchant = false;
    if (pending.fromSpell) {
        const auto& cache = owner_.spellNameCacheRef();
        if (auto it = cache.find(pending.spellId); it != cache.end()) {
            destroysTarget = spellclass::destroysTargetItem(it->second.effectIds, 3);
            isDisenchant = spellclass::hasDisenchantEffect(it->second.effectIds, 3);
        }
    }

    // The spell's item class and subclass, and its inventory types, before
    // anything else (0x005210d0): an item outside them is a bad target,
    // SPELL_FAILED_BAD_TARGETS through 0x00808200 and nothing sent (T342: a
    // firestone on a healthstone went to the realm). The failed cast is the
    // one the cursor holds (0x007fd640 = 0x00d3f4e4), so 0x00808200's
    // 0x007fecc0 puts the cursor down with it and 0x008054f0 frees the cast.
    {
        const auto& cache = owner_.spellNameCacheRef();
        const uint32_t targetEntry = owner_.getItemEntryByGuid(targetItemGuid);
        const auto* targetInfo = targetEntry ? owner_.getItemInfo(targetEntry) : nullptr;
        if (const auto it = cache.find(pending.spellId); it != cache.end() && targetInfo && targetInfo->valid &&
            unit_target::badItemTarget(it->second.equippedItemClass, it->second.equippedItemSubClassMask,
                                       it->second.equippedItemInventoryTypes, targetInfo->itemClass,
                                       targetInfo->subClass, targetInfo->inventoryType)) {
            cancelItemTargeting();
            if (auto* spells = owner_.getSpellHandler()) spells->reportLocalCastFailure(pending.spellId, 0x0c);
            return;
        }
    }

    // Prospecting (effect 127) wants an item flagged prospectable (0x40000)
    // and milling (158) one flagged millable (0x20000000); anything else is
    // the cast's own failure before it is sent - SPELL_FAILED_CANT_BE_-
    // PROSPECTED (0x11) or _MILLED (0x10) through 0x00808200 (0x005210d0).
    {
        const auto& cache = owner_.spellNameCacheRef();
        const uint32_t targetEntry = owner_.getItemEntryByGuid(targetItemGuid);
        const auto* targetInfo = targetEntry ? owner_.getItemInfo(targetEntry) : nullptr;
        if (const auto it = cache.find(pending.spellId); it != cache.end() && targetInfo && targetInfo->valid) {
            uint8_t refusal = 0;
            for (uint32_t effect : it->second.effectIds) {
                if (effect == 127 && (targetInfo->itemFlags & 0x40000u) == 0) refusal = 0x11;
                if (effect == 158 && (targetInfo->itemFlags & 0x20000000u) == 0) refusal = 0x10;
            }
            // As the class check above: 0x005210d0 says it through
            // 0x00808200 alike, and the cursor goes down for each (T347:
            // alike, but not waiting - 0x007fecc0 clears 0x00d3f4e4).
            if (refusal != 0) {
                cancelItemTargeting();
                if (auto* spells = owner_.getSpellHandler()) spells->reportLocalCastFailure(pending.spellId, refusal);
                return;
            }
        }
    }

    // What it does ask instead, for a disenchant: the item is gone and there is
    // no undoing it. The real client asks nothing here, and prospecting and
    // milling keep that - they are spent five at a time from a stack, and a
    // dialog for each would be in the way of the profession rather than a
    // guard on it.
    if (destroysTarget && isDisenchant && !confirmed) {
        const uint32_t targetEntry = owner_.getItemEntryByGuid(targetItemGuid);
        const auto* targetInfo = targetEntry ? owner_.getItemInfo(targetEntry) : nullptr;

        // Only what can actually be taken apart. Disenchanting is uncommon and
        // better weapons and armour and nothing else, and the server answers
        // anything else with SPELL_FAILED_CANT_BE_DISENCHANTED - so asking
        // "shall I destroy this?" about a bag or a potion is a question with no
        // outcome behind it, and an alarming one to be asked while moving
        // things around a bank.
        //
        // The pending target stays armed, which is what the real client does:
        // the cursor is still waiting for something it can be used on, and the
        // way out of it is escape or the right button.
        constexpr uint32_t kItemClassWeapon = 2;
        constexpr uint32_t kItemClassArmor  = 4;
        constexpr uint32_t kQualityUncommon = 2;
        const bool canDisenchant =
            targetInfo && targetInfo->valid &&
            targetInfo->quality >= kQualityUncommon &&
            (targetInfo->itemClass == kItemClassWeapon ||
             targetInfo->itemClass == kItemClassArmor);
        if (!canDisenchant) {
            // The server's answer to the cast, said before it is sent:
            // SPELL_FAILED_CANT_BE_DISENCHANTED, on screen like any failed cast.
            owner_.raiseUiError(uiText("SPELL_FAILED_CANT_BE_DISENCHANTED", "Item cannot be disenchanted"));
            return;
        }

        pendingItemTarget_.reset();
        pendingEnchant_ = PendingEnchant{.active = true, .targetItemGuid = targetItemGuid, .request = pending};
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()(
                "WOWEE_DISENCHANT_CONFIRM",
                {targetInfo && !targetInfo->name.empty() ? targetInfo->name
                                                         : std::string("that item")});
        }
        return;
    }

    // Something is already on it, and applying this takes its place.
    // askReplace: 0x005210d0 with its third argument set passes the bind,
    // refund and bound-tradeable questions and still asks the replace one.
    if ((!confirmed || askReplace) && !destroysTarget) {
        // An enchant that binds (SpellItemEnchantment Flags 0x1) going onto
        // an item not bound yet (0x00708520) asks BIND_ENCHANT first
        // (0x005210d0): for each enchanting effect (53, 54, 156) by its
        // EffectMiscValue, not for a template with 0x2000, and only for an
        // item with an InventoryType (0x00707280) - whatever its bind type.
        const uint32_t targetEntry = owner_.getItemEntryByGuid(targetItemGuid);
        const auto* targetInfo = targetEntry ? owner_.getItemInfo(targetEntry) : nullptr;
        // A template with 0x2000 is asked none of the four questions.
        const bool asksNothing = targetInfo && targetInfo->valid && (targetInfo->itemFlags & 0x2000u) != 0;
        bool bindingEnchant = false;
        if (const auto it = owner_.spellNameCacheRef().find(pending.spellId); it != owner_.spellNameCacheRef().end())
            for (int i = 0; i < 3 && !bindingEnchant; ++i) {
                const uint32_t effect = it->second.effectIds[i];
                if ((effect == 53 || effect == 54 || effect == 156) &&
                    owner_.enchantSoulbinds(it->second.effectMiscValues[i]))
                    bindingEnchant = true;
            }
        if (!confirmed && bindingEnchant && !asksNothing && targetInfo && targetInfo->valid &&
            targetInfo->inventoryType != 0 &&
            !owner_.isItemSoulbound(targetItemGuid)) {
            pendingItemTarget_.reset();
            pendingEnchant_ = PendingEnchant{.active = true, .targetItemGuid = targetItemGuid, .request = pending};
            if (owner_.addonEventCallbackRef())
                owner_.addonEventCallbackRef()("BIND_ENCHANT", {});
            return;
        }

        // An enchant on an item that can still be handed back asks first
        // (0x005210d0): one bought within the refund window, for a permanent
        // enchant, raises END_REFUND with 1; one bound but still tradeable
        // (ITEM_FIELD_FLAGS 0x1 with 0x100), END_BOUND_TRADEABLE with
        // "itemenchant" - for the cursor's waiting spell as for an item's
        // use: 0x005210d0 has only that literal, and EndBoundTradeable
        // answers it with 0x005210d0(item, 1), the replace question still
        // to come. ("spellenchant" is 0x0080c790's, the weapon a temporary
        // enchant picks itself, answered by 0x0080da40.) Only for an
        // enchanting spell - effects 53, 54 and 156 - and before the
        // replace question.
        bool enchanting = false, temporary = false;
        {
            const auto& cache = owner_.spellNameCacheRef();
            if (auto it = cache.find(pending.spellId); it != cache.end()) {
                for (uint32_t effect : it->second.effectIds) {
                    if (effect == 53 || effect == 156) enchanting = true;
                    if (effect == 54) enchanting = temporary = true;
                }
            }
        }
        if (enchanting && !confirmed && !asksNothing) {
            // The window is two hours of played time (0x1c20 s), as
            // noteMailAttachRefundable counts it.
            const auto* refund = owner_.getItemRefundInfo(targetItemGuid);
            if (!temporary && refund && owner_.itemRefundLeft(targetItemGuid) > 0) {
                pendingItemTarget_.reset();
                pendingEnchant_ = PendingEnchant{.active = true, .targetItemGuid = targetItemGuid, .request = pending};
                if (owner_.addonEventCallbackRef())
                    owner_.addonEventCallbackRef()("END_REFUND", {"1"});
                return;
            }
            // Bound and still tradeable (0x00708520 without 0x00709550): the
            // server takes 0x100 away when the trade window closes. A
            // temporary enchant asks only when it binds, which none here is
            // known to.
            const uint32_t flags = owner_.getItemFieldFlags(targetItemGuid);
            if (!temporary && (flags & 0x1u) && (flags & 0x100u)) {
                pendingItemTarget_.reset();
                pendingEnchant_ = PendingEnchant{.active = true, .targetItemGuid = targetItemGuid, .request = pending};
                if (owner_.addonEventCallbackRef())
                    owner_.addonEventCallbackRef()("END_BOUND_TRADEABLE", {"itemenchant"});
                return;
            }
        }

        // 0x005210d0: an enchant that gives a use spell (Effect 7 with a
        // spell) going onto an item whose template has a use spell of its own
        // (0x00707c60(0)), and no enchant on it that gives one (0x00706ec0),
        // is refused here - SPELL_FAILED_ON_USE_ENCHANT (0xaa) through
        // 0x00808200, nothing sent.
        if (!asksNothing && targetInfo && targetInfo->valid) {
            bool templateUse = false;
            for (const auto& sp : targetInfo->spells)
                if (sp.spellId != 0 && sp.spellTrigger == 0) templateUse = true;
            bool enchantUse = false;
            if (templateUse) {
                if (const auto it = owner_.onlineItemsRef().find(targetItemGuid); it != owner_.onlineItemsRef().end())
                    for (const uint32_t id : it->second.enchantIds)
                        if (enchantGivesUseSpell(owner_, id)) enchantUse = true;
            }
            bool incomingUse = false;
            if (templateUse && !enchantUse)
                if (const auto it = owner_.spellNameCacheRef().find(pending.spellId); it != owner_.spellNameCacheRef().end())
                    for (int i = 0; i < 3; ++i) {
                        const uint32_t effect = it->second.effectIds[i];
                        if ((effect == 53 || effect == 54 || effect == 156) &&
                            enchantGivesUseSpell(owner_, it->second.effectMiscValues[i]))
                            incomingUse = true;
                    }
            if (incomingUse) {
                cancelItemTargeting();
                if (auto* spells = owner_.getSpellHandler()) spells->reportLocalCastFailure(pending.spellId, 0xaa);
                return;
            }
        }

        // What it replaces, by the names of both enchants; an enchant the client
        // has no row of is not asked about.
        const auto enchants = owner_.getItemEnchantIds(targetItemGuid);
        ReplacedEnchant replaced;
        if (const auto it = owner_.spellNameCacheRef().find(pending.spellId); it != owner_.spellNameCacheRef().end())
            for (int i = 0; i < 3 && !replaced.asks(); ++i)
                replaced = replacedEnchant(it->second.effectIds[i], it->second.effectMiscValues[i], enchants.first,
                                           enchants.second);
        const std::string existing = replaced.asks() ? owner_.getEnchantName(replaced.existing) : std::string();
        const std::string incoming = replaced.asks() ? owner_.getEnchantName(replaced.incoming) : std::string();
        if (!asksNothing && !existing.empty() && !incoming.empty()) {
            // Taken out of the parked slot entirely: see PendingEnchant.
            pendingItemTarget_.reset();
            pendingEnchant_ = PendingEnchant{.active = true, .targetItemGuid = targetItemGuid, .request = pending};
            if (owner_.addonEventCallbackRef())
                owner_.addonEventCallbackRef()("REPLACE_ENCHANT", {existing, incoming});
            return;
        }
    }

    pendingItemTarget_.reset();

    if (pending.fromSpell) {
        // 0x0080ac90 as for any cast: the record's own count, pending,
        // UNIT_SPELLCAST_SENT, the global cooldown (was count 0, nothing kept).
        if (auto* spells = owner_.getSpellHandler()) {
            spells->castSpellAtItem(pending.spellId, targetItemGuid);
        } else {
            owner_.getSocket()->send(CastSpellPacket::buildItemTarget(pending.spellId, targetItemGuid, 0));
        }
        LOG_INFO("Casting ", pending.itemName, " (spell ", pending.spellId, ") on item 0x",
                 std::hex, targetItemGuid, std::dec);
        return;
    }
    sendUseItem(pending.bag, pending.slot, pending.itemGuid, pending.spellId, 0, targetItemGuid);
}

void InventoryHandler::useItemBySlot(int backpackIndex, bool confirmed,
                                     uint64_t unitTarget) {
    if (backpackIndex < 0 || backpackIndex >= owner_.inventoryRef().getBackpackSize()) return;
    const auto& slot = owner_.inventoryRef().getBackpackSlot(backpackIndex);
    if (slot.empty()) return;

    uint64_t itemGuid = owner_.backpackSlotGuidsRef()[backpackIndex];
    if (itemGuid == 0) {
        itemGuid = owner_.resolveOnlineItemGuid(slot.item.itemId);
    }

    dispatchUseItem(0xFF, static_cast<uint8_t>(Inventory::NUM_EQUIP_SLOTS + backpackIndex),
                    itemGuid, slot.item, confirmed, unitTarget);
}

void InventoryHandler::useEquippedItem(int equipSlot, bool confirmed,
                                      uint64_t unitTarget) {
    if (equipSlot < 0 || equipSlot >= Inventory::NUM_EQUIP_SLOTS) return;
    const auto& slot =
        owner_.inventoryRef().getEquipSlot(static_cast<EquipSlot>(equipSlot));
    if (slot.empty()) return;
    uint64_t itemGuid = owner_.equipSlotGuidsRef()[static_cast<size_t>(equipSlot)];
    if (itemGuid == 0) itemGuid = owner_.resolveOnlineItemGuid(slot.item.itemId);
    // The worn slots are the first wire slots there are, so the index is the
    // slot: no offset the way the backpack needs one.
    dispatchUseItem(0xFF, static_cast<uint8_t>(equipSlot), itemGuid, slot.item,
                    confirmed, unitTarget);
}

void InventoryHandler::useKeyringItem(int index, bool confirmed, uint64_t unitTarget) {
    if (index < 0 || index >= Inventory::KEYRING_SLOTS) return;
    const auto& slot = owner_.inventoryRef().getKeyringSlot(index);
    if (slot.empty()) return;
    // The keyring keeps its guid on the slot; keyringSlotGuids_ is cleared on
    // login and never filled, so reading it here would answer zero every time.
    uint64_t itemGuid = slot.item.guid;
    if (itemGuid == 0) itemGuid = owner_.resolveOnlineItemGuid(slot.item.itemId);
    dispatchUseItem(0xFF, static_cast<uint8_t>(slots::keyringWireSlot(index)),
                    itemGuid, slot.item, confirmed, unitTarget);
}

void InventoryHandler::useItemInBag(int bagIndex, int slotIndex, bool confirmed,
                                    uint64_t unitTarget) {
    if (bagIndex < 0 || bagIndex >= owner_.inventoryRef().NUM_BAG_SLOTS) return;
    if (slotIndex < 0 || slotIndex >= owner_.inventoryRef().getBagSize(bagIndex)) return;
    const auto& slot = owner_.inventoryRef().getBagSlot(bagIndex, slotIndex);
    if (slot.empty()) return;

    uint64_t itemGuid = 0;
    uint64_t bagGuid = owner_.equipSlotGuidsRef()[Inventory::FIRST_BAG_EQUIP_SLOT + bagIndex];
    if (bagGuid != 0) {
        auto it = owner_.containerContentsRef().find(bagGuid);
        if (it != owner_.containerContentsRef().end() && slotIndex < static_cast<int>(it->second.numSlots)) {
            itemGuid = it->second.slotGuids[slotIndex];
        }
    }
    if (itemGuid == 0) {
        itemGuid = owner_.resolveOnlineItemGuid(slot.item.itemId);
    }

    LOG_INFO("useItemInBag: bag=", bagIndex, " slot=", slotIndex, " itemId=", slot.item.itemId,
             " itemGuid=0x", std::hex, itemGuid, std::dec);

    dispatchUseItem(static_cast<uint8_t>(Inventory::FIRST_BAG_EQUIP_SLOT + bagIndex),
                    static_cast<uint8_t>(slotIndex), itemGuid, slot.item, confirmed,
                    unitTarget);
}

bool InventoryHandler::isAwaitingGlyphTarget() const {
    if (!pendingGlyphTarget_) return false;
    if (owner_.getState() != WorldState::IN_WORLD) {
        pendingGlyphTarget_.reset();
        return false;
    }
    return true;
}

uint32_t InventoryHandler::getPendingGlyphSpellId() const {
    return isAwaitingGlyphTarget() ? pendingGlyphTarget_->spellId : 0;
}

void InventoryHandler::cancelGlyphTargeting() {
    pendingGlyphTarget_.reset();
}

bool InventoryHandler::placePendingGlyph(uint32_t socketIndex) {
    if (!isAwaitingGlyphTarget() || !owner_.getSocket()) return false;
    const PendingItemTarget pending = *pendingGlyphTarget_;
    const auto& cache = owner_.spellNameCacheRef();
    const auto it = cache.find(pending.spellId);
    if (it == cache.end()) return false;
    owner_.ensureGlyphPropertiesLoaded();
    glyph_socket::Sockets sockets;
    if (!owner_.getGlyphSocketFields(sockets.slotIds, sockets.glyphs, sockets.enabledMask)) {
        return false;
    }
    const uint8_t result = glyph_socket::placement(
        it->second.effectIds, it->second.effectMiscValues, static_cast<int>(socketIndex), sockets,
        [this](uint32_t id, uint32_t& type) { return owner_.getGlyphPropertiesType(id, type); },
        [this](uint32_t id, uint32_t& type) { return owner_.getGlyphSlotType(id, type); });
    pendingGlyphTarget_.reset();
    if (result != glyph_socket::kResultOk) {
        // Through the cast's failure (0x00808200), which drops the spell.
        if (auto* spells = owner_.getSpellHandler()) spells->reportLocalCastFailure(pending.spellId, result);
        return false;
    }
    // The socket is the use's glyph index, and the cast is aimed at a glyph
    // socket (0x0080c3e0 puts 0x20000 on its target mask).
    auto* spells = owner_.getSpellHandler();
    const uint8_t castCount = spells ? spells->nextCastCount() : 0;
    auto packet = UseItemPacket::build(pending.bag, pending.slot, pending.itemGuid, pending.spellId,
                                       0, 0, 0, socketIndex, glyph_socket::kTargetFlagGlyph, castCount);
    LOG_INFO("Placing glyph: bag=", static_cast<int>(pending.bag), " slot=",
             static_cast<int>(pending.slot), " spell=", pending.spellId, " socket=", socketIndex);
    owner_.getSocket()->send(packet);
    // A pending cast with its item (0x0080ac90, Spell_C +0x8), as sendUseItem.
    if (spells) spells->itemUseSent(castCount, pending.spellId, 0, pending.itemGuid);
    if (spells) spells->sayCurrentCastChanged(owner_.getPlayerGuid(), castCount);  // 0x0053b480
    return true;
}

void InventoryHandler::beginOpenItem(uint64_t itemGuid) {
    // 0x006dcd70: the open loot let go (0x00523640), and whether what the
    // item holds is taken at once (0x00513700); the item is the asked loot
    // from now on (+0x18e0), which its loot answer must name (0x006d53b0).
    // A wrapped gift (0x006dce70) asks no loot: itemGuid 0.
    closeLoot();
    autoLoot_ = owner_.clickAutoLoots();
    if (itemGuid != 0) pendingLootGuid_ = itemGuid;
}

void InventoryHandler::openItemBySlot(int backpackIndex) {
    if (backpackIndex < 0 || backpackIndex >= owner_.inventoryRef().getBackpackSize()) return;
    const auto& slot = owner_.inventoryRef().getBackpackSlot(backpackIndex);
    if (slot.empty()) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    uint64_t itemGuid = slot.item.guid;
    if (itemGuid == 0) itemGuid = owner_.backpackSlotGuidsRef()[backpackIndex];
    beginOpenItem(itemGuid);
    auto packet = OpenItemPacket::build(0xFF, static_cast<uint8_t>(Inventory::NUM_EQUIP_SLOTS + backpackIndex));
    LOG_INFO("openItemBySlot: CMSG_OPEN_ITEM bag=0xFF slot=", (Inventory::NUM_EQUIP_SLOTS + backpackIndex));
    owner_.getSocket()->send(packet);
}

void InventoryHandler::openItemInBag(int bagIndex, int slotIndex) {
    if (bagIndex < 0 || bagIndex >= owner_.inventoryRef().NUM_BAG_SLOTS) return;
    if (slotIndex < 0 || slotIndex >= owner_.inventoryRef().getBagSize(bagIndex)) return;
    const auto& slot = owner_.inventoryRef().getBagSlot(bagIndex, slotIndex);
    if (slot.empty()) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    uint8_t wowBag = static_cast<uint8_t>(Inventory::FIRST_BAG_EQUIP_SLOT + bagIndex);
    uint64_t itemGuid = slot.item.guid;
    if (const uint64_t bagGuid = owner_.equipSlotGuidsRef()[Inventory::FIRST_BAG_EQUIP_SLOT + bagIndex];
        itemGuid == 0 && bagGuid != 0) {
        auto it = owner_.containerContentsRef().find(bagGuid);
        if (it != owner_.containerContentsRef().end() && slotIndex < static_cast<int>(it->second.numSlots))
            itemGuid = it->second.slotGuids[slotIndex];
    }
    beginOpenItem(itemGuid);
    auto packet = OpenItemPacket::build(wowBag, static_cast<uint8_t>(slotIndex));
    LOG_INFO("openItemInBag: CMSG_OPEN_ITEM bag=", (int)wowBag, " slot=", slotIndex);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::readItemBySlot(int backpackIndex) {
    if (backpackIndex < 0 || backpackIndex >= owner_.inventoryRef().getBackpackSize()) return;
    const auto& slot = owner_.inventoryRef().getBackpackSlot(backpackIndex);
    if (slot.empty()) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;

    const auto* info = owner_.getItemInfo(slot.item.itemId);
    uint32_t pageTextId = info ? info->pageTextId : slot.item.pageTextId;
    if (pageTextId == 0) {
        // Said rather than shrugged off. This is the first of four places a
        // read can end with nothing on screen, and the reader is left looking
        // at an empty page either way - so which one it was has to come from
        // somewhere. An item with no page text is not readable at all, and
        // arriving here means either the item query has not answered yet or it
        // answered without the field.
        LOG_WARNING("readItemBySlot: no page text for item ", slot.item.itemId,
                    " (info ", info ? "cached" : "not yet queried",
                    ") - nothing to read");
        return;
    }

    uint64_t itemGuid = owner_.backpackSlotGuidsRef()[backpackIndex];
    if (itemGuid == 0) itemGuid = owner_.resolveOnlineItemGuid(slot.item.itemId);

    owner_.setBookTitle(info ? info->name : std::string());
    owner_.setBookMaterial(info ? info->pageMaterial : 0u);
    auto readPacket = ReadItemPacket::build(0xFF, static_cast<uint8_t>(Inventory::NUM_EQUIP_SLOTS + backpackIndex));
    owner_.getSocket()->send(readPacket);
    // The reading window opens with the item (0x0058a1a0 -> 0x0051fce0).
    owner_.openBook(pageTextId, itemGuid);
    LOG_INFO("readItemBySlot: CMSG_READ_ITEM pageTextId=", pageTextId,
             " bag=0xFF slot=", (Inventory::NUM_EQUIP_SLOTS + backpackIndex));
}

void InventoryHandler::readItemInBag(int bagIndex, int slotIndex) {
    if (bagIndex < 0 || bagIndex >= owner_.inventoryRef().NUM_BAG_SLOTS) return;
    if (slotIndex < 0 || slotIndex >= owner_.inventoryRef().getBagSize(bagIndex)) return;
    const auto& slot = owner_.inventoryRef().getBagSlot(bagIndex, slotIndex);
    if (slot.empty()) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;

    const auto* info = owner_.getItemInfo(slot.item.itemId);
    uint32_t pageTextId = info ? info->pageTextId : slot.item.pageTextId;
    if (pageTextId == 0) {
        LOG_WARNING("readItemInBag: no page text for item ", slot.item.itemId,
                    " (info ", info ? "cached" : "not yet queried",
                    ") - nothing to read");
        return;
    }

    uint64_t itemGuid = 0;
    uint64_t bagGuid = owner_.equipSlotGuidsRef()[Inventory::FIRST_BAG_EQUIP_SLOT + bagIndex];
    if (bagGuid != 0) {
        auto it = owner_.containerContentsRef().find(bagGuid);
        if (it != owner_.containerContentsRef().end() && slotIndex < static_cast<int>(it->second.numSlots)) {
            itemGuid = it->second.slotGuids[slotIndex];
        }
    }
    if (itemGuid == 0) itemGuid = owner_.resolveOnlineItemGuid(slot.item.itemId);

    uint8_t wowBag = static_cast<uint8_t>(Inventory::FIRST_BAG_EQUIP_SLOT + bagIndex);
    owner_.setBookTitle(info ? info->name : std::string());
    owner_.setBookMaterial(info ? info->pageMaterial : 0u);
    auto readPacket = ReadItemPacket::build(wowBag, static_cast<uint8_t>(slotIndex));
    owner_.getSocket()->send(readPacket);
    // The reading window opens with the item (0x0058a1a0 -> 0x0051fce0).
    owner_.openBook(pageTextId, itemGuid);
    LOG_INFO("readItemInBag: CMSG_READ_ITEM pageTextId=", pageTextId,
             " bag=", static_cast<int>(wowBag), " slot=", slotIndex);
}

void InventoryHandler::destroyItem(uint8_t bag, uint8_t slot, uint8_t count) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // Zero means the whole stack, and this used to turn it into one.
    // HandleDestroyItemOpcode branches on exactly this: a count destroys that
    // many, no count destroys the slot. Coercing it away left no way to say
    // "all of them" - which is what the confirmation prompt is asking about,
    // and the only thing a stack larger than 255 could be told to do.
    constexpr uint16_t kCmsgDestroyItem = 0x111;
    network::Packet packet(kCmsgDestroyItem);
    packet.writeUInt8(bag);
    packet.writeUInt8(slot);
    packet.writeUInt32(static_cast<uint32_t>(count));
    LOG_DEBUG("Destroy item request: bag=", (int)bag, " slot=", (int)slot,
              " count=", (int)count, " wire=0x", std::hex, kCmsgDestroyItem, std::dec);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::splitItemTo(uint8_t srcBag, uint8_t srcSlot,
                                   uint8_t dstBag, uint8_t dstSlot, uint32_t count) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (count == 0) return;
    LOG_INFO("splitItem: src(bag=", (int)srcBag, " slot=", (int)srcSlot,
             ") count=", count, " -> dst(bag=", (int)dstBag,
             " slot=", (int)dstSlot, ")");
    owner_.getSocket()->send(SplitItemPacket::build(srcBag, srcSlot, dstBag, dstSlot, count, !isPreWotlk()));
}

void InventoryHandler::splitItem(uint8_t srcBag, uint8_t srcSlot, uint32_t count) {
    // No destination given: the first free slot, which is what this client's
    // own bag window means by a split. The interface means something else and
    // says where it wants it - see splitItemTo.
    const int freeBp = owner_.inventoryRef().findFreeBackpackSlot();
    if (freeBp >= 0) {
        splitItemTo(srcBag, srcSlot, 0xFF,
                    static_cast<uint8_t>(Inventory::NUM_EQUIP_SLOTS + freeBp), count);
        return;
    }
    for (int b = 0; b < owner_.inventoryRef().NUM_BAG_SLOTS; b++) {
        const int bagSize = owner_.inventoryRef().getBagSize(b);
        for (int s = 0; s < bagSize; s++) {
            if (!owner_.inventoryRef().getBagSlot(b, s).empty()) continue;
            splitItemTo(srcBag, srcSlot,
                        static_cast<uint8_t>(Inventory::FIRST_BAG_EQUIP_SLOT + b),
                        static_cast<uint8_t>(s), count);
            return;
        }
    }
    owner_.raiseUiError("Cannot split: no free inventory slots.");
}

void InventoryHandler::playItemSound(uint32_t displayInfoId, int which) {
    if (auto* ac = owner_.services().audioCoordinator)
        if (auto* sfx = ac->getUiSoundManager()) sfx->playItemSound(displayInfoId, which);
}

void InventoryHandler::triggerItemPushTutorials(uint64_t receiver, const ItemQueryResponseData& info,
                                                uint8_t bagSlot, uint32_t slot) {
    // 0x00523900: only for a receiver this client knows.
    const bool self = receiver == owner_.getPlayerGuid();
    if (!self && !owner_.getEntityManager().getEntity(receiver)) return;
    ItemPushTutorialInput in;
    in.self = self;
    in.itemId = info.entry;
    in.itemClass = info.itemClass;
    in.subClass = info.subClass;
    in.inventoryType = info.inventoryType;
    for (const auto& sp : info.spells) {
        if (sp.spellId != 0 && sp.spellTrigger == 0) in.hasUseSpell = true;
    }
    in.bagSlot = bagSlot;
    in.slot = slot;
    in.playerLevel = owner_.getPlayerLevel();
    in.playerClass = owner_.getPlayerClass();
    in.equipTutorialSeen = owner_.tutorials().flagged(0x37);
    for (uint32_t id : itemPushTutorials(in)) owner_.triggerTutorial(id);
    // The item's put-down sound as it arrives in the player's bags
    // (0x00523900 -> 0x004d0090(1)).
    if (self) playItemSound(info.displayInfoId, 1);
    // 0x005d9540, from the container slot's handler (0x005d9790): an item of
    // a totem category arriving while that element's totem bar list holds
    // spells triggers tutorial 0x2e.
    if (self && info.totemCategory != 0) {
        const uint32_t mask = totem_bar::elementMask(info.totemCategory);
        auto* sh = owner_.getSpellHandler();
        for (int e = 0; sh && e < totem_bar::kElements; ++e) {
            if ((mask & (1u << e)) != 0 && !sh->multiCastSpells(e).empty()) {
                owner_.triggerTutorial(0x2e);
                break;
            }
        }
        // 0x005d9540 ends with the bar's update (0x005ab9d0).
        if (sh && mask != 0) sh->updateMultiCastBar();
    }
}

void InventoryHandler::fireBagUpdates() {
    auto& fire = owner_.addonEventCallbackRef();
    if (!fire) return;
    // What differs from what was told last, as the client tells the bag an
    // item is in (inventory_change.hpp): the callers that reach here know the
    // inventory changed without knowing where. The bank's own twenty-eight
    // slots are not here: they are told through PLAYERBANKSLOTS_CHANGED.
    const InventoryChange change =
        inventoryChange(announcedInventory_, owner_.inventoryRef(), isActiveExpansion("wotlk"));
    if (!change.any()) return;
    diffTold_.merge(change);
    announcedInventory_ = owner_.inventoryRef();
    announceInventoryChange(change);
}

void InventoryHandler::announceItemDestroyed(uint64_t itemGuid) {
    // 0x0070afc0 -> 0x005e84c0 with the item still where it was: worn, a worn
    // bag or in one, or the ammunition. No BAG_UPDATE of its own - the bag's
    // slot field says that (0x005d9600 / 0x005d9790). Older layouts tell a
    // worn slot's change from the diff (inventoryChange) instead.
    // In the bank, its slot or its bag's slot says PLAYERBANKSLOTS_CHANGED
    // there (the same routine's bank branch).
    auto& fire = owner_.addonEventCallbackRef();
    if (!fire || !isActiveExpansion("wotlk")) return;
    const InventoryChange place = placeOfItem(owner_.inventoryRef(), itemGuid, owner_.getAmmoId());
    for (const int slot : place.bankSlotNumbers()) fire("PLAYERBANKSLOTS_CHANGED", {std::to_string(slot)});
    if (place.worn) fire("UNIT_INVENTORY_CHANGED", {"player"});
}

void InventoryHandler::announceItemChanged(uint64_t itemGuid) {
    // 0x00707f50 / 0x00707720 -> 0x005863c0: an item of the player's that is
    // in one of the trade window's own slots says TRADE_PLAYER_ITEM_CHANGED
    // with that slot + 1, before the bags hear of it.
    if (itemGuid != 0 && owner_.addonEventCallbackRef()) {
        for (size_t slot = 0; slot < myTradeItemGuids_.size(); ++slot) {
            if (myTradeItemGuids_[slot] != itemGuid) continue;
            owner_.addonEventCallbackRef()("TRADE_PLAYER_ITEM_CHANGED", {std::to_string(slot + 1)});
            break;
        }
    }
    // One BAG_UPDATE per bag: the rebuild just before this told the bags whose
    // slots show something else (a stack count among them), and 12340's
    // handler says the item's bag once (0x00707720 -> 0x005d7320).
    InventoryChange change = placeOfItem(owner_.inventoryRef(), itemGuid, owner_.getAmmoId());
    // Not consumed: several items of one batch follow the same rebuild, which
    // starts it afresh (rebuildOnlineInventory).
    change.dropBagsTold(diffTold_);
    if (change.any()) announceInventoryChange(change);
}

uint64_t InventoryHandler::currencySignatureNow() const {
    uint64_t signature = 0;
    // The slots the inventory model holds (bags, backpack, keyring, worn,
    // bank) - an item of class 10 there is what 0x005d9790 asks about. The
    // currency token slots are not among them: their own change raises the
    // event where the player's fields are read (EntityController, T611), and
    // counting their objects here said it again a bag change late.
    const Inventory& inv = owner_.inventoryRef();
    const auto add = [&](const ItemSlot& s) {
        const ItemDef& item = s.item;
        if (item.itemId == 0) return;
        const auto* info = owner_.getItemInfo(item.itemId);
        if (!info || info->itemClass != 10) return;
        signature = signature * 1099511628211ull ^ (item.guid + (uint64_t(item.itemId) << 32) + item.stackCount);
    };
    for (int i = 0; i < Inventory::BACKPACK_SLOTS; ++i) add(inv.getBackpackSlot(i));
    for (int i = 0; i < Inventory::KEYRING_SLOTS; ++i) add(inv.getKeyringSlot(i));
    for (int i = 0; i < Inventory::NUM_EQUIP_SLOTS; ++i) add(inv.getEquipSlot(static_cast<EquipSlot>(i)));
    for (int b = 0; b < Inventory::NUM_BAG_SLOTS; ++b)
        for (int i = 0; i < inv.getBagSize(b); ++i) add(inv.getBagSlot(b, i));
    for (int i = 0; i < Inventory::BANK_SLOTS; ++i) add(inv.getBankSlot(i));
    for (int b = 0; b < Inventory::BANK_BAG_SLOTS; ++b)
        for (int i = 0; i < inv.getBankBagSize(b); ++i) add(inv.getBankBagSlot(b, i));
    return signature;
}

void InventoryHandler::announceInventoryChange(const InventoryChange& change) {
    auto& fire = owner_.addonEventCallbackRef();
    if (!fire) return;
    for (const int bag : change.bagNumbers()) fire("BAG_UPDATE", {std::to_string(bag)});
    // An item's own change in the bank: the bank window's slot (0x005e84c0,
    // after the bag's BAG_UPDATE; BankFrame hears no BAG_UPDATE for its own
    // slots).
    for (const int slot : change.bankSlotNumbers()) fire("PLAYERBANKSLOTS_CHANGED", {std::to_string(slot)});
    // The character sheet redraws from this one rather than from BAG_UPDATE.
    if (change.worn) fire("UNIT_INVENTORY_CHANGED", {"player"});
    // ...and the token counters beside the bags, which no bag event reaches:
    // MainMenuBar registers BAG_UPDATE but its branch for it only handles the
    // keyring, and the branch that calls TokenFrame_Update and
    // BackpackTokenFrame_Update at all answers KNOWN_CURRENCY_TYPES_UPDATE or
    // CURRENCY_DISPLAY_UPDATE (mainmenubar.lua:193,225-234). The client raises
    // 605 alongside the slot repaint from its container-slot handler (0x005d9790
    // calling 0x005b0660, which rebuilds the currency list at 0x005b0030 first),
    // so a stack spent or looted moves the number beside the bags in the same
    // breath. The same raise goes out from the field path, where a container's
    // slots changed on their own; this is the path where the model did.
    //
    // Only when a currency moved, as the client asks only when an item of
    // class 10 is on either side of the change (0x005d9790): every bag refresh
    // raising it rebuilt the currency list several times over for a potion
    // drunk. What the player holds of class-10 items is summed into one
    // signature, and the event goes out when that changes.
    const uint64_t signature = currencySignatureNow();
    if (signature != currencySignature_) {
        currencySignature_ = signature;
        fire("CURRENCY_DISPLAY_UPDATE", {});
    }
    // An open trade skill window is looking at the bags too, and it does not
    // watch them: TradeSkillFrame_OnLoad registers TRADE_SKILL_UPDATE,
    // TRADE_SKILL_FILTER_UPDATE, UNIT_PORTRAIT_UPDATE and
    // UPDATE_TRADESKILL_RECAST, and nothing else. So the only thing that redraws
    // a reagent's "12 /1" or a recipe's "[14]" is this event, and without it
    // both stood still while the reagents were spent - craft after craft against
    // numbers that never moved, until the window was closed and reopened.
    //
    // It also releases the row list, whose canMake comes from the same bag
    // counts and is otherwise held between redraws.
    // Closed, the rows are let go all the same (0x005dd5a0 with no line).
    if (owner_.isCraftingWindowOpen()) fire("TRADE_SKILL_UPDATE", {});
    else if (auto* spells = owner_.getSpellHandler()) spells->tradeSkillsChanged();
}

/// Read and write a model slot by the wire's numbering.
///
/// The wire keeps everything in one flat space - the backpack is slots 23
/// upward inside container 0xFF, a worn bag is container 19 upward with its own
/// slots from zero - and the model keeps the two apart. False for a pair that
/// names neither, which is every bank and keyring slot: those have their own
/// paths and a swap should leave them alone rather than guess.
bool InventoryHandler::readWireSlot(uint8_t container, uint8_t slot,
                                    ItemDef& out) const {
    const auto& inv = owner_.inventoryRef();
    if (container == slots::kNoContainer) {
        const int index = static_cast<int>(slot) - slots::kBackpackFirst;
        if (index < 0 || index >= inv.getBackpackSize()) return false;
        out = inv.getBackpackSlot(index).item;
        return true;
    }
    const int bagIndex = static_cast<int>(container) - slots::kWornBagFirst;
    if (bagIndex < 0 || bagIndex >= Inventory::NUM_BAG_SLOTS) return false;
    if (static_cast<int>(slot) >= inv.getBagSize(bagIndex)) return false;
    out = inv.getBagSlot(bagIndex, static_cast<int>(slot)).item;
    return true;
}

bool InventoryHandler::writeWireSlot(uint8_t container, uint8_t slot,
                                     const ItemDef& item) {
    auto& inv = owner_.inventoryRef();
    if (container == slots::kNoContainer) {
        const int index = static_cast<int>(slot) - slots::kBackpackFirst;
        if (index < 0 || index >= inv.getBackpackSize()) return false;
        return inv.setBackpackSlot(index, item);
    }
    const int bagIndex = static_cast<int>(container) - slots::kWornBagFirst;
    if (bagIndex < 0 || bagIndex >= Inventory::NUM_BAG_SLOTS) return false;
    if (static_cast<int>(slot) >= inv.getBagSize(bagIndex)) return false;
    return inv.setBagSlot(bagIndex, static_cast<int>(slot), item);
}

void InventoryHandler::swapContainerItems(uint8_t srcBag, uint8_t srcSlot,
                                          uint8_t dstBag, uint8_t dstSlot,
                                          bool applyLocally, bool confirmed) {
    if (!owner_.getSocket() || !owner_.getSocket()->isConnected()) return;

    // Dropping something onto the character asks the same question as equipping
    // it, and under the same name. 0x006df890 / SwapItems looks at whichever
    // side of the exchange is *not* on the character - the item being carried -
    // and asks two things of its record: that the bond type cached at +0x178 be
    // 2, bind when equipped, and that 0x006dc3f0 say it is not already bound.
    // When both hold it parks the pair of positions in the pending-equip queue
    // and fires EQUIP_BIND_CONFIRM (0x10f) with the queue's index, and puts
    // nothing on the wire.
    //
    // "On the character" is a slot of the player's own below 0x17 - the 19
    // equipment slots and the 4 bag-bar slots - or a bank bag slot, 0x43..0x49,
    // and the client tests both sides: an equipped piece dragged onto a bag slot
    // holding a bind-on-equip item equips that item just as surely as the other
    // way round, and asks about it. Both on the character, or neither, asks
    // nothing.
    const bool srcWorn = slots::isCharacterPosition(srcBag, srcSlot);
    const bool dstWorn = slots::isCharacterPosition(dstBag, dstSlot);
    if (!confirmed && srcWorn != dstWorn) {
        ItemDef carried;
        const bool read = dstWorn ? readWireSlot(srcBag, srcSlot, carried) : readWireSlot(dstBag, dstSlot, carried);
        if (read && carried.wouldBindOnEquip() && usableForBindPrompt(owner_, carried.itemId)) {
            // The client parks either verb's move in the one queue.
            parkPendingMove({.swap = PendingSwap{.active = true, .fromBag = srcBag, .fromSlot = srcSlot,
                                                 .toBag = dstBag, .toSlot = dstSlot,
                                                 .applyLocally = applyLocally}},
                            "EQUIP_BIND_CONFIRM");
            return;
        }
    }

    LOG_INFO("swapContainerItems: src(bag=", (int)srcBag, " slot=", (int)srcSlot,
             ") -> dst(bag=", (int)dstBag, " slot=", (int)dstSlot, ")");
    auto packet = SwapItemPacket::buildFor(dstBag, dstSlot, srcBag, srcSlot);
    owner_.getSocket()->send(packet);

    // Moved here as well as sent, which swapBagSlots directly below has always
    // done and this never did. Nothing else moved the item: the bags redrew
    // only if the server's answer happened to change a field the update path
    // watches, and a swap between two slots of one bag changes none of the
    // item's own fields - it changes which slot holds which guid.
    //
    // So an item dragged across a bag stayed where it was drawn until
    // something unrelated forced a rebuild.
    //
    // Both sides are read before either is written, or a move into an
    // unreachable slot would empty the one it came from.
    //
    // Unless the caller has already moved it. A sort computes the whole
    // finished layout, writes it into the model in one go and then sends the
    // moves that get the server there - so applying each of those a second time
    // permutes a layout that was already final, and the bags came out shuffled
    // rather than sorted. That is the two halves of this file's history meeting:
    // the local move above was added for drag-and-drop, which had no other way
    // to move an item, and the sort has never needed it.
    if (!applyLocally) return;

    ItemDef from, to;
    if (readWireSlot(srcBag, srcSlot, from) && readWireSlot(dstBag, dstSlot, to)) {
        writeWireSlot(srcBag, srcSlot, to);
        writeWireSlot(dstBag, dstSlot, from);
        fireBagUpdates();
    }
}

void InventoryHandler::swapBagSlots(int srcBagIndex, int dstBagIndex) {
    if (srcBagIndex < 0 || srcBagIndex > 3 || dstBagIndex < 0 || dstBagIndex > 3) return;
    if (srcBagIndex == dstBagIndex) return;

    auto srcEquip = static_cast<game::EquipSlot>(static_cast<int>(game::EquipSlot::BAG1) + srcBagIndex);
    auto dstEquip = static_cast<game::EquipSlot>(static_cast<int>(game::EquipSlot::BAG1) + dstBagIndex);
    auto srcItem = owner_.inventoryRef().getEquipSlot(srcEquip).item;
    auto dstItem = owner_.inventoryRef().getEquipSlot(dstEquip).item;
    owner_.inventoryRef().setEquipSlot(srcEquip, dstItem);
    owner_.inventoryRef().setEquipSlot(dstEquip, srcItem);
    owner_.inventoryRef().swapBagContents(srcBagIndex, dstBagIndex);

    // A bag that moved takes its window with it: BAG_CLOSED for each slot
    // whose bag left comes from the slots' fields as the realm moves them
    // (applyInventoryFields, 0x005d9960), not from here.
    //
    // The bar itself, plus every frame that draws from a bag: the two have
    // exchanged contents whether or not either was open.
    fireBagUpdates();

    if (owner_.getSocket() && owner_.getSocket()->isConnected()) {
        uint8_t srcSlot = static_cast<uint8_t>(Inventory::FIRST_BAG_EQUIP_SLOT + srcBagIndex);
        uint8_t dstSlot = static_cast<uint8_t>(Inventory::FIRST_BAG_EQUIP_SLOT + dstBagIndex);
        LOG_INFO("swapBagSlots: bag ", srcBagIndex, " (slot ", (int)srcSlot,
                 ") <-> bag ", dstBagIndex, " (slot ", (int)dstSlot, ")");
        // The client chooses its verb by which sides are on the character.  Its
        // tail tests both sides' bag numbers and both sides' guids against the
        // player's own (0x6dfb5e..0x6dfb72) and only on the character-both-sides
        // path writes CMSG_SWAP_INV_ITEM (push $0x10d at 0x6dfb74) - the opcode
        // dword plus exactly two slot bytes.  A disassembly is worth having for
        // that one: the second byte looks missing in the decompile because it is
        // emitted by the *other* branch's leg, reached from `push %ecx` at
        // 0x6dfb90 by `jmp 0x6dfbf1`, which lands just past that leg's
        // `push %edx` at 0x6dfbf0 so the shared write at 0x6dfbf4 emits the
        // value already pushed.  A bag on either side takes the leg at 0x6dfbbc
        // instead: four bytes, bag slot bag slot, each bag number read back from
        // 0x006d29f0, which answers 0xff for a container that is not a bag.  Two
        // bag-bar slots are both the player's: CMSG_SWAP_INV_ITEM (buildFor).
        auto packet = SwapItemPacket::buildFor(255, dstSlot, 255, srcSlot);
        owner_.getSocket()->send(packet);
    }
}

void InventoryHandler::unequipToBackpack(EquipSlot equipSlot) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;

    int freeSlot = owner_.inventoryRef().findFreeBackpackSlot();
    if (freeSlot < 0) {
        owner_.raiseUiError("Cannot unequip: no free backpack slots.");
        return;
    }

    uint8_t srcBag = 0xFF;
    uint8_t srcSlot = static_cast<uint8_t>(equipSlot);
    uint8_t dstBag = 0xFF;
    uint8_t dstSlot = static_cast<uint8_t>(Inventory::NUM_EQUIP_SLOTS + freeSlot);

    LOG_INFO("UnequipToBackpack: equipSlot=", (int)srcSlot,
             " -> backpackIndex=", freeSlot, " (dstSlot=", (int)dstSlot, ")");

    auto packet = SwapItemPacket::buildFor(dstBag, dstSlot, srcBag, srcSlot);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::useItemById(uint32_t itemId, uint64_t unitTarget) {
    if (itemId == 0) return;
    LOG_DEBUG("useItemById: searching for itemId=", itemId);
    for (int i = 0; i < owner_.inventoryRef().getBackpackSize(); i++) {
        const auto& slot = owner_.inventoryRef().getBackpackSlot(i);
        if (!slot.empty() && slot.item.itemId == itemId) {
            LOG_DEBUG("useItemById: found itemId=", itemId, " at backpack slot ", i);
            useItemBySlot(i, false, unitTarget);
            return;
        }
    }
    for (int bag = 0; bag < owner_.inventoryRef().NUM_BAG_SLOTS; bag++) {
        int bagSize = owner_.inventoryRef().getBagSize(bag);
        for (int slot = 0; slot < bagSize; slot++) {
            const auto& bagSlot = owner_.inventoryRef().getBagSlot(bag, slot);
            if (!bagSlot.empty() && bagSlot.item.itemId == itemId) {
                LOG_DEBUG("useItemById: found itemId=", itemId, " in bag ", bag, " slot ", slot);
                useItemInBag(bag, slot, false, unitTarget);
                return;
            }
        }
    }
    // The keyring and the worn slots, which this searched neither of.
    //
    // A key lives nowhere else, so a macro or an action-bar slot naming one
    // could never find it. The worn slots are worse than an omission: /use
    // with an equipment slot number reads that slot's item id and hands it
    // straight to this, so the one call site written for equipped items was
    // the one that could not work at all.
    //
    // Last, so nothing that already resolved changes where it resolves to. A
    // trinket carried in a bag and a second one worn keep answering the bag.
    for (int i = 0; i < owner_.inventoryRef().getKeyringSize(); i++) {
        const auto& slot = owner_.inventoryRef().getKeyringSlot(i);
        if (!slot.empty() && slot.item.itemId == itemId) {
            LOG_DEBUG("useItemById: found itemId=", itemId, " in keyring slot ", i);
            useKeyringItem(i, false, unitTarget);
            return;
        }
    }
    for (int i = 0; i < Inventory::NUM_EQUIP_SLOTS; i++) {
        const auto& slot =
            owner_.inventoryRef().getEquipSlot(static_cast<EquipSlot>(i));
        if (!slot.empty() && slot.item.itemId == itemId) {
            LOG_DEBUG("useItemById: found itemId=", itemId, " equipped in slot ", i);
            useEquippedItem(i, false, unitTarget);
            return;
        }
    }
    LOG_WARNING("useItemById: itemId=", itemId,
                " not found in the bags, the keyring or the worn slots");
}

void InventoryHandler::handleListInventory(network::Packet& packet) {
    ListInventoryData data;
    data.canRepair = currentVendorItems_.canRepair;
    if (!ListInventoryParser::parse(packet, data)) return;
    // 0x00584500: tutorial 0x13 as the merchant's list opens.
    owner_.triggerTutorial(0x13);
    // MERCHANT_SHOW opens with the vendor (0x00584500), which first sets it
    // as the interaction object (0x0051fce0): the window open with the one
    // before closes (0x00512e60) - the merchant's own, MERCHANT_CLOSED, when
    // it is open with that vendor already - and only then is the list taken.
    owner_.setInteractionObject(data.vendorGuid);
    currentVendorItems_ = std::move(data);
    merchantWaits_.clear();

    // Detect repair capability from NPC flags (covers direct vendors without gossip).
    // UNIT_NPC_FLAG_REPAIR = 0x1000.
    if (!currentVendorItems_.canRepair && currentVendorItems_.vendorGuid != 0) {
        if (auto* unit = owner_.getUnitByGuid(currentVendorItems_.vendorGuid)) {
            if (unit->getNpcFlags() & NPC_FLAG_REPAIR) {
                currentVendorItems_.canRepair = true;
            }
        }
    }
    vendorWindowOpen_ = true;
    if (owner_.isGossipWindowOpen()) owner_.closeGossip();   // if 0x00512e60 has not already
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("MERCHANT_SHOW", {});

    // Auto-sell grey items
    if (autoSellGrey_ && currentVendorItems_.vendorGuid != 0 && owner_.getState() == WorldState::IN_WORLD && owner_.getSocket()) {
        int itemsSold = 0;
        uint32_t totalSellPrice = 0;
        for (int i = 0; i < owner_.inventoryRef().getBackpackSize(); ++i) {
            const auto& slot = owner_.inventoryRef().getBackpackSlot(i);
            if (slot.empty()) continue;
            uint32_t quality = 0;
            uint32_t sellPrice = slot.item.sellPrice;
            if (auto* info = owner_.getItemInfo(slot.item.itemId); info && info->valid) {
                quality = info->quality;
                if (sellPrice == 0) sellPrice = info->sellPrice;
            }
            if (quality == 0 && sellPrice > 0) {
                uint64_t itemGuid = owner_.backpackSlotGuidsRef()[i];
                if (itemGuid == 0) itemGuid = owner_.resolveOnlineItemGuid(slot.item.itemId);
                if (itemGuid != 0) {
                    const uint32_t count = sellCountForStack(slot.item.stackCount);
                    sellItem(currentVendorItems_.vendorGuid, itemGuid, count);
                    // Per unit, so the money reported matches the money paid.
                    totalSellPrice += sellPrice * count;
                    ++itemsSold;
                }
            }
        }
        for (int b = 0; b < owner_.inventoryRef().NUM_BAG_SLOTS; ++b) {
            int bagSize = owner_.inventoryRef().getBagSize(b);
            for (int s = 0; s < bagSize; ++s) {
                const auto& slot = owner_.inventoryRef().getBagSlot(b, s);
                if (slot.empty()) continue;
                uint32_t quality = 0;
                uint32_t sellPrice = slot.item.sellPrice;
                if (auto* info = owner_.getItemInfo(slot.item.itemId); info && info->valid) {
                    quality = info->quality;
                    if (sellPrice == 0) sellPrice = info->sellPrice;
                }
                if (quality == 0 && sellPrice > 0) {
                    uint64_t itemGuid = 0;
                    uint64_t bagGuid = owner_.equipSlotGuidsRef()[19 + b];
                    if (bagGuid != 0) {
                        auto cit = owner_.containerContentsRef().find(bagGuid);
                        if (cit != owner_.containerContentsRef().end() && s < static_cast<int>(cit->second.numSlots))
                            itemGuid = cit->second.slotGuids[s];
                    }
                    if (itemGuid == 0) itemGuid = owner_.resolveOnlineItemGuid(slot.item.itemId);
                    if (itemGuid != 0) {
                        const uint32_t count = sellCountForStack(slot.item.stackCount);
                        sellItem(currentVendorItems_.vendorGuid, itemGuid, count);
                        totalSellPrice += sellPrice * count;
                        ++itemsSold;
                    }
                }
            }
        }
        // Logged rather than said: auto-selling is this client's own, and the
        // real client has no line for it - "Auto-sold N grey items for X."
        // was English on any client.
        if (itemsSold > 0)
            LOG_INFO("Auto-sold ", itemsSold, " grey item(s) for ", totalSellPrice, " copper");
    }

    // Auto-repair
    if (autoRepair_ && currentVendorItems_.canRepair && currentVendorItems_.vendorGuid != 0) {
        bool anyDamaged = false;
        for (int i = 0; i < Inventory::NUM_EQUIP_SLOTS; ++i) {
            const auto& slot = owner_.inventoryRef().getEquipSlot(static_cast<EquipSlot>(i));
            if (!slot.empty() && slot.item.maxDurability > 0
                    && slot.item.curDurability < slot.item.maxDurability) {
                anyDamaged = true;
                break;
            }
        }
        if (anyDamaged) {
            // Without a line, as auto-selling: "Auto-repair triggered." was
            // this client's own English, and the real client has no such
            // feature to announce.
            repairAll(currentVendorItems_.vendorGuid, false);
        }
    }
}

// ============================================================
// Trainer
// ============================================================

void InventoryHandler::handleTrainerList(network::Packet& packet) {
    const bool isClassic = isClassicLikeExpansion();
    const uint64_t trainerBefore = trainerWindowOpen_ ? currentTrainerList_.trainerGuid : 0;
    TrainerListData list;
    if (!TrainerListParser::parse(packet, list, isClassic)) return;
    // 0x006d12c0 reads the whole list, then shows it only for the trainer
    // CMSG_TRAINER_LIST asked (0x00c9ead8) or the unit whose gossip is held
    // (0x00c016f0) - a gossip option's answer; any other list is dropped.
    const auto* quests = owner_.getQuestHandler();
    if (list.trainerGuid != trainerAsked_ && (!quests || list.trainerGuid != quests->gossipUnit())) {
        LOG_INFO("Trainer list for 0x", std::hex, list.trainerGuid, std::dec,
                 " neither asked nor in gossip - dropped");
        return;
    }
    currentTrainerList_ = std::move(list);
    currentTrainerList_.serial = ++trainerListSerial_;
    // 0x00596450 keeps the greeting through the quest text parser (0x00579590)
    // for the active player, so "$gHexenmeister:Hexenmeisterin;" reaches
    // GetTrainerGreetingText as the word for this character.
    currentTrainerList_.greeting = resolveTextTokens(currentTrainerList_.greeting, owner_);
    trainerWindowOpen_ = true;
    // 0x005940e0: a trainer other than the one open sets the interaction
    // object, unless it is the player itself.
    if (go_interaction::windowSetsInteraction(currentTrainerList_.trainerGuid, trainerBefore,
                                              owner_.getPlayerGuid())) {
        owner_.setInteractionObject(currentTrainerList_.trainerGuid, go_interaction::Window::Trainer);
    }
    if (owner_.isGossipWindowOpen()) owner_.closeGossip();   // if 0x00512e60 has not already
    // What the list is built from, before TRAINER_SHOW: the client builds it
    // (0x00596450) and raises the event at the end.
    owner_.loadSpellNameCache();
    owner_.loadSkillLineDbc();
    owner_.loadSkillLineAbilityDbc();
    categorizeTrainerSpells();
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("TRAINER_SHOW", {});

    // At WARNING, and broken down by the three states the panel filters on,
    // because a trainer showing no rows looks the same whether it sent none,
    // sent only things this character already knows, or the filter hid what it
    // did send - and which of those it was decides whether anything is wrong.
    // The states are the ones on the wire; the panel promotes a spell to known
    // the moment the spell handler has it, so its own count can be higher.
    size_t available = 0, unavailable = 0, known = 0;
    for (const auto& sp : currentTrainerList_.spells) {
        if (sp.state == 0)      ++available;
        else if (sp.state == 2) ++known;
        else                    ++unavailable;
    }
    LOG_WARNING("Trainer list: ", currentTrainerList_.spells.size(), " spells - ",
                available, " available, ", unavailable, " unavailable, ",
                known, " already known");
}

void InventoryHandler::trainSpell(uint32_t spellId) {
    LOG_INFO("Trainer purchase requested: spellId=", spellId,
             " state=", (int)owner_.getState(),
             " socket=", (owner_.getSocket() ? "yes" : "no"));
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) {
        LOG_WARNING("trainSpell: Not in world or no socket connection");
        return;
    }

    uint32_t spellCost = 0;
    for (const auto& spell : currentTrainerList_.spells) {
        if (spell.spellId == spellId) {
            spellCost = spell.spellCost;
            break;
        }
    }
    LOG_INFO("Player money: ", owner_.playerMoneyCopperRef(), " copper, spell cost: ", spellCost, " copper");

    LOG_INFO("Sending CMSG_TRAINER_BUY_SPELL: guid=", currentTrainerList_.trainerGuid,
             " spellId=", spellId);
    auto packet = TrainerBuySpellPacket::build(
        currentTrainerList_.trainerGuid,
        spellId);
    owner_.getSocket()->send(packet);
    LOG_INFO("CMSG_TRAINER_BUY_SPELL sent");
}

void InventoryHandler::askTrainer(uint64_t guid) {
    trainerAsked_ = guid;
    if (trainerWindowOpen_) closeTrainer();
}

void InventoryHandler::closeTrainer() {
    // 0x005940e0(0) does nothing while no trainer is held (its guid already
    // 0): CloseTrainer from the frame's OnHide after TRAINER_CLOSED hid it
    // raised a second TRAINER_CLOSED here.
    if (!trainerWindowOpen_) return;
    trainerWindowOpen_ = false;
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("TRAINER_CLOSED", {});
    // 0x00594370 -> 0x005940e0(0): the guid and the list sizes go
    // (0xc0e490/94, 0xc0e4a0/a4); the trainer's type 0xc0e498 (written only
    // on open), its greeting 0xc0dc90 and the shown count 0xc0e4a8 stay
    // until the world is left (T471).
    TrainerListData kept;
    kept.trainerType = currentTrainerList_.trainerType;
    kept.greeting = std::move(currentTrainerList_.greeting);
    currentTrainerList_ = std::move(kept);
    trainerTabs_.clear();
}

void InventoryHandler::forgetTrainer() {
    // 0x00593cc0: guid, type, sizes and the greeting buffer.
    trainerWindowOpen_ = false;
    currentTrainerList_ = TrainerListData{};
    trainerTabs_.clear();
    trainerShownKept_ = 0;
}

void InventoryHandler::categorizeTrainerSpells() {
    trainerTabs_.clear();

    static constexpr uint32_t SKILLLINE_CATEGORY_CLASS = 7;

    std::map<uint32_t, std::vector<const TrainerSpell*>> specialtySpells;
    std::vector<const TrainerSpell*> generalSpells;

    for (const auto& spell : currentTrainerList_.spells) {
        auto slIt = owner_.spellToSkillLineRef().find(spell.spellId);
        if (slIt != owner_.spellToSkillLineRef().end()) {
            uint32_t skillLineId = slIt->second;
            auto catIt = owner_.skillLineCategoriesRef().find(skillLineId);
            if (catIt != owner_.skillLineCategoriesRef().end() && catIt->second == SKILLLINE_CATEGORY_CLASS) {
                specialtySpells[skillLineId].push_back(&spell);
                continue;
            }
        }
        generalSpells.push_back(&spell);
    }

    auto byName = [this](const TrainerSpell* a, const TrainerSpell* b) {
        return owner_.getSpellName(a->spellId) < owner_.getSpellName(b->spellId);
    };

    std::vector<std::pair<std::string, std::vector<const TrainerSpell*>>> named;
    for (auto& [skillLineId, spells] : specialtySpells) {
        auto nameIt = owner_.skillLineNamesRef().find(skillLineId);
        std::string tabName = (nameIt != owner_.skillLineNamesRef().end()) ? nameIt->second : "Specialty";
        std::sort(spells.begin(), spells.end(), byName);
        named.emplace_back(std::move(tabName), std::move(spells));
    }
    std::sort(named.begin(), named.end(),
        [](const auto& a, const auto& b) { return a.first < b.first; });

    for (auto& [name, spells] : named) {
        trainerTabs_.push_back({.name = std::move(name), .spells = std::move(spells)});
    }

    if (!generalSpells.empty()) {
        std::sort(generalSpells.begin(), generalSpells.end(), byName);
        trainerTabs_.push_back({.name = "General", .spells = std::move(generalSpells)});
    }

    LOG_INFO("Trainer: Categorized into ", trainerTabs_.size(), " tabs");
}

// ============================================================
// Item socketing
// ============================================================

void InventoryHandler::openSocketing(uint64_t itemGuid) {
    if (itemGuid == 0) return;
    socketSession_ = SocketSession{};

    // 0x005c4680(item): the window takes the item's record from the cache
    // (0x0067ca30 with no callback - nothing is asked for). An item the
    // client does not hold, or whose record it has not got, opens nothing:
    // SOCKET_INFO_CLOSE (0x1e0) instead of SOCKET_INFO_UPDATE (0x1df).
    const auto& online = owner_.onlineItemsRef();
    auto it = online.find(itemGuid);
    const ItemQueryResponseData* record = it != online.end() ? owner_.getItemInfo(it->second.entry) : nullptr;
    if (!record || !record->valid) {
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("SOCKET_INFO_CLOSE", {});
        return;
    }
    socketSession_.open = true;
    socketSession_.itemGuid = itemGuid;
    socketSession_.itemId = it->second.entry;

    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("SOCKET_INFO_UPDATE", {});
}

void InventoryHandler::closeSocketing() {
    // 0x005c4680(0, 0) - from CloseSocketInfo (0x005c49c0) and the world's
    // end (0x005c4ee0): the item and its gems let go and SOCKET_INFO_CLOSE
    // (0x1e0), with a window open or not.
    socketSession_ = SocketSession{};
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("SOCKET_INFO_CLOSE", {});
}

bool InventoryHandler::setSocketGem(int index, uint64_t gemGuid, uint32_t gemItemId) {
    if (!socketSession_.open || index < 0 || index > 2) return false;

    // The server drops the whole request when two sockets name one guid, so a
    // gem already placed cannot be placed again - it moves instead.
    if (gemGuid != 0) {
        for (int i = 0; i < 3; ++i) {
            if (i != index && socketSession_.newGemGuid[i] == gemGuid) {
                socketSession_.newGemGuid[i] = 0;
                socketSession_.newGemItemId[i] = 0;
            }
        }
    }
    socketSession_.newGemGuid[index] = gemGuid;
    socketSession_.newGemItemId[index] = gemItemId;

    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("SOCKET_INFO_UPDATE", {});
    return true;
}

// AcceptSockets (0x005c5460 -> 0x005c4ff0): CMSG_SOCKET_GEMS with the item
// and the three placed gems when one is placed, and nothing else. The placed
// gems stay until their objects go (0x005c4f40, socketObjectGone) - the realm
// destroys the gems it took; the item's new enchantment fields redraw the
// window (0x005c4ef0). Clearing them here at once showed a refused socketing
// as an empty socket.
void InventoryHandler::acceptSockets() {
    if (!socketSession_.open || socketSession_.itemGuid == 0) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;

    const bool anyPending = socketSession_.newGemGuid[0] || socketSession_.newGemGuid[1] ||
                            socketSession_.newGemGuid[2];
    if (!anyPending) return;

    auto packet = SocketGemsPacket::build(socketSession_.itemGuid, socketSession_.newGemGuid);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::socketObjectGone(uint64_t guid) {
    if (!socketSession_.open || guid == 0) return;
    if (guid == socketSession_.itemGuid) {
        closeSocketing();   // 0x005c4680(0,0): SOCKET_INFO_CLOSE
        return;
    }
    for (size_t i = 0; i < 3; ++i) {
        if (socketSession_.newGemGuid[i] != guid) continue;
        socketSession_.newGemGuid[i] = 0;
        socketSession_.newGemItemId[i] = 0;
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("SOCKET_INFO_UPDATE", {});
        break;
    }
}

// 0x006e6330 case 0x50b reads the guid and four u32 and calls 0x007081b0 on the
// item: each id that is not zero is written into the item's descriptor at
// +0x58/+0x64/+0x70/+0x7c (enchantment slots 2-5: the three sockets and the
// bonus), then 0x00707f50 redraws what shows the item - the bags, the character
// sheet, the socketing window (0x005c4ef0). The realm's field update with the
// same ids comes later and then changes nothing.
void InventoryHandler::socketGemsResult(uint64_t itemGuid, const std::array<uint32_t, 4>& enchantIds) {
    auto& items = owner_.onlineItemsRef();
    const auto it = items.find(itemGuid);
    if (it == items.end()) return;
    const uint16_t stackField = fieldIndex(UF::ITEM_FIELD_STACK_COUNT);
    const auto entity = owner_.getEntityManager().getEntity(itemGuid);
    for (size_t i = 0; i < enchantIds.size(); ++i) {
        const uint32_t id = enchantIds[i];
        if (id == 0) continue;
        const size_t slot = 2 + i;
        it->second.enchantIds[slot] = id;
        if (i < it->second.socketEnchantIds.size()) it->second.socketEnchantIds[i] = id;
        if (entity && stackField != 0xFFFF)
            entity->setField(static_cast<uint16_t>(stackField + 8u + 3u * slot), id);
    }
    owner_.rebuildOnlineInventory();
    announceItemChanged(itemGuid);
    if (socketSession_.open && socketSession_.itemGuid == itemGuid && owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("SOCKET_INFO_UPDATE", {});
}

// ============================================================
// Mail
// ============================================================

void InventoryHandler::openMailbox(uint64_t guid) {
    // MAIL_SHOW opens with the mailbox (0x0056da60), set as the interaction
    // object before the window takes it (0x0051fce0): one open with that
    // mailbox already closes first (MAIL_CLOSED).
    owner_.setInteractionObject(guid);
    mailboxGuid_ = guid;
    mailboxOpen_ = true;
    // The time to the next letter is left alone (0x0056da60 does not touch
    // it): the envelope goes when the last unread letter is read.
    selectedMailIndex_ = -1;
    showMailCompose_ = false;
    // 0x0056d4d0(1) before MAIL_SHOW: the letter emptied - items, money, COD -
    // and SEND_MAIL_MONEY_CHANGED, SEND_MAIL_COD_CHANGED, MAIL_SEND_SUCCESS.
    clearSendMail(true);
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("MAIL_SHOW", {});
    selectDefaultStationery();
    // No list asked for here (T493): 0x0056da60 sends nothing, and the
    // interface's MAIL_SHOW handler asks through CheckInbox (0x0056e440).
}

void InventoryHandler::selectDefaultStationery() {
    // The paper a letter is written on, chosen the way it arrives already in
    // the frame.
    //
    // SendMailFrame_CanSend counts three things before it enables the Send
    // button, and one is that a stationery has been chosen. Nothing chooses one
    // when the frame opens: SendMailFrame_Reset is the only thing in the whole
    // interface that does, and it runs after a letter has been sent
    // successfully. So the first letter of a session could never be sent - the
    // button was disabled before it was ever pressed, which is exactly what the
    // input log shows and what "mail not being sent" turned out to be.
    //
    // The click is the interface's own - SendMailFrame_Reset ends with it - and
    // it goes through SelectStationery, so the id it lands on is recorded by the
    // binding and this side does not have to know which paper that was.
    owner_.runInterfaceCommand(
        "if StationeryPopupFrame and not StationeryPopupFrame.selectedIndex then "
        "StationeryPopupButton_OnClick(nil, 1) end");
}

bool InventoryHandler::loadStationeryRows() const {
    if (stationeryRowsLoaded_) return true;
    auto* am = owner_.services().assetManager;
    if (!am || !am->isInitialized()) return false;
    auto dbc = am->loadDBCOptional("Stationery.dbc");
    // ID, ItemID, art name (a string column), flags. The flags are an int: read
    // as a string offset they hand back whatever the previous column's name
    // happens to start with at that number.
    if (!dbc || !dbc->isLoaded() || dbc->getFieldCount() < 4) return false;
    stationeryRows_.clear();
    for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) {
        StationeryRow row;
        row.id = dbc->getUInt32(r, 0);
        row.itemId = dbc->getUInt32(r, 1);
        row.texture = dbc->getString(r, 2);
        row.freebie = (dbc->getUInt32(r, 3) & 1u) != 0u;
        stationeryRows_.push_back(std::move(row));
    }
    stationeryRowsLoaded_ = true;
    return true;
}

const std::vector<StationeryOption>& InventoryHandler::stationeryOptions() {
    stationeryOptions_.clear();
    if (!loadStationeryRows()) return stationeryOptions_;

    for (const StationeryRow& row : stationeryRows_) {
        StationeryOption o;
        o.id = row.id;
        o.itemId = row.itemId;
        o.texture = row.texture;
        o.owned = o.itemId != 0 && owner_.getInventory().countItem(o.itemId) > 0;
        if (!row.freebie && !o.owned) continue;

        // The row is labelled with the item's own name and priced with what a
        // vendor asks for it. The client asks for that template the way a
        // tooltip miss does - a paper the player has never seen is named for
        // the first time in this popup, so the query usually has to be sent.
        const auto* info = o.itemId ? owner_.getItemInfo(o.itemId) : nullptr;
        if (!info) {
            // Once: the bindings read this list several times a frame while the
            // popup is drawn, and the answer is already on its way.
            if (o.itemId && stationeryItemsQueried_.insert(o.itemId).second)
                owner_.queryItemInfo(o.itemId, 0);
        } else {
            o.name = info->name;
            // A paper already in the bags is drawn with no price at all: the
            // client reads the price off the item record only when both its
            // counts of that item are zero (0x0056df80).
            o.hasCost = !o.owned;
            o.cost = info->buyPrice;
        }
        stationeryOptions_.push_back(std::move(o));
    }

    // The client's order (0x0056dd00): papers already in the bags ahead of
    // those merely offered, then by the item's name. Ahead of both it puts the
    // rows that have art, which here is all seven - so that half of the
    // comparison has nothing to order and is not restated.
    std::stable_sort(stationeryOptions_.begin(), stationeryOptions_.end(),
                     [](const StationeryOption& a, const StationeryOption& b) {
        if (a.owned != b.owned) return a.owned;
        return a.name < b.name;
    });
    return stationeryOptions_;
}

void InventoryHandler::selectStationery(uint32_t index) {
    const auto& options = stationeryOptions();
    selectedStationery_ = (index >= 1 && index <= options.size()) ? options[index - 1].id : 0;
}

std::optional<std::string> InventoryHandler::stationeryArt(uint32_t id) const {
    if (id == 0) return std::nullopt;
    if (!loadStationeryRows()) return std::nullopt;
    for (const StationeryRow& row : stationeryRows_) {
        if (row.id == id) return row.texture;
    }
    return std::nullopt;
}

void InventoryHandler::closeMailbox() {
    // 0x00571730(0), and CloseMail (0x00571a40) inline: the letter is
    // emptied quietly (0x0056d4d0(0)) every time, but MAIL_CLOSED and the
    // held-over look for mail only with a mailbox held (0xbeb030) - the
    // frame's OnHide CloseMail after the event says nothing more.
    const bool held = mailboxGuid_ != 0;
    mailboxOpen_ = false;
    mailboxGuid_ = 0;
    mailAutoLootId_ = 0;   // 0x00571730
    showMailCompose_ = false;
    // The client's MailInfo reset clears the chosen paper with the rest of the
    // mail store (0x00571530 zeroes the count, the choice and the draft money
    // together), so the next letter starts with no paper picked.
    selectedStationery_ = 0;
    selectedPackage_ = 0;
    // A paper's item that never answered is asked for again at the next mailbox.
    stationeryItemsQueried_.clear();
    clearMailAttachments();
    sendMailMoney_ = 0;
    sendMailCOD_ = 0;
    mailSendPending_ = false;
    inboxCheckPending_ = false;
    if (!held) return;
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("MAIL_CLOSED", {});
    // A look for mail held over while it was open goes out now, with nothing
    // known until the answer (0x00571730 -> 0x0056ff70).
    if (mailCheckOnClose_) {
        mailCheckOnClose_ = false;
        queryNextMailTime();
    }
}

void InventoryHandler::forgetMailbox() {
    // The letters read from the mailbox are freed with the world
    // (0x00406510 -> 0x00529160 -> 0x00571630).
    mailInbox_.clear();
    selectedMailIndex_ = -1;
    mailTotalCount_ = 0;
    inboxCheckPending_ = false;
}

void InventoryHandler::checkForMail(float delay) {
    if (mailboxOpen_) {
        mailCheckOnClose_ = true;
        return;
    }
    // 0x005704d0: ask, then a zero delay is mail there now; any other delay
    // replaces the countdown unless one already runs out sooner.
    mailCheckOnClose_ = false;
    queryNextMailTime();
    if (std::fabs(delay) >= kMailTimeEpsilon) {
        if (!(nextMailTime_ >= 0.0f && nextMailTime_ <= delay)) nextMailTime_ = delay;
        return;
    }
    nextMailTime_ = 0.0f;
    nextMailTimeChanged();
}

void InventoryHandler::queryNextMailTime() {
    if (owner_.isInWorld() && owner_.getSocket()) {
        network::Packet query(wireOpcode(Opcode::MSG_QUERY_NEXT_MAIL_TIME));
        owner_.getSocket()->send(query);
    }
    nextMailTime_ = -1.0f;
}

void InventoryHandler::queryNextMailTimeAtEntry() {
    pendingMail_.fill(PendingMail{});
    queryNextMailTime();
}

void InventoryHandler::nextMailTimeChanged() {
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("UPDATE_PENDING_MAIL", {});
}

void InventoryHandler::tickPendingMail(float deltaTime) {
    // 0x0056ded0: every listed letter and the next-letter time run down to
    // zero, and each one reaching it says so.
    bool changed = false;
    for (auto& p : pendingMail_) {
        if (p.empty() || !(p.delay > 0.0f)) continue;
        p.delay = std::max(0.0f, p.delay - deltaTime);
        if (std::fabs(p.delay) < kMailTimeEpsilon) changed = true;
    }
    if (changed) nextMailTimeChanged();
    if (nextMailTime_ > 0.0f) {
        nextMailTime_ = std::max(0.0f, nextMailTime_ - deltaTime);
        if (std::fabs(nextMailTime_) < kMailTimeEpsilon) nextMailTimeChanged();
    }
}

void InventoryHandler::dropReadPendingSenders() {
    // 0x0056de00: a listed sender stays while an unread letter of theirs is
    // in the inbox - matched by the player's guid, or by the creature or
    // object entry.
    bool dropped = false;
    for (auto& p : pendingMail_) {
        if (p.senderGuid == 0 && p.senderEntry == 0) continue;
        bool unread = false;
        for (const auto& mail : mailInbox_) {
            if (mail.read) continue;
            if ((p.senderGuid != 0 && p.senderGuid == mail.senderGuid) ||
                (p.senderEntry != 0 && p.senderEntry == mail.senderEntry)) {
                unread = true;
                break;
            }
        }
        if (!unread) { p = PendingMail{}; dropped = true; }
    }
    if (dropped && owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("UPDATE_PENDING_MAIL", {});
}

void InventoryHandler::checkInbox() {
    // 0x0056e440: only at a mailbox and with no list already asked for.
    if (inboxCheckPending_ || mailboxGuid_ == 0 || !mailboxOpen_) return;
    const auto now = std::chrono::steady_clock::now();
    if (inboxCheckAllowedAt_ != std::chrono::steady_clock::time_point{} && now < inboxCheckAllowedAt_) {
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("MAIL_INBOX_UPDATE", {});
        return;
    }
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    inboxCheckAllowedAt_ = now + std::chrono::seconds(60);
    inboxCheckPending_ = true;
    owner_.getSocket()->send(GetMailListPacket::build(mailboxGuid_));
}

void InventoryHandler::refreshMailList() {
    if (!mailboxOpen_ || mailboxGuid_ == 0) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GetMailListPacket::build(mailboxGuid_);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::refuseSend(const std::string& reason, const char* logLine) {
    // The compose frame disables its Send button the moment it is pressed and
    // re-enables it only when it hears how the send went. A refusal on this
    // side used to return without a word, so the button stayed disabled - one
    // silent refusal and no letter could be sent for the rest of the session,
    // whatever was wrong the first time.
    //
    // The reason goes to the log and nowhere else: SendMail (0x00570910)
    // refuses these without a word, and they were English in chat.
    // No event either: 0x00570910 raises nothing for a letter it does not
    // send (MAIL_FAILED is the realm's answer only, 0x005717b0).
    LOG_WARNING("sendMail: ", logLine, " (", reason, ")");
}

void InventoryHandler::sendMail(const std::string& recipient, const std::string& subject,
                                const std::string& body, uint64_t money, uint64_t cod) {
    if (owner_.getState() != WorldState::IN_WORLD) {
        refuseSend("Cannot send mail right now.", "not in world");
        return;
    }
    if (!owner_.getSocket()) {
        refuseSend("Cannot send mail: not connected.", "no socket");
        return;
    }
    if (mailboxGuid_ == 0) {
        refuseSend("You are not at a mailbox.", "mailboxGuid_ is 0 (mailbox closed?)");
        return;
    }
    // 0x00570910: nothing while a mail request is out or a letter is
    // waiting for its answer, and nothing without a recipient, a subject and
    // a paper - all without a word.
    if (mailBusy() || mailSendPending_) {
        LOG_WARNING("sendMail: a mail request is still unanswered");
        return;
    }
    if (recipient.empty() || subject.empty() || selectedStationery_ == 0) {
        LOG_WARNING("sendMail: no recipient, subject or paper");
        return;
    }
    // Collect attached item GUIDs. An attachment the player no longer owns
    // is said as the inventory's 'item not found', its row dropped and the
    // compose frame told (0x00753bb0(0x17), 0x0056d8a0, 0x196).
    std::vector<uint64_t> itemGuids;
    for (auto& att : mailAttachments_) {
        if (!att.occupied()) continue;
        if (owner_.onlineItemsRef().find(att.itemGuid) == owner_.onlineItemsRef().end()) {
            if (const GameErrorText err = inventoryChangeError(23); err.key) {
                owner_.addUIError(uiText(err.key, err.enUS));
                owner_.playGameErrorSound(err.key);
            }
            att = MailAttachSlot{};
            notifyMailComposeChanged();
            return;
        }
        itemGuids.push_back(att.itemGuid);
    }
    // Money and COD together, or COD without an item, are not sent.
    if (money != 0 && cod != 0) return;
    if (money == 0 && cod != 0 && itemGuids.empty()) return;
    const int sendable = maxSendableMailAttachments();
    if (static_cast<int>(itemGuids.size()) > sendable) {
        // Should be unreachable now that attaching is capped, but dropping
        // attachments without saying so is how this went unnoticed.
        LOG_ERROR("sendMail: ", itemGuids.size(), " attachments but this expansion's "
                  "packet carries ", sendable, " - refusing to send and lose the rest");
        refuseSend("This realm's mail carries one item per letter.", "too many attachments");
        return;
    }
    auto packet = owner_.getPacketParsers()->buildSendMail(mailboxGuid_, recipient, subject, body,
                                                           money, cod, selectedStationery_, itemGuids,
                                                           selectedPackage_);
    LOG_INFO("sendMail: to='", recipient, "' subject='", subject, "' money=", money,
             " attachments=", itemGuids.size(), " stationery=", selectedStationery_,
             " mailboxGuid=", mailboxGuid_);
    owner_.getSocket()->send(packet);
    // The letter stays as it is until the realm answers (0x005717b0 clears it
    // on success only, 0x0056d4d0); a refused letter keeps its money and items.
    mailSendPending_ = true;
    mailTakePending_ = true;
}

int InventoryHandler::maxSendableMailAttachments() {
    // Vanilla's packet has one uint64 item GUID where TBC and later have a
    // count followed by an array.
    return isClassicLikeExpansion() ? 1 : MAIL_MAX_ATTACHMENTS;
}

/// Warn when an attached item still has a refund window, which posting it ends.
///
/// 0x0056fff0 after the write: the item's refund record (+0x3d4) as
/// SMSG_ITEM_REFUND_INFO_RESPONSE left it - asked for when a refundable item's
/// object was made (0x0070aa40 -> 0x007089e0), never here - inside its two
/// hours of played time, and no enchant on the item (0x00708ac0).
///
/// The interface answers with RespondMailLockSendItem(slot, keep).
void InventoryHandler::noteMailAttachRefundable(int attachIndex) {
    if (attachIndex < 0 || attachIndex >= maxSendableMailAttachments()) return;
    const auto& att = mailAttachments_[static_cast<size_t>(attachIndex)];
    if (!att.occupied()) return;
    if (!owner_.getItemRefundInfo(att.itemGuid)) return;      // no record: nothing asked
    if (owner_.itemRefundLeft(att.itemGuid) == 0) return;     // window is over
    if (owner_.itemCarriesEnchant(att.itemGuid)) return;      // 0x00708ac0
    if (!owner_.addonEventCallbackRef()) return;
    const auto* info = owner_.getItemInfo(att.item.itemId);
    // The attachment is an item this client has fields for, so its link is the
    // instance link - and the property in the numbers is the same one the words
    // carry, which is how 0x0061e290 feeds its position-seven value to
    // 0x00706d70 rather than letting the two disagree.
    const game::ItemLinkInstance inst = owner_.itemLinkInstance(att.itemGuid);
    std::string linkName = owner_.itemNameWithProperty(
        info ? info->name : att.item.name, inst.randomPropertyId);
    mailLockAsked_ = true;   // 0x0056fff0 sets 0x00beb1b8 with the event
    owner_.addonEventCallbackRef()(
        "MAIL_LOCK_SEND_ITEMS",
        {std::to_string(attachIndex + 1),
         info ? game::itemChatLink(att.item.itemId, info->quality, linkName, inst,
                                   owner_.getPlayerLevel())
              : att.item.name});
}

/// Which row of the letter an item lands in, then the write itself.
///
/// The rows are counted from zero here exactly as the client counts its own:
/// the verb that drops an item onto a particular square hands the row number
/// straight over, and the one that drops it anywhere hands -1.
bool InventoryHandler::attachAt(int attachIndex, uint64_t itemGuid, const game::ItemDef& item,
                                uint8_t srcBag, uint8_t srcSlot) {
    // 0x0056fff0's refusals, in its order: an item not known
    // (ERR_ITEM_NOT_FOUND); a bound one - ERR_MAIL_QUEST_ITEM for Bonding 4,
    // ERR_MAIL_BOUND_ITEM unless bound to the account (ItemFlags 0x8000000);
    // a conjured one (ItemFlags 0x2, ERR_MAIL_CONJURED_ITEM); one of limited
    // duration; one held to an area or map; a bag with something in it.
    {
        const auto* info = owner_.getItemInfo(owner_.getItemEntryByGuid(itemGuid));
        if (!info) info = owner_.getItemInfo(item.itemId);
        auto refuse = [&](const char* key, const char* enUS) {
            owner_.addUIError(interfaceString(key, enUS));
            return false;
        };
        // First of all, nothing goes on while the lock question waits
        // (0x00beb1b8): ERR_CLIENT_LOCKED_OUT, with its sound.
        if (mailLockAsked_) {
            owner_.playGameErrorSound("ERR_CLIENT_LOCKED_OUT");
            return refuse("ERR_CLIENT_LOCKED_OUT", "You can't do that right now.");
        }
        if (!info || !info->valid) return refuse("ERR_ITEM_NOT_FOUND", "Item not found.");
        // Bound: ITEM_FIELD_FLAGS 0x1 or a binding enchant (0x00708520).
        if (owner_.isItemSoulbound(itemGuid)) {
            if (info->bindType == 4) return refuse("ERR_MAIL_QUEST_ITEM", "You can't mail quest items.");
            if ((info->itemFlags & 0x8000000u) == 0)
                return refuse("ERR_MAIL_BOUND_ITEM", "You can't mail soulbound items.");
        }
        // The template's ItemFlags (the item's +0xd0 call): conjured 0x2;
        // of limited duration 0x10000, or with ITEM_FIELD_DURATION, or a
        // HolidayId (+0x1f0); held to an Area or a Map (0x00707460 /
        // 0x007074b0) is the conjured line too.
        if ((info->itemFlags & 0x2u) != 0) return refuse("ERR_MAIL_CONJURED_ITEM", "You can't mail conjured items.");
        if ((info->itemFlags & 0x10000u) != 0 || owner_.getItemDurationByGuid(itemGuid) != 0 || info->holidayId != 0)
            return refuse("ERR_MAIL_LIMITED_DURATION_ITEM", "You cannot mail an item with a limited duration.");
        if (info->limitArea != 0 || info->limitMap != 0)
            return refuse("ERR_MAIL_CONJURED_ITEM", "You can't mail conjured items.");
        if (const auto bag = owner_.containerContentsRef().find(itemGuid); bag != owner_.containerContentsRef().end()) {
            for (uint32_t i = 0; i < bag->second.numSlots && i < bag->second.slotGuids.size(); ++i)
                if (bag->second.slotGuids[i] != 0) return refuse("ERR_MAIL_BAG", "You can only mail empty bags.");
        }
    }
    const int limit = maxSendableMailAttachments();
    int row = attachIndex;
    if (row < 0) {
        row = 0;
        while (row < limit && mailAttachments_[static_cast<size_t>(row)].occupied()) ++row;
    }
    if (row >= limit) return false;   // that row is not one the letter has
    // One item cannot ride on a letter twice: writing a row clears any other
    // row holding the same item (0x0056d290 does the same walk before its own
    // write, and skips the row being written).
    for (int other = 0; other < limit; ++other) {
        if (other != row && mailAttachments_[static_cast<size_t>(other)].itemGuid == itemGuid)
            mailAttachments_[static_cast<size_t>(other)] = MailAttachSlot{};
    }
    auto& att = mailAttachments_[static_cast<size_t>(row)];
    att = MailAttachSlot{};
    att.itemGuid = itemGuid;
    att.item = item;
    att.srcBag = srcBag;
    att.srcSlot = srcSlot;
    noteMailAttachRefundable(row);
    notifyMailComposeChanged();
    return true;
}

bool InventoryHandler::attachItemFromBackpack(int backpackIndex, int attachIndex) {
    if (backpackIndex < 0 || backpackIndex >= owner_.inventoryRef().getBackpackSize()) return false;
    const auto& slot = owner_.inventoryRef().getBackpackSlot(backpackIndex);
    if (slot.empty()) return false;
    uint64_t itemGuid = owner_.backpackSlotGuidsRef()[backpackIndex];
    if (itemGuid == 0) return false;
    return attachAt(attachIndex, itemGuid, slot.item, 0xFF,
                    static_cast<uint8_t>(Inventory::NUM_EQUIP_SLOTS + backpackIndex));
}

bool InventoryHandler::attachItemFromBag(int bagIndex, int slotIndex, int attachIndex) {
    if (bagIndex < 0 || bagIndex >= owner_.inventoryRef().NUM_BAG_SLOTS) return false;
    if (slotIndex < 0 || slotIndex >= owner_.inventoryRef().getBagSize(bagIndex)) return false;
    const auto& slot = owner_.inventoryRef().getBagSlot(bagIndex, slotIndex);
    if (slot.empty()) return false;
    uint64_t bagGuid = owner_.equipSlotGuidsRef()[Inventory::FIRST_BAG_EQUIP_SLOT + bagIndex];
    if (bagGuid == 0) return false;
    auto it = owner_.containerContentsRef().find(bagGuid);
    if (it == owner_.containerContentsRef().end()) return false;
    if (slotIndex >= static_cast<int>(it->second.numSlots)) return false;
    uint64_t itemGuid = it->second.slotGuids[slotIndex];
    if (itemGuid == 0) return false;
    return attachAt(attachIndex, itemGuid, slot.item,
                    static_cast<uint8_t>(Inventory::FIRST_BAG_EQUIP_SLOT + bagIndex),
                    static_cast<uint8_t>(slotIndex));
}

/// Emptying one row of the letter.
///
/// An empty row answers false, because the client's click only clears a row it
/// found something in: it reads the row's item guid first and comes back having
/// done nothing when that is zero.
bool InventoryHandler::detachMailAttachment(int attachIndex) {
    if (attachIndex < 0 || attachIndex >= MAIL_MAX_ATTACHMENTS) return false;
    if (!mailAttachments_[static_cast<size_t>(attachIndex)].occupied()) return false;
    mailAttachments_[attachIndex] = MailAttachSlot{};
    notifyMailComposeChanged();
    return true;
}

void InventoryHandler::clearMailAttachments() {
    for (auto& a : mailAttachments_) a = MailAttachSlot{};
    mailLockAsked_ = false;   // 0x0056d4d0
    notifyMailComposeChanged();
}

void InventoryHandler::clearSendMail(bool announce) {
    for (auto& a : mailAttachments_) a = MailAttachSlot{};
    mailLockAsked_ = false;   // 0x0056d4d0
    sendMailMoney_ = 0;
    sendMailCOD_ = 0;
    mailSendPending_ = false;
    selectedStationery_ = 0;
    selectedPackage_ = 0;
    if (announce && owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("SEND_MAIL_MONEY_CHANGED", {});
        owner_.addonEventCallbackRef()("SEND_MAIL_COD_CHANGED", {});
        owner_.addonEventCallbackRef()("MAIL_SEND_SUCCESS", {});
    }
}

void InventoryHandler::notifyMailComposeChanged() {
    // The send frame recomputes its slots, its postage and its Send button from
    // this and from nothing else - there is no poll behind it.
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("MAIL_SEND_INFO_UPDATE", {});
    }
}

int InventoryHandler::getMailAttachmentCount() const {
    int count = 0;
    for (const auto& a : mailAttachments_)
        if (a.occupied()) ++count;
    return count;
}

void InventoryHandler::mailTakeMoney(uint32_t mailId) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || mailboxGuid_ == 0) return;
    auto packet = MailTakeMoneyPacket::build(mailboxGuid_, mailId);
    owner_.getSocket()->send(packet);
    mailTakePending_ = true;   // 0x0056edf0: DAT_00beb1e4
}

void InventoryHandler::mailTakeItem(uint32_t mailId, uint32_t itemGuidLow) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || mailboxGuid_ == 0) return;
    auto packet = MailTakeItemPacket::build(mailboxGuid_, mailId, itemGuidLow);
    owner_.getSocket()->send(packet);
    mailTakePending_ = true;   // 0x005711c0: DAT_00beb1e4
}

void InventoryHandler::autoLootMail(uint32_t mailId) {
    // 0x00571450: nothing while an earlier take is unanswered, or with no
    // mailbox open. 0x00570410: the money first, then the attachments.
    if (mailTakePending_ || mailboxGuid_ == 0) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    const auto it = std::find_if(mailInbox_.begin(), mailInbox_.end(),
        [mailId](const MailMessage& m) { return m.messageId == mailId; });
    if (it == mailInbox_.end()) return;
    if (it->money > 0) mailTakeMoney(mailId);
    autoLootNextAttachment(mailId);
}

void InventoryHandler::autoLootNextAttachment(uint32_t mailId) {
    // 0x00570270: with less money than the letter's COD, ERR_NOT_ENOUGH_MONEY
    // and nothing taken. Otherwise the first attachment there is, the take
    // marked as waiting for its answer, and the letter kept to go on with
    // when another attachment follows it.
    const auto it = std::find_if(mailInbox_.begin(), mailInbox_.end(),
        [mailId](const MailMessage& m) { return m.messageId == mailId; });
    if (it == mailInbox_.end()) return;
    if (owner_.getMoneyCopper() < it->cod) {
        owner_.addUIError(uiText("ERR_NOT_ENOUGH_MONEY", "You don't have enough money."));
        owner_.playGameErrorSound("ERR_NOT_ENOUGH_MONEY");
        return;
    }
    if (it->attachments.empty()) return;
    mailTakeItem(mailId, it->attachments.front().itemGuidLow);
    mailTakePending_ = true;
    if (it->attachments.size() > 1) mailAutoLootId_ = mailId;
}

void InventoryHandler::mailReturnToSender(uint32_t mailId) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || mailboxGuid_ == 0) return;
    // 0x0056f000: not while a request is out, not twice, only a player's
    // letter (type 0) holding money or an item, and never one already sent
    // back or COD-paid (flags 0x20a). Nothing is raised: OpenMail_ReturnMail
    // hides the letter itself.
    if (mailBusy() || mailDeleting_.count(mailId)) return;
    const auto it = std::find_if(mailInbox_.begin(), mailInbox_.end(),
        [mailId](const MailMessage& m) { return m.messageId == mailId; });
    if (it == mailInbox_.end()) return;
    if (it->messageType != 0 || (it->attachments.empty() && it->money == 0) || (it->flags & 0x20au) != 0) return;
    // With the letter's sender on WotLK, as ReturnInboxItem writes it.
    auto packet = MailReturnToSenderPacket::build(mailboxGuid_, mailId, it->senderGuid, !isPreWotlk());
    owner_.getSocket()->send(packet);
    mailDeleting_.insert(mailId);
    mailTakePending_ = true;
}

void InventoryHandler::mailDelete(uint32_t mailId) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || mailboxGuid_ == 0) return;
    // 0x0056f140: not while a request is out, not twice, and only a letter
    // sent back or COD-paid (flags 0x20a), not a player's, or one holding
    // neither money nor an item. Nothing is raised: OpenMail_Delete hides
    // the letter itself.
    if (mailBusy() || mailDeleting_.count(mailId)) return;
    const auto it = std::find_if(mailInbox_.begin(), mailInbox_.end(),
        [mailId](const MailMessage& m) { return m.messageId == mailId; });
    if (it == mailInbox_.end()) return;
    if ((it->flags & 0x20au) == 0 && it->messageType == 0 && (!it->attachments.empty() || it->money != 0)) return;
    auto packet = MailDeletePacket::build(mailboxGuid_, mailId, 0);
    owner_.getSocket()->send(packet);
    mailDeleting_.insert(mailId);
    mailTakePending_ = true;
}

void InventoryHandler::closeInboxItem(uint32_t mailId) {
    const auto it = std::find_if(mailInbox_.begin(), mailInbox_.end(),
                                 [mailId](const MailMessage& m) { return m.messageId == mailId; });
    if (it == mailInbox_.end() || !owner_.addonEventCallbackRef()) return;
    owner_.addonEventCallbackRef()("CLOSE_INBOX_ITEM", {std::to_string(std::distance(mailInbox_.begin(), it) + 1)});
}

void InventoryHandler::deleteMailIfEmptied(const MailMessage& mail, uint32_t reason) {
    const bool goes = mail.messageType == 2 || (mail.flags & 0x8u) != 0 || (mail.body.empty() && mail.mailTemplateId == 0);
    if (!goes || mail.money != 0 || !mail.attachments.empty() || mailDeleting_.count(mail.messageId)) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || mailboxGuid_ == 0) return;
    owner_.getSocket()->send(MailDeletePacket::build(mailboxGuid_, mail.messageId, reason));
    mailDeleting_.insert(mail.messageId);
    closeInboxItem(mail.messageId);
}

void InventoryHandler::mailMarkAsRead(uint32_t mailId) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || mailboxGuid_ == 0) return;
    // 0x0056fe30: only a listed letter not read yet - CMSG_MAIL_MARK_AS_READ
    // goes out and the letter is read here too (the server sends no list for
    // it). A read letter asks nothing.
    //
    // The flag is set *before* the event, and that order is load-bearing:
    // MailFrame answers MAIL_INBOX_UPDATE with OpenMail_Update, which asks
    // GetInboxText, which is what marks a letter read. Setting the flag first
    // makes the second pass find it already read and stop.
    const auto it = std::find_if(mailInbox_.begin(), mailInbox_.end(),
        [mailId](const MailMessage& m) { return m.messageId == mailId; });
    if (it == mailInbox_.end() || it->read) return;
    owner_.getSocket()->send(MailMarkAsReadPacket::build(mailboxGuid_, mailId));
    it->read = true;

    // Then, in 0x0056fe30's order: the read letter's sender may leave the
    // latest-senders list (0x0056de00, UPDATE_PENDING_MAIL), with nothing
    // unread left the waiting mail is gone too (UPDATE_PENDING_MAIL), and
    // MAIL_INBOX_UPDATE comes last.
    dropReadPendingSenders();
    bool anyUnread = false;
    for (const auto& mail : mailInbox_) {
        if (!mail.read) { anyUnread = true; break; }
    }
    if (hasNewMail() && !anyUnread) {
        nextMailTime_ = -1.0f;
        nextMailTimeChanged();
    }
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("MAIL_INBOX_UPDATE", {});
}

void InventoryHandler::handleShowMailbox(network::Packet& packet) {
    if (!packet.hasRemaining(8)) return;
    const uint64_t guid = packet.readUInt64();
    owner_.setInteractionObject(guid);   // 0x0056da60, as openMailbox
    mailboxGuid_ = guid;
    mailboxOpen_ = true;
    selectedMailIndex_ = -1;
    // 0x0056dbc0, as 0x0056da60: the letter emptied and said (0x0056d4d0(1))
    // before MAIL_SHOW.
    clearSendMail(true);
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("MAIL_SHOW", {});
    selectDefaultStationery();
    // No list asked for here (T493): 0x0056da60 sends nothing, and the
    // interface's MAIL_SHOW handler asks through CheckInbox (0x0056e440).
}

void InventoryHandler::handleMailListResult(network::Packet& packet) {
    inboxCheckPending_ = false;
    // The list resets the mail store and the waiting take with it
    // (0x00571590). The auto-loot's letter is kept, so a list that comes
    // while it runs does not end it.
    mailTakePending_ = false;
    // Every record is rebuilt from zero (0x00571c50 memsets each), the
    // delete / return mark (+0x2940) with it.
    mailDeleting_.clear();
    if (!owner_.getPacketParsers()->parseMailList(packet, mailInbox_)) return;
    mailTotalCount_ = owner_.getPacketParsers()->mailListTotal();
    // 0x00571c50: a player's letter from someone on the ignore list is not
    // listed - deleted when it carries nothing, else sent back - and the
    // total counts one fewer for each.
    if (owner_.getState() == WorldState::IN_WORLD && owner_.getSocket() && mailboxGuid_ != 0) {
        const auto ignored = [this](uint64_t guid) {
            if (guid == 0) return false;
            for (const auto& c : owner_.getContacts()) {
                if (c.guid == guid && c.isIgnored()) return true;
            }
            return false;
        };
        for (auto it = mailInbox_.begin(); it != mailInbox_.end();) {
            int items = 0;
            for (const auto& att : it->attachments) {
                if (att.itemId != 0) ++items;
            }
            const auto action = ignoredMailAction(it->messageType, it->flags,
                                                  ignored(it->senderGuid), items, it->money);
            if (action == IgnoredMailAction::Keep) { ++it; continue; }
            if (action == IgnoredMailAction::Delete) {
                owner_.getSocket()->send(MailDeletePacket::build(mailboxGuid_, it->messageId, 1));
            } else {
                owner_.getSocket()->send(MailReturnToSenderPacket::build(
                    mailboxGuid_, it->messageId, it->senderGuid, !isPreWotlk()));
            }
            if (mailTotalCount_ > 0) --mailTotalCount_;
            it = mailInbox_.erase(it);
        }
    }
    // 0x00571c50 :1388: no letter listed while mail is said to be there now
    // (next mail time 0) asks the time again (0x0056ff70), so the waiting
    // mail sign goes once the realm says there is none.
    if (mailInbox_.empty() && std::fabs(nextMailTime_) < kMailTimeEpsilon) queryNextMailTime();
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("MAIL_INBOX_UPDATE", {});
    for (const auto& mail : mailInbox_) {
        // Player mail carries a GUID, not a name. Ask for it once here; the UI
        // reads the name through GameHandler::getMailSenderName, so it appears
        // as soon as the query comes back.
        if (mail.messageType == 0 && mail.senderGuid != 0 &&
            owner_.lookupName(mail.senderGuid).empty()) {
            owner_.queryPlayerName(mail.senderGuid);
        }
        if (mail.messageType == 2) {
            AuctionMailSubject auction;
            if (parseAuctionMailSubject(mail.subject, auction)) {
                owner_.ensureItemInfo(auction.itemEntry);
            }
        }
        for (const auto& att : mail.attachments) {
            if (att.itemId != 0) owner_.ensureItemInfo(att.itemId);
        }
    }
}

void InventoryHandler::handleSendMailResult(network::Packet& packet) {
    if (!packet.hasRemaining(12)) return;
    uint32_t mailId = packet.readUInt32();
    uint32_t action = packet.readUInt32();
    uint32_t error  = packet.readUInt32();
    // WotLK MailResponseType values from SharedDefines.h.
    constexpr uint32_t MAIL_SEND = 0;
    constexpr uint32_t MAIL_MONEY_TAKEN = 1;
    constexpr uint32_t MAIL_ITEM_TAKEN = 2;
    constexpr uint32_t MAIL_RETURNED_TO_SENDER = 3;
    constexpr uint32_t MAIL_DELETED = 4;
    constexpr uint32_t MAIL_MADE_PERMANENT = 5;

    auto mailIt = std::find_if(mailInbox_.begin(), mailInbox_.end(),
        [mailId](const MailMessage& mail) { return mail.messageId == mailId; });

    // What 0x005717b0 says, for every action alike: ERR_MAIL_SENT on the
    // yellow line for a letter gone out, a game error for a refusal - the
    // inventory's own for code 1, which carries one - and nothing for
    // anything else. This wrote its own English to chat for each action,
    // "Item taken from mail.", "Mail deleted.", "Failed to take money (error
    // N).", none of which the real client says.
    if (error == 1) {
        const uint8_t equipError = packet.hasRemaining(4)
            ? static_cast<uint8_t>(packet.readUInt32()) : 0;
        const GameErrorText err = inventoryChangeError(equipError);
        if (err.key) owner_.addUIError(uiText(err.key, err.enUS));
        if (err.key) owner_.playGameErrorSound(err.key);
    } else if (error != 0 && error != 20) {
        const GameErrorText err = mailError(error);
        // ERR_USER_SQUELCHED is the one the table sends to chat.
        if (error == 17) owner_.addSystemChatMessage(uiText(err.key, err.enUS));
        else owner_.addUIError(uiText(err.key, err.enUS));
        owner_.playGameErrorSound(err.key);
    }

    if (action == MAIL_SEND) {
        // Answered: the next letter may go (0x005717b0, DAT_00beb1c4).
        mailSendPending_ = false;
        if (error == 0) {
            owner_.addUIInfoMessage(uiText("ERR_MAIL_SENT", "Mail sent."));
            // 0x0056d4d0(1): emptied only now, and said with its three events.
            clearSendMail(true);
            // The frame stays where it is - WoW resets its fields and leaves it
            // open. This used to close this client's own compose window here,
            // and that flag now means "the interface's send tab is showing",
            // which is what decides whether clicking an item in a bag attaches
            // it. Clearing it made the first letter of a session the last one
            // that could have anything attached to it.
            // The send frame waits on these before it will clear its fields and
            // re-enable the Send button. Without them a mail went out and the
            // frame sat there as though it had not.
        }
    } else if (action == MAIL_MADE_PERMANENT && error == 0) {
        // 0x0056dc20: flag 4 and MAIL_INBOX_UPDATE.
        if (mailIt != mailInbox_.end()) {
            mailIt->flags |= 4u;
            if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("MAIL_INBOX_UPDATE", {});
        }
    } else if (action == MAIL_ITEM_TAKEN) {
        if (error == 0) {
            if (owner_.addonEventCallbackRef()) fireBagUpdates();
        }
    }
 else if (action == MAIL_MONEY_TAKEN) {
        // 0x0056f770: the letter's money zeroed, an emptied letter deleted,
        // MAIL_INBOX_UPDATE - for a letter in the list only. No PLAYER_MONEY
        // (T549): that comes from the coinage field's change (0x006da070).
        if (error == 0 && mailIt != mailInbox_.end()) {
            mailIt->money = 0;
            deleteMailIfEmptied(*mailIt, 2);
            if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("MAIL_INBOX_UPDATE", {});
        }
    } else if (action == MAIL_DELETED || action == MAIL_RETURNED_TO_SENDER) {
        // 0x005717b0 leaves the letter's mark (+0x2940) alone: a refused
        // delete / return stays refused until the next list; a letter gone
        // takes its mark with it (0x0056dc70).
        if (error == 0) {
            mailDeleting_.erase(mailId);
            if (mailIt != mailInbox_.end()) {
                const int erasedIndex = static_cast<int>(std::distance(mailInbox_.begin(), mailIt));
                mailInbox_.erase(mailIt);
                mailIt = mailInbox_.end();
                // 0x0056dc70: the mailbox's total one fewer.
                if (mailTotalCount_ > 0) --mailTotalCount_;
                if (selectedMailIndex_ == erasedIndex) selectedMailIndex_ = -1;
                else if (selectedMailIndex_ > erasedIndex) --selectedMailIndex_;
                // MAIL_INBOX_UPDATE only for a letter that was listed.
                if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("MAIL_INBOX_UPDATE", {});
            }
        }
    }
    // 0x005717b0: a taken item's answer carries the item and its count
    // (also for code 0x15); the letter loses that attachment here. A failed
    // take ends the auto-loot; a good one goes on to the letter's next
    // attachment, and anything else lets the next take through.
    if (action == MAIL_ITEM_TAKEN && (error == 0 || error == 0x15) && packet.hasRemaining(8)) {
        const uint32_t takenGuid = packet.readUInt32();
        packet.readUInt32();  // count
        // 0x0056f8d0: only an attachment the letter still lists is taken off
        // (with the letter's COD, a possible auto-delete and MAIL_INBOX_UPDATE);
        // an unknown item changes and says nothing.
        if (mailIt != mailInbox_.end()) {
            auto& atts = mailIt->attachments;
            const auto taken = std::find_if(atts.begin(), atts.end(),
                [takenGuid](const MailAttachment& a) { return a.itemId != 0 && a.itemGuidLow == takenGuid; });
            if (taken != atts.end()) {
                atts.erase(taken);
                mailIt->cod = 0;
                deleteMailIfEmptied(*mailIt, 3);
                if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("MAIL_INBOX_UPDATE", {});
            }
        }
    }
    if (action == MAIL_ITEM_TAKEN && error != 0) mailAutoLootId_ = 0;
    if (error == 0 && action == MAIL_ITEM_TAKEN && mailAutoLootId_ != 0) {
        const uint32_t next = mailAutoLootId_;
        mailAutoLootId_ = 0;
        mailTakePending_ = false;
        autoLootNextAttachment(next);
    } else {
        mailTakePending_ = false;
    }
    // Every answer ends with MAIL_SUCCESS or MAIL_FAILED, for every action and
    // without arguments (0x005717b0: event 0x293 or 0x1c4).
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()(error == 0 ? "MAIL_SUCCESS" : "MAIL_FAILED", {});
    // No CMSG_GET_MAIL_LIST after an answer: 0x005717b0 asks for nothing, the
    // inbox is brought up to date above as its helpers do (0x0056f770,
    // 0x0056f8d0, 0x0056dc20, 0x0056dc70).
}

void InventoryHandler::handleReceivedMail(network::Packet& packet) {
    // A float, the delay until the letter is there (0x00571a10), handed to
    // the same look for mail a removed calendar invite makes (0x005704d0).
    // This marked mail as there without asking, whatever the delay.
    const float delay = packet.hasRemaining(4) ? packet.readFloat() : 0.0f;
    packet.skipAll();
    checkForMail(delay);
}

void InventoryHandler::handleQueryNextMailTime(network::Packet& packet) {
    // 0x0056daf0: the next-letter time, then up to three letters on their way
    // (sender guid, entry, message type, paper, seconds to go); slots the
    // packet leaves out are emptied.
    if (!packet.hasRemaining(8)) return;
    nextMailTime_ = packet.readFloat();
    const uint32_t count = packet.readUInt32();
    size_t i = 0;
    // 24 bytes each (8 + 4 + 4 + 4 + 4): asking for 28 dropped the last one -
    // a single letter on its way was never seen.
    for (; i < pendingMail_.size() && i < count && packet.hasRemaining(24); ++i) {
        auto& p = pendingMail_[i];
        p.senderGuid = packet.readUInt64();
        p.senderEntry = packet.readUInt32();
        p.messageType = packet.readUInt32();
        p.stationery = packet.readUInt32();
        p.delay = packet.readFloat();
    }
    for (; i < pendingMail_.size(); ++i) pendingMail_[i] = PendingMail{};
    packet.skipAll();
    nextMailTimeChanged();
}

// ============================================================
// Bank
// ============================================================

void InventoryHandler::openBank(uint64_t guid) {
    // BANKFRAME_OPENED opens with the banker (0x0057b8d0), set as the
    // interaction object before the bank takes it (0x0051fce0): a bank open
    // with that banker already closes first (BANKFRAME_CLOSED).
    owner_.setInteractionObject(guid);
    bankerGuid_ = guid;
    bankOpen_ = true;
    if (isClassicLikeExpansion()) {
        effectiveBankSlots_ = 24;
        effectiveBankBagSlots_ = 6;
    } else {
        effectiveBankSlots_ = 28;
        effectiveBankBagSlots_ = 7;
    }
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("BANKFRAME_OPENED", {});
}

void InventoryHandler::closeBank() {
    bankOpen_ = false;
    bankerGuid_ = 0;
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("BANKFRAME_CLOSED", {});
}

void InventoryHandler::buyBankSlot() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || bankerGuid_ == 0) return;
    auto packet = BuyBankSlotPacket::build(bankerGuid_);
    owner_.getSocket()->send(packet);
}

uint32_t InventoryHandler::getBankBagSlotPrice(int slotIndex) {
    // BankBagSlotPrices.dbc - copper cost for each successive bank bag slot.
    // These values are stable across Classic 1.12, TBC 2.4.3, and WotLK 3.3.5a.
    static constexpr uint32_t kPrices[Inventory::BANK_BAG_SLOTS] = {
        10000,    //   1g  - 1st slot
        100000,   //  10g  - 2nd slot
        250000,   //  25g  - 3rd slot
        600000,   //  60g  - 4th slot
        1000000,  // 100g  - 5th slot
        2500000,  // 250g  - 6th slot
        5000000,  // 500g  - 7th slot
    };
    if (slotIndex < 0 || slotIndex >= Inventory::BANK_BAG_SLOTS) return 0;
    return kPrices[slotIndex];
}

void InventoryHandler::slotItemChanged(uint64_t before, uint64_t after) {
    // The item now in the slot is let go (0x006dedd0: 0x00513770 on the new
    // value when it differs from the old).
    if (before != after && after != 0) std::erase(awaitingRealm_, after);
    if (before == after || pendingMoveEntry_ == 0) return;
    if (pendingMoveGuid_ == 0 || pendingMoveGuid_ == before || pendingMoveGuid_ == after) {
        const auto* info = owner_.getItemInfo(pendingMoveEntry_);
        if (info && info->valid) playItemSound(info->displayInfoId, 1);
    }
    pendingMoveGuid_ = 0;
    pendingMoveEntry_ = 0;
}

/// The item at a wire bag and slot with its entry, for notePendingItemMove.
/// A withdraw's item sits in the bank - a main slot (kNoContainer, 39..) or a
/// bank bag (67..) - which itemGuidAtWire does not know; 12340's 0x005d8650
/// notes it for the autostore 0x006d2a40 as for the autobank (0x005a4780).
static void notePendingMoveAt(InventoryHandler& inv, GameHandler& owner, uint8_t bag, uint8_t slot) {
    uint64_t guid = inv.itemGuidAtWire(bag, slot);
    const int bankFirst = slots::kBankGeneralFirst;
    const int bagFirst = slots::bankBagFirst();
    if (bag == slots::kNoContainer && slot >= bankFirst && slot < bankFirst + slots::bankGeneralCount())
        guid = inv.getBankSlotGuid(slot - bankFirst);
    else if (bag >= bagFirst && bag < bagFirst + slots::bankBagCount())
        guid = inv.getBankBagItemGuid(bag - bagFirst, slot);
    const auto found = owner.onlineItemsRef().find(guid);
    if (guid != 0 && found != owner.onlineItemsRef().end()) inv.notePendingItemMove(guid, found->second.entry);
}

void InventoryHandler::depositItem(uint8_t srcBag, uint8_t srcSlot) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    notePendingMoveAt(*this, owner_, srcBag, srcSlot);
    // CMSG_AUTOBANK_ITEM lets the server place the item into the first free slot
    // across the whole bank - the main slots AND the purchased bank bags. The
    // old code scanned only the main bank slots and reported "Bank is full" the
    // moment those filled, ignoring free space in the bank bags. The server
    // replies with a bank-full error if there is genuinely no room.
    auto packet = AutoBankItemPacket::build(srcBag, srcSlot);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::withdrawItem(uint8_t srcBag, uint8_t srcSlot) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    notePendingMoveAt(*this, owner_, srcBag, srcSlot);
    // CMSG_AUTOSTORE_BANK_ITEM lets the server place the item into the first
    // free slot across ALL bags (retail right-click-to-withdraw), not just the
    // backpack. The server replies with an inventory-full error if there's no
    // room, so no client-side capacity check is needed here.
    auto packet = AutoStoreBankItemPacket::build(srcBag, srcSlot);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::handleShowBank(network::Packet& packet) {
    if (!packet.hasRemaining(8)) return;
    uint64_t guid = packet.readUInt64();
    // 0x0057b8d0: no banker named closes it - BANKFRAME_CLOSED, open or not.
    if (guid == 0) {
        closeBank();
        return;
    }
    openBank(guid);
}

void InventoryHandler::handleBuyBankSlotResult(network::Packet& packet) {
    if (!packet.hasRemaining(4)) return;
    uint32_t result = packet.readUInt32();
    // 0x006e2e90 reads 0, 1 and 2 as the three refusals, through the table at
    // 0x00a32618, and says nothing for 3, the purchase going through. This
    // took 0 for success and printed "Bank slot purchased." for a refusal
    // and "Failed to purchase bank slot." for a purchase, both in English.
    static constexpr GameErrorText kBankSlotErrors[] = {
        {"ERR_BANKSLOT_FAILED_TOO_MANY", "You've reached the maximum number of bag slots!"},
        {"ERR_BANKSLOT_INSUFFICIENT_FUNDS", "You can't afford that."},
        {"ERR_BANKSLOT_NOTBANKER", "That unit is not a banker!"},
    };
    // PLAYERBANKBAGSLOTS_CHANGED comes from PLAYER_BYTES_2's watcher
    // (0x0057b8b0) as the realm's count arrives, not from this.
    if (result < 3) {
        owner_.addUIError(uiText(kBankSlotErrors[result].key, kBankSlotErrors[result].enUS));
        owner_.playGameErrorSound(kBankSlotErrors[result].key);
    }
}

// ============================================================
// Guild Bank
// ============================================================

void InventoryHandler::openGuildBank(uint64_t guid) {
    // 0x006d23c0: nothing while the vault is already open at this banker
    // (0x00c1dc10, set as its list opens the frame, 0x005a4270); no refusal
    // of its own otherwise - a player in no guild is answered by the realm
    // (ERR_GUILD_PLAYER_NOT_IN_GUILD, a guild command result).
    if (guid != 0 && guildBankOpen_ && guildBankerGuid_ == guid) return;
    guildBankerGuid_ = guid;
    guildBankActiveTab_ = 0;
    // The window opens when the vault answers, not when it is asked.
    //
    // Raising it here meant any refusal - a guild the client thought the player
    // was in and the server did not, a banker out of range, a permission the
    // rank does not carry - left an empty vault on screen with nothing coming.
    // handleGuildBankList shows it the moment a tab list arrives, which is the
    // server agreeing that this player may look.
    // CMSG_GUILD_BANKER_ACTIVATE registers this session with the guild banker so
    // the server sends the tab list + contents (SMSG_GUILD_BANK_LIST). Without it
    // the follow-up query-tab is rejected and no bank list ever arrives, so the
    // window opened empty (or not at all).
    if (owner_.getState() == WorldState::IN_WORLD && owner_.getSocket() && guid != 0) {
        auto activate = GuildBankerActivatePacket::build(guid, guildBankTabWantsFull_[0]);
        owner_.getSocket()->send(activate);
    }
    // And nothing more: 12340 opens with CMSG_GUILD_BANKER_ACTIVATE alone,
    // which the realm answers with the first tab's list (SendBankTabsInfo);
    // the CMSG_GUILD_BANK_QUERY_TAB for tab 1 sent beside it asked twice.
}

void InventoryHandler::closeGuildBank() {
    guildBankOpen_ = false;
    guildBankerGuid_ = 0;
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("GUILDBANKFRAME_CLOSED", {});
}

void InventoryHandler::queryGuildBankTab(uint8_t tabId) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || guildBankerGuid_ == 0) return;
    // Asking for the full tab, not a slot refresh. The byte reaches
    // SendBankList as "with content" on the cores that read it, so a false here
    // asked the server for a tab and told it not to send what is in it. This
    // client keeps no cached tab to refresh, so there is nothing a partial
    // update could be for.
    // 0x005a5800: the tab's own flag - a full list until one of it came.
    if (tabId >= guildBankTabWantsFull_.size()) return;
    auto packet = GuildBankQueryTabPacket::build(guildBankerGuid_, tabId, guildBankTabWantsFull_[tabId]);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::buyGuildBankTab() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || guildBankerGuid_ == 0) return;
    // Only with the player in control of itself (0x005a5d30: 0x00bcfb8c).
    if (!owner_.playerInControl()) return;
    // For less than it costs the bank and the buyer together hold it is not
    // asked for (0x005a5d30).
    if (guildBankTabCount_ < kGuildBankTabCost.size() &&
        owner_.getGuildBankData().money + owner_.getMoneyCopper() < kGuildBankTabCost[guildBankTabCount_]) {
        owner_.addUIError(uiText("ERR_BANKSLOT_INSUFFICIENT_FUNDS", "You can't afford that."));
        owner_.playGameErrorSound("ERR_BANKSLOT_INSUFFICIENT_FUNDS");
        return;
    }
    // The next tab is the count bought (0x005a5010 sends 0x00c1dc0c).
    auto packet = GuildBankBuyTabPacket::build(guildBankerGuid_, guildBankTabCount_);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::depositGuildBankMoney(uint32_t amount) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // 0x005a5e20: the money first, whatever is open (T485: 0x28,
    // ERR_NOT_ENOUGH_MONEY); only the sender 0x005a5b00 asks for the banker.
    if (amount > owner_.getMoneyCopper()) {
        owner_.addUIError(uiText("ERR_NOT_ENOUGH_MONEY", "You don't have enough money."));
        owner_.playGameErrorSound("ERR_NOT_ENOUGH_MONEY");
        return;
    }
    if (guildBankerGuid_ == 0) return;
    auto packet = GuildBankDepositMoneyPacket::build(guildBankerGuid_, amount);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::withdrawGuildBankMoney(uint32_t amount) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || guildBankerGuid_ == 0) return;
    auto packet = GuildBankWithdrawMoneyPacket::build(guildBankerGuid_, amount);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::queryGuildBankText(uint8_t tabId) {
    // 0x005a5940: asked only at a banker and while the text is stale (then
    // no longer); else GUILDBANK_UPDATE_TEXT with the tab at once - the
    // text kept is the answer.
    if (guildBankerGuid_ == 0 || tabId >= guildBankTextStale_.size() || !guildBankTextStale_[tabId]) {
        owner_.fireAddonEvent("GUILDBANK_UPDATE_TEXT", {std::to_string(tabId + 1)});
        return;
    }
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet p(wireOpcode(Opcode::MSG_QUERY_GUILD_BANK_TEXT));
    p.writeUInt8(tabId);
    owner_.getSocket()->send(p);
    guildBankTextStale_[tabId] = false;
}

void InventoryHandler::requestGuildBankLog(uint8_t tabId) {
    if (guildBankerGuid_ == 0) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet pkt(wireOpcode(Opcode::MSG_GUILD_BANK_LOG_QUERY));
    pkt.writeUInt8(tabId);
    owner_.getSocket()->send(pkt);
}

void InventoryHandler::setGuildBankTabText(uint8_t tabId, const std::string& text) {
    if (guildBankerGuid_ == 0 || tabId >= guildBankTabCount_) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildBankSetTabTextPacket::build(tabId, text);
    owner_.getSocket()->send(packet);
}

const std::string& InventoryHandler::getGuildBankTabText(uint8_t tabId) const {
    static const std::string kNone;
    return tabId < guildBankTabText_.size() ? guildBankTabText_[tabId] : kNone;
}

void InventoryHandler::setGuildBankTabInfo(uint8_t tabId, const std::string& name,
                                           const std::string& icon) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // 0x005a5a00: at a banker, for a tab the guild has bought. The name may
    // be empty (the check before passes it); the icon is always there
    // (0x005a6a00 calls only with an icon of the list).
    if (guildBankerGuid_ == 0 || tabId >= guildBankTabCount_) return;
    if (icon.empty()) return;
    network::Packet p(wireOpcode(Opcode::CMSG_GUILD_BANK_UPDATE_TAB));
    p.writeUInt64(guildBankerGuid_);
    p.writeUInt8(tabId);
    p.writeString(name);
    p.writeString(icon);
    owner_.getSocket()->send(p);
}

uint64_t InventoryHandler::itemGuidAtWire(uint8_t bag, uint8_t slot) const {
    // The wire's bag and slot: 0xFF with the equipment and bag slots below 23
    // and the backpack from 23, or a worn bag's container (19-22).
    if (bag == 0xFF && slot >= 23 && slot < 39) return owner_.getBackpackItemGuid(slot - 23);
    if (bag >= 19 && bag <= 22) return owner_.getBagItemGuid(bag - 19, slot);
    if (bag == 0xFF && slot < 23) return owner_.getEquipSlotGuid(slot);
    return 0;
}

bool InventoryHandler::itemUseAllowed(uint8_t wowBag, uint8_t wowSlot, uint64_t itemGuid,
                                      const ItemQueryResponseData& info, uint32_t spellId) {
    auto refuse = [this](const char* key, const char* enUS) {
        owner_.playGameErrorSound(key);
        owner_.addUIError(interfaceString(key, enUS));
        return false;
    };
    auto me = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
    const auto* player = dynamic_cast<const Unit*>(me.get());
    // Something worn (Item.dbc InventoryType, 0x00707280): used where it is
    // worn - the equipment and bag slots below 23 - and not broken; a weapon
    // in either hand not while disarmed of that hand (0x00718fc0).
    if (info.inventoryType != 0) {
        if (wowBag != 0xFF || wowSlot > 22)
            return refuse("ERR_MUST_EQUIP_ITEM", "You must equip that item to use it.");
        const auto& online = owner_.onlineItemsRef();
        if (const auto it = online.find(itemGuid);
            it != online.end() && it->second.maxDurability != 0 && it->second.curDurability == 0)
            return refuse("ERR_MUST_REPAIR_DURABILITY", "You must repair that item's durability to use it.");
        const uint32_t unitFlags = player ? player->getUnitFlags() : 0u;
        const uint16_t flags2Field = fieldIndex(UF::UNIT_FIELD_FLAGS_2);
        const uint32_t flags2 = player && flags2Field != 0xFFFF ? player->getField(flags2Field) : 0u;
        auto weaponIn = [&](EquipSlot slot) {
            const auto& s = owner_.inventoryRef().getEquipSlot(slot);
            if (s.empty()) return false;
            const auto* w = owner_.getItemInfo(s.item.itemId);
            return w && w->itemClass == 2;
        };
        const bool disarmed = (unitFlags & 0x200000u) != 0;
        const bool mainDisarmed = disarmed && weaponIn(EquipSlot::MAIN_HAND);
        const bool offDisarmed = (disarmed && !mainDisarmed && weaponIn(EquipSlot::OFF_HAND)) ||
                                 (flags2 & 0x80u) != 0;
        if ((wowSlot == 15 && mainDisarmed) || (wowSlot == 16 && offDisarmed))
            return refuse("ERR_CANT_USE_DISARMED", "You can't use that item while disarmed.");
    }
    // 0x00708c20: an item whose spell applies aura 78 (Mounted) where the
    // player may not mount as it is shown (0x00721da0) leaves the form
    // first, where autoUnshift lets it (0x0071b130, 0x00726f30).
    owner_.unshiftForMountSpell(spellId);
    // A form that takes no items (0x00721ca0: a form whose row lacks flag 1,
    // no cancel pending): unless its row is flagged 0x80, or 0x40 for
    // something worn, or the item is usable shapeshifted (ItemFlags
    // 0x800000), the player leaves the form where autoUnshift lets it and is
    // told ERR_NO_ITEMS_WHILE_SHAPESHIFTED where it does not.
    const uint8_t form = owner_.getShapeshiftFormId();
    const auto* row = form != 0 ? owner_.shapeshiftFormRow(form) : nullptr;
    if (row && (row->flags & 0x1u) == 0 && (row->flags & 0x80u) == 0 &&
        ((row->flags & 0x40u) == 0 || info.inventoryType == 0) && (info.itemFlags & 0x800000u) == 0) {
        if (!owner_.wouldAutoUnshift())
            return refuse("ERR_NO_ITEMS_WHILE_SHAPESHIFTED", "You can't use items while shapeshifted.");
        owner_.leaveShapeshiftForm();
    }
    return true;
}

bool InventoryHandler::guildBankRefusesDeposit(uint8_t srcBag, uint8_t srcSlot) {
    // 0x005a50c0, before the swap goes out, in its order: a bound item is
    // refused - a quest item (Bonding 4) with ERR_GUILD_BANK_QUEST_ITEM, any
    // other with ERR_GUILD_BANK_BOUND_ITEM - then a conjured one (ItemFlags
    // 0x2), a wrapped one (ITEM_FIELD_FLAGS 0x8), and one taken from the
    // player's own equipment and bag slots (below 23).
    const uint64_t guid = itemGuidAtWire(srcBag, srcSlot);
    if (guid == 0) {
        if (srcBag == 0xFF && srcSlot < 23) {
            owner_.addUIError(interfaceString("ERR_GUILD_BANK_EQUIPPED_ITEM", "You must unequip that item first"));
            return true;
        }
        return false;
    }
    const uint32_t fieldFlags = owner_.getItemFieldFlags(guid);
    const auto* info = owner_.getItemInfo(owner_.getItemEntryByGuid(guid));
    auto refuse = [&](const char* key, const char* enUS) {
        owner_.addUIError(interfaceString(key, enUS));
        return true;
    };
    // Nothing at all for an item whose record is not known (0x0067ca30).
    if (!info || !info->valid) return true;
    if (owner_.isItemSoulbound(guid)) {   // 0x00708520, a binding enchant too
        if (info->bindType == 4) return refuse("ERR_GUILD_BANK_QUEST_ITEM", "You can't store quest items in the guild bank");
        return refuse("ERR_GUILD_BANK_BOUND_ITEM", "You can't store soulbound items in the guild bank");
    }
    // ERR_GUILD_BANK_CONJURED_ITEM for more than a conjured item (ItemFlags
    // 0x2): ItemFlags 0x10000 with a Duration (+0x1e8), an item with a time of
    // its own (ITEM_FIELD_DURATION), one held to an Area or a Map (+0x1b0
    // 0x00707460, +0x1b4 0x007074b0).
    if ((info->itemFlags & 0x2u) != 0 || ((info->itemFlags & 0x10000u) != 0 && info->itemDuration > 0) ||
        owner_.getItemDurationByGuid(guid) != 0 || info->limitArea != 0 || info->limitMap != 0)
        return refuse("ERR_GUILD_BANK_CONJURED_ITEM", "You can't store conjured items in the guild bank");
    if ((fieldFlags & 0x8u) != 0)
        return refuse("ERR_GUILD_BANK_WRAPPED_ITEM", "You can't store wrapped items in the guild bank");
    if (srcBag == 0xFF && srcSlot < 23)
        return refuse("ERR_GUILD_BANK_EQUIPPED_ITEM", "You must unequip that item first");
    return false;
}

namespace {
/// The player's rank's row for a bank tab: its rights (0x005a41c0) and its
/// items a day (0x005a41f0), both 0 past the sixth tab or without a row.
std::pair<uint32_t, uint32_t> guildBankTabAllowance(GameHandler& gh, uint8_t tab) {
    if (tab >= 6) return {0u, 0u};
    const auto* row = gh.getGuildRankRow(gh.getPlayerGuildRankField());
    if (!row) return {0u, 0u};
    return {row->bankTabRights[tab], row->bankTabSlotsPerDay[tab]};
}

/// Game error 0x5f, a system line (0x005216f0, row type 0).
void guildBankPermissionError(GameHandler& gh) {
    gh.playGameErrorSound("ERR_GUILD_PERMISSIONS");
    gh.addSystemChatMessage(interfaceString("ERR_GUILD_PERMISSIONS", "You don't have permission to do that."));
}
} // namespace

bool InventoryHandler::guildBankDepositItem(uint8_t tabId, uint8_t bankSlot, uint8_t srcBag, uint8_t srcSlot,
                                            uint32_t split) {
    // 0x005a50c0: a refusal says so and returns before anything is sent or
    // let go - the item stays on the cursor as it was picked up (T429). The
    // tab's deposit right (0x005a41c0 bit 2) is asked last, game error 0x5f.
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || guildBankerGuid_ == 0) return false;
    if (guildBankRefusesDeposit(srcBag, srcSlot)) return false;
    if ((guildBankTabAllowance(owner_, tabId).first & 0x02u) == 0) {
        guildBankPermissionError(owner_);
        return false;
    }
    // The amount (0x005a50c0, after the bag and slot): with the item's stack
    // size known, onto an empty slot the cursor's split (0 = all); onto the
    // same item the split or the whole stack, at most what the bank stack has
    // room for; anything else 0 (a swap). The bank slot's item is sent too.
    const auto* dest = guildBankData_.slotAt(tabId, bankSlot);
    const uint32_t destEntry = dest ? dest->itemEntry : 0u;
    uint32_t amount = 0;
    const uint64_t guid = itemGuidAtWire(srcBag, srcSlot);
    const auto online = owner_.onlineItemsRef().find(guid);
    const uint32_t srcEntry = online != owner_.onlineItemsRef().end() ? online->second.entry : 0u;
    const auto* info = srcEntry != 0 ? owner_.getItemInfo(srcEntry) : nullptr;
    const uint32_t maxStack = info && info->valid && info->maxStack > 0 ? static_cast<uint32_t>(info->maxStack) : 0u;
    if (maxStack != 0) {
        if (destEntry == 0) {
            amount = split;
        } else if (destEntry == srcEntry) {
            const uint32_t room = maxStack > dest->stackCount ? maxStack - dest->stackCount : 0u;
            const uint32_t want = split != 0 ? split : online->second.stackCount;
            amount = want < room ? want : room;
        }
    }
    auto packet = GuildBankSwapItemsPacket::buildInventoryToBank(guildBankerGuid_, tabId, bankSlot, srcBag, srcSlot,
                                                                 amount, destEntry);
    owner_.getSocket()->send(packet);
    return true;
}

InventoryHandler::GuildBankMove InventoryHandler::guildBankMoveItem(uint8_t destTab, uint8_t destSlot,
                                                                    uint32_t srcEntry, uint8_t srcTab,
                                                                    uint8_t srcSlot, uint32_t split) {
    // 0x005a5410: nothing without a banker, an item or the player.
    if (guildBankerGuid_ == 0 || srcEntry == 0) return GuildBankMove::Ignored;
    if (owner_.getPlayerGuildRankField() == 0xFFFFFFFFu) return GuildBankMove::Ignored;
    if ((guildBankTabAllowance(owner_, destTab).first & 0x02u) == 0) {
        guildBankPermissionError(owner_);
        return GuildBankMove::Refused;
    }
    const auto* dest = guildBankData_.slotAt(destTab, destSlot);
    const uint32_t destEntry = dest ? dest->itemEntry : 0u;
    const auto* info = owner_.getItemInfo(srcEntry);
    const uint32_t maxStack = info && info->valid && info->maxStack > 0 ? static_cast<uint32_t>(info->maxStack) : 0u;
    uint32_t amount = 0;
    if (maxStack == 0) {
        // The item's stack size unknown: onto the same item nothing goes
        // and the cursor is let go; anywhere else the whole stack, the
        // split not asked.
        if (srcEntry == destEntry) return GuildBankMove::Dropped;
        amount = 0;
    } else if (destEntry == 0) {
        amount = split;
    } else if (srcEntry == destEntry) {
        // What the destination's stack has room for, or less if asked.
        const int64_t room = static_cast<int64_t>(maxStack) - static_cast<int64_t>(dest->stackCount);
        if (split == 0) {
            const auto* src = guildBankData_.slotAt(srcTab, srcSlot);
            const int64_t have = src ? static_cast<int64_t>(src->stackCount) : 0;
            amount = static_cast<uint32_t>(room <= have ? room : have);
        } else {
            amount = static_cast<int64_t>(split) < room ? split : static_cast<uint32_t>(room);
        }
    }
    if (srcTab != destTab &&
        ((destEntry != 0 && guildBankTabAllowance(owner_, destTab).second == 0) ||
         guildBankTabAllowance(owner_, srcTab).second == 0)) {
        guildBankPermissionError(owner_);
        return GuildBankMove::Refused;
    }
    if (owner_.getState() == WorldState::IN_WORLD && owner_.getSocket()) {
        auto packet = GuildBankSwapItemsPacket::buildBankToBank(guildBankerGuid_, destTab, destSlot, destEntry,
                                                                srcTab, srcSlot, srcEntry, amount);
        owner_.getSocket()->send(packet);
    }
    return GuildBankMove::Sent;
}

void InventoryHandler::guildBankAutoStore(uint8_t tab, uint8_t slot) {
    // 0x005a63f0, after its range test and the cursor let go.
    if (guildBankerGuid_ == 0) return;
    const auto* item = guildBankData_.slotAt(tab, slot);
    if (!item) return;
    if (guildBankTabAllowance(owner_, tab).second == 0) {
        guildBankPermissionError(owner_);
        return;
    }
    // Its put-down sound waits for the slot it lands in (0x00bd08a4).
    notePendingItemMove(0, item->itemEntry);
    if (owner_.getState() == WorldState::IN_WORLD && owner_.getSocket()) {
        auto packet = GuildBankSwapItemsPacket::buildAutoStore(guildBankerGuid_, tab, slot, item->itemEntry,
                                                               item->stackCount);
        owner_.getSocket()->send(packet);
    }
    owner_.fireAddonEvent("GUILDBANKBAGSLOTS_CHANGED", {});
}

void InventoryHandler::guildBankWithdrawItem(uint8_t tabId, uint8_t bankSlot, uint8_t destBag,
                                             uint8_t destSlot, uint32_t splitCount) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || guildBankerGuid_ == 0) return;
    const auto* bank = guildBankData_.slotAt(tabId, bankSlot);
    if (!bank || bank->itemEntry == 0) return;
    // The amount as 0x005d7ff0 works it out for the bag slot it lands on:
    // with the item's stack size known, onto an empty slot the cursor's split
    // (0 = all), onto the same item the split or the bank stack, at most what
    // the bag stack has room for, onto another item 0 (a swap); unknown, 0 -
    // and onto the same item nothing is sent.
    const uint64_t destGuid = itemGuidAtWire(destBag, destSlot);
    const auto dest = destGuid != 0 ? owner_.onlineItemsRef().find(destGuid) : owner_.onlineItemsRef().end();
    const uint32_t destEntry = dest != owner_.onlineItemsRef().end() ? dest->second.entry : 0u;
    const auto* info = owner_.getItemInfo(bank->itemEntry);
    const uint32_t maxStack = info && info->valid && info->maxStack > 0 ? static_cast<uint32_t>(info->maxStack) : 0u;
    uint32_t amount = 0;
    if (maxStack == 0) {
        if (destEntry == bank->itemEntry) return;
    } else if (destEntry == 0) {
        amount = splitCount;
    } else if (destEntry == bank->itemEntry) {
        const int64_t room = static_cast<int64_t>(maxStack) - static_cast<int64_t>(dest->second.stackCount);
        const int64_t want = splitCount != 0 ? splitCount : bank->stackCount;
        amount = static_cast<uint32_t>(std::max<int64_t>(0, want < room ? want : room));
    }
    // 0x006db880: a tab past the sixth or one the rank takes no items from
    // a day (0x00c21e80) is ERR_GUILD_PERMISSIONS, nothing sent.
    if (tabId >= 6 || guildBankTabAllowance(owner_, tabId).second == 0) {
        guildBankPermissionError(owner_);
        return;
    }
    auto packet = GuildBankSwapItemsPacket::buildBankToInventory(guildBankerGuid_, tabId, bankSlot, bank->itemEntry,
                                                                 destBag, destSlot, amount);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::guildBankDepositFromInventory(uint8_t srcBag, uint8_t srcSlot) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() ||
        guildBankerGuid_ == 0 || !guildBankOpen_) return;
    if (guildBankRefusesDeposit(srcBag, srcSlot)) return;
    notePendingMoveAt(*this, owner_, srcBag, srcSlot);
    // CMSG_GUILD_BANK_SWAP_ITEMS has no server-side auto-store for the deposit
    // direction (that path forces bank→character), so the client picks the
    // target slot - the first empty one in the tab the player is viewing, which
    // is what the retail client does on a right-click deposit.
    constexpr int kTabSlots = 98; // GUILD_BANK_MAX_SLOTS
    std::array<bool, kTabSlots> occupied{};
    for (const auto& slot : guildBankData_.tabItems) {
        if (slot.itemEntry != 0 && slot.slotId < kTabSlots)
            occupied[slot.slotId] = true;
    }
    int freeSlot = -1;
    for (int s = 0; s < kTabSlots; ++s) {
        if (!occupied[s]) { freeSlot = s; break; }
    }
    if (freeSlot < 0) {
        // What the server answers for a full tab - ERR_GUILD_BANK_FULL, a
        // guild command result 0x006cc590 shows on screen. This said "This
        // guild bank tab is full." in English, in chat.
        owner_.addUIError(uiText("ERR_GUILD_BANK_FULL", "This guild bank tab is full"));
        return;
    }
    guildBankDepositItem(guildBankActiveTab_, static_cast<uint8_t>(freeSlot), srcBag, srcSlot);
}

void InventoryHandler::setGuildBankMoney(uint64_t money) {
    // Guild event 17 sets it and says so whether or not it moved (0x006d92d0).
    guildBankData_.money = money;
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("GUILDBANK_UPDATE_MONEY", {});
}

void InventoryHandler::requestGuildBankWithdrawMoney() {
    if (!owner_.isInWorld() || !owner_.getSocket()) return;
    network::Packet pkt(wireOpcode(Opcode::MSG_GUILD_BANK_MONEY_WITHDRAWN));
    owner_.getSocket()->send(pkt);
}

void InventoryHandler::handleGuildBankList(network::Packet& packet) {
    if (!GuildBankListParser::parse(packet, guildBankData_)) return;
    // 0x005a7250, in its order. The item templates the last list still
    // waited on are not waited on any more.
    guildBankItemWaitCount_ = 0;
    guildBankItemWaits_.clear();
    // The tab names come with the count of tabs bought (0x00c1dc0c), and
    // GUILDBANK_UPDATE_TABS once for each name read.
    if (guildBankData_.tabsIncluded) {
        guildBankTabCount_ = static_cast<uint8_t>(guildBankData_.tabs.size());
        for (size_t i = 0; i < guildBankData_.tabs.size(); ++i)
            owner_.fireAddonEvent("GUILDBANK_UPDATE_TABS");
    }
    // Each list is tagged with the tab it describes. Track it so the UI
    // highlights the right tab and item withdraw/deposit target the tab the
    // player is actually viewing (clicking a tab only sends a query - it never
    // updated the active tab, so operations defaulted to tab 0).
    guildBankActiveTab_ = guildBankData_.tabId;
    // Per slot named: a guild bank item held from that slot is put down
    // (ClearCursor + 0x00513800), and an item whose template is not cached is
    // asked for and waited on (0x0067ca30 with the callback 0x005a47a0).
    const auto& held = addons::guildBankCursorSlot();
    for (const auto& slot : guildBankData_.listed) {
        if (held.tab == guildBankData_.tabId + 1 && held.slot == slot.slotId + 1) owner_.dropCursor();
        if (slot.itemEntry == 0) continue;
        if (!owner_.itemInfoCacheRef().count(slot.itemEntry)) {
            owner_.ensureItemInfo(slot.itemEntry);
            ++guildBankItemWaits_[slot.itemEntry];
            ++guildBankItemWaitCount_;
        }
    }
    // The tab's full-list flag cleared.
    if (guildBankData_.tabId < guildBankTabWantsFull_.size()) guildBankTabWantsFull_[guildBankData_.tabId] = false;
    if (!guildBankOpen_) {
        if (guildBankerGuid_ == 0) {
            // A list with no vault asked for: GUILDBANKFRAME_CLOSED.
            owner_.fireAddonEvent("GUILDBANKFRAME_CLOSED");
            return;
        }
        // The banker accepted: GUILDBANKFRAME_OPENED, with the vault
        // (0x0051fce0) - and nothing else, the frame draws itself on show.
        guildBankOpen_ = true;
        owner_.setInteractionObject(guildBankerGuid_, go_interaction::Window::GuildBank);
        owner_.fireAddonEvent("GUILDBANKFRAME_OPENED");
    } else if (guildBankItemWaitCount_ == 0) {
        // Open: GUILDBANKBAGSLOTS_CHANGED now, or once the last item
        // template waited on has come. No GUILDBANK_UPDATE_MONEY here - the
        // money event comes from the guild event and the cursor (0x006d0000,
        // 0x00519280).
        owner_.fireAddonEvent("GUILDBANKBAGSLOTS_CHANGED");
    }
}

void InventoryHandler::guildBankItemAnswered(uint32_t itemId) {
    // 0x005a47a0, once per slot that waited on this entry.
    const auto it = guildBankItemWaits_.find(itemId);
    if (it == guildBankItemWaits_.end()) return;
    const uint32_t slots = it->second;
    guildBankItemWaits_.erase(it);
    for (uint32_t i = 0; i < slots; ++i) {
        if (guildBankItemWaitCount_ != 0 && --guildBankItemWaitCount_ != 0) continue;
        owner_.fireAddonEvent("GUILDBANKBAGSLOTS_CHANGED");
    }
}

void InventoryHandler::resetGuildBankForNewPlayer() {
    // 0x005a7760: each tab's slots freed and its full-list and text flags
    // set; no tabs bought.
    for (auto& tab : guildBankData_.tabs) tab.items.clear();
    guildBankData_.tabItems.clear();
    guildBankData_.listed.clear();
    guildBankTabCount_ = 0;
    guildBankTabWantsFull_.fill(true);
    guildBankTextStale_.fill(true);
    guildBankItemWaitCount_ = 0;
    guildBankItemWaits_.clear();
}

void InventoryHandler::lockItemUntilRealmAnswers(uint64_t guid) {
    if (guid == 0 || itemAwaitsRealm(guid)) return;
    awaitingRealm_.push_back(guid);
}

bool InventoryHandler::itemAwaitsRealm(uint64_t guid) const {
    return guid != 0 && std::find(awaitingRealm_.begin(), awaitingRealm_.end(), guid) != awaitingRealm_.end();
}

void InventoryHandler::itemStackChanged(uint64_t guid, uint32_t entry, bool stackable) {
    std::erase_if(awaitingRealm_, [&](uint64_t g) {
        if (g == guid) return true;
        if (!stackable) return false;
        const auto found = owner_.onlineItemsRef().find(g);
        return found != owner_.onlineItemsRef().end() && found->second.entry == entry;
    });
}

// ============================================================
// Auction House
// ============================================================

void InventoryHandler::openAuctionHouse(uint64_t guid, uint32_t houseId) {
    // AUCTION_HOUSE_SHOW opens with the auctioneer (0x0059f000), set as the
    // interaction object before the window takes it (0x0051fce0): one open
    // with that auctioneer already closes first (AUCTION_HOUSE_CLOSED).
    owner_.setInteractionObject(guid);
    auctioneerGuid_ = guid;
    auctionHouseId_ = houseId;   // 0x00c0f3f0, before the show
    auctionOpen_ = true;
    ownerListAnswersDue_ = bidderListAnswersDue_ = 0;  // 0x0059f000
    ownerListWanted_ = bidderListWanted_ = true;
    auctionAskedMs_ = {};
    auctionListDelayMs_ = 5000;
    auctionActiveTab_ = 0;
    // 0x0059f000 frees the three lists (0xc0f448 / 0xc0f458 / 0xc0f468) -
    // a hello while the house is open starts it empty too - and lets the
    // sell box go (its 0x0059a560 part: NEW_AUCTION_UPDATE when it held an
    // item), all before AUCTION_HOUSE_SHOW.
    auctionBrowseResults_ = AuctionListResult{};
    auctionOwnerResults_ = AuctionListResult{};
    auctionBidderResults_ = AuctionListResult{};
    releaseAuctionSellSlot();
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("AUCTION_HOUSE_SHOW", {});
}

namespace {
uint64_t steadyMs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch()).count()) + 1;
}
}  // namespace

int64_t InventoryHandler::auctionMsLeft(const AuctionEntry& e) const {
    const uint64_t given = e.timeLeftGivenMs ? e.timeLeftGivenMs : steadyMs();
    return static_cast<int64_t>(e.timeLeftMs) - static_cast<int64_t>(steadyMs() - given);
}

namespace {
/// A row's time given now (its expiry +0x8c set from the clock).
void stampAuction(AuctionEntry& e, uint32_t msLeft) {
    e.timeLeftMs = msLeft;
    e.timeLeftGivenMs = steadyMs();
}
}  // namespace

bool InventoryHandler::auctionGetAllAllowed() const {
    const auto now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count()) + 1;
    return game::auctionGetAllAllowed(auctionGetAllSentMs_, now);
}

namespace {
std::vector<uint32_t> auctionIdsOf(const AuctionListResult& list) {
    std::vector<uint32_t> ids;
    ids.reserve(list.auctions.size());
    for (const auto& a : list.auctions) ids.push_back(a.auctionId);
    return ids;
}
}  // namespace

int InventoryHandler::auctionSelectedRow(int list) const {
    if (list < 0 || list > 2) return -1;
    const AuctionListResult& rows = list == 1 ? auctionOwnerResults_
                                  : list == 2 ? auctionBidderResults_ : auctionBrowseResults_;
    return game::auctionSelectionRow(auctionIdsOf(rows), auctionSelectedIds_[static_cast<size_t>(list)]);
}

void InventoryHandler::setAuctionSelectedRow(int list, int row) {
    if (list < 0 || list > 2) return;
    const AuctionListResult& rows = list == 1 ? auctionOwnerResults_
                                  : list == 2 ? auctionBidderResults_ : auctionBrowseResults_;
    auctionSelectedIds_[static_cast<size_t>(list)] = game::auctionSelectionFor(auctionIdsOf(rows), row);
}

void InventoryHandler::closeAuctionHouse() {
    // 0x0059f150: nothing without an auctioneer - no AUCTION_HOUSE_CLOSED.
    if (auctioneerGuid_ == 0 && !auctionOpen_) return;
    auctionOpen_ = false;
    // 0x0059dfb0: the three selections go with the window.
    auctionSelectedIds_.fill(kNoAuctionSelected);
    auctioneerGuid_ = 0;
    auctionHouseId_ = 0;   // 0x0059f150
    // The three lists go with the window (0x0059f150 frees 0xc0f448,
    // 0xc0f458 and 0xc0f468): a house opened again, or the next character's,
    // starts with none until the server answers a query.
    auctionBrowseResults_ = AuctionListResult{};
    auctionOwnerResults_ = AuctionListResult{};
    auctionBidderResults_ = AuctionListResult{};
    // Their waits with them (0x0059dfb0 zeroes 0xc0f424 / 0xc0f430).
    auctionBrowseItemsDue_.clear();
    auctionBidderItemsDue_.clear();
    auctionOwnerItemsDue_.clear();    // 0x0059dfb0: 0xc0f428 / 0xc0f42c too
    auctionPendingItemsDue_.clear();
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("AUCTION_HOUSE_CLOSED", {});
    // 0x0059f150: a multisell under way is given up with the house.
    if (multisell_.active) auctionMultisellGiveUp();
    // And it ends in 0x0059a560, however the house was closed: the sell box
    // let go, NEW_AUCTION_UPDATE when it held an item.
    releaseAuctionSellSlot();
}

void InventoryHandler::auctionSearch(const std::string& name, uint8_t levelMin, uint8_t levelMax,
                                      uint32_t quality, uint32_t itemClass, uint32_t itemSubClass,
                                      uint32_t invTypeMask, uint8_t usableOnly, uint32_t offset,
                                      const std::vector<AuctionSortKey>& sort, bool getAll) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || auctioneerGuid_ == 0) return;
    LOG_INFO("CMSG_AUCTION_LIST_ITEMS: offset=", offset, " class=", static_cast<int32_t>(itemClass),
             " subclass=", static_cast<int32_t>(itemSubClass), " invType=",
             static_cast<int32_t>(invTypeMask), " quality=", static_cast<int32_t>(quality),
             " levels=", static_cast<int>(levelMin), "-", static_cast<int>(levelMax),
             " usable=", static_cast<int>(usableOnly));
    auto packet = AuctionListItemsPacket::build(auctioneerGuid_, offset, name,
                                                  levelMin, levelMax, invTypeMask,
                                                  itemClass, itemSubClass, quality, usableOnly,
                                                  getAll ? 1 : 0, sort);
    owner_.getSocket()->send(packet);
    // 0x0059bcf0: a getAll query starts the fifteen minutes before the next.
    if (getAll) {
        auctionGetAllSentMs_ = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count()) + 1;
    }
    // Blocks the Search button until the answer comes back. The result carries
    // the server's own wait and replaces this with it, so five seconds is only
    // what applies while a reply is outstanding - and on Classic and TBC, whose
    // list result ends before that field.
    auctionSearchDelayTimer_ = 5.0f;
}

void InventoryHandler::auctionSellItem(int backpackIndex, uint32_t bid,
                                        uint32_t buyout, uint32_t duration) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || auctioneerGuid_ == 0) return;
    if (backpackIndex < 0 || backpackIndex >= owner_.inventoryRef().getBackpackSize()) return;
    const auto& slot = owner_.inventoryRef().getBackpackSlot(backpackIndex);
    if (slot.empty()) return;

    uint64_t itemGuid = owner_.backpackSlotGuidsRef()[backpackIndex];
    if (itemGuid == 0) {
        itemGuid = owner_.resolveOnlineItemGuid(slot.item.itemId);
    }
    if (itemGuid == 0) {
        LOG_ERROR("auctionSellItem: could not resolve GUID for backpack slot ", backpackIndex);
        return;
    }

    uint32_t stackCount = slot.item.stackCount;
    auto packet = AuctionSellItemPacket::build(auctioneerGuid_, itemGuid, stackCount, bid, buyout, duration,
                                                isPreWotlk());
    owner_.getSocket()->send(packet);
}

void InventoryHandler::auctionSellItems(const std::vector<std::pair<uint64_t, uint32_t>>& sources,
                                        uint32_t bid, uint32_t buyout, uint32_t duration) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || auctioneerGuid_ == 0) return;
    if (sources.empty()) return;
    // Before WotLK the request names one item and no count.
    if (isPreWotlk()) {
        auctionSellItemByGuid(sources.front().first, sources.front().second, bid, buyout, duration);
        return;
    }
    owner_.getSocket()->send(AuctionSellItemPacket::build(auctioneerGuid_, sources, bid, buyout, duration));
}

void InventoryHandler::auctionMultisellStart(std::vector<std::pair<uint64_t, uint32_t>> sources,
                                             uint32_t stackSize, uint32_t stacks, uint32_t bid,
                                             uint32_t buyout, uint32_t duration) {
    // 0x0059f990's several-stack branch: the walk's sources and the request
    // kept, AUCTION_MULTISELL_START with the count, the first post.
    multisell_ = Multisell{true, std::move(sources), stackSize, stacks, stacks, bid, buyout, duration};
    owner_.fireAddonEvent("AUCTION_MULTISELL_START", {std::to_string(stacks)});
    auctionMultisellStep();
}

void InventoryHandler::releaseAuctionSellSlot() {
    // 0x0059a560: only a box holding an item is let go and told
    // (NEW_AUCTION_UPDATE 0x1a1); an empty one says nothing.
    if (!sellBox_.held) return;
    sellBox_ = AuctionSellBox{};
    owner_.fireAddonEvent("NEW_AUCTION_UPDATE", {});
}

void InventoryHandler::auctionMultisellGiveUp() {
    // 0x0059ab20(0): over, the box let go, AUCTION_MULTISELL_FAILURE.
    multisell_ = Multisell{};
    releaseAuctionSellSlot();
    owner_.fireAddonEvent("AUCTION_MULTISELL_FAILURE", {});
}

void InventoryHandler::auctionMultisellStep() {
    // 0x0059ba80: none left - over, the box let go; else one more auction of
    // stackSize, whole sources from the end first, then part of the next
    // (which keeps the rest); sources short of a stack give up.
    if (multisell_.remaining == 0) {
        multisell_ = Multisell{};
        releaseAuctionSellSlot();
        return;
    }
    --multisell_.remaining;
    auto& sources = multisell_.sources;
    uint64_t have = 0;
    for (const auto& src : sources) have += src.second;
    if (have < multisell_.stackSize) {
        auctionMultisellGiveUp();
        return;
    }
    std::vector<std::pair<uint64_t, uint32_t>> parts;
    uint32_t left = multisell_.stackSize;
    while (left > 0 && !sources.empty()) {
        auto& src = sources.back();
        const uint32_t used = std::min(left, src.second);
        parts.emplace_back(src.first, used);
        src.second -= used;
        left -= used;
        if (src.second == 0) sources.pop_back();
    }
    auctionSellItems(parts, multisell_.bid, multisell_.buyout, multisell_.duration);
}

void InventoryHandler::auctionSellItemByGuid(uint64_t itemGuid, uint32_t stackCount, uint32_t bid,
                                             uint32_t buyout, uint32_t duration) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || auctioneerGuid_ == 0) return;
    if (itemGuid == 0) {
        LOG_ERROR("auctionSellItemByGuid: refusing to post with a null item GUID");
        return;
    }
    if (stackCount == 0) stackCount = 1;
    auto packet = AuctionSellItemPacket::build(auctioneerGuid_, itemGuid, stackCount, bid, buyout, duration,
                                                isPreWotlk());
    owner_.getSocket()->send(packet);
}

bool InventoryHandler::canOwnMore(const ItemQueryResponseData& item, uint32_t count, bool speak) {
    const auto& inv = owner_.getInventory();
    if (item.maxCount > 0) {
        uint32_t owned = 0;
        inv.forEachOwned([&](const ItemDef& d) {
            if (d.itemId == item.entry) owned += d.stackCount > 0 ? d.stackCount : 1;
        });
        if (owned + count > static_cast<uint32_t>(item.maxCount)) {
            if (speak) {
                owner_.addUIError(uiText("ERR_ITEM_MAX_COUNT", "You can't carry any more of those items."));
                owner_.playGameErrorSound("ERR_ITEM_MAX_COUNT");
            }
            return false;
        }
    }
    if (item.itemLimitCategory == 0) return true;
    const auto [name, quantity] = itemLimitCategory(owner_, item.itemLimitCategory);
    uint32_t owned = 0;
    inv.forEachOwned([&](const ItemDef& d) {
        if (const auto* info = owner_.getItemInfo(d.itemId);
            info && info->valid && info->itemLimitCategory == item.itemLimitCategory)
            owned += d.stackCount > 0 ? d.stackCount : 1;
    });
    if (owned + count <= quantity) return true;
    if (speak) {
        owner_.addUIError(interfaceFormat("ERR_ITEM_MAX_LIMIT_CATEGORY_COUNT_EXCEEDED_IS", "You can only carry %d %s",
                                          {std::to_string(quantity), name}));
        owner_.playGameErrorSound("ERR_ITEM_MAX_LIMIT_CATEGORY_COUNT_EXCEEDED_IS");
    }
    return false;
}

void InventoryHandler::auctionBid(const AuctionEntry& a, uint32_t bid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || auctioneerGuid_ == 0) return;
    auto refuse = [&](const char* key, const char* enUS) {
        owner_.addUIError(uiText(key, enUS));
        owner_.playGameErrorSound(key);
    };
    // A bid past the buyout is the buyout - there is no other way to buy one
    // out, the same request carries both.
    if (a.buyoutPrice != 0 && a.buyoutPrice < bid) bid = a.buyoutPrice;
    if (bid < a.startBid) {
        refuse("ERR_AUCTION_MIN_BID", "Your bid is below the minimum bid.");
        return;
    }
    if (bid <= a.currentBid) {
        refuse("ERR_AUCTION_HIGHER_BID", "There is already a higher bid on that item.");
        return;
    }
    const uint64_t nextBid = static_cast<uint64_t>(a.currentBid) + a.minBidIncrement;
    if (a.currentBid != 0 && bid < nextBid && (a.buyoutPrice == 0 || bid < a.buyoutPrice)) {
        refuse("ERR_AUCTION_BID_INCREMENT", "Your bid increment is too small.");
        return;
    }
    // Two thousand million copper is as far as a bid goes, short of the next
    // step up from the current one; past it nothing is said or sent.
    constexpr uint32_t kMaxBid = 2000000000u;
    if (bid > kMaxBid && bid > nextBid) return;
    // Raising your own bid costs only the difference.
    const uint64_t cost = a.bidderGuid == owner_.getPlayerGuid() ? bid - a.currentBid : bid;
    if (cost > owner_.getMoneyCopper()) {
        refuse("ERR_NOT_ENOUGH_MONEY", "You don't have enough money.");
        return;
    }
    // The auction's stack must be ownable; a template not yet known asks
    // nothing (0x0067ca30 answering none).
    if (const auto* info = owner_.getItemInfo(a.itemEntry);
        info && info->valid && !canOwnMore(*info, a.stackCount, true))
        return;
    auctionBidSent_ = bid;
    auto packet = AuctionPlaceBidPacket::build(auctioneerGuid_, a.auctionId, bid);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::auctionCancelItem(uint32_t auctionId) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || auctioneerGuid_ == 0) return;
    auto packet = AuctionRemoveItemPacket::build(auctioneerGuid_, auctionId);
    owner_.getSocket()->send(packet);
}

void InventoryHandler::auctionListOwnerItems(uint32_t offset) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || auctioneerGuid_ == 0) return;
    auto packet = AuctionListOwnerItemsPacket::build(auctioneerGuid_, offset);
    owner_.getSocket()->send(packet);
    ownerListWanted_ = false;
    auctionAskedMs_[2] = steadyMs();
    // 0x0059cc50: the sales still to pay out asked for with them, each answer
    // counted.
    if (wireOpcode(Opcode::CMSG_AUCTION_LIST_PENDING_SALES) != 0xFFFF) ++ownerListAnswersDue_;
    requestPendingSales();
}

void InventoryHandler::requestPendingSales() {
    if (auctioneerGuid_ == 0 || wireOpcode(Opcode::CMSG_AUCTION_LIST_PENDING_SALES) == 0xFFFF) return;
    network::Packet pending(wireOpcode(Opcode::CMSG_AUCTION_LIST_PENDING_SALES));
    pending.writeUInt64(auctioneerGuid_);
    owner_.getSocket()->send(pending);
    ++ownerListAnswersDue_;
}

bool InventoryHandler::auctionListMayBeAsked(int list) const {
    return auctionOpen_ && auctionListThrottleAllows(list);
}

bool InventoryHandler::auctionListThrottleAllows(int list) const {
    if (list < 0 || list > 2) return false;
    if (list == 0) return auctionSearchDelayTimer_ <= 0.0f;
    if ((list == 1 ? bidderListAnswersDue_ : ownerListAnswersDue_) > 0) return false;
    const uint64_t asked = auctionAskedMs_[static_cast<size_t>(list)];
    return asked == 0 || steadyMs() - asked >= auctionListDelayMs_;
}

void InventoryHandler::requestOwnerAuctions() {
    if (ownerListWanted_ && auctionListMayBeAsked(2)) auctionListOwnerItems(0);
}

void InventoryHandler::requestBidderAuctions(uint32_t page) {
    if (bidderListWanted_ && auctionListMayBeAsked(1)) auctionListBidderItems(page * 50);
}

void InventoryHandler::auctionBidIs(uint32_t auctionId, uint32_t bid, uint32_t increment, uint64_t bidder,
                                    bool inSearch, bool ownAuction, bool keepTime) {
    const auto tell = [&](AuctionListResult& list, bool itemsDue, const char* event) {
        for (AuctionEntry& e : list.auctions) {
            if (e.auctionId != auctionId) continue;
            e.currentBid = bid;
            e.minBidIncrement = increment;
            e.bidderGuid = bidder;
            if (!keepTime)
                stampAuction(e, static_cast<uint32_t>(std::max<int64_t>(auctionMsLeft(e), 90000)));
            // Not while the list still waits on an item (0x005a0480, 0x005a0790).
            if (!itemsDue && owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()(event, {});
            return;
        }
    };
    // A bid on one of the player's own auctions changes its own row
    // (0x005a0790, told with neither half waiting); else the bid on's.
    if (ownAuction)
        tell(auctionOwnerResults_, !auctionOwnerItemsDue_.empty() || !auctionPendingItemsDue_.empty(),
             "AUCTION_OWNED_LIST_UPDATE");
    else
        tell(auctionBidderResults_, !auctionBidderItemsDue_.empty(), "AUCTION_BIDDER_LIST_UPDATE");
    if (inSearch) tell(auctionBrowseResults_, !auctionBrowseItemsDue_.empty(), "AUCTION_ITEM_LIST_UPDATE");
}

// 0x0059cb70 / 0x0059cc10, the item cache's callbacks a list's rows wait
// with: each answer (found or not) takes its rows off, and the last one
// taken tells the list (12340 also sorts it there - kept in the server's
// order, T339).
void InventoryHandler::auctionItemAnswered(uint32_t itemId) {
    const auto settle = [&](std::vector<uint32_t>& due, const char* event) {
        if (std::erase(due, itemId) == 0 || !due.empty()) return;
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()(event, {});
    };
    settle(auctionBrowseItemsDue_, "AUCTION_ITEM_LIST_UPDATE");
    settle(auctionBidderItemsDue_, "AUCTION_BIDDER_LIST_UPDATE");
    // The own list's two halves wait each on their own count, and the last
    // of both tells it - unless an answer is still due (0x0059cbb0 /
    // 0x0059cbe0 -> 0x0059b9b0).
    const bool owned = std::erase(auctionOwnerItemsDue_, itemId) != 0;
    const bool pending = std::erase(auctionPendingItemsDue_, itemId) != 0;
    if ((owned || pending) && ownerListMayBeTold() && owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("AUCTION_OWNED_LIST_UPDATE", {});
}

// 0x0059f2f0: an auction that is gone is in no list any more; of the own ones,
// the sales still to pay out are asked for again.
void InventoryHandler::forgetAuction(uint32_t auctionId) {
    const auto gone = [auctionId](const AuctionEntry& e) { return e.auctionId == auctionId; };
    const auto fire = [this](const char* event) {
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()(event, {});
    };
    const auto drop = [&](AuctionListResult& list) {
        if (std::erase_if(list.auctions, gone) == 0) return false;
        if (list.totalCount > 0) --list.totalCount;
        return true;
    };
    // Told only when the list waits on no item (0x0059f2f0).
    if (drop(auctionBrowseResults_) && auctionBrowseItemsDue_.empty()) fire("AUCTION_ITEM_LIST_UPDATE");
    if (drop(auctionOwnerResults_)) requestPendingSales();
    if (drop(auctionBidderResults_) && auctionBidderItemsDue_.empty()) fire("AUCTION_BIDDER_LIST_UPDATE");
}

void InventoryHandler::replaceOwnerRows(std::vector<AuctionEntry> rows, bool pending) {
    ownerListAnswersDue_ = std::max(ownerListAnswersDue_ - 1, 0);
    auto& list = auctionOwnerResults_.auctions;
    std::erase_if(list, [pending](const AuctionEntry& e) { return e.pendingSale == pending; });
    // 0x0059e480 / 0x0059e880: this half's old waits are given up, and each
    // new row whose item is not known waits on it (0x0067ca30).
    std::vector<uint32_t>& due = pending ? auctionPendingItemsDue_ : auctionOwnerItemsDue_;
    due.clear();
    for (auto& row : rows) {
        if (!owner_.itemInfoCacheRef().contains(row.itemEntry)) due.push_back(row.itemEntry);
        owner_.ensureItemInfo(row.itemEntry);
        if (row.timeLeftGivenMs == 0) stampAuction(row, row.timeLeftMs);
        list.push_back(std::move(row));
    }
    if (ownerListMayBeTold() && owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("AUCTION_OWNED_LIST_UPDATE", {});
}

void InventoryHandler::handleAuctionPendingSales(network::Packet& packet) {
    // 0x0059e880: a count, then each a subject, a body, two words and the
    // days the money is from coming.
    if (!packet.hasRemaining(4)) return;
    const uint32_t count = packet.readUInt32();
    std::vector<AuctionEntry> rows;
    for (uint32_t i = 0; i < count && packet.hasData(); ++i) {
        auction_pending::Mail mail;
        mail.subject = packet.readString();
        mail.body = packet.readString();
        if (!packet.hasRemaining(12)) break;
        (void)packet.readUInt32();
        (void)packet.readUInt32();
        mail.daysLeft = packet.readFloat();
        if (auto row = auction_pending::row(mail, owner_.getPlayerGuid())) rows.push_back(std::move(*row));
    }
    replaceOwnerRows(std::move(rows), /*pending=*/true);
}

void InventoryHandler::auctionListBidderItems(uint32_t offset) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || auctioneerGuid_ == 0) return;
    // With those outbid on (0x0059ce50).
    std::vector<uint32_t> outbid;
    for (const auto& [house, id] : auctionsOutbid_)
        if (auctionHouseId_ == 0 || house == auctionHouseId_) outbid.push_back(id);
    auto packet = AuctionListBidderItemsPacket::build(auctioneerGuid_, offset, outbid);
    owner_.getSocket()->send(packet);
    ++bidderListAnswersDue_;
    bidderListWanted_ = false;
    bidderListOffset_ = offset;
    auctionAskedMs_[1] = steadyMs();
}

void InventoryHandler::handleAuctionHello(network::Packet& packet) {
    // Through the parser and the opener rather than reading and setting inline.
    // Both existed and neither had a caller: this read the same two fields a
    // second time and set the same state a second time, so the packet's layout
    // was written down twice and openAuctionHouse was dead code that looked
    // live. The parser also reads the trailing enabled byte, which is in the
    // WotLK packet and not the vanilla one - this did not, and would have
    // needed the same expansion difference written a second time to.
    AuctionHelloData data;
    if (!AuctionHelloParser::parse(packet, data)) return;
    if (data.enabled == 0) {
        // That byte is the house's answer and not a formality: 0x0059ff40 opens
        // the window only when it is non-zero. A zero never reaches 0x0059f000,
        // so the client takes no interaction object (that is 0x0051fce0, called
        // from inside 0x0059f000 - which is also why the gossip window stays
        // standing, its close being part of that), keeps no house id, and raises
        // no AUCTION_HOUSE_SHOW (415). What it raises instead is
        // AUCTION_HOUSE_DISABLED (670) with no argument at all, and
        // uiparent.lua:955 answers that with StaticPopup_Show
        // ("AUCTION_HOUSE_DISABLED"): the house is closed at the moment, try
        // again later. A realm that would not open the house showed it open here
        // with nothing in it, over a gossip window the real client never closed.
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("AUCTION_HOUSE_DISABLED", {});
        return;
    }
    openAuctionHouse(data.auctioneerGuid, data.auctionHouseId);
    if (owner_.isGossipWindowOpen()) owner_.closeGossip();   // if 0x00512e60 has not already
}

void InventoryHandler::handleAuctionListResult(network::Packet& packet) {
    takeAuctionList(packet, AuctionResultTarget::BROWSE);
}

// Which list it is, its opcode says (0x0059e160, 0x0059e480,
// 0x0059ecd0), not what was asked for last: a
// bid's own asking took a search's answer that came after it.
void InventoryHandler::takeAuctionList(network::Packet& packet, AuctionResultTarget target) {
    AuctionListResult result;
    // Vanilla sends a single enchantId; TBC inspects 6 enchant slots per item,
    // WotLK 7 (PRISMATIC_ENCHANTMENT_SLOT joined the inspected range in 3.x).
    const int enchantSlots = isClassicLikeExpansion() ? 1 : (isPreWotlk() ? 6 : 7);
    if (!AuctionListResultParser::parse(packet, result, enchantSlots)) return;
    for (auto& e : result.auctions) stampAuction(e, e.timeLeftMs);

    // How long before another search may be sent - the server's own figure,
    // which every list result carries and which was parsed and then dropped.
    // AzerothCore's AUCTION_SEARCH_DELAY is 300, in milliseconds; the guess it
    // replaces was five whole seconds, so the Search button sat dead for about
    // seventeen times longer than the server ever asked for, and paging
    // through results crawled.
    //
    // A zero means the field was not sent at all rather than "no wait" -
    // Classic and TBC end the packet before it - so the old guess stays as the
    // floor for those, where an unthrottled client is what the server would
    // have to defend itself against.
    if (result.searchDelay > 0) {
        auctionSearchDelayTimer_ = static_cast<float>(result.searchDelay) / 1000.0f;
        auctionListDelayMs_ = result.searchDelay;
    }

    if (target == AuctionResultTarget::OWNER) {
        auctionOwnerResults_.totalCount = result.totalCount;
        auctionOwnerResults_.searchDelay = result.searchDelay;
        replaceOwnerRows(std::move(result.auctions), /*pending=*/false);
    } else {
        // 0x0059e160 / 0x0059ecd0: the last list's waits are given up; each
        // row whose item is not known waits on it (0x0067ca30), and the
        // list's event comes now only when none waits - else with the last
        // answer (auctionItemAnswered).
        const bool bidder = target == AuctionResultTarget::BIDDER;
        std::vector<uint32_t>& due = bidder ? auctionBidderItemsDue_ : auctionBrowseItemsDue_;
        due.clear();
        for (const auto& e : result.auctions)
            if (!owner_.itemInfoCacheRef().contains(e.itemEntry)) due.push_back(e.itemEntry);
        if (bidder) {
            bidderListAnswersDue_ = std::max(bidderListAnswersDue_ - 1, 0);
            // More of them than sent: another page may be asked for (0x0059ecd0).
            if (result.auctions.size() != result.totalCount) bidderListWanted_ = true;
            auctionBidderResults_ = std::move(result);
        } else {
            auctionBrowseResults_ = std::move(result);
        }
        if (due.empty() && owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()(bidder ? "AUCTION_BIDDER_LIST_UPDATE" : "AUCTION_ITEM_LIST_UPDATE", {});
    }

    // Ensure item info for all entries
    auto ensureEntries = [this](const AuctionListResult& r) {
        for (const auto& e : r.auctions) {
            owner_.ensureItemInfo(e.itemEntry);
            if (e.ownerGuid != 0) owner_.queryPlayerName(e.ownerGuid);
        }
    };
    if (target == AuctionResultTarget::OWNER) ensureEntries(auctionOwnerResults_);
    else if (target == AuctionResultTarget::BIDDER) ensureEntries(auctionBidderResults_);
    else ensureEntries(auctionBrowseResults_);
}

void InventoryHandler::handleAuctionOwnerListResult(network::Packet& packet) {
    takeAuctionList(packet, AuctionResultTarget::OWNER);
}

void InventoryHandler::handleAuctionBidderListResult(network::Packet& packet) {
    takeAuctionList(packet, AuctionResultTarget::BIDDER);
}

void InventoryHandler::handleAuctionCommandResult(network::Packet& packet) {
    if (!packet.hasRemaining(12)) return;
    uint32_t auctionId = packet.readUInt32();
    uint32_t action = packet.readUInt32();
    uint32_t error  = packet.readUInt32();

    // 0x0059ffb0's lines, all of them the game error table's: ERR_AUCTION_
    // STARTED, _REMOVED and _BID_PLACED in system chat for the three actions
    // going through, and a red line for each refusal. This printed "Auction
    // sell successful." and "Auction bid/buyout failed: Bid too low." in
    // English - with the refusals numbered as the server does not number
    // them - red and in chat both.
    // 0x0059ffb0: a refused post gives a multisell up; a taken one counts
    // and posts the next.
    if (multisell_.active && action == 0 && error != 0) auctionMultisellGiveUp();
    if (error == 0) {
        if (action == 0) {
            if (multisell_.active) {
                owner_.fireAddonEvent("AUCTION_MULTISELL_UPDATE",
                                      {std::to_string(multisell_.total - multisell_.remaining),
                                       std::to_string(multisell_.total)});
                auctionMultisellStep();
            }
            owner_.addSystemChatMessage(uiText("ERR_AUCTION_STARTED", "Auction created."));
            ownerListWanted_ = true;
            if (ownerListAnswersDue_ < 1) auctionListOwnerItems(0);
        } else if (action == 1) {
            owner_.addSystemChatMessage(uiText("ERR_AUCTION_REMOVED", "Auction cancelled."));
            // 0x0059ffb0: the item comes back by mail, so the mail is looked
            // at again (0x005704d0(0)) before the auction leaves the lists.
            checkForMail(0.0f);
            forgetAuction(auctionId);
        } else if (action == 2) {
            owner_.addSystemChatMessage(uiText("ERR_AUCTION_BID_PLACED", "Bid accepted."));
            // What is bid on asked for again, and the row of the search as it
            // is now: the bid, the next step, the player's, a minute and a
            // half left at the least.
            const uint32_t increment = packet.hasRemaining(4) ? packet.readUInt32() : 0;
            std::erase_if(auctionsOutbid_, [auctionId](const auto& o) { return o.second == auctionId; });
            bidderListWanted_ = true;
            auctionListBidderItems(bidderListOffset_);
            for (AuctionEntry& e : auctionBrowseResults_.auctions) {
                if (e.auctionId != auctionId) continue;
                e.currentBid = auctionBidSent_;
                e.minBidIncrement = increment;
                e.bidderGuid = owner_.getPlayerGuid();
                stampAuction(e, static_cast<uint32_t>(std::max<int64_t>(auctionMsLeft(e), 90000)));
                if (auctionBrowseItemsDue_.empty() && owner_.addonEventCallbackRef())
                    owner_.addonEventCallbackRef()("AUCTION_ITEM_LIST_UPDATE", {});
                break;
            }
            // A bid taken, the player waves: CMSG_EMOTE with ONESHOT_WAVE (3)
            // at the end of 0x0059ffb0's bid branch.
            if (owner_.getSocket() && wireOpcode(Opcode::CMSG_EMOTE) != 0xFFFF) {
                constexpr uint32_t kEmoteOneshotWave = 3;
                network::Packet wave(wireOpcode(Opcode::CMSG_EMOTE));
                wave.writeUInt32(kEmoteOneshotWave);
                owner_.getSocket()->send(wave);
            }
        }
        // T417: no PLAYER_MONEY here - 0x0059ffb0 raises none; the money
        // event comes with the coinage field alone, and this one made two
        // per post, bid or cancel. The bags' diff stays (it raises only
        // what changed).
        fireBagUpdates();
    } else {
        GameErrorText err;
        switch (error) {
            case 1: {
                // An inventory refusal, which carries its own code.
                const uint8_t equipError = packet.hasRemaining(4)
                    ? static_cast<uint8_t>(packet.readUInt32()) : 0;
                err = inventoryChangeError(equipError);
                break;
            }
            case 3:  err = {"ERR_NOT_ENOUGH_MONEY", "You don't have enough money."}; break;
            case 4:  err = {"ERR_ITEM_NOT_FOUND", "The item was not found."}; break;
            case 5:
                // With who bid, how much, and the next step.
                if (packet.hasRemaining(16)) {
                    const uint64_t bidder = packet.readUInt64();
                    const uint32_t bid = packet.readUInt32();
                    const uint32_t increment = packet.readUInt32();
                    // 0x0059ffb0 case 5 leaves the rows' time as it is, and
                    // tells the search's row (AUCTION_ITEM_LIST_UPDATE) before
                    // the bid on's (AUCTION_BIDDER_LIST_UPDATE).
                    for (AuctionEntry& e : auctionBrowseResults_.auctions) {
                        if (e.auctionId != auctionId) continue;
                        e.currentBid = bid;
                        e.minBidIncrement = increment;
                        e.bidderGuid = bidder;
                        if (auctionBrowseItemsDue_.empty() && owner_.addonEventCallbackRef())
                            owner_.addonEventCallbackRef()("AUCTION_ITEM_LIST_UPDATE", {});
                        break;
                    }
                    auctionBidIs(auctionId, bid, increment, bidder, /*inSearch=*/false,
                                 /*ownAuction=*/false, /*keepTime=*/true);
                }
                err = {"ERR_AUCTION_HIGHER_BID", "There is already a higher bid on that item."};
                break;
            case 7:  err = {"ERR_AUCTION_BID_INCREMENT", "Your bid increment is too small."}; break;
            case 10: err = {"ERR_AUCTION_BID_OWN", "You cannot bid on your own auction."}; break;
            case 13: err = {"ERR_RESTRICTED_ACCOUNT", "Starter Edition accounts can't perform that action"}; break;
            default: err = {"ERR_AUCTION_DATABASE_ERROR", "Internal auction error."}; break;
        }
        if (err.key) owner_.addUIError(uiText(err.key, err.enUS));
        if (err.key) owner_.playGameErrorSound(err.key);
    }
}

// ============================================================
// Item Text
// ============================================================

void InventoryHandler::queryItemText(uint64_t itemGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_ITEM_TEXT_QUERY));
    pkt.writeUInt64(itemGuid);
    owner_.getSocket()->send(pkt);
    // The read has started. The frame answers this by clearing the page and
    // picking the material's text colour, before any words have arrived -
    // which is why it is a separate event from ITEM_TEXT_READY and not a
    // duplicate of it.
    owner_.fireAddonEvent("ITEM_TEXT_BEGIN", {});
}

void InventoryHandler::dropItemText() {
    // ITEM_TEXT_CLOSED is GameHandler::closeItemText's: it is one event for the
    // letter's text and the book together (0x0058a1a0).
    itemTextOpen_ = false;
}

void InventoryHandler::handleItemTextQueryResponse(network::Packet& packet) {
    // 0x00635a40: a byte first, the rest only when it is 0 - the item's guid
    // and then its text (8000 bytes at most), kept by the item (0x0067f680).
    // Read as a bare string, the WotLK answer was its leading 0: empty.
    // Before WotLK the answer is the text's id and the text.
    if (isActiveExpansion("wotlk")) {
        if (!packet.hasRemaining(1) || packet.readUInt8() != 0) return;
        if (!packet.hasRemaining(8)) return;
        packet.readUInt64();
    } else if (packet.hasRemaining(4)) {
        packet.readUInt32();
    }
    if (!packet.hasRemaining(1)) return;
    std::string text = packet.readString();
    if (!text.empty()) {
        itemText_ = std::move(text);
        itemTextOpen_ = true;
        // ITEM_TEXT_READY is what the reading frame answers by asking for the
        // page it has just been told about. Without it the text arrived, was
        // stored, and only this client's own window ever showed it.
        owner_.fireAddonEvent("ITEM_TEXT_READY", {});
    }
}

// ============================================================
// Trade
// ============================================================

void InventoryHandler::acceptTradeRequest() {
    if (tradeStatus_ != TradeStatus::PendingIncoming) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = BeginTradePacket::build();
    owner_.getSocket()->send(packet);
}

void InventoryHandler::declineTradeRequest() {
    if (tradeStatus_ != TradeStatus::PendingIncoming) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = CancelTradePacket::build();
    owner_.getSocket()->send(packet);
    resetTradeState();
}

/// TRADE_ACCEPT_UPDATE(playerState, targetState) - 1 for accepted, 0 for not.
///
/// TradeFrame_SetAcceptState reads both: the first decides whether the player's
/// half is highlighted and whether the trade button is enabled, the second does
/// the same for the target's. Fired with neither, both read nil, the highlights
/// stayed off and the trade button stayed enabled after accepting.
void InventoryHandler::fireTradeAcceptUpdate() {
    if (!owner_.addonEventCallbackRef()) return;
    owner_.addonEventCallbackRef()("TRADE_ACCEPT_UPDATE",
                                   {tradeSelfAccepted_ ? "1" : "0",
                                    tradePartnerAccepted_ ? "1" : "0"});
}

void InventoryHandler::acceptTrade() {
    // Open *or* Accepted. The status becomes Accepted the moment the partner
    // presses accept, and requiring Open meant that whoever pressed second
    // could not press at all - the trade sat with one acceptance in it and no
    // way to add the other.
    if (!isTradeOpen()) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = AcceptTradePacket::build(tradeStateIndex_[1]);
    owner_.getSocket()->send(packet);
    tradeSelfAccepted_ = true;
    fireTradeAcceptUpdate();
}

void InventoryHandler::unacceptTrade() {
    // Only where there is one of *ours* to take back. The status says the
    // trade has an acceptance in it, and TradeStatus::Accepted is set when the
    // partner accepts - gating on that let the player withdraw an acceptance
    // they had never made, and stopped them withdrawing one they had.
    if (!tradeSelfAccepted_) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = UnacceptTradePacket::build();
    owner_.getSocket()->send(packet);
    tradeSelfAccepted_ = false;
    fireTradeAcceptUpdate();
}

void InventoryHandler::takeBackTradeAccepts() {
    // 0x00586930 (SMSG_TRADE_STATUS 7 BACK_TO_TRADE, and first thing of every
    // offer 0x00586dc0): the player's own accept cleared - TRADE_ACCEPT_UPDATE
    // (0, partner's) and CMSG_UNACCEPT_TRADE (0x00703fd0) - then the
    // partner's - TRADE_ACCEPT_UPDATE (mine, 0); each only where it was set.
    // (Its 0x005191c0(7) gate is the trial-account check; it lets a normal
    // account through.)
    if (tradeSelfAccepted_) {
        tradeSelfAccepted_ = false;
        fireTradeAcceptUpdate();
        if (owner_.getState() == WorldState::IN_WORLD && owner_.getSocket())
            owner_.getSocket()->send(UnacceptTradePacket::build());
    }
    if (tradePartnerAccepted_) {
        tradePartnerAccepted_ = false;
        fireTradeAcceptUpdate();
    }
    if (tradeStatus_ == TradeStatus::Accepted) tradeStatus_ = TradeStatus::Open;
}

void InventoryHandler::cancelTrade() {
    if (tradeStatus_ == TradeStatus::None) return;
    if (owner_.getState() == WorldState::IN_WORLD && owner_.getSocket()) {
        auto packet = CancelTradePacket::build();
        owner_.getSocket()->send(packet);
    }
    resetTradeState();
}

void InventoryHandler::sendCancelTrade() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = CancelTradePacket::build();
    owner_.getSocket()->send(packet);
}

void InventoryHandler::sendBeginTrade() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = BeginTradePacket::build();
    owner_.getSocket()->send(packet);
}

// 0x00587940: PLAYER_TRADE_MONEY unless the last window closed on a completed
// trade (0xbfa678); with a window open (partner 0xbfa658) it is ended here -
// the partner let go as the interaction object (0x00518d50), the flag
// cleared, TRADE_CLOSED (0x132) - and CMSG_CANCEL_TRADE goes in every case
// (0x00704040), also with no trade at all.
void InventoryHandler::closeTrade() {
    if (!tradeClosedComplete_ && owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("PLAYER_TRADE_MONEY", {});
    if (isTradeOpen()) {
        const uint64_t peer = tradePeerGuid_;
        resetTradeState();
        tradeClosedComplete_ = false;
        if (peer != 0 && owner_.getInteractionObject() == peer) owner_.setInteractionObject(0);
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("TRADE_CLOSED", {});
    }
    sendCancelTrade();
}

void InventoryHandler::setTradeItem(uint8_t tradeSlot, uint8_t srcBag, uint8_t srcSlot, bool sayItemChanged) {
    if (tradeStatus_ != TradeStatus::Open) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // A bag with anything in it, or one worn in a bag slot, is not traded
    // (0x005877b0, 0x005879d0): ERR_TRADE_BAG / ERR_TRADE_EQUIPPED_BAG.
    if (const char* key = tradeBagRefusal(srcBag, srcSlot)) {
        const bool full = std::string_view(key) == "ERR_TRADE_BAG";
        owner_.addUIError(interfaceString(key, full ? "You can't trade non-empty bags."
                                                    : "You can't trade equipped bags."));
        owner_.playGameErrorSound(key);
        return;
    }
    auto packet = SetTradeItemPacket::build(tradeSlot, srcBag, srcSlot);
    owner_.getSocket()->send(packet);
    if (tradeSlot < TRADE_SLOT_COUNT) myTradeItemGuids_[tradeSlot] = itemGuidAtWire(srcBag, srcSlot);
    // The slot that is not traded (0x005869a0, slot 7): TRADE_POTENTIAL_BIND_ENCHANT
    // says whether enchanting what is put there would bind it for good.
    if (tradeSlot == TRADE_SLOT_NONTRADED)
        owner_.fireAddonEvent("TRADE_POTENTIAL_BIND_ENCHANT",
                              {eventBool(enchantWouldBind(myTradeItemGuids_[tradeSlot]))});
    // 0x005869a0 keeps the item's guid for the slot (0xbfa620) - the own half
    // of the window is drawn from that item (0x00587eb0), the realm never
    // sends this side's offer back (T553) - and says so: TRADE_PLAYER_ITEM_CHANGED
    // (0x136) with slot + 1.
    if (sayItemChanged && tradeSlot < TRADE_SLOT_COUNT)
        owner_.fireAddonEvent("TRADE_PLAYER_ITEM_CHANGED", {std::to_string(tradeSlot + 1)});
}

const char* InventoryHandler::tradeBagRefusal(uint8_t bag, uint8_t slot) const {
    const uint64_t guid = itemGuidAtWire(bag, slot);
    if (guid == 0) return nullptr;
    const auto it = owner_.containerContentsRef().find(guid);
    if (it == owner_.containerContentsRef().end()) return nullptr;   // not a container
    for (uint32_t i = 0; i < it->second.numSlots && i < it->second.slotGuids.size(); ++i)
        if (it->second.slotGuids[i] != 0) return "ERR_TRADE_BAG";
    if (bag == 0xFF && slot >= Inventory::FIRST_BAG_EQUIP_SLOT && slot < Inventory::FIRST_BAG_EQUIP_SLOT + 4)
        return "ERR_TRADE_EQUIPPED_BAG";
    return nullptr;
}

bool InventoryHandler::itemBoundByEnchant(uint64_t itemGuid) const {
    const auto& online = owner_.onlineItemsRef();
    const auto it = online.find(itemGuid);
    if (itemGuid == 0 || it == online.end()) return false;
    const auto info = owner_.itemInfoCacheRef().find(it->second.entry);
    if (info != owner_.itemInfoCacheRef().end() && (info->second.itemFlags & 0x2000u) != 0) return false;
    for (uint32_t enchant : it->second.enchantIds)
        if (enchant != 0 && owner_.enchantSoulbinds(enchant)) return true;
    return false;
}

bool InventoryHandler::itemBound(uint64_t itemGuid) const {
    const auto& online = owner_.onlineItemsRef();
    const auto it = online.find(itemGuid);
    if (itemGuid == 0 || it == online.end()) return false;
    return (it->second.flags & 0x1u) != 0 || itemBoundByEnchant(itemGuid);
}

bool InventoryHandler::itemBoundForTrade(uint64_t itemGuid) const {
    if (!itemBound(itemGuid)) return false;
    const auto& item = owner_.onlineItemsRef().find(itemGuid)->second;
    if ((item.flags & 0x100u) == 0) return true;
    // Still tradeable while fewer than two hours of the player's played
    // time have passed since it was made (0x006cf440, 0 before any came).
    const int64_t played = std::max<int64_t>(owner_.playedTimeNow(), 0);
    return static_cast<int64_t>(item.createPlayedTime) - played <= -7200;
}

bool InventoryHandler::enchantWouldBind(uint64_t itemGuid) const {
    // 0x00708520 and not 0x00709550: soulbound (ITEM_FIELD_FLAGS 0x1) but
    // still tradeable - flagged 0x100, and fewer than two hours of the
    // player's played time since it was made (0x00708b40, 0x006cf440, which
    // reads as 0 before any played time has come) - and carrying no enchant
    // that binds of its own (0x007073e0, SpellItemEnchantment Flags 1).
    const auto& online = owner_.onlineItemsRef();
    const auto it = online.find(itemGuid);
    if (itemGuid == 0 || it == online.end()) return false;
    const auto& item = it->second;
    if ((item.flags & 0x1u) == 0 || (item.flags & 0x100u) == 0) return false;
    for (uint32_t enchant : item.enchantIds)
        if (owner_.enchantSoulbinds(enchant)) return false;
    const int64_t played = std::max<int64_t>(owner_.playedTimeNow(), 0);
    return static_cast<int64_t>(item.createPlayedTime) - played > -7200;
}

bool InventoryHandler::itemInTrade(uint64_t itemGuid) const {
    if (itemGuid == 0 || tradePeerGuid_ == 0) return false;
    return std::find(myTradeItemGuids_.begin(), myTradeItemGuids_.end(), itemGuid) != myTradeItemGuids_.end();
}

void InventoryHandler::clearTradeItem(uint8_t tradeSlot) {
    if (tradeStatus_ != TradeStatus::Open) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = ClearTradeItemPacket::build(tradeSlot);
    owner_.getSocket()->send(packet);
    if (tradeSlot < TRADE_SLOT_COUNT) myTradeItemGuids_[tradeSlot] = 0;
    // Emptied, the slot that is not traded says no (0x00586aa0).
    if (tradeSlot == TRADE_SLOT_NONTRADED)
        owner_.fireAddonEvent("TRADE_POTENTIAL_BIND_ENCHANT", {eventBool(false)});
    // 0x005869a0 with no item: the slot's guid zeroed, TRADE_PLAYER_ITEM_CHANGED.
    if (tradeSlot < TRADE_SLOT_COUNT)
        owner_.fireAddonEvent("TRADE_PLAYER_ITEM_CHANGED", {std::to_string(tradeSlot + 1)});
}

void InventoryHandler::setTradeGold(uint64_t amount) {
    // 0x007043c0: no trade-state test - the realm judges.  With the player
    // object in hand, the amount goes out only when it is at most the
    // player's coinage, and becomes the own trade gold at once (0x00ca0b74).
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (amount > owner_.getMoneyCopper()) return;
    auto packet = SetTradeGoldPacket::build(static_cast<uint32_t>(amount));
    owner_.getSocket()->send(packet);
    myTradeGold_ = amount;
}

void InventoryHandler::resetTradeState() {
    tradeStatus_ = TradeStatus::None;
    tradePeerGuid_ = 0;
    tradeInitiated_ = false;
    tradePeerName_.clear();
    myTradeSlots_ = {};
    myTradeItemGuids_ = {};
    peerTradeSlots_ = {};
    myTradeGold_ = 0;
    peerTradeGold_ = 0;
    // The item used on the partner's slot 7 is let go with the window
    // (0x005870a0 on a close, 0x00587940, 0x005880c0).
    tradeEnchantItemGuid_ = 0;
    // The client zeroes both enchant spells where it opens the window (0x007044a0
    // case 2, alongside the memset of the seven slots); either way the next
    // offer brings its own.
    tradeEnchantSpell_[0] = 0;
    tradeEnchantSpell_[1] = 0;
    // And what was announced of them.  The client zeroes the display it
    // compares against beside the slots themselves (0x005870a0, which clears
    // 0xbfa400 through 0xbfa674 when the window opens and when it closes), so
    // the next trade starts with nothing announced rather than with the last
    // one's rows still matching.
    shownTradeSlots_[0] = {};
    shownTradeSlots_[1] = {};
    shownTradeEnchantSpell_[0] = 0;
    shownTradeEnchantSpell_[1] = 0;
    tradeSelfAccepted_ = false;
    tradePartnerAccepted_ = false;
}

void InventoryHandler::handleTradeStatus(network::Packet& packet) {
    if (!packet.hasRemaining(4)) return;
    uint32_t status = packet.readUInt32();
    LOG_WARNING("SMSG_TRADE_STATUS: status=", status, " size=", packet.getSize());
    // What each status says is 0x005873e0's choice, from the game error table:
    // a red line for most, the yellow one for a trade cancelled or complete,
    // and system chat for the ones that name the other player. The rest -
    // the request, the window opening, an acceptance - say nothing; FrameXML
    // shows the request popup itself on TRADE_REQUEST. This printed its own
    // English for nearly every status: "Trade opened.", "Trade partner
    // accepted.", "Trade failed: player is busy.", "X wants to trade with
    // you."
    auto error = [this](const char* key, const char* enUS) {
        owner_.addUIError(uiText(key, enUS));
        owner_.playGameErrorSound(key);
    };
    switch (status) {
        // The codes are AzerothCore's TradeStatus enum, checked against
        // SharedDefines.h rather than against the names that used to be here.
        // Two of those names were on the wrong cases and they were the two that
        // matter: 7 is BACK_TO_TRADE, the trade returning to editing because
        // somebody took their acceptance back, and 8 is TRADE_COMPLETE. Read
        // the other way round, every finished trade left the window open with
        // stale bags and no money update, and a partner un-accepting closed the
        // window announcing "Trade complete".
        case 0:   // BUSY
        case 5:   // BUSY_2
            // ERR_PLAYER_BUSY_S, naming whom the trade was with - only when
            // there is someone to name.
            if (const std::string& who = tradePeerName_.empty() ? tradeRequestName() : tradePeerName_;
                !who.empty())
                owner_.addSystemChatMessage(interfaceFormat("ERR_PLAYER_BUSY_S",
                    "%s is busy right now.", {who}));
            resetTradeState();
            break;
        case 1: { // BEGIN_TRADE - someone is asking
            // 0x007044a0: to the one who asked, it is answered busy
            // (CMSG_BUSY_TRADE, 0x00703e70) and the partner kept.
            if (tradeInitiated_) {
                if (owner_.getSocket()) {
                    network::Packet busy(wireOpcode(Opcode::CMSG_BUSY_TRADE));
                    owner_.getSocket()->send(busy);
                }
                break;
            }
            if (packet.hasRemaining(8))
                tradePeerGuid_ = packet.readUInt64();
            // Someone on the ignore list is answered before anything else:
            // CMSG_IGNORE_TRADE (0x005873e0 -> 0x00703ee0), no window, no line.
            if (tradePeerGuid_ != 0 && owner_.ignoreListGuidsRef().count(tradePeerGuid_) != 0) {
                if (owner_.getSocket() && wireOpcode(Opcode::CMSG_IGNORE_TRADE) != 0xFFFF) {
                    network::Packet ignore(wireOpcode(Opcode::CMSG_IGNORE_TRADE));
                    owner_.getSocket()->send(ignore);
                }
                resetTradeState();
                break;
            }
            // 0x005873e0 case 1 then needs the one asking as a player it
            // knows (0x004d4db0, type 0x10) - without one it says nothing at
            // all - and answers busy (CMSG_BUSY_TRADE, 0x00703e70) when that
            // player is dead or a ghost (vtable +0x128), a cinematic is playing
            // (0x00bd07fc), this player has lost control (0x00bcfb8c, the flag
            // behind PLAYER_CONTROL_LOST) or an auction house is open
            // (0x00c0f3e8, the auctioneer).
            {
                const auto asker = owner_.getEntityManager().getEntity(tradePeerGuid_);
                if (!asker || asker->getType() != ObjectType::PLAYER) {
                    resetTradeState();
                    break;
                }
                const uint16_t pf = fieldIndex(UF::PLAYER_FLAGS);
                const bool askerDead = static_cast<const Unit&>(*asker).getHealth() == 0 ||
                                       (pf != 0xFFFF && (asker->getField(pf) & 0x10u) != 0);
                if (askerDead || owner_.inCinematic() || !owner_.isServerMovementAllowed() || auctionOpen_) {
                    if (owner_.getSocket()) {
                        network::Packet busy(wireOpcode(Opcode::CMSG_BUSY_TRADE));
                        owner_.getSocket()->send(busy);
                    }
                    resetTradeState();
                    break;
                }
            }
            tradeStatus_ = TradeStatus::PendingIncoming;
            // Resolve name
            auto nit = owner_.getPlayerNameCache().find(tradePeerGuid_);
            if (nit != owner_.getPlayerNameCache().end()) tradePeerName_ = nit->second;
            else tradePeerName_ = uiText("UNKNOWNOBJECT", "Unknown");
            // Block Trades, which the panel offers and nothing read: every
            // request opened a window whatever it said. Refused before the
            // window, and said in chat as the real client says it -
            // ERR_TRADE_BLOCKED_S (0x005873e0).
            // Refused as busy (CMSG_BUSY_TRADE, 0x00703e70), not cancelled:
            // the one asking hears that this player is busy.
            if (addons::storedCVarValue("blockTrades", "0") != "0") {
                owner_.addSystemChatMessage(interfaceFormat("ERR_TRADE_BLOCKED_S",
                    "%s has requested to trade. You have refused.", {tradePeerName_}));
                if (owner_.getState() == WorldState::IN_WORLD && owner_.getSocket()) {
                    network::Packet busy(wireOpcode(Opcode::CMSG_BUSY_TRADE));
                    owner_.getSocket()->send(busy);
                }
                resetTradeState();
                break;
            }
            // Otherwise 12340 takes the trade at once: 0x005873e0 case 1
            // sends CMSG_BEGIN_TRADE itself (0x00703e00) and raises nothing -
            // no TRADE_REQUEST, so FrameXML's "wants to trade" popup never
            // asks; the window opens on the realm's OPEN_WINDOW (status 2).
            acceptTradeRequest();
            break;
        }
        case 2:   // OPEN_WINDOW
            tradeStatus_ = TradeStatus::Open;
            tradeClosedComplete_ = false;   // 0x005870a0 with a partner: 0xbfa678 = 0
            tradeStateIndex_[0] = tradeStateIndex_[1] = 1;  // 0x007044a0 case 2
            // ...and the trade's id with them (0xca0b68).
            tradeId_ = packet.hasRemaining(4) ? packet.readUInt32() : 0;
            tradeSelfAccepted_ = false;
            tradePartnerAccepted_ = false;
            // The table starts empty.  Status 2 (0x007044a0 case 2) zeroes the
            // row store of both halves - _memset(0xca0b80, 0, 0x460), all
            // fourteen rows - along with the gold each side has down
            // (0xca0b74, 0xca0b78) and both enchant spells (0xca0ff0,
            // 0xca0ff4), and 0x005870a0 clears beside them the mirrored display
            // the window answers from (0xbfa400 through 0xbfa5d8) and this
            // half's item guids and counts (0xbfa5dc through 0xbfa654).  Status
            // 8 zeroes the rows and the gold the same way when a trade
            // completes, which is what keeps a finished trade from leaving
            // anything behind.
            //
            // It does leave something behind here.  The reset that closes a
            // window is not reached by a completed trade - the final
            // SMSG_TRADE_STATUS_EXTENDED may arrive after the completion and
            // reads the state - and here the rows are exactly what the window
            // answers from.  So the next window opened showing the last trade's
            // items in both halves, with their names, quantities and links, and
            // this player still holding the gold they had put down, for as long
            // as the realm stayed quiet about those slots.
            myTradeSlots_ = {};
            myTradeItemGuids_ = {};
            peerTradeSlots_ = {};
            myTradeGold_ = 0;
            peerTradeGold_ = 0;
            tradeEnchantSpell_[0] = 0;
            tradeEnchantSpell_[1] = 0;
            shownTradeSlots_[0] = {};
            shownTradeSlots_[1] = {};
            shownTradeEnchantSpell_[0] = 0;
            shownTradeEnchantSpell_[1] = 0;
            // TRADE_SHOW opens with the other player (0x005873e0 ->
            // 0x005870a0 -> 0x0051fce0): the one who asked, or the one
            // asked (0x00703c10, set by 0x00703cf0 or BEGIN_TRADE).
            if (tradePeerGuid_ != 0) owner_.setInteractionObject(tradePeerGuid_, go_interaction::Window::Trade);
            if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("TRADE_SHOW", {});
            break;
        case 3: { // TRADE_CANCELED
            // TRADE_CLOSED only for a window still open (0x005873e0 ->
            // 0x005870a0): one this client closed itself has said so already.
            // TRADE_REQUEST_CANCEL first, which takes down a request popup
            // still asking, then ERR_TRADE_CANCELLED on the yellow line.
            // Before all that the packet handler empties both halves of the
            // table and says PLAYER_MONEY (0x007044a0 cases 3 and 0xd).
            const bool wasOpen = isTradeOpen();
            resetTradeState();
            if (owner_.addonEventCallbackRef()) {
                owner_.addonEventCallbackRef()("PLAYER_MONEY", {});
                owner_.addonEventCallbackRef()("TRADE_REQUEST_CANCEL", {});
                if (wasOpen) owner_.addonEventCallbackRef()("TRADE_CLOSED", {});
            }
            // 0x005870a0(0, 0, x) ends with CMSG_CANCEL_TRADE (0x00704040)
            // whether a window was open or not - also on the realm's own
            // cancel, completion (8) and failure (12).
            sendCancelTrade();
            owner_.addUIInfoMessage(uiText("ERR_TRADE_CANCELLED", "Trade cancelled."));
            break;
        }
        case 4:   // TRADE_ACCEPT - the other side pressed accept
            tradeStatus_ = TradeStatus::Accepted;
            // 0x00586390(1): TRADE_ACCEPT_UPDATE only when the flag changes.
            if (!tradePartnerAccepted_) {
                tradePartnerAccepted_ = true;
                fireTradeAcceptUpdate();
            }
            break;
        case 6:   // NO_TARGET
            resetTradeState();
            error("ERR_GENERIC_NO_TARGET", "You have no target.");
            break;
        case 7:   // BACK_TO_TRADE - an acceptance was taken back
            // 0x005873e0 case 7 -> 0x00586930: each accept that was set is
            // cleared and said on its own; the player's own is taken back
            // with CMSG_UNACCEPT_TRADE. This cleared both and said (0, 0)
            // once, also with nothing accepted.
            takeBackTradeAccepts();
            break;
        case 8:   // TRADE_COMPLETE
            // Not reset immediately - SMSG_TRADE_STATUS_EXTENDED may arrive in
            // the same batch and needs the trade state to read the final items
            // and gold from.
            // 0x005870a0(0, 0, 1): the window closed on a completed trade
            // (0xbfa678 = 1), so the CloseTrade of its OnHide gives no
            // PLAYER_TRADE_MONEY. No PLAYER_MONEY here: the coins that changed
            // hands are told by the coinage watcher (0x006da070) when the
            // field comes.
            // TRADE_CLOSED only with a window open (0x005870a0 tests the
            // partner 0xbfa658 first); this raised it for any complete.
            {
                const bool wasOpen = isTradeOpen();
                if (wasOpen) tradeClosedComplete_ = true;
                tradeStatus_ = TradeStatus::None;
                tradeSelfAccepted_ = false;
                tradePartnerAccepted_ = false;
                if (owner_.addonEventCallbackRef()) {
                    if (wasOpen) owner_.addonEventCallbackRef()("TRADE_CLOSED", {});
                    fireBagUpdates();
                }
            }
            sendCancelTrade();   // 0x005870a0(0, 0, 1) -> 0x00704040
            owner_.addUIInfoMessage(uiText("ERR_TRADE_COMPLETE", "Trade complete."));
            break;
        case 9:   // the partner's acceptance taken back
            // 0x005873e0 case 9 -> 0x00586390(0): the partner's accept flag
            // cleared, TRADE_ACCEPT_UPDATE only if it changed; the window
            // stays open. This closed the trade.
            if (tradePartnerAccepted_) {
                tradePartnerAccepted_ = false;
                if (tradeStatus_ == TradeStatus::Accepted) tradeStatus_ = TradeStatus::Open;
                fireTradeAcceptUpdate();
            }
            break;
        case 10:  // TARGET_TO_FAR
            resetTradeState();
            error("ERR_TRADE_TOO_FAR", "Trade target is too far away.");
            break;
        case 11:  // WRONG_FACTION
            resetTradeState();
            error("ERR_PLAYER_WRONG_FACTION", "Target is unfriendly.");
            break;
        case 12: { // CLOSE_WINDOW - the trade failed
            // 0x007044a0 reads the inventory result, whether it is the
            // target's, and an item limit category; 0x005873e0 case 0xc shows
            // the error 0x00586520 picks for them and closes the window
            // (0x005870a0: TRADE_CLOSED only for a window open). This closed
            // a trade that failed on full bags without a word.
            const uint32_t result = packet.hasRemaining(4) ? packet.readUInt32() : 0;
            const bool targets = packet.hasRemaining(1) && packet.readUInt8() != 0;
            // The third word, which 0x005873e0 looks up in the item cache
            // (0x0067ca30, no query) for its limit category (+0x1ec).
            const uint32_t itemEntry = packet.hasRemaining(4) ? packet.readUInt32() : 0;
            const bool wasOpen = isTradeOpen();
            resetTradeState();
            if (result == 0x1c) {
                // 0x00586520: own side ERR_SPELL_FAILED_REAGENTS_GENERIC (0xe2);
                // the partner's is 0xe2 + 0x1f8 = 0x2da, past the table's end,
                // which 0x005216f0 shows nothing for.
                if (!targets) error("ERR_SPELL_FAILED_REAGENTS_GENERIC", "Missing reagent");
            } else if (result == 0x54) {
                // 0x272 / 0x273 with the category's quantity and name - only
                // for an item in the cache whose category has a row; else no
                // line at all. Without an item the bare text (no arguments).
                const char* key = targets ? "ERR_TRADE_TARGET_MAX_LIMIT_CATEGORY_COUNT_EXCEEDED_IS"
                                          : "ERR_ITEM_MAX_LIMIT_CATEGORY_COUNT_EXCEEDED_IS";
                const char* enUS = targets ? "Your trade partner can only carry %d %s"
                                           : "You can only carry %d %s";
                if (itemEntry == 0) {
                    error(key, enUS);
                } else if (const auto* info = owner_.getItemInfo(itemEntry);
                           info && info->valid && info->itemLimitCategory != 0) {
                    if (const auto [name, quantity] = itemLimitCategory(owner_, info->itemLimitCategory);
                        !name.empty()) {
                        owner_.addUIError(interfaceFormat(key, enUS, {std::to_string(quantity), name}));
                        owner_.playGameErrorSound(key);
                    }
                }
            } else if (result == 4) {
                if (targets) error("ERR_TRADE_BAG_FULL", "Trade failed, you don't have enough space.");
                else error("ERR_TRADE_TARGET_BAG_FULL", "Trade failed, target doesn't have enough space.");
            } else if (result == 0x11) {
                if (targets) error("ERR_TRADE_TARGET_MAX_COUNT_EXCEEDED", "Your trade partner has too many of a unique item.");
                else error("ERR_TRADE_MAX_COUNT_EXCEEDED", "You have too many of a unique item.");
            } else if (result != 0) {
                // The rest as any inventory failure says it (0x00753bb0).
                if (const GameErrorText err = inventoryChangeError(static_cast<uint8_t>(result)); err.key)
                    error(err.key, err.enUS);
            }
            if (wasOpen && owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("TRADE_CLOSED", {});
            sendCancelTrade();   // 0x005870a0(0, 0, 0) -> 0x00704040
            break;
        }
        case 13:
            // 0x007044a0 handles it as 3 - both halves of the table and their
            // gold emptied, PLAYER_MONEY - but the window's status handler
            // (0x005873e0) has no case for it: no event and no close beyond.
            myTradeSlots_ = {};
            peerTradeSlots_ = {};
            myTradeGold_ = 0;
            peerTradeGold_ = 0;
            if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("PLAYER_MONEY", {});
            break;
        case 14:  // IGNORE_YOU
            // ERR_IGNORING_YOU_S in system chat, naming whom - when known.
            if (const std::string& who = tradePeerName_.empty() ? tradeRequestName() : tradePeerName_;
                !who.empty())
                owner_.addSystemChatMessage(interfaceFormat("ERR_IGNORING_YOU_S",
                    "%s is ignoring you.", {who}));
            resetTradeState();
            break;
        case 15:  // YOU_STUNNED
            error("ERR_GENERIC_STUNNED", "You are stunned");
            break;
        case 16:  // TARGET_STUNNED
            error("ERR_TARGET_STUNNED", "Target is stunned");
            break;
        case 17:  // YOU_DEAD
            error("ERR_PLAYER_DEAD", "You can't do that when you're dead.");
            break;
        case 18:  // TARGET_DEAD
            error("ERR_TRADE_TARGET_DEAD", "You cannot trade with dead players.");
            break;
        case 19:  // YOU_LOGOUT
            resetTradeState();
            error("ERR_LOGGING_OUT", "You are logging out");
            break;
        case 20:  // TARGET_LOGOUT
            resetTradeState();
            error("ERR_TARGET_LOGGING_OUT", "Target is logging out");
            break;
        case 21:  // TRIAL_ACCOUNT
            error("ERR_RESTRICTED_ACCOUNT", "Starter Edition accounts can't perform that action");
            break;
        case 22:  // WRONG_REALM
        case 23: { // NOT_ON_TAPLIST
            // 0x007044a0 reads the slot byte that was refused; 0x005873e0
            // shows the error and empties that slot of this player's half
            // (0x00586410): 0xff is the gold (0xca0b74 zeroed, then
            // PLAYER_TRADE_MONEY and PLAYER_MONEY), a slot its item and
            // TRADE_PLAYER_ITEM_CHANGED with slot+1.
            const uint8_t slot = packet.hasRemaining(1) ? packet.readUInt8() : 0;
            if (status == 22)
                error("ERR_TRADE_WRONG_REALM", "You can only trade conjured items to players from other realms.");
            else
                error("ERR_TRADE_NOT_ON_TAPLIST", "You may only trade bound items to players that were originally eligible to loot them.");
            if (slot == 0xff) {
                myTradeGold_ = 0;
                if (owner_.addonEventCallbackRef()) {
                    owner_.addonEventCallbackRef()("PLAYER_TRADE_MONEY", {});
                    owner_.addonEventCallbackRef()("PLAYER_MONEY", {});
                }
            } else if (slot < TRADE_SLOT_COUNT) {
                myTradeSlots_[slot] = {};
                myTradeItemGuids_[slot] = 0;
                shownTradeSlots_[0][slot] = {};
                if (owner_.addonEventCallbackRef())
                    owner_.addonEventCallbackRef()("TRADE_PLAYER_ITEM_CHANGED", {std::to_string(slot + 1)});
            }
            break;
        }
        default:
            LOG_DEBUG("Unhandled SMSG_TRADE_STATUS: ", status);
            break;
    }
    // 0x007044a0: the partner and who asked are forgotten - on 8 (complete)
    // too, whose other state waits for SMSG_TRADE_STATUS_EXTENDED.
    if (go_interaction::tradeStatusEndsTrade(status)) {
        tradeInitiated_ = false;
        tradePeerGuid_ = 0;
    }
}

void InventoryHandler::handleTradeStatusExtended(network::Packet& packet) {
    // SendUpdateTrade writes:
    //
    //   uint8  traderData     1 = the other player's offer, 0 = your own
    //   uint32 tradeId
    //   uint32 slotCount      seven, twice
    //   uint32 slotCount
    //   uint32 gold           the *header* carries it, not the tail
    //   uint32 spell          the enchant slot's spell: 0x00704680 keeps it at
    //                         0xca0ff0 + side*4, and 0x00703c50 reads it back to
    //                         name the enchant slot.  Nothing casts it.
    //   per slot (seven of them):
    //     uint8  slotIndex
    //     uint32 entry, displayId, stackCount, wrapped
    //     uint64 giftCreator
    //     uint32 permEnchant, gem1, gem2, gem3
    //     uint64 creator
    //     uint32 charges, suffixFactor
    //     int32  randomPropertyId
    //     uint32 lockId, maxDurability, durability
    //
    // An empty slot writes eighteen zeroed uint32s, which is the same
    // seventy-two bytes, so the stride never changes.
    //
    // What was here read a four-byte "whichPlayer" and a four-byte count and
    // then walked slots of sixty-five bytes from offset eight. Every one of
    // those is wrong: the discriminator is one byte, the item block starts at
    // twenty-one, and a slot is seventy-three.
    //
    // It went unnoticed because the arithmetic came out right. The note above
    // it read "8 + 8x65 + 4 = 532 (matches observed packet size)", and 532 is
    // the true size - 21 + 7x73. A total that agrees says nothing about where
    // the fields are, and every item in the trade window was read from the
    // wrong offset with the wrong stride.
    constexpr size_t kHeaderBytes = 1 + 4 * 5;
    constexpr size_t kSlotBytes = 1 + 4 * 4 + 8 + 4 * 4 + 8 + 4 * 6;
    if (!packet.hasRemaining(kHeaderBytes)) { packet.skipAll(); return; }

    const uint8_t traderData = packet.readUInt8();
    const uint32_t tradeId = packet.readUInt32();
    // 0x00704680: an offer of another trade than the one OPEN_WINDOW named
    // is not read; the client cancels the trade (0x00704040,
    // CMSG_CANCEL_TRADE alone - the window waits for the realm's answer).
    if (tradeId != tradeId_) {
        sendCancelTrade();
        packet.skipAll();
        return;
    }
    const uint32_t slotCount = packet.readUInt32();
    // The side's state index (0x00704690 keeps it at 0xca0b6c + side * 4).
    const uint32_t stateIndex = packet.readUInt32();
    const uint32_t gold = packet.readUInt32();
    const uint32_t spell = packet.readUInt32();

    // Zero is this player's own offer, which is the side myTradeSlots_ holds.
    const bool ownSide = (traderData == 0);
    auto& slots = ownSide ? myTradeSlots_ : peerTradeSlots_;

    // Kept by side, exactly as the packet says it, and read back the other way
    // round - which is the client's own mix-up, not a translation of it.
    tradeEnchantSpell_[ownSide ? 0 : 1] = spell;
    tradeStateIndex_[traderData != 0 ? 1 : 0] = stateIndex;

    uint32_t count = slotCount;
    if (count > TRADE_SLOT_COUNT) count = TRADE_SLOT_COUNT;
    LOG_DEBUG("SMSG_TRADE_STATUS_EXTENDED: ", ownSide ? "own" : "trader",
              " slots=", count, " gold=", gold);

    // 0x00704680 reads slots until the packet ends and empties every slot it
    // was not told about - a core that writes only the filled slots takes an
    // item off the table by leaving it out, and kept here it stayed on show.
    std::array<bool, TRADE_SLOT_COUNT> mentioned{};
    const auto rowsBefore = slots;
    for (uint32_t i = 0; i < count; ++i) {
        if (!packet.hasRemaining(kSlotBytes)) { packet.skipAll(); break; }
        const uint8_t slotNum = packet.readUInt8();
        if (slotNum < TRADE_SLOT_COUNT) mentioned[slotNum] = true;
        const uint32_t itemId      = packet.readUInt32();
        const uint32_t displayId   = packet.readUInt32();
        const uint32_t stackCnt    = packet.readUInt32();
        const uint32_t wrapped     = packet.readUInt32();
        const uint64_t giftCreator = packet.readUInt64();
        const uint32_t permEnchant = packet.readUInt32();
        std::array<uint32_t, 3> gems{};
        for (int g = 0; g < 3; ++g) gems[g] = packet.readUInt32();   // socket enchants
        const uint64_t creator     = packet.readUInt64();
        const uint32_t charges     = packet.readUInt32();
        const uint32_t suffixFactor = packet.readUInt32();
        const int32_t randomProp  = static_cast<int32_t>(packet.readUInt32());
        const uint32_t lockId     = packet.readUInt32();
        const uint32_t maxDur     = packet.readUInt32();
        const uint32_t durability = packet.readUInt32();

        if (slotNum < TRADE_SLOT_COUNT) {
            TradeSlot offer;
            offer.itemId = itemId;
            offer.displayId = displayId;
            offer.stackCount = stackCnt;
            offer.wrapped = wrapped;
            offer.giftCreatorGuid = giftCreator;
            offer.creatorGuid = creator;
            offer.charges = charges;
            offer.lockId = lockId;
            offer.maxDurability = maxDur;
            offer.durability = durability;
            // The client puts these four - and nothing else of the row's - into
            // the link it answers for a traded item: 0x0061e290(entry, quality,
            // row+0x0c, row+0x10..0x18, row+0x40, row+0x3c).  The seed is the
            // suffix factor, exactly as itemLinkInstance reads it off an item
            // object, and the property is the same one that decorates the name.
            offer.inst = ItemLinkInstance{permEnchant, gems, randomProp, suffixFactor};
            slots[slotNum] = offer;
        }
        if (itemId != 0) owner_.ensureItemInfo(itemId);
    }
    packet.skipAll();
    for (int slot = 0; slot < TRADE_SLOT_COUNT; ++slot) {
        if (mentioned[static_cast<size_t>(slot)]) continue;
        // The whole row, not just what the window shows: an empty slot is an
        // empty row for the comparison below, and a row left half-cleared would
        // read as unchanged the next time the slot is filled with what survived.
        slots[slot] = {};
    }

    uint64_t& side = ownSide ? myTradeGold_ : peerTradeGold_;
    const bool goldChanged = (side != gold);
    side = gold;

    // A row of this player's half that held an item and that the realm now
    // empties lets its item go (0x00704680 -> 0x00586410: the guid kept for
    // the slot cleared).
    if (ownSide) {
        for (size_t slot = 0; slot < TRADE_SLOT_COUNT; ++slot)
            if (rowsBefore[slot].itemId != 0 && slots[slot].itemId == 0) myTradeItemGuids_[slot] = 0;
    }

    // 0x00704680 -> 0x00586dc0 begins with 0x00586930: an offer (either
    // half) takes back both accepts before its rows are said.
    takeBackTradeAccepts();

    if (owner_.addonEventCallbackRef()) {
        // No TRADE_UPDATE here: 12340 raises it only from the item cache's
        // answer (0x00586080), never for an offer (0x00704680/0x00586dc0
        // name the changed slots and the gold).
        // A slot whose offer moved is named to the window on its own.
        //
        // The partner's half is decided by comparison: 0x00586dc0 holds a copy
        // of every word of the row it last announced (0xbfa400 through
        // 0xbfa5c0) and fires TRADE_TARGET_ITEM_CHANGED for a row that differs
        // from the one the new packet brought - seventeen words, everything the
        // row holds but the display id and two spare dwords.  This half is
        // announced by the routines that put an item on the table and take one
        // off it - 0x005869a0 when a slot is filled and 0x00586410 when it is
        // emptied, both with slot+1 - which the client reaches through the item
        // on its cursor, guid and all, and this client reaches through the
        // packet, because a packet is the only thing that has ever filled this
        // half.  Either way: one event per slot whose offer changed, same
        // argument, and a slot emptied by being left out of the packet says the
        // same thing as one emptied by an empty row.
        //
        // The copy is only brought up to date where something moved, as the
        // client updates its own display only inside the branch that fired.
        auto& shown = shownTradeSlots_[ownSide ? 0 : 1];
        for (int slot = 0; slot < TRADE_SLOT_COUNT; ++slot) {
            auto& last = shown[static_cast<size_t>(slot)];
            const auto& live = slots[static_cast<size_t>(slot)];
            if (live.sameOffer(last)) continue;
            last = live;
            // The partner's slot 7 moved: the item used on it is let go
            // (0x00586dc0, row 6 -> 0x00513770 on 0xbfa680).
            if (!ownSide && slot == TRADE_SLOT_NONTRADED) tradeEnchantItemGuid_ = 0;
            owner_.addonEventCallbackRef()(
                ownSide ? "TRADE_PLAYER_ITEM_CHANGED" : "TRADE_TARGET_ITEM_CHANGED",
                {std::to_string(slot + 1)});
        }

        // The enchant slot's spell is a header dword, not a row, so there is no
        // row to compare it with: the client keeps the value it last announced
        // for each side (0xbfa668 for the one at 0xca0ff0, 0xbfa66c for the one
        // at 0xca0ff4) and names the enchant slot itself when one of them moved.
        // Both sides are checked on every offer, whichever one the packet
        // described, and the index a spell sits at is the index its own offer
        // wrote - which is the same crossing the window's item bindings already
        // answer through (see getTradeEnchantSpell): the side that this packet
        // says is this player's fires the *partner's* event.
        for (int spellIndex = 0; spellIndex < 2; ++spellIndex) {
            const size_t i = static_cast<size_t>(spellIndex);
            if (shownTradeEnchantSpell_[i] == tradeEnchantSpell_[i]) continue;
            shownTradeEnchantSpell_[i] = tradeEnchantSpell_[i];
            owner_.addonEventCallbackRef()(
                spellIndex == 0 ? "TRADE_TARGET_ITEM_CHANGED" : "TRADE_PLAYER_ITEM_CHANGED",
                {std::to_string(TRADE_SLOT_COUNT)});
        }

        // The trade window's own refresh redraws the item slots and nothing
        // else; the two money frames listen for this and only this. Without it
        // the gold on the table stays at whatever it read when the window
        // opened, however much either side puts down.
        //
        // One event per side, because they are two different frames. A money
        // frame carries a moneyType and answers only its own name:
        // TARGET_TRADE listens for TRADE_MONEY_CHANGED, PLAYER_TRADE for
        // PLAYER_TRADE_MONEY. Announcing the peer's event for both refreshed
        // their side when our own gold moved and never refreshed ours - so the
        // amount *this* player had put down never appeared.
        if (goldChanged) {
            owner_.addonEventCallbackRef()(
                ownSide ? "PLAYER_TRADE_MONEY" : "TRADE_MONEY_CHANGED", {});
            // PLAYER_MONEY rides along with this player's own leg and with
            // nothing else (0x00586dc0 fires 0x138 and then 0xa3, never either
            // one alone; the partner's leg, 0x137, stands by itself).  What
            // changed is the gold on the table rather than the purse, and the
            // client refreshes the purse frames anyway - the same event the
            // money field's own watcher raises.
            if (ownSide) owner_.addonEventCallbackRef()("PLAYER_MONEY", {});
        }
    }
}

// ============================================================
// Equipment Sets
// ============================================================

bool InventoryHandler::supportsEquipmentSets() const {
    return isActiveExpansion("wotlk");
}

equipment_sets::Worn InventoryHandler::wornGuids() const {
    equipment_sets::Worn worn{};
    for (size_t i = 0; i < worn.size(); ++i) worn[i] = owner_.getEquipSlotGuid(static_cast<int>(i));
    return worn;
}

void InventoryHandler::rebuildEquipmentSetInfo() {
    equipmentSetInfo_.clear();
    equipmentSetInfo_.reserve(equipmentSets_.size());
    for (const auto& set : equipmentSets_) {
        EquipmentSetInfo info;
        info.setGuid = set.setGuid;
        info.setId = set.setId;
        info.name = set.name;
        info.iconName = set.iconName;
        equipmentSetInfo_.push_back(std::move(info));
    }
}

void InventoryHandler::equipmentSetsChanged() {
    rebuildEquipmentSetInfo();
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("EQUIPMENT_SETS_CHANGED", {});
}

bool InventoryHandler::useEquipmentSet(const std::string& name, bool itemOnCursor) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return false;
    // No opcode for it in this expansion, and nothing to say about that: the
    // real client has the manager or does not.
    const uint16_t wire = wireOpcode(Opcode::CMSG_EQUIPMENT_SET_USE);
    const auto* set = equipment_sets::byName(equipmentSets_, name);
    if (wire == 0xFFFF || !set) return false;
    // One at a time, and an item held is put down first (0x005ada20).
    if (equipmentSwapPending_) return false;
    if (itemOnCursor) {
        owner_.addUIError(uiText("SPELL_FAILED_CANT_DO_THAT_RIGHT_NOW", "You can't do that right now"));
        return false;
    }
    bool inCombat = false;
    if (const auto player = owner_.getEntityManager().getEntity(owner_.getPlayerGuid())) {
        const uint16_t flags = fieldIndex(UF::UNIT_FIELD_FLAGS);
        inCombat = flags != 0xFFFF && (player->getField(flags) & UNIT_FLAG_IN_COMBAT) != 0;
    }
    const auto find = [this](uint64_t guid) -> std::optional<equipment_sets::Place> {
        for (int eq = 0; eq < 19; ++eq)
            if (owner_.getEquipSlotGuid(eq) == guid) return equipment_sets::Place{0xFF, static_cast<uint8_t>(eq)};
        for (int i = 0; i < Inventory::BACKPACK_SLOTS; ++i)
            if (owner_.getBackpackItemGuid(i) == guid)
                return equipment_sets::Place{0xFF, static_cast<uint8_t>(Inventory::NUM_EQUIP_SLOTS + i)};
        for (int bag = 0; bag < Inventory::NUM_BAG_SLOTS; ++bag) {
            const int size = owner_.inventoryRef().getBagSize(bag);
            for (int i = 0; i < size; ++i)
                if (owner_.getBagItemGuid(bag, i) == guid)
                    return equipment_sets::Place{static_cast<uint8_t>(Inventory::FIRST_BAG_EQUIP_SLOT + bag),
                                                 static_cast<uint8_t>(i)};
        }
        // The bank while it is open (0x00beb9a0), and its bags.
        if (!owner_.isBankOpen()) return std::nullopt;
        for (int i = 0; i < Inventory::BANK_SLOTS; ++i)
            if (getBankSlotGuid(i) == guid)
                return equipment_sets::Place{0xFF, static_cast<uint8_t>(Inventory::BANK_SLOT_START + i)};
        for (int bag = 0; bag < 7; ++bag)
            for (int i = 0; i < 36; ++i)
                if (getBankBagItemGuid(bag, i) == guid)
                    return equipment_sets::Place{static_cast<uint8_t>(Inventory::BANK_BAG_CONTAINER_START + bag),
                                                 static_cast<uint8_t>(i)};
        return std::nullopt;
    };
    const auto swap = equipment_sets::swap(set->items, wornGuids(), inCombat, find);
    // In slot order, as the loop of 0x005ada20 meets each (row bb).
    const auto sayCombat = [&] {
        if (swap.combat)
            owner_.addUIError(interfaceFormat("EQUIPMENT_MANAGER_COMBAT_SWAP",
                                              "You cannot swap your %s set's armor in combat.", {set->name}));
    };
    const auto sayMissing = [&] {
        if (swap.missing)
            owner_.addUIError(interfaceFormat("EQUIPMENT_MANAGER_MISSING_ITEM",
                                              "Some items are missing from your %s set.", {set->name}));
    };
    if (swap.combatFirst) {
        sayCombat();
        sayMissing();
    } else {
        sayMissing();
        sayCombat();
    }
    network::Packet pkt(wire);
    for (const auto& slot : swap.slots) {
        pkt.writePackedGuid(slot.guid);
        pkt.writeUInt8(slot.from.bag);
        pkt.writeUInt8(slot.from.slot);
    }
    owner_.getSocket()->send(pkt);
    // 0x005ada20: the swap is pending until the server answers.
    pendingUseSetId_ = set->setId;
    equipmentSwapPending_ = true;
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("EQUIPMENT_SWAP_PENDING", {});
    return true;
}

void InventoryHandler::sendEquipmentSet(const equipment_sets::Set& set) {
    // The buttons that hold it are drawn again, once the server knows the set
    // (0x005ade50 -> 0x005aaa00).
    if (set.setGuid != 0 && owner_.addonEventCallbackRef()) {
        const auto& bar = owner_.getActionBar();
        for (size_t i = 0; i < bar.size(); ++i) {
            if (bar[i].type == ActionBarSlot::EQUIPMENT_SET && bar[i].id == set.setId)
                owner_.addonEventCallbackRef()("ACTIONBAR_SLOT_CHANGED", {std::to_string(i + 1)});
        }
    }
    const uint16_t wire = wireOpcode(Opcode::CMSG_EQUIPMENT_SET_SAVE);
    if (wire != 0xFFFF && owner_.getSocket()) {
        network::Packet pkt(wire);
        // Packed, like everything guid-shaped in this family:
        // HandleEquipmentSetSave opens with readPackGUID.
        pkt.writePackedGuid(set.setGuid);
        pkt.writeUInt32(set.setId);
        pkt.writeString(set.name);
        pkt.writeString(set.iconName);
        for (const uint64_t guid : set.items) pkt.writePackedGuid(guid);
        owner_.getSocket()->send(pkt);
    }
    equipmentSetsChanged();
}

void InventoryHandler::saveEquipmentSet(const std::string& name, const std::string& iconName,
                                        uint32_t ignoredSlotMask) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (wireOpcode(Opcode::CMSG_EQUIPMENT_SET_SAVE) == 0xFFFF) return;   // as useEquipmentSet: nothing to say
    if (const auto* set = equipment_sets::save(equipmentSets_, name, iconName, wornGuids(), ignoredSlotMask))
        sendEquipmentSet(*set);
}

void InventoryHandler::renameEquipmentSet(const std::string& oldName, const std::string& newName,
                                          uint32_t ignoredSlotMask) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    const auto renamed = equipment_sets::rename(equipmentSets_, oldName, newName, wornGuids(), ignoredSlotMask);
    if (renamed.send) sendEquipmentSet(*renamed.send);
    if (renamed.changed) equipmentSetsChanged();   // 0x005af400
}

void InventoryHandler::deleteEquipmentSet(const std::string& name) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    const uint16_t wire = wireOpcode(Opcode::CMSG_DELETEEQUIPMENT_SET);
    const auto* found = equipment_sets::byName(equipmentSets_, name);
    if (wire == 0xFFFF || !found) return;
    const equipment_sets::Set set = *found;
    // 0x005ae260: off the action bars (0x005aae20) and the list, the server
    // told, and EQUIPMENT_SETS_CHANGED.
    const auto& bar = owner_.getActionBar();
    for (size_t i = 0; i < bar.size(); ++i) {
        if (bar[i].type == ActionBarSlot::EQUIPMENT_SET && bar[i].id == set.setId)
            owner_.setActionBarSlot(static_cast<int>(i), ActionBarSlot::EMPTY, 0);
    }
    std::erase_if(equipmentSets_, [&set](const equipment_sets::Set& s) { return s.setId == set.setId; });
    network::Packet pkt(wire);
    // HandleEquipmentSetDelete reads this packed too.
    pkt.writePackedGuid(set.setGuid);
    owner_.getSocket()->send(pkt);
    equipmentSetsChanged();
}

uint64_t InventoryHandler::getBankBagItemGuid(int bag, int slot) const {
    if (bag < 0 || bag >= effectiveBankBagSlots_ || slot < 0) return 0;
    const uint64_t bagGuid = bankBagSlotGuids_[static_cast<size_t>(bag)];
    if (bagGuid == 0) return 0;
    auto it = owner_.containerContentsRef().find(bagGuid);
    if (it == owner_.containerContentsRef().end() ||
        slot >= static_cast<int>(it->second.numSlots)) {
        return 0;
    }
    return it->second.slotGuids[static_cast<size_t>(slot)];
}

void InventoryHandler::handleEquipmentSetList(network::Packet& packet) {
    if (!packet.hasRemaining(4)) return;
    uint32_t count = packet.readUInt32();
    // 0x005af490: a list already taken with as many sets as this one says is
    // kept, the packet skipped whole.
    if (equipmentSetListReceived_ && count == equipmentSets_.size()) {
        packet.skipAll();
        return;
    }
    // It reads the first ten and stops there, list taken.
    if (count > 10) {
        LOG_WARNING("SMSG_EQUIPMENT_SET_LIST: count ", count, ", the first ten read");
        count = 10;
    }
    equipmentSetListReceived_ = true;
    equipmentSets_.clear();
    equipmentSets_.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        // Every guid in this message is packed - a mask byte and then only the
        // non-zero bytes - and all twenty were read as fixed eight-byte values.
        // A set guid of one is two bytes on the wire, so the first read ate the
        // set id and the front of the name, and with more than one set the loop
        // lost its place entirely. SendEquipmentSetList writes each of these
        // with appendPackGUID.
        if (!packet.hasRemaining(2)) break;
        equipment_sets::Set es;
        es.setGuid  = packet.readPackedGuid();
        if (!packet.hasRemaining(4)) break;
        es.setId    = packet.readUInt32();
        es.name     = packet.readString();
        es.iconName = packet.readString();
        // No ignore mask on the wire: an ignored slot is written as an item
        // guid of literal one, and kept as that - it is what every reader of
        // the set asks for, and what the server is told again.
        for (int slot = 0; slot < 19; ++slot) {
            if (!packet.hasRemaining(1)) break;
            es.items[static_cast<size_t>(slot)] = packet.readPackedGuid();
        }
        equipmentSets_.push_back(std::move(es));
    }
    LOG_INFO("SMSG_EQUIPMENT_SET_LIST: ", equipmentSets_.size(), " equipment sets received");
    // No EQUIPMENT_SETS_CHANGED here: 12340 raises it only as a set is saved,
    // renamed or deleted (0x005ade50, 0x005af400, 0x005ae260).
    rebuildEquipmentSetInfo();
}

// ============================================================
// Inventory field / rebuild methods (moved from GameHandler)
// ============================================================

void InventoryHandler::queryItemInfo(uint32_t entry, uint64_t guid) {
    if (owner_.itemInfoCacheRef().count(entry) || owner_.pendingItemQueriesRef().count(entry)) return;
    if (!owner_.isInWorld()) return;

    owner_.pendingItemQueriesRef().insert(entry);
    sendItemQuery(entry, guid);
}

void InventoryHandler::askItemsAgain() {
    if (!owner_.isInWorld()) return;
    for (uint32_t entry : owner_.pendingItemQueriesRef()) sendItemQuery(entry, 0);
}

void InventoryHandler::sendItemQuery(uint32_t entry, uint64_t guid) {
    // Some cores reject CMSG_ITEM_QUERY_SINGLE when the GUID is 0.
    // If we don't have the item object's GUID (e.g. visible equipment decoding),
    // fall back to the player's GUID to keep the request non-zero.
    uint64_t queryGuid = (guid != 0) ? guid : owner_.getPlayerGuid();
    auto packet = owner_.getPacketParsers()
        ? owner_.getPacketParsers()->buildItemQuery(entry, queryGuid)
        : ItemQueryPacket::build(entry, queryGuid);
    owner_.getSocket()->send(packet);
    LOG_DEBUG("queryItemInfo: SENT entry=", entry, " guid=0x", std::hex, queryGuid, std::dec,
              " pending=", owner_.pendingItemQueriesRef().size());
}

void InventoryHandler::handleItemQueryResponse(network::Packet& packet) {
    handleItemQueryRecord(packet);
}

void InventoryHandler::handleItemQueryMultipleResponse(network::Packet& packet) {
    // 0x006351f0 -> 0x0067cbd0(data, 0): a count byte (none: nothing), then
    // that many records, each read as the single answer reads its one - an
    // id with the high bit (not found) is the whole record. A record that
    // cannot be read leaves the rest unknown, so the walk ends there.
    if (!packet.hasRemaining(1)) return;
    uint8_t count = packet.readUInt8();
    for (; count != 0; --count) {
        if (!handleItemQueryRecord(packet)) break;
    }
}

bool InventoryHandler::handleItemQueryRecord(network::Packet& packet) {
    const size_t recordStart = packet.getReadPos();
    ItemQueryResponseData data;
    bool parsed = owner_.getPacketParsers()
        ? owner_.getPacketParsers()->parseItemQueryResponse(packet, data)
        : ItemQueryResponseParser::parse(packet, data);
    if (!parsed) {
        // Extract entry from raw packet so we can clear the pending query even on parse failure.
        // Without this, the entry stays in pendingItemQueries_ forever, blocking retries.
        if (packet.getSize() >= recordStart + 4) {
            packet.setReadPos(recordStart);
            // High bit indicates a negative (invalid/missing) item entry response;
            // mask it off so we can still clear the pending query by entry ID.
            uint32_t rawEntry = packet.readUInt32() & ~0x80000000u;
            owner_.pendingItemQueriesRef().erase(rawEntry);
            // 0x0067cbd0: a not-found answer drops a record already held.
            owner_.itemInfoCacheRef().erase(rawEntry);
            owner_.dropItemRecord(rawEntry);
            owner_.combatLogFeed().itemAnswered(rawEntry, {}, false);
            owner_.onItemAnsweredForWaits(rawEntry, false);
            merchantItemAnswered(rawEntry);
            auctionItemAnswered(rawEntry);
        }
        LOG_WARNING("handleItemQueryResponse: parse failed, size=", packet.getSize());
        return false;
    }

    owner_.pendingItemQueriesRef().erase(data.entry);
    owner_.combatLogFeed().itemAnswered(data.entry, data.name, data.valid);
    // The item cache's waits, run once this answer has been taken in -
    // whichever way the handler leaves.
    struct AnswerWaits {
        InventoryHandler& self; uint32_t entry; bool found;
        ~AnswerWaits() {
            self.owner_.onItemAnsweredForWaits(entry, found);
            self.merchantItemAnswered(entry);
            self.guildBankItemAnswered(entry);
            self.auctionItemAnswered(entry);
        }
    } answerWaits{*this, data.entry, data.valid};
    LOG_DEBUG("handleItemQueryResponse: RECV entry=", data.entry, " name='", data.name,
              "' displayInfoId=", data.displayInfoId,
              " class=", data.itemClass, " subClass=", data.subClass,
              " invType=", data.inventoryType, " valid=", data.valid);

    // 0x0067cbd0: an id with the high bit (not found) unlinks and frees the
    // record the cache holds for it (0x00565030), cached or pending alike.
    if (!data.valid) {
        owner_.itemInfoCacheRef().erase(data.entry);
        owner_.dropItemRecord(data.entry);
    }

    if (data.valid) {
        owner_.itemInfoCacheRef()[data.entry] = data;
        // The record after its id, kept for the next run as the file holds
        // it (0x0066a980 writes the answer back after id and length).
        {
            const auto& bytes = packet.getData();
            const size_t from = recordStart + 4, to = packet.getReadPos();
            if (to > from && to <= bytes.size())
                owner_.keepItemRecord(data.entry, std::vector<uint8_t>(bytes.begin() + from, bytes.begin() + to));
        }
        // 0x0070aa40 for the items that were waiting on this template.
        owner_.itemTemplateArrivedForRefund(data.entry);
        // 0x00808de0: a cast from this item whose cooldown waited on it.
        if (auto* spells = owner_.getSpellHandler()) spells->itemTemplateArrived(data.entry);
        rebuildOnlineInventory();
        maybeDetectVisibleItemLayout();
        // The bar's buttons holding this item, re-read now that it has an
        // icon and a name: ACTIONBAR_SLOT_CHANGED for each, as the item's
        // arrival does in the client (0x007078e0 -> 0x005aa5c0, 0xb0).
        if (owner_.addonEventCallbackRef()) {
            const auto& bar = owner_.getActionBar();
            for (size_t i = 0; i < bar.size(); ++i) {
                if (bar[i].type == ActionBarSlot::ITEM && bar[i].id == data.entry)
                    owner_.addonEventCallbackRef()("ACTIONBAR_SLOT_CHANGED", {std::to_string(i + 1)});
            }
        }
        // 0x006cd8c0: a quest reward line that was waiting on this item.
        owner_.questRewardItemArrived(data.entry);
        // 0x00593ca0: a trainer description that was waiting on this item.
        if (owner_.takeTrainerDescriptionItem(data.entry) && owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("TRAINER_DESCRIPTION_UPDATE", {});

        // The answer to a question a tooltip asked and could not wait for.
        //
        // _GetItemTooltipData returns nothing for an item that is not cached
        // yet and asks for it, so a tooltip built before the reply has no
        // stats at all - and nothing rebuilt it when the reply came. It shows
        // most on a comparison, where the item being compared against is one
        // the player has worn rather than hovered and so is often unknown, but
        // any tooltip opened early reads the same way.
        //
        // Named so a listener can tell whether the item it is showing is the
        // one that just arrived, rather than rebuilding on every reply.
        //
        // WoWee's own name, not the client's. This client has no such event:
        // each of its waiting callers hands the item cache a callback of its
        // own (the tooltip's is 0x00626650), so there is no name here to
        // borrow - and borrowing a later expansion's
        // would hand a 4.x add-on a WotLK-shaped argument list under a name it
        // already has handlers for.
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("WOWEE_ITEM_INFO_RECEIVED",
                                           {std::to_string(data.entry)});
            // A currency's item answered: the currency list's item callback
            // (0x005b0660) rebuilds it and raises CURRENCY_DISPLAY_UPDATE, so
            // a row drawn nameless gets its name.
            if (data.itemClass == 10)
                owner_.addonEventCallbackRef()("CURRENCY_DISPLAY_UPDATE", {});
        }

        // The loot window's rows need nothing from here: an item the loot
        // waits for is drawn by the LOOT_OPENED 0 its last answer raises, and
        // a row a SMSG_LOOT_SLOT_CHANGED filled by its own LOOT_SLOT_CHANGED
        // (0x00589460, askItemThen). This raised LOOT_SLOT_CHANGED for every
        // row with the item on every answer, asked by the loot or not.

        // An objective that had no name for what it asks for now has one.
        //
        // The quest log and the tracker draw "0/1 Item #1349" until the item
        // query answers, and the answer lands well after the row was drawn -
        // for a quest accepted while the tracker is on screen, always. Nothing
        // asked them to look again, so the number stayed for the life of the
        // quest. The same shape the creature and game object queries have.
        if (owner_.addonEventCallbackRef()) {
            bool wanted = false;
            for (const auto& quest : owner_.getQuestLog()) {
                for (const auto& obj : quest.itemObjectives) {
                    if (obj.itemId == data.entry && obj.required > 0) { wanted = true; break; }
                }
                if (wanted) break;
            }
            if (wanted) owner_.addonEventCallbackRef()("QUEST_LOG_UPDATE", {});
        }

        // A quest window's item drawn before its record was there.
        if (auto* quests = owner_.getQuestHandler()) quests->questItemAnswered(data.entry);

        // Mail rows that were waiting on this item, told again
        // (MAIL_INBOX_UPDATE): an auction subject names an item entry rather
        // than display text, and GetInboxHeaderInfo's two icons come from the
        // item cache - the one attachment's, and the stationery's item - with
        // 0x0056d4b0 as the callback that refreshes the inbox when either lands.
        bool mailWaited = false;
        for (const auto& mail : mailInbox_) {
            AuctionMailSubject auction;
            if ((mail.messageType == 2 && parseAuctionMailSubject(mail.subject, auction) &&
                 auction.itemEntry == data.entry) ||
                (mail.attachments.size() == 1 && mail.attachments[0].itemId == data.entry) ||
                stationeryItemId(mail.stationeryId) == data.entry) {
                mailWaited = true;
                break;
            }
        }
        if (mailWaited && owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("MAIL_INBOX_UPDATE", {});
        }

        // The auction list, for the same reason as the quest rewards above.
        //
        // An auction row carries an item entry and nothing else - no name, no
        // icon - so the list arrives, the queries go out, and the answers land
        // after the rows are drawn. This client's own auction window read the
        // item cache on every frame it drew and so filled itself in; an
        // interface told once draws "Item #41394" against a question mark and
        // keeps it. Only while the house is open, and only for a row that is
        // actually waiting on this entry: the query runs hundreds of times
        // over a login and the rest of them are nothing to do with auctions.
        // All three lists are told by their waits, once the last item they
        // wait on is in, found or not (auctionItemAnswered: 0x0059cb70,
        // 0x0059cbb0 / 0x0059cbe0, 0x0059cc10).

        // The trade window, which asks the item cache for each slot it draws
        // and redraws on the answer (GetTradePlayerItemInfo /
        // GetTradeTargetItemInfo with 0x00586080, TRADE_UPDATE).
        if (isTradeOpen() && owner_.addonEventCallbackRef()) {
            bool shown = false;
            for (const auto& slot : myTradeSlots_) shown = shown || (slot.itemId != 0 && slot.itemId == data.entry);
            for (const auto& slot : peerTradeSlots_) shown = shown || (slot.itemId != 0 && slot.itemId == data.entry);
            if (shown) owner_.addonEventCallbackRef()("TRADE_UPDATE", {});
        }

        // Auction lines that were waiting on this item's name (0x0059a400).
        {
            auto& waiting = pendingAuctionLines();
            for (auto it = waiting.begin(); it != waiting.end(); ) {
                if (it->itemEntry != data.entry) { ++it; continue; }
                if (!data.name.empty())
                    owner_.addSystemChatMessage(interfaceFormat(it->key, it->enUS,
                        {owner_.itemNameWithProperty(data.name, it->randomProp)}));
                it = waiting.erase(it);
            }
        }

        // Flush any deferred loot notifications waiting on this item's name/quality.
        for (auto it = owner_.pendingItemPushNotifsRef().begin(); it != owner_.pendingItemPushNotifsRef().end(); ) {
            if (it->itemId == data.entry) {
                std::string itemName = owner_.itemNameWithProperty(
                    data.name.empty() ? ("item #" + std::to_string(data.entry)) : data.name,
                    it->randomProp);
                std::string link = buildItemLink(data.entry, data.quality, itemName,
                                                 owner_.getPlayerLevel());
                // The event first (0x00523900), which this path had never fired. An item
                // whose name was not cached when it arrived is exactly the
                // first one of its kind the player picks up, so the interface
                // heard nothing on precisely the pickups it most wanted to
                // hear about - watchframe refreshes its objectives on this.
                if (it->self && owner_.addonEventCallbackRef()) {
                    owner_.addonEventCallbackRef()("ITEM_PUSH",
                            {std::to_string(it->bagButtonId),
                             owner_.getItemIconPath(data.displayInfoId)});
                }
                // The same line the immediate path prints.
                const interface_text::ItemPush push{.self = it->self, .received = it->received,
                    .created = it->created, .showInChat = it->showInChat, .count = it->count};
                owner_.addLocalChatLine(ChatType::LOOT,
                                        interface_text::itemPushLine(push, link, it->who, uiText));
                triggerItemPushTutorials(it->receiver, data, it->bagSlot, it->slot);
                if (!it->self) { it = owner_.pendingItemPushNotifsRef().erase(it); continue; }
                if (auto* qh = owner_.getQuestHandler())
                    qh->announceQuestItemPushed(data.entry, it->count, it->totalCount, data.name);
                if (owner_.itemLootCallbackRef()) owner_.itemLootCallbackRef()(data.entry, it->count, data.quality, itemName);
                it = owner_.pendingItemPushNotifsRef().erase(it);
            } else {
                ++it;
            }
        }

        // Selectively re-emit only players whose equipment references this item entry
        const uint32_t resolvedEntry = data.entry;
        int reemitCount = 0;
        for (const auto& [guid, entries] : owner_.otherPlayerVisibleItemEntriesRef()) {
            for (uint32_t e : entries) {
                if (e == resolvedEntry) {
                    emitOtherPlayerEquipment(guid);
                    reemitCount++;
                    break;
                }
            }
        }
        if (reemitCount > 0) {
            LOG_DEBUG("Re-emitted equipment for ", reemitCount, " players after resolving entry=", resolvedEntry);
        }
        // Same for inspect-based entries
        if (owner_.playerEquipmentCallbackRef()) {
            for (const auto& [guid, entries] : owner_.inspectedPlayerItemEntriesRef()) {
                bool relevant = false;
                for (uint32_t e : entries) {
                    if (e == resolvedEntry) { relevant = true; break; }
                }
                if (!relevant) continue;
                std::array<uint32_t, 19> displayIds{};
                std::array<uint8_t, 19> invTypes{};
                for (int s = 0; s < 19; s++) {
                    uint32_t entry = entries[s];
                    if (entry == 0) continue;
                    auto infoIt = owner_.itemInfoCacheRef().find(entry);
                    if (infoIt == owner_.itemInfoCacheRef().end()) continue;
                    displayIds[s] = infoIt->second.displayInfoId;
                    invTypes[s] = static_cast<uint8_t>(infoIt->second.inventoryType);
                }
                player_display::applyHidden(hiddenFor(guid), displayIds, invTypes);
                owner_.playerEquipmentCallbackRef()(guid, displayIds, invTypes);
            }
        }
    }
    return true;
}

uint64_t InventoryHandler::resolveOnlineItemGuid(uint32_t itemId) const {
    if (itemId == 0) return 0;
    uint64_t candidate = 0;
    for (const auto& [guid, info] : owner_.onlineItemsRef()) {
        if (info.entry != itemId) continue;
        // Item IDs are templates, not identities. Only use this compatibility
        // fallback when the matching online object is unambiguous.
        if (candidate != 0) return 0;
        candidate = guid;
    }
    return candidate;
}

void InventoryHandler::detectInventorySlotBases(const FlatFieldMap& fields) {
    if (owner_.invSlotBaseRef() >= 0 && owner_.packSlotBaseRef() >= 0) return;
    if (fields.empty()) return;

    std::vector<uint16_t> matchingPairs;
    matchingPairs.reserve(32);

    for (const auto& [idx, low] : fields) {
        if ((idx % 2) != 0) continue;
        auto itHigh = fields.find(static_cast<uint16_t>(idx + 1));
        if (itHigh == fields.end()) continue;
        uint64_t guid = (uint64_t(itHigh->second) << 32) | low;
        if (guid == 0) continue;
        // Primary signal: GUID pairs that match spawned ITEM objects.
        if (!owner_.onlineItemsRef().empty() && owner_.onlineItemsRef().count(guid)) {
            matchingPairs.push_back(idx);
        }
    }

    // Fallback signal (when ITEM objects haven't been seen yet):
    // collect any plausible non-zero GUID pairs and derive a base by density.
    if (matchingPairs.empty()) {
        for (const auto& [idx, low] : fields) {
            if ((idx % 2) != 0) continue;
            auto itHigh = fields.find(static_cast<uint16_t>(idx + 1));
            if (itHigh == fields.end()) continue;
            uint64_t guid = (uint64_t(itHigh->second) << 32) | low;
            if (guid == 0) continue;
            // Heuristic: item GUIDs tend to be non-trivial and change often; ignore tiny values.
            if (guid < 0x10000ull) continue;
            matchingPairs.push_back(idx);
        }
    }

    if (matchingPairs.empty()) return;
    std::sort(matchingPairs.begin(), matchingPairs.end());

    if (owner_.invSlotBaseRef() < 0) {
        // The lowest matching field is the first EQUIPPED slot (not necessarily HEAD).
        // With 2+ matches we can derive the true base: all matches must be at
        // even offsets from the base, spaced 2 fields per slot.
        const int knownBase = static_cast<int>(fieldIndex(UF::PLAYER_FIELD_INV_SLOT_HEAD));
        constexpr int slotStride = 2;
        bool allAlign = true;
        for (uint16_t p : matchingPairs) {
            if (p < knownBase || (p - knownBase) % slotStride != 0) {
                allAlign = false;
                break;
            }
        }
        if (allAlign) {
            owner_.invSlotBaseRef() = knownBase;
        } else {
            // Fallback: if we have 2+ matches, derive base from their spacing
            if (matchingPairs.size() >= 2) {
                uint16_t lo = matchingPairs[0];
                // lo must be base + 2*slotN, and slotN is 0..22
                // Try each possible slot for 'lo' and see if all others also land on valid slots
                for (int s = 0; s <= 22; s++) {
                    int candidate = lo - s * slotStride;
                    if (candidate < 0) break;
                    bool ok = true;
                    for (uint16_t p : matchingPairs) {
                        int off = p - candidate;
                        if (off < 0 || off % slotStride != 0 || off / slotStride > 22) {
                            ok = false;
                            break;
                        }
                    }
                    if (ok) {
                        owner_.invSlotBaseRef() = candidate;
                        break;
                    }
                }
                if (owner_.invSlotBaseRef() < 0) owner_.invSlotBaseRef() = knownBase;
            } else {
                owner_.invSlotBaseRef() = knownBase;
            }
        }
        owner_.packSlotBaseRef() = owner_.invSlotBaseRef() + (game::Inventory::NUM_EQUIP_SLOTS * 2);
        LOG_INFO("Detected inventory field base: equip=", owner_.invSlotBaseRef(),
                 " pack=", owner_.packSlotBaseRef());
    }
}

bool InventoryHandler::applyInventoryFields(const FlatFieldMap& fields, bool initial) {
    bool slotsChanged = false;
    bool buybackSlotsChanged = false;
    int equipBase = (owner_.invSlotBaseRef() >= 0) ? owner_.invSlotBaseRef() : static_cast<int>(fieldIndex(UF::PLAYER_FIELD_INV_SLOT_HEAD));
    int packBase = (owner_.packSlotBaseRef() >= 0) ? owner_.packSlotBaseRef() : static_cast<int>(fieldIndex(UF::PLAYER_FIELD_PACK_SLOT_1));
    int bankBase = static_cast<int>(fieldIndex(UF::PLAYER_FIELD_BANK_SLOT_1));
    int bankBagBase = static_cast<int>(fieldIndex(UF::PLAYER_FIELD_BANKBAG_SLOT_1));

    // Derive slot counts from field gap (Classic=24/6, TBC/WotLK=28/7).
    if (bankBase != 0xFFFF && bankBagBase != 0xFFFF) {
        effectiveBankSlots_ = std::min((bankBagBase - bankBase) / 2, 28);
        effectiveBankBagSlots_ = (effectiveBankSlots_ <= 24) ? 6 : 7;
    }

    // The realm's own buyback arrays.  These are not next to the ring in the
    // block - in the client's blob they sit above the coinage, at 0x1074 and
    // 0x10a4 - so they are read by their own names, and a layout that names
    // neither leaves the rows priced from the mirror instead (see
    // buybackFieldPrice and the GetBuybackItemInfo note).
    const int buybackPriceBase = static_cast<int>(fieldIndex(UF::PLAYER_FIELD_BUYBACK_PRICE_1));
    const int buybackTimeBase = static_cast<int>(fieldIndex(UF::PLAYER_FIELD_BUYBACK_TIMESTAMP_1));

    int keyringBase = static_cast<int>(fieldIndex(UF::PLAYER_FIELD_KEYRING_SLOT_1));
    const int buybackBase = bankBagBase != 0xFFFF
        ? bankBagBase + (effectiveBankBagSlots_ * 2) : 0xFFFF;
    if (keyringBase == 0xFFFF && bankBagBase != 0xFFFF) {
        // Layout fallback for profiles that don't define PLAYER_FIELD_KEYRING_SLOT_1.
        // Bank bag slots are followed by 12 vendor buyback slots (24 fields), then keyring.
        keyringBase = bankBagBase + (effectiveBankBagSlots_ * 2) + 24;
    }

    // Which bank slots actually moved, so the bank window can be told.
    //
    // BankFrame registers PLAYERBANKSLOTS_CHANGED and refreshes exactly one
    // button from it. It does *not* register BAG_UPDATE, so that event was the
    // only thing that could redraw a bank slot - and it was never fired, which
    // left an item moved into or out of the bank sitting on screen in its old
    // place until the window was closed and reopened.
    // The interface's own NUM_BANKGENERIC_SLOTS, which is 28 on WotLK and 24
    // on Classic - the same figure this function already derives from the
    // field gap, so it is taken from there rather than written out again.
    const int kBankGeneralSlotCount = effectiveBankSlots_;
    std::set<int> changedBankSlots;
    // Which of the nineteen equipment slots moved, by the same reckoning the
    // interface uses: the wire order is the order the paperdoll's slot buttons
    // are numbered in, so the Lua slot number is this index plus one.
    std::set<int> changedEquipSlots;
    // The eleven bag slots as they were (four worn, seven in the bank): a bag
    // that leaves its slot closes its window (0x005d9960, below).
    std::array<uint64_t, game::Inventory::NUM_BAG_SLOTS + 7> bagsBefore{};
    for (int i = 0; i < game::Inventory::NUM_BAG_SLOTS; ++i)
        bagsBefore[static_cast<size_t>(i)] =
            owner_.equipSlotGuidsRef()[static_cast<size_t>(game::Inventory::FIRST_BAG_EQUIP_SLOT + i)];
    for (size_t i = 0; i < bankBagSlotGuids_.size(); ++i)
        bagsBefore[game::Inventory::NUM_BAG_SLOTS + i] = bankBagSlotGuids_[i];
    // 12340's slot callback (0x005d9790) runs once per 64-bit slot with its
    // whole old and new guid. A guid arrives as two fields, so each slot keeps
    // its value from before its first half and is handed on after the block,
    // in field order - a half-written guid matched no pending move and threw
    // it away, losing the put-down of an item landing in a slot (T643).
    std::vector<std::pair<uint64_t*, uint64_t>> slotChanges;
    auto noteSlot = [&slotChanges](uint64_t& slot, uint64_t before) {
        for (const auto& change : slotChanges)
            if (change.first == &slot) return;
        slotChanges.emplace_back(&slot, before);
    };
    for (const auto& [key, val] : fields) {
        if (key >= equipBase && key <= equipBase + (game::Inventory::NUM_EQUIP_SLOTS * 2 - 1)) {
            int slotIndex = (key - equipBase) / 2;
            bool isLow = ((key - equipBase) % 2 == 0);
            if (slotIndex < static_cast<int>(owner_.equipSlotGuidsRef().size())) {
                uint64_t& guid = owner_.equipSlotGuidsRef()[slotIndex];
                const uint64_t before = guid;
                noteSlot(guid, before);
                if (isLow) guid = (guid & 0xFFFFFFFF00000000ULL) | val;
                else guid = (guid & 0x00000000FFFFFFFFULL) | (uint64_t(val) << 32);
                slotsChanged = true;
                // Only the nineteen worn slots, not the four bag slots that
                // share this region of the field block.
                if (guid != before && slotIndex < game::Inventory::FIRST_BAG_EQUIP_SLOT)
                    changedEquipSlots.insert(slotIndex);
            }
        } else if (key >= packBase && key <= packBase + (game::Inventory::BACKPACK_SLOTS * 2 - 1)) {
            int slotIndex = (key - packBase) / 2;
            bool isLow = ((key - packBase) % 2 == 0);
            if (slotIndex < static_cast<int>(owner_.backpackSlotGuidsRef().size())) {
                uint64_t& guid = owner_.backpackSlotGuidsRef()[slotIndex];
                noteSlot(guid, guid);
                if (isLow) guid = (guid & 0xFFFFFFFF00000000ULL) | val;
                else guid = (guid & 0x00000000FFFFFFFFULL) | (uint64_t(val) << 32);
                slotsChanged = true;
            }
        } else if (keyringBase != 0xFFFF &&
                   key >= keyringBase &&
                   key <= keyringBase + (game::Inventory::KEYRING_SLOTS * 2 - 1)) {
            int slotIndex = (key - keyringBase) / 2;
            bool isLow = ((key - keyringBase) % 2 == 0);
            if (slotIndex < static_cast<int>(owner_.keyringSlotGuidsRef().size())) {
                uint64_t& guid = owner_.keyringSlotGuidsRef()[slotIndex];
                // The keyring is part of the same slot array (0x006dedd0's
                // callback): a key moved there is let go too (T420).
                noteSlot(guid, guid);
                if (isLow) guid = (guid & 0xFFFFFFFF00000000ULL) | val;
                else guid = (guid & 0x00000000FFFFFFFFULL) | (uint64_t(val) << 32);
                slotsChanged = true;
            }
        }
        if (bankBase != 0xFFFF && key >= static_cast<uint16_t>(bankBase) &&
            key <= static_cast<uint16_t>(bankBase) + (effectiveBankSlots_ * 2 - 1)) {
            int slotIndex = (key - bankBase) / 2;
            bool isLow = ((key - bankBase) % 2 == 0);
            if (slotIndex < static_cast<int>(bankSlotGuids_.size())) {
                uint64_t& guid = bankSlotGuids_[slotIndex];
                const uint64_t before = guid;
                noteSlot(guid, before);
                if (isLow) guid = (guid & 0xFFFFFFFF00000000ULL) | val;
                else guid = (guid & 0x00000000FFFFFFFFULL) | (uint64_t(val) << 32);
                slotsChanged = true;
                // Counted as the bank window counts: its general slots first,
                // from one. A guid arrives as two fields, so this is a set.
                if (guid != before) changedBankSlots.insert(slotIndex + 1);
            }
        }

        // Bank bag slots starting at PLAYER_FIELD_BANKBAG_SLOT_1
        if (bankBagBase != 0xFFFF && key >= static_cast<uint16_t>(bankBagBase) &&
            key <= static_cast<uint16_t>(bankBagBase) + (effectiveBankBagSlots_ * 2 - 1)) {
            int slotIndex = (key - bankBagBase) / 2;
            bool isLow = ((key - bankBagBase) % 2 == 0);
            if (slotIndex < static_cast<int>(bankBagSlotGuids_.size())) {
                uint64_t& guid = bankBagSlotGuids_[slotIndex];
                const uint64_t before = guid;
                if (isLow) guid = (guid & 0xFFFFFFFF00000000ULL) | val;
                else guid = (guid & 0x00000000FFFFFFFFULL) | (uint64_t(val) << 32);
                slotsChanged = true;
                // The bag slots continue the same numbering, after the 28
                // general ones - which is how bankframe.lua splits them again.
                if (guid != before) changedBankSlots.insert(kBankGeneralSlotCount + slotIndex + 1);
            }
        }

        // Twelve prices then twelve timestamps, position k of each belonging to
        // ring slot 74+k.  Both halves of the client's one 0x60 watch: what it
        // builds rows from is exactly these, and the price it then shows for a
        // row is price[ring slot - 74] (0x00584b00), which is why the row's
        // price cannot be read off the item's own record.
        if (buybackPriceBase != 0xFFFF && key >= buybackPriceBase &&
            key <= buybackPriceBase + (static_cast<int>(kBuybackWireSlotCount) - 1)) {
            buybackPrices_[key - buybackPriceBase] = val;
        } else if (buybackTimeBase != 0xFFFF && key >= buybackTimeBase &&
                   key <= buybackTimeBase + (static_cast<int>(kBuybackWireSlotCount) - 1)) {
            buybackTimestamps_[key - buybackTimeBase] = val;
        }

        // The server owns the buyback ring. Bind local item metadata to these
        // GUID fields rather than assuming displayed row N means wire slot 74+N.
        if (buybackBase != 0xFFFF && key >= static_cast<uint16_t>(buybackBase) &&
            key <= static_cast<uint16_t>(buybackBase) +
                   (kBuybackWireSlotCount * 2 - 1)) {
            const int slotIndex = (key - buybackBase) / 2;
            const bool isLow = ((key - buybackBase) % 2 == 0);
            uint64_t& guid = buybackSlotGuids_[slotIndex];
            if (isLow) guid = (guid & 0xFFFFFFFF00000000ULL) | val;
            else guid = (guid & 0x00000000FFFFFFFFULL) | (uint64_t(val) << 32);
            buybackSlotsChanged = true;
        }
    }

    if (!initial) {
        for (const auto& [slot, before] : slotChanges) slotItemChanged(before, *slot);
    }
    // MERCHANT_UPDATE for the ring comes from 12340's one watch over its
    // prices and timestamps (0x00585f60, registered 4, 0x1074, 0x60 at
    // 00580000.c:4112), raised by entity_controller for this same block - a
    // sale was told twice when this said it as well (TESTER b9, V909 (d)). A
    // layout without those fields has no such watch: the rows say it here.
    if (buybackSlotsChanged) reconcileBuybackSlots(/*notify=*/buybackPriceBase == 0xFFFF);
    // 0x005d9960, run by each bag slot field's callback (0x005d9b40): a slot
    // whose bag is not the one it held says BAG_CLOSED with the bag's number
    // (worn bags 1-4, bank bags 5-11) for the bag that left - taken off, put
    // into the bank, swapped - so its window closes. The start-up walk
    // (0x005d9c20) begins from nothing and closes none.
    if (!initial && owner_.addonEventCallbackRef()) {
        for (size_t i = 0; i < bagsBefore.size(); ++i) {
            const uint64_t now = i < static_cast<size_t>(game::Inventory::NUM_BAG_SLOTS)
                ? owner_.equipSlotGuidsRef()[game::Inventory::FIRST_BAG_EQUIP_SLOT + i]
                : bankBagSlotGuids_[i - game::Inventory::NUM_BAG_SLOTS];
            if (now != bagsBefore[i] && bagsBefore[i] != 0)
                owner_.addonEventCallbackRef()("BAG_CLOSED", {std::to_string(i + 1)});
        }
    }
    // Held rather than announced. The bank frame redraws a slot by asking what
    // that slot holds, and what it holds is written by rebuildOnlineInventory,
    // which runs after this returns - so announcing here redrew the slot from
    // the item that had just left it, and nothing said so again. The item
    // stayed on screen until the bank was closed and opened.
    pendingBankSlotEvents_.insert(pendingBankSlotEvents_.end(),
                                  changedBankSlots.begin(), changedBankSlots.end());
    if (!initial) {
        pendingEquipSlotEvents_.insert(pendingEquipSlotEvents_.end(),
                                       changedEquipSlots.begin(), changedEquipSlots.end());
    }

    return slotsChanged;
}

void InventoryHandler::extractContainerFields(uint64_t containerGuid, const FlatFieldMap& fields) {
    const uint16_t numSlotsIdx = fieldIndex(UF::CONTAINER_FIELD_NUM_SLOTS);
    const uint16_t slot1Idx = fieldIndex(UF::CONTAINER_FIELD_SLOT_1);
    if (numSlotsIdx == 0xFFFF || slot1Idx == 0xFFFF) return;

    auto& info = owner_.containerContentsRef()[containerGuid];

    // Read number of slots
    auto numIt = fields.find(numSlotsIdx);
    if (numIt != fields.end()) {
        info.numSlots = std::min(numIt->second, 36u);
    }

    // Read slot GUIDs (each is 2 uint32 fields: lo + hi). 0x005d9600 sees a
    // slot once with its whole old and new guid, so the change is handed on
    // after both halves are in (see applyInventoryFields).
    std::vector<std::pair<int, uint64_t>> slotChanges;
    for (const auto& [key, val] : fields) {
        if (key < slot1Idx) continue;
        int offset = key - slot1Idx;
        int slotIndex = offset / 2;
        if (slotIndex >= 36) continue;
        bool isLow = (offset % 2 == 0);
        uint64_t& guid = info.slotGuids[slotIndex];
        if (slotChanges.empty() || slotChanges.back().first != slotIndex)
            slotChanges.emplace_back(slotIndex, guid);
        if (isLow) guid = (guid & 0xFFFFFFFF00000000ULL) | val;
        else guid = (guid & 0x00000000FFFFFFFFULL) | (uint64_t(val) << 32);
    }
    for (const auto& [slotIndex, before] : slotChanges)
        slotItemChanged(before, info.slotGuids[static_cast<size_t>(slotIndex)]);
}

// Builds an ItemDef from an OnlineItemInfo by merging server field data (stack
// count, durability) with cached item info (name, stats, quality). Centralised
// here so adding new ItemDef fields doesn't require editing 4 separate copy-
// paste sites in rebuildOnlineInventory.
ItemDef InventoryHandler::buildItemDef(uint32_t entry, uint32_t stackCount,
                                       uint32_t curDur, uint32_t maxDur, uint64_t guid,
                                       uint32_t flags, int32_t randomPropertyId,
                                       uint32_t suffixFactor) {
    ItemDef def;
    def.itemId = entry;
    def.guid = guid;
    def.stackCount = stackCount;
    def.curDurability = curDur;
    def.maxDurability = maxDur;
    def.maxStack = 1;
    // ITEM_FLAG_SOULBOUND (0x1): a BoE item that has already bound must not re-prompt.
    def.soulbound = (flags & 0x1u) != 0;
    def.wrapped = (flags & 0x8u) != 0;
    def.randomPropertyId = randomPropertyId;
    def.suffixFactor = suffixFactor;

    auto infoIt = owner_.itemInfoCacheRef().find(entry);
    if (infoIt != owner_.itemInfoCacheRef().end()) {
        const auto& info = infoIt->second;
        def.name = info.name;
        def.quality = static_cast<ItemQuality>(info.quality);
        def.inventoryType = info.inventoryType;
        def.maxStack = std::max(1, info.maxStack);
        def.displayInfoId = info.displayInfoId;
        def.subclassName = info.subclassName;
        def.damageMin = info.damageMin;
        def.damageMax = info.damageMax;
        def.delayMs = info.delayMs;
        def.armor = info.armor;
        def.stamina = info.stamina;
        def.strength = info.strength;
        def.agility = info.agility;
        def.intellect = info.intellect;
        def.spirit = info.spirit;
        def.sellPrice = info.sellPrice;
        def.itemLevel = info.itemLevel;
        def.requiredLevel = info.requiredLevel;
        def.bindType = info.bindType;
        def.description = info.description;
        def.pageTextId = info.pageTextId;
        def.startQuestId = info.startQuestId;
        def.extraStats.clear();
        for (const auto& es : info.extraStats)
            def.extraStats.push_back({.statType = es.statType, .statValue = es.statValue});
    } else {
        def.name = "Item " + std::to_string(def.itemId);
        queryItemInfo(def.itemId, guid);
    }

    // Merge the rolled random-suffix/property stats on top of the base template. Primary
    // stats fold into their dedicated fields; everything else (ratings, AP, spell power)
    // joins extraStats so the existing tooltip rendering shows them as green stat lines.
    if (randomPropertyId != 0) {
        // A suffix's points from the item's level, quality and slot
        // (0x007089b0), where the tables answer; the server's seed else.
        const uint32_t points = randomPropertyId < 0
            ? owner_.randomSuffixPoints(def.itemId).value_or(suffixFactor) : suffixFactor;
        for (const auto& b : owner_.getRandomStatBonuses(randomPropertyId, points)) {
            if (b.value == 0) continue;
            switch (b.statType) {
                case 3: def.agility   += b.value; break;
                case 4: def.strength  += b.value; break;
                case 5: def.intellect += b.value; break;
                case 6: def.spirit    += b.value; break;
                case 7: def.stamina   += b.value; break;
                default: def.extraStats.push_back({.statType = b.statType, .statValue = b.value}); break;
            }
        }
    }
    return def;
}

void InventoryHandler::rebuildOnlineInventory() {
    // Announced from here rather than from the callers, because this is the one
    // place the inventory picture is rebuilt and only one of its six callers
    // was saying so. Moving an item between two slots changes which item sits
    // in which of the player's slot fields - not any item's own fields - so it
    // never reached the path that announced a change, and the bags and the
    // character sheet went on drawing what they were last told.
    struct Announce {
        InventoryHandler& self;
        ~Announce() { self.fireBagUpdates(); }
    } announce{*this};
    // What this rebuild's diff tells, for announceItemChanged right after it.
    diffTold_ = InventoryChange{};


    uint8_t savedBankBagSlots = owner_.inventoryRef().getPurchasedBankBagSlots();
    owner_.inventoryRef() = Inventory();
    owner_.inventoryRef().setPurchasedBankBagSlots(savedBankBagSlots);

    // Equipment slots
    for (int i = 0; i < 23; i++) {
        uint64_t guid = owner_.equipSlotGuidsRef()[i];
        if (guid == 0) continue;
        auto itemIt = owner_.onlineItemsRef().find(guid);
        if (itemIt == owner_.onlineItemsRef().end()) continue;
        owner_.inventoryRef().setEquipSlot(static_cast<EquipSlot>(i), buildItemDef(itemIt->second.entry, itemIt->second.stackCount, itemIt->second.curDurability, itemIt->second.maxDurability, guid, itemIt->second.flags, itemIt->second.randomPropertyId, itemIt->second.suffixFactor));
    }

    // Backpack slots
    for (int i = 0; i < 16; i++) {
        uint64_t guid = owner_.backpackSlotGuidsRef()[i];
        if (guid == 0) continue;
        auto itemIt = owner_.onlineItemsRef().find(guid);
        if (itemIt == owner_.onlineItemsRef().end()) continue;
        owner_.inventoryRef().setBackpackSlot(i, buildItemDef(itemIt->second.entry, itemIt->second.stackCount, itemIt->second.curDurability, itemIt->second.maxDurability, guid, itemIt->second.flags, itemIt->second.randomPropertyId, itemIt->second.suffixFactor));
    }

    // Keyring slots
    for (int i = 0; i < game::Inventory::KEYRING_SLOTS; i++) {
        uint64_t guid = owner_.keyringSlotGuidsRef()[i];
        if (guid == 0) continue;
        auto itemIt = owner_.onlineItemsRef().find(guid);
        if (itemIt == owner_.onlineItemsRef().end()) continue;
        owner_.inventoryRef().setKeyringSlot(i, buildItemDef(itemIt->second.entry, itemIt->second.stackCount, itemIt->second.curDurability, itemIt->second.maxDurability, guid, itemIt->second.flags, itemIt->second.randomPropertyId, itemIt->second.suffixFactor));
    }

    // Bag contents (BAG1-BAG4 are equip slots 19-22)
    for (int bagIdx = 0; bagIdx < 4; bagIdx++) {
        uint64_t bagGuid = owner_.equipSlotGuidsRef()[Inventory::FIRST_BAG_EQUIP_SLOT + bagIdx];
        if (bagGuid == 0) continue;

        // Determine bag size from container fields or item template
        int numSlots = 0;
        auto contIt = owner_.containerContentsRef().find(bagGuid);
        if (contIt != owner_.containerContentsRef().end()) {
            numSlots = static_cast<int>(contIt->second.numSlots);
        }
        const ItemQueryResponseData* bagTemplate = nullptr;
        {
            auto bagItemIt = owner_.onlineItemsRef().find(bagGuid);
            if (bagItemIt != owner_.onlineItemsRef().end()) {
                auto bagInfoIt = owner_.itemInfoCacheRef().find(bagItemIt->second.entry);
                if (bagInfoIt != owner_.itemInfoCacheRef().end())
                    bagTemplate = &bagInfoIt->second;
            }
        }
        if (numSlots <= 0 && bagTemplate) {
            numSlots = bagTemplate->containerSlots;
        }
        if (numSlots <= 0) continue;

        // Set the bag size in the inventory bag data
        owner_.inventoryRef().setBagSize(bagIdx, numSlots);
        // Quivers (class 11) and profession bags (class 1, subclass != 0) only
        // accept their own item type - sorting and the combined grid must know.
        owner_.inventoryRef().setBagSpecial(bagIdx, bagTemplate &&
            (bagTemplate->itemClass == 11 ||
             (bagTemplate->itemClass == 1 && bagTemplate->subClass != 0)));
        owner_.inventoryRef().setBagQuiver(bagIdx, bagTemplate && bagTemplate->itemClass == 11);

        // Also set bagSlots on the equipped bag item (for UI display)
        auto& bagEquipSlot = owner_.inventoryRef().getEquipSlot(static_cast<EquipSlot>(Inventory::FIRST_BAG_EQUIP_SLOT + bagIdx));
        if (!bagEquipSlot.empty()) {
            ItemDef bagDef = bagEquipSlot.item;
            bagDef.bagSlots = numSlots;
            owner_.inventoryRef().setEquipSlot(static_cast<EquipSlot>(Inventory::FIRST_BAG_EQUIP_SLOT + bagIdx), bagDef);
        }

        // Populate bag slot items
        if (contIt == owner_.containerContentsRef().end()) continue;
        const auto& container = contIt->second;
        for (int s = 0; s < numSlots && s < 36; s++) {
            uint64_t itemGuid = container.slotGuids[s];
            if (itemGuid == 0) continue;

            auto itemIt = owner_.onlineItemsRef().find(itemGuid);
            if (itemIt == owner_.onlineItemsRef().end()) continue;
            ItemDef def = buildItemDef(itemIt->second.entry, itemIt->second.stackCount, itemIt->second.curDurability, itemIt->second.maxDurability, itemGuid, itemIt->second.flags, itemIt->second.randomPropertyId, itemIt->second.suffixFactor);
            // Bags inside bags need containerSlots for the UI slot-count display.
            auto bagInfoIt = owner_.itemInfoCacheRef().find(itemIt->second.entry);
            if (bagInfoIt != owner_.itemInfoCacheRef().end())
                def.bagSlots = bagInfoIt->second.containerSlots;
            owner_.inventoryRef().setBagSlot(bagIdx, s, def);
        }
    }

    // Bank slots (24 for Classic, 28 for TBC/WotLK)
    for (int i = 0; i < effectiveBankSlots_; i++) {
        uint64_t guid = bankSlotGuids_[i];
        if (guid == 0) { owner_.inventoryRef().clearBankSlot(i); continue; }

        auto itemIt = owner_.onlineItemsRef().find(guid);
        if (itemIt == owner_.onlineItemsRef().end()) { owner_.inventoryRef().clearBankSlot(i); continue; }

        // Through buildItemDef as the carried ones are, so the item's own fields
        // - its soulbound flag above all - reach its tooltip (T359: a bound item
        // in the bank showed its template's bind line; 0x006277f0 reads the
        // instance wherever it is held).
        ItemDef def = buildItemDef(itemIt->second.entry, itemIt->second.stackCount, itemIt->second.curDurability,
                                   itemIt->second.maxDurability, guid, itemIt->second.flags,
                                   itemIt->second.randomPropertyId, itemIt->second.suffixFactor);
        if (const auto infoIt = owner_.itemInfoCacheRef().find(def.itemId); infoIt != owner_.itemInfoCacheRef().end())
            def.bagSlots = infoIt->second.containerSlots;

        owner_.inventoryRef().setBankSlot(i, def);
    }

    // Bank bag contents (6 for Classic, 7 for TBC/WotLK)
    for (int bagIdx = 0; bagIdx < effectiveBankBagSlots_; bagIdx++) {
        uint64_t bagGuid = bankBagSlotGuids_[bagIdx];
        if (bagGuid == 0) { owner_.inventoryRef().setBankBagSize(bagIdx, 0); continue; }

        int numSlots = 0;
        auto contIt = owner_.containerContentsRef().find(bagGuid);
        if (contIt != owner_.containerContentsRef().end()) {
            numSlots = static_cast<int>(contIt->second.numSlots);
        }

        // Populate the bag item itself (for icon/name in the bank bag equip slot)
        auto bagItemIt = owner_.onlineItemsRef().find(bagGuid);
        if (bagItemIt != owner_.onlineItemsRef().end()) {
            if (numSlots <= 0) {
                auto bagInfoIt = owner_.itemInfoCacheRef().find(bagItemIt->second.entry);
                if (bagInfoIt != owner_.itemInfoCacheRef().end()) {
                    numSlots = bagInfoIt->second.containerSlots;
                }
            }
            ItemDef bagDef;
            bagDef.itemId = bagItemIt->second.entry;
            bagDef.stackCount = 1;
            bagDef.inventoryType = 18; // bag
            // The bag's own guid and bound flag, as for the bank's slots (T359).
            bagDef.guid = bagGuid;
            bagDef.soulbound = (bagItemIt->second.flags & 0x1u) != 0;
            bagDef.wrapped = (bagItemIt->second.flags & 0x8u) != 0;
            auto bagInfoIt = owner_.itemInfoCacheRef().find(bagItemIt->second.entry);
            if (bagInfoIt != owner_.itemInfoCacheRef().end()) {
                bagDef.name = bagInfoIt->second.name;
                bagDef.quality = static_cast<ItemQuality>(bagInfoIt->second.quality);
                bagDef.displayInfoId = bagInfoIt->second.displayInfoId;
                bagDef.bagSlots = bagInfoIt->second.containerSlots;
            } else {
                bagDef.name = "Bag";
                queryItemInfo(bagDef.itemId, bagGuid);
            }
            owner_.inventoryRef().setBankBagItem(bagIdx, bagDef);
        }
        if (numSlots <= 0) continue;

        owner_.inventoryRef().setBankBagSize(bagIdx, numSlots);

        if (contIt == owner_.containerContentsRef().end()) continue;
        const auto& container = contIt->second;
        for (int s = 0; s < numSlots && s < 36; s++) {
            uint64_t itemGuid = container.slotGuids[s];
            if (itemGuid == 0) continue;

            auto itemIt = owner_.onlineItemsRef().find(itemGuid);
            if (itemIt == owner_.onlineItemsRef().end()) continue;

            // Through buildItemDef as the carried ones are, so the item's own fields
            // - its soulbound flag above all - reach its tooltip (T359: a bound item
            // in the bank showed its template's bind line; 0x006277f0 reads the
            // instance wherever it is held).
            ItemDef def = buildItemDef(itemIt->second.entry, itemIt->second.stackCount, itemIt->second.curDurability,
                                       itemIt->second.maxDurability, itemGuid, itemIt->second.flags,
                                       itemIt->second.randomPropertyId, itemIt->second.suffixFactor);
            if (const auto infoIt = owner_.itemInfoCacheRef().find(def.itemId); infoIt != owner_.itemInfoCacheRef().end())
                def.bagSlots = infoIt->second.containerSlots;

            owner_.inventoryRef().setBankBagSlot(bagIdx, s, def);
        }
    }

    // Only mark equipment dirty if equipped item displayInfoIds actually changed.
    // Enchants count too: applying a sharpening stone leaves the displayInfoId alone
    // but changes the visual effect hanging off the weapon.
    std::array<uint32_t, 19> currentEquipDisplayIds{};
    std::array<uint64_t, 19> currentEquipEnchantIds{};
    for (int i = 0; i < 19; i++) {
        const auto& slot = owner_.inventoryRef().getEquipSlot(static_cast<EquipSlot>(i));
        if (!slot.empty()) currentEquipDisplayIds[i] = slot.item.displayInfoId;

        uint64_t guid = owner_.equipSlotGuidsRef()[i];
        if (guid != 0) {
            auto [permEnchantId, tempEnchantId] = owner_.getItemEnchantIds(guid);
            currentEquipEnchantIds[i] =
                (static_cast<uint64_t>(permEnchantId) << 32) | tempEnchantId;
        }
    }
    if (currentEquipDisplayIds != owner_.lastEquipDisplayIdsRef() ||
        currentEquipEnchantIds != lastEquipEnchantIds_) {
        owner_.lastEquipDisplayIdsRef() = currentEquipDisplayIds;
        lastEquipEnchantIds_ = currentEquipEnchantIds;
        owner_.onlineEquipDirtyRef() = true;
        // And say so. The flag is polled by this client's own panels, which is
        // why they redrew and FrameXML's did not - equipping something changes
        // the player's own equipment fields rather than any item or container
        // field, so the BAG_UPDATE the object path sends never fired for it.
        //
        // Both events, because equipping moves an item out of a bag as well as
        // into a slot: the character sheet reads UNIT_INVENTORY_CHANGED and the
        // bags read BAG_UPDATE, and only one of the two is enough to leave the
        // other stale.
        fireBagUpdates();
    }

    // The buyback ring, once the items behind it are current.
    //
    // The client builds its buyback rows out of the ring fields alone, so a row
    // is owed for every ring slot the realm filled - including what a previous
    // session sold, whose sale this client never saw.  What stands behind such a
    // guid is one of the player's item objects and its item query, and either
    // can still be on its way when the player's fields land: the instance is
    // what tells this that the slot holds an item at all, and the query answer
    // is what gives the row a name.  Both paths end here, so the row is made
    // when the last of them arrives rather than never; reconcileBuybackSlots
    // only says so when the list actually changed.
    reconcileBuybackSlots();

    LOG_DEBUG("Rebuilt online inventory: equip=", [&](){
        int c = 0; for (auto g : owner_.equipSlotGuidsRef()) if (g) c++; return c;
    }(), " backpack=", [&](){
        int c = 0; for (auto g : owner_.backpackSlotGuidsRef()) if (g) c++; return c;
    }(), " keyring=", [&](){
        int c = 0; for (auto g : owner_.keyringSlotGuidsRef()) if (g) c++; return c;
    }());

    // Reconcile collect-item quest objectives against what the player is
    // actually carrying. In 3.3.5a the server never pushes item objective
    // counts, so this bag-count pass is the only thing that advances "collect
    // N of item" progress when quest items are looted (or removed). Count
    // backpack + the four equipped bags - the same set the server checks at
    // turn-in - summing stacks per item id.
    std::unordered_map<uint32_t, uint32_t> carriedCounts;
    const auto& inv = owner_.inventoryRef();
    for (int i = 0; i < inv.getBackpackSize(); i++) {
        const auto& slot = inv.getBackpackSlot(i);
        if (!slot.empty())
            carriedCounts[slot.item.itemId] += std::max<uint32_t>(1, slot.item.stackCount);
    }
    for (int bagIdx = 0; bagIdx < 4; bagIdx++) {
        int numSlots = inv.getBagSize(bagIdx);
        for (int s = 0; s < numSlots; s++) {
            const auto& slot = inv.getBagSlot(bagIdx, s);
            if (!slot.empty())
                carriedCounts[slot.item.itemId] += std::max<uint32_t>(1, slot.item.stackCount);
        }
    }
    owner_.reconcileQuestItemObjectives(carriedCounts);
    // Last, with the slots holding what they now hold.
    fireBankSlotEvents();
    fireEquipSlotEvents();
}

void InventoryHandler::fireEquipSlotEvents() {
    if (pendingEquipSlotEvents_.empty()) return;
    // Moved out first, as the bank slots are: a frame redrawing from inside
    // this can move a slot again, and that must queue rather than be dropped.
    std::vector<int> slots;
    slots.swap(pendingEquipSlotEvents_);
    std::sort(slots.begin(), slots.end());
    slots.erase(std::unique(slots.begin(), slots.end()), slots.end());
    if (!owner_.addonEventCallbackRef()) return;
    // The item-change routine (0x006e1e10) for the player starts with the
    // bars' usability rewritten (0x005aa470): ACTIONBAR_UPDATE_USABLE where a
    // slot's answer moved with what is worn.
    owner_.rewriteActionUsability();
    bool handsMoved = false;
    bool rangedMoved = false;
    for (int slot : slots) {
        // Which numbers the change moves. The character sheet recomputes its
        // damage, attack-speed and ranged lines from UNIT_ATTACK and
        // UNIT_RANGED_ATTACK_POWER (paperdollframe.lua:187) - which the client
        // raises from its item-change routine (0x006e1e10 via 0x006cef20, and
        // event 0x78), not from the equipment watcher - so a weapon change says
        // them here, where this client learns of it.
        // 0x006e1e10 also makes the spell book again for the main hand (0xf)
        // and the ranged slot (0x11) - 0x0053ca70, SPELLS_CHANGED - after
        // their unit event; the off hand (0x10) has the unit event alone.
        if (slot == static_cast<int>(EquipSlot::MAIN_HAND) ||
            slot == static_cast<int>(EquipSlot::OFF_HAND)) {
            owner_.addonEventCallbackRef()("UNIT_ATTACK", {"player"});
            if (slot == static_cast<int>(EquipSlot::MAIN_HAND))
                owner_.addonEventCallbackRef()("SPELLS_CHANGED", {});
            handsMoved = true;
        } else if (slot == static_cast<int>(EquipSlot::RANGED)) {
            owner_.addonEventCallbackRef()("UNIT_RANGED_ATTACK_POWER", {"player"});
            owner_.addonEventCallbackRef()("SPELLS_CHANGED", {});
            rangedMoved = true;
        }
        // Then the slot itself, by its Lua number: the wire order is the button
        // order, so index + 1 is what GetInventoryItemLink takes, which is what
        // the client sends (0x006dedd0, `uVar2 + 1`).
        //
        // Filled or emptied is part of the message - "%d%d" with a 1 for the
        // item that went on, "%d" alone for the one that came off.
        if (owner_.equipSlotGuidsRef()[slot] != 0) {
            owner_.addonEventCallbackRef()("PLAYER_EQUIPMENT_CHANGED",
                                           {std::to_string(slot + 1), "1"});
        } else {
            owner_.addonEventCallbackRef()("PLAYER_EQUIPMENT_CHANGED",
                                           {std::to_string(slot + 1)});
        }
    }
    // What the equipment watcher (0x006dedd0) does for the weapon slots: it
    // re-reads the action slots whose button shows the weapon and raises
    // ACTIONBAR_SLOT_CHANGED for each - for the two hands (15, 16) every slot
    // holding a spell with the Attack effect (78, 0x005aa4e0 / 0x005a96d0), for
    // the ranged slot (17) every slot holding a ranged auto-repeat spell
    // (Attributes 0x2 and AttributesEx2 0x20: Shoot, Throw, Auto Shot;
    // 0x005aa550 / 0x005a9760). Their icons are the weapon's.
    if (handsMoved || rangedMoved) {
        const auto& bar = owner_.getActionBar();
        const auto& spells = owner_.spellNameCacheRef();
        constexpr uint32_t kEffectAttack = 78;
        for (size_t i = 0; i < bar.size() && i < 0x90; ++i) {
            if (bar[i].type != ActionBarSlot::SPELL || bar[i].id == 0) continue;
            const auto it = spells.find(bar[i].id);
            if (it == spells.end()) continue;
            const auto& sp = it->second;
            const bool attack = handsMoved && std::find(std::begin(sp.effectIds), std::end(sp.effectIds),
                                                        kEffectAttack) != std::end(sp.effectIds);
            const bool autoRanged = rangedMoved && (sp.attr & 0x2u) != 0 && (sp.attrEx2 & 0x20u) != 0;
            if (attack || autoRanged)
                owner_.addonEventCallbackRef()("ACTIONBAR_SLOT_CHANGED", {std::to_string(i + 1)});
        }
    }
    // The item-change routine (0x006e1e10) ends with the durability alerts'
    // pass (0x005e90d0): an item put on or taken off moves them.
    owner_.updateInventoryAlerts();
}

void InventoryHandler::fireBankSlotEvents() {
    if (pendingBankSlotEvents_.empty()) return;
    // Moved out first: the frame redraws from inside this, and a slot that
    // changes again while it does must queue rather than be dropped.
    std::vector<int> slots;
    slots.swap(pendingBankSlotEvents_);
    std::sort(slots.begin(), slots.end());
    slots.erase(std::unique(slots.begin(), slots.end()), slots.end());
    if (!owner_.addonEventCallbackRef()) return;
    for (int slot : slots) {
        owner_.addonEventCallbackRef()("PLAYERBANKSLOTS_CHANGED", {std::to_string(slot)});
    }
}

void InventoryHandler::maybeDetectVisibleItemLayout() {
    if (owner_.visibleItemLayoutVerifiedRef()) return;
    if (usesVisibleItemDisplayIds()) {
        std::array<uint32_t, 19> equipDisplayIds = owner_.lastEquipDisplayIdsRef();
        int nonZero = 0;
        for (int i = 0; i < 19; ++i) {
            if (equipDisplayIds[i] == 0) {
                const auto& slot = owner_.inventoryRef().getEquipSlot(static_cast<EquipSlot>(i));
                if (!slot.empty()) equipDisplayIds[i] = slot.item.displayInfoId;
            }
            if (equipDisplayIds[i] != 0) nonZero++;
        }

        int bestBase = -1;
        int bestStride = 0;
        int bestMatches = 0;
        int bestMismatches = 9999;
        int bestScore = -999999;

        if (nonZero >= 2 && !owner_.lastPlayerFieldsRef().empty()) {
            const uint16_t maxKey = owner_.lastPlayerFieldsRef().back().first;
            const int strides[] = {16, 12, 8, 4, 2, 3, 1};
            for (int stride : strides) {
                for (const auto& [baseIdxU16, _v] : owner_.lastPlayerFieldsRef()) {
                    const int base = static_cast<int>(baseIdxU16);
                    if (base + 18 * stride > static_cast<int>(maxKey)) continue;

                    int matches = 0;
                    int mismatches = 0;
                    for (int s = 0; s < 19; ++s) {
                        uint32_t want = equipDisplayIds[s];
                        if (want == 0) continue;
                        const uint16_t idx = static_cast<uint16_t>(base + s * stride);
                        auto it = owner_.lastPlayerFieldsRef().find(idx);
                        if (it == owner_.lastPlayerFieldsRef().end()) continue;
                        if (it->second == want) {
                            matches++;
                        } else if (it->second != 0) {
                            mismatches++;
                        }
                    }

                    int score = matches * 3 - mismatches * 2;
                    if (score > bestScore ||
                        (score == bestScore && matches > bestMatches) ||
                        (score == bestScore && matches == bestMatches && mismatches < bestMismatches) ||
                        (score == bestScore && matches == bestMatches && mismatches == bestMismatches &&
                         (bestBase < 0 || base < bestBase))) {
                        bestScore = score;
                        bestMatches = matches;
                        bestMismatches = mismatches;
                        bestBase = base;
                        bestStride = stride;
                    }
                }
            }
        }

        bool changed = false;
        if (bestMatches >= 2 && bestBase >= 0 && bestStride > 0 && bestMismatches <= 2) {
            changed = owner_.visibleItemEntryBaseRef() != bestBase ||
                      owner_.visibleItemStrideRef() != bestStride;
            owner_.visibleItemEntryBaseRef() = bestBase;
            owner_.visibleItemStrideRef() = bestStride;
            owner_.visibleItemLayoutVerifiedRef() = true;
            LOG_INFO("Detected TBC PLAYER_VISIBLE_ITEM display layout: base=", bestBase,
                     " stride=", bestStride, " (matches=", bestMatches,
                     " mismatches=", bestMismatches, " score=", bestScore, ")");
        } else {
            // TBC exposes display IDs rather than item entries, but private cores
            // are not perfectly consistent about the base offset. Keep the known
            // 2.4.x fallback active without marking it verified, so later local
            // equipment updates can still detect a better layout.
            const int kTbcFallbackBase = tbcVisibleItemBaseFallback();
            constexpr int kTbcFallbackStride = kTbcVisibleItemStride;
            changed = owner_.visibleItemEntryBaseRef() != kTbcFallbackBase ||
                      owner_.visibleItemStrideRef() != kTbcFallbackStride;
            owner_.visibleItemEntryBaseRef() = kTbcFallbackBase;
            owner_.visibleItemStrideRef() = kTbcFallbackStride;
            static bool loggedProvisionalLayout = false;
            if (!loggedProvisionalLayout) {
                loggedProvisionalLayout = true;
                LOG_INFO("Using provisional TBC PLAYER_VISIBLE_ITEM display layout: base=",
                         kTbcFallbackBase, " stride=", kTbcFallbackStride,
                         " (waiting for local display-ID confirmation)");
            }
            if (visibleEquipmentFieldDiagEnabled()) {
                LOG_INFO("TBC visible layout detection pending: localDisplayIds=", nonZero,
                         " bestBase=", bestBase, " bestStride=", bestStride,
                         " matches=", bestMatches, " mismatches=", bestMismatches,
                         " score=", bestScore);
            }
        }

        if (changed || owner_.visibleItemLayoutVerifiedRef()) {
            for (const auto& [guid, ent] : owner_.getEntityManager().getEntities()) {
                if (!ent || ent->getType() != ObjectType::PLAYER) continue;
                if (guid == owner_.getPlayerGuid()) continue;
                updateOtherPlayerVisibleItems(guid, ent->getFields());
            }
        }
        return;
    }
    if (owner_.lastPlayerFieldsRef().empty()) return;

    if (isActiveExpansion("tbc")) {
        owner_.visibleItemEntryBaseRef() = tbcVisibleItemBaseFallback();
        owner_.visibleItemStrideRef() = kTbcVisibleItemStride;
    }

    std::array<uint32_t, 19> equipEntries{};
    int nonZero = 0;
    // Prefer authoritative equipped item entry IDs derived from item objects (onlineItems_),
    // because Inventory::ItemDef may not be populated yet if templates haven't been queried.
    for (int i = 0; i < 19; i++) {
        uint64_t itemGuid = owner_.equipSlotGuidsRef()[i];
        if (itemGuid != 0) {
            auto it = owner_.onlineItemsRef().find(itemGuid);
            if (it != owner_.onlineItemsRef().end() && it->second.entry != 0) {
                equipEntries[i] = it->second.entry;
            }
        }
        if (equipEntries[i] == 0) {
            const auto& slot = owner_.inventoryRef().getEquipSlot(static_cast<EquipSlot>(i));
            equipEntries[i] = slot.empty() ? 0u : slot.item.itemId;
        }
        if (equipEntries[i] != 0) nonZero++;
    }
    if (nonZero < 2) return;

    const uint16_t maxKey = owner_.lastPlayerFieldsRef().back().first;
    int bestBase = -1;
    int bestStride = 0;
    int bestMatches = 0;
    int bestMismatches = 9999;
    int bestScore = -999999;

    const std::array<int, 5> strides = isActiveExpansion("tbc")
        ? std::array<int, 5>{16, 2, 3, 4, 1}
        : std::array<int, 5>{2, 3, 4, 1, 16};
    for (int stride : strides) {
        for (const auto& [baseIdxU16, _v] : owner_.lastPlayerFieldsRef()) {
            const int base = static_cast<int>(baseIdxU16);
            if (base + 18 * stride > static_cast<int>(maxKey)) continue;

            int matches = 0;
            int mismatches = 0;
            for (int s = 0; s < 19; s++) {
                uint32_t want = equipEntries[s];
                if (want == 0) continue;
                const uint16_t idx = static_cast<uint16_t>(base + s * stride);
                auto it = owner_.lastPlayerFieldsRef().find(idx);
                if (it == owner_.lastPlayerFieldsRef().end()) continue;
                if (it->second == want) {
                    matches++;
                } else if (it->second != 0) {
                    mismatches++;
                }
            }

            int score = matches * 2 - mismatches * 3;
            if (score > bestScore ||
                (score == bestScore && matches > bestMatches) ||
                (score == bestScore && matches == bestMatches && mismatches < bestMismatches) ||
                (score == bestScore && matches == bestMatches && mismatches == bestMismatches && base < bestBase)) {
                bestScore = score;
                bestMatches = matches;
                bestMismatches = mismatches;
                bestBase = base;
                bestStride = stride;
            }
        }
    }

    if (bestMatches >= 2 && bestBase >= 0 && bestStride > 0 && bestMismatches <= 1) {
        owner_.visibleItemEntryBaseRef() = bestBase;
        owner_.visibleItemStrideRef() = bestStride;
        owner_.visibleItemLayoutVerifiedRef() = true;
        LOG_INFO("Detected PLAYER_VISIBLE_ITEM entry layout: base=", owner_.visibleItemEntryBaseRef(),
                 " stride=", owner_.visibleItemStrideRef(), " (matches=", bestMatches,
                 " mismatches=", bestMismatches, " score=", bestScore, ")");

        // Backfill existing player entities already in view.
        for (const auto& [guid, ent] : owner_.getEntityManager().getEntities()) {
            if (!ent || ent->getType() != ObjectType::PLAYER) continue;
            if (guid == owner_.getPlayerGuid()) continue;
            updateOtherPlayerVisibleItems(guid, ent->getFields());
        }
    }
    // If heuristic didn't find a match, keep using the default WotLK layout (base=284, stride=2).
}

void InventoryHandler::updateOtherPlayerVisibleItems(uint64_t guid, const FlatFieldMap& fields) {
    if (guid == 0 || guid == owner_.getPlayerGuid()) return;

    // Use the current base/stride (defaults are correct for WotLK 3.3.5a: base=284, stride=2).
    // The heuristic may refine these later, but we proceed immediately with whatever values
    // are set rather than waiting for verification.
    const bool valuesAreDisplayIds = usesVisibleItemDisplayIds();
    int base = owner_.visibleItemEntryBaseRef();
    int stride = owner_.visibleItemStrideRef();
    if (isActiveExpansion("tbc") && !owner_.visibleItemLayoutVerifiedRef()) {
        const int kTbcFallbackBase = tbcVisibleItemBaseFallback();
        constexpr int kTbcFallbackStride = kTbcVisibleItemStride;
        if (base != kTbcFallbackBase || stride != kTbcFallbackStride) {
            base = kTbcFallbackBase;
            stride = kTbcFallbackStride;
            owner_.visibleItemEntryBaseRef() = base;
            owner_.visibleItemStrideRef() = stride;
        }
    }
    if (base < 0 || stride <= 0) return; // Defensive: should never happen with defaults.

    std::array<uint32_t, 19> newEntries{};
    std::array<uint32_t, 19> newEnchants{};
    for (int s = 0; s < 19; s++) {
        uint16_t idx = static_cast<uint16_t>(base + s * stride);
        auto it = fields.find(idx);
        if (it != fields.end()) newEntries[s] = visibleItemEntryField(it->second);
        // The dword beside the entry, the enchantment half of the pair.  Only at
        // stride 2, which is the layout rather than a guess: 0x006de360 reads the
        // pair as `block + 0x21c + slot*8`, eight bytes a slot, and the descriptor
        // records at 0x00ac4800 name ENTRYID then ENCHANTMENT with nothing between
        // them.  A layout the heuristic settled on with another stride has no pair
        // to read - `idx + 1` would be the next slot's entry - so it stays blank.
        if (stride == 2) {
            const auto eit = fields.find(static_cast<uint16_t>(idx + 1));
            if (eit != fields.end()) newEnchants[s] = eit->second;
        }
    }

    int nonZero = 0;
    for (uint32_t e : newEntries) { if (e != 0) nonZero++; }
    const bool hasVisibleBodySlot =
        newEntries[2] != 0 ||  // shoulders
        newEntries[4] != 0 ||  // chest
        newEntries[6] != 0 ||  // legs
        newEntries[7] != 0 ||  // feet
        newEntries[9] != 0 ||  // hands
        newEntries[15] != 0 || // main hand
        newEntries[16] != 0;   // off hand
    const bool sparseTbcVisible =
        valuesAreDisplayIds &&
        (nonZero == 0 || nonZero < 4 || (!hasVisibleBodySlot && nonZero < 8));
    const bool hasInspectedEntries =
        owner_.inspectedPlayerItemEntriesRef().find(guid) != owner_.inspectedPlayerItemEntriesRef().end();

    // Dump raw fields around visible item range to find the correct offset
    static int dumpCount = 0;
    if (dumpCount < 3 && fields.size() > 20) {
        dumpCount++;
        std::string dump;
        for (const auto& [idx, val] : fields) {
            if (idx >= 270 && idx <= 340 && val != 0) {
                char buf[32];
                snprintf(buf, sizeof(buf), " [%u]=%u", idx, val);
                dump += buf;
            }
        }
        LOG_DEBUG("RAW FIELDS 270-340:", dump);
    }
    static int diagDumpCount = 0;
    if (visibleEquipmentFieldDiagEnabled() && diagDumpCount < 8 && fields.size() > 20) {
        diagDumpCount++;
        std::ostringstream dump;
        int emitted = 0;
        uint16_t maxField = 0;
        for (const auto& [idx, val] : fields) {
            if (idx > maxField) maxField = idx;
            if (idx < 220 || idx > 760 || val == 0) continue;
            dump << " [" << idx << "]=" << val;
            if (++emitted >= 180) {
                dump << " ...";
                break;
            }
        }
        LOG_INFO("VISIBLE EQUIP FIELD DIAG guid=0x", std::hex, guid, std::dec,
                 " fieldCount=", fields.size(), " maxField=", maxField,
                 " base=", base, " stride=", stride,
                 " verified=", owner_.visibleItemLayoutVerifiedRef(),
                 " nonZero[220-760]=", dump.str());
    }

    if (nonZero > 0) {
        LOG_DEBUG("updateOtherPlayerVisibleItems: guid=0x", std::hex, guid, std::dec,
                 " nonZero=", nonZero, " base=", base, " stride=", stride,
                 " values=", (valuesAreDisplayIds ? "displayIds" : "itemEntries"),
                 " head=", newEntries[0], " shoulders=", newEntries[2],
                 " chest=", newEntries[4], " legs=", newEntries[6],
                 " mainhand=", newEntries[15], " offhand=", newEntries[16]);
    }

    if (sparseTbcVisible && hasInspectedEntries) {
        LOG_DEBUG("updateOtherPlayerVisibleItems: guid=0x", std::hex, guid, std::dec,
                  " sparse TBC visible fields ignored; inspect gear already cached");
    }

    bool changed = false;
    auto& old = owner_.otherPlayerVisibleItemEntriesRef()[guid];
    if (old != newEntries) {
        old = newEntries;
        changed = true;
    }
    // Kept beside the entries because that is the pair they arrive in.  Not
    // folded into `changed`: the entry is what redresses a model, and an
    // enchantment change on the player's own weapon arrives through the item
    // object rather than this table.  GameHandler::visibleItemRecord answers
    // these two together, as the client's fallback record does.
    owner_.otherPlayerVisibleItemEnchantsRef()[guid] = newEnchants;
    // The helm and cloak switches dress the model too (0x006e0fd0).
    {
        auto fit = fields.find(fieldIndex(UF::PLAYER_FLAGS));
        const uint32_t hide =
            player_display::hideBits(fit != fields.end() ? fit->second : 0u);
        auto [hit, inserted] = otherPlayerHideBits_.try_emplace(guid, hide);
        if (!inserted && hit->second != hide) {
            hit->second = hide;
            changed = true;
        }
    }

    if (valuesAreDisplayIds) {
        if (sparseTbcVisible && hasInspectedEntries) {
            return;
        }
        if (changed) {
            owner_.otherPlayerVisibleDirtyRef().insert(guid);
            emitOtherPlayerEquipment(guid);
        }
        return;
    }

    // Request item templates for any new visible entries.
    for (uint32_t entry : newEntries) {
        if (entry == 0) continue;
        if (!owner_.itemInfoCacheRef().count(entry) && !owner_.pendingItemQueriesRef().count(entry)) {
            queryItemInfo(entry, 0);
        }
    }

    // All-zero entries are a naked player, not a reason to inspect: 12340
    // dresses others from these fields only (0x006de360) and never sends
    // CMSG_INSPECT on its own.

    if (changed) {
        owner_.otherPlayerVisibleDirtyRef().insert(guid);
        emitOtherPlayerEquipment(guid);
    }
}

void InventoryHandler::cacheInspectedPlayerEquipment(uint64_t guid, const std::array<uint32_t, 19>& itemEntries,
                                                     const std::array<ItemLinkInstance, 19>& instances) {
    if (guid == 0) return;

    owner_.inspectedPlayerItemEntriesRef()[guid] = itemEntries;
    // One row per slot, entry and instance together: 0x006cdf30 reads them out
    // of the inspect block in one run and writes them into one 72-byte record,
    // so splitting them across two writes would be the client's row in name only.
    // Written even when empty, so a re-inspect that answers with less clears what
    // the last one left behind instead of pairing old numbers with new entries.
    owner_.inspectedPlayerItemInstancesRef()[guid] = instances;

    std::array<uint32_t, 19> displayIds{};
    std::array<uint8_t, 19> invTypes{};
    int entries = 0;
    int resolved = 0;

    for (int s = 0; s < 19; ++s) {
        const uint32_t entry = itemEntries[s];
        if (entry == 0) continue;
        entries++;

        auto infoIt = owner_.itemInfoCacheRef().find(entry);
        if (infoIt != owner_.itemInfoCacheRef().end()) {
            displayIds[s] = infoIt->second.displayInfoId;
            invTypes[s] = static_cast<uint8_t>(infoIt->second.inventoryType);
            resolved++;
            continue;
        }

        queryItemInfo(entry, 0);
    }

    LOG_DEBUG("cacheInspectedPlayerEquipment: guid=0x", std::hex, guid, std::dec,
              " entries=", entries, " resolved=", resolved,
              " head=", displayIds[0], " shoulders=", displayIds[2],
              " chest=", displayIds[4], " legs=", displayIds[6],
              " mainhand=", displayIds[15], " offhand=", displayIds[16]);

    if (resolved > 0 && owner_.playerEquipmentCallbackRef()) {
        player_display::applyHidden(hiddenFor(guid), displayIds, invTypes);
        owner_.playerEquipmentCallbackRef()(guid, displayIds, invTypes);
    }
}

/// What another player is visibly wearing, without announcing it.
///
/// emitOtherPlayerEquipment pushes this to whoever registered the callback,
/// which suits the world - a spawn happens and the model is dressed. A
/// portrait asks the other way round: it is drawn for whichever unit a frame
/// has claimed, at a moment nothing has just changed. Same resolution, so it
/// is the same code rather than a second reading of the same two layouts.
///
/// False when nothing is known yet, which is different from "wearing nothing"
/// - the difference between leaving a model as it is and stripping it.
bool InventoryHandler::resolvePlayerEquipment(
        std::array<uint32_t, 19>& displayIds,
        std::array<uint8_t, 19>& invTypes) const {
    displayIds = {};
    invTypes = {};
    int resolved = 0;
    // The nineteen equipment slots, in the order the visible-item fields use -
    // which is the order the slots themselves are in.
    for (int slot = 0; slot < 19; ++slot) {
        const auto& equipped =
            owner_.inventoryRef().getEquipSlot(static_cast<EquipSlot>(slot));
        if (equipped.empty()) continue;
        // The item as the inventory holds it, and the template behind it when
        // the inventory's copy has not been filled in yet: an item known only
        // by its entry until its query comes back is the ordinary case on the
        // first frames after login.
        uint32_t displayId = equipped.item.displayInfoId;
        uint8_t invType = equipped.item.inventoryType;
        if (displayId == 0) {
            auto infoIt = owner_.itemInfoCacheRef().find(equipped.item.itemId);
            if (infoIt == owner_.itemInfoCacheRef().end()) continue;
            displayId = infoIt->second.displayInfoId;
            invType = static_cast<uint8_t>(infoIt->second.inventoryType);
        }
        if (displayId == 0) continue;
        displayIds[static_cast<size_t>(slot)] = displayId;
        invTypes[static_cast<size_t>(slot)] = invType;
        ++resolved;
    }
    // Drawn as the unit in the world is: without a helm or a cloak not shown.
    player_display::applyHidden(player_display::hideBits(owner_.isHelmVisible(), owner_.isCloakVisible()), displayIds,
                                invTypes);
    return resolved > 0;
}

bool InventoryHandler::resolveOtherPlayerEquipment(
        uint64_t guid, std::array<uint32_t, 19>& displayIds,
        std::array<uint8_t, 19>& invTypes) const {
    displayIds = {};
    invTypes = {};
    // This character, out of this character's own inventory.
    //
    // The table below is built from other players' visible-item fields and
    // updateOtherPlayerVisibleItems refuses the player's own guid outright, so
    // asking it about the player answered "nothing known" - and every portrait
    // drawn from that answer put the player in nothing but their skin. That is
    // what targeting yourself showed: the player frame draws from the character
    // list and was dressed, and the target frame drew the same character bare.
    if (guid != 0 && guid == owner_.getPlayerGuid()) {
        return resolvePlayerEquipment(displayIds, invTypes);
    }
    auto it = owner_.otherPlayerVisibleItemEntriesRef().find(guid);
    if (it == owner_.otherPlayerVisibleItemEntriesRef().end()) return false;

    if (usesVisibleItemDisplayIds()) {
        displayIds = it->second;
        invTypes = inferredVisibleInventoryTypes();
        bool any = false;
        for (uint32_t displayId : displayIds) any = any || displayId != 0;
        player_display::applyHidden(hiddenFor(guid), displayIds, invTypes);
        return any;
    }

    bool anyEntry = false;
    int resolved = 0;
    for (int s = 0; s < 19; s++) {
        const uint32_t entry = it->second[s];
        if (entry == 0) continue;
        anyEntry = true;
        auto infoIt = owner_.itemInfoCacheRef().find(entry);
        if (infoIt == owner_.itemInfoCacheRef().end()) continue;
        displayIds[s] = infoIt->second.displayInfoId;
        invTypes[s] = static_cast<uint8_t>(infoIt->second.inventoryType);
        resolved++;
    }
    player_display::applyHidden(hiddenFor(guid), displayIds, invTypes);
    // Entries with nothing resolved is "the item queries have not come back",
    // not "bare". Answering true there would dress the model in nothing.
    return !anyEntry || resolved > 0;
}

uint32_t InventoryHandler::hiddenFor(uint64_t guid) const {
    auto it = otherPlayerHideBits_.find(guid);
    return it != otherPlayerHideBits_.end() ? it->second : 0u;
}

void InventoryHandler::emitOtherPlayerEquipment(uint64_t guid) {
    if (!owner_.playerEquipmentCallbackRef()) return;
    auto it = owner_.otherPlayerVisibleItemEntriesRef().find(guid);
    if (it == owner_.otherPlayerVisibleItemEntriesRef().end()) return;

    std::array<uint32_t, 19> displayIds{};
    std::array<uint8_t, 19> invTypes{};
    if (usesVisibleItemDisplayIds()) {
        displayIds = it->second;
        invTypes = inferredVisibleInventoryTypes();
        int nonZeroDisplay = 0;
        for (uint32_t displayId : displayIds) {
            if (displayId != 0) nonZeroDisplay++;
        }

        LOG_DEBUG("emitOtherPlayerEquipment: guid=0x", std::hex, guid, std::dec,
                 " TBC displayIds=", nonZeroDisplay,
                 " head=", displayIds[0], " shoulders=", displayIds[2],
                 " chest=", displayIds[4], " legs=", displayIds[6],
                 " mainhand=", displayIds[15], " offhand=", displayIds[16]);

        if (nonZeroDisplay == 0) return;
        player_display::applyHidden(hiddenFor(guid), displayIds, invTypes);
        owner_.playerEquipmentCallbackRef()(guid, displayIds, invTypes);
        owner_.otherPlayerVisibleDirtyRef().erase(guid);
        return;
    }

    bool anyEntry = false;
    int resolved = 0, unresolved = 0;

    for (int s = 0; s < 19; s++) {
        uint32_t entry = it->second[s];
        if (entry == 0) continue;
        anyEntry = true;
        auto infoIt = owner_.itemInfoCacheRef().find(entry);
        if (infoIt == owner_.itemInfoCacheRef().end()) { unresolved++; continue; }
        displayIds[s] = infoIt->second.displayInfoId;
        invTypes[s] = static_cast<uint8_t>(infoIt->second.inventoryType);
        resolved++;
    }

    LOG_DEBUG("emitOtherPlayerEquipment: guid=0x", std::hex, guid, std::dec,
             " entries=", (anyEntry ? "yes" : "none"),
             " resolved=", resolved, " unresolved=", unresolved,
             " head=", displayIds[0], " shoulders=", displayIds[2],
             " chest=", displayIds[4], " legs=", displayIds[6],
             " mainhand=", displayIds[15], " offhand=", displayIds[16]);

    // Don't emit all-zero displayIds - that strips existing equipment for no reason.
    // Wait until at least one item resolves before applying.
    if (anyEntry && resolved == 0) {
        LOG_DEBUG("emitOtherPlayerEquipment: skipping all-zero emit (waiting for item queries)");
        return;
    }

    player_display::applyHidden(hiddenFor(guid), displayIds, invTypes);
    owner_.playerEquipmentCallbackRef()(guid, displayIds, invTypes);
    owner_.otherPlayerVisibleDirtyRef().erase(guid);
}

void InventoryHandler::otherPlayerDressState(uint64_t guid, bool& wearsAnything, bool& itemsAsked) const {
    wearsAnything = false;
    itemsAsked = false;
    const auto it = owner_.otherPlayerVisibleItemEntriesRef().find(guid);
    if (it == owner_.otherPlayerVisibleItemEntriesRef().end()) return;
    for (uint32_t entry : it->second) {
        if (entry == 0) continue;
        wearsAnything = true;
        // Display ids need no answer; an entry does until it is known.
        if (!usesVisibleItemDisplayIds() && !owner_.itemInfoCacheRef().count(entry) &&
            owner_.pendingItemQueriesRef().count(entry)) {
            itemsAsked = true;
        }
    }
}

void InventoryHandler::emitAllOtherPlayerEquipment() {
    if (!owner_.playerEquipmentCallbackRef()) return;
    for (const auto& [guid, _] : owner_.otherPlayerVisibleItemEntriesRef()) {
        emitOtherPlayerEquipment(guid);
    }
}

// ============================================================
// Moved opcode handlers (from GameHandler::registerOpcodeHandlers)
// ============================================================

void InventoryHandler::handleTrainerBuySucceeded(network::Packet& packet) {
    // Read and dropped: 12340 has no handler for this opcode at all. The
    // spell's own SMSG_LEARNED_SPELL puts it in the book, says SPELLS_CHANGED
    // and the line, and works the trainer's services out again with
    // TRAINER_UPDATE (0x006e7b00 -> 0x00596b00); the coins' field says it for
    // the price (0x006da070). This added the spell and raised both events a
    // second time.
    /*uint64_t guid =*/ packet.readUInt64();
    /*uint32_t spellId =*/ packet.readUInt32();
}

void InventoryHandler::handleTrainerBuyFailed(network::Packet& packet) {
    /*uint64_t trainerGuid =*/ packet.readUInt64();
    uint32_t spellId = packet.readUInt32();
    uint32_t errorCode = 0;
    if (packet.hasRemaining(4))
        errorCode = packet.readUInt32();
    // SMSG_TRAINER_BUY_FAILED reason codes (WoW 3.3.5a):
    //   0 = trainer service unavailable / cannot learn (requirements unmet, e.g. skill too low)
    //   1 = not enough money
    //   2 = does not meet requirements (class/race/level/skill)
    // No words for any of them: 0x006d8410 writes "Trainer service %d
    // unavailable" and the like to the developer console only. This printed
    // "Cannot learn X (not enough money)" in English, red and in chat.
    // Nor a sound: no game error is raised (0x005216f0 is not reached), so
    // there is neither the error's chime nor the character's line.
    LOG_INFO("SMSG_TRAINER_BUY_FAILED: spell=", spellId, " error=", errorCode);
}

// ============================================================
// Methods moved from GameHandler
// ============================================================

void InventoryHandler::initiateTrade(uint64_t targetGuid) {
    if (!owner_.isInWorld()) {
        LOG_WARNING("Cannot initiate trade: not in world or not connected");
        return;
    }

    // No words either way: InitiateTrade (0x00522600) does nothing for a unit
    // it cannot find and says nothing when it sends the request. This said
    // "You must target a player to trade with." and "Requesting trade with
    // target." in English.
    if (targetGuid == 0) return;
    // Oneself: ERR_TRADE_SELF (0x00522600).
    if (targetGuid == owner_.getPlayerGuid()) {
        owner_.raiseUiError(interfaceString("ERR_TRADE_SELF", "You can't trade with yourself."));
        return;
    }

    // 0x00703cf0: not with a partner already (ERR_ALREADY_TRADING), and not
    // again within a second of the last request.
    const auto nowMs = static_cast<uint32_t>(core::appTimeSeconds() * 1000.0);
    switch (go_interaction::tradeInitiate(tradePeerGuid_, nowMs, tradeResendAtMs_)) {
        case go_interaction::TradeInitiate::AlreadyTrading:
            owner_.raiseUiError(interfaceString("ERR_ALREADY_TRADING", "You are already trading."));
            return;
        case go_interaction::TradeInitiate::TooSoon:
            return;
        case go_interaction::TradeInitiate::Send:
            break;
    }
    tradeResendAtMs_ = nowMs + 1000;

    auto packet = InitiateTradePacket::build(targetGuid);
    owner_.getSocket()->send(packet);
    // The one asked is the partner from here (0xca0fe8), which the window
    // opens with (TRADE_STATUS 2, 0x005873e0 -> 0x005870a0), and this player
    // the one who asked (0xca0fe0).
    tradePeerGuid_ = targetGuid;
    tradeInitiated_ = true;
    // ERR_INITIATE_TRADE_S with the name (0x0067d770): now if it is known,
    // otherwise once it comes (0x00703c60).
    auto nit = owner_.getPlayerNameCache().find(targetGuid);
    // Whom the request went to, for the refusals that name them.
    tradeRequestName() = nit != owner_.getPlayerNameCache().end() ? nit->second : std::string{};
    if (nit != owner_.getPlayerNameCache().end() && !nit->second.empty()) {
        tradeRequestNameGuid_ = 0;
        owner_.addSystemChatMessage(interfaceFormat("ERR_INITIATE_TRADE_S",
            "You have requested to trade with %s.", {nit->second}));
    } else {
        tradeRequestNameGuid_ = targetGuid;
        owner_.queryPlayerName(targetGuid);
    }
    LOG_INFO("Initiated trade with target: 0x", std::hex, targetGuid, std::dec);
}

void InventoryHandler::onPlayerNameKnown(uint64_t guid, const std::string& name) {
    if (guid == 0 || guid != tradeRequestNameGuid_) return;
    tradeRequestNameGuid_ = 0;
    tradeRequestName() = name;
    owner_.addSystemChatMessage(interfaceFormat("ERR_INITIATE_TRADE_S",
        "You have requested to trade with %s.", {name}));
}

void InventoryHandler::addMoneyCopper(uint32_t amount) {
    if (amount == 0) return;
    owner_.playerMoneyCopperRef() += amount;
    // Nothing said: the original has no "You receive 0g 1s 5c." - money it is
    // told about is worded by the packet that brought it (YOU_LOOT_MONEY,
    // ERR_QUEST_REWARD_MONEY_S, ...), not by the purse changing.
}

// ============================================================
// Repair cost estimation from DBC data
// ============================================================

void InventoryHandler::loadRepairDbc() const {
    if (repairDbcLoaded_) return;

    auto* am = owner_.services().assetManager;
    // Not an attempt: the assets are not there to read yet, and a
    // caller can reach this before they are. Marking it loaded here
    // meant one early call disabled this file for the whole session.
    if (!am || !am->isInitialized()) return;
    repairDbcLoaded_ = true;

    // DurabilityCosts.dbc: field 0 = itemLevel (key), fields 1-29 = cost multipliers
    // Columns 1-21 = weapon subclass (0-20), columns 22-29 = armor subclass (0-7)
    auto costsDbc = am->loadDBC("DurabilityCosts.dbc");
    if (costsDbc && costsDbc->isLoaded()) {
        uint32_t count = costsDbc->getRecordCount();
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t itemLevel = costsDbc->getUInt32(i, 0);
            std::array<uint32_t, 29> mults{};
            for (uint32_t f = 0; f < 29; ++f)
                mults[f] = costsDbc->getUInt32(i, f + 1);
            durabilityCosts_[itemLevel] = mults;
        }
    }

    // DurabilityQuality.dbc: field 0 = id (key), field 1 = quality_mod (float)
    auto qualDbc = am->loadDBC("DurabilityQuality.dbc");
    if (qualDbc && qualDbc->isLoaded()) {
        uint32_t count = qualDbc->getRecordCount();
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t id = qualDbc->getUInt32(i, 0);
            float mod = qualDbc->getFloat(i, 1);
            durabilityQuality_[id] = mod;
        }
    }
}

uint32_t InventoryHandler::estimateItemRepairCost(uint64_t itemGuid) const {
    auto itemIt = owner_.onlineItemsRef().find(itemGuid);
    if (itemIt == owner_.onlineItemsRef().end()) return 0;
    const auto& item = itemIt->second;

    if (item.maxDurability == 0 || item.curDurability >= item.maxDurability) return 0;
    uint32_t lostDur = item.maxDurability - item.curDurability;

    auto infoIt = owner_.itemInfoCacheRef().find(item.entry);
    if (infoIt == owner_.itemInfoCacheRef().end()) return 0;
    const auto& info = infoIt->second;

    loadRepairDbc();

    // Look up DurabilityCosts multiplier for this itemLevel
    auto costIt = durabilityCosts_.find(info.itemLevel);
    if (costIt == durabilityCosts_.end()) return 0;

    // Determine column index: weapon (class=2) uses subClass directly,
    // armor (class=4) uses subClass + 21
    uint32_t colIndex = 0;
    if (info.itemClass == 2) { // ITEM_CLASS_WEAPON
        colIndex = info.subClass;
    } else if (info.itemClass == 4) { // ITEM_CLASS_ARMOR
        colIndex = info.subClass + 21;
    } else {
        return 0; // only weapons and armor have durability
    }
    if (colIndex >= 29) return 0;

    uint32_t dmultiplier = costIt->second[colIndex];
    if (dmultiplier == 0) return 0;

    // Quality modifier lookup: index is (quality + 1) * 2
    uint32_t qualIndex = (info.quality + 1) * 2;
    auto qualIt = durabilityQuality_.find(qualIndex);
    if (qualIt == durabilityQuality_.end()) return 0;
    float qualMod = qualIt->second;

    uint32_t cost = static_cast<uint32_t>(lostDur * dmultiplier * qualMod);
    if (cost == 0 && lostDur > 0) cost = 1; // minimum 1 copper
    return cost;
}

uint32_t InventoryHandler::estimateRepairAllCost() const {
    // What GetRepairAllCost says (0x00585990): the merchant's discount off,
    // the bank not in it.
    const auto all = owner_.repairAllCost();
    return all ? all->cost : 0;
}

} // namespace game
} // namespace wowee
