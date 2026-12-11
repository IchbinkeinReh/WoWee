// What the playtest rounds found, through GameHandler's own dispatch. See
// game_replay.hpp.
#include <catch_amalgamated.hpp>

#include <optional>

#include "addons/lua_api_registrations.hpp"
#include "core/coordinates.hpp"
#include "core/env.hpp"
#include "game/game_object_type.hpp"
#include "game/inventory_handler.hpp"
#include "game_replay.hpp"
#include "game/chat_handler.hpp"
#include "game/combat_handler.hpp"
#include "game/idle_steps.hpp"
#include "game/movement_handler.hpp"
#include "game/quest_handler.hpp"
#include "game/spell_handler.hpp"

#include <array>
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <utility>
#include <vector>
#include <zlib.h>

using replay::Session;
using replay::UpdateObject;
using wowee::game::MovementFlags;
using wowee::game::Opcode;
using wowee::game::UF;

namespace {

constexpr uint64_t kGiver = 0xF130000BEC00150Eull;

void spawnPlayer(Session& s) {
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}, {UF::UNIT_FIELD_LEVEL, 9}});
    // Not at the map's origin, from where no movement is sent.
    s.handler().setPosition(-356.4f, -2337.2f, -8.7f);
}

// PlayerMenu::SendQuestGiverQuestDetails, with nothing rewarded.
wowee::network::Packet questDetails(uint32_t questId) {
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_QUEST_DETAILS));
    p.writeUInt64(kGiver);
    p.writeUInt64(0);
    p.writeUInt32(questId);
    p.writeString("The Hunter's Way");
    p.writeString("Details.");
    p.writeString("Objectives.");
    p.writeUInt8(0);
    for (int i = 0; i < 2; ++i) p.writeUInt32(0);
    p.writeUInt8(0);
    for (int i = 0; i < 40; ++i) p.writeUInt32(0);
    return p;
}

bool has(Session& s, MovementFlags f) { return s.handler().getMovementInfo().hasFlag(f); }

}  // namespace

// The giver was asked for the quest again five seconds after every accept, and
// the server answered that it had been begun.
TEST_CASE("a quest in the log answers its accept", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    s.receive(questDetails(861));
    s.handler().acceptQuest();
    REQUIRE(s.sent().of(Opcode::CMSG_QUESTGIVER_ACCEPT_QUEST).size() == 1);
    auto* quests = s.handler().getQuestHandler();
    REQUIRE(quests);
    CHECK(quests->pendingQuestAcceptTimeoutsRef().count(861) == 1);
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 861}}));
    CHECK(quests->pendingQuestAcceptTimeoutsRef().empty());
}

TEST_CASE("an accept that runs out asks its giver nothing", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    s.receive(questDetails(861));
    s.handler().acceptQuest();
    s.handler().getQuestHandler()->triggerQuestAcceptResync(861, "timeout");
    CHECK(s.sent().of(Opcode::CMSG_QUESTGIVER_QUERY_QUEST).empty());
}

// T582: AcceptQuest (0x0058cd20 -> 0x006d4ca0) only sends; the quest enters
// the log with its slot field, under the title it was offered with, and a
// refused accept (SMSG_QUESTLOG_FULL) never shows in it.
TEST_CASE("an accepted quest enters the log with its slot (T582)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    int logUpdates = 0;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event == "QUEST_LOG_UPDATE") ++logUpdates;
    });
    const auto inLog = [&](uint32_t id) {
        for (const auto& q : s.handler().getQuestLog())
            if (q.questId == id) return &q;
        return static_cast<const wowee::game::QuestHandler::QuestLogEntry*>(nullptr);
    };
    s.receive(questDetails(861));
    s.handler().acceptQuest();
    CHECK(inLog(861) == nullptr);
    CHECK(logUpdates == 0);
    s.receive(wowee::network::Packet(wowee::game::wireOpcode(Opcode::SMSG_QUESTLOG_FULL)));
    CHECK(inLog(861) == nullptr);
    CHECK(logUpdates == 0);
    s.receive(questDetails(861));
    s.handler().acceptQuest();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 861}}));
    REQUIRE(inLog(861) != nullptr);
    CHECK(inLog(861)->title == "The Hunter's Way");
    s.handler().setAddonEventCallback({});
}

// The vendor a gossip option leads to: the server says the gossip is over, and
// the frame MERCHANT_SHOW puts in its place calls CloseGossip as it hides.
TEST_CASE("a gossip is closed once", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    int closed = 0;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event == "GOSSIP_CLOSED") ++closed;
    });
    // PlayerMenu::SendGossipMenu with no option and no quest.
    wowee::network::Packet gossip(wowee::game::wireOpcode(Opcode::SMSG_GOSSIP_MESSAGE));
    gossip.writeUInt64(kGiver);
    for (int i = 0; i < 4; ++i) gossip.writeUInt32(0);
    s.receive(gossip);
    CHECK(closed == 0);
    s.receive(wowee::network::Packet(wowee::game::wireOpcode(Opcode::SMSG_GOSSIP_COMPLETE)));
    CHECK(closed == 1);
    s.handler().closeGossip();
    CHECK(closed == 1);
    // And again with the next one, closed by the player.
    s.receive(gossip);
    s.handler().closeGossip();
    s.handler().closeGossip();
    CHECK(closed == 2);
    s.handler().setAddonEventCallback({});
}

TEST_CASE("a landing clears FALLING whether or not its packet goes out", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto* mh = s.handler().getMovementHandler();
    REQUIRE(mh);

    SECTION("a step down of a hand's breadth, never told of, lands unsaid") {
        mh->startFall(20);
        CHECK(has(s, MovementFlags::FALLING));
        mh->landFall(0.02f);
        CHECK_FALSE(has(s, MovementFlags::FALLING));
        CHECK(s.sent().of(Opcode::MSG_MOVE_FALL_LAND).empty());
    }
    SECTION("a drop is told of") {
        mh->startFall(300);
        mh->landFall(1.5f);
        CHECK_FALSE(has(s, MovementFlags::FALLING));
        CHECK(s.sent().of(Opcode::MSG_MOVE_FALL_LAND).size() == 1);
    }
    SECTION("so is any landing of a fall a packet carried") {
        s.handler().sendMovement(Opcode::MSG_MOVE_JUMP);
        CHECK(has(s, MovementFlags::FALLING));
        mh->landFall(0.0f);
        CHECK_FALSE(has(s, MovementFlags::FALLING));
        CHECK(s.sent().of(Opcode::MSG_MOVE_FALL_LAND).size() == 1);
    }
    SECTION("held back, it has landed all the same") {
        s.handler().sendMovement(Opcode::MSG_MOVE_JUMP);
        mh->setServerMovementAllowed(false);
        mh->landFall(0.0f);
        CHECK_FALSE(has(s, MovementFlags::FALLING));
        CHECK(s.sent().of(Opcode::MSG_MOVE_FALL_LAND).empty());
    }
    SECTION("no fall, no landing") {
        mh->landFall(3.0f);
        CHECK(s.sent().of(Opcode::MSG_MOVE_FALL_LAND).empty());
    }
    SECTION("far as its step has it, and over with the landing") {
        mh->startFall(0);
        mh->setFallingFar();
        CHECK(has(s, MovementFlags::FALLINGFAR));
        mh->landFall(9.0f);
        CHECK_FALSE(has(s, MovementFlags::FALLINGFAR));
        mh->setFallingFar();
        CHECK_FALSE(has(s, MovementFlags::FALLINGFAR));
    }
}

TEST_CASE("a swim begun while movement is held back is one", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto* mh = s.handler().getMovementHandler();
    mh->setServerMovementAllowed(false);
    s.handler().sendMovement(Opcode::MSG_MOVE_START_SWIM);
    CHECK(has(s, MovementFlags::SWIMMING));
    CHECK(s.sent().of(Opcode::MSG_MOVE_START_SWIM).empty());
    s.handler().sendMovement(Opcode::MSG_MOVE_STOP_SWIM);
    CHECK_FALSE(has(s, MovementFlags::SWIMMING));
    CHECK(has(s, MovementFlags::FALLING));
}

// CMSG_MOVE_SET_FLY (0x346) was never sent: the take-off went out on the
// ascent, the landing on a heartbeat.
TEST_CASE("taking off and landing are said with CMSG_MOVE_SET_FLY", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto* mh = s.handler().getMovementHandler();
    // Flying allowed: SMSG_MOVE_SET_CAN_FLY as the server sends it.
    wowee::network::Packet allow(wowee::game::wireOpcode(Opcode::SMSG_MOVE_SET_CAN_FLY));
    allow.writePackedGuid(Session::kPlayerGuid);
    allow.writeUInt32(1);
    s.receive(allow);
    REQUIRE(has(s, MovementFlags::CAN_FLY));

    s.handler().sendMovement(Opcode::MSG_MOVE_START_ASCEND);
    CHECK(has(s, MovementFlags::FLYING));
    CHECK(has(s, MovementFlags::ASCENDING));
    CHECK(s.sent().of(Opcode::CMSG_MOVE_SET_FLY).size() == 1);
    CHECK(s.sent().of(Opcode::MSG_MOVE_START_ASCEND).size() == 1);

    mh->setFlightAirborne(false);
    CHECK_FALSE(has(s, MovementFlags::FLYING));
    CHECK(has(s, MovementFlags::FALLING));
    CHECK(s.sent().of(Opcode::CMSG_MOVE_SET_FLY).size() == 2);
    // The fall's first step lands it, and the packet told of the fall.
    mh->landFall(0.0f);
    CHECK_FALSE(has(s, MovementFlags::FALLING));
    CHECK(s.sent().of(Opcode::MSG_MOVE_FALL_LAND).size() == 1);

    // A swimmer swims up and takes off from nothing.
    s.handler().sendMovement(Opcode::MSG_MOVE_START_SWIM);
    s.handler().sendMovement(Opcode::MSG_MOVE_START_ASCEND);
    CHECK_FALSE(has(s, MovementFlags::FLYING));
    CHECK(s.sent().of(Opcode::CMSG_MOVE_SET_FLY).size() == 2);
}

// The attack's own rules of distance kept a swing from being asked for beyond
// eight yards and called a hit creature too far away (0x006e2610, 0x006d5eb0).
TEST_CASE("an attack is asked for at any distance and said too far by the server", "[replay][playtest]") {
    Session s;
    // UNIT_FLAG_PLAYER_CONTROLLED, which a player may attack a creature by.
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}, {UF::UNIT_FIELD_FLAGS, 0x8}});
    s.handler().setPosition(-356.4f, -2337.2f, -8.7f);
    constexpr uint64_t kMammoth = 0xF130005D7C000001ull;
    s.receive(UpdateObject().create(kMammoth, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100},
                                     {UF::UNIT_FIELD_MAXHEALTH, 100},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 14}}));
    REQUIRE(s.handler().unitMayAttack(Session::kPlayerGuid, kMammoth));
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>& args) {
        if (event == "PLAYER_ENTER_COMBAT" || event == "PLAYER_LEAVE_COMBAT") events.push_back(event);
        if (event == "UI_ERROR_MESSAGE" && !args.empty()) events.push_back(args[0]);
    });
    s.handler().startAutoAttack(kMammoth);
    CHECK(s.sent().of(Opcode::CMSG_ATTACKSWING).size() == 1);
    CHECK(s.handler().isAutoAttacking());
    CHECK(events.empty());
    // Asked for once.
    s.handler().startAutoAttack(kMammoth);
    CHECK(s.sent().of(Opcode::CMSG_ATTACKSWING).size() == 1);

    wowee::network::Packet start(wowee::game::wireOpcode(Opcode::SMSG_ATTACKSTART));
    start.writeUInt64(Session::kPlayerGuid);
    start.writeUInt64(kMammoth);
    s.receive(start);
    CHECK(events == std::vector<std::string>{"PLAYER_ENTER_COMBAT"});
    events.clear();

    s.receive(wowee::network::Packet(wowee::game::wireOpcode(Opcode::SMSG_ATTACKSWING_NOTINRANGE)));
    s.handler().getCombatHandler()->updateAutoAttack();
    s.handler().getCombatHandler()->updateAutoAttack();
    CHECK(events.size() == 1);
    CHECK(s.handler().isAutoAttacking());
    events.clear();

    // Stopped when the server has stopped it.
    s.handler().stopAutoAttack();
    CHECK(s.sent().of(Opcode::CMSG_ATTACKSTOP).size() == 1);
    CHECK(events.empty());
    wowee::network::Packet stop(wowee::game::wireOpcode(Opcode::SMSG_ATTACKSTOP));
    stop.writePackedGuid(Session::kPlayerGuid);
    stop.writePackedGuid(kMammoth);
    stop.writeUInt32(0);
    s.receive(stop);
    CHECK(events == std::vector<std::string>{"PLAYER_LEAVE_COMBAT"});
    CHECK_FALSE(s.handler().isAutoAttacking());
    s.handler().setAddonEventCallback({});
}

// 0x005206e0 -> 0x0055e550(1, on): the binding set's mode bit 1 follows the
// player's swing, repeat and fight; UPDATE_BINDINGS when it moves.
TEST_CASE("the binding mode follows the fight (0x005206e0)", "[replay][playtest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}, {UF::UNIT_FIELD_FLAGS, 0x8}});
    constexpr uint64_t kBoar = 0xF130005D7C000002ull;
    s.receive(UpdateObject().create(kBoar, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100},
                                     {UF::UNIT_FIELD_MAXHEALTH, 100},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 14}}));
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event == "UPDATE_BINDINGS" || event.rfind("PLAYER_REGEN", 0) == 0 || event == "PLAYER_ENTER_COMBAT" ||
            event == "PLAYER_LEAVE_COMBAT")
            events.push_back(event);
    });
    using Heard = std::vector<std::string>;
    wowee::network::Packet start(wowee::game::wireOpcode(Opcode::SMSG_ATTACKSTART));
    start.writeUInt64(Session::kPlayerGuid);
    start.writeUInt64(kBoar);
    s.receive(start);
    CHECK(events == Heard{"PLAYER_ENTER_COMBAT", "UPDATE_BINDINGS"});
    events.clear();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_FLAGS, 0x80008}}));
    CHECK(events == Heard{"PLAYER_REGEN_DISABLED"});
    events.clear();
    wowee::network::Packet stop(wowee::game::wireOpcode(Opcode::SMSG_ATTACKSTOP));
    stop.writePackedGuid(Session::kPlayerGuid);
    stop.writePackedGuid(kBoar);
    stop.writeUInt32(0);
    s.receive(stop);
    CHECK(events == Heard{"PLAYER_LEAVE_COMBAT"});
    events.clear();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_FLAGS, 0x8}}));
    CHECK(events == Heard{"PLAYER_REGEN_ENABLED", "UPDATE_BINDINGS"});
    s.handler().setAddonEventCallback({});
}

// WoWee turned attacker and victim toward each other at ATTACKSTART and kept
// every hostile attacker facing the player each frame.
TEST_CASE("an attack start turns no one (0x00756800 case 0x143)", "[replay][playtest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.handler().setPosition(-356.4f, -2337.2f, -8.7f);
    constexpr uint64_t kBoar = 0xF130005D7C000002ull;
    s.receive(UpdateObject().create(kBoar, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100},
                                     {UF::UNIT_FIELD_MAXHEALTH, 100},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 14}}));
    auto boar = s.handler().getEntityManager().getEntity(kBoar);
    auto me = s.handler().getEntityManager().getEntity(Session::kPlayerGuid);
    REQUIRE(boar);
    REQUIRE(me);
    const float boarFacing = boar->getOrientation();
    const float myFacing = me->getOrientation();

    wowee::network::Packet start(wowee::game::wireOpcode(Opcode::SMSG_ATTACKSTART));
    start.writeUInt64(kBoar);
    start.writeUInt64(Session::kPlayerGuid);
    s.receive(start);
    s.handler().getCombatHandler()->updateAutoAttack();
    CHECK(s.handler().getUnitMeleeTarget(kBoar) == Session::kPlayerGuid);
    CHECK(boar->getOrientation() == boarFacing);
    CHECK(me->getOrientation() == myFacing);
}

// The ghost flag going raised PLAYER_ALIVE again, and PLAYER_UNGHOST never came.
TEST_CASE("a ghost's return to life is told of as one", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event == "PLAYER_DEAD" || event == "PLAYER_ALIVE" || event == "PLAYER_UNGHOST") events.push_back(event);
    });
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_HEALTH, 0}}));
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_HEALTH, 1}, {UF::PLAYER_FLAGS, 0x10}}));
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_HEALTH, 90}, {UF::PLAYER_FLAGS, 0}}));
    CHECK(events == std::vector<std::string>{"PLAYER_DEAD", "PLAYER_ALIVE", "PLAYER_UNGHOST"});
    s.handler().setAddonEventCallback({});
}

// A loot window stayed open however far the player walked off.
TEST_CASE("starting to move lets go of the loot", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    const auto open = [&](uint64_t from) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_LOOT_RESPONSE));
        p.writeUInt64(from);
        p.writeUInt8(1);
        p.writeUInt32(25);  // coins
        p.writeUInt8(0);
        s.receive(p);
    };
    s.receive(UpdateObject().create(0xF130005D7C000001ull, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 0}, {UF::UNIT_FIELD_MAXHEALTH, 100}}, false));
    s.handler().lootTarget(0xF130005D7C000001ull);  // asked for, in sight (0x006d53b0)
    open(0xF130005D7C000001ull);
    REQUIRE(s.handler().isLootWindowOpen());
    s.handler().sendMovement(Opcode::MSG_MOVE_STOP);
    CHECK(s.handler().isLootWindowOpen());
    SECTION("walking") { s.handler().sendMovement(Opcode::MSG_MOVE_START_FORWARD); }
    SECTION("turning") { s.handler().sendMovement(Opcode::MSG_MOVE_START_TURN_LEFT); }
    SECTION("looking round") { s.handler().sendMovement(Opcode::MSG_MOVE_SET_FACING); }
    CHECK_FALSE(s.handler().isLootWindowOpen());
    CHECK(s.sent().of(Opcode::CMSG_LOOT_RELEASE).size() == 1);
    // An item's comes along.
    s.receive(UpdateObject().create(0x4000000000000123ull, wowee::game::ObjectType::ITEM, {}, false));
    s.handler().lootTarget(0x4000000000000123ull);  // the opened item is the asked loot (0x006dcd70)
    open(0x4000000000000123ull);
    REQUIRE(s.handler().isLootWindowOpen());
    s.handler().sendMovement(Opcode::MSG_MOVE_START_BACKWARD);
    CHECK(s.handler().isLootWindowOpen());
    s.handler().setAddonEventCallback({});
}

namespace {

constexpr uint32_t kFireball = 133, kProc = 31725;

// Spell::SendSpellStart and SendSpellGo of the player's, with no target.
wowee::network::Packet playerSpell(Opcode opcode, uint8_t count, uint32_t spellId, uint32_t castFlags, uint32_t time) {
    wowee::network::Packet p(wowee::game::wireOpcode(opcode));
    p.writePackedGuid(Session::kPlayerGuid);
    p.writePackedGuid(Session::kPlayerGuid);
    p.writeUInt8(count);
    p.writeUInt32(spellId);
    p.writeUInt32(castFlags);
    p.writeUInt32(time);
    if (opcode == Opcode::SMSG_SPELL_GO) {
        p.writeUInt8(0);
        p.writeUInt8(0);
    }
    p.writeUInt32(0);
    return p;
}

}  // namespace

// A proc's go (cast flags 0x1) raised UNIT_SPELLCAST_STOP and SUCCEEDED for the
// player and ended the cast that was running.
TEST_CASE("a proc going off says nothing and ends no cast", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    s.handler().spellNameCacheRef()[kFireball].name = "Fireball";
    s.handler().spellNameCacheRef()[kProc].name = "Proc";
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>& args) {
        if (event.rfind("UNIT_SPELLCAST_S", 0) == 0 && !args.empty() && args[0] == "player") events.push_back(event);
    });
    s.receive(playerSpell(Opcode::SMSG_SPELL_START, 1, kFireball, 0, 3000));
    REQUIRE(s.handler().isCasting());
    events.clear();

    s.receive(playerSpell(Opcode::SMSG_SPELL_GO, 0, kProc, 0x1, 0));
    CHECK(events.empty());
    CHECK(s.handler().isCasting());

    // An instant of the player's own meanwhile: it succeeded, the cast goes on.
    s.receive(playerSpell(Opcode::SMSG_SPELL_GO, 2, kProc, 0, 0));
    CHECK(events == std::vector<std::string>{"UNIT_SPELLCAST_SUCCEEDED"});
    CHECK(s.handler().isCasting());
    events.clear();

    s.receive(playerSpell(Opcode::SMSG_SPELL_GO, 1, kFireball, 0, 0));
    CHECK(events == std::vector<std::string>{"UNIT_SPELLCAST_SUCCEEDED", "UNIT_SPELLCAST_STOP"});
    CHECK_FALSE(s.handler().isCasting());
    s.handler().setAddonEventCallback({});
}

// Event review 1b7 (FIXER EQ): 0x005da070 at the player's go - the repeated
// recipe counts down with UPDATE_TRADESKILL_RECAST, its last one clears the
// repeat without the event, a pending go (flag 0x1) changes nothing, and
// another spell's go ends the repeat with the event.
TEST_CASE("the trade skill repeat at a spell go follows 0x005da070", "[replay][playtest]") {
    constexpr uint32_t kRecipe = 2329;
    Session s;
    spawnPlayer(s);
    int recast = 0;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event == "UPDATE_TRADESKILL_RECAST") ++recast;
    });
    auto& gh = s.handler();
    gh.startCraftQueue(kRecipe, 2);
    REQUIRE(gh.getCraftQueueRemaining() == 2);
    s.receive(playerSpell(Opcode::SMSG_SPELL_GO, 1, kRecipe, 0, 0));
    CHECK(gh.getCraftQueueRemaining() == 1);
    CHECK(recast == 1);
    s.receive(playerSpell(Opcode::SMSG_SPELL_GO, 2, kRecipe, 0, 0));
    CHECK(gh.getCraftQueueRemaining() == 0);
    CHECK(gh.getSpellHandler()->getCraftQueueSpellId() == 0);
    CHECK(recast == 1);

    gh.startCraftQueue(kRecipe, 5);
    REQUIRE(gh.getCraftQueueRemaining() == 5);
    s.receive(playerSpell(Opcode::SMSG_SPELL_GO, 0, kProc, 0x1, 0));
    CHECK(gh.getCraftQueueRemaining() == 5);
    CHECK(recast == 1);
    s.receive(playerSpell(Opcode::SMSG_SPELL_GO, 3, kFireball, 0, 0));
    CHECK(gh.getCraftQueueRemaining() == 0);
    CHECK(gh.getSpellHandler()->getCraftQueueSpellId() == 0);
    CHECK(recast == 2);
    s.handler().setAddonEventCallback({});
}

namespace {

// Every UNIT_SPELLCAST_* of the player's, as its event and fourth argument.
struct CastEvents {
    std::vector<std::string> heard;
    Session& session;
    explicit CastEvents(Session& s) : session(s) {
        s.handler().setAddonEventCallback([this](const std::string& event, const std::vector<std::string>& args) {
            const std::string prefix = "UNIT_SPELLCAST_";
            if (event.rfind(prefix, 0) != 0 || args.size() != 4 || args[0] != "player") return;
            heard.push_back(event.substr(prefix.size()) + " " + args[1] + " " + args[3]);
        });
    }
    ~CastEvents() { session.handler().setAddonEventCallback({}); }
    std::vector<std::string> take() { return std::exchange(heard, {}); }
};

wowee::network::Packet castFailed(uint8_t count, uint32_t spellId, uint8_t result) {
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CAST_FAILED));
    p.writeUInt8(count);
    p.writeUInt32(spellId);
    p.writeUInt8(result);
    return p;
}

wowee::network::Packet spellFailure(Opcode opcode, uint8_t count, uint32_t spellId, uint8_t result) {
    wowee::network::Packet p(wowee::game::wireOpcode(opcode));
    p.writePackedGuid(Session::kPlayerGuid);
    p.writeUInt8(count);
    p.writeUInt32(spellId);
    p.writeUInt8(result);
    return p;
}

constexpr uint8_t kInterrupted = 0x28, kInProgress = 0x69;

}  // namespace

// 0x00808200, 0x00809c70 -> 0x004cff30
TEST_CASE("a failed cast fizzles where the caster is", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    s.handler().spellNameCacheRef()[kFireball].schoolMask = 0x4;
    s.handler().getSpellHandler()->setResistanceSounds({0u, 1428u, 1424u, 1426u, 1425u, 1427u, 1428u});
    std::vector<std::pair<uint32_t, uint64_t>> heard;
    s.handler().setSoundAtUnitCallback([&](uint32_t sound, uint64_t unit) { heard.emplace_back(sound, unit); });
    const std::vector<std::pair<uint32_t, uint64_t>> own{{1424u, Session::kPlayerGuid}};
    const auto take = [&] { return std::exchange(heard, {}); };
    s.receive(castFailed(5, kFireball, kInProgress));
    CHECK(take() == own);
    s.receive(castFailed(6, kFireball, kInProgress));  // said once, but fizzled again
    CHECK(take() == own);
    s.receive(castFailed(7, kFireball, 0x1b));
    CHECK(take().empty());
    s.receive(spellFailure(Opcode::SMSG_SPELL_FAILURE, 4, kFireball, kInterrupted));
    CHECK(take() == own);
    s.receive(spellFailure(Opcode::SMSG_SPELL_FAILED_OTHER, 4, kFireball, kInterrupted));
    CHECK(take().empty());
    s.handler().getSpellHandler()->reportLocalCastFailure(kFireball, 0x0c);
    CHECK(take() == own);
}

// V830 (d): the realm's refusal of the repeated recipe (0x00809af0 ->
// 0x00808200 -> 0x005da020) ends the repeat with UPDATE_TRADESKILL_RECAST,
// another spell's leaves it; SpellStopCasting (0x00809ea0 -> 0x00806200(cast,
// 1, ...) -> 0x005d9ff0) ends it with the event too.
TEST_CASE("an interrupted trade skill repeat says UPDATE_TRADESKILL_RECAST", "[replay][playtest]") {
    constexpr uint32_t kRecipe = 2329;
    Session s;
    spawnPlayer(s);
    int recast = 0;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event == "UPDATE_TRADESKILL_RECAST") ++recast;
    });
    auto& gh = s.handler();
    gh.startCraftQueue(kRecipe, 3);
    REQUIRE(gh.getCraftQueueRemaining() == 3);
    s.receive(castFailed(9, kFireball, kInterrupted));
    CHECK(gh.getCraftQueueRemaining() == 3);
    CHECK(recast == 0);
    s.receive(castFailed(1, kRecipe, kInterrupted));
    CHECK(gh.getCraftQueueRemaining() == 0);
    CHECK(recast == 1);

    gh.startCraftQueue(kRecipe, 3);
    s.receive(playerSpell(Opcode::SMSG_SPELL_START, 2, kRecipe, 0, 3000));
    REQUIRE(gh.getSpellHandler()->hasOwnCast());
    gh.cancelCast();   // SpellStopCasting's
    CHECK(gh.getCraftQueueRemaining() == 0);
    CHECK(recast == 2);
    s.handler().setAddonEventCallback({});
}

// 0x0080e1b0 raises UNIT_SPELLCAST_SUCCEEDED (0x007fecc0 at 0x0080e763)
// before the trade skill repeat casts the next one (0x005da070 at
// 0x0080f61f): a SUCCEEDED handler's spell goes out first.
TEST_CASE("a repeated craft is cast again after its UNIT_SPELLCAST_SUCCEEDED", "[replay][playtest]") {
    constexpr uint32_t kRecipe = 2329;
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    gh.spellNameCacheRef()[kRecipe].name = "Recipe";
    std::vector<std::string> heard;
    gh.setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event == "UNIT_SPELLCAST_SUCCEEDED" || event == "UPDATE_TRADESKILL_RECAST") heard.push_back(event);
    });
    gh.startCraftQueue(kRecipe, 2);
    s.receive(playerSpell(Opcode::SMSG_SPELL_START, 1, kRecipe, 0, 3000));
    heard.clear();
    s.receive(playerSpell(Opcode::SMSG_SPELL_GO, 1, kRecipe, 0, 0));
    CHECK(heard == std::vector<std::string>{"UNIT_SPELLCAST_SUCCEEDED", "UPDATE_TRADESKILL_RECAST"});
    CHECK(gh.getCraftQueueRemaining() == 1);
    gh.setAddonEventCallback({});
}

// 0x00751150: environmental damage to the unit the combat text follows raises
// COMBAT_TEXT_UPDATE - RESIST, else ABSORB, else DAMAGE.
TEST_CASE("environmental damage says its combat text", "[replay][playtest]") {
    using wowee::game::combat_log::Arg;
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    // The log announces a record once its names are known.
    wowee::network::Packet name(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
    name.writePackedGuid(Session::kPlayerGuid);
    name.writeUInt8(0);
    name.writeString("Locki");
    name.writeString("");
    for (int i = 0; i < 4; ++i) name.writeUInt8(i == 0 ? 2 : 0);
    s.receive(name);
    gh.setCombatTextUnit(Session::kPlayerGuid);
    std::vector<std::vector<Arg>> heard;
    gh.setAddonEventValuesCallback([&](const std::string& event, const std::vector<Arg>& args) {
        if (event == "COMBAT_TEXT_UPDATE") heard.push_back(args);
    });
    const auto env = [&](uint32_t damage, uint32_t absorbed, uint32_t resisted) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ENVIRONMENTAL_DAMAGE_LOG));
        p.writeUInt64(Session::kPlayerGuid);
        p.writeUInt8(3);   // lava
        p.writeUInt32(damage);
        p.writeUInt32(absorbed);
        p.writeUInt32(resisted);
        s.receive(p);
        return std::exchange(heard, {});
    };
    CHECK(env(20, 0, 0) == std::vector<std::vector<Arg>>{{Arg::str("DAMAGE"), Arg::num(20)}});
    CHECK(env(20, 5, 0) == std::vector<std::vector<Arg>>{{Arg::str("ABSORB"), Arg::num(20), Arg::num(5)}});
    CHECK(env(20, 5, 7) == std::vector<std::vector<Arg>>{{Arg::str("RESIST"), Arg::num(20), Arg::num(7)}});
    gh.setCombatTextUnit(0);
    CHECK(env(20, 0, 0).empty());
    gh.setAddonEventValuesCallback({});
}

// 0x006da3c0 (honor) and 0x006da430 (arena points) are two watchers, each
// raising HONOR_CURRENCY_UPDATE and CURRENCY_DISPLAY_UPDATE.
TEST_CASE("each currency counter says its own currency events", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    int honor = 0, display = 0;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        honor += event == "HONOR_CURRENCY_UPDATE";
        display += event == "CURRENCY_DISPLAY_UPDATE";
    });
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FIELD_HONOR_CURRENCY, 10},
                                                           {UF::PLAYER_FIELD_ARENA_CURRENCY, 5}}));
    CHECK(honor == 2);
    CHECK(display == 2);
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FIELD_HONOR_CURRENCY, 12}}));
    CHECK(honor == 3);
    CHECK(display == 3);
    // T611: a currency token slot (118-149) that holds another item or none
    // says CURRENCY_DISPLAY_UPDATE once, whatever the item's object is doing
    // (0x005d9790: `slot - 0x76 < 0x20` -> 0x005b0660); nothing else moving,
    // nothing.
    const uint16_t token = static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_FIELD_INV_SLOT_HEAD) + 2 * 0x76);
    const auto put = [&](uint64_t guid) {
        s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                          {{token, static_cast<uint32_t>(guid)},
                                           {static_cast<uint16_t>(token + 1), static_cast<uint32_t>(guid >> 32)}}));
    };
    put(0x4000000000000E01ull);
    CHECK(display == 4);
    put(0x4000000000000E01ull);
    CHECK(display == 4);
    put(0);
    CHECK(display == 5);
    put(0x4000000000000E02ull);
    CHECK(display == 6);
    CHECK(honor == 3);
    s.handler().setAddonEventCallback({});
}

// 0x0055bdc0 case 0x363: LFG_ROLE_CHECK_UPDATE before an aborted check's
// line; SMSG_GROUP_UNINVITE (0x006cbe10) drops a beginning role check
// (0x0055b120: LFG_ROLE_CHECK_HIDE) before CANCEL_SUMMON.
TEST_CASE("a role check's update comes before its abort, and an uninvite drops it", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    std::vector<std::string> heard;
    gh.setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event.rfind("LFG_ROLE_CHECK", 0) == 0 || event == "CANCEL_SUMMON")
            heard.push_back(event + "@" + std::to_string(gh.getChatHistory().size()));
    });
    const auto check = [&](uint32_t state) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_LFG_ROLE_CHECK_UPDATE));
        p.writeUInt32(state);
        p.writeUInt8(0);
        p.writeUInt8(0);   // no dungeons
        p.writeUInt8(1);
        p.writeUInt64(Session::kPlayerGuid);
        p.writeUInt8(0);
        p.writeUInt32(0);
        p.writeUInt8(80);
        s.receive(p);
    };
    check(5);   // aborted
    const size_t lines = gh.getChatHistory().size();
    REQUIRE(lines >= 1);
    CHECK(heard == std::vector<std::string>{"LFG_ROLE_CHECK_UPDATE@" + std::to_string(lines - 1),
                                            "LFG_ROLE_CHECK_HIDE@" + std::to_string(lines)});
    check(2);   // beginning, the player has not chosen
    heard.clear();
    s.receive(wowee::network::Packet(wowee::game::wireOpcode(Opcode::SMSG_GROUP_UNINVITE)));
    REQUIRE(heard.size() == 2);
    CHECK(heard[0].rfind("LFG_ROLE_CHECK_HIDE@", 0) == 0);
    CHECK(heard[1].rfind("CANCEL_SUMMON@", 0) == 0);
    gh.setAddonEventCallback({});
}

// 0x006d8870 :7139-7146: a list that makes a group asks the dungeon finder's
// status (0x00559310: CMSG_LFG_GET_STATUS, LFG_UPDATE); PLAYER_ROLES_ASSIGNED
// only when the player's own roles byte changed (0x00bd198a).
TEST_CASE("a group list asks the finder status when a group forms, roles only when changed",
          "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    s.setConnected(true);
    auto& gh = s.handler();
    int roles = 0, lfg = 0;
    gh.setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        roles += event == "PLAYER_ROLES_ASSIGNED";
        lfg += event == "LFG_UPDATE";
    });
    const auto list = [&](uint32_t counter, uint8_t ownRoles) {
        wowee::network::Packet g(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
        g.writeUInt8(0);
        g.writeUInt8(0);
        g.writeUInt8(0);
        g.writeUInt8(ownRoles);
        g.writeUInt64(0x1234);
        g.writeUInt32(counter);
        g.writeUInt32(1);
        g.writeString("Nah");
        g.writeUInt64(0x1001);
        for (int i = 0; i < 4; ++i) g.writeUInt8(i == 0 ? 1 : 0);
        g.writeUInt64(Session::kPlayerGuid);
        for (int i = 0; i < 12; ++i) g.writeUInt8(0);
        s.receive(g);
    };
    list(1, 0);
    CHECK(s.sent().of(Opcode::CMSG_LFG_GET_STATUS).size() == 1);
    CHECK(lfg == 1);
    CHECK(roles == 0);
    list(2, 0);
    CHECK(s.sent().of(Opcode::CMSG_LFG_GET_STATUS).size() == 1);
    CHECK(lfg == 1);
    CHECK(roles == 0);
    list(3, 2);
    CHECK(roles == 1);
    list(4, 2);
    CHECK(roles == 1);
    gh.setAddonEventCallback({});
}

// 0x005248e0 from the group list (0x006d8870 :7144) and from the emptier
// 0x0052d6e0(1) (:10378): a difficulty line when the one in force changed.
// The party's dungeon difficulty is in force with a party slot filled
// (0x005138d0); the group's raid difficulty only with a raid roster
// (0x00513900), so a party's leaves the player's own.
TEST_CASE("joining and leaving a party says the dungeon difficulty that changed", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    const auto lines = [&](const char* what) {
        size_t n = 0;
        for (const auto& m : gh.getChatHistory()) n += m.message.find(what) != std::string::npos ? 1u : 0u;
        return n;
    };
    const auto list = [&](uint32_t counter, uint8_t dungeon, uint8_t raid) {
        wowee::network::Packet g(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
        g.writeUInt8(0);
        g.writeUInt8(0);
        g.writeUInt8(0);
        g.writeUInt8(0);
        g.writeUInt64(0x1234);
        g.writeUInt32(counter);
        g.writeUInt32(1);
        g.writeString("Nah");
        g.writeUInt64(0x1001);
        for (int i = 0; i < 4; ++i) g.writeUInt8(i == 0 ? 1 : 0);
        g.writeUInt64(Session::kPlayerGuid);
        g.writeUInt8(0);    // loot method
        g.writeUInt64(0);   // looter
        g.writeUInt8(2);    // threshold
        g.writeUInt8(dungeon);
        g.writeUInt8(raid);
        g.writeUInt8(0);    // the player's difficulty
        s.receive(g);
    };
    list(1, 1, 1);
    CHECK(lines("Dungeon difficulty set to") == 1);
    CHECK(lines("Raid Difficulty set to") == 0);
    CHECK(gh.getDungeonDifficulty().first == 1);
    CHECK(gh.getRaidDifficulty().first == 0);
    list(2, 1, 1);
    CHECK(lines("Dungeon difficulty set to") == 1);
    s.receive(wowee::network::Packet(wowee::game::wireOpcode(Opcode::SMSG_GROUP_UNINVITE)));
    CHECK(lines("Dungeon difficulty set to") == 2);
    CHECK(gh.getDungeonDifficulty().first == 0);
}

// T601: 0x0074f720 names a pet from the pet name cache by its number
// (0x0067ea30), the record holding while its timestamp is the unit's. A pet
// re-created with a new guid (each teleport) keeps its number and is named
// at once - not by its creature's name.
TEST_CASE("the combat log names a re-created pet by its number", "[replay][playtest]") {
    using wowee::game::combat_log::Arg;
    constexpr uint64_t kOld = 0xF14000000600009Dull, kNew = 0xF14000000600009Eull;
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    const auto pet = [&](uint64_t guid) {
        s.receive(UpdateObject().create(guid, wowee::game::ObjectType::UNIT,
                                        {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                         {UF::UNIT_FIELD_PETNUMBER, 6}, {UF::UNIT_FIELD_PET_NAME_TIMESTAMP, 5}}));
    };
    const auto answer = [&](const char* name, uint32_t stamp) {
        REQUIRE_FALSE(s.sent().of(Opcode::CMSG_PET_NAME_QUERY).empty());
        wowee::network::Packet a(wowee::game::wireOpcode(Opcode::SMSG_PET_NAME_QUERY_RESPONSE));
        a.writeUInt32(s.sent().of(Opcode::CMSG_PET_NAME_QUERY).back().readUInt32());
        a.writeString(name);
        a.writeUInt32(stamp);
        a.writeUInt8(0);
        s.receive(a);
    };
    pet(kOld);
    gh.getSpellHandler()->requestPetName(kOld);
    answer("Karuri", 5);
    pet(kNew);
    // The unit's own name too (00720000.c:7791-7806): by number, at its timestamp.
    const std::string* own = gh.getSpellHandler()->ownPetName(kNew);
    REQUIRE(own != nullptr);
    CHECK(*own == "Karuri");
    auto unit = std::dynamic_pointer_cast<wowee::game::Unit>(gh.getEntityManager().getEntity(kNew));
    REQUIRE(unit);
    unit->setName("Wichtel");
    std::vector<std::string> names;
    gh.setCombatLogEventCallback([&](const std::vector<Arg>& args, bool) {
        if (args.size() > 6) names.push_back(args[6].text);
    });
    const auto lava = [&] {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ENVIRONMENTAL_DAMAGE_LOG));
        p.writeUInt64(kNew);
        p.writeUInt8(3);
        p.writeUInt32(20);
        p.writeUInt32(0);
        p.writeUInt32(0);
        s.receive(p);
    };
    const size_t asked = s.sent().of(Opcode::CMSG_PET_NAME_QUERY).size();
    lava();
    CHECK(names == std::vector<std::string>{"Karuri"});
    CHECK(s.sent().of(Opcode::CMSG_PET_NAME_QUERY).size() == asked);
    // Renamed: another timestamp drops the record, asks again and waits.
    s.receive(UpdateObject().values(kNew, {{UF::UNIT_FIELD_PET_NAME_TIMESTAMP, 6}}));
    CHECK(gh.getSpellHandler()->ownPetName(kNew) == nullptr);
    lava();
    CHECK(names.size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_PET_NAME_QUERY).size() == asked + 1);
    answer("Karu", 6);
    CHECK(names == std::vector<std::string>{"Karuri", "Karu"});
    gh.setCombatLogEventCallback({});
}

// The fourth argument was the spell's id, not the count the cast bar holds it
// against, and an interrupted cast's bar filled up and flashed.
TEST_CASE("a cast's events carry its count", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& fireball = s.handler().spellNameCacheRef()[kFireball];
    fireball.name = "Fireball";
    fireball.interruptFlags = 0x1;
    CastEvents events(s);
    using Heard = std::vector<std::string>;

    // An instant's start is no cast shown.
    s.receive(playerSpell(Opcode::SMSG_SPELL_START, 3, kFireball, 0, 0));
    CHECK(events.take().empty());
    s.receive(playerSpell(Opcode::SMSG_SPELL_GO, 3, kFireball, 0, 0));
    CHECK(events.take() == Heard{"SUCCEEDED Fireball 3"});

    s.receive(playerSpell(Opcode::SMSG_SPELL_START, 4, kFireball, 0, 3000));
    CHECK(events.take() == Heard{"START Fireball 4"});

    SECTION("pressed again, it goes on") {
        s.receive(castFailed(5, kFireball, kInProgress));
        CHECK(events.take() == Heard{"FAILED_QUIET Fireball 5"});
        CHECK(s.handler().isCasting());
        s.receive(playerSpell(Opcode::SMSG_SPELL_GO, 4, kFireball, 0, 0));
        CHECK(events.take() == Heard{"SUCCEEDED Fireball 4", "STOP Fireball 4"});
    }
    SECTION("a step interrupts it, once") {
        s.handler().sendMovement(Opcode::MSG_MOVE_START_BACKWARD);
        CHECK(events.take() == Heard{"INTERRUPTED Fireball 4", "STOP Fireball 4"});
        CHECK_FALSE(s.handler().isCasting());
        CHECK(s.sent().of(Opcode::CMSG_CANCEL_CAST).size() == 1);
        // The server's own say ends nothing more.
        s.receive(castFailed(4, kFireball, kInterrupted));
        s.receive(spellFailure(Opcode::SMSG_SPELL_FAILURE, 4, kFireball, kInterrupted));
        CHECK(events.take() == Heard{"INTERRUPTED Fireball 4", "INTERRUPTED Fireball 4"});
    }
    SECTION("the server interrupts it") {
        s.receive(spellFailure(Opcode::SMSG_SPELL_FAILURE, 4, kFireball, kInterrupted));
        CHECK(events.take() == Heard{"INTERRUPTED Fireball 4", "STOP Fireball 4"});
        CHECK_FALSE(s.handler().isCasting());
    }
    SECTION("stopped by hand") {
        s.handler().cancelCast();
        CHECK(events.take() == Heard{"FAILED_QUIET Fireball 4", "STOP Fireball 4"});
    }
    // 0x00401480 / 0x00520fe0 -> 0x00809ac0: the player's own casts go, the
    // server told of the one with a cast time.
    SECTION("a far teleport cancels it") {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_TRANSFER_PENDING));
        p.writeUInt32(571);
        s.receive(p);
        CHECK(events.take() == Heard{"FAILED_QUIET Fireball 4", "STOP Fireball 4"});
        CHECK_FALSE(s.handler().isCasting());
        CHECK(s.sent().of(Opcode::CMSG_CANCEL_CAST).size() == 1);
    }
    SECTION("losing control cancels it") {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CLIENT_CONTROL_UPDATE));
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt8(0);
        s.receive(p);
        CHECK(events.take() == Heard{"FAILED_QUIET Fireball 4", "STOP Fireball 4"});
        CHECK_FALSE(s.handler().isCasting());
        CHECK(s.sent().of(Opcode::CMSG_CANCEL_CAST).size() == 1);
    }
}

// A failure ended the channel without a word, and its bar ran on.
TEST_CASE("a channel is ended by its update", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    constexpr uint32_t kRain = 5740;
    s.handler().spellNameCacheRef()[kRain].name = "Rain";
    CastEvents events(s);
    using Heard = std::vector<std::string>;

    wowee::network::Packet start(wowee::game::wireOpcode(Opcode::MSG_CHANNEL_START));
    start.writePackedGuid(Session::kPlayerGuid);
    start.writeUInt32(kRain);
    start.writeUInt32(8000);
    s.receive(start);
    CHECK(events.take() == Heard{"CHANNEL_START Rain 0"});
    s.handler().cancelCast();
    CHECK(events.take().empty());
    s.receive(castFailed(7, kRain, kInterrupted));
    s.receive(spellFailure(Opcode::SMSG_SPELL_FAILURE, 7, kRain, kInterrupted));
    CHECK(events.take() == Heard{"INTERRUPTED Rain 7", "INTERRUPTED Rain 7"});
    CHECK(s.handler().isChanneling());
    wowee::network::Packet end(wowee::game::wireOpcode(Opcode::MSG_CHANNEL_UPDATE));
    end.writePackedGuid(Session::kPlayerGuid);
    end.writeUInt32(0);
    s.receive(end);
    CHECK(events.take() == Heard{"CHANNEL_STOP Rain 0"});
    CHECK_FALSE(s.handler().isChanneling());
}

// T161/T522: the two hours (0x1c20) to hand a thing back run on from the
// played time at the purchase, the answer's last field (0x005d8d80).
TEST_CASE("how long a thing can be handed back", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    constexpr uint64_t kItem = 0x4000000000000123ull;
    CHECK(s.handler().itemRefundLeft(kItem) == 0);
    const auto answer = [&](uint32_t atPurchase) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ITEM_REFUND_INFO_RESPONSE));
        p.writeUInt64(kItem);
        for (int i = 0; i < 3 + 10; ++i) p.writeUInt32(0);
        p.writeUInt32(0);
        p.writeUInt32(atPurchase);
        s.receive(p);
    };
    // 0x006d1650 keeps it on the item object: none, nothing kept.
    answer(100);
    CHECK(s.handler().itemRefundLeft(kItem) == 0);
    s.handler().onlineItemsRef()[kItem] = {};
    // The played time not known yet counts as 0 (0x006cf440).
    answer(100);
    CHECK(s.handler().itemRefundLeft(kItem) == 7300);
    wowee::network::Packet played(wowee::game::wireOpcode(Opcode::SMSG_PLAYED_TIME));
    played.writeUInt32(1250000);
    played.writeUInt32(1000);
    played.writeUInt8(0);
    s.receive(played);
    answer(1250000 - 100);
    CHECK(s.handler().itemRefundLeft(kItem) >= 7098);
    CHECK(s.handler().itemRefundLeft(kItem) <= 7100);
    answer(1250000 - 7200);
    CHECK(s.handler().itemRefundLeft(kItem) == 0);
}

// 0x0056fff0: an attached item asks MAIL_LOCK_SEND_ITEMS only with its refund
// record inside the window and no enchant on it (0x00708ac0); an item without
// a record asks nothing and nothing is queried.
TEST_CASE("a mailed item warns of its refund only from its record", "[replay][playtest]") {
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    constexpr uint64_t kItem = 0x4000000000000124ull;
    wowee::network::Packet info(wowee::game::wireOpcode(Opcode::SMSG_ITEM_QUERY_SINGLE_RESPONSE));
    info.writeUInt32(29434);
    for (int i = 0; i < 3; ++i) info.writeUInt32(0);
    info.writeString("Badge Thing");
    for (int i = 0; i < 3; ++i) info.writeString("");
    for (int i = 0; i < 160; ++i) info.writeUInt32(0);
    s.receive(info);
    wowee::game::ItemDef item;
    item.guid = kItem;
    item.itemId = 29434;
    item.name = "Badge Thing";
    item.stackCount = 1;
    s.handler().getInventory().setBackpackSlot(0, item);
    s.handler().backpackSlotGuidsRef()[0] = kItem;
    s.handler().onlineItemsRef()[kItem].entry = 29434;
    int locks = 0;
    s.handler().setAddonEventCallback([&](const std::string& ev, const std::vector<std::string>&) {
        if (ev == "MAIL_LOCK_SEND_ITEMS") ++locks;
    });
    const size_t asked = s.sent().of(Opcode::CMSG_ITEM_REFUND_INFO).size();
    REQUIRE(s.handler().attachItemFromBackpack(0, 0));
    CHECK(locks == 0);
    CHECK(s.sent().of(Opcode::CMSG_ITEM_REFUND_INFO).size() == asked);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ITEM_REFUND_INFO_RESPONSE));
    p.writeUInt64(kItem);
    for (int i = 0; i < 3 + 10; ++i) p.writeUInt32(0);
    p.writeUInt32(0);
    p.writeUInt32(100);
    s.receive(p);
    REQUIRE(s.handler().itemRefundLeft(kItem) > 0);
    REQUIRE(s.handler().attachItemFromBackpack(0, 0));
    CHECK(locks == 1);
    // While that question waits (0x00beb1b8) nothing is attached: 0x0056fff0
    // refuses with ERR_CLIENT_LOCKED_OUT. Answered, attaching goes on.
    CHECK_FALSE(s.handler().attachItemFromBackpack(0, 0));
    CHECK(locks == 1);
    REQUIRE(s.handler().getInventoryHandler()->takeMailLockQuestion());
    // A gem in the second socket (slot 3): no warning any more.
    s.handler().onlineItemsRef()[kItem].enchantIds[3] = 3448;
    REQUIRE(s.handler().attachItemFromBackpack(0, 0));
    CHECK(locks == 1);
    s.handler().setAddonEventCallback({});
}

// 0x0056fff0: conjured is the template's ItemFlags 0x2, not ITEM_FIELD_FLAGS.
TEST_CASE("a conjured item is the template's to say, for the mail", "[replay][playtest]") {
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    constexpr uint64_t kWater = 0x4000000000000125ull, kPlain = 0x4000000000000126ull;
    const auto answer = [&](uint32_t entry, uint32_t flags) {
        wowee::network::Packet info(wowee::game::wireOpcode(Opcode::SMSG_ITEM_QUERY_SINGLE_RESPONSE));
        info.writeUInt32(entry);
        for (int i = 0; i < 3; ++i) info.writeUInt32(0);
        info.writeString("Thing");
        for (int i = 0; i < 3; ++i) info.writeString("");
        for (int i = 0; i < 160; ++i) info.writeUInt32(i == 2 ? flags : 0u);
        s.receive(info);
    };
    answer(8079, 0x2u);
    answer(8080, 0u);
    const auto put = [&](int slot, uint64_t guid, uint32_t entry) {
        wowee::game::ItemDef item;
        item.guid = guid;
        item.itemId = entry;
        item.name = "Thing";
        item.stackCount = 1;
        s.handler().getInventory().setBackpackSlot(slot, item);
        s.handler().backpackSlotGuidsRef()[slot] = guid;
        s.handler().onlineItemsRef()[guid].entry = entry;
    };
    put(0, kWater, 8079);
    put(1, kPlain, 8080);
    CHECK_FALSE(s.handler().attachItemFromBackpack(0, 0));
    // A field flag 0x2 on the item itself does not make it conjured.
    s.handler().onlineItemsRef()[kPlain].flags = 0x2u;
    CHECK(s.handler().attachItemFromBackpack(1, 0));
}

// T292: the state of a way out of a seat, written as the world was left, stayed.
TEST_CASE("a seat's state goes with the world", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& roster = s.handler().vehicleRoster();
    roster.setSeatState(Session::kPlayerGuid, 4);
    CHECK(s.handler().heldBySeat(Session::kPlayerGuid));
    roster.forgetSeatStates();
    CHECK(roster.seatState(Session::kPlayerGuid) == 0);
    CHECK_FALSE(s.handler().heldBySeat(Session::kPlayerGuid));
}

// T293: 0x0051fde0: every window closes as its object is walked away from or goes, not four of them.
TEST_CASE("a window closes as its object is left", "[replay][playtest]") {
    constexpr uint64_t kBanker = 0xF130000CED000077ull;
    Session s;
    s.setConnected(true);
    s.handler().setFactionTemplates({{35u, {.id = 35, .faction = 31, .factionGroup = 1, .friendGroup = 1}}});
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100},
                   {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}});
    s.receive(replay::UpdateObject().create(kBanker, wowee::game::ObjectType::UNIT,
                                            {{UF::UNIT_FIELD_HEALTH, 100},
                                             {UF::UNIT_NPC_FLAGS, 0x20001u},
                                             {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}}));
    const auto banker = s.handler().getEntityManager().getEntity(kBanker);
    REQUIRE(banker);
    const auto& me = s.handler().playerMovementInfo();
    const auto open = [&] {
        banker->setPosition(me.x + 3.0f, me.y, me.z, 0.0f);
        wowee::network::Packet bank(wowee::game::wireOpcode(Opcode::SMSG_SHOW_BANK));
        bank.writeUInt64(kBanker);
        s.receive(bank);
        REQUIRE(s.handler().isBankOpen());
    };
    open();
    s.handler().update(0.016f);
    CHECK(s.handler().isBankOpen());
    // Its combat reach (descriptor +0xf0) and four yards.
    banker->setPosition(me.x + 9.0f, me.y, me.z, 0.0f);
    s.handler().update(0.016f);
    CHECK_FALSE(s.handler().isBankOpen());
    open();
    std::static_pointer_cast<wowee::game::Unit>(banker)->setCombatReach(3.0f);
    banker->setPosition(me.x + 6.5f, me.y, me.z, 0.0f);
    s.handler().update(0.016f);
    CHECK(s.handler().isBankOpen());
    std::static_pointer_cast<wowee::game::Unit>(banker)->setCombatReach(0.0f);
    banker->setPosition(me.x + 9.0f, me.y, me.z, 0.0f);
    s.handler().update(0.016f);
    CHECK_FALSE(s.handler().isBankOpen());
    // No longer one that is spoken to.
    open();
    s.receive(replay::UpdateObject().values(kBanker, {{UF::UNIT_FIELD_FLAGS, 0x2000000u}}));
    s.handler().update(0.016f);
    CHECK_FALSE(s.handler().isBankOpen());
    s.receive(replay::UpdateObject().values(kBanker, {{UF::UNIT_FIELD_FLAGS, 0u}}));
    // Gone.
    open();
    wowee::network::Packet gone(wowee::game::wireOpcode(Opcode::SMSG_DESTROY_OBJECT));
    gone.writeUInt64(kBanker);
    gone.writeUInt8(0);
    s.receive(gone);
    s.handler().update(0.016f);
    CHECK_FALSE(s.handler().isBankOpen());
}

// T538: measured from the player object (0x0051feef), where a rider sits -
// not from the movement the client sends, which on a driven vehicle is the
// vehicle's.
TEST_CASE("a window is measured from where the player object is", "[replay][playtest]") {
    constexpr uint64_t kBanker = 0xF130000CED000079ull;
    Session s;
    s.setConnected(true);
    s.handler().setFactionTemplates({{35u, {.id = 35, .faction = 31, .factionGroup = 1, .friendGroup = 1}}});
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100},
                   {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}});
    s.receive(replay::UpdateObject().create(kBanker, wowee::game::ObjectType::UNIT,
                                            {{UF::UNIT_FIELD_HEALTH, 100},
                                             {UF::UNIT_NPC_FLAGS, 0x20001u},
                                             {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}}));
    const auto banker = s.handler().getEntityManager().getEntity(kBanker);
    const auto self = s.handler().getEntityManager().getEntity(Session::kPlayerGuid);
    REQUIRE(banker);
    REQUIRE(self);
    const auto& me = s.handler().playerMovementInfo();
    self->setPosition(me.x + 40.0f, me.y, me.z, 0.0f);
    banker->setPosition(me.x + 41.0f, me.y, me.z, 0.0f);
    wowee::network::Packet bank(wowee::game::wireOpcode(Opcode::SMSG_SHOW_BANK));
    bank.writeUInt64(kBanker);
    s.receive(bank);
    REQUIRE(s.handler().isBankOpen());
    s.handler().update(0.016f);
    CHECK(s.handler().isBankOpen());
}

// T294:0x00524010: a ghost by a battleground's spirit guide asks it and is let go of by it.
TEST_CASE("a ghost takes the spirit guide it comes to", "[replay][playtest]") {
    constexpr uint64_t kGuide = 0xF1300033B7000078ull;
    Session s;
    s.handler().setFactionTemplates({{35u, {.id = 35, .faction = 31, .factionGroup = 1, .friendGroup = 1}}});
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 1},
                   {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::UNIT_FIELD_FACTIONTEMPLATE, 35},
                   {UF::PLAYER_FLAGS, 0x10u}});
    s.receive(replay::UpdateObject().create(kGuide, wowee::game::ObjectType::UNIT,
                                            {{UF::UNIT_FIELD_HEALTH, 100},
                                             {UF::UNIT_NPC_FLAGS, 0x8001u},
                                             {UF::UNIT_FIELD_FLAGS, 0x80000340u},
                                             {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}}));
    auto& gh = s.handler();
    const auto guide = gh.getEntityManager().getEntity(kGuide);
    REQUIRE(guide);
    const auto& me = gh.playerMovementInfo();
    const auto asked = [&] { return s.sent().of(Opcode::CMSG_AREA_SPIRIT_HEALER_QUERY).size(); };
    const auto cancelled = [&] { return s.sent().of(Opcode::CMSG_CANCEL_AURA).size(); };
    const auto at = [&](float yards) {
        guide->setPosition(me.x + yards, me.y, me.z, 0.0f);
        gh.stepSpiritGuide();
    };
    REQUIRE(gh.isPlayerGhost());
    REQUIRE(gh.unitMayAssist(kGuide, Session::kPlayerGuid));
    REQUIRE_FALSE(gh.unitMayAssist(Session::kPlayerGuid, kGuide));
    at(21.0f);
    CHECK(asked() == 0);
    at(19.0f);
    CHECK(asked() == 1);
    CHECK(gh.getAreaSpiritHealerGuid() == kGuide);
    at(21.5f);
    CHECK(asked() == 1);
    // Its answer.
    int inRange = 0;
    wowee::network::Packet time(wowee::game::wireOpcode(Opcode::SMSG_AREA_SPIRIT_HEALER_TIME));
    time.writeUInt64(kGuide);
    time.writeUInt32(20000);
    gh.setAddonEventCallback([&](const std::string& e, const auto&) { inRange += e == "AREA_SPIRIT_HEALER_IN_RANGE"; });
    s.receive(time);
    CHECK(inRange == 1);
    CHECK(cancelled() == 0);
    // T297: it runs down, in whole seconds (0x00516b90).
    CHECK(gh.getAreaSpiritHealerTime() == 20);
    wowee::core::advanceTestClock(6.5);
    CHECK(gh.getAreaSpiritHealerTime() == 13);
    wowee::core::advanceTestClock(20.0);
    CHECK(gh.getAreaSpiritHealerTime() == 0);
    at(22.5f);
    CHECK(gh.getAreaSpiritHealerGuid() == 0);
    CHECK(cancelled() == 1);
    // An answer of one the ghost is not at is nothing.
    s.receive(time);
    CHECK(inRange == 1);
    // Alive again.
    at(5.0f);
    CHECK(asked() == 2);
    s.receive(replay::UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FLAGS, 0u}}));
    gh.stepSpiritGuide();
    CHECK(gh.getAreaSpiritHealerGuid() == 0);
    gh.setAddonEventCallback({});
}

// T291: the teleport named the player and put the eye it moved there.
TEST_CASE("a teleport is the named unit's", "[replay][playtest]") {
    constexpr uint64_t kEye = 0xABull;
    Session s;
    spawnPlayer(s);
    s.receive(replay::UpdateObject().create(kEye, wowee::game::ObjectType::UNIT,
                                            {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_FLAGS, 0x1000000u}}));
    auto& gh = s.handler();
    const auto eye = gh.getEntityManager().getEntity(kEye);
    REQUIRE(eye);
    eye->setPosition(500.0f, 600.0f, 70.0f, 0.0f);
    s.receive(replay::UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FARSIGHT, static_cast<uint32_t>(kEye)}}));
    wowee::network::Packet control(wowee::game::wireOpcode(Opcode::SMSG_CLIENT_CONTROL_UPDATE));
    control.writePackedGuid(kEye);
    control.writeUInt8(1);
    s.receive(control);
    REQUIRE(gh.activeMover() == kEye);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::MSG_MOVE_TELEPORT_ACK));
    p.writePackedGuid(Session::kPlayerGuid);
    p.writeUInt32(3);
    p.writeUInt32(0);
    p.writeUInt16(0);
    p.writeUInt32(1000);
    for (float f : {-100.0f, 200.0f, 30.0f, 1.0f}) p.writeFloat(f);
    p.writeUInt32(0);
    s.receive(p);
    CHECK(gh.activeMover() == Session::kPlayerGuid);
    const glm::vec3 there = wowee::core::coords::serverToCanonical(glm::vec3(-100.0f, 200.0f, 30.0f));
    CHECK(gh.playerMovementInfo().x == Catch::Approx(there.x));
    CHECK(gh.playerMovementInfo().y == Catch::Approx(there.y));
    CHECK(eye->getX() == Catch::Approx(500.0f));
    CHECK(eye->getY() == Catch::Approx(600.0f));
}

// T519 (+0xa30 0x1000): a unit whose control is taken while it is charmed
// (0x0071c930(0) reads unit field +0x18, UNIT_FIELD_CHARMEDBY) is named like
// the player until that field changes at all (0x00728d60, its watcher) - also
// when it changes away and back to the same charmer.
TEST_CASE("a unit taken over while it is charmed is named like the player", "[replay][playtest]") {
    constexpr uint64_t kUnit = 0xACull, kOther = 0xADull;
    Session s;
    spawnPlayer(s);
    s.receive(replay::UpdateObject().create(kUnit, wowee::game::ObjectType::UNIT,
                                            {{UF::UNIT_FIELD_HEALTH, 100},
                                             {UF::UNIT_FIELD_CHARMEDBY, static_cast<uint32_t>(kOther)}}));
    auto* mh = s.handler().getMovementHandler();
    REQUIRE(mh);
    CHECK_FALSE(mh->namedLikePlayer(kUnit));
    wowee::network::Packet control(wowee::game::wireOpcode(Opcode::SMSG_CLIENT_CONTROL_UPDATE));
    control.writePackedGuid(kUnit);
    control.writeUInt8(0);
    s.receive(control);
    CHECK(mh->namedLikePlayer(kUnit));
    s.receive(replay::UpdateObject().values(kUnit, {{UF::UNIT_FIELD_CHARMEDBY, 0u}}));
    s.receive(replay::UpdateObject().values(kUnit, {{UF::UNIT_FIELD_CHARMEDBY, static_cast<uint32_t>(kOther)}}));
    CHECK_FALSE(mh->namedLikePlayer(kUnit));
    // Its UNIT_FIELD_CHARM is not the field.
    s.receive(control);
    CHECK(mh->namedLikePlayer(kUnit));
    s.receive(replay::UpdateObject().values(kUnit, {{UF::UNIT_FIELD_CHARM, 0x99u}}));
    CHECK(mh->namedLikePlayer(kUnit));
}

// U7: 0x005488f0. Wintergrasp's "next battle" stood still between the server's answers.
TEST_CASE("a world state's time left is drawn again every second", "[replay][playtest]") {
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    auto& gh = s.handler();
    wowee::game::world_state_ui::Row row;
    row.mapId = -1;
    row.type = 3;
    gh.setWorldStateUiRows({row});
    int fired = 0;
    size_t arguments = 0;
    gh.setAddonEventCallback([&](const std::string& e, const std::vector<std::string>& args) {
        if (e != "WORLD_STATE_UI_TIMER_UPDATE") return;
        ++fired;
        arguments += args.size();
    });
    const auto run = [&](double seconds) {
        fired = 0;
        for (double t = 0.0; t < seconds - 0.01; t += 0.1) {
            wowee::core::advanceTestClock(0.1);
            gh.tickWorldStateUi();
        }
        return fired;
    };
    wowee::core::advanceTestClock(2.0);
    gh.tickWorldStateUi();
    CHECK(fired == 1);
    const int five = run(5.0);
    CHECK(five >= 4);   // by tenths of a second
    CHECK(five <= 5);
    CHECK(arguments == 0);
    // The server's answer is none.
    fired = 0;
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_WORLD_STATE_UI_TIMER_UPDATE));
    answer.writeUInt32(1700000000u);
    s.receive(answer);
    CHECK(fired == 0);
    // Not while loading, and not without such a row.
    gh.setWorldLoadingProbe([] { return true; });
    CHECK(run(5.0) == 0);
    gh.setWorldLoadingProbe({});
    CHECK(run(5.0) >= 4);
    row.type = 0;
    gh.setWorldStateUiRows({row});
    CHECK(run(5.0) == 0);
    // Nor one of another place.
    row.type = 3;
    row.mapId = 489;
    gh.setWorldStateUiRows({row});
    CHECK(run(5.0) == 0);
    gh.setAddonEventCallback({});
}

// T300: 0x0058ce00: declining goes back to the giver's list - unless the page's
// own byte (activateAccept, 0x00c0d664) is set and the giver has no gossip:
// then the page only closes.
TEST_CASE("a quest declined goes back to its giver", "[replay][playtest]") {
    constexpr uint64_t kGiver = 0xF130000C43000080ull;
    const uint32_t npcFlags = GENERATE(0x3u, 0x2u);
    const bool gone = GENERATE(false, true);
    const uint8_t autoLaunched = GENERATE(uint8_t{0}, uint8_t{1});
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    s.receive(replay::UpdateObject().create(kGiver, wowee::game::ObjectType::UNIT,
                                            {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_NPC_FLAGS, npcFlags}}));
    auto& gh = s.handler();
    int finished = 0;
    gh.setAddonEventCallback([&](const std::string& e, const auto&) { finished += e == "QUEST_FINISHED"; });
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_QUEST_DETAILS));
    p.writeUInt64(kGiver);
    p.writeUInt64(0);
    p.writeUInt32(788);
    for (const char* t : {"Cutting Teeth", "Details", "Objectives"}) p.writeString(t);
    p.writeUInt8(autoLaunched);
    for (int i = 0; i < 80; ++i) p.writeUInt32(0);
    s.receive(p);
    REQUIRE(gh.isQuestDetailsOpen());
    const bool closesOnly = autoLaunched != 0 && (npcFlags & 1u) == 0;
    if (gone) {
        wowee::network::Packet away(wowee::game::wireOpcode(Opcode::SMSG_DESTROY_OBJECT));
        away.writeUInt64(kGiver);
        away.writeUInt8(0);
        s.receive(away);
    }
    const auto asked = [&](Opcode o) { return s.sent().of(o).size(); };
    const size_t gossips = asked(Opcode::CMSG_GOSSIP_HELLO), lists = asked(Opcode::CMSG_QUESTGIVER_HELLO);
    gh.leaveQuestPage();
    gh.leaveQuestPage();
    if (gone || closesOnly) {
        CHECK(asked(Opcode::CMSG_GOSSIP_HELLO) == gossips);
        CHECK(asked(Opcode::CMSG_QUESTGIVER_HELLO) == lists);
        CHECK(finished == 1);
        CHECK_FALSE(gh.isQuestDetailsOpen());
        gh.setAddonEventCallback({});
        return;
    }
    // Asked once; the page stays until it is answered.
    CHECK(asked(Opcode::CMSG_GOSSIP_HELLO) - gossips == (npcFlags & 1u));
    CHECK(asked(Opcode::CMSG_QUESTGIVER_HELLO) - lists == 1u - (npcFlags & 1u));
    CHECK(finished == 0);
    CHECK(gh.isQuestDetailsOpen());
    wowee::network::Packet gossip(wowee::game::wireOpcode(Opcode::SMSG_GOSSIP_MESSAGE));
    gossip.writeUInt64(kGiver);
    for (uint32_t v : {0u, 1u, 0u, 0u}) gossip.writeUInt32(v);
    s.receive(gossip);
    CHECK(finished == 1);
    CHECK_FALSE(gh.isQuestDetailsOpen());
    CHECK(gh.isGossipWindowOpen());
    gh.setAddonEventCallback({});
}

// T285: 0x0074b200 from the move's handler: what a seat's change says comes before the next
// packet. The bar of a turret came while the engine's was not let go of yet.
TEST_CASE("a change of seat is told of as its move comes", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    constexpr uint64_t kEngine = 0xF150008124000592ull, kTurret = 0xF15000812B000593ull;
    auto& roster = s.handler().vehicleRoster();
    std::vector<uint64_t> seats;
    s.handler().setVehicleSeatMovedCallback([&](uint64_t guid) {
        REQUIRE(guid == Session::kPlayerGuid);
        const auto seat = roster.passenger(guid);
        seats.push_back(seat ? seat->vehicleGuid : 0);
    });
    const auto move = [&](Opcode opcode, uint64_t vehicle, uint8_t seat) {
        wowee::network::Packet p(wowee::game::wireOpcode(opcode));
        p.writePackedGuid(Session::kPlayerGuid);
        if (vehicle != 0) {
            p.writePackedGuid(vehicle);
            p.writeUInt8(seat);
        }
        p.writeUInt8(0);
        for (int i = 0; i < 3; ++i) p.writeFloat(0.0f);
        p.writeUInt32(7);
        p.writeUInt8(1);   // a stop
        s.receive(p);
    };
    move(Opcode::SMSG_MONSTER_MOVE_TRANSPORT, kEngine, 0);
    move(Opcode::SMSG_MONSTER_MOVE_TRANSPORT, kEngine, 0);
    move(Opcode::SMSG_MONSTER_MOVE, 0, 0);
    move(Opcode::SMSG_MONSTER_MOVE_TRANSPORT, kTurret, 1);
    CHECK(seats == std::vector<uint64_t>{kEngine, 0, kTurret});
    s.handler().setVehicleSeatMovedCallback({});
}

// What is read of a packet is counted: too little or too much of it.
TEST_CASE("packets read short or past their end are counted", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    const auto wire = wowee::game::wireOpcode(Opcode::SMSG_TIME_SYNC_REQ);
    const auto row = [&] {
        for (const auto& r : s.handler().packetReads().odd())
            if (r.opcode == wire) return r;
        return wowee::network::PacketReads::Row{};
    };
    const auto send = [&](int bytes) {
        wowee::network::Packet p(wire);
        for (int i = 0; i < bytes; ++i) p.writeUInt8(0);
        s.receive(p);
    };
    send(4);
    CHECK(row().packets == 0);
    send(7);
    CHECK(row().leftOver == 1);
    CHECK(row().mostLeftOver == 3);
    CHECK(row().past == 0);
    CHECK(row().packets == 2);

    wowee::network::PacketReads reads;
    reads.note(1, 0, false);
    reads.note(2, 9, false);
    reads.note(2, 4, false);
    reads.note(3, 0, true);
    const auto odd = reads.odd();
    REQUIRE(odd.size() == 2);
    CHECK(odd[0].opcode == 3);
    CHECK(odd[1].opcode == 2);
    CHECK(odd[1].mostLeftOver == 9);
    wowee::network::Packet shortOne(5);
    shortOne.writeUInt16(1);
    (void)shortOne.readUInt16();
    CHECK_FALSE(shortOne.readPastEnd());
    (void)shortOne.readUInt8();
    CHECK(shortOne.readPastEnd());
}

// T161: ITEM_FIELD_GIFTCREATOR, for a wrapped item's tooltip.
TEST_CASE("who wrapped a gift is known", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    constexpr uint64_t kGift = 0x4000000000000321ull;
    s.receive(UpdateObject().create(
        kGift, wowee::game::ObjectType::ITEM, {{UF::OBJECT_FIELD_ENTRY, 5043}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    CHECK(s.handler().getItemGiftCreatorByGuid(kGift) == 0);
    s.receive(UpdateObject().create(kGift, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 5043},
                                     {UF::ITEM_FIELD_STACK_COUNT, 1},
                                     {UF::ITEM_FIELD_GIFTCREATOR, 0x42}}));
    CHECK(s.handler().getItemGiftCreatorByGuid(kGift) == 0x42);
}

// 0x00716af0 -> 0x007169a0(data, 0): SMSG_MULTIPLE_MOVES leads with a word, then
// size-byte / u16-opcode sub-packets, each through the whole message table.
TEST_CASE("a batch of moves is a word and then whatever packets it holds (0x007169a0)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback(
        [&](const std::string& name, const std::vector<std::string>&) { events.push_back(name); });
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_MULTIPLE_MOVES));
    p.writeUInt32(0x0102);   // not a sub-packet's size
    for (int i = 0; i < 2; ++i) {
        p.writeUInt8(2);
        p.writeUInt16(wowee::game::wireOpcode(Opcode::SMSG_LOGOUT_CANCEL_ACK));
    }
    s.receive(p);
    CHECK(std::count(events.begin(), events.end(), "LOGOUT_CANCEL") == 2);
}

// 0x00716ad0 -> 0x007169a0(data, 1): the compressed form inflated, then the same
// sub-packets, any opcode, each through the whole message table - not only moves.
TEST_CASE("compressed moves hold whatever packets, each through the table (0x00716ad0)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback(
        [&](const std::string& name, const std::vector<std::string>&) { events.push_back(name); });
    std::vector<uint8_t> inner;
    for (int i = 0; i < 2; ++i) {
        const uint16_t op = wowee::game::wireOpcode(Opcode::SMSG_LOGOUT_CANCEL_ACK);
        inner.push_back(2);
        inner.push_back(static_cast<uint8_t>(op & 0xFF));
        inner.push_back(static_cast<uint8_t>(op >> 8));
    }
    uLongf packedSize = compressBound(static_cast<uLong>(inner.size()));
    std::vector<uint8_t> packed(packedSize);
    REQUIRE(compress(packed.data(), &packedSize, inner.data(), static_cast<uLong>(inner.size())) == Z_OK);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_COMPRESSED_MOVES));
    p.writeUInt32(static_cast<uint32_t>(inner.size()));
    for (uLongf i = 0; i < packedSize; ++i) p.writeUInt8(packed[i]);
    s.receive(p);
    CHECK(std::count(events.begin(), events.end(), "LOGOUT_CANCEL") == 2);
}

// A petition's answer is told by its number (0x005cea60); the guid in it is its owner's.
// Taken for the charter's, it was nobody's and the window did not open.
TEST_CASE("a charter's window opens with its petition", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    constexpr uint64_t kCharter = 0x4000000000000444ull;
    std::vector<std::string> events;
    s.handler().setAddonEventCallback(
        [&](const std::string& name, const std::vector<std::string>&) { events.push_back(name); });
    const auto shown = [&] { return std::count(events.begin(), events.end(), "PETITION_SHOW"); };
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_PETITION_SHOW_SIGNATURES));
    list.writeUInt64(kCharter);
    list.writeUInt64(Session::kPlayerGuid);
    list.writeUInt32(77);
    list.writeUInt8(0);
    s.receive(list);
    CHECK(s.sent().of(Opcode::CMSG_PETITION_QUERY).size() == 1);
    CHECK(shown() == 0);
    const auto answer = [&](uint32_t id, const char* name, uint32_t arena) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PETITION_QUERY_RESPONSE));
        p.writeUInt32(id);
        p.writeUInt64(Session::kPlayerGuid);
        p.writeString(name);
        p.writeUInt8(0);
        p.writeUInt32(9);
        p.writeUInt32(9);
        for (uint32_t v : {arena, 0u, 0u, 0u, 0u}) p.writeUInt32(v);
        p.writeUInt16(0);
        for (int i = 0; i < 3; ++i) p.writeUInt32(0);
        for (int i = 0; i < 10; ++i) p.writeUInt8(0);
        p.writeUInt32(0);
        p.writeUInt32(arena != 0 ? 1 : 0);   // +0x13bc, the type
        s.receive(p);
    };
    answer(78, "Another", 0);
    CHECK(shown() == 0);
    answer(77, "The Seven", 0);
    CHECK(shown() == 1);
    CHECK(s.handler().getPetitionInfo().guildName == "The Seven");
    CHECK(s.handler().getPetitionInfo().ownerGuid == Session::kPlayerGuid);

    // And its tooltip (T161): asked for once, then what it is.
    wowee::network::Packet item(wowee::game::wireOpcode(Opcode::SMSG_ITEM_QUERY_SINGLE_RESPONSE));
    item.writeUInt32(5863);
    for (int i = 0; i < 3; ++i) item.writeUInt32(0);
    item.writeString("Guild Charter");
    for (int i = 0; i < 3; ++i) item.writeString("");
    for (int i = 0; i < 160; ++i) item.writeUInt32(i == 2 ? 0x2000u : 0u);
    s.receive(item);
    auto& held = s.handler().onlineItemsRef()[kCharter];
    held.entry = 5863;
    held.permanentEnchantId = 79;
    held.signatures = 3;
    const size_t asked = s.sent().of(Opcode::CMSG_PETITION_QUERY).size();
    CHECK_FALSE(s.handler().charterFacts(kCharter, 5863));
    CHECK_FALSE(s.handler().charterFacts(kCharter, 5863));
    CHECK(s.sent().of(Opcode::CMSG_PETITION_QUERY).size() == asked + 1);
    answer(79, "Two of us", 2);
    const auto facts = s.handler().charterFacts(kCharter, 5863);
    REQUIRE(facts);
    CHECK(facts->title == "Two of us");
    CHECK(facts->arena);
    CHECK(facts->signatures == 3);
    CHECK(facts->ownerGuid == Session::kPlayerGuid);
    CHECK_FALSE(s.handler().charterFacts(kCharter, 5043));
    s.handler().setAddonEventCallback({});
}

// T279: 0x00741b60 -> 0x00740d30, case 0xc5: no counter before the movement.
TEST_CASE("another unit is where it is teleported to", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    constexpr uint64_t kBoss = 0xF1300010B3000036ull;
    s.receive(UpdateObject().create(kBoss, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}}));
    float movedTo[3] = {};
    uint32_t took = 99;
    s.handler().setCreatureMoveCallback([&](uint64_t guid, float x, float y, float z, uint32_t ms) {
        if (guid != kBoss) return;
        movedTo[0] = x;
        movedTo[1] = y;
        movedTo[2] = z;
        took = ms;
    });
    for (const uint32_t flags : {0u, static_cast<uint32_t>(MovementFlags::FORWARD)}) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::MSG_MOVE_TELEPORT));
        p.writePackedGuid(kBoss);
        p.writeUInt32(flags);
        p.writeUInt16(0);
        p.writeUInt32(1000);
        p.writeFloat(-76.75f);
        p.writeFloat(2152.5f);
        p.writeFloat(155.75f);
        p.writeFloat(1.5f);
        p.writeUInt32(0);   // fall time
        s.receive(p);
        const auto boss = s.handler().getEntityManager().getEntity(kBoss);
        REQUIRE(boss != nullptr);
        const glm::vec3 at = wowee::core::coords::serverToCanonical(glm::vec3(-76.75f, 2152.5f, 155.75f));
        CHECK(boss->getX() == at.x);
        CHECK(boss->getY() == at.y);
        CHECK(boss->getZ() == at.z);
        CHECK(movedTo[0] == at.x);
        CHECK(movedTo[1] == at.y);
        CHECK(took == 0);
        // From somewhere else once more.
        boss->setPosition(0.0f, 0.0f, 0.0f, 0.0f);
    }
}

// 0x00741b00 -> 0x007406a0 -> 0x006edbe0: another unit's speed message carries
// its movement, which lands (0x006ed990) besides the speed (0x0098a0b0).
TEST_CASE("another unit's speed message moves it as well", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    constexpr uint64_t kRider = 0x0000000000000777ull;
    s.receive(UpdateObject().create(kRider, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}}));
    float movedTo[2] = {};
    s.handler().setCreatureMoveCallback([&](uint64_t guid, float x, float y, float, uint32_t) {
        if (guid != kRider) return;
        movedTo[0] = x;
        movedTo[1] = y;
    });
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::MSG_MOVE_SET_RUN_SPEED));
    p.writePackedGuid(kRider);
    p.writeUInt32(0);
    p.writeUInt16(0);
    p.writeUInt32(1000);
    p.writeFloat(-76.75f);
    p.writeFloat(2152.5f);
    p.writeFloat(155.75f);
    p.writeFloat(1.5f);
    p.writeUInt32(0);   // fall time
    p.writeFloat(14.0f);
    s.receive(p);
    const auto rider = s.handler().getEntityManager().getEntity(kRider);
    REQUIRE(rider != nullptr);
    CHECK(rider->movementSpeeds().run == 14.0f);
    const glm::vec3 at = wowee::core::coords::serverToCanonical(glm::vec3(-76.75f, 2152.5f, 155.75f));
    CHECK(movedTo[0] == at.x);
    CHECK(movedTo[1] == at.y);
}

// A stop and a heartbeat went out after the acknowledgement, for a mover whose
// key was still down: the server had it stand while it ran on.
TEST_CASE("a teleport is answered with its acknowledgement alone", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    s.handler().sendMovement(Opcode::MSG_MOVE_START_FORWARD);
    REQUIRE(has(s, MovementFlags::FORWARD));
    const auto count = [&](Opcode op) { return s.sent().of(op).size(); };
    const size_t stops = count(Opcode::MSG_MOVE_STOP), beats = count(Opcode::MSG_MOVE_HEARTBEAT);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::MSG_MOVE_TELEPORT_ACK));
    p.writePackedGuid(Session::kPlayerGuid);
    p.writeUInt32(7);   // counter
    p.writeUInt32(0);   // flags
    p.writeUInt16(0);
    p.writeUInt32(1000);
    p.writeFloat(-300.0f);
    p.writeFloat(-2300.0f);
    p.writeFloat(10.0f);
    p.writeFloat(1.0f);
    p.writeUInt32(0);   // fall time
    // And it is an event of the mover's, which asks for the base animation: teleported out of
    // a fall onto the ground, the character went on falling on the spot (playtest T50).
    std::vector<Opcode> events;
    s.handler().setMoverEventCallback([&](Opcode op, uint32_t flags, bool) {
        if (op == Opcode::MSG_MOVE_TELEPORT_ACK) CHECK((flags & static_cast<uint32_t>(MovementFlags::FORWARD)) == 0);
        events.push_back(op);
    });
    s.receive(p);
    CHECK(events == std::vector<Opcode>{Opcode::MSG_MOVE_TELEPORT_ACK});
    s.handler().setMoverEventCallback({});
    CHECK(count(Opcode::MSG_MOVE_TELEPORT_ACK) == 1);
    CHECK(count(Opcode::MSG_MOVE_STOP) == stops);
    CHECK(count(Opcode::MSG_MOVE_HEARTBEAT) == beats);
    // What it did is over (0x0098ba90); the key starts it again.
    CHECK_FALSE(has(s, MovementFlags::FORWARD));
}

// T571: 0x0072d2d0 places the mover wherever the teleport says - a '.go zonexy'
// spot a few yards from (0, 0) on map 0 as well; WoWee refused it, and the
// realm and the client stood in two places.
TEST_CASE("a teleport near the origin of map 0 is obeyed (T571)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    s.handler().currentMapIdRef() = 0;
    const size_t acks = s.sent().of(Opcode::MSG_MOVE_TELEPORT_ACK).size();
    const size_t beats = s.sent().of(Opcode::MSG_MOVE_HEARTBEAT).size();
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::MSG_MOVE_TELEPORT_ACK));
    p.writePackedGuid(Session::kPlayerGuid);
    p.writeUInt32(3);   // counter
    p.writeUInt32(0);   // flags
    p.writeUInt16(0);
    p.writeUInt32(1000);
    p.writeFloat(0.67f);
    p.writeFloat(6.0f);
    p.writeFloat(74.58f);
    p.writeFloat(1.0f);
    p.writeUInt32(0);   // fall time
    s.receive(p);
    const glm::vec3 at = wowee::core::coords::serverToCanonical(glm::vec3(0.67f, 6.0f, 74.58f));
    CHECK(s.handler().movementInfoRef().x == Catch::Approx(at.x).margin(0.01f));
    CHECK(s.handler().movementInfoRef().y == Catch::Approx(at.y).margin(0.01f));
    CHECK(s.handler().movementInfoRef().z == Catch::Approx(at.z).margin(0.01f));
    CHECK(s.sent().of(Opcode::MSG_MOVE_TELEPORT_ACK).size() == acks + 1);
    CHECK(s.sent().of(Opcode::MSG_MOVE_HEARTBEAT).size() == beats);
}

// Event review: 12340 raises QUEST_LOG_UPDATE, the PARTY_* group, UNIT_AURA,
// MINIMAP_UPDATE_TRACKING, QUEST_POI_UPDATE and the like only through its
// queue (0x006143f0 / 0x00615020): each entry once however often it is asked
// for, raised at the frame's end (0x00614760) - a unit's with each of its
// tokens, the rest with no argument.
TEST_CASE("queued events are raised once a frame with their arguments (0x00614760)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        std::string line = name;
        for (const auto& a : args) line += " " + a;
        events.push_back(line);
    });
    auto& gh = s.handler();
    gh.fireAddonEvent("QUEST_LOG_UPDATE");
    gh.fireAddonEvent("UNIT_AURA", {"player"});
    gh.fireAddonEvent("PLAYER_MONEY");
    gh.fireAddonEvent("QUEST_LOG_UPDATE");
    gh.fireAddonEvent("UNIT_AURA", {"target"});
    gh.fireAddonEvent("UNIT_AURA", {"player"});
    gh.fireAddonEvent("PARTY_MEMBER_ENABLE", {"party1"});
    gh.fireAddonEvent("PARTY_MEMBERS_CHANGED");
    gh.fireAddonEvent("PARTY_MEMBERS_CHANGED");
    gh.fireAddonEvent("MINIMAP_UPDATE_TRACKING");
    gh.fireAddonEvent("QUEST_POI_UPDATE");
    // Only what is not queued has been raised.
    CHECK(events == std::vector<std::string>{"PLAYER_MONEY"});
    gh.raiseQueuedAddonEvents();
    CHECK(events == std::vector<std::string>{"PLAYER_MONEY", "QUEST_LOG_UPDATE", "UNIT_AURA player",
                                             "UNIT_AURA target", "PARTY_MEMBER_ENABLE", "PARTY_MEMBERS_CHANGED",
                                             "MINIMAP_UPDATE_TRACKING", "QUEST_POI_UPDATE"});
    events.clear();
    gh.raiseQueuedAddonEvents();
    CHECK(events.empty());
    // A quest log slot moved by the realm: one QUEST_LOG_UPDATE for the frame,
    // however many places in the handling ask for it.
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 9387}}));
    CHECK(std::count(events.begin(), events.end(), std::string("QUEST_LOG_UPDATE")) == 1);
    gh.setAddonEventCallback({});
}

// UNIT_PORTRAIT_UPDATE / UNIT_MODEL_CHANGED go through the queue by unit
// (0x00618110 -> 0x006143f0 with 0x91 / 0x92) except for a waiting portrait,
// raised directly (0x00616e80); the queue is emptied unraised on the way out
// of the world (0x006147b0).
TEST_CASE("portrait and model events are queued by unit, a waiting portrait is told at once (0x00618110)",
          "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        std::string line = name;
        for (const auto& a : args) line += " " + a;
        events.push_back(line);
    });
    auto& gh = s.handler();
    gh.fireAddonEvent("UNIT_PORTRAIT_UPDATE", {"player"});
    gh.fireAddonEvent("UNIT_MODEL_CHANGED", {"player"});
    gh.fireAddonEvent("UNIT_MODEL_CHANGED", {"target"});
    gh.fireAddonEvent("UNIT_MODEL_CHANGED", {"player"});
    gh.fireAddonEvent("UNIT_PORTRAIT_UPDATE", {"player"});
    gh.fireAddonEventNow("UNIT_PORTRAIT_UPDATE", {"party1"});
    CHECK(events == std::vector<std::string>{"UNIT_PORTRAIT_UPDATE party1"});
    gh.raiseQueuedAddonEvents();
    CHECK(events == std::vector<std::string>{"UNIT_PORTRAIT_UPDATE party1", "UNIT_PORTRAIT_UPDATE player",
                                             "UNIT_MODEL_CHANGED player", "UNIT_MODEL_CHANGED target"});
    // The helm switch (0x006e0fd0, PLAYER_FLAGS 0x400): one of each.
    events.clear();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FLAGS, 0x400}}));
    CHECK(std::count(events.begin(), events.end(), std::string("UNIT_PORTRAIT_UPDATE player")) == 1);
    CHECK(std::count(events.begin(), events.end(), std::string("UNIT_MODEL_CHANGED player")) == 1);
    // Targeting oneself: every token naming the player hears it (0x0060bf10).
    gh.setTarget(Session::kPlayerGuid);
    events.clear();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FLAGS, 0x0}}));
    gh.raiseQueuedAddonEvents();
    CHECK(std::count(events.begin(), events.end(), std::string("UNIT_MODEL_CHANGED player")) == 1);
    CHECK(std::count(events.begin(), events.end(), std::string("UNIT_MODEL_CHANGED target")) == 1);
    CHECK(std::count(events.begin(), events.end(), std::string("UNIT_PORTRAIT_UPDATE target")) == 1);
    // Asked for, then the world left: nothing is raised.
    events.clear();
    gh.fireAddonEvent("UNIT_AURA", {"player"});
    gh.fireAddonEvent("QUEST_LOG_UPDATE");
    gh.clearQueuedAddonEvents();
    gh.raiseQueuedAddonEvents();
    CHECK(events.empty());
    gh.setAddonEventCallback({});
}

// 0x00614190: every unit field whose index is an event id is watched, the
// player's as any other unit's (0x0060c240 -> 0x0060bf10 with "player").
TEST_CASE("the player's damage and swing fields redraw the character sheet (0x00614190)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name.rfind("UNIT_", 0) == 0 && !args.empty()) events.push_back(name + " " + args[0]);
    });
    const auto seen = [&](const char* line) { return std::count(events.begin(), events.end(), std::string(line)); };
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_MINDAMAGE, 0x41200000},
                                                           {UF::UNIT_FIELD_MAXDAMAGE, 0x41a00000}}));
    // One per moved field, each its own watcher.
    CHECK(seen("UNIT_DAMAGE player") == 2);
    CHECK(seen("UNIT_ATTACK_SPEED player") == 0);
    events.clear();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_BASEATTACKTIME, 1800}}));
    CHECK(seen("UNIT_ATTACK_SPEED player") == 1);
    CHECK(seen("UNIT_DAMAGE player") == 0);
    events.clear();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_RANGEDATTACKTIME, 2900}}));
    CHECK(seen("UNIT_RANGEDDAMAGE player") == 1);
    events.clear();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_MINOFFHANDDAMAGE, 0x40a00000}}));
    CHECK(seen("UNIT_DAMAGE player") == 1);
    // The same value again: nothing moved, nothing raised.
    events.clear();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_MINOFFHANDDAMAGE, 0x40a00000}}));
    CHECK(seen("UNIT_DAMAGE player") == 0);
    s.handler().setAddonEventCallback({});
}

// The table is every unit's: a target's stats, resistances and attack power
// say so with "target", once per moved field.
TEST_CASE("a target's stat fields raise their events with its token (0x00614190)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    constexpr uint64_t kWolf = 0xF130000299000020ull;
    s.receive(UpdateObject().create(kWolf, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 50}, {UF::UNIT_FIELD_MAXHEALTH, 50}}));
    s.handler().setTarget(kWolf);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name.rfind("UNIT_", 0) == 0 && !args.empty()) events.push_back(name + " " + args[0]);
    });
    const auto seen = [&](const char* line) { return std::count(events.begin(), events.end(), std::string(line)); };
    s.receive(UpdateObject().values(kWolf, {{UF::UNIT_FIELD_STAT0, 20},
                                            {UF::UNIT_FIELD_STAT2, 30},
                                            {UF::UNIT_FIELD_RESISTANCES, 400},
                                            {UF::UNIT_FIELD_ATTACK_POWER, 90}}));
    CHECK(seen("UNIT_STATS target") == 2);
    CHECK(seen("UNIT_RESISTANCES target") == 1);
    CHECK(seen("UNIT_ATTACK_POWER target") == 1);
    s.handler().setAddonEventCallback({});
}

// 12340 puts a unit's field watchers on after its create (0x00720960 ->
// 0x00614190); the create's own values move nothing, so they raise nothing.
TEST_CASE("a unit's create raises no field events (0x00720960)", "[replay][playtest]") {
    Session s;
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name.rfind("UNIT_", 0) == 0 && !args.empty()) events.push_back(name + " " + args[0]);
    });
    const auto seen = [&](const char* line) { return std::count(events.begin(), events.end(), std::string(line)); };
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80},
                   {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}, {UF::UNIT_FIELD_POWER1, 50}, {UF::UNIT_FIELD_MAXPOWER1, 60}});
    CHECK(seen("UNIT_HEALTH player") == 0);
    CHECK(seen("UNIT_MAXHEALTH player") == 0);
    CHECK(seen("UNIT_LEVEL player") == 0);
    CHECK(seen("UNIT_FACTION player") == 0);
    CHECK(seen("UNIT_MANA player") == 0);
    CHECK(seen("UNIT_MAXMANA player") == 0);
    // A later move is heard.
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_HEALTH, 90}}));
    CHECK(seen("UNIT_HEALTH player") == 1);
    // T573: mounting and dismounting (0x00740450) raise no model event.
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_MOUNTDISPLAYID, 2410}}));
    s.handler().raiseQueuedAddonEvents();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_MOUNTDISPLAYID, 0}}));
    s.handler().raiseQueuedAddonEvents();
    CHECK(seen("UNIT_MODEL_CHANGED player") == 0);
    s.handler().setAddonEventCallback({});
}

// 0x006da6b0 watches the inebriation byte (PLAYER_BYTES_3 byte 1): a target
// the player may attack shows its level by it, so UNIT_LEVEL "target".
TEST_CASE("getting drunk redraws an enemy target's level (0x006da6b0)", "[replay][playtest]") {
    Session s;
    s.handler().setFactionTemplates({{35u, {.id = 35, .faction = 31, .factionGroup = 1, .friendGroup = 1}},
                                     {16u, {.id = 16, .faction = 14, .factionGroup = 8, .enemyGroup = 1}}});
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}});
    constexpr uint64_t kWolf = 0xF130000299000010ull, kFriend = 0xF130000299000011ull;
    s.receive(UpdateObject().create(kWolf, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 50}, {UF::UNIT_FIELD_MAXHEALTH, 50},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 16}}));
    s.receive(UpdateObject().create(kFriend, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 50}, {UF::UNIT_FIELD_MAXHEALTH, 50},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}}));
    REQUIRE(s.handler().unitMayAttack(Session::kPlayerGuid, kWolf));
    int levels = 0;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "UNIT_LEVEL" && args == std::vector<std::string>{"target"}) ++levels;
    });
    s.handler().setTarget(kWolf);
    levels = 0;
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_BYTES_3, 0x00004000u}}));
    CHECK(levels == 1);
    // Another byte of the field: nothing.
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_BYTES_3, 0x01004000u}}));
    CHECK(levels == 1);
    // A friendly target: nothing.
    s.handler().setTarget(kFriend);
    levels = 0;
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_BYTES_3, 0x01000000u}}));
    CHECK(levels == 0);
    s.handler().setAddonEventCallback({});
}

// The corpse's marker stood on the map of a character that had died and was
// alive again.
TEST_CASE("only a ghost has a corpse on the map", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    float x = 0.0f, y = 0.0f;
    const auto shown = [&] { return s.handler().getCorpseCanonicalPos(x, y); };
    const auto asked = [&] { return s.sent().of(Opcode::MSG_CORPSE_QUERY).size(); };
    const auto answer = [&](bool found) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::MSG_CORPSE_QUERY));
        p.writeUInt8(found ? 1 : 0);
        if (found) {
            p.writeUInt32(s.handler().getCurrentMapId());
            p.writeFloat(-400.0f);
            p.writeFloat(-2400.0f);
            p.writeFloat(20.0f);
            p.writeUInt32(s.handler().getCurrentMapId());
            p.writeUInt32(0);
        }
        s.receive(p);
    };
    const auto values = [&](const UpdateObject::Fields& fields) {
        s.receive(UpdateObject().values(Session::kPlayerGuid, fields));
    };
    const size_t atLogin = asked();
    CHECK_FALSE(shown());
    // Bones of one's own, on the way past, and a corpse not yet bones.
    constexpr uint64_t kBones = 0xF101000000000001ull;
    const auto corpse = [&](uint64_t guid, uint32_t corpseFlags) {
        // A corpse's owner is in the fields a dynamic object's caster is.
        s.receive(UpdateObject().create(guid, wowee::game::ObjectType::CORPSE,
                                        {{UF::DYNAMICOBJECT_CASTER, static_cast<uint32_t>(Session::kPlayerGuid)},
                                         {UF::CORPSE_FIELD_FLAGS, corpseFlags}}));
    };
    corpse(kBones, 0x05);
    CHECK_FALSE(shown());
    CHECK(s.handler().corpseGuidRef() == 0);
    corpse(kBones + 1, 0x04);
    CHECK_FALSE(shown());
    CHECK(s.handler().corpseGuidRef() == kBones + 1);
    // Dead and not released, and raised again from there.
    values({{UF::UNIT_FIELD_HEALTH, 0}});
    CHECK_FALSE(shown());
    answer(true);
    CHECK_FALSE(shown());
    values({{UF::UNIT_FIELD_HEALTH, 100}});
    CHECK_FALSE(shown());
    // Released: the ghost asks, and the answer is shown.
    values({{UF::UNIT_FIELD_HEALTH, 0}});
    values({{UF::UNIT_FIELD_HEALTH, 1}, {UF::PLAYER_FLAGS, 0x10}});
    CHECK(asked() == atLogin + 1);
    CHECK_FALSE(shown());
    answer(true);
    REQUIRE(shown());

    SECTION("alive again, however") {
        values({{UF::PLAYER_FLAGS, 0}});
        CHECK_FALSE(shown());
        answer(true);  // one on its way
        CHECK_FALSE(shown());
        CHECK(asked() == atLogin + 1);
    }
    SECTION("the server has none") {
        answer(false);
        CHECK_FALSE(shown());
    }
    SECTION("another world") {
        s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 1}, {UF::UNIT_FIELD_MAXHEALTH, 181}, {UF::PLAYER_FLAGS, 0x10}});
        CHECK_FALSE(shown());
        CHECK(asked() == atLogin + 2);
        answer(true);
        CHECK(shown());
    }
}

// The bank and the auction house had a class icon for a face: "npc" was
// nobody there.
TEST_CASE("the npc is whoever the open window is of", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    constexpr uint64_t kBanker = 0xF130000C2E000010ull, kAuctioneer = 0xF130000C2F000011ull;
    CHECK(s.handler().getInteractionObject() == 0);
    wowee::network::Packet bank(wowee::game::wireOpcode(Opcode::SMSG_SHOW_BANK));
    bank.writeUInt64(kBanker);
    s.receive(bank);
    CHECK(s.handler().getInteractionObject() == kBanker);
    s.handler().closeBank();
    s.handler().settleInteractionObject();
    CHECK(s.handler().getInteractionObject() == 0);
    wowee::network::Packet auction(wowee::game::wireOpcode(Opcode::MSG_AUCTION_HELLO));
    auction.writeUInt64(kAuctioneer);
    auction.writeUInt32(1);
    auction.writeUInt8(1);
    s.receive(auction);
    CHECK(s.handler().getInteractionObject() == kAuctioneer);
    s.handler().closeAuctionHouse();
    s.handler().settleInteractionObject();
    CHECK(s.handler().getInteractionObject() == 0);
}

// A portal run into led nowhere: the server was told of it without being told
// where the player was.
TEST_CASE("a trigger is told of with the place", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& h = s.handler();
    h.areaTriggerDbcLoadedRef() = true;
    wowee::game::GameHandler::AreaTriggerEntry portal, other;
    portal.id = 2230;
    portal.mapId = other.mapId = h.getCurrentMapId();
    portal.x = -300.0f;
    portal.y = -2300.0f;
    portal.z = 10.0f;
    portal.radius = 5.0f;
    other = portal;
    other.id = 2231;
    h.areaTriggersRef() = {portal, other};
    auto* movement = h.getMovementHandler();
    REQUIRE(movement);
    const auto told = [&] { return s.sent().of(Opcode::CMSG_AREATRIGGER).size(); };

    movement->checkAreaTriggers();
    CHECK(told() == 0);
    h.setPosition(-301.0f, -2300.0f, 10.0f);
    movement->checkAreaTriggers();
    REQUIRE(told() == 1);
    const auto& all = s.sent().all();
    REQUIRE(all.size() >= 2);
    CHECK(all[all.size() - 2].getOpcode() == wowee::game::wireOpcode(Opcode::MSG_MOVE_HEARTBEAT));
    CHECK(all.back().getOpcode() == wowee::game::wireOpcode(Opcode::CMSG_AREATRIGGER));
    // Once, and the one over it not while it stands in this one.
    movement->checkAreaTriggers();
    CHECK(told() == 1);
    h.setPosition(-340.0f, -2300.0f, 10.0f);
    movement->checkAreaTriggers();
    CHECK(told() == 1);
    h.setPosition(-301.0f, -2300.0f, 10.0f);
    movement->checkAreaTriggers();
    CHECK(told() == 2);
    // Not while a teleport waits for its answer (T280).
    h.setPosition(-340.0f, -2300.0f, 10.0f);
    movement->checkAreaTriggers();
    h.setWorldEntryCallback([&](uint32_t, float, float, float, bool) { movement->holdTeleportAck(); });
    wowee::network::Packet teleport(wowee::game::wireOpcode(Opcode::MSG_MOVE_TELEPORT_ACK));
    teleport.writePackedGuid(Session::kPlayerGuid);
    teleport.writeUInt32(7);
    teleport.writeUInt32(0);
    teleport.writeUInt16(0);
    teleport.writeUInt32(1000);
    const glm::vec3 wire = wowee::core::coords::canonicalToServer(glm::vec3(-301.0f, -2300.0f, 10.0f));
    teleport.writeFloat(wire.x);
    teleport.writeFloat(wire.y);
    teleport.writeFloat(wire.z);
    teleport.writeFloat(1.0f);
    teleport.writeUInt32(0);
    s.receive(teleport);
    h.setWorldEntryCallback({});
    movement->checkAreaTriggers();
    CHECK(told() == 2);
    CHECK(movement->releaseTeleportAck());
    movement->checkAreaTriggers();
    CHECK(told() == 3);
    // Not the dead.
    h.setPosition(-340.0f, -2300.0f, 10.0f);
    movement->checkAreaTriggers();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_HEALTH, 0}}));
    h.setPosition(-301.0f, -2300.0f, 10.0f);
    movement->checkAreaTriggers();
    CHECK(told() == 3);
}

TEST_CASE("a trigger's box is turned by its yaw", "[replay][playtest]") {
    wowee::game::GameHandler::AreaTriggerEntry at;
    at.boxLength = 10.0f;  // along the wire's x, canonical y
    at.boxWidth = 2.0f;
    at.boxHeight = 4.0f;
    CHECK(wowee::game::insideAreaTrigger(at, 0.0f, 4.0f, 0.0f));
    CHECK_FALSE(wowee::game::insideAreaTrigger(at, 4.0f, 0.0f, 0.0f));
    CHECK_FALSE(wowee::game::insideAreaTrigger(at, 0.0f, 0.0f, 3.0f));
    at.boxYaw = 1.5707963f;
    CHECK(wowee::game::insideAreaTrigger(at, 4.0f, 0.0f, 0.0f));
    CHECK_FALSE(wowee::game::insideAreaTrigger(at, 0.0f, 4.0f, 0.0f));
}

// A stack split was never split: its count went as one byte of the four.
TEST_CASE("a split's count is four bytes", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    s.handler().splitItemTo(0xFF, 27, 0xFF, 23, 300);
    const auto sent = s.sent().of(Opcode::CMSG_SPLIT_ITEM);
    REQUIRE(sent.size() == 1);
    const auto& data = sent[0].getData();
    REQUIRE(data.size() == 8);
    CHECK(data[0] == 0xFF);
    CHECK(data[1] == 27);
    CHECK(data[3] == 23);
    CHECK((data[4] | data[5] << 8 | data[6] << 16 | data[7] << 24) == 300);
}

// A worldport in a fight left the interface in it: the player that comes back has
// no flags before its own to see the fight end by.
TEST_CASE("a fight is over as the world is left", "[replay][playtest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}, {UF::UNIT_FIELD_FLAGS, 0x80008}});
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event.rfind("PLAYER_REGEN", 0) == 0 || event == "PLAYER_LEAVING_WORLD" || event == "INSTANCE_LOCK_STOP")
            events.push_back(event);
    });
    using Heard = std::vector<std::string>;
    s.handler().onLeaveWorld(/*worldport=*/true);
    CHECK(events == Heard{"PLAYER_REGEN_ENABLED", "INSTANCE_LOCK_STOP", "PLAYER_LEAVING_WORLD"});
    events.clear();
    s.handler().sayFightOnEntry();
    CHECK(events == Heard{"PLAYER_REGEN_DISABLED"});
    events.clear();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_FLAGS, 0x8}}));
    CHECK(events == Heard{"PLAYER_REGEN_ENABLED"});
    events.clear();
    s.handler().onLeaveWorld(/*worldport=*/true);
    s.handler().sayFightOnEntry();
    CHECK(events == Heard{"INSTANCE_LOCK_STOP", "PLAYER_LEAVING_WORLD"});
    s.handler().setAddonEventCallback({});
}

// The movement said so with its next packet only.
TEST_CASE("the movement is on the transport the player is on", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    s.handler().sendMovement(Opcode::MSG_MOVE_START_FORWARD);
    constexpr uint64_t kTram = 0xF11002AFD0000001ull;
    // UPDATEFLAG_TRANSPORT with a stationary position.
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_UPDATE_OBJECT));
    p.writeUInt32(1);
    p.writeUInt8(static_cast<uint8_t>(wowee::game::UpdateType::CREATE_OBJECT2));
    p.writePackedGuid(kTram);
    p.writeUInt8(static_cast<uint8_t>(wowee::game::ObjectType::GAMEOBJECT));
    p.writeUInt16(0x0042);
    for (int i = 0; i < 4; ++i) p.writeFloat(0.0f);
    p.writeUInt32(0);
    p.writeUInt8(0);
    s.receive(p);
    REQUIRE(s.handler().isTransportGuid(kTram));
    s.handler().setPlayerOnTransport(kTram, glm::vec3(1.0f, 2.0f, 3.0f));
    CHECK(has(s, MovementFlags::ONTRANSPORT));
    CHECK(s.handler().getMovementInfo().transportGuid == kTram);
    CHECK(s.handler().getMovementInfo().transportZ == 3.0f);
    s.handler().clearPlayerTransport();
    CHECK_FALSE(has(s, MovementFlags::ONTRANSPORT));
    CHECK(has(s, MovementFlags::FORWARD));
}

namespace {

constexpr uint64_t kWolf = 0xF130000BEC001510ull, kPet = 0xF140000BEC001511ull;

void spawnFoes(Session& s) {
    spawnPlayer(s);
    s.receive(UpdateObject().create(kWolf, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}}));
    s.receive(UpdateObject().create(kPet, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100},
                                     {UF::UNIT_FIELD_MAXHEALTH, 100},
                                     {UF::UNIT_FIELD_CREATEDBY, static_cast<uint32_t>(Session::kPlayerGuid)}}));
}

// Unit::SendAttackStateUpdate.
wowee::network::Packet swing(uint64_t attacker, uint64_t target, uint32_t hitInfo, uint32_t damage, uint8_t state,
                             uint32_t absorbed = 0, uint32_t blocked = 0) {
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ATTACKERSTATEUPDATE));
    p.writeUInt32(hitInfo);
    p.writePackedGuid(attacker);
    p.writePackedGuid(target);
    p.writeUInt32(damage);
    p.writeUInt32(0);
    p.writeUInt8(1);
    p.writeUInt32(1);
    p.writeFloat(static_cast<float>(damage));
    p.writeUInt32(damage);
    if ((hitInfo & 0x60u) != 0) p.writeUInt32(absorbed);
    p.writeUInt8(state);
    p.writeUInt32(0);
    p.writeUInt32(0);
    if ((hitInfo & 0x2000u) != 0) p.writeUInt32(blocked);
    return p;
}

// Unit::SendSpellNonMeleeDamageLog.
wowee::network::Packet spellHit(uint64_t caster, uint64_t target, uint32_t spellId, uint32_t damage, uint32_t absorbed,
                                uint32_t resisted, uint32_t blocked, uint32_t flags) {
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_SPELLNONMELEEDAMAGELOG));
    p.writePackedGuid(target);
    p.writePackedGuid(caster);
    p.writeUInt32(spellId);
    p.writeUInt32(damage);
    p.writeUInt32(0);
    p.writeUInt8(4);
    p.writeUInt32(absorbed);
    p.writeUInt32(resisted);
    p.writeUInt8(0);
    p.writeUInt8(0);
    p.writeUInt32(blocked);
    p.writeUInt32(flags);
    p.writeUInt8(0);
    return p;
}

std::vector<wowee::game::CombatTextEntry::Type> floaters(Session& s) {
    std::vector<wowee::game::CombatTextEntry::Type> types;
    for (const auto& entry : s.handler().getCombatText()) types.push_back(entry.type);
    s.handler().clearCombatText();
    return types;
}

}  // namespace

// The numbers, the portrait's word and the blood came as the packet did, up to half
// a second before the blow, with a word of their own for what was blocked or absorbed
// of it; a pet's numbers never.
TEST_CASE("a blow shows what it did as it is settled", "[replay][playtest]") {
    using T = wowee::game::CombatTextEntry;
    using Types = std::vector<T::Type>;
    Session s;
    spawnFoes(s);
    s.handler().setTarget(kWolf);
    std::vector<wowee::game::AttackerStateUpdateData> kept;
    int words = 0, spurts = 0;
    s.handler().setMeleeHitCallback([&](const wowee::game::AttackerStateUpdateData& d) { kept.push_back(d); });
    s.handler().setBloodSpurtCallback([&](uint64_t victim, uint64_t, bool) { spurts += victim == kWolf; });
    s.handler().setAddonEventValuesCallback(
        [&](const std::string& event, const std::vector<wowee::game::combat_log::Arg>&) { words += event == "UNIT_COMBAT"; });
    s.receive(swing(Session::kPlayerGuid, kWolf, 0x2042, 30, 1, 12, 5));
    REQUIRE(kept.size() == 1);
    CHECK(floaters(s).empty());
    CHECK(words == 0);
    CHECK(spurts == 0);
    auto* combat = s.handler().getCombatHandler();
    combat->settleMeleeBlow(kept[0].blow());
    CHECK(floaters(s) == Types{T::MELEE_DAMAGE});
    CHECK(words == 1);
    combat->bleedFromMeleeBlow(kept[0].blow());
    CHECK(spurts == 1);
    // The pet's.
    s.receive(swing(kPet, kWolf, 0x202, 7, 1));
    combat->settleMeleeBlow(kept[1].blow());
    CHECK(floaters(s) == Types{T::CRIT_DAMAGE});
    CHECK(words == 2);
    // Another's is said and shows none.
    s.receive(swing(0xF130000BEC001599ull, kWolf, 0x2, 7, 1));
    combat->settleMeleeBlow(kept[2].blow());
    CHECK(floaters(s).empty());
    CHECK(words == 3);
    s.handler().setMeleeHitCallback({});
    s.handler().setBloodSpurtCallback({});
    s.handler().setAddonEventValuesCallback({});
}

// A spell's number came with a word for what was absorbed or resisted of it, a share
// of split damage and a hidden spell's as well, and a pet's never.
TEST_CASE("a spell's damage is one text", "[replay][playtest]") {
    using T = wowee::game::CombatTextEntry;
    using Types = std::vector<T::Type>;
    Session s;
    spawnFoes(s);
    s.handler().spellNameCacheRef()[kFireball].name = "Fireball";
    s.handler().spellNameCacheRef()[kProc].name = "Proc";
    s.handler().spellNameCacheRef()[kProc].attr = 0x100;
    const auto hit = [&](uint64_t caster, uint32_t spell, uint32_t damage, uint32_t absorbed, uint32_t resisted,
                         uint32_t blocked, uint32_t flags) {
        s.receive(spellHit(caster, kWolf, spell, damage, absorbed, resisted, blocked, flags));
        return floaters(s);
    };
    CHECK(hit(Session::kPlayerGuid, kFireball, 100, 20, 30, 0, 0) == Types{T::SPELL_DAMAGE});
    CHECK(hit(Session::kPlayerGuid, kFireball, 100, 0, 0, 0, 2) == Types{T::CRIT_DAMAGE});
    CHECK(hit(Session::kPlayerGuid, kFireball, 0, 20, 30, 0, 0) == Types{T::ABSORB});
    CHECK(hit(Session::kPlayerGuid, kFireball, 0, 0, 30, 10, 0) == Types{T::BLOCK});
    CHECK(hit(Session::kPlayerGuid, kFireball, 0, 0, 30, 0, 0) == Types{T::RESIST});
    CHECK(hit(Session::kPlayerGuid, kFireball, 100, 0, 0, 0, 8).empty());
    CHECK(hit(Session::kPlayerGuid, kProc, 100, 0, 0, 0, 0).empty());
    CHECK(hit(kPet, kFireball, 100, 0, 0, 0, 0) == Types{T::SPELL_DAMAGE});
    CHECK(hit(0xF130000BEC001599ull, kFireball, 100, 0, 0, 0, 0).empty());
}

// The acknowledgement went as SMSG_NEW_WORLD came, and the player stood in the new
// world for as long as its client loaded it.
TEST_CASE("a worldport is acknowledged once the world is in", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    const auto acks = [&] { return s.sent().of(Opcode::MSG_MOVE_WORLDPORT_ACK).size(); };
    wowee::network::Packet world(wowee::game::wireOpcode(Opcode::SMSG_NEW_WORLD));
    world.writeUInt32(1);
    world.writeFloat(-2328.0f);
    world.writeFloat(-358.0f);
    world.writeFloat(-8.7f);
    world.writeFloat(0.4f);
    auto* mh = s.handler().getMovementHandler();
    SECTION("loaded") {
        s.handler().setWorldEntryCallback([&](uint32_t, float, float, float, bool) { mh->holdWorldportAck(); });
        s.receive(world);
        CHECK(acks() == 0);
        CHECK(mh->releaseWorldportAck());
        CHECK(acks() == 1);
        CHECK_FALSE(mh->releaseWorldportAck());
    }
    SECTION("with nothing to load") {
        s.handler().setWorldEntryCallback([](uint32_t, float, float, float, bool) {});
        s.receive(world);
        CHECK(acks() == 1);
        CHECK_FALSE(mh->releaseWorldportAck());
    }
    s.handler().setWorldEntryCallback({});
}

// V304: 0x005e7370 keeps every area with its map; they went as the map changed, and no
// quest was asked for again.
TEST_CASE("a quest's places are kept over a change of map", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    const auto places = [&] { return s.handler().getGossipPois().size(); };
    const auto answer = [&] {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUEST_POI_QUERY_RESPONSE));
        p.writeUInt32(1);
        p.writeUInt32(743);
        p.writeUInt32(2);
        for (const uint32_t map : {1u, 530u}) {
            p.writeUInt32(map);   // the point's number
            p.writeUInt32(0);
            p.writeUInt32(map);
            p.writeUInt32(9);
            p.writeUInt32(0);
            p.writeUInt32(0);
            p.writeUInt32(0);
            p.writeUInt32(3);
            for (const int32_t v : {0, 0, 100, 0, 100, 100}) p.writeUInt32(static_cast<uint32_t>(v));
        }
        s.receive(p);
    };
    answer();
    REQUIRE(places() == 2);
    CHECK(s.handler().getGossipPois()[0].mapId == 1);
    CHECK(s.handler().getGossipPois()[1].mapId == 530);
    // A gossip's point, of the same number as it happens.
    wowee::network::Packet point(wowee::game::wireOpcode(Opcode::SMSG_GOSSIP_POI));
    point.writeUInt32(0);
    point.writeFloat(1.0f);
    point.writeFloat(2.0f);
    point.writeUInt32(7);
    point.writeUInt32(743);
    point.writeString("The bank");
    // Row 163: the point taken draws the map's areas again (0x007f4870 ->
    // 0x00546310, WORLD_MAP_UPDATE), and so does the point reached
    // (0x007f5ba0), once.
    int mapUpdates = 0;
    s.handler().setAddonEventCallback([&mapUpdates](const std::string& e, const std::vector<std::string>&) {
        if (e == "WORLD_MAP_UPDATE") ++mapUpdates;
    });
    s.receive(point);
    REQUIRE(s.handler().gossipPoint());
    CHECK(mapUpdates == 1);
    // FIXER CL: one gossip point, the next takes its place (0x007f4870 slot 1).
    s.receive(point);
    CHECK(mapUpdates == 2);
    CHECK(places() == 3);
    answer();
    CHECK(places() == 3);
    CHECK(s.handler().gossipPoint());
    const int before = mapUpdates;
    s.handler().dropGossipPoint();
    CHECK_FALSE(s.handler().gossipPoint());
    CHECK(mapUpdates == before + 1);
    s.handler().dropGossipPoint();
    CHECK(mapUpdates == before + 1);
    s.handler().setAddonEventCallback({});

    s.handler().setWorldEntryCallback([](uint32_t, float, float, float, bool) {});
    wowee::network::Packet world(wowee::game::wireOpcode(Opcode::SMSG_NEW_WORLD));
    world.writeUInt32(530);
    for (const float v : {-1863.0f, 5430.0f, -8.7f, 0.4f}) world.writeFloat(v);
    s.receive(world);
    s.handler().setWorldEntryCallback({});
    CHECK(places() == 2);
    CHECK_FALSE(s.handler().gossipPoint());
    // With the character they go.
    s.receive(wowee::network::Packet(wowee::game::wireOpcode(Opcode::SMSG_LOGOUT_COMPLETE)));
    CHECK(places() == 0);
}

// SMSG_LOGOUT_COMPLETE takes the character out of the world and leaves the
// connection standing (0x006b2180 -> 0x00406510(1, 1, 0) -> "charselect"),
// where the client dropped it and asked for the password again.
TEST_CASE("a logout keeps the connection for the character selection", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    s.receive(UpdateObject().create(kGiver, wowee::game::ObjectType::UNIT, {{UF::UNIT_FIELD_HEALTH, 10}}));
    REQUIRE(s.handler().getEntityManager().getEntity(kGiver));
    int completes = 0;
    bool left = false;
    s.handler().setLogoutCompleteCallback([&](bool exiting) {
        ++completes;
        CHECK_FALSE(exiting);
        left = s.handler().leaveWorldForCharacterList();
    });
    s.setConnected(true);
    s.receive(wowee::network::Packet(wowee::game::wireOpcode(Opcode::SMSG_LOGOUT_COMPLETE)));
    REQUIRE(completes == 1);
    CHECK(left);
    // The socket is the same one, and what the character selection asks for
    // went out on it.
    CHECK(s.handler().isConnected());
    CHECK(s.sent().of(Opcode::CMSG_READY_FOR_ACCOUNT_DATA_TIMES).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_CHAR_ENUM).size() == 1);
    CHECK(s.handler().getState() == wowee::game::WorldState::CHAR_LIST_REQUESTED);
    // The world is gone with the character.
    CHECK_FALSE(s.handler().getEntityManager().getEntity(kGiver));
    CHECK_FALSE(s.handler().getEntityManager().getEntity(Session::kPlayerGuid));
}

// With no connection to keep there is only the login screen (0x004da9d0).
TEST_CASE("a logout without a connection leaves none", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    CHECK_FALSE(s.handler().leaveWorldForCharacterList());
    CHECK(s.handler().getState() == wowee::game::WorldState::IN_WORLD);
    s.setConnected(true);
    s.handler().disconnect();
    CHECK_FALSE(s.handler().leaveWorldForCharacterList());
    CHECK(s.handler().getState() == wowee::game::WorldState::DISCONNECTED);
}

// 0x005b3020: an earned achievement Achievement.dbc has, with a last word of
// 0, leaves the tracked list (0x005b24d0) and is told; one unknown, or with
// that word set, is only noted.
TEST_CASE("an earned achievement leaves the tracked list and is told", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    gh.achievementNameCacheRef()[6] = "Level 10";
    gh.achievementNameCacheRef()[7] = "Level 20";
    REQUIRE(gh.trackAchievement(6));
    REQUIRE(gh.trackAchievement(7));
    std::vector<std::string> heard;
    gh.setAddonEventCallback([&](const std::string& event, const std::vector<std::string>& args) {
        if (event == "ACHIEVEMENT_EARNED" || event == "TRACKED_ACHIEVEMENT_UPDATE")
            heard.push_back(event + " " + (args.empty() ? "" : args[0]));
    });
    const auto earned = [&](uint32_t id, uint32_t last) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ACHIEVEMENT_EARNED));
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt32(id);
        p.writeUInt32(0);
        p.writeUInt32(last);
        s.receive(p);
    };
    earned(6, 0);
    CHECK(heard == std::vector<std::string>{"TRACKED_ACHIEVEMENT_UPDATE 6", "ACHIEVEMENT_EARNED 6"});
    CHECK_FALSE(gh.isAchievementTracked(6));
    heard.clear();
    earned(7, 1);
    earned(99, 0);
    CHECK(heard.empty());
    CHECK(gh.isAchievementTracked(7));
    CHECK(gh.earnedAchievementsRef().count(7) == 1);
    CHECK(gh.earnedAchievementsRef().count(99) == 1);
    gh.setAddonEventCallback({});
}

// 0x005b3160: every criteria update is CRITERIA_UPDATE; an untimed one tells
// each tracked achievement it counts for - its own or one sharing its criteria
// - by TRACKED_ACHIEVEMENT_UPDATE, which is all the objectives tracker redraws on.
TEST_CASE("a criteria update tells the tracked achievements it counts for", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    gh.achievementCriterionByIdRef()[500] = {.achievementId = 10, .timeLimit = 0};
    gh.achievementSharedCacheRef()[11] = 10;
    for (uint32_t id : {10u, 11u, 12u}) REQUIRE(gh.trackAchievement(id));
    std::vector<std::string> heard;
    gh.setAddonEventCallback([&](const std::string& event, const std::vector<std::string>& args) {
        if (event == "CRITERIA_UPDATE" || event == "TRACKED_ACHIEVEMENT_UPDATE")
            heard.push_back(event + (args.empty() ? "" : " " + args[0]));
    });
    const auto update = [&] {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CRITERIA_UPDATE));
        p.writeUInt32(500);
        p.writePackedGuid(3);
        p.writePackedGuid(Session::kPlayerGuid);
        for (int i = 0; i < 4; ++i) p.writeUInt32(0);
        s.receive(p);
    };
    update();
    CHECK(heard == std::vector<std::string>{"CRITERIA_UPDATE", "TRACKED_ACHIEVEMENT_UPDATE 10",
                                            "TRACKED_ACHIEVEMENT_UPDATE 11"});
    heard.clear();
    update();   // the same count again
    CHECK(heard.size() == 3);
    gh.setAddonEventCallback({});
}

// 0x005b34a0: an inspect answer is kept only when its header guid is the
// comparison unit's (0x005b2ab0 / 0x005b2cb0); another player's is read past
// and leaves the comparison as it was. The ready event comes either way.
TEST_CASE("an inspect achievement answer is kept for the comparison unit only", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    int ready = 0;
    gh.setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event == "INSPECT_ACHIEVEMENT_READY") ++ready;
    });
    const auto answer = [&](uint64_t guid, uint32_t achievement, uint32_t criteria, uint32_t counter) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_RESPOND_INSPECT_ACHIEVEMENTS));
        p.writePackedGuid(guid);
        p.writeUInt32(achievement);
        p.writeUInt32(0);
        p.writeUInt32(0xFFFFFFFFu);
        p.writeUInt32(criteria);
        p.writePackedGuid(counter);
        p.writePackedGuid(guid);
        for (int i = 0; i < 4; ++i) p.writeUInt32(0);
        p.writeUInt32(0xFFFFFFFFu);
        s.receive(p);
    };
    constexpr uint64_t kOther = 0x0700000000000042ull;
    constexpr uint64_t kThird = 0x0700000000000043ull;
    gh.setAchievementComparisonGuid(kOther);
    answer(kOther, 6, 500, 3);
    CHECK(ready == 1);
    REQUIRE(gh.getInspectedPlayerAchievements(kOther));
    CHECK(gh.getInspectedPlayerAchievements(kOther)->count(6) == 1);
    REQUIRE(gh.getComparisonCriteriaProgress(kOther));
    CHECK(gh.getComparisonCriteriaProgress(kOther)->at(500) == 3);
    answer(kThird, 7, 501, 9);
    CHECK(ready == 2);
    CHECK(gh.getInspectedPlayerAchievements(kThird) == nullptr);
    CHECK(gh.getComparisonCriteriaProgress(kThird) == nullptr);
    REQUIRE(gh.getComparisonCriteriaProgress(kOther));
    CHECK(gh.getComparisonCriteriaProgress(kOther)->at(500) == 3);
    gh.setAddonEventCallback({});
}

// 0x005af490: a list says nothing, and one as long as the list held is skipped.
TEST_CASE("an equipment set list as long as the one held is skipped", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    int changed = 0;
    gh.setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event == "EQUIPMENT_SETS_CHANGED") ++changed;
    });
    const auto list = [&](std::vector<const char*> names) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_EQUIPMENT_SET_LIST));
        p.writeUInt32(static_cast<uint32_t>(names.size()));
        for (uint32_t i = 0; i < names.size(); ++i) {
            p.writePackedGuid(0x70 + i);
            p.writeUInt32(i);
            p.writeString(names[i]);
            p.writeString("INV_Shield_06");
            for (int slot = 0; slot < 19; ++slot) p.writePackedGuid(0);
        }
        s.receive(p);
    };
    list({"Tank"});
    REQUIRE(gh.getEquipmentSets().size() == 1);
    list({"Heal"});
    CHECK(gh.getEquipmentSets()[0].name == "Tank");
    list({"Heal", "Dps"});
    REQUIRE(gh.getEquipmentSets().size() == 2);
    CHECK(gh.getEquipmentSets()[0].name == "Heal");
    CHECK(changed == 0);
    gh.setAddonEventCallback({});
}

// The equipment manager draws its list on EQUIPMENT_SETS_CHANGED alone, which
// the client raises as it saves, renames and deletes (0x005ade50, 0x005af400,
// 0x005ae260): a deleted set stayed in the window, and a renamed or saved one
// was the old one until the next login.
TEST_CASE("the equipment manager hears of every change at once", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_EQUIPMENT_SET_LIST));
    list.writeUInt32(2);
    for (uint32_t i = 0; i < 2; ++i) {
        list.writePackedGuid(0x70 + i);
        list.writeUInt32(i);
        list.writeString(i == 0 ? "Tank" : "Heal");
        list.writeString("INV_Shield_06");
        for (int slot = 0; slot < 19; ++slot) list.writePackedGuid(slot == 4 ? 1 : 0);
    }
    s.receive(list);
    auto& gh = s.handler();
    REQUIRE(gh.getEquipmentSets().size() == 2);
    // The slot left alone is a 1, as GetEquipmentSetLocations answers it.
    REQUIRE(gh.getEquipmentSetItems(0));
    CHECK((*gh.getEquipmentSetItems(0))[4] == 1);
    CHECK(gh.getEquipmentSetIgnoreMask(0) == 1u << 4);
    gh.setActionBarSlot(5, wowee::game::ActionBarSlot::EQUIPMENT_SET, 0);

    int changed = 0;
    gh.setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event == "EQUIPMENT_SETS_CHANGED") ++changed;
    });
    gh.renameEquipmentSet("Heal", "Mend", 0);
    CHECK(changed >= 1);
    CHECK(gh.getEquipmentSets()[1].name == "Mend");
    changed = 0;
    gh.saveEquipmentSet("New", "INV_Helmet_01", 0);
    CHECK(changed == 1);
    REQUIRE(gh.getEquipmentSets().size() == 3);
    CHECK(gh.getEquipmentSets()[2].setId == 2);
    changed = 0;
    gh.deleteEquipmentSet("Tank");
    CHECK(changed == 1);
    CHECK(gh.getEquipmentSets().size() == 2);
    CHECK(s.sent().of(Opcode::CMSG_DELETEEQUIPMENT_SET).size() == 1);
    // And off the action bar (0x005aae20).
    CHECK(gh.getActionBar()[5].isEmpty());
    // Wearing a set leaves its ignored slot alone: the guid of one.
    CHECK(gh.useEquipmentSet("Mend", false));
    const auto used = s.sent().of(Opcode::CMSG_EQUIPMENT_SET_USE);
    REQUIRE(used.size() == 1);
    wowee::network::Packet p = used[0];
    CHECK_FALSE(gh.useEquipmentSet("Mend", false));   // the first is not answered
    gh.setAddonEventCallback({});  // `changed` goes before the session's teardown events
}

// A forced change answered while the player's own unit is not there yet went out
// with the movement of none: 0/0/0 facing 1.5707964, where the server then had
// the character until it moved. 0x00732450 looks the unit up for every one of
// them and leaves the packet be where there is none.
TEST_CASE("a forced movement change is answered by a unit that is there", "[replay][playtest]") {
    struct Forced {
        Opcode op;
        Opcode ack;
        std::vector<float> floats;
        bool extraByte = false;
    };
    const Forced forced = GENERATE(
        Forced{Opcode::SMSG_FORCE_RUN_SPEED_CHANGE, Opcode::CMSG_FORCE_RUN_SPEED_CHANGE_ACK, {8.05f}, true},
        Forced{Opcode::SMSG_FORCE_SWIM_SPEED_CHANGE, Opcode::CMSG_FORCE_SWIM_SPEED_CHANGE_ACK, {4.7f}},
        Forced{Opcode::SMSG_FORCE_MOVE_ROOT, Opcode::CMSG_FORCE_MOVE_ROOT_ACK, {}},
        Forced{Opcode::SMSG_FORCE_MOVE_UNROOT, Opcode::CMSG_FORCE_MOVE_UNROOT_ACK, {}},
        Forced{Opcode::SMSG_MOVE_SET_CAN_FLY, Opcode::CMSG_MOVE_SET_CAN_FLY_ACK, {}},
        Forced{Opcode::SMSG_MOVE_WATER_WALK, Opcode::CMSG_MOVE_WATER_WALK_ACK, {}},
        Forced{Opcode::SMSG_MOVE_SET_COLLISION_HGT, Opcode::CMSG_MOVE_SET_COLLISION_HGT_ACK, {2.0f}},
        Forced{Opcode::SMSG_MOVE_KNOCK_BACK, Opcode::CMSG_MOVE_KNOCK_BACK_ACK, {1.0f, 0.0f, 5.0f, -5.0f}});
    const auto packet = [&] {
        wowee::network::Packet p(wowee::game::wireOpcode(forced.op));
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt32(7);
        if (forced.extraByte) p.writeUInt8(1);
        for (float f : forced.floats) p.writeFloat(f);
        return p;
    };
    Session s;
    s.receive(packet());
    CHECK(s.sent().of(forced.ack).empty());

    spawnPlayer(s);
    s.receive(packet());
    REQUIRE(s.sent().of(forced.ack).size() == 1);
    auto ack = s.sent().of(forced.ack).front();
    CHECK(ack.readPackedGuid() == Session::kPlayerGuid);
    CHECK(ack.readUInt32() == 7);
    ack.readUInt32();
    ack.readUInt16();
    ack.readUInt32();
    CHECK(ack.readFloat() == -2337.2f);
    CHECK(ack.readFloat() == -356.4f);
    CHECK(ack.readFloat() == -8.7f);

    // Between two worlds there is none either (0x004d6750 took it away).
    wowee::network::Packet world(wowee::game::wireOpcode(Opcode::SMSG_NEW_WORLD));
    world.writeUInt32(1);
    for (float f : {-2328.0f, -358.0f, -8.7f, 0.4f}) world.writeFloat(f);
    s.receive(world);
    s.receive(packet());
    CHECK(s.sent().of(forced.ack).size() == 1);
}

// 0x0071ef80 / 0x007151f0: the flag acks end with 1.0 for a flag set and 0.0
// for one taken; root's carries nothing after the movement. AzerothCore reads
// that word and skipped the whole ack without it.
TEST_CASE("a movement flag's ack says whether the flag is on", "[replay][movement]") {
    Session s;
    spawnPlayer(s);
    const auto force = [&](Opcode op) {
        wowee::network::Packet p(wowee::game::wireOpcode(op));
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt32(3);
        s.receive(p);
    };
    const auto last = [&](Opcode ack) {
        auto sent = s.sent().of(ack);
        REQUIRE_FALSE(sent.empty());
        return sent.back();
    };
    const auto tail = [](wowee::network::Packet p) {
        p.setReadPos(p.getSize() - 4);
        return p.readFloat();
    };
    force(Opcode::SMSG_FORCE_MOVE_ROOT);
    const size_t rootSize = last(Opcode::CMSG_FORCE_MOVE_ROOT_ACK).getSize();
    force(Opcode::SMSG_FORCE_MOVE_UNROOT);

    struct Case {
        Opcode op, ack;
        float applied;
    };
    for (const Case& c : {Case{Opcode::SMSG_MOVE_SET_CAN_FLY, Opcode::CMSG_MOVE_SET_CAN_FLY_ACK, 1.0f},
                          Case{Opcode::SMSG_MOVE_UNSET_CAN_FLY, Opcode::CMSG_MOVE_SET_CAN_FLY_ACK, 0.0f},
                          Case{Opcode::SMSG_MOVE_WATER_WALK, Opcode::CMSG_MOVE_WATER_WALK_ACK, 1.0f},
                          Case{Opcode::SMSG_MOVE_LAND_WALK, Opcode::CMSG_MOVE_WATER_WALK_ACK, 0.0f},
                          Case{Opcode::SMSG_MOVE_SET_HOVER, Opcode::CMSG_MOVE_HOVER_ACK, 1.0f},
                          Case{Opcode::SMSG_MOVE_UNSET_HOVER, Opcode::CMSG_MOVE_HOVER_ACK, 0.0f},
                          Case{Opcode::SMSG_MOVE_FEATHER_FALL, Opcode::CMSG_MOVE_FEATHER_FALL_ACK, 1.0f},
                          Case{Opcode::SMSG_MOVE_NORMAL_FALL, Opcode::CMSG_MOVE_FEATHER_FALL_ACK, 0.0f}}) {
        INFO("opcode " << static_cast<int>(c.op));
        force(c.op);
        const auto ack = last(c.ack);
        CHECK(ack.getSize() == rootSize + 4);
        CHECK(tail(ack) == c.applied);
    }
}

// P49: a creature with a path of over 256 points took the rest of the packet
// with it.
TEST_CASE("a long walk in a create block loses nothing after it", "[replay][playtest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    const auto guid = [](uint32_t i) { return 0xF130004B00000000ull + i; };
    const glm::vec3 at(-1834.0f, 5299.0f, -12.4f);
    UpdateObject packet;
    uint32_t count = 0;
    const auto stands = [&] {
        ++count;
        packet.create(guid(count), wowee::game::ObjectType::UNIT,
                      {{UF::UNIT_FIELD_HEALTH, 10 + count}, {UF::UNIT_FIELD_MAXHEALTH, 500}});
    };
    const auto walks = [&](const std::vector<glm::vec3>& way, uint32_t flags, const glm::vec3& end) {
        ++count;
        packet.walking(guid(count), {{UF::UNIT_FIELD_HEALTH, 10 + count}, {UF::UNIT_FIELD_MAXHEALTH, 500}}, at, way,
                       flags, 1, end);
    };
    for (const uint32_t flags : {0x0u, 0x8000u, 0x10000u, 0x20000u}) {
        std::vector<glm::vec3> way;
        for (int i = 0; i < 300; ++i) way.push_back(at + glm::vec3(static_cast<float>(i), 0.0f, 0.0f));
        for (int i = 0; i < 20; ++i) stands();
        walks(way, flags, way.back());
    }
    // A cyclic one's end point is the origin.
    walks({at, at + glm::vec3(1.0f)}, 0x180000u, glm::vec3(0.0f));
    for (int i = 0; i < 20; ++i) stands();
    s.receive(packet);
    uint32_t there = 0;
    for (uint32_t i = 1; i <= count; ++i) {
        const auto unit = std::dynamic_pointer_cast<wowee::game::Unit>(s.handler().getEntityManager().getEntity(guid(i)));
        if (unit && unit->getHealth() == 10 + i) ++there;
    }
    CHECK(there == count);
}

// P47: the character window, the portraits and the dressing room dress their
// model from here, and 0x005975e0 duplicates the one in the world.
TEST_CASE("a helm or cloak not shown is not on the player's model anywhere", "[replay][playtest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::PLAYER_FLAGS, 0}});
    const auto wear = [&](wowee::game::EquipSlot slot, uint32_t display, uint8_t type) {
        wowee::game::ItemDef item;
        item.itemId = display;
        item.displayInfoId = display;
        item.inventoryType = type;
        s.handler().getInventory().setEquipSlot(slot, item);
    };
    wear(wowee::game::EquipSlot::HEAD, 501, 1);
    wear(wowee::game::EquipSlot::BACK, 502, 16);
    wear(wowee::game::EquipSlot::CHEST, 503, 5);
    const auto shown = [&](int slot) {
        std::array<uint32_t, 19> ids{};
        std::array<uint8_t, 19> types{};
        REQUIRE(s.handler().getOtherPlayerEquipment(Session::kPlayerGuid, ids, types));
        return ids[static_cast<size_t>(slot)];
    };
    CHECK(shown(0) == 501u);
    CHECK(shown(14) == 502u);
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FLAGS, 0x400}}));
    CHECK(shown(0) == 0u);
    CHECK(shown(14) == 502u);
    CHECK(shown(4) == 503u);
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FLAGS, 0xc00}}));
    CHECK(shown(14) == 0u);
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FLAGS, 0}}));
    CHECK(shown(0) == 501u);
    CHECK(shown(14) == 502u);
}

// P57: the character window asked the flag, the model in the world was not
// told: ShowCloak's 0x006e0ef0 and 0x006dd1b0 dress and undress it at once.
TEST_CASE("showing or hiding the helm or the cloak dresses the model anew", "[replay][playtest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::PLAYER_FLAGS, 0}});
    auto& gh = s.handler();
    for (int i = 0; i < 2; ++i) {
        (void)gh.consumeOnlineEquipmentDirty();
        gh.toggleCloak();
        CHECK(gh.consumeOnlineEquipmentDirty());
        gh.toggleHelm();
        CHECK(gh.consumeOnlineEquipmentDirty());
    }
    CHECK(s.sent().of(Opcode::CMSG_SHOWING_CLOAK).size() == 2);
    CHECK(s.sent().of(Opcode::CMSG_SHOWING_HELM).size() == 2);
}

// The vendors on the player's own mount stayed, for the game, where they got on.
TEST_CASE("a vehicle's passenger goes where it goes", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    constexpr uint64_t kVendor = 0xF130007FF4001520ull;
    s.receive(UpdateObject().create(kVendor, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}}));
    // SMSG_MONSTER_MOVE_TRANSPORT, a stop in seat 1: two yards behind, three up.
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_MONSTER_MOVE_TRANSPORT));
    p.writePackedGuid(kVendor);
    p.writePackedGuid(Session::kPlayerGuid);
    p.writeUInt8(1);
    p.writeUInt8(0);
    p.writeFloat(-2.0f);
    p.writeFloat(0.0f);
    p.writeFloat(3.0f);
    p.writeUInt32(1);
    p.writeUInt8(1);
    s.receive(p);
    auto* mh = s.handler().getMovementHandler();
    const auto vendor = s.handler().getEntityManager().getEntity(kVendor);
    REQUIRE(vendor);
    // Facing north (server +x, canonical +y), then west.
    auto& move = s.handler().movementInfoRef();
    move.orientation = wowee::core::coords::serverToCanonicalYaw(0.0f);
    mh->updateAttachedTransportChildren(0.016f);
    CHECK(vendor->getX() == Catch::Approx(move.x).margin(0.01f));
    CHECK(vendor->getY() == Catch::Approx(move.y - 2.0f).margin(0.01f));
    CHECK(vendor->getZ() == Catch::Approx(move.z + 3.0f).margin(0.01f));
    move.x += 60.0f;
    move.y -= 70.0f;
    move.orientation = wowee::core::coords::serverToCanonicalYaw(1.57079633f);
    mh->updateAttachedTransportChildren(0.016f);
    CHECK(vendor->getX() == Catch::Approx(move.x - 2.0f).margin(0.01f));
    CHECK(vendor->getY() == Catch::Approx(move.y).margin(0.01f));
}

// The server drops what comes while it moves the player from map to map, and what had been
// asked for then was never asked for again: an entry of the combat log waited for its name,
// and everything after it behind that.
TEST_CASE("what a worldport lost is asked for again", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    constexpr uint64_t kStranger = 0x777;
    s.receive(UpdateObject().create(kStranger, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    auto& gh = s.handler();
    const auto names = [&] {
        size_t n = 0;
        for (wowee::network::Packet p : s.sent().of(Opcode::CMSG_NAME_QUERY)) n += p.readUInt64() == kStranger;
        return n;
    };
    const auto sent = [&](Opcode op) { return s.sent().of(op).size(); };
    gh.queryPlayerName(kStranger);
    REQUIRE(names() == 1);
    gh.queryCreatureInfo(1725, kGiver);
    gh.queryGameObjectInfo(31, 0xF11000001F000001ull);
    gh.queryItemInfo(25, 0);
    gh.getSpellHandler()->requestPetName(0xF140000001000005ull);
    const std::array asked = {Opcode::CMSG_CREATURE_QUERY, Opcode::CMSG_GAMEOBJECT_QUERY,
                              Opcode::CMSG_ITEM_QUERY_SINGLE, Opcode::CMSG_PET_NAME_QUERY};
    std::array<size_t, 4> before{};
    for (size_t i = 0; i < asked.size(); ++i) before[i] = sent(asked[i]);
    // Asked for once, whoever else wants it.
    gh.queryPlayerName(kStranger);
    gh.getSpellHandler()->requestPetName(0xF140000001000005ull);
    CHECK(names() == 1);
    CHECK(sent(Opcode::CMSG_PET_NAME_QUERY) == before[3]);

    gh.setWorldEntryCallback([](uint32_t, float, float, float, bool) {});
    wowee::network::Packet world(wowee::game::wireOpcode(Opcode::SMSG_NEW_WORLD));
    world.writeUInt32(1);
    for (float v : {-2328.0f, -358.0f, -8.7f, 0.4f}) world.writeFloat(v);
    s.receive(world);
    REQUIRE(sent(Opcode::MSG_MOVE_WORLDPORT_ACK) == 1);
    CHECK(names() == 2);
    for (size_t i = 0; i < asked.size(); ++i) CHECK(sent(asked[i]) > before[i]);

    // What is answered is not.
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
    answer.writePackedGuid(kStranger);
    answer.writeUInt8(0);
    answer.writeString("Midai");
    answer.writeString("");
    for (int i = 0; i < 3; ++i) answer.writeUInt8(1);
    answer.writeUInt8(0);
    s.receive(answer);
    s.receive(world);
    CHECK(names() == 2);
    CHECK(gh.getCachedPlayerName(kStranger) == "Midai");
    gh.setWorldEntryCallback({});
}

// 0x0052af40: nothing of it was there.
TEST_CASE("five idle minutes sit down and go away, thirty log out", "[replay][playtest]") {
    using wowee::game::IdlePlayer;
    using wowee::game::idleSteps;
    IdlePlayer p{.idleMs = 299999, .standing = true};
    CHECK_FALSE(idleSteps(p).sit);
    CHECK_FALSE(idleSteps(p).away);
    p.idleMs = 300000;
    CHECK(idleSteps(p).sit);
    CHECK(idleSteps(p).away);
    CHECK_FALSE(idleSteps(p).logout);
    for (bool IdlePlayer::*no : {&IdlePlayer::fighting, &IdlePlayer::mounted, &IdlePlayer::walking}) {
        IdlePlayer q = p;
        q.*no = true;
        CHECK_FALSE(idleSteps(q).sit);
        CHECK(idleSteps(q).away);
    }
    IdlePlayer seated = p;
    seated.standing = false;
    CHECK_FALSE(idleSteps(seated).sit);
    for (bool IdlePlayer::*no : {&IdlePlayer::onTaxi, &IdlePlayer::away}) {
        IdlePlayer q = p;
        q.*no = true;
        CHECK(idleSteps(q).sit);
        CHECK_FALSE(idleSteps(q).away);
    }
    p.idleMs = 1800000;
    CHECK(idleSteps(p).logout);
    CHECK_FALSE(idleSteps(p).sit);
    p.loggingOut = true;
    CHECK_FALSE(idleSteps(p).logout);
}

TEST_CASE("away ends with a step, and is the server's", "[replay][playtest]") {
    Session s;
    s.spawnPlayer({{UF::PLAYER_FLAGS, 0}});
    auto& gh = s.handler();
    const auto said = [&] { return s.sent().of(Opcode::CMSG_MESSAGECHAT).size(); };
    gh.toggleAfk();
    REQUIRE(gh.isAfk());
    // The jump key ends it too (T641): JumpOrAscendStart 0x005fbf80 calls
    // 0x006d52d0(0) at 0x005fc069, before the jump goes out.
    const size_t beforeJump = said();
    s.handler().sendMovement(Opcode::MSG_MOVE_JUMP);
    CHECK_FALSE(gh.isAfk());
    CHECK(said() == beforeJump + 1);
    gh.toggleAfk();
    REQUIRE(gh.isAfk());
    const size_t before = said();
    s.handler().sendMovement(Opcode::MSG_MOVE_START_FORWARD);
    CHECK_FALSE(gh.isAfk());
    CHECK(said() == before + 1);
    s.handler().sendMovement(Opcode::MSG_MOVE_START_STRAFE_LEFT);
    CHECK(said() == before + 1);

    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FLAGS, 0x2}}));
    CHECK(gh.isAfk());
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FLAGS, 0x4}}));
    CHECK_FALSE(gh.isAfk());
    CHECK(gh.isDnd());

    gh.logoutIdle();
    gh.logoutIdle();
    CHECK(s.sent().of(Opcode::CMSG_LOGOUT_REQUEST).size() == 1);
}

// A line came with a gossip alone, a race library's with a vendor, and none with the rest.
TEST_CASE("a unit says hello as a window opens with it, and farewell", "[replay][playtest]") {
    using NpcLine = wowee::game::GameHandler::NpcLine;
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    s.receive(UpdateObject().create(kGiver, wowee::game::ObjectType::UNIT, {{UF::UNIT_FIELD_HEALTH, 10}}));
    const auto giver = gh.getEntityManager().getEntity(kGiver);
    REQUIRE(giver);
    (void)giver->takeBaseAnimationRequest();
    std::vector<NpcLine> said;
    gh.setNpcLineCallback([&](uint64_t guid, NpcLine line, const glm::vec3&) {
        CHECK(guid == kGiver);
        said.push_back(line);
    });
    gh.setInteractionObject(kGiver);
    CHECK(said == std::vector<NpcLine>{NpcLine::Hello});
    CHECK(giver->takeBaseAnimationRequest());
    // The next window with the same one is not another hello.
    gh.setInteractionObject(kGiver);
    CHECK(said.size() == 1);
    gh.setInteractionObject(0);
    CHECK(said == std::vector<NpcLine>{NpcLine::Hello, NpcLine::Farewell});
    CHECK(giver->takeBaseAnimationRequest());
    // The dead say nothing.
    s.receive(UpdateObject().values(kGiver, {{UF::UNIT_FIELD_HEALTH, 0}}));
    gh.setInteractionObject(kGiver);
    CHECK(said.size() == 2);
    gh.setNpcLineCallback({});
}

// Revived by the server between two maps, the player stayed dead for all that asked: no update
// of the old object ever said so (playtest T59).
TEST_CASE("a death is over where the player's new object lives", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_HEALTH, 0}}));
    REQUIRE(gh.isPlayerDead());
    const auto born = [&](uint32_t health, uint32_t flags) {
        s.receive(UpdateObject().create(Session::kPlayerGuid, wowee::game::ObjectType::PLAYER,
                                        {{UF::UNIT_FIELD_HEALTH, health},
                                         {UF::UNIT_FIELD_MAXHEALTH, 100},
                                         {UF::PLAYER_FLAGS, flags}}));
    };
    // And told as the watchers tell it (T532: the DEATH popup hides on
    // PLAYER_ALIVE alone).
    std::vector<std::string> events;
    gh.setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event == "PLAYER_ALIVE" || event == "PLAYER_UNGHOST") events.push_back(event);
    });
    SECTION("alive") {
        born(50, 0);
        CHECK_FALSE(gh.isPlayerDead());
        CHECK_FALSE(gh.isPlayerGhost());
        CHECK(events == std::vector<std::string>{"PLAYER_ALIVE"});
    }
    SECTION("a ghost") {
        // T537 (FIXER CL): the corpse released onto another map - its
        // health back as a ghost's is PLAYER_ALIVE, as on one map.
        born(1, 0x10);
        CHECK(gh.isPlayerDead());
        CHECK(gh.isPlayerGhost());
        CHECK(events == std::vector<std::string>{"PLAYER_ALIVE"});
        // A ghost's new object again (another map change): nothing more.
        born(1, 0x10);
        CHECK(events.size() == 1);
        born(50, 0);
        CHECK_FALSE(gh.isPlayerGhost());
        CHECK(events == std::vector<std::string>{"PLAYER_ALIVE", "PLAYER_UNGHOST"});
    }
    SECTION("still dead") {
        born(0, 0);
        CHECK(gh.isPlayerDead());
        CHECK(events.empty());
    }
    gh.setAddonEventCallback({});
}

// Each was raised at once for the first token alone, and with an empty unit for one without any
// (playtest T60); the list was sorted and its first taken for the victim.
TEST_CASE("threat events come once a frame, for every token a unit has", "[replay][playtest]") {
    constexpr uint64_t kMob = 0xF130000001000009ull, kStranger = 0xF130000001000010ull;
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    for (const uint64_t guid : {kMob, kStranger})
        s.receive(UpdateObject().create(guid, wowee::game::ObjectType::UNIT, {{UF::UNIT_FIELD_HEALTH, 10}}));
    gh.setTarget(kMob);
    gh.setFocus(kMob);
    std::vector<std::pair<std::string, std::string>> raised;
    gh.setAddonEventCallback([&](const std::string& event, const std::vector<std::string>& args) {
        if (event.starts_with("UNIT_THREAT")) raised.emplace_back(event, args.empty() ? "-" : args[0]);
    });
    const auto threat = [&](uint64_t mob, uint64_t victim, std::vector<std::pair<uint64_t, uint32_t>> list) {
        wowee::network::Packet p(wowee::game::wireOpcode(victim ? Opcode::SMSG_HIGHEST_THREAT_UPDATE
                                                                : Opcode::SMSG_THREAT_UPDATE));
        p.writePackedGuid(mob);
        if (victim) p.writePackedGuid(victim);
        p.writeUInt32(static_cast<uint32_t>(list.size()));
        for (const auto& [guid, value] : list) {
            p.writePackedGuid(guid);
            p.writeUInt32(value);
        }
        s.receive(p);
    };
    // Another is the victim, the player has more threat than it: high, not tanking.
    threat(kMob, kGiver, {{kGiver, 100}, {Session::kPlayerGuid, 105}});
    threat(kMob, 0, {{Session::kPlayerGuid, 106}});
    threat(kStranger, kGiver, {{kGiver, 100}});
    CHECK(raised.empty());
    gh.updateCombatText(0.0f);
    const auto times = [&](const char* event, const char* unit) {
        return std::count(raised.begin(), raised.end(), std::pair<std::string, std::string>(event, unit));
    };
    CHECK(times("UNIT_THREAT_LIST_UPDATE", "target") == 1);
    CHECK(times("UNIT_THREAT_LIST_UPDATE", "focus") == 1);
    CHECK(times("UNIT_THREAT_SITUATION_UPDATE", "player") == 1);
    CHECK(times("UNIT_THREAT_LIST_UPDATE", "") == 0);
    CHECK(raised.size() == 3);
    const auto mine = gh.threatSituation(Session::kPlayerGuid, kMob);
    CHECK(mine.standing.status == 2);
    CHECK_FALSE(mine.standing.victim);
    CHECK(gh.threatSituation(kGiver, kMob).standing.status == 3);
    CHECK(gh.threatStatus(Session::kPlayerGuid) == 2);

    // Out of sight the list goes, and the player is told.
    raised.clear();
    wowee::network::Packet gone(wowee::game::wireOpcode(Opcode::SMSG_DESTROY_OBJECT));
    gone.writeUInt64(kMob);
    gone.writeUInt8(0);
    s.receive(gone);
    gh.updateCombatText(0.0f);
    CHECK(times("UNIT_THREAT_SITUATION_UPDATE", "player") == 1);
    CHECK(gh.threatStatus(Session::kPlayerGuid) == 0);
    gh.setAddonEventCallback({});
}

// 0x00740450: none was shown.
TEST_CASE("getting onto a mount puffs, as one in sight already does not", "[replay][playtest]") {
    using Effect = wowee::game::GameHandler::UnitEffect;
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    std::vector<uint64_t> puffed;
    gh.setUnitEffectCallback([&](uint64_t guid, Effect effect) {
        if (effect == Effect::MountPoof) puffed.push_back(guid);
    });
    s.receive(UpdateObject().create(kGiver, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MOUNTDISPLAYID, 229}}));
    CHECK(puffed.empty());
    const auto rides = [&](uint64_t guid, uint32_t display) {
        s.receive(UpdateObject().values(guid, {{UF::UNIT_FIELD_MOUNTDISPLAYID, display}}));
    };
    rides(kGiver, 229);
    CHECK(puffed.empty());
    rides(kGiver, 0);
    CHECK(puffed.empty());
    rides(kGiver, 230);
    rides(kGiver, 231);
    rides(Session::kPlayerGuid, 229);
    CHECK(puffed == std::vector<uint64_t>{kGiver, kGiver, Session::kPlayerGuid});
    gh.setUnitEffectCallback({});
}

namespace {
// SMSG_AURA_UPDATE of one slot on the player, its own; spell 0 clears it.
wowee::network::Packet playerAura(uint8_t slot, uint32_t spell) {
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AURA_UPDATE));
    p.writePackedGuid(Session::kPlayerGuid);
    p.writeUInt8(slot);
    p.writeUInt32(spell);
    if (spell != 0) {
        p.writeUInt8(0x01 | 0x08 | 0x10);
        p.writeUInt8(80);
        p.writeUInt8(0);
    }
    return p;
}
}  // namespace

// 0x00727760 and 0x00722090 -> 0x0057ea30.
TEST_CASE("the minimap hears of a tracking spell's aura", "[replay][tracking]") {
    constexpr uint32_t kHerbs = 2383, kMinerals = 2580, kOther = 1243;
    int updates = 0;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    for (const uint32_t spell : {kHerbs, kMinerals, kOther}) {
        auto& e = s.handler().spellNameCacheRef()[spell];
        e.name = "Spell";
        e.effectAuraIds[0] = spell == kOther ? 22 : 45;
        if (spell != kMinerals) s.handler().getSpellHandler()->addKnownSpell(spell);
    }
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        if (name == "MINIMAP_UPDATE_TRACKING") ++updates;
    });
    s.handler().setMinimapOtherTracking(2);
    s.receive(playerAura(0, kOther));
    CHECK(updates == 0);
    CHECK(s.handler().minimapOtherTracking() == 2);
    // One the player does not have is none of its tracking.
    s.receive(playerAura(1, kMinerals));
    CHECK(updates == 0);
    s.receive(playerAura(2, kHerbs));
    CHECK(updates == 1);
    CHECK(s.handler().minimapOtherTracking() == -1);
    // Sent again as it is, nothing is new.
    s.receive(playerAura(2, kHerbs));
    CHECK(updates == 1);
    // Gone, with the menu's entry chosen since left alone.
    s.handler().setMinimapOtherTracking(1);
    s.receive(playerAura(2, 0));
    CHECK(updates == 2);
    CHECK(s.handler().minimapOtherTracking() == 1);
    s.handler().setAddonEventCallback(nullptr);
}

// 0x00512ab0: what a unit's tooltip tells of it.
TEST_CASE("a unit's tooltip hears of its name and of its skin", "[replay][tooltip]") {
    constexpr uint64_t kWolf = 0xF130000ABC000001ull;
    std::vector<uint64_t> told;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.receive(UpdateObject().create(kWolf, wowee::game::ObjectType::UNIT,
                                    {{UF::OBJECT_FIELD_ENTRY, 2748},
                                     {UF::UNIT_FIELD_HEALTH, 50}, {UF::UNIT_FIELD_MAXHEALTH, 50},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 32}, {UF::UNIT_FIELD_FLAGS, 0}}));
    s.handler().setUnitTooltipCallback([&](uint64_t guid) { told.push_back(guid); });
    s.receive(UpdateObject().values(kWolf, {{UF::UNIT_FIELD_HEALTH, 20}}));
    s.receive(UpdateObject().values(kWolf, {{UF::UNIT_FIELD_FACTIONTEMPLATE, 35}}));
    s.receive(UpdateObject().values(kWolf, {{UF::UNIT_FIELD_FLAGS, 0x80000}}));
    CHECK(told.empty());
    s.receive(UpdateObject().values(kWolf, {{UF::UNIT_FIELD_FLAGS, 0x4080000}}));
    CHECK(told == std::vector<uint64_t>{kWolf});
    // 0x0072cde0, 0x00728ca0: named.
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CREATURE_QUERY_RESPONSE));
    p.writeUInt32(2748);
    p.writeString("Archaedas");
    for (int i = 0; i < 5; ++i) p.writeString("");
    for (uint32_t v : {0u, 5u, 0u, 1u}) p.writeUInt32(v);
    for (uint32_t v : {0u, 0u, 5988u, 0u, 0u, 0u}) p.writeUInt32(v);
    p.writeFloat(1.0f);
    p.writeFloat(1.0f);
    p.writeUInt8(0);
    for (int i = 0; i < 7; ++i) p.writeUInt32(0);
    s.receive(p);
    CHECK(told == std::vector<uint64_t>{kWolf, kWolf});
    s.handler().setUnitTooltipCallback(nullptr);
}

// 0x0053fad0.
TEST_CASE("a spell removed unlearns no companion", "[replay][companion]") {
    Session s;
    spawnPlayer(s);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback(
        [&](const std::string& name, const std::vector<std::string>&) { events.push_back(name); });
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_REMOVED_SPELL));
    p.writeUInt32(133);
    s.receive(p);
    s.handler().setAddonEventCallback({});
    CHECK(std::count(events.begin(), events.end(), "SPELLS_CHANGED") == 1);
    CHECK(std::count(events.begin(), events.end(), "COMPANION_UNLEARNED") == 0);
    CHECK(std::count(events.begin(), events.end(), "COMPANION_UPDATE") == 0);
}

// The creature cache's row: +0x34, +0x38.
TEST_CASE("a creature's template says what it makes of health and power", "[replay][creature]") {
    Session s;
    spawnPlayer(s);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CREATURE_QUERY_RESPONSE));
    p.writeUInt32(416);
    p.writeString("Wichtel");
    for (int i = 0; i < 5; ++i) p.writeString("");
    for (uint32_t v : {0u, 3u, 23u, 0u}) p.writeUInt32(v);   // flags, type, family, rank
    for (uint32_t v : {0u, 0u, 4449u, 0u, 0u, 0u}) p.writeUInt32(v);
    p.writeFloat(0.85f);
    p.writeFloat(1.25f);
    p.writeUInt8(0);
    for (int i = 0; i < 6; ++i) p.writeUInt32(0);
    p.writeUInt32(121);
    s.receive(p);
    const auto& creatures = s.handler().getCreatureInfoCache();
    REQUIRE(creatures.count(416) == 1);
    CHECK(creatures.at(416).healthModifier == 0.85f);
    CHECK(creatures.at(416).powerModifier == 1.25f);
    CHECK(creatures.at(416).movementId == 121);
}

TEST_CASE("a unit's stats are its own fields", "[replay][stats]") {
    constexpr uint64_t kImp = 0xF1400001A0000001ull;
    Session s;
    spawnPlayer(s);
    s.receive(UpdateObject().create(kImp, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_BYTES_0, 0x00000800}, {UF::UNIT_FIELD_LEVEL, 80},
                                     {UF::UNIT_FIELD_STAT0, 1}, {UF::UNIT_FIELD_STAT1, 79},
                                     {UF::UNIT_FIELD_STAT2, 2}, {UF::UNIT_FIELD_STAT3, 479},
                                     {UF::UNIT_FIELD_STAT4, 367}}));
    const auto* imp = s.handler().getUnitByGuid(kImp);
    REQUIRE(imp);
    const auto stats = wowee::game::GameHandler::statsOf(*imp);
    CHECK(stats.classId == 8);
    CHECK(stats.level == 80);
    CHECK(stats.agility == 79);
    CHECK(stats.intellect == 479);
    CHECK(stats.spirit == 367);
}

// 0x00614190, 0x00740570, 0x00724d90: each token of the unit hears of it.
TEST_CASE("a unit's tokens hear of its fields", "[replay][fieldevents]") {
    constexpr uint64_t kWolf = 0xF130000ABC000001ull;
    Session s;
    spawnPlayer(s);
    s.receive(UpdateObject().create(kWolf, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 50}, {UF::UNIT_FIELD_MAXHEALTH, 50},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 32}, {UF::UNIT_FIELD_FLAGS, 0}}));
    s.handler().setTarget(kWolf);
    s.handler().setFocus(kWolf);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name.rfind("UNIT_", 0) == 0) events.push_back(name + (args.empty() ? "" : " " + args[0]));
    });
    const auto heard = [&](UF field, uint32_t value) {
        events.clear();
        s.receive(UpdateObject().values(kWolf, {{field, value}}));
        std::sort(events.begin(), events.end());
        std::string out;
        for (const auto& e : events) out += e + ";";
        return out;
    };
    CHECK(heard(UF::UNIT_FIELD_HEALTH, 20) == "UNIT_HEALTH focus;UNIT_HEALTH target;");
    CHECK(heard(UF::UNIT_FIELD_HEALTH, 20).empty());
    // The field's own watcher (0x00614190) and 0x00723680 -> 0x0071f8f0.
    CHECK(heard(UF::UNIT_FIELD_FACTIONTEMPLATE, 35) ==
          "UNIT_FACTION focus;UNIT_FACTION focus;UNIT_FACTION target;UNIT_FACTION target;");
    CHECK(heard(UF::UNIT_FIELD_FLAGS, 0x80000) == "UNIT_FLAGS focus;UNIT_FLAGS target;");
    CHECK(heard(UF::UNIT_DYNAMIC_FLAGS, 4) ==
          "UNIT_DYNAMIC_FLAGS focus;UNIT_DYNAMIC_FLAGS target;UNIT_FACTION focus;UNIT_FACTION target;");
    // 0x006143f0
    events.clear();
    wowee::network::Packet aura(wowee::game::wireOpcode(Opcode::SMSG_AURA_UPDATE));
    aura.writePackedGuid(kWolf);
    aura.writeUInt8(0);
    aura.writeUInt32(0);
    s.receive(aura);
    CHECK(std::count(events.begin(), events.end(), "UNIT_AURA target") == 1);
    CHECK(std::count(events.begin(), events.end(), "UNIT_AURA focus") == 1);
    s.handler().setAddonEventCallback({});
}

// 0x00614190's whole-run watchers of a player: the visible items (0x0060c260,
// UNIT_INVENTORY_CHANGED) and the quest log (0x0060c280,
// UNIT_QUEST_LOG_CHANGED), once a block for every token of that player.
TEST_CASE("a player's visible items and quest log fields say so to its tokens", "[replay][fieldevents]") {
    constexpr uint64_t kOther = 0x0000000000000077ull;
    Session s;
    spawnPlayer(s);
    s.receive(UpdateObject().create(kOther, wowee::game::ObjectType::PLAYER, {{UF::UNIT_FIELD_HEALTH, 50}}));
    s.handler().setTarget(kOther);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "UNIT_INVENTORY_CHANGED" || name == "UNIT_QUEST_LOG_CHANGED")
            events.push_back(name + (args.empty() ? "" : " " + args[0]));
    });
    const uint16_t questLog = wowee::game::fieldIndex(UF::PLAYER_QUEST_LOG_START);
    REQUIRE(questLog != 0xFFFF);
    s.receive(UpdateObject().valuesAt(kOther, {{static_cast<uint16_t>(questLog + 1), 3},
                                               {static_cast<uint16_t>(questLog + 6), 4}}));
    CHECK(events == std::vector<std::string>{"UNIT_QUEST_LOG_CHANGED target"});
    events.clear();
    s.receive(UpdateObject().valuesAt(kOther, {{static_cast<uint16_t>(questLog + 125), 39496},
                                               {static_cast<uint16_t>(questLog + 127), 6125}}));
    CHECK(events == std::vector<std::string>{"UNIT_INVENTORY_CHANGED target"});
    events.clear();
    s.receive(UpdateObject().valuesAt(kOther, {{static_cast<uint16_t>(questLog + 125), 39496}}));
    CHECK(events.empty());
    s.handler().setAddonEventCallback({});
}

// Every player's guild news comes from its own object, as 12340 says it: its
// creation (0x006e8280 -> 0x006df7a0), PLAYER_GUILDID (0x006e1bb0) and
// PLAYER_GUILDRANK (0x006d1ae0) - never from a guild packet.
TEST_CASE("a player's guild fields say its guild news (0x006df7a0)", "[replay][fieldevents]") {
    constexpr uint64_t kOther = 0x0000000000000077ull;
    Session s;
    spawnPlayer(s);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "TABARD_CANSAVE_CHANGED" || name == "PLAYER_GUILD_UPDATE")
            events.push_back(name + (args.empty() ? "" : " " + args[0]));
    });
    // Nothing names the new player yet: the tabard event alone.
    s.receive(UpdateObject().create(kOther, wowee::game::ObjectType::PLAYER, {{UF::UNIT_FIELD_HEALTH, 50}}));
    CHECK(events == std::vector<std::string>{"TABARD_CANSAVE_CHANGED"});
    s.handler().setTarget(kOther);
    events.clear();
    const uint16_t unitEnd = wowee::game::fieldIndex(UF::UNIT_END);
    REQUIRE(unitEnd != 0xFFFF);
    s.receive(UpdateObject().valuesAt(kOther, {{static_cast<uint16_t>(unitEnd + 3), 7}}));
    CHECK(events == std::vector<std::string>{"TABARD_CANSAVE_CHANGED", "PLAYER_GUILD_UPDATE target"});
    events.clear();
    s.receive(UpdateObject().valuesAt(kOther, {{static_cast<uint16_t>(unitEnd + 4), 2}}));
    CHECK(events == std::vector<std::string>{"PLAYER_GUILD_UPDATE"});
    events.clear();
    s.receive(UpdateObject().valuesAt(kOther, {{static_cast<uint16_t>(unitEnd + 4), 2}}));
    CHECK(events.empty());
    s.handler().setAddonEventCallback({});
}

// PLAYER_FLAGS' watcher (0x006e1c20 -> 0x006e0fd0) is on every player: it
// says PLAYER_FLAGS_CHANGED to each token of that player first, and only
// then, for the player's own, the ghost and resting answers.
TEST_CASE("every player's flags say PLAYER_FLAGS_CHANGED first (0x006e0fd0)", "[replay][fieldevents]") {
    constexpr uint64_t kOther = 0x0000000000000079ull;
    Session s;
    spawnPlayer(s);
    s.receive(UpdateObject().create(kOther, wowee::game::ObjectType::PLAYER, {{UF::UNIT_FIELD_HEALTH, 50}}));
    s.handler().setTarget(kOther);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "PLAYER_FLAGS_CHANGED" || name == "PLAYER_UNGHOST" || name == "PLAYER_UPDATE_RESTING")
            events.push_back(name + (args.empty() ? "" : " " + args[0]));
    });
    // Another player going away: its own tokens, here the target.
    s.receive(UpdateObject().values(kOther, {{UF::PLAYER_FLAGS, 0x2}}));
    CHECK(events == std::vector<std::string>{"PLAYER_FLAGS_CHANGED target"});
    events.clear();
    // The player's own resting, then a ghost coming back: the flags first.
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FLAGS, 0x20}}));
    CHECK(events == std::vector<std::string>{"PLAYER_FLAGS_CHANGED player", "PLAYER_UPDATE_RESTING"});
    events.clear();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FLAGS, 0x10}}));
    events.clear();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FLAGS, 0}}));
    REQUIRE(events.size() >= 2);
    CHECK(events[0] == "PLAYER_FLAGS_CHANGED player");
    CHECK(std::find(events.begin(), events.end(), "PLAYER_UNGHOST") != events.end());
    s.handler().setAddonEventCallback({});
}

// GetGuildInfo (0x005eaaf0) asks for an unknown guild with the callback
// 0x005e7760, one per call; each found answer raises PLAYER_GUILD_UPDATE for
// the unit's tokens, after the guild's own players are told (0x006e1b90).
TEST_CASE("GetGuildInfo's callbacks say the guild when it comes (0x005e7760)", "[replay][fieldevents]") {
    constexpr uint64_t kOther = 0x0000000000000078ull;
    constexpr uint32_t kGuild = 4242;
    Session s;
    spawnPlayer(s);
    s.receive(UpdateObject().create(kOther, wowee::game::ObjectType::PLAYER, {{UF::UNIT_FIELD_HEALTH, 50}}));
    s.handler().setTarget(kOther);
    const uint16_t unitEnd = wowee::game::fieldIndex(UF::UNIT_END);
    REQUIRE(unitEnd != 0xFFFF);
    s.receive(UpdateObject().valuesAt(kOther, {{static_cast<uint16_t>(unitEnd + 3), kGuild}}));
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "TABARD_CANSAVE_CHANGED" || name == "PLAYER_GUILD_UPDATE")
            events.push_back(name + (args.empty() ? "" : " " + args[0]));
    });
    s.handler().askGuildInfoFor(kGuild, kOther);
    s.handler().askGuildInfoFor(kGuild, kOther);
    const auto answer = [&s](const char* name) {
        wowee::network::Packet query(wowee::game::wireOpcode(Opcode::SMSG_GUILD_QUERY_RESPONSE));
        query.writeUInt32(kGuild);
        query.writeString(name);
        for (int i = 0; i < 10; ++i) query.writeString(i == 0 ? "Meister" : "");
        for (int i = 0; i < 5; ++i) query.writeUInt32(0);
        query.writeUInt32(1);
        s.receive(query);
    };
    answer("Callback Gilde");
    CHECK(events == std::vector<std::string>{"TABARD_CANSAVE_CHANGED", "PLAYER_GUILD_UPDATE target",
                                             "PLAYER_GUILD_UPDATE target", "PLAYER_GUILD_UPDATE target"});
    // Known now: no callback is left, and none is added.
    events.clear();
    s.handler().askGuildInfoFor(kGuild, kOther);
    answer("Callback Gilde");
    CHECK(events == std::vector<std::string>{"TABARD_CANSAVE_CHANGED", "PLAYER_GUILD_UPDATE target"});
    s.handler().setAddonEventCallback({});
}

// 0x0071f8f0 from the watchers 0x00723680, 0x00728d60, 0x0073c330, 0x00724d90,
// 0x006d1b20 and 0x006d1b60: the unit's UNIT_FACTION; for the player the
// quest givers asked again and every unit not answering to it (0x00718e50);
// a player's duel team also the units answering to it (0x00718f00).
TEST_CASE("a unit's reaction watchers judge it again (0x0071f8f0)", "[replay][fieldevents]") {
    constexpr uint64_t kWolf = 0xF130000ABC000001ull;
    constexpr uint64_t kImp = 0xF1400001A0000002ull;
    constexpr uint64_t kOther = 0x0000000000000077ull;
    constexpr uint64_t kTotem = 0xF130000ABC000003ull;
    Session s;
    spawnPlayer(s);
    s.setConnected(true);
    const uint32_t self = static_cast<uint32_t>(Session::kPlayerGuid);
    s.receive(UpdateObject().create(kWolf, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 50}, {UF::UNIT_FIELD_FACTIONTEMPLATE, 32}}));
    s.receive(UpdateObject().create(kImp, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 50}, {UF::UNIT_FIELD_CREATEDBY, self}}));
    s.receive(UpdateObject().create(kOther, wowee::game::ObjectType::PLAYER, {{UF::UNIT_FIELD_HEALTH, 50}}));
    s.receive(UpdateObject().create(kTotem, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 5}, {UF::UNIT_FIELD_CREATEDBY, 0x77}}));
    s.handler().setTarget(kWolf);
    s.handler().setFocus(kImp);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "UNIT_FACTION" || name == "PET_BAR_UPDATE")
            events.push_back(name + (args.empty() ? "" : " " + args[0]));
    });
    const auto asked = [&] { return s.sent().of(Opcode::CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY).size(); };
    const auto heard = [&](uint64_t guid, UF field, uint32_t value) {
        events.clear();
        s.receive(UpdateObject().values(guid, {{field, value}}));
        std::sort(events.begin(), events.end());
        std::string out;
        for (const auto& e : events) out += e + ";";
        return out;
    };
    // Another unit: its own tokens only, nothing asked.
    size_t before = asked();
    CHECK(heard(kWolf, UF::UNIT_FIELD_CHARMEDBY, 0x99) == "UNIT_FACTION target;");
    CHECK(heard(kWolf, UF::UNIT_FIELD_SUMMONEDBY_LO, 0x99) == "UNIT_FACTION target;");
    CHECK(heard(kWolf, UF::UNIT_FIELD_FLAGS, 0x100) == "UNIT_FACTION target;");
    CHECK(heard(kWolf, UF::UNIT_FIELD_BYTES_2, 0x100) == "UNIT_FACTION target;");
    CHECK(asked() == before);
    // The player: itself, the quest givers, and the wolf - not the imp it made.
    CHECK(heard(Session::kPlayerGuid, UF::UNIT_FIELD_BYTES_2, 0x100) == "UNIT_FACTION player;UNIT_FACTION target;");
    CHECK(asked() == before + 1);
    // Its own CHARMEDBY: 0x00728d60 and 0x006d1b60, then PET_BAR_UPDATE.
    CHECK(heard(Session::kPlayerGuid, UF::UNIT_FIELD_CHARMEDBY, 0x99) ==
          "PET_BAR_UPDATE;UNIT_FACTION player;UNIT_FACTION player;UNIT_FACTION target;UNIT_FACTION target;");
    CHECK(asked() == before + 3);
    // Another player's duel team: it and the totem it made (no token: the
    // totem targeted to hear it).
    s.handler().setTarget(kTotem);
    CHECK(heard(kOther, UF::PLAYER_DUEL_TEAM, 1) == "UNIT_FACTION target;");
    s.handler().setTarget(kOther);
    CHECK(heard(kOther, UF::PLAYER_DUEL_TEAM, 2) == "UNIT_FACTION target;");
    CHECK(asked() == before + 3);
    s.handler().setAddonEventCallback({});
}

// 0x006d8870 empties the party slots (0x0052d6e0(0)) and fills them again
// (0x0052d410), each judging reactions again (0x0071f8f0(1)); the player's
// cascade asks the quest givers again. SMSG_GROUP_DESTROYED empties them
// (0x006cbe40 -> 0x0052d6e0(1)); the ghost flag asks twice (0x006df710).
TEST_CASE("party rosters and the ghost flag judge reactions again", "[replay][fieldevents]") {
    constexpr uint64_t kMate = 0x1001;
    constexpr uint64_t kBot = 0xF130000ABC000009ull;
    Session s;
    spawnPlayer(s);
    s.setConnected(true);
    s.receive(UpdateObject().create(kMate, wowee::game::ObjectType::PLAYER, {{UF::UNIT_FIELD_HEALTH, 50}}));
    s.receive(UpdateObject().create(kBot, wowee::game::ObjectType::UNIT, {{UF::UNIT_FIELD_HEALTH, 50}}));
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "UNIT_FACTION") events.push_back(args.empty() ? "" : args[0]);
    });
    const auto heard = [&](const char* token) { return std::count(events.begin(), events.end(), token); };
    const auto asked = [&] { return s.sent().of(Opcode::CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY).size(); };
    uint32_t counter = 0;
    const auto roster = [&] {
        events.clear();
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
        p.writeUInt8(0);
        for (int i = 0; i < 3; ++i) p.writeUInt8(0);
        p.writeUInt64(0x1234);
        p.writeUInt32(++counter);
        p.writeUInt32(2);
        for (int i = 0; i < 2; ++i) {
            p.writeString(i == 0 ? "Mate" : "Bot");
            p.writeUInt64(i == 0 ? kMate : kBot);
            for (int b = 0; b < 4; ++b) p.writeUInt8(b == 0 ? 1 : 0);
        }
        p.writeUInt64(Session::kPlayerGuid);
        for (int i = 0; i < 12; ++i) p.writeUInt8(0);
        s.receive(p);
    };
    size_t before = asked();
    // From no party: the emptying (the player), then each slot with the party
    // count still none (the player each time; the bot is no player object).
    roster();
    CHECK(asked() == before + 3);
    CHECK(heard("player") == 3);
    // Again: the emptying judges both slots and the player; the filling the
    // mate alone.
    before = asked();
    roster();
    CHECK(asked() == before + 1);
    CHECK(heard("player") == 1);
    CHECK(heard("party1") == 3);
    CHECK(heard("party2") == 2);
    before = asked();
    events.clear();
    s.receive(wowee::network::Packet(wowee::game::wireOpcode(Opcode::SMSG_GROUP_DESTROYED)));
    CHECK(asked() == before + 1);
    CHECK(heard("player") == 1);
    before = asked();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FLAGS, 0x10}}));
    CHECK(asked() == before + 2);
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FLAGS, 0x10}}));
    CHECK(asked() == before + 2);
    s.handler().setAddonEventCallback({});
}

// 0x006cbec0: a LEAVE that went through (result 0) empties the party slots
// (0x0052d6e0(1)) before ERR_LEFT_GROUP_YOU, as SMSG_GROUP_UNINVITE does.
TEST_CASE("leaving the group by the command result empties the party", "[replay][fieldevents]") {
    constexpr uint64_t kMate = 0x1001;
    Session s;
    spawnPlayer(s);
    s.setConnected(true);
    s.receive(UpdateObject().create(kMate, wowee::game::ObjectType::PLAYER, {{UF::UNIT_FIELD_HEALTH, 50}}));
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    list.writeUInt8(0);
    for (int i = 0; i < 3; ++i) list.writeUInt8(0);
    list.writeUInt64(0x1234);
    list.writeUInt32(1);
    list.writeUInt32(1);
    list.writeString("Mate");
    list.writeUInt64(kMate);
    for (int b = 0; b < 4; ++b) list.writeUInt8(b == 0 ? 1 : 0);
    list.writeUInt64(kMate);
    for (int i = 0; i < 12; ++i) list.writeUInt8(0);
    s.receive(list);
    REQUIRE(s.handler().isInGroup());
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "UNIT_FACTION") events.push_back("UNIT_FACTION " + (args.empty() ? std::string() : args[0]));
        if (name == "CANCEL_SUMMON") events.push_back(name);
    });
    const auto asked = [&] { return s.sent().of(Opcode::CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY).size(); };
    const size_t before = asked();
    const auto result = [&](uint32_t command, uint32_t code) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PARTY_COMMAND_RESULT));
        p.writeUInt32(command);
        p.writeString("");
        p.writeUInt32(code);
        p.writeUInt32(0);
        s.receive(p);
    };
    result(2, 6);   // a refused leave (ERR_NOT_IN_GROUP) empties nothing
    CHECK(s.handler().isInGroup());
    CHECK(events.empty());
    result(2, 0);
    CHECK_FALSE(s.handler().isInGroup());
    CHECK(asked() == before + 1);   // the player judged again
    CHECK(std::count(events.begin(), events.end(), "UNIT_FACTION player") == 1);
    REQUIRE_FALSE(events.empty());
    CHECK(events.back() == "CANCEL_SUMMON");
    s.handler().setAddonEventCallback({});
}

// 0x006cbec0 result 0xe: a failed swap (operation 4) says its line and then
// RAID_ROSTER_UPDATE (006c0000.c:10217); for any other operation the line only.
TEST_CASE("a failed raid swap says RAID_ROSTER_UPDATE (0x006cbec0)", "[replay][fieldevents]") {
    Session s;
    spawnPlayer(s);
    s.setConnected(true);
    int rosters = 0;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        if (name == "RAID_ROSTER_UPDATE") ++rosters;
    });
    const auto result = [&](uint32_t command, uint32_t code) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PARTY_COMMAND_RESULT));
        p.writeUInt32(command);
        p.writeString("");
        p.writeUInt32(code);
        p.writeUInt32(0);
        s.receive(p);
    };
    result(0, 14);
    CHECK(rosters == 0);
    result(4, 14);
    CHECK(rosters == 1);
    s.handler().setAddonEventCallback({});
}

// T596: inventory code 59 is game error 0x182, ERR_CANT_BE_DISENCHANTED,
// which the interface has no words for - 0x005216f0 then raises no
// UI_ERROR_MESSAGE (no English stand-in); another code still says its line.
TEST_CASE("inventory code 59 says no line without its global string (T596)", "[replay][fieldevents]") {
    Session s;
    spawnPlayer(s);
    s.setConnected(true);
    std::vector<std::string> lines;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "UI_ERROR_MESSAGE") lines.push_back(args.empty() ? std::string() : args[0]);
    });
    const auto failure = [&](uint8_t code) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_INVENTORY_CHANGE_FAILURE));
        p.writeUInt8(code);
        p.writeUInt64(0);
        p.writeUInt64(0);
        p.writeUInt8(0);
        s.receive(p);
    };
    failure(59);
    CHECK(lines.empty());
    failure(3);
    CHECK(lines.size() == 1);
    s.handler().setAddonEventCallback({});
}

// 0x00519780: UNIT_COMBO_POINTS through 0x0060bf10 - every token of the
// player, so 'target' too when the player has itself targeted.
TEST_CASE("combo points are said to every token of the player", "[replay][fieldevents]") {
    Session s;
    spawnPlayer(s);
    s.setConnected(true);
    s.handler().setTarget(Session::kPlayerGuid);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "UNIT_COMBO_POINTS") events.push_back(args.empty() ? std::string() : args[0]);
    });
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_UPDATE_COMBO_POINTS));
    p.writePackedGuid(0xF130000ABC000009ull);
    p.writeUInt8(3);
    s.receive(p);
    CHECK(std::count(events.begin(), events.end(), "player") == 1);
    CHECK(std::count(events.begin(), events.end(), "target") == 1);
    s.handler().setAddonEventCallback({});
}

// 0x0053cf10, the cast check rescan, ends in SPELL_UPDATE_USABLE (0xf5)
// whatever it found: after PLAYER_CONTROL_LOST / GAINED (0x00520fe0) and
// before UNIT_COMBO_POINTS (0x00519780).
TEST_CASE("control and combo points run the whole cast check rescan", "[replay][fieldevents]") {
    Session s;
    spawnPlayer(s);
    s.setConnected(true);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        if (name == "PLAYER_CONTROL_LOST" || name == "PLAYER_CONTROL_GAINED" || name == "SPELL_UPDATE_USABLE" ||
            name == "UNIT_COMBO_POINTS")
            events.push_back(name);
    });
    const auto control = [&](bool on) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CLIENT_CONTROL_UPDATE));
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt8(on ? 1 : 0);
        s.receive(p);
    };
    control(false);
    CHECK(events == std::vector<std::string>{"PLAYER_CONTROL_LOST", "SPELL_UPDATE_USABLE"});
    events.clear();
    control(false);  // unchanged: nothing (0x00520fe0 returns)
    CHECK(events.empty());
    control(true);
    CHECK(events == std::vector<std::string>{"PLAYER_CONTROL_GAINED", "SPELL_UPDATE_USABLE"});
    events.clear();
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_UPDATE_COMBO_POINTS));
    p.writePackedGuid(0xF130000ABC000009ull);
    p.writeUInt8(2);
    s.receive(p);
    CHECK(events == std::vector<std::string>{"SPELL_UPDATE_USABLE", "UNIT_COMBO_POINTS"});
    s.handler().setAddonEventCallback({});
}

// 0x00524bf0 / 0x005241b0: a target taken or let go runs the rescan
// 0x0053cf10 first, then PLAYER_TARGET_CHANGED (0x9d).
TEST_CASE("a target change rescans before it is said", "[replay][fieldevents]") {
    Session s;
    spawnPlayer(s);
    s.setConnected(true);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        if (name == "SPELL_UPDATE_USABLE" || name == "PLAYER_TARGET_CHANGED") events.push_back(name);
    });
    s.handler().setTarget(Session::kPlayerGuid);
    CHECK(events == std::vector<std::string>{"SPELL_UPDATE_USABLE", "PLAYER_TARGET_CHANGED"});
    events.clear();
    s.handler().clearTarget();
    CHECK(events == std::vector<std::string>{"SPELL_UPDATE_USABLE", "PLAYER_TARGET_CHANGED"});
    s.handler().setAddonEventCallback({});
}

// 0x00727760 / 0x00722090 -> 0x005aab10: an aura come to or gone from the
// player names every action slot casting its spell.
TEST_CASE("a player's aura that comes or goes names its action slots", "[replay][fieldevents]") {
    constexpr uint32_t kSpell = 1459, kOther = 1460;
    Session s;
    spawnPlayer(s);
    s.setConnected(true);
    auto& gh = s.handler();
    gh.setActionBarSlot(2, wowee::game::ActionBarSlot::SPELL, kSpell);
    gh.setActionBarSlot(40, wowee::game::ActionBarSlot::SPELL, kSpell);
    gh.setActionBarSlot(5, wowee::game::ActionBarSlot::SPELL, kOther);
    // A macro showing the spell counts (0x005a89f0); one showing another, or
    // an item slot, does not.
    gh.setActionBarSlot(7, wowee::game::ActionBarSlot::MACRO, 21);
    gh.setActionBarSlot(8, wowee::game::ActionBarSlot::MACRO, 22);
    gh.setActionBarSlot(9, wowee::game::ActionBarSlot::ITEM, 6948);
    gh.setMacroShownSpellResolver([](uint32_t macro) -> uint32_t { return macro == 21 ? kSpell : kOther; });
    std::vector<std::string> slots;
    gh.setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "ACTIONBAR_SLOT_CHANGED") slots.push_back(args.empty() ? "-" : args[0]);
    });
    const auto aura = [&](uint32_t spell) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AURA_UPDATE));
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt8(0);
        p.writeUInt32(spell);
        if (spell != 0) {
            p.writeUInt8(0x02 | 0x08);
            p.writeUInt8(80);
            p.writeUInt8(0);
        }
        s.receive(p);
    };
    aura(kSpell);
    CHECK(slots == std::vector<std::string>{"3", "8", "41"});
    slots.clear();
    aura(kSpell);   // the same aura again: nothing came or went
    CHECK(slots.empty());
    aura(0);
    CHECK(slots == std::vector<std::string>{"3", "8", "41"});
    gh.setAddonEventCallback({});
    gh.setMacroShownSpellResolver({});
}

// The item's record in the cache: the socketing window opens only on one
// (0x005c4680 -> 0x0067ca30).
static void knowSocketItem(Session& s, uint32_t entry) {
    auto& info = s.handler().itemInfoCacheRef()[entry];
    info.entry = entry;
    info.valid = true;
}

// 0x005c4ef0
TEST_CASE("the socketing window hears of the gems that went in", "[replay][fieldevents]") {
    constexpr uint64_t kHelm = 0x4000000000000777ull;
    Session s;
    spawnPlayer(s);
    s.receive(UpdateObject().create(kHelm, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 39496}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    REQUIRE(s.handler().onlineItemsRef().count(kHelm) == 1);
    knowSocketItem(s, 39496);
    int updates = 0;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        if (name == "SOCKET_INFO_UPDATE") ++updates;
    });
    // ITEM_FIELD_ENCHANTMENT_1_1, eight on from the stack's count; the first socket's
    // is the third enchantment.
    const auto socket = static_cast<uint16_t>(wowee::game::fieldIndex(UF::ITEM_FIELD_STACK_COUNT) + 8 + 6);
    s.receive(UpdateObject().valuesAt(kHelm, {{socket, 3621}}));
    CHECK(updates == 0);
    s.handler().openSocketing(kHelm);
    updates = 0;
    s.receive(UpdateObject().valuesAt(kHelm, {{socket, 3448}}));
    CHECK(updates == 1);
    s.receive(UpdateObject().valuesAt(kHelm, {{socket, 3448}}));
    CHECK(updates == 1);
    s.handler().setAddonEventCallback({});
}

// 0x005ee020: the rune's type, RUNE_TYPE_UPDATE, then the usability rescan
// 0x0053cf10 (SPELL_UPDATE_USABLE).
TEST_CASE("a converted rune asks what can be cast again (0x005ee020)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "RUNE_TYPE_UPDATE") events.push_back(name + " " + args.at(0));
        if (name == "SPELL_UPDATE_USABLE") events.push_back(name);
    });
    wowee::network::Packet convert(wowee::game::wireOpcode(Opcode::SMSG_CONVERT_RUNE));
    convert.writeUInt8(2);
    convert.writeUInt8(3);
    s.receive(convert);
    CHECK(events == std::vector<std::string>{"RUNE_TYPE_UPDATE 3", "SPELL_UPDATE_USABLE"});
    s.handler().setAddonEventCallback({});
}

// 0x006e6330 case 0x50b -> 0x007081b0: the ids go into the item at once, a zero
// leaves its slot; 0x00707f50 redraws.
TEST_CASE("a socketing answer puts its gems into the item at once (0x007081b0)", "[replay][fieldevents]") {
    constexpr uint64_t kHelm = 0x4000000000000777ull;
    Session s;
    spawnPlayer(s);
    const auto base = static_cast<uint16_t>(wowee::game::fieldIndex(UF::ITEM_FIELD_STACK_COUNT) + 8);
    s.receive(UpdateObject().create(kHelm, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 39496}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    s.receive(UpdateObject().valuesAt(kHelm, {{static_cast<uint16_t>(base + 9), 3621}}));
    REQUIRE(s.handler().onlineItemsRef().count(kHelm) == 1);
    knowSocketItem(s, 39496);
    s.handler().openSocketing(kHelm);
    int updates = 0;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        if (name == "SOCKET_INFO_UPDATE") ++updates;
    });
    wowee::network::Packet result(wowee::game::wireOpcode(Opcode::SMSG_SOCKET_GEMS_RESULT));
    result.writeUInt64(kHelm);
    result.writeUInt32(3448);
    result.writeUInt32(0);
    result.writeUInt32(3520);
    result.writeUInt32(2900);
    s.receive(result);
    const auto& item = s.handler().onlineItemsRef().at(kHelm);
    CHECK(item.socketEnchantIds[0] == 3448);
    CHECK(item.socketEnchantIds[1] == 3621);
    CHECK(item.socketEnchantIds[2] == 3520);
    CHECK(item.enchantIds[2] == 3448);
    CHECK(item.enchantIds[3] == 3621);
    CHECK(item.enchantIds[4] == 3520);
    CHECK(item.enchantIds[5] == 2900);
    const auto entity = s.handler().getEntityManager().getEntity(kHelm);
    REQUIRE(entity);
    CHECK(entity->getField(static_cast<uint16_t>(base + 6)) == 3448);
    CHECK(entity->getField(static_cast<uint16_t>(base + 15)) == 2900);
    CHECK(updates == 1);
    // The realm's own field update with the same id changes nothing more.
    s.receive(UpdateObject().valuesAt(kHelm, {{static_cast<uint16_t>(base + 6), 3448}}));
    CHECK(updates == 1);
    // An item the client does not hold: nothing.
    wowee::network::Packet other(wowee::game::wireOpcode(Opcode::SMSG_SOCKET_GEMS_RESULT));
    other.writeUInt64(0x4000000000000999ull);
    for (int i = 0; i < 4; ++i) other.writeUInt32(1);
    s.receive(other);
    CHECK(updates == 1);
    s.handler().setAddonEventCallback({});
}

// AcceptSockets (0x005c4ff0) only sends; a placed gem leaves its socket when
// its object goes (0x005c4f40), the item's end closes the window.
TEST_CASE("AcceptSockets only sends; the gems go with their objects (0x005c4f40)", "[replay][fieldevents]") {
    constexpr uint64_t kHelm = 0x4000000000000777ull;
    constexpr uint64_t kGem = 0x4000000000000778ull;
    Session s;
    spawnPlayer(s);
    s.receive(UpdateObject().create(kHelm, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 39496}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    s.receive(UpdateObject().create(kGem, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 40111}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    auto& gh = s.handler();
    std::vector<std::string> events;
    gh.setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        if (name.rfind("SOCKET_INFO", 0) == 0) events.push_back(name);
    });
    // 0x005c4680(item) without the item's record cached: nothing opens,
    // SOCKET_INFO_CLOSE, and the record is not asked for (no callback).
    const size_t queriesBefore = s.sent().of(Opcode::CMSG_ITEM_QUERY_SINGLE).size();
    gh.openSocketing(kHelm);
    CHECK(events == std::vector<std::string>{"SOCKET_INFO_CLOSE"});
    CHECK_FALSE(gh.isSocketingOpen());
    CHECK(s.sent().of(Opcode::CMSG_ITEM_QUERY_SINGLE).size() == queriesBefore);
    knowSocketItem(s, 39496);
    gh.openSocketing(kHelm);
    CHECK(events == std::vector<std::string>{"SOCKET_INFO_CLOSE", "SOCKET_INFO_UPDATE"});
    REQUIRE(gh.isSocketingOpen());
    REQUIRE(gh.setSocketGem(0, kGem, 40111));
    events.clear();
    gh.acceptSockets();
    CHECK(s.sent().of(Opcode::CMSG_SOCKET_GEMS).size() == 1);
    CHECK(events.empty());
    CHECK(gh.getSocketPendingGemGuid(0) == kGem);
    const auto destroy = [&](uint64_t guid) {
        wowee::network::Packet gone(wowee::game::wireOpcode(Opcode::SMSG_DESTROY_OBJECT));
        gone.writeUInt64(guid);
        gone.writeUInt8(0);
        s.receive(gone);
    };
    destroy(kGem);
    CHECK(gh.getSocketPendingGemGuid(0) == 0);
    CHECK(events == std::vector<std::string>{"SOCKET_INFO_UPDATE"});
    // Nothing placed: no packet.
    gh.acceptSockets();
    CHECK(s.sent().of(Opcode::CMSG_SOCKET_GEMS).size() == 1);
    destroy(kHelm);
    CHECK(events.back() == "SOCKET_INFO_CLOSE");
    CHECK_FALSE(gh.isSocketingOpen());
    // CloseSocketInfo (0x005c49c0 -> 0x005c4680(0, 0)) says it again with
    // nothing open.
    events.clear();
    gh.closeSocketing();
    CHECK(events == std::vector<std::string>{"SOCKET_INFO_CLOSE"});
    gh.setAddonEventCallback({});
}

// T514: GrantLevel (0x00523160) asks 0x006de9e0 and says its refusal; a
// linked, lower, friendly player with levels left to grant gets CMSG_GRANT_LEVEL.
TEST_CASE("GrantLevel refuses or grants as 0x006de9e0 answers (T514)", "[replay][playtest]") {
    constexpr uint64_t kFriend = 0x0000000000000777ull;
    Session s;
    s.setConnected(true);
    s.handler().setFactionTemplates({{35u, {.id = 35, .faction = 31, .factionGroup = 1, .friendGroup = 1}}});
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100},
                   {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::UNIT_FIELD_LEVEL, 30},
                   {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}});
    auto& gh = s.handler();
    std::vector<std::string> errors;
    gh.setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "UI_ERROR_MESSAGE" && !args.empty()) errors.push_back(args.back());
    });
    CHECK(gh.referAFriendGrantCheck(0) == 8);
    CHECK(gh.referAFriendGrantCheck(kFriend) == 4);
    s.receive(replay::UpdateObject().create(kFriend, wowee::game::ObjectType::PLAYER,
                                            {{UF::UNIT_FIELD_HEALTH, 100},
                                             {UF::UNIT_FIELD_LEVEL, 20},
                                             {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}}));
    CHECK(gh.referAFriendGrantCheck(kFriend) == 1);
    s.receive(replay::UpdateObject().values(kFriend, {{UF::UNIT_DYNAMIC_FLAGS, 0x40u}}));
    CHECK(gh.referAFriendGrantCheck(kFriend) == 3);   // no levels to grant
    s.receive(replay::UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FIELD_BYTES, 0x0200u}}));
    CHECK(gh.referAFriendGrantCheck(kFriend) == 0);
    s.receive(replay::UpdateObject().values(kFriend, {{UF::UNIT_FIELD_LEVEL, 30}}));
    CHECK(gh.referAFriendGrantCheck(kFriend) == 2);
    s.receive(replay::UpdateObject().values(kFriend, {{UF::UNIT_FIELD_LEVEL, 60}}));
    CHECK(gh.referAFriendGrantCheck(kFriend) == 7);
    s.receive(replay::UpdateObject().values(kFriend, {{UF::UNIT_FIELD_LEVEL, 20}}));
    gh.grantLevel(kFriend);
    CHECK(s.sent().of(Opcode::CMSG_GRANT_LEVEL).size() == 1);
    gh.setAddonEventCallback({});
}

// 0x005d3120 (SMSG_PET_BROKEN) only puts ERR_PET_BROKEN on screen.
TEST_CASE("a broken pet bond only says so (0x005d3120)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        events.push_back(name);
    });
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PET_BROKEN));
    s.receive(p);
    s.handler().raiseQueuedAddonEvents();
    CHECK(std::count(events.begin(), events.end(), std::string("UNIT_PET")) == 0);
    CHECK(std::count(events.begin(), events.end(), std::string("PET_UI_UPDATE")) == 0);
    CHECK(std::count(events.begin(), events.end(), std::string("UI_ERROR_MESSAGE")) == 1);
    s.handler().setAddonEventCallback({});
}

// 0x006cf740 raises a member's stats events through 0x0060bf10 - every token
// naming it, target too - UNIT_PET for a pet guid that moved, and the pet's
// for every token naming the pet.
TEST_CASE("party stats events go to every token of the member and its pet (0x006cf740)", "[replay][playtest]") {
    constexpr uint64_t kMember = 0x1001, kPet = 0xF140000123000001ull;
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    auto& gh = s.handler();
    wowee::network::Packet group(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    group.writeUInt8(0);
    for (int i = 0; i < 3; ++i) group.writeUInt8(0);
    group.writeUInt64(0x1234);
    group.writeUInt32(1);
    group.writeUInt32(1);
    group.writeString("Nahbert");
    group.writeUInt64(kMember);
    for (int i = 0; i < 4; ++i) group.writeUInt8(i == 0 ? 1 : 0);
    group.writeUInt64(Session::kPlayerGuid);
    for (int i = 0; i < 12; ++i) group.writeUInt8(0);
    s.receive(group);
    gh.setTarget(kMember);
    std::vector<std::string> events;
    gh.setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name.rfind("UNIT_", 0) == 0 && !args.empty()) events.push_back(name + " " + args[0]);
    });
    const auto seen = [&](const char* line) { return std::count(events.begin(), events.end(), std::string(line)); };
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PARTY_MEMBER_STATS));
    p.writePackedGuid(kMember);
    p.writeUInt32(0x0002 | 0x0400 | 0x2000);
    p.writeUInt32(900);    // health
    p.writeUInt64(kPet);   // pet guid
    p.writeUInt32(300);    // pet health
    s.receive(p);
    gh.raiseQueuedAddonEvents();
    CHECK(seen("UNIT_HEALTH party1") == 1);
    CHECK(seen("UNIT_HEALTH target") == 1);
    CHECK(seen("UNIT_PET party1") == 1);
    CHECK(seen("UNIT_HEALTH partypet1") == 1);
    // The same pet again: no UNIT_PET.
    events.clear();
    wowee::network::Packet q(wowee::game::wireOpcode(Opcode::SMSG_PARTY_MEMBER_STATS));
    q.writePackedGuid(kMember);
    q.writeUInt32(0x0400);
    q.writeUInt64(kPet);
    s.receive(q);
    CHECK(seen("UNIT_PET party1") == 0);
    // The pet's name (0x800 -> 0x00512b00) and model (0x1000 -> 0x00618110),
    // each only as it moves.
    const auto petLook = [&](const char* name, uint16_t model) {
        events.clear();
        wowee::network::Packet r(wowee::game::wireOpcode(Opcode::SMSG_PARTY_MEMBER_STATS));
        r.writePackedGuid(kMember);
        r.writeUInt32(0x0800 | 0x1000);
        r.writeString(name);
        r.writeUInt16(model);
        s.receive(r);
        gh.raiseQueuedAddonEvents();
    };
    petLook("Wuff", 1234);
    CHECK(seen("UNIT_NAME_UPDATE partypet1") == 1);
    CHECK(seen("UNIT_PORTRAIT_UPDATE partypet1") == 1);
    CHECK(seen("UNIT_MODEL_CHANGED partypet1") == 1);
    petLook("Wuff", 1234);
    CHECK(events.empty());
    petLook("Wauz", 1234);
    CHECK(seen("UNIT_NAME_UPDATE partypet1") == 1);
    CHECK(seen("UNIT_MODEL_CHANGED partypet1") == 0);
    // The vehicle seat (0x80000 -> 0x00749fb0), only as it moves, last.
    std::vector<std::pair<uint64_t, uint32_t>> seats;
    gh.setPartySeatMovedCallback([&](uint64_t guid, uint32_t seat) { seats.emplace_back(guid, seat); });
    const auto seat = [&](uint32_t id) {
        wowee::network::Packet r(wowee::game::wireOpcode(Opcode::SMSG_PARTY_MEMBER_STATS));
        r.writePackedGuid(kMember);
        r.writeUInt32(0x80000);
        r.writeUInt32(id);
        s.receive(r);
    };
    seat(2343);
    seat(2343);
    seat(0);
    REQUIRE(seats.size() == 2);
    CHECK(seats[0] == std::make_pair(kMember, 2343u));
    CHECK(seats[1] == std::make_pair(kMember, 0u));
    gh.setPartySeatMovedCallback({});
    gh.setAddonEventCallback({});
}

// 0x0074d070 -> 0x007498e0: a group member's player made in sight on no
// vehicle while its group record says vehicle (status 0x200) is said to
// leave it - EXITING to each token, then EXITED with no sound to each.
TEST_CASE("a member made in sight off a vehicle its record names leaves it (0x007498e0)", "[replay][playtest]") {
    constexpr uint64_t kMember = 0x1001;
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    auto& gh = s.handler();
    wowee::network::Packet group(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    group.writeUInt8(0);
    for (int i = 0; i < 3; ++i) group.writeUInt8(0);
    group.writeUInt64(0x1234);
    group.writeUInt32(1);
    group.writeUInt32(1);
    group.writeString("Nahbert");
    group.writeUInt64(kMember);
    for (int i = 0; i < 4; ++i) group.writeUInt8(i == 0 ? 1 : 0);
    group.writeUInt64(Session::kPlayerGuid);
    for (int i = 0; i < 12; ++i) group.writeUInt8(0);
    s.receive(group);
    gh.setTarget(kMember);
    std::vector<std::string> events;
    gh.setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name.find("VEHICLE") != std::string::npos)
            events.push_back(name + " " + (args.empty() ? "" : args[0]) + "|" + (args.size() > 1 ? args[1] : "-"));
    });
    const auto status = [&](uint16_t st) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PARTY_MEMBER_STATS));
        p.writePackedGuid(kMember);
        p.writeUInt32(0x0001);
        p.writeUInt16(st);
        s.receive(p);
    };
    const auto made = [&]() {
        events.clear();
        s.receive(UpdateObject().create(kMember, wowee::game::ObjectType::PLAYER, {{UF::UNIT_FIELD_HEALTH, 50}}));
        gh.raiseQueuedAddonEvents();
        wowee::network::Packet d(wowee::game::wireOpcode(Opcode::SMSG_DESTROY_OBJECT));
        d.writeUInt64(kMember);
        d.writeUInt8(0);
        s.receive(d);
        gh.raiseQueuedAddonEvents();
    };
    status(0x0201);
    made();
    REQUIRE(events.size() == 4);
    std::sort(events.begin(), events.begin() + 2);
    std::sort(events.begin() + 2, events.end());
    CHECK(events == std::vector<std::string>{"UNIT_EXITING_VEHICLE party1|-", "UNIT_EXITING_VEHICLE target|-",
                                             "UNIT_EXITED_VEHICLE party1|", "UNIT_EXITED_VEHICLE target|"});
    status(0x0001);
    made();
    CHECK(events.empty());
    gh.setAddonEventCallback({});
}

// 0x0051f790: UPDATE_MOUSEOVER_UNIT only for a unit or player now under the
// pointer - not when it leaves one, nor for what is no unit.
TEST_CASE("the mouseover is said only for a unit under the pointer (0x0051f790)", "[replay][playtest]") {
    constexpr uint64_t kMob = 0xF1300003D70037DAull, kOther = 0x1001, kNothing = 0xF1100000000000AAull;
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    s.receive(UpdateObject().create(kMob, wowee::game::ObjectType::UNIT, {{UF::UNIT_FIELD_HEALTH, 10}}));
    s.receive(UpdateObject().create(kOther, wowee::game::ObjectType::PLAYER, {{UF::UNIT_FIELD_HEALTH, 50}}));
    int said = 0;
    gh.setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        if (name == "UPDATE_MOUSEOVER_UNIT") ++said;
    });
    gh.setMouseoverGuid(kMob);
    CHECK(said == 1);
    gh.setMouseoverGuid(0);
    CHECK(said == 1);
    gh.setMouseoverGuid(kNothing);
    CHECK(said == 1);
    gh.setMouseoverGuid(kOther);
    CHECK(said == 2);
    CHECK(gh.getMouseoverGuid() == kOther);
    gh.setAddonEventCallback({});
}

// T613: 0x00503660 asks the sender's voice line (0x00747000) whoever sent the
// emote - the player's own echo too, with or without a line.
TEST_CASE("the player's own text emote asks its voice line (T613)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    std::vector<std::pair<uint64_t, uint32_t>> asked;
    gh.setEmoteSoundCallback([&](uint64_t guid, uint32_t id) { asked.emplace_back(guid, id); });
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_TEXT_EMOTE));
    p.writeUInt64(Session::kPlayerGuid);
    p.writeUInt32(60);
    p.writeUInt32(0);
    p.writeUInt32(0);
    s.receive(p);
    REQUIRE(asked.size() == 1);
    CHECK(asked[0] == std::make_pair(Session::kPlayerGuid, 60u));
    // A party member's is asked as well (0x0052c680's party slots).
    constexpr uint64_t kMember = 0x1001;
    wowee::network::Packet group(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    group.writeUInt8(0);
    for (int i = 0; i < 3; ++i) group.writeUInt8(0);
    group.writeUInt64(0x1234);
    group.writeUInt32(1);
    group.writeUInt32(1);
    group.writeString("Nahbert");
    group.writeUInt64(kMember);
    for (int i = 0; i < 4; ++i) group.writeUInt8(i == 0 ? 1 : 0);
    group.writeUInt64(Session::kPlayerGuid);
    for (int i = 0; i < 12; ++i) group.writeUInt8(0);
    s.receive(group);
    wowee::network::Packet q(wowee::game::wireOpcode(Opcode::SMSG_TEXT_EMOTE));
    q.writeUInt64(kMember);
    q.writeUInt32(60);
    q.writeUInt32(0);
    q.writeUInt32(0);
    s.receive(q);
    REQUIRE(asked.size() == 2);
    CHECK(asked[1] == std::make_pair(kMember, 60u));
    gh.setEmoteSoundCallback({});
}

// 0x006cf9b0: the full packet (0x2f2) reads into a zeroed block - what it
// does not carry is nought; the other keeps it.
TEST_CASE("a full party stats packet starts from nothing (0x006cf9b0)", "[replay][playtest]") {
    constexpr uint64_t kMember = 0x1001;
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    auto& gh = s.handler();
    wowee::network::Packet group(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    group.writeUInt8(0);
    for (int i = 0; i < 3; ++i) group.writeUInt8(0);
    group.writeUInt64(0x1234);
    group.writeUInt32(1);
    group.writeUInt32(1);
    group.writeString("Nahbert");
    group.writeUInt64(kMember);
    for (int i = 0; i < 4; ++i) group.writeUInt8(i == 0 ? 1 : 0);
    group.writeUInt64(Session::kPlayerGuid);
    for (int i = 0; i < 12; ++i) group.writeUInt8(0);
    s.receive(group);
    const auto member = [&]() -> const wowee::game::GroupMember& {
        for (const auto& m : gh.getPartyData().members)
            if (m.guid == kMember) return m;
        FAIL("no member");
        return gh.getPartyData().members.front();
    };
    const auto stats = [&](bool full, uint32_t flags, uint32_t health, uint16_t level) {
        wowee::network::Packet p(wowee::game::wireOpcode(full ? Opcode::SMSG_PARTY_MEMBER_STATS_FULL
                                                               : Opcode::SMSG_PARTY_MEMBER_STATS));
        if (full) p.writeUInt8(0);
        p.writePackedGuid(kMember);
        p.writeUInt32(flags);
        if (flags & 0x0002) p.writeUInt32(health);
        if (flags & 0x0040) p.writeUInt16(level);
        s.receive(p);
    };
    stats(false, 0x0002 | 0x0040, 900, 70);
    REQUIRE(member().curHealth == 900);
    REQUIRE(member().level == 70);
    stats(false, 0x0002, 800, 0);          // the other keeps the level
    CHECK(member().curHealth == 800);
    CHECK(member().level == 70);
    stats(true, 0x0002, 700, 0);           // the full one does not
    CHECK(member().curHealth == 700);
    CHECK(member().level == 0);
}

// T590: 0x006d8870 hands a member the list names again its held stats block
// (0x0052d410 with the copied 0x310 bytes); only a new member starts empty.
TEST_CASE("a group list resent keeps its members' stats (T590)", "[replay][playtest]") {
    constexpr uint64_t kMember = 0x1001;
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    auto& gh = s.handler();
    const auto groupList = [&](uint32_t counter) {
        wowee::network::Packet group(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
        group.writeUInt8(0);
        for (int i = 0; i < 3; ++i) group.writeUInt8(0);
        group.writeUInt64(0x1234);
        group.writeUInt32(counter);
        group.writeUInt32(1);
        group.writeString("Nahbert");
        group.writeUInt64(kMember);
        for (int i = 0; i < 4; ++i) group.writeUInt8(i == 0 ? 1 : 0);
        group.writeUInt64(Session::kPlayerGuid);
        for (int i = 0; i < 12; ++i) group.writeUInt8(0);
        s.receive(group);
    };
    groupList(1);
    {
        // A new member's block: health and power 1 of 1 (0x0052d410).
        REQUIRE(gh.getPartyData().members.size() == 1);
        const auto& fresh = gh.getPartyData().members.front();
        CHECK(fresh.curHealth == 1);
        CHECK(fresh.maxHealth == 1);
        CHECK(fresh.curPower == 1);
        CHECK(fresh.maxPower == 1);
        CHECK(fresh.level == 0);
    }
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PARTY_MEMBER_STATS));
    p.writePackedGuid(kMember);
    p.writeUInt32(0x0002 | 0x0004 | 0x0040);
    p.writeUInt32(900);
    p.writeUInt32(1000);
    p.writeUInt16(70);
    s.receive(p);
    groupList(2);
    REQUIRE(gh.getPartyData().members.size() == 1);
    const auto& m = gh.getPartyData().members.front();
    CHECK(m.guid == kMember);
    CHECK(m.name == "Nahbert");
    CHECK(m.curHealth == 900);
    CHECK(m.maxHealth == 1000);
    CHECK(m.level == 70);
}

// T514 rest: 0x006d7590 without an object reads the party slot's stats record
// (status 0x100) and then the friend row (status 0x08); 0x006d7630 answers 13
// for an offline record and 10 for its level; SummonFriend (0x00523260)
// sends CMSG_SET_SELECTION there and back (0x00518dc0) without touching the
// target, and says a 9 once the name query answers.
TEST_CASE("SummonFriend's link, record legs and selection swap (T514)", "[replay][playtest]") {
    constexpr uint64_t kMember = 0x1001, kFriendRow = 0x0888;
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    auto& gh = s.handler();
    wowee::network::Packet group(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    group.writeUInt8(0);
    for (int i = 0; i < 3; ++i) group.writeUInt8(0);
    group.writeUInt64(0x1234);
    group.writeUInt32(1);
    group.writeUInt32(1);
    group.writeString("Nahbert");
    group.writeUInt64(kMember);
    for (int i = 0; i < 4; ++i) group.writeUInt8(i == 0 ? 1 : 0);
    group.writeUInt64(Session::kPlayerGuid);
    for (int i = 0; i < 12; ++i) group.writeUInt8(0);
    s.receive(group);
    const auto stats = [&](uint16_t status, uint16_t level) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PARTY_MEMBER_STATS));
        p.writePackedGuid(kMember);
        p.writeUInt32(0x0001 | 0x0040);
        p.writeUInt16(status);
        p.writeUInt16(level);
        s.receive(p);
    };
    stats(0x0001, 20);
    CHECK_FALSE(gh.referAFriendLinked(kMember));
    CHECK(gh.referAFriendSummonCheck(kMember) == 1);
    stats(0x0101, 20);
    CHECK(gh.referAFriendLinked(kMember));
    CHECK(gh.referAFriendSummonCheck(kMember) == 0);
    stats(0x0100, 20);
    CHECK(gh.referAFriendSummonCheck(kMember) == 13);
    stats(0x0101, 61);
    CHECK(gh.referAFriendSummonCheck(kMember) == 10);
    stats(0x0101, 20);

    wowee::game::ContactEntry row;
    row.guid = kFriendRow;
    row.flags = 0x1;
    row.status = 0x01;
    gh.contactsRef().push_back(row);
    CHECK_FALSE(gh.referAFriendLinked(kFriendRow));
    gh.contactsRef().back().status = 0x09;
    CHECK(gh.referAFriendLinked(kFriendRow));
    CHECK(gh.referAFriendSummonCheck(kFriendRow) == 9);   // in no group

    std::vector<std::string> said;
    gh.setAddonEventCallback([&](const std::string&, const std::vector<std::string>& args) {
        for (const auto& a : args)
            if (a.find("Bert") != std::string::npos) said.push_back(a);
    });
    gh.summonFriend(kFriendRow);
    CHECK(said.empty());
    CHECK_FALSE(s.sent().of(Opcode::CMSG_NAME_QUERY).empty());
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
    answer.writePackedGuid(kFriendRow);
    answer.writeUInt8(0);
    answer.writeString("Bert");
    answer.writeString("");
    for (int i = 0; i < 4; ++i) answer.writeUInt8(i == 0 ? 2 : 0);
    s.receive(answer);
    CHECK(said.size() == 1);
    gh.setAddonEventCallback({});

    // Clean: the selection goes to the member and back; the target stays.
    REQUIRE(gh.getTargetGuid() == 0);
    const size_t before = s.sent().of(Opcode::CMSG_SET_SELECTION).size();
    gh.summonFriend(kMember);
    const auto sel = s.sent().of(Opcode::CMSG_SET_SELECTION);
    REQUIRE(sel.size() == before + 2);
    auto first = sel[before];
    first.setReadPos(0);
    CHECK(first.readUInt64() == kMember);
    auto second = sel[before + 1];
    second.setReadPos(0);
    CHECK(second.readUInt64() == 0);
    CHECK(gh.getTargetGuid() == 0);
}

// 0x006334f0: all that is there, each frame - and behind a new world, once it has been read in.
TEST_CASE("a frame handles every packet there is", "[replay][playtest]") {
    using Access = wowee::game::GameHandlerTestAccess;
    Session s;
    spawnPlayer(s);
    for (uint32_t i = 0; i < 300; ++i)
        Access::queue(s.handler(), UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_HEALTH, 100 + i}}).packet());
    Access::frame(s.handler());
    CHECK(Access::queued(s.handler()) == 0);
    const auto me = std::dynamic_pointer_cast<wowee::game::Unit>(
        s.handler().getEntityManager().getEntity(Session::kPlayerGuid));
    REQUIRE(me);
    CHECK(me->getHealth() == 399);

    bool pending = true;
    s.handler().setWorldEntryPendingQuery([&pending] { return pending; });
    Access::queue(s.handler(), UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_HEALTH, 50}}).packet());
    Access::frame(s.handler());
    CHECK(Access::queued(s.handler()) == 1);
    CHECK(me->getHealth() == 399);
    pending = false;
    Access::frame(s.handler());
    CHECK(Access::queued(s.handler()) == 0);
    CHECK(me->getHealth() == 50);
}

// P60: a chair that became the player's kept its old name on the target frame.
TEST_CASE("a pet's name is told by every token it has", "[replay][playtest]") {
    constexpr uint64_t kPet = 0xF15000880700042Aull;
    Session s;
    spawnPlayer(s);
    s.receive(UpdateObject().create(kPet, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_FIELD_PETNUMBER, 7}}));
    auto& gh = s.handler();
    gh.setTarget(kPet);
    gh.setFocus(kPet);
    gh.getSpellHandler()->requestPetName(kPet);
    REQUIRE_FALSE(s.sent().of(Opcode::CMSG_PET_NAME_QUERY).empty());
    const uint32_t key = s.sent().of(Opcode::CMSG_PET_NAME_QUERY).back().readUInt32();
    std::vector<std::string> told;
    gh.setAddonEventCallback([&](const std::string& event, const std::vector<std::string>& args) {
        if (event == "UNIT_NAME_UPDATE") told.push_back(args.empty() ? "-" : args[0]);
    });
    // And the tooltip that shows it is filled again (0x00728ca0 -> 0x00512b00 -> 0x00512ab0).
    std::vector<uint64_t> tooltip;
    gh.setUnitTooltipCallback([&](uint64_t guid) { tooltip.push_back(guid); });
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_PET_NAME_QUERY_RESPONSE));
    answer.writeUInt32(key);
    answer.writeString("The Cranberry Chair");
    answer.writeUInt32(0);
    answer.writeUInt8(0);
    s.receive(answer);
    CHECK(std::count(told.begin(), told.end(), "target") == 1);
    CHECK(std::count(told.begin(), told.end(), "focus") == 1);
    CHECK(told.size() == 2);
    CHECK(tooltip == std::vector<uint64_t>{kPet});
    gh.setAddonEventCallback({});
    gh.setUnitTooltipCallback(nullptr);
}

// P60's rest: aura 279 (a Mirror Image's) names a unit as its caster; set on a
// unit the player controls (0x00724820, 0x00718b70) or taken off any
// (0x0071e930), it says so as a name's answer does (0x00512b00).
TEST_CASE("a Mirror Image's aura coming and going is a change of name", "[replay][playtest]") {
    constexpr uint64_t kImage = 0xF130007CC9000101ull, kOthers = 0xF130007CC9000102ull;
    constexpr uint32_t kClone = 58836, kOther = 1243;
    Session s;
    spawnPlayer(s);
    s.receive(UpdateObject().create(kImage, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_FIELD_CREATEDBY, static_cast<uint32_t>(Session::kPlayerGuid)}}));
    s.receive(UpdateObject().create(kOthers, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_FIELD_CREATEDBY, 0x77}}));
    auto& gh = s.handler();
    gh.spellNameCacheRef()[kClone].name = "Clone Me!";
    gh.spellNameCacheRef()[kClone].effectAuraIds[1] = 279;
    gh.spellNameCacheRef()[kOther].name = "Other";
    gh.spellNameCacheRef()[kOther].effectAuraIds[0] = 22;
    gh.setTarget(kImage);
    gh.setFocus(kOthers);
    std::vector<std::string> told;
    gh.setAddonEventCallback([&](const std::string& event, const std::vector<std::string>& args) {
        if (event == "UNIT_NAME_UPDATE") told.push_back(args.empty() ? "-" : args[0]);
    });
    std::vector<uint64_t> tooltip;
    gh.setUnitTooltipCallback([&](uint64_t guid) { tooltip.push_back(guid); });
    const auto aura = [&](uint64_t unit, uint32_t spell) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AURA_UPDATE));
        p.writePackedGuid(unit);
        p.writeUInt8(0);
        p.writeUInt32(spell);
        if (spell != 0) {
            p.writeUInt8(0x02 | 0x08);
            p.writeUInt8(80);
            p.writeUInt8(0);
        }
        s.receive(p);
    };
    aura(kImage, kOther);
    CHECK(told.empty());
    aura(kImage, kClone);
    CHECK(told == std::vector<std::string>{"target"});
    CHECK(tooltip == std::vector<uint64_t>{kImage});
    // Another's: not when it comes, but when it goes.
    aura(kOthers, kClone);
    CHECK(told.size() == 1);
    aura(kOthers, 0);
    CHECK(told == std::vector<std::string>{"target", "focus"});
    aura(kImage, 0);
    CHECK(told == std::vector<std::string>{"target", "focus", "target"});
    CHECK(tooltip == std::vector<uint64_t>{kImage, kOthers, kImage});
    gh.setAddonEventCallback({});
    gh.setUnitTooltipCallback(nullptr);
}

// T271: 0x0072a000 asks the pet's number first; 0x0072cde0 overwrites nothing.
TEST_CASE("a pet keeps its own name when its creature's comes after", "[replay][playtest]") {
    constexpr uint64_t kPet = 0xF14000000600008Cull;
    Session s;
    spawnPlayer(s);
    const auto create = [&] {
        s.receive(UpdateObject().create(kPet, wowee::game::ObjectType::UNIT,
                                        {{UF::OBJECT_FIELD_ENTRY, 416}, {UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                         {UF::UNIT_FIELD_PETNUMBER, 3}}));
    };
    create();
    auto& gh = s.handler();
    const auto name = [&] {
        const auto unit = std::dynamic_pointer_cast<wowee::game::Unit>(gh.getEntityManager().getEntity(kPet));
        return unit ? unit->getName() : std::string("?");
    };
    gh.getSpellHandler()->requestPetName(kPet);
    REQUIRE_FALSE(s.sent().of(Opcode::CMSG_PET_NAME_QUERY).empty());
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_PET_NAME_QUERY_RESPONSE));
    answer.writeUInt32(s.sent().of(Opcode::CMSG_PET_NAME_QUERY).back().readUInt32());
    answer.writeString("Karuri");
    answer.writeUInt32(0);
    answer.writeUInt8(0);
    s.receive(answer);
    CHECK(name() == "Karuri");
    wowee::network::Packet creature(wowee::game::wireOpcode(Opcode::SMSG_CREATURE_QUERY_RESPONSE));
    creature.writeUInt32(416);
    creature.writeString("Wichtel");
    for (int i = 0; i < 5; ++i) creature.writeString("");
    for (uint32_t v : {0u, 3u, 23u, 0u}) creature.writeUInt32(v);
    for (uint32_t v : {0u, 0u, 4449u, 0u, 0u, 0u}) creature.writeUInt32(v);
    for (int i = 0; i < 12; ++i) creature.writeUInt32(0);
    s.receive(creature);
    CHECK(name() == "Karuri");
    // Seen again: its own at once.
    create();
    CHECK(name() == "Karuri");
}

// T345: an enslaved demon is the player's pet but has no pet number; its name
// is its creature's, localised (00720000.c ~7791-7812), and the realm's answer
// to the pet name query - its template's English name - is not taken.
TEST_CASE("a charmed creature keeps its own name", "[replay][playtest]") {
    constexpr uint64_t kServant = 0xF130004233000B99ull;
    Session s;
    spawnPlayer(s);
    s.receive(UpdateObject().create(kServant, wowee::game::ObjectType::UNIT,
                                    {{UF::OBJECT_FIELD_ENTRY, 16947}, {UF::UNIT_FIELD_HEALTH, 10},
                                     {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    auto& gh = s.handler();
    const auto unit = std::dynamic_pointer_cast<wowee::game::Unit>(gh.getEntityManager().getEntity(kServant));
    REQUIRE(unit);
    unit->setName("Diener der Gan'arg");
    gh.getSpellHandler()->requestPetName(kServant);
    REQUIRE_FALSE(s.sent().of(Opcode::CMSG_PET_NAME_QUERY).empty());
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_PET_NAME_QUERY_RESPONSE));
    answer.writeUInt32(s.sent().of(Opcode::CMSG_PET_NAME_QUERY).back().readUInt32());
    answer.writeString("Gan'arg Servant");
    answer.writeUInt32(0);
    answer.writeUInt8(0);
    s.receive(answer);
    CHECK(unit->getName() == "Diener der Gan'arg");
}

// T431: the unit name getter asks UNIT_FIELD_PETNUMBER at every call
// (00720000.c ~7791-7812). An enslaved demon the realm gave a number goes by
// the realm's pet name; when the charm ends the number goes back to 0 and it
// is its creature again, localised.
TEST_CASE("a released demon is called by its creature's name again", "[replay][playtest]") {
    constexpr uint64_t kDemon = 0xF1300017E30019A4ull;
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    s.receive(UpdateObject().create(kDemon, wowee::game::ObjectType::UNIT,
                                    {{UF::OBJECT_FIELD_ENTRY, 6115}, {UF::UNIT_FIELD_HEALTH, 10},
                                     {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    wowee::network::Packet creature(wowee::game::wireOpcode(Opcode::SMSG_CREATURE_QUERY_RESPONSE));
    creature.writeUInt32(6115);
    creature.writeString("Streunende Teufelswache");
    for (int i = 0; i < 5; ++i) creature.writeString("");
    for (uint32_t v : {0u, 3u, 3u, 0u}) creature.writeUInt32(v);
    for (uint32_t v : {0u, 0u, 4449u, 0u, 0u, 0u}) creature.writeUInt32(v);
    for (int i = 0; i < 12; ++i) creature.writeUInt32(0);
    s.receive(creature);
    const auto name = [&] {
        const auto unit = std::dynamic_pointer_cast<wowee::game::Unit>(gh.getEntityManager().getEntity(kDemon));
        return unit ? unit->getName() : std::string("?");
    };
    REQUIRE(name() == "Streunende Teufelswache");
    s.receive(UpdateObject().values(kDemon, {{UF::UNIT_FIELD_PETNUMBER, 7}}));
    gh.getSpellHandler()->requestPetName(kDemon);
    REQUIRE_FALSE(s.sent().of(Opcode::CMSG_PET_NAME_QUERY).empty());
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_PET_NAME_QUERY_RESPONSE));
    answer.writeUInt32(s.sent().of(Opcode::CMSG_PET_NAME_QUERY).back().readUInt32());
    answer.writeString("Roaming Felguard");
    answer.writeUInt32(0);
    answer.writeUInt8(0);
    s.receive(answer);
    CHECK(name() == "Roaming Felguard");
    s.receive(UpdateObject().values(kDemon, {{UF::UNIT_FIELD_PETNUMBER, 0}}));
    CHECK(name() == "Streunende Teufelswache");
    REQUIRE(gh.getSpellHandler()->ownPetName(kDemon) == nullptr);
}

// 0x0072a000 (00720000.c:7791-7812): a unit with a pet number is named from
// the pet name cache by that number at its name timestamp; uncached it is
// UNKNOWNOBJECT and the getter asks the realm - anyone's pet, not only the
// player's. A record of another timestamp is dropped and asked again.
TEST_CASE("an uncached pet is Unknown and its name is asked by the getter", "[replay][playtest]") {
    constexpr uint64_t kWolf = 0xF140000007000123ull;
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    s.receive(UpdateObject().create(kWolf, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_FIELD_PETNUMBER, 9}, {UF::UNIT_FIELD_PET_NAME_TIMESTAMP, 4}}));
    const auto unit = std::dynamic_pointer_cast<wowee::game::Unit>(gh.getEntityManager().getEntity(kWolf));
    REQUIRE(unit);
    unit->setName("Wolf");
    const auto asked = [&] { return s.sent().of(Opcode::CMSG_PET_NAME_QUERY).size(); };
    const size_t before = asked();
    const std::string unknown = gh.shownUnitName(*unit);
    CHECK(unknown != "Wolf");
    CHECK(asked() == before + 1);
    CHECK(gh.shownUnitName(*unit) == unknown);
    CHECK(asked() == before + 1);  // one question out at a time
    const auto answer = [&](const char* name, uint32_t stamp) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PET_NAME_QUERY_RESPONSE));
        p.writeUInt32(s.sent().of(Opcode::CMSG_PET_NAME_QUERY).back().readUInt32());
        p.writeString(name);
        p.writeUInt32(stamp);
        p.writeUInt8(0);
        s.receive(p);
    };
    answer("Fluffy", 4);
    CHECK(gh.shownUnitName(*unit) == "Fluffy");
    CHECK(asked() == before + 1);
    // Renamed: another timestamp, the record goes and the realm is asked.
    s.receive(UpdateObject().values(kWolf, {{UF::UNIT_FIELD_PET_NAME_TIMESTAMP, 5}}));
    CHECK(gh.shownUnitName(*unit) == unknown);
    CHECK(asked() == before + 2);
    // No name for it: not asked again at every call.
    answer("", 0);
    CHECK(gh.shownUnitName(*unit) == unknown);
    CHECK(gh.shownUnitName(*unit) == unknown);
    CHECK(asked() == before + 2);
    // A player is not named this way.
    const auto me = std::dynamic_pointer_cast<wowee::game::Unit>(gh.getEntityManager().getEntity(Session::kPlayerGuid));
    REQUIRE(me);
    gh.shownUnitName(*me);
    CHECK(asked() == before + 2);
}

// P59: the player stayed, for the game, where it got on, and stood there when it was let go;
// jumped onto it, it fell on from there.
TEST_CASE("the player in a vehicle's seat is its place there, and is let go at it", "[replay][playtest]") {
    constexpr uint64_t kChair = 0xF15000880700042Aull;
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    auto* mh = gh.getMovementHandler();
    s.receive(UpdateObject().create(kChair, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    const auto chair = gh.getEntityManager().getEntity(kChair);
    REQUIRE(chair);
    chair->setPosition(gh.movementInfoRef().x + 5.0f, gh.movementInfoRef().y + 2.0f, gh.movementInfoRef().z,
                       wowee::core::coords::serverToCanonicalYaw(0.0f));
    auto& move = gh.movementInfoRef();
    move.flags |= static_cast<uint32_t>(wowee::game::MovementFlags::FALLING);
    move.z += 1.5f;
    // SMSG_MONSTER_MOVE_TRANSPORT to seat 0: a yard ahead on the chair, half a yard up.
    wowee::network::Packet in(wowee::game::wireOpcode(Opcode::SMSG_MONSTER_MOVE_TRANSPORT));
    in.writePackedGuid(Session::kPlayerGuid);
    in.writePackedGuid(kChair);
    in.writeUInt8(0);
    in.writeUInt8(0);
    for (float v : {1.0f, 0.0f, 0.5f}) in.writeFloat(v);
    in.writeUInt32(1);
    in.writeUInt8(1);
    s.receive(in);
    CHECK((gh.movementInfoRef().flags & static_cast<uint32_t>(wowee::game::MovementFlags::FALLING)) == 0);
    const auto self = gh.getEntityManager().getEntity(Session::kPlayerGuid);
    REQUIRE(self);
    const auto isAt = [&](const glm::vec3& place) {
        CHECK(gh.movementInfoRef().x == Catch::Approx(place.x).margin(0.01f));
        CHECK(gh.movementInfoRef().y == Catch::Approx(place.y).margin(0.01f));
        CHECK(gh.movementInfoRef().z == Catch::Approx(place.z).margin(0.01f));
        CHECK(self->getX() == Catch::Approx(place.x).margin(0.01f));
        CHECK(self->getY() == Catch::Approx(place.y).margin(0.01f));
    };
    const auto seatNow = [&] { return glm::vec3(chair->getX(), chair->getY() + 1.0f, chair->getZ() + 0.5f); };
    mh->updateAttachedTransportChildren(0.016f);
    isAt(seatNow());
    chair->setPosition(chair->getX() + 30.0f, chair->getY(), chair->getZ() + 4.0f, chair->getOrientation());
    mh->updateAttachedTransportChildren(0.016f);
    isAt(seatNow());
    const auto seat = mh->seatPlace(Session::kPlayerGuid);
    REQUIRE(seat);
    CHECK(seat->x == Catch::Approx(seatNow().x));

    // Off it (0x006ec400): where it sat, in the world.
    const glm::vec3 last = seatNow();
    gh.vehicleRoster().leave(Session::kPlayerGuid);
    chair->setPosition(0.0f, 0.0f, 0.0f, 0.0f);
    mh->updateAttachedTransportChildren(0.016f);
    isAt(last);
    CHECK_FALSE(mh->seatPlace(Session::kPlayerGuid));
}

// Logged in on one, the create block says where.
TEST_CASE("a player made in a vehicle's seat is there", "[replay][playtest]") {
    constexpr uint64_t kChair = 0xF15000880700042Aull;
    Session s;
    s.receive(UpdateObject().create(kChair, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    UpdateObject::Spline self;
    self.objectType = wowee::game::ObjectType::PLAYER;
    self.moveFlags = 0x200u;
    self.transport = kChair;
    self.onTransport = {1.0f, 0.0f, 0.5f};
    self.seat = 0;
    s.receive(UpdateObject().onSpline(Session::kPlayerGuid, {{UF::UNIT_FIELD_HEALTH, 10}}, self));
    const auto chair = s.handler().getEntityManager().getEntity(kChair);
    REQUIRE(chair);
    chair->setPosition(100.0f, 200.0f, 30.0f, wowee::core::coords::serverToCanonicalYaw(0.0f));
    s.handler().getMovementHandler()->updateAttachedTransportChildren(0.016f);
    CHECK(s.handler().movementInfoRef().x == Catch::Approx(100.0f).margin(0.01f));
    CHECK(s.handler().movementInfoRef().y == Catch::Approx(201.0f).margin(0.01f));
    CHECK(s.handler().movementInfoRef().z == Catch::Approx(30.5f).margin(0.01f));
}

// P79: the open doors of an instance were solid for the whole first visit: whether one is a door was
// asked of its template, which is not there yet. 0x00714250 takes the field's type.
TEST_CASE("a game object's type is its field's, with its template there or not", "[replay][gameobject]") {
    namespace game = wowee::game;
    Session s;
    game::GameObject door(0xF1100002C633ull);
    const uint16_t bytes1 = game::fieldIndex(UF::GAMEOBJECT_BYTES_1);
    REQUIRE(bytes1 != 0xFFFF);
    const auto collides = [&](uint32_t bytes, const game::GameObjectQueryResponseData* info) {
        door.setField(bytes1, bytes);
        const auto state = static_cast<uint8_t>(bytes & 0xFF);
        return game::stateCollides(game::gameObjectTypeOf(door, info), state,
                                   game::go_interaction::stateForChange(state, state));
    };
    // Animation progress, art kit, type, state.
    CHECK(collides(0xFF000000u, nullptr) == false);  // an open door
    CHECK(collides(0xFF000001u, nullptr) == true);   // a shut one
    CHECK(collides(0xFF000002u, nullptr) == false);  // a broken one
    CHECK(collides(0xFF002300u, nullptr) == false);  // an open trapdoor
    CHECK(collides(0xFF002301u, nullptr) == true);
    CHECK(collides(0xFF000300u, nullptr) == std::nullopt);  // an open chest is one to walk into
    // The template says nothing about it, whatever it holds.
    game::GameObjectQueryResponseData chest;
    chest.type = 3;
    CHECK(collides(0xFF000000u, &chest) == false);
    CHECK(game::gameObjectTypeOf(door, &chest) == 0);
}

// P79: a door that closes was in the way from the first frame of it. 0x0070d8d0 has it so in Closed alone,
// and Close (Rebuild, for a broken one) goes there as it has played (0x0070d7e0).
TEST_CASE("a closing door is in the way once it is shut", "[replay][gameobject]") {
    namespace game = wowee::game;
    namespace gi = wowee::game::go_interaction;
    for (const uint8_t from : {uint8_t{0}, uint8_t{2}}) {
        CAPTURE(from);
        const uint8_t closing = gi::stateForChange(from, 1);
        CHECK(game::stateCollides(0, 1, closing) == false);
        const auto shut = gi::stateAfter(closing);
        REQUIRE(shut);
        CHECK(game::stateCollides(0, 1, *shut) == true);
        CHECK(gi::collidesAfterEntering(0, *shut) == true);
    }
    // One that opens or breaks lets through at once.
    CHECK(game::stateCollides(0, 0, gi::stateForChange(1, 0)) == false);
    CHECK(game::stateCollides(0, 2, gi::stateForChange(1, 2)) == false);
    // Where it came into view shut, it is.
    CHECK(game::stateCollides(0, 1, gi::stateForChange(1, 1)) == true);
}

// 0x005a5e20, 0x005a5d30: more than one has is not offered to the guild's bank,
// and a tab nobody can pay is not asked for.
TEST_CASE("the guild bank is asked for what can be paid", "[replay][playtest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::PLAYER_FIELD_COINAGE, 900000}});
    auto& gh = s.handler();
    REQUIRE(gh.getMoneyCopper() == 900000);
    wowee::game::Character self;
    self.guid = Session::kPlayerGuid;
    self.guildId = 5;
    gh.charactersRef().push_back(self);
    gh.setActiveCharacterGuid(self.guid);
    gh.openGuildBank(0x77);
    gh.depositGuildBankMoney(900001);
    CHECK(s.sent().of(Opcode::CMSG_GUILD_BANK_DEPOSIT_MONEY).empty());
    gh.depositGuildBankMoney(900000);
    CHECK(s.sent().of(Opcode::CMSG_GUILD_BANK_DEPOSIT_MONEY).size() == 1);
    gh.buyGuildBankTab();   // the first is a hundred gold
    CHECK(s.sent().of(Opcode::CMSG_GUILD_BANK_BUY_TAB).empty());
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FIELD_COINAGE, 1000000}}));
    gh.buyGuildBankTab();
    CHECK(s.sent().of(Opcode::CMSG_GUILD_BANK_BUY_TAB).size() == 1);
}

// T303: the movement's facing is kept in 0..2 pi (0x004c5090); half the circle
// went out below 0.
TEST_CASE("the facing sent is never negative", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    for (float facing = 0.1f; facing < 6.28f; facing += 0.5f) {
        INFO(facing);
        gh.movementInfoRef().orientation = wowee::core::coords::serverToCanonicalYaw(facing);
        gh.sendMovement(Opcode::MSG_MOVE_HEARTBEAT);
        auto p = s.sent().of(Opcode::MSG_MOVE_HEARTBEAT).back();
        CHECK(p.readPackedGuid() == Session::kPlayerGuid);
        p.readUInt32();
        p.readUInt16();
        p.readUInt32();
        for (int i = 0; i < 3; ++i) p.readFloat();
        CHECK(p.readFloat() == Catch::Approx(facing).margin(1e-4));
    }
}

// T306: 0x0059d4f0, 0x0059d540 and 0x0059ffb0: what is asked of the auction house
// and when, and what an auction begun, cancelled or bid on changes at once.
TEST_CASE("the auction house's lists are asked for as they may have changed", "[replay][playtest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::PLAYER_FIELD_COINAGE, 900000}});
    auto& gh = s.handler();
    auto* inv = gh.getInventoryHandler();
    {
        // House 6 opened (0x0059f000 keeps its id, 0x00c0f3f0).
        wowee::network::Packet hello(wowee::game::wireOpcode(Opcode::MSG_AUCTION_HELLO));
        hello.writeUInt64(0x77);
        hello.writeUInt32(6);
        hello.writeUInt8(1);
        s.receive(hello);
    }
    const auto count = [&](Opcode op) { return s.sent().of(op).size(); };
    const auto list = [&](Opcode op, std::vector<uint32_t> ids, uint32_t total) {
        wowee::network::Packet p(wowee::game::wireOpcode(op));
        p.writeUInt32(static_cast<uint32_t>(ids.size()));
        for (uint32_t id : ids) {
            p.writeUInt32(id);
            p.writeUInt32(2589);
            for (int i = 0; i < 21; ++i) p.writeUInt32(0);   // seven enchantments
            for (int i = 0; i < 2; ++i) p.writeUInt32(0);    // property, suffix
            p.writeUInt32(1);
            for (int i = 0; i < 2; ++i) p.writeUInt32(0);    // charges, flags
            p.writeUInt64(0x1001);
            for (uint32_t v : {100u, 0u, 5000u, 60000u}) p.writeUInt32(v);
            p.writeUInt64(0);
            p.writeUInt32(0);
        }
        p.writeUInt32(total);
        p.writeUInt32(300);
        s.receive(p);
    };
    gh.requestBidderAuctions(2);
    REQUIRE(count(Opcode::CMSG_AUCTION_LIST_BIDDER_ITEMS) == 1);
    auto asked = s.sent().of(Opcode::CMSG_AUCTION_LIST_BIDDER_ITEMS).back();
    asked.readUInt64();
    CHECK(asked.readUInt32() == 100);
    CHECK_FALSE(gh.auctionListMayBeAsked(1));
    CHECK(gh.auctionListMayBeAsked(2));
    gh.requestBidderAuctions(0);   // one is due
    CHECK(count(Opcode::CMSG_AUCTION_LIST_BIDDER_ITEMS) == 1);
    list(Opcode::SMSG_AUCTION_BIDDER_LIST_RESULT, {}, 0);
    gh.requestBidderAuctions(0);   // and nothing of it changed
    CHECK(count(Opcode::CMSG_AUCTION_LIST_BIDDER_ITEMS) == 1);

    gh.requestOwnerAuctions();
    CHECK(count(Opcode::CMSG_AUCTION_LIST_OWNER_ITEMS) == 1);
    CHECK(count(Opcode::CMSG_AUCTION_LIST_PENDING_SALES) == 1);
    CHECK_FALSE(gh.auctionListMayBeAsked(2));
    list(Opcode::SMSG_AUCTION_OWNER_LIST_RESULT, {7, 8}, 2);
    wowee::network::Packet none(wowee::game::wireOpcode(Opcode::SMSG_AUCTION_LIST_PENDING_SALES));
    none.writeUInt32(0);
    s.receive(none);
    list(Opcode::SMSG_AUCTION_LIST_RESULT, {7, 9}, 2);

    const auto result = [&](uint32_t id, uint32_t action, uint32_t word) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AUCTION_COMMAND_RESULT));
        for (uint32_t v : {id, action, 0u, word}) p.writeUInt32(v);
        s.receive(p);
    };
    result(10, 0, 0);   // one begun: the own are asked for at once
    CHECK(count(Opcode::CMSG_AUCTION_LIST_OWNER_ITEMS) == 2);
    const size_t mailAskedBeforeCancel = count(Opcode::MSG_QUERY_NEXT_MAIL_TIME);
    result(7, 1, 0);    // one cancelled is in no list any more
    CHECK(inv->getAuctionOwnerResults().auctions.size() == 1);
    // Its item comes back by mail: the mail is looked at again (0x005704d0(0)).
    CHECK(count(Opcode::MSG_QUERY_NEXT_MAIL_TIME) == mailAskedBeforeCancel + 1);
    // The search's answer is the search's, whatever was asked for since.
    REQUIRE(inv->getAuctionBrowseResults().auctions.size() == 1);
    CHECK(count(Opcode::CMSG_AUCTION_LIST_PENDING_SALES) == 3);
    gh.auctionBid(inv->getAuctionBrowseResults().auctions.front(), 250);
    result(9, 2, 25);   // a bid taken
    const auto& row = inv->getAuctionBrowseResults().auctions.front();
    CHECK(row.currentBid == 250);
    CHECK(row.minBidIncrement == 25);
    CHECK(row.bidderGuid == Session::kPlayerGuid);
    CHECK(row.timeLeftMs == 90000);
    CHECK(count(Opcode::CMSG_AUCTION_LIST_BIDDER_ITEMS) == 2);
    CHECK(count(Opcode::CMSG_AUCTION_LIST_ITEMS) == 0);

    // Outbid on it (0x005a0480): told in its row, and asked for with the bid on.
    const auto told = [&](uint32_t bid, uint32_t house = 6) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AUCTION_BIDDER_NOTIFICATION));
        p.writeUInt32(house);
        p.writeUInt32(9);
        p.writeUInt64(0x1002);
        for (uint32_t v : {bid, 30u, 2589u, 0u}) p.writeUInt32(v);
        s.receive(p);
    };
    // Of another house: no row of the open one is touched; the mail is
    // looked at again all the same (0x005704d0(0)).
    const size_t mailAsked = count(Opcode::MSG_QUERY_NEXT_MAIL_TIME);
    told(280, 7);
    CHECK(inv->getAuctionBrowseResults().auctions.front().currentBid == 250);
    CHECK(count(Opcode::MSG_QUERY_NEXT_MAIL_TIME) == mailAsked + 1);
    told(300);
    CHECK(inv->getAuctionBrowseResults().auctions.front().currentBid == 300);
    CHECK(inv->getAuctionBrowseResults().auctions.front().bidderGuid == 0x1002);
    inv->auctionListBidderItems(0);
    asked = s.sent().of(Opcode::CMSG_AUCTION_LIST_BIDDER_ITEMS).back();
    asked.readUInt64();
    asked.readUInt32();
    CHECK(asked.readUInt32() == 1);
    CHECK(asked.readUInt32() == 9);
    told(0);   // won
    CHECK(inv->getAuctionBrowseResults().auctions.empty());
}

// 0x0059e160 / 0x0059ecd0: a list whose items are not all known is told only
// when the last of them is answered (0xc0f424 / 0xc0f430, 0x0059cb70); a bid
// told meanwhile does not tell it (0x005a0480).
TEST_CASE("an auction list waits for its items before it is told (0x0059e160)", "[replay][playtest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    auto& gh = s.handler();
    std::vector<std::string> events;
    gh.setAddonEventCallback(
        [&](const std::string& name, const std::vector<std::string>&) { events.push_back(name); });
    const auto told = [&](const char* name) { return std::count(events.begin(), events.end(), name); };
    wowee::network::Packet hello(wowee::game::wireOpcode(Opcode::MSG_AUCTION_HELLO));
    hello.writeUInt64(0x77);
    hello.writeUInt32(6);
    hello.writeUInt8(1);
    s.receive(hello);
    const auto list = [&](Opcode op, std::vector<std::pair<uint32_t, uint32_t>> rows) {
        wowee::network::Packet p(wowee::game::wireOpcode(op));
        p.writeUInt32(static_cast<uint32_t>(rows.size()));
        for (const auto& [id, item] : rows) {
            p.writeUInt32(id);
            p.writeUInt32(item);
            for (int i = 0; i < 21; ++i) p.writeUInt32(0);
            for (int i = 0; i < 2; ++i) p.writeUInt32(0);
            p.writeUInt32(1);
            for (int i = 0; i < 2; ++i) p.writeUInt32(0);
            p.writeUInt64(0x1001);
            for (uint32_t v : {100u, 0u, 5000u, 60000u}) p.writeUInt32(v);
            p.writeUInt64(0);
            p.writeUInt32(0);
        }
        p.writeUInt32(static_cast<uint32_t>(rows.size()));
        p.writeUInt32(300);
        s.receive(p);
    };
    const auto answer = [&](uint32_t entry, bool found) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ITEM_QUERY_SINGLE_RESPONSE));
        if (!found) {
            p.writeUInt32(entry | 0x80000000u);
        } else {
            p.writeUInt32(entry);
            for (int i = 0; i < 3; ++i) p.writeUInt32(0);
            p.writeString("Ware");
            for (int i = 0; i < 3; ++i) p.writeString("");
            for (int i = 0; i < 160; ++i) p.writeUInt32(0);
        }
        s.receive(p);
    };
    list(Opcode::SMSG_AUCTION_LIST_RESULT, {{1, 4001}, {2, 4002}, {3, 4001}});
    CHECK(told("AUCTION_ITEM_LIST_UPDATE") == 0);
    // A bid told while it waits changes the row and tells nothing.
    wowee::network::Packet bid(wowee::game::wireOpcode(Opcode::SMSG_AUCTION_BIDDER_NOTIFICATION));
    bid.writeUInt32(6);
    bid.writeUInt32(2);
    bid.writeUInt64(0x1002);
    for (uint32_t v : {300u, 30u, 4002u, 0u}) bid.writeUInt32(v);
    s.receive(bid);
    CHECK(gh.getInventoryHandler()->getAuctionBrowseResults().auctions[1].currentBid == 300);
    CHECK(told("AUCTION_ITEM_LIST_UPDATE") == 0);
    answer(4001, true);   // both of its rows
    CHECK(told("AUCTION_ITEM_LIST_UPDATE") == 0);
    answer(4002, false);  // not found counts as answered
    CHECK(told("AUCTION_ITEM_LIST_UPDATE") == 1);
    // All known now: the next list is told at once, and an answer after it nothing.
    list(Opcode::SMSG_AUCTION_LIST_RESULT, {{4, 4001}});
    CHECK(told("AUCTION_ITEM_LIST_UPDATE") == 2);
    answer(4001, true);
    CHECK(told("AUCTION_ITEM_LIST_UPDATE") == 2);
    // The bid on wait alike; a new list gives the old waits up.
    list(Opcode::SMSG_AUCTION_BIDDER_LIST_RESULT, {{5, 4003}});
    CHECK(told("AUCTION_BIDDER_LIST_UPDATE") == 0);
    list(Opcode::SMSG_AUCTION_BIDDER_LIST_RESULT, {{6, 4001}});
    CHECK(told("AUCTION_BIDDER_LIST_UPDATE") == 1);
    answer(4003, true);
    CHECK(told("AUCTION_BIDDER_LIST_UPDATE") == 1);
    // A bid refused for a higher one (0x0059ffb0 case 5) changes both rows,
    // the search's told first, then the bid on's.
    list(Opcode::SMSG_AUCTION_LIST_RESULT, {{6, 4001}});
    events.clear();
    wowee::network::Packet higher(wowee::game::wireOpcode(Opcode::SMSG_AUCTION_COMMAND_RESULT));
    for (uint32_t v : {6u, 2u, 5u}) higher.writeUInt32(v);
    higher.writeUInt64(0x1003);
    higher.writeUInt32(400);
    higher.writeUInt32(40);
    s.receive(higher);
    REQUIRE(events.size() >= 2);
    CHECK(events[0] == "AUCTION_ITEM_LIST_UPDATE");
    CHECK(events[1] == "AUCTION_BIDDER_LIST_UPDATE");
    CHECK(gh.getInventoryHandler()->getAuctionBrowseResults().auctions[0].currentBid == 400);
    CHECK(gh.getInventoryHandler()->getAuctionBidderResults().auctions[0].bidderGuid == 0x1003);
}

// 0x0059e480 / 0x0059e880: the own list waits as the others do, on both its
// halves (0xc0f428 / 0xc0f42c, 0x0059cbb0 / 0x0059cbe0 -> 0x0059b9b0); and
// SMSG_AUCTION_OWNER_NOTIFICATION (0x005a0790) changes an own row on a new
// bid, and a sale takes it off the lists and looks at the mail again.
TEST_CASE("the own auction list waits for its items, and a sale takes its row (0x005a0790)", "[replay][playtest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    auto& gh = s.handler();
    std::vector<std::string> events;
    gh.setAddonEventCallback(
        [&](const std::string& name, const std::vector<std::string>&) { events.push_back(name); });
    const auto told = [&](const char* name) { return std::count(events.begin(), events.end(), name); };
    wowee::network::Packet hello(wowee::game::wireOpcode(Opcode::MSG_AUCTION_HELLO));
    hello.writeUInt64(0x77);
    hello.writeUInt32(6);
    hello.writeUInt8(1);
    s.receive(hello);
    wowee::network::Packet own(wowee::game::wireOpcode(Opcode::SMSG_AUCTION_OWNER_LIST_RESULT));
    own.writeUInt32(2);
    for (const auto& [id, item] : std::vector<std::pair<uint32_t, uint32_t>>{{7, 4004}, {8, 4005}}) {
        own.writeUInt32(id);
        own.writeUInt32(item);
        for (int i = 0; i < 21; ++i) own.writeUInt32(0);
        for (int i = 0; i < 2; ++i) own.writeUInt32(0);
        own.writeUInt32(1);
        for (int i = 0; i < 2; ++i) own.writeUInt32(0);
        own.writeUInt64(Session::kPlayerGuid);
        for (uint32_t v : {100u, 0u, 5000u, 60000u}) own.writeUInt32(v);
        own.writeUInt64(0);
        own.writeUInt32(0);
    }
    own.writeUInt32(2);
    own.writeUInt32(300);
    s.receive(own);
    CHECK(told("AUCTION_OWNED_LIST_UPDATE") == 0);
    const auto answer = [&](uint32_t entry) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ITEM_QUERY_SINGLE_RESPONSE));
        p.writeUInt32(entry);
        for (int i = 0; i < 3; ++i) p.writeUInt32(0);
        p.writeString("Ware");
        for (int i = 0; i < 3; ++i) p.writeString("");
        for (int i = 0; i < 160; ++i) p.writeUInt32(0);
        s.receive(p);
    };
    const auto notice = [&](uint32_t id, uint32_t bid, uint64_t bidder, uint32_t item) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AUCTION_OWNER_NOTIFICATION));
        for (uint32_t v : {id, bid, 40u}) p.writeUInt32(v);
        p.writeUInt64(bidder);
        for (uint32_t v : {item, 0u}) p.writeUInt32(v);
        p.writeFloat(0.0f);
        s.receive(p);
    };
    // A new bid while it waits: the row takes it, nothing is told.
    notice(7, 400, 0x1003, 4004);
    const auto& owned = gh.getInventoryHandler()->getAuctionOwnerResults().auctions;
    REQUIRE(owned.size() == 2);
    CHECK(owned[0].currentBid == 400);
    CHECK(owned[0].minBidIncrement == 40);
    CHECK(owned[0].bidderGuid == 0x1003);
    CHECK(told("AUCTION_OWNED_LIST_UPDATE") == 0);
    answer(4004);
    CHECK(told("AUCTION_OWNED_LIST_UPDATE") == 0);
    answer(4005);   // the last of them tells it
    CHECK(told("AUCTION_OWNED_LIST_UPDATE") == 1);
    answer(4005);   // and an answer after that nothing
    CHECK(told("AUCTION_OWNED_LIST_UPDATE") == 1);
    // Sold: off the list (0x0059f2f0), the mail looked at again (0x005704d0).
    const size_t mailAsked = s.sent().of(Opcode::MSG_QUERY_NEXT_MAIL_TIME).size();
    notice(8, 500, 0, 4005);
    REQUIRE(owned.size() == 1);
    CHECK(owned[0].auctionId == 7);
    CHECK(s.sent().of(Opcode::MSG_QUERY_NEXT_MAIL_TIME).size() == mailAsked + 1);
}

// SetLFGBootVote (0x00554960): sent only while a vote runs; past the third
// press one more only when ten seconds have gone since the last let through;
// the player's vote is taken at once.
TEST_CASE("a kick vote is sent while one runs, and not more than the client lets", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    const auto sent = [&] { return s.sent().of(Opcode::CMSG_LFG_SET_BOOT_VOTE).size(); };
    gh.lfgSetBootVote(true);   // no vote runs
    CHECK(sent() == 0);

    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_LFG_BOOT_PROPOSAL_UPDATE));
    p.writeUInt8(1);                     // in progress
    p.writeUInt8(0);                     // not voted
    p.writeUInt8(0);
    p.writeUInt64(0x0000000000000777ull);
    for (uint32_t v : {5u, 1u, 60u, 3u}) p.writeUInt32(v);
    p.writeString("afk");
    s.receive(p);
    REQUIRE(gh.isLfgBootInProgress());

    gh.lfgSetBootVote(true);
    CHECK(sent() == 1);
    CHECK(gh.getLfgBootMyVote());
    gh.lfgSetBootVote(false);
    CHECK(sent() == 2);
    CHECK_FALSE(gh.getLfgBootMyVote());
    gh.lfgSetBootVote(true);   // the third: the first window's start
    CHECK(sent() == 3);
    gh.lfgSetBootVote(false);
    gh.lfgSetBootVote(true);
    CHECK(sent() == 5);
    gh.lfgSetBootVote(false);  // the sixth within ten seconds of the third
    CHECK(sent() == 5);
    CHECK(gh.getLfgBootMyVote());
    wowee::core::advanceTestClock(10.5);
    gh.lfgSetBootVote(false);
    CHECK(sent() == 6);
    CHECK_FALSE(gh.getLfgBootMyVote());
}

// T409 (FIXER Y): a battleground's end takes the control (no mover at all)
// and ports the player home by SMSG_NEW_WORLD; the player object made on the
// new map is the mover again and says so (0x006e7f50 -> 0x00513880 ->
// 0x00717c50: 0x00bcfb8c = 1, CMSG_SET_ACTIVE_MOVER).
TEST_CASE("the player moves itself again after a far teleport without control (T409)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    wowee::network::Packet control(wowee::game::wireOpcode(Opcode::SMSG_CLIENT_CONTROL_UPDATE));
    control.writePackedGuid(Session::kPlayerGuid);
    control.writeUInt8(0);
    s.receive(control);
    REQUIRE(gh.activeMover() != Session::kPlayerGuid);
    const size_t before = s.sent().of(Opcode::CMSG_SET_ACTIVE_MOVER).size();

    gh.setWorldEntryCallback([](uint32_t, float, float, float, bool) {});
    wowee::network::Packet world(wowee::game::wireOpcode(Opcode::SMSG_NEW_WORLD));
    world.writeUInt32(1);
    for (const float v : {-1431.29f, -68.57f, 156.87f, 0.4f}) world.writeFloat(v);
    s.receive(world);
    gh.setWorldEntryCallback({});
    spawnPlayer(s);   // the realm makes the player's object on the new map
    CHECK(gh.activeMover() == Session::kPlayerGuid);
    CHECK(s.sent().of(Opcode::CMSG_SET_ACTIVE_MOVER).size() == before + 1);
    CHECK(gh.isServerMovementAllowed());
}

// Y's open item (FIXER Z): 0x006e7f50's other branch - the player object
// made while it charms a possessed unit (UNIT_FLAG_POSSESSED 0x01000000)
// and looks through it (PLAYER_FARSIGHT) makes that unit the mover
// (0x0071c930(1), 0x00513880 -> 0x00717c50 with the charm) and takes the
// farsight up (0x006e2880: CMSG_FAR_SIGHT 1). It was always the player.
TEST_CASE("the player object made while possessing makes the possessed unit the mover (0x006e7f50)",
          "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    constexpr uint64_t kEye = 0x77;
    gh.setWorldEntryCallback([](uint32_t, float, float, float, bool) {});
    wowee::network::Packet world(wowee::game::wireOpcode(Opcode::SMSG_NEW_WORLD));
    world.writeUInt32(1);
    for (const float v : {-1431.29f, -68.57f, 156.87f, 0.4f}) world.writeFloat(v);
    s.receive(world);
    gh.setWorldEntryCallback({});
    s.receive(UpdateObject().create(kEye, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_FIELD_FLAGS, 0x01000000u}},
                                    false));
    const size_t movers = s.sent().of(Opcode::CMSG_SET_ACTIVE_MOVER).size();
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}, {UF::UNIT_FIELD_LEVEL, 9},
                   {UF::UNIT_FIELD_CHARM, static_cast<uint32_t>(kEye)},
                   {UF::PLAYER_FARSIGHT, static_cast<uint32_t>(kEye)}});
    CHECK(gh.activeMover() == kEye);
    const auto sentMovers = s.sent().of(Opcode::CMSG_SET_ACTIVE_MOVER);
    REQUIRE(sentMovers.size() == movers + 1);
    auto last = sentMovers.back();
    CHECK(last.readUInt64() == kEye);
    CHECK(s.sent().of(Opcode::CMSG_FAR_SIGHT).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_MOVE_NOT_ACTIVE_MOVER).empty());
}

// T497: 0x00528010 runs at every world entry - the login and each
// SMSG_NEW_WORLD, whose handler lets its guard go (0x00528f00 -> 0x00528c30) -
// once the player is there, with its questions in its order: the time, the
// next mail, the battleground and dungeon finder queues, the guild money, the
// calendar's pending invites at the first entry only, and always the voice
// session at its end.
TEST_CASE("the world-entry list runs at every world entry (T497)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    // Not before the interface is there to hear the answers.
    CHECK(s.sent().of(Opcode::CMSG_QUERY_TIME).empty());
    s.handler().setInterfaceLoaded(true);
    const std::vector<Opcode> list = {
        Opcode::CMSG_QUERY_TIME, Opcode::MSG_QUERY_NEXT_MAIL_TIME, Opcode::CMSG_BATTLEFIELD_STATUS,
        Opcode::CMSG_LFG_GET_STATUS, Opcode::CMSG_LFD_PLAYER_LOCK_INFO_REQUEST,
        Opcode::MSG_GUILD_BANK_MONEY_WITHDRAWN, Opcode::CMSG_CALENDAR_GET_NUM_PENDING,
        Opcode::CMSG_VOICE_SESSION_ENABLE};
    const auto order = [&](size_t from) {
        std::vector<Opcode> seen;
        const auto& all = s.sent().all();
        for (size_t i = from; i < all.size(); ++i)
            for (Opcode op : list)
                if (all[i].getOpcode() == wowee::game::wireOpcode(op)) seen.push_back(op);
        return seen;
    };
    CHECK(order(0) == list);
    // Not in a guild: no MSG_GUILD_PERMISSIONS (0x005cb900).
    CHECK(s.sent().of(Opcode::MSG_GUILD_PERMISSIONS).empty());
    // Voice chat off by default, the microphone on.
    auto voice = s.sent().of(Opcode::CMSG_VOICE_SESSION_ENABLE).at(0);
    REQUIRE(voice.getSize() == 2);
    CHECK(voice.readUInt8() == 0);
    CHECK(voice.readUInt8() == 1);
    // Once per entry.
    const size_t afterLogin = s.sent().all().size();
    s.handler().setInterfaceLoaded(true);
    spawnPlayer(s);
    CHECK(order(afterLogin).empty());
    // A far teleport: the list again once the new world's player is made,
    // the pending invites not again.
    wowee::network::Packet world(wowee::game::wireOpcode(Opcode::SMSG_NEW_WORLD));
    world.writeUInt32(571);
    world.writeFloat(5804.0f);
    world.writeFloat(624.0f);
    world.writeFloat(647.8f);
    world.writeFloat(1.6f);
    s.handler().setWorldEntryCallback([](uint32_t, float, float, float, bool) {});
    s.receive(world);
    const size_t afterTransfer = s.sent().all().size();
    spawnPlayer(s);
    std::vector<Opcode> again = list;
    again.erase(std::find(again.begin(), again.end(), Opcode::CMSG_CALENDAR_GET_NUM_PENDING));
    CHECK(order(afterTransfer) == again);
    // T523: the interface torn down (logout) - the next entry's list waits
    // for the new interface, then runs once.
    s.handler().setInterfaceLoaded(false);
    s.receive(world);
    const size_t afterRelog = s.sent().all().size();
    spawnPlayer(s);
    CHECK(order(afterRelog).empty());
    s.handler().setInterfaceLoaded(true);
    CHECK(order(afterRelog) == again);
    s.handler().setWorldEntryCallback({});
}

// 0x006d11c0 / 0x006d1230 -> 0x00744400: a quest giver's status is kept on its
// object, so only for one in sight.
TEST_CASE("a quest giver's status is kept only for one in sight (0x006d11c0)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    constexpr uint64_t kHere = 0xF130000C3E000011ull;
    constexpr uint64_t kAway = 0xF130000C3E000012ull;
    s.receive(UpdateObject().create(kHere, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    const auto status = [&](uint64_t guid) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_STATUS));
        p.writeUInt64(guid);
        p.writeUInt8(8);
        s.receive(p);
    };
    status(kHere);
    status(kAway);
    CHECK(s.handler().getQuestGiverStatus(kHere) != wowee::game::QuestGiverStatus::NONE);
    CHECK(s.handler().getQuestGiverStatus(kAway) == wowee::game::QuestGiverStatus::NONE);
    wowee::network::Packet many(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_STATUS_MULTIPLE));
    many.writeUInt32(1);
    many.writeUInt64(kAway);
    many.writeUInt8(8);
    s.receive(many);
    CHECK(s.handler().getQuestGiverStatus(kAway) == wowee::game::QuestGiverStatus::NONE);
}

// 0x006e6330 -> 0x00707070: SMSG_ITEM_TIME_UPDATE sets the time a held item
// runs out (+0x3a0), which its tooltip counts down (0x007070b0); nothing for
// an item not held, and 0 or less clears it.
TEST_CASE("an item's time update is what its tooltip counts down", "[replay][playtest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    constexpr uint64_t kItem = 0x4000000000000932ull;
    auto& gh = s.handler();
    const auto timeUpdate = [&](uint64_t guid, uint32_t seconds) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ITEM_TIME_UPDATE));
        p.writeUInt64(guid);
        p.writeUInt32(seconds);
        s.receive(p);
    };
    timeUpdate(kItem, 600);
    CHECK(gh.itemTimeLeft(kItem) == 0);
    s.receive(UpdateObject().create(kItem, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 50966}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    CHECK(gh.itemTimeLeft(kItem) == 0);
    timeUpdate(kItem, 600);
    CHECK(gh.itemTimeLeft(kItem) >= 598);
    CHECK(gh.itemTimeLeft(kItem) <= 600);
    timeUpdate(kItem, 0);
    CHECK(gh.itemTimeLeft(kItem) == 0);
}

// 0x00635a40: SMSG_ITEM_TEXT_QUERY_RESPONSE is a byte (0 = found), the item's
// guid and the text; read as a bare string it came out empty.
TEST_CASE("an item's text answer is read past its byte and guid", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ITEM_TEXT_QUERY_RESPONSE));
    p.writeUInt8(0);
    p.writeUInt64(0x4000000000000933ull);
    p.writeString("Dear Locki");
    s.receive(p);
    CHECK(s.handler().getItemText() == "Dear Locki");
    wowee::network::Packet none(wowee::game::wireOpcode(Opcode::SMSG_ITEM_TEXT_QUERY_RESPONSE));
    none.writeUInt8(1);
    s.receive(none);
    CHECK(s.handler().getItemText() == "Dear Locki");
}

// 0x00551660: the message of the day's lines are system lines and, joined by
// a newline, KBSystem_GetMOTD's text; KNOWLEDGE_BASE_SYSTEM_MOTD_UPDATED follows.
TEST_CASE("the message of the day is kept for KBSystem_GetMOTD", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    bool updated = false;
    s.handler().setAddonEventCallback([&](const std::string& e, const std::vector<std::string>&) {
        if (e == "KNOWLEDGE_BASE_SYSTEM_MOTD_UPDATED") updated = true;
    });
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_MOTD));
    p.writeUInt32(2);
    p.writeString("Welcome");
    p.writeString("Have fun");
    s.receive(p);
    REQUIRE(s.handler().getChatHandler());
    CHECK(s.handler().getChatHandler()->motd() == std::string("Welcome") + char(10) + "Have fun");
    CHECK(updated);
}

// 0x0050c980 -> 0x00551620: a server message is also kept for the knowledge
// base - type 3 as the notice, any other as the status - and
// KNOWLEDGE_BASE_SERVER_MESSAGE follows each.
TEST_CASE("a server message is kept as the server status or notice", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    int raised = 0;
    s.handler().setAddonEventCallback([&](const std::string& e, const std::vector<std::string>&) {
        if (e == "KNOWLEDGE_BASE_SERVER_MESSAGE") ++raised;
    });
    auto* chat = s.handler().getChatHandler();
    REQUIRE(chat);
    CHECK_FALSE(chat->serverStatus().has_value());
    CHECK_FALSE(chat->serverNotice().has_value());
    const auto send = [&](uint32_t type, const char* text) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CHAT_SERVER_MESSAGE));
        p.writeUInt32(type);
        p.writeString(text);
        s.receive(p);
    };
    send(3, "Hello");
    REQUIRE(chat->serverNotice().has_value());
    CHECK(chat->serverNotice()->find("Hello") != std::string::npos);
    CHECK_FALSE(chat->serverStatus().has_value());
    send(1, "15:00");
    REQUIRE(chat->serverStatus().has_value());
    CHECK(chat->serverStatus()->find("15:00") != std::string::npos);
    CHECK(chat->serverNotice()->find("Hello") != std::string::npos);
    CHECK(raised == 2);
}

// 0x0057b8b0: PLAYERBANKBAGSLOTS_CHANGED is PLAYER_BYTES_2 byte 2's watcher
// (player field byte 0x1a), raised as the bought count changes; the purchase's
// SMSG_BUY_BANK_SLOT_RESULT 3 raises nothing (0x006e2e90).
TEST_CASE("bank bag slots change by the player's field, not by the purchase answer", "[replay][playtest]") {
    Session s;
    s.spawnPlayer({{UF::PLAYER_BYTES_2, 0x00010000u}});
    int changed = 0;
    s.handler().setAddonEventCallback([&](const std::string& e, const std::vector<std::string>&) {
        if (e == "PLAYERBANKBAGSLOTS_CHANGED") ++changed;
    });
    wowee::network::Packet result(wowee::game::wireOpcode(Opcode::SMSG_BUY_BANK_SLOT_RESULT));
    result.writeUInt32(3);
    s.receive(result);
    CHECK(changed == 0);
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_BYTES_2, 0x00020000u}}));
    CHECK(changed == 1);
    CHECK(s.handler().getInventory().getPurchasedBankBagSlots() == 2);
    // Another byte of the field changing leaves the slots alone.
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_BYTES_2, 0x01020000u}}));
    CHECK(changed == 1);
    s.handler().setAddonEventCallback({});
}

// 0x00526530 case 0x4fa: TALENTS_INVOLUNTARILY_RESET with the byte, nothing
// more - a pet's reset leaves the player's talents as SMSG_TALENTS_INFO left
// them. 0x006e2e90 case 0x21b: UPDATE_GM_STATUS with the number ("%d").
TEST_CASE("an involuntary talent reset only says so; the GM status is its number", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    std::vector<std::pair<std::string, std::vector<std::string>>> events;
    s.handler().setAddonEventCallback([&](const std::string& e, const std::vector<std::string>& a) {
        if (e == "TALENTS_INVOLUNTARILY_RESET" || e == "UPDATE_GM_STATUS") events.emplace_back(e, a);
    });
    wowee::network::Packet info(wowee::game::wireOpcode(Opcode::SMSG_TALENTS_INFO));
    info.writeUInt8(0);       // the player's
    info.writeUInt32(3);      // unspent
    info.writeUInt8(1);       // groups
    info.writeUInt8(0);       // active
    info.writeUInt8(1);       // talents
    info.writeUInt32(1234);
    info.writeUInt8(0);       // rank 1
    info.writeUInt8(0);       // glyphs
    s.receive(info);
    REQUIRE(s.handler().getLearnedTalents().size() == 1);
    wowee::network::Packet reset(wowee::game::wireOpcode(Opcode::SMSG_TALENTS_INVOLUNTARILY_RESET));
    reset.writeUInt8(1);      // the pet's
    s.receive(reset);
    CHECK(s.handler().getLearnedTalents().size() == 1);
    CHECK(s.handler().getUnspentTalentPoints() == 3);
    wowee::network::Packet gm(wowee::game::wireOpcode(Opcode::SMSG_GMTICKET_SYSTEMSTATUS));
    gm.writeUInt32(2);
    s.receive(gm);
    REQUIRE(events.size() == 2);
    CHECK(events[0].first == "TALENTS_INVOLUNTARILY_RESET");
    CHECK(events[1].first == "UPDATE_GM_STATUS");
    CHECK(events[1].second == std::vector<std::string>{"2"});
    s.handler().setAddonEventCallback({});
}

// 0x005cfa90: SMSG_DUEL_COMPLETE does something only for a duel the client
// was told of (the flag DUEL_REQUESTED named).
TEST_CASE("a duel's end without a duel says nothing", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    int finished = 0;
    s.handler().setAddonEventCallback([&](const std::string& e, const std::vector<std::string>&) {
        if (e == "DUEL_FINISHED") ++finished;
    });
    const auto complete = [&]() {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_DUEL_COMPLETE));
        p.writeUInt8(1);
        s.receive(p);
    };
    complete();
    CHECK(finished == 0);
    wowee::network::Packet req(wowee::game::wireOpcode(Opcode::SMSG_DUEL_REQUESTED));
    req.writeUInt64(0xF110000000000777ull);
    req.writeUInt64(0x0000000000000555ull);
    s.receive(req);
    complete();
    CHECK(finished == 1);
    complete();
    CHECK(finished == 1);
}

// FIXER CK, 0x005cfcd0: the challenger answers its own SMSG_DUEL_REQUESTED
// with CMSG_DUEL_ACCEPTED (0x005cfbd0); a challenger on the ignore list is
// turned down with CMSG_DUEL_CANCELLED (0x005cfc50) and nothing shown; the
// popup's event goes only for a challenger in sight as a player.
TEST_CASE("SMSG_DUEL_REQUESTED answers as 12340 does (0x005cfcd0)", "[replay][playtest]") {
    constexpr uint64_t kFlag = 0xF110000000000778ull;
    constexpr uint64_t kRival = 0x0000000000000556ull;
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    int requested = 0;
    s.handler().setAddonEventCallback([&](const std::string& e, const std::vector<std::string>&) {
        if (e == "DUEL_REQUESTED") ++requested;
    });
    const auto request = [&](uint64_t challenger) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_DUEL_REQUESTED));
        p.writeUInt64(kFlag);
        p.writeUInt64(challenger);
        s.receive(p);
    };
    request(Session::kPlayerGuid);
    auto accepted = s.sent().of(Opcode::CMSG_DUEL_ACCEPTED);
    REQUIRE(accepted.size() == 1);
    CHECK(accepted.front().readUInt64() == kFlag);
    CHECK(requested == 0);

    // Not in sight: kept, no popup.
    request(kRival);
    CHECK(requested == 0);
    s.receive(UpdateObject().create(kRival, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}}));
    request(kRival);
    CHECK(requested == 1);
    CHECK(s.sent().of(Opcode::CMSG_DUEL_CANCELLED).empty());

    s.handler().ignoreListGuidsRef().insert(kRival);
    request(kRival);
    CHECK(requested == 1);
    auto cancelled = s.sent().of(Opcode::CMSG_DUEL_CANCELLED);
    REQUIRE(cancelled.size() == 1);
    CHECK(cancelled.front().readUInt64() == kFlag);
}

// 0x00741a40: SMSG_DISMOUNT clears the mount at once, before the values
// update that zeroes UNIT_FIELD_MOUNTDISPLAYID; the field's watcher
// (0x00740450) then has no change to act on.
TEST_CASE("SMSG_DISMOUNT dismounts before the mount field follows (0x00741a40)", "[replay][playtest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::UNIT_FIELD_MOUNTDISPLAYID, 2404}});
    auto& gh = s.handler();
    REQUIRE(gh.isMounted());
    std::vector<uint32_t> shown;
    gh.setMountCallback([&](uint32_t display) { shown.push_back(display); });
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_DISMOUNT));
    p.writePackedGuid(Session::kPlayerGuid);
    s.receive(p);
    CHECK_FALSE(gh.isMounted());
    CHECK(shown == std::vector<uint32_t>{0});
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_MOUNTDISPLAYID, 0}}));
    CHECK_FALSE(gh.isMounted());
    CHECK(shown == std::vector<uint32_t>{0});
    // A new mount after it comes by the field as before.
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_MOUNTDISPLAYID, 2404}}));
    CHECK(gh.isMounted());
}

// 0x00806700 -> 0x00755020: a unit's cast begun at the player takes the
// caster for the target where there is none; the damage log (0x006d3840)
// selects nothing.
TEST_CASE("a cast begun at the player takes its caster for the target (0x00806700)", "[replay][playtest]") {
    constexpr uint64_t kCaster = 0xF130000BEC00150Full;
    constexpr uint32_t kBolt = 9053;
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    gh.spellNameCacheRef()[kBolt].name = "Fireball";
    s.receive(UpdateObject().create(kCaster, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    s.receive(UpdateObject().create(kGiver, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    REQUIRE_FALSE(gh.unitMayAssist(kCaster, Session::kPlayerGuid));
    const auto start = [&](uint64_t caster, uint32_t targetFlags, uint64_t target) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_SPELL_START));
        p.writePackedGuid(caster);
        p.writePackedGuid(caster);
        p.writeUInt8(0);
        p.writeUInt32(kBolt);
        p.writeUInt32(0);
        p.writeUInt32(3000);
        p.writeUInt32(targetFlags);
        if (targetFlags & 0x2u) p.writePackedGuid(target);
        s.receive(p);
    };
    // Its damage on the player selects nothing.
    s.receive(spellHit(kCaster, Session::kPlayerGuid, kBolt, 20, 0, 0, 0, 0));
    CHECK(gh.getTargetGuid() == 0);
    // A cast at another unit, or with no unit, neither.
    start(kCaster, 0x2u, kGiver);
    start(kCaster, 0x0u, 0);
    CHECK(gh.getTargetGuid() == 0);
    // A spell the client does not have, neither.
    gh.spellNameCacheRef().erase(kBolt);
    start(kCaster, 0x2u, Session::kPlayerGuid);
    CHECK(gh.getTargetGuid() == 0);
    gh.spellNameCacheRef()[kBolt].name = "Fireball";
    start(kCaster, 0x2u, Session::kPlayerGuid);
    CHECK(gh.getTargetGuid() == kCaster);
    // Only where there is no target.
    gh.setTarget(kGiver);
    start(kCaster, 0x2u, Session::kPlayerGuid);
    CHECK(gh.getTargetGuid() == kGiver);
}

// 0x0067b840 / 0x0067cbd0: a not-found answer (id with the high bit) drops
// the record the cache already held (0x00565030).
TEST_CASE("a not-found query answer drops the cached record (0x0067b840)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CREATURE_QUERY_RESPONSE));
    p.writeUInt32(416);
    p.writeString("Wichtel");
    for (int i = 0; i < 5; ++i) p.writeString("");
    for (uint32_t v : {0u, 3u, 23u, 0u}) p.writeUInt32(v);
    for (uint32_t v : {0u, 0u, 4449u, 0u, 0u, 0u}) p.writeUInt32(v);
    p.writeFloat(1.0f);
    p.writeFloat(1.0f);
    p.writeUInt8(0);
    for (int i = 0; i < 7; ++i) p.writeUInt32(0);
    s.receive(p);
    REQUIRE(gh.getCreatureInfoCache().count(416) == 1);
    wowee::network::Packet gone(wowee::game::wireOpcode(Opcode::SMSG_CREATURE_QUERY_RESPONSE));
    gone.writeUInt32(416u | 0x80000000u);
    s.receive(gone);
    CHECK(gh.getCreatureInfoCache().count(416) == 0);

    gh.itemInfoCacheRef()[2161].entry = 2161;
    gh.itemInfoCacheRef()[2161].valid = true;
    wowee::network::Packet noItem(wowee::game::wireOpcode(Opcode::SMSG_ITEM_QUERY_SINGLE_RESPONSE));
    noItem.writeUInt32(2161u | 0x80000000u);
    s.receive(noItem);
    CHECK(gh.getItemInfo(2161) == nullptr);
}

// 0x00806700 -> 0x005ee240: a rune spell's start with its power (0x800)
// says the player's runes, as its go does; without the power, nothing.
TEST_CASE("a rune spell's start says the runes (0x00806700)", "[replay][playtest]") {
    constexpr uint32_t kStrike = 49020;
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    gh.spellNameCacheRef()[kStrike].name = "Obliterate";
    gh.spellNameCacheRef()[kStrike].powerType = 5;
    const auto start = [&](uint32_t flags, uint8_t after) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_SPELL_START));
        p.writePackedGuid(Session::kPlayerGuid);
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt8(1);
        p.writeUInt32(kStrike);
        p.writeUInt32(flags);
        p.writeUInt32(0);
        p.writeUInt32(0);             // target flags
        if (flags & 0x800u) p.writeUInt32(0);
        p.writeUInt8(0x3F);
        p.writeUInt8(after);
        for (int i = 0; i < 6; ++i)
            if ((0x3Fu & (1u << i)) != 0 && (after & (1u << i)) == 0) p.writeUInt8(0);
        s.receive(p);
    };
    REQUIRE(gh.getPlayerRunes().ready == 0xFFFFFFFFu);
    start(0x200000u, 0x3E);
    CHECK(gh.getPlayerRunes().ready == 0xFFFFFFFFu);
    start(0x200800u, 0x3E);
    CHECK(gh.getPlayerRunes().ready == 0x3Eu);
}

// 0x007300a0: an aura update for a unit not in sight is dropped.
TEST_CASE("an aura update for a unit not in sight keeps nothing (0x007300a0)", "[replay][playtest]") {
    constexpr uint64_t kAway = 0xF130000BEC001777ull;
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    const auto send = [&]() {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AURA_UPDATE));
        p.writePackedGuid(kAway);
        p.writeUInt8(0);
        p.writeUInt32(774);
        p.writeUInt8(0x01 | 0x08 | 0x10);
        p.writeUInt8(80);
        p.writeUInt8(0);
        s.receive(p);
    };
    send();
    CHECK(gh.getUnitAuras(kAway) == nullptr);
    s.receive(UpdateObject().create(kAway, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    send();
    const auto* auras = gh.getUnitAuras(kAway);
    REQUIRE(auras != nullptr);
    REQUIRE_FALSE(auras->empty());
    CHECK(auras->front().spellId == 774);
}

// 0x006d53b0: a loot answer for a corpse nobody asked for is released, not
// opened; one for the asked corpse in sight opens.
TEST_CASE("a loot not asked for is released (0x006d53b0)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    constexpr uint64_t kCorpse = 0xF130005D7C000003ull;
    s.receive(UpdateObject().create(kCorpse, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 0}, {UF::UNIT_FIELD_MAXHEALTH, 100}}, false));
    const auto answer = [&](uint8_t type) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_LOOT_RESPONSE));
        p.writeUInt64(kCorpse);
        p.writeUInt8(type);
        p.writeUInt32(25);
        p.writeUInt8(0);
        s.receive(p);
    };
    answer(1);
    CHECK_FALSE(s.handler().isLootWindowOpen());
    CHECK(s.sent().of(Opcode::CMSG_LOOT_RELEASE).size() == 1);
    // Skinning needs no asking.
    answer(6);
    CHECK(s.handler().isLootWindowOpen());
    s.handler().closeLoot();
    s.handler().lootTarget(kCorpse);
    answer(1);
    CHECK(s.handler().isLootWindowOpen());
}

// 0x006e6330 case 0x1eb -> 0x007070e0: the run-out time is the item's own, per
// enchantment slot, whether worn or not; one for an item not yet known waits
// for it (0x006e61b0 / 0x006e6250).
TEST_CASE("an enchant's run-out time is the item's own (0x007070e0)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    constexpr uint64_t kStick = 0x4000000000000E01ull;
    const auto update = [&](uint32_t slot, uint32_t seconds) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ITEM_ENCHANT_TIME_UPDATE));
        p.writeUInt64(kStick);
        p.writeUInt32(slot);
        p.writeUInt32(seconds);
        p.writeUInt64(Session::kPlayerGuid);
        s.receive(p);
    };
    update(1, 1800);  // before the item: kept for it
    CHECK(s.handler().itemEnchantTimeLeft(kStick, 1) == 0);
    s.receive(UpdateObject().create(kStick, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 5043}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    const uint32_t left = s.handler().itemEnchantTimeLeft(kStick, 1);
    CHECK(left > 1790000);
    CHECK(left <= 1800000);
    // Another slot: its own.
    update(5, 60);
    CHECK(s.handler().itemEnchantTimeLeft(kStick, 5) > 50000);
    CHECK(s.handler().itemEnchantTimeLeft(kStick, 1) > 1790000);
    // 0 clears that slot alone.
    update(1, 0);
    CHECK(s.handler().itemEnchantTimeLeft(kStick, 1) == 0);
    CHECK(s.handler().itemEnchantTimeLeft(kStick, 5) > 50000);
}

TEST_CASE("a home bound plays the bind sound (0x006e2e90 case 0x158)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    std::vector<uint32_t> played;
    s.handler().setPlaySoundCallback([&](uint32_t id) { played.push_back(id); });
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PLAYERBOUND));
    p.writeUInt64(0xF130000000001234ull);
    p.writeUInt32(0x7fffff);  // no such area: no line, the sound all the same
    s.receive(p);
    REQUIRE(played.size() == 1);
    CHECK(played[0] == 1141u);
}

TEST_CASE("a ghost takes no release place (0x006e2e90 case 0x378)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    const auto releaseAt = [&](uint32_t map) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_DEATH_RELEASE_LOC));
        p.writeUInt32(map);
        p.writeFloat(1.0f);
        p.writeFloat(2.0f);
        p.writeFloat(3.0f);
        s.receive(p);
    };
    uint32_t map = 0;
    glm::vec3 at(0.0f);
    releaseAt(1);
    CHECK(s.handler().getDeathReleaseLocation(map, at));
    CHECK(map == 1u);
    // A ghost: the place is withdrawn, whatever the packet names.
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_HEALTH, 1}, {UF::PLAYER_FLAGS, 0x10}}));
    releaseAt(1);
    CHECK_FALSE(s.handler().getDeathReleaseLocation(map, at));
}

// 0x006ce0c0 / 0x005e7a50 take an inspect answer only for the inspect target
// NotifyInspect set (0x005e76b0, DAT_00c24220); ClearInspectPlayer (0x005e7890)
// empties it; 0x005e7a00 lets only it and the player be read.
TEST_CASE("inspect answers count only for the inspect target (0x006ce0c0)", "[replay][inspect]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    constexpr uint64_t kAsked = 0x51, kOther = 0x52;
    for (uint64_t g : {kAsked, kOther})
        s.receive(UpdateObject().create(g, wowee::game::ObjectType::PLAYER,
                                        {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    const auto talents = [&](uint64_t guid, uint32_t unspent) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_INSPECT_TALENT));
        p.writePackedGuid(guid);
        p.writeUInt32(unspent);
        p.writeUInt8(1);  // groups
        p.writeUInt8(0);  // active
        p.writeUInt8(0);  // talents
        p.writeUInt8(0);  // glyphs
        p.writeUInt32(0); // no enchantment slots
        s.receive(p);
    };
    const auto honor = [&](uint64_t guid) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::MSG_INSPECT_HONOR_STATS));
        p.writeUInt64(guid);
        p.writeUInt8(3);
        for (int i = 0; i < 4; ++i) p.writeUInt32(7);
        s.receive(p);
    };
    talents(kAsked, 5);
    CHECK(s.handler().getInspectResult() == nullptr);  // nobody inspected yet
    CHECK_FALSE(s.handler().inventoryReadableFor(kAsked));
    CHECK(s.handler().inventoryReadableFor(Session::kPlayerGuid));

    s.handler().inspectUnit(kAsked);
    CHECK(s.handler().inspectTargetGuid() == kAsked);
    CHECK(s.handler().inventoryReadableFor(kAsked));
    CHECK_FALSE(s.handler().inventoryReadableFor(kOther));
    talents(kOther, 9);
    honor(kOther);
    CHECK(s.handler().getInspectResult() == nullptr);
    talents(kAsked, 5);
    REQUIRE(s.handler().getInspectResult() != nullptr);
    CHECK(s.handler().getInspectResult()->guid == kAsked);
    CHECK(s.handler().getInspectResult()->unspentTalents == 5);
    honor(kAsked);
    CHECK(s.handler().getInspectResult()->hasHonorData);
    // The arena teams likewise (0x005e7b00).
    const auto arena = [&](uint64_t guid, uint32_t teamId) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::MSG_INSPECT_ARENA_TEAMS));
        p.writeUInt64(guid);
        p.writeUInt8(0);
        p.writeUInt32(teamId);
        for (int i = 0; i < 5; ++i) p.writeUInt32(1);
        s.receive(p);
    };
    arena(kOther, 7);
    CHECK(s.handler().getInspectResult()->arenaTeams[0].teamId == 0);
    arena(kAsked, 8);
    CHECK(s.handler().getInspectResult()->arenaTeams[0].teamId == 8);

    s.handler().clearInspectPlayer();
    CHECK(s.handler().inspectTargetGuid() == 0);
    CHECK_FALSE(s.handler().inventoryReadableFor(kAsked));
    CHECK_FALSE(s.handler().getInspectResult()->hasHonorData);
    talents(kAsked, 1);
    CHECK(s.handler().getInspectResult()->unspentTalents == 5);
    arena(kAsked, 9);
    CHECK(s.handler().getInspectResult()->arenaTeams[0].teamId != 9);
}

// T551 / T552: the inspected player's class comes from its unit object
// (0x005c9f70 -> 0x005c64d0), not only from a name answer; a new inspect
// target forgets the last one's arena teams (0x005e76b0).
TEST_CASE("the inspect talent class is the inspected unit's (T551)", "[replay][inspect]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    constexpr uint64_t kPriest = 0x61, kOther = 0x62;
    s.receive(UpdateObject().create(kPriest, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_FIELD_BYTES_0, 5u << 8}}));
    s.receive(UpdateObject().create(kOther, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    s.handler().inspectUnit(kPriest);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_INSPECT_TALENT));
    p.writePackedGuid(kPriest);
    p.writeUInt32(0);
    p.writeUInt8(1);
    p.writeUInt8(0);
    p.writeUInt8(0);
    p.writeUInt8(0);
    p.writeUInt32(0);
    s.receive(p);
    REQUIRE(s.handler().getInspectResult() != nullptr);
    CHECK(s.handler().getInspectResult()->classId == 5);
    wowee::network::Packet arena(wowee::game::wireOpcode(Opcode::MSG_INSPECT_ARENA_TEAMS));
    arena.writeUInt64(kPriest);
    arena.writeUInt8(0);
    arena.writeUInt32(8);
    for (int i = 0; i < 5; ++i) arena.writeUInt32(1);
    s.receive(arena);
    CHECK(s.handler().getInspectResult()->arenaTeams[0].teamId == 8);
    s.handler().inspectUnit(kOther);
    CHECK(s.handler().getInspectResult()->arenaTeams[0].teamId == 0);
}

// Row 22c: 0x006ce0c0 reads the talents, raises INSPECT_TALENT_READY and only
// then 0x006cdf30 refills the gear record - a handler sees the old gear. No
// UNIT_INVENTORY_CHANGED from the inspect answer (that one is 0x0070aa40's).
TEST_CASE("INSPECT_TALENT_READY comes before the inspect gear record (row 22c)", "[replay][inspect]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    constexpr uint64_t kPal = 0x81;
    s.receive(UpdateObject().create(kPal, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_FIELD_BYTES_0, 2u << 8}}));
    s.handler().setTarget(kPal);
    s.handler().inspectUnit(kPal);
    std::vector<std::string> events;
    uint16_t enchantSeen = 0xFFFF;
    uint32_t unspentSeen = 0;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name != "INSPECT_TALENT_READY" && name != "UNIT_INVENTORY_CHANGED") return;
        events.push_back(name + (args.empty() ? "" : " " + args[0]));
        if (name == "INSPECT_TALENT_READY") {
            const auto* r = s.handler().getInspectResult();
            REQUIRE(r != nullptr);
            enchantSeen = r->enchantIds[0];
            unspentSeen = r->unspentTalents;
        }
    });
    const auto answer = [&](uint32_t unspent, uint16_t enchant) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_INSPECT_TALENT));
        p.writePackedGuid(kPal);
        p.writeUInt32(unspent);
        p.writeUInt8(1);  // groups
        p.writeUInt8(0);  // active
        p.writeUInt8(0);  // talents
        p.writeUInt8(0);  // glyphs
        p.writeUInt32(1); // head slot only
        p.writeUInt32(12345);
        p.writeUInt16(1); // permanent enchant block
        p.writeUInt16(enchant);
        p.writeUInt16(0); // property
        p.writePackedGuid(0);
        p.writeUInt32(0); // seed
        s.receive(p);
    };
    answer(3, 1111);
    CHECK(events == std::vector<std::string>{"INSPECT_TALENT_READY"});
    CHECK(unspentSeen == 3);
    CHECK(enchantSeen == 0);
    REQUIRE(s.handler().getInspectResult() != nullptr);
    CHECK(s.handler().getInspectResult()->enchantIds[0] == 1111);
    events.clear();
    answer(4, 2222);
    CHECK(events == std::vector<std::string>{"INSPECT_TALENT_READY"});
    CHECK(unspentSeen == 4);
    CHECK(enchantSeen == 1111);
    CHECK(s.handler().getInspectResult()->enchantIds[0] == 2222);
}

// T552: the honour and arena answers for the inspect target are kept and read
// back without any talent answer (0x005e7a50 / 0x005e7b00 store them for
// 0x00c24220 on their own), and a talent answer coming after them keeps them.
TEST_CASE("inspect honour and arena teams need no talent answer (T552)", "[replay][inspect]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    constexpr uint64_t kPal = 0x71;
    s.receive(UpdateObject().create(kPal, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_FIELD_BYTES_0, 2u << 8}}));
    s.handler().inspectUnit(kPal);
    CHECK(s.handler().getInspectResult() == nullptr);
    wowee::network::Packet honor(wowee::game::wireOpcode(Opcode::MSG_INSPECT_HONOR_STATS));
    honor.writeUInt64(kPal);
    honor.writeUInt8(0);
    honor.writeUInt32(3);
    honor.writeUInt32(0);
    honor.writeUInt32(0);
    honor.writeUInt32(42);
    s.receive(honor);
    wowee::network::Packet arena(wowee::game::wireOpcode(Opcode::MSG_INSPECT_ARENA_TEAMS));
    arena.writeUInt64(kPal);
    arena.writeUInt8(0);
    arena.writeUInt32(3);
    for (int i = 0; i < 5; ++i) arena.writeUInt32(0);
    s.receive(arena);
    REQUIRE(s.handler().getInspectHonorResult() != nullptr);
    CHECK(s.handler().getInspectHonorResult()->hasHonorData);
    CHECK(s.handler().getInspectHonorResult()->honorLifetimeKills == 42);
    CHECK(s.handler().getInspectHonorResult()->arenaTeams[0].teamId == 3);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_INSPECT_TALENT));
    p.writePackedGuid(kPal);
    p.writeUInt32(0);
    p.writeUInt8(1);
    p.writeUInt8(0);
    p.writeUInt8(0);
    p.writeUInt8(0);
    p.writeUInt32(0);
    s.receive(p);
    REQUIRE(s.handler().getInspectResult() != nullptr);
    CHECK(s.handler().getInspectResult()->hasHonorData);
    CHECK(s.handler().getInspectResult()->honorLifetimeKills == 42);
    CHECK(s.handler().getInspectResult()->arenaTeams[0].teamId == 3);
}

// 12340 sends CMSG_INSPECT only from NotifyInspect (0x005e76b0): another
// player with no visible item (naked) is not inspected on his own.
TEST_CASE("a naked player in sight is never inspected on his own", "[replay][inspect]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    s.receive(UpdateObject().create(0x61, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    for (int i = 0; i < 4; ++i) s.handler().update(2.5f);
    CHECK(s.sent().of(Opcode::CMSG_INSPECT).empty());
    s.handler().inspectUnit(0x61);
    REQUIRE(s.sent().of(Opcode::CMSG_INSPECT).size() == 1);
    // T551/T552: the guid goes out as a full uint64 (0x00522870 -> 0x0047b100),
    // never packed - the realm left a packed CMSG_INSPECT unanswered.
    wowee::network::Packet inspect = s.sent().of(Opcode::CMSG_INSPECT).front();
    CHECK(inspect.getSize() == 8);
    CHECK(inspect.readUInt64() == 0x61);
    // CMSG review 6: and nothing beside it - the achievements are asked by
    // SetAchievementComparisonUnit alone (0x005b1ab0).
    CHECK(s.sent().of(Opcode::CMSG_QUERY_INSPECT_ACHIEVEMENTS).empty());
}

// T539: a resurrection accepted at the corpse ends when the health comes back
// (0x0073d530); it held every movement packet until the next map.
TEST_CASE("a corpse brought back where it lies has no resurrection pending (T539)", "[replay][death]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_HEALTH, 0}}));
    REQUIRE(s.handler().isPlayerDead());
    s.handler().resurrectPendingRef() = true;  // as acceptResurrect leaves it
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_HEALTH, 50}}));
    CHECK_FALSE(s.handler().isPlayerDead());
    CHECK_FALSE(s.handler().resurrectPendingRef());
}

// 0x006e2e90 case 0x37a -> 0x00520f70: PLAYER_DEAD only while the player's
// health is below one, else PLAYER_ALIVE.
TEST_CASE("a forced death update asks the player's health (0x00520f70)", "[replay][death]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event == "PLAYER_DEAD" || event == "PLAYER_ALIVE") events.push_back(event);
    });
    const auto forced = [&] { s.receive(wowee::network::Packet(wowee::game::wireOpcode(Opcode::SMSG_FORCED_DEATH_UPDATE))); };
    forced();
    CHECK(events == std::vector<std::string>{"PLAYER_ALIVE"});
    CHECK_FALSE(s.handler().isPlayerDead());
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_HEALTH, 0}}));
    events.clear();
    forced();
    CHECK(events == std::vector<std::string>{"PLAYER_DEAD"});
    CHECK(s.handler().isPlayerDead());
    s.handler().setAddonEventCallback({});
}

// SMSG_LOGIN_VERIFY_WORLD for another map while in the world (0x00403b70):
// the new player's 0x006e7f50 says PLAYER_ENTERING_WORLD and PLAYER_DEAD once,
// after the map's load (WorldLoader) - the packet itself says neither.
TEST_CASE("another map's login verify leaves the entry events to the load", "[replay][death]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 0}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    REQUIRE(s.handler().isPlayerDead());
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event == "PLAYER_DEAD" || event == "PLAYER_ALIVE" || event == "PLAYER_ENTERING_WORLD")
            events.push_back(event);
    });
    wowee::network::Packet verify(wowee::game::wireOpcode(Opcode::SMSG_LOGIN_VERIFY_WORLD));
    verify.writeUInt32(s.handler().getCurrentMapId() == 1 ? 0u : 1u);
    verify.writeFloat(1629.0f);
    verify.writeFloat(-4373.0f);
    verify.writeFloat(31.0f);
    verify.writeFloat(0.0f);
    s.receive(verify);
    CHECK(events.empty());
    s.handler().setAddonEventCallback({});
}

// 0x00528010 -> 0x00757180: every world entry says the vehicle aim hidden
// (0x0074c5a0(0, 0): both events without an argument); a player who is no
// vehicle gains no vehicle data.
TEST_CASE("the world entry says the vehicle aim hidden (0x00757180)", "[replay][vehicle]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    std::vector<std::pair<std::string, size_t>> events;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>& args) {
        if (event.rfind("VEHICLE_", 0) == 0 || event == "PLAYER_GAINS_VEHICLE_DATA")
            events.emplace_back(event, args.size());
    });
    s.handler().sayVehicleOnEntry();
    CHECK(events == std::vector<std::pair<std::string, size_t>>{{"VEHICLE_ANGLE_SHOW", 0}, {"VEHICLE_POWER_SHOW", 0}});
    s.handler().setAddonEventCallback({});
}

// 0x0074bbd0 / 0x0074bc50 name the player by every token it has (0x0060bb70):
// "target" as well while the player is its own target.
TEST_CASE("the player's vehicle data is said to each of its tokens (0x0074bbd0)", "[replay][vehicle]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.handler().setTargetGuidRaw(Session::kPlayerGuid);
    std::vector<std::pair<std::string, std::string>> events;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>& args) {
        if (event.find("VEHICLE_DATA") != std::string::npos)
            events.emplace_back(event, args.empty() ? std::string() : args.front());
    });
    const auto vehicle = [&](uint32_t id) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PLAYER_VEHICLE_DATA));
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt32(id);
        s.receive(p);
    };
    vehicle(70);
    vehicle(0);
    s.handler().setAddonEventCallback({});
    CHECK(events == std::vector<std::pair<std::string, std::string>>{{"PLAYER_GAINS_VEHICLE_DATA", "player"},
                                                                    {"PLAYER_GAINS_VEHICLE_DATA", "target"},
                                                                    {"PLAYER_LOSES_VEHICLE_DATA", "player"},
                                                                    {"PLAYER_LOSES_VEHICLE_DATA", "target"}});
}

// 0x0054b7a0: BATTLEFIELD_MGR_QUEUE_INVITE's warmup is the byte 1 alone.
TEST_CASE("a battlefield queue invite's warmup is the byte 1 (0x0054b7a0)", "[replay][playtest]") {
    Session s;
    std::vector<std::vector<std::string>> heard;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>& args) {
        if (event == "BATTLEFIELD_MGR_QUEUE_INVITE") heard.push_back(args);
    });
    for (const uint8_t byte : {uint8_t{1}, uint8_t{2}, uint8_t{0}}) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_BATTLEFIELD_MGR_QUEUE_INVITE));
        p.writeUInt32(1);
        p.writeUInt8(byte);
        s.receive(p);
    }
    s.handler().setAddonEventCallback({});
    const std::string yes = wowee::game::eventBool(true), no = wowee::game::eventBool(false);
    CHECK(heard == std::vector<std::vector<std::string>>{{"1", yes}, {"1", no}, {"1", no}});
}

// 0x006db1c0: the talent wipe is asked, and confirmed (ConfirmTalentWipe
// 0x0051bf50), only beside the trainer - its combat reach plus 4 yards -
// and confirmed only with the money for it (ERR_NOT_ENOUGH_MONEY).
TEST_CASE("a talent wipe is asked and confirmed only beside its trainer (0x006db1c0)", "[replay][playtest]") {
    constexpr uint64_t kTrainer = 0xF130000CED000078ull;
    Session s;
    s.setConnected(true);
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::PLAYER_FIELD_COINAGE, 5000}});
    s.receive(UpdateObject().create(kTrainer, wowee::game::ObjectType::UNIT, {{UF::UNIT_FIELD_HEALTH, 100}}));
    const auto trainer = s.handler().getEntityManager().getEntity(kTrainer);
    const auto me = s.handler().getEntityManager().getEntity(Session::kPlayerGuid);
    REQUIRE(trainer);
    REQUIRE(me);
    int asked = 0;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event == "CONFIRM_TALENT_WIPE") ++asked;
    });
    const auto offer = [&](uint32_t cost) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::MSG_TALENT_WIPE_CONFIRM));
        p.writeUInt64(kTrainer);
        p.writeUInt32(cost);
        s.receive(p);
    };
    trainer->setPosition(me->getX() + 5.0f, me->getY(), me->getZ(), 0.0f);
    offer(1000);
    CHECK(asked == 0);
    trainer->setPosition(me->getX() + 3.0f, me->getY(), me->getZ(), 0.0f);
    offer(1000);
    CHECK(asked == 1);
    // Walked away: the confirm sends nothing; back beside it, it does.
    trainer->setPosition(me->getX() + 5.0f, me->getY(), me->getZ(), 0.0f);
    s.handler().confirmTalentWipe();
    CHECK(s.sent().of(Opcode::MSG_TALENT_WIPE_CONFIRM).empty());
    trainer->setPosition(me->getX() + 3.0f, me->getY(), me->getZ(), 0.0f);
    s.handler().confirmTalentWipe();
    CHECK(s.sent().of(Opcode::MSG_TALENT_WIPE_CONFIRM).size() == 1);
    // Too dear: nothing sent.
    offer(10000);
    s.handler().confirmTalentWipe();
    CHECK(s.sent().of(Opcode::MSG_TALENT_WIPE_CONFIRM).size() == 1);
    s.handler().setAddonEventCallback({});
}

// 0x0052bb10: being saved ends the lock question (0x00513b20(0,0,0),
// INSTANCE_LOCK_STOP).
TEST_CASE("an instance save ends the lock question (0x0052bb10)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event.rfind("INSTANCE_LOCK_", 0) == 0) events.push_back(event);
    });
    wowee::network::Packet query(wowee::game::wireOpcode(Opcode::SMSG_INSTANCE_LOCK_WARNING_QUERY));
    query.writeUInt32(60000);
    query.writeUInt32(0);
    query.writeUInt8(0);
    s.receive(query);
    float left = 0.0f;
    bool before = false;
    uint32_t mask = 0;
    REQUIRE(s.handler().getInstanceLockPrompt(left, before, mask));
    wowee::network::Packet saved(wowee::game::wireOpcode(Opcode::SMSG_INSTANCE_SAVE_CREATED));
    saved.writeUInt32(0);
    s.receive(saved);
    CHECK_FALSE(s.handler().getInstanceLockPrompt(left, before, mask));
    CHECK(events == std::vector<std::string>{"INSTANCE_LOCK_START", "INSTANCE_LOCK_STOP"});
    // 0x00513b20 tests 0 < (int)countdown: a top bit set withdraws.
    wowee::network::Packet again(wowee::game::wireOpcode(Opcode::SMSG_INSTANCE_LOCK_WARNING_QUERY));
    again.writeUInt32(60000);
    again.writeUInt32(0);
    again.writeUInt8(0);
    s.receive(again);
    wowee::network::Packet negative(wowee::game::wireOpcode(Opcode::SMSG_INSTANCE_LOCK_WARNING_QUERY));
    negative.writeUInt32(0x80000000u);
    negative.writeUInt32(0);
    negative.writeUInt8(0);
    s.receive(negative);
    CHECK_FALSE(s.handler().getInstanceLockPrompt(left, before, mask));
    CHECK(events == std::vector<std::string>{"INSTANCE_LOCK_START", "INSTANCE_LOCK_STOP",
                                             "INSTANCE_LOCK_START", "INSTANCE_LOCK_STOP"});
    s.handler().setAddonEventCallback({});
}

// 0x00756800 case 0x3bf -> 0x005241b0(guid, 1): the target named (or any,
// none named) is let go the whole way - selection told, event raised.
TEST_CASE("a cleared target is let go as ClearTarget lets it go (0x005241b0)", "[replay][playtest]") {
    constexpr uint64_t kMob = 0xF130000CED000079ull, kOther = 0xF130000CED00007Aull;
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    s.receive(UpdateObject().create(kMob, wowee::game::ObjectType::UNIT, {{UF::UNIT_FIELD_HEALTH, 100}}));
    int changed = 0;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event == "PLAYER_TARGET_CHANGED") ++changed;
    });
    const auto clear = [&](uint64_t guid) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CLEAR_TARGET));
        p.writeUInt64(guid);
        s.receive(p);
    };
    s.handler().setTarget(kMob);
    REQUIRE(s.handler().getTargetGuid() == kMob);
    changed = 0;
    const size_t before = s.sent().of(Opcode::CMSG_SET_SELECTION).size();
    clear(kOther);  // another unit: kept
    CHECK(s.handler().getTargetGuid() == kMob);
    CHECK(changed == 0);
    clear(kMob);
    CHECK(s.handler().getTargetGuid() == 0);
    CHECK(changed == 1);
    CHECK(s.sent().of(Opcode::CMSG_SET_SELECTION).size() == before + 1);
    s.handler().setAddonEventCallback({});
}

// 0x0054b750: the battle id and a byte, raised as "%d%b".
TEST_CASE("a battlefield ejection warning carries its flag (0x0054b750)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    std::vector<std::vector<std::string>> heard;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>& args) {
        if (event == "BATTLEFIELD_MGR_EJECT_PENDING") heard.push_back(args);
    });
    for (uint8_t flag : {uint8_t{1}, uint8_t{0}}) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_BATTLEFIELD_MGR_EJECT_PENDING));
        p.writeUInt32(1);
        p.writeUInt8(flag);
        s.receive(p);
    }
    REQUIRE(heard.size() == 2);
    CHECK(heard[0] == std::vector<std::string>{"1", "1"});
    CHECK(heard[1] == std::vector<std::string>{"1", wowee::game::kEventNil});
    s.handler().setAddonEventCallback({});
}

// 0x00526530 case 0x413 raises nothing (0x005eeb70 is a bare ret); the
// totem's unit made raises its slot (0x0073fcc0), and the unit gone from the
// world destroys the totem (0x00734fd0 -> 0x005197d0).
TEST_CASE("a totem's slot is told when its unit comes and goes (0x0073fcc0)", "[replay][playtest]") {
    constexpr uint64_t kTotem = 0xF130000F3B000081ull;
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    std::vector<std::vector<std::string>> heard;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>& args) {
        if (event == "PLAYER_TOTEM_UPDATE") heard.push_back(args);
    });
    wowee::network::Packet created(wowee::game::wireOpcode(Opcode::SMSG_TOTEM_CREATED));
    created.writeUInt8(1);
    created.writeUInt64(kTotem);
    created.writeUInt32(120000);
    created.writeUInt32(3599);
    s.receive(created);
    CHECK(s.handler().getTotemSlot(1).guid == kTotem);
    CHECK(heard.empty());
    s.receive(UpdateObject().create(kTotem, wowee::game::ObjectType::UNIT, {{UF::UNIT_FIELD_HEALTH, 100}}));
    REQUIRE(heard.size() == 1);
    CHECK(heard[0] == std::vector<std::string>{"2"});
    CHECK(s.sent().of(Opcode::CMSG_TOTEM_DESTROYED).empty());
    wowee::network::Packet gone(wowee::game::wireOpcode(Opcode::SMSG_DESTROY_OBJECT));
    gone.writeUInt64(kTotem);
    gone.writeUInt8(0);
    s.receive(gone);
    CHECK(s.handler().getTotemSlot(1).guid == 0);
    REQUIRE(s.sent().of(Opcode::CMSG_TOTEM_DESTROYED).size() == 1);
    REQUIRE(heard.size() == 2);
    CHECK(heard[1] == std::vector<std::string>{"2"});
    s.handler().setAddonEventCallback({});
}

// 0x006e2e90 case 0x3e5: 5 and 6 switch enablePVPNotifyAFK and are said
// only when they change it.
TEST_CASE("the AFK report system is said only when it changes (0x006e2e90)", "[replay][playtest]") {
    const int tag = 0;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() /
        ("wowee_pvp_afk_" + std::to_string(reinterpret_cast<std::uintptr_t>(&tag)));
    std::filesystem::create_directories(root);
    wowee::core::setEnvVar("WOWEE_CONFIG_ROOT", root.string().c_str());
    {
        Session s;
        spawnPlayer(s);
        wowee::addons::setStoredCVar("enablePVPNotifyAFK", "1");
        const auto result = [&](uint8_t r) {
            wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_REPORT_PVP_AFK_RESULT));
            p.writeUInt8(r);
            p.writeUInt8(0);
            p.writeUInt8(0);
            p.writeUInt64(0);
            s.receive(p);
        };
        const size_t chat = s.handler().getChatHistory().size();
        result(5);  // already on: nothing
        CHECK(s.handler().getChatHistory().size() == chat);
        result(6);
        CHECK(s.handler().getChatHistory().size() == chat + 1);
        CHECK(wowee::addons::storedCVarValue("enablePVPNotifyAFK", "1") == "0");
        result(6);  // already off: nothing
        CHECK(s.handler().getChatHistory().size() == chat + 1);
        result(5);
        CHECK(s.handler().getChatHistory().size() == chat + 2);
        CHECK(wowee::addons::storedCVarValue("enablePVPNotifyAFK", "0") == "1");
    }
    wowee::core::unsetEnvVar("WOWEE_CONFIG_ROOT");
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

// 0x006cc590: a note set (0x13 / 0x14) and error 20 of command 5 give the
// roster's wait up with GUILD_ROSTER_UPDATE(1) (0x005ca0f0); a quit lets the
// vault go (0x005a4270(0)). 0x006cc3b0: the invite's event before its line.
TEST_CASE("guild command results and invites as 12340 tells them (0x006cc590)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    std::vector<std::pair<std::string, std::vector<std::string>>> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        events.emplace_back(name, args);
    });
    const auto result = [&](uint32_t command, uint32_t error) {
        events.clear();
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_GUILD_COMMAND_RESULT));
        p.writeUInt32(command);
        p.writeString("Somebody");
        p.writeUInt32(error);
        s.receive(p);
    };
    const auto raised = [&](const std::string& name) {
        return std::count_if(events.begin(), events.end(), [&](const auto& e) { return e.first == name; });
    };
    const size_t chat = s.handler().getChatHistory().size();
    result(0x13, 0);
    REQUIRE(raised("GUILD_ROSTER_UPDATE") == 1);
    CHECK(events.front().second == std::vector<std::string>{"1"});
    result(0x14, 0);
    CHECK(raised("GUILD_ROSTER_UPDATE") == 1);
    result(5, 20);
    CHECK(raised("GUILD_ROSTER_UPDATE") == 1);
    result(6, 20);
    CHECK(events.empty());
    CHECK(s.handler().getChatHistory().size() == chat);
    result(3, 0);
    CHECK(raised("GUILDBANKFRAME_CLOSED") == 1);
    CHECK(s.handler().getChatHistory().size() == chat + 1);

    events.clear();
    std::vector<std::string> order;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        if (name == "GUILD_INVITE_REQUEST") order.push_back("event:" + std::to_string(s.handler().getChatHistory().size()));
    });
    const size_t before = s.handler().getChatHistory().size();
    wowee::network::Packet invite(wowee::game::wireOpcode(Opcode::SMSG_GUILD_INVITE));
    invite.writeString("Inviter");
    invite.writeString("Some Guild");
    s.receive(invite);
    REQUIRE(order.size() == 1);
    CHECK(order[0] == "event:" + std::to_string(before));
    CHECK(s.handler().getChatHistory().size() == before + 1);
}

// 0x006d92d0 case 5: the player kicked drops the guild's names from the
// name completion (0x0057b0d0(2)) - here the roster, as at a quit; case 8
// (disbanded) lets the vault go too (0x005a4270(0)).
TEST_CASE("kicked or disbanded, the guild's names and vault go (0x006d92d0)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    wowee::game::GameHandlerTestAccess::setCharacter(gh, "A", "Locki", Session::kPlayerGuid);
    std::vector<std::string> events;
    gh.setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) { events.push_back(name); });
    const auto roster = [&] {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_GUILD_ROSTER));
        p.writeUInt32(1);
        p.writeString("");
        p.writeString("");
        p.writeUInt32(1);
        for (int i = 0; i < 14; ++i) p.writeUInt32(0);
        p.writeUInt64(0x11);
        p.writeUInt8(1);
        p.writeString("Aona");
        p.writeUInt32(0);
        for (uint8_t v : {70, 9, 1}) p.writeUInt8(v);
        p.writeUInt32(1637);
        p.writeString("");
        p.writeString("");
        s.receive(p);
    };
    const auto event = [&](uint8_t type, std::vector<std::string> strings) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_GUILD_EVENT));
        p.writeUInt8(type);
        p.writeUInt8(static_cast<uint8_t>(strings.size()));
        for (const auto& v : strings) p.writeString(v);
        s.receive(p);
    };
    roster();
    REQUIRE(gh.getGuildRoster().members.size() == 1);
    event(5, {"Bern", "Aona"});    // someone else kicked: kept
    CHECK(gh.getGuildRoster().members.size() == 1);
    event(5, {"Locki", "Aona"});   // the player: gone
    CHECK(gh.getGuildRoster().members.empty());
    roster();
    REQUIRE(gh.getGuildRoster().members.size() == 1);
    events.clear();
    event(8, {});
    CHECK(gh.getGuildRoster().members.empty());
    CHECK(std::count(events.begin(), events.end(), "GUILDBANKFRAME_CLOSED") == 1);
}

// The name completion's guild names (0x00aceb70, source bit 2): a roster adds
// its members (0x005cc5d0), a join adds one online (0x006d92d0 case 3), a
// leave drops one by guid (case 4, 0x0057b000), a removal by name (case 5,
// 0x0057b080), signing off clears the online bit (0xd); the roster itself is
// not touched by any of them.
TEST_CASE("guild names leave the name completion with their member (0x0057b000, 0x0057b080)",
          "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& gh = s.handler();
    wowee::game::GameHandlerTestAccess::setCharacter(gh, "A", "Locki", Session::kPlayerGuid);
    const auto roster = [&] {
        wowee::network::Packet r(wowee::game::wireOpcode(Opcode::SMSG_GUILD_ROSTER));
        r.writeUInt32(1);
        r.writeString("");
        r.writeString("");
        r.writeUInt32(1);
        for (int i = 0; i < 14; ++i) r.writeUInt32(0);
        r.writeUInt64(0x11);
        r.writeUInt8(1);
        r.writeString("Aona");
        r.writeUInt32(0);
        for (uint8_t v : {70, 9, 1}) r.writeUInt8(v);
        r.writeUInt32(1637);
        r.writeString("");
        r.writeString("");
        s.receive(r);
    };
    roster();
    const auto event = [&](uint8_t type, std::vector<std::string> strings, uint64_t guid) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_GUILD_EVENT));
        p.writeUInt8(type);
        p.writeUInt8(static_cast<uint8_t>(strings.size()));
        for (const auto& v : strings) p.writeString(v);
        if (guid) p.writeUInt64(guid);
        s.receive(p);
    };
    const auto names = [&] {
        std::string out;
        gh.forEachGuildCompletionName([&](const std::string& n, uint64_t, bool online) {
            out += n + (online ? "+" : "-") + ";";
        });
        return out;
    };
    CHECK(names() == "Aona+;");
    event(3, {"Bern"}, 0x12);
    event(3, {"Cira"}, 0x13);
    CHECK(names() == "Aona+;Bern+;Cira+;");
    event(0xd, {"Bern"}, 0x12);
    CHECK(names() == "Aona+;Bern-;Cira+;");
    event(4, {"Bern"}, 0x12);
    CHECK(names() == "Aona+;Cira+;");
    event(5, {"Aona", "Cira"}, 0);
    CHECK(names() == "Cira+;");
    CHECK(gh.getGuildRoster().members.size() == 1);   // the roster as it was
    roster();   // a roster adds, and drops nobody
    CHECK(names() == "Aona+;Cira+;");
}

// 0x005a4800: types 4, 5, 6, 8, 9 are money, the rest an item and a count;
// the log is told at once only while a vault is open (0x00c1dc10).
TEST_CASE("a guild bank log reads its rows by type and is told with a vault open (0x005a4800)",
          "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    size_t told = 0;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        if (name == "GUILDBANKLOG_UPDATE") ++told;
    });
    const auto log = [&] {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::MSG_GUILD_BANK_LOG_QUERY));
        p.writeUInt8(0);   // tab
        p.writeUInt8(2);
        p.writeUInt8(9);   // a slot bought: money
        p.writeUInt64(0);
        p.writeUInt32(500);
        p.writeUInt32(60);
        p.writeUInt8(10);  // a type not named: an item and a count
        p.writeUInt64(0);
        p.writeUInt32(0);
        p.writeUInt32(3);
        p.writeUInt32(30);
        s.receive(p);
    };
    log();
    const auto& rows = s.handler().getGuildBankLog(0);
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].count == 500);
    CHECK(rows[1].count == 3);
    CHECK(rows[1].secondsAgo == 30);
    CHECK(told == 0);
    wowee::game::Character self;
    self.guid = Session::kPlayerGuid;
    self.guildId = 7;
    s.handler().charactersRef().push_back(self);
    s.handler().setActiveCharacterGuid(self.guid);
    s.handler().getInventoryHandler()->openGuildBank(0xF1100000000000AAull);
    REQUIRE(s.handler().getInventoryHandler()->getGuildBankerGuid() != 0);
    log();
    CHECK(told == 1);
}

// 0x006cfef0: the two bytes set EnableVoiceChat / EnableMicrophone; voice
// switched off from on is said (0x24c), else the microphone off from on (0x24d).
TEST_CASE("parental voice controls set the voice CVars and say what they switch off (0x006cfef0)",
          "[replay][playtest]") {
    const int tag = 0;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() /
        ("wowee_voice_parental_" + std::to_string(reinterpret_cast<std::uintptr_t>(&tag)));
    std::filesystem::create_directories(root);
    wowee::core::setEnvVar("WOWEE_CONFIG_ROOT", root.string().c_str());
    {
        Session s;
        spawnPlayer(s);
        wowee::addons::setStoredCVar("EnableVoiceChat", "1");
        wowee::addons::setStoredCVar("EnableMicrophone", "1");
        const auto controls = [&](uint8_t voice, uint8_t microphone) {
            wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_VOICE_PARENTAL_CONTROLS));
            p.writeUInt8(voice);
            p.writeUInt8(microphone);
            s.receive(p);
        };
        const size_t chat = s.handler().getChatHistory().size();
        controls(1, 1);  // nothing switched off
        CHECK(s.handler().getChatHistory().size() == chat);
        controls(0, 0);  // both off: only voice is said
        CHECK(s.handler().getChatHistory().size() == chat + 1);
        CHECK(wowee::addons::storedCVarValue("EnableVoiceChat", "1") == "0");
        CHECK(wowee::addons::storedCVarValue("EnableMicrophone", "1") == "0");
        controls(0, 0);  // already off: nothing
        CHECK(s.handler().getChatHistory().size() == chat + 1);
        controls(1, 1);
        controls(1, 0);  // the microphone alone
        CHECK(s.handler().getChatHistory().size() == chat + 2);
        CHECK(wowee::addons::storedCVarValue("EnableVoiceChat", "0") == "1");
    }
    wowee::core::unsetEnvVar("WOWEE_CONFIG_ROOT");
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

// 0x0054b510: a battleground player whose name is not known yet is asked
// for, and the line said when the answer comes (0x0054a530).
TEST_CASE("a battleground joiner not met before is named when the answer comes (0x0054b510)",
          "[replay][playtest]") {
    constexpr uint64_t kJoiner = 0x0000000000000777ull;
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    const size_t chat = s.handler().getChatHistory().size();
    const size_t asked = s.sent().of(Opcode::CMSG_NAME_QUERY).size();
    wowee::network::Packet joined(wowee::game::wireOpcode(Opcode::SMSG_BATTLEGROUND_PLAYER_JOINED));
    joined.writeUInt64(kJoiner);
    s.receive(joined);
    CHECK(s.handler().getChatHistory().size() == chat);
    CHECK(s.sent().of(Opcode::CMSG_NAME_QUERY).size() == asked + 1);
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
    answer.writePackedGuid(kJoiner);
    answer.writeUInt8(0);
    answer.writeString("Midai");
    answer.writeString("");
    for (int i = 0; i < 3; ++i) answer.writeUInt8(1);
    answer.writeUInt8(0);
    s.receive(answer);
    REQUIRE(s.handler().getChatHistory().size() == chat + 1);
    CHECK(s.handler().getChatHistory().back().message.find("Midai") != std::string::npos);
    // Known now: said at once.
    s.receive(joined);
    CHECK(s.handler().getChatHistory().size() == chat + 2);
}

// 0x006e9980 before a dismiss or a seat change: the fall landed where the
// mover is (0x00988490), the pending bits, ASCENDING / DESCENDING and
// SPLINE_ELEVATION off (0xfb303fff), the turn stopped with its packet - which
// already carries none of them - then forward / back / PENDING_STOP and both
// falls off; the request's own block has none.
TEST_CASE("a vehicle request first clears the fall and the climb (0x006e9980)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    auto& m = s.handler().movementInfoRef();
    m.flags |= static_cast<uint32_t>(MovementFlags::FALLING) | static_cast<uint32_t>(MovementFlags::FALLINGFAR) |
               static_cast<uint32_t>(MovementFlags::ASCENDING) | static_cast<uint32_t>(MovementFlags::TURN_LEFT) |
               static_cast<uint32_t>(MovementFlags::FORWARD) | 0x4000u;
    s.handler().getMovementHandler()->sendDismissControlledVehicle();
    const auto flagsOf = [](wowee::network::Packet p) {
        p.readPackedGuid();
        return p.readUInt32();
    };
    REQUIRE(s.sent().of(Opcode::MSG_MOVE_STOP_TURN).size() == 1);
    const uint32_t stop = flagsOf(s.sent().of(Opcode::MSG_MOVE_STOP_TURN).at(0));
    CHECK((stop & 0x3000u) == 0);
    CHECK((stop & 0x400000u) == 0);
    CHECK((stop & 0x30u) == 0);
    REQUIRE(s.sent().of(Opcode::CMSG_DISMISS_CONTROLLED_VEHICLE).size() == 1);
    const uint32_t dismiss = flagsOf(s.sent().of(Opcode::CMSG_DISMISS_CONTROLLED_VEHICLE).at(0));
    CHECK((dismiss & (0x3000u | 0x400000u | 0x4000u | 0x31u)) == 0);
}

// 0x00633020: SMSG_SUSPEND_COMMS is acked only with a redirect connection
// waiting (+0x2e3c); this client has none, so nothing is answered.
TEST_CASE("a suspend with no redirect waiting is not acked (0x00633020)", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    wowee::network::Packet suspend(wowee::game::wireOpcode(Opcode::SMSG_SUSPEND_COMMS));
    suspend.writeUInt32(7);
    s.receive(suspend);
    CHECK(s.sent().of(Opcode::CMSG_SUSPEND_COMMS_ACK).empty());
}

// /maintank and /mainassist assign the role (0x006d7200, MSG_PARTY_ASSIGNMENT
// role, 1, guid) - they put a raid mark (star / circle) on the target before.
TEST_CASE("main tank and main assist are party assignments, not raid marks", "[replay][playtest]") {
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    constexpr uint64_t kTank = 0x0000000000000777ull;
    s.handler().setMainTank(kTank);
    s.handler().setMainAssist(kTank);
    CHECK(s.sent().of(Opcode::MSG_RAID_TARGET_UPDATE).empty());
    const auto sent = s.sent().of(Opcode::MSG_PARTY_ASSIGNMENT);
    REQUIRE(sent.size() == 2);
}

// 0x006d8870 :7077-7093: the first party list with members asks the raid
// marks already set (MSG_RAID_TARGET_UPDATE 0xff); a later list does not.
TEST_CASE("joining a party asks for the raid marks already set", "[replay][playtest]") {
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    const auto roster = [&]() {
        wowee::network::Packet group(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
        group.writeUInt8(0);
        for (int i = 0; i < 3; ++i) group.writeUInt8(0);
        group.writeUInt64(0x1234);
        group.writeUInt32(1);
        group.writeUInt32(1);
        group.writeString("Nahbert");
        group.writeUInt64(0x0000000000000778ull);
        for (int i = 0; i < 4; ++i) group.writeUInt8(i == 0 ? 1 : 0);
        group.writeUInt64(Session::kPlayerGuid);
        for (int i = 0; i < 12; ++i) group.writeUInt8(0);
        s.receive(group);
    };
    roster();
    auto asked = s.sent().of(Opcode::MSG_RAID_TARGET_UPDATE);
    REQUIRE(asked.size() == 1);
    CHECK(asked[0].readUInt8() == 0xff);
    roster();
    CHECK(s.sent().of(Opcode::MSG_RAID_TARGET_UPDATE).size() == 1);
}

// 0x006d8870 :7076-7079 -> 0x00572f90: a list without the raid flag that
// leaves no party member (or comes while a raid roster is held) clears the
// raid marks with RAID_TARGET_UPDATE and PLAYER_ROLES_ASSIGNED; a raid roster
// held also says RAID_ROSTER_UPDATE. A list with members keeps the marks.
TEST_CASE("an empty group list clears the raid marks (0x00572f90)", "[replay][playtest]") {
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    std::map<std::string, int> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        ++events[name];
    });
    uint32_t counter = 0;
    const auto list = [&](uint8_t type, bool member) {
        wowee::network::Packet group(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
        group.writeUInt8(type);
        for (int i = 0; i < 3; ++i) group.writeUInt8(0);
        group.writeUInt64(0x1234);
        group.writeUInt32(++counter);
        group.writeUInt32(member ? 1 : 0);
        if (member) {
            group.writeString("Nahbert");
            group.writeUInt64(0x0000000000000778ull);
            for (int i = 0; i < 4; ++i) group.writeUInt8(i == 0 ? 1 : 0);
        }
        group.writeUInt64(member ? Session::kPlayerGuid : 0);
        for (int i = 0; i < 12; ++i) group.writeUInt8(0);
        s.receive(group);
    };
    constexpr uint64_t kMob = 0xF130000000000999ull;
    s.handler().setRaidMark(kMob, 7);
    REQUIRE(s.handler().getRaidMarkGuid(7) == kMob);
    events.clear();
    list(0, true);
    CHECK(s.handler().getRaidMarkGuid(7) == kMob);
    CHECK(events["RAID_TARGET_UPDATE"] == 0);
    CHECK(events["PLAYER_ROLES_ASSIGNED"] == 0);   // own roles unchanged (0x00bd198a)
    events.clear();
    list(0x10, false);
    CHECK(s.handler().getRaidMarkGuid(7) == 0);
    CHECK(events["RAID_TARGET_UPDATE"] == 1);
    CHECK(events["PLAYER_ROLES_ASSIGNED"] == 1);
    CHECK(events["RAID_ROSTER_UPDATE"] == 0);
    list(2, true);
    events.clear();
    list(0x10, false);
    CHECK(events["RAID_ROSTER_UPDATE"] == 1);
    CHECK(events["RAID_TARGET_UPDATE"] == 1);
    CHECK(events["PLAYER_ROLES_ASSIGNED"] == 1);
    s.handler().setAddonEventCallback({});
}

// V827 (a): leaving a party - SMSG_GROUP_DESTROYED (0x006cbe40 ->
// 0x0052d6e0(1), which QUEUES PARTY_MEMBERS_CHANGED and PLAYER_ROLES_ASSIGNED)
// and the realm's empty list in the same frame (0x00572f90 raises
// RAID_TARGET_UPDATE and PLAYER_ROLES_ASSIGNED at once): the queued two come
// at the frame's end, after them.
TEST_CASE("a party left says the raid mark events before the queued party events (0x0052d6e0)", "[replay][playtest]") {
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    std::vector<std::string> seq;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        if (name == "RAID_TARGET_UPDATE" || name == "PLAYER_ROLES_ASSIGNED" || name == "PARTY_MEMBERS_CHANGED")
            seq.push_back(name);
    });
    uint32_t counter = 0;
    const auto list = [&](uint8_t type, bool member) {
        wowee::network::Packet group(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
        group.writeUInt8(type);
        for (int i = 0; i < 3; ++i) group.writeUInt8(0);
        group.writeUInt64(0x1234);
        group.writeUInt32(++counter);
        group.writeUInt32(member ? 1 : 0);
        if (member) {
            group.writeString("Nahbert");
            group.writeUInt64(0x0000000000000778ull);
            for (int i = 0; i < 4; ++i) group.writeUInt8(i == 0 ? 1 : 0);
        }
        group.writeUInt64(member ? Session::kPlayerGuid : 0);
        for (int i = 0; i < 12; ++i) group.writeUInt8(0);
        return group;
    };
    // Both packets in one frame, as the realm sends them.
    const auto leave = [&]() {
        wowee::network::Packet destroyed(wowee::game::wireOpcode(Opcode::SMSG_GROUP_DESTROYED));
        wowee::game::GameHandlerTestAccess::queue(s.handler(), destroyed);
        wowee::game::GameHandlerTestAccess::queue(s.handler(), list(0x10, false));
        wowee::game::GameHandlerTestAccess::frame(s.handler());
    };
    s.receive(list(0, true));
    s.handler().setRaidMark(0xF130000000000999ull, 7);
    seq.clear();
    leave();
    const std::vector<std::string> want = {"RAID_TARGET_UPDATE", "PLAYER_ROLES_ASSIGNED", "PARTY_MEMBERS_CHANGED",
                                           "PLAYER_ROLES_ASSIGNED"};
    CHECK(seq == want);
    // A raid left the same way: one RAID_ROSTER_UPDATE, 0x00572f90's (the
    // emptier raises none; y7 saw two).
    s.receive(list(2, true));
    int roster = 0;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        if (name == "RAID_ROSTER_UPDATE") ++roster;
    });
    leave();
    CHECK(roster == 1);
    s.handler().setAddonEventCallback({});
}

// READY_CHECK_FINISHED: the server's MSG_RAID_READY_CHECK_FINISHED says it
// with 0 (0x00572560); a group list says it with 1 when no raid roster is
// held, the player has no party slot or the leader changed (0x00574880).
TEST_CASE("READY_CHECK_FINISHED from the server says 0, from a group list 1 (0x00574880)", "[replay][playtest]") {
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    std::vector<std::string> finished;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "READY_CHECK_FINISHED") finished.push_back(args.empty() ? std::string("-") : args[0]);
    });
    uint32_t counter = 0;
    const auto list = [&](uint8_t type, bool member) {
        wowee::network::Packet group(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
        group.writeUInt8(type);
        for (int i = 0; i < 3; ++i) group.writeUInt8(0);
        group.writeUInt64(0x1234);
        group.writeUInt32(++counter);
        group.writeUInt32(member ? 1 : 0);
        if (member) {
            group.writeString("Nahbert");
            group.writeUInt64(0x0000000000000778ull);
            for (int i = 0; i < 4; ++i) group.writeUInt8(i == 0 ? 1 : 0);
        }
        group.writeUInt64(member ? Session::kPlayerGuid : 0);
        for (int i = 0; i < 12; ++i) group.writeUInt8(0);
        s.receive(group);
    };
    list(0, true);
    REQUIRE(finished.size() == 1);
    CHECK(finished[0] == "1");
    finished.clear();
    wowee::network::Packet start(wowee::game::wireOpcode(Opcode::MSG_RAID_READY_CHECK));
    start.writeUInt64(0x0000000000000778ull);
    s.receive(start);
    wowee::network::Packet done(wowee::game::wireOpcode(Opcode::MSG_RAID_READY_CHECK_FINISHED));
    s.receive(done);
    REQUIRE(finished.size() == 1);
    CHECK(finished[0] == "0");
    finished.clear();
    list(2, true);
    list(2, true);
    CHECK(finished.empty());
    list(0x10, false);
    REQUIRE(finished.size() == 1);
    CHECK(finished[0] == "1");
    s.handler().setAddonEventCallback({});
}

// 0x00574880's other branch: a raid list (same leader) that takes members
// away ends a running check when no online member is left waiting - the
// initiator's summary and MSG_RAID_READY_CHECK_FINISHED follow (0x00573390).
TEST_CASE("a raid list that drops the last waiting member ends the ready check (0x00574880)", "[replay][playtest]") {
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    uint32_t counter = 0;
    const auto list = [&](const std::vector<uint64_t>& members) {
        wowee::network::Packet group(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
        group.writeUInt8(2);
        for (int i = 0; i < 3; ++i) group.writeUInt8(0);
        group.writeUInt64(0x1234);
        group.writeUInt32(++counter);
        group.writeUInt32(static_cast<uint32_t>(members.size()));
        for (const uint64_t guid : members) {
            group.writeString(guid == 0x778 ? "Nahbert" : (guid == 0x779 ? "Fernbert" : "Mittbert"));
            group.writeUInt64(guid);
            group.writeUInt8(1);  // online
            group.writeUInt8(0);
            group.writeUInt8(0);
            group.writeUInt8(0);
        }
        group.writeUInt64(Session::kPlayerGuid);
        for (int i = 0; i < 12; ++i) group.writeUInt8(0);
        s.receive(group);
    };
    list({0x778, 0x779, 0x77a});
    wowee::network::Packet start(wowee::game::wireOpcode(Opcode::MSG_RAID_READY_CHECK));
    start.writeUInt64(Session::kPlayerGuid);
    s.receive(start);
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::MSG_RAID_READY_CHECK_CONFIRM));
    answer.writeUInt64(0x778);
    answer.writeUInt8(1);
    s.receive(answer);
    // 0x77a leaves while 0x779 still waits: the check runs on.
    list({0x778, 0x779});
    s.handler().update(0.016f);
    CHECK(s.handler().getReadyCheckSecondsLeft() > 0);
    CHECK(s.sent().of(Opcode::MSG_RAID_READY_CHECK_FINISHED).empty());
    // The last waiting member leaves: it ends at once.
    list({0x778});
    s.handler().update(0.016f);
    CHECK(s.handler().getReadyCheckSecondsLeft() == 0);
    CHECK(s.sent().of(Opcode::MSG_RAID_READY_CHECK_FINISHED).size() == 1);
}

// 0x00572e40 (from 0x00528010): a raid roster taken before the player's own
// object came has the player's row empty; the world entry fills it and says
// RAID_ROSTER_UPDATE. A roster taken with the player there says nothing more
// at the next entry.
TEST_CASE("a raid roster taken before the player says RAID_ROSTER_UPDATE at the world entry (0x00572e40)", "[replay][playtest]") {
    Session s;
    int roster = 0;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        if (name == "RAID_ROSTER_UPDATE") ++roster;
    });
    uint32_t counter = 0;
    const auto list = [&]() {
        wowee::network::Packet group(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
        group.writeUInt8(2);
        for (int i = 0; i < 3; ++i) group.writeUInt8(0);
        group.writeUInt64(0x1234);
        group.writeUInt32(++counter);
        group.writeUInt32(1);
        group.writeString("Nahbert");
        group.writeUInt64(0x778);
        for (int i = 0; i < 4; ++i) group.writeUInt8(i == 0 ? 1 : 0);
        group.writeUInt64(0x778);
        for (int i = 0; i < 12; ++i) group.writeUInt8(0);
        s.receive(group);
    };
    list();
    CHECK(roster == 1);
    // WoWee's own replay of the group events for an interface loaded after
    // the list (replayGroupEventsForInterface) is not counted.
    s.handler().setInterfaceLoaded(true);
    roster = 0;
    spawnPlayer(s);
    CHECK(roster == 1);
    // The next entry finds the row filled.
    wowee::network::Packet world(wowee::game::wireOpcode(Opcode::SMSG_NEW_WORLD));
    world.writeUInt32(571);
    world.writeFloat(5804.0f);
    world.writeFloat(624.0f);
    world.writeFloat(647.8f);
    world.writeFloat(1.6f);
    s.handler().setWorldEntryCallback([](uint32_t, float, float, float, bool) {});
    s.receive(world);
    spawnPlayer(s);
    CHECK(roster == 1);
    s.handler().setWorldEntryCallback({});
    s.handler().setAddonEventCallback({});
}

// T566: an item answered in one run is known in the next at once, nothing
// asked (12340's itemcache.wdb, 0x0067cdd0 / 0x0066a980); a not-found answer
// drops it from the file (0x0067cbd0), and a new cache version from the realm
// empties it (0x0066fa90).
TEST_CASE("an item answered in an earlier run is known at once (T566)", "[replay][playtest]") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "wowee_test_wdb_replay";
    std::error_code ec;
    fs::remove_all(dir, ec);
    constexpr uint32_t kStone = 6948;
    {
        Session s;
        s.setConnected(true);
        spawnPlayer(s);
        s.handler().setWdbFolder(dir.string());
        wowee::network::Packet info(wowee::game::wireOpcode(Opcode::SMSG_ITEM_QUERY_SINGLE_RESPONSE));
        info.writeUInt32(kStone);
        for (int i = 0; i < 3; ++i) info.writeUInt32(0);
        info.writeString("Ruhestein");
        for (int i = 0; i < 3; ++i) info.writeString("");
        for (int i = 0; i < 160; ++i) info.writeUInt32(0);
        s.receive(info);
        // Leaving writes it (the destructor's disconnect would as well).
        s.handler().saveWdbCaches();
    }
    REQUIRE(fs::exists(dir / "enUS" / "itemcache.wdb"));
    {
        Session s;
        s.setConnected(true);
        spawnPlayer(s);
        s.handler().setWdbFolder(dir.string());
        CHECK(s.handler().getItemInfo(kStone) == nullptr);
        s.handler().loadItemWdb();
        const auto* info = s.handler().getItemInfo(kStone);
        REQUIRE(info != nullptr);
        CHECK(info->name == "Ruhestein");
        const size_t asked = s.sent().of(Opcode::CMSG_ITEM_QUERY_SINGLE).size();
        s.handler().ensureItemInfo(kStone);
        CHECK(s.sent().of(Opcode::CMSG_ITEM_QUERY_SINGLE).size() == asked);
        // The realm's version: the same one keeps it, a new one empties it.
        wowee::network::Packet version(wowee::game::wireOpcode(Opcode::SMSG_CLIENTCACHE_VERSION));
        version.writeUInt32(0);
        s.receive(version);
        CHECK(s.handler().getItemInfo(kStone) != nullptr);
        // Not found any more: gone from the file.
        wowee::network::Packet gone(wowee::game::wireOpcode(Opcode::SMSG_ITEM_QUERY_SINGLE_RESPONSE));
        gone.writeUInt32(kStone | 0x80000000u);
        s.receive(gone);
        CHECK(s.handler().getItemInfo(kStone) == nullptr);
        s.handler().saveWdbCaches();
    }
    {
        Session s;
        s.setConnected(true);
        spawnPlayer(s);
        s.handler().setWdbFolder(dir.string());
        s.handler().loadItemWdb();
        CHECK(s.handler().getItemInfo(kStone) == nullptr);
    }
    fs::remove_all(dir, ec);
}

namespace {

// The answers as the realm writes them, for the WDB caches below.
wowee::network::Packet wdbCreatureAnswer(uint32_t entry, const char* name) {
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CREATURE_QUERY_RESPONSE));
    p.writeUInt32(entry);
    p.writeString(name);
    for (int i = 0; i < 5; ++i) p.writeString("");
    for (uint32_t v : {0u, 5u, 0u, 1u}) p.writeUInt32(v);
    for (uint32_t v : {0u, 0u, 5988u, 0u, 0u, 0u}) p.writeUInt32(v);
    p.writeFloat(1.0f);
    p.writeFloat(1.0f);
    p.writeUInt8(0);
    for (int i = 0; i < 7; ++i) p.writeUInt32(0);
    return p;
}

wowee::network::Packet wdbGameObjectAnswer(uint32_t entry, const char* name) {
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_GAMEOBJECT_QUERY_RESPONSE));
    p.writeUInt32(entry);
    p.writeUInt32(9);      // GAMEOBJECT_TYPE_TEXT
    p.writeUInt32(2059);   // display
    p.writeString(name);
    for (int i = 0; i < 6; ++i) p.writeString("");
    for (int i = 0; i < 24; ++i) p.writeUInt32(i == 0 ? 15u : 0u);
    p.writeFloat(1.0f);
    for (int i = 0; i < 6; ++i) p.writeUInt32(0);
    return p;
}

wowee::network::Packet wdbQuestAnswer(uint32_t questId, const char* title) {
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUEST_QUERY_RESPONSE));
    for (int i = 0; i < 65; ++i) p.writeUInt32(i == 0 ? questId : i == 1 ? 2u : i == 2 ? 10u : 0u);
    p.writeString(title);
    p.writeString("Ziele.");
    p.writeString("Beschreibung.");
    p.writeString("");
    p.writeString("");
    for (int i = 0; i < 16 + 12; ++i) p.writeUInt32(0);
    for (int i = 0; i < 4; ++i) p.writeString("");
    return p;
}

wowee::network::Packet wdbNpcTextAnswer(uint32_t textId, const char* text) {
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_NPC_TEXT_UPDATE));
    p.writeUInt32(textId);
    for (int i = 0; i < 8; ++i) {
        p.writeFloat(i == 0 ? 1.0f : 0.0f);
        p.writeString(i == 0 ? text : "");
        p.writeString("");
        p.writeUInt32(0);
        for (int e = 0; e < 6; ++e) p.writeUInt32(0);
    }
    return p;
}

wowee::network::Packet wdbPageAnswer(uint32_t pageId, const char* text, uint32_t next) {
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PAGE_TEXT_QUERY_RESPONSE));
    p.writeUInt32(pageId);
    p.writeString(text);
    p.writeUInt32(next);
    return p;
}

}  // namespace

// The other WDB caches (0x0067ba40 creature, 0x0067c0e0 game object,
// 0x0067e0e0 quest, 0x0067d470 npc text, 0x0067e740 page text): an answer kept
// in one run answers the query in the next without asking the realm, handled
// as the realm's answer would be; a not-found answer drops the kept record.
TEST_CASE("creature, object, quest, npc and page answers are kept between runs", "[replay][playtest]") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "wowee_test_wdb_replay_kinds";
    std::error_code ec;
    fs::remove_all(dir, ec);
    constexpr uint32_t kCreature = 2748, kObject = 175730, kQuest = 700, kText = 50, kPage = 15;
    constexpr uint64_t kSomeGuid = 0xF130000ABC000001ull;
    {
        Session s;
        s.setConnected(true);
        spawnPlayer(s);
        s.handler().setWdbFolder(dir.string());
        s.receive(wdbCreatureAnswer(kCreature, "Archaedas"));
        s.receive(wdbGameObjectAnswer(kObject, "Schild"));
        s.receive(wdbQuestAnswer(kQuest, "Die Probe"));
        s.receive(wdbNpcTextAnswer(kText, "Seid gegruesst."));
        s.receive(wdbPageAnswer(kPage, "Seite eins", 0));
        s.handler().saveWdbCaches();
    }
    for (const char* name : {"creaturecache.wdb", "gameobjectcache.wdb", "questcache.wdb", "npccache.wdb",
                             "pagetextcache.wdb"}) {
        INFO(name);
        CHECK(fs::exists(dir / "enUS" / name));
    }
    {
        Session s;
        s.setConnected(true);
        spawnPlayer(s);
        s.handler().setWdbFolder(dir.string());
        std::vector<std::string> events;
        s.handler().setAddonEventCallback(
            [&](const std::string& name, const std::vector<std::string>&) { events.push_back(name); });

        s.handler().queryCreatureInfo(kCreature, kSomeGuid);
        s.handler().queryGameObjectInfo(kObject, kSomeGuid);
        CHECK(s.handler().requestQuestQuery(kQuest));
        s.handler().openBook(kPage, 0);
        CHECK(s.handler().answerFromWdb(wowee::game::WdbKind::NpcText, kText));
        // Answered on the next update, nothing asked.
        CHECK(s.handler().getCachedCreatureName(kCreature).empty());
        s.handler().answerKeptQueries();
        CHECK(s.sent().of(Opcode::CMSG_CREATURE_QUERY).empty());
        CHECK(s.sent().of(Opcode::CMSG_GAMEOBJECT_QUERY).empty());
        CHECK(s.sent().of(Opcode::CMSG_QUEST_QUERY).empty());
        CHECK(s.sent().of(Opcode::CMSG_PAGE_TEXT_QUERY).empty());
        CHECK(s.handler().getCachedCreatureName(kCreature) == "Archaedas");
        const auto* object = s.handler().getCachedGameObjectInfo(kObject);
        REQUIRE(object != nullptr);
        CHECK(object->name == "Schild");
        CHECK(object->data[0] == 15u);
        const auto* quest = s.handler().questCacheRecord(kQuest);
        REQUIRE(quest != nullptr);
        CHECK(quest->title == "Die Probe");
        // The one spoken to is there: 0x0058ac30 shows nothing for an absent object.
        s.receive(UpdateObject().create(kSomeGuid, wowee::game::ObjectType::UNIT,
                                        {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}}, false));
        wowee::network::Packet gossip(wowee::game::wireOpcode(Opcode::SMSG_GOSSIP_MESSAGE));
        gossip.writeUInt64(kSomeGuid);
        for (uint32_t v : {0u, kText, 0u, 0u}) gossip.writeUInt32(v);
        s.receive(gossip);
        CHECK(s.handler().gossipText() == "Seid gegruesst.");
        CHECK(std::find(events.begin(), events.end(), "ITEM_TEXT_READY") != events.end());

        // Ones not kept are asked for.
        s.handler().queryCreatureInfo(kCreature + 1, kSomeGuid);
        CHECK(s.sent().of(Opcode::CMSG_CREATURE_QUERY).size() == 1);
        CHECK_FALSE(s.handler().answerFromWdb(wowee::game::WdbKind::Quest, kQuest + 1));

        // The realm has the creature no more: its record goes.
        wowee::network::Packet gone(wowee::game::wireOpcode(Opcode::SMSG_CREATURE_QUERY_RESPONSE));
        gone.writeUInt32(kCreature | 0x80000000u);
        s.receive(gone);
        s.handler().saveWdbCaches();
        s.handler().setAddonEventCallback({});
    }
    {
        Session s;
        s.setConnected(true);
        spawnPlayer(s);
        s.handler().setWdbFolder(dir.string());
        CHECK_FALSE(s.handler().answerFromWdb(wowee::game::WdbKind::Creature, kCreature));
        CHECK(s.handler().answerFromWdb(wowee::game::WdbKind::GameObject, kObject));
        // A new cache version from the realm empties every one of them.
        wowee::network::Packet version(wowee::game::wireOpcode(Opcode::SMSG_CLIENTCACHE_VERSION));
        version.writeUInt32(3);
        s.receive(version);
        CHECK_FALSE(s.handler().answerFromWdb(wowee::game::WdbKind::GameObject, kObject));
        CHECK_FALSE(s.handler().answerFromWdb(wowee::game::WdbKind::Quest, kQuest));
        s.handler().answerKeptQueries();
        CHECK(s.handler().getCachedGameObjectInfo(kObject) == nullptr);
    }
    fs::remove_all(dir, ec);
}

// The item-name cache the tooltip's set block reads (0x0067c3e0, answers
// 0x0067c570, itemnamecache.wdb 0x0067c740): asked once with the id and a
// guid of none, the answer kept apart from the item cache and for the next
// run, a not-found answer drops it.
TEST_CASE("item names for set pieces are asked once and kept between runs", "[replay][playtest]") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "wowee_test_wdb_item_names";
    std::error_code ec;
    fs::remove_all(dir, ec);
    constexpr uint32_t kHalo = 16921, kRobe = 16923;
    const auto nameAnswer = [](uint32_t id, const char* name, uint32_t invType) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ITEM_NAME_QUERY_RESPONSE));
        p.writeUInt32(id);
        p.writeString(name);
        p.writeUInt32(invType);
        return p;
    };
    {
        Session s;
        s.setConnected(true);
        spawnPlayer(s);
        s.handler().setWdbFolder(dir.string());
        std::vector<std::string> events;
        s.handler().setAddonEventCallback(
            [&](const std::string& name, const std::vector<std::string>& args) {
                if (name == "WOWEE_ITEM_NAME_RECEIVED") events.push_back(args.empty() ? "" : args[0]);
            });
        CHECK(s.handler().getItemNameRecord(kHalo) == nullptr);
        s.handler().queryItemName(kHalo);
        s.handler().queryItemName(kHalo);
        const auto asked = s.sent().of(Opcode::CMSG_ITEM_NAME_QUERY);
        REQUIRE(asked.size() == 1);
        wowee::network::Packet query = asked.front();
        CHECK(query.getSize() == 12u);
        CHECK(query.readUInt32() == kHalo);
        CHECK(query.readUInt64() == 0u);
        CHECK(s.sent().of(Opcode::CMSG_ITEM_QUERY_SINGLE).empty());

        s.receive(nameAnswer(kHalo, "Heiligenschein der Erhabenheit", 1));
        s.receive(nameAnswer(kRobe, "Robe der Erhabenheit", 20));
        CHECK(events == std::vector<std::string>{"16921", "16923"});
        const auto* halo = s.handler().getItemNameRecord(kHalo);
        REQUIRE(halo != nullptr);
        CHECK(halo->name == "Heiligenschein der Erhabenheit");
        CHECK(halo->inventoryType == 1u);
        // Not an item cache answer.
        CHECK(s.handler().getItemInfo(kHalo) == nullptr);
        // Known now: not asked again.
        s.handler().queryItemName(kHalo);
        CHECK(s.sent().of(Opcode::CMSG_ITEM_NAME_QUERY).size() == 1);
        s.handler().saveWdbCaches();
        s.handler().setAddonEventCallback({});
    }
    CHECK(fs::exists(dir / "enUS" / "itemnamecache.wdb"));
    {
        Session s;
        s.setConnected(true);
        spawnPlayer(s);
        s.handler().setWdbFolder(dir.string());
        const auto* robe = s.handler().getItemNameRecord(kRobe);
        REQUIRE(robe != nullptr);
        CHECK(robe->name == "Robe der Erhabenheit");
        CHECK(robe->inventoryType == 20u);
        s.handler().queryItemName(kRobe);
        CHECK(s.sent().of(Opcode::CMSG_ITEM_NAME_QUERY).empty());
        // The realm has it no more: the record goes, here and in the file.
        wowee::network::Packet gone(wowee::game::wireOpcode(Opcode::SMSG_ITEM_NAME_QUERY_RESPONSE));
        gone.writeUInt32(kRobe | 0x80000000u);
        s.receive(gone);
        CHECK(s.handler().getItemNameRecord(kRobe) == nullptr);
        s.handler().saveWdbCaches();
    }
    {
        Session s;
        s.setConnected(true);
        spawnPlayer(s);
        s.handler().setWdbFolder(dir.string());
        CHECK(s.handler().getItemNameRecord(kRobe) == nullptr);
        CHECK(s.handler().getItemNameRecord(kHalo) != nullptr);
    }
    fs::remove_all(dir, ec);
}

// The original client's own files, answered through the handler record for
// record: every creature, object and quest the deDE copy holds comes out as
// the answer it was. Only where the folder is named
// (WOWEE_ORIGINAL_WDB=<...>\Cache\WDB\deDE).
TEST_CASE("the original client's creature, object and quest caches answer through the handler",
          "[replay][playtest]") {
    const char* original = std::getenv("WOWEE_ORIGINAL_WDB");
    if (!original || !*original) SKIP("WOWEE_ORIGINAL_WDB not set");
    namespace fs = std::filesystem;
    using wowee::game::WdbCache;
    using wowee::game::WdbKind;
    const fs::path dir = fs::temp_directory_path() / "wowee_test_wdb_original";
    std::error_code ec;
    fs::remove_all(dir, ec);
    // Written again under this session's locale, records unchanged.
    std::map<WdbKind, std::vector<uint32_t>> ids;
    for (WdbKind kind : {WdbKind::Creature, WdbKind::GameObject, WdbKind::Quest}) {
        WdbCache cache = WdbCache::forKind(kind);
        REQUIRE(cache.load((fs::path(original) / WdbCache::fileName(kind)).string(), 12340,
                           WdbCache::localeConstant("deDE")) == WdbCache::LoadResult::Loaded);
        for (const auto& [id, payload] : cache.records()) ids[kind].push_back(id);
        REQUIRE(cache.save((dir / "enUS" / WdbCache::fileName(kind)).string(), 12340,
                           WdbCache::localeConstant("enUS")));
    }
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    s.handler().setWdbFolder(dir.string());
    size_t answered = 0;
    for (uint32_t id : ids[WdbKind::Creature]) {
        s.handler().queryCreatureInfo(id, 0);
        s.handler().answerKeptQueries();
        INFO("creature " << id);
        CHECK_FALSE(s.handler().getCachedCreatureName(id).empty());
        ++answered;
    }
    for (uint32_t id : ids[WdbKind::GameObject]) {
        s.handler().queryGameObjectInfo(id, 0);
        s.handler().answerKeptQueries();
        INFO("object " << id);
        // A nameless object (a spell focus, a destructible) is no record of
        // WoWee's in-memory cache, from the server as from the file - but its
        // kept record stays and answers again.
        if (s.handler().getCachedGameObjectInfo(id) == nullptr) {
            CHECK(s.handler().answerFromWdb(wowee::game::WdbKind::GameObject, id));
            s.handler().answerKeptQueries();
        }
        ++answered;
    }
    for (uint32_t id : ids[WdbKind::Quest]) {
        s.handler().requestQuestQuery(id);
        s.handler().answerKeptQueries();
        INFO("quest " << id);
        const auto* quest = s.handler().questCacheRecord(id);
        REQUIRE(quest != nullptr);
        CHECK_FALSE(quest->title.empty());
        ++answered;
    }
    CHECK(s.sent().of(Opcode::CMSG_CREATURE_QUERY).empty());
    CHECK(s.sent().of(Opcode::CMSG_GAMEOBJECT_QUERY).empty());
    CHECK(s.sent().of(Opcode::CMSG_QUEST_QUERY).empty());
    CHECK(answered > 0);
    fs::remove_all(dir, ec);
}

// 0x0058ac30: the gossip text is written once, as the window is shown, into a
// buffer nothing empties (0x00c00ef0, which GetGossipText 0x0058a900 reads);
// a text with no option to show is "Missing gossip text!" and 0x0058a550(0) -
// the gossip let go (GOSSIP_CLOSED), never shown.
TEST_CASE("the gossip text outlives its window, and a missing one shows none", "[replay][playtest]") {
    Session s;
    spawnPlayer(s);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback(
        [&](const std::string& name, const std::vector<std::string>&) { events.push_back(name); });
    const auto count = [&](const char* name) { return std::count(events.begin(), events.end(), name); };
    constexpr uint32_t kText = 4711, kEmpty = 4712;
    s.receive(wdbNpcTextAnswer(kText, "Seid gegruesst."));
    s.receive(wdbNpcTextAnswer(kEmpty, ""));
    const auto gossipWith = [](uint32_t textId) {
        wowee::network::Packet gossip(wowee::game::wireOpcode(Opcode::SMSG_GOSSIP_MESSAGE));
        gossip.writeUInt64(kGiver);
        for (uint32_t v : {0u, textId, 0u, 0u}) gossip.writeUInt32(v);
        return gossip;
    };

    // The giver absent: 0x0058ac30 returns before choosing a text - no
    // GOSSIP_SHOW, nothing written, the gossip not let go either.
    s.receive(gossipWith(kText));
    CHECK(count("GOSSIP_SHOW") == 0);
    CHECK(count("GOSSIP_CLOSED") == 0);
    CHECK(s.handler().gossipText().empty());
    s.handler().closeGossip();
    events.clear();

    s.receive(UpdateObject().create(kGiver, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}}, false));
    s.receive(gossipWith(kText));
    CHECK(count("GOSSIP_SHOW") == 1);
    CHECK(s.handler().gossipText() == "Seid gegruesst.");
    s.handler().closeGossip();
    CHECK(count("GOSSIP_CLOSED") == 1);
    CHECK(s.handler().gossipText() == "Seid gegruesst.");

    events.clear();
    s.receive(gossipWith(kEmpty));
    CHECK(count("GOSSIP_SHOW") == 0);
    CHECK(count("GOSSIP_CLOSED") == 1);
    CHECK_FALSE(s.handler().isGossipWindowOpen());
    // The buffer keeps the last text written.
    CHECK(s.handler().gossipText() == "Seid gegruesst.");
    s.handler().setAddonEventCallback({});
}

// T680: a vehicle passenger's movement carries its vehicle (0x00987140 writes
// the transport block whenever the unit's CMovement has one) - the seat a
// player controls that itself rides the Salvaged Demolisher, and the player
// sitting in that seat, however the player came to it.
TEST_CASE("a passenger's movement says its vehicle (T680)", "[replay][playtest]") {
    constexpr uint64_t kDemolisher = 0xD1ull, kSeat = 0xD2ull;
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    for (uint64_t g : {kDemolisher, kSeat})
        s.receive(replay::UpdateObject().create(g, wowee::game::ObjectType::UNIT, {{UF::UNIT_FIELD_HEALTH, 100}}));
    auto& gh = s.handler();
    for (uint64_t g : {kDemolisher, kSeat}) {
        const auto unit = gh.getEntityManager().getEntity(g);
        REQUIRE(unit);
        unit->setPosition(-603.0f, -35.0f, 409.8f, 1.0f);
    }
    auto& roster = gh.vehicleRoster();
    roster.setTransport(kSeat, kDemolisher, 1, 0.25f);
    roster.setTransport(Session::kPlayerGuid, kSeat, 0, 0.0f);
    struct Block {
        uint64_t mover = 0;
        uint32_t flags = 0;
        uint64_t transport = 0;
        float o = 0.0f;
        int seat = -1;
    };
    const auto read = [](wowee::network::Packet p) {
        Block b;
        b.mover = p.readPackedGuid();
        b.flags = p.readUInt32();
        p.readUInt16();
        p.readUInt32();
        for (int i = 0; i < 4; ++i) p.readFloat();
        if (b.flags & 0x200u) {
            b.transport = p.readPackedGuid();
            for (int i = 0; i < 3; ++i) p.readFloat();
            b.o = p.readFloat();
            p.readUInt32();
            b.seat = p.readUInt8();
        }
        return b;
    };
    // The seat is what the player sees from and controls (0x0072cca0).
    s.receive(replay::UpdateObject().values(Session::kPlayerGuid,
                                            {{UF::PLAYER_FARSIGHT, static_cast<uint32_t>(kSeat)}}));
    wowee::network::Packet control(wowee::game::wireOpcode(Opcode::SMSG_CLIENT_CONTROL_UPDATE));
    control.writePackedGuid(kSeat);
    control.writeUInt8(1);
    s.receive(control);
    REQUIRE(gh.activeMover() == kSeat);
    // The player lets go of moving itself, in its seat.
    const auto notActive = s.sent().of(Opcode::CMSG_MOVE_NOT_ACTIVE_MOVER);
    REQUIRE(notActive.size() == 1);
    const Block player = read(notActive[0]);
    CHECK(player.mover == Session::kPlayerGuid);
    CHECK((player.flags & 0x200u) != 0);
    CHECK(player.transport == kSeat);
    CHECK(player.seat == 0);
    // The seat turns: its vehicle is the demolisher, its seat 1.
    gh.sendMovement(Opcode::MSG_MOVE_SET_FACING);
    const auto facing = s.sent().of(Opcode::MSG_MOVE_SET_FACING);
    REQUIRE(facing.size() == 1);
    const Block seat = read(facing[0]);
    CHECK(seat.mover == kSeat);
    CHECK((seat.flags & 0x200u) != 0);
    CHECK(seat.transport == kDemolisher);
    CHECK(seat.seat == 1);
    CHECK(seat.o == Catch::Approx(0.25f));
    // Off the vehicle, no block.
    roster.leave(kSeat);
    gh.sendMovement(Opcode::MSG_MOVE_SET_FACING);
    const auto after = s.sent().of(Opcode::MSG_MOVE_SET_FACING);
    REQUIRE(after.size() == 2);
    CHECK((read(after[1]).flags & 0x200u) == 0);
}

// T682: the mover a player controls in a vehicle's seat - the mechanic seat
// in the Salvaged Demolisher's seat 1 - is where its vehicle has it
// (0x004f4460), not where control was given; its movement says so, and the
// player in it is there when it gets off.
TEST_CASE("a seat the player controls goes with its vehicle (T682)", "[replay][playtest]") {
    constexpr uint64_t kDemolisher = 0xD1ull, kSeat = 0xD2ull;
    Session s;
    s.setConnected(true);
    spawnPlayer(s);
    for (uint64_t g : {kDemolisher, kSeat})
        s.receive(replay::UpdateObject().create(g, wowee::game::ObjectType::UNIT, {{UF::UNIT_FIELD_HEALTH, 100}}));
    auto& gh = s.handler();
    const auto demolisher = gh.getEntityManager().getEntity(kDemolisher);
    const auto seatUnit = gh.getEntityManager().getEntity(kSeat);
    REQUIRE(demolisher);
    REQUIRE(seatUnit);
    demolisher->setPosition(-603.0f, -35.0f, 409.8f, 1.0f);
    seatUnit->setPosition(-603.0f, -35.0f, 409.8f, 1.0f);
    auto& roster = gh.vehicleRoster();
    roster.setTransport(kSeat, kDemolisher, 1, 0.0f);
    roster.setTransport(Session::kPlayerGuid, kSeat, 0, 0.0f);
    auto* mh = gh.getMovementHandler();
    REQUIRE(mh);
    mh->noteSeatOffset(Session::kPlayerGuid, kSeat, glm::vec3(0.0f));
    s.receive(replay::UpdateObject().values(Session::kPlayerGuid,
                                            {{UF::PLAYER_FARSIGHT, static_cast<uint32_t>(kSeat)}}));
    wowee::network::Packet control(wowee::game::wireOpcode(Opcode::SMSG_CLIENT_CONTROL_UPDATE));
    control.writePackedGuid(kSeat);
    control.writeUInt8(1);
    s.receive(control);
    REQUIRE(gh.activeMover() == kSeat);
    // The other player drives the demolisher 60 yards on.
    demolisher->setPosition(-543.0f, -35.0f, 409.8f, 1.0f);
    mh->updateAttachedTransportChildren(0.016f);
    // The camera still has the seat where control was given.
    gh.setPosition(-603.0f, -35.0f, 409.8f);
    CHECK(seatUnit->getX() == Catch::Approx(-543.0f));
    CHECK(gh.getMovementInfo().x == Catch::Approx(-543.0f));
    // Its movement says where it is.
    gh.sendMovement(Opcode::MSG_MOVE_SET_FACING);
    const auto facing = s.sent().of(Opcode::MSG_MOVE_SET_FACING);
    REQUIRE(facing.size() == 1);
    auto p = facing[0];
    p.readPackedGuid();
    p.readUInt32();
    p.readUInt16();
    p.readUInt32();
    glm::vec3 wire;
    wire.x = p.readFloat();
    wire.y = p.readFloat();
    wire.z = p.readFloat();
    const glm::vec3 there = wowee::core::coords::canonicalToServer(glm::vec3(-543.0f, -35.0f, 409.8f));
    CHECK(wire.x == Catch::Approx(there.x));
    CHECK(wire.y == Catch::Approx(there.y));
    // The player rides there, and is there as it gets its own control back.
    mh->updateAttachedTransportChildren(0.016f);
    s.receive(replay::UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FARSIGHT, 0u}}));
    wowee::network::Packet back(wowee::game::wireOpcode(Opcode::SMSG_CLIENT_CONTROL_UPDATE));
    back.writePackedGuid(Session::kPlayerGuid);
    back.writeUInt8(1);
    s.receive(back);
    REQUIRE(gh.activeMover() == Session::kPlayerGuid);
    CHECK(gh.getMovementInfo().x == Catch::Approx(-543.0f));
}
