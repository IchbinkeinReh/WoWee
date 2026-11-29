#pragma once

#include "game/nearest_target_cycle.hpp"
#include "game/melee_landing.hpp"
#include "game/auto_attack.hpp"
#include "game/threat_table.hpp"
#include "game/tutorials.hpp"

#include "game/world_packets.hpp"
#include "game/xp_gain_line.hpp"
#include "game/opcode_table.hpp"
#include "game/spell_defines.hpp"
#include "network/packet.hpp"
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wowee {
namespace game {

class GameHandler;
class Entity;

class CombatHandler {
public:
    using PacketHandler = std::function<void(network::Packet&)>;
    using DispatchTable = std::unordered_map<LogicalOpcode, PacketHandler>;

    explicit CombatHandler(GameHandler& owner);

    void registerOpcodes(DispatchTable& table);

    // --- Public API (delegated from GameHandler) ---
    /// False where the player may not start one now (0x0072bdb0).
    bool startAutoAttack(uint64_t targetGuid);
    void stopAutoAttack();
    [[nodiscard]] bool isAutoAttacking() const { return attack_.attacking(); }
    [[nodiscard]] bool isInCombat() const { return attack_.attacking() || !hostileAttackers_.empty(); }
    [[nodiscard]] bool isInCombatWith(uint64_t guid) const {
        return guid != 0 && (attack_.target == guid || hostileAttackers_.count(guid) > 0);
    }
    [[nodiscard]] uint64_t getAutoAttackTargetGuid() const { return attack_.target; }
    /// Another unit's melee target (CGUnit_C +0xa20): set by its
    /// SMSG_ATTACKSTART (0x00754ff0), cleared by its SMSG_ATTACKSTOP
    /// (0x00756770); 0 for none.
    [[nodiscard]] uint64_t getUnitMeleeTarget(uint64_t guid) const {
        auto it = unitMeleeTargets_.find(guid);
        return it != unitMeleeTargets_.end() ? it->second : 0;
    }
    [[nodiscard]] uint64_t getLastMeleeSwingMs() const { return lastMeleeSwingMs_; }

    // Floating combat text
    [[nodiscard]] const std::vector<CombatTextEntry>& getCombatText() const { return combatText_; }
    /// How many hits that did the player damage have come in (a melee or
    /// spell hit, a tick, a fall or lava) - counted whatever the combat text
    /// filters show. The screen's damage flash goes by this, not by the
    /// health falling: a buff running out or a piece of gear taken off lowers
    /// the maximum and the health with it, and that is no hit.
    [[nodiscard]] uint32_t playerDamageHits() const { return playerDamageHits_; }
    /// A melee blow settled (0x00755a60): its text over its victim and
    /// UNIT_COMBAT; and landed (0x00755e40), settled first: the victim's blood.
    void settleMeleeBlow(const melee_landing::Blow& blow);
    void bleedFromMeleeBlow(const melee_landing::Blow& blow);
    /// Whether text of what `src` did to `dst` is for the player: its own or
    /// its units' (0x007190a0), or done to it.
    [[nodiscard]] bool combatTextOurs(uint64_t src, uint64_t dst) const;
    void updateCombatText(float deltaTime);

    // Combat log (persistent rolling history)
    [[nodiscard]] const std::deque<CombatLogEntry>& getCombatLog() const { return combatLog_; }
    void clearCombatLog() { combatLog_.clear(); }

    // Threat
    [[nodiscard]] const ThreatTable* getThreatTable(uint64_t unit) const;
    /// How one stands on a unit's list, and how near it is to being the victim.
    struct ThreatSituation {
        ThreatTable::Standing standing;
        float scaledPercent = 0.0f;
    };
    [[nodiscard]] ThreatSituation threatSituation(uint64_t victim, uint64_t unit) const;
    /// One's status over every list it is on (0x0052a1a0).
    [[nodiscard]] uint8_t threatStatus(uint64_t victim) const;
    /// The unit events queued since the last frame (0x00614760).
    void raiseUnitEvents();

    // Hostile attacker tracking
    [[nodiscard]] bool isHostileAttacker(uint64_t guid) const { return hostileAttackers_.count(guid) > 0; }
    void clearHostileAttackers() { hostileAttackers_.clear(); }

    // Forced faction reactions
    [[nodiscard]] const std::unordered_map<uint32_t, uint8_t>& getForcedReactions() const { return forcedReactions_; }

    // Combat text creation (used by other handlers, e.g. spell handler for periodic damage)
    /// A line of world text over `unit` (0x007e6030), of `kind`; with
    /// `replace`, the unit's earlier line of that kind goes first (0x007e5100).
    void addWorldText(uint64_t unit, uint8_t kind, const std::string& text, bool replace = false,
                      uint32_t rank = 0);
    /// The spell-mechanic floaters an aura landing or refreshed raises over
    /// its unit (0x0074db80 -> 0x0074da70).
    void addMechanicFloaters(uint64_t unit, uint64_t caster, uint32_t spellId);
    /// The interrupted floater (0x007523d0: SpellMechanic 26).
    void addInterruptFloater(uint64_t unit, uint64_t caster, uint32_t spellId);
    /// `spellFlag`: 0x00722340's input flag, the line is a spell's whatever
    /// its spell (floaterIsSwing).
    void addCombatText(CombatTextEntry::Type type, int32_t amount, uint32_t spellId,
                       bool isPlayerSource, uint8_t powerType = 0,
                       uint64_t srcGuid = 0, uint64_t dstGuid = 0, bool spellFlag = false, bool periodic = false);

    // Spellsteal dedup (used by aura update handler)
    bool shouldLogSpellstealAura(uint64_t casterGuid, uint64_t victimGuid, uint32_t spellId);

    // Called from GameHandler::update() each frame
    void updateAutoAttack();
    /// The player object gone with the old world: its attack with it
    /// (+0xa20, 0x00c9eaa8 at 0x006e45d0).
    void forgetAttack();

    // --- Targeting ---
    /// False for creature corpses that are neither lootable nor skinnable -
    /// those cannot be selected. Living units, players and non-units are always selectable.
    [[nodiscard]] bool isSelectableUnit(uint64_t guid) const;
    void setTarget(uint64_t guid);
    /// What "target this unit" does (0x00524bf0): while a spell waits for a
    /// unit (0x007fd620) the unit is offered to it (0x0080bc80) and the
    /// target stays; else it becomes the target. False when offered.
    bool targetUnit(uint64_t guid);
    void clearTarget();
    /// 0x00524350: the unit is no longer the target, the last target, the
    /// last enemy or friend, nor the focus.
    void forgetUnit(uint64_t guid);
    /// A unit leaving view (CGUnit_C's end, 0x00735xxx): forgotten unless it
    /// is one of the group not in a duel with the player.
    void unitLeavesView(uint64_t guid);
    /// SMSG_BREAK_TARGET (0x00526530 case 0x152): forgotten as a unit
    /// leaving view is, without the threat clear.
    void breakTarget(uint64_t guid);
    /// Leaving the world (0x00528c30): the target and the focus let go unless
    /// they are the player or of the group (0x00512a30), and the last target,
    /// last enemy and last friend forgotten whatever they were.
    void leaveWorld();
    [[nodiscard]] std::shared_ptr<Entity> getTarget() const;
    void setFocus(uint64_t guid);
    void clearFocus();
    [[nodiscard]] std::shared_ptr<Entity> getFocus() const;
    void setMouseoverGuid(uint64_t guid);
    void targetLastTarget();
    void targetEnemy(bool reverse);
    void targetFriend(bool reverse);

    /// The four narrower cycles WoW binds keys to, and which answered nothing.
    ///
    /// Same walk as the two above with a tighter test: only players, or only
    /// the people in your group. Bindings.xml gives each of them a key by
    /// default, so each was a key that did nothing at all.
    void targetNearestEnemyPlayer(bool reverse);
    void targetNearestFriendPlayer(bool reverse);
    void targetNearestPartyMember(bool reverse);
    void targetNearestRaidMember(bool reverse);
    /// The nearest unit, whatever it is (0x00518e40 mode 0 lets all pass).
    void targetNearest(bool reverse);

    /// Back to the last hostile, or the last friendly, target.
    ///
    /// TargetLastTarget remembers one target whatever it was; these remember one
    /// of each, which is what makes them useful - a healer's last friendly
    /// target survives half a fight's worth of tab-targeting.
    void targetLastEnemy();
    void targetLastFriend();
    void tabTarget(float playerX, float playerY, float playerZ);
    void assistTarget();

    // --- PvP ---
    void togglePvp();
    /// SetPVP's request (0x005168b0): CMSG_TOGGLE_PVP carrying the state.
    void setPvpState(uint8_t state);

    // --- Death / Resurrection ---
    void releaseSpirit();
    /// 0x00727860: a prevent-resurrection aura refuses (said on screen).
    bool resurrectionRefused();
    [[nodiscard]] float getCorpseReclaimDelaySec() const;
    void reclaimCorpse();
    void useSelfRes();
    void activateSpiritHealer(uint64_t npcGuid);
    void acceptResurrect();
    void declineResurrect();

    // --- XP ---
    static uint32_t killXp(uint32_t playerLevel, uint32_t victimLevel);
    void handleXpGain(network::Packet& packet);

    // State management (for resets, entity cleanup)
    void resetAllCombatState();
    void removeHostileAttacker(uint64_t guid);
    void clearCombatText();
    void removeCombatTextForGuid(uint64_t guid);

    /// 0x00755020: the unit becomes the target where the player has none -
    /// at a swing at the player (0x00756800 case 0x14a) and at a cast begun
    /// at the player (SMSG_SPELL_START, 0x00806700).
    void autoTargetAttacker(uint64_t attackerGuid);

private:
    /// What can be cast now and could not before (0x0053cf10), said as combat text.
    void announceReactiveSpells();
    // Exhaustion.dbc, read once, for the experience line's rest-state forms.
    xp_gain_line::ExhaustionRow exhaustionRow(int id);
    std::unordered_map<int, xp_gain_line::ExhaustionRow> exhaustionRows_;
    bool exhaustionLoaded_ = false;

    // Last tab-target press (steady-clock ms); a pause restarts the cycle
    // from the nearest enemy instead of resuming a stale rotation.
    uint64_t lastTabTargetMs_ = 0;

    // One remembered target of each kind, for targetLastEnemy/Friend. Written
    // by setTarget from the unit taken (0x00524bf0, DAT_00bd07c0/07c8), so
    // they are the last enemy and friend picked - the current one among them.
    NearestTargetCycle nearestTargets_;
    uint64_t lastEnemyTargetGuid_ = 0;
    uint64_t lastFriendTargetGuid_ = 0;
    /// Whether a remembered target can be taken again (0x00525df0).
    [[nodiscard]] bool rememberedTargetReachable(uint64_t guid) const;

    /// The TargetNearest family's walk (0x00524fc0, nearest_target_cycle.hpp).
    void targetNext(NearestMode mode, bool reverse);
    /// 0x00518e40: whether a unit is one of a mode's targets.
    [[nodiscard]] bool nearestCandidate(NearestMode mode, uint64_t guid) const;

    /// Whether a guid is in the player's group.
    [[nodiscard]] bool isGroupMemberGuid(uint64_t guid) const;

    // --- Packet handlers ---
    void handleAttackStart(network::Packet& packet);
    void handleAttackStop(network::Packet& packet);
    void handleAttackerStateUpdate(network::Packet& packet);
    void handleSpellDamageLog(network::Packet& packet);
    void handleSpellHealLog(network::Packet& packet);
    void handleSetForcedReactions(network::Packet& packet);
    void handleHealthUpdate(network::Packet& packet);
    void handlePowerUpdate(network::Packet& packet);
    void handleUpdateComboPoints(network::Packet& packet);
    void handlePetUpdateComboPoints(network::Packet& packet);
    void handlePvpCredit(network::Packet& packet);
    void handleProcResist(network::Packet& packet);
    void handleSpellDamageShield(network::Packet& packet);
    void handleSpellOrDamageImmune(network::Packet& packet);
    void handleResistLog(network::Packet& packet);
    void handlePetTameFailure(network::Packet& packet);
    void handlePetActionFeedback(network::Packet& packet);
    void handlePetCastFailed(network::Packet& packet);
    void handlePetBroken(network::Packet& packet);
    void handlePetLearnedSpell(network::Packet& packet);
    void handlePetUnlearnedSpell(network::Packet& packet);
    void handlePetMode(network::Packet& packet);
    void handleResurrectFailed(network::Packet& packet);

    /// CMSG_ATTACKSTOP (0x007559e0), where there is an attack to stop.
    void sendAttackStop();

    GameHandler& owner_;

    // --- Combat state ---
    AutoAttack attack_;
    SwingRefusal swingRefusal_;
    AttackStopCounter attackStops_;  ///< 0x006e1660's tutorial counter
    std::unordered_set<uint64_t> hostileAttackers_;
    std::unordered_map<uint64_t, uint64_t> unitMeleeTargets_;
    std::vector<CombatTextEntry> combatText_;
    uint32_t playerDamageHits_ = 0;
    static constexpr size_t MAX_COMBAT_LOG = 500;
    std::deque<CombatLogEntry> combatLog_;

    struct RecentSpellstealLogEntry {
        uint64_t casterGuid = 0;
        uint64_t victimGuid = 0;
        uint32_t spellId = 0;
        std::chrono::steady_clock::time_point timestamp{};
    };
    static constexpr size_t MAX_RECENT_SPELLSTEAL_LOGS = 32;
    std::deque<RecentSpellstealLogEntry> recentSpellstealLogs_;

    uint64_t lastMeleeSwingMs_ = 0;

    /// The threat lists of the units in the world, by unit.
    std::unordered_map<uint64_t, ThreatTable> threatTables_;
    void applyThreatChanges(uint64_t unit, const ThreatTable::Changes& c);
    void clearThreat(uint64_t unit);
    /// 0x00719220 for the player's status on `unit` moving to `now`.
    void raiseThreatFloater(uint64_t unit, int before, int now);
    std::vector<std::pair<uint64_t, std::string>> unitEvents_;
    /// 0x007190a0: whose a line is.
    [[nodiscard]] int floaterSourceOf(uint64_t src, bool isPlayerSource) const;
    void addMechanicFloater(uint64_t unit, uint64_t caster, uint32_t spellAttrEx6, uint32_t mechanicId);
    /// Whether an aggro warning applies at all where the player is - the same
    /// question IsThreatWarningEnabled answers for the indicator, asked from
    /// C++ so the sound and the picture agree about when they are wanted.
    [[nodiscard]] bool threatWarningWanted() const;
    void queueUnitEvent(const char* event, uint64_t guid);

    // Forced faction reactions
    std::unordered_map<uint32_t, uint8_t> forcedReactions_;
};

} // namespace game
} // namespace wowee
