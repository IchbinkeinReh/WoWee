#include <catch_amalgamated.hpp>

#include "game/game_object_use.hpp"
#include "test_support.hpp"

#include <vector>

using namespace wowee::game::go_use;

// the client's use of an object: the client's handler.

namespace {

// A herb's lock: LockType 2 (herbalism), skill 70, action 0.
LockRow herb(uint32_t skill) {
    LockRow r;
    r.type[0] = 2;
    r.index[0] = 2;
    r.skill[0] = skill;
    return r;
}

// Herb Gathering: OPEN_LOCK for LockType 2.
bool herbEffects(uint32_t id, uint32_t (&e)[3], uint32_t (&m)[3]) {
    if (id != 2366) return false;
    e[0] = kEffectOpenLock;
    m[0] = 2;
    return true;
}

}  // namespace

TEST_CASE("go_use: a slot's action against the object's state", "[go_use]") {
    CHECK(actionFits(0, 1, 0));
    CHECK_FALSE(actionFits(0, 1, kFlagLocked));
    CHECK(actionFits(1, 1, kFlagLocked));
    CHECK_FALSE(actionFits(0, 0, 0));   // 0 wants state 1
    CHECK(actionFits(2, 0, 0));
    CHECK_FALSE(actionFits(2, 2, 0));
    CHECK(actionFits(4, 2, 0));          // only 4 is done in state 2
    CHECK_FALSE(actionFits(4, 1, 0));
}

TEST_CASE("go_use: the lock field by type", "[go_use]") {
    CHECK(dataIndex(0, Field::Lock) == 1);   // door
    CHECK(dataIndex(3, Field::Lock) == 0);   // chest
    CHECK(dataIndex(25, Field::Lock) == 4);  // fishing hole
    CHECK(dataIndex(19, Field::Lock) == -1); // a mailbox has none
    CHECK(handlerFor(0).lockedError == err::kDoorLocked);
    CHECK(handlerFor(17).reach == 100.0f);
}

TEST_CASE("go_use: a known spell opens the lock when strong enough", "[go_use]") {
    const std::vector<uint32_t> known = {133, 2366};
    const auto value = [](uint32_t, int) { return 75; };
    const auto none = [](uint32_t) { return false; };
    const auto noKey = [](uint32_t) { return 0u; };
    auto o = evaluate(herb(70), 1, 0, 10, known, 0, herbEffects, value, none, noKey);
    CHECK_FALSE(o.locked);
    CHECK(o.spell == 2366);
    CHECK(o.slot == 0);

    // Too weak: locked, with the spell kept for ERR_USE_LOCKED_WITH_SPELL_KNOWN_SI.
    o = evaluate(herb(100), 1, 0, 10, known, 0, herbEffects, value, none, noKey);
    CHECK(o.locked);
    CHECK(o.spell == 2366);
    CHECK(o.required == 100);
    CHECK(lockedRefusal(herb(100), 3, 1, 0, o.spell != 0) == err::kLockedWithSpellKnown);

    // No skill on the slot: the object's level times five.
    o = evaluate(herb(0), 1, 0, 20, known, 0, herbEffects, value, none, noKey);
    CHECK(o.locked);
    CHECK(o.required == 100);

    // Nothing known for it: ERR_USE_LOCKED_WITH_SPELL_S.
    const std::vector<uint32_t> mage = {133};
    o = evaluate(herb(1), 1, 0, 10, mage, 0, herbEffects, value, none, noKey);
    CHECK(o.locked);
    CHECK(o.spell == 0);
    CHECK(lockedRefusal(herb(1), 3, 1, 0, false) == err::kLockedWithSpell);
}

TEST_CASE("go_use: a carried key opens with its own spell", "[go_use]") {
    LockRow r;
    r.type[0] = 1;
    r.index[0] = 5396;
    const std::vector<uint32_t> known;
    const auto effects = [](uint32_t, uint32_t (&)[3], uint32_t (&)[3]) { return false; };
    const auto value = [](uint32_t, int) { return 0; };
    auto o = evaluate(r, 1, 0, 0, known, 0, effects, value, [](uint32_t i) { return i == 5396; },
                      [](uint32_t) { return 6477u; });
    CHECK_FALSE(o.locked);
    CHECK(o.keyItem == 5396);
    CHECK(o.spell == 6477);
    o = evaluate(r, 1, 0, 0, known, 0, effects, value, [](uint32_t) { return false; },
                 [](uint32_t) { return 6477u; });
    CHECK(o.locked);
    CHECK(lockedRefusal(r, 3, 1, 0, false) == err::kLockedWithItem);
}

TEST_CASE("go_use: no lock slot wanting anything is no lock", "[go_use]") {
    const LockRow empty;
    const std::vector<uint32_t> known;
    const auto o = evaluate(empty, 1, 0, 0, known, 0, herbEffects, [](uint32_t, int) { return 0; },
                            [](uint32_t) { return false; }, [](uint32_t) { return 0u; });
    CHECK_FALSE(o.locked);
    CHECK(o.spell == 0);
    // A first slot whose action does not fit: a chest in state 0 is in use.
    CHECK(lockedRefusal(herb(1), 3, 0, 0, false) == err::kChestInUse);
    CHECK(lockedRefusal(herb(1), 10, 0, 0, false) == 0);
}

TEST_CASE("go_use: an effect's value from the caster's skill", "[go_use]") {
    // Herb Gathering: base points -1, 5 a level, the skill over five.
    CHECK(effectValue(-1, 5.0f, 300, 0, 0) == 300.0f);
    CHECK(effectValue(-1, 5.0f, 72, 0, 0) == 70.0f);
    // Pick Lock: base 4, BaseLevel 1.
    CHECK(effectValue(4, 5.0f, 100, 1, 0) == 100.0f);
    // MaxLevel caps the skill at five times it.
    CHECK(effectValue(-1, 5.0f, 300, 0, 20) == 100.0f);
}

TEST_CASE("go_use: a chair's seats are a row a yard apart, centred", "[go_use]") {
    CHECK(seatOffset(1, 0) == 0.0f);
    CHECK(seatOffset(2, 0) == -0.5f);
    CHECK(seatOffset(2, 1) == 0.5f);
    CHECK(seatOffset(3, 0) == -1.0f);
    CHECK(seatOffset(3, 2) == 1.0f);
    CHECK(dataIndex(7, Field::ChairSlots) == 0);
    CHECK(dataIndex(18, Field::RitualSpell) == 1);
    CHECK(dataIndex(3, Field::ChairSlots) == -1);
    CHECK(handlerFor(7).reach == 3.0f);
}

TEST_CASE("go_use: which types a click reaches", "[go_use]") {
    CHECK(clickableBy(3) == Clickable::Common);
    CHECK(clickableBy(25) == Clickable::Never);  // a fishing school
    CHECK(clickableBy(15) == Clickable::Never);  // a transport
    CHECK(clickableBy(17) == Clickable::Bobber);
    CHECK(clickableBy(7) == Clickable::Chair);
    CHECK(clickableBy(32) == Clickable::Chair);
    CHECK(stateLetsClick(0, 0));
    CHECK_FALSE(stateLetsClick(kDynNoInteract, 0));
    CHECK_FALSE(stateLetsClick(0, kFlagInUse));
    CHECK_FALSE(stateLetsClick(0, kFlagNotSelectable));
    CHECK_FALSE(stateLetsClick(0, kFlagInteractCond));
    CHECK(stateLetsClick(kDynActivate, kFlagInteractCond));
    CHECK(dataIndex(7, Field::CreatorOnly) == 2);
}

// How the object regards the player, 0 hated to 7 exalted.
namespace {
constexpr int kNeutral = 3;
constexpr int kHostile = 1;
}  // namespace

TEST_CASE("go_use: what the pointer may rest on", "[go_use]") {
    // Scenery: a generic object or a capture point only with its highlight.
    CHECK(mouseoverBy(5) == Mouseover::Highlight);
    CHECK(highlightIndex(5) == 1);
    CHECK(mouseoverBy(29) == Mouseover::Highlight);
    CHECK(highlightIndex(29) == 19);
    for (uint32_t t : {11u, 14u, 15u, 31u, 35u}) CHECK(mouseoverBy(t) == Mouseover::Never);
    // A destructible building asks its DestructibleModelData row.
    CHECK(mouseoverBy(33) == Mouseover::Destructible);
    CHECK(destructibleTracked(false, true, 0));
    CHECK_FALSE(destructibleTracked(false, true, 1));
    CHECK_FALSE(destructibleTracked(false, false, 0));
    CHECK_FALSE(destructibleTracked(true, true, 0));
    CHECK(kDestructibleDataIndex == 18);
    CHECK(kDestructibleDoNotHighlightColumn == 16u);
    // An anvil is named though nothing uses it.
    for (uint32_t t : {8u, 16u, 25u, 30u}) {
        CHECK(mouseoverBy(t) == Mouseover::Always);
        CHECK(clickableBy(t) == Clickable::Never);
    }
    CHECK(mouseoverBy(17) == Mouseover::Bobber);
    CHECK(mouseoverBy(3) == Mouseover::Usable);
}

TEST_CASE("go_use: an object that counts the player as an enemy is not for its hands", "[go_use]") {
    CHECK(usableByState(3, false, 0, 0, kNeutral));
    CHECK_FALSE(usableByState(3, false, 0x10, 0, kNeutral));  // not selectable
    CHECK_FALSE(usableByState(10, false, 0, 0x4, kNeutral));  // no-interact
    CHECK(usableByState(10, false, 0x4, 0x1, kNeutral));      // conditional, lit
    // Dalaran's fountain: a button of a faction hostile to the player.
    CHECK_FALSE(usableByState(1, false, 0x20, 0, kHostile));
    CHECK(usableByState(1, false, 0x20, 0, kNeutral));
    CHECK(usableByState(3, false, 0, 0, 2));  // unfriendly is not yet an enemy
    // A trap the other way round: only a hostile one with a lock.
    CHECK_FALSE(usableByState(6, true, 0, 0, kNeutral));
    CHECK_FALSE(usableByState(6, false, 0, 0, kHostile));
    CHECK(usableByState(6, true, 0, 0, kHostile));
}

TEST_CASE("go_use: the quest an object is kept for", "[go_use]") {
    CHECK(requiredQuestIndex(3) == 8);
    CHECK(requiredQuestIndex(5) == 5);
    CHECK(requiredQuestIndex(8) == 4);
    CHECK(requiredQuestIndex(10) == 1);
    CHECK(requiredQuestIndex(19) == -1);
}

// Found by V in code: UnitCastingInfo the client labels a cast opening a game
// object with the template's caption the lock slot of the spell's OPEN_LOCK
// kind names - Action 0/1 the first (+0xc), 2 the second (+0x10).
TEST_CASE("go_use: the cast bar caption of an opening", "[go_use]") {
    LockRow lock;
    lock.type[0] = 1;  lock.index[0] = 2;               // an item slot, ignored
    lock.type[1] = 2;  lock.index[1] = 2; lock.action[1] = 1;  // herbalism
    lock.type[2] = 2;  lock.index[2] = 3; lock.action[2] = 2;  // mining
    lock.type[3] = 2;  lock.index[3] = 3; lock.action[3] = 0;  // not reached
    lock.type[4] = 2;  lock.index[4] = 5; lock.action[4] = 7;  // no caption
    const uint32_t herb[3] = {kEffectOpenLock, 0, 0}, herbMisc[3] = {2, 0, 0};
    CHECK(openingCaption(lock, herb, herbMisc) == 1);
    const uint32_t mine[3] = {0, kEffectOpenLock, 0}, mineMisc[3] = {0, 3, 0};
    CHECK(openingCaption(lock, mine, mineMisc) == 2);
    const uint32_t none[3] = {kEffectOpenLock, 6, 0}, noneMisc[3] = {5, 3, 0};
    CHECK(openingCaption(lock, none, noneMisc) == 0);
    const uint32_t later[3] = {kEffectOpenLock, kEffectOpenLock, 0}, laterMisc[3] = {2, 3, 0};
    CHECK(openingCaption(lock, later, laterMisc) == 2);  // the later effect's answer
    const uint32_t keep[3] = {kEffectOpenLock, kEffectOpenLock, 0}, keepMisc[3] = {2, 5, 0};
    CHECK(openingCaption(lock, keep, keepMisc) == 1);    // action 7 leaves it
}

TEST_CASE("an object's quest field of -1 asks no quest log", "[gameobject]") {
    // Marlas Grab (178090), a goober with data1 -1: the game reads it
    // signed and asks the log only above 0.
    CHECK(requiredQuestIndex(10) == 1);
    CHECK_FALSE(questGatesMouseover(0xffffffffu));
    CHECK_FALSE(questGatesMouseover(0u));
    CHECK(questGatesMouseover(6395u));
}

TEST_CASE("an item aimed at an object holds the cursor and goes at the clicked object", "[gameobject]") {
    // Samuel's Remains (spell 20364, implicit target 23) at Marla's grave:
    // the use waits for an object and is sent with it as the object target.
    const std::string inv = wowee::test::slurp("src/game/inventory_handler.cpp");
    const size_t gate = inv.find("owner_.getSpellImplicitTargetA(useSpellId) == kImplicitTargetGameObject) {");
    REQUIRE(gate != std::string::npos);
    CHECK(inv.find("holdForUnit();", gate) < inv.find("unit_target::askedNoUnit(unitTarget)", gate));
    const size_t clicked = inv.find("void InventoryHandler::useItemOnClickedUnit(");
    REQUIRE(clicked != std::string::npos);
    CHECK(inv.find("spells->castAtGameObject(spellId, targetUnitGuid, itemGuid, bag, slot);", clicked) <
          inv.find("sendUseItem(bag, slot, itemGuid, spellId, targetUnitGuid, 0);", clicked));
}

TEST_CASE("an object glitters while marked or tracked, sized to its model", "[gameobject]") {
    // The server's mark: a quest's beacon (Hellfire, 9391) comes with
    // dynamic 0xFFFF0009 - activate and sparkle.
    CHECK((0xFFFF0009u & kDynSparkle) != 0);
    CHECK((0xFFFF0001u & kDynSparkle) == 0);

    // Tracking: an herb's lock opens to LockType 2 (herbalism), a vein's to
    // 3 (mining); PLAYER_TRACK_RESOURCES holds bit Index-1.
    const uint32_t herbType[8] = {2, 0, 0, 0, 0, 0, 0, 0};
    const uint32_t herbIndex[8] = {2, 0, 0, 0, 0, 0, 0, 0};
    const uint32_t keyType[8] = {1, 0, 0, 0, 0, 0, 0, 0};  // an item key, not a skill
    const uint32_t keyIndex[8] = {2, 0, 0, 0, 0, 0, 0, 0};
    CHECK(lockTrackMask(herbType, herbIndex) == 0x2u);
    CHECK(lockTrackMask(keyType, keyIndex) == 0u);
    const uint32_t findHerbs = 0x2u, findMinerals = 0x4u;
    int asked = 0;
    const auto clickable = [&](bool answer) { return [&asked, answer] { ++asked; return answer; }; };
    CHECK(trackingSparkles(false, 3, 0x2u, findHerbs, clickable(true)));
    CHECK_FALSE(trackingSparkles(false, 3, 0x2u, findMinerals, clickable(true)));
    // Not while dead or a ghost, nor what a click would not use now (a
    // hostile faction's, one in use); a fishing hole without asking.
    CHECK_FALSE(trackingSparkles(true, 3, 0x2u, findHerbs, clickable(true)));
    CHECK_FALSE(trackingSparkles(false, 3, 0x2u, findHerbs, clickable(false)));
    const int before = asked;
    CHECK(trackingSparkles(false, 25, 0x2u, findHerbs, clickable(false)));
    CHECK(asked == before);
    // The handler is not asked where the lock already says no.
    CHECK_FALSE(trackingSparkles(false, 3, 0u, findHerbs, clickable(true)));
    CHECK(asked == before);

    // Size: scale times the model's height times 1.15, held to 1..5.
    CHECK(sparkleScale(1.0f, 2.0f) == Catch::Approx(2.3f));
    CHECK(sparkleScale(1.0f, 0.3f) == Catch::Approx(1.0f));
    CHECK(sparkleScale(2.0f, 4.0f) == Catch::Approx(5.0f));
    CHECK(sparkleScale(0.5f, 4.0f) == Catch::Approx(2.3f));
    CHECK(kSparkleAttachment == 19u);
}

TEST_CASE("objects and corpses sparkle through one path", "[gameobject]") {
    const std::string app = wowee::test::slurp("src/core/application.cpp");
    const size_t fn = app.find("void Application::updateLootSparkles() {");
    REQUIRE(fn != std::string::npos);
    const size_t end = app.find("\n}\n", fn);
    const std::string body = app.substr(fn, end - fn);
    CHECK(body.find("LootSparkles::onCorpse(") != std::string::npos);
    CHECK(body.find("gameObjectSparkles(") != std::string::npos);
    CHECK(body.find("kSparkleAttachment") != std::string::npos);
    CHECK(body.find("sparkleScale(") != std::string::npos);
    // One update with both, so neither takes the other's sparkles off.
    size_t updates = 0;
    for (size_t at = body.find("sparkles->update("); at != std::string::npos; at = body.find("sparkles->update(", at + 1))
        ++updates;
    CHECK(updates == 1);
}
