#pragma once

#include <fstream>

/// What fills the combat log: the builders the log packets call,
/// each deciding as the client does whether the event is
/// logged and with which suffix, and the world the log asks about units and
/// names.
///
/// The guids, names and flags are worked out when an entry is made. A name
/// the caches do not have is asked for, and the entry waits for it -
/// combat_log::Log holds every later entry behind it until it comes.

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "game/combat_log.hpp"

namespace wowee::game {

class GameHandler;
struct AttackerStateUpdateData;
struct SpellGoData;

class CombatLogFeed final : public combat_log::UnitWorld {
public:
    explicit CombatLogFeed(GameHandler& owner);

    combat_log::Log& log() { return log_; }
    const combat_log::Log& log() const { return log_; }

    /// When a character enters the world.
    void enterWorld();

    /// LoggingCombat: turned on or off where `enable` says, the file opened to
    /// add to as it is turned on - off again where it cannot be. Whether it is
    /// on.
    bool loggingCombat(std::optional<bool> enable);
    /// Off, and the file closed, as the client leaves the world.
    void closeLogFile();

    /// The arguments an entry is announced and answered with.
    [[nodiscard]] std::vector<combat_log::Arg> argsOf(const combat_log::Entry& entry) const;

    /// SMSG_SEND_ALL_COMBAT_LOG's replay: the builders date what they log
    /// this far back while it is set (the delay each handler is handed).
    void setReplayDelay(uint32_t ms) { replayDelay_ = ms; }

    // The builders, by the client's function.
    void swing(const AttackerStateUpdateData& d);
    void environmental(uint64_t victim, uint32_t type, int32_t damage,
                       int32_t absorbed, int32_t resisted);
    void spellMissed(uint64_t src, uint64_t dst, uint32_t spellId, uint32_t missInfo,
                     bool damageShield, bool periodic);
    void spellDamage(uint64_t src, uint64_t dst, uint32_t spellId, int32_t damage, int32_t overkill,
                     uint32_t school, int32_t absorbed, int32_t resisted, int32_t blocked,
                     uint32_t hitFlags, bool periodic);
    void damageSplit(uint64_t src, uint64_t dst, uint32_t spellId, int32_t damage, int32_t overkill,
                     uint32_t school, int32_t absorbed, int32_t resisted, int32_t blocked,
                     uint32_t hitFlags);
    void spellHeal(uint64_t src, uint64_t dst, uint32_t spellId, int32_t heal, int32_t overheal,
                   int32_t absorbed, bool critical, bool periodic);
    void spellEnergize(uint64_t src, uint64_t dst, uint32_t spellId, uint32_t powerType,
                       int32_t amount, bool periodic);
    void spellDrain(uint64_t src, uint64_t dst, uint32_t spellId, uint32_t powerType,
                    uint32_t amount, float multiplier, bool periodic);
    void instakill(uint64_t src, uint64_t dst, uint32_t spellId);
    void summon(uint64_t src, uint64_t dst, uint32_t spellId);
    void resurrect(uint64_t src, uint64_t dst, uint32_t spellId);
    void interrupt(uint64_t src, uint64_t dst, uint32_t spellId, uint32_t interrupted);
    void extraAttacks(uint64_t src, uint64_t dst, uint32_t spellId, int32_t count);
    void durabilityDamage(uint64_t src, uint64_t dst, uint32_t spellId, uint32_t itemId);
    void durabilityDamageAll(uint64_t src, uint64_t dst, uint32_t spellId);
    void aura(uint64_t unit, uint64_t caster, uint32_t spellId, bool debuff, bool applied);
    void auraDose(uint64_t unit, uint64_t caster, uint32_t spellId, uint32_t before, uint32_t after,
                  bool debuff);
    void auraRefresh(uint64_t unit, uint64_t caster, uint32_t spellId, bool debuff);
    void dispel(uint64_t src, uint64_t dst, uint32_t spellId, uint32_t auraSpell, bool debuff,
                bool stolen);
    void auraBroken(uint64_t src, uint64_t dst, uint32_t breakerSpell, uint32_t auraSpell,
                    bool debuff);
    void damageShield(uint64_t src, uint64_t dst, uint32_t spellId, int32_t damage, int32_t overkill,
                      uint32_t school);
    void unitDied(uint64_t unit);
    void buildingDamage(uint64_t src, uint64_t building, uint32_t spellId, int32_t amount);
    void buildingHeal(uint64_t src, uint64_t building, uint32_t spellId, int32_t amount);
    void castStart(uint64_t caster, uint32_t spellId, uint32_t castFlags);
    /// SPELL_CAST_SUCCESS, and the cast's misses where no missile carries them
    /// (a missile's are written as it lands).
    void castGo(const SpellGoData& go);
    void castFailed(uint32_t spellId, const std::string& text);
    void partyKill(uint64_t killer, uint64_t victim);
    void procResist(uint64_t src, uint64_t dst, uint32_t spellId);
    void dispelFailed(uint64_t src, uint64_t dst, uint32_t spellId,
                      const std::vector<uint32_t>& failed);
    void enchantment(uint64_t target, uint64_t caster, uint32_t itemId, uint32_t enchantId);

    /// AttributesEx3 0x02000000: a heal or a power gain the log calls periodic.
    [[nodiscard]] bool periodicByAttribute(uint32_t spellId) const;

    // The answers entries wait for.
    void playerNameAnswered(uint64_t guid, const std::string& name, const std::string& realm, bool found);
    void creatureAnswered(uint32_t entry, const std::string& name, bool found);
    void gameObjectAnswered(uint32_t entry, const std::string& name, bool found);
    /// By pet number, as the client waits on the pet name cache.
    void petNameAnswered(uint32_t petNumber, const std::string& name, bool found);
    void itemAnswered(uint32_t entry, const std::string& name, bool found);

    // combat_log::UnitWorld
    [[nodiscard]] uint64_t activePlayer() const override;
    [[nodiscard]] uint64_t target() const override;
    [[nodiscard]] uint64_t focus() const override;
    [[nodiscard]] bool inRaid() const override;
    [[nodiscard]] bool hasPartyMembers() const override;
    [[nodiscard]] bool partyMember(uint64_t guid) const override;
    [[nodiscard]] bool raidMember(uint64_t guid) const override;
    [[nodiscard]] uint32_t memberFlags(uint64_t guid, bool raid) const override;
    [[nodiscard]] uint32_t raidTarget(uint64_t guid) const override;
    [[nodiscard]] Object object(uint64_t guid) const override;
    [[nodiscard]] std::optional<int> reactionToPlayer(uint64_t unit) const override;

private:
    struct SpellRow;
    [[nodiscard]] std::optional<SpellRow> spell(uint32_t spellId) const;
    /// A spell's name and school, as the log's lines name it.
    [[nodiscard]] combat_log::SpellLookup spellLookup() const;
    /// The client's start: the entry, its sides and its spell.
    combat_log::Entry& create(combat_log::Event event, uint64_t src, uint64_t dst, const SpellRow* rec);
    void setSide(combat_log::Party& side, uint64_t guid);
    /// The name, or what to wait for.
    void nameOf(combat_log::Party& side);
    void itemNameOf(combat_log::Entry& entry, uint32_t itemId);
    void commit(uint32_t delayMs = 0);
    /// COMBAT_TEXT_UPDATE, for an entry being announced. The client raises it
    /// from its record builders rather than from the log, and always behind:
    /// the destination is the character.
    void noteCombatText(const combat_log::Entry& entry);
    [[nodiscard]] std::string unknownName() const;

    /// The entry's line in the file, after the local time, ended "\r\n".
    void writeLogLine(const combat_log::Entry& entry);

    GameHandler& owner_;
    combat_log::Log log_;
    bool loggingCombat_ = false;
    std::ofstream logFile_;       ///< Logs\WoWCombatLog.txt
    uint32_t replayDelay_ = 0;
    int64_t heldSince_ = -1;      ///< the entry a warning was logged for
};

}  // namespace wowee::game
