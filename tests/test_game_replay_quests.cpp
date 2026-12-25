// The quest log through GameHandler's own dispatch. See game_replay.hpp.
#include <catch_amalgamated.hpp>
#include "test_support.hpp"

#include "game_replay.hpp"
#include "game/quest_handler.hpp"
#include "game/quest_objectives.hpp"

#include <algorithm>
#include <ctime>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

using replay::Session;
using replay::UpdateObject;
using wowee::game::Opcode;
using wowee::game::UF;

namespace {

constexpr const char* kTitle = "Ich arbeite... f\xc3\xbcr die Horde!";
constexpr const char* kDetails =
    "Macht Euch n\xc3\xbctzlich. Kommt zur\xc3\xbc""ck und holt Euch eine fette Belohnung ab!";

// SMSG_QUEST_QUERY_RESPONSE as each expansion's server writes it: the block of
// words, the strings, the objective records and their four texts. `ownItem` and
// `wantedItem` are WotLK's words 19 and the first item record.
wowee::network::Packet questAnswer(uint32_t questId, const std::string& expansion,
                                   uint32_t ownItem = 0, uint32_t wantedItem = 0,
                                   uint32_t wantedCount = 0, uint32_t wantedKill = 0, const char* text = "",
                                   int killSlot = 0) {
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUEST_QUERY_RESPONSE));
    const bool wotlk = expansion == "wotlk";
    const int words = wotlk ? 65 : (expansion == "tbc" ? 43 : 39);
    for (int i = 0; i < words; ++i) {
        uint32_t v = 0;
        if (i == 0) v = questId;
        if (i == 1) v = 2;
        if (i == 2) v = 60;
        if (wotlk && i == 19) v = ownItem;
        p.writeUInt32(v);
    }
    p.writeString(kTitle);
    p.writeString("Besorgt 20 Kalynastachel.");
    p.writeString(kDetails);
    p.writeString("");
    if (wotlk) p.writeString("Kehrt zu Megzeg zur\xc3\xbc""ck.");
    const int at = killSlot * 4;
    for (int i = 0; i < 16; ++i) p.writeUInt32(i == at ? wantedKill : i == at + 1 && wantedKill != 0 ? 5 : 0);
    if (wotlk) {
        for (int i = 0; i < 6; ++i) {
            p.writeUInt32(i == 0 ? wantedItem : 0);
            p.writeUInt32(i == 0 ? wantedCount : 0);
        }
    }
    for (int i = 0; i < 4; ++i) p.writeString(i == 0 ? text : "");
    return p;
}

uint16_t slotField(uint16_t slot, uint16_t word, uint16_t stride) {
    return static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_QUEST_LOG_START) + slot * stride + word);
}

const wowee::game::QuestHandler::QuestLogEntry* questOf(Session& s, uint32_t id) {
    for (const auto& q : s.handler().getQuestLog())
        if (q.questId == id) return &q;
    return nullptr;
}

}  // namespace

TEST_CASE("a quest's texts are read in every expansion, however they read", "[replay][quest]") {
    for (const char* expansion : {"wotlk", "tbc", "classic", "turtle"}) {
        CAPTURE(expansion);
        Session s(expansion);
        s.handler().getQuestHandler()->addQuestToLocalLogIfMissing(10086, "Quest #10086", "");
        s.receive(questAnswer(10086, expansion));
        const auto* q = questOf(s, 10086);
        REQUIRE(q);
        CHECK(q->title == kTitle);
        CHECK(q->objectives == "Besorgt 20 Kalynastachel.");
        CHECK(q->description == kDetails);
    }
}

// The server may say a quest is complete with the slot's state word alone.
TEST_CASE("any word of a quest's slot is news to the interface", "[replay][quest]") {
    std::vector<std::string> events;
    std::vector<bool> completeAtUpdate;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 9387}}));
    s.receive(questAnswer(9387, "wotlk"));
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        events.push_back(name);
        if (name != "QUEST_LOG_UPDATE") return;
        const auto* q = questOf(s, 9387);
        completeAtUpdate.push_back(q && q->complete);
    });
    const auto updates = [&] {
        return std::count(events.begin(), events.end(), std::string("QUEST_LOG_UPDATE"));
    };

    SECTION("complete") {
        s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 1, 5), 1}}));
        CHECK(updates() == 1);
        REQUIRE(completeAtUpdate.size() == 1);
        CHECK(completeAtUpdate[0]);   // and it asks of the log as it is by then
        // Said again, nothing is new.
        s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 1, 5), 1}}));
        CHECK(updates() == 1);
        s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 1, 5), 0}}));
        CHECK(updates() == 2);
        CHECK_FALSE(completeAtUpdate.back());
    }
    SECTION("failed") {
        s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 1, 5), 2}}));
        CHECK(updates() == 1);
        CHECK(questOf(s, 9387)->failed);
    }
    SECTION("a failed one has no timer") {
        s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 4, 5), 4000000000u}}));
        REQUIRE(s.handler().getQuestTimers().size() == 1);
        s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 1, 5), 2}, {slotField(0, 4, 5), 1}}));
        CHECK(s.handler().getQuestTimers().empty());
    }
    SECTION("a counter or the timer") {
        s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 2, 5), 3}}));
        CHECK(updates() == 1);
        s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 4, 5), 1234567}}));
        CHECK(updates() == 2);
    }
    SECTION("nothing else") {
        s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_HEALTH, 65}}));
        CHECK(updates() == 0);
    }
    SECTION("gone") {
        s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 0}}));
        CHECK(updates() >= 1);
        CHECK(questOf(s, 9387) == nullptr);
    }
    s.handler().setAddonEventCallback(nullptr);
}

// The quest's own text for the objective first, whatever the creature or object
// that carries it is called; nothing for one that has failed.
TEST_CASE("a credit is named by the quest's objective", "[replay][quest]") {
    std::vector<std::string> lines, watched;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 13829}}));
    const uint32_t wanted = GENERATE(33341u, 0x80000000u | 33341u);
    s.receive(questAnswer(13829, "wotlk", 0, 0, 0, wanted, "\"Zusto\xc3\x9f""en\" anwenden"));
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "UI_INFO_MESSAGE" && !args.empty()) lines.push_back(args[0]);
        if (name == "QUEST_WATCH_UPDATE") watched.push_back(args.empty() ? std::string() : args[0]);
    });
    const auto credit = [&](uint32_t entry, uint32_t count) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUESTUPDATE_ADD_KILL));
        for (const uint32_t v : {13829u, entry, count, 5u}) p.writeUInt32(v);
        p.writeUInt64(0);
        s.receive(p);
    };
    credit(wanted, 2);
    REQUIRE(lines.size() == 1);
    CHECK(lines[0] == "\"Zusto\xc3\x9f""en\" anwenden: 2/5");
    CHECK(watched.size() == 1);
    // Another entry's, which is not known by name.
    credit(5u, 1);
    CHECK(lines.size() == 1);
    // Failed: nothing more.
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 1, 5), 2}}));
    watched.clear();
    credit(wanted, 3);
    CHECK(lines.size() == 1);
    CHECK(watched.empty());
    s.handler().setAddonEventCallback(nullptr);
}

// T578: a slot whose first two counters are 0 has no first count word in the
// update (zero fields are left out); the third counter in the next word is
// still the quest's - quest 871 read 0/3 after login with the realm's 3.
TEST_CASE("a third kill counter is read with the first count word left out (T578)", "[replay][quest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 871}}));
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 3, 5), 3}}));
    s.receive(questAnswer(871, "wotlk", 0, 0, 0, 3416u, "", 2));
    const auto* q = questOf(s, 871);
    REQUIRE(q);
    REQUIRE(q->killCounts.count(3416u) == 1);
    CHECK(q->killCounts.at(3416u).first == 3);
    CHECK(q->killCounts.at(3416u).second == 5);
}

TEST_CASE("how many daily quests are left is said as one is done", "[replay][quest]") {
    std::vector<std::string> lines;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    const auto field = [](int i) {
        return static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_FIELD_DAILY_QUESTS_1) + i);
    };
    const auto said = [&] {
        size_t n = 0;
        for (const auto& m : s.handler().getChatHistory())
            if (m.message.find("daily") != std::string::npos) ++n;
        return n;
    };
    CHECK(s.handler().getQuestHandler()->dailyQuestsDone() == 0);
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{field(0), 13829}}));
    CHECK(s.handler().getQuestHandler()->dailyQuestsDone() == 1);
    CHECK(said() == 1);
    // The same again: no news.
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{field(0), 13829}}));
    CHECK(said() == 1);
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{field(1), 13830}}));
    CHECK(said() == 2);
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{field(0), 0}, {field(1), 0}}));
    CHECK(s.handler().getQuestHandler()->dailyQuestsDone() == 0);
    CHECK(said() == 3);
    wowee::game::DailyQuestLine line;
    CHECK(line.changed(1) == 24);
    CHECK(line.changed(25) == 0);
    CHECK(line.changed(0) == 25);
    CHECK_FALSE(line.changed(0).has_value());
    CHECK(line.changed(1) == 24);
}

// Quest 10120 in the bags as the server leaves it: the report handed over, the
// slot complete. And an ordinary item of a complete quest, counted all the same.
TEST_CASE("item objectives are counted off the bags and leave out the quest's own", "[replay][quest]") {
    constexpr uint64_t kItem = 0x4000000000000099ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 10120}}));
    s.receive(questAnswer(10120, "wotlk", 28024, 28024, 1));
    s.receive(UpdateObject().create(kItem, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 28024}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    const uint16_t pack = wowee::game::fieldIndex(UF::PLAYER_FIELD_PACK_SLOT_1);
    // Complete before the bags are known to hold it.
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 1, 5), 1}}));
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                      {{pack, static_cast<uint32_t>(kItem)},
                                       {static_cast<uint16_t>(pack + 1), static_cast<uint32_t>(kItem >> 32)}}));
    REQUIRE(questOf(s, 10120));
    REQUIRE(s.handler().countItemInBags(28024) == 1);
    auto lines = wowee::game::questObjectives(s.handler(), *questOf(s, 10120));
    REQUIRE(lines.size() == 1);
    CHECK(lines[0].text == "Besorgt 20 Kalynastachel.");
    CHECK(lines[0].finished);
    CHECK(wowee::game::questObjectiveCount(*questOf(s, 10120), wowee::game::questMet(s.handler(), *questOf(s, 10120), true)) == 1);

    s.receive(questAnswer(10120, "wotlk", 0, 28024, 1));
    lines = wowee::game::questObjectives(s.handler(), *questOf(s, 10120));
    REQUIRE(lines.size() == 1);
    CHECK(lines[0].text.find("1/1") != std::string::npos);
    CHECK(lines[0].finished);
}

// CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY's other askers: an item a log quest
// wants changing stack or going, a timed quest failed, and a skill's rise only
// on a profession or secondary skill line (SkillLine category 11/9).
TEST_CASE("quest givers are asked again as the client's other watchers ask", "[replay][quest]") {
    constexpr uint64_t kItem = 0x4000000000000099ull, kOther = 0x400000000000009Aull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.setConnected(true);
    const auto asked = [&] { return s.sent().of(Opcode::CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY).size(); };
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 10120}}));
    s.receive(questAnswer(10120, "wotlk", 0, 28024, 5));
    s.receive(UpdateObject().create(kItem, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 28024}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    s.receive(UpdateObject().create(kOther, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 2589}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    size_t before = asked();
    s.receive(UpdateObject().values(kOther, {{UF::ITEM_FIELD_STACK_COUNT, 2}}));
    CHECK(asked() == before);   // nobody's quest item
    s.receive(UpdateObject().values(kItem, {{UF::ITEM_FIELD_STACK_COUNT, 2}}));
    CHECK(asked() == before + 1);
    wowee::network::Packet gone(wowee::game::wireOpcode(Opcode::SMSG_DESTROY_OBJECT));
    gone.writeUInt64(kItem);
    gone.writeUInt8(0);
    s.receive(gone);
    CHECK(asked() == before + 2);

    // A timed-out quest the realm fails: asked, the row not complete.
    before = asked();
    wowee::network::Packet failed(wowee::game::wireOpcode(Opcode::SMSG_QUESTUPDATE_FAILEDTIMER));
    failed.writeUInt32(10120);
    s.receive(failed);
    CHECK(asked() == before + 1);

    // A skill's value: a weapon skill (category 6) asks nothing, Cooking
    // (category 9) does.
    s.handler().skillLineCategoriesRef()[44] = 6;
    s.handler().skillLineCategoriesRef()[185] = 9;
    const uint16_t skills = wowee::game::fieldIndex(UF::PLAYER_SKILL_INFO_START);
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{skills, 44}, {static_cast<uint16_t>(skills + 1), 1},
                                                             {static_cast<uint16_t>(skills + 3), 185},
                                                             {static_cast<uint16_t>(skills + 4), 1}}));
    before = asked();
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{static_cast<uint16_t>(skills + 1), 2}}));
    CHECK(asked() == before);
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{static_cast<uint16_t>(skills + 4), 2}}));
    CHECK(asked() == before + 1);
}

// T584: each of the client's watchers asks by itself, and the dispatcher calls
// a watcher once for its whole range: one ask per moved quest slot (5 fields),
// per moved daily dword and for the money - a turn-in's block clearing a slot
// and paying asks twice.
TEST_CASE("each moved watcher of the player asks the quest givers (T584)", "[replay][quest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.setConnected(true);
    const auto asked = [&] { return s.sent().of(Opcode::CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY).size(); };
    size_t before = asked();
    // Two slots, several fields each: two asks.
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 0, 5), 9387},
                                                             {slotField(0, 1, 5), 1},
                                                             {slotField(1, 0, 5), 9388},
                                                             {slotField(1, 2, 5), 3}}));
    CHECK(asked() == before + 2);
    // A turn-in: the slot cleared and the money paid in one block.
    const uint16_t coins = wowee::game::fieldIndex(UF::PLAYER_FIELD_COINAGE);
    before = asked();
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 0, 5), 0},
                                                             {slotField(0, 1, 5), 0},
                                                             {coins, 500}}));
    CHECK(asked() == before + 2);
    // The same values again move nothing.
    before = asked();
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 0, 5), 0}, {coins, 500}}));
    CHECK(asked() == before);
    // Two daily dwords: two asks.
    const uint16_t daily = wowee::game::fieldIndex(UF::PLAYER_FIELD_DAILY_QUESTS_1);
    before = asked();
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{daily, 11523}, {static_cast<uint16_t>(daily + 1), 11524}}));
    CHECK(asked() == before + 2);
}

// T559: a log quest's item made as a new object of the player's asks too. The
// create block leaves zero fields out, so the owner guid (ITEM_FIELD_OWNER,
// index 6 - the index UNIT_FIELD_CHARM names in this layout) comes without its
// high half. Not before the world is entered, and not for someone else's item.
TEST_CASE("a new item object of a log quest asks the quest givers (T559)", "[replay][quest]") {
    constexpr uint64_t kEarly = 0x40000000000000A0ull, kMine = 0x40000000000000A1ull,
                       kTheirs = 0x40000000000000A2ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.setConnected(true);
    const auto asked = [&] { return s.sent().of(Opcode::CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY).size(); };
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 10120}}));
    s.receive(questAnswer(10120, "wotlk", 0, 28024, 5));
    s.handler().itemInfoCacheRef()[28024].entry = 28024;
    const auto made = [&](uint64_t guid, uint64_t owner) {
        s.receive(UpdateObject().create(guid, wowee::game::ObjectType::ITEM,
                                        {{UF::OBJECT_FIELD_ENTRY, 28024}, {UF::ITEM_FIELD_STACK_COUNT, 1},
                                         {UF::UNIT_FIELD_CHARM, static_cast<uint32_t>(owner)}}));
    };
    size_t before = asked();
    made(kEarly, Session::kPlayerGuid);
    CHECK(asked() == before);   // the world not entered yet
    s.handler().setInterfaceLoaded(true);
    REQUIRE(s.handler().worldEntryListRun());
    before = asked();
    made(kMine, Session::kPlayerGuid);
    CHECK(asked() == before + 1);
    made(kTheirs, Session::kPlayerGuid + 1);
    CHECK(asked() == before + 1);
}

// Row 26a: the world entry's the client says every arena slot is cleared,
// arenaN then arenapetN for N = 1..5.
TEST_CASE("the world entry clears the arena opponents' slots (row 26a)", "[replay][arena]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.setConnected(true);
    std::vector<std::string> told;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "ARENA_OPPONENT_UPDATE" && args.size() == 2) told.push_back(args[0] + " " + args[1]);
    });
    s.handler().setInterfaceLoaded(true);
    REQUIRE(s.handler().worldEntryListRun());
    std::vector<std::string> want;
    for (int i = 1; i <= 5; ++i) {
        want.push_back("arena" + std::to_string(i) + " cleared");
        want.push_back("arenapet" + std::to_string(i) + " cleared");
    }
    CHECK(told == want);
    CHECK(s.handler().arenaRoster().numOpponents() == 0);
}

// Not a quest's, but of the same kind: what the client asks by itself. The time
// played went to the chat at every press of the character window's key.
TEST_CASE("the time played is asked for quietly as the player is made", "[replay][played]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    auto sent = s.sent().of(Opcode::CMSG_PLAYED_TIME);
    REQUIRE(sent.size() == 1);
    REQUIRE(sent[0].getData().size() == 1);
    CHECK(sent[0].getData()[0] == 0);

    s.handler().requestPlayedTime();   // RequestTimePlayed
    sent = s.sent().of(Opcode::CMSG_PLAYED_TIME);
    REQUIRE(sent.size() == 2);
    CHECK(sent[1].getData()[0] == 1);
}

// In the client interface RequestTimePlayed is /played's alone (chatframe.lua).
TEST_CASE("no key asks for the time played", "[replay][played]") {
    std::ifstream in(std::string(WOWEE_SOURCE_DIR) + "/src/ui/game_screen.cpp");
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    REQUIRE(text.size() > 1000);
    CHECK(text.find("requestPlayedTime") == std::string::npos);
}

// Quest 9340 under its zone's header, with 9387 before it: the interface counts
// the header as well.
TEST_CASE("a quest is named by its row in the log, headers counted", "[replay][quest]") {
    std::vector<std::pair<std::string, std::string>> events;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 0, 5), 9387}, {slotField(1, 0, 5), 9340}}));
    for (uint32_t id : {9387u, 9340u}) s.receive(questAnswer(id, "wotlk"));
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "QUEST_WATCH_UPDATE") events.emplace_back(name, args.empty() ? std::string() : args[0]);
    });
    auto* quests = s.handler().getQuestHandler();
    for (auto& q : quests->questLogRef()) {
        q.zoneOrSort = 3483;
        q.level = q.questId == 9387 ? 60 : 61;
    }
    CHECK(quests->questLogIndexOf(9387) == 2);
    CHECK(quests->questLogIndexOf(9340) == 3);
    CHECK(quests->questLogIndexOf(1) == 0);

    wowee::network::Packet kill(wowee::game::wireOpcode(Opcode::SMSG_QUESTUPDATE_ADD_KILL));
    kill.writeUInt32(9340);
    kill.writeUInt32(16927);
    kill.writeUInt32(2);
    kill.writeUInt32(8);
    kill.writeUInt64(0xF130004221000099ull);
    s.receive(kill);
    REQUIRE(events.size() == 1);
    CHECK(events[0].second == "3");

    // Folded away, they keep places behind what is shown.
    quests->collapsedQuestGroups().insert(3483);
    CHECK(quests->questLogRows().visible == 1);
    CHECK(quests->questLogIndexOf(9340) == 3);
    s.handler().setAddonEventCallback(nullptr);
}

// QUEST_WATCH_UPDATE (event 0x1e5, the auto-watch's cue) for an item objective
// comes only from an item push short of the count, after ERR_QUEST_ADD_ITEM; it
// came whenever the bags' count changed - at login for every quest whose items
// were carried.
TEST_CASE("only an item push short of the count is a watch update", "[replay][quest]") {
    constexpr uint64_t kItem = 0x40000000000000A1ull;
    std::vector<std::string> watched, lines;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 10120}}));
    s.receive(questAnswer(10120, "wotlk", 0, 28024, 3));
    wowee::network::Packet name(wowee::game::wireOpcode(Opcode::SMSG_ITEM_QUERY_SINGLE_RESPONSE));
    name.writeUInt32(28024);
    for (int i = 0; i < 3; ++i) name.writeUInt32(0);
    name.writeString("Kalynastachel");
    for (int i = 0; i < 3; ++i) name.writeString("");
    for (int i = 0; i < 160; ++i) name.writeUInt32(0);
    s.receive(name);
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>& args) {
        if (event == "QUEST_WATCH_UPDATE") watched.push_back(args.empty() ? std::string() : args[0]);
        if (event == "UI_INFO_MESSAGE" && !args.empty()) lines.push_back(args[0]);
    });
    // Carried already, as at a login: the count is taken, nothing watched.
    s.receive(UpdateObject().create(kItem, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 28024}, {UF::ITEM_FIELD_STACK_COUNT, 2}}));
    const uint16_t pack = wowee::game::fieldIndex(UF::PLAYER_FIELD_PACK_SLOT_1);
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                      {{pack, static_cast<uint32_t>(kItem)},
                                       {static_cast<uint16_t>(pack + 1), static_cast<uint32_t>(kItem >> 32)}}));
    REQUIRE(s.handler().countItemInBags(28024) == 2);
    CHECK(watched.empty());
    const auto push = [&](uint32_t count, uint32_t carried) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ITEM_PUSH_RESULT));
        p.writeUInt64(Session::kPlayerGuid);
        p.writeUInt32(0);
        p.writeUInt32(0);
        p.writeUInt32(1);
        p.writeUInt8(255);
        p.writeUInt32(23);
        p.writeUInt32(28024);
        p.writeUInt32(0);
        p.writeUInt32(0);
        p.writeUInt32(count);
        p.writeUInt32(carried);
        s.receive(p);
    };
    push(1, 3);  // 2 before, 3 wanted
    REQUIRE(watched.size() == 1);
    CHECK(watched[0] == std::to_string(s.handler().getQuestHandler()->questLogIndexOf(10120)));
    CHECK(lines.size() == 1);
    push(1, 4);  // 3 before: enough already
    CHECK(watched.size() == 1);
    s.handler().setAddonEventCallback(nullptr);
}

// No QUEST_WATCH_UPDATE for a quest joining the log, failing, timing out
// (0x196, 0x197) or completing without its EndText (0x198); a kill credit
// (0x199) has one.
TEST_CASE("a failed or new quest is no watch update", "[replay][quest]") {
    std::vector<std::string> watched;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>& args) {
        if (event == "QUEST_WATCH_UPDATE") watched.push_back(args.empty() ? std::string() : args[0]);
    });
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 9387}}));
    REQUIRE(questOf(s, 9387));
    CHECK(watched.empty());
    for (const Opcode op : {Opcode::SMSG_QUESTUPDATE_FAILED, Opcode::SMSG_QUESTUPDATE_FAILEDTIMER,
                            Opcode::SMSG_QUESTUPDATE_COMPLETE}) {
        wowee::network::Packet p(wowee::game::wireOpcode(op));
        p.writeUInt32(9387);
        s.receive(p);
    }
    CHECK(watched.empty());
    wowee::network::Packet kill(wowee::game::wireOpcode(Opcode::SMSG_QUESTUPDATE_ADD_KILL));
    for (const uint32_t v : {9387u, 16927u, 2u, 8u}) kill.writeUInt32(v);
    kill.writeUInt64(0xF130004221000099ull);
    s.receive(kill);
    CHECK(watched.size() == 1);
    s.handler().setAddonEventCallback(nullptr);
}

// The reward chosen on the frame was let go by every item answer that came in
// while a quest window was open.
TEST_CASE("only an item the quest window waits for is its news", "[replay][quest]") {
    int updates = 0;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        if (name == "QUEST_ITEM_UPDATE") ++updates;
    });
    // SMSG_ITEM_QUERY_SINGLE_RESPONSE as the client reads it, every number 0.
    const auto answer = [&](uint32_t entry) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ITEM_QUERY_SINGLE_RESPONSE));
        p.writeUInt32(entry);
        for (int i = 0; i < 3; ++i) p.writeUInt32(0);
        p.writeString("Item");
        for (int i = 0; i < 3; ++i) p.writeString("");
        for (int i = 0; i < 160; ++i) p.writeUInt32(0);
        s.receive(p);
    };
    // A reward page, opened with a gossip behind it: any window will do.
    wowee::network::Packet offer(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_OFFER_REWARD));
    offer.writeUInt64(0xF130000BEC00150Eull);
    offer.writeUInt32(9387);
    offer.writeString("Title");
    offer.writeString("Text");
    offer.writeUInt8(0);
    for (int i = 0; i < 60; ++i) offer.writeUInt32(0);
    s.receive(offer);
    REQUIRE(s.handler().isQuestOfferRewardOpen());

    auto* quests = s.handler().getQuestHandler();
    answer(25001);   // a comparison tooltip's
    CHECK(updates == 0);
    quests->awaitQuestItem(25002);
    answer(25002);
    CHECK(updates == 1);
    answer(25002);
    CHECK(updates == 1);
    s.handler().setAddonEventCallback(nullptr);
}

// Taken, dropped and taken again at its giver: the log had a title and a
// sentence, level 0, no zone and nothing to do - and the tracker a quest done.
TEST_CASE("a quest known already is whole when it is taken again", "[replay][quest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    auto* quests = s.handler().getQuestHandler();
    quests->addQuestToLocalLogIfMissing(10086, "Quest #10086", "");
    s.receive(questAnswer(10086, "wotlk", 0, 25802, 8));
    REQUIRE(questOf(s, 10086));
    REQUIRE(questOf(s, 10086)->level == 60);

    quests->questLogRef().clear();
    quests->addQuestToLocalLogIfMissing(10086, "Ich arbeite...", "Ein Satz.");
    const auto* q = questOf(s, 10086);
    REQUIRE(q);
    CHECK(q->title == kTitle);
    CHECK(q->level == 60);
    CHECK(q->description == kDetails);
    CHECK(q->itemObjectives[0].itemId == 25802);
    CHECK(wowee::game::questObjectiveCount(*q, wowee::game::questMet(s.handler(), *q, true)) == 1);
    CHECK_FALSE(q->complete);
}

TEST_CASE("a quest the server takes out of its slot is watched no more", "[replay][quest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 0, 5), 9387}, {slotField(1, 0, 5), 9340}}));
    s.handler().setQuestTracked(9387, true);
    s.handler().setQuestTracked(9340, true);
    REQUIRE(s.handler().getQuestWatchOrder().size() == 2);
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 0, 5), 0}}));
    CHECK(s.handler().getQuestWatchOrder() == std::vector<uint32_t>{9340});
}

TEST_CASE("a quest force-removed is said, and leaves the log by its slot", "[replay][quest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 0, 5), 9387}}));
    s.receive(questAnswer(9387, "wotlk"));
    REQUIRE(questOf(s, 9387));
    const auto saidTitle = [&] {
        size_t n = 0;
        for (const auto& m : s.handler().getChatHistory())
            if (m.message.find(kTitle) != std::string::npos) ++n;
        return n;
    };
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        if (name.rfind("QUEST", 0) == 0 || name == "UNIT_QUEST_LOG_CHANGED") events.push_back(name);
    });
    const size_t before = saidTitle();
    wowee::network::Packet removed(wowee::game::wireOpcode(Opcode::SMSG_QUEST_FORCE_REMOVE));
    removed.writeUInt32(9387);
    s.receive(removed);
    CHECK(saidTitle() == before + 1);
    CHECK(questOf(s, 9387));  // the packet alone takes nothing out
    CHECK(events.empty());
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 0, 5), 0}}));
    CHECK_FALSE(questOf(s, 9387));
    CHECK(std::count(events.begin(), events.end(), std::string("QUEST_LOG_UPDATE")) == 1);
    // A quest never queried has no title to say.
    wowee::network::Packet unknown(wowee::game::wireOpcode(Opcode::SMSG_QUEST_FORCE_REMOVE));
    unknown.writeUInt32(4711);
    const size_t chat = s.handler().getChatHistory().size();
    s.receive(unknown);
    CHECK(s.handler().getChatHistory().size() == chat);
}

TEST_CASE("quests without a zone stand under the client's own header", "[replay][quest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 0, 5), 8021}}));
    s.receive(questAnswer(8021, "wotlk"));  // its record names no zone
    const auto rows = s.handler().getQuestHandler()->questLogRows();
    REQUIRE(rows.rows.size() == 2);
    CHECK(rows.rows[0].headerTitle == "Missing header! (quest designers)");
}

// V800 (b): the client leaves a slot's quest out while the cache does not hold
// its record, so it is never shown at the end under the no-header row.
TEST_CASE("a quest is listed only once its record has come", "[replay][quest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 0, 5), 9387}}));
    s.receive(questAnswer(9387, "wotlk"));
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(1, 0, 5), 7810}}));
    auto* quests = s.handler().getQuestHandler();
    CHECK(questOf(s, 7810));  // held all the same
    CHECK(quests->questLogIndexOf(7810) == 0);
    CHECK(quests->questLogRows().rows.size() == 2);
    CHECK(quests->questLogRows().quests == 1);
    s.receive(questAnswer(7810, "wotlk"));
    CHECK(quests->questLogIndexOf(7810) == 3);
    CHECK(quests->questLogRows().quests == 2);
}

// The selection was a row: with a quest gone from above it, or a header folded
// away, it was another quest's.
TEST_CASE("the quest log's selection is a quest, wherever its row goes", "[replay][quest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 0, 5), 9387},
                                                             {slotField(1, 0, 5), 9340},
                                                             {slotField(2, 0, 5), 9360}}));
    for (uint32_t id : {9387u, 9340u, 9360u, 9399u}) s.receive(questAnswer(id, "wotlk"));
    auto& gh = s.handler();
    auto* quests = gh.getQuestHandler();
    for (auto& q : quests->questLogRef()) {
        q.zoneOrSort = 3483;
        q.level = q.questId == 9387 ? 60 : q.questId == 9340 ? 61 : 62;
    }
    CHECK(gh.getSelectedQuestLogIndex() == 0);
    CHECK(gh.getSelectedQuest() == nullptr);
    gh.selectQuestLogRow(3);
    REQUIRE(gh.getSelectedQuest() != nullptr);
    CHECK(gh.getSelectedQuest()->questId == 9340);
    CHECK(gh.getSelectedQuestLogIndex() == 3);
    // The one above it goes.
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 0, 5), 0}}));
    CHECK(gh.getSelectedQuestLogIndex() == 2);
    REQUIRE(gh.getSelectedQuest() != nullptr);
    CHECK(gh.getSelectedQuest()->questId == 9340);
    // One comes in above it.
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(3, 0, 5), 9399}}));
    for (auto& q : quests->questLogRef()) {
        if (q.questId != 9399) continue;
        q.zoneOrSort = 3483;
        q.level = 1;
    }
    CHECK(gh.getSelectedQuestLogIndex() == 3);
    CHECK(gh.getSelectedQuest()->questId == 9340);
    // A header's row leaves it as it is, one off the end clears it.
    gh.selectQuestLogRow(1);
    CHECK(gh.getSelectedQuest()->questId == 9340);
    // Folded away it is still the quest, in the place it has there.
    quests->collapsedQuestGroups().insert(3483);
    CHECK(gh.getSelectedQuest()->questId == 9340);
    CHECK(gh.getSelectedQuestLogIndex() == quests->questLogIndexOf(9340));
    quests->collapsedQuestGroups().clear();
    // Gone itself, it has no row any more.
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(1, 0, 5), 0}}));
    CHECK(gh.getSelectedQuestLogIndex() == 0);
    gh.selectQuestLogRow(99);
    CHECK(gh.getSelectedQuest() == nullptr);
}

// FIXER Q (quest review): GetQuestReward only sends the choice; the realm's
// QUEST_COMPLETE closes the frame, and a refused step closes it as well.
// QUEST_FINISHED came twice per turn-in, and a refusal left the frame up with
// an empty page.
TEST_CASE("the quest frame closes once, when the realm says so", "[replay][quest]") {
    Session s;
    s.setConnected(true);
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    int finished = 0;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        finished += name == "QUEST_FINISHED";
    });
    const auto offer = [&] {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_OFFER_REWARD));
        p.writeUInt64(0xF130000BEC00150Eull);
        p.writeUInt32(9387);
        p.writeString("Title");
        p.writeString("Text");
        p.writeUInt8(0);
        for (int i = 0; i < 60; ++i) p.writeUInt32(0);
        s.receive(p);
        REQUIRE(s.handler().isQuestOfferRewardOpen());
    };
    offer();
    s.handler().chooseQuestReward(0);
    CHECK(s.sent().of(Opcode::CMSG_QUESTGIVER_CHOOSE_REWARD).size() == 1);
    CHECK(finished == 0);
    wowee::network::Packet done(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_QUEST_COMPLETE));
    for (uint32_t v : {9387u, 0u, 0u, 0u, 0u, 0u, 0u}) done.writeUInt32(v);
    s.receive(done);
    // The client waits for the quest cache: closed once the quest is known.
    CHECK(finished == 0);
    CHECK(s.sent().of(Opcode::CMSG_QUEST_QUERY).size() >= 1);
    s.receive(questAnswer(9387, "wotlk"));
    CHECK(finished == 1);
    // Refused: the frame goes too.
    offer();
    wowee::network::Packet refused(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_QUEST_INVALID));
    refused.writeUInt32(1);
    s.receive(refused);
    CHECK(finished == 2);
    CHECK_FALSE(s.handler().isQuestOfferRewardOpen());
    s.handler().setAddonEventCallback(nullptr);
}

// The client says QUEST_FINISHED only with the giver held: a turn-in with no
// giver says nothing, and the frame closed after GetQuestReward (CloseQuest)
// lets the giver go itself - the turn-in after it says nothing more.
TEST_CASE("QUEST_FINISHED only lets go a held quest giver", "[replay][quest]") {
    Session s;
    s.setConnected(true);
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    int finished = 0;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        finished += name == "QUEST_FINISHED";
    });
    s.receive(questAnswer(9387, "wotlk"));
    const auto complete = [&] {
        wowee::network::Packet done(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_QUEST_COMPLETE));
        for (uint32_t v : {9387u, 0u, 0u, 0u, 0u, 0u, 0u}) done.writeUInt32(v);
        s.receive(done);
    };
    complete();
    CHECK(finished == 0);   // no giver held
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_OFFER_REWARD));
    p.writeUInt64(0xF130000BEC00150Eull);
    p.writeUInt32(9387);
    p.writeString("Title");
    p.writeString("Text");
    p.writeUInt8(0);
    for (int i = 0; i < 60; ++i) p.writeUInt32(0);
    s.receive(p);
    REQUIRE(s.handler().isQuestOfferRewardOpen());
    s.handler().chooseQuestReward(0);
    CHECK(finished == 0);
    s.handler().closeQuestGreeting();   // CloseQuest with no page up
    CHECK(finished == 1);
    complete();
    CHECK(finished == 1);
    s.handler().closeQuestGreeting();
    CHECK(finished == 1);
    s.handler().setAddonEventCallback(nullptr);
}

// The 'completed' line takes its title from the quest cache, so a quest that is
// not in the log is named as well.
TEST_CASE("a quest completed outside the log is named from the quest cache", "[replay][quest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    const auto named = [&] {
        size_t n = 0;
        for (const auto& m : s.handler().getChatHistory())
            if (m.message.find("Horde") != std::string::npos) ++n;
        return n;
    };
    const auto complete = [&] {
        wowee::network::Packet done(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_QUEST_COMPLETE));
        for (uint32_t v : {9387u, 0u, 0u, 0u, 0u, 0u, 0u}) done.writeUInt32(v);
        s.receive(done);
    };
    REQUIRE(questOf(s, 9387) == nullptr);
    complete();
    CHECK(named() == 0);   // nothing known of it: it waits for the cache
    s.receive(questAnswer(9387, "wotlk"));
    CHECK(named() == 1);   // told as the record arrives
    complete();
    CHECK(named() == 2);   // known now: at once
}

// A timer that has run out is marked failed by the client itself, named in chat
// and left out of the timers; the realm's FAILEDTIMER after it says nothing
// more.
TEST_CASE("a quest timer that runs out fails the quest in the log", "[replay][quest]") {
    std::vector<std::string> events;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    const auto now = static_cast<uint32_t>(std::time(nullptr));
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 9387}}));
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 4, 5), now + 100}}));
    s.receive(questAnswer(9387, "wotlk"));
    auto* quests = s.handler().getQuestHandler();
    REQUIRE(questOf(s, 9387));
    auto timers = quests->getQuestTimers();
    REQUIRE(timers.size() == 1);
    CHECK(timers[0].second >= 98);
    CHECK(timers[0].second <= 99);   // less the time now less one
    s.handler().setAddonEventCallback(
        [&](const std::string& name, const std::vector<std::string>&) { events.push_back(name); });
    quests->expireQuestTimers();
    CHECK(events.empty());
    CHECK_FALSE(questOf(s, 9387)->failedInLog());

    const size_t chat = s.handler().getChatHistory().size();
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 4, 5), now - 5}}));
    events.clear();
    CHECK(quests->getQuestTimers().empty());   // run out: not listed
    quests->expireQuestTimers();
    CHECK(questOf(s, 9387)->timerFailed);
    CHECK_FALSE(questOf(s, 9387)->failed);
    s.handler().raiseQueuedAddonEvents();   // the frame's end
    CHECK(std::count(events.begin(), events.end(), std::string("QUEST_LOG_UPDATE")) == 1);
    CHECK(s.handler().getChatHistory().size() == chat + 1);
    events.clear();
    quests->expireQuestTimers();   // once
    CHECK(events.empty());
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUESTUPDATE_FAILEDTIMER));
    p.writeUInt32(9387);
    s.receive(p);
    CHECK(s.handler().getChatHistory().size() == chat + 1);
    // Set again in the future, the timer runs anew.
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 1, 5), 0}, {slotField(0, 4, 5), now + 50}}));
    CHECK_FALSE(questOf(s, 9387)->failedInLog());
    CHECK(quests->getQuestTimers().size() == 1);
}

// The client leave a complete quest unmarked - complete by the log's own
// count, which needs the quest's record: an event quest here, met by the
// slot's bit.
TEST_CASE("a complete quest's timer does not fail it", "[replay][quest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    const auto now = static_cast<uint32_t>(std::time(nullptr));
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 9387}}));
    s.receive(questAnswer(9387, "wotlk"));
    s.handler().getQuestHandler()->questLogRef()[0].questFlags = 2;
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 1, 5), 1}, {slotField(0, 4, 5), now - 5}}));
    auto* quests = s.handler().getQuestHandler();
    REQUIRE(questOf(s, 9387));
    REQUIRE(questOf(s, 9387)->complete);
    quests->expireQuestTimers();
    CHECK_FALSE(questOf(s, 9387)->timerFailed);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUESTUPDATE_FAILEDTIMER));
    p.writeUInt32(9387);
    s.receive(p);
    CHECK_FALSE(questOf(s, 9387)->timerFailed);
}

// CMSG review 6: the log rebuild marks a cached quest whose timer has run out
// itself - silently, with every giver asked again - unless the server has
// failed it already (state 0x2).
TEST_CASE("the quest log rebuild marks a run-out timer", "[replay][quest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.setConnected(true);
    const auto now = static_cast<uint32_t>(std::time(nullptr));
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 9387}}));
    s.receive(questAnswer(9387, "wotlk"));
    auto* quests = s.handler().getQuestHandler();
    REQUIRE(questOf(s, 9387));
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 4, 5), now - 5}}));
    CHECK_FALSE(questOf(s, 9387)->failedInLog());   // a timer field alone runs no rebuild
    const auto asks = [&] { return s.sent().of(Opcode::CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY).size(); };
    const size_t chat = s.handler().getChatHistory().size();
    const size_t before = asks();
    quests->runQuestLogRebuild();
    CHECK(questOf(s, 9387)->timerFailed);
    CHECK(asks() == before + 1);
    CHECK(s.handler().getChatHistory().size() == chat);
    // Failed by the server: the rebuild leaves it.
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 1, 5), 2}}));
    const size_t after = asks();
    quests->runQuestLogRebuild();
    CHECK(asks() == after);
}

// T491: the client asks for the POIs of the log's quests that are in the quest
// cache and have no POI table entry, all in one packet; while quests it found
// uncached are awaited it does not run, and the last of them arriving runs it
// again. An answered quest - even one with no POI - is not asked for again.
TEST_CASE("quest POIs are asked for the log's cached, unanswered quests (T491)", "[replay][quest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.setConnected(true);
    auto* qh = s.handler().getQuestHandler();
    const auto queries = [&] { return s.sent().of(Opcode::CMSG_QUEST_POI_QUERY); };
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 0, 5), 9387}, {slotField(1, 0, 5), 9388}}));
    qh->flushQuestPoiQueries();
    CHECK(queries().empty());   // neither is cached yet
    s.receive(questAnswer(9387, "wotlk"));
    qh->flushQuestPoiQueries();
    CHECK(queries().empty());   // one still awaited
    s.receive(questAnswer(9388, "wotlk"));
    qh->flushQuestPoiQueries();
    REQUIRE(queries().size() == 1);
    auto first = queries().at(0);
    CHECK(first.readUInt32() == 2);
    CHECK(first.readUInt32() == 9387);
    CHECK(first.readUInt32() == 9388);
    qh->flushQuestPoiQueries();
    CHECK(queries().size() == 1);   // nothing owed
    // Both answered, 9388 with no POI at all.
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_QUEST_POI_QUERY_RESPONSE));
    answer.writeUInt32(2);
    answer.writeUInt32(9387);
    answer.writeUInt32(1);
    for (const uint32_t v : {1u, 0u, 1u, 9u, 0u, 0u, 0u, 1u, 0u, 0u}) answer.writeUInt32(v);
    answer.writeUInt32(9388);
    answer.writeUInt32(0);
    s.receive(answer);
    // A third quest, already in the cache: only it is asked for.
    s.receive(questAnswer(9389, "wotlk"));
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(2, 0, 5), 9389}}));
    qh->flushQuestPoiQueries();
    REQUIRE(queries().size() == 2);
    auto second = queries().at(1);
    CHECK(second.readUInt32() == 1);
    CHECK(second.readUInt32() == 9389);
    // The console's UpdatePOI: the icons emptied, then the same rebuild - every
    // cached quest of the log again, in slot order.
    qh->refreshQuestPois();
    REQUIRE(queries().size() == 3);
    auto third = queries().at(2);
    CHECK(third.readUInt32() == 3);
    CHECK(third.readUInt32() == 9387);
    CHECK(third.readUInt32() == 9388);
    CHECK(third.readUInt32() == 9389);
    CHECK(third.getRemainingSize() == 0);
}

// T570: the client asks for a quest the rebuild finds without a record - WoWee
// only waited for it, so a log quest never asked elsewhere held every later POI
// rebuild back until a relog.
TEST_CASE("the POI rebuild asks for an uncached log quest (T570)", "[replay][quest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    const auto asked = [&](uint32_t id) {
        size_t n = 0;
        for (auto p : s.sent().of(Opcode::CMSG_QUEST_QUERY))
            if (p.readUInt32() == id) ++n;
        return n;
    };
    s.setConnected(true);
    auto* qh = s.handler().getQuestHandler();
    // In the log, its query out and then forgotten (a force-remove notice
    // ends the wait for it, the slot stays): nothing more is owed for it.
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 0, 5), 9390}}));
    const size_t first = asked(9390);
    wowee::network::Packet removed(wowee::game::wireOpcode(Opcode::SMSG_QUEST_FORCE_REMOVE));
    removed.writeUInt32(9390);
    s.receive(removed);
    qh->flushQuestPoiQueries();
    CHECK(asked(9390) == first + 1);
    CHECK(s.sent().of(Opcode::CMSG_QUEST_POI_QUERY).empty());
    // Its answer runs the rebuild again, which now asks for its POIs.
    s.receive(questAnswer(9390, "wotlk"));
    qh->flushQuestPoiQueries();
    REQUIRE(s.sent().of(Opcode::CMSG_QUEST_POI_QUERY).size() == 1);
    auto poi = s.sent().of(Opcode::CMSG_QUEST_POI_QUERY).at(0);
    CHECK(poi.readUInt32() == 1);
    CHECK(poi.readUInt32() == 9390);
    CHECK(asked(9390) == first + 1);
}

// GetQuestResetTime with the clock's re-ask due runs the whole log rebuild,
// which sends CMSG_QUERY_TIME at its end - and does nothing at all while a
// quest record is awaited.
TEST_CASE("a due clock re-ask waits for the quest log rebuild", "[replay][quest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.setConnected(true);
    auto* qh = s.handler().getQuestHandler();
    const auto clockAsks = [&] { return s.sent().of(Opcode::CMSG_QUERY_TIME).size(); };
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 0, 5), 9387}}));
    qh->flushQuestPoiQueries();   // 9387 uncached: awaited
    const size_t before = clockAsks();
    wowee::network::Packet t(wowee::game::wireOpcode(Opcode::SMSG_QUERY_TIME_RESPONSE));
    t.writeUInt32(1700000000);
    t.writeUInt32(0);   // the reset is now: the re-ask due at once
    s.receive(t);
    s.handler().runQuestLogRebuildIfClockDue();
    CHECK(clockAsks() == before);   // a record still awaited
    s.receive(questAnswer(9387, "wotlk"));
    s.handler().runQuestLogRebuildIfClockDue();
    CHECK(clockAsks() == before + 1);
    CHECK(s.sent().of(Opcode::CMSG_QUEST_POI_QUERY).size() == 1);
    s.handler().runQuestLogRebuildIfClockDue();
    CHECK(clockAsks() == before + 1);   // asked once
}

// The log counts a quest met for itself, as GetQuestLogTitle,
// the leaderboard, the map, the gossip list and the timers ask it - not the
// slot's complete bit alone. Quest 9216 with 9 of 10 in the bags and the
// realm's bit set reads not met; the tenth makes it met, redrawn once.
TEST_CASE("the quest log counts a quest met for itself", "[replay][quest]") {
    using wowee::game::questMet;
    using wowee::game::questReadyToHandIn;
    constexpr uint64_t kItem = 0x40000000000000A1ull;
    constexpr uint32_t kQuest = 9216, kWanted = 22641;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    std::vector<std::string> events;
    s.handler().setAddonEventCallback(
        [&](const std::string& name, const std::vector<std::string>&) { events.push_back(name); });
    const auto updates = [&] {
        return std::count(events.begin(), events.end(), std::string("QUEST_LOG_UPDATE"));
    };
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, kQuest}}));
    // Before the record: never met, whatever the slot says.
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{slotField(0, 1, 5), 1}}));
    REQUIRE(questOf(s, kQuest));
    CHECK_FALSE(questMet(s.handler(), *questOf(s, kQuest), true));
    s.receive(UpdateObject().create(kItem, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, kWanted}, {UF::ITEM_FIELD_STACK_COUNT, 9}}));
    const uint16_t pack = wowee::game::fieldIndex(UF::PLAYER_FIELD_PACK_SLOT_1);
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                      {{pack, static_cast<uint32_t>(kItem)},
                                       {static_cast<uint16_t>(pack + 1), static_cast<uint32_t>(kItem >> 32)}}));
    // The record after the bags: counted from them as it comes.
    s.receive(questAnswer(kQuest, "wotlk", 0, kWanted, 10));
    const auto* q = questOf(s, kQuest);
    REQUIRE(q);
    REQUIRE(q->complete);
    CHECK(q->itemCounts.at(kWanted) == 9);
    CHECK_FALSE(questMet(s.handler(), *q, true));
    CHECK_FALSE(questReadyToHandIn(s.handler(), *q));
    CHECK(wowee::game::questObjectiveCount(*q, questMet(s.handler(), *q, true)) == 1);

    // The tenth: met, and the log redrawn once.
    auto before = updates();
    s.receive(UpdateObject().values(kItem, {{UF::ITEM_FIELD_STACK_COUNT, 10}}));
    q = questOf(s, kQuest);
    CHECK(q->itemCounts.at(kWanted) == 10);
    CHECK(questMet(s.handler(), *q, true));
    CHECK(questReadyToHandIn(s.handler(), *q));
    CHECK(updates() == before + 1);
    // Losing one while the realm's bit stays: short again, redrawn once.
    before = updates();
    s.receive(UpdateObject().values(kItem, {{UF::ITEM_FIELD_STACK_COUNT, 9}}));
    CHECK_FALSE(questMet(s.handler(), *questOf(s, kQuest), true));
    CHECK(updates() == before + 1);
    // Nothing that changes no count redraws nothing.
    before = updates();
    s.receive(UpdateObject().values(kItem, {{UF::ITEM_FIELD_STACK_COUNT, 9}}));
    CHECK(updates() == before);
    // No "objective complete" line of the client's own: only the realm's
    // SMSG_QUESTUPDATE_COMPLETE writes one.
    const size_t chat = s.handler().getChatHistory().size();
    s.receive(UpdateObject().values(kItem, {{UF::ITEM_FIELD_STACK_COUNT, 10}}));
    CHECK(s.handler().getChatHistory().size() == chat);
}

// What else the log's own count asks - the kill and object slots, the players
// slain, the money to hand over and both reputation objectives - and its two
// readings of a quest that requires nothing and of an exploration or event one.
TEST_CASE("the quest log's own count asks kills, money and reputation", "[replay][quest]") {
    using wowee::game::questMet;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181},
                   {UF::PLAYER_FIELD_COINAGE, 500}});
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 9387}}));
    {
        // RequiredMaxRepValue is the word after the second faction, word 10
        // of the answer (AzerothCore's GossipDef).
        const auto answer = questAnswer(9387, "wotlk");
        std::vector<uint8_t> words = answer.getData();
        const uint32_t maxRep = static_cast<uint32_t>(-42000);
        for (int i = 0; i < 4; ++i) words[40 + i] = static_cast<uint8_t>(maxRep >> (8 * i));
        s.receive(wowee::network::Packet(answer.getOpcode(), std::move(words)));
    }
    auto& q = s.handler().getQuestHandler()->questLogRef()[0];
    REQUIRE(q.questId == 9387);
    REQUIRE(q.level != 0);
    CHECK(q.repObjectiveValue2 == -42000);

    SECTION("nothing required") {
        q.complete = true;
        CHECK_FALSE(questMet(s.handler(), q, true));
        CHECK(questMet(s.handler(), q, false));
        CHECK(wowee::game::questReadyToHandIn(s.handler(), q));   // nothing to do but hand in
    }
    SECTION("exploration or event: the slot's bit") {
        q.questFlags = 4;
        CHECK_FALSE(questMet(s.handler(), q, true));
        q.complete = true;
        CHECK(questMet(s.handler(), q, true));
        q.timerFailed = true;
        CHECK_FALSE(questMet(s.handler(), q, true));
    }
    SECTION("kills, whatever the slot's bit") {
        q.killObjectives[0] = {3127, 5};
        q.killCounts[3127] = {4, 5};
        q.complete = true;
        CHECK_FALSE(questMet(s.handler(), q, true));
        q.killCounts[3127] = {5, 5};
        q.complete = false;
        CHECK(questMet(s.handler(), q, true));
    }
    SECTION("players slain") {
        q.playersSlain = 3;
        q.killCounts[0] = {2, 3};
        CHECK_FALSE(questMet(s.handler(), q, true));
        q.killCounts[0] = {3, 3};
        CHECK(questMet(s.handler(), q, true));
    }
    SECTION("money to hand over") {
        q.rewardMoney = -600;
        CHECK_FALSE(questMet(s.handler(), q, true));
        q.rewardMoney = -500;
        CHECK(questMet(s.handler(), q, true));
    }
    SECTION("reputation at least, the other at most") {
        auto& standings = s.handler().factionStandingsRef();
        q.repObjectiveFaction = 529;
        q.repObjectiveValue = 3000;
        standings[529] = 2999;
        CHECK_FALSE(questMet(s.handler(), q, true));
        standings[529] = 3000;
        CHECK(questMet(s.handler(), q, true));
        q.repObjectiveFaction2 = 87;
        q.repObjectiveValue2 = -3000;
        standings[87] = -2999;
        CHECK_FALSE(questMet(s.handler(), q, true));
        standings[87] = -3000;
        CHECK(questMet(s.handler(), q, true));
    }
}
