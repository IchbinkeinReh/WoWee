#pragma once

#include "game/fizzle_sound.hpp"
#include "game/tutorials.hpp"

#include "game/world_packets.hpp"
#include "game/opcode_table.hpp"
#include "game/spell_defines.hpp"
#include "game/client_periodic_triggers.hpp"
#include "game/spell_mods.hpp"
#include "game/ground_target.hpp"
#include "game/missile_trajectory.hpp"
#include "game/vehicle_aim_arc.hpp"
#include "game/spell_history.hpp"
#include "game/spell_missiles_in_flight.hpp"
#include "game/cast_checks.hpp"
#include "game/dispel_check.hpp"
#include "game/cast_interrupt.hpp"
#include "game/cast_failure_error.hpp"
#include "game/spell_unit_target.hpp"
#include "game/shown_cast.hpp"
#include "game/spell_book_records.hpp"
#include "game/shapeshift_forms.hpp"
#include "game/handler_types.hpp"
#include "network/packet.hpp"
#include <glm/glm.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <optional>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wowee {
namespace game {

class GameHandler;
class Entity;

/// The floating combat text a spell miss reason shows (0x0071f990's
/// COMBAT_TEXT_ table by reason).
CombatTextEntry::Type combatTextTypeFromSpellMissInfo(uint8_t missInfo);

class SpellHandler {
public:
    using PacketHandler = std::function<void(network::Packet&)>;
    using DispatchTable = std::unordered_map<LogicalOpcode, PacketHandler>;

    explicit SpellHandler(GameHandler& owner);

    /// The count the next CMSG_CAST_SPELL or CMSG_USE_ITEM carries
    /// (0x00805010: 1..255, never 0, one counter for both).
    uint8_t nextCastCount() { return cast_check::nextCastCount(castCount_); }
    /// 0x0053b480 at the end of 0x00805330 (a cast sent, a start not
    /// pending) and of 0x008054f0 (a pending cast ended):
    /// ACTIONBAR_UPDATE_STATE, then CURRENT_SPELL_CAST_CHANGED - for a cast
    /// of the player's or of its charm's, else its summon's (0x007fe8d0),
    /// that has a cast count.
    void sayCurrentCastChanged(uint64_t caster, uint8_t castCount) const;
    /// 0x0080ac90 before it sends (a cast or an item's use): stand up, get
    /// down, leave a form the spell may not be cast in.
    void readyPlayerForCast(uint32_t spellId);

    /// An item template arrived: the cooldown of a cast from that item made
    /// before it was cached (0x00808de0).
    void itemTemplateArrived(uint32_t itemEntry);

    /// The player's pending cast of this count went, failed or was
    /// cancelled: its modalNextSpell follows (0x008054f0).
    void pendingCastEnded(uint8_t castCount);

    void registerOpcodes(DispatchTable& table);

    // Talent data structures (aliased from handler_types.hpp)
    using TalentEntry = game::TalentEntry;
    using TalentTabEntry = game::TalentTabEntry;

    // --- Spell book tabs ---
    struct SpellBookTab {
        std::string name;
        std::string texture; // icon path
        std::vector<uint32_t> spellIds; // spells in this tab
    };

    // Unit cast state (aliased from handler_types.hpp)
    using UnitCastState = game::UnitCastState;

    // Equipment set info (aliased from handler_types.hpp)
    using EquipmentSetInfo = game::EquipmentSetInfo;

    // --- Public API (delegated from GameHandler) ---
    void castSpell(uint32_t spellId, uint64_t targetGuid = 0);
    /// EndBoundTradeable("spellenchant") (0x005233d0): the held spell cast
    /// again, the question answered (0x0080da40(spell, 0, item, 1)).
    void endBoundTradeableSpell();
    /// 0x0080da40 then 0x0080bc80: the spell cast at a game object, through
    /// the cast entry's own checks (0x0080cce0) - from the item in (bag,
    /// slot) where `itemGuid` names one. False where a check refused it.
    bool castAtGameObject(uint32_t spellId, uint64_t gameObjectGuid, uint64_t itemGuid = 0,
                          uint8_t bag = 0xFF, uint8_t slot = 0);
    /// 0x007283a0: an aura of the player's of the type, on, for the spell.
    bool playerAuraAffects(uint32_t auraType, uint32_t spellId) const;
    /// The player's cast of a spell at an item (CMSG_CAST_SPELL, item target).
    void castSpellAtItem(uint32_t spellId, uint64_t itemGuid) { sendPlayerCast(spellId, 0, itemGuid); }
    /// The player's waiting spell sent at the trade window's untraded slot
    /// (0x0080ac90 with targets 0x1000 / slot 6) - a cast like any other:
    /// its own cast count (0x00805010), pending, UNIT_SPELLCAST_SENT.
    void castSpellAtTradeSlot(uint32_t spellId) { sendPlayerCast(spellId, 0, 0, true); }
    /// The cast count of the player's last cast sent.
    uint8_t lastCastCount() const { return castCount_; }
    /// A pet's spell cast by the pet itself (0x005d4210 -> 0x0080cce0,
    /// CMSG_PET_CAST_SPELL): at a place it waits for one, as the player's do.
    void castPetSpell(uint64_t caster, uint32_t spellId, uint64_t targetGuid);
    /// Where SpellMissile rows come from in place of the DBC.
    void setMissileRowSource(std::function<std::optional<missile_trajectory::MissileRow>(uint32_t)> source) {
        missileRowSource_ = std::move(source);
    }
    /// 0x00729740: whether one unit may attack another, each by guid; false
    /// when either is not a unit here.
    [[nodiscard]] bool unitMayAttack(uint64_t attacker, uint64_t victim) const;
    /// 0x007293d0 with its last argument 0: whether one unit may help another.
    [[nodiscard]] bool unitMayAssist(uint64_t helper, uint64_t unit) const;

    // --- A spell waiting for a place on the ground (Spell_C.cpp) ---
    /// The spell the cursor holds while it waits for a location, or 0
    /// (0x00d3f4e4 with 0x00d3f4e0 & 0x60, 0x007fd750).
    [[nodiscard]] uint32_t groundTargetSpellId() const { return groundTarget_.spellId; }
    [[nodiscard]] bool isGroundTargeting() const { return groundTarget_.spellId != 0; }
    /// The location still wanted: TARGET_FLAG_SOURCE_LOCATION, then
    /// TARGET_FLAG_DEST_LOCATION.
    [[nodiscard]] uint32_t groundTargetRequired() const { return groundTarget_.required; }
    /// Put the spell down without casting it (SpellStopTargeting, 0x0080ac90's
    /// clean-up) - one waiting for a place or for a unit. True when there was
    /// one.
    bool cancelGroundTargeting();

    // --- A spell waiting for a unit to be clicked (Spell_C.cpp) ---
    /// The cursor holds a spell no unit filled (0x0080cce0 setting
    /// 0x00d3f4e4 with a unit still wanted).
    [[nodiscard]] bool isUnitTargeting() const { return unitTarget_.spellId != 0; }
    [[nodiscard]] uint32_t unitTargetSpellId() const { return unitTarget_.spellId; }
    /// A click on a unit, or SpellTargetUnit (0x0080dc00): the held spell
    /// takes it where it fills what is wanted (0x0080bc80) and is cast once
    /// nothing more is; no unit there is SPELL_FAILED_OUT_OF_RANGE.
    void spellTargetUnit(uint64_t unitGuid);
    /// Whether the held spell would take the unit, within its reach
    /// (0x00803a50): the Cast cursor over it, else UnableCast (0x004f8190).
    [[nodiscard]] bool spellCanTargetUnit(uint64_t unitGuid) const;

    // --- What the world frame's ray pick may find (WorldFrame.cpp) ---
    /// 0x004f7650: the pick flags for the frame - every object kind with no
    /// spell held, only what the held spell wants with one (game/world_pick.hpp).
    [[nodiscard]] uint32_t worldPickFlags() const;
    /// 0x004f7530 (0x004f7350 for a unit, 0x007ffea0 for a corpse): whether
    /// the scene ray pick (0x004f9930) may take the object under those flags.
    [[nodiscard]] bool worldPickTakes(uint64_t guid, uint32_t flags) const;

    /// 0x00804cc0: whether a missile of the cast a dynamic object carries
    /// (its DYNAMICOBJECT_CASTER, SPELLID and CASTTIME) still flies.
    [[nodiscard]] bool isMissileInFlight(uint64_t caster, uint32_t spellId, uint32_t castTime) const {
        return missilesInFlight_.contains(caster, spellId, castTime);
    }
    /// 0x008047a0, as the world goes (0x004fa390).
    void clearMissilesInFlight() { missilesInFlight_.clear(); }
    /// SMSG_NEW_WORLD (0x00403d10 -> 0x00403b70): the spell the cursor holds
    /// is put down (0x00809a60) and both spell histories are emptied
    /// (0x00804af0) - SMSG_INITIAL_SPELLS and SMSG_PET_SPELLS send them again.
    void newWorld();

    // --- The pet's spell history (0x00d3f5ac + 24) ---
    [[nodiscard]] const spell_history::History& petSpellHistory() const { return petHistory_; }
    // --- The player's (0x00d3f5ac) ---
    [[nodiscard]] const spell_history::History& playerSpellHistory() const { return playerHistory_; }
    /// 0x00809000 for the player's spell: the cooldown that runs longest of
    /// its own, its category's and its global cooldown (0x00807980), in
    /// milliseconds of historyNowMs().
    [[nodiscard]] spell_history::History::Cooldown playerCooldown(uint32_t spellId) const {
        return historyCooldown(spellId, 0, false);
    }
    /// 0x00807980 on the player's history, or the pet's: a spell's, cast
    /// from the item `itemId` (whose template may give it its category) or
    /// from none.
    [[nodiscard]] spell_history::History::Cooldown historyCooldown(uint32_t spellId, uint32_t itemId, bool pet) const;
    /// 0x00809030: an item's - its first use spell's (trigger 0), cast from it.
    [[nodiscard]] spell_history::History::Cooldown itemCooldown(uint32_t itemId) const;
    /// An item's record arrived for a cooldown query that was waiting on it
    /// (0x0080abe0): when its use spell is on cooldown, the bars and the bags
    /// are told, as any change to the history tells them (0x0053bac0,
    /// 0x005d6f10).
    void itemCooldownArrived(uint32_t itemId);
    /// The client's clock for the history, in milliseconds (0x0086ae20):
    /// GetTime()'s, a thousandth of a second at a time.
    static int64_t historyNowMs();
    /// 0x00809100 for the pet: secureAbilityToggle on, and the spell's
    /// cooldown began under 1.5 s ago (0x00807d40) - its button does not
    /// turn it off.
    [[nodiscard]] bool petToggleHeld(uint32_t spellId) const;
    /// The same for the player's own (0x0080da80).
    [[nodiscard]] bool toggleHeld(uint32_t spellId) const;
    /// 0x00805d70: a pet's spell sent as CMSG_PET_ACTION starts its global
    /// cooldown in the pet's history.
    void notePetActionCast(uint32_t spellId, uint64_t pet);
    /// SMSG_PET_CAST_FAILED (0x00806c30 -> 0x00804720).
    void notePetCastFailed(uint32_t spellId);
    /// 0x007fecc0: a cast of `caster`'s ending raises the one event its reason
    /// names (cast_failure::castEvent) and, the cast being the one shown,
    /// clears that and raises UNIT_SPELLCAST_STOP. Whether it was the one
    /// shown. A spell Spell.dbc does not have raises nothing.
    bool raiseCastEnd(uint64_t caster, uint8_t castCount, uint32_t spellId, uint8_t reason);
    /// What the caster's cast bar shows.
    [[nodiscard]] const ShownCasts& shownCasts() const { return shownCasts_; }
    /// A click on the world at this place, canonical: fills the location the
    /// spell wants (0x0080c340) and casts once nothing more is wanted.
    void placeGroundTarget(const ground_target::Place& place);
    /// The use of an item whose spell wants a place (0x00708c20 ->
    /// 0x0080cce0 -> 0x0080c790): the cursor holds the cast with its item,
    /// and the click sends CMSG_USE_ITEM at that place. False where the
    /// spell wants none.
    bool armGroundTargetForItem(uint32_t spellId, uint8_t bag, uint8_t slot, uint64_t itemGuid);
    /// The use of an item whose spell wants a unit and got none - asked at
    /// "none" (0x0060abf0's guid -1) or with nothing to take: 0x00708c20 ->
    /// 0x0080cce0 holds the cast with its item (0x00d3f4e4) for a unit to
    /// be clicked or named (SpellTargetUnit 0x0080dc00), which sends
    /// CMSG_USE_ITEM at it (0x0080ac90). False where the spell wants no unit.
    bool armUnitTargetForItem(uint32_t spellId, uint8_t bag, uint8_t slot, uint64_t itemGuid, uint32_t itemId);
    /// Whether the player's spell would take the unit as 0x0080bc80 does,
    /// within its reach - e.g. the player for autoSelfCast (0x0080c790).
    /// False for a spell that wants no unit or is not in Spell.dbc.
    [[nodiscard]] bool itemSpellTakesUnit(uint32_t spellId, uint64_t unit) const;
    /// The cast routine's checks for an item's use (0x0080cce0 with the
    /// item): tools and reagents, the unit's reach (0x00809610), then
    /// 0x00739650's item leg (moving, form, ...). False, said, where refused.
    bool itemUseChecksPass(uint32_t spellId, uint64_t targetGuid, uint64_t itemGuid) {
        return castChecksPass(spellId, targetGuid, itemGuid);
    }
    /// The ground under the cursor this frame, canonical, or none - where a
    /// click would land. Set by the world view, read by
    /// CameraOrSelectOrMoveStop.
    void setGroundTargetCursor(std::optional<ground_target::Place> place) { groundTarget_.cursor = place; }
    [[nodiscard]] std::optional<ground_target::Place> groundTargetCursor() const { return groundTarget_.cursor; }
    /// The game object a held spell summons, whose model the cursor's place
    /// shows (0x0080cce0 -> 0x007fe9e0), 0 for none; and whether it keeps a
    /// fixed facing rather than the player's (effect 81, 0x00d397d4).
    [[nodiscard]] uint32_t groundTargetObjectEntry() const { return groundTarget_.objectEntry; }
    [[nodiscard]] bool groundTargetObjectFixedFacing() const { return groundTarget_.objectFixedFacing; }
    [[nodiscard]] float groundTargetObjectFacing() const { return groundTarget_.objectFacing; }
    /// A right click while a spell waits for a place (0x0051fb00): effect
    /// 81's model turns a quarter (0x007fd800), any other spell is put down
    /// (0x00809a60). True when there was such a spell.
    bool turnOrCancelGroundTargeting();
    /// The circle's radius, and whether the place is in range, for the
    /// cursor's place (0x008019c0, 0x00803ee0).
    [[nodiscard]] float groundTargetSpellArea() const;
    /// 0x007fd970 for a spell of the player's.
    [[nodiscard]] spell_mods::Sum spellModifiers(uint32_t spellId, uint8_t op) const;
    [[nodiscard]] int groundTargetPlacement(const glm::vec3& canonical) const;

    /// Spell.dbc EffectImplicitTargetA, or 0 when the spell is unknown. 21 means
    /// the spell has to be aimed at a friendly unit.
    [[nodiscard]] uint32_t getSpellImplicitTargetA(uint32_t spellId) const;
    /// Whether Spell.dbc has this spell at all.
    ///
    /// A server may cast something the client's own data has never heard of -
    /// a private core's custom item does it routinely - and the answer to
    /// "what does this aim at" is then not zero but unknown. The two are worth
    /// telling apart: zero means the spell says nothing, unknown means we do.
    [[nodiscard]] bool isSpellKnownToClient(uint32_t spellId) const;

    /// The last spell the player cast while on foot. When mounting is detected,
    /// this identifies which of the player's indefinite self-cast auras is the
    /// mount - scanning for one blindly can land on a racial or a tracking buff.
    [[nodiscard]] uint32_t getLastGroundCastSpellId() const { return lastGroundCastSpellId_; }

    /// Record a spell cast by using an item - pre-WotLK mounts are items, and
    /// their on-use spell never passes through castSpell().
    void noteGroundCastSpell(uint32_t spellId) { lastGroundCastSpellId_ = spellId; }
    /// 0x00806200 on the player's cast - the one running, else the one sent
    /// and not yet started (+0xa60) - for `reason`: 0x1b for ESC and
    /// SpellStopCasting (0x00809a80), 0x28 for a step taken (0x00806620). A
    /// channel is no cast, and stays.
    static constexpr uint8_t kCancelDontReport = 0x1b;
    static constexpr uint8_t kCancelInterrupted = 0x28;
    void cancelCast(uint8_t reason = kCancelDontReport);
    /// 0x00806620: the player starting to move or jumping cancels each of its
    /// casts that moving interrupts (InterruptFlags 0x1).
    void cancelCastsOnMove();
    /// 0x007ffde0: a cast of the player's is running or sent (+0xa60).
    [[nodiscard]] bool hasOwnCast() const;
    /// 0x005faa40: the channel spell on the player (UNIT_CHANNEL_SPELL), where
    /// its ChannelInterruptFlags has 0x8 (movement), cancelled with
    /// CMSG_CANCEL_CHANNELLING and the spell's id, u32.
    void cancelChannelOnMove();
    /// A turn key starting a turn ends a channel that turning breaks
    /// (ChannelInterruptFlags 0x10 with AttributesEx 0x4000, 0x0072e7e0).
    void cancelChannelOnTurn();
    void cancelAura(uint32_t spellId);
    /// 0x00726e10, as ClosePetStables (0x005a1950) runs it: each positive
    /// aura of the player's (aura flag 0x10) is cancelled once for every
    /// effect of it that applies aura 292, SPELL_AURA_OPEN_STABLE.
    void cancelOpenStableAuras();
    /// The player's aura-type bitset (unit +0xf20..+0xf47, built by 0x00727e70:
    /// for each aura slot, effect i's aura type when the slot's flag 1 << i is
    /// set) asked for one type, as 0x005a1120 does. 292 (SPELL_AURA_OPEN_STABLE)
    /// is +0xf44 & 0x10, the stable reached without a stable master.
    [[nodiscard]] bool playerHasActiveAuraType(uint32_t auraType);
    [[nodiscard]] bool playerHasOpenStableAura() { return playerHasActiveAuraType(292); }
    /// 0x00727860, asked by RepopMe (0x006d2950) and UseSoulstone (0x0051add0)
    /// before they send: with an active aura of type 314
    /// (SPELL_AURA_PREVENT_RESURRECTION, bitset +0xf47 & 4), unless the
    /// self-resurrect spell (PLAYER_SELF_RES_SPELL) is known and has
    /// AttributesEx7 0x08000000, the first aura slot whose spell has an effect
    /// of type 314 refuses: SPELL_FAILED_CUSTOM_ERROR_<its EffectMiscValue>
    /// through ERR_SPELL_FAILED_S (0x007fef10, game error 0x30). The text of
    /// that refusal - "" for an id the interface has no row for, which still
    /// refuses (0x00727860 returns 0 whatever the text) -, nothing when
    /// nothing refuses.
    [[nodiscard]] std::optional<std::string> resurrectionRefusal(uint32_t selfResSpellId);

    // Known spells
    [[nodiscard]] const std::unordered_set<uint32_t>& getKnownSpells() const { return knownSpells_; }
    /// The spells the book notes down as they are learned and forgotten
    /// (0x00542030, 0x0053fad0, 0x0053ec40): the ranged attack (0x00be5d84),
    /// the skinning spells (0x00be5d6c..0x00be5d7c).
    [[nodiscard]] const spell_book::Records& spellBookRecords() const;
    /// UnitAura's isStealable (0x0053d680): the unit's aura of that spell,
    /// with its slot's flags, is one the player's spellsteal could take.
    [[nodiscard]] bool auraIsStealable(uint64_t unit, uint32_t spellId, uint8_t flags) const;
    /// The stance bar's spells in bar order (0x00be8e2c).
    [[nodiscard]] std::vector<uint32_t> stanceBarSpells() const;

    // Cast state
    [[nodiscard]] bool isCasting() const { return casting_; }
    [[nodiscard]] bool isChanneling() const { return casting_ && castIsChannel_; }
    /// A cast or a channel.
    [[nodiscard]] bool hasCastOrChannel() const { return casting_; }
    [[nodiscard]] bool hasChannel() const { return casting_ && castIsChannel_; }
    [[nodiscard]] uint32_t getCurrentCastSpellId() const { return casting_ ? currentCastSpellId_ : 0; }
    [[nodiscard]] float getCastProgress() const {
        return casting_ && castTimeTotal_ > 0.0f ? (castTimeTotal_ - castTimeRemaining_) / castTimeTotal_ : 0.0f;
    }
    [[nodiscard]] float getCastTimeRemaining() const { return casting_ ? castTimeRemaining_ : 0.0f; }
    [[nodiscard]] float getCastTimeTotal() const { return casting_ ? castTimeTotal_ : 0.0f; }

    // Repeat-craft queue
    void startCraftQueue(uint32_t spellId, int count);
    void cancelCraftQueue();
    [[nodiscard]] int getCraftQueueRemaining() const { return craftQueueRemaining_; }
    [[nodiscard]] uint32_t getCraftQueueSpellId() const { return craftQueueSpellId_; }
    /// DoTradeSkill on the recipe already repeating (0x005d9fa0): only the
    /// count left is set, no new cast.
    void setCraftQueueRemaining(int count) { craftQueueRemaining_ = count; }

    // Crafting window (client-side; opened by casting a profession spell
    // like Cooking or First Aid - see tradeskillOpenerSkillLine)
    [[nodiscard]] bool isCraftingWindowOpen() const { return craftingWindowOpen_; }
    [[nodiscard]] uint32_t getCraftingSkillLine() const { return craftingSkillLine_; }
    /// The profession spell that opened the window (0x00c235a0).
    [[nodiscard]] uint32_t getCraftingSpellId() const { return craftingSpellId_; }
    /// What the window shows of a link (0x00c23598, 0x00c235e4 to 0x00c235ec): whose the
    /// profession is, their ranks and the recipes they know.
    struct CraftingLink {
        uint64_t guid = 0;
        int rank = 0, maxRank = 0;
        std::vector<uint32_t> spells;
    };
    [[nodiscard]] const std::optional<CraftingLink>& getCraftingLink() const { return craftingLink_; }
    [[nodiscard]] uint64_t getCraftingLinkGuid() const { return craftingLink_ ? craftingLink_->guid : 0; }
    /// A profession's link (0x005de300): `data` is what follows its "trade:".
    void openCraftingLink(const std::string& data, bool asked = false);
    /// Opening and closing a profession announce themselves, because the
    /// interface's trade skill panel is driven entirely by these two events -
    /// it hides on TRADE_SKILL_CLOSE and fills itself on TRADE_SKILL_SHOW.
    /// Without them the panel could be complete and still never appear.
    void openCraftingWindow(uint32_t skillLine, uint32_t spellId);
    void closeCraftingWindow();
    /// 0x005dd5a0(0): the recipes again, after the spells, the skills or
    /// the bags changed. With the window open TRADE_SKILL_UPDATE rebuilds
    /// them; with it closed the rows are let go and nothing is said - this
    /// counts those, for the list to drop its rows.
    void tradeSkillsChanged();
    [[nodiscard]] uint32_t closedTradeSkillRebuilds() const { return closedTradeSkillRebuilds_; }
    // Returns the skill line id if spellId is a tradeskill-window opener
    // (e.g. Cooking → 185) with at least one known recipe, else 0.
    uint32_t tradeskillOpenerSkillLine(uint32_t spellId);

    // SpellFocusObject.dbc name ("Anvil", "Cooking Fire", ...) for
    // requires-spell-focus cast failures; empty if unknown.
    const std::string& getSpellFocusName(uint32_t focusId);
    /// SpellMechanic.dbc's name for a mechanic (table 0xad4910, +4), or null
    /// when it has no row.
    const std::string* getSpellMechanicName(uint32_t mechanicId);
    /// The mechanic 0x00804430 finds on the player's auras of the types given,
    /// tried in turn as the client's holds try them (0x008046c0 and siblings)
    /// with no spell being cast: the first such aura's effect mechanic, else
    /// its spell's. 0 for none.
    uint32_t playerAuraMechanic(std::initializer_list<uint32_t> auraTypes);

    // TotemCategory.dbc name ("Blacksmith Hammer", "Mining Pick", ...) for
    // totem-category cast failures; empty if unknown.
    const std::string& getTotemCategoryName(uint32_t categoryId);
    /// The totem bar's element lists (totem_bar.hpp), from the known spells
    /// by spell id: element 0 fire, 1 earth, 2 water, 3 air.
    [[nodiscard]] std::vector<uint32_t> multiCastSpells(int element) const;
    /// 0x007548f0: the player carries what the TotemCategory asks for.
    [[nodiscard]] bool carriesTotemCategory(uint32_t category) const;
    /// The cooldown an item's Use spell is shown with when the item names none
    /// of its own (0x006277f0): RecoveryTime and CategoryRecoveryTime through
    /// the spell's Cooldown modifiers (op 11, the category's unless
    /// AttributesEx6 0x80000000), whichever is longer. Milliseconds.
    [[nodiscard]] int32_t itemUseCooldownMs(uint32_t spellId) const;
    /// The cooldown a spell's tooltip gives it (0x006238a0): RecoveryTime
    /// through its Cooldown modifiers against the category's as the history
    /// takes it (0x007fef60), the longer. Milliseconds.
    [[nodiscard]] int32_t spellShownCooldownMs(uint32_t spellId) const;
    /// The first area an AreaGroup names, 0 for none.
    [[nodiscard]] uint32_t firstAreaOfGroup(uint32_t group) const;
    /// The totem bar's update (0x005ab9d0): an element whose list has spells
    /// and whose bit in autoFilledMultiCastSlots is clear puts its first
    /// spell on each of its empty slots and sets the bit; one with none
    /// clears it. Then UPDATE_MULTI_CAST_ACTIONBAR.
    void updateMultiCastBar();

    // Unit cast state (tracked per GUID for target frame + boss frames)
    [[nodiscard]] const UnitCastState* getUnitCastState(uint64_t guid) const {
        auto it = unitCastStates_.find(guid);
        return (it != unitCastStates_.end() && it->second.casting) ? &it->second : nullptr;
    }
    void clearUnitCastStates() {
        unitCastStates_.clear();
        unitCastEnds_.clear();
        castLocks_.clear();
        shownCasts_.clear();
    }
    void removeUnitCastState(uint64_t guid) {
        shownCasts_.forget(guid);
        unitCastStates_.erase(guid);
        unitCastEnds_.erase(guid);
        castLocks_.erase(guid);
    }
    /// 0x00734fd0: a unit other than the player gone from the world - its
    /// cast state dropped, then UNIT_SPELLCAST_STOP for the cast it showed
    /// and UNIT_SPELLCAST_CHANNEL_STOP for its channel field, to the tokens
    /// that still name it (target and focus were let go before it).
    void unitLeftWorld(uint64_t guid);
    /// 0x0071ab20: whether the unit's cast reports itself as one the player
    /// cannot interrupt - the bit 0x007262e0 left on the unit, while the
    /// player knows an interrupt at all.
    [[nodiscard]] bool castNotInterruptible(uint64_t guid) const;
    /// 0x00524bf0: the new target's cast (else its channel) judged again.
    void reevaluateTargetCastLock(uint64_t guid);
    /// The player's spells changed: 0x0053ca70 builds its masks afresh.
    void markInterruptMasksDirty() { interruptMasksDirty_ = true; }
    [[nodiscard]] const UnitCastEnd* getUnitCastEnd(uint64_t guid) const {
        auto it = unitCastEnds_.find(guid);
        return it != unitCastEnds_.end() ? &it->second : nullptr;
    }

    // Aura cache mutation (formerly accessed via friend)
    void clearUnitAurasCache() { unitAurasCache_.clear(); }
    std::unordered_map<uint64_t, std::vector<AuraSlot>>& unitAurasCacheRef() { return unitAurasCache_; }
    /// Copy a unit's auras into the by-guid list the party frames read.
    void mirrorAurasByGuid(uint64_t guid, const std::vector<AuraSlot>& auras);
    void removeUnitAuraCache(uint64_t guid) { unitAurasCache_.erase(guid); }
    /// Hand the spell visual system every aura it should be showing again -
    /// the player's and every unit's still in view - after it was reset.
    void replayAuraStateKits();
    /// The player's aura vision (PLAYER_FIELD_BYTES2's high byte) as it now
    /// is: where a bit changed, each unit's aura asking for it has its state
    /// kit shown or taken away again (0x006d7030 -> 0x00727a70).
    void onPlayerAuraVision(uint8_t vision);
    /// A unit's UNIT_FIELD_CHARMEDBY changed from `oldCharmer` (0x00728d60):
    /// charmed by the player now, its client-triggered auras start their
    /// timers (0x00728880); charmed by the player before, they stop.
    void onUnitCharmedByChanged(uint64_t unit, uint64_t oldCharmer);
    /// The unit gone: its client-triggered timers with it (0x0080dfe0).
    void removeClientTriggers(uint64_t unit) { clientTriggers_.remove(unit, 0); }
    /// The display another unit is drawn as while the player carries an
    /// aura 233 (CHANGE_MODEL_FOR_ALL_HUMANOIDS, +0x9d4), 0 for its own.
    [[nodiscard]] uint32_t humanoidMorphDisplay(uint64_t unit) const {
        const auto it = humanoidShown_.find(unit);
        return it != humanoidShown_.end() ? it->second.display : 0u;
    }

    // Known spells mutation (formerly accessed via friend)
    void addKnownSpell(uint32_t spellId) {
        knownSpells_.insert(spellId);
        noteLearnOrder(spellId);
        interruptMasksDirty_ = true;
        noteBookLearned(spellId);
    }
    /// Where a known spell stands in the order it was learned - the order
    /// the client's spell list keeps (0x00542030 appends) - for a spell this
    /// has not seen learned, after all the others.
    [[nodiscard]] uint64_t learnOrder(uint32_t spellId) const {
        const auto it = learnOrder_.find(spellId);
        return it != learnOrder_.end() ? it->second : UINT64_MAX;
    }
    void noteLearnOrder(uint32_t spellId) { learnOrder_.try_emplace(spellId, nextLearnOrder_++); }
    [[nodiscard]] bool hasKnownSpell(uint32_t spellId) const { return knownSpells_.count(spellId) > 0; }
    /// 0x007260e0 || 0x00726160: the spell known, or one SkillLineAbility
    /// supersedes it with, followed down the chain.
    [[nodiscard]] bool knowsSpellOrSuccessor(uint32_t spellId) const;

    // Target aura mutation (formerly accessed via friend)
    void clearTargetAuras() { for (auto& slot : targetAuras_) slot = AuraSlot{}; }

    // Player aura mutation (formerly accessed via friend)
    void resetPlayerAuras(size_t capacity) { playerAuras_.clear(); playerAuras_.resize(capacity); }
    AuraSlot& getPlayerAuraSlotRef(size_t slot) { return playerAuras_[slot]; }
    std::vector<AuraSlot>& getPlayerAurasMut() { return playerAuras_; }

    // Target cast helpers
    [[nodiscard]] bool isTargetCasting() const;
    [[nodiscard]] uint32_t getTargetCastSpellId() const;
    [[nodiscard]] float getTargetCastProgress() const;
    [[nodiscard]] float getTargetCastTimeRemaining() const;
    [[nodiscard]] bool isTargetCastInterruptible() const;

    // Talents
    [[nodiscard]] uint8_t getActiveTalentSpec() const { return activeTalentSpec_; }
    /// The realm's own count of this player's specs, not a guess from whether
    /// the second list happens to have anything in it: a second spec that is
    /// paid for and still empty is a spec the player has. Before WotLK there is
    /// no such count on the wire, and every character has the one spec.
    [[nodiscard]] uint8_t getTalentGroupCount() const;
    [[nodiscard]] uint8_t getUnspentTalentPoints() const { return unspentTalentPoints_[activeTalentSpec_]; }
    [[nodiscard]] uint8_t getUnspentTalentPoints(uint8_t spec) const { return spec < 2 ? unspentTalentPoints_[spec] : 0; }
    [[nodiscard]] const std::unordered_map<uint32_t, uint8_t>& getLearnedTalents() const { return learnedTalents_[activeTalentSpec_]; }
    [[nodiscard]] const std::unordered_map<uint32_t, uint8_t>& getLearnedTalents(uint8_t spec) const {
        static std::unordered_map<uint32_t, uint8_t> empty;
        return spec < 2 ? learnedTalents_[spec] : empty;
    }

    static constexpr uint8_t MAX_GLYPH_SLOTS = 6;
    [[nodiscard]] const std::array<uint16_t, MAX_GLYPH_SLOTS>& getGlyphs() const { return learnedGlyphs_[activeTalentSpec_]; }
    [[nodiscard]] const std::array<uint16_t, MAX_GLYPH_SLOTS>& getGlyphs(uint8_t spec) const {
        static std::array<uint16_t, MAX_GLYPH_SLOTS> empty{};
        return spec < 2 ? learnedGlyphs_[spec] : empty;
    }
    [[nodiscard]] uint8_t getTalentRank(uint32_t talentId) const {
        return getTalentRank(activeTalentSpec_, talentId);
    }
    /// The rank of a talent in one named spec's list. A talent function asked
    /// about group 2 has to ask this: the lists are per spec, and the
    /// no-argument form reads whichever one the player happens to be on.
    [[nodiscard]] uint8_t getTalentRank(uint8_t spec, uint32_t talentId) const {
        if (spec >= 2) return 0;
        auto it = learnedTalents_[spec].find(talentId);
        return (it != learnedTalents_[spec].end()) ? it->second : 0;
    }
    void learnTalent(uint32_t talentId, uint32_t requestedRank);
    // ---- The pet's talents (SMSG_TALENTS_INFO type 1, 0x005c98a0) ----
    [[nodiscard]] uint8_t getPetTalentRank(uint32_t talentId) const {
        auto it = petTalents_.find(talentId);
        return it != petTalents_.end() ? it->second : 0;
    }
    [[nodiscard]] const std::unordered_map<uint32_t, uint8_t>& getPetTalents() const { return petTalents_; }
    [[nodiscard]] uint32_t getPetUnspentTalentPoints() const { return petUnspentTalents_; }
    [[nodiscard]] bool hasPetTalents() const { return petTalentsKnown_; }
    /// The pet's tree (0x005c64d0): the TalentTab row whose PetTalentMask holds
    /// the bit of the pet's family's PetTalentType; none for a family of -1.
    [[nodiscard]] const TalentTabEntry* getPetTalentTab() const;
    /// CMSG_PET_LEARN_TALENT: the pet, the talent and the rank, from zero.
    void learnPetTalent(uint32_t talentId, uint32_t requestedRank);
    /// CMSG_LEARN_PREVIEW_TALENTS_PET (0x005c6a10's pet branch): the pet, a
    /// count, and each talent with the rank it is to have, from zero.
    void learnPreviewPetTalents(const std::vector<std::pair<uint32_t, uint32_t>>& talentRanks);
    /// The previewed talents learned in one request, each at the rank it is
    /// to have (counted from one), in the order the trees list them.
    void learnPreviewTalents(const std::vector<std::pair<uint32_t, uint32_t>>& talentRanks);
    void switchTalentSpec(uint8_t newSpec);

    // Talent DBC access
    [[nodiscard]] const TalentEntry* getTalentEntry(uint32_t talentId) const {
        auto it = talentCache_.find(talentId);
        return (it != talentCache_.end()) ? &it->second : nullptr;
    }
    [[nodiscard]] const TalentTabEntry* getTalentTabEntry(uint32_t tabId) const {
        auto it = talentTabCache_.find(tabId);
        return (it != talentTabCache_.end()) ? &it->second : nullptr;
    }
    [[nodiscard]] const std::unordered_map<uint32_t, TalentEntry>& getAllTalents() const { return talentCache_; }
    [[nodiscard]] const std::unordered_map<uint32_t, TalentTabEntry>& getAllTalentTabs() const { return talentTabCache_; }

    /// Drops what was read out of Talent.dbc and TalentTab.dbc.
    ///
    /// Called when the active expansion changes, for the same reason as
    /// MovementHandler::resetTaxiDbcCache: GameHandler cleared copies of its
    /// own and the readers come here.
    void resetTalentDbcCache() {
        talentCache_.clear();
        talentTabCache_.clear();
        talentDbcLoaded_ = false;
    }
    void loadTalentDbc();
    void syncPreWotlkTalentsFromKnownSpells();

    // Auras
    [[nodiscard]] const std::vector<AuraSlot>& getPlayerAuras() const { return playerAuras_; }
    /// The target's; the player's own where the player is the target.
    [[nodiscard]] const std::vector<AuraSlot>& getTargetAuras() const;
    /// 0x00727e70's bit for `auraType`: an aura of the unit's with an effect
    /// of the type on.
    [[nodiscard]] bool unitHasAuraType(uint64_t guid, uint32_t auraType) const;
    /// 0x00722d80: the unit channels (UNIT_CHANNEL_SPELL) a mana spell that
    /// costs it, without AttributesEx2 0x2000000.
    [[nodiscard]] bool channelCostsMana(const Unit& unit) const;
    /// 0x008017e0: whether `unit` has what `spellId` costs - health, runes,
    /// or the power as it is predicted (0x0071c2e0). A spell not known to
    /// the cache has nothing to be short of.
    [[nodiscard]] bool enoughPower(uint32_t spellId, const Unit& unit) const;
    /// 0x0080b5d0's caster aura tests for `caster` (the pet or vehicle a
    /// pet slot casts with): CasterAuraState and its Not on its
    /// UNIT_FIELD_AURASTATE, CasterAuraSpell carried and
    /// ExcludeCasterAuraSpell not - all let go where an aura 262 on it lets
    /// the spell (0x0072aaf0).
    [[nodiscard]] bool casterAurasLet(uint32_t spellId, uint64_t caster) const;
    /// 0x0080b5d0 for the player: whether the spell could be cast now -
    /// `item` the template it is used from, none for a spell's own.
    bool spellUsable(uint32_t spellId, const ItemQueryResponseData* item);
    /// 0x00807da0: an entry of the player's history - the spell's from the
    /// item `itemId` (0 none), or one of `category` - held for an event.
    [[nodiscard]] bool historyHeld(uint32_t spellId, uint32_t itemId, uint32_t category) const;
    /// 0x00809610: nothing where the unit (0: the target) is none the
    /// spell may be aimed at, else whether it is in the caster's reach.
    [[nodiscard]] std::optional<bool> reachAnswer(uint32_t spellId, uint64_t caster, uint64_t unit) const;
    /// 0x00801650 with no unit: the spell's reach from the caster.
    [[nodiscard]] std::optional<unit_target::Range> spellRange(uint32_t spellId, uint64_t caster) const;
    /// The range GetSpellInfo states (0x00540a30): none of a melee row's
    /// (0x007ff380), else spellRange's, a ranged row's minimum its own
    /// (0x007ff3c0, 0x007ff400).
    [[nodiscard]] std::optional<unit_target::Range> statedRange(uint32_t spellId, uint64_t caster) const;
    /// 0x00802c30 -> 0x00801650 at a unit: the reach from the caster, the
    /// friendly row where the caster may help the unit (0x007293d0), else by
    /// the spell (0x007fe1b0). Zero both for a spell with no row or no caster.
    [[nodiscard]] unit_target::Range spellReachAt(uint32_t spellId, uint64_t caster, uint64_t unit) const;
    /// The reach a spell's tooltip states (0x006238a0): none where
    /// Attributes 0x404 or AttributesEx3 0x40000000 keep it off; "melee"
    /// for a melee row (Flags 1) no Range modifier touches; else 0x007ff480
    /// from the player, hostile and friendly, a ranged row's minimum both
    /// replaced by 0x007ff400's.
    struct TooltipRange {
        bool shown = false;
        bool melee = false;
        unit_target::Range hostile;
        unit_target::Range friendly;
    };
    [[nodiscard]] TooltipRange tooltipRange(uint32_t spellId) const;
    /// What a spell's tooltip says it costs the player (0x006238a0): the
    /// cost (0x008012f0) and the cost each second (0x007ff100), neither yet
    /// over the power's divisor; a rune spell's SpellRuneCost row; the
    /// PowerDisplay row its power is named by.
    struct TooltipCost {
        int32_t powerType = 0;
        int32_t cost = 0;
        int32_t perSecond = 0;
        bool hasRuneRow = false;
        std::array<uint32_t, 3> runes{};
        uint32_t powerDisplayId = 0;
    };
    [[nodiscard]] TooltipCost tooltipCost(uint32_t spellId, uint64_t caster = 0) const;
    /// The tooltip's equipped-item line (0x006238a0): the names the spell's
    /// EquippedItemClass and subclass mask go by - ItemSubClassMask's for
    /// the exact pair, else each subclass's ItemSubClass name, ", " between
    /// - empty where it asks for none (Targets 0x10, no class or mask); and
    /// whether the player has one on (0x006de230).
    struct TooltipEquipped {
        std::string names;
        bool equipped = true;
    };
    [[nodiscard]] TooltipEquipped tooltipEquipped(uint32_t spellId) const;
    /// The tooltip's form line: the names of the forms Stances allows, ", "
    /// between (none with AttributesEx2 0x80000), and whether the player
    /// stands in one it allows - none counts under AttributesEx2 0x80000, and
    /// an aura 275 for the spell lets any form do.
    struct TooltipForms {
        std::string names;
        bool met = true;
    };
    [[nodiscard]] TooltipForms tooltipForms(uint32_t spellId, uint64_t caster = 0) const;
    /// The tooltip's reputation line: MinFactionId (0 none), the
    /// MinReputation rank, and whether the player's standing reaches it
    /// (0x005d05b0 against 0x00a2d2fc).
    struct TooltipReputation {
        uint32_t faction = 0;
        uint32_t rank = 0;
        bool met = true;
    };
    [[nodiscard]] TooltipReputation tooltipReputation(uint32_t spellId) const;
    /// 0x00800d60 for the player: the spell costs no reagents now.
    [[nodiscard]] bool tooltipNoReagents(uint32_t spellId) const;
    /// The item the running cast was cast from (SMSG_SPELL_START's caster
    /// where it is not the unit), 0 for none (0x00805fc0).
    [[nodiscard]] uint64_t currentCastItemGuid() const { return casting_ ? castItemGuid_ : 0; }
    /// The target object SMSG_SPELL_START named for the player's cast
    /// (+0xa70, 0x0072ab60), 0 without.
    [[nodiscard]] uint64_t currentCastTargetGuid() const { return casting_ ? castTargetGuid_ : 0; }
    /// A unit's, the player's own among them: every token that names the
    /// player is the player (0x0060abf0).
    [[nodiscard]] const std::vector<AuraSlot>* getUnitAuras(uint64_t guid) const;

    // Spell book tabs
    const std::vector<SpellBookTab>& getSpellBookTabs();

    // Talent wipe confirm dialog
    [[nodiscard]] bool showTalentWipeConfirmDialog() const { return talentWipePending_; }
    [[nodiscard]] uint32_t getTalentWipeCost() const { return talentWipeCost_; }
    /// The trainer offering the wipe. The confirmation closes itself when the
    /// player walks away from them.
    [[nodiscard]] uint64_t getTalentWipeNpcGuid() const { return talentWipeNpcGuid_; }
    void confirmTalentWipe();
    void cancelTalentWipe() { talentWipePending_ = false; }

    // Pet talent respec confirm
    [[nodiscard]] bool showPetUnlearnDialog() const { return petUnlearnPending_; }
    [[nodiscard]] uint32_t getPetUnlearnCost() const { return petUnlearnCost_; }
    void confirmPetUnlearn();
    void cancelPetUnlearn() { petUnlearnPending_ = false; }
    /// 0x0053be30: whether SMSG_SEND_UNLEARN_SPELLS named the spell.
    [[nodiscard]] bool inUnlearnList(uint32_t spellId) const {
        return std::find(unlearnSpells_.begin(), unlearnSpells_.end(), spellId) != unlearnSpells_.end();
    }

    // Item use

    // Equipment sets - canonical data owned by InventoryHandler;
    // GameHandler::getEquipmentSets() delegates to inventoryHandler_.

    // Pet spells
    void sendPetAction(uint32_t action, uint64_t targetGuid = 0);
    void togglePetSpellAutocast(uint32_t spellId, int state = -1);
    void renamePet(const std::string& newName);

    // Spell DBC accessors
    [[nodiscard]] const int32_t* getSpellEffectBasePoints(uint32_t spellId) const;
    [[nodiscard]] float getSpellDuration(uint32_t spellId) const;
    [[nodiscard]] const std::string& getSpellName(uint32_t spellId) const;
    [[nodiscard]] const std::string& getSpellRank(uint32_t spellId) const;
    [[nodiscard]] const std::string& getSpellDescription(uint32_t spellId) const;
    [[nodiscard]] std::string getEnchantName(uint32_t enchantId) const;
    [[nodiscard]] bool enchantSoulbinds(uint32_t enchantId) const;
    /// The gem item an enchantment came out of (SpellItemEnchantment.Src_ItemID).
    /// Zero when the enchantment is not a gem, or on a file with no such column.
    /// This is the only route from an enchantment sitting in an item's socket
    /// back to the gem that is in the socket - the item fields carry the
    /// enchantment id and nothing else.
    [[nodiscard]] uint32_t getEnchantGemItem(uint32_t enchantId) const;
    /// 0x00802850: the spell this one is in the current instance's difficulty
    /// (SpellDifficulty.dbc by its SpellDifficultyID), else itself.
    [[nodiscard]] uint32_t difficultySpell(uint32_t spellId) const;
    [[nodiscard]] uint8_t getSpellDispelType(uint32_t spellId) const;
    [[nodiscard]] bool isSpellInterruptible(uint32_t spellId) const;
    [[nodiscard]] bool isSpellPassive(uint32_t spellId) const;
    [[nodiscard]] uint32_t getSpellSchoolMask(uint32_t spellId) const;
    /// Spell.dbc Targets mask (SpellCastTargetFlags): 0x10 = TARGET_FLAG_ITEM.
    [[nodiscard]] uint32_t getSpellTargetFlags(uint32_t spellId) const;
    [[nodiscard]] uint32_t getSpellTargetAuraState(uint32_t spellId) const;
    /// Spell.dbc RangeIndex resolved via SpellRange.dbc, in yards. Melee ("Combat
    /// Range") is 5; self-only is 0; negative means SpellRange.dbc was unavailable.
    [[nodiscard]] float getSpellMaxRange(uint32_t spellId) const;
    /// Maps a superseded spell rank to the highest rank we actually know. Returns
    /// spellId unchanged when it is already known, or has no known same-name rank.
    [[nodiscard]] uint32_t resolveHighestKnownRank(uint32_t spellId) const;
    /// The skill's own name, by SkillLine.dbc id.
    [[nodiscard]] const std::string& getSkillLineName(uint32_t skillLineId) const;
    /// Its alternate verb, "" for a skill without one.
    [[nodiscard]] const std::string& getSkillLineVerb(uint32_t skillLineId) const;

    // Cast state
    void stopCasting();
    void resetCastState();
    void resetTalentState();
    // Full per-character reset (spells, cooldowns, auras, cast state, talents).
    // Called from GameHandler::selectCharacter so spell state doesn't bleed between characters.
    void resetAllState();
    void clearUnitCaches();

    // Aura duration
    void handleUpdateAuraDuration(uint8_t slot, uint32_t durationMs);

    // Skill DBC
    void loadSkillLineDbc();
    void extractSkillFields(const FlatFieldMap& fields);
    void extractExploredZoneFields(const FlatFieldMap& fields);

    // Update per-frame timers (call from GameHandler::update)
    void updateTimers(float dt);

    // Packet handlers dispatched from GameHandler's opcode table
    void handlePetSpells(network::Packet& packet);
    /// 0x005d6900's last step, after SMSG_PET_SPELLS set the pet.
    void petChangedWhileDead(uint64_t petBefore);
    void handleListStabledPets(network::Packet& packet);

    // Pet stable commands (called via GameHandler delegation)
    void requestStabledPetList();
    void stablePet();
    void unstablePet(uint32_t petNumber);
    void swapStablePet(uint32_t petNumber);

    // DBC cache loading (called from GameHandler during login)
    void loadSpellNameCache() const;
    void loadSkillLineAbilityDbc();

    /// Ask the server what the pet is called.
    ///
    /// The name a player gave a pet arrives only in answer to
    /// CMSG_PET_NAME_QUERY. Without it a pet wears its creature template's
    /// name - "Voidwalker" where the player wrote something else - which is
    /// what the pet frame, its nameplate and the pet bar's tooltip all show.
    ///
    /// The pet number in that request is a key the server echoes back and does
    /// not look anything up with: SendPetNameQuery finds the pet by guid. So
    /// this sends a number of its own making and uses it to match the reply to
    /// the pet it asked about, which is what the field would have been for.
    /// `petNumber`, when known, is the number the answer is kept under (the
    /// unit's UNIT_FIELD_PETNUMBER wins when the unit is in sight then).
    void requestPetName(uint64_t petGuid, uint32_t petNumber = 0);
    /// The pet name cache as 0x0067ea30 keeps it: by pet number, with the
    /// name's timestamp (record +0x58), which a unit's
    /// UNIT_FIELD_PET_NAME_TIMESTAMP (+0x118) must match for the name to hold.
    struct PetNameRecord {
        std::string name;
        uint32_t stamp = 0;
    };
    [[nodiscard]] const PetNameRecord* petNameByNumber(uint32_t number) const {
        const auto it = petNamesByNumber_.find(number);
        return it != petNamesByNumber_.end() ? &it->second : nullptr;
    }
    /// 0x0067a940: the record dropped, to be asked for again.
    void dropPetNameByNumber(uint32_t number) { petNamesByNumber_.erase(number); }
    /// A pet's own name as the realm told it, null before: its creature's is none of it
    /// (0x0072a000 asks UNIT_FIELD_PETNUMBER first). A unit with a pet number
    /// the cache holds by that number, at the unit's name timestamp, has it at
    /// once (00720000.c:7791-7806) - a pet made again with a new guid.
    [[nodiscard]] const std::string* ownPetName(uint64_t guid) const;
    /// 0x0072a000 for a unit with UNIT_FIELD_PETNUMBER (00720000.c:7791-7812):
    /// whether the getter goes by the pet name cache, and `name` set to the
    /// record at the unit's name timestamp - else the record dropped
    /// (0x0067a940), the realm asked (0x0067ea30 with 0x00728ca0) and `name`
    /// null, which the caller says as UNKNOWNOBJECT. False for a unit without
    /// a pet number (its creature's name).
    bool petNumberName(uint64_t guid, const std::string*& name);
    /// Its pet number gone back to 0: called by its creature's name again (T431).
    void forgetPetName(uint64_t guid) { petNames_.erase(guid); }
    /// The pets' names still without an answer, once more.
    void askPetNamesAgain();
    /// 0x007ff180 != 0: whether the spell takes time to cast for this unit -
    /// also what the combat log asks of a cast (the unit's +0x148).
    bool hasCastTime(uint32_t spellId, const Entity& player) const;
    /// 0x007ff180 itself: the spell's cast time for the unit, in ms -
    /// modifiers, casting speed and a ranged spell's half second included.
    int32_t castTimeMs(uint32_t spellId, const Entity& player) const;
    /// The same for the player (0 without one), what a tooltip states.
    [[nodiscard]] int32_t playerCastTimeMs(uint32_t spellId, uint64_t caster = 0) const;

    /// Give a hunter's pet up for good. The interface asks first - this is the
    /// other side of the ABANDON_PET dialog, whose accept called an unbound
    /// name and raised.
    /// The five values every UNIT_SPELLCAST_* event carries.
    ///
    /// castEventShown (cast_event_gate.hpp) for a spell's Spell.dbc row;
    /// false for a spell it does not have.
    bool castEventShownFor(uint32_t spellId, bool casterIsPlayer, bool channel);
    [[nodiscard]] std::vector<std::string> channelEventArgs(const std::string& unitId,
                                                            uint32_t spellId) const;
    /// 0x0060bf60's four: the token, the spell's name and rank, and the cast
    /// count - UnitCastingInfo's castID, which the cast bar holds every STOP,
    /// FAILED and INTERRUPTED against.
    [[nodiscard]] std::vector<std::string> spellcastArgs(const std::string& unitId, uint32_t spellId,
                                                         uint8_t castCount) const;
    /// 0x00806200 on one cast of the player's.
    void endOwnCast(uint8_t castCount, uint32_t spellId, uint8_t reason);

    void abandonPet();

    /// Buy the next stable slot from the stable master currently open.
    void buyStableSlot();
    /// For tests: the StableSlotPrices rows (slot id -> Cost).
    void setStableSlotPrices(std::unordered_map<uint32_t, uint32_t> prices) { stableSlotPrices_ = std::move(prices); }

    /// A cast the client refuses itself, shown as its failure is
    /// (0x00808200): the result's line on the error frame.
    void reportLocalCastFailure(uint32_t spellId, uint8_t result);
    /// 0x0080cce0 for a player in a vehicle seat (T486): the seat's
    /// VehicleSeat flags must hold the spell's kind - 0x2000 for a form that
    /// is no stance (aura 36), 0x1000 for a mount (aura 78), else 0x4000 -
    /// unless AttributesEx6 0x1000 or Attributes 0x1000000. True: refused
    /// (0xad, SPELL_FAILED_CANT_DO_THAT_RIGHT_NOW), nothing sent.
    bool vehicleSeatRefuses(uint32_t spellId);
    /// A cast the client refuses itself (0x00808200 with the cast object
    /// 0x0080cce0 made, its count taken then by 0x00805010): the line as
    /// showPlayerCastFailure gives it, then the cast's end event for the
    /// player under a count of its own (0x007fecc0) - UNIT_SPELLCAST_FAILED,
    /// _FAILED_QUIET for DONT_REPORT - and never the running cast's stop -
    /// and the cast freed (0x008054f0: the bars' state redrawn).
    void refuseOwnCast(uint32_t spellId, uint8_t result, const std::string& text, uint32_t miscArg = 0) const;
    /// Only that end (0x00808200's tail: 0x007fecc0, 0x008054f0), after its
    /// head 0x005da020: the trade skill repeat of the refused spell ends.
    /// `letGo` runs where 0x007fecc0 lets the cursor go of the refused cast
    /// it held, between the event and 0x008054f0.
    void raiseOwnRefusal(uint32_t spellId, uint8_t result, const std::function<void()>& letGo = {}) const;
    /// The character's line for the player's failed cast: its game error's
    /// (cast_failure::gameError), where the client's table gives it one
    /// (0x00808200 -> 0x005216f0 -> 0x00986d00). REAGENTS for -2 is
    /// ERR_INV_FULL's.
    void sayCastFailure(uint32_t spellId, uint8_t result, uint32_t miscArg = 0) const;
    /// UNIT_AURA for a unit, and what hangs on the player's.
    void announceAuras(uint64_t guid) const;
    /// The fizzle of a spell that failed, at a unit (0x004cff30).
    void playFizzle(uint32_t spellId, uint64_t unitGuid) const;
    /// Its sounds by school, read from Resistances.dbc where none were given.
    void setResistanceSounds(const ResistanceSounds& sounds) { resistanceSounds_ = sounds; }
    /// And a pet's (0x00805610): its cooldown and power lines speak too, in
    /// the player's voice.
    void sayPetCastFailure(uint32_t spellId, uint8_t result) const;
    /// The player's own refusal, as 0x00808200 shows it: on the error line
    /// with the character's line, unless it repeats the last one within
    /// three seconds (cast_failure::RepeatHold). Nothing for empty words.
    void showPlayerCastFailure(uint32_t spellId, uint8_t result, const std::string& text,
                               uint32_t miscArg = 0) const;
    /// A local refusal that names an item: shown now, or once the item cache
    /// has the item's name (0x00808200 -> 0x0067ca30/0x007fea80).
    void showNamedCastFailure(uint32_t spellId, uint8_t result, int powerType, uint32_t miscArg);

private:
    void sendPetNameQuery(uint32_t key, uint64_t petGuid);
    std::unordered_map<uint32_t, uint64_t> pendingPetNameQueries_;
    /// What the realm has told of pets' own names, by guid.
    std::unordered_map<uint64_t, std::string> petNames_;
    /// The same answers by pet number (0x0067ea30's cache).
    std::unordered_map<uint32_t, PetNameRecord> petNamesByNumber_;
    /// The pet number a pending question's answer is kept under, by guid.
    std::unordered_map<uint64_t, uint32_t> pendingPetNumbers_;
    /// Pet numbers the realm answered with no name, by the name timestamp the
    /// unit had when asked: the name getter does not ask again at every call.
    std::unordered_map<uint32_t, uint32_t> petNamesUnanswered_;
    uint32_t nextPetNameQueryKey_ = 1;

    // --- Packet handlers ---
    void handleInitialSpells(network::Packet& packet);
    void handleCastFailed(network::Packet& packet);
    void handleSpellStart(network::Packet& packet);
    void handleSpellGo(network::Packet& packet);
    /// SMSG_SPELL_UPDATE_CHAIN_TARGETS (0x00800470): a cast's targets
    /// changed while its chains run.
    void handleSpellUpdateChainTargets(network::Packet& packet);
    /// SMSG_NOTIFY_DEST_LOC_SPELL_CAST (0x00810050, 0x008022d0): a cast at a
    /// place played as SMSG_SPELL_GO plays one, unless its caster's count says
    /// this client has played it already.
    void handleNotifyDestLocSpellCast(network::Packet& packet);
    /// The caster's last count of casts at a place, held ten seconds
    /// (0x0080e100): from SMSG_SPELL_GO's target flag 0x40 byte and from
    /// SMSG_NOTIFY_DEST_LOC_SPELL_CAST.
    struct DestLocationCount {
        uint8_t counter = 0;
        int64_t expiresMs = 0;
    };
    std::unordered_map<uint64_t, DestLocationCount> destLocationCounts_;
    void rememberDestLocationCount(uint64_t caster, uint8_t counter);
    void handleSpellCooldown(network::Packet& packet);
    void handleCooldownEvent(network::Packet& packet);
    void handleResetRangedCombatTimer(network::Packet& packet);
    void handleAuraUpdate(network::Packet& packet, bool isAll);
    /// The player's auras that came or went, for the tracking spells among them.
    void noteTrackingAuras(const std::vector<uint32_t>& changed, const std::vector<AuraSlot>& auras);
    void handleLearnedSpell(network::Packet& packet);

    void handleCastResult(network::Packet& packet);
    void handleSpellFailedOther(network::Packet& packet);
    void handleClearCooldown(network::Packet& packet);
    void handleModifyCooldown(network::Packet& packet);
    void handlePlaySpellVisual(network::Packet& packet);
    void handleSpellModifier(network::Packet& packet, bool isFlat);
    void handleSpellDelayed(network::Packet& packet);
    void handleSpellLogMiss(network::Packet& packet);
    void handleSpellFailure(network::Packet& packet);
    void handleItemCooldown(network::Packet& packet);
    void handleDispelFailed(network::Packet& packet);
    void handleTotemCreated(network::Packet& packet);
    void handlePeriodicAuraLog(network::Packet& packet);
    void handleSpellEnergizeLog(network::Packet& packet);
    void handleExtraAuraInfo(network::Packet& packet, bool isInit);
    void handleSpellDispelLog(network::Packet& packet);
    void handleSpellStealLog(network::Packet& packet);
    void handleSpellBreakLog(network::Packet& packet);
    void logAuraChanges(uint64_t unit, const std::vector<AuraSlot>& before,
                        const std::vector<std::pair<uint8_t, AuraSlot>>& updates, uint64_t nowMs);
    void handleSpellChanceProcLog(network::Packet& packet);
    void handleSpellInstaKillLog(network::Packet& packet);
    void handleSpellLogExecute(network::Packet& packet);
    void handleClearExtraAuraInfo(network::Packet& packet);
    void handleItemEnchantTimeUpdate(network::Packet& packet);
    void handleResumeCastBar(network::Packet& packet);
    void handleChannelStart(network::Packet& packet);
    void handleChannelUpdate(network::Packet& packet);

    // --- Internal helpers ---

    // Resolve render-space position for a unit GUID (player or entity).
    bool resolveUnitPosition(uint64_t guid, glm::vec3& outPos);
    /// A wire point in the frame of the object `guid` names, put in the
    /// world (canonical) by its matrix; nullopt when the object is not known
    /// (0x0074b4c0).
    std::optional<glm::vec3> pointInObjectFrame(uint64_t guid, const glm::vec3& wirePoint);
    /// A SpellCastTargets point in the world, canonical: in the frame of
    /// `frameGuid`, or as it came where that is 0 or not known (0x009ab810).
    glm::vec3 targetPointInWorld(uint64_t frameGuid, float x, float y, float z);
    // Play the cast/precast visual effect at the caster's position.
    void triggerCastVisual(uint32_t spellId, uint64_t casterGuid, uint32_t castTimeMs = 0, uint8_t castCount = 0);
    /// 0x007fecc0 -> 0x0071bff0: the missile model the caster holds for this
    /// cast (SpellVisual Flags 0x20) goes.
    void dropHeldMissile(uint64_t casterGuid, uint8_t castCount);
    // Play the impact visual effect at the target's position.
    void triggerImpactVisual(uint32_t spellId, uint64_t targetGuid, uint64_t casterGuid);
    uint32_t withItemMissile(const SpellGoData& data, uint32_t visualId);
    // Send the spell's missiles, as the client does from SMSG_SPELL_GO.
    // Returns the hit targets whose impact now waits for a missile to land.
    /// flewToPlace: set when a missile flies to the cast's place.
    std::vector<uint64_t> launchSpellMissiles(const SpellGoData& data, uint32_t visualId,
                                              bool* flewToPlace = nullptr);

    // --- handleSpellLogExecute, per effect logged (extracted to reduce nesting) ---
    void logExecuteEntry(const SpellLogExecuteEntry& entry, uint64_t caster, uint32_t spellId);
    void logEffectPowerDrain(const SpellLogExecuteEntry& entry, uint64_t caster, uint32_t spellId,
                             bool isPlayerCaster);
    void logEffectCreateItem(const SpellLogExecuteEntry& entry, uint32_t spellId, uint64_t casterGuid);
    void logEffectInterruptCast(const SpellLogExecuteEntry& entry, uint64_t caster, uint32_t spellId,
                                bool isPlayerCaster);
    void logEffectFeedPet(const SpellLogExecuteEntry& entry, uint64_t casterGuid);
    void logEffectOpenLock(const SpellLogExecuteEntry& entry, uint64_t casterGuid, uint32_t spellId);
    void logEffectDismissPet(const SpellLogExecuteEntry& entry, uint64_t casterGuid);

    // Find the on-use spell for an item (trigger=0 Use or trigger=5 NoDelay).
    // CMSG_USE_ITEM requires a valid spellId or the server silently ignores it.
    void handleSupercededSpell(network::Packet& packet);
    void handleRemovedSpell(network::Packet& packet);
    void handleUnlearnSpells(network::Packet& packet);
    void handleTalentsInfo(network::Packet& packet);
    void handleAchievementEarned(network::Packet& packet);

public:
    /// The cast count of the running cast (UnitCastingInfo's castID).
    [[nodiscard]] uint8_t runningCastCount() const { return runningCastCount_; }
    /// 0x00806390: each of the player's pending casts begun by this item
    /// (the cast's item guid, Spell_C +0x8) is cancelled (0x00806200 with
    /// 0x1b) - an inventory refusal naming the item, the item gone.
    void cancelCastsOfItem(uint64_t itemGuid);
    /// 0x008063e0: each of the player's pending casts aimed at this unit
    /// (Spell_C +0x30) is cancelled through 0x00806200(cast, 1, 1, reason) -
    /// a unit's death (0x00729220) with 0x6d, TARGETS_DEAD.
    void cancelCastsAtTarget(uint64_t target, uint8_t reason);
    /// 0x00806440: each of the player's pending casts of this spell
    /// (Spell_C +0x20) is cancelled through 0x00806200(cast, 1, 1, 0x1b) -
    /// the auto-repeat stop (0x00807560) with the repeating spell.
    void cancelCastsOfSpell(uint32_t spellId);
    /// 0x00809ac0 -> 0x00806390(player guid): each pending cast the player
    /// began without an item (Spell_C +0x8 is the caster then, 0x0080cce0) is
    /// cancelled the same way, a trade skill repeat with it (0x005d9ff0) -
    /// on losing control (0x00520fe0), a far teleport (0x00401480) and the
    /// player's death (0x006dc0f0).
    void cancelOwnCasts();
    /// 0x0080ac90 for CMSG_USE_ITEM: the use is a pending cast of its count,
    /// spell and unit target, with the item it came from (Spell_C +0x8).
    void itemUseSent(uint8_t castCount, uint32_t spellId, uint64_t target, uint64_t item) {
        if (spellId != 0 && item != 0) sentCasts_[castCount] = SentCast{spellId, target, item};
    }
    /// 0x00806480 / 0x00806550: the player's pending casts whose Spell
    /// Attributes meet `attributeMask` are cancelled (0x00806200 with error
    /// 0x1b): CMSG_CANCEL_CAST for one with a cast time or on the next swing.
    /// 0x404 when the melee stops (0x006e1660), 0x2 when it starts
    /// (0x006e2610).
    void cancelPendingCasts(uint32_t attributeMask);
    /// The on-next-swing spell (Attributes 0x404) the player sent that has
    /// not yet gone off or failed: still in the client's pending list, so
    /// IsCurrentSpell answers for it (0x00805f30). 0 for none.
    [[nodiscard]] uint32_t pendingSwingSpellId() const { return pendingSwing_.spellId; }
    /// 0x007fec00 for a unit's cast that ended or failed: where it is the
    /// active mover's current cast, the aimed cast of that spell is let go
    /// (0x006fbe80).
    void castEnded(uint64_t caster, uint8_t castCount, uint32_t spellId);
    /// A unit's model has passed a release event ($CSL, $CSR, $CST, $BWR;
    /// 0x00732650): where it has missiles queued, they are let go on its next
    /// update (0x00715a50 marks +0xa30 0x80000000, 0x00734390 reads it).
    void modelReleaseEvent(uint64_t unit);
    /// 0x006e6b40 -> 0x007fe510: the active player's object made, its
    /// guid's low half starts the aimed shot's stamp count.
    void seedTrajectoryStamp(uint32_t guidLow) { trajectoryStampCount_ = guidLow; }
    /// CMSG_UPDATE_PROJECTILE_POSITION (0x00703640), point in wire
    /// coordinates.
    void sendProjectilePosition(uint64_t casterGuid, uint32_t spellId, uint8_t castCount, const glm::vec3& point);
private:
    std::vector<uint32_t> unlearnSpells_;  ///< SMSG_SEND_UNLEARN_SPELLS (DAT_00be8e94)
    /// The next-swing cast sent and not yet resolved (an entry of 0x00af5254).
    struct PendingSwing {
        uint32_t spellId = 0;
        uint8_t castCount = 0;
    };
    PendingSwing pendingSwing_;
    /// The pending swing set or gone; the events 0x00805330 and 0x008054f0
    /// end with are every cast's (sayCurrentCastChanged).
    void setPendingSwing(const PendingSwing& swing);
    void forgetPendingSwing(uint32_t spellId) {
        if (pendingSwing_.spellId != 0 && pendingSwing_.spellId == spellId) setPendingSwing(PendingSwing{});
    }
    GameHandler& owner_;

    // --- Spell state ---
    std::unordered_set<uint32_t> knownSpells_;
    std::unordered_map<uint32_t, uint64_t> learnOrder_;
    uint64_t nextLearnOrder_ = 0;
    /// 0x00542030 / 0x0053fad0: what the book notes down. Stale when a spell
    /// was learned before Spell.dbc could be read; then worked out again
    /// from the book in the order it was learned.
    mutable spell_book::Records bookRecords_;
    mutable bool bookRecordsStale_ = false;
    /// The stance bar (0x00be8e2c), noted down with the book.
    mutable StanceBar stanceBar_;
    /// A spell learned, in `supersedes`' place where that is one; true when
    /// the stance bar changed (event 0x178).
    bool noteBookLearned(uint32_t spellId, uint32_t supersedes = 0);
    /// A spell forgotten, or (`replaced`) one another takes the place of,
    /// which keeps its button until then; true when the stance bar changed.
    bool noteBookRemoved(uint32_t spellId, bool replaced = false);
    /// 0x005aafd0: the action buttons of `oldSpell`, and those of the rank
    /// right below `newSpell` (same name, rank number one less), take
    /// `newSpell`.
    void rankUpActionButtons(uint32_t oldSpell, uint32_t newSpell);
    /// 0x005aab90: the action buttons of a forgotten spell are emptied.
    void clearActionButtonsOf(uint32_t spellId);
    void clearBookRecords();
    // Mutable: a refusal said from a const check takes its count too.
    mutable uint8_t castCount_ = 0;
    AttackStreak attackStreak_;  ///< 0x0080cce0's tutorial counter
    /// The cast count of the player's cast the server last started: the
    /// running cast a cancel ends (0x00806200).
    uint8_t runningCastCount_ = 0;

    struct GroundTarget {
        uint32_t spellId = 0;
        uint64_t caster = 0;  ///< a pet casting it itself; 0 the player
        uint32_t required = 0;
        glm::vec3 source{0.0f};
        std::optional<ground_target::Place> cursor;
        uint32_t objectEntry = 0;
        bool objectFixedFacing = false;
        float objectFacing = 0.0f;  // 0x00d3f4dc for effect 81, from 0
        uint8_t castCount = 0;      ///< taken as the cast was made (0x00805010(1))
        uint64_t itemGuid = 0;      ///< the item used, its record's +0x8; 0 a spell
        uint8_t itemBag = 0;
        uint8_t itemSlot = 0;
    };
    GroundTarget groundTarget_;
    /// The spell the cursor holds for a unit, its caster and what it still
    /// wants (0x00d3f4e4, 0x00d3f4e0).
    struct UnitTarget {
        uint32_t spellId = 0;
        uint64_t caster = 0;
        uint32_t required = 0;
        uint8_t castCount = 0;  ///< taken as the cast was made (0x00805010(1))
        uint64_t itemGuid = 0;  ///< the item used, its record's +0x8; 0 a spell
        uint8_t itemBag = 0;
        uint8_t itemSlot = 0;
        uint32_t itemId = 0;
    };
    UnitTarget unitTarget_;
    uint64_t castItemGuid_ = 0;
    uint64_t castTargetGuid_ = 0;
    spell_history::History petHistory_;
    spell_history::History playerHistory_;
    /// Item casts whose template was not cached at SPELL_GO, by item entry
    /// (0x006f6020): the spell, when it went and whether it is held.
    struct LateItemCooldown {
        uint32_t spellId = 0;
        int64_t start = 0;
        bool onHold = false;
    };
    std::unordered_map<uint32_t, LateItemCooldown> lateItemCooldowns_;
    /// The player's casts sent and not yet ended, by cast count: the spell
    /// and the unit it was aimed at (the pending cast's +0x30); for a use of
    /// an item, the item (+0x8).
    struct SentCast {
        uint32_t spellId = 0;
        uint64_t target = 0;
        uint64_t item = 0;
    };
    std::unordered_map<uint8_t, SentCast> sentCasts_;
    /// The last failure 0x00808200 reported, held three seconds. Mutable:
    /// the const reach test reports through it.
    mutable cast_failure::RepeatHold failureHold_;
    mutable std::optional<ResistanceSounds> resistanceSounds_;
    // StableSlotPrices.dbc Cost by slot id, read on the first purchase.
    mutable std::optional<std::unordered_map<uint32_t, uint32_t>> stableSlotPrices_;
    [[nodiscard]] std::optional<uint32_t> stableSlotPrice(uint32_t slot) const;
    std::unordered_map<uint32_t, std::string> skillLineVerbs_;
    /// 0x00af5274: the casts whose missile still flies.
    spell_missiles::InFlightList missilesInFlight_;
    /// 0x0080e1b0: a cast whose spell has a missile Speed joins the list.
    void noteMissileInFlight(const SpellGoData& data);
    int64_t historyPruneAt_ = 0;  ///< 0x00d3f608: the next prune, on a spell go
    /// 0x00805d70: the global cooldown a cast begins in the caster's history
    /// - StartRecoveryTime through its modifiers, the usual 1.5 s hastened.
    void noteGlobalCooldown(uint32_t spellId, uint64_t caster, spell_history::History& history);
    /// 0x007fef60: CategoryRecoveryTime as the history takes it - for the
    /// player (not `pet`) scaled by the main hand's speed for a category
    /// flagged 0x1, and the ranged attack time added for Attributes 0x2
    /// without AttributesEx2 0x20000; through the Cooldown modifiers (op 11)
    /// unless AttributesEx6 0x80000000.
    int32_t categoryCooldown(uint32_t spellId, bool pet) const;
    /// 0x0053bac0: the player's history changed - ACTIONBAR_UPDATE_COOLDOWN
    /// (0x005a7cc0), UPDATE_SHAPESHIFT_COOLDOWN for a character with forms,
    /// then SPELL_UPDATE_COOLDOWN.
    void playerCooldownsChanged();
    /// That, plus the display leg every cooldown write ends with: whosever
    /// history moved decides which bar redraws its swirls - 0x005d6f10 fires
    /// BAG_UPDATE_COOLDOWN for the player's, 0x005d3090 PET_BAR_UPDATE_COOLDOWN
    /// for the pet's. The client fires one or the other, never both. With
    /// `rescan`, the usability rescan 0x0053cf10 between the two, as
    /// 0x00802ba0 / 0x00802bf0 run it for SMSG_COOLDOWN_EVENT,
    /// SMSG_CLEAR_COOLDOWN and SMSG_MODIFY_COOLDOWN.
    void cooldownHistoryChanged(bool forPet, bool rescan = false);
    /// SpellCategory.dbc's Flags (0x00ad478c), 0 for none.
    uint32_t spellCategoryFlags(uint32_t category) const;
    mutable std::unordered_map<uint32_t, uint32_t> spellCategoryFlags_;
    mutable bool spellCategoriesLoaded_ = false;
    /// A cooldown through the spell's Cooldown modifiers (op 11).
    int32_t moddedCooldown(uint32_t spellId, int32_t ms) const;
    /// 0x0080bc80 for a spell and a unit: whether it fills some of
    /// `required`, and what is left. A unit out of the spell's reach is
    /// refused, said when `say` (0x00803850).
    struct UnitTake {
        bool taken = false;
        uint32_t required = 0;
        uint64_t unit = 0;  ///< the unit taken: the one asked, or its target (0x007ffc40)
        bool outOfReach = false;  ///< one it fills, refused by the reach (0x00803850)
    };
    UnitTake takeUnit(uint32_t spellId, uint64_t caster, uint64_t unitGuid, uint32_t required, bool say) const;
    /// 0x0072aaf0: whether the unit - the one that made it, up its creators -
    /// carries an aura letting the spell go without its aura state or out of
    /// combat (aura 262 matching the spell's class mask, 0x007283a0).
    bool auraLetsSpell(uint64_t unit, uint32_t spellId) const;
    /// The cursor holds the spell for a unit (0x0080cce0).
    void armUnitTarget(uint32_t spellId, uint64_t caster, uint32_t required);
    /// The held cast put down (0x00806200 -> 0x007fecc0): `quiet` says its
    /// UNIT_SPELLCAST_FAILED_QUIET (reason 0x1b); a failure that already said
    /// its own event lets the cursor go without it. True when one was held.
    bool putDownHeldCast(bool quiet);
    /// The held cast goes out with the count it was made with: the counter
    /// is set back one when nothing took a count since (0x0080ac90 sends the
    /// held cast's own +0x24).
    void reuseHeldCastCount(uint8_t count);
    /// An aimed trajectory cast (0x0080ac90 -> 0x00809f80): a spell whose
    /// SpellMissile row has Flags bit 1. NotAimed for any other; Refused
    /// where the caster is not the active mover or nothing could be worked
    /// out; Built with the cast in `out`.
    ///
    /// Parked: an instant cast whose visual has a missile and a cast kit with
    /// an animation is not sent yet (0x00809f80 returns 0): its cast kit
    /// plays, its missile is held, and the cast waits (0x00d3f4e8) to be
    /// sent when that missile is let go (0x0080de60).
    enum class TrajectoryCast { NotAimed, Refused, Built, Parked };
    TrajectoryCast buildTrajectoryCast(uint32_t spellId, uint64_t caster, uint64_t target, network::Packet& out);
    /// 0x006fcd60 for the spell, from the caster as it is now: the row,
    /// the aim, where the shot lands and how long it flies, and the mover's
    /// movement. NotAimed for a spell with no aimed SpellMissile row,
    /// NoMover where the caster is not the active mover.
    struct AimedShot {
        missile_trajectory::MissileRow row;
        uint32_t spellMissileId = 0;
        missile_trajectory::Aim aim;
        missile_trajectory::Flight flight;
        MovementInfo wire;
    };
    enum class AimSolve { NotAimed, NoMover, Solved };
    AimSolve solveAimedShot(uint32_t spellId, uint64_t caster, AimedShot& out);
    /// 0x006fcd60 with a SpellMissile row in hand: `exact` takes the middle
    /// of each spread with no jitter (the aim preview's param_10), and
    /// `path` keeps the points the preview draws through.
    AimSolve solveShot(uint32_t spellId, const missile_trajectory::MissileRow& row, uint64_t caster,
                       AimedShot& out, bool exact, std::vector<glm::vec3>* path);
    /// The active mover's aim preview (0x006fe9b0, 0x006fda20): how strongly
    /// it shows, which spell's path, that path solved; handed to the
    /// renderer, which draws it (0x006fdfb0).
    void tickAimPreview();
    /// The steering mouse aims the vehicle moved (T668; 0x005fba60,
    /// 0x006023d0 -> 0x005fbe70, 0x00756f00).
    void tickVehicleMouseAim();
    vehicle_aim_arc::Visibility aimPreviewShown_;
    uint32_t aimPreviewRow_ = 0;        ///< the mover's Vehicle.dbc row taken (0x006fe9b0)
    uint64_t aimPreviewMover_ = 0;      ///< DAT_00ca0aa8
    uint32_t aimPreviewSinceMs_ = 0;    ///< DAT_00ca0abc, when the row was taken
    uint32_t aimPreviewLast_ = 0;       ///< DAT_00ca0ab0, the spell whose path was shown last
    bool aimPreviewDrawn_ = false;
    /// The mover's missiles waiting to be let go (Unit_C +0x9ec, queued by
    /// 0x00800dd0) for an aimed cast: let go when the cast kit's animation
    /// is over or two seconds after they were queued (0x00734390), when the
    /// shot is worked out and sent (0x0072df00 -> 0x006fd6b0, or for a parked
    /// cast 0x0080de60) and the missile launched on it.
    struct AimedRelease {
        uint64_t caster = 0;
        uint8_t castCount = 0;
        uint32_t spellId = 0;
        uint64_t target = 0;
        int32_t anim = -1;        ///< the cast kit's AnimID
        uint32_t queuedMs = 0;    ///< +0x9e8
        bool parked = false;      ///< the cast itself waits too (0x00d3f4e8)
        bool animSeen = false;    ///< the kit's animation has been seen playing
        bool releaseEvent = false; ///< +0xa30 0x80000000: its model passed a release event
    };
    std::optional<AimedRelease> aimedRelease_;
    /// A parked cast being sent at its release: its cast count, so the cast
    /// is built with it and not parked again (+0x139 set).
    std::optional<uint8_t> releasingCastCount_;
    /// The shot a released parked cast was sent with, and its figures as
    /// stamped, for its missile.
    std::optional<AimedShot> releasedShot_;
    missile_trajectory::Stamped releasedStamp_;
    /// Whether the spell's visual has a missile and a cast kit with an
    /// animation, without visual Flags 0x4 (0x006fe7e0, 0x00809f80): `anim`
    /// the kit's AnimID.
    bool castKitHoldsMissile(uint32_t spellId, int32_t& anim);
    /// 0x00800dd0 for an aimed cast: its cast kit on the caster.
    void playAimedCastKit(uint32_t spellId, uint64_t caster);
    /// The missile of an aimed cast launched on the shot sent (0x0072e240,
    /// 0x007022d0), the cast marked aimed so SMSG_SPELL_GO launches none.
    void launchAimedMissile(uint32_t spellId, uint64_t caster, uint8_t castCount, const AimedShot& shot,
                            const missile_trajectory::Stamped& sent);
    /// 0x00734390, each frame: the held missiles let go when due.
    void tickAimedRelease();
    /// 0x0072df00 for the held aimed cast.
    void releaseAimedMissiles();
    /// Whether the spell's SpellMissile row has Flags bit 1.
    bool spellIsAimed(uint32_t spellId);
    /// The targets a spell needs (0x0080c790), its SpellMissile row asked.
    uint32_t requiredTargetsOf(uint32_t targetFlags, uint32_t implicitTargetA0, uint32_t spellMissileId) const;
    std::optional<missile_trajectory::MissileRow> missileRow(uint32_t spellMissileId) const;
    std::function<std::optional<missile_trajectory::MissileRow>(uint32_t)> missileRowSource_;
    /// 0x006fe7e0, each frame: once the aimed cast's time has passed since it
    /// was sent, 0x006fd6b0.
    void tickAimedCast();
    /// 0x006fd6b0: the shot worked out again and sent with
    /// CMSG_UPDATE_MISSILE_TRAJECTORY; where the cast is still the mover's,
    /// it is marked aimed and its missile launched on the new arc. True when
    /// that missile was launched.
    bool updateMissileTrajectory();
    /// Whether an aimed cast's packet carries the unit's movement
    /// (0x0071f060 -> 0x0071ef20): the active mover's, no spline carrying it.
    bool movementGoesWith(uint64_t unit);
    /// The aimed cast the active mover has going (+0xf68..+0xf78).
    missile_trajectory::AimState aimState_;
    /// 0x00d3f4ec.
    uint32_t trajectoryStampCount_ = 0;
    /// The active mover's current cast as SMSG_SPELL_START set it (+0xa5c,
    /// +0xa60), which 0x00805180 finds the cast object by.
    struct MoverCast {
        uint64_t caster = 0;
        uint8_t castCount = 0;
        uint32_t spellId = 0;
    };
    std::optional<MoverCast> moverCast_;
    /// The casts whose missile the client launched itself (+0x139): SMSG_SPELL_GO
    /// launches none for them (0x0080e1b0).
    std::vector<MoverCast> aimedCasts_;
    /// CMSG_PET_CAST_SPELL at a unit or at none (0x0080ac90).
    void sendPetCast(uint32_t spellId, uint64_t caster, uint64_t target);
    /// CMSG_CAST_SPELL from the player at a unit, at none, or at an item
    /// (0x0080ac90), or at the trade window's untraded slot.
    void sendPlayerCast(uint32_t spellId, uint64_t target, uint64_t item = 0, bool atTradeSlot = false);
    /// 0x0080c790: the weapon in hand the player's spell with Attributes
    /// 0x200 puts its temporary enchantment on, 0 for none.
    uint64_t enchantWeapon(uint32_t spellId) const;
    /// The spell END_BOUND_TRADEABLE 'spellenchant' asks about (0xbd08e0),
    /// and whether the cast running now is the one that answered it.
    uint32_t boundTradeableSpell_ = 0;
    bool boundTradeableConfirmed_ = false;
    /// The player's cast or a pet's, by the caster.
    void sendCastBy(uint32_t spellId, uint64_t caster, uint64_t target);
    /// 0x0080c790 -> 0x0080cce0: the unit the spell goes at, or the cursor
    /// held for one, or the refusal - the player's spells and a pet's alike.
    void castAtUnits(uint32_t spellId, uint64_t caster, uint64_t targetGuid);
    /// 0x0080cce0's checks of the player before the units: the totems, tools
    /// and reagents carried (0x008091d0, unless the item cast with carries
    /// flag 0x10000000), the unit asked held to the reach (0x00809610), then
    /// 0x00739650. False, said, where the cast is refused.
    bool castChecksPass(uint32_t spellId, uint64_t targetGuid, uint64_t itemGuid = 0);
    /// The sound of a cast that passed its checks (0x0080cce0).
    void playCastActivateSound(uint32_t spellId, uint64_t itemGuid);
    /// What 0x00739650 asks of the player for the spell (cast_check::Caster).
    cast_check::Caster casterState(uint32_t spellId, const Entity& player);
    /// 0x008012f0: the spell's power cost to the player.
    int32_t powerCost(uint32_t spellId, const Entity& player, int depth) const;
    /// SMSG_SPELL_START / SMSG_SPELL_GO's cast flag 0x800: the caster's power.
    void castPowerSaid(uint64_t casterUnit, uint32_t spellId, uint32_t power, bool go);
    /// 0x00812410's SupercededBySpell for the player's race and class, 0 for none.
    uint32_t supersededBy(uint32_t spellId) const;
    void loadAreaGroups() const;
    /// ChrClasses SpellClassSet for the player's class (0x00d397b4).
    uint32_t classSpellFamily() const;
    /// 0x008091d0 for the player: the spell's totems, tools and reagents.
    bool toolsCarried(uint32_t spellId, const Entity& player) const;
    /// What 0x008091d0 raises when one is missing: TOTEMS (0x83) with the
    /// totem's item, TOTEM_CATEGORY (0x82) with the category, REAGENTS (100)
    /// with the reagent's item; 0 when all are carried.
    uint8_t toolsMissing(uint32_t spellId, const Entity& player, uint32_t& arg) const;
    /// 0x006de230: an item of the spell's EquippedItemClass and subclass
    /// mask on in one of `slots` (bit per equipment slot) - not in a hand
    /// disarmed, nor broken.
    const ItemQueryResponseData* equippedMatch(uint32_t spellId, const Entity& player,
                                               uint32_t slots) const;
    /// 0x00800d60: no reagents for this spell now.
    bool reagentsFree(uint32_t spellId, const Entity& player) const;
    /// 0x008093d0 for the player: the weapon it wants, and its ammunition.
    bool weaponCarried(uint32_t spellId, const Entity& player) const;
    /// What 0x008093d0 raises when it is not: EQUIPPED_ITEM_CLASS (0x1d),
    /// _MAINHAND (0x1e) or _OFFHAND (0x1f) with the class and subclass mask,
    /// NO_AMMO (0x34) with the ammunition type; 0 when it is.
    uint8_t weaponMissing(uint32_t spellId, const Entity& player, uint32_t& arg, uint32_t& arg2) const;
    /// 0x007ff480 from the caster to the unit (none: a place), at the
    /// friendly row or the hostile.
    unit_target::Range spellReach(uint32_t spellId, const Entity& caster, const Entity* unit, bool friendly) const;
    /// 0x005ee5b0: whether the player's runes pay the spell - one of
    /// PowerType 5 with a SpellRuneCost row, at the cost percentage the
    /// school's power cost modifier and multiplier and the cost modifiers
    /// (op 14) make of 100 - and, where they do not, when they will
    /// (0x005ee7e0).
    struct RuneCost {
        bool paid = true;
        int64_t readyAt = 0;
    };
    RuneCost runeCost(uint32_t spellId) const;
    /// SpellRuneCost.dbc: blood, unholy, frost by row.
    mutable std::unordered_map<uint32_t, std::array<uint32_t, 3>> runeCostRows_;
    mutable bool runeCostRowsLoaded_ = false;
    const std::array<uint32_t, 3>* runeCostRow(uint32_t id) const;
    mutable bool castTimesLoaded_ = false;
    mutable std::unordered_map<uint32_t, std::array<int32_t, 3>> castTimes_;  ///< SpellCastTimes: base, per level, minimum
    mutable bool supersedeLoaded_ = false;
    mutable std::unordered_multimap<uint32_t, std::array<uint32_t, 3>> supersedes_;  ///< spell: race mask, class mask, next
    mutable bool areaGroupsLoaded_ = false;
    mutable std::unordered_map<uint32_t, std::array<uint32_t, 7>> areaGroups_;  ///< six areas, then the next group
    /// ChrClasses SpellClassSet for the player's class (0x008007a0), and
    /// the class it was read for.
    mutable uint32_t classSpellFamily_ = 0;
    mutable uint8_t classSpellFamilyFor_ = 0xFF;
    /// Send the cast at the destination the targeting gathered.
    void castAtLocation(uint32_t spellId, const ground_target::Place& place, uint64_t caster);
    /// Send the held item use at the destination the targeting gathered.
    void useItemAtLocation(uint32_t spellId, const ground_target::Place& place, uint8_t bag, uint8_t slot,
                           uint64_t itemGuid);
    /// 0x0080c790: arms the cursor for a spell that wants a place; false
    /// where it wants none.
    bool armGroundTarget(uint32_t spellId, uint64_t caster);
    /// What SendCast does once the cast is out (0x0080ac90).
    void castSent(uint32_t spellId, uint64_t caster, uint64_t target = 0);
    /// 0x00803500: SPELL_FAILED_NOTHING_TO_DISPEL / _STEAL for a removal
    /// with nothing to remove on its units; 0 when the cast may go.
    [[nodiscard]] uint8_t removalRefusal(uint32_t spellId, uint64_t target) const;
    bool casting_ = false;
    bool castIsChannel_ = false;
    uint32_t currentCastSpellId_ = 0;
    float castTimeRemaining_ = 0.0f;
    float castTimeTotal_ = 0.0f;

    // Repeat-craft queue. Mutable because a refused cast ends it
    // (0x00808200 -> 0x005da020) and the refusal is reported from the
    // const target checks.
    mutable uint32_t craftQueueSpellId_ = 0;
    mutable int craftQueueRemaining_ = 0;

    // Crafting window
    bool craftingWindowOpen_ = false;
    uint32_t closedTradeSkillRebuilds_ = 0;
    uint32_t craftingSkillLine_ = 0;
    uint32_t craftingSpellId_ = 0;
    std::optional<CraftingLink> craftingLink_;
    void showCraftingWindow(uint32_t skillLine, uint32_t spellId, std::optional<CraftingLink> link);
    void endCraftRepeat();
    std::unordered_set<uint32_t> linkableSkillLines_;   ///< SkillLine's CanLink (+0x1c)

    // SpellFocusObject.dbc names, loaded lazily
    std::unordered_map<uint32_t, std::string> spellFocusNames_;
    bool spellFocusDbcLoaded_ = false;
    std::unordered_map<uint32_t, std::string> spellMechanicNames_;
    bool spellMechanicDbcLoaded_ = false;

    // TotemCategory.dbc names, loaded lazily
    std::unordered_map<uint32_t, std::string> totemCategoryNames_;
    bool totemCategoryDbcLoaded_ = false;

    uint32_t lastGroundCastSpellId_ = 0;
    /// When auto-attack was last toggled, for the Ability Toggle guard: a
    /// second press inside a short window is an accident rather than a
    /// decision. See the SPELL_ID_ATTACK branch in castSpell.
    std::chrono::steady_clock::time_point autoAttackToggledAt_{};

    // Per-unit cast state
    std::unordered_map<uint64_t, UnitCastState> unitCastStates_;
    ShownCasts shownCasts_;  ///< every unit's, the player's too
    /// What the client keeps on a unit for 0x007262e0: the not-interruptible
    /// bit (+0xa34 0x8) and the immunities SMSG_SPELL_START's cast flag
    /// 0x4000000 last gave it (+0xa64 schools, +0xa68 mechanics).
    struct CastLock {
        bool lock = false;
        uint32_t schoolImmunity = 0;
        uint32_t mechanicImmunity = 0;
    };
    std::unordered_map<uint64_t, CastLock> castLocks_;
    /// 0x0053ca70's masks of the player's spells, built when they change.
    mutable cast_interrupt::Masks interruptMasks_;
    mutable bool interruptMasksDirty_ = true;
    const cast_interrupt::Masks& interruptMasks() const;
    /// 0x007262e0 on the unit for one of its casts; nullopt for a spell
    /// Spell.dbc lacks (the client then does not call it).
    std::optional<cast_interrupt::Outcome> evaluateCastLock(uint64_t guid, uint32_t spellId);
    /// Whether the client judges a cast on this unit when it begins: the
    /// target, the focus, and - with `arenaToo` - an arena opponent
    /// (0x0072ab60, 0x0072ad20; 0x0072ac50 and 0x0072ae00 leave them out).
    [[nodiscard]] bool castLockWatched(uint64_t guid, bool arenaToo) const;
    /// The unit's current cast's spell, else its channel's; 0 for none.
    [[nodiscard]] uint32_t unitCastOrChannelSpell(uint64_t guid) const;
    /// 0x0072f5d0's tail: after an aura update on the unit, a cast a silence
    /// prevents is judged again and a change raised.
    void reevaluateCastLockAfterAuras(uint64_t guid, bool aurasChanged);
    std::unordered_map<uint64_t, UnitCastEnd> unitCastEnds_;
    void noteUnitCastEnd(uint64_t guid, bool channelZeroed) {
        auto& e = unitCastEnds_[guid];
        e.serial += 1;
        e.channelZeroed = channelZeroed;
    }

    // Talents (dual-spec support)
    uint8_t activeTalentSpec_ = 0;
    /// How many specs the realm says this player has, from the same packet as
    /// the two lists beside it. Zero until that packet arrives - which is what
    /// the reference's own state does, and the reason a spec button is not
    /// drawn before the talents are.
    uint8_t talentGroupCount_ = 0;
    uint8_t unspentTalentPoints_[2] = {0, 0};
    std::unordered_map<uint32_t, uint8_t> petTalents_;  ///< ranks from one
    uint32_t petUnspentTalents_ = 0;
    bool petTalentsKnown_ = false;
    mutable std::unordered_map<uint32_t, int32_t> petTalentTypes_;  ///< CreatureFamily -> PetTalentType
    /// SpellDifficulty.dbc: DifficultySpellID[4] by row id (difficultySpell).
    mutable std::unordered_map<uint32_t, std::array<uint32_t, 4>> spellDifficulties_;
    mutable bool spellDifficultyLoaded_ = false;
    std::unordered_map<uint32_t, uint8_t> learnedTalents_[2];
    std::array<std::array<uint16_t, MAX_GLYPH_SLOTS>, 2> learnedGlyphs_{};
    std::unordered_map<uint32_t, TalentEntry> talentCache_;
    std::unordered_map<uint32_t, TalentTabEntry> talentTabCache_;
    bool talentDbcLoaded_ = false;

    // Auras
    std::vector<AuraSlot> playerAuras_;
    std::vector<AuraSlot> targetAuras_;
    std::unordered_map<uint64_t, std::vector<AuraSlot>> unitAurasCache_;
    /// The player's aura vision last seen, none before the first.
    std::optional<uint8_t> auraVisionSeen_;
    /// Aura 48's timers on the units the player controls (0x0080df10).
    ClientTriggerTimers clientTriggers_;
    /// Aura 233 on the player (0x006d73b0): the creature entry every other
    /// humanoid is drawn as, and its flags (EffectMiscValueB; 1 for enemy
    /// players alone).
    uint32_t humanoidMorphEntry_ = 0;
    uint32_t humanoidMorphFlags_ = 0;
    /// Each unit's entry and display chosen for it (+0x9d0, +0x9d4).
    struct HumanoidShown {
        uint32_t entry = 0;
        uint32_t display = 0;
    };
    std::unordered_map<uint64_t, HumanoidShown> humanoidShown_;
    /// 0x0072e270 for every unit, once a frame.
    void updateHumanoidMorphs();
    /// 0x00718b70 is the player, or the unit is the player: whose aura 48
    /// the client runs itself (0x00724820, 0x0071e930).
    bool clientTriggersRunOn(uint64_t unit) const;
    /// 0x00724820 / 0x00728880: a timer for each of the spell's aura 48
    /// effects on the unit.
    void startClientTriggers(uint64_t unit, uint32_t spellId);

    // Spell book tabs
    std::vector<SpellBookTab> spellBookTabs_;
    size_t lastSpellCount_ = 0;
    bool spellBookTabsDirty_ = true;

    // Talent wipe confirm dialog
    bool talentWipePending_ = false;
    uint64_t talentWipeNpcGuid_ = 0;
    uint32_t talentWipeCost_ = 0;

    // Pet talent respec confirm dialog
    bool petUnlearnPending_ = false;
    uint32_t petUnlearnCost_ = 0;
};

} // namespace game
} // namespace wowee
