// Server packets through GameHandler's own dispatch. See game_replay.hpp.
#include <catch_amalgamated.hpp>

#include "game_replay.hpp"
#include "game/entity.hpp"
#include "game/game_utils.hpp"
#include "game/packed_time.hpp"
#include "game/world_packets.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using replay::Session;
using replay::UpdateObject;
using wowee::game::UF;

namespace {

std::shared_ptr<wowee::game::Unit> playerUnit(Session& s) {
    return std::dynamic_pointer_cast<wowee::game::Unit>(
        s.handler().getEntityManager().getEntity(Session::kPlayerGuid));
}

}  // namespace

TEST_CASE("the session speaks WotLK", "[replay]") {
    Session s;
    CHECK(wowee::game::isActiveExpansion("wotlk"));
    CHECK_FALSE(wowee::game::isPreWotlk());
}

TEST_CASE("the player's create block makes the player's unit", "[replay]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181},
                   {UF::UNIT_FIELD_MAXHEALTH, 181},
                   {UF::UNIT_FIELD_LEVEL, 9}});

    auto unit = playerUnit(s);
    REQUIRE(unit);
    CHECK(unit->getHealth() == 181);
    CHECK(unit->getMaxHealth() == 181);
    CHECK(unit->getLevel() == 9);
}

TEST_CASE("a values block changes only the fields it carries", "[replay]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181},
                   {UF::UNIT_FIELD_MAXHEALTH, 181},
                   {UF::UNIT_FIELD_LEVEL, 9}});
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_HEALTH, 65}}));

    auto unit = playerUnit(s);
    REQUIRE(unit);
    CHECK(unit->getHealth() == 65);
    CHECK(unit->getMaxHealth() == 181);
}

// AzerothCore's Player::SetRestState and RemoveRestState set and clear
// PLAYER_FLAGS_RESTING (0x20).
TEST_CASE("resting follows the resting player flag", "[replay]") {
    Session s;
    s.spawnPlayer({{UF::PLAYER_FLAGS, 0x20}});
    CHECK(s.handler().isPlayerResting());

    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FLAGS, 0}}));
    CHECK_FALSE(s.handler().isPlayerResting());
}

// Player::SendInitialPacketsBeforeAddToMap: the packed game time, the speed,
// and a zero added in 3.1.2.
TEST_CASE("the login time sets the game clock", "[replay]") {
    Session s;
    wowee::game::WowDate now;
    now.hour = 13;
    now.minute = 30;
    wowee::network::Packet p(wowee::game::wireOpcode(wowee::game::Opcode::SMSG_LOGIN_SETTIMESPEED));
    p.writeUInt32(wowee::game::packWowPackedTime(now));
    p.writeFloat(0.01666667f);
    p.writeUInt32(0);
    s.receive(p);

    CHECK(s.handler().getGameTime() == Catch::Approx(13.5f).margin(0.01f));
}

// AuraEffect::HandleFeignDeath sets UNIT_FLAG2_FEIGN_DEATH and
// UNIT_DYNFLAG_DEAD together, and removes them together.
TEST_CASE("Feign Death is not a death", "[replay]") {
    // Before the session: its teardown still fires events into the callback.
    std::vector<std::string> events;
    Session s;
    s.handler().setAddonEventCallback(
        [&events](const std::string& name, const std::vector<std::string>&) { events.push_back(name); });
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 300}, {UF::UNIT_FIELD_MAXHEALTH, 300}});

    s.receive(UpdateObject().values(Session::kPlayerGuid,
                                    {{UF::UNIT_FIELD_FLAGS_2, 0x1}, {UF::UNIT_DYNAMIC_FLAGS, 0x20}}));
    CHECK_FALSE(s.handler().isPlayerDead());

    s.receive(UpdateObject().values(Session::kPlayerGuid,
                                    {{UF::UNIT_FIELD_FLAGS_2, 0}, {UF::UNIT_DYNAMIC_FLAGS, 0}}));
    CHECK_FALSE(s.handler().isPlayerDead());
    CHECK(std::count(events.begin(), events.end(), "PLAYER_DEAD") == 0);
    CHECK(std::count(events.begin(), events.end(), "PLAYER_ALIVE") == 0);
}

TEST_CASE("the dead flag at zero health is still a death", "[replay]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 300}, {UF::UNIT_FIELD_MAXHEALTH, 300}});
    s.receive(UpdateObject().values(Session::kPlayerGuid,
                                    {{UF::UNIT_FIELD_HEALTH, 0}, {UF::UNIT_DYNAMIC_FLAGS, 0x20}}));
    CHECK(s.handler().isPlayerDead());
}

// vmangos's Unit::SetFeignDeath sets the dead flag alone.
TEST_CASE("the dead flag at full health is Feign Death without its flags2 bit", "[replay]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 300}, {UF::UNIT_FIELD_MAXHEALTH, 300}});
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_DYNAMIC_FLAGS, 0x20}}));
    CHECK_FALSE(s.handler().isPlayerDead());
}

TEST_CASE("killed while feigning stays dead when the feign ends", "[replay]") {
    // Before the session: its teardown still fires events into the callback.
    std::vector<std::string> events;
    Session s;
    s.handler().setAddonEventCallback(
        [&events](const std::string& name, const std::vector<std::string>&) { events.push_back(name); });
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 300}, {UF::UNIT_FIELD_MAXHEALTH, 300}});
    s.receive(UpdateObject().values(Session::kPlayerGuid,
                                    {{UF::UNIT_FIELD_FLAGS_2, 0x1}, {UF::UNIT_DYNAMIC_FLAGS, 0x20}}));
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_HEALTH, 0}}));
    s.receive(UpdateObject().values(Session::kPlayerGuid,
                                    {{UF::UNIT_FIELD_FLAGS_2, 0}, {UF::UNIT_DYNAMIC_FLAGS, 0}}));
    CHECK(s.handler().isPlayerDead());
    CHECK(std::count(events.begin(), events.end(), "PLAYER_ALIVE") == 0);
}

// A player created while feigning, as after a relog or a teleport mid-feign.
TEST_CASE("a player created feigning is alive, and stays so when it ends", "[replay]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 300},
                   {UF::UNIT_FIELD_MAXHEALTH, 300},
                   {UF::UNIT_FIELD_FLAGS_2, 0x1},
                   {UF::UNIT_DYNAMIC_FLAGS, 0x20}});
    CHECK_FALSE(s.handler().isPlayerDead());
    s.receive(UpdateObject().values(Session::kPlayerGuid,
                                    {{UF::UNIT_FIELD_FLAGS_2, 0}, {UF::UNIT_DYNAMIC_FLAGS, 0}}));
    CHECK_FALSE(s.handler().isPlayerDead());
}

namespace {

constexpr uint64_t kMob = 0xF130000000000123ull;
constexpr uint32_t kArcaneShot = 3044;

// A hunter in the world with a mob to shoot (upstream's helper, from a
// replay commit not taken here).
void huntMob(Session& s) {
    // UNIT_FLAG_PLAYER_CONTROLLED, as every player has it.
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_LEVEL, 9}, {UF::UNIT_FIELD_FLAGS, 0x8}});
    s.receive(UpdateObject().create(kMob, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 8}}));
}

// WorldObject::SendSpellMiss: the spell, the caster's guid whole, an unknown
// byte, one target, its guid whole, and how it missed (SpellMissInfo).
wowee::network::Packet spellMiss(uint64_t caster, uint64_t victim, uint32_t spellId, uint8_t missInfo) {
    wowee::network::Packet p(wowee::game::wireOpcode(wowee::game::Opcode::SMSG_SPELLLOGMISS));
    p.writeUInt32(spellId);
    p.writeUInt64(caster);
    p.writeUInt8(0);
    p.writeUInt32(1);
    p.writeUInt64(victim);
    p.writeUInt8(missInfo);
    return p;
}

std::vector<wowee::game::CombatTextEntry::Type> spellMissText(uint64_t caster, uint64_t victim,
                                                               uint8_t missInfo) {
    Session s;
    huntMob(s);
    // The client has the spell's record (0x006d3090 reads its Attributes 0x100).
    s.handler().spellNameCacheRef()[kArcaneShot].name = "Arcane Shot";
    s.handler().setTarget(kMob);
    s.receive(spellMiss(caster, victim, kArcaneShot, missInfo));
    std::vector<wowee::game::CombatTextEntry::Type> types;
    for (const auto& e : s.handler().getCombatText()) types.push_back(e.type);
    return types;
}

}  // namespace

namespace {

// SpellMissInfo, as every server family numbers it: the plain misses, each a
// floater over the mob the player's spell missed (0x0071f990).
const std::vector<std::pair<uint8_t, wowee::game::CombatTextEntry::Type>>& missTypes() {
    using T = wowee::game::CombatTextEntry;
    static const std::vector<std::pair<uint8_t, T::Type>> table = {
        {1, T::MISS}, {3, T::DODGE}, {4, T::PARRY}, {5, T::BLOCK}, {6, T::EVADE},
    };
    return table;
}

}  // namespace

TEST_CASE("a spell miss shows what the server says happened", "[replay]") {
    for (const auto& [missInfo, type] : missTypes()) {
        CAPTURE(missInfo);
        // The player's own misses, against the target, where every kind shows.
        CHECK(spellMissText(Session::kPlayerGuid, kMob, missInfo) ==
              std::vector<wowee::game::CombatTextEntry::Type>{type});
    }
}

namespace {

// Spell::SendSpellGo with no hits and one miss: caster and unit packed, the
// cast count, spell, flags and time, no hit targets, one miss target whole
// with its SpellMissInfo, and an empty target mask.
wowee::network::Packet spellGoMiss(uint64_t victim, uint32_t spellId, uint8_t missInfo) {
    wowee::network::Packet p(wowee::game::wireOpcode(wowee::game::Opcode::SMSG_SPELL_GO));
    p.writePackedGuid(Session::kPlayerGuid);
    p.writePackedGuid(Session::kPlayerGuid);
    p.writeUInt8(1);
    p.writeUInt32(spellId);
    p.writeUInt32(0);
    p.writeUInt32(0);
    p.writeUInt8(0);
    p.writeUInt8(1);
    p.writeUInt64(victim);
    p.writeUInt8(missInfo);
    p.writeUInt32(0);
    return p;
}

}  // namespace

// A spell with no Speed settles its misses as the cast goes off (0x0080e1b0's
// loop at 0x0080ea84); the client always has the spell's record, which the
// gate on Attributes 0x100 reads, so the record is given here.
TEST_CASE("a spell go miss shows what the server says happened", "[replay]") {
    for (const auto& [missInfo, type] : missTypes()) {
        CAPTURE(missInfo);
        Session s;
        huntMob(s);
        auto& spell = s.handler().spellNameCacheRef()[kArcaneShot];
        spell.name = "Arcane Shot";
        spell.missileSpeed = 0.0f;
        s.handler().setTarget(kMob);
        s.receive(spellGoMiss(kMob, kArcaneShot, missInfo));
        std::vector<wowee::game::CombatTextEntry::Type> types;
        for (const auto& e : s.handler().getCombatText()) types.push_back(e.type);
        CHECK(types == std::vector<wowee::game::CombatTextEntry::Type>{type});
    }
}

// One that flies settles them where its missile lands (0x00702fc0): nothing
// at SMSG_SPELL_GO.
TEST_CASE("a flying spell's miss is not shown as the cast goes off", "[replay]") {
    Session s;
    huntMob(s);
    auto& spell = s.handler().spellNameCacheRef()[kArcaneShot];
    spell.name = "Arcane Shot";
    spell.missileSpeed = 35.0f;
    s.handler().setTarget(kMob);
    s.receive(spellGoMiss(kMob, kArcaneShot, 1));
    CHECK(s.handler().getCombatText().empty());
}

// IsCurrentSpell / IsCurrentAction's spell leg (0x00806030): Attack, whose
// first effect is ATTACK (0x4e), is current from the swing's request until it
// stops (Player_C +0xa20/+0xa24, the auto-attack target).
TEST_CASE("Attack is the current spell while the player swings", "[replay][action]") {
    Session s;
    huntMob(s);
    auto& attack = s.handler().spellNameCacheRef()[6603];
    attack.name = "Attack";
    attack.effectIds[0] = 0x4e;
    CHECK_FALSE(s.handler().isCurrentSpell(6603));
    s.handler().startAutoAttack(kMob);
    CHECK(s.handler().isCurrentSpell(6603));
    // Until the server has stopped it (0x00756770).
    s.handler().stopAutoAttack();
    CHECK(s.handler().isCurrentSpell(6603));
    wowee::network::Packet stop(wowee::game::wireOpcode(wowee::game::Opcode::SMSG_ATTACKSTOP));
    stop.writePackedGuid(Session::kPlayerGuid);
    stop.writePackedGuid(kMob);
    stop.writeUInt32(0);
    s.receive(stop);
    CHECK_FALSE(s.handler().isCurrentSpell(6603));
    // A spell the client has no record of is never current.
    CHECK_FALSE(s.handler().isCurrentSpell(999999));
}

// Player::GiveLevel's SMSG_LEVELUP_INFO: the level, the health gained, one
// delta per power type (MAX_POWERS, 7 in 3.3.5a), then the five stats. The
// client hands nine of them to PLAYER_LEVEL_UP (0x006e2e90 case 0x1d4): level,
// health, the first power, talent points (1 from level 10), the five stats -
// which chatframe.lua turns into its LEVEL_UP lines.
TEST_CASE("a level gained reaches PLAYER_LEVEL_UP with the stats after the powers",
          "[replay][levelup]") {
    // Before the session: its teardown still fires events into the callback.
    std::vector<std::vector<std::string>> levelUps;
    Session s;
    s.handler().setAddonEventCallback(
        [&levelUps](const std::string& name, const std::vector<std::string>& args) {
            if (name == "PLAYER_LEVEL_UP") levelUps.push_back(args);
        });
    const auto levelUp = [&s]() {
        wowee::network::Packet p(wowee::game::wireOpcode(wowee::game::Opcode::SMSG_LEVELUP_INFO));
        p.writeUInt32(42);                                      // level
        p.writeUInt32(150);                                     // health
        for (uint32_t power : {80u, 0u, 0u, 0u, 0u, 0u, 0u}) {  // mana, rage, focus, energy, happiness, runes, runic power
            p.writeUInt32(power);
        }
        for (uint32_t stat : {1u, 2u, 3u, 4u, 5u}) p.writeUInt32(stat);
        s.receive(p);
    };
    // Nothing without the player object (0x004038f0).
    levelUp();
    CHECK(levelUps.empty());

    s.spawnPlayer({});
    levelUp();
    REQUIRE(levelUps.size() == 1);
    CHECK(levelUps[0] == std::vector<std::string>{"42", "150", "80", "1", "1", "2", "3", "4", "5"});
    // Again for a level already known: 12340 does not compare levels.
    levelUp();
    CHECK(levelUps.size() == 2);
    s.handler().setAddonEventCallback({});
}

// T337: 12340 reads every spell and cooldown SMSG_INITIAL_SPELLS counts
// (0x006df050); a cap at 1024 dropped the rest of a collector's spells and
// read the rest of the list as cooldowns.
TEST_CASE("every spell of a long first spell list is known", "[replay]") {
    Session s;   // the opcode table wireOpcode reads lives in its handler
    wowee::network::Packet p(wowee::game::wireOpcode(wowee::game::Opcode::SMSG_INITIAL_SPELLS));
    constexpr uint16_t kSpells = 1300;
    p.writeUInt8(0);
    p.writeUInt16(kSpells);
    for (uint32_t i = 0; i < kSpells; ++i) {
        p.writeUInt32(10000 + i);
        p.writeUInt16(0);
    }
    p.writeUInt16(1);
    p.writeUInt32(10000 + kSpells - 1);
    p.writeUInt16(0);
    p.writeUInt16(0);
    p.writeUInt32(4000);
    p.writeUInt32(0x80000000u);
    wowee::game::InitialSpellsData data;
    REQUIRE(wowee::game::InitialSpellsParser::parse(p, data));
    REQUIRE(data.spellIds.size() == kSpells);
    CHECK(data.spellIds.back() == 10000u + kSpells - 1);
    REQUIRE(data.cooldowns.size() == 1);
    CHECK(data.cooldowns[0].spellId == 10000u + kSpells - 1);
    CHECK(data.cooldowns[0].cooldownMs == 4000u);
    CHECK(data.cooldowns[0].categoryCooldownMs == 0x80000000u);
}

// ASan (Security workflow): the active opcode table pointer outlived the
// GameHandler that owned it, and the next wireOpcode() read freed memory.
TEST_CASE("a gone handler leaves no opcode table behind", "[replay]") {
    { Session s; REQUIRE(wowee::game::getActiveOpcodeTable() != nullptr); }
    CHECK(wowee::game::getActiveOpcodeTable() == nullptr);
    CHECK(wowee::game::wireOpcode(wowee::game::Opcode::SMSG_INITIAL_SPELLS) == 0xFFFF);
}
