#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wowee::pipeline { class AssetManager; }

namespace wowee::game {

/// The skill-point purchase the client still carries from before trainers
/// sold ranks: points bought into a skill one rank at a time and sent off
/// together (AddSkillUp, RemoveSkillUp, AcceptSkillUps, CancelSkillUps,
/// GetAdjustedSkillPoints), and a tier bought outright (BuySkillTier).
///
/// What a rank costs comes from SkillCostsData.dbc through the skill's
/// SkillLine.SkillCostsID and its SkillRaceClassInfo cost column; a tier's from
/// SkillTiers.dbc. The points spent are the player's PLAYER_CHARACTER_POINTS2.
/// Every pending rank is held per skill (+0x10 of the client's skill entry)
/// with their total.
class SkillUps {
public:
    /// One SkillRaceClassInfo.dbc row.
    struct RaceClassInfo {
        uint32_t skillId = 0;
        uint32_t raceMask = 0;
        uint32_t classMask = 0;
        uint32_t flags = 0;       ///< +0x10: 0x4/0x8 a tier for sale, 0x20 may be unlearned, 0x400 rank held at 1
        uint32_t minLevel = 0;    ///< +0x14
        uint32_t tierId = 0;      ///< +0x18, SkillTiers.dbc
        uint32_t costIndex = 0;   ///< +0x1c, the SkillCostsData column
    };

    /// Reads the four tables once; harmless to call again.
    void load(pipeline::AssetManager* assets);
    bool loaded() const { return loaded_; }

    /// The row for this race and class: the first whose masks are empty or hold
    /// them.
    const RaceClassInfo* raceClassInfo(uint32_t skillId, uint8_t race, uint8_t classId) const;
    /// Whether a skill of the player's is on the skills tab: its race and class
    /// have a row for it, without flag 2, and it has flag 1, a rank, or flag 4
    /// and the player the row's level.
    [[nodiscard]] static bool listed(const RaceClassInfo* info, uint32_t rank, uint32_t level) {
        if (!info || (info->flags & 2u) != 0) return false;
        return (info->flags & 1u) != 0 || rank != 0 || ((info->flags & 4u) != 0 && info->minLevel <= level);
    }
    [[nodiscard]] bool hasRaceClassInfo() const { return !raceClass_.empty(); }
    bool hasSkillLine(uint32_t skillId) const { return skillCostsId_.count(skillId) != 0; }
    /// One SkillLineAbility.dbc row: its skill (+4) and the masks at +0xc..+0x18.
    struct Ability {
        uint32_t skillId = 0;
        uint32_t raceMask = 0;
        uint32_t classMask = 0;
        uint32_t raceMaskNot = 0;   ///< nonzero: raceMask is read inverted
        uint32_t classMaskNot = 0;  ///< nonzero: classMask is read inverted
    };
    /// The skill line a spell belongs to for this race and class - the first
    /// SkillLineAbility row of the spell whose skill the race and class have
    /// and whose own masks hold them. 0 for none.
    uint32_t abilitySkillLine(uint32_t spellId, uint8_t race, uint8_t classId) const;
    /// For tests: rows as load() would read them.
    void addRaceClassInfo(const RaceClassInfo& info) { raceClass_.push_back(info); }
    void addAbility(uint32_t spellId, const Ability& ability) { abilities_.emplace(spellId, ability); }
    /// What raising the skill to `rank` costs: the cost column of the rank'th
    /// row of the skill's SkillCostsData, 0 past the last or with none.
    uint32_t rankCost(const RaceClassInfo& info, int32_t rank) const;
    /// What the tier after `tier` costs, 0 with none.
    uint32_t tierCost(const RaceClassInfo& info, uint32_t tier) const;

    uint32_t pending(uint32_t skillId) const;
    uint32_t pendingCost() const { return total_; }

    /// AddSkillUp: one more rank while the skill is below its maximum and the
    /// points cover it. True when it was added.
    bool add(uint32_t skillId, const RaceClassInfo* info, uint32_t value, uint32_t max,
             uint32_t points);
    /// RemoveSkillUp: one rank fewer, giving its cost back.
    bool remove(uint32_t skillId, const RaceClassInfo* info, uint32_t value);
    /// AcceptSkillUps: with points spent, the skills and their ranks to send,
    /// and all of them forgotten; with none, nothing.
    std::vector<std::pair<uint32_t, uint32_t>> accept();
    /// CancelSkillUps: every pending rank dropped.
    void cancel();

private:
    bool loaded_ = false;
    std::vector<RaceClassInfo> raceClass_;
    std::multimap<uint32_t, Ability> abilities_;   ///< by spell, in file order
    std::unordered_map<uint32_t, uint32_t> skillCostsId_;  ///< SkillLine id -> SkillCostsID
    std::unordered_map<uint32_t, std::vector<std::array<uint32_t, 3>>> costs_;
    std::unordered_map<uint32_t, std::array<uint32_t, 16>> tierCosts_;
    std::map<uint32_t, uint32_t> pending_;
    uint32_t total_ = 0;
};

}  // namespace wowee::game
