#pragma once

#include "game/client_text_copy.hpp"
#include "game/equipment_sets.hpp"
#include "game/world_packets.hpp"
#include "game/auction_query_gate.hpp"
#include "game/opcode_table.hpp"
#include "game/item_text.hpp"      // ItemLinkInstance - what a trade row's link carries
#include "game/inventory.hpp"
#include "game/inventory_change.hpp"
#include "game/handler_types.hpp"
#include "network/packet.hpp"
#include <array>
#include <chrono>
#include <cmath>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wowee {
namespace game {

class GameHandler;

/// One row of the paper-style list the mail compose frame offers.
struct StationeryOption {
    /// Stationery.dbc's row id, which is what CMSG_SEND_MAIL carries and what
    /// the realm hands back on the letter this one wrote.
    uint32_t id = 0;
    /// The item the paper is sold as, and the thing the player has to be
    /// carrying to be offered the row at all - unless its flag says otherwise.
    uint32_t itemId = 0;
    /// Stationery.dbc's art column, pasted into Interface\Stationery\..1 and ..2.
    std::string texture;
    /// That item's name, empty until its query answer lands.
    std::string name;
    /// What a vendor asks for it, in copper - only when the player is not
    /// carrying one.
    uint32_t cost = 0;
    /// False draws no price at all, which is how the client marks a paper the
    /// player already has.
    bool hasCost = false;
    bool owned = false;
};

class InventoryHandler {
public:
    using PacketHandler = std::function<void(network::Packet&)>;
    using DispatchTable = std::unordered_map<LogicalOpcode, PacketHandler>;

    explicit InventoryHandler(GameHandler& owner);

    /// Announce that the bags changed, one event per bag.
    ///
    /// WoW passes the bag that changed as the event's first argument, and the
    /// interface redraws only the bag whose id matches it - so an event with no
    /// id redraws nothing at all. That is why an item dragged to a new slot
    /// stayed drawn in its old one until the bag was closed and reopened.
    void fireBagUpdates();
    /// A change of the item itself that its slot does not show - an
    /// enchantment, its flags: told as 0x00707f50 does, for the bag it is in.
    void announceItemChanged(uint64_t itemGuid);
    /// An item object of the player's ends (0x0070afc0 -> 0x005e84c0): called
    /// while the bags still hold it.
    void announceItemDestroyed(uint64_t itemGuid);
    /// A vendor's row asked for an item not known yet (0x00584680): asked of
    /// the server, and counted until it is answered. MERCHANT_UPDATE goes out
    /// with the last of them (0x005844c0), not with each.
    void askMerchantItem(uint32_t itemId);
    /// A cost item (GetMerchantItemCostItem 0x00584820) or a buyback row's
    /// item (GetBuybackItemInfo 0x00585070) not known yet: asked of the server
    /// with the callback 0x005840b0, which raises MERCHANT_UPDATE when the
    /// record comes, window open or not. `join` (0x0067ca30's last argument,
    /// 1 for the cost item) adds no callback while one is already waiting for
    /// that item; a buyback row adds one per call.
    void askMerchantRecord(uint32_t itemId, bool join);
    /// SMSG_ITEM_PUSH_RESULT's tutorials (0x00523900), once the item's
    /// template is known.
    void triggerItemPushTutorials(uint64_t receiver, const ItemQueryResponseData& info, uint8_t bagSlot,
                                  uint32_t slot);

    void registerOpcodes(DispatchTable& table);

    /// Advances the fallback that announces looted money when the server
    /// never sends SMSG_LOOT_MONEY_NOTIFY.
    ///
    /// Taking gold arms a 0.4s timer here and nothing ticked it: GameHandler
    /// had its own copy of these members and ticked those, and its copy is
    /// never set to anything but zero. So on a server that does not send the
    /// notify, looting money said nothing and played no coin.
    void tickLootMoneyFallback(float deltaTime);

    // ---- Item text (books / readable items) ----
    bool isItemTextOpen() const { return itemTextOpen_; }
    const std::string& getItemText() const { return itemText_; }
    void dropItemText();
    void queryItemText(uint64_t itemGuid);

    // ---- Trade ----
    enum class TradeStatus : uint8_t {
        None = 0, PendingIncoming, Open, Accepted, Complete
    };

    // WoW trade window: 7 slots total. Slots 0-5 are transferred to the partner;
    // slot 6 (TRADE_SLOT_NONTRADED) is the "will not be traded" slot - you place your
    // own item there so the partner can enchant/craft on it without it changing hands.
    static constexpr int TRADE_SLOT_COUNT        = 7;
    static constexpr int TRADE_SLOT_NONTRADED    = 6;

    struct TradeSlot {
        uint32_t itemId      = 0;
        uint32_t displayId   = 0;
        uint32_t stackCount  = 0;
        uint64_t itemGuid    = 0;
        /// What the offer said about *this copy* of the item: the permanent
        /// enchant, the three socketed gems, the rolled property and its seed.
        /// The extended packet carries all six per slot - the client keeps them
        /// in the row it mirrors for the partner's half (0xca0b80, 0x50 bytes a
        /// slot) and answers its link and its name from them, so a traded item
        /// that was enchanted, socketed or rolled reads as itself.
        ItemLinkInstance inst;
        /// The rest of the row the packet lays down for a slot.  Nothing in the
        /// window reads any of it; 0x00586dc0 keeps a copy of each of these
        /// words for the partner's half (0xbfa400 through 0xbfa5c0) and compares
        /// the next offer against that copy, so an offer whose durability,
        /// charge count, lock or maker moved is a slot that changed and the
        /// slot's frame is told about it.
        uint64_t creatorGuid     = 0;
        uint64_t giftCreatorGuid = 0;
        uint32_t wrapped         = 0;
        uint32_t charges         = 0;
        uint32_t lockId          = 0;
        uint32_t maxDurability   = 0;
        uint32_t durability      = 0;

        /// The words a slot row is compared with - seventeen of the row's twenty
        /// dwords: everything but the display id (+0x04), which the client
        /// neither mirrors nor compares, and the two spare dwords (+0x1c, +0x2c)
        /// that a slot's row fills with zeroes.
        [[nodiscard]] bool sameOffer(const TradeSlot& other) const {
            return itemId == other.itemId
                && stackCount == other.stackCount
                && inst.enchantId == other.inst.enchantId
                && inst.gems == other.inst.gems
                && inst.randomPropertyId == other.inst.randomPropertyId
                && inst.seed == other.inst.seed
                && creatorGuid == other.creatorGuid
                && giftCreatorGuid == other.giftCreatorGuid
                && wrapped == other.wrapped
                && charges == other.charges
                && lockId == other.lockId
                && maxDurability == other.maxDurability
                && durability == other.durability;
        }
    };

    TradeStatus getTradeStatus() const { return tradeStatus_; }
    bool hasPendingTradeRequest() const { return tradeStatus_ == TradeStatus::PendingIncoming; }
    bool isTradeOpen() const { return tradeStatus_ == TradeStatus::Open || tradeStatus_ == TradeStatus::Accepted; }
    const std::string& getTradePeerName() const { return tradePeerName_; }
    uint64_t getTradePeerGuid() const { return tradePeerGuid_; }
    /// A player's name has come (0x0067d770's callback): ERR_INITIATE_TRADE_S
    /// if it is the one a trade request went to (0x00703c60).
    void onPlayerNameKnown(uint64_t guid, const std::string& name);
    const std::array<TradeSlot, TRADE_SLOT_COUNT>& getMyTradeSlots() const { return myTradeSlots_; }
    /// The item put into each own trade slot (0xbfa620, 0x005869a0), 0 for none.
    const std::array<uint64_t, TRADE_SLOT_COUNT>& getMyTradeItemGuids() const { return myTradeItemGuids_; }
    const std::array<TradeSlot, TRADE_SLOT_COUNT>& getPeerTradeSlots() const { return peerTradeSlots_; }
    uint64_t getMyTradeGold() const { return myTradeGold_; }
    uint64_t getPeerTradeGold() const { return peerTradeGold_; }
    /// The spell an offer's enchant slot names: the extended packet's last
    /// header dword, which 0x00704680 reads straight into 0xca0ff0 + side*4.
    /// Keyed by the packet's own discriminator (true = this player's offer).
    /// The trade window's bindings read the *other* side's - see
    /// lua_GetTradePlayerItemInfo for why that is the client and not a slip.
    uint32_t getTradeEnchantSpell(bool ownSide) const {
        return tradeEnchantSpell_[ownSide ? 0 : 1];
    }
    void acceptTradeRequest();
    void declineTradeRequest();
    void acceptTrade();
    void unacceptTrade();
    void cancelTrade();
    /// CancelTrade() (0x005109e0 -> 0x00704040): CMSG_CANCEL_TRADE alone,
    /// whatever the state; the realm's TRADE_STATUS closes what was open.
    void sendCancelTrade();
    /// BeginTrade() (0x005109d0 -> 0x00703e00): CMSG_BEGIN_TRADE alone,
    /// whatever the state.
    void sendBeginTrade();
    /// CloseTrade() (0x00587940), the trade window's OnHide.
    void closeTrade();
    /// `sayItemChanged`: TRADE_PLAYER_ITEM_CHANGED after it (0x005869a0);
    /// the window's opening with a held item (0x005870a0) says none.
    void setTradeItem(uint8_t tradeSlot, uint8_t srcBag, uint8_t srcSlot, bool sayItemChanged = true);
    void clearTradeItem(uint8_t tradeSlot);
    void setTradeGold(uint64_t amount);

    // ---- Loot ----
    void lootTarget(uint64_t targetGuid);
    /// The loot the player asks for other than by CMSG_LOOT (+0x18e0): the
    /// chest of the player's own open-lock cast (SPELL_GO, 0x006d6520), 0 at
    /// a new character's world entry (0x006e6b40).
    void setAskedLoot(uint64_t guid) { pendingLootGuid_ = guid; }
    /// Take the coin on the corpse. Its own request, with no slot:
    /// money is not one of the numbered loot slots on the wire even
    /// though the interface shows it as one.
    void lootMoney();
    /// Drop a temporary weapon enchant - a sharpening stone, poison, or a
    /// shaman's weapon imbue. Slot zero is the main hand and one the off hand,
    /// which is how the request numbers them; the interface counts from one.
    void cancelTempEnchantment(uint8_t handIndex);
    /// 0x00523640(1, takeRest ? 0 : 1, 0). A disenchanted, prospected or
    /// milled loot (types 4, 7, 8) still holding anything is taken at once
    /// before it is let go (0x00588f90(1)) - unless the close comes from
    /// moving (the (1, 1, 0) callers), which leaves it.
    void closeLoot(bool takeRest = true);
    bool isLootWindowOpen() const { return lootWindowOpen_; }
    const LootResponseData& getCurrentLoot() const { return currentLoot_; }
    /// The player's +0x18e8: whether the loot the player is opening now is
    /// taken at once (0x006cde50) - set by what begins it.
    /// 0x006cde50: the switch, and a loot already open is taken at once
    /// when it goes on (its guid +0x18e0 -> 0x00588f90).
    void setAutoLoot(bool enabled);
    /// 0x00588f90: the open loot taken, as far as it may be. `closing` is its
    /// argument 1 from 0x00523640: no LOOT_OPENED and no close of its own.
    void autoTakeLoot(bool closing = false);
    bool isAutoLoot() const { return autoLoot_; }
    void setAutoSellGrey(bool enabled) { autoSellGrey_ = enabled; }
    bool isAutoSellGrey() const { return autoSellGrey_; }
    void setAutoRepair(bool enabled) { autoRepair_ = enabled; }
    bool isAutoRepair() const { return autoRepair_; }

    // Master loot candidates (from SMSG_LOOT_MASTER_LIST)
    const std::vector<uint64_t>& getMasterLootCandidates() const { return masterLootCandidates_; }
    bool hasMasterLootCandidates() const {
        for (const uint64_t guid : masterLootCandidates_)
            if (guid != 0) return true;
        return false;
    }
    void lootMasterGive(uint8_t lootSlot, uint64_t targetGuid);

    // Group loot roll (aliased from handler_types.hpp)
    using LootRollEntry = game::LootRollEntry;
    /// The roll the interface means, or null when it has already closed.
    ///
    /// Every roll the player has open is kept. This used to hold one: a dungeon
    /// boss puts up several at once, each new roll overwrote the last, and a
    /// window already on screen then described the item from the roll after it
    /// - and rolling Need on it rolled on that one instead.
    const LootRollEntry* getLootRoll(int rollId) const {
        for (const auto& roll : lootRolls_) {
            if (roll.rollId == rollId) return &roll;
        }
        return nullptr;
    }
    void sendLootRoll(uint64_t objectGuid, uint32_t slot, uint8_t rollType);
    /// A worldport (0x00403b70 -> 0x006fafd0): every roll not yet answered is
    /// passed (CMSG_LOOT_ROLL, 0) and its window taken down
    /// (CANCEL_LOOT_ROLL); none is left.
    void passLootRollsForWorldport();
    /// Leaving the world (0x00406510 -> 0x006fafb0): the rolls are dropped,
    /// nothing sent and nothing said.
    void dropLootRolls() { lootRolls_.clear(); }
    /// Leaving the world (0x00571630): the mailbox's letters are let go.
    void forgetMailbox();

    // ---- Equipment Sets (aliased from handler_types.hpp) ----
    using EquipmentSetInfo = game::EquipmentSetInfo;
    const std::vector<EquipmentSetInfo>& getEquipmentSets() const { return equipmentSetInfo_; }
    /// The items a saved set holds, by equipment slot, and which slots it was
    /// told to leave alone. Held as item guids, which is what the server sends.
    /// Null when no set has that id.
    /// A slot the set leaves alone holds the guid 1.
    const std::array<uint64_t, 19>* getEquipmentSetItems(uint32_t setId) const {
        for (const auto& set : equipmentSets_) {
            if (set.setId == setId) return &set.items;
        }
        return nullptr;
    }
    uint32_t getEquipmentSetIgnoreMask(uint32_t setId) const {
        for (const auto& set : equipmentSets_) {
            if (set.setId == setId) return equipment_sets::ignoreMask(set);
        }
        return 0;
    }
    bool supportsEquipmentSets() const;
    /// Asks for the set's items to be put on (0x005ada20); false when that is
    /// refused, with its error said. `itemOnCursor`: an item is held.
    bool useEquipmentSet(const std::string& name, bool itemOnCursor);
    /// ignoredSlotMask: bit i set leaves equipment slot i out of the set.
    void saveEquipmentSet(const std::string& name, const std::string& iconName, uint32_t ignoredSlotMask);
    void renameEquipmentSet(const std::string& oldName, const std::string& newName, uint32_t ignoredSlotMask);
    void deleteEquipmentSet(const std::string& name);

    // ---- Vendor ----
    using BuybackItem = game::BuybackItem;
    void openVendor(uint64_t npcGuid);
    void closeVendor();
    // Drop the session-persistent buyback mirror (fresh character world entry).
    void clearBuybackState();
    void buyItem(uint64_t vendorGuid, uint32_t itemId, uint32_t slot, uint32_t count);
    /// 0x006d2ea0: bought into a chosen place, CMSG_BUY_ITEM_IN_SLOT - the
    /// vendor, the item and its vendor slot, the container's guid, the slot
    /// in it (u8) and the count.
    void buyItemInSlot(uint64_t vendorGuid, uint32_t itemId, uint32_t vendorSlot,
                       uint8_t wireBag, uint8_t wireSlot, uint32_t count);
    /// The guid of a container as the wire numbers it: the player's own for
    /// 0xFF (backpack, bank, keyring), else the bag sitting in that slot.
    [[nodiscard]] uint64_t containerGuid(uint8_t wireBag) const;
    void sellItem(uint64_t vendorGuid, uint64_t itemGuid, uint32_t count);
    void sellItemBySlot(int backpackIndex);
    void sellItemInBag(int bagIndex, int slotIndex);
    /// `row` is the number the buyback tab gave the row (BuybackItem(i) in
    /// FrameXML), resolved through buybackRow to the ring slot it stands for.
    void buyBackItem(uint32_t row);
    void repairItem(uint64_t vendorGuid, uint64_t itemGuid);
    void repairAll(uint64_t vendorGuid, bool useGuildBank = false);
    uint32_t estimateRepairAllCost() const;
    /// One item's repair cost from its lost durability (0x00708540).
    uint32_t estimateItemRepairCost(uint64_t itemGuid) const;
    /// The sale mirror, in the order the sales happened.  What the interface
    /// sees is buybackRowCount / buybackRow.
    const std::deque<BuybackItem>& getBuybackItems() const { return buybackItems_; }
    /// A player who left the world: its helm / cloak switches go with it, as
    /// its visible items do (the next create brings PLAYER_FLAGS again).
    void forgetPlayerHideBits(uint64_t guid) { otherPlayerHideBits_.erase(guid); }
    /// What taking a ring slot back costs, straight out of the player fields.
    ///
    /// The realm sets this, not the item's record: 0x00584b00 reads
    /// PLAYER_FIELD_BUYBACK_PRICE_1 + (wireSlot - 74) - bounds the index at 11
    /// and answers 0 past it - and 0x00585070 pushes exactly that as the row's
    /// third value, never the DBC sell price.  So a row can carry a price the
    /// item's own record does not mention, and the client shows the realm's.
    uint32_t buybackFieldPrice(uint32_t wireSlot) const;
    /// The buyback rows as the interface numbers them: ring slots the server has
    /// confirmed, in the order it publishes them, and nothing else.
    ///
    /// merchantframe.lua walks rows 1..GetNumBuybackItems() and asks each one
    /// for its item, so whatever is counted is whatever gets drawn and clicked.
    /// The original client's list holds only ring slots that actually hold an
    /// item and a price (0x00584bb0 admits a row on both tests, and 0x00585070,
    /// 0x005852c0 and 0x005855c0 all re-check the item), and GetNumBuybackItems (0x005843f0)
    /// answers no rows at all unless a merchant is open - it reads the merchant
    /// guid pair, the same globals MerchantFrame.cpp's repair cost reads.  So a
    /// sale not confirmed into the ring yet has no row here either, rather than
    /// a row the window would draw and a click could take.
    uint32_t buybackRowCount() const;
    /// The row's item, or nullptr past the end of the list.
    const BuybackItem* buybackRow(uint32_t row) const;
    // ---- Equipping, and the prompt before something binds ----
    //
    // `confirmed` is how a caller says the player has already been asked. Both
    // interfaces ask - this client's own popup and FrameXML's EQUIP_BIND - and
    // both come back through here, so without it the answer to the prompt
    // raises the prompt again.
    void equipItemToSlot(uint64_t itemGuid, uint8_t equipSlot, bool confirmed = false);
    void autoEquipItemBySlot(int backpackIndex, bool confirmed = false);
    void autoEquipItemInBag(int bagIndex, int slotIndex, bool confirmed = false);
    /// 0x006dfc40: an item of class 6 is not equipped but made the ammunition,
    /// CMSG_SET_AMMO with its entry (u32). False for any other item.
    bool setAmmoInstead(uint32_t itemId);
    /// CMSG_SET_AMMO with any entry, zero taking the ammunition off (0x268, as
    /// the paperdoll's ammo slot sends it).
    void setAmmo(uint32_t itemId);

    /// Whether equipping what is in a slot would bind it - ItemDef carries
    /// the rule; these two just find the item.
    bool equipWouldBindFromBackpack(int backpackIndex) const;
    bool equipWouldBindFromBag(int bagIndex, int slotIndex) const;

    /// An equip held back waiting for an answer, one entry of the client's
    /// queue of pending equips (DAT_00c9eb6c, 0x20 bytes an entry).
    struct PendingEquip {
        bool    active  = false;
        bool    fromBag = false;
        /// The request named the equipment slot it wanted (`/equipslot`), so
        /// neither a backpack index nor a bag slot identifies it - itemGuid does.
        bool    toSlot  = false;
        int     bag     = 0;
        int     slot    = 0;
        uint8_t wireSlot = 0;   ///< where the reply sends it: an equipment slot, or a bag position
        uint64_t itemGuid = 0;  ///< the item a named-slot request named
    };
    /// The exchange held back by the same prompt, from the other verb: dropping
    /// what the cursor holds onto a position on the character (0x006df890). It
    /// is the wire's own pair of positions, so they are kept that way; one
    /// prompt can be up at a time, whichever of the two held the move back.
    struct PendingSwap {
        bool    active  = false;
        uint8_t fromBag = 0;    ///< where the carried item is, as the wire counts it
        uint8_t fromSlot = 0;
        uint8_t toBag = 0;      ///< the position on the character it was dropped on
        uint8_t toSlot = 0;
        bool    applyLocally = true;  ///< the caller's own flag, kept for the reply
    };
    // ---- Looting, and the prompt before something binds ----
    //
    // Same shape as the equip prompt above and for the same reason: neither
    // interface warned before taking a bind-on-pickup item.
    void lootItem(uint8_t slotIndex, bool confirmed = false);
    /// Send the loot request that was held back. The dialog passes the slot it
    /// was shown for, but only one can be waiting, so the held one is enough -
    /// and going back through lootItem with the slot would raise the prompt
    /// again, which is a loop rather than a confirmation.
    void confirmPendingLoot();
    /// The server slot of the loot item whose bind prompt is waiting, -1 for none (0x00acee24).
    [[nodiscard]] int pendingLootSlot() const { return pendingLootActive_ ? pendingLootSlot_ : -1; }

    /// Send the use that was held back by the bind-on-use prompt. USE_BIND
    /// carries no slot at all - FrameXML shows it and calls this with nothing -
    /// so the held request is the only record of what was being used.
    void confirmBindOnUse();

    /// Apply the enchant that was held back by the replace prompt.
    /// ReplaceEnchant (0x005167a0) casts it at once (0x0080bc80). With
    /// askReplace the checks run again as 0x005210d0(item, 1) runs them for
    /// BindEnchant (0x00522f70), EndRefund(1) and EndBoundTradeable
    /// ("itemenchant"): the bind, refund and bound-tradeable questions are
    /// passed, REPLACE_ENCHANT may still be asked.
    void replaceEnchant(bool askReplace = false);

    /// ClickTargetTradeButton(7) with a spell waiting for an item (0x005198a0):
    /// the partner's "will not be traded" slot is what it goes on. A permanent
    /// enchant (effect 53) aimed at an item already carrying one asks first -
    /// TRADE_REPLACE_ENCHANT with the two enchants' names - and leaves the
    /// spell waiting; anything else is cast at the slot straight away.
    void clickPartnerNonTradedSlot();
    /// 0x0080c5f0, which ReplaceTradeEnchant also runs: the waiting spell sent
    /// at the trade window's slot 6 (TARGET_FLAG_TRADE_ITEM 0x1000, the slot
    /// number where the item's guid would go), the server finding the item in
    /// the partner's half. False with nothing waiting. `endOnceSent` is
    /// ReplaceTradeEnchant's (0x0080c5f0): the cast it sent then ends through
    /// 0x00806200(cast, 0, 0, 0x1b), UNIT_SPELLCAST_FAILED_QUIET untold.
    bool castPendingAtTradeSlot(bool endOnceSent = false);

    /// EquipPendingItem / CancelPendingEquip (0x006e01a0): the queue entry at
    /// `index`, replayed confirmed or let go, and then emptied.
    void equipPendingItem(int index);
    /// How many moves wait on the bind prompt (the live entries of the queue
    /// 0x006df850 hands out): one more after a move than before it, and that
    /// move was parked rather than made.
    [[nodiscard]] size_t pendingMoveCount() const {
        size_t n = 0;
        for (const PendingMove& m : pendingMoves_) n += m.active() ? 1 : 0;
        return n;
    }
    void cancelPendingEquip(int index);
    /// `unitTarget` names who the item is used on, and overrides the default
    /// the item's own class implies. Only the interface's /use handling passes
    /// it - `/use [target=Bob] Heavy Runecloth Bandage` - and zero keeps the
    /// behaviour every other caller has always had.
    void useItemBySlot(int backpackIndex, bool confirmed = false,
                       uint64_t unitTarget = 0);
    /// Use a key from the keyring. Its own entry point because the keyring is
    /// addressed by a wire slot of its own past the bags, and useItemBySlot
    /// bounds-checks against the backpack and would silently do nothing.
    void useKeyringItem(int index, bool confirmed = false, uint64_t unitTarget = 0);
    /// Use something already worn - a trinket, or anything else with an on-use.
    /// Addressed by its equipment slot, which is its own wire slot below the
    /// backpack's.
    void useEquippedItem(int equipSlot, bool confirmed = false, uint64_t unitTarget = 0);
    void useItemInBag(int bagIndex, int slotIndex, bool confirmed = false,
                      uint64_t unitTarget = 0);

    // ---- Item-targeted item use (sharpening stones, weightstones, weapon oils) ----
    /// True while a used item is waiting for the player to pick the item it applies to.
    bool isAwaitingItemTarget() const;
    /// The spell waiting on the cursor for an item (0x00d3f4e4), 0 for none.
    uint32_t getPendingItemTargetSpellId() const;
    /// Entry of the item awaiting a target (0 if none) - drives the targeting cursor.
    uint32_t getPendingItemTargetSourceItemId() const;
    void cancelItemTargeting();

    // ---- Unit-targeted item use (bandages, treats, quest items) ----
    /// True while a used item is waiting for the player to click a unit.
    ///
    /// An item whose spell needs a unit and no unit selected is not a refusal
    /// in WoW: the cursor changes and the next click on someone chooses them.
    /// Without this the item simply did nothing.
    bool isAwaitingUnitTarget() const;
    /// Entry of the item awaiting a unit (0 if none) - drives the cursor.
    uint32_t getPendingUnitTargetSourceItemId() const;
    void cancelUnitTargeting();
    /// Sends the parked CMSG_USE_ITEM against the unit the player clicked.
    void completeItemUseOnUnit(uint64_t targetUnitGuid);
    /// The use the spell cursor held (SpellHandler's unit target with its
    /// item, T625) at the unit it took: the cast checks, then CMSG_USE_ITEM
    /// (0x0080ac90).
    void useItemOnClickedUnit(uint8_t bag, uint8_t slot, uint64_t itemGuid, uint32_t spellId, uint32_t itemId,
                              uint64_t targetUnitGuid);

    /// Arm item targeting for a spell that must be cast at an item. The cast is
    /// sent once the player picks one.
    void beginSpellItemTargeting(uint32_t spellId, const std::string& spellName);
    /// Sends the parked CMSG_USE_ITEM with TARGET_FLAG_ITEM against targetItemGuid.
    void completeItemUseOnItem(uint64_t targetItemGuid, bool confirmed = false, bool askReplace = false);

    void openItemBySlot(int backpackIndex);
    /// Gift wrapping (0x00708c20 -> 0x006d67e0): using a wrapper puts it on
    /// the cursor as the paper; the next item clicked is wrapped in it
    /// (0x006dcf20, CMSG_WRAP_ITEM), and putting the cursor down (0x00519280
    /// -> 0x006cef80) ends it.
    [[nodiscard]] bool wrapping() const { return wrapPaperGuid_ != 0; }
    void wrapItemAt(uint8_t wireBag, uint8_t wireSlot);
    void cancelWrapping() { wrapPaperGuid_ = 0; }
    /// The paper taken up: locked for as long as wrapping lasts (0x006d67e0
    /// -> 0x00513740), so a click on the paper itself wraps nothing (T568).
    [[nodiscard]] uint64_t wrapPaperGuid() const { return wrapPaperGuid_; }
    void openItemInBag(int bagIndex, int slotIndex);
    void readItemBySlot(int backpackIndex);
    void readItemInBag(int bagIndex, int slotIndex);
    void destroyItem(uint8_t bag, uint8_t slot, uint8_t count = 1);
    void splitItem(uint8_t srcBag, uint8_t srcSlot, uint32_t count);
    /// Split `count` off a stack into a named slot.
    ///
    /// The interface's SplitContainerItem does not choose a destination: it puts
    /// the split portion on the cursor and the drop decides. Choosing one here
    /// is right only for this client's own bag window, which has no cursor to
    /// put it on.
    void splitItemTo(uint8_t srcBag, uint8_t srcSlot,
                     uint8_t dstBag, uint8_t dstSlot, uint32_t count);
    /// applyLocally=false sends the move without touching the model, for a
    /// caller that has already put the items where this would move them -
    /// see GameHandler::sortBags.
    ///
    /// `confirmed` is the answer to the bind prompt: only equipPendingItem
    /// passes it, and only for an exchange whose other side is a position on the
    /// character. See 0x006df890.
    void swapContainerItems(uint8_t srcBag, uint8_t srcSlot, uint8_t dstBag,
                            uint8_t dstSlot, bool applyLocally = true, bool confirmed = false);
    /// Read and write a model slot by the wire's flat numbering.
    bool readWireSlot(uint8_t container, uint8_t slot, game::ItemDef& out) const;
    bool writeWireSlot(uint8_t container, uint8_t slot, const game::ItemDef& item);
    void swapBagSlots(int srcBagIndex, int dstBagIndex);
    void unequipToBackpack(EquipSlot equipSlot);
    void useItemById(uint32_t itemId, uint64_t unitTarget = 0);
    bool isVendorWindowOpen() const { return vendorWindowOpen_; }
    const ListInventoryData& getVendorItems() const { return currentVendorItems_; }
    void setVendorCanRepair(bool v) { currentVendorItems_.canRepair = v; }
    uint64_t getVendorGuid() const { return currentVendorItems_.vendorGuid; }

    // ---- Mail ----
    // Slots the UI can hold. What can actually be sent depends on the wire
    // format - see maxSendableMailAttachments().
    static constexpr int MAIL_MAX_ATTACHMENTS = 12;

    /// How many attachments this expansion's CMSG_SEND_MAIL can carry. Vanilla
    /// writes a single item GUID, so anything past the first was silently left
    /// in the player's bags while the UI happily accepted twelve.
    static int maxSendableMailAttachments();
    struct MailAttachSlot {
        uint64_t itemGuid = 0;
        game::ItemDef item;
        uint8_t srcBag = 0xFF;
        uint8_t srcSlot = 0;
        [[nodiscard]] bool occupied() const { return itemGuid != 0; }
    };
    bool isMailboxOpen() const { return mailboxOpen_; }
    uint64_t getMailboxGuid() const { return mailboxGuid_; }
    const std::vector<MailMessage>& getMailInbox() const { return mailInbox_; }
    /// Writable, for the backfill that fills in a mail's sender once the name
    /// packet for that guid arrives.
    std::vector<MailMessage>& mailInboxRef() { return mailInbox_; }
    int getSelectedMailIndex() const { return selectedMailIndex_; }
    void setSelectedMailIndex(int idx) { selectedMailIndex_ = idx; }
    bool isMailComposeOpen() const { return showMailCompose_; }

    /// Whether the compose frame is on screen, without touching the draft.
    ///
    /// FrameXML owns the mail window and says so through SetSendMailShowing as
    /// its two tabs swap. openMailCompose empties the attachments, which is
    /// right when this client's own window opens a fresh letter and wrong on a
    /// tab switch - flipping to the inbox and back would drop what was on it.
    void setMailComposeShowing(bool showing) { showMailCompose_ = showing; }
    void openMailCompose() { showMailCompose_ = true; clearMailAttachments(); }
    void closeMailCompose() { showMailCompose_ = false; clearMailAttachments(); }
    /// Mail waits at the mailbox: the time to the next letter has run down to
    /// zero (HasNewMail, 0x0056f350).
    bool hasNewMail() const { return std::fabs(nextMailTime_) < kMailTimeEpsilon; }
    /// One letter on its way, as MSG_QUERY_NEXT_MAIL_TIME lists it
    /// (0x0056daf0): the sender, the paper, and the seconds until it is there.
    struct PendingMail {
        uint64_t senderGuid = 0;
        uint32_t senderEntry = 0;
        uint32_t messageType = 0;
        uint32_t stationery = 0;
        float delay = 0.0f;
        bool empty() const { return senderGuid == 0 && senderEntry == 0 && messageType == 0; }
    };
    /// The server's latest three, empty slots included.
    const std::array<PendingMail, 3>& pendingMail() const { return pendingMail_; }
    /// A world entered (0x00528010 -> 0x00571530): the letters on their way
    /// forgotten (0x00beafe8, 0x48 bytes) and the next mail time asked for
    /// (0x0056ff70).
    void queryNextMailTimeAtEntry();
    /// The countdowns, once a frame (0x0056ded0).
    void tickPendingMail(float deltaTime);
    /// CheckInbox (0x0056e440): ask for the list, at most once a minute; a
    /// call inside the minute only redraws what is there (MAIL_INBOX_UPDATE).
    void checkInbox();
    uint32_t mailTotalCount() const { return mailTotalCount_; }
    void openMailbox(uint64_t guid);
    /// An item put down by a move the realm has not answered yet: 12340
    /// drops the cursor without unlocking it (0x006df890 ends in
    /// ClearCursor(0, 1)), and the lock goes when the realm puts the item
    /// in a slot (the slot field's callback, 0x006dedd0 / 0x006e01a0 ->
    /// 0x00513770), changes its stack (0x00707720) or refuses the move
    /// (SMSG_INVENTORY_CHANGE_FAILURE, both items, 0x006e2e90).
    void lockItemUntilRealmAnswers(uint64_t guid);
    bool itemAwaitsRealm(uint64_t guid) const;
    const std::vector<uint64_t>& itemsAwaitingRealm() const { return awaitingRealm_; }
    /// A stack count changed: that item, and for a stackable one every item
    /// of its entry, let go (0x00707720 -> 0x00754d90).
    void itemStackChanged(uint64_t guid, uint32_t entry, bool stackable);
    void forgetItemsAwaitingRealm() { awaitingRealm_.clear(); }
    bool equipmentSetListReceived() const { return equipmentSetListReceived_; }
    /// A set's swap asked for and not answered yet (0x00c1e956).
    bool equipmentSwapPending() const { return equipmentSwapPending_; }
    /// A swap's answer is being told and its bags-full line comes after
    /// EQUIPMENT_SWAP_FINISHED: the bars' usability is rewritten after that
    /// line, not after the event (0x005af710).
    bool equipmentSwapErrorFollows() const { return equipmentSwapErrorFollows_; }
    /// A character entered: no set list yet and no swap waiting (0x005ae1b0
    /// zeroes 0x00c1e955 and 0x00c1e956).
    void forgetEquipmentSetList() {
        equipmentSetListReceived_ = false;
        equipmentSwapPending_ = false;
    }
    /// The local player object made anew (0x006e1bb0 -> 0x005a7760): every
    /// tab's slots gone, no tabs bought, each tab's full list and text to be
    /// asked for again.
    void resetGuildBankForNewPlayer();
    void closeMailbox();
    /// Look for mail, as SMSG_RECEIVED_MAIL does with its delay (0x005704d0):
    /// with the mailbox open, only once it closes; otherwise ask the server
    /// (MSG_QUERY_NEXT_MAIL_TIME) and, with no delay, show the letter
    /// meanwhile.
    void checkForMail(float delay);

    /// Put paper in the compose frame, so its Send button can be enabled.
    void selectDefaultStationery();

    /// The papers on offer, re-evaluated on every read from Stationery.dbc's
    /// rows, which are read once.
    ///
    /// The client's rule, from MailInfo.cpp: a row is offered when its flag bit
    /// 0 is set - the paper a letter can be written on without buying anything
    /// - or when the player is carrying the item that row is sold as
    /// (0x0056fc80, which asks 0x00754a20 how many of the item the bags hold).
    /// It caches that list and rebuilds it when an inventory change or an item
    /// query says the answer may have changed. Here the table's rows are kept
    /// (stationeryRows_) and only what can change - whether the paper is in the
    /// bags, and its item's name and price - is read on each call; a paper's
    /// item is asked for once, not once per call while the answer is on its way.
    ///
    /// The order is the client's too (its qsort comparator 0x0056dd00): papers
    /// already in the bags first, then the rest by their item's name.
    const std::vector<StationeryOption>& stationeryOptions();

    /// The chosen paper, as the Stationery.dbc id the send packet carries.
    uint32_t selectedStationery() const { return selectedStationery_; }
    /// SelectPackage (0x0056e310): the Package.dbc row the letter goes in, 0
    /// for none; cleared with the rest of the mail store (0x00571530).
    void selectPackage(uint32_t packageId) { selectedPackage_ = packageId; }
    uint32_t selectedPackage() const { return selectedPackage_; }

    /// Choose by the popup's one-based index. Out of range clears the choice,
    /// which is what SelectStationery does (0x0056e0e0), and clearing it is what
    /// disables the Send button again (SendMailFrame_CanSend counts it).
    void selectStationery(uint32_t index);

    /// One row of Stationery.dbc by id, offered or not. A choice outlives the
    /// reason it was offered - the paper can be sold out of the bags after it
    /// was picked - and the client reads the art out of the table for the chosen
    /// id rather than out of its list (0x0056e170).
    std::optional<std::string> stationeryArt(uint32_t id) const;

    /// Say why a letter is not going out, and tell the compose frame so it
    /// puts its Send button back.
    void refuseSend(const std::string& reason, const char* logLine);

    void sendMail(const std::string& recipient, const std::string& subject,
                  const std::string& body, uint64_t money, uint64_t cod = 0);
    /// Which row the item goes into: `attachIndex` names one of the letter's
    /// rows, or -1 takes the first one with room.  See attachAt.
    bool attachItemFromBackpack(int backpackIndex, int attachIndex = -1);
    /// Raise MAIL_LOCK_SEND_ITEMS when the attachment still has a refund
    /// window, which posting it ends.
    void noteMailAttachRefundable(int attachIndex);
    /// Whether MAIL_LOCK_SEND_ITEMS is waiting for its answer (0x00beb1b8),
    /// which this takes: RespondMailLockSendItem (0x0056f410) does nothing
    /// without one.
    bool takeMailLockQuestion() {
        const bool asked = mailLockAsked_;
        mailLockAsked_ = false;
        return asked;
    }
    bool attachItemFromBag(int bagIndex, int slotIndex, int attachIndex = -1);
    bool detachMailAttachment(int attachIndex);
    void clearMailAttachments();
    /// 0x0056d4d0: the letter being written emptied - its attachments let go,
    /// money, COD, the send waiting, the paper and the package cleared - and,
    /// with `announce`, SEND_MAIL_MONEY_CHANGED, SEND_MAIL_COD_CHANGED and
    /// MAIL_SEND_SUCCESS.
    void clearSendMail(bool announce);
    /// The money and COD put on the letter being written (0x00beb1bc, 0x00beb1c0).
    uint32_t& sendMailMoneyRef() { return sendMailMoney_; }
    uint32_t& sendMailCODRef() { return sendMailCOD_; }
    /// A mail request out and unanswered (0x00beb1e4): TakeInboxItem,
    /// TakeInboxMoney, DeleteInboxItem, ReturnInboxItem, SendMail and
    /// CheckInbox send nothing meanwhile.
    [[nodiscard]] bool mailBusy() const { return mailTakePending_ || inboxCheckPending_; }
    /// A mail request has gone out that the next mail answer settles
    /// (TakeInboxTextItem, 0x0056eef0 sets 0x00beb1e4).
    void noteMailRequestOut() { mailTakePending_ = true; }

    /// Tell the compose frame its attachments changed.
    ///
    /// The letter being written lives entirely on this side; the send frame
    /// draws its twelve slots, its postage and its Send button from
    /// GetSendMailItem and redraws them only on MAIL_SEND_INFO_UPDATE. Attaching
    /// and detaching used to change the list without saying so, and only the
    /// send - which clears it - announced itself. So an item clicked onto the
    /// letter went onto it and the slot stayed empty, with the item gone from
    /// the cursor as well: it read as the attach having been refused.
    void notifyMailComposeChanged();
    const std::array<MailAttachSlot, 12>& getMailAttachments() const { return mailAttachments_; }
    int getMailAttachmentCount() const;
    void mailTakeMoney(uint32_t mailId);
    void mailTakeItem(uint32_t mailId, uint32_t itemGuidLow);
    /// AutoLootMailItem (0x00571450 -> 0x00570410): the letter's money, then
    /// its attachments one at a time, each after the last one's answer.
    void autoLootMail(uint32_t mailId);
    void mailDelete(uint32_t mailId);
    void mailReturnToSender(uint32_t mailId);
    void mailMarkAsRead(uint32_t mailId);
    void refreshMailList();

    // ---- Item socketing ----
    //
    // A gem is not put into an item one at a time: the player fills the sockets
    // on screen and then commits all three at once, and until they press the
    // button nothing has happened on the server. So the pending gems are this
    // client's own state, exactly like the mail attachment slots above.
    struct SocketSession {
        bool     open     = false;
        uint64_t itemGuid = 0;   ///< the item whose sockets are on screen
        uint32_t itemId   = 0;   ///< its template, for colours and the portrait
        /// Gems placed but not yet committed, per socket. Guid is what the
        /// server is told; the item id is what the panel draws.
        std::array<uint64_t, 3> newGemGuid{};
        std::array<uint32_t, 3> newGemItemId{};
    };
    const SocketSession& getSocketSession() const { return socketSession_; }
    /// Opens the panel on an item the player owns, wherever it is.
    void openSocketing(uint64_t itemGuid);
    void closeSocketing();
    /// Puts a gem in a socket, or takes back what is in one when guid is zero.
    /// Refuses a gem already sitting in another socket - the server drops the
    /// whole request when two sockets name the same guid.
    bool setSocketGem(int index, uint64_t gemGuid, uint32_t gemItemId);
    /// Commits every pending gem. Nothing is sent when none are pending.
    void acceptSockets();
    /// An item object gone (0x005c4f40, from the item's destructor): the
    /// socketed item closes the window, a placed gem leaves its socket.
    void socketObjectGone(uint64_t guid);
    /// SMSG_SOCKET_GEMS_RESULT (0x007081b0): the four enchantment ids now in
    /// the item's sockets and bonus slot go into its ENCHANTMENT_3_1..6_1 fields
    /// at once (a zero leaves its field), then the item is redrawn (0x00707f50).
    void socketGemsResult(uint64_t itemGuid, const std::array<uint32_t, 4>& enchantIds);

    // ---- Bank ----
    void openBank(uint64_t guid);
    void closeBank();
    void buyBankSlot();
    // Cost in copper to purchase the bank bag slot at the given 0-based index
    // (BankBagSlotPrices.dbc; identical values across Classic/TBC/WotLK). 0 = free/invalid.
    static uint32_t getBankBagSlotPrice(int slotIndex);
    void depositItem(uint8_t srcBag, uint8_t srcSlot);
    void withdrawItem(uint8_t srcBag, uint8_t srcSlot);
    bool isBankOpen() const { return bankOpen_; }
    uint64_t getBankerGuid() const { return bankerGuid_; }
    int getEffectiveBankSlots() const { return effectiveBankSlots_; }
    int getEffectiveBankBagSlots() const { return effectiveBankBagSlots_; }
    /// The item in a bank slot (0-based), 0 when empty or out of range.
    uint64_t getBankSlotGuid(int slot) const {
        return (slot >= 0 && slot < effectiveBankSlots_) ? bankSlotGuids_[static_cast<size_t>(slot)] : 0;
    }
    /// The item in a bank bag's slot (both 0-based), 0 when empty.
    uint64_t getBankBagItemGuid(int bag, int slot) const;

    // ---- Guild Bank ----
    void openGuildBank(uint64_t guid);
    void closeGuildBank();
    void queryGuildBankTab(uint8_t tabId);
    /// The guild bank's tabs by the count bought, in copper (0x005a6b20).
    static constexpr std::array<uint32_t, 6> kGuildBankTabCost{1000000u, 2500000u, 5000000u, 10000000u, 25000000u, 50000000u};
    void buyGuildBankTab();
    void depositGuildBankMoney(uint32_t amount);
    void withdrawGuildBankMoney(uint32_t amount);
    void guildBankWithdrawItem(uint8_t tabId, uint8_t bankSlot, uint8_t destBag,
                               uint8_t destSlot, uint32_t splitCount = 0);
    // ---- A glyph waiting for its socket ----
    /// A used glyph's spell, held until a socket is picked: the pending spell
    /// (0x00d3f4e4) with the glyph-socket target flag 0x20000 outstanding
    /// (0x00d3f4e0) - what SpellCanTargetGlyph asks.
    bool isAwaitingGlyphTarget() const;
    uint32_t getPendingGlyphSpellId() const;
    void cancelGlyphTargeting();
    /// PlaceGlyphInSocket's step (0x0080c3e0): the socket checked - unlocked,
    /// of the glyph's kind, not holding the glyph already - and the item used
    /// with it. A refusal is reported as the cast's failure and drops the
    /// pending spell. True when the use was sent.
    bool placePendingGlyph(uint32_t socketIndex);

    /// Ask for a tab's info text, and read back what arrived.
    ///
    /// MSG_QUERY_GUILD_BANK_TEXT is a request the server answers with the same
    /// opcode: a tab id and the text. This client could already *write* the
    /// text - SetGuildBankText has sent CMSG_SET_GUILD_BANK_TEXT all along -
    /// and had no way to read it, so a tab's description could be saved and
    /// never seen again.
    void queryGuildBankText(uint8_t tabId);
    /// Guild event 0x13: the tab's text changed and is to be asked again.
    void markGuildBankTextStale(uint8_t tabId) {
        if (tabId < guildBankTextStale_.size()) guildBankTextStale_[tabId] = true;
    }
    /// QueryGuildBankLog's request (0x005a58c0): only at a banker.
    void requestGuildBankLog(uint8_t tabId);
    /// SetGuildBankText's request (0x005a5c40): at a banker and for a tab
    /// the guild has bought.
    void setGuildBankTabText(uint8_t tabId, const std::string& text);
    const std::string& getGuildBankTabText(uint8_t tabId) const;

    /// Rename a guild bank tab and pick its icon.
    ///
    /// CMSG_GUILD_BANK_UPDATE_TAB: the banker's guid, the tab counted from
    /// zero, then the name and the icon path. AzerothCore drops it unless both
    /// strings are non-empty and the player is standing at the bank, which is
    /// why the empty name the popup allows is refused here rather than sent.
    void setGuildBankTabInfo(uint8_t tabId, const std::string& name,
                             const std::string& icon);
    /// 0x005a50c0's refusals of an item for the guild bank; true when refused.
    bool guildBankRefusesDeposit(uint8_t srcBag, uint8_t srcSlot);
    /// 0x00708c20's refusals for an item with a use spell, before the spell
    /// goes; true when it may be used (leaving a form first where it must).
    bool itemUseAllowed(uint8_t wowBag, uint8_t wowSlot, uint64_t itemGuid,
                        const ItemQueryResponseData& info, uint32_t spellId);
    /// The item at the wire's bag and slot, 0 when none is known there.
    [[nodiscard]] uint64_t itemGuidAtWire(uint8_t bag, uint8_t slot) const;
    /// An item sent off to the bank or the guild bank by a right-click
    /// (0x005a4780): its put-down sound waits for the slot it leaves or
    /// lands in to change. A guid of 0 (a guild bank withdrawal) waits for
    /// any slot.
    void notePendingItemMove(uint64_t guid, uint32_t entry) {
        pendingMoveGuid_ = guid;
        pendingMoveEntry_ = entry;
    }
    /// A slot's item changed (0x005d9600 / 0x005d9790): the waiting move's
    /// sound where it is that item's, and the move forgotten either way.
    void slotItemChanged(uint64_t before, uint64_t after);
    /// One of the player's own items put on the trade table (0x005864d0).
    [[nodiscard]] bool itemInTrade(uint64_t itemGuid) const;
    /// 0x007073e0: an enchantment in any of the item's twelve slots binds
    /// (SpellItemEnchantment Flags 1), unless its template carries 0x2000.
    [[nodiscard]] bool itemBoundByEnchant(uint64_t itemGuid) const;
    /// 0x00708520: soulbound (ITEM_FIELD_FLAGS 0x1) or bound by an enchantment.
    [[nodiscard]] bool itemBound(uint64_t itemGuid) const;
    /// 0x00708b40: bound, and not one still tradeable (flag 0x100, made less
    /// than two hours of played time ago).
    [[nodiscard]] bool itemBoundForTrade(uint64_t itemGuid) const;
    /// The bag refusals of 0x005879d0 / 0x005877b0 for the item at the wire's
    /// bag and slot: a container with anything in it (0x005125b0) is
    /// ERR_TRADE_BAG, one worn in a bag slot 19-22 (0x00754040) is
    /// ERR_TRADE_EQUIPPED_BAG; null for neither.
    [[nodiscard]] const char* tradeBagRefusal(uint8_t bag, uint8_t slot) const;
    /// The item used on the partner's non-traded slot from the bags
    /// (0x00586c00, 0xbfa680): locked until another is, the partner's slot 7
    /// changes or the trade ends.
    void setTradeEnchantItem(uint64_t itemGuid) { tradeEnchantItemGuid_ = itemGuid; }
    [[nodiscard]] uint64_t tradeEnchantItem() const { return tradeEnchantItemGuid_; }
    /// TRADE_POTENTIAL_BIND_ENCHANT's answer for an item (0x005869a0).
    [[nodiscard]] bool enchantWouldBind(uint64_t itemGuid) const;
    /// False where it was refused and nothing was sent (0x005a50c0).
    /// `split` is the part of the bag stack the cursor carries, 0 for all.
    bool guildBankDepositItem(uint8_t tabId, uint8_t bankSlot, uint8_t srcBag, uint8_t srcSlot,
                              uint32_t split = 0);
    /// What became of a guild bank item put down inside the bank (0x005a5410).
    enum class GuildBankMove { Ignored, Refused, Dropped, Sent };
    /// A guild bank item held on the cursor (its entry, tab and slot from
    /// zero, the split asked for or 0) put down on a tab's slot (0x005a5410):
    /// the destination tab needs the deposit right 0x02 and, across tabs, the
    /// source tab - and the destination too when it holds an item - items a
    /// day, or ERR_GUILD_PERMISSIONS and the cursor stays (Refused). Onto the
    /// same item the amount is what the destination's stack has room for
    /// (Dropped when the item's stack size is unknown: nothing sent); onto
    /// another item 0 (a swap), onto an empty slot the split.
    GuildBankMove guildBankMoveItem(uint8_t destTab, uint8_t destSlot, uint32_t srcEntry,
                                    uint8_t srcTab, uint8_t srcSlot, uint32_t split);
    /// AutoStoreGuildBankItem's request (0x005a63f0), tab and slot from zero:
    /// nothing for an empty slot; the tab's items a day for the player's rank
    /// or ERR_GUILD_PERMISSIONS; then the slot's entry and stack sent to the
    /// bags and GUILDBANKBAGSLOTS_CHANGED.
    void guildBankAutoStore(uint8_t tab, uint8_t slot);
    // Deposit an inventory item into the first free slot of the viewed tab.
    void guildBankDepositFromInventory(uint8_t srcBag, uint8_t srcSlot);
    bool isGuildBankOpen() const { return guildBankOpen_; }
    uint64_t getGuildBankerGuid() const { return guildBankerGuid_; }
    const GuildBankData& getGuildBankData() const { return guildBankData_; }
    /// The guild bank's balance as SMSG_GUILD_EVENT reports it. The bank list
    /// is only sent to whoever is standing at the banker; everyone else learns
    /// the new total from the event, and GetGuildBankMoney has to answer with
    /// it or the panel shows the figure it opened with.
    void setGuildBankMoney(uint64_t money);
    /// Ask how much guild money the player may still take today
    /// (MSG_GUILD_BANK_MONEY_WITHDRAWN, empty), and the answer: -1 for no
    /// limit, 0 until it arrives (0x005a4ab0 -> 0x00c1dc34).
    void requestGuildBankWithdrawMoney();
    int32_t getGuildBankWithdrawMoney() const { return guildBankWithdrawMoney_; }
    uint8_t getGuildBankActiveTab() const { return guildBankActiveTab_; }
    void setGuildBankActiveTab(uint8_t tab) { guildBankActiveTab_ = tab; }
    /// The tabs the guild has bought (0x00c1dc0c): set by the bank list's tab
    /// names (0x005a7250) and by MSG_GUILD_PERMISSIONS (0x005cb9f0), one more
    /// on guild event 15 (0x006d92d0). GetNumGuildBankTabs, the cost of the
    /// next and the one BuyGuildBankTab buys all count from it.
    uint8_t getGuildBankTabCount() const { return guildBankTabCount_; }
    void setGuildBankTabCount(uint8_t count) { guildBankTabCount_ = count; }
    /// Guild event 0x10 (0x005a4220): a tab's new name and icon.
    void storeGuildBankTabInfo(uint8_t tab, const std::string& name, const std::string& icon) {
        if (tab >= 6) return;
        if (guildBankData_.tabs.size() <= tab) guildBankData_.tabs.resize(tab + 1u);
        // The name as 0x005a4220 keeps it (0x007e1830: 16 characters, one
        // line, no '|').
        guildBankData_.tabs[tab].tabName = clientTextCopy(name, 0x10, 0x40, true);
        guildBankData_.tabs[tab].tabIcon = icon;
    }

    // ---- Auction House ----
    void openAuctionHouse(uint64_t guid, uint32_t houseId = 0);
    void closeAuctionHouse();
    void auctionSearch(const std::string& name, uint8_t levelMin, uint8_t levelMax,
                       uint32_t quality, uint32_t itemClass, uint32_t itemSubClass,
                       uint32_t invTypeMask, uint8_t usableOnly, uint32_t offset = 0,
                       const std::vector<AuctionSortKey>& sort = {}, bool getAll = false);
    void auctionSellItem(int backpackIndex, uint32_t bid,
                         uint32_t buyout, uint32_t duration);
    // Post an auction for an item identified by its server GUID, so items in any
    // container (backpack or equipped bags) can be listed, not just the backpack.
    /// One auction drawn from several bag items (WotLK); see AuctionSellItemPacket.
    void auctionSellItems(const std::vector<std::pair<uint64_t, uint32_t>>& sources, uint32_t bid,
                          uint32_t buyout, uint32_t duration);
    void auctionSellItemByGuid(uint64_t itemGuid, uint32_t stackCount, uint32_t bid,
                               uint32_t buyout, uint32_t duration);
    /// StartAuction of several stacks (0x0059f990): AUCTION_MULTISELL_START,
    /// then one auction of stackSize at a time from the sources (taken from
    /// the end, 0x0059ba80); the next goes only after the realm took the one
    /// before (SMSG_AUCTION_COMMAND_RESULT, 0x0059ffb0), each answer raising
    /// AUCTION_MULTISELL_UPDATE done/total. A refusal, sources running out or
    /// the house closing give up (0x0059ab20: AUCTION_MULTISELL_FAILURE). The
    /// end and a give-up let the sell box go (releaseAuctionSellSlot).
    void auctionMultisellStart(std::vector<std::pair<uint64_t, uint32_t>> sources, uint32_t stackSize,
                               uint32_t stacks, uint32_t bid, uint32_t buyout, uint32_t duration);
    [[nodiscard]] bool auctionMultisellActive() const { return multisell_.active; }
    /// CancelSell (0x0059b040): a multisell running is given up (0x0059aae0,
    /// the box let go, AUCTION_MULTISELL_FAILURE); nothing otherwise.
    void cancelAuctionMultisell() { if (multisell_.active) auctionMultisellGiveUp(); }
    /// The bag items a multisell still draws from, locked while it runs
    /// (0x0059aaa0 -> 0x00513740 at its start, 0x0059aae0 at its end or
    /// give-up; 0x0059aa50 asks the list while 0x00c0f434 is set).
    [[nodiscard]] std::vector<uint64_t> auctionMultisellSourceGuids() const {
        std::vector<uint64_t> out;
        if (!multisell_.active) return out;
        for (const auto& src : multisell_.sources) out.push_back(src.first);
        return out;
    }
    /// The sell box (0x00c0f3f8): the item dropped on it, as the flat
    /// (container, slot) pair the cursor speaks in. Filled by the interface's
    /// ClickAuctionSellItemButton; let go by releaseAuctionSellSlot.
    struct AuctionSellBox {
        bool    held = false;
        uint8_t bag  = 0;
        uint8_t slot = 0;
    };
    [[nodiscard]] AuctionSellBox& auctionSellBox() { return sellBox_; }
    /// 0x0059a560: the box let go, NEW_AUCTION_UPDATE when it held an item -
    /// at a post, a multisell's end or give-up, the house closing
    /// (0x0059f150) and the house opening (0x0059f000).
    void releaseAuctionSellSlot();
    /// PlaceAuctionBid's checks and request (0x0059da40).
    void auctionBid(const AuctionEntry& auction, uint32_t bid);
    /// 0x00754dd0: whether `count` more of the item fit its MaxCount and its
    /// ItemLimitCategory against what the player owns, saying why not when
    /// `speak`.
    bool canOwnMore(const ItemQueryResponseData& item, uint32_t count, bool speak);
    void assessLootRoll(LootRollEntry& roll, const ItemQueryResponseData& item);
    void auctionCancelItem(uint32_t auctionId);
    void auctionListOwnerItems(uint32_t offset = 0);
    void auctionListBidderItems(uint32_t offset = 0);
    /// What the interface asks for (0x0059d4f0, 0x0059d540, 0x0059c740): the own
    /// auctions and those bid on, where something of them may have changed, no
    /// answer is due and the realm's wait is over; and whether a list - 0 the
    /// search's, 1 the bid on, 2 the own - may be asked for.
    void requestOwnerAuctions();
    void requestBidderAuctions(uint32_t page);
    [[nodiscard]] bool auctionListMayBeAsked(int list) const;
    /// The same without the auction house open: only the list's answers due
    /// and its wait (0x0059c740, CanSendAuctionQuery - which neither the
    /// close 0x0059f150 nor anything else of an open house enters; T472).
    [[nodiscard]] bool auctionListThrottleAllows(int list) const;
    bool isAuctionHouseOpen() const { return auctionOpen_; }
    uint64_t getAuctioneerGuid() const { return auctioneerGuid_; }
    /// The open house's AuctionHouse.dbc row, 0 with none open.
    uint32_t getAuctionHouseId() const { return auctionHouseId_; }
    const AuctionListResult& getAuctionBrowseResults() const { return auctionBrowseResults_; }
    const AuctionListResult& getAuctionOwnerResults() const { return auctionOwnerResults_; }
    const AuctionListResult& getAuctionBidderResults() const { return auctionBidderResults_; }
    /// Writable, for the one thing that reorders a result set in place: the
    /// panel's own column sort. The server sends a list and the client sorts
    /// it, which is what the real client does too, there is no re-query.
    AuctionListResult& auctionBrowseResultsRef() { return auctionBrowseResults_; }
    AuctionListResult& auctionOwnerResultsRef()  { return auctionOwnerResults_; }
    AuctionListResult& auctionBidderResultsRef() { return auctionBidderResults_; }
    int getAuctionActiveTab() const { return auctionActiveTab_; }
    void setAuctionActiveTab(int tab) { auctionActiveTab_ = tab; }
    float getAuctionSearchDelay() const { return auctionSearchDelayTimer_; }
    /// Whether a getAll query may go out: fifteen minutes since the last one
    /// this session (0x0059c740, 0x0059bcf0 at 0x00c0f418).
    bool auctionGetAllAllowed() const;
    /// The selected row (from 0) of list 0 "list", 1 "owner" or 2 "bidder",
    /// kept as the auction's id (0x0059b2e0/0x0059b320/0x0059b360) and found
    /// again by it (0x0059b3a0/0x0059b3e0/0x0059b420); -1 for none.
    int auctionSelectedRow(int list) const;
    void setAuctionSelectedRow(int list, int row);
    // Ticked from GameHandler::update - this member is the authoritative
    // timer (GameHandler used to decrement its own never-set copy, leaving
    // the search button disabled forever after the first search).
    void tickAuctionSearchDelay(float deltaTime) {
        if (auctionSearchDelayTimer_ > 0.0f) {
            auctionSearchDelayTimer_ -= deltaTime;
            if (auctionSearchDelayTimer_ < 0.0f) auctionSearchDelayTimer_ = 0.0f;
        }
    }

    // ---- Trainer ----
    struct TrainerTab {
        std::string name;
        std::vector<const TrainerSpell*> spells;
    };
    bool isTrainerWindowOpen() const { return trainerWindowOpen_; }
    const TrainerListData& getTrainerSpells() const { return currentTrainerList_; }
    void trainSpell(uint32_t spellId);
    void closeTrainer();
    /// CMSG_TRAINER_LIST is about to ask this unit (0x006d1f20): it becomes
    /// the trainer whose list is shown (0x00c9ead8, never cleared), and an
    /// open trainer window closes first (0x005940e0(0)).
    void askTrainer(uint64_t guid);
    /// The rows the trainer list showed (0x00c0e4a8, written by the list's
    /// rebuild 0x00594ba0): GetNumTrainerServices answers it after the close
    /// too, until the world is left. Noted by the interface as it counts.
    void noteTrainerShown(uint32_t rows) { trainerShownKept_ = rows; }
    [[nodiscard]] uint32_t trainerShownKept() const { return trainerShownKept_; }
    /// Leaving the world (0x00528010 -> 0x00593cc0): the trainer's type and
    /// greeting go too, which the close keeps.
    void forgetTrainer();
    const std::vector<TrainerTab>& getTrainerTabs() const { return trainerTabs_; }
    void resetTradeState();

    // ---- Methods moved from GameHandler ----
    void initiateTrade(uint64_t targetGuid);
    void addMoneyCopper(uint32_t amount);

    // ---- Inventory field / rebuild methods (moved from GameHandler) ----
    void queryItemInfo(uint32_t entry, uint64_t guid);
    /// The items still without an answer, once more.
    void askItemsAgain();
    void sendItemQuery(uint32_t entry, uint64_t guid);
    uint64_t resolveOnlineItemGuid(uint32_t itemId) const;
    void detectInventorySlotBases(const FlatFieldMap& fields);
    /// Read the inventory fields off an update block.
    ///
    /// initial = true for the create block, and for any re-read of fields
    /// already held: those slots did not just move, so they announce nothing.
    /// The client's equipment watchers are put on the object after it is
    /// created, so a create block never reaches them.
    bool applyInventoryFields(const FlatFieldMap& fields, bool initial = false);
    void extractContainerFields(uint64_t containerGuid, const FlatFieldMap& fields);
    ItemDef buildItemDef(uint32_t entry, uint32_t stackCount, uint32_t curDur, uint32_t maxDur, uint64_t guid,
                         uint32_t flags = 0, int32_t randomPropertyId = 0, uint32_t suffixFactor = 0);
    void rebuildOnlineInventory();
    /// Announce the bank slots that moved, once their items are current.
    void fireBankSlotEvents();
    /// Announce the equipment slots that moved, once their items are current.
    ///
    /// The 12340 client watches its own equipment fields (0x006dedd0) and fires
    /// per slot: PLAYER_EQUIPMENT_CHANGED carrying that slot's Lua number, and
    /// for the two weapon hands and the ranged slot the name whose numbers the
    /// character sheet prints. A single argument-less event for the whole block
    /// reached none of them.
    void fireEquipSlotEvents();
    void maybeDetectVisibleItemLayout();
    void updateOtherPlayerVisibleItems(uint64_t guid, const FlatFieldMap& fields);
    /// The entries and, from WotLK's inspect block, the instance numbers that
    /// came with them - see GameHandler::cacheInspectedPlayerEquipment.
    void cacheInspectedPlayerEquipment(uint64_t guid, const std::array<uint32_t, 19>& itemEntries,
                                       const std::array<ItemLinkInstance, 19>& instances = {});
    void emitOtherPlayerEquipment(uint64_t guid);
    /// The same resolution, answered rather than announced - see the
    /// definition for why both shapes exist.
    ///
    /// The player's own guid is answered too, from their own equipped slots -
    /// see resolvePlayerEquipment.
    bool resolveOtherPlayerEquipment(uint64_t guid,
                                     std::array<uint32_t, 19>& displayIds,
                                     std::array<uint8_t, 19>& invTypes) const;
    /// GameHandler::otherPlayerDressState.
    void otherPlayerDressState(uint64_t guid, bool& wearsAnything, bool& itemsAsked) const;
    /// What this character is wearing, in the same nineteen slots and the same
    /// order the visible-item fields use.
    ///
    /// Out of the inventory rather than out of that table, because the table
    /// is built from other players' update fields and deliberately holds
    /// nothing for the player - this client knows its own equipment exactly.
    bool resolvePlayerEquipment(std::array<uint32_t, 19>& displayIds,
                                std::array<uint8_t, 19>& invTypes) const;
    void emitAllOtherPlayerEquipment();
    void handleItemQueryResponse(network::Packet& packet);
    /// SMSG_ITEM_QUERY_MULTIPLE_RESPONSE (0x006351f0): a count byte, then records.
    void handleItemQueryMultipleResponse(network::Packet& packet);
    /// One item record read from where the packet stands; false when it
    /// could not be read (its length then unknown).
    bool handleItemQueryRecord(network::Packet& packet);

    /// The family a bag in inventory slot `slot` holds, by name, for
    /// ERR_WRONG_BAG_TYPE_SUBCLASS (0x006d6720); empty for none.
    std::string wrongBagFamilyName(uint8_t slot) const;
    /// The currencies held now taken as told, when the world entry's
    /// CURRENCY_DISPLAY_UPDATE (0x005b0660) goes out: the next bag change says
    /// it again only if a currency moved (0x005d9790).
    void takeCurrencySignature() { currencySignature_ = currencySignatureNow(); }
private:
    /// What the currency items (class 10) the player holds sum to.
    uint64_t currencySignatureNow() const;
    /// The inventory as the interface was last told of it (fireBagUpdates).
    Inventory announcedInventory_;
    /// The bags the current rebuild's diff named (fireBagUpdates); the item's
    /// own change announced right after it does not name them again.
    InventoryChange diffTold_;
    void announceInventoryChange(const InventoryChange& change);
    std::set<uint32_t> merchantWaits_;
    /// askMerchantRecord's callbacks still waiting, per item.
    std::map<uint32_t, int> merchantRecordWaits_;
    void merchantItemAnswered(uint32_t itemId);
    /// A guild bank slot's item template has come (0x005a47a0): the wait for
    /// it is over, and GUILDBANKBAGSLOTS_CHANGED comes with the last one.
    void guildBankItemAnswered(uint32_t itemId);
    /// What the currency items the player holds summed to at the last
    /// CURRENCY_DISPLAY_UPDATE fireBagUpdates raised (~0: none raised yet).
    uint64_t currencySignature_ = ~uint64_t{0};
    /// Each other player's PLAYER_FLAGS hide-helm and hide-cloak bits.
    std::unordered_map<uint64_t, uint32_t> otherPlayerHideBits_;
    uint32_t hiddenFor(uint64_t guid) const;

    // --- Packet handlers ---
    void handleLootResponse(network::Packet& packet);
    void handleLootReleaseResponse(network::Packet& packet);
    void handleLootRemoved(network::Packet& packet);
    void handleListInventory(network::Packet& packet);
    void handleTrainerList(network::Packet& packet);
    void handleItemTextQueryResponse(network::Packet& packet);
    void handleTradeStatus(network::Packet& packet);
    void handleTradeStatusExtended(network::Packet& packet);
    void handleLootRoll(network::Packet& packet);
    void handleLootRollWon(network::Packet& packet);
    /// A rolled item's chat link, its random suffix in the name.
    std::string rollItemLink(uint32_t itemId, int32_t randomProp, uint32_t seed);

    /// Tell the interface a roll is over, by the id it was opened with.
    ///
    /// The roll window hides itself on this and nothing else, so without it a
    /// resolved roll stays on screen over a bar that has run down, offering
    /// buttons the server has already stopped listening for.
    LootRollEntry& beginLootRoll(uint64_t objectGuid, uint32_t slot);
    LootRollEntry* findLootRoll(uint64_t objectGuid, uint32_t slot);
    void endLootRoll(uint64_t objectGuid, uint32_t slot);
    /// A roll decided (all passed, won): the open loot's slot is no longer
    /// rolled for (0x006dc770).
    void lootSlotRollDecided(uint64_t lootGuid, uint32_t slot);
    void handleShowBank(network::Packet& packet);
    void handleBuyBankSlotResult(network::Packet& packet);
    void handleGuildBankList(network::Packet& packet);
    void handleAuctionHello(network::Packet& packet);
    void handleAuctionListResult(network::Packet& packet);
    void handleAuctionOwnerListResult(network::Packet& packet);
    /// SMSG_AUCTION_LIST_PENDING_SALES (0x0059e880).
    void handleAuctionPendingSales(network::Packet& packet);
    /// The owner's list with its rows of one kind put in place of the old
    /// ones of that kind - the auctions (0x0059e480) or the pending sales
    /// (0x0059e880) - and AUCTION_OWNED_LIST_UPDATE once both answers due are
    /// in (0xc0e73c).
    void replaceOwnerRows(std::vector<AuctionEntry> rows, bool pending);
    void handleAuctionBidderListResult(network::Packet& packet);
    void handleAuctionCommandResult(network::Packet& packet);
    void handleShowMailbox(network::Packet& packet);
    void handleMailListResult(network::Packet& packet);
    void handleSendMailResult(network::Packet& packet);
    void handleReceivedMail(network::Packet& packet);
    void handleQueryNextMailTime(network::Packet& packet);
    /// Ask the server for the next mail time, knowing nothing until it answers
    /// (0x0056ff70).
    void queryNextMailTime();
    /// The time to the next letter changed: UPDATE_PENDING_MAIL, and the
    /// letter sound when it has just reached zero.
    void nextMailTimeChanged();
    /// Senders whose letters are all read leave the list (0x0056de00).
    void dropReadPendingSenders();
    void handleEquipmentSetList(network::Packet& packet);

    void categorizeTrainerSpells();
    void handleTrainerBuySucceeded(network::Packet& packet);
    void handleTrainerBuyFailed(network::Packet& packet);

    // Resolves the item's on-use spell, then either parks the use for item
    // targeting or sends it immediately.
    void dispatchUseItem(uint8_t wowBag, uint8_t wowSlot, uint64_t itemGuid,
                         const ItemDef& item, bool confirmed = false,
                         uint64_t unitTarget = 0);
    void sendUseItem(uint8_t wowBag, uint8_t wowSlot, uint64_t itemGuid, uint32_t spellId,
                     uint64_t targetGuid, uint64_t itemTargetGuid);

    GameHandler& owner_;

    // ---- Item-targeted item use ----
    struct PendingItemTarget {
        uint8_t  bag = 0xFF;
        uint8_t  slot = 0;
        uint64_t itemGuid = 0;
        uint32_t spellId = 0;
        uint32_t itemId = 0;
        std::string itemName;
        /// True when a spell is waiting for its item, rather than an item being
        /// applied to another item. Disenchant, Prospecting, Milling and the
        /// enchant formulas all take an item and are cast, not used.
        bool fromSpell = false;
    };
    // mutable: isAwaitingItemTarget() drops the pending use when out of world.
    mutable std::optional<PendingItemTarget> pendingItemTarget_;
    uint64_t wrapPaperGuid_ = 0;   ///< 0xc9ead0
    uint8_t wrapPaperBag_ = 0;
    uint8_t wrapPaperSlot_ = 0;
    /// The same, for an item waiting on a unit rather than on another item.
    mutable std::optional<PendingItemTarget> pendingUnitTarget_;
    /// The same, for a glyph waiting on a socket.
    mutable std::optional<PendingItemTarget> pendingGlyphTarget_;

    // Per-equip-slot (permanentEnchant << 32 | temporaryEnchant), so an enchant
    // change marks equipment dirty even though the displayInfoId is unchanged.
    std::array<uint64_t, 19> lastEquipEnchantIds_{};

    // ---- Item text state ----
    bool        itemTextOpen_   = false;
    std::string itemText_;

    // ---- Trade state ----
    TradeStatus tradeStatus_  = TradeStatus::None;
    /// Which side has pressed accept, kept apart because TRADE_ACCEPT_UPDATE
    /// carries both and tradeStatus_ can only say one thing at a time. Ours is
    /// set when the accept goes out - the server echoes an acceptance to the
    /// other player, not back to the one who made it, so there is nothing else
    /// to learn it from.
    bool tradeSelfAccepted_ = false;
    bool tradePartnerAccepted_ = false;
    void fireTradeAcceptUpdate();
    /// 0x00586930: both accepts taken back, each said where it was set; the
    /// player's own with CMSG_UNACCEPT_TRADE.
    void takeBackTradeAccepts();
    /// The last open window closed by a completed trade (0xbfa678: 1 from
    /// 0x005870a0's TRADE_COMPLETE close, 0 when one opens or CloseTrade ends
    /// one); CloseTrade raises PLAYER_TRADE_MONEY only without it.
    bool        tradeClosedComplete_ = false;
    uint64_t    tradePeerGuid_= 0;
    /// This player asked for the trade (0xca0fe0, set by 0x00703cf0).
    bool        tradeInitiated_ = false;
    /// When 0x00703cf0 next sends a request (0xca0fe8 + 1000 ms), 0 before
    /// the first.
    uint32_t    tradeResendAtMs_ = 0;
    /// The one asked, whose name ERR_INITIATE_TRADE_S waits for (0x00703c60).
    uint64_t    tradeRequestNameGuid_ = 0;
    std::string tradePeerName_;
    std::array<TradeSlot, TRADE_SLOT_COUNT> myTradeSlots_{};
    /// The item put into each of the player's own trade slots (0xbfa620) -
    /// the offer packet names the entry, not the copy.
    std::array<uint64_t, TRADE_SLOT_COUNT> myTradeItemGuids_{};
    std::array<TradeSlot, TRADE_SLOT_COUNT> peerTradeSlots_{};
    /// 0xbfa680: the item 0x00586c00 used on the partner's slot 7.
    uint64_t tradeEnchantItemGuid_ = 0;
    uint64_t myTradeGold_   = 0;
    uint64_t peerTradeGold_ = 0;
    /// 0xca0ff0 and 0xca0ff4: the enchant spell each side's offer names.
    uint32_t tradeEnchantSpell_[2] = {};
    /// Each side's state index (0xca0b6c, 0xca0b70): 1 as the window opens,
    /// then the third uint32 of that side's SMSG_TRADE_STATUS_EXTENDED
    /// (0x00704690). CMSG_ACCEPT_TRADE carries the trader's.
    uint32_t tradeStateIndex_[2] = {1, 1};
    /// The trade's id (0xca0b68): read from OPEN_WINDOW (status 2), and an
    /// offer naming another is not this trade's (0x00704680).
    uint32_t tradeId_ = 0;
    /// What the window has already been told, per side and per slot: the rows
    /// the last offers announced and the enchant spells they announced with
    /// them.  0x00586dc0 keeps exactly this, beside the partner's mirrored
    /// display (0xbfa400 through 0xbfa5c0, and 0xbfa668 / 0xbfa66c for the two
    /// spells), and fires the slot's changed-event off the difference - which is
    /// the only way a slot taken off the table by being left out of the packet
    /// reaches the window at all.
    std::array<TradeSlot, TRADE_SLOT_COUNT> shownTradeSlots_[2]{};
    uint32_t shownTradeEnchantSpell_[2] = {};

    // ---- Loot state ----
    bool lootWindowOpen_ = false;
    bool autoLoot_ = false;
    void lootReady();
    void beginOpenItem(uint64_t itemGuid);
    /// An item's own sound, 0 picked up, 1 put down (0x004d0090).
    void playItemSound(uint32_t displayInfoId, int which);
    uint64_t pendingMoveGuid_ = 0;
    uint32_t pendingMoveEntry_ = 0;
    bool autoSellGrey_ = false;
    bool autoRepair_ = false;
    LootResponseData currentLoot_;
    /// The loot the player asked for (+0x18e0): by CMSG_LOOT, by opening an
    /// item, by an open-lock cast on a chest; kept while that loot is open,
    /// let go with it. Only an answer for it is taken, and a refusal of it
    /// shown and spoken (game/loot_error.hpp, 0x006d53b0).
    uint64_t pendingLootGuid_ = 0;
    std::vector<uint64_t> masterLootCandidates_;

    // Group loot roll state
    std::vector<LootRollEntry> lootRolls_;
    /// The roll frames up (0x00ca0694): START_LOOT_ROLL is raised for at most
    /// four rolls at once, the rest waiting until one ends (0x006fb180).
    int lootRollFramesUp_ = 0;
    /// Items of the open loot the item cache is still to answer (0x00bfa688).
    int lootItemsAwaited_ = 0;
    /// Rows a SMSG_LOOT_SLOT_CHANGED filled with an item the cache did not
    /// hold (0x00589a30 marks them 0xfb): the item's answer raises their
    /// LOOT_SLOT_CHANGED (0x00589460). By row of currentLoot_.items.
    std::array<bool, 18> lootRowsChangedUnknown_{};
    /// Raise START_LOOT_ROLL for a roll, or queue it behind the four up.
    void openLootRollFrame(int rollId);
    /// Never reused within a session, so a window that outlives its roll finds
    /// nothing rather than somebody else's item.
    int           nextLootRollId_ = 1;
    struct LocalLootState {
        LootResponseData data;
        bool moneyTaken = false;
        bool itemAutoLootSent = false;
    };
    std::unordered_map<uint64_t, LocalLootState> localLootState_;
    /// soleLooter: YOU_LOOT_MONEY; otherwise the group's share, LOOT_MONEY_SPLIT.
    void announceLootMoney(uint64_t lootGuid, uint32_t amount, bool soleLooter = true);
    /// The coin is gone from the open loot window, because the server has said
    /// so. Idempotent: both packets that report it call this.
    void clearLootMoney();
    uint64_t pendingLootMoneyGuid_ = 0;
    uint32_t pendingLootMoneyAmount_ = 0;
    float pendingLootMoneyNotifyTimer_ = 0.0f;
    std::unordered_map<uint64_t, float> recentLootMoneyAnnounceCooldowns_;

    // ---- Vendor state ----
    bool vendorWindowOpen_ = false;
    ListInventoryData currentVendorItems_;
    std::deque<BuybackItem> buybackItems_;
    std::unordered_map<uint64_t, BuybackItem> pendingSellToBuyback_;
    std::array<uint64_t, 12> buybackSlotGuids_{};
    // The realm's two buyback arrays, read off the player block.  Position k of
    // each belongs to ring slot 74+k, and one watch covers all twenty-four
    // dwords (0x00585f80 registers 4, 0x1074, 0x60): PLAYER_FIELD_BUYBACK_PRICE_1
    // at blob 0x1074 and PLAYER_FIELD_BUYBACK_TIMESTAMP_1 at 0x10a4.  What the
    // row builder at 0x00584bb0 does with them says what they are for: a row is
    // admitted only when that ring slot holds an item *and* price[k] is non-zero,
    // and the admitted ring slots are published sorted ascending by timestamp[k]
    // (_qsort over (timestamp, ring slot) pairs with the comparator at
    // 0x005841a0, and only the ring-slot half kept).  Hence the buyback list is
    // in sell order - row 1 the oldest, the newest at GetNumBuybackItems() - and
    // the price asked for a row is price[ring slot - 74], not price[row].
    std::array<uint32_t, 12> buybackPrices_{};
    std::array<uint32_t, 12> buybackTimestamps_{};
    int pendingBuybackSlot_ = -1;
    uint32_t pendingBuybackWireSlot_ = 0;
    uint32_t pendingBuyItemId_ = 0;
    uint32_t pendingBuyItemSlot_ = 0;

    /// `notify`: raise MERCHANT_UPDATE when the rows changed. False from a
    /// field update of a layout with the ring's prices / timestamps, whose
    /// one watch (entity_controller, 12340's 0x00585f60) raises it already.
    void reconcileBuybackSlots(bool notify = true);

    /// Tell the merchant window its buyback list changed.
    ///
    /// The buyback tab redraws from GetNumBuybackItems and GetBuybackItemInfo
    /// when MERCHANT_UPDATE arrives, and on no other event - so every edit to
    /// buybackItems_ has to say so or the tab keeps showing the list as it was
    /// when the window opened.
    void notifyBuybackChanged();

    // ---- Mail state ----
    SocketSession socketSession_;
    /// The client's queue of moves waiting on the bind prompt, either verb's.
    /// An entry is free once answered; a new one takes the first free index
    /// (0x006df850), which is the number the prompt's event carries.
    struct PendingMove {
        PendingEquip equip;
        PendingSwap swap;
        [[nodiscard]] bool active() const { return equip.active || swap.active; }
    };
    std::vector<PendingMove> pendingMoves_;
    /// Park a move and say which prompt to raise with its index.
    void parkPendingMove(const PendingMove& move, const char* event);
    /// The use held back waiting for an answer. Kept whole rather than as a
    /// slot pair: the item may be gone from that slot by the time the player
    /// answers, and re-reading it would use whatever moved into its place.
    struct PendingUse {
        bool     active = false;
        uint8_t  wowBag = 0;
        uint8_t  wowSlot = 0;
        uint64_t itemGuid = 0;
        ItemDef  item;
        /// The unit it was used on, kept beside it (0x00ca1128) for the
        /// confirmed use (0x007093f0 -> 0x00708c20(&0x00ca1128, 1)).
        uint64_t unitTarget = 0;
    };
    PendingUse pendingUse_;
    /// The enchant held back waiting for an answer, with the request it was
    /// made from and the item it was aimed at.
    ///
    /// The whole request is moved here rather than left parked in
    /// pendingItemTarget_. FrameXML's REPLACE_ENCHANT has a No with nothing
    /// behind it - no OnCancel, no OnHide - so a refusal is silence, and a
    /// request left waiting for a target it will never be given would be
    /// applied to whatever the player clicked next.
    struct PendingEnchant {
        bool              active = false;
        uint64_t          targetItemGuid = 0;
        PendingItemTarget request;
    };
    PendingEnchant pendingEnchant_;
    bool pendingLootActive_ = false;
    uint8_t pendingLootSlot_ = 0;
    bool mailboxOpen_ = false;
    /// A look for mail held over until the mailbox closes (0x00beb1e8).
    bool mailCheckOnClose_ = false;
    uint64_t mailboxGuid_ = 0;
    /// A take the auto-loot sent and has had no answer to (0x00beb1e4):
    /// nothing more is sent until it comes.
    bool mailTakePending_ = false;
    /// The letters asked to be deleted or sent back (+0x2940, set by 0x0056f140 / 0x0056f000 and
    /// the emptied-letter delete): kept until the letter goes or the next list comes (0x00571c50
    /// clears every record), so a refused one is not asked again before that.
    std::set<uint32_t> mailDeleting_;
    /// 0x0056f770, 0x0056f8d0: a letter that had something taken from it: an auction's, one flagged
    /// 0x8, or one with no text, that holds nothing more, is deleted with `reason`.
    void deleteMailIfEmptied(const MailMessage& mail, uint32_t reason);
    /// CLOSE_INBOX_ITEM (event 0x1c5) with the letter's place in the inbox, from 1.
    void closeInboxItem(uint32_t mailId);
    /// The letter whose remaining attachments the auto-loot takes next, as
    /// each answer comes back (0x00beb1ec); 0 for none.
    uint32_t mailAutoLootId_ = 0;
    /// 0x00570270: the next attachment of that letter, if the player can pay
    /// its COD.
    void autoLootNextAttachment(uint32_t mailId);
    std::vector<MailMessage> mailInbox_;
    int selectedMailIndex_ = -1;
    bool showMailCompose_ = false;
    static constexpr float kMailTimeEpsilon = 2.3841858e-07f;
    /// Seconds to the next letter; zero is mail waiting, negative none known
    /// (DAT_00ace60c, -1 while a query is out).
    float nextMailTime_ = -1.0f;
    std::array<PendingMail, 3> pendingMail_{};
    /// The mailbox's letter count as the last list gave it (DAT_00beb1dc).
    uint32_t mailTotalCount_ = 0;
    /// CheckInbox's throttle (DAT_00beb1e0 / DAT_00beb1e4): when the next
    /// list may be asked for, and whether one is outstanding.
    std::chrono::steady_clock::time_point inboxCheckAllowedAt_{};
    bool inboxCheckPending_ = false;
    /// The paper the next letter is written on - a Stationery.dbc row id, or 0
    /// for none, which is also what the client sends when nothing was picked
    /// (MailInfo.cpp's DAT_00beb1cc).
    uint32_t selectedStationery_ = 0;
    uint32_t selectedPackage_ = 0;
    uint32_t sendMailMoney_ = 0;
    uint32_t sendMailCOD_ = 0;
    /// A letter sent and not answered yet (0x00beb1c4).
    bool mailSendPending_ = false;
    /// Kept as a member only so the bindings can read it through a reference;
    /// rebuilt on every read from the rows below.
    std::vector<StationeryOption> stationeryOptions_;
    /// Stationery.dbc as the popup needs it, read once: id, the item it is sold
    /// as, its art and whether a letter may be written on it without buying it.
    struct StationeryRow {
        uint32_t id = 0;
        uint32_t itemId = 0;
        std::string texture;
        bool freebie = false;
    };
    mutable std::vector<StationeryRow> stationeryRows_;
    mutable bool stationeryRowsLoaded_ = false;
    /// The papers' items already asked for, so a template on its way is not
    /// asked for again by every call of the popup's bindings.
    std::unordered_set<uint32_t> stationeryItemsQueried_;
    /// Reads the rows the first time they are wanted. False while there is no
    /// table to read.
    bool loadStationeryRows() const;
    std::array<MailAttachSlot, MAIL_MAX_ATTACHMENTS> mailAttachments_{};
    /// MAIL_LOCK_SEND_ITEMS asked and not yet answered (0x00beb1b8); the
    /// letter cleared (0x0056d4d0) drops it.
    bool mailLockAsked_ = false;

    /// Write one attachment row, which is all either attach path does once it
    /// has found the item.
    ///
    /// `attachIndex` names a row, or -1 means "the first one with room", which
    /// is exactly how 0x0056fff0 chooses: handed -1 it walks rows from zero to
    /// the first empty one, and handed anything else it writes only that row,
    /// refusing when it is not one of the letter's.  Writing clears any other
    /// row holding the same item first - 0x0056d290 - which is what stops one
    /// item riding on a letter twice.
    bool attachAt(int attachIndex, uint64_t itemGuid, const game::ItemDef& item,
                  uint8_t srcBag, uint8_t srcSlot);

    // ---- Bank state ----
    bool bankOpen_ = false;
    uint64_t bankerGuid_ = 0;
    std::array<uint64_t, 28> bankSlotGuids_{};
    std::array<uint64_t, 7> bankBagSlotGuids_{};
    /// Bank slots whose guid changed, held until rebuildOnlineInventory has
    /// written the items the bank frame reads. Announcing earlier redraws the
    /// slot from what it held before the move.
    std::vector<int> pendingBankSlotEvents_;
    /// Equipment slots whose guid changed, held for the same reason and drained
    /// in the same place. Wire index, so the Lua slot number is index + 1.
    std::vector<int> pendingEquipSlotEvents_;
    int effectiveBankSlots_ = 28;
    int effectiveBankBagSlots_ = 7;

    // ---- Guild Bank state ----
    bool guildBankOpen_ = false;
    uint64_t guildBankerGuid_ = 0;
    std::array<std::string, 6> guildBankTabText_{};
    /// Per tab, 12340's 0x00c13598: a full list wanted (set at start and by
    /// 0x005a7760, cleared by a list of the tab, 0x005a7250) - the byte
    /// QueryGuildBankTab sends (0x005a5800).
    std::array<bool, 6> guildBankTabWantsFull_{true, true, true, true, true, true};
    /// Per tab, 0x00c0f8e8: the text to be asked for again (set at start and
    /// by guild event 0x13, 0x005a4310; cleared when asked, 0x005a5940).
    std::array<bool, 6> guildBankTextStale_{true, true, true, true, true, true};
    GuildBankData guildBankData_;
    int32_t guildBankWithdrawMoney_ = 0;
    uint8_t guildBankActiveTab_ = 0;
    uint8_t guildBankTabCount_ = 0;
    /// 0x00c1dc28: the listed slots whose item template is still owed, and
    /// how many slots wait on each entry (one cache callback per slot).
    uint32_t guildBankItemWaitCount_ = 0;
    std::unordered_map<uint32_t, uint32_t> guildBankItemWaits_;

    // ---- Auction House state ----
    bool auctionOpen_ = false;
    uint64_t auctioneerGuid_ = 0;
    uint32_t auctionHouseId_ = 0;
    /// 0x00c0e740..0x00c0e770 and 0x00c0f434: a multisell under way.
    struct Multisell {
        bool active = false;
        std::vector<std::pair<uint64_t, uint32_t>> sources;
        uint32_t stackSize = 0, total = 0, remaining = 0, bid = 0, buyout = 0, duration = 0;
    } multisell_;
    AuctionSellBox sellBox_;
    void auctionMultisellStep();
    void auctionMultisellGiveUp();
    AuctionListResult auctionBrowseResults_;
    AuctionListResult auctionOwnerResults_;
    AuctionListResult auctionBidderResults_;
    int auctionActiveTab_ = 0;
    float auctionSearchDelayTimer_ = 0.0f;
    /// When the last getAll query went (steady milliseconds, 0 never).
    uint64_t auctionGetAllSentMs_ = 0;
    /// Each list's selected auction id (0x00acf62c, 0x00acf630, 0x00acf634).
    std::array<uint32_t, 3> auctionSelectedIds_{kNoAuctionSelected, kNoAuctionSelected,
                                                kNoAuctionSelected};
    enum class AuctionResultTarget { BROWSE, OWNER, BIDDER };
    void takeAuctionList(network::Packet& packet, AuctionResultTarget target);
    /// How many owner list answers are still to come (0xc0e73c): two for
    /// each request, the auctions and the pending sales (0x0059cc50).
    int ownerListAnswersDue_ = 0;
    int bidderListAnswersDue_ = 0;         ///< 0xc0e738
    bool ownerListWanted_ = true;          ///< 0xc0f41c
    bool bidderListWanted_ = true;         ///< 0xc0f420
    std::array<uint64_t, 3> auctionAskedMs_{};  ///< 0xc0e728, by list; 0 never
    uint32_t auctionListDelayMs_ = 5000;   ///< 0xacf628, what the last answer said
    uint32_t bidderListOffset_ = 0;        ///< 0xc0f438
    uint32_t auctionBidSent_ = 0;          ///< 0xc0f43c
    /// The search's (0xc0f424) and the bid on's (0xc0f430) rows whose item
    /// was not known when the list came, one per row by item: the list's
    /// event waits until the last of them is answered (0x0059cb70 /
    /// 0x0059cc10).
    std::vector<uint32_t> auctionBrowseItemsDue_;
    std::vector<uint32_t> auctionBidderItemsDue_;
    /// The own list's two halves alike: the auctions (0xc0f428, callback
    /// 0x0059cbb0) and the sales still to pay out (0xc0f42c, 0x0059cbe0).
    /// AUCTION_OWNED_LIST_UPDATE waits for both and for the answers due
    /// (0x0059b9b0).
    std::vector<uint32_t> auctionOwnerItemsDue_;
    std::vector<uint32_t> auctionPendingItemsDue_;
    bool ownerListMayBeTold() const {
        return auctionOwnerItemsDue_.empty() && auctionPendingItemsDue_.empty() && ownerListAnswersDue_ < 1;
    }
    void auctionItemAnswered(uint32_t itemId);
    void requestPendingSales();
public:
    void forgetAuction(uint32_t auctionId);
    /// What is left of a row's time, in ms (its expiry +0x8c less the
    /// clock): below 0 once it has run out.
    [[nodiscard]] int64_t auctionMsLeft(const AuctionEntry& e) const;
private:
    /// A bid the realm tells of, in the search's and the bid on's rows - or,
    /// on one of the player's own auctions, the own list's (0x005a0790).
    void auctionBidIs(uint32_t auctionId, uint32_t bid, uint32_t increment, uint64_t bidder, bool inSearch,
                      bool ownAuction = false, bool keepTime = false);
    /// The auctions the player was outbid on, their house and number (0xc0f478),
    /// which the bid on are asked for with.
    std::vector<std::pair<uint32_t, uint32_t>> auctionsOutbid_;

    // ---- Trainer state ----
    bool trainerWindowOpen_ = false;
    TrainerListData currentTrainerList_;
    /// The trainer CMSG_TRAINER_LIST last asked (0x00c9ead8).
    uint64_t trainerAsked_ = 0;
    uint64_t trainerListSerial_ = 0;
    uint32_t trainerShownKept_ = 0;
    std::vector<TrainerTab> trainerTabs_;

    // ---- Equipment set state ----
    std::vector<equipment_sets::Set> equipmentSets_;
    /// 0x00c1e955: SMSG_EQUIPMENT_SET_LIST has come this session (set by
    /// 0x005af490, cleared by 0x005ae1b0) - SaveEquipmentSet waits for it.
    bool equipmentSetListReceived_ = false;
    [[nodiscard]] equipment_sets::Worn wornGuids() const;
    void sendEquipmentSet(const equipment_sets::Set& set);
    void rebuildEquipmentSetInfo();
    /// What the interface lists (equipmentSetInfo_) and EQUIPMENT_SETS_CHANGED.
    void equipmentSetsChanged();
    /// The set a CMSG_EQUIPMENT_SET_USE is out for (0x00c1e958), whose name
    /// EQUIPMENT_SWAP_FINISHED carries when the answer comes (0x005af710).
    uint32_t pendingUseSetId_ = 0;
    bool equipmentSwapPending_ = false;   ///< 0x00c1e956
    bool equipmentSwapErrorFollows_ = false;
    std::vector<EquipmentSetInfo> equipmentSetInfo_;

    // ---- Repair cost DBC cache ----
    mutable bool repairDbcLoaded_ = false;
    // DurabilityCosts.dbc: [itemLevel] -> multiplier[29] (weapon subclass 0-20, armor subclass+21)
    mutable std::unordered_map<uint32_t, std::array<uint32_t, 29>> durabilityCosts_;
    // DurabilityQuality.dbc: [id] -> quality_mod float
    mutable std::unordered_map<uint32_t, float> durabilityQuality_;
    void loadRepairDbc() const;
    std::vector<uint64_t> awaitingRealm_;
};

} // namespace game
} // namespace wowee
