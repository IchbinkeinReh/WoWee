// The stance bar's list, which is the spellbook's and not a class's: 0x00542030
// puts a learned spell on it, 0x0053fad0 takes it off, 0x0053c680 sorts it.
// Every row below is 3.3.5a's Spell.dbc (patch-deDE-3.MPQ).
#include <catch_amalgamated.hpp>

#include "game_replay.hpp"

#include <algorithm>
#include <string>
#include <vector>

using replay::Session;
using replay::UpdateObject;
using wowee::game::Opcode;
using wowee::game::UF;

namespace {

struct SpellRow {
    uint32_t id;
    uint32_t attrEx2;
    uint32_t auras[3];
    int32_t order;
    uint32_t activeIcon;
};

constexpr uint32_t kDevotion9 = 48941, kDevotion10 = 48942, kRetribution = 54043, kConcentration = 19746;
constexpr uint32_t kShadow = 48943, kFrost = 48945, kFire = 48947, kCrusader = 32223;
constexpr uint32_t kMetamorphosis = 47241, kGhostWolf = 2645, kHolyLight = 635;
constexpr uint32_t kBlood = 48266, kFrostPresence = 48263, kUnholy = 48265;
constexpr uint32_t kStealth = 1784, kShadowDance = 51713;
constexpr uint32_t kBear = 5487, kDireBear = 9634, kAquatic = 1066, kCat = 768, kTravel = 783, kMoonkin = 24858;
constexpr uint32_t kFlight = 33943, kSwiftFlight = 40120;
constexpr uint32_t kBattle = 2457, kDefensive = 71, kBerserker = 2458, kShadowform = 15473;

const SpellRow kSpells[] = {
    {kDevotion9, 0x11, {22, 0, 0}, 0, 122},      {kDevotion10, 0x11, {22, 0, 0}, 0, 122},
    {kRetribution, 0x11, {15, 79, 193}, 1, 122}, {kConcentration, 0x11, {149, 0, 0}, 2, 122},
    {kShadow, 0x11, {143, 0, 0}, 3, 122},        {kFrost, 0x11, {143, 0, 0}, 4, 122},
    {kFire, 0x11, {143, 0, 0}, 5, 122},          {kCrusader, 0x11, {172, 211, 210}, 7, 122},
    {kMetamorphosis, 0x0, {36, 142, 79}, 0, 0},  {kGhostWolf, 0x2, {36, 31, 20}, 0, 122},
    {kBlood, 0x11, {79, 118, 10}, 0, 2636},      {kFrostPresence, 0x11, {142, 10, 87}, 1, 2632},
    {kUnholy, 0x11, {138, 107, 10}, 2, 2633},    {kStealth, 0x200000, {36, 16, 33}, 0, 30},
    {kShadowDance, 0x0, {275, 0, 36}, 1, 0},     {kBear, 0x0, {36, 77, 0}, 0, 122},
    {kDireBear, 0x0, {36, 77, 0}, 0, 122},       {kAquatic, 0x0, {36, 77, 0}, 1, 122},
    {kCat, 0x0, {36, 77, 23}, 2, 122},           {kTravel, 0x0, {36, 77, 0}, 3, 122},
    {kMoonkin, 0x0, {36, 77, 0}, 4, 122},        {kFlight, 0x0, {36, 77, 201}, 5, 122},
    {kSwiftFlight, 0x0, {36, 77, 201}, 5, 122},  {kBattle, 0x1, {36, 280, 0}, 0, 279},
    {kDefensive, 0x0, {36, 0, 0}, 1, 276},       {kBerserker, 0x1, {36, 0, 0}, 2, 84},
    {kShadowform, 0x0, {36, 79, 87}, 0, 55},     {kHolyLight, 0x0, {0, 0, 0}, 0, 0},
};

// A character of one class in the world, with Spell.dbc's rows and the events
// it raises.
struct Book {
    Session s;
    std::vector<std::string> events;

    explicit Book(uint32_t classId) {
        s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80},
                       {UF::UNIT_FIELD_BYTES_0, 1u | (classId << 8)}});
        for (const SpellRow& r : kSpells) {
            auto& e = s.handler().spellNameCacheRef()[r.id];
            e.name = "spell " + std::to_string(r.id);
            e.attrEx2 = r.attrEx2;
            for (int k = 0; k < 3; ++k) {
                e.effectIds[k] = r.auras[k] != 0 ? 6u : 0u;
                e.effectAuraIds[k] = r.auras[k];
            }
            e.stanceBarOrder = r.order;
            e.activeIconId = r.activeIcon;
        }
        s.handler().setAddonEventCallback(
            [this](const std::string& event, const std::vector<std::string>&) { events.push_back(event); });
    }
    ~Book() { s.handler().setAddonEventCallback({}); }

    void initialSpells(const std::vector<uint32_t>& ids) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_INITIAL_SPELLS));
        p.writeUInt8(0);
        p.writeUInt16(static_cast<uint16_t>(ids.size()));
        for (uint32_t id : ids) {
            p.writeUInt32(id);
            p.writeUInt16(0);
        }
        p.writeUInt16(0);
        s.receive(p);
    }
    void packet(Opcode op, uint32_t a, uint32_t b = 0) {
        wowee::network::Packet p(wowee::game::wireOpcode(op));
        p.writeUInt32(a);
        if (op == Opcode::SMSG_SUPERCEDED_SPELL) p.writeUInt32(b);
        else if (op == Opcode::SMSG_LEARNED_SPELL) p.writeUInt16(0);
        s.receive(p);
    }
    // AuraApplication::BuildUpdatePacket for the player's own aura, or the
    // slot emptied.
    void aura(uint8_t slot, uint32_t spell, Opcode op = Opcode::SMSG_AURA_UPDATE) {
        wowee::network::Packet p(wowee::game::wireOpcode(op));
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt8(slot);
        p.writeUInt32(spell);
        if (spell != 0) {
            p.writeUInt8(0x10 | 0x08 | 0x01);
            p.writeUInt8(80);
            p.writeUInt8(0);
        }
        s.receive(p);
    }
    std::vector<uint32_t> bar() { return s.handler().stanceBarSpells(); }
    size_t heard(const std::string& event) {
        const auto n = static_cast<size_t>(std::count(events.begin(), events.end(), event));
        events.clear();
        return n;
    }
};

using Bar = std::vector<uint32_t>;

}  // namespace

// Class 2 had no list: ShapeshiftBarFrame stayed hidden (playtest P17).
TEST_CASE("a paladin's auras are the stance bar", "[replay][stancebar]") {
    Book book(2);
    // As the server sends them: in no order, among the rest.
    book.initialSpells({kCrusader, kHolyLight, kFire, kRetribution, kFrost, kDevotion10, kShadow, kConcentration});
    CHECK(book.bar() == Bar{kDevotion10, kRetribution, kConcentration, kShadow, kFrost, kFire, kCrusader});
    CHECK(book.heard("UPDATE_SHAPESHIFT_FORMS") == 1);
}

TEST_CASE("every class's stance bar is what its spells say", "[replay][stancebar]") {
    struct Case {
        uint32_t classId;
        Bar known, bar;
    };
    const Case cases[] = {
        {1, {kBerserker, kBattle, kDefensive}, {kBattle, kDefensive, kBerserker}},
        // Shadow Dance shapeshifts by its third effect.
        {4, {kShadowDance, kStealth}, {kStealth, kShadowDance}},
        {5, {kShadowform}, {kShadowform}},
        {6, {kUnholy, kBlood, kFrostPresence}, {kBlood, kFrostPresence, kUnholy}},
        // Ghost Wolf shapeshifts and is AttributesEx2 0x2.
        {7, {kGhostWolf}, {}},
        {9, {kMetamorphosis}, {kMetamorphosis}},
        {11, {kSwiftFlight, kMoonkin, kCat, kTravel, kAquatic, kDireBear},
             {kDireBear, kAquatic, kCat, kTravel, kMoonkin, kSwiftFlight}},
    };
    for (const Case& c : cases) {
        INFO("class " << c.classId);
        Book book(c.classId);
        book.initialSpells(c.known);
        CHECK(book.bar() == c.bar);
    }
}

TEST_CASE("the stance bar changes as spells are learned and forgotten", "[replay][stancebar]") {
    Book book(2);
    book.initialSpells({kRetribution, kDevotion9});
    book.events.clear();

    book.packet(Opcode::SMSG_LEARNED_SPELL, kConcentration);
    CHECK(book.bar() == Bar{kDevotion9, kRetribution, kConcentration});
    CHECK(book.heard("UPDATE_SHAPESHIFT_FORMS") == 1);

    // A spell that is none of the bar's says nothing of it.
    book.packet(Opcode::SMSG_LEARNED_SPELL, kHolyLight);
    CHECK(book.heard("UPDATE_SHAPESHIFT_FORMS") == 0);

    // A higher rank: on the old one's button (0x005424c5).
    book.packet(Opcode::SMSG_SUPERCEDED_SPELL, kDevotion9, kDevotion10);
    CHECK(book.bar() == Bar{kDevotion10, kRetribution, kConcentration});
    // The book's SPELLS_CHANGED from 0x0053fad0(old, 1), 0x00542030(new, 1,
    // old) and 0x006e71d0's 0x0053fad0(old, 0) (row f2).
    CHECK(std::count(book.events.begin(), book.events.end(), std::string("SPELLS_CHANGED")) == 3);
    CHECK(book.heard("UPDATE_SHAPESHIFT_FORMS") == 1);
    // The learned packet that may follow finds it there.
    book.packet(Opcode::SMSG_LEARNED_SPELL, kDevotion10);
    CHECK(book.bar().size() == 3);
    // ...and goes through 0x00542030 again all the same (0x006e7b00 has no
    // "already known" test): SPELLS_CHANGED once more.
    CHECK(std::count(book.events.begin(), book.events.end(), std::string("SPELLS_CHANGED")) == 1);
    CHECK(book.heard("UPDATE_SHAPESHIFT_FORMS") == 0);

    book.packet(Opcode::SMSG_REMOVED_SPELL, kRetribution);
    CHECK(book.bar() == Bar{kDevotion10, kConcentration});
    CHECK(book.heard("UPDATE_SHAPESHIFT_FORMS") == 1);

    // The next login's book replaces it.
    book.initialSpells({kCrusader});
    CHECK(book.bar() == Bar{kCrusader});
}

TEST_CASE("Dire Bear and swift flight take their forms' buttons", "[replay][stancebar]") {
    Book book(11);
    book.initialSpells({kBear, kCat, kFlight});
    book.packet(Opcode::SMSG_SUPERCEDED_SPELL, kBear, kDireBear);
    book.packet(Opcode::SMSG_SUPERCEDED_SPELL, kFlight, kSwiftFlight);
    CHECK(book.bar() == Bar{kDireBear, kCat, kSwiftFlight});
}

TEST_CASE("an aura's button is active while its aura is, and pages nothing", "[replay][stancebar]") {
    Book book(2);
    book.initialSpells({kDevotion10, kRetribution, kConcentration});
    auto& gh = book.s.handler();
    book.aura(0, kRetribution);
    CHECK(gh.formSpellInEffect(kRetribution));
    CHECK_FALSE(gh.formSpellInEffect(kDevotion10));
    CHECK(book.heard("UPDATE_SHAPESHIFT_FORM") == 1);
    // No form: the action bar keeps its page (0x005a83c0).
    CHECK(gh.getShapeshiftFormId() == 0);
    CHECK(gh.getBonusActionBarOffset() == 0);

    // Another aura takes its slot: once for the one gone (0x00722090), once
    // for the new one (0x00727760).
    book.aura(0, kDevotion10);
    CHECK(gh.formSpellInEffect(kDevotion10));
    CHECK_FALSE(gh.formSpellInEffect(kRetribution));
    CHECK(book.heard("UPDATE_SHAPESHIFT_FORM") == 2);
    CHECK(book.heard("UPDATE_BONUS_ACTIONBAR") == 0);

    // Pressed while it is on, it is taken off (0x0080da80 -> 0x00802f80).
    gh.castStanceBarSpell(0);
    const auto cancels = book.s.sent().of(Opcode::CMSG_CANCEL_AURA);
    REQUIRE(cancels.size() == 1);
    CHECK(book.s.sent().of(Opcode::CMSG_CAST_SPELL).empty());
    book.aura(0, 0);
    CHECK_FALSE(gh.formSpellInEffect(kDevotion10));
    CHECK(book.heard("UPDATE_SHAPESHIFT_FORM") == 1);
    // Past the bar's end nothing is cast.
    gh.castStanceBarSpell(3);
    CHECK(book.s.sent().of(Opcode::CMSG_CAST_SPELL).empty());
}

// 0x0072f5d0 with param_3 (SMSG_AURA_UPDATE_ALL): the slots of the auras it
// holds, but no UPDATE_SHAPESHIFT_FORM - neither 0x00722090 nor 0x00727760 runs.
TEST_CASE("a whole aura list lights an aura's button without UPDATE_SHAPESHIFT_FORM", "[replay][stancebar]") {
    Book book(2);
    book.initialSpells({kDevotion10, kRetribution, kConcentration});
    auto& gh = book.s.handler();
    book.aura(0, kRetribution, Opcode::SMSG_AURA_UPDATE_ALL);
    CHECK(gh.formSpellInEffect(kRetribution));
    CHECK(book.heard("UPDATE_SHAPESHIFT_FORM") == 0);
    // The next single update says it again.
    book.aura(0, 0);
    CHECK_FALSE(gh.formSpellInEffect(kRetribution));
    CHECK(book.heard("UPDATE_SHAPESHIFT_FORM") == 1);
}

// 0x0080da80, which the action bar, the spellbook and CastSpellByName press a
// spell through: one in effect is taken off, "!" and CastSpellByID cast it.
TEST_CASE("a spell pressed while it is in effect is taken off", "[replay][stancebar]") {
    Book book(2);
    book.initialSpells({kDevotion10, kRetribution, kHolyLight});
    auto& gh = book.s.handler();
    const auto cancels = [&] { return book.s.sent().of(Opcode::CMSG_CANCEL_AURA).size(); };
    const auto casts = [&] { return book.s.sent().of(Opcode::CMSG_CAST_SPELL).size(); };
    book.aura(0, kRetribution);
    SECTION("pressed") {
        gh.useSpell(kRetribution, 0);
        REQUIRE(cancels() == 1);
        auto p = book.s.sent().of(Opcode::CMSG_CANCEL_AURA).front();
        CHECK(p.readUInt32() == kRetribution);
        CHECK(casts() == 0);
    }
    SECTION("cast outright") {
        gh.castSpell(kRetribution, 0);
        CHECK(cancels() == 0);
        CHECK(casts() == 1);
    }
    SECTION("another is cast") {
        gh.useSpell(kDevotion10, 0);
        CHECK(cancels() == 0);
        CHECK(casts() == 1);
    }
    SECTION("an aura with no icon for being on is cast again") {
        book.aura(1, kHolyLight);
        gh.useSpell(kHolyLight, Session::kPlayerGuid);
        CHECK(cancels() == 0);
        CHECK(casts() == 1);
    }
    SECTION("not while charmed") {
        book.s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_CHARMEDBY, 0x99}}));
        gh.useSpell(kRetribution, 0);
        CHECK(cancels() == 0);
        CHECK(casts() == 0);
    }
}

// T481: 0x0080cce0's first test - a passive spell (Attributes 0x40) is never
// cast, from the spell book or outright: no packet, no UNIT_SPELLCAST_SENT.
TEST_CASE("a passive spell is not cast", "[replay][stancebar]") {
    Book book(2);
    book.initialSpells({kDevotion10, kRetribution, kHolyLight});
    auto& gh = book.s.handler();
    const auto casts = [&] { return book.s.sent().of(Opcode::CMSG_CAST_SPELL).size(); };
    gh.spellNameCacheRef()[kHolyLight].attr |= 0x40u;
    bool sentEvent = false;
    gh.setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        if (name == "UNIT_SPELLCAST_SENT") sentEvent = true;
    });
    gh.useSpell(kHolyLight, Session::kPlayerGuid);
    gh.castSpell(kHolyLight, 0);
    gh.setAddonEventCallback({});
    CHECK(casts() == 0);
    CHECK_FALSE(sentEvent);
    gh.spellNameCacheRef()[kHolyLight].attr &= ~0x40u;
    gh.castSpell(kHolyLight, 0);
    CHECK(casts() == 1);
}

// T486: 0x0080cce0 seated in a vehicle - the seat's VehicleSeat flags must
// hold 0x4000 for an ordinary spell (0x1000 a mount's, 0x2000 a form's), or
// it is refused with 0xad and nothing goes out.
TEST_CASE("a vehicle seat without the flag refuses the cast (T486)", "[replay][stancebar]") {
    constexpr uint64_t kDrake = 0xF150006C2C000079ull;
    Book book(2);
    book.initialSpells({kDevotion10, kRetribution, kHolyLight});
    auto& gh = book.s.handler();
    const auto casts = [&] { return book.s.sent().of(Opcode::CMSG_CAST_SPELL).size(); };
    wowee::game::vehicle::VehicleTables tables;
    wowee::game::vehicle::VehicleRecord drake;
    drake.id = 99;
    drake.seatIds[0] = 1522;
    tables.addVehicle(drake);
    wowee::game::vehicle::SeatRecord seat;
    seat.id = 1522;
    seat.flags = 0x200840au;  // no 0x4000
    tables.addSeat(seat);
    auto& roster = gh.vehicleRoster();
    roster.setTables(&tables);
    roster.setVehicleId(kDrake, 99);
    roster.setTransport(Session::kPlayerGuid, kDrake, 0, 0.0f);
    roster.setSeatState(Session::kPlayerGuid, 0);
    gh.castSpell(kHolyLight, 0);
    CHECK(casts() == 0);
    seat.flags |= 0x4000u;
    tables.addSeat(seat);
    gh.castSpell(kHolyLight, 0);
    CHECK(casts() == 1);
    roster.leave(Session::kPlayerGuid);
    roster.setTables(nullptr);
}

// T486's second test (0x0080cfac): a seat with flag 0x800 or 0x40000000
// refuses a spell with an effect (one of 0-3, as 0x0080cfc2 compares it)
// whose EffectMiscValueB names a SummonProperties row with a Control -
// whatever the spell's attributes.
TEST_CASE("a vehicle seat refuses a controlled summon (T486)", "[replay][stancebar]") {
    constexpr uint64_t kDrake = 0xF150006C2C000079ull;
    Book book(2);
    book.initialSpells({kDevotion10, kRetribution, kHolyLight});
    auto& gh = book.s.handler();
    const auto casts = [&] { return book.s.sent().of(Opcode::CMSG_CAST_SPELL).size(); };
    wowee::game::vehicle::VehicleTables tables;
    wowee::game::vehicle::VehicleRecord drake;
    drake.id = 99;
    drake.seatIds[0] = 1522;
    tables.addVehicle(drake);
    wowee::game::vehicle::SeatRecord seat;
    seat.id = 1522;
    seat.flags = 0x4000u | 0x800u;
    tables.addSeat(seat);
    auto& roster = gh.vehicleRoster();
    roster.setTables(&tables);
    roster.setVehicleId(kDrake, 99);
    roster.setTransport(Session::kPlayerGuid, kDrake, 0, 0.0f);
    roster.setSeatState(Session::kPlayerGuid, 0);
    auto& spell = gh.spellNameCacheRef()[kHolyLight];
    const auto saved = spell;
    spell.effectIds[1] = 3;
    spell.summonControlledMask = 0x2;
    spell.attr |= 0x1000000u;   // lifts the first test, not this one
    gh.castSpell(kHolyLight, 0);
    CHECK(casts() == 0);
    seat.flags = 0x4000u;       // neither 0x800 nor 0x40000000
    tables.addSeat(seat);
    gh.castSpell(kHolyLight, 0);
    CHECK(casts() == 1);
    seat.flags = 0x4000u | 0x40000000u;
    tables.addSeat(seat);
    spell.effectIds[1] = 28;    // SUMMON itself is not among 0-3
    gh.castSpell(kHolyLight, 0);
    CHECK(casts() == 2);
    spell = saved;
    roster.leave(Session::kPlayerGuid);
    roster.setTables(nullptr);
}

// 0x00802cb0: a spell with no ActiveIconID is never in effect.
TEST_CASE("Metamorphosis is never the active button", "[replay][stancebar]") {
    Book book(9);
    book.initialSpells({kMetamorphosis});
    book.aura(0, kMetamorphosis);
    CHECK_FALSE(book.s.handler().formSpellInEffect(kMetamorphosis));
}

TEST_CASE("before WotLK the stance bar is the class's list", "[replay][stancebar]") {
    Session s("tbc");
    CHECK(s.handler().stanceBarSpells().empty());
}

// The player as its own target or focus showed no auras (playtest P37).
TEST_CASE("the player's auras are the target's where the player is the target", "[replay][auras]") {
    Book book(2);
    std::vector<std::string> units;
    book.s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>& args) {
        if (event == "UNIT_AURA" && !args.empty()) units.push_back(args[0]);
    });
    book.s.handler().setTarget(Session::kPlayerGuid);
    book.s.handler().setFocus(Session::kPlayerGuid);
    units.clear();
    book.aura(0, kDevotion10);
    REQUIRE(book.s.handler().getTargetAuras().size() == 1);
    CHECK(book.s.handler().getTargetAuras()[0].spellId == kDevotion10);
    // By guid too: focus, mouseover, targettarget.
    const auto* byGuid = book.s.handler().getUnitAuras(Session::kPlayerGuid);
    REQUIRE(byGuid != nullptr);
    CHECK((*byGuid)[0].spellId == kDevotion10);
    // UNIT_AURA for every token of the unit (0x006143f0).
    CHECK(units == std::vector<std::string>{"player", "target", "focus"});
    book.s.handler().clearTarget();
    CHECK(book.s.handler().getTargetAuras().empty());
}

// 0x005aafd0 from SMSG_SUPERCEDED_SPELL (0x006e7e00) and SMSG_LEARNED_SPELL
// (0x006e7d60), 0x005aab90 from SMSG_REMOVED_SPELL (0x006e7840 -> 0x006e71d0):
// each button changed is sent and told by its slot.
TEST_CASE("a new rank takes the buttons of the rank below it, a forgotten spell its own", "[replay][actionbar]") {
    constexpr uint32_t kBolt1 = 116, kBolt2 = 205, kBolt3 = 837, kFireball = 133;
    Session s;
    s.setConnected(true);
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80},
                   {UF::UNIT_FIELD_BYTES_0, 1u | (8u << 8)}});
    auto& cache = s.handler().spellNameCacheRef();
    cache[kBolt1].name = cache[kBolt2].name = cache[kBolt3].name = "Frostblitz";
    cache[kBolt1].rank = "Rang 1";
    cache[kBolt2].rank = "Rang 2";
    cache[kBolt3].rank = "Rang 3";
    cache[kFireball].name = "Feuerball";
    cache[kFireball].rank = "Rang 1";
    using wowee::game::ActionBarSlot;
    auto& buttons = s.handler().actionBarRef();
    buttons[0] = {ActionBarSlot::SPELL, kBolt1};
    buttons[1] = {ActionBarSlot::SPELL, kBolt2};
    buttons[2] = {ActionBarSlot::SPELL, kFireball};
    buttons[12] = {ActionBarSlot::SPELL, kBolt1};
    std::vector<std::string> slots;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>& args) {
        if (event == "ACTIONBAR_SLOT_CHANGED" && !args.empty()) slots.push_back(args[0]);
    });
    const auto sentActions = [&] {
        std::vector<std::pair<int, uint32_t>> out;
        for (auto p : s.sent().of(Opcode::CMSG_SET_ACTION_BUTTON)) {
            const int slot = p.readUInt8();
            out.emplace_back(slot, p.readUInt32());
        }
        return out;
    };
    const auto& bar = s.handler().getActionBar();
    using Sent = std::vector<std::pair<int, uint32_t>>;
    using Slots = std::vector<std::string>;

    // The old rank's buttons; the one already on rank 2 stays.
    wowee::network::Packet sup(wowee::game::wireOpcode(Opcode::SMSG_SUPERCEDED_SPELL));
    sup.writeUInt32(kBolt1);
    sup.writeUInt32(kBolt2);
    s.receive(sup);
    CHECK(sentActions() == Sent{{0, kBolt2}, {12, kBolt2}});
    CHECK(slots == Slots{"1", "13"});
    CHECK(bar[0].id == kBolt2);
    CHECK(bar[1].id == kBolt2);
    CHECK(bar[12].id == kBolt2);

    // Learned alone: whatever holds rank 2 of the name moves up; another
    // name's rank 1 does not.
    slots.clear();
    wowee::network::Packet learned(wowee::game::wireOpcode(Opcode::SMSG_LEARNED_SPELL));
    learned.writeUInt32(kBolt3);
    learned.writeUInt16(0);
    s.receive(learned);
    CHECK(sentActions() == Sent{{0, kBolt2}, {12, kBolt2}, {0, kBolt3}, {1, kBolt3}, {12, kBolt3}});
    CHECK(slots == Slots{"1", "2", "13"});
    CHECK(bar[2].id == kFireball);

    // Forgotten: its buttons emptied, each sent as 0.
    slots.clear();
    wowee::network::Packet removed(wowee::game::wireOpcode(Opcode::SMSG_REMOVED_SPELL));
    removed.writeUInt32(kBolt3);
    s.receive(removed);
    const Sent all = sentActions();
    REQUIRE(all.size() == 8);
    CHECK(Sent(all.begin() + 5, all.end()) == Sent{{0, 0u}, {1, 0u}, {12, 0u}});
    CHECK(slots == Slots{"1", "2", "13"});
    CHECK(bar[0].isEmpty());
    CHECK(bar[2].id == kFireball);

    // Setting a button tells its slot only (0x005aa390), no
    // ACTIONBAR_UPDATE_STATE.
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event.rfind("ACTIONBAR_", 0) == 0) events.push_back(event);
    });
    s.handler().setActionBarSlot(4, ActionBarSlot::SPELL, kFireball);
    CHECK(events == Slots{"ACTIONBAR_SLOT_CHANGED"});
    s.handler().setAddonEventCallback({});
}
