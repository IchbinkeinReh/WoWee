// What the interface's calls do through the Lua engine itself, with a client
// behind them. See game_replay.hpp.
#include <catch_amalgamated.hpp>

#include "addons/lua_api_helpers.hpp"
#include "addons/lua_engine.hpp"
#include "addons/lua_taint.hpp"
#include "core/app_clock.hpp"
#include "core/env.hpp"
#include "core/input.hpp"
#include "core/preview_dressing.hpp"
#include "game/dressing_room.hpp"
#include "game/inventory_handler.hpp"
#include "game/name_rules.hpp"
#include "game/player_display_flags.hpp"
#include "game/chat_gesture.hpp"
#include "game/chat_handler.hpp"
#include "game/client_text_copy.hpp"
#include "game/quest_handler.hpp"
#include "game/quest_link.hpp"
#include "game_replay.hpp"
#include "mcp/gate.hpp"
#include "pipeline/dbc_loader.hpp"
#include "rendering/animation/emote_registry.hpp"
#include "ui/framexml_emitter.hpp"
#include "ui/framexml_takeover.hpp"
#include "ui/window_manager.hpp"
#include "ui/widget_tree.hpp"
#include "ui/xml_parser.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <string>
#include <tuple>
#include <vector>
#include "test_temp.hpp"

using replay::Session;
using replay::UpdateObject;
using wowee::game::Opcode;
using wowee::game::UF;

namespace {

struct Interface {
    explicit Interface(Session& s) : session(s) {
        REQUIRE(engine.initialize());
        engine.setGameHandler(&s.handler());
        s.handler().setAddonEventCallback(
            [this](const std::string& event, const std::vector<std::string>& args) { engine.fireEvent(event, args); });
    }
    void run(const std::string& code) {
        INFO(code);
        const bool ok = engine.executeString(code);
        INFO(engine.lastError());
        REQUIRE(ok);
    }
    bool is(const std::string& expression) { return engine.evaluateBoolean(expression); }
    void layout() { engine.widgets().layout(1024.0f, 768.0f); }
    // The session outlives this and still fires events on its way out
    // (MIRROR_TIMER_STOP and others from onLeaveWorld): they must not reach
    // this engine once it is gone (ASan, stack-use-after-scope).
    ~Interface() { session.handler().setAddonEventCallback({}); }
    Interface(const Interface&) = delete;
    Interface& operator=(const Interface&) = delete;
    Session& session;
    wowee::addons::LuaEngine engine;
};

}  // namespace

// P50: the client asks the server of a row with 0x543 only; a holiday is opened
// as it stands.
TEST_CASE("a holiday opens without asking the server", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::game::Character self;
    self.guid = Session::kPlayerGuid;
    self.race = wowee::game::Race::BLOOD_ELF;
    s.handler().charactersRef().push_back(self);
    s.handler().setActiveCharacterGuid(self.guid);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CALENDAR_SEND_CALENDAR));
    const uint32_t november22 = (10u << 24) | (10u << 20) | (21u << 14);
    for (uint32_t v : {0u, 0u, 1290000000u, november22, 0u, 0u, 0u, 1u}) p.writeUInt32(v);
    for (uint32_t v : {404u, 0u, 0u, 7u, 3u}) p.writeUInt32(v);
    for (int i = 0; i < 26; ++i) p.writeUInt32(i == 0 ? november22 : 0u);
    for (int i = 0; i < 10; ++i) p.writeUInt32(i == 0 ? 24u : 0u);
    for (int i = 0; i < 10; ++i) p.writeUInt32(i == 0 ? 3u : 0u);
    p.writeString("Calendar_HarvestFestival");
    s.receive(p);
    ui.run("CalendarSetAbsMonth(11, 2010) seen = {} "
           "local f = CreateFrame('Frame') f:RegisterEvent('CALENDAR_OPEN_EVENT') "
           "f:SetScript('OnEvent', function(self, event, kind) seen[#seen + 1] = kind end) "
           "for i = 1, CalendarGetNumDayEvents(0, 22) do "
           "  local _, _, _, kind = CalendarGetDayEvent(0, 22, i) if kind == 'HOLIDAY' then row = i end end");
    REQUIRE(ui.is("row ~= nil"));
    const size_t sent = s.sent().all().size();
    ui.run("CalendarOpenEvent(0, 22, row)");
    CHECK(s.sent().all().size() == sent);
    CHECK(ui.is("#seen == 1 and seen[1] == 'HOLIDAY'"));
    CHECK(ui.is("(function() local o, d, i = CalendarGetEventIndex() return o == 0 and d == 22 and i == row end)()"));
    // Kept while another month is shown, whose days it is not among.
    ui.run("CalendarSetMonth(6)");
    CHECK(ui.is("(function() local o, d, i = CalendarGetEventIndex() return o == 0 and d == 0 and i == 0 end)()"));
    ui.run("CalendarSetMonth(-6)");
    CHECK(ui.is("(function() local o, d, i = CalendarGetEventIndex() return o == 0 and d == 22 and i == row end)()"));
    ui.run("CalendarCloseEvent()");
    CHECK(ui.is("(function() local o, d, i = CalendarGetEventIndex() return o == 0 and d == 0 and i == 0 end)()"));
}

// T574: GetTime is the live millisecond clock times 0.001 - whole milliseconds,
// not a value held for the frame.
TEST_CASE("GetTime answers whole milliseconds", "[replay][interface]") {
    Session s;
    Interface ui(s);
    CHECK(ui.is("(function() for i = 1, 50 do local t = GetTime() * 1000 "
                "if math.abs(t - math.floor(t + 0.5)) > 1e-6 then return false end end return true end)()"));
}

// T639: C_Timer is a 6.0 table the client does not have (no string of it in the
// client), so an addon testing for it takes its OnUpdate fallback.
TEST_CASE("there is no C_Timer, as in the client (T639)", "[replay][interface]") {
    Session s;
    Interface ui(s);
    CHECK(ui.is("C_Timer == nil"));
    CHECK(ui.is("_G['__WoweeTimerFrame'] == nil"));
}

// Nor a Minimap_Ping or a SLASH_RELOADUI1: the client has neither (it pings through
// Minimap:PingLocation).
TEST_CASE("no Minimap_Ping and no SLASH_RELOADUI1, as in the client", "[replay][interface]") {
    Session s;
    Interface ui(s);
    CHECK(ui.is("rawget(_G, 'Minimap_Ping') == nil"));
    CHECK(ui.is("rawget(_G, 'SLASH_RELOADUI1') == nil"));
    CHECK(ui.is("SLASH_RELOAD1 == '/reload'"));
}

// GetCVarDefault answers the default string a CVar was registered with, word
// for word.
TEST_CASE("GetCVarDefault answers the registered default string", "[replay][interface]") {
    Session s;
    Interface ui(s);
    CHECK(ui.is("GetCVarDefault('uiScale') == '1.0'"));
    CHECK(ui.is("GetCVarDefault('Sound_MasterVolume') == '1.0'"));
    CHECK(ui.is("GetCVarDefault('cameraDistanceMaxFactor') == '1.0'"));
    CHECK(ui.is("GetCVarDefault('particleDensity') == '1.0'"));
    CHECK(ui.is("GetCVarDefault('environmentDetail') == '1.0'"));
    CHECK(ui.is("GetCVarDefault('groundEffectDist') == '70.0'"));
    CHECK(ui.is("GetCVarDefault('cameraDistanceMax') == '15.0'"));
    CHECK(ui.is("GetCVarDefault('Sound_MusicVolume') == '0.4'"));
}

// P51: the wheel goes down the frames that take the wheel, to one with the
// script: a button over the list covers nothing. P52: and a scroll bar that is
// not shown is the handler's to leave alone.
TEST_CASE("the wheel reaches the list under its rows", "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.run(R"(
        local window = CreateFrame('Frame', nil, UIParent) window:SetAllPoints(UIParent)
        turned = 0
        list = CreateFrame('ScrollFrame', nil, window)
        list:SetPoint('BOTTOMLEFT', UIParent, 'BOTTOMLEFT', 100, 100) list:SetWidth(200) list:SetHeight(200)
        bar = CreateFrame('Slider', nil, list) bar:SetMinMaxValues(0, 100) bar:SetValue(0)
        bar:SetPoint('TOPRIGHT') bar:SetWidth(16) bar:SetHeight(200)
        list:EnableMouseWheel(true)
        list:SetScript('OnMouseWheel', function(self, delta)
            turned = turned + 1
            if not bar:IsVisible() then return end
            bar:SetValue(bar:GetValue() - delta * 10)
        end)
        local row = CreateFrame('Button', nil, window) row:EnableMouse(true) row:SetFrameLevel(20)
        row:SetPoint('BOTTOMLEFT', UIParent, 'BOTTOMLEFT', 100, 150) row:SetWidth(200) row:SetHeight(20)
        local mute = CreateFrame('Frame', nil, window) mute:EnableMouseWheel(true) mute:SetFrameLevel(30)
        mute:SetPoint('BOTTOMLEFT', UIParent, 'BOTTOMLEFT', 100, 100) mute:SetWidth(200) mute:SetHeight(200)
    )");
    ui.layout();
    const float scale = ui.engine.widgets().uiScale() > 0.0f ? ui.engine.widgets().uiScale() : 1.0f;
    const auto wheel = [&](float clicks) { return ui.engine.dispatchMouseWheel(150.0f * scale, 160.0f * scale, clicks); };
    CHECK(wheel(-1.0f));
    CHECK(ui.is("turned == 1"));
    CHECK_FALSE(ui.engine.dispatchMouseWheel(600.0f * scale, 600.0f * scale, -1.0f));
    // The bar has been seen moving, and glides from now on, while it shows.
    CHECK(wheel(-1.0f));
    CHECK(ui.is("turned == 1"));
    for (int i = 0; i < 200; ++i) ui.engine.dispatchOnUpdate(0.05f);
    ui.run("at = bar:GetValue() bar:Hide()");
    ui.layout();
    CHECK(wheel(-1.0f));
    for (int i = 0; i < 200; ++i) ui.engine.dispatchOnUpdate(0.05f);
    CHECK(ui.is("bar:GetValue() == at"));
    CHECK(ui.is("turned == 2"));
}

namespace {

// SMSG_ITEM_QUERY_SINGLE_RESPONSE as the client reads it, every number 0.
void answerItem(Session& s, uint32_t entry, const char* name, uint32_t sellPrice = 0) {
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ITEM_QUERY_SINGLE_RESPONSE));
    p.writeUInt32(entry);
    for (int i = 0; i < 3; ++i) p.writeUInt32(0);
    p.writeString(name);
    for (int i = 0; i < 3; ++i) p.writeString("");
    for (int i = 0; i < 160; ++i) p.writeUInt32(i == 5 ? sellPrice : 0);
    s.receive(p);
}

void rollsGorilla(Session& s) {
    s.handler().setRandomPropertyNameResolver(
        [](int32_t id) { return id == -24 ? std::string("of the Gorilla") : std::string(); });
    s.handler().setRandomStatResolver([](int32_t id, uint32_t) {
        std::vector<wowee::game::GameHandler::RandomStatBonus> out;
        if (id == -24) out.push_back({4, 17});  // strength
        return out;
    });
}

}  // namespace

// T425: GetItemInfo the client reads a link whole and names the item and its
// link with the link's property.
TEST_CASE("GetItemInfo of a link keeps what it rolled", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    rollsGorilla(s);
    answerItem(s, 12047, "Spectral Necklace");
    ui.run("n, l, _, _, _, _, _, _, _, tex = GetItemInfo('|cff1eff00|Hitem:12047:5:6:7:8:9:-24:35:80|h[x]|h|r')");
    CHECK(ui.is("n == 'Spectral Necklace of the Gorilla'"));
    CHECK(ui.is("strfind(l, 'item:12047:5:6:7:8:0:%-24:35:', 1) ~= nil"));
    CHECK(ui.is("strfind(l, '[Spectral Necklace of the Gorilla]', 1, true) ~= nil"));
    CHECK(ui.is("type(tex) == 'string'"));
    // An id or a link without a property: the plain name.
    CHECK(ui.is("GetItemInfo(12047) == 'Spectral Necklace'"));
    CHECK(ui.is("GetItemInfo('item:12047:0:0:0:0:0:0:0:80') == 'Spectral Necklace'"));
    CHECK(ui.is("strfind(select(2, GetItemInfo(12047)), 'item:12047:0:0:0:0:0:0:0:', 1) ~= nil"));
}

// T560: a name names an item only once an item object of it was made - a
// template merely cached is not found by its name, so '/cast Verderbnis' is the
// spell.
TEST_CASE("an item is found by its name only once its object was made (T560)", "[replay][interface]") {
    constexpr uint64_t kSword = 0x4000000000000C01ull, kEarly = 0x4000000000000C02ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    answerItem(s, 12782, "Verderbnis");
    REQUIRE(ui.is("GetItemInfo(12782) == 'Verderbnis'"));
    CHECK(ui.is("GetItemInfo('Verderbnis') == nil"));
    CHECK(s.handler().itemEntryByName("Verderbnis") == 0);
    s.receive(UpdateObject().create(kSword, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 12782}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    CHECK(ui.is("GetItemInfo('verderbnis') == 'Verderbnis'"));
    // Made before its template: filed once the template arrives.
    s.receive(UpdateObject().create(kEarly, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 7001}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    CHECK(s.handler().itemEntryByName("Alpha") == 0);
    answerItem(s, 7001, "Alpha");
    CHECK(s.handler().itemEntryByName("ALPHA") == 7001);
    // A name the spell list takes leaves the table.
    s.handler().forgetItemName("Verderbnis");
    CHECK(ui.is("GetItemInfo('Verderbnis') == nil"));
}

// GetItemInfo asks the cache without a callback: an item not cached answers
// nothing and is not queried. The tooltip builder asks with its callback, so a
// tooltip of it is.
TEST_CASE("GetItemInfo of an item not cached queries nothing; its tooltip does", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    const auto asked = [&] { return s.sent().of(Opcode::CMSG_ITEM_QUERY_SINGLE).size(); };
    CHECK(ui.is("GetItemInfo(12782) == nil"));
    CHECK(ui.is("GetItemInfo('item:12782:0:0:0:0:0:0:0:80') == nil"));
    CHECK(asked() == 0);
    ui.run("tip = CreateFrame('GameTooltip', 'PlayMissTip', UIParent) tip:SetOwner(UIParent, 'ANCHOR_NONE') "
           "tip:SetHyperlink('item:12782:0:0:0:0:0:0:0:80')");
    CHECK(asked() == 1);
    answerItem(s, 12782, "Verderbnis");
    CHECK(ui.is("GetItemInfo(12782) == 'Verderbnis'"));
}

// CMSG review 8: a group invite, a friend added and a chat line each mark their
// tutorial seen first: CMSG_TUTORIAL_FLAG 0x11 / 0x15 / 0x16, once.
// SetCurrentTitle wants a number.
TEST_CASE("an invite, a friend and a chat line mark their tutorials", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    const auto flags = [&] {
        std::vector<uint32_t> out;
        for (auto p : s.sent().of(Opcode::CMSG_TUTORIAL_FLAG)) out.push_back(p.readUInt32());
        return out;
    };
    ui.run("InviteUnit('Somebody')");
    ui.run("InviteUnit('Somebody')");
    CHECK(flags() == std::vector<uint32_t>{0x11});
    CHECK(s.sent().of(Opcode::CMSG_GROUP_INVITE).size() == 2);
    ui.run("AddFriend('Somebody')");
    CHECK(flags() == std::vector<uint32_t>{0x11, 0x15});
    ui.run("SendChatMessage('hi', 'SAY')");
    ui.run("SendChatMessage('again', 'SAY')");
    CHECK(flags() == std::vector<uint32_t>{0x11, 0x15, 0x16});
    CHECK(ui.is("not pcall(SetCurrentTitle)"));
}

// A count byte, then that many records, each read as the single answer's - a
// not-found id is the whole record.
TEST_CASE("an item answer of many is a count and then its records", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    answerItem(s, 7002, "Gone Soon");
    REQUIRE(ui.is("GetItemInfo(7002) == 'Gone Soon'"));
    // One whole record, exactly as long as the client reads it.
    const auto record = [](wowee::network::Packet& p, uint32_t entry, const char* name) {
        p.writeUInt32(entry);
        for (int i = 0; i < 3; ++i) p.writeUInt32(0);
        p.writeString(name);
        for (int i = 0; i < 3; ++i) p.writeString("");
        for (int i = 0; i < 71; ++i) p.writeUInt32(0);
        p.writeString("");  // description
        for (int i = 0; i < 29; ++i) p.writeUInt32(0);
    };
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ITEM_QUERY_MULTIPLE_RESPONSE));
    p.writeUInt8(3);
    record(p, 7001, "Alpha");
    p.writeUInt32(7002u | 0x80000000u);
    record(p, 7003, "Gamma");
    s.receive(p);
    CHECK(ui.is("GetItemInfo(7001) == 'Alpha'"));
    CHECK(ui.is("GetItemInfo(7002) == nil"));
    CHECK(ui.is("GetItemInfo(7003) == 'Gamma'"));
}

// A gossip quest with icon 3 or 4 is active, any other icon available - the
// counts and the lists split them alike.
TEST_CASE("the gossip quest lists split by icons 3 and 4", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::network::Packet gossip(wowee::game::wireOpcode(Opcode::SMSG_GOSSIP_MESSAGE));
    gossip.writeUInt64(0xF130000BEC00150Full);
    for (uint32_t v : {0u, 1u, 0u}) gossip.writeUInt32(v);
    const std::pair<uint32_t, const char*> quests[] = {{2, "Offered"}, {3, "Taken"}, {4, "Taken too"}, {0, "Plain"}};
    gossip.writeUInt32(4);
    uint32_t id = 900;
    for (const auto& [icon, title] : quests) {
        for (uint32_t v : {id++, icon, 10u, 0u}) gossip.writeUInt32(v);
        gossip.writeUInt8(0);
        gossip.writeString(title);
    }
    s.receive(gossip);
    CHECK(ui.is("GetNumGossipAvailableQuests() == 2"));
    CHECK(ui.is("GetNumGossipActiveQuests() == 2"));
    CHECK(ui.is("select(6, GetGossipAvailableQuests()) == 'Plain'"));
    CHECK(ui.is("select(5, GetGossipActiveQuests()) == 'Taken too'"));
    CHECK(ui.is("select('#', GetGossipAvailableQuests()) == 10"));
    CHECK(ui.is("select('#', GetGossipActiveQuests()) == 8"));
}

// An option asks GOSSIP_CONFIRM (position, box text, price) only when it has a
// box text - the client keeps no pointer for an empty one; a price alone asks
// nothing.
TEST_CASE("SelectGossipOption asks only for an option with a box text", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::PLAYER_FIELD_COINAGE, 100000}});
    Interface ui(s);
    s.setConnected(true);
    wowee::network::Packet gossip(wowee::game::wireOpcode(Opcode::SMSG_GOSSIP_MESSAGE));
    gossip.writeUInt64(0xF130000BEC00150Full);
    gossip.writeUInt32(0);
    gossip.writeUInt32(1);
    gossip.writeUInt32(2);
    const std::pair<uint32_t, const char*> opts[] = {{500, ""}, {700, "Sicher?"}};
    uint32_t id = 0;
    for (const auto& [money, box] : opts) {
        gossip.writeUInt32(id++);
        gossip.writeUInt8(0);
        gossip.writeUInt8(0);
        gossip.writeUInt32(money);
        gossip.writeString("Option");
        gossip.writeString(box);
    }
    gossip.writeUInt32(0);
    s.receive(gossip);
    ui.run("asked = {} local f = CreateFrame('Frame') f:RegisterEvent('GOSSIP_CONFIRM') "
           "f:SetScript('OnEvent', function(self, e, i, text, cost) asked[#asked + 1] = i .. '|' .. text .. '|' .. cost end)");
    ui.run("SelectGossipOption(2)");
    CHECK(ui.is("#asked == 1"));
    CHECK(ui.is("asked[1] == '2|Sicher?|700'"));
    ui.run("SelectGossipOption(1)");
    CHECK(ui.is("#asked == 1"));
}

// An active gossip quest's isComplete is its log slot's
// complete flag or its finished state - never the icon, which a 3.3.5
// server sends as 4 for finished and unfinished alike. A quest with nothing to
// do but hand it in is ready (found by AG in code).
TEST_CASE("GetGossipActiveQuests asks the quest log whether a quest is done", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto* quests = s.handler().getQuestHandler();
    for (uint32_t id : {901u, 902u, 903u}) quests->addQuestToLocalLogIfMissing(id, "Quest", "");
    for (auto& q : quests->questLogRef()) {
        if (q.questId == 901 || q.questId == 902) {
            q.killObjectives[0].npcOrGoId = 299;
            q.killObjectives[0].required = 8;
            // Counted by the log itself: 901 has its eight, 902 seven
            // with the realm's bit set all the same.
            q.killCounts[299] = {q.questId == 901 ? 8u : 7u, 8u};
        }
        q.complete = q.questId == 901 || q.questId == 902;
        q.level = 10;
    }
    wowee::network::Packet gossip(wowee::game::wireOpcode(Opcode::SMSG_GOSSIP_MESSAGE));
    gossip.writeUInt64(0xF130000BEC00150Full);
    for (uint32_t v : {0u, 1u, 0u}) gossip.writeUInt32(v);
    gossip.writeUInt32(4);
    for (uint32_t id : {901u, 902u, 903u, 904u}) {
        for (uint32_t v : {id, 4u, 10u, 0u}) gossip.writeUInt32(v);
        gossip.writeUInt8(0);
        gossip.writeString("Taken");
    }
    s.receive(gossip);
    REQUIRE(ui.is("select('#', GetGossipActiveQuests()) == 16"));
    CHECK(ui.is("select(4, GetGossipActiveQuests()) == 1"));
    CHECK(ui.is("select(8, GetGossipActiveQuests()) == nil"));
    CHECK(ui.is("select(12, GetGossipActiveQuests()) == 1"));
    CHECK(ui.is("select(16, GetGossipActiveQuests()) == nil"));
}

// A WotLK SMSG_QUEST_QUERY_RESPONSE with a title only: the quest's record in the
// cache, without which the log does not list it.
static wowee::network::Packet questRecordAnswer(uint32_t questId) {
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUEST_QUERY_RESPONSE));
    for (int i = 0; i < 65; ++i) p.writeUInt32(i == 0 ? questId : i == 1 ? 2u : i == 2 ? 20u : 0u);
    for (const char* text : {"Quest", "", "", "", ""}) p.writeString(text);
    for (int i = 0; i < 16 + 12; ++i) p.writeUInt32(0);
    for (int i = 0; i < 4; ++i) p.writeString("");
    return p;
}

// GetQuestLogTitle's isComplete is the log's own count, and so are GetNumQuestLeaderBoards' sentence and
// the tooltip's requirements: a quest the realm calls complete with a kill
// short is not, and one that requires nothing never is.
TEST_CASE("GetQuestLogTitle's complete is the log's own count", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80}});
    Interface ui(s);
    auto* quests = s.handler().getQuestHandler();
    for (uint32_t id : {921u, 922u}) quests->addQuestToLocalLogIfMissing(id, "Quest", "");
    for (uint32_t id : {921u, 922u}) s.receive(questRecordAnswer(id));
    for (auto& q : quests->questLogRef()) {
        q.complete = true;
        if (q.questId == 921) {
            q.killObjectives[0] = {3127, 5};
            q.killCounts[3127] = {4, 5};
        }
    }
    const char* read = "done = {} for i = 1, GetNumQuestLogEntries() do "
                       "local _, _, _, _, h, _, c, _, id = GetQuestLogTitle(i) "
                       "if not h then done[id] = c or 0 end end";
    ui.run(read);
    CHECK(ui.is("done[921] == 0"));   // a kill short
    CHECK(ui.is("done[922] == 0"));   // requires nothing
    for (auto& q : quests->questLogRef()) {
        if (q.questId == 921) q.killCounts[3127] = {5, 5};
        else q.questFlags = 2;        // an event quest: the slot's bit
    }
    ui.run(read);
    CHECK(ui.is("done[921] == 1 and done[922] == 1"));
}

// T449: the client takes the level - the player's UNIT_FIELD_LEVEL for a quest
// of level -1.
TEST_CASE("GetQuestLogTitle answers a level -1 quest at the player's level", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80}});
    Interface ui(s);
    auto* quests = s.handler().getQuestHandler();
    for (uint32_t id : {911u, 912u}) quests->addQuestToLocalLogIfMissing(id, "Quest", "");
    for (uint32_t id : {911u, 912u}) s.receive(questRecordAnswer(id));
    for (auto& q : quests->questLogRef()) q.level = q.questId == 911 ? -1 : 78;
    ui.run("levels = {} for i = 1, GetNumQuestLogEntries() do local t, l, _, _, h, _, _, _, id = GetQuestLogTitle(i) "
           "if not h then levels[id] = l end end");
    CHECK(ui.is("levels[911] == 80 and levels[912] == 78"));
    // GetQuestLink makes the same substitution.
    ui.run("links = {} for i = 1, GetNumQuestLogEntries() do local _, _, _, _, h, _, _, _, id = GetQuestLogTitle(i) "
           "if not h then links[id] = GetQuestLink(i) end end");
    CHECK(ui.is("links[911]:find('Hquest:911:80|h', 1, true) ~= nil"));
    CHECK(ui.is("links[912]:find('Hquest:912:78|h', 1, true) ~= nil"));
}

// GetAbandonQuestName reads the quest cache's record of the quest
// SetAbandonQuest named, not the log - it answers after the quest left it.
TEST_CASE("GetAbandonQuestName answers from the quest cache", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80}});
    Interface ui(s);
    auto* quests = s.handler().getQuestHandler();
    CHECK(ui.is("GetAbandonQuestName() == nil"));
    quests->addQuestToLocalLogIfMissing(921, "Quest", "");
    s.receive(questRecordAnswer(921));
    ui.run("for i = 1, GetNumQuestLogEntries() do local _, _, _, _, h, _, _, _, id = GetQuestLogTitle(i) "
           "if not h and id == 921 then SelectQuestLogEntry(i) end end SetAbandonQuest()");
    CHECK(ui.is("GetAbandonQuestName() == 'Quest'"));
    auto& log = quests->questLogRef();
    log.erase(std::remove_if(log.begin(), log.end(), [](const auto& q) { return q.questId == 921; }), log.end());
    CHECK(ui.is("GetAbandonQuestName() == 'Quest'"));
}

// P56: the client gives the tooltip the attachment's property and seed, as
// every tooltip of an item is given what it rolled.
TEST_CASE("a letter's attachment is named and read with what it rolled", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    rollsGorilla(s);
    answerItem(s, 12047, "Spectral Necklace");
    // SMSG_MAIL_LIST_RESULT as WorldSession::HandleGetMailList writes it.
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_MAIL_LIST_RESULT));
    p.writeUInt32(1);
    p.writeUInt8(1);
    wowee::network::Packet m;
    m.writeUInt32(501);
    m.writeUInt8(0);
    m.writeUInt64(0x77);
    for (uint32_t v : {0u, 0u, 41u, 0u, 0u}) m.writeUInt32(v);
    m.writeFloat(29.0f);
    m.writeUInt32(0);
    m.writeString("[Spectral Necklace of the Gorilla]");
    m.writeString("");
    m.writeUInt8(1);
    m.writeUInt8(0);
    m.writeUInt32(9001);
    m.writeUInt32(12047);
    for (uint32_t e : {111u, 0u, 3001u, 3002u, 3003u, 0u, 0u}) {
        m.writeUInt32(e);
        m.writeUInt32(0);
        m.writeUInt32(0);
    }
    m.writeUInt32(static_cast<uint32_t>(-24));
    m.writeUInt32(35);
    for (uint32_t v : {1u, 0u, 0u, 0u}) m.writeUInt32(v);
    m.writeUInt8(0);
    p.writeUInt16(static_cast<uint16_t>(m.getData().size() + 2));
    p.writeBytes(m.getData().data(), m.getData().size());
    s.receive(p);
    REQUIRE(ui.is("GetInboxNumItems() == 1"));
    CHECK(ui.is("GetInboxItem(1, 1) == 'Spectral Necklace of the Gorilla'"));
    CHECK(ui.is("strfind(GetInboxItemLink(1, 1), 'item:12047:111:3001:3002:3003:0:%-24:35:') ~= nil"));
    ui.run("tip = CreateFrame('GameTooltip', 'PlayTip', UIParent) "
           "tip:SetOwner(UIParent, 'ANCHOR_NONE') tip:SetInboxItem(1, 1)");
    const auto tip = [&] {
        std::string out;
        const auto* w = ui.engine.widgets().findByName("PlayTip");
        REQUIRE(w);
        for (const auto& line : w->tooltipLines) out += line.left + "|";
        return out;
    };
    INFO(tip());
    CHECK(tip().find("Spectral Necklace of the Gorilla|") == 0);
    CHECK(tip().find("17") != std::string::npos);
    // The same by a link in the chat, however its suffix is written.
    for (const char* suffix : {"-24", "65512"}) {
        ui.run(std::string("tip:ClearLines() tip:SetHyperlink('item:12047:0:0:0:0:0:") + suffix + ":35:80')");
        CHECK(tip().find("Spectral Necklace of the Gorilla|") == 0);
    }
    ui.run("tip:ClearLines() tip:SetHyperlink('item:12047:0:0:0:0:0:0:0:80')");
    CHECK(tip().find("Gorilla") == std::string::npos);
    // And one rolled for.
    ui.run("local f = CreateFrame('Frame') f:RegisterEvent('START_LOOT_ROLL') "
           "f:SetScript('OnEvent', function(self, event, id) rollId = tonumber(id) end)");
    wowee::network::Packet roll(wowee::game::wireOpcode(Opcode::SMSG_LOOT_START_ROLL));
    roll.writeUInt64(0xF130000BEC00150Eull);
    for (uint32_t v : {s.handler().getCurrentMapId(), 0u, 12047u, 35u, static_cast<uint32_t>(-24), 1u, 60000u})
        roll.writeUInt32(v);
    roll.writeUInt8(0x07);
    s.receive(roll);
    REQUIRE(ui.is("rollId ~= nil"));
    CHECK(ui.is("strfind(GetLootRollItemLink(rollId), ':%-24:35:.*Gorilla') ~= nil"));
    CHECK(ui.is("select(2, GetLootRollItemInfo(rollId)) == 'Spectral Necklace of the Gorilla'"));
    // FIXER Q: the vote mask (0x07: pass, need, greed) gates the answer:
    // disenchant goes nowhere and the window stays.
    ui.run("cancelled = nil looted = {} local g = CreateFrame('Frame') g:RegisterEvent('CANCEL_LOOT_ROLL') "
           "g:RegisterEvent('CHAT_MSG_LOOT') g:SetScript('OnEvent', function(self, event, a) "
           "if event == 'CANCEL_LOOT_ROLL' then cancelled = tonumber(a) else looted[#looted + 1] = a end end)");
    ui.run("RollOnLoot(rollId, 3)");
    CHECK(s.sent().of(Opcode::CMSG_LOOT_ROLL).empty());
    CHECK(ui.is("cancelled == nil"));
    // Passed: sent once, the window down, but the roll still answers until it is decided.
    ui.run("RollOnLoot(rollId, 0)");
    CHECK(s.sent().of(Opcode::CMSG_LOOT_ROLL).size() == 1);
    CHECK(ui.is("cancelled == rollId"));
    CHECK(ui.is("select(2, GetLootRollItemInfo(rollId)) == 'Spectral Necklace of the Gorilla'"));
    ui.run("RollOnLoot(rollId, 0)");
    CHECK(s.sent().of(Opcode::CMSG_LOOT_ROLL).size() == 1);
    // All passed: the line's link carries the property and the seed, and the roll is gone.
    wowee::network::Packet passed(wowee::game::wireOpcode(Opcode::SMSG_LOOT_ALL_PASSED));
    passed.writeUInt64(0xF130000BEC00150Eull);
    // The property before the seed here, unlike START_ROLL.
    for (uint32_t v : {0u, 12047u, static_cast<uint32_t>(-24), 35u}) passed.writeUInt32(v);
    s.receive(passed);
    CHECK(ui.is("#looted == 1 and strfind(looted[1], 'item:12047:0:0:0:0:0:%-24:35:') ~= nil "
                "and strfind(looted[1], 'Gorilla') ~= nil"));
    CHECK(ui.is("GetLootRollItemInfo(rollId) == nil"));
    // And in a loot window: named and linked with what it rolled.
    s.receive(UpdateObject().create(0xF130000BEC00150Full, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 0}, {UF::UNIT_FIELD_MAXHEALTH, 100}}, false));
    s.handler().lootTarget(0xF130000BEC00150Full);  // asked for, in sight
    wowee::network::Packet loot(wowee::game::wireOpcode(Opcode::SMSG_LOOT_RESPONSE));
    loot.writeUInt64(0xF130000BEC00150Full);
    loot.writeUInt8(1);
    loot.writeUInt32(0);
    loot.writeUInt8(1);
    loot.writeUInt8(0);
    for (uint32_t v : {12047u, 1u, 0u, 35u, static_cast<uint32_t>(-24)}) loot.writeUInt32(v);
    loot.writeUInt8(0);
    s.receive(loot);
    REQUIRE(ui.is("GetNumLootItems() == 1"));
    CHECK(ui.is("select(2, GetLootSlotInfo(1)) == 'Spectral Necklace of the Gorilla'"));
    CHECK(ui.is("strfind(GetLootSlotLink(1), 'item:12047:0:0:0:0:0:%-24:35:.*Gorilla') ~= nil"));
}

// The OBJECT_FIELD_ENTRY watcher: a unit made another creature takes the cached
// record at once (name, UNIT_NAME_UPDATE, then UNIT_CLASSIFICATION_CHANGED), or
// asks for it.
TEST_CASE("a creature turned into another takes that one's record", "[replay][interface]") {
    constexpr uint64_t kMob = 0xF130000064000123ull;
    Session s;
    s.setConnected(true);
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const auto answer = [&](uint32_t entry, const char* name) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CREATURE_QUERY_RESPONSE));
        p.writeUInt32(entry);
        p.writeString(name);
        for (int i = 0; i < 5; ++i) p.writeString("");
        for (uint32_t v : {0u, 0u, 0u, 0u, 0u, 0u, 2405u, 0u, 0u, 0u}) p.writeUInt32(v);
        for (int i = 0; i < 20; ++i) p.writeUInt32(0);
        s.receive(p);
    };
    s.receive(UpdateObject().create(kMob, wowee::game::ObjectType::UNIT,
                                    {{UF::OBJECT_FIELD_ENTRY, 100}, {UF::UNIT_FIELD_HEALTH, 10},
                                     {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    answer(100, "Before");
    answer(200, "After");
    s.handler().setTarget(kMob);
    ui.run("seen = '' local f = CreateFrame('Frame') f:RegisterEvent('UNIT_NAME_UPDATE') "
           "f:RegisterEvent('UNIT_CLASSIFICATION_CHANGED') "
           "f:SetScript('OnEvent', function(_, e, u) if u == 'target' then seen = seen .. e .. ';' end end)");
    REQUIRE(ui.is("UnitName('target') == 'Before'"));
    s.receive(UpdateObject().values(kMob, {{UF::OBJECT_FIELD_ENTRY, 200}}));
    CHECK(ui.is("UnitName('target') == 'After'"));
    CHECK(ui.is("seen == 'UNIT_NAME_UPDATE;UNIT_CLASSIFICATION_CHANGED;'"));
    // One not known yet is asked for.
    const auto asked = [&](uint32_t entry) {
        for (auto q : s.sent().of(Opcode::CMSG_CREATURE_QUERY)) {
            q.setReadPos(0);
            if (q.readUInt32() == entry) return true;
        }
        return false;
    };
    CHECK_FALSE(asked(300));
    s.receive(UpdateObject().values(kMob, {{UF::OBJECT_FIELD_ENTRY, 300}}));
    CHECK(asked(300));
    answer(300, "Third");
    CHECK(ui.is("UnitName('target') == 'Third'"));
}

// SMSG_VOICE_CHAT_STATUS sets what IsVoiceChatAllowedByServer answers, with
// VOICE_CHAT_ENABLED_UPDATE on a change only.
TEST_CASE("the realm's voice chat status is kept and told on a change", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("told = 0 local f = CreateFrame('Frame') f:RegisterEvent('VOICE_CHAT_ENABLED_UPDATE') "
           "f:SetScript('OnEvent', function() told = told + 1 end)");
    const auto status = [&](uint8_t on) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_VOICE_CHAT_STATUS));
        p.writeUInt8(on);
        s.receive(p);
    };
    CHECK(ui.is("IsVoiceChatAllowedByServer() == nil"));
    status(1);
    CHECK(ui.is("IsVoiceChatAllowedByServer() == 1 and told == 1"));
    status(1);
    CHECK(ui.is("told == 1"));
    status(0);
    CHECK(ui.is("IsVoiceChatAllowedByServer() == nil and told == 2"));
}

// P54: GetCompanionInfo answers the creature, and SetCreature shows it once its
// template is known.
TEST_CASE("a model frame shows the creature it is given once that is known", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("model = CreateFrame('PlayerModel', 'PlayModel', UIParent) model:SetCreature(4269)");
    auto* w = ui.engine.widgets().findByName("PlayModel");
    REQUIRE(w);
    const auto shown = [&] {
        return w->shownDisplay([&](uint32_t entry) { return s.handler().getCreatureDisplayIdForEntry(entry); });
    };
    CHECK(shown() == 0);
    CHECK_FALSE(s.sent().of(Opcode::CMSG_CREATURE_QUERY).empty());
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CREATURE_QUERY_RESPONSE));
    p.writeUInt32(4269);
    p.writeString("Chestnut Mare");
    for (int i = 0; i < 5; ++i) p.writeString("");
    for (uint32_t v : {0u, 0u, 0u, 0u, 0u, 0u, 2405u, 0u, 0u, 0u}) p.writeUInt32(v);
    for (int i = 0; i < 20; ++i) p.writeUInt32(0);
    s.receive(p);
    CHECK(shown() == 2405);
    // Known now, it is shown at once; the stable's paperdoll takes its place.
    ui.run("model:SetCreature(4270)");
    CHECK(shown() == 0);
    ui.run("model:SetCreature(4269)");
    CHECK(shown() == 2405);
}

// P55: the client describes the item by its object, not by its template - without what it is
// bound to and how worn it is, as its tenth argument says.
TEST_CASE("the socketing window describes the item itself", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    rollsGorilla(s);
    answerItem(s, 24021, "Light-Touched Breastplate");
    constexpr uint64_t kPlate = 0x4000000000000777ull;
    wowee::game::ItemDef item;
    item.guid = kPlate;
    item.itemId = 24021;
    item.soulbound = true;
    item.curDurability = 120;
    item.maxDurability = 135;
    item.randomPropertyId = -24;
    s.handler().getInventory().setBackpackSlot(3, item);
    s.handler().onlineItemsRef()[kPlate].entry = 24021;
    s.handler().openSocketing(kPlate);
    REQUIRE(s.handler().getSocketItemId() == 24021);
    ui.run("ITEM_SOULBOUND = 'Soulbound' DURABILITY_TEMPLATE = 'Durability %d / %d' "
           "tip = CreateFrame('GameTooltip', 'PlayTip', UIParent) "
           "tip:SetOwner(UIParent, 'ANCHOR_NONE') tip:SetSocketedItem()");
    std::string all;
    const auto* w = ui.engine.widgets().findByName("PlayTip");
    REQUIRE(w);
    for (const auto& line : w->tooltipLines) all += line.left + "|";
    INFO(all);
    CHECK(all.find("Light-Touched Breastplate of the Gorilla|") == 0);
    CHECK(all.find("Soulbound|") == std::string::npos);
    CHECK(all.find("120") == std::string::npos);
}

// T282: the enchants' walk of the client's handler is before the price, which FrameXML hangs on
// the last line there is then; what an item rolled came after it, and after OnTooltipSetItem.
TEST_CASE("what an item rolled is before its price", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    rollsGorilla(s);
    answerItem(s, 24021, "Light-Touched Breastplate", 163793);
    wowee::game::ItemDef item;
    item.guid = 0x4000000000000777ull;
    item.itemId = 24021;
    item.name = "Light-Touched Breastplate";
    item.stackCount = 1;
    item.randomPropertyId = -24;
    s.handler().getInventory().setBackpackSlot(3, item);
    s.handler().onlineItemsRef()[item.guid].entry = 24021;
    ui.run("ITEM_MOD_STRENGTH = '%c%d Strength' tip = CreateFrame('GameTooltip', 'PlayRollTip', UIParent) "
           "tip:SetOwner(UIParent, 'ANCHOR_NONE') "
           "tip:SetScript('OnTooltipAddMoney', function(self, m) money, lines = m, self:NumLines() end) "
           "tip:SetScript('OnTooltipSetItem', function(self) ended = self:NumLines() end) ");
    const auto* w = ui.engine.widgets().findByName("PlayRollTip");
    REQUIRE(w);
    const auto text = [&] {
        std::string all;
        for (const auto& line : w->tooltipLines) all += line.left + "|";
        return all;
    };
    for (const char* shown : {"tip:SetBagItem(0, 4)", "tip:SetHyperlink('item:24021:0:0:0:0:0:-24:35')"}) {
        ui.run(std::string("money, lines, ended = nil tip:SetOwner(UIParent, 'ANCHOR_NONE') ") + shown);
        INFO(shown << " " << text());
        CHECK(text().find("Light-Touched Breastplate of the Gorilla|") == 0);
        CHECK(text().find("17 Strength|") != std::string::npos);
        CHECK(ui.is("money == 163793 and lines == tip:NumLines() and ended == lines"));
    }
    // A second time it is named once, and another item is not.
    ui.run("tip:SetBagItem(0, 4) tip:SetBagItem(0, 4)");
    CHECK(text().find("of the Gorilla of") == std::string::npos);
    answerItem(s, 24022, "Scale Leggings", 5);
    ui.run("tip:SetOwner(UIParent, 'ANCHOR_NONE') tip:SetHyperlink('item:24022:0:0:0:0:0:0:0')");
    CHECK(text().find("Scale Leggings|") == 0);
    CHECK(text().find("Strength") == std::string::npos);
}

// T525: the client prices an item unless its refund line was drawn, whichever setter
// asked - the socketing pane included.
TEST_CASE("an item that can be handed back shows no price", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    answerItem(s, 24021, "Light-Touched Breastplate", 163793);
    wowee::game::ItemDef item;
    item.guid = 0x4000000000000778ull;
    item.itemId = 24021;
    item.name = "Light-Touched Breastplate";
    item.stackCount = 1;
    s.handler().getInventory().setBackpackSlot(3, item);
    s.handler().onlineItemsRef()[item.guid].entry = 24021;
    ui.run("REFUND_TIME_REMAINING = 'Refund within %s' tip = CreateFrame('GameTooltip', 'PlayRefundTip', UIParent) "
           "tip:SetScript('OnTooltipAddMoney', function(self, m) money = m end) ");
    const auto* w = ui.engine.widgets().findByName("PlayRefundTip");
    REQUIRE(w);
    const auto text = [&] {
        std::string all;
        for (const auto& line : w->tooltipLines) all += line.left + "|";
        return all;
    };
    ui.run("money = nil tip:SetOwner(UIParent, 'ANCHOR_NONE') tip:SetBagItem(0, 4)");
    CHECK(ui.is("money == 163793"));
    CHECK(text().find("Refund within") == std::string::npos);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ITEM_REFUND_INFO_RESPONSE));
    p.writeUInt64(item.guid);
    for (int i = 0; i < 3 + 10; ++i) p.writeUInt32(0);
    p.writeUInt32(0);
    p.writeUInt32(100);
    s.receive(p);
    REQUIRE(s.handler().itemRefundLeft(item.guid) > 0);
    ui.run("money = nil tip:SetOwner(UIParent, 'ANCHOR_NONE') tip:SetBagItem(0, 4)");
    INFO(text());
    CHECK(text().find("Refund within") != std::string::npos);
    CHECK(ui.is("money == nil"));
}

// The client hand on what the client answers - 1 for a line that counts down (a lock, a
// duration, an enchant's time, a cooldown) - and each has its own shapes; the client
// answer nothing.
TEST_CASE("the item tooltip setters answer as the client's do", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    answerItem(s, 24021, "Light-Touched Breastplate", 5);
    wowee::game::ItemDef item;
    item.guid = 0x4000000000000777ull;
    item.itemId = 24021;
    item.name = "Light-Touched Breastplate";
    item.stackCount = 1;
    s.handler().getInventory().setBackpackSlot(3, item);
    s.handler().onlineItemsRef()[item.guid].entry = 24021;
    ui.run("tip = CreateFrame('GameTooltip', 'PlayAnswerTip', UIParent) tip:SetOwner(UIParent, 'ANCHOR_NONE') "
           "function answers(...) return select('#', ...), ... end");
    // A plain item: nothing counts down, and the repair cost.
    CHECK(ui.is("select('#', tip:SetBagItem(0, 4)) == 2"));
    CHECK(ui.is("tip:SetBagItem(0, 4) == nil"));
    CHECK(ui.is("select(2, tip:SetBagItem(0, 4)) == 0"));
    // An empty slot or one the bag does not have: one nil. No bag there, or one
    // out of range: nothing.
    CHECK(ui.is("answers(tip:SetBagItem(0, 5)) == 1"));
    CHECK(ui.is("answers(tip:SetBagItem(0, 40)) == 1"));
    CHECK(ui.is("answers(tip:SetBagItem(1, 1)) == 0"));
    CHECK(ui.is("answers(tip:SetBagItem(-1, 1)) == 0"));
    CHECK(ui.is("answers(tip:SetBagItem(12, 1)) == 0"));
    CHECK(ui.is("answers(tip:SetBagItem('x', 1)) == 0"));
    // An item that lasts a while has a line that counts down.
    s.handler().itemInfoCacheRef()[24021].itemDuration = 3600;
    CHECK(ui.is("tip:SetBagItem(0, 4) == 1"));
    // SetInventoryItem: nil, nil, 0 for an empty slot; 1, 1, cost when worn.
    ui.run("n, a, b, c = answers(tip:SetInventoryItem('player', 1))");
    CHECK(ui.is("n == 3 and a == nil and b == nil and c == 0"));
    REQUIRE(s.handler().getInventory().setEquipSlot(wowee::game::EquipSlot::CHEST, item));
    ui.run("n, a, b, c = answers(tip:SetInventoryItem('player', 5))");
    CHECK(ui.is("n == 3 and a == 1 and b == 1 and c == 0"));
    s.handler().itemInfoCacheRef()[24021].itemDuration = 0;
    ui.run("n, a, b, c = answers(tip:SetInventoryItem('player', 5))");
    CHECK(ui.is("n == 3 and a == 1 and b == nil and c == 0"));
    // The ammo's two answers; the slots it refuses, and a unit that is not a text.
    CHECK(ui.is("answers(tip:SetInventoryItem('player', 0)) == 2"));
    CHECK(ui.is("not pcall(tip.SetInventoryItem, tip, 'player', 30)"));
    CHECK(ui.is("not pcall(tip.SetInventoryItem, tip, 'player', 'x')"));
    CHECK(ui.is("not pcall(tip.SetInventoryItem, tip, nil, 1)"));
    CHECK(ui.is("pcall(tip.SetInventoryItem, tip, 'player', 150)"));
    // SetHyperlink and SetGuildBankItem answer nothing, whatever they drew.
    ui.run("tip:SetOwner(UIParent, 'ANCHOR_NONE')");
    CHECK(ui.is("answers(tip:SetHyperlink('item:24021')) == 0"));
    CHECK(ui.is("tip:NumLines() > 0"));
    CHECK(ui.is("answers(tip:SetGuildBankItem(1, 1)) == 0"));
    CHECK(ui.is("not pcall(tip.SetGuildBankItem, tip, 'x', 1)"));
    // SetAuctionItem: one value, the client's flag - not whether it drew; a
    // type it does not know, nil; no type or index, the usage line.
    wowee::game::AuctionEntry row;
    row.auctionId = 1;
    row.itemEntry = 24021;
    s.handler().auctionBrowseResultsRef().auctions.push_back(row);
    CHECK(ui.is("answers(tip:SetAuctionItem('list', 1)) == 1"));
    CHECK(ui.is("tip:SetAuctionItem('list', 1) == nil"));
    CHECK(ui.is("tip:NumLines() > 0"));
    s.handler().itemInfoCacheRef()[24021].itemDuration = 3600;
    CHECK(ui.is("tip:SetAuctionItem('list', 1) == 1"));
    s.handler().itemInfoCacheRef()[24021].itemDuration = 0;
    CHECK(ui.is("answers(tip:SetAuctionItem('else', 1)) == 1"));
    CHECK(ui.is("answers(tip:SetAuctionItem('owner', 1)) == 1"));
    CHECK(ui.is("not pcall(tip.SetAuctionItem, tip, 'list')"));
    CHECK(ui.is("not pcall(tip.SetAuctionItem, tip, nil, 1)"));
    // The sell slot and a mail attachment: one value each.
    CHECK(ui.is("answers(tip:SetAuctionSellItem()) == 1"));
    CHECK(ui.is("answers(tip:SetSendMailItem(1)) == 1"));
    CHECK(ui.is("answers(tip:SetSendMailItem(17)) == 1"));
    // Merchant, trade, quest log and token setters answer nothing, and say
    // which argument was wrong.
    CHECK(ui.is("answers(tip:SetMerchantItem(1)) == 0"));
    CHECK(ui.is("select(2, pcall(tip.SetMerchantItem, tip, 'x')) == 'Invalid merchant slot in SetMerchantItem'"));
    CHECK(ui.is("select(2, pcall(tip.SetMerchantCostItem, tip, 1)) == 'Invalid merchant slot in SetMerchantCostItem'"));
    CHECK(ui.is("answers(tip:SetTradePlayerItem(1)) == 0"));
    CHECK(ui.is("select(2, pcall(tip.SetTradePlayerItem, tip, 'x')) == 'Invalid trade slot in SetTradePlayerItem'"));
    CHECK(ui.is("select(2, pcall(tip.SetTradeTargetItem, tip)) == 'Invalid trade slot in SetTradeTargetItem'"));
    CHECK(ui.is("select(2, pcall(tip.SetQuestLogItem, tip, 'reward')) == 'Invalid quest item in SetQuestLogItem(\"type\", index)'"));
    CHECK(ui.is("answers(tip:SetCurrencyToken(1)) == 0"));
    CHECK(ui.is("answers(tip:SetQuestLogSpecialItem(1)) == 0"));
    CHECK(ui.is("not pcall(tip.SetBackpackToken, tip)"));
    CHECK(ui.is("answers(tip:SetBackpackToken(1)) == 0"));
    // GetMerchantItemCostItem: nil and 0 with no such cost item.
    CHECK(ui.is("(function(n, a, b) return n == 2 and a == nil and b == 0 end)(answers(GetMerchantItemCostItem(1, 1)))"));
    CHECK(ui.is("not pcall(GetBuybackItemInfo, 'x')"));
}

// An item that does not stack counts the charges left on it where its template's are
// below nought, and then the casts its spell's reagents allow.
TEST_CASE("GetItemCount with the charges counts charges and reagent casts", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    constexpr uint32_t kRod = 90001, kDust = 90002, kSpell = 90003;
    answerItem(s, kRod, "Rod");
    answerItem(s, kDust, "Dust");
    auto& rod = s.handler().itemInfoCacheRef()[kRod];
    rod.maxStack = 1;
    rod.spells[0].spellId = kSpell;
    rod.spells[0].spellTrigger = 0;
    rod.spells[0].charges = -3;
    for (int i = 0; i < 2; ++i) {
        wowee::game::ItemDef item;
        item.guid = 0x4000000000000900ull + static_cast<uint64_t>(i);
        item.itemId = kRod;
        item.stackCount = 1;
        s.handler().getInventory().setBackpackSlot(i, item);
        s.handler().onlineItemsRef()[item.guid].entry = kRod;
        s.handler().onlineItemsRef()[item.guid].spellCharges[0] = -2;
    }
    CHECK(ui.is("GetItemCount(90001) == 2"));
    CHECK(ui.is("GetItemCount(90001, nil, true) == 4"));
    // With reagents: five of two needed is two casts.
    s.handler().spellNameCacheRef()[kSpell].reagents[0] = {kDust, 2};
    wowee::game::ItemDef dust;
    dust.guid = 0x4000000000000910ull;
    dust.itemId = kDust;
    dust.stackCount = 5;
    s.handler().getInventory().setBackpackSlot(5, dust);
    CHECK(ui.is("GetItemCount(90001, nil, true) == 2"));
    CHECK(ui.is("GetItemCount(90001) == 2"));
    // Too few for one: the count stays.
    s.handler().spellNameCacheRef()[kSpell].reagents[0] = {kDust, 9};
    CHECK(ui.is("GetItemCount(90001, nil, true) == 4"));
    // T439: a use spell in the second place counts the second spell's charges,
    // not the first's.
    s.handler().spellNameCacheRef()[kSpell].reagents[0] = {0, 0};
    rod.spells[1] = rod.spells[0];
    rod.spells[0] = {};
    rod.spells[0].spellId = 90004;
    rod.spells[0].spellTrigger = 1;
    for (int i = 0; i < 2; ++i) {
        auto& oi = s.handler().onlineItemsRef()[0x4000000000000900ull + static_cast<uint64_t>(i)];
        oi.spellCharges[0] = 0;
        oi.spellCharges[1] = -1;
    }
    CHECK(ui.is("GetItemCount(90001, nil, true) == 2"));
    // A currency token in its slot (0x76..0x95) counts too: the client's mask
    // always holds 0x200.
    constexpr uint32_t kEmblem = 40752;
    constexpr uint64_t kEmblemGuid = 0x4000000000000920ull;
    const uint16_t head = wowee::game::fieldIndex(UF::PLAYER_FIELD_INV_SLOT_HEAD);
    REQUIRE(head != 0xFFFF);
    auto player = s.handler().getEntityManager().getEntity(Session::kPlayerGuid);
    REQUIRE(player);
    player->setField(static_cast<uint16_t>(head + 0x76 * 2), static_cast<uint32_t>(kEmblemGuid));
    player->setField(static_cast<uint16_t>(head + 0x76 * 2 + 1), static_cast<uint32_t>(kEmblemGuid >> 32));
    s.handler().onlineItemsRef()[kEmblemGuid].entry = kEmblem;
    s.handler().onlineItemsRef()[kEmblemGuid].stackCount = 40;
    CHECK(ui.is("GetItemCount(40752) == 40"));
    CHECK(ui.is("GetItemCount(40752, true) == 40"));
}

// T608: a bar slot with an item counts as the client does - the charges left
// where the template's use spell has them below nought (a mana gem shows its
// charges, not 1), else the casts its reagents pay for, else how many are held.
TEST_CASE("GetActionCount of a charged item counts its charges", "[replay][interface]") {
    using wowee::game::ActionBarSlot;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    constexpr uint32_t kGem = 90011, kDust = 90012, kSpell = 90013;
    answerItem(s, kGem, "Gem");
    answerItem(s, kDust, "Dust");
    auto& gem = s.handler().itemInfoCacheRef()[kGem];
    gem.maxStack = 1;
    gem.spells[0].spellId = kSpell;
    gem.spells[0].spellTrigger = 0;
    gem.spells[0].charges = -4;
    wowee::game::ItemDef item;
    item.guid = 0x4000000000000920ull;
    item.itemId = kGem;
    item.stackCount = 1;
    s.handler().getInventory().setBackpackSlot(0, item);
    s.handler().onlineItemsRef()[item.guid].entry = kGem;
    s.handler().onlineItemsRef()[item.guid].spellCharges[0] = -4;
    s.handler().setActionBarSlot(0, ActionBarSlot::ITEM, kGem);
    CHECK(ui.is("GetActionCount(1) == 4"));
    s.handler().onlineItemsRef()[item.guid].spellCharges[0] = -3;
    CHECK(ui.is("GetActionCount(1) == 3"));
    // Charges that are not spent (above nought): how many are held.
    gem.spells[0].charges = 3;
    CHECK(ui.is("GetActionCount(1) == 1"));
    // ... unless the spell takes reagents: the casts they pay for, none too.
    s.handler().spellNameCacheRef()[kSpell].reagents[0] = {kDust, 2};
    CHECK(ui.is("GetActionCount(1) == 0"));
    wowee::game::ItemDef dust;
    dust.guid = 0x4000000000000921ull;
    dust.itemId = kDust;
    dust.stackCount = 5;
    s.handler().getInventory().setBackpackSlot(5, dust);
    CHECK(ui.is("GetActionCount(1) == 2"));
    // A stacking item: its stack count.
    s.handler().setActionBarSlot(1, ActionBarSlot::ITEM, kDust);
    CHECK(ui.is("GetActionCount(2) == 5"));
}

// T161: as the client has it, +0x480: what the item that is not traded would be
// enchanted with.
TEST_CASE("an item in a trade says what it would be enchanted with", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    answerItem(s, 24021, "Light-Touched Breastplate", 5);
    ui.run("GetTradePlayerItemLink = function() return 'item:24021:0:0:0:0:0:0:0' end "
           "GetTradeTargetItemLink = GetTradePlayerItemLink "
           "GetTradePlayerItemInfo = function(i) return 'x', 't', 1, 2, i == 7 and 'Crusader' or nil end "
           "GetTradeTargetItemInfo = function(i) return 'x', 't', 1, 2, 1, i == 7 and 'Mongoose' or nil end "
           "ITEM_PROPOSED_ENCHANT, ITEM_ENCHANT_DISCLAIMER = 'Will receive %s.', 'Not traded!' "
           "tip = CreateFrame('GameTooltip', 'PlayTradeTip', UIParent) tip:SetOwner(UIParent, 'ANCHOR_NONE')");
    const auto* w = ui.engine.widgets().findByName("PlayTradeTip");
    REQUIRE(w);
    const auto after = [&](const char* call) {
        ui.run(std::string("tip:SetOwner(UIParent, 'ANCHOR_NONE') ") + call);
        std::string all;
        for (const auto& line : w->tooltipLines) all += line.left + "|";
        return all;
    };
    CHECK(after("tip:SetTradePlayerItem(7)").find("|Will receive Crusader.|Not traded!|") != std::string::npos);
    CHECK(after("tip:SetTradeTargetItem(7)").find("|Will receive Mongoose.|Not traded!|") != std::string::npos);
    // Who made the partner's, and its state: an item and not its template.
    ui.run("ITEM_CREATED_BY, ITEM_WRAPPED_BY, DURABILITY_TEMPLATE = '<by %s>', '<gift of %s>', 'dur %d / %d' "
           "__WoweeTradeTargetInstance = function(i) "
           "  return i == 1 and {creator = 'Ann', charges0 = -3, maxDurability = 50, durability = 7} "
           "    or i == 2 and {wrappedBy = 'Bob', charges0 = 0} or nil end");
    CHECK(after("tip:SetTradeTargetItem(1)").find("|dur 7 / 50|<by Ann>|") != std::string::npos);
    const std::string gift = after("tip:SetTradeTargetItem(2)");
    CHECK(gift.find("|<gift of Bob>|") != std::string::npos);
    CHECK(gift.find("dur") == std::string::npos);
    CHECK(after("tip:SetTradeTargetItem(3)").find('<') == std::string::npos);
    CHECK(after("tip:SetTradePlayerItem(1)").find('<') == std::string::npos);
    CHECK(ui.is("__WoweeTooltipInst == nil"));
    CHECK(after("tip:SetTradeTargetItem(1)").find("receive") == std::string::npos);
    CHECK(after("tip:SetHyperlink('item:24021')").find("receive") == std::string::npos);
}

// P61: the client goes by the slot an item takes, not by its kind.
TEST_CASE("the dressing room puts an item where it goes", "[replay][interface]") {
    namespace room = wowee::game::dressing_room;
    using Hand = wowee::game::EquipmentItem::Hand;
    std::array<room::Item, 19> own{};
    own[4] = {.itemId = 50, .display = 504, .inventoryType = 20};
    own[15] = {.itemId = 51, .display = 515, .inventoryType = 21};
    own[16] = {.itemId = 52, .display = 516, .inventoryType = 23};
    own[17] = {.itemId = 53, .display = 517, .inventoryType = 28};
    bool dual = false;
    std::vector<uint32_t> grips;
    const room::Hands hands{.dualWield = [&] { return dual; },
                            .fitsOffHand = [&](uint32_t id) {
                                return std::find(grips.begin(), grips.end(), id) != grips.end();
                            }};
    using Tried = std::vector<room::Item>;
    const auto figure = [&](const Tried& tried, bool undressed = false) {
        std::string out;
        for (const auto& it : room::dressed(own, undressed, tried, hands)) {
            out += (it.hand == Hand::Main ? "main " : it.hand == Hand::Off ? "off " : "") +
                   std::to_string(it.displayModel) + ";";
        }
        return out;
    };
    const room::Item chest{.itemId = 1, .display = 1, .inventoryType = 5};
    const room::Item claymore{.itemId = 2, .display = 2, .inventoryType = 17};
    const room::Item greataxe{.itemId = 3, .display = 3, .inventoryType = 17};
    const room::Item sword{.itemId = 4, .display = 4, .inventoryType = 13};
    const room::Item axe{.itemId = 5, .display = 5, .inventoryType = 13};
    const room::Item shield{.itemId = 6, .display = 6, .inventoryType = 14};
    const room::Item gun{.itemId = 7, .display = 7, .inventoryType = 26};
    const room::Item bow{.itemId = 8, .display = 8, .inventoryType = 15};
    // The ranged one is left out.
    CHECK(figure({}) == "504;main 515;off 516;");
    CHECK(figure({chest}) == "1;main 515;off 516;");
    // Two hands empty the other; a shield after it empties the two-hander's.
    CHECK(figure({claymore}) == "504;main 2;");
    CHECK(figure({claymore, shield}) == "504;off 6;");
    CHECK(figure({claymore, shield, sword}) == "504;main 4;off 6;");
    CHECK(figure({shield}) == "504;main 515;off 6;");
    // A gun is held in the right hand, a bow in the left, each alone.
    CHECK(figure({gun}) == "504;main 7;");
    CHECK(figure({bow}) == "504;off 8;");
    // Without the second weapon both go in the main hand, with it in turn.
    CHECK(figure({sword, axe}) == "504;main 5;off 516;");
    dual = true;
    CHECK(figure({sword}) == "504;main 4;off 516;");
    CHECK(figure({sword, axe}) == "504;main 4;off 5;");
    CHECK(figure({sword, axe, sword}) == "504;main 4;off 5;");
    CHECK(figure({sword, axe, sword, sword}) == "504;main 4;off 4;");
    // Titan's grip holds two.
    grips = {2, 3};
    CHECK(figure({claymore, greataxe}) == "504;main 2;off 3;");
    CHECK(figure({claymore, shield}) == "504;main 2;off 6;");
    // Undressed, it is bare under what comes after.
    CHECK(figure({sword}, true) == "main 4;");
    // What the model shows of them: each in its hand, not one of each kind.
    std::vector<wowee::core::PreviewItem> both = {
        {.display = 4, .inventoryType = 13, .hand = wowee::core::PreviewItem::Hand::Main},
        {.display = 5, .inventoryType = 13, .hand = wowee::core::PreviewItem::Hand::Off}};
    const auto held = wowee::core::wornDress(both).held;
    REQUIRE(held.size() == 2);
    CHECK(held[0].point == wowee::core::attachment::kHandRight);
    CHECK(held[1].point == wowee::core::attachment::kHandLeft);
    // The same of a character window's, which knows the slots.
    std::array<uint32_t, 19> ids{};
    std::array<uint8_t, 19> types{};
    ids[15] = 4;
    ids[16] = 5;
    types[15] = types[16] = 13;
    const auto worn = wowee::game::player_display::wornByPlayer(true, ids, types, {}, 0);
    REQUIRE(worn.size() == 2);
    CHECK(worn[0].hand == Hand::Main);
    CHECK(worn[1].hand == Hand::Off);
    // T281: and what hangs on them, the unit's and the tried on's.
    const auto glowing = wowee::game::player_display::wornByPlayer(true, ids, types, {}, 0, {28, 61});
    CHECK(glowing[0].enchantment == 28);
    CHECK(glowing[1].enchantment == 61);
    const auto slots = wowee::game::player_display::wornBySlot(true, ids, types, {}, 0, {28, 61});
    CHECK(slots[15].enchantment == 28);
    CHECK(slots[16].enchantment == 61);
    own[15].visual = 28;
    room::Item lit = sword;
    lit.visual = 164;
    for (const auto& it : room::dressed(own, false, {}, hands))
        if (it.hand == Hand::Main) CHECK(it.enchantment == 28);
    auto tried = room::dressed(own, true, {lit}, hands);
    REQUIRE(tried.size() == 1);
    CHECK(tried[0].enchantment == 164);
    tried = room::dressed(own, true, {lit, axe}, hands);   // in its place
    REQUIRE(tried.size() == 1);
    CHECK(tried[0].enchantment == 0);
    both[0].enchant = 164;
    CHECK(wowee::core::wornDress(both).held[0].enchant == 164);

    // Two hands in one only with the grip that names the kind.
    const auto grip = [](uint32_t c, uint32_t sub) { return c == 2 && sub == 8; };
    CHECK(room::itemFitsOffHand(2, 8, 17, 0, grip));
    CHECK_FALSE(room::itemFitsOffHand(2, 10, 17, 0, grip));
    CHECK_FALSE(room::itemFitsOffHand(2, 8, 17, 0x40000000u, grip));
    CHECK(room::itemFitsOffHand(4, 6, 14, 0, grip));
    CHECK_FALSE(room::itemFitsOffHand(2, 2, 15, 0, grip));
}

// P61: a recipe is what it makes, and an item not known yet is tried on as the
// answer comes.
TEST_CASE("trying on a recipe, a stranger and a ring", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto& gh = s.handler();
    const auto know = [&](uint32_t id, uint32_t display, uint32_t type) -> auto& {
        auto& item = gh.itemInfoCacheRef()[id];
        item.entry = id;
        item.displayInfoId = display;
        item.inventoryType = type;
        return item;
    };
    ui.run("room = CreateFrame('DressUpModel', 'PlayDressUp', UIParent)");
    auto* w = ui.engine.widgets().findByName("PlayDressUp");
    REQUIRE(w);
    know(700, 70, 5);
    gh.spellNameCacheRef()[9001].effectIds[0] = 36;
    gh.spellNameCacheRef()[9002].effectIds[0] = 24;
    gh.spellNameCacheRef()[9002].effectItemType0 = 700;
    auto& recipe = know(701, 71, 0);
    recipe.spells[0].spellId = 9001;
    recipe.spells[1].spellId = 9002;
    recipe.spells[1].spellTrigger = 6;
    ui.run("room:TryOn(701)");
    REQUIRE(w->tryOnItems.size() == 1);
    CHECK(w->tryOnItems[0].displayInfoId == 70);
    know(702, 72, 11);
    ui.run("room:TryOn(702)");
    CHECK(w->tryOnItems.size() == 1);
    ui.run("room:TryOn('item:703:0:0')");
    CHECK(w->tryOnItems.size() == 1);
    wowee::addons::tryOnAskedItems(*w, &gh);
    CHECK(w->tryOnItems.size() == 1);
    know(703, 73, 17);
    wowee::addons::tryOnAskedItems(*w, &gh);
    REQUIRE(w->tryOnItems.size() == 2);
    CHECK(w->tryOnItems[1].displayInfoId == 73);
    CHECK(w->tryOnItems[1].itemId == 703);
    wowee::addons::tryOnAskedItems(*w, &gh);
    CHECK(w->tryOnItems.size() == 2);
}

// P67: the client makes a multi-line box as tall as its lines, which is what its scroll frame
// scrolls; the client tells the caret's place from where the text begins.
TEST_CASE("a multi-line box is as tall as its text", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("box = CreateFrame('EditBox', 'PlayMacroText', UIParent) box:SetMultiLine(true) "
           "box:SetWidth(200) box:SetHeight(103) box:SetPoint('TOPLEFT') box:SetTextInsets(0, 0, 0, 0) "
           "box:SetScript('OnCursorChanged', function(self, x, y) cx, cy = x, y end) "
           "box:SetText('/one') ");
    ui.layout();
    ui.engine.dispatchOnUpdate(0.05f);
    ui.run("one = box:GetHeight() oneY = cy");
    CHECK(ui.is("one < 60"));
    CHECK(ui.is("oneY == 0"));
    ui.run("box:SetText('/one\\n/two\\n/three\\n/four')");
    ui.engine.dispatchOnUpdate(0.05f);
    ui.layout();
    CHECK(ui.is("math.abs(box:GetHeight() - 4 * one) < 0.01"));
    CHECK(ui.is("math.abs(cy + 3 * one) < 0.01"));
    CHECK(ui.is("cx > 0"));
    // A long line breaks at the box's width.
    ui.run("box:SetText(('word '):rep(40))");
    ui.engine.dispatchOnUpdate(0.05f);
    ui.layout();
    CHECK(ui.is("box:GetHeight() > 4 * one"));
    // One line of another box stays as tall as it was made.
    ui.run("line = CreateFrame('EditBox', 'PlayLine', UIParent) line:SetWidth(200) line:SetHeight(20) "
           "line:SetPoint('TOPLEFT') line:SetText('word word')");
    ui.engine.dispatchOnUpdate(0.05f);
    CHECK(ui.is("line:GetHeight() == 20"));
}

// P76: the stack splitter runs the binding of each key it does not use, press and release; a
// release runs only a binding declared runOnUp.
TEST_CASE("RunBinding's release runs a binding that asks for it alone", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("opened, walked = {}, {} "
           "__WoweeBindingScripts = {TOGGLECHARACTER0 = function(k) opened[#opened + 1] = k end, "
           "  MOVEFORWARD = function(k) walked[#walked + 1] = k end} "
           "__WoweeBindingRunOnUp = {MOVEFORWARD = true}");
    ui.run("RunBinding('TOGGLECHARACTER0') RunBinding('TOGGLECHARACTER0', 'up') RunBinding('TOGGLECHARACTER0', 'UP')");
    CHECK(ui.is("#opened == 1 and opened[1] == 'down'"));
    ui.run("RunBinding('MOVEFORWARD') RunBinding('MOVEFORWARD', 'up') RunBinding('MOVEFORWARD', 'Up')");
    CHECK(ui.is("#walked == 3 and walked[1] == 'down' and walked[2] == 'up' and walked[3] == 'up'"));
    // Anything else is a press, and no command is the client's own error.
    ui.run("RunBinding('TOGGLECHARACTER0', 'sideways')");
    CHECK(ui.is("#opened == 2 and opened[2] == 'down'"));
    CHECK(ui.is("(function() local ok, e = pcall(RunBinding) return not ok and e:find('Usage: RunBinding') ~= nil end)()"));
    ui.run("RunBinding('') RunBinding('NOSUCH') RunBinding('NOSUCH', 'up')");
}

// P75: the character walked and jumped under the open world map. A key a frame takes goes nowhere
// else, its repeats and its release to the same frame.
TEST_CASE("a key a frame takes is nobody else's until it is let go of", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("down, up = 0, 0 f = CreateFrame('Frame', 'MapFrame') f:SetAllPoints() f:EnableKeyboard(true) "
           "f:SetScript('OnKeyDown', function() down = down + 1 end) "
           "f:SetScript('OnKeyUp', function() up = up + 1 end) f:Hide()");
    ui.layout();
    // Pressed before the frame is up, the key is the game's, its repeats and its release too.
    CHECK_FALSE(ui.engine.dispatchFrameKey('w', true));
    ui.run("f:Show()");
    ui.layout();
    CHECK_FALSE(ui.engine.dispatchFrameKey('w', true, true));
    CHECK_FALSE(ui.engine.dispatchFrameKey('w', false));
    CHECK(ui.is("down == 0 and up == 0"));
    // Pressed under it, it is the frame's: once, however long it is held.
    CHECK(ui.engine.dispatchFrameKey('w', true));
    CHECK(ui.engine.dispatchFrameKey('w', true, true));
    CHECK(ui.engine.dispatchFrameKey('w', true, true));
    CHECK(ui.is("down == 1 and up == 0"));
    CHECK(ui.engine.dispatchFrameKey('w', false));
    CHECK(ui.is("down == 1 and up == 1"));

    // What reads the keyboard itself does not see it either, until it is let go of.
    auto& input = wowee::core::Input::getInstance();
    input.setVirtualKey(SDL_SCANCODE_W, true);
    input.setKeySpent(SDL_SCANCODE_W);
    input.update();
    CHECK_FALSE(input.isKeyPressed(SDL_SCANCODE_W));
    CHECK_FALSE(input.isKeyJustPressed(SDL_SCANCODE_W));
    input.update();
    CHECK_FALSE(input.isKeyPressed(SDL_SCANCODE_W));
    input.setVirtualKey(SDL_SCANCODE_W, false);
    input.update();
    input.setVirtualKey(SDL_SCANCODE_W, true);
    input.update();
    CHECK(input.isKeyJustPressed(SDL_SCANCODE_W));
    // A modifier is asked about as it stands.
    input.setVirtualKey(SDL_SCANCODE_LSHIFT, true);
    input.setKeySpent(SDL_SCANCODE_LSHIFT);
    input.update();
    CHECK(input.isKeyPressed(SDL_SCANCODE_LSHIFT));
    input.clearVirtualKeys();
    input.update();
}

// Row 209: MODIFIER_STATE_CHANGED is the world frame's. A keyboard frame's OnKeyDown has the
// modifier as any key, and its release is that frame's.
TEST_CASE("a modifier says its state only when the world frame has it", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("said, keys = {}, {} e = CreateFrame('Frame') e:RegisterEvent('MODIFIER_STATE_CHANGED') "
           "e:SetScript('OnEvent', function(_, _, k, v) said[#said + 1] = k .. v end) "
           "f = CreateFrame('Frame', 'MapFrame') f:SetAllPoints() f:EnableKeyboard(true) "
           "f:SetScript('OnKeyDown', function(_, k) keys[#keys + 1] = k end) f:Hide()");
    ui.layout();
    // No frame: down and up both said.
    CHECK_FALSE(ui.engine.dispatchFrameKey(SDLK_LSHIFT, true));
    ui.engine.worldFrameModifierKey(SDLK_LSHIFT, true);
    CHECK_FALSE(ui.engine.dispatchFrameKey(SDLK_LSHIFT, false));
    ui.engine.worldFrameModifierKey(SDLK_LSHIFT, false);
    CHECK(ui.is("#said == 2 and said[1] == 'LSHIFT1' and said[2] == 'LSHIFT0'"));
    // A release whose press the world frame did not have says nothing; nor does a plain key.
    ui.engine.worldFrameModifierKey(SDLK_RALT, false);
    ui.engine.worldFrameModifierKey('w', true);
    CHECK(ui.is("#said == 2"));
    // Under a keyboard frame the press is the frame's, by name, and its release too.
    ui.run("f:Show()");
    ui.layout();
    CHECK(ui.engine.dispatchFrameKey(SDLK_LCTRL, true));
    CHECK(ui.engine.dispatchFrameKey(SDLK_LCTRL, false));
    ui.engine.worldFrameModifierKey(SDLK_LCTRL, false);
    CHECK(ui.is("#keys == 1 and keys[1] == 'LCTRL' and #said == 2"));
}

// P77: a scroll frame's range is the one it has told of, so what scrolls by it and its scroll
// bar go by the same one - the macro window, whose box grows with its text.
TEST_CASE("a scroll frame answers the range it has told of", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("told = {} sf = CreateFrame('ScrollFrame', 'PlayScroll', UIParent) sf:SetWidth(200) sf:SetHeight(50) "
           "sf:SetPoint('TOPLEFT') bar = CreateFrame('Slider', 'PlayScrollScrollBar', sf) "
           "bar:SetMinMaxValues(0, 0) bar:SetValue(0) "
           "bar:SetScript('OnValueChanged', function(self, v) sf:SetVerticalScroll(v) end) "
           "sf:SetScript('OnVerticalScroll', function(self, v) bar:SetValue(v) end) "
           "sf:SetScript('OnScrollRangeChanged', function(self, x, y) told[#told + 1] = y "
           "  local v = bar:GetValue() if v > y then v = y end bar:SetMinMaxValues(0, y) bar:SetValue(v) end) "
           "box = CreateFrame('EditBox', 'PlayScrollText', sf) box:SetMultiLine(true) box:SetWidth(200) "
           "box:SetHeight(50) box:SetTextInsets(0, 0, 0, 0) sf:SetScrollChild(box)");
    const auto pass = [&ui] {
        ui.engine.dispatchOnUpdate(0.05f);
        ui.layout();
        ui.engine.updateVisibility();
        ui.engine.updateScrollRanges();
    };
    pass();
    CHECK(ui.is("sf:GetVerticalScrollRange() == 0"));
    ui.run("box:SetText(('/line\\n'):rep(9))");
    pass();
    REQUIRE(ui.is("#told > 0 and told[#told] > 20"));
    ui.run("n, range = #told, told[#told]");
    CHECK(ui.is("sf:GetVerticalScrollRange() == range"));
    // Scrolled to the end, the bar has it.
    ui.run("sf:SetVerticalScroll(range)");
    CHECK(ui.is("math.abs(bar:GetValue() - range) < 0.01"));
    // The text grown: the range is the old one until it is told of, and so is the bar's.
    ui.run("box:SetText(('/line\\n'):rep(20))");
    ui.engine.dispatchOnUpdate(0.05f);
    ui.layout();
    CHECK(ui.is("#told == n and sf:GetVerticalScrollRange() == range"));
    pass();
    CHECK(ui.is("#told == n + 1 and told[#told] > range and sf:GetVerticalScrollRange() == told[#told]"));
    // And shrunk, the window is back over what there is.
    ui.run("sf:SetVerticalScroll(told[#told]) box:SetText('.die')");
    pass();
    pass();
    CHECK(ui.is("sf:GetVerticalScrollRange() == 0"));
    CHECK(ui.is("bar:GetValue() == 0 and sf:GetVerticalScroll() == 0"));
}

// A press puts the caret where it is.
TEST_CASE("a press in an edit box puts the caret there", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("box = CreateFrame('EditBox', 'PlayPressText', UIParent) box:SetMultiLine(true) box:SetWidth(300) "
           "box:SetHeight(100) box:SetPoint('TOPLEFT') box:SetTextInsets(10, 0, 5, 0) "
           "box:SetScript('OnCursorChanged', function(self, x, y, w, h) cx, cy, ch = x, y, h end) "
           "box:SetText('aaaa\\nbbbb\\ncccc')");
    ui.layout();
    ui.engine.dispatchOnUpdate(0.05f);
    ui.layout();
    ui.run("box:HighlightText()");
    auto& tree = ui.engine.widgets();
    auto* box = tree.findByName("PlayPressText");
    REQUIRE(box != nullptr);
    const uint32_t id = box->id;
    const float top = box->bottom + box->rectH, left = box->left;
    const float line = (box->rectH - 5.0f) / 3.0f;
    ui.engine.pressInEditBox(id, left + 10.5f, top - 5.0f - line * 1.5f);
    CHECK(tree.get(id)->cursorPos == 5);
    CHECK_FALSE(tree.get(id)->hasSelection);
    CHECK(ui.is("cy < 0 and cx == 0"));
    ui.engine.pressInEditBox(id, left + 290.0f, top - 5.0f - line * 1.5f);
    CHECK(tree.get(id)->cursorPos == 9);
    ui.engine.pressInEditBox(id, left + 290.0f, top - 5.0f - line * 9.0f);
    CHECK(tree.get(id)->cursorPos == 14);
    // Left of the text it is at the text's start, whatever the line.
    ui.engine.pressInEditBox(id, left + 2.0f, top - 5.0f - line * 1.5f);
    CHECK(tree.get(id)->cursorPos == 0);

    // Held and moved it selects, forward and back past where the press was, as
    // long as the pointer is over the box.
    const auto selects = [&](size_t from, size_t to, size_t caret) {
        const auto* w = tree.get(id);
        return w->hasSelection && w->selStart == from && w->selEnd == to && w->cursorPos == caret;
    };
    const float second = top - 5.0f - line * 1.5f;
    wowee::addons::LuaEngine::MouseButtons held;
    held.left = true;
    const float uiScale = tree.uiScale() > 0.0f ? tree.uiScale() : 1.0f;
    const auto mouse = [&](float x, float y, const wowee::addons::LuaEngine::MouseButtons& buttons) {
        ui.engine.dispatchMouse(x * uiScale, 768.0f - y * uiScale, 768.0f, buttons);
    };
    mouse(left + 10.5f, second, held);
    CHECK(tree.get(id)->cursorPos == 5);
    CHECK_FALSE(tree.get(id)->hasSelection);
    mouse(left + 290.0f, second, held);
    CHECK(selects(5, 9, 9));
    mouse(left + 290.0f, top - 5.0f - line * 2.5f, held);
    CHECK(selects(5, 14, 14));
    mouse(left + 400.0f, second, held);
    CHECK(selects(5, 14, 14));
    mouse(left + 290.0f, top - 5.0f - line * 0.5f, held);
    // Past the press at a bound, the end that was dragged stays.
    CHECK(selects(4, 14, 4));
    // Let go of, the pointer moves nothing.
    mouse(left + 290.0f, top - 5.0f - line * 0.5f, {});
    mouse(left + 290.0f, second, {});
    CHECK(selects(4, 14, 4));
    // A press lets it go and begins anew.
    mouse(left + 10.5f, second, held);
    CHECK_FALSE(tree.get(id)->hasSelection);
}

// T633: a click-through chat window's link takes the click (OnHyperlinkClick) -
// the interface owns the mouse there, and the world frame hears no press, so
// nothing in the world behind the chat is selected.
TEST_CASE("a link in a click-through chat window keeps its click from the world", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("clicked, worldDown = nil, 0 "
           "WorldFrame:SetScript('OnMouseDown', function() worldDown = worldDown + 1 end) "
           "chat = CreateFrame('ScrollingMessageFrame', 'PlayLinkChat', UIParent) chat:SetWidth(300) "
           "chat:SetHeight(100) chat:SetPoint('BOTTOMLEFT') chat:EnableMouse(false) "
           "chat:SetHyperlinksEnabled(true) "
           "chat:SetScript('OnHyperlinkClick', function(_, link, _, button) clicked = link .. button end)");
    ui.layout();
    auto& tree = ui.engine.widgets();
    const auto* chat = tree.findByName("PlayLinkChat");
    REQUIRE(chat != nullptr);
    wowee::ui::LinkRect r;
    r.widget = chat->id;
    r.link = "player:Nerona";
    r.text = "[Nerona]";
    r.x0 = chat->left + 10.0f;
    r.x1 = chat->left + 60.0f;
    r.y0 = chat->bottom + 10.0f;
    r.y1 = chat->bottom + 24.0f;
    tree.addLinkRect(r);
    const float uiScale = tree.uiScale() > 0.0f ? tree.uiScale() : 1.0f;
    const auto mouse = [&](float x, float y, bool left) {
        wowee::addons::LuaEngine::MouseButtons buttons;
        buttons.left = left;
        ui.engine.dispatchMouse(x * uiScale, 768.0f - y * uiScale, 768.0f, buttons);
    };
    const float lx = chat->left + 30.0f, ly = chat->bottom + 17.0f;
    // The chat text beside the link is click-through: the world has it.
    mouse(chat->left + 200.0f, ly, false);
    CHECK_FALSE(wowee::ui::frameXmlOwnsMouse());
    mouse(chat->left + 200.0f, ly, true);
    mouse(chat->left + 200.0f, ly, false);
    CHECK(ui.is("worldDown == 1 and clicked == nil"));
    // On the link the interface has it, the press and its release.
    mouse(lx, ly, false);
    CHECK(wowee::ui::frameXmlOwnsMouse());
    mouse(lx, ly, true);
    CHECK(wowee::ui::frameXmlOwnsMouse());
    mouse(lx, ly, false);
    CHECK(ui.is("worldDown == 1 and clicked == 'player:NeronaLeftButton'"));
    // A frame with its links turned off (FCF_SetUninteractable) lets it through.
    ui.run("chat:SetHyperlinksEnabled(false)");
    mouse(lx, ly, false);
    CHECK_FALSE(wowee::ui::frameXmlOwnsMouse());
    wowee::ui::frameXmlNoteMouseOwned(false);
}

namespace {

/// Faction.dbc as 3.3.5 has it, 57 fields: each row an id, its reputation list
/// entry, the faction it is under, a name and what is said of it.
wowee::pipeline::DBCFile factionTable(
    const std::vector<std::tuple<uint32_t, uint32_t, uint32_t, std::string, std::string>>& rows) {
    std::vector<uint8_t> data;
    const auto u32 = [&data](uint32_t v) {
        for (int k = 0; k < 4; ++k) data.push_back(static_cast<uint8_t>(v >> (8 * k)));
    };
    std::string strings(1, '\0');
    std::vector<std::array<uint32_t, 57>> fields;
    for (const auto& [id, list, parent, name, description] : rows) {
        auto& f = fields.emplace_back();
        f.fill(0);
        f[0] = id;
        f[1] = list;
        f[18] = parent;
        f[23] = static_cast<uint32_t>(strings.size());
        strings += name + '\0';
        if (!description.empty()) {
            f[40] = static_cast<uint32_t>(strings.size());
            strings += description + '\0';
        }
    }
    for (const char c : {'W', 'D', 'B', 'C'}) data.push_back(static_cast<uint8_t>(c));
    u32(static_cast<uint32_t>(fields.size()));
    u32(57);
    u32(57 * 4);
    u32(static_cast<uint32_t>(strings.size()));
    for (const auto& f : fields)
        for (const uint32_t v : f) u32(v);
    data.insert(data.end(), strings.begin(), strings.end());
    wowee::pipeline::DBCFile dbc;
    REQUIRE(dbc.load(data));
    return dbc;
}

// Burning Crusade (980) with Shattrath (936) and two factions in it, Thrallmar
// right in it, and the Hydraxian Waterlords under nothing.
struct Reputation : Interface {
    explicit Reputation(Session& s)
        : Reputation(s, factionTable({{980, 0xFFFFFFFFu, 0, "The Burning Crusade", ""},
                                                   {936, 4, 980, "Shattrath City", ""},
                                                   {942, 0, 936, "Cenarion Expedition", "An expedition."},
                                                   {932, 1, 936, "The Aldor", ""},
                                                   {947, 2, 980, "Thrallmar", "Sent by Thrall."},
                                                   {749, 3, 0, "Hydraxian Waterlords", ""}}), 5) {
        s.handler().initialFactionsRef()[4].flags = 0;
    }
    Reputation(Session& s, const wowee::pipeline::DBCFile& table, int standings) : Interface(s) {
        s.handler().readFactionTable(table);
        for (int i = 0; i < standings; ++i) s.handler().initialFactionsRef().push_back({0x1, 100});
    }
    /// The rows as "name", "+name" for a heading, ">" before a child.
    bool rowsAre(const std::string& want) {
        run("text = '' for i = 1, GetNumFactions() do "
            "local name, _, _, _, _, _, _, _, isHeader, collapsed, _, _, isChild = GetFactionInfo(i) "
            "text = text .. (isChild and '>' or '') .. (isHeader and (collapsed and '-' or '+') or '') .. name .. ';' end");
        return is("text == '" + want + "'");
    }
};

}  // namespace

// P72: the client answers the row's description, +0x60.
TEST_CASE("a faction's description is told", "[replay][interface][reputation]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Reputation ui(s);
    ui.run("told = {} for i = 1, GetNumFactions() do local n, d = GetFactionInfo(i) told[n] = d end");
    CHECK(ui.is("told['Thrallmar'] == 'Sent by Thrall.'"));
    CHECK(ui.is("told['Cenarion Expedition'] == 'An expedition.'"));
    CHECK(ui.is("told['The Aldor'] == ''"));
}

// P73: a faction put away goes to a group of its own at the end, at once and told of.
TEST_CASE("a faction put away is in the inactive group", "[replay][interface][reputation]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Reputation ui(s);
    ui.run("updates = 0 local f = CreateFrame('Frame') f:RegisterEvent('UPDATE_FACTION') "
           "f:SetScript('OnEvent', function() updates = updates + 1 end) ");
    const std::string before = "+The Burning Crusade;Thrallmar;>+Shattrath City;>Cenarion Expedition;>The Aldor;"
                               "+Other;Hydraxian Waterlords;";
    CHECK(ui.rowsAre(before));
    ui.run("SetFactionInactive(4)");
    CHECK(ui.is("updates == 1"));
    CHECK(ui.rowsAre("+The Burning Crusade;Thrallmar;>+Shattrath City;>The Aldor;+Other;Hydraxian Waterlords;"
                     "+Inactive;Cenarion Expedition;"));
    CHECK(ui.is("IsFactionInactive(8) == 1 and not IsFactionInactive(3)"));
    CHECK(ui.is("(function() local n, d, st, lo, hi, v, war, can, head, closed, rep, watched, child = GetFactionInfo(7) "
                "return n == 'Inactive' and d == '' and st == 1 and lo == 0 and hi == 0 and v == 0 and war == nil "
                "and can == nil and head == 1 and closed == nil and rep == nil and watched == nil and child == nil end)()"));
    CHECK(s.sent().of(Opcode::CMSG_SET_FACTION_INACTIVE).size() == 1);
    // Closed, it keeps its heading alone.
    ui.run("CollapseFactionHeader(7)");
    CHECK(ui.rowsAre("+The Burning Crusade;Thrallmar;>+Shattrath City;>The Aldor;+Other;Hydraxian Waterlords;"
                     "-Inactive;"));
    ui.run("ExpandFactionHeader(7)");
    // A group is not put away, and a whole group's members take its heading along.
    ui.run("updates = 0 SetFactionInactive(1) SetFactionInactive(3)");
    CHECK(ui.is("updates == 0"));
    ui.run("SetFactionInactive(4)");
    CHECK(ui.rowsAre("+The Burning Crusade;Thrallmar;+Other;Hydraxian Waterlords;+Inactive;Cenarion Expedition;"
                     "The Aldor;"));
    ui.run("SetFactionActive(6) SetFactionActive(GetNumFactions())");
    CHECK(ui.rowsAre(before));

    // The rows are those of the flags as they are: one met since is among them.
    s.handler().initialFactionsRef()[4].flags |= 0x1;
    CHECK(ui.is("(function() for i = 1, GetNumFactions() do local n, _, _, _, _, _, _, _, _, _, rep = GetFactionInfo(i) "
                "if n == 'Shattrath City' then return rep end end end)()"));
}

// UPDATE_FACTION once per packet; a new rank re-judges the reactions and has
// the quest log looked at again (QUEST_LOG_UPDATE).
TEST_CASE("a reputation rank change re-judges reactions, UPDATE_FACTION once a packet",
          "[replay][interface][reputation]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Reputation ui(s);
    s.setConnected(true);
    ui.run("upd, fac, qlog = 0, 0, 0 local f = CreateFrame('Frame') f:RegisterEvent('UPDATE_FACTION') "
           "f:RegisterEvent('UNIT_FACTION') f:RegisterEvent('QUEST_LOG_UPDATE') f:SetScript('OnEvent', function(_, e, u) "
           "if e == 'UPDATE_FACTION' then upd = upd + 1 elseif e == 'QUEST_LOG_UPDATE' then qlog = qlog + 1 "
           "elseif u == 'player' then fac = fac + 1 end end)");
    const auto standing = [&](std::vector<std::pair<uint32_t, int32_t>> rows) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_SET_FACTION_STANDING));
        p.writeFloat(0.0f);
        p.writeUInt8(0);
        p.writeUInt32(static_cast<uint32_t>(rows.size()));
        for (const auto& [list, value] : rows) {
            p.writeUInt32(list);
            p.writeUInt32(static_cast<uint32_t>(value));
        }
        s.receive(p);
    };
    const auto asked = [&] { return s.sent().of(Opcode::CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY).size(); };
    const size_t before = asked();
    // Thrallmar Neutral -> Friendly, the Aldor unchanged: one event, one re-judging.
    standing({{2, 3100}, {1, 100}});
    CHECK(ui.is("upd == 1 and fac == 1 and qlog == 1"));
    CHECK(asked() == before + 1);
    // More within the rank: told, nothing re-judged, the quest log left alone.
    standing({{2, 3200}});
    CHECK(ui.is("upd == 2 and fac == 1 and qlog == 1"));
    CHECK(asked() == before + 1);
    // An empty packet still says UPDATE_FACTION.
    standing({});
    CHECK(ui.is("upd == 3"));
}

// By id and past the rows (faction 0): any faction of Faction.dbc, met or not;
// the Other group for 0; nil, nil, 1, 0, 0, 0 and seven nils for no faction;
// hasRep a heading's only.
TEST_CASE("GetFactionInfo and GetFactionInfoByID answer as the client", "[replay][interface][reputation]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Reputation ui(s);
    // Thrallmar not met (repList 2), its standing still the realm's.
    s.handler().initialFactionsRef()[2].flags = 0;
    CHECK(ui.rowsAre("+The Burning Crusade;>+Shattrath City;>Cenarion Expedition;>The Aldor;+Other;"
                     "Hydraxian Waterlords;"));
    const auto none = [&ui](const std::string& call) {
        return ui.is("(function() local t = {" + call + "} return select('#', " + call +
                     ") == 13 and t[1] == nil and t[2] == nil and t[3] == 1 and t[4] == 0 and t[5] == 0 "
                     "and t[6] == 0 and next(t, 6) == nil end)()");
    };
    CHECK(none("GetFactionInfoByID(12345)"));
    CHECK(none("GetFactionInfoByID(-5)"));
    // Faction 0 and past the rows: the Other group drawn.
    CHECK(ui.is("(function() local n, _, _, _, _, _, _, _, head = GetFactionInfo(99) return n == 'Other' and head == 1 "
                "and select('#', GetFactionInfo(99)) == 13 end)()"));
    CHECK(ui.is("GetFactionInfo(0) == 'Other' and GetFactionInfoByID(0) == 'Other'"));
    CHECK(ui.is("GetFactionInfo(5.9) == 'Other'"));  // truncated: row 5
    // Not met: name, description, standing; no heading, no group.
    CHECK(ui.is("(function() local n, d, st, lo, hi, v, war, can, head, closed, rep, watched, child = "
                "GetFactionInfoByID(947) return n == 'Thrallmar' and d == 'Sent by Thrall.' and st == 4 and lo == 0 "
                "and hi == 3000 and v == 100 and war == nil and can == 1 and head == nil and closed == nil "
                "and rep == nil and watched == nil and child == nil end)()"));
    // A drawn heading as its row; a plain faction without hasRep.
    CHECK(ui.is("(function() local n, _, _, _, _, _, _, _, head, _, _, _, child = GetFactionInfoByID(936) "
                "return n == 'Shattrath City' and head == 1 and child == 1 end)()"));
    CHECK(ui.is("(function() local n, _, _, _, _, _, _, _, head, _, rep = GetFactionInfo(6) "
                "return n == 'Hydraxian Waterlords' and head == nil and rep == nil end)()"));
    // With no Other group drawn, past the rows is no faction.
    s.handler().initialFactionsRef()[3].flags = 0;
    CHECK(none("GetFactionInfo(99)"));
    CHECK(none("GetFactionInfoByID(0)"));
}

// A row with no skill behind it is nil, nil, nil, 0, 0, 0, 0, nil, nil, nil, 0,
// 0, nil - thirteen values, the numbers numbers.
TEST_CASE("GetSkillLineInfo of no skill answers as the client", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    for (const char* index : {"1", "0", "99"}) {
        const std::string call = std::string("GetSkillLineInfo(") + index + ")";
        CHECK(ui.is("(function() local t = {" + call + "} return select('#', " + call +
                    ") == 13 and t[1] == nil and t[2] == nil and t[3] == nil and t[4] == 0 and t[5] == 0 "
                    "and t[6] == 0 and t[7] == 0 and t[8] == nil and t[9] == nil and t[10] == nil "
                    "and t[11] == 0 and t[12] == 0 and t[13] == nil end)()"));
    }
    CHECK(ui.is("not pcall(GetSkillLineInfo)"));
}

// Eight rune slots; past them GetRuneCooldown is the error 'Invalid slot',
// GetRuneCount nothing; a non-number its usage line.
TEST_CASE("rune slots as the client checks them", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("(function() local ok, e = pcall(GetRuneCooldown, 9) return not ok and e:find('Invalid slot') ~= nil end)()"));
    CHECK(ui.is("not pcall(GetRuneCooldown, 0)"));
    CHECK(ui.is("select('#', GetRuneCooldown(8)) == 3"));
    CHECK(ui.is("(function() local ok, e = pcall(GetRuneCount, 'x') "
                "return not ok and e:find('Usage: GetRuneCount%(slot%)') ~= nil end)()"));
    CHECK(ui.is("select('#', GetRuneCount(9)) == 0 and select('#', GetRuneCount(8)) == 1"));
}

// An empty action slot is 0, 0, 0 - enable too.
TEST_CASE("GetActionCooldown of an empty slot is 0, 0, 0", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("(function() local a, b, c = GetActionCooldown(2) return a == 0 and b == 0 and c == 0 end)()"));
    CHECK(ui.is("(function() local a, b, c = GetActionCooldown(200) return a == 0 and b == 0 and c == 0 end)()"));
}

// P73: by name as the client compares names - the groups and the factions in
// each, these before the groups in it. The table's places are the other way
// round, and a byte compare puts the accented last.
TEST_CASE("the reputation rows are in the order of their names", "[replay][interface][reputation]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Reputation ui(s, factionTable({{1097, 0xFFFFFFFFu, 0, "Wrath", ""},
                                               {1118, 0xFFFFFFFFu, 0, "Classic", ""},
                                               {50, 0xFFFFFFFFu, 1118, "Horde", ""},
                                               {51, 0xFFFFFFFFu, 1118, "Cartel", ""},
                                               {60, 0, 1097, "Zuldrak", ""},
                                               {61, 1, 1118, "thorium", ""},
                                               {62, 2, 1118, "Ödland", ""},
                                               {63, 3, 50, "Orgrimmar", ""},
                                               {64, 4, 51, "Ratchet", ""},
                                               {65, 5, 51, "Beutebucht", ""},
                                               {66, 6, 0, "Zweiter", ""},
                                               {67, 7, 0, "Erster", ""}}), 8);
    CHECK(ui.rowsAre("+Classic;Ödland;thorium;>+Cartel;>Beutebucht;>Ratchet;>+Horde;>Orgrimmar;+Wrath;Zuldrak;"
                     "+Other;Erster;Zweiter;"));
    // Put away, in the order of the names too.
    ui.run("SetFactionInactive(3) SetFactionInactive(2)");
    CHECK(ui.rowsAre("+Classic;>+Cartel;>Beutebucht;>Ratchet;>+Horde;>Orgrimmar;+Wrath;Zuldrak;"
                     "+Other;Erster;Zweiter;+Inactive;Ödland;thorium;"));
}

// T247: the client's table of a frame has its handle at 0 and what the interface put there.
TEST_CASE("a frame's table shows no more than what is in it", "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.run("f = CreateFrame('Button', 'PlayFields', UIParent) f:SetText('x') f:SetNormalTexture('a') "
           "f:SetHighlightTexture('b') f:SetScript('OnClick', function() end) f:RegisterEvent('BAG_UPDATE') "
           "f:SetAttribute('a', 1) f:SetID(3) f:RegisterForClicks('AnyUp') f.own = 1 f.__ouf = 2 "
           "t = f:CreateTexture('PlayFieldsT') s = f:CreateFontString() "
           "e = CreateFrame('EditBox', nil, f) e:SetAutoFocus(false) e:SetText('y') "
           "g = CreateFrame('GameTooltip', 'PlayFieldsTip', UIParent) g:SetOwner(f, 'ANCHOR_NONE') g:SetText('z') "
           "function keys(x) local out = {} for k in pairs(x) do out[#out + 1] = tostring(k) end "
           "table.sort(out) return table.concat(out, ' ') end");
    CHECK(ui.is("keys(f) == '0 __ouf own'"));
    for (const char* other : {"t", "s", "e", "g"}) {
        INFO(other);
        CHECK(ui.is(std::string("keys(") + other + ") == '0'"));
    }
    for (const char* type : {"Frame", "Button", "CheckButton", "StatusBar", "Slider", "ScrollFrame", "MessageFrame",
                             "ScrollingMessageFrame", "SimpleHTML", "ColorSelect", "Cooldown", "Model", "PlayerModel",
                             "DressUpModel"}) {
        INFO(type);
        CHECK(ui.is(std::string("keys(CreateFrame('") + type + "')) == '0'"));
    }
    CHECK(ui.is("next(f) ~= nil and next(t, 0) == nil and rawget(f, '__wid') ~= nil"));
    ui.run("seen = '' table.foreach(f, function(k) seen = seen .. (type(k) == 'string' and k:sub(1, 5) == '__wid' and 'bad' or '') end)");
    CHECK(ui.is("seen == '' and pairs({}) == next"));
}

// A button's label has the font object of the button's state.
TEST_CASE("a button's label takes the font of its state", "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.run("FN = CreateFont('FN') FN:SetTextColor(1, .8, 0) FH = CreateFont('FH') FH:SetTextColor(1, 1, 1) "
           "FD = CreateFont('FD') FD:SetTextColor(.5, .5, .5) "
           "b = CreateFrame('Button', 'PlayBt', UIParent) b:SetNormalFontObject('FN') b:SetHighlightFontObject(FH) "
           "b:SetDisabledFontObject('FD') b:SetText('x') f = b:GetFontString() "
           "function red() return math.floor(f:GetTextColor() * 10 + .5) end");
    CHECK(ui.is("f:GetFontObject() == FN and b:GetHighlightFontObject() == FH and b:GetDisabledFontObject() == FD"));
    ui.run("b:Disable()");
    CHECK(ui.is("f:GetFontObject() == FD and red() == 5"));
    ui.run("b:LockHighlight()");   // a disabled one's all the same
    CHECK(ui.is("f:GetFontObject() == FD"));
    ui.run("b:Enable()");
    CHECK(ui.is("f:GetFontObject() == FH and red() == 10"));
    ui.run("b:UnlockHighlight()");
    CHECK(ui.is("f:GetFontObject() == FN"));
    ui.run("b:SetButtonState('DISABLED')");
    CHECK(ui.is("f:GetFontObject() == FD"));
    ui.run("b:SetButtonState('NORMAL')");
    CHECK(ui.is("f:GetFontObject() == FN"));
    // What the label has set itself is its own.
    ui.run("f:SetTextColor(.3, 0, 0) b:Disable()");
    CHECK(ui.is("f:GetFontObject() == FD and red() == 3"));
    // Another label, of the state as it is, and one without a font follows none.
    ui.run("g = b:CreateFontString() b:SetFontString(g)");
    CHECK(ui.is("g:GetFontObject() == FD"));
    ui.run("c = CreateFrame('Button', 'PlayBt2', UIParent) h = c:CreateFontString() h:SetFontObject('FN') c:SetFontString(h)");
    CHECK(ui.is("h:GetFontObject() == nil and select(2, h:GetTextColor()) > .7"));
}

// T248: each element of an XML file is built for itself; an error in one ends that one alone,
// a script that does not compile is not set, an OnLoad's error ends the OnLoad.
TEST_CASE("an error in an addon's XML ends no more than itself", "[replay][interface]") {
    Session s;
    Interface ui(s);
    const auto build = [&](const std::string& xml) {
        wowee::ui::XmlNode root;
        std::string error;
        REQUIRE(wowee::ui::parseXml("<Ui>" + xml + "</Ui>", root, error));
        std::vector<std::string> files;
        const bool whole = ui.engine.buildElements(wowee::ui::emitFrameXml(root), "t.xml",
                                                   [&](const auto& at) { files.push_back(at.file); });
        CHECK((files.empty() || files == std::vector<std::string>{"F.lua"}));
        return whole;
    };
    CHECK(build("<Frame name=\"Xa1\"/><Script file=\"F.lua\"/><Frame name=\"Xa2\" parent=\"Xa1\"/>"));
    CHECK(ui.is("Xa2:GetParent() == Xa1"));
    CHECK_FALSE(build("<Frame name=\"Xb1\"/><Script>error('inline')</Script><Frame name=\"Xb2\"/>"
                      "<Script>syntax(</Script><Frame name=\"Xb3\"/>"));
    CHECK(ui.is("rawget(_G, 'Xb1') and rawget(_G, 'Xb2') and rawget(_G, 'Xb3')"));
    // An OnLoad that raises, of the frame's child too.
    build("<Frame name=\"Xc1\"><Frames><Frame name=\"Xc2\"><Scripts><OnLoad>error('load')</OnLoad></Scripts></Frame>"
          "<Frame name=\"Xc3\"/></Frames><Scripts><OnLoad>xc = self:GetName() error('too')</OnLoad></Scripts></Frame>"
          "<Frame name=\"Xc4\"/>");
    CHECK(ui.is("rawget(_G, 'Xc3') and rawget(_G, 'Xc4') and xc == 'Xc1'"));
    // One that does not compile is left out, the others of the frame are set.
    CHECK_FALSE(build("<Frame name=\"Xd1\" virtual=\"true\"><Scripts><OnLoad>oops(</OnLoad><OnShow>xd = 1</OnShow></Scripts></Frame>"
                      "<Frame name=\"Xd2\" inherits=\"Xd1\"><Scripts><OnHide>\nthis is none\n</OnHide></Scripts></Frame>"
                      "<Frame name=\"Xd3\" inherits=\"NoSuchTemplate\"/>"));
    CHECK(ui.is("Xd2:GetScript('OnShow') and not Xd2:GetScript('OnLoad') and not Xd2:GetScript('OnHide')"));
    CHECK(ui.is("rawget(_G, 'Xd3') and Xd3:IsShown()"));
}

// What /click clicks.
TEST_CASE("a frame to be clicked is found by its name", "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.run("b = CreateFrame('Button', 'PlayClick', UIParent) c = CreateFrame('CheckButton', 'PlayClick2', UIParent) "
           "f = CreateFrame('Frame', 'PlayClick3', UIParent) PlayClick4 = b PlayClick5 = {} PlayClick6 = 'PlayClick'");
    CHECK(ui.is("GetClickFrame('PlayClick') == b and GetClickFrame('PlayClick2') == c"));
    CHECK(ui.is("GetClickFrame('PlayClick3') == f"));
    // Under a name that is not its own, no frame, nothing.
    CHECK(ui.is("GetClickFrame('PlayClick4') == nil and GetClickFrame('PlayClick5') == nil"));
    CHECK(ui.is("GetClickFrame('PlayClick6') == nil and select('#', GetClickFrame('PlayClick7')) == 1"));
    CHECK(ui.is("not pcall(GetClickFrame)"));
}

// T198: as the client has it: a table of methods for each type.
TEST_CASE("an object has the methods of its type", "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.run("function index(o) return getmetatable(o).__index end "
           "f, f2, b, c, e = CreateFrame('Frame'), CreateFrame('Frame'), CreateFrame('Button'), CreateFrame('CheckButton'), "
           "  CreateFrame('EditBox') e:SetAutoFocus(false) cd, cd2 = CreateFrame('Cooldown'), CreateFrame('Cooldown') "
           "tip = CreateFrame('GameTooltip', 'PlayTypes') m, p = CreateFrame('Model'), CreateFrame('DressUpModel') "
           "sb, sl = CreateFrame('StatusBar'), CreateFrame('Slider') t, w = f:CreateTexture(), f:CreateFontString()");
    for (const char* none : {"f.GetChecked", "f.SetCooldown", "f.GetText", "f.SetNormalTexture", "f.SetMinMaxValues",
                             "b.GetChecked", "b.SetCooldown", "b.AddLine", "b.SetCursorPosition", "e.SetNormalTexture",
                             "e.GetChecked", "cd.SetText", "tip.SetNormalTexture", "m.SetUnit", "sb.SetValueStep", "sl.SetStatusBarColor",
                             "t.GetStringHeight", "t.SetText", "t.GetScale", "w.GetTexture", "w.SetTexCoord", "w.SetScript"}) {
        INFO(none);
        CHECK(ui.is(std::string(none) + " == nil"));
    }
    for (const char* some : {"f.SetScript", "f.SetBackdrop", "f.GetParent", "f.IsMouseOver", "b.SetText", "b.Click", "b.SetScript",
                             "c.SetChecked", "c.SetText", "e.SetText", "e.SetFontObject", "cd.SetCooldown", "tip.AddLine",
                             "tip.SetUnit", "m.SetModel", "p.SetModel", "p.SetUnit", "p.TryOn", "sb.SetStatusBarColor",
                             "sl.SetValueStep", "t.SetTexture", "t.SetPoint", "w.SetText", "w.GetName"}) {
        INFO(some);
        CHECK(ui.is(std::string("type(") + some + ") == 'function'"));
    }
    CHECK(ui.is("index(f) == index(f2) and index(f) ~= index(b) and index(b) ~= index(c) and index(t) ~= index(w)"));
    CHECK(ui.is("f.Own == nil and f.own == nil and t.Own == nil"));
    // A hook in a type's table is of that type alone.
    ui.run("n = 0 hooksecurefunc(index(cd), 'SetCooldown', function(self) n = n + 1 who = self end) cd2:SetCooldown(1, 2) "
           "k = 0 hooksecurefunc(index(b), 'SetText', function() k = k + 1 end) b:SetText('x') c:SetText('y') e:SetText('z') "
           "tip:SetText('w')");
    CHECK(ui.is("n == 1 and who == cd2 and k == 1"));
    // What an element's attributes are not its own, its type does not read; a bar's layer is.
    wowee::ui::XmlNode root;
    std::string error;
    REQUIRE(wowee::ui::parseXml("<Ui><Frame name=\"PlayOdd\" letters=\"5\" checked=\"true\" minValue=\"1\" "
                                "maxValue=\"2\" valueStep=\"1\" text=\"x\" maxLines=\"3\" "
                                "motionScriptsWhileDisabled=\"true\" drawEdge=\"true\"/>"
                                "<StatusBar name=\"PlayLayer\" drawLayer=\"BORDER\" minValue=\"1\" maxValue=\"7\"/></Ui>",
                                root, error));
    CHECK(ui.engine.buildElements(wowee::ui::emitFrameXml(root), "t.xml", [](const auto&) {}));
    CHECK(ui.is("rawget(_G, 'PlayOdd') and select(2, PlayLayer:GetMinMaxValues()) == 7 and PlayLayer.SetDrawLayer == nil"));
    const auto* bar = ui.engine.widgets().findByName("PlayLayer");
    REQUIRE(bar);
    CHECK(bar->barLayer == wowee::ui::DrawLayer::Border);
    // Put in by an addon.
    ui.run("index(f).PlayOwn = function(self) return self end");
    CHECK(ui.is("f2:PlayOwn() == f2 and b.PlayOwn == nil"));
}

// V339: and an animation those of its kind, a group and a control point theirs.
TEST_CASE("an animation has the methods of its kind", "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.run("function index(o) return getmetatable(o).__index end "
           "function count(o) local n = 0 for k, v in pairs(index(o)) do n = n + 1 if type(v) ~= 'function' then n = 1000 end end "
           "  return n end "
           "g = CreateFrame('Frame'):CreateAnimationGroup('PlayGroup') function new(kind) return g:CreateAnimation(kind) end "
           "a, t, r, sc, p, al = new('Animation'), new('Translation'), new('Rotation'), new('Scale'), new('Path'), new('Alpha') "
           "cp = p:CreateControlPoint()");
    CHECK(ui.is("count(a) == 35 and count(t) == 37 and count(r) == 41 and count(sc) == 39 and count(p) == 40 and count(al) == 37"));
    CHECK(ui.is("count(g) == 26 and count(cp) == 9"));
    CHECK(ui.is("a.SetOffset == nil and sc.SetOffset == nil and t.SetChange == nil and al.SetDegrees == nil and p.SetScale == nil"));
    CHECK(ui.is("g.Resume == nil and g.SetParent == nil and g.__index == nil and a.__index == nil and a.Resume == nil"));
    CHECK(ui.is("t.SetOffset and al.SetChange and r.SetDegrees and sc.SetScale and p.SetCurve and cp.SetOffset and true"));
    CHECK(ui.is("index(a) ~= index(t) and index(t) == index(new('translation'))"));
    CHECK(ui.is("a:GetObjectType() == 'Animation' and r:GetObjectType() == 'Rotation' and r:IsObjectType('animation') == 1"));
    CHECK(ui.is("g:GetObjectType() == 'AnimationGroup' and cp:GetObjectType() == 'ControlPoint' and cp:GetParent() == p"));
    ui.run("index(sc).PlayOwn = function() return 1 end");
    CHECK(ui.is("sc:PlayOwn() == 1 and r.PlayOwn == nil"));
    ui.run("other = CreateFrame('Frame'):CreateAnimationGroup() a:SetParent(other) other2 = new('Path') cp:SetParent(other2)");
    CHECK(ui.is("a:GetParent() == other and cp:GetParent() == other2 and not pcall(cp.SetParent, cp, r)"));
}

// T161's rest: the client's sixth argument of a gem, and the skill an added socket asks for.
TEST_CASE("a gem to be destroyed is said to be", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    answerItem(s, 24021, "Ruby");
    answerItem(s, 24022, "Bracer");
    ui.run("DESTROY_GEM, CURRENTLY_EQUIPPED = 'destroyed', 'worn' SOCKET_ITEM_MIN_SKILL = 'needs %s (%d)' "
           "EMPTY_SOCKET_NO_COLOR, EMPTY_SOCKET_RED, SOCKET_ITEM_REQ_SKILL = 'empty', 'red', 'needs %s' "
           "_GetItemTooltipData = function(id) "
           "  if id == 24021 then return {gemProperty = {text = '+10', ok = true}} end return {sockets = {{color = 2}}} end "
           "tip = CreateFrame('GameTooltip', 'PlaySock', UIParent) "
           "function fill(id, inst, header) tip:SetOwner(UIParent, 'ANCHOR_NONE') __WoweeTooltipEquippedHeader = header "
           "  _WoweePopulateItemTooltip(tip, id, inst) __WoweeTooltipEquippedHeader = nil end");
    const auto* w = ui.engine.widgets().findByName("PlaySock");
    REQUIRE(w);
    // Each line with its red and green in tenths.
    const auto lines = [&](const std::string& args) {
        ui.run("fill(" + args + ")");
        std::string all = "|";
        for (const auto& line : w->tooltipLines)
            all += line.left + ":" + std::to_string(static_cast<int>(line.lc[0] * 10 + .5f)) + "," +
                   std::to_string(static_cast<int>(line.lc[1] * 10 + .5f)) + "|";
        return all;
    };
    const auto has = [](const std::string& all, const char* what) { return all.find(what) != std::string::npos; };
    CHECK(lines("24021, nil, true") == "|destroyed:10,1|Ruby:5,5|+10:5,5|");
    const std::string plain = lines("24021");
    CHECK(has(plain, "|+10:10,10|"));
    CHECK_FALSE(has(plain, "destroyed"));
    CHECK(has(lines("24022, nil, true"), "|worn:5,5|Bracer:"));
    // The socket an enchantment put in.
    CHECK(has(lines("24022, {prismatic = true}"), "|red:5,5|empty:5,5|"));
    CHECK(has(lines("24022, {prismatic = true, prismaticShort = true, prismaticSkill = 'Smith', prismaticRank = 400}"),
              "|red:5,5|empty:10,1|needs Smith (400):10,1|"));
    CHECK(has(lines("24022, {prismatic = true, prismaticShort = true}"), "|empty:10,1|"));
    ui.run("gem = {text = 'ruby', skillOk = false, levelOk = true, conditionsMet = true, skillName = 'Cut', skillRank = 0} "
           "ENCHANT_ITEM_REQ_SKILL = 'asks %s'");
    const std::string own = lines("24022, {gems = {gem}}");
    CHECK(has(own, "|ruby:10,1|asks Cut:10,1|"));
    CHECK_FALSE(has(own, "needs"));
    ui.run("gem.added = true");
    CHECK(has(lines("24022, {gems = {gem}}"), "|asks Cut:10,1|needs Cut:10,1|"));
}

// T295: the comparison hid its own tooltip, and with that let go of its owner: nothing was put into
// it. T296: a tooltip without the money's script has no price.
TEST_CASE("an item's comparison shows what is worn", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    answerItem(s, 24021, "Dagger", 70);
    answerItem(s, 24022, "Sword", 90);
    wowee::game::ItemDef item;
    item.guid = 0x4000000000000778ull;
    item.itemId = 24022;
    item.name = "Sword";
    item.stackCount = 1;
    s.handler().getInventory().setEquipSlot(wowee::game::EquipSlot::MAIN_HAND, item);
    s.handler().onlineItemsRef()[item.guid].entry = 24022;
    ui.run("local real = GetItemInfo GetItemInfo = function(id) local a, b, q, d, e, f, g, h, _, j, k = real(id) "
           "  return a, b, q, d, e, f, g, h, 'INVTYPE_WEAPONMAINHAND', j, k end "
           "GetInventoryItemLink = function(u, slot) if slot == 16 then return 'item:24022:0:0:0:0:0:0:0' end end "
           "tip = CreateFrame('GameTooltip', 'PlayCompare', UIParent) anchor = CreateFrame('Frame')");
    const auto* w = ui.engine.widgets().findByName("PlayCompare");
    REQUIRE(w);
    // Asked before it has an owner, as GameTooltip_ShowCompareItem does, and again with one.
    CHECK(ui.is("tip:SetHyperlinkCompareItem('item:24021:0:0:0:0:0:0:0', 1)"));
    ui.run("tip:SetOwner(anchor, 'ANCHOR_NONE')");
    CHECK(ui.is("tip:SetHyperlinkCompareItem('item:24021:0:0:0:0:0:0:0', 1) == 1"));   // T441: 1, not true
    REQUIRE(w->tooltipLines.size() >= 2);
    CHECK(w->tooltipLines[1].left == "Sword");
    CHECK(ui.is("tip:IsShown()"));
    for (const auto& line : w->tooltipLines) CHECK(line.left.find("|T") == std::string::npos);
    // Nothing worn there: gone.
    ui.run("GetInventoryItemLink = function() end");
    CHECK(ui.is("tip:SetHyperlinkCompareItem('item:24021:0:0:0:0:0:0:0', 1) == nil and not tip:IsShown()"));
    // The script has it.
    ui.run("tip:SetScript('OnTooltipAddMoney', function(self, m) money = m end) tip:SetOwner(anchor, 'ANCHOR_NONE') "
           "GetInventoryItemLink = function(u, slot) if slot == 16 then return 'item:24022:0:0:0:0:0:0:0' end end "
           "tip:SetHyperlinkCompareItem('item:24021:0:0:0:0:0:0:0', 1)");
    CHECK(ui.is("money == 90"));
}

// T464: GameTooltip_ShowCompareItem asks all three shopping tooltips before it
// gives any an owner, so offset 3 (an heirloom at a merchant) has to fill a
// hidden, ownerless tooltip as offsets 1 and 2 do.
TEST_CASE("the heirloom comparison fills a tooltip without an owner", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    answerItem(s, 24021, "Heirloom", 70);
    ui.run("local real = GetItemInfo GetItemInfo = function(id) local a, b, q, d, e, f, g, h, _, j, k = real(id) "
           "  return a, b, q, d, e, f, g, h, 'INVTYPE_2HWEAPON', j, k end "
           "__WoweeScalesAtMerchant = function() return true end "
           "tip = CreateFrame('GameTooltip', 'PlayCompareHeirloom', UIParent) anchor = CreateFrame('Frame')");
    const auto* w = ui.engine.widgets().findByName("PlayCompareHeirloom");
    REQUIRE(w);
    ui.run("tip:Hide()");
    CHECK(ui.is("tip:SetHyperlinkCompareItem('item:24021:0:0:0:0:0:0:0', 3) == 1"));
    // Then given its owner and asked again, as the FrameXML does, and shown.
    ui.run("tip:SetOwner(anchor, 'ANCHOR_NONE')");
    CHECK(ui.is("tip:SetHyperlinkCompareItem('item:24021:0:0:0:0:0:0:0', 3) == 1"));
    ui.run("tip:Show()");
    CHECK(ui.is("tip:IsShown()"));
    REQUIRE_FALSE(w->tooltipLines.empty());
    CHECK(w->tooltipLines[0].left == "Heirloom");
    // Asked again while it shows that item: still filled, not toggled shut.
    CHECK(ui.is("tip:SetHyperlinkCompareItem('item:24021:0:0:0:0:0:0:0', 3) == 1 and tip:IsShown()"));
    // Not a scaling item at a merchant: refused.
    ui.run("__WoweeScalesAtMerchant = function() return false end");
    CHECK(ui.is("tip:SetHyperlinkCompareItem('item:24021:0:0:0:0:0:0:0', 3) == nil"));
}

// Which worn item each of the three comparison tooltips shows. The hands: off
// hand first, then main hand, when both hold something; a shield against the
// off hand or a two-hander; a bag never (its slot bits 19-22 lie past the
// walk's 0-18).
TEST_CASE("the comparison picks the worn items", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("kinds = {'INVTYPE_2HWEAPON', 'INVTYPE_SHIELD', 'INVTYPE_BAG', 'INVTYPE_WEAPON', 'INVTYPE_FINGER'} "
           "GetItemInfo = function(id) id = tonumber(id) or tonumber(tostring(id):match('item:(%d+)')) "
           "  return 'x', 'l', 1, 1, 1, '', '', 1, kinds[id] end "
           "worn = {} GetInventoryItemLink = function(u, slot) return worn[slot] end "
           "tip = CreateFrame('GameTooltip', 'PlayCompareHands', UIParent) "
           "tip.SetInventoryItem = function(self, u, slot) got = slot return 1 end "
           "function cmp(id, n) got = nil local r = tip:SetHyperlinkCompareItem('item:' .. id .. ':0', n) "
           "  return r and got end");
    ui.run("worn[16] = 'item:4:0' worn[17] = 'item:4:0'");
    CHECK(ui.is("cmp(1, 1) == 17 and cmp(1, 2) == 16 and not cmp(1, 3)"));
    CHECK(ui.is("cmp(4, 1) == 17 and cmp(4, 2) == 16"));
    ui.run("worn[17] = nil");
    CHECK(ui.is("cmp(1, 1) == 16 and not cmp(1, 2)"));
    CHECK(ui.is("not cmp(2, 1)"));
    ui.run("worn[16] = 'item:1:0'");
    CHECK(ui.is("cmp(2, 1) == 16"));
    ui.run("worn[17] = 'item:2:0'");
    CHECK(ui.is("cmp(2, 1) == 17 and not cmp(2, 2)"));
    ui.run("worn[20] = 'item:3:0'");
    CHECK(ui.is("not cmp(3, 1)"));
    ui.run("worn[12] = 'item:5:0'");
    CHECK(ui.is("cmp(5, 1) == 12 and not cmp(5, 2)"));
}

// T301: as the client has it: a letter that was emptied is deleted.
TEST_CASE("a letter emptied of all it held is deleted", "[replay][interface]") {
    struct Letter {
        uint8_t type;
        const char* body;
        uint32_t money;
        bool goes;
    };
    const Letter letter = GENERATE(Letter{0, "", 0, true}, Letter{0, "Hello", 0, false}, Letter{0, "", 500, false},
                                   Letter{3, "", 0, true});
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("f = CreateFrame('Frame') f:RegisterEvent('CLOSE_INBOX_ITEM') f:SetScript('OnEvent', function(self, e, a) closed = a end)");
    s.handler().getInventoryHandler()->openMailbox(0xF110000000000099ull);
    wowee::network::Packet m;
    m.writeUInt32(501);
    m.writeUInt8(letter.type);
    if (letter.type == 0) m.writeUInt64(0x77);
    else m.writeUInt32(0x77);
    for (uint32_t v : {0u, 0u, 41u, letter.money, 0u}) m.writeUInt32(v);
    m.writeFloat(29.0f);
    m.writeUInt32(0);
    m.writeString("Parcel");
    m.writeString(letter.body);
    m.writeUInt8(1);
    m.writeUInt8(0);
    m.writeUInt32(9001);
    m.writeUInt32(12047);
    for (int i = 0; i < 21; ++i) m.writeUInt32(0);
    for (uint32_t v : {0u, 0u, 1u, 0u, 0u, 0u}) m.writeUInt32(v);
    m.writeUInt8(0);
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_MAIL_LIST_RESULT));
    list.writeUInt32(1);
    list.writeUInt8(1);
    list.writeUInt16(static_cast<uint16_t>(m.getData().size() + 2));
    list.writeBytes(m.getData().data(), m.getData().size());
    s.receive(list);
    REQUIRE(ui.is("GetInboxNumItems() == 1"));
    wowee::network::Packet taken(wowee::game::wireOpcode(Opcode::SMSG_SEND_MAIL_RESULT));
    for (uint32_t v : {501u, 2u, 0u, 9001u, 1u}) taken.writeUInt32(v);
    s.receive(taken);
    auto deleted = s.sent().of(Opcode::CMSG_MAIL_DELETE);
    CHECK(deleted.size() == (letter.goes ? 1u : 0u));
    CHECK(ui.is(letter.goes ? "closed == 1" : "closed == nil"));
    if (letter.goes) {
        CHECK(deleted.front().readUInt64() == 0xF110000000000099ull);
        CHECK(deleted.front().readUInt32() == 501);
        CHECK(deleted.front().readUInt32() == 3);
    }
    if (letter.money != 0) {
        // T549: the client raises MAIL_INBOX_UPDATE and no PLAYER_MONEY (that
        // comes from the coinage field).
        ui.run("g = CreateFrame('Frame') g:RegisterEvent('PLAYER_MONEY') g:RegisterEvent('MAIL_INBOX_UPDATE') "
               "money, inbox = 0, 0 g:SetScript('OnEvent', function(self, e) "
               "if e == 'PLAYER_MONEY' then money = money + 1 else inbox = inbox + 1 end end)");
        wowee::network::Packet paid(wowee::game::wireOpcode(Opcode::SMSG_SEND_MAIL_RESULT));
        for (uint32_t v : {501u, 1u, 0u}) paid.writeUInt32(v);
        s.receive(paid);
        CHECK(ui.is("money == 0 and inbox >= 1"));
        deleted = s.sent().of(Opcode::CMSG_MAIL_DELETE);
        REQUIRE(deleted.size() == 1);
        deleted.front().readUInt64();
        deleted.front().readUInt32();
        CHECK(deleted.front().readUInt32() == 2);
    }
}

// Event review 198/1b4 (FIXER EQ): the client marks only an unread listed
// letter and says UPDATE_PENDING_MAIL (then the waiting mail gone) before
// MAIL_INBOX_UPDATE; the client say MAIL_INBOX_UPDATE only for a listed letter
// / an attachment it still holds.
TEST_CASE("mail events follow as the client says them", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.handler().getInventoryHandler()->openMailbox(0xF110000000000099ull);
    wowee::network::Packet next(wowee::game::wireOpcode(Opcode::MSG_QUERY_NEXT_MAIL_TIME));
    next.writeFloat(0.0f);   // mail there now, from 0x77
    next.writeUInt32(1);
    next.writeUInt64(0x77);
    for (uint32_t v : {0u, 0u, 41u}) next.writeUInt32(v);
    next.writeFloat(0.0f);
    s.receive(next);
    wowee::network::Packet m;
    m.writeUInt32(501);
    m.writeUInt8(0);
    m.writeUInt64(0x77);
    for (uint32_t v : {0u, 0u, 41u, 0u, 0u}) m.writeUInt32(v);
    m.writeFloat(29.0f);
    m.writeUInt32(0);
    m.writeString("Parcel");
    m.writeString("Hello");
    m.writeUInt8(1);
    m.writeUInt8(0);
    m.writeUInt32(9001);
    m.writeUInt32(12047);
    for (int i = 0; i < 21; ++i) m.writeUInt32(0);
    for (uint32_t v : {0u, 0u, 1u, 0u, 0u, 0u}) m.writeUInt32(v);
    m.writeUInt8(0);
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_MAIL_LIST_RESULT));
    list.writeUInt32(1);
    list.writeUInt8(1);
    list.writeUInt16(static_cast<uint16_t>(m.getData().size() + 2));
    list.writeBytes(m.getData().data(), m.getData().size());
    s.receive(list);
    REQUIRE(ui.is("GetInboxNumItems() == 1"));
    ui.run("seq = '' f = CreateFrame('Frame') f:RegisterEvent('MAIL_INBOX_UPDATE') f:RegisterEvent('UPDATE_PENDING_MAIL') "
           "f:SetScript('OnEvent', function(self, e) seq = seq .. (e == 'MAIL_INBOX_UPDATE' and 'I' or 'P') end)");
    // An item the letter does not hold, a letter not listed: nothing said.
    wowee::network::Packet taken(wowee::game::wireOpcode(Opcode::SMSG_SEND_MAIL_RESULT));
    for (uint32_t v : {501u, 2u, 0u, 9999u, 1u}) taken.writeUInt32(v);
    s.receive(taken);
    wowee::network::Packet gone(wowee::game::wireOpcode(Opcode::SMSG_SEND_MAIL_RESULT));
    for (uint32_t v : {777u, 4u, 0u}) gone.writeUInt32(v);
    s.receive(gone);
    CHECK(ui.is("seq == ''"));
    CHECK(ui.is("GetInboxNumItems() == 1 and select(8, GetInboxHeaderInfo(1)) == 1"));
    // Reading it: the sender leaves the list, the waiting mail goes, then
    // the inbox; a second read asks nothing.
    ui.run("GetInboxText(1)");
    CHECK(s.sent().of(Opcode::CMSG_MAIL_MARK_AS_READ).size() == 1);
    CHECK(ui.is("seq == 'PPI'"));
    CHECK(ui.is("not HasNewMail()"));
    ui.run("GetInboxText(1)");
    CHECK(s.sent().of(Opcode::CMSG_MAIL_MARK_AS_READ).size() == 1);
    CHECK(ui.is("seq == 'PPI'"));
}

// T278: as the client has it: what a chat line's event has.
TEST_CASE("the client's own chat lines are from no one", "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.run("f = CreateFrame('Frame') f:RegisterEvent('CHAT_MSG_SYSTEM') f:RegisterEvent('CHAT_MSG_LOOT') "
           "f:RegisterEvent('CHAT_MSG_EMOTE') f:SetScript('OnEvent', function(self, e, ...) "
           "  got = {...} n = select('#', ...) event = e end)");
    s.handler().addLocalChatLine(wowee::game::ChatType::LOOT, "Ihr erhaltet Beute: x.");
    CHECK(ui.is("event == 'CHAT_MSG_LOOT' and n == 13 and got[2] == '' and got[3] == '' and got[12] == ''"));
    CHECK(ui.is("got[7] == 0 and got[8] == 0 and got[10] == 0 and got[11] == 0 and got[13] == 0"));
    // A line that is a number is text.
    s.handler().addLocalChatLine(wowee::game::ChatType::SYSTEM, "25");
    CHECK(ui.is("event == 'CHAT_MSG_SYSTEM' and got[1] == '25'"));
    // A creature's guid is none.
    wowee::game::MessageChatData line;
    line.type = wowee::game::ChatType::EMOTE;
    line.message = "x";
    line.senderName = "y";
    line.senderGuid = 0xF130000000000001ull;
    s.handler().addLocalChatMessage(line);
    CHECK(ui.is("got[2] == 'y' and got[12] == ''"));
    line.senderGuid = 0xCull;
    s.handler().addLocalChatMessage(line);
    CHECK(ui.is("got[12] == '0x000000000000000C'"));
}

// T110: as the client has it: each element of a SimpleHTML has a font of its own.
TEST_CASE("a SimpleHTML's headings have their own fonts", "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.run("h = CreateFrame('SimpleHTML', 'PlayHtml') h:SetFont('Fonts\\\\FRIZQT__.TTF', 12) "
           "h:SetFont('h1', 'Fonts\\\\MORPHEUS.TTF', 24) h:SetJustifyH('h2', 'RIGHT') h:SetSpacing('H1', 5) "
           "h:SetTextColor('H1', 1, 0, 0) h:SetTextColor(0, 1, 0) big = CreateFont('PlayBig') "
           "big:SetFont('Fonts\\\\ARIALN.TTF', 18) h:SetFontObject('H3', 'PlayBig')");
    CHECK(ui.is("select(2, h:GetFont('H1')) == 24 and select(2, h:GetFont()) == 12 and select(2, h:GetFont('p')) == 12"));
    CHECK(ui.is("h:GetFont('h1') == 'Fonts\\\\MORPHEUS.TTF' and h:GetFont('h2') == nil"));
    CHECK(ui.is("h:GetFont('h3') == 'Fonts\\\\ARIALN.TTF' and h:GetFontObject('h3') == big"));
    CHECK(ui.is("h:GetJustifyH('h2') == 'RIGHT' and h:GetJustifyH() ~= 'RIGHT'"));
    CHECK(ui.is("h:GetSpacing('h1') == 5 and h:GetSpacing() == 0"));
    CHECK(ui.is("h:GetTextColor('h1') > .99 and h:GetTextColor() == 0"));
    // It is nothing of the frame's.
    CHECK(ui.is("h:GetNumRegions() == 0 and h:GetNumChildren() == 0"));
    ui.run("n = '' for k in pairs(h) do n = n .. tostring(k) end");
    CHECK(ui.is("n == '0'"));
    const auto* html = ui.engine.widgets().findByName("PlayHtml");
    REQUIRE(html != nullptr);
    const auto* first = ui.engine.widgets().get(html->htmlHeadingFont[0]);
    REQUIRE(first != nullptr);
    CHECK(first->fontHeight == 24.0f);
    CHECK_FALSE(first->shown);

    wowee::ui::XmlNode root;
    std::string error;
    REQUIRE(wowee::ui::parseXml(
        "<Ui><SimpleHTML name=\"PlayHtml2\"><FontString inherits=\"PlayBig\"/>"
        "<FontStringHeader1 inherits=\"PlayBig\" spacing=\"4\" justifyH=\"CENTER\"><Color r=\"0\" g=\"0\" b=\"1\"/>"
        "</FontStringHeader1></SimpleHTML></Ui>",
        root, error));
    CHECK(ui.engine.buildElements(wowee::ui::emitFrameXml(root), "t.xml", [](const auto&) {}));
    CHECK(ui.is("PlayHtml2:GetFontObject('H1') == big and PlayHtml2:GetSpacing('H1') == 4 and PlayHtml2:GetSpacing() == 0"));
    CHECK(ui.is("PlayHtml2:GetJustifyH('H1') == 'CENTER' and select(3, PlayHtml2:GetTextColor('H1')) > .99"));
    CHECK(ui.is("PlayHtml2:GetFont('H2') == nil"));
}

// T274: as the client has it.
TEST_CASE("$parent in the name of what a script makes", "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.run("tip = CreateFrame('GameTooltip', 'PlayPar') a = tip:CreateFontString('$parentTextLeft1') "
           "t = tip:CreateTexture('$ParentTex') f = CreateFrame('Frame', '$parentKid', tip) "
           "n = CreateFrame('Frame', nil, tip) u = n:CreateTexture('$parentIn') k = CreateFrame('Frame', '$parentKid2', n) "
           "o = CreateFrame('Frame', '$parentZ') g = n:CreateAnimationGroup('$parentAnim')");
    CHECK(ui.is("a:GetName() == 'PlayParTextLeft1' and rawget(_G, 'PlayParTextLeft1') == a"));
    CHECK(ui.is("t:GetName() == 'PlayParTex' and rawget(_G, 'PlayParTex') == t"));
    CHECK(ui.is("f:GetName() == 'PlayParKid' and rawget(_G, 'PlayParKid') == f"));
    CHECK(ui.is("u:GetName() == 'PlayParIn' and k:GetName() == 'PlayParKid2' and rawget(_G, 'PlayParKid2') == k"));
    CHECK(ui.is("g:GetName() == 'PlayParAnim' and rawget(_G, 'PlayParAnim') == g"));
    CHECK(ui.is("o:GetName() == 'TopZ' and rawget(_G, 'TopZ') == o"));
    // No string is no name.
    CHECK(ui.is("tip:CreateTexture(true):GetName() == nil and CreateFrame('Frame', {}):GetName() == nil"));
    // What is there already keeps the name in _G, whatever it is.
    ui.run("x = CreateFrame('Frame', 'PlayDup') y = CreateFrame('Frame', 'PlayDup') z = y:CreateTexture('PlayDup') "
           "PlayOwn = 5 w = CreateFrame('Frame', 'PlayOwn')");
    CHECK(ui.is("PlayDup == x and y:GetName() == 'PlayDup' and z:GetName() == 'PlayDup'"));
    CHECK(ui.is("PlayOwn == 5 and w:GetName() == 'PlayOwn'"));
    // But for what the client has made in the interface's place.
    ui.run("before = WorldFrame world = CreateFrame('Frame', 'WorldFrame')");
    CHECK(ui.is("WorldFrame == world and before ~= world"));
    ui.run("CreateFrame('Frame', 'WorldFrame')");
    CHECK(ui.is("WorldFrame == world"));

    // A template on a frame without a name, and points by such a name.
    wowee::ui::XmlNode root;
    std::string error;
    REQUIRE(wowee::ui::parseXml(
        "<Ui><Frame name=\"PlayParT\" virtual=\"true\"><Layers><Layer><Texture name=\"$parentA\"/>"
        "<Texture name=\"$parentB\"><Anchors><Anchor point=\"LEFT\" relativeTo=\"$parentA\"/></Anchors></Texture>"
        "</Layer></Layers><Frames><Frame><Frames><Frame name=\"$parentC\"/></Frames></Frame></Frames></Frame></Ui>",
        root, error));
    CHECK(ui.engine.buildElements(wowee::ui::emitFrameXml(root), "t.xml", [](const auto&) {}));
    ui.run("CreateFrame('Frame', 'PlayParN', nil, 'PlayParT') CreateFrame('Frame', nil, PlayParN, 'PlayParT') "
           "q = CreateFrame('Frame', 'PlayParQ') m = CreateFrame('Frame', nil, q, 'PlayParT')");
    CHECK(ui.is("PlayParNA:GetParent() == PlayParN and select(2, PlayParNB:GetPoint()) == PlayParNA"));
    CHECK(ui.is("PlayParNC:GetParent():GetParent() == PlayParN"));
    CHECK(ui.is("PlayParQA:GetParent() == m and select(2, PlayParQB:GetPoint()) == PlayParQA and PlayParQC ~= nil"));
}

// T273: the player's scale is the UIParent's of the interface, which is none the tree has of
// its own; and scroll frames of a scale.
TEST_CASE("UIParent has the player's scale", "[replay][interface]") {
    Session s;
    Interface ui(s);
    auto& tree = ui.engine.widgets();
    tree.setUserScale(0.8f);
    ui.layout();
    ui.run("function near(a, b) return math.abs(a - b) < .01 end "
           "function parentIs(o) return near(o:GetScale(), .8) and near(o:GetEffectiveScale(), .8) "
           "  and near(o:GetWidth(), 1280) and near(o:GetHeight(), 960) end");
    CHECK(ui.is("parentIs(UIParent)"));
    // The XML's, which takes its place.
    ui.run("CreateFrame('Frame', 'UIParent') UIParent:SetAllPoints() kid = CreateFrame('Frame', nil, UIParent) "
           "kid:SetWidth(100) kid:SetHeight(100) kid:SetPoint('TOPLEFT') own = CreateFrame('Frame') own:SetAllPoints()");
    ui.layout();
    CHECK(ui.is("parentIs(UIParent) and near(kid:GetEffectiveScale(), .8) and near(kid:GetRight(), 100)"));
    CHECK(ui.is("near(own:GetEffectiveScale(), 1) and near(own:GetHeight(), 768)"));
    CHECK(ui.is("near(GetScreenHeight(), 960)"));
    ui.run("UIParent:SetScale(.5)");
    CHECK(ui.is("near(UIParent:GetScale(), .5) and near(UIParent:GetHeight(), 1536) and near(kid:GetEffectiveScale(), .5)"));
    tree.setUserScale(0.8f);
    CHECK(ui.is("parentIs(UIParent)"));

    for (const char* parent : {"UIParent", "kid", "nil"}) {
        INFO(parent);
        ui.run(std::string("kid:SetScale(.7) f = CreateFrame('ScrollFrame', nil, ") + parent + ") f:SetWidth(100) f:SetHeight(100) "
               "f:SetPoint('TOPLEFT', UIParent, 'TOPLEFT', 10, -10) c = CreateFrame('Frame', nil, f) c:SetWidth(150) c:SetHeight(240) "
               "f:SetScrollChild(c)");
        ui.layout();
        ui.engine.updateScrollRanges();
        CHECK(ui.is("near(f:GetVerticalScrollRange(), 140) and near(f:GetHorizontalScrollRange(), 50)"));
        ui.run("f:SetVerticalScroll(50) f:SetHorizontalScroll(20)");
        ui.layout();
        CHECK(ui.is("near(c:GetTop() - f:GetTop(), 50) and near(c:GetLeft() - f:GetLeft(), -20)"));
    }
}

// T269: as the client has it.
TEST_CASE("a texture's and a string's alpha is its colour's", "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.run("t = UIParent:CreateTexture('PlayAlphaT') w = UIParent:CreateFontString() F = CreateFrame('Frame') "
           "function near(a, b) return math.abs(a - b) < 1e-6 end "
           "function alphas(o, a) local c = 1 if o.GetVertexColor and o == t then c = select(4, o:GetVertexColor()) "
           "  elseif o == w then c = select(4, o:GetTextColor()) end "
           "  return near(o:GetAlpha(), a / 255) and near(c, a * .00392156) end");
    ui.run("t:SetVertexColor(1, 1, 1, .5)");
    CHECK(ui.is("alphas(t, 128)"));
    ui.run("t:SetAlpha(1)");
    CHECK(ui.is("alphas(t, 255)"));
    // SetAlpha cuts, a colour rounds.
    ui.run("t:SetAlpha(.5) t:SetVertexColor(1, 0, 0)");
    CHECK(ui.is("alphas(t, 127) and t:GetVertexColor() > .99 and select(2, t:GetVertexColor()) == 0"));
    // A table in the fourth place is no number; what is none of the first three is 0.
    ui.run("t:SetVertexColor(nil, 2, -1, {})");
    CHECK(ui.is("alphas(t, 127) and t:GetVertexColor() == 0 and select(2, t:GetVertexColor()) > .99 "
                "and select(3, t:GetVertexColor()) == 0"));
    ui.run("t:SetVertexColor(1, 1, 1, 1)");
    CHECK(ui.is("alphas(t, 255)"));
    // A string's: SetTextColor has an alpha of its own, SetVertexColor leaves it.
    ui.run("w:SetTextColor(1, 1, 1, .5)");
    CHECK(ui.is("alphas(w, 128)"));
    ui.run("w:SetAlpha(1)");
    CHECK(ui.is("alphas(w, 255)"));
    ui.run("w:SetAlpha(.5) w:SetVertexColor(1, 1, 0)");
    CHECK(ui.is("alphas(w, 127)"));
    ui.run("w:SetTextColor(1, 1, 1)");
    CHECK(ui.is("alphas(w, 255)"));
    // Four colours are read as white, and set again they are one.
    ui.run("t:SetVertexColor(1, 0, 0, .5) t:SetGradientAlpha('HORIZONTAL', 1, 0, 0, .5, 0, 0, 1, .5)");
    CHECK(ui.is("alphas(t, 255) and select(2, t:GetVertexColor()) > .99"));
    const auto* shown = ui.engine.widgets().findByName("PlayAlphaT");
    REQUIRE(shown != nullptr);
    CHECK(shown->gradient);
    ui.run("t:SetAlpha(.25)");
    CHECK_FALSE(ui.engine.widgets().findByName("PlayAlphaT")->gradient);
    CHECK(ui.is("alphas(t, 63)"));
    // A frame's is its own.
    ui.run("F:SetAlpha(.5)");
    CHECK(ui.is("near(F:GetAlpha(), 127 / 255)"));
}

// T268: as the client has it: a byte times 0.00392156.
TEST_CASE("colours are answered as they are kept", "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.run("function same(...) local want = {128, 64, 26, 178} for i = 1, 4 do "
           "  if math.abs((select(i, ...)) - want[i] * .00392156) > 1e-7 then return false end end return true end "
           "t = UIParent:CreateTexture() t:SetVertexColor(.5, .25, .1, .7) "
           "w = UIParent:CreateFontString() w:SetTextColor(.5, .25, .1, .7) w:SetShadowColor(.5, .25, .1, .7) "
           "e = CreateFrame('EditBox') e:SetAutoFocus(false) e:SetTextColor(.5, .25, .1, .7) "
           "b = CreateFrame('StatusBar') b:SetStatusBarColor(.5, .25, .1, .7)");
    CHECK(ui.is("same(t:GetVertexColor())"));
    CHECK(ui.is("same(w:GetTextColor())"));
    CHECK(ui.is("same(w:GetShadowColor())"));
    CHECK(ui.is("same(e:GetTextColor())"));
    // Without a texture the bar's colour is white.
    CHECK(ui.is("math.abs(b:GetStatusBarColor() - 255 * .00392156) < 1e-6"));
    ui.run("b:SetStatusBarTexture('Interface\\\\TargetingFrame\\\\UI-StatusBar')");
    CHECK(ui.is("same(b:GetStatusBarColor())"));
}

// T268: as the client has it.
TEST_CASE("a string without a font takes no text", "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.run("w = UIParent:CreateFontString('PlayNoFont') n = UIParent:CreateFontString() "
           "ok, why = pcall(w.SetText, w, 'x') ok2, why2 = pcall(n.SetFormattedText, n, '%d', 1)");
    CHECK(ui.is("not ok and why:find('PlayNoFont:SetText%(%): Font not set')"));
    CHECK(ui.is("not ok2 and why2:find('<unnamed>:SetFormattedText%(%): Font not set')"));
    CHECK(ui.is("w:GetText() == nil"));
    // T201: as the client has it.
    CHECK(ui.is("w:GetFont() == nil and select(2, w:GetFont()) == 0 and select(3, w:GetFont()) == ''"));
    CHECK(ui.is("CreateFrame('Button'):GetFontString() == nil"));
    ui.run("w:SetFont('Fonts\\\\FRIZQT__.TTF', 12) w:SetText('x') w:SetFormattedText('%d', 7)");
    CHECK(ui.is("w:GetText() == '7'"));
    // A button's own says it, with a font or without, and so does the XML's.
    ui.run("b = CreateFrame('Button') b:SetText('y')");
    CHECK(ui.is("b:GetText() == 'y' and b:GetFontString():GetText() == 'y'"));
    wowee::ui::XmlNode root;
    std::string error;
    REQUIRE(wowee::ui::parseXml("<Ui><Frame name=\"PlayNoFontXml\"><Layers><Layer>"
                                "<FontString name=\"$parentText\" text=\"z\"/></Layer></Layers></Frame></Ui>",
                                root, error));
    CHECK(ui.engine.buildElements(wowee::ui::emitFrameXml(root), "t.xml", [](const auto&) {}));
    CHECK(ui.is("PlayNoFontXmlText:GetText() == 'z'"));
}

// T262: the client answer nil for one without a name; What is above an animation is its group.
TEST_CASE("an animation's name is of its group", "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.run("f = CreateFrame('Frame', 'PlayAn', UIParent) g = f:CreateAnimationGroup() a = g:CreateAnimation('Path') "
           "p = a:CreateControlPoint()");
    CHECK(ui.is("select('#', g:GetName()) == 1 and g:GetName() == nil"));
    CHECK(ui.is("select('#', a:GetName()) == 1 and a:GetName() == nil"));
    CHECK(ui.is("select('#', p:GetName()) == 1 and p:GetName() == nil"));
    wowee::ui::XmlNode root;
    std::string error;
    REQUIRE(wowee::ui::parseXml(
        "<Ui><Frame name=\"PlayAnT\" virtual=\"true\"><Animations><AnimationGroup name=\"$parentG\">"
        "<Path name=\"$parentA\"><ControlPoints><ControlPoint name=\"$parentP\"/></ControlPoints></Path></AnimationGroup>"
        "<AnimationGroup><Alpha name=\"$parentB\"/></AnimationGroup></Animations></Frame>"
        "<Frame name=\"PlayAn2\" inherits=\"PlayAnT\"/></Ui>",
        root, error));
    CHECK(ui.engine.buildElements(wowee::ui::emitFrameXml(root), "t.xml", [](const auto&) {}));
    CHECK(ui.is("rawget(_G, 'PlayAn2G') and PlayAn2GA:GetParent() == PlayAn2G and PlayAn2GAP:GetParent() == PlayAn2GA"));
    // A group without a name: what it is on.
    CHECK(ui.is("rawget(_G, 'PlayAn2B') and PlayAn2B:GetName() == 'PlayAn2B'"));
    CHECK(ui.is("not rawget(_G, 'PlayAnTG') and not rawget(_G, 'PlayAn2A')"));
    // A script's too.
    ui.run("h = PlayAn2:CreateAnimationGroup('$parentH') b = h:CreateAnimation('Alpha', '$parentC')");
    CHECK(ui.is("h:GetName() == 'PlayAn2H' and b:GetName() == 'PlayAn2HC' and PlayAn2HC == b"));
}

// Every kind of link shows its tooltip, a quest's once it is known.
TEST_CASE("a quest's link shows its tooltip", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("tip = CreateFrame('GameTooltip', 'PlayQuestTip', UIParent) tip:Hide() tip:SetOwner(UIParent, 'ANCHOR_NONE') "
           "tip:SetHyperlink('quest:435:20')");
    CHECK(ui.is("not tip:IsShown()"));
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUEST_QUERY_RESPONSE));
    for (int i = 0; i < 65; ++i) p.writeUInt32(i == 0 ? 435u : i == 1 ? 2u : i == 2 ? 20u : 0u);
    for (const char* text : {"Escorting Erland", "Escort Erland.", "Details.", "", ""}) p.writeString(text);
    for (int i = 0; i < 16 + 12; ++i) p.writeUInt32(0);
    for (int i = 0; i < 4; ++i) p.writeString("");
    s.receive(p);
    ui.run("__WoweeQuestQueryAnswered(435)");
    CHECK(ui.is("tip:IsShown() and tip:NumLines() == 3"));
    ui.run("tip:SetHyperlink('quest:435:20')");   // and its second click closes it
    CHECK(ui.is("not tip:IsShown()"));
    ui.run("tip:SetOwner(UIParent, 'ANCHOR_NONE') tip:SetHyperlink('|cffffff00|Hquest:435:20|h[x]|h|r')");
    CHECK(ui.is("tip:IsShown() and tip:NumLines() == 3"));
}

// The party is the four of its slots - in a raid the player's own subgroup -
// and the player itself, the raid its whole roster; whoever of them is out of
// view is a player all the same.
TEST_CASE("who is in the player's party and in its raid", "[replay][interface]") {
    constexpr uint64_t kNear = 0x1001, kFar = 0x1002, kPet = 0x5001, kOther = 0x2001;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto& gh = s.handler();
    CHECK(ui.is("UnitInParty('player') == 1 and not UnitInRaid('player')"));
    uint32_t sendCounter = 0;   // the server's, one on per roster
    const auto group = [&](uint8_t type) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
        p.writeUInt8(type);
        for (int i = 0; i < 3; ++i) p.writeUInt8(0);
        p.writeUInt64(0x1234);
        p.writeUInt32(++sendCounter);
        p.writeUInt32(2);
        for (int i = 0; i < 2; ++i) {
            p.writeString(i == 0 ? "Nah" : "Fern");
            p.writeUInt64(i == 0 ? kNear : kFar);
            p.writeUInt8(1);
            p.writeUInt8(static_cast<uint8_t>(i));   // its subgroup
            p.writeUInt8(0);
            p.writeUInt8(0);
        }
        p.writeUInt64(Session::kPlayerGuid);
        for (int i = 0; i < 12; ++i) p.writeUInt8(0);
        s.receive(p);
    };
    group(0);   // no raid's roster in a party
    CHECK(ui.is("GetNumRaidMembers() == 0 and not UnitExists('raid1') and UnitExists('party1')"));
    group(2);
    s.receive(UpdateObject()
                  .create(kNear, wowee::game::ObjectType::PLAYER,
                          {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                           {UF::UNIT_FIELD_SUMMON, static_cast<uint32_t>(kPet)}}));
    s.receive(UpdateObject()
                  .create(kPet, wowee::game::ObjectType::UNIT,
                          {{UF::OBJECT_FIELD_ENTRY, 416}, {UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                           {UF::UNIT_FIELD_PETNUMBER, 77}}));
    s.receive(UpdateObject().create(kOther, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    const auto all = [&](uint64_t target, const char* party, const char* raid, const char* withPetParty,
                         const char* withPetRaid, const char* player) {
        gh.setTarget(target);
        const auto same = [&](const std::string& call, const char* answer) {
            INFO(target << " " << call);
            CHECK(ui.is(call + "('target') == " + answer));
        };
        same("UnitInParty", party);
        ui.run("inRaid = UnitInRaid('target') and 1");
        CHECK(ui.is(std::string("inRaid == ") + raid));
        same("UnitPlayerOrPetInParty", withPetParty);
        same("UnitPlayerOrPetInRaid", withPetRaid);
        same("UnitIsPlayer", player);
    };
    all(kNear, "1", "1", "1", "1", "1");
    all(kFar, "nil", "1", "nil", "1", "1");       // another subgroup, out of view
    all(kPet, "nil", "nil", "1", "1", "nil");
    all(kOther, "nil", "nil", "nil", "nil", "1");
    CHECK(ui.is("UnitInParty('player') == 1 and UnitPlayerOrPetInParty('player') == nil"));
    CHECK(ui.is("UnitPlayerOrPetInRaid('player') == 1"));
    // The raid's roster has the player last.
    CHECK(ui.is("GetNumRaidMembers() == 3 and UnitInRaid('player') == 2"));
    CHECK(ui.is("UnitIsUnit('raid3', 'player') and not UnitExists('raid4')"));
    CHECK(ui.is("select(3, GetRaidRosterInfo(3)) == 1 and GetRaidRosterInfo(4) == nil"));
    CHECK(gh.unitTokensForGuid(Session::kPlayerGuid).back() == "raid3");
    ui.run("SetRaidRosterSelection(3)");
    CHECK(ui.is("GetRaidRosterSelection() == 3"));

    // A pet is of no rank, whatever its kind's.
    wowee::network::Packet creature(wowee::game::wireOpcode(Opcode::SMSG_CREATURE_QUERY_RESPONSE));
    creature.writeUInt32(416);
    creature.writeString("Wichtel");
    for (int i = 0; i < 5; ++i) creature.writeString("");
    for (uint32_t v : {0u, 3u, 23u, 1u}) creature.writeUInt32(v);
    for (uint32_t v : {0u, 0u, 4449u, 0u, 0u, 0u}) creature.writeUInt32(v);
    for (int i = 0; i < 12; ++i) creature.writeUInt32(0);
    s.receive(creature);
    CHECK(gh.getCreatureRank(416) == 1);
    gh.setTarget(kPet);
    CHECK(ui.is("UnitClassification('target') == 'normal'"));
}

// A mount display; not one water can be walked on with.
TEST_CASE("a macro's mounted is true on water too", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::UNIT_FIELD_MOUNTDISPLAYID, 2404}});
    Interface ui(s);
    auto& gh = s.handler();
    REQUIRE(gh.isMounted());
    CHECK(ui.is("SecureCmdOptionParse('[mounted] a; b') == 'a'"));
    gh.movementInfoRef().flags |= static_cast<uint32_t>(wowee::game::MovementFlags::WATER_WALK);
    CHECK(ui.is("SecureCmdOptionParse('[mounted] a; b') == 'a'"));
}

// The petition record after its name, as AzerothCore sends it and the client
// reads it: body, minSignatures (+0x1110), maxSignatures (+0x1114), five words,
// a u16, the level bounds (+0x1130 / +0x1134), a count, ten strings, a word and
// the type (+0x13bc).
struct CharterRest {
    const char* body = "";
    uint32_t minSignatures = 9, maxSignatures = 9;
    int32_t minLevel = 0, maxLevel = 0;
    uint32_t type = 0;
};
static void writeCharterRest(wowee::network::Packet& p, const CharterRest& r) {
    p.writeString(r.body);
    p.writeUInt32(r.minSignatures);
    p.writeUInt32(r.maxSignatures);
    // AzerothCore's fifth word: 0 for a guild, the team size for an arena charter.
    for (uint32_t v : {r.type == 1 ? 2u : 0u, 0u, 0u, 0u, 0u}) p.writeUInt32(v);
    p.writeUInt16(0);
    p.writeUInt32(static_cast<uint32_t>(r.minLevel));
    p.writeUInt32(static_cast<uint32_t>(r.maxLevel));
    p.writeUInt32(0);
    for (int i = 0; i < 10; ++i) p.writeUInt8(0);
    p.writeUInt32(0);
    p.writeUInt32(r.type);
}

// A guild's charter is not for one in a guild.
TEST_CASE("a guild's charter is signed by those without a guild", "[replay][interface]") {
    constexpr uint64_t kOwner = 0x1001, kCharter = 0x4000000000000444ull;
    for (const bool arena : {false, true}) {
        for (const bool guilded : {false, true}) {
            INFO(arena << guilded);
            Session s;
            s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
            Interface ui(s);
            wowee::game::Character self;
            self.guid = Session::kPlayerGuid;
            self.guildId = guilded ? 5 : 0;
            s.handler().charactersRef().push_back(self);
            s.handler().setActiveCharacterGuid(self.guid);
            wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_PETITION_SHOW_SIGNATURES));
            list.writeUInt64(kCharter);
            list.writeUInt64(kOwner);
            list.writeUInt32(77);
            list.writeUInt8(0);
            s.receive(list);
            wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PETITION_QUERY_RESPONSE));
            p.writeUInt32(77);
            p.writeUInt64(kOwner);
            p.writeString("The Seven");
            writeCharterRest(p, {.type = arena ? 1u : 0u});
            s.receive(p);
            CHECK(ui.is("CanSignPetition() == 1") == (arena || !guilded));
        }
    }
}

// Event review row 17d: the client hands another player's signature, which
// passes over a signer already listed (no line, no PETITION_SHOW) and adds a
// new one whatever the result.
TEST_CASE("a signer already on the charter is passed over", "[replay][interface]") {
    constexpr uint64_t kCharter = 0x4000000000000444ull, kSigner = 0x2001;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_PETITION_SHOW_SIGNATURES));
    list.writeUInt64(kCharter);
    list.writeUInt64(Session::kPlayerGuid);
    list.writeUInt32(77);
    list.writeUInt8(1);
    list.writeUInt64(kSigner);
    list.writeUInt32(0);
    s.receive(list);
    ui.run("shows = 0 local f = CreateFrame('Frame') f:RegisterEvent('PETITION_SHOW') "
           "f:SetScript('OnEvent', function() shows = shows + 1 end)");
    const auto signs = [&s](uint64_t signer, uint32_t result) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PETITION_SIGN_RESULTS));
        p.writeUInt64(kCharter);
        p.writeUInt64(signer);
        p.writeUInt32(result);
        s.receive(p);
    };
    signs(kSigner, 0);
    CHECK(ui.is("GetNumPetitionNames() == 1"));
    signs(kSigner + 1, 1);   // a result other than 0 still lists the signer
    CHECK(ui.is("GetNumPetitionNames() == 2"));
    // Its record never came (no SMSG_PETITION_QUERY_RESPONSE): no PETITION_SHOW.
    CHECK(ui.is("shows == 0"));
}

// The whole record is kept. GetPetitionInfo answers the type word (+0x13bc:
// guild / arena / other), the body, maxSignatures (+0x1114) and minSignatures
// (+0x1110); CanSignPetition stops at maxSignatures, and only for a guild or
// arena one; OfferPetition holds to the level bounds and leads with
// minSignatures + 1 for an arena charter.
TEST_CASE("a charter is what its whole record says", "[replay][interface]") {
    constexpr uint64_t kOther = 0x1001, kCharter = 0x4000000000000444ull;
    const auto setUp = [&](Session& s, const CharterRest& rest, uint32_t signers) {
        s.setConnected(true);
        s.handler().setFactionTemplates({{35u, {.id = 35, .faction = 31, .factionGroup = 1, .friendGroup = 1}}});
        s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                       {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}});
        s.receive(UpdateObject().create(kOther, wowee::game::ObjectType::PLAYER,
                                        {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                         {UF::UNIT_FIELD_LEVEL, 30}, {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}}));
        wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_PETITION_SHOW_SIGNATURES));
        list.writeUInt64(kCharter);
        list.writeUInt64(kOther);   // not ours, so CanSignPetition's owner check does not stop it
        list.writeUInt32(77);
        list.writeUInt8(static_cast<uint8_t>(signers));
        for (uint32_t i = 0; i < signers; ++i) {
            list.writeUInt64(0x2000 + i);
            list.writeUInt32(0);
        }
        s.receive(list);
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PETITION_QUERY_RESPONSE));
        p.writeUInt32(77);
        p.writeUInt64(kOther);
        p.writeString("The Seven");
        writeCharterRest(p, rest);
        s.receive(p);
    };
    SECTION("GetPetitionInfo") {
        using Row = std::pair<uint32_t, const char*>;
        for (const auto& [type, name] : {Row{0u, "guild"}, Row{1u, "arena"}, Row{4u, "other"}}) {
            Session s;
            Interface ui(s);
            setUp(s, {.body = "Join us", .minSignatures = 2, .maxSignatures = 5, .type = type}, 0);
            ui.run("a, b, c, d, e, f, g = GetPetitionInfo()");
            INFO(type);
            CHECK(ui.is(std::string("a == '") + name + "' and b == 'The Seven' and c == 'Join us' and d == 5 and g == 2"));
        }
    }
    SECTION("CanSignPetition stops at maxSignatures") {
        for (const uint32_t type : {0u, 4u}) {
            for (const uint32_t signers : {4u, 5u}) {
                Session s;
                Interface ui(s);
                setUp(s, {.minSignatures = 2, .maxSignatures = 5, .type = type}, signers);
                INFO(type << " " << signers);
                CHECK(ui.is("CanSignPetition() == 1") == (type == 4 || signers < 5));
            }
        }
    }
    SECTION("OfferPetition") {
        using Row = std::tuple<int32_t, int32_t, bool>;
        for (const auto& [minLevel, maxLevel, offered] :
             {Row{0, 0, true}, Row{31, 0, false}, Row{30, 30, true}, Row{0, 29, false}}) {
            for (const uint32_t type : {0u, 1u}) {
                Session s;
                Interface ui(s);
                setUp(s, {.minSignatures = 2, .minLevel = minLevel, .maxLevel = maxLevel, .type = type}, 0);
                s.handler().setTarget(kOther);
                ui.run("OfferPetition()");
                const auto offers = s.sent().of(Opcode::CMSG_OFFER_PETITION);
                INFO(minLevel << " " << maxLevel << " " << type);
                REQUIRE(offers.size() == (offered ? 1u : 0u));
                if (offered) {
                    auto offer = offers[0];
                    offer.setReadPos(0);
                    CHECK(offer.readUInt32() == (type == 1 ? 3u : 0u));
                    CHECK(offer.readUInt64() == kCharter);
                    CHECK(offer.readUInt64() == kOther);
                }
            }
        }
    }
}

// By the map the place is on, wherever the player is (T302: a corpse on the
// other continent had no place).
TEST_CASE("a corpse on another map has its place on that map", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 1}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::PLAYER_FLAGS, 0x10}});
    Interface ui(s);
    uint32_t askedMap = 0;
    glm::vec3 askedAt(0.0f);
    wowee::addons::LuaServices services;
    services.mapUVForPlace = [&](uint32_t map, float x, float y, float z, float& u, float& v) {
        askedMap = map;
        askedAt = glm::vec3(x, y, z);
        u = 0.25f;
        v = 0.75f;
        return map == 1;
    };
    ui.engine.setLuaServices(services);
    const auto answer = [&](uint32_t map) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::MSG_CORPSE_QUERY));
        p.writeUInt8(1);
        p.writeUInt32(map);
        for (float f : {1318.0f, -4655.0f, 30.0f}) p.writeFloat(f);
        p.writeUInt32(map);
        p.writeUInt32(0);
        s.receive(p);
    };
    REQUIRE(s.handler().getCurrentMapId() != 1);
    answer(1);
    ui.run("x, y = GetCorpseMapPosition()");
    CHECK(ui.is("x == 0.25 and y == 0.75"));
    CHECK(askedMap == 1);
    CHECK(askedAt == glm::vec3(-4655.0f, 1318.0f, 30.0f));
    answer(530);
    ui.run("x, y = GetCorpseMapPosition()");
    CHECK(ui.is("x == 0 and y == 0"));
}

// T305: the client keeps what the page shown gives, the giver's offer and its
// reward alike; the spell's line goes by the trade spell's attribute and by
// what the spell cast at completion does.
TEST_CASE("a quest's page shows all it gives", "[replay][interface]") {
    constexpr uint64_t kGiver = 0xF130000BEC00150Eull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto& gh = s.handler();
    gh.spellNameCacheRef()[3100].name = "Blacksmithing";
    gh.spellNameCacheRef()[3100].attr = 0x20;
    gh.spellNameCacheRef()[3101].name = "Learning";
    gh.spellNameCacheRef()[3101].effectIds[0] = 36;
    const auto rewards = [](wowee::network::Packet& p) {
        p.writeUInt32(500);
        p.writeUInt32(250);
        p.writeUInt32(1240);   // honor x 10
        p.writeFloat(0.0f);
    };
    wowee::network::Packet offer(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_QUEST_DETAILS));
    offer.writeUInt64(kGiver);
    offer.writeUInt64(0);
    offer.writeUInt32(861);
    for (const char* text : {"The Way", "Details.", "Objectives."}) offer.writeString(text);
    offer.writeUInt8(0);
    for (int i = 0; i < 2; ++i) offer.writeUInt32(0);
    offer.writeUInt8(0);
    for (int i = 0; i < 2; ++i) offer.writeUInt32(0);
    rewards(offer);
    for (uint32_t v : {3100u, 3101u, 0u, 2u, 15u, 0u}) offer.writeUInt32(v);
    for (int i = 0; i < 16; ++i) offer.writeUInt32(0);
    s.receive(offer);
    CHECK(ui.is("GetRewardHonor() == 124 and GetRewardTalents() == 2 and GetRewardArenaPoints() == 15"));
    CHECK(ui.is("select('#', GetRewardSpell()) == 4"));
    CHECK(ui.is("select(2, GetRewardSpell()) == 'Blacksmithing' and select(3, GetRewardSpell()) == 1"));
    CHECK(ui.is("select(4, GetRewardSpell()) == 1 and GetRewardSpell() == nil"));   // no icon's file here
    CHECK(ui.is("GetQuestSpellLink():find('|Hspell:3100|h', 1, true) ~= nil"));
    CHECK(ui.is("select('#', GetQuestLogRewardSpell()) == 4 and GetQuestLogRewardTitle() == nil"));

    wowee::network::Packet pay(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_OFFER_REWARD));
    pay.writeUInt64(kGiver);
    pay.writeUInt32(862);
    for (const char* text : {"The Way", "Well done."}) pay.writeString(text);
    pay.writeUInt8(0);
    for (int i = 0; i < 5; ++i) pay.writeUInt32(0);   // flags, players, emotes, choices, items
    rewards(pay);
    for (uint32_t v : {8u, 3101u, 0u, 0u, 1u, 7u, 0u}) pay.writeUInt32(v);
    for (int i = 0; i < 15; ++i) pay.writeUInt32(0);
    s.receive(pay);
    CHECK(ui.is("GetRewardHonor() == 124 and GetRewardTalents() == 1 and GetRewardArenaPoints() == 7"));
    CHECK(ui.is("select(2, GetRewardSpell()) == 'Learning' and not select(3, GetRewardSpell())"));
    CHECK(ui.is("not select(4, GetRewardSpell())"));
    CHECK(ui.is("GetQuestSpellLink():find('|Hspell:3101|h', 1, true) ~= nil"));
}

// T325: the client puts down what the cursor holds.
TEST_CASE("a change of map empties the cursor", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::PLAYER_FIELD_COINAGE, 5000}});
    Interface ui(s);
    ui.run("PickupPlayerMoney(10)");
    REQUIRE(ui.is("GetCursorInfo() == 'money'"));
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_TRANSFER_PENDING));
    p.writeUInt32(571);
    s.receive(p);
    CHECK(ui.is("GetCursorInfo() == nil"));
}

// T329: the client stands the player up as the barber's window goes; and a stand
// state that is no chair's takes the window.
TEST_CASE("the barber's chair and window go together", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto& gh = s.handler();
    const auto state = [&](uint8_t v) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_STANDSTATE_UPDATE));
        p.writeUInt8(v);
        s.receive(p);
    };
    const auto open = [&] {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ENABLE_BARBER_SHOP));
        s.receive(p);
        state(5);
        REQUIRE(gh.isBarberShopOpen());
    };
    const auto stood = [&] { return s.sent().of(Opcode::CMSG_STANDSTATECHANGE).size(); };
    open();
    ui.run("CancelBarberShop()");
    CHECK_FALSE(gh.isBarberShopOpen());
    REQUIRE(stood() == 1);
    CHECK(s.sent().of(Opcode::CMSG_STANDSTATECHANGE).back().readUInt32() == 0);
    state(0);
    CHECK(stood() == 1);
    CHECK_FALSE(gh.takeBarberLeft());
    open();
    state(0);
    CHECK_FALSE(gh.isBarberShopOpen());
    CHECK(stood() == 1);
    CHECK(gh.takeBarberLeft());
}

// A tracking spell that runs is shown by its ActiveIconID, where it has one;
// one that does not run by its SpellIconID.
TEST_CASE("the tracking that runs is drawn with its active icon", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80}});
    auto& gh = s.handler();
    constexpr uint32_t kHerbs = 2383, kMinerals = 2580;
    for (uint32_t id : {kHerbs, kMinerals}) {
        auto& e = gh.spellNameCacheRef()[id];
        e.name = id == kHerbs ? "Find Herbs" : "Find Minerals";
        e.effectIds[0] = 6;
        e.effectAuraIds[0] = 45;
        e.activeIconId = id == kHerbs ? 900 : 0;
    }
    gh.setSpellIconPathResolver([](uint32_t id) { return "spell" + std::to_string(id); });
    gh.setIconPathResolver([](uint32_t id) { return "icon" + std::to_string(id); });
    Interface ui(s);
    {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_INITIAL_SPELLS));
        p.writeUInt8(0);
        p.writeUInt16(2);
        for (uint32_t id : {kHerbs, kMinerals}) {
            p.writeUInt32(id);
            p.writeUInt16(0);
        }
        p.writeUInt16(0);
        s.receive(p);
    }
    const auto aura = [&](uint8_t slot, uint32_t spell) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AURA_UPDATE));
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt8(slot);
        p.writeUInt32(spell);
        if (spell != 0) {
            p.writeUInt8(0x10 | 0x08 | 0x01);
            p.writeUInt8(80);
            p.writeUInt8(0);
        }
        s.receive(p);
    };
    // By name: Find Herbs first.
    CHECK(ui.is("select(2, GetTrackingInfo(1)) == 'spell2383' and not select(3, GetTrackingInfo(1))"));
    aura(3, kHerbs);
    CHECK(ui.is("select(2, GetTrackingInfo(1)) == 'icon900' and select(3, GetTrackingInfo(1)) == 1"));
    CHECK(ui.is("GetTrackingTexture() == 'icon900'"));
    CHECK(ui.is("select(2, GetTrackingInfo(2)) == 'spell2580'"));
    aura(3, 0);
    aura(4, kMinerals);   // no active icon of its own
    CHECK(ui.is("GetTrackingTexture() == 'spell2580'"));
    CHECK(ui.is("select(2, GetTrackingInfo(1)) == 'spell2383'"));
    // The client rounds the index: 1.6 is the second.
    CHECK(ui.is("select(2, GetTrackingInfo(1.6)) == 'spell2580'"));
}

// T335, T336: what the companion tab lists and which one is out, as the client asks
// them. A first effect SUMMON whose first EffectMiscValueB's SummonProperties
// row has Slot 5 is a critter - row 41 or any other of that slot (the argent
// squire's 1341) - a first aura MOUNTED a mount. A critter is out when the
// player's UNIT_FIELD_CRITTER carries its entry (a summon leaves no aura), and
// DismissCompanion sends it away with CMSG_DISMISS_CRITTER.
TEST_CASE("a companion is filed, shown out and sent away as the client does", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    constexpr uint32_t kSquire = 62609, kCub = 69536, kGuardian = 4073, kWolf = 6654, kSecondAura = 7001;
    constexpr uint32_t kSquireEntry = 33238, kCubEntry = 36909;
    struct Row {
        uint32_t id;
        const char* name;
        uint32_t effects[3], auras[3], misc0, miscB0, slot0;
    };
    const Row rows[] = {
        {kSquire, "Argent Squire", {28, 0, 0}, {0, 0, 0}, kSquireEntry, 1341, 5},
        {kCub, "Wind Rider Cub", {28, 0, 0}, {0, 0, 0}, kCubEntry, 41, 5},
        {kGuardian, "Mechanical Dragonling", {28, 0, 0}, {0, 0, 0}, 2671, 64, 0},
        {kWolf, "Brown Wolf", {6, 6, 0}, {78, 32, 0}, 14334, 0, 0},
        {kSecondAura, "Not a mount", {6, 6, 0}, {4, 78, 0}, 0, 0, 0},
    };
    for (const Row& r : rows) {
        auto& e = s.handler().spellNameCacheRef()[r.id];
        e.name = r.name;
        for (int k = 0; k < 3; ++k) {
            e.effectIds[k] = r.effects[k];
            e.effectAuraIds[k] = r.auras[k];
        }
        e.effectMiscValues[0] = r.misc0;
        e.effectMiscValuesB[0] = r.miscB0;
        e.summonSlot0 = r.slot0;
    }
    wowee::network::Packet known(wowee::game::wireOpcode(Opcode::SMSG_INITIAL_SPELLS));
    known.writeUInt8(0);
    known.writeUInt16(static_cast<uint16_t>(std::size(rows)));
    for (const Row& r : rows) {
        known.writeUInt32(r.id);
        known.writeUInt16(0);
    }
    known.writeUInt16(0);
    s.receive(known);

    CHECK(ui.is("GetNumCompanions('CRITTER') == 2"));
    CHECK(ui.is("GetNumCompanions('MOUNT') == 1"));
    // By name: the squire first.
    CHECK(ui.is("select(3, GetCompanionInfo('CRITTER', 1)) == 62609 and select(1, GetCompanionInfo('CRITTER', 1)) == 33238"));
    CHECK(ui.is("select(3, GetCompanionInfo('MOUNT', 1)) == 6654"));
    CHECK(ui.is("not select(5, GetCompanionInfo('CRITTER', 1)) and not select(5, GetCompanionInfo('CRITTER', 2))"));
    // Past the list, or before it, nothing at all.
    CHECK(ui.is("select('#', GetCompanionInfo('CRITTER', 3)) == 0"));
    CHECK(ui.is("select('#', GetCompanionInfo('MOUNT', 2)) == 0"));
    CHECK(ui.is("select('#', GetCompanionInfo('CRITTER', -1)) == 0"));

    // Row b0: the slots that summon the critter gone or come are said, the
    // others not.
    s.handler().actionBarRef()[4].type = wowee::game::ActionBarSlot::SPELL;
    s.handler().actionBarRef()[4].id = kSquire;
    s.handler().actionBarRef()[9].type = wowee::game::ActionBarSlot::SPELL;
    s.handler().actionBarRef()[9].id = kCub;
    s.handler().actionBarRef()[11].type = wowee::game::ActionBarSlot::SPELL;
    s.handler().actionBarRef()[11].id = kGuardian;
    ui.run("heard = {} slots = '' local f = CreateFrame('Frame') f:RegisterEvent('COMPANION_UPDATE') "
           "f:RegisterEvent('ACTIONBAR_SLOT_CHANGED') "
           "f:SetScript('OnEvent', function(self, event, kind) "
           "  if event == 'COMPANION_UPDATE' then heard[#heard + 1] = kind else slots = slots .. kind .. ';' end end)");
    constexpr uint64_t kSquireGuid = 0xF130000000000000ull | (uint64_t{kSquireEntry} << 24) | 0x1234u;
    const auto critter = static_cast<uint16_t>(wowee::game::fieldIndex(UF::UNIT_FIELD_CRITTER));
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{critter, static_cast<uint32_t>(kSquireGuid)},
                                                             {static_cast<uint16_t>(critter + 1),
                                                              static_cast<uint32_t>(kSquireGuid >> 32)}}));
    CHECK(ui.is("select(5, GetCompanionInfo('CRITTER', 1)) == 1 and not select(5, GetCompanionInfo('CRITTER', 2))"));
    CHECK(ui.is("#heard == 1 and heard[1] == 'CRITTER'"));
    CHECK(ui.is("slots == '5;'"));
    // The critter's button is current while it is out, the other critter's not
    // (V858 (c)).
    CHECK(ui.is("IsCurrentAction(5) == 1"));
    CHECK_FALSE(ui.is("IsCurrentAction(10)"));

    ui.run("DismissCompanion('MOUNT')");
    CHECK(s.sent().of(Opcode::CMSG_DISMISS_CRITTER).empty());
    ui.run("DismissCompanion('CRITTER')");
    const auto away = s.sent().of(Opcode::CMSG_DISMISS_CRITTER);
    REQUIRE(away.size() == 1);
    wowee::network::Packet p = away[0];
    CHECK(p.readUInt64() == kSquireGuid);

    // CallCompanion on the one out casts it, the button's toggle sends it away.
    const size_t castsBefore = s.sent().of(Opcode::CMSG_CAST_SPELL).size();
    ui.run("CallCompanion('CRITTER', 1)");
    CHECK(s.sent().of(Opcode::CMSG_DISMISS_CRITTER).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_CAST_SPELL).size() == castsBefore + 1);
    s.handler().useSpell(kSquire, 0);
    CHECK(s.sent().of(Opcode::CMSG_DISMISS_CRITTER).size() == 2);
    CHECK(s.sent().of(Opcode::CMSG_CAST_SPELL).size() == castsBefore + 1);
    // Charmed: neither way takes it off.
    const auto charmedBy = static_cast<uint16_t>(wowee::game::fieldIndex(UF::UNIT_FIELD_CHARMEDBY));
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{charmedBy, 0x77u}}));
    s.handler().useSpell(kSquire, 0);
    ui.run("DismissCompanion('CRITTER')");
    CHECK(s.sent().of(Opcode::CMSG_DISMISS_CRITTER).size() == 2);

    // Gone: its slot again, and COMPANION_UPDATE 'CRITTER'.
    ui.run("heard = {} slots = ''");
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{critter, 0u}, {static_cast<uint16_t>(critter + 1), 0u}}));
    CHECK(ui.is("#heard == 1 and heard[1] == 'CRITTER'"));
    CHECK(ui.is("slots == '5;'"));
    CHECK_FALSE(ui.is("IsCurrentAction(5)"));
}

// T298: GetRepairAllCost: 0 alone without a merchant that repairs
// (UNIT_NPC_FLAGS 0x1000); with one, the cost and 1 where something worn or
// carried - not in the bank, not flagged 0x8 - is damaged, nil where nothing is
// (MerchantFrame greys the button by it), whatever the money.
TEST_CASE("repairing all asks what is damaged of a merchant that repairs", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const auto count = [&] {
        ui.run("n = select('#', GetRepairAllCost()) cost, damaged = GetRepairAllCost()");
    };
    count();
    CHECK(ui.is("n == 1 and cost == 0"));

    const auto openMerchant = [&](uint64_t guid, uint32_t npcFlags) {
        s.receive(UpdateObject().create(guid, wowee::game::ObjectType::UNIT,
                                        {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                                         {UF::UNIT_NPC_FLAGS, npcFlags}},
                                        false));
        wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_LIST_INVENTORY));
        list.writeUInt64(guid);
        list.writeUInt8(0);
        list.writeUInt8(0);
        s.receive(list);
        REQUIRE(s.handler().isVendorWindowOpen());
    };
    // A vendor that does not repair: still 0 alone.
    openMerchant(0xF130000C67000001ull, 0x80);
    count();
    CHECK(ui.is("n == 1 and cost == 0"));

    openMerchant(0xF130000C67000002ull, 0x80 | 0x1000);
    auto& items = s.handler().onlineItemsRef();
    const auto carry = [&](uint64_t guid, int slot, uint32_t cur, uint32_t max, uint32_t flags) {
        wowee::game::ItemDef item;
        item.guid = guid;
        item.itemId = 2000 + static_cast<uint32_t>(slot);
        if (slot >= 0) s.handler().getInventory().setBackpackSlot(slot, item);
        auto& held = items[guid];
        held.entry = item.itemId;
        held.curDurability = cur;
        held.maxDurability = max;
        held.flags = flags;
    };
    carry(0x4000000000000901ull, 0, 30, 30, 0);
    count();
    CHECK(ui.is("n == 2 and cost == 0 and damaged == nil"));
    // Damaged, but flagged 0x8, or not carried (the bank's): nothing to repair.
    carry(0x4000000000000902ull, 1, 10, 30, 0x8);
    carry(0x4000000000000903ull, -1, 10, 30, 0);
    count();
    CHECK(ui.is("n == 2 and damaged == nil"));
    // Damaged in the backpack: 1, whether or not it can be paid for.
    carry(0x4000000000000904ull, 2, 10, 30, 0);
    count();
    CHECK(ui.is("n == 2 and damaged == 1"));
}

// T341: Wintergrasp's "join the battle?" dialog was empty - StaticPopup's
// BFMGR_INVITED_TO_ENTER takes its countdown from GetWorldPVPQueueStatus(1),
// which answered "none" whatever the realm had said. The client keeps the
// battle, its status, zone and when the invitation runs out and answers from
// it.
TEST_CASE("the world PvP queue is what the realm told of", "[replay][interface][battlefield]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const auto packet = [&](Opcode op, std::initializer_list<uint32_t> words, std::initializer_list<uint8_t> bytes) {
        wowee::network::Packet p(wowee::game::wireOpcode(op));
        for (uint32_t w : words) p.writeUInt32(w);
        for (uint8_t b : bytes) p.writeUInt8(b);
        s.receive(p);
    };
    // The server's clock, a fixed time whatever the machine's.
    packet(Opcode::SMSG_WORLD_STATE_UI_TIMER_UPDATE, {1000000u}, {});
    ui.run("q = {GetWorldPVPQueueStatus(1)}");
    CHECK(ui.is("q[1] == 'none' and q[2] == nil and q[3] == 0 and q[4] == 0"));
    // Queued: the realm took the request for battle 1 in Wintergrasp (4197).
    packet(Opcode::SMSG_BATTLEFIELD_MGR_QUEUE_REQUEST_RESPONSE, {1u, 4197u}, {1, 0, 0});
    ui.run("q = {GetWorldPVPQueueStatus(1)}");
    CHECK(ui.is("q[1] == 'queued' and q[3] == 1 and q[4] == 0"));
    // Invited to enter until twenty seconds on by the server's time.
    packet(Opcode::SMSG_BATTLEFIELD_MGR_ENTRY_INVITE, {1u, 4197u, 1000020u}, {});
    ui.run("q = {GetWorldPVPQueueStatus(1)}");
    CHECK(ui.is("q[1] == 'confirm' and q[3] == 1 and q[4] >= 19 and q[4] <= 20"));
    CHECK(ui.is("select('#', GetWorldPVPQueueStatus(2)) == 0"));
    // In the battle: none again.
    packet(Opcode::SMSG_BATTLEFIELD_MGR_ENTERED, {1u}, {1, 0, 0});
    ui.run("q = {GetWorldPVPQueueStatus(1)}");
    CHECK(ui.is("q[1] == 'none' and q[3] == 1 and q[4] == 0"));
}

// The eject's reason is one of the realm's numbers, read as the client does: 8
// the player left, 10 too low a level; the battle is on at a status of 2.
TEST_CASE("an eject from the battlefield says why as the client reads it", "[replay][interface][battlefield]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("seen = {} local f = CreateFrame('Frame') f:RegisterEvent('BATTLEFIELD_MGR_EJECTED') "
           "f:SetScript('OnEvent', function(self, event, ...) seen[#seen + 1] = {...} end)");
    const auto eject = [&](uint8_t reason, uint8_t status, uint8_t relocated) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_BATTLEFIELD_MGR_EJECTED));
        p.writeUInt32(1u);
        p.writeUInt8(reason);
        p.writeUInt8(status);
        p.writeUInt8(relocated);
        s.receive(p);
    };
    eject(10, 2, 0);
    eject(8, 1, 1);
    REQUIRE(ui.is("#seen == 2"));
    // battleID, playerExited, relocated, battleActive, lowLevel.
    CHECK(ui.is("not seen[1][2] and not seen[1][3] and seen[1][4] ~= nil and seen[1][5] ~= nil"));
    CHECK(ui.is("seen[2][2] ~= nil and seen[2][3] ~= nil and not seen[2][4] and not seen[2][5]"));
}

// T339 (c): the "consolidate buffs" box. BuffFrame.lua puts a buff in the
// summary box when UnitAura's tenth value says so, which the client answers 1
// for a spell with AttributesEx7 0x10000000 and nil for the rest; always nil,
// the box changed nothing.
TEST_CASE("a buff the spell marks for it is to be consolidated", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80}});
    auto& gh = s.handler();
    constexpr uint32_t kKings = 20217, kShield = 17;
    gh.spellNameCacheRef()[kKings].name = "Blessing of Kings";
    gh.spellNameCacheRef()[kKings].attrEx7 = 0x10000000u;
    gh.spellNameCacheRef()[kShield].name = "Power Word: Shield";
    Interface ui(s);
    const auto aura = [&](uint8_t slot, uint32_t spell) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AURA_UPDATE));
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt8(slot);
        p.writeUInt32(spell);
        p.writeUInt8(0x10 | 0x08 | 0x01);
        p.writeUInt8(80);
        p.writeUInt8(0);
        s.receive(p);
    };
    aura(0, kKings);
    aura(1, kShield);
    CHECK(ui.is("select(10, UnitAura('player', 'Blessing of Kings')) == 1"));
    CHECK(ui.is("select(10, UnitAura('player', 'Power Word: Shield')) == nil"));
    CHECK(ui.is("select(11, UnitAura('player', 'Power Word: Shield')) == 17"));
}

// T576: UnitAura's expirationTime is the aura's own end, the same at every call
// and whole milliseconds.
TEST_CASE("an aura's expiration time stays put between calls (T576)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80}});
    auto& gh = s.handler();
    constexpr uint32_t kShield = 17;
    gh.spellNameCacheRef()[kShield].name = "Power Word: Shield";
    Interface ui(s);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AURA_UPDATE));
    p.writePackedGuid(Session::kPlayerGuid);
    p.writeUInt8(0);
    p.writeUInt32(kShield);
    p.writeUInt8(0x20 | 0x10 | 0x08 | 0x01);
    p.writeUInt8(80);
    p.writeUInt8(0);
    p.writeUInt32(30000);
    p.writeUInt32(30000);
    s.receive(p);
    // The live clock, as the client runs: GetTime and the auras' receipt
    // move together.
    wowee::core::holdTestClock(false);
    ui.run("e1 = select(7, UnitAura('player', 'Power Word: Shield')) "
           "local x = 0 for i = 1, 200000 do x = x + i end "
           "e2 = select(7, UnitAura('player', 'Power Word: Shield'))");
    CHECK(ui.is("e1 == e2"));
    CHECK(ui.is("math.abs(e1 * 1000 - math.floor(e1 * 1000 + 0.5)) < 1e-6"));
    CHECK(ui.is("e1 - GetTime() > 29 and e1 - GetTime() <= 30.001"));
}

// Found by AD in code: UnitAura's eighth value is the caster's unit token as
// the client finds it - also for a caster that is a totem or guardian of
// someone with a token (CREATEDBY / CHARMEDBY), here the player's own totem ->
// "player"; WoWee knew player/target/focus/pet only, so the player's totem
// buffs read nil. An aura not found answers no value.
TEST_CASE("an aura's caster answers by its token or its maker's", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80}});
    auto& gh = s.handler();
    constexpr uint64_t kTotem = 0xF130000F5A000001ull, kWolf = 0xF130000299000002ull, kStray = 0xF130000299000003ull;
    const uint32_t lo = static_cast<uint32_t>(Session::kPlayerGuid), hi = static_cast<uint32_t>(Session::kPlayerGuid >> 32);
    s.receive(UpdateObject().create(kTotem, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 5}, {UF::UNIT_FIELD_MAXHEALTH, 5},
                                     {UF::UNIT_FIELD_CREATEDBY, lo}}));
    REQUIRE(hi == 0);   // the maker's guid is its low half alone
    s.receive(UpdateObject().create(kWolf, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 5}, {UF::UNIT_FIELD_MAXHEALTH, 5}}));
    s.receive(UpdateObject().create(kStray, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 5}, {UF::UNIT_FIELD_MAXHEALTH, 5}}));
    constexpr uint32_t kStrength = 8076, kHowl = 1002, kBite = 1003;
    gh.spellNameCacheRef()[kStrength].name = "Strength of Earth";
    gh.spellNameCacheRef()[kHowl].name = "Howl";
    gh.spellNameCacheRef()[kBite].name = "Bite";
    Interface ui(s);
    gh.setTarget(kWolf);
    const auto aura = [&](uint8_t slot, uint32_t spell, uint64_t caster) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AURA_UPDATE));
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt8(slot);
        p.writeUInt32(spell);
        p.writeUInt8(0x10 | 0x01);   // no 0x08: the caster's guid follows
        p.writeUInt8(80);
        p.writeUInt8(0);
        p.writePackedGuid(caster);
        s.receive(p);
    };
    aura(0, kStrength, kTotem);
    aura(1, kHowl, kWolf);
    aura(2, kBite, kStray);
    CHECK(ui.is("select(8, UnitAura('player', 'Strength of Earth')) == 'player'"));
    CHECK(ui.is("select(8, UnitAura('player', 'Howl')) == 'target'"));
    CHECK(ui.is("select(8, UnitAura('player', 'Bite')) == nil"));
    CHECK(ui.is("select('#', UnitAura('player', 'Nothing')) == 0"));
    CHECK(ui.is("select('#', UnitBuff('player', 9)) == 0"));
}

// Found by AD in code: CancelUnitBuff finds the aura as UnitAura does - index
// or name and rank, and the filter - and cancels only one whose aura flags say
// cancelable (0x10) or of a channelled spell (AttributesEx 0x4). WoWee
// cancelled any buff and ignored rank and filter.
TEST_CASE("CancelUnitBuff takes only a cancelable aura, by the filter", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80}});
    s.setConnected(true);
    auto& gh = s.handler();
    constexpr uint32_t kKings = 20217, kFixed = 20218, kWeak = 6788, kDrain = 5138;
    gh.spellNameCacheRef()[kKings].name = "Blessing of Kings";
    gh.spellNameCacheRef()[kFixed].name = "Fixed";
    gh.spellNameCacheRef()[kWeak].name = "Weakened Soul";
    gh.spellNameCacheRef()[kDrain].name = "Drain Mana";
    gh.spellNameCacheRef()[kDrain].attrEx = 0x4;   // channelled
    Interface ui(s);
    const auto aura = [&](uint8_t slot, uint32_t spell, uint8_t flags) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AURA_UPDATE));
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt8(slot);
        p.writeUInt32(spell);
        p.writeUInt8(flags);
        p.writeUInt8(80);
        p.writeUInt8(0);
        s.receive(p);
    };
    aura(0, kFixed, 0x08 | 0x01);          // not cancelable
    aura(1, kKings, 0x10 | 0x08 | 0x01);
    aura(2, kWeak, 0x80 | 0x08 | 0x01);    // a debuff, not cancelable
    aura(3, kDrain, 0x08 | 0x01);          // channelled
    const auto cancels = [&] { return s.sent().of(Opcode::CMSG_CANCEL_AURA).size(); };
    const size_t before = cancels();
    ui.run("CancelUnitBuff('player', 'Fixed')");                     // not cancelable
    ui.run("CancelUnitBuff('player', 'Weakened Soul', nil, 'HARMFUL')");
    ui.run("CancelUnitBuff('player', 'Blessing of Kings', 'Rank 9')");  // the rank does not match
    ui.run("CancelUnitBuff('player', 'Weakened Soul')");             // HELPFUL by default: none
    CHECK(cancels() == before);
    ui.run("CancelUnitBuff('player', 'Drain Mana')");                // channelled
    REQUIRE(cancels() == before + 1);
    CHECK(s.sent().of(Opcode::CMSG_CANCEL_AURA).back().readUInt32() == kDrain);
    ui.run("CancelUnitBuff('player', 'blessing of kings')");
    REQUIRE(cancels() == before + 2);
    CHECK(s.sent().of(Opcode::CMSG_CANCEL_AURA).back().readUInt32() == kKings);
}

// Found by AD in code: GetBindingKey pushes the keys bound to the command and
// nothing else - no value for an unbound one, one for a command with one key;
// WoWee always answered a pair padded with nils.
TEST_CASE("GetBindingKey answers only the keys there are", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("select('#', GetBindingKey('AD_NOTHING_BOUND')) == 0"));
    ui.run("SetBinding('CTRL-F9', 'TOGGLEWORLDSTATESCORES')");
    CHECK(ui.is("GetBindingKey('TOGGLEWORLDSTATESCORES') == 'CTRL-F9'"));
    CHECK(ui.is("select('#', GetBindingKey('TOGGLEWORLDSTATESCORES')) == 1"));
}

// T593: the client keeps the bindings per key and GetBindingKey answers every key of
// the command in its place; WoWee kept two per command, so a third key silently
// took the second's.
TEST_CASE("a third key joins a command's two (T593)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("SetBinding('CTRL-F5', 'EK_THREE_KEYS') SetBinding('CTRL-F6', 'EK_THREE_KEYS')");
    CHECK(ui.is("SetBinding('CTRL-F7', 'EK_THREE_KEYS') == 1"));
    CHECK(ui.is("select('#', GetBindingKey('EK_THREE_KEYS')) == 3"));
    CHECK(ui.is("select(1, GetBindingKey('EK_THREE_KEYS')) == 'CTRL-F5'"));
    CHECK(ui.is("select(2, GetBindingKey('EK_THREE_KEYS')) == 'CTRL-F6'"));
    CHECK(ui.is("select(3, GetBindingKey('EK_THREE_KEYS')) == 'CTRL-F7'"));
    CHECK(ui.is("GetBindingAction('CTRL-F6') == 'EK_THREE_KEYS'"));
    // The middle key unbound: the last moves up.
    ui.run("SetBinding('CTRL-F6')");
    CHECK(ui.is("GetBindingAction('CTRL-F6') == ''"));
    CHECK(ui.is("select('#', GetBindingKey('EK_THREE_KEYS')) == 2"));
    CHECK(ui.is("select(2, GetBindingKey('EK_THREE_KEYS')) == 'CTRL-F7'"));
    ui.run("SetBinding('CTRL-F5') SetBinding('CTRL-F7')");
    CHECK(ui.is("select('#', GetBindingKey('EK_THREE_KEYS')) == 0"));
}

// Found by AD in code (AC's note): GetFriendInfo and GetIgnoreName round the
// index to nearest (fistp), and a friend's name is found without case; WoWee
// truncated the index and compared the name exactly.
TEST_CASE("friend and ignore indices round, friend names match without case", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    auto& gh = s.handler();
    wowee::game::ContactEntry a, b, c;
    a.guid = 0x101; a.name = "Anna"; a.flags = 0x1; a.level = 10;
    b.guid = 0x102; b.name = "Bert"; b.flags = 0x1; b.level = 20;
    c.guid = 0x103; c.name = "Cleo"; c.flags = 0x2;
    gh.contactsRef() = {a, b, c};
    Interface ui(s);
    CHECK(ui.is("GetFriendInfo(1.6) == 'Bert'"));
    CHECK(ui.is("GetFriendInfo(1.2) == 'Anna'"));
    CHECK(ui.is("select(2, GetFriendInfo('bERT')) == 20"));
    CHECK(ui.is("GetIgnoreName(0.7) == 'Cleo'"));
}

// As the 3.3.5a client: the global string UNKNOWN for a class or an area with no row -
// an offline contact's are 0 - and the eight values of no contact at all;
// busy before away, each its global string.
TEST_CASE("an offline friend's class and area are UNKNOWN, as is no friend's", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    auto& gh = s.handler();
    wowee::game::ContactEntry off, both;
    off.guid = 0x101; off.name = "Anna"; off.flags = 0x1;
    both.guid = 0x102; both.name = "Bert"; both.flags = 0x1; both.status = 0x1 | 0x2 | 0x4;
    gh.contactsRef() = {off, both};
    Interface ui(s);
    ui.run("unknownText = select(3, GetFriendInfo(1))");
    CHECK(ui.is("unknownText ~= '' and (unknownText == UNKNOWN or unknownText == 'Unknown')"));
    CHECK(ui.is("select(4, GetFriendInfo(1)) == unknownText"));
    CHECK(ui.is("select('#', GetFriendInfo(9)) == 8"));
    CHECK(ui.is("GetFriendInfo(9) == nil and select(2, GetFriendInfo(9)) == 0"));
    CHECK(ui.is("select(3, GetFriendInfo(9)) == unknownText and select(4, GetFriendInfo(9)) == unknownText"));
    CHECK(ui.is("select(6, GetFriendInfo(9)) == '' and select(5, GetFriendInfo(9)) == nil"));
    CHECK(ui.is("select('#', GetFriendInfo('nobody')) == 8"));
    CHECK(ui.is("select(6, GetFriendInfo(2)) == (CHAT_FLAG_DND or '<DND>')"));
}

// T476: SMSG_FRIEND_STATUS 0x0f / 0x10 add and remove the ignore row; a row the
// contact list brought before its name is named by the name answer; DelIgnore /
// RemoveFriend find rows by name without case. The mute list's unnamed results
// 0x12 / 0x13 / 0x14 / 0x18 are a line at once, 0x19 is nothing, a result past
// 0x1b is ERR_FRIEND_ERROR (its default, 0x119).
TEST_CASE("SMSG_FRIEND_STATUS's mute and unknown results say their lines", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    ui.run("lines = {} local f = CreateFrame('Frame') f:RegisterEvent('CHAT_MSG_SYSTEM') "
           "f:SetScript('OnEvent', function(self, e, msg) lines[#lines + 1] = msg end)");
    const auto status = [&](uint8_t result) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_FRIEND_STATUS));
        p.writeUInt8(result);
        p.writeUInt64(0xA);
        s.receive(p);
    };
    for (const uint8_t result : {0x12, 0x13, 0x14, 0x18}) status(result);
    CHECK(ui.is("#lines == 4"));
    status(0x19);
    CHECK(ui.is("#lines == 4"));
    status(0x30);
    CHECK(ui.is("#lines == 5"));
    CHECK(ui.is("lines[1] ~= lines[2] and lines[2] ~= lines[4] and lines[5] ~= lines[4]"));
}

TEST_CASE("the ignore list follows SMSG_FRIEND_STATUS", "[replay][interface]") {
    constexpr uint64_t kMuh = 0xA, kToti = 0xB;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    const auto name = [&](uint64_t guid, const char* text) {
        wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
        answer.writePackedGuid(guid);
        answer.writeUInt8(0);
        answer.writeString(text);
        answer.writeString("");
        for (int i = 0; i < 4; ++i) answer.writeUInt8(i == 0 ? 2 : 0);
        s.receive(answer);
    };
    const auto status = [&](uint8_t result, uint64_t guid) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_FRIEND_STATUS));
        p.writeUInt8(result);
        p.writeUInt64(guid);
        if (result == 7) p.writeString("");
        s.receive(p);
    };
    // The login list: an ignore whose name is not known yet.
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_CONTACT_LIST));
    list.writeUInt32(7);
    list.writeUInt32(1);
    list.writeUInt64(kMuh);
    list.writeUInt32(0x2);
    list.writeString("");
    s.receive(list);
    CHECK(ui.is("GetNumIgnores() == 1"));
    name(kMuh, "Muh");
    CHECK(ui.is("GetIgnoreName(1) == 'Muh'"));
    ui.run("DelIgnore('muh')");
    REQUIRE(s.sent().of(Opcode::CMSG_DEL_IGNORE).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_DEL_IGNORE)[0].readUInt64() == kMuh);
    CHECK(ui.is("GetNumIgnores() == 1"));      // until the realm says so
    status(0x10, kMuh);
    CHECK(ui.is("GetNumIgnores() == 0"));
    status(0x0F, kMuh);                        // added again
    CHECK(ui.is("GetNumIgnores() == 1 and GetIgnoreName(1) == 'Muh'"));
    ui.run("AddOrDelIgnore('MUH')");
    CHECK(s.sent().of(Opcode::CMSG_DEL_IGNORE).size() == 2);
    CHECK(s.sent().of(Opcode::CMSG_ADD_IGNORE).empty());
    // A friend added while its name is still to come is found once it is.
    status(7, kToti);
    name(kToti, "Toti");
    ui.run("RemoveFriend('toti')");
    REQUIRE(s.sent().of(Opcode::CMSG_DEL_FRIEND).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_DEL_FRIEND)[0].readUInt64() == kToti);
}

// An invitation raises PARTY_INVITE_REQUEST before its ERR_INVITED_TO_GROUP_SS
// line.
TEST_CASE("a party invitation is announced before its line", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    ui.run("seen = {} local f = CreateFrame('Frame') f:RegisterEvent('PARTY_INVITE_REQUEST') "
           "f:RegisterEvent('CHAT_MSG_SYSTEM') f:SetScript('OnEvent', function(_, e) seen[#seen + 1] = e end)");
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_GROUP_INVITE));
    p.writeUInt8(1);
    p.writeString("Muh");
    s.receive(p);
    CHECK(ui.is("seen[1] == 'PARTY_INVITE_REQUEST' and seen[2] == 'CHAT_MSG_SYSTEM' and #seen == 2"));
}

// A result's name that comes back as nobody says ERR_FRIEND_ERROR, flags the
// row 'deleted' and asks the realm to drop it (CMSG_DEL_FRIEND /
// CMSG_DEL_IGNORE); the realm's removal of that row says ERR_FRIEND_DELETED /
// ERR_IGNORE_DELETED at once without asking for the name again.
TEST_CASE("a contact row whose name is nobody is dropped as deleted", "[replay][interface]") {
    constexpr uint64_t kGone = 0xA, kLost = 0xB;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    const auto nobody = [&](uint64_t guid) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
        p.writePackedGuid(guid);
        p.writeUInt8(1);
        s.receive(p);
    };
    const auto status = [&](uint8_t result, uint64_t guid) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_FRIEND_STATUS));
        p.writeUInt8(result);
        p.writeUInt64(guid);
        if (result == 7) p.writeString("");
        s.receive(p);
    };
    const auto lastLine = [&]() {
        const auto& h = s.handler().getChatHistory();
        return h.empty() ? std::string() : h.back().message;
    };
    const auto says = [&](const char* english, const char* german) {
        const std::string line = lastLine();
        return line == english || line == german;
    };
    status(0x0F, kGone);
    CHECK(ui.is("GetNumIgnores() == 1"));
    nobody(kGone);
    CHECK(says("Unknown friend response from server.", "Antwort eines unbekannten Freundes vom Server."));
    REQUIRE(s.sent().of(Opcode::CMSG_DEL_IGNORE).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_DEL_IGNORE)[0].readUInt64() == kGone);
    CHECK(ui.is("GetNumIgnores() == 1"));      // until the realm says so
    const size_t asked = s.sent().of(Opcode::CMSG_NAME_QUERY).size();
    status(0x10, kGone);
    CHECK(ui.is("GetNumIgnores() == 0"));
    CHECK(says("A character no longer exists and has been removed from your ignore list.",
               "Ein Charakter existiert nicht l\xC3\xA4nger und wurde aus der Ignorierliste entfernt."));
    CHECK(s.sent().of(Opcode::CMSG_NAME_QUERY).size() == asked);
    CHECK(s.sent().of(Opcode::CMSG_DEL_IGNORE).size() == 1);
    // The friend list the same way.
    status(7, kLost);
    nobody(kLost);
    REQUIRE(s.sent().of(Opcode::CMSG_DEL_FRIEND).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_DEL_FRIEND)[0].readUInt64() == kLost);
    CHECK(ui.is("GetNumFriends() == 1"));
    status(5, kLost);
    CHECK(ui.is("GetNumFriends() == 0"));
    CHECK(says("A character no longer exists and has been removed from your friends list.",
               "Ein Charakter existiert nicht l\xC3\xA4nger und wurde aus der Kontaktliste entfernt."));
    CHECK(s.sent().of(Opcode::CMSG_DEL_FRIEND).size() == 1);
}

// A friend result raises FRIENDLIST_UPDATE, an ignore result IGNORELIST_UPDATE
// - the ignore list's own add and removal once more first - and an error result
// neither.
TEST_CASE("friend status results raise their own list's event", "[replay][interface]") {
    constexpr uint64_t kMuh = 0xA;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
    answer.writePackedGuid(kMuh);
    answer.writeUInt8(0);
    answer.writeString("Muh");
    answer.writeString("");
    for (int i = 0; i < 4; ++i) answer.writeUInt8(i == 0 ? 2 : 0);
    s.receive(answer);
    const auto status = [&](uint8_t result) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_FRIEND_STATUS));
        p.writeUInt8(result);
        p.writeUInt64(kMuh);
        if (result == 2) {
            p.writeUInt8(0);
            for (int i = 0; i < 3; ++i) p.writeUInt32(1);
        }
        s.receive(p);
    };
    ui.run("ev = {} cal = {} local f = CreateFrame('Frame') f:RegisterEvent('FRIENDLIST_UPDATE') "
           "f:RegisterEvent('IGNORELIST_UPDATE') f:SetScript('OnEvent', function(_, e) "
           "ev[#ev + 1] = e .. ':' .. GetNumIgnores() end) "
           "local c = CreateFrame('Frame') c:RegisterEvent('CALENDAR_UPDATE_EVENT_LIST') "
           "c:RegisterEvent('CALENDAR_UPDATE_PENDING_INVITES') c:SetScript('OnEvent', function(_, e) "
           "cal[#cal + 1] = e end)");
    status(0x0F);
    CHECK(ui.is("#ev == 2 and ev[1] == 'IGNORELIST_UPDATE:1' and ev[2] == 'IGNORELIST_UPDATE:1'"));
    // The calendar built again with the ignore list.
    CHECK(ui.is("#cal == 2 and cal[1] == 'CALENDAR_UPDATE_EVENT_LIST' and "
                "cal[2] == 'CALENDAR_UPDATE_PENDING_INVITES'"));
    ui.run("ev = {} cal = {}");
    status(0x10);
    CHECK(ui.is("#ev == 2 and ev[1] == 'IGNORELIST_UPDATE:0' and ev[2] == 'IGNORELIST_UPDATE:0'"));
    CHECK(ui.is("#cal == 2"));
    ui.run("cal = {}");
    status(0x10);   // not held: no calendar rebuild
    CHECK(ui.is("#cal == 0"));
    status(0x0F);
    ui.run("cal = {}");
    status(0x10);
    ui.run("ev = {}");
    status(0x10);   // not on the list: the line's event only
    CHECK(ui.is("#ev == 1 and ev[1] == 'IGNORELIST_UPDATE:0'"));
    ui.run("ev = {}");
    status(0x04);   // ERR_FRIEND_NOT_FOUND: nothing
    CHECK(ui.is("#ev == 0"));
    status(0x02);
    CHECK(ui.is("#ev == 1 and ev[1] == 'FRIENDLIST_UPDATE:0'"));
}

// ShowFriends asks for the friend list alone, and SMSG_CONTACT_LIST replaces
// only the lists its mask names - the ignore row the login list brought stays.
TEST_CASE("ShowFriends asks for the friends; a list replaces only its mask's lists", "[replay][interface]") {
    constexpr uint64_t kAnna = 0xA, kMuh = 0xB;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    const auto row = [](wowee::network::Packet& p, uint64_t guid, uint32_t flags) {
        p.writeUInt64(guid);
        p.writeUInt32(flags);
        p.writeString("");
        if (flags & 0x1) p.writeUInt8(0);   // offline
    };
    wowee::network::Packet login(wowee::game::wireOpcode(Opcode::SMSG_CONTACT_LIST));
    login.writeUInt32(7);
    login.writeUInt32(2);
    row(login, kAnna, 0x1);
    row(login, kMuh, 0x2);
    s.receive(login);
    CHECK(ui.is("GetNumFriends() == 1 and GetNumIgnores() == 1"));
    ui.run("ShowFriends() ShowFriends()");
    const auto asks = s.sent().of(Opcode::CMSG_CONTACT_LIST);
    REQUIRE(asks.size() == 2);
    auto first = asks[0];
    CHECK(first.readUInt32() == 1);
    // The friends-only answer: the friend list is its one row, the ignore
    // row is left alone.
    wowee::network::Packet friends(wowee::game::wireOpcode(Opcode::SMSG_CONTACT_LIST));
    friends.writeUInt32(1);
    friends.writeUInt32(1);
    row(friends, kAnna, 0x1);
    s.receive(friends);
    CHECK(ui.is("GetNumFriends() == 1 and GetNumIgnores() == 1"));
    // An ignore-only answer with no rows empties the ignore list, not the friends.
    wowee::network::Packet ignores(wowee::game::wireOpcode(Opcode::SMSG_CONTACT_LIST));
    ignores.writeUInt32(2);
    ignores.writeUInt32(0);
    s.receive(ignores);
    CHECK(ui.is("GetNumFriends() == 1 and GetNumIgnores() == 0"));
    // SetFriendNotes keeps the note on the row at once.
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
    answer.writePackedGuid(kAnna);
    answer.writeUInt8(0);
    answer.writeString("Anna");
    answer.writeString("");
    for (int i = 0; i < 4; ++i) answer.writeUInt8(i == 0 ? 2 : 0);
    s.receive(answer);
    ui.run("SetFriendNotes('anna', 'hi')");
    CHECK(s.sent().of(Opcode::CMSG_SET_CONTACT_NOTES).size() == 1);
    CHECK(ui.is("select(7, GetFriendInfo(1)) == 'hi'"));
}

// Each ignore row of a contact list that takes a slot builds the calendar again
// and says its pending count (0x244) - a friend row, or an ignore row the mask
// leaves out, does not.
TEST_CASE("A contact list's ignore rows rebuild the calendar", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    ui.run("cal = {} local c = CreateFrame('Frame') c:RegisterEvent('CALENDAR_UPDATE_EVENT_LIST') "
           "c:RegisterEvent('CALENDAR_UPDATE_PENDING_INVITES') c:SetScript('OnEvent', function(_, e) "
           "cal[#cal + 1] = e end)");
    const auto list = [&](uint32_t mask, std::initializer_list<std::pair<uint64_t, uint32_t>> rows) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CONTACT_LIST));
        p.writeUInt32(mask);
        p.writeUInt32(static_cast<uint32_t>(rows.size()));
        for (const auto& [guid, flags] : rows) {
            p.writeUInt64(guid);
            p.writeUInt32(flags);
            p.writeString("");
            if (flags & 0x1) p.writeUInt8(0);
        }
        s.receive(p);
    };
    // The names known beforehand: no list event waits for one (row 158).
    for (const auto& [guid, text] : {std::pair<uint64_t, const char*>{0xA, "Aa"}, {0xB, "Bb"}, {0xC, "Cc"},
                                     {0xD, "Dd"}}) {
        wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
        answer.writePackedGuid(guid);
        answer.writeUInt8(0);
        answer.writeString(text);
        answer.writeString("");
        for (int i = 0; i < 4; ++i) answer.writeUInt8(i == 0 ? 2 : 0);
        s.receive(answer);
    }
    list(7, {{0xA, 0x1}, {0xB, 0x2}, {0xC, 0x2}});
    CHECK(ui.is("#cal == 4 and cal[1] == 'CALENDAR_UPDATE_EVENT_LIST' and "
                "cal[2] == 'CALENDAR_UPDATE_PENDING_INVITES' and cal[3] == 'CALENDAR_UPDATE_EVENT_LIST' and "
                "cal[4] == 'CALENDAR_UPDATE_PENDING_INVITES'"));
    ui.run("cal = {}");
    list(1, {{0xA, 0x1}, {0xB, 0x2}});
    CHECK(ui.is("#cal == 0"));
    // V840: said with no interface loaded (WoWee loads it after the login's
    // list; the client's is there before the world entry), the pairs and the list
    // events are owed and said again once, in the order they came.
    ui.run("cal = {} local l = CreateFrame('Frame') l:RegisterEvent('FRIENDLIST_UPDATE') "
           "l:RegisterEvent('IGNORELIST_UPDATE') l:SetScript('OnEvent', function(_, e) cal[#cal + 1] = e end)");
    s.handler().sayWorldStatesUnheard();
    CHECK(ui.is("#cal == 7 and cal[1] == 'CALENDAR_UPDATE_EVENT_LIST' and "
                "cal[4] == 'CALENDAR_UPDATE_PENDING_INVITES' and cal[5] == 'FRIENDLIST_UPDATE' and "
                "cal[6] == 'IGNORELIST_UPDATE' and cal[7] == 'FRIENDLIST_UPDATE'"));
    s.handler().sayWorldStatesUnheard();
    CHECK(ui.is("#cal == 7"));
    // Heard at once: nothing owed.
    s.handler().setInterfaceLoaded(true);
    ui.run("cal = {}");
    list(2, {{0xD, 0x2}});
    CHECK(ui.is("#cal == 3 and cal[3] == 'IGNORELIST_UPDATE'"));
    s.handler().sayWorldStatesUnheard();
    CHECK(ui.is("#cal == 3"));
}

// The client counts each row whose name is not cached and raises a list's event
// at its end only when none waits; the row's name callback counts it off, found
// or not, and the last one raises it.
TEST_CASE("A contact list's event waits for the names it asked for (row 158)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    s.handler().setInterfaceLoaded(true);
    Interface ui(s);
    ui.run("ev = {} local l = CreateFrame('Frame') l:RegisterEvent('FRIENDLIST_UPDATE') "
           "l:RegisterEvent('IGNORELIST_UPDATE') l:RegisterEvent('MUTELIST_UPDATE') "
           "l:SetScript('OnEvent', function(_, e) ev[#ev + 1] = e end)");
    const auto name = [&](uint64_t guid, const char* text, bool found = true) {
        wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
        answer.writePackedGuid(guid);
        answer.writeUInt8(found ? 0 : 1);
        if (found) {
            answer.writeString(text);
            answer.writeString("");
            for (int i = 0; i < 4; ++i) answer.writeUInt8(i == 0 ? 2 : 0);
        }
        s.receive(answer);
    };
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CONTACT_LIST));
    p.writeUInt32(7);
    p.writeUInt32(3);
    for (const auto& [guid, flags] : {std::pair<uint64_t, uint32_t>{0x21, 0x2}, {0x22, 0x6}, {0x23, 0x4}}) {
        p.writeUInt64(guid);
        p.writeUInt32(flags);
        p.writeString("");
    }
    s.receive(p);
    // No friend row: said at once. Ignore and mute wait for their names.
    CHECK(ui.is("#ev == 1 and ev[1] == 'FRIENDLIST_UPDATE'"));
    name(0x22, "Zwei");
    CHECK(ui.is("#ev == 1"));
    name(0x21, "Eins");
    CHECK(ui.is("#ev == 2 and ev[2] == 'IGNORELIST_UPDATE'"));
    // Not found counts off too - and the row is dropped
    // (CMSG_DEL_VOICE_IGNORE).
    CHECK(s.sent().of(Opcode::CMSG_DEL_VOICE_IGNORE).empty());
    name(0x23, "", false);
    CHECK(ui.is("#ev == 3 and ev[3] == 'MUTELIST_UPDATE'"));
    {
        auto dels = s.sent().of(Opcode::CMSG_DEL_VOICE_IGNORE);
        REQUIRE(dels.size() == 1);
        CHECK(dels[0].readUInt64() == 0x23u);
    }
    // Found: nothing dropped.
    CHECK(s.sent().of(Opcode::CMSG_DEL_IGNORE).empty());
    // A friend whose name is nobody: counted off, said, then dropped.
    {
        ui.run("ev = {}");
        wowee::network::Packet f(wowee::game::wireOpcode(Opcode::SMSG_CONTACT_LIST));
        f.writeUInt32(1);
        f.writeUInt32(1);
        f.writeUInt64(0x24);
        f.writeUInt32(0x1);
        f.writeString("");
        f.writeUInt8(0);
        s.receive(f);
        CHECK(ui.is("#ev == 0"));
        name(0x24, "", false);
        CHECK(ui.is("#ev == 1 and ev[1] == 'FRIENDLIST_UPDATE'"));
        auto dels = s.sent().of(Opcode::CMSG_DEL_FRIEND);
        REQUIRE(dels.size() == 1);
        CHECK(dels[0].readUInt64() == 0x24u);
    }
    // Names known: at the list's end.
    ui.run("ev = {}");
    wowee::network::Packet again(wowee::game::wireOpcode(Opcode::SMSG_CONTACT_LIST));
    again.writeUInt32(4);
    again.writeUInt32(1);
    again.writeUInt64(0x22);
    again.writeUInt32(0x4);
    again.writeString("");
    s.receive(again);
    CHECK(ui.is("#ev == 1 and ev[1] == 'MUTELIST_UPDATE'"));
}

// AddChatWindowChannel reads two arguments; a name with no ChatChannels.dbc row
// is kept as given with id 0, and one the window holds already - in any case -
// is not added again.
TEST_CASE("AddChatWindowChannel keeps one row per name and reads two arguments", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const auto count = [&](const char* name) {
        return "(function() local n = 0 local t = {GetChatWindowChannels(4)} "
               "for i = 1, #t, 2 do if t[i]:lower() == '" + std::string(name) + "' then n = n + 1 end end "
               "return n end)()";
    };
    CHECK(ui.is("AddChatWindowChannel(4, 'Wowee') == 0"));
    CHECK(ui.is("AddChatWindowChannel(4, 'WOWEE', 7) == 0"));
    CHECK(ui.is(count("wowee") + " == 1"));
    CHECK(ui.is("select('#', AddChatWindowChannel(11, 'Wowee')) == 0"));
}

// UnitAura's ninth value: a buff on a unit the player may attack that the
// player's spellsteal could take. The dispel types come from the last spell
// learned whose first effect is STEAL_BENEFICIAL_BUFF (126) at an enemy (target
// 6): its SpellDispelType row's mask, else the type's bit. It was nil always,
// so the target frame's stealable buffs were never lit.
TEST_CASE("a buff the player's spellsteal could take is stealable", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80},
                   {UF::UNIT_FIELD_FLAGS, 0x8}});
    auto& gh = s.handler();
    constexpr uint64_t kMammoth = 0xF130005D7C000001ull;
    s.receive(UpdateObject().create(kMammoth, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100},
                                     {UF::UNIT_FIELD_MAXHEALTH, 100},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 14}}));
    REQUIRE(gh.unitMayAttack(Session::kPlayerGuid, kMammoth));
    constexpr uint32_t kSpellsteal = 30449, kWild = 1126, kChannel = 12051, kCurse = 1714, kRegrowth = 8936;
    auto& cache = gh.spellNameCacheRef();
    cache[kSpellsteal].name = "Spellsteal";
    cache[kSpellsteal].effectIds[0] = 126;
    cache[kSpellsteal].implicitTargetsA[0] = 6;
    cache[kSpellsteal].effectMiscValues[0] = 1;  // magic
    cache[kWild].name = "Mark of the Wild";
    cache[kWild].dispelType = 1;
    cache[kChannel].name = "Evocation";
    cache[kChannel].dispelType = 1;
    cache[kChannel].attrEx = 0x4;  // channelled
    cache[kCurse].name = "Curse of Tongues";
    cache[kCurse].dispelType = 2;
    cache[kRegrowth].name = "Regrowth";
    cache[kRegrowth].dispelType = 1;
    Interface ui(s);
    gh.setTarget(kMammoth);
    const auto aura = [&](uint8_t slot, uint32_t spell, uint8_t flags) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AURA_UPDATE));
        p.writePackedGuid(kMammoth);
        p.writeUInt8(slot);
        p.writeUInt32(spell);
        p.writeUInt8(flags);
        p.writeUInt8(80);
        p.writeUInt8(0);
        s.receive(p);
    };
    aura(0, kWild, 0x10 | 0x08 | 0x01);
    aura(1, kChannel, 0x10 | 0x08 | 0x01);
    aura(2, kCurse, 0x10 | 0x08 | 0x01);
    aura(3, kRegrowth, 0x80 | 0x08 | 0x01);  // a harmful one
    // No spellsteal known: nothing is stealable.
    CHECK(ui.is("select(9, UnitAura('target', 'Mark of the Wild')) == nil"));
    wowee::network::Packet learn(wowee::game::wireOpcode(Opcode::SMSG_LEARNED_SPELL));
    learn.writeUInt32(kSpellsteal);
    learn.writeUInt16(0);
    s.receive(learn);
    CHECK(ui.is("select(9, UnitAura('target', 'Mark of the Wild')) == 1"));
    CHECK(ui.is("select(9, UnitAura('target', 'Evocation')) == nil"));
    CHECK(ui.is("select(9, UnitAura('target', 'Curse of Tongues')) == nil"));
    CHECK(ui.is("select(9, UnitAura('target', 'Regrowth', nil, 'HARMFUL')) == nil"));
    CHECK(ui.is("select(11, UnitAura('target', 'Mark of the Wild')) == 1126"));
    // The player's own buff: not on a unit the player may attack.
    wowee::network::Packet own(wowee::game::wireOpcode(Opcode::SMSG_AURA_UPDATE));
    own.writePackedGuid(Session::kPlayerGuid);
    own.writeUInt8(0);
    own.writeUInt32(kWild);
    own.writeUInt8(0x10 | 0x08 | 0x01);
    own.writeUInt8(80);
    own.writeUInt8(0);
    s.receive(own);
    CHECK(ui.is("select(9, UnitAura('player', 'Mark of the Wild')) == nil"));
}

// T347: the client refuses an item outside the spell's item class
// (SPELL_FAILED_BAD_TARGETS) and one milling or prospecting cannot take
// (CANT_BE_MILLED / _PROSPECTED) the same way: the client says it, nothing is
// sent. The refused cast is the one the cursor holds, so the client's the
// client raises UNIT_SPELLCAST_FAILED for the player and puts the cursor down;
// BG: the cursor had been left waiting.
TEST_CASE("an item milling cannot take ends the waiting cast", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("failed = {} local f = CreateFrame('Frame') f:RegisterEvent('UNIT_SPELLCAST_FAILED') "
           "f:SetScript('OnEvent', function(self, e, unit, name) failed[#failed + 1] = unit .. ':' .. name end)");
    auto& gh = s.handler();
    constexpr uint64_t kTusk = 0x4000000000000901ull;
    constexpr uint32_t kTuskEntry = 3169, kMilling = 51005, kProspecting = 31252;
    s.receive(UpdateObject().create(kTusk, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, kTuskEntry}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    auto& tusk = gh.itemInfoCacheRef()[kTuskEntry];
    tusk.entry = kTuskEntry;
    tusk.valid = true;
    tusk.itemFlags = 0;
    gh.spellNameCacheRef()[kMilling].name = "Milling";
    gh.spellNameCacheRef()[kMilling].effectIds[0] = 158;
    gh.spellNameCacheRef()[kProspecting].name = "Prospecting";
    gh.spellNameCacheRef()[kProspecting].effectIds[0] = 127;
    for (const uint32_t spell : {kMilling, kProspecting}) {
        INFO(spell);
        gh.beginSpellItemTargeting(spell, "spell");
        REQUIRE(gh.isAwaitingItemTarget());
        gh.completeItemUseOnItem(kTusk);
        CHECK_FALSE(gh.isAwaitingItemTarget());
        CHECK(s.sent().of(Opcode::CMSG_CAST_SPELL).empty());
    }
    CHECK(ui.is("#failed == 2 and failed[1] == 'player:Milling' and failed[2] == 'player:Prospecting'"));
}

// T339 (c): the video panel's "full screen glow" box writes ffxGlow, which the
// client asks before the glow is drawn; it reached no setting, so the box moved
// and the glow stayed. It is the screen glow's row now.
TEST_CASE("the full screen glow's box turns the glow", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    std::map<std::string, std::string> settings{{"screenglow", "1"}};
    wowee::addons::LuaServices services;
    services.getClientSetting = [&](const std::string& key) {
        const auto it = settings.find(key);
        return it == settings.end() ? std::string{} : it->second;
    };
    services.setClientSetting = [&](const std::string& key, const std::string& value) { settings[key] = value; };
    ui.engine.setLuaServices(services);
    CHECK(ui.is("GetCVar('ffxGlow') == '1'"));
    ui.run("SetCVar('ffxGlow', '0')");
    CHECK(settings["screenglow"] == "0");
    settings["screenglow"] = "1";
    CHECK(ui.is("GetCVar('ffxGlow') == '1'"));
}

// GetMapInfo answers three values everywhere: the WorldMapArea name or nil, the
// height the client gives, and that with its low byte raised to a power of two.
// WoWee answered one nil at Azeroth level and a fixed 668, 1002 elsewhere.
TEST_CASE("GetMapInfo answers the map's name and its two heights", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    std::string name;
    uint32_t height = 0;
    wowee::addons::LuaServices services;
    services.getMapFileName = [&] { return name; };
    services.getMapInfoHeight = [&] { return height; };
    ui.engine.setLuaServices(services);
    CHECK(ui.is("select('#', GetMapInfo()) == 3"));
    CHECK(ui.is("(function(n, h, w) return n == nil and h == 0 and w == 0 end)(GetMapInfo())"));
    name = "Barrens";
    height = 668;
    CHECK(ui.is("(function(n, h, w) return n == 'Barrens' and h == 668 and w == 768 end)(GetMapInfo())"));
    height = 0x300;   // a low byte of 0 stays
    CHECK(ui.is("select(3, GetMapInfo()) == 768"));
    height = 0x105;   // 5 -> 8
    CHECK(ui.is("select(3, GetMapInfo()) == 264"));
}

// T344: CancelItemTempEnchantment(hand) asks for the hand's equipment slot, and
// only where a weapon there has a temporary enchant. 0 and 1 went out, the
// head's and the neck's slot, and the enchant stayed.
TEST_CASE("a weapon's temporary enchant is cancelled by its slot", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto& gh = s.handler();
    constexpr uint64_t kSword = 0x4000000000000101ull, kShield = 0x4000000000000102ull;
    gh.equipSlotGuidsRef()[15] = kSword;
    gh.equipSlotGuidsRef()[16] = kShield;
    gh.onlineItemsRef()[kSword].entry = 25;
    gh.onlineItemsRef()[kSword].temporaryEnchantId = 3609;
    gh.onlineItemsRef()[kShield].entry = 2129;
    ui.run("CancelItemTempEnchantment(1)");
    auto sent = s.sent().of(Opcode::CMSG_CANCEL_TEMP_ENCHANTMENT);
    REQUIRE(sent.size() == 1);
    CHECK(sent.front().readUInt32() == 15);
    // The off hand has none: nothing goes out.
    ui.run("CancelItemTempEnchantment(2)");
    CHECK(s.sent().of(Opcode::CMSG_CANCEL_TEMP_ENCHANTMENT).size() == 1);
    gh.onlineItemsRef()[kShield].temporaryEnchantId = 3609;
    ui.run("CancelItemTempEnchantment(2)");
    sent = s.sent().of(Opcode::CMSG_CANCEL_TEMP_ENCHANTMENT);
    REQUIRE(sent.size() == 2);
    CHECK(sent.back().readUInt32() == 16);
}

// T346: GetCurrentTitle is the player's PLAYER_CHOSEN_TITLE as it is - 0
// without a title, as a create that leaves the field out says.
TEST_CASE("a character without a title has title 0", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("GetCurrentTitle() == 0"));
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_CHOSEN_TITLE, 42}}));
    CHECK(ui.is("GetCurrentTitle() == 42"));
}

// T348: the minimap's zoom setter keeps the level in the client's own CVar -
// minimapInsideZoom indoors, minimapZoom outside - so GetCVar("minimapZoom")
// follows the map. It stayed "3", the level kept under a name of WoWee's own.
TEST_CASE("the minimap's zoom is kept in minimapZoom and minimapInsideZoom", "[replay][interface]") {
    // The CVar store is saved as it changes: into a corner of this test's own.
    const int tag = 0;
    const std::filesystem::path root =
        wowee::test::tempRoot() /
        ("wowee_minimap_zoom_" + std::to_string(reinterpret_cast<std::uintptr_t>(&tag)));
    std::filesystem::create_directories(root);
    wowee::core::setEnvVar("WOWEE_CONFIG_ROOT", root.string().c_str());
    {
        Session s;
        s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
        Interface ui(s);
        ui.run("CreateFrame('Minimap', 'Minimap')");
        ui.run("Minimap:SetZoom(5)");
        CHECK(ui.is("Minimap:GetZoom() == 5"));
        CHECK(ui.is("GetCVar('minimapZoom') == '5'"));
        ui.run("Minimap:SetZoom(1)");
        CHECK(ui.is("GetCVar('minimapZoom') == '1'"));
        // Indoors the other one, the outside level left as it was.
        auto* map = ui.engine.widgets().findByName("Minimap");
        REQUIRE(map != nullptr);
        map->zoomIndoors = true;
        ui.run("Minimap:SetZoom(4)");
        CHECK(ui.is("GetCVar('minimapInsideZoom') == '4'"));
        CHECK(ui.is("GetCVar('minimapZoom') == '1'"));
        // Another frame sent SetZoom is not the map.
        map->zoomIndoors = false;
        ui.run("CreateFrame('Minimap', 'NotTheMap'):SetZoom(3)");
        CHECK(ui.is("GetCVar('minimapZoom') == '1'"));
    }
    wowee::core::unsetEnvVar("WOWEE_CONFIG_ROOT");
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

// T349: GetLatestCompletedAchievements walks the earned list as the client
// keeps it - the latest first by the whole time, of one time the larger UI
// order first - and leaves out the Statistics. By the day alone with the id
// breaking ties, five earned on one day came out by id.
TEST_CASE("the latest achievements come by the time of day, then by their order", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    using wowee::game::GameHandlerTestAccess;
    auto& gh = s.handler();
    GameHandlerTestAccess::setAchievementCategory(gh, 92, -1, false);  // General
    GameHandlerTestAccess::setAchievementCategory(gh, 1, -1, true);    // Statistics
    GameHandlerTestAccess::setAchievementCategory(gh, 130, 1, true);
    GameHandlerTestAccess::setAchievement(gh, 2078, 92, 5);
    GameHandlerTestAccess::setAchievement(gh, 2097, 92, 1);
    GameHandlerTestAccess::setAchievement(gh, 545, 92, 9);
    GameHandlerTestAccess::setAchievement(gh, 868, 92, 2);
    GameHandlerTestAccess::setAchievement(gh, 100, 130, 1);
    // Packed: minute, hour, weekday, day - 1, month - 1, year - 2000 from the low bits up.
    const auto at = [](uint32_t day, uint32_t hour, uint32_t minute) {
        return 26u << 24 | 10u << 20 | (day - 1) << 14 | 2u << 11 | hour << 6 | minute;
    };
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ALL_ACHIEVEMENT_DATA));
    for (const auto& [id, time] : std::vector<std::pair<uint32_t, uint32_t>>{
             {2078, at(24, 18, 5)}, {2097, at(24, 9, 0)}, {545, at(24, 18, 5)}, {868, at(23, 23, 59)},
             {100, at(25, 12, 0)}}) {
        p.writeUInt32(id);
        p.writeUInt32(time);
    }
    p.writeUInt32(0xFFFFFFFFu);
    p.writeUInt32(0xFFFFFFFFu);
    s.receive(p);
    ui.run("latest = {GetLatestCompletedAchievements()}");
    CHECK(ui.is("#latest == 4"));
    CHECK(ui.is("latest[1] == 545 and latest[2] == 2078 and latest[3] == 2097 and latest[4] == 868"));
}

namespace {
// One item in the backpack's first slot, its template known.
void carry(Session& s, uint32_t entry, uint8_t inventoryType, uint32_t bindType, uint64_t guid = 0,
           uint32_t sellPrice = 0) {
    auto& gh = s.handler();
    auto& info = gh.itemInfoCacheRef()[entry];
    info.entry = entry;
    info.valid = true;
    info.name = "Item " + std::to_string(entry);
    info.inventoryType = inventoryType;
    info.bindType = bindType;
    wowee::game::ItemDef def;
    def.itemId = entry;
    def.name = info.name;
    def.inventoryType = inventoryType;
    def.bindType = bindType;
    def.guid = guid;
    def.sellPrice = sellPrice;
    info.sellPrice = sellPrice;
    REQUIRE(gh.inventoryRef().setBackpackSlot(0, def));
}
}  // namespace

// T351: a drop on the backpack (or a bag button) moved the item but left the
// cursor's kind holding it - GetCursorInfo and CursorHasItem still answered the
// item, and the next click was taken as another drop. The client puts the
// cursor down once the move is sent.
TEST_CASE("an item put in the backpack leaves the hand", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    carry(s, 1251, 0, 0);
    ui.run("PickupContainerItem(0, 1)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    ui.run("PutItemInBackpack()");
    CHECK(ui.is("not CursorHasItem()"));
    CHECK(ui.is("GetCursorInfo() == nil"));
}

// T563: part of a stack held and put on the backpack button is split there, the
// realm choosing the slot, not the whole stack stored.
TEST_CASE("a split stack put in the backpack is split there (T563)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    auto& info = gh.itemInfoCacheRef()[2592];
    info.entry = 2592;
    info.valid = true;
    info.name = "Wool Cloth";
    info.maxStack = 20;
    gh.inventoryRef().setBagSize(3, 16);
    wowee::game::ItemDef cloth;
    cloth.itemId = 2592;
    cloth.name = "Wool Cloth";
    cloth.stackCount = 20;
    cloth.maxStack = 20;
    REQUIRE(gh.inventoryRef().setBagSlot(3, 4, cloth));
    ui.run("SplitContainerItem(4, 5, 3)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    ui.run("PutItemInBackpack()");
    CHECK(s.sent().of(Opcode::CMSG_AUTOSTORE_BAG_ITEM).empty());
    const auto splits = s.sent().of(Opcode::CMSG_SPLIT_ITEM);
    REQUIRE(splits.size() == 1);
    auto p = splits.back();
    CHECK(p.readUInt8() == 22);     // the fourth worn bag
    CHECK(p.readUInt8() == 4);
    CHECK(p.readUInt8() == 0xFF);
    CHECK(p.readUInt8() == 0xFF);
    CHECK(p.readUInt32() == 3);
    CHECK(ui.is("not CursorHasItem()"));
}

// PlaceAuctionBid wants a text and two numbers.
TEST_CASE("PlaceAuctionBid wants its three arguments", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("not pcall(PlaceAuctionBid, 'list', 1)"));
    CHECK(ui.is("not pcall(PlaceAuctionBid, nil, 1, 5)"));
    CHECK(ui.is("pcall(PlaceAuctionBid, 'LIST', 1, 5)"));
}

// PLAYER_DEAD, then the cursor put down - the handlers still see the item held,
// and after them it is back in its bag.
TEST_CASE("dying puts the held item back after PLAYER_DEAD", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    carry(s, 1251, 0, 0);
    ui.run("heldAtDeath = nil local f = CreateFrame('Frame') f:RegisterEvent('PLAYER_DEAD') "
           "f:SetScript('OnEvent', function() heldAtDeath = CursorHasItem() and 1 or 0 end)");
    ui.run("PickupContainerItem(0, 1)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    const auto health = static_cast<uint16_t>(wowee::game::fieldIndex(UF::UNIT_FIELD_HEALTH));
    s.receive(UpdateObject().valuesAt(s.handler().getPlayerGuid(), {{health, 0}}));
    CHECK(ui.is("heldAtDeath == 1"));
    CHECK(ui.is("not CursorHasItem()"));
    CHECK(ui.is("GetCursorInfo() == nil"));
}

// T352 / T351: a bind-on-equip piece dropped on its slot is parked for the
// EQUIP_BIND prompt and stays in the hand while the question is open - put down
// at once, the interface's CURSOR_UPDATE hid the prompt and its OnHide
// cancelled the equip. Accepted (EquipPendingItem), the move is made and the
// hand is empty.
TEST_CASE("a bind-on-equip piece is held while its question is open", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    carry(s, 10019, 10, 2);  // hands, bind on equip
    ui.run("asked = nil local f = CreateFrame('Frame') f:RegisterEvent('EQUIP_BIND_CONFIRM') "
           "f:SetScript('OnEvent', function(self, event, index) asked = index end)");
    ui.run("PickupContainerItem(0, 1)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    const size_t sent = s.sent().all().size();
    ui.run("PickupInventoryItem(10)");
    CHECK(ui.is("asked == 0"));
    CHECK(ui.is("CursorHasItem() == 1"));
    CHECK(s.sent().all().size() == sent);
    ui.run("EquipPendingItem(0)");
    CHECK(s.sent().all().size() > sent);
    CHECK(ui.is("not CursorHasItem()"));
}

// T353: PickupMerchantItem asks what the hand holds before the index: an item
// held is sold to the open merchant and the cursor put down, whatever index
// came - a drop on the item list arrives as PickupMerchantItem(n) through
// MerchantItemButton_OnReceiveDrag. Item n was taken up instead and the held
// one went back to its bag unsold.
TEST_CASE("an item dropped on a merchant's item is sold", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    constexpr uint64_t kVendor = 0xF130000000000101ull;
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_LIST_INVENTORY));
    list.writeUInt64(kVendor);
    list.writeUInt8(1);
    for (uint32_t v : {1u, 2901u, 100u, 0xFFFFFFFFu, 10u, 0u, 1u, 0u}) list.writeUInt32(v);
    s.receive(list);
    REQUIRE(s.handler().getVendorItems().items.size() == 1);
    carry(s, 15213, 13, 0, 0x4000000000000777ull, 100);
    ui.run("PickupContainerItem(0, 1)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    ui.run("PickupMerchantItem(1)");
    CHECK(s.sent().of(Opcode::CMSG_SELL_ITEM).size() == 1);
    CHECK(ui.is("GetCursorInfo() == nil"));
    // With nothing held the same click takes the merchant's item up.
    ui.run("PickupMerchantItem(1)");
    CHECK(ui.is("GetCursorInfo() == 'merchant'"));
}

// BuyMerchantItem puts the cursor down first, takes the quantity only when it
// is above 0 (else 1) and caps it at 255.
TEST_CASE("buying from a merchant puts the cursor down and caps the quantity", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    constexpr uint64_t kVendor = 0xF130000000000104ull;
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_LIST_INVENTORY));
    list.writeUInt64(kVendor);
    list.writeUInt8(1);
    for (uint32_t v : {1u, 2901u, 100u, 0xFFFFFFFFu, 10u, 0u, 1u, 0u}) list.writeUInt32(v);
    s.receive(list);
    REQUIRE(s.handler().getVendorItems().items.size() == 1);
    carry(s, 15213, 13, 0, 0x4000000000000778ull, 100);
    // The cursor outlives a session: what an earlier test left on it goes first.
    ui.run("ClearCursor()");
    ui.run("PickupContainerItem(0, 1)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    const auto lastCount = [&s]() -> uint32_t {
        const auto buys = s.sent().of(Opcode::CMSG_BUY_ITEM);
        if (buys.empty()) return 0;
        const auto& d = buys.back().getData();
        return static_cast<uint32_t>(d[16]) | (static_cast<uint32_t>(d[17]) << 8) |
               (static_cast<uint32_t>(d[18]) << 16) | (static_cast<uint32_t>(d[19]) << 24);
    };
    ui.run("BuyMerchantItem(1, 0)");
    CHECK(ui.is("GetCursorInfo() == nil"));
    REQUIRE(s.sent().of(Opcode::CMSG_BUY_ITEM).size() == 1);
    CHECK(lastCount() == 1);
    ui.run("BuyMerchantItem(1, 300)");
    CHECK(lastCount() == 255);
    ui.run("BuyMerchantItem(1, 5)");
    CHECK(lastCount() == 5);
    ui.run("BuyMerchantItem(1, -3)");
    CHECK(lastCount() == 1);
    // A row that is not there sends nothing.
    ui.run("BuyMerchantItem(2, 5)");
    CHECK(s.sent().of(Opcode::CMSG_BUY_ITEM).size() == 4);
}

// The comparison's offset 3 builds its tooltip with the merchant as owner,
// whose extended-cost lines come from the merchant's first slot selling that
// item id: the slot the tooltip is told.
TEST_CASE("a merchant's slot is found by its item id", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("__WoweeMerchantIndexOfItem(2901) == nil"));
    constexpr uint64_t kVendor = 0xF130000000000102ull;
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_LIST_INVENTORY));
    list.writeUInt64(kVendor);
    list.writeUInt8(3);
    for (uint32_t id : {2901u, 42943u, 42943u}) {
        for (uint32_t v : {1u, id, 100u, 0xFFFFFFFFu, 10u, 0u, 1u, 0u}) list.writeUInt32(v);
    }
    s.receive(list);
    REQUIRE(s.handler().getVendorItems().items.size() == 3);
    CHECK(ui.is("__WoweeMerchantIndexOfItem(2901) == 1"));
    CHECK(ui.is("__WoweeMerchantIndexOfItem(42943) == 2"));
    CHECK(ui.is("__WoweeMerchantIndexOfItem(15213) == nil"));
}

// SMSG_BUY_FAILED's sold out and SMSG_BUY_ITEM name the open merchant's row by
// its number (+0 of the list row), and only that merchant's packets raise
// MERCHANT_UPDATE, once a row.
TEST_CASE("a merchant's stock packets name its rows by number", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    constexpr uint64_t kVendor = 0xF130000000000103ull;
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_LIST_INVENTORY));
    list.writeUInt64(kVendor);
    list.writeUInt8(2);
    for (uint32_t v : {1u, 2901u, 100u, 5u, 10u, 0u, 1u, 0u}) list.writeUInt32(v);
    for (uint32_t v : {2u, 42943u, 100u, 3u, 10u, 0u, 1u, 0u}) list.writeUInt32(v);
    s.receive(list);
    REQUIRE(s.handler().getVendorItems().items.size() == 2);
    ui.run("updates = 0 local f = CreateFrame('Frame') f:RegisterEvent('MERCHANT_UPDATE') "
           "f:SetScript('OnEvent', function() updates = updates + 1 end)");
    const auto failed = [&](uint64_t vendor, uint32_t number) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_BUY_FAILED));
        p.writeUInt64(vendor);
        p.writeUInt32(number);
        p.writeUInt8(1);
        s.receive(p);
    };
    const auto bought = [&](uint64_t vendor, uint32_t number, uint32_t left) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_BUY_ITEM));
        p.writeUInt64(vendor);
        p.writeUInt32(number);
        p.writeUInt32(left);
        p.writeUInt32(1);
        s.receive(p);
    };
    // The item id matches no row number: nothing changes, nothing raised.
    failed(kVendor, 2901);
    CHECK(ui.is("updates == 0 and select(5, GetMerchantItemInfo(1)) == 5"));
    failed(kVendor, 2);
    CHECK(ui.is("updates == 1 and select(5, GetMerchantItemInfo(2)) == 0"));
    // Another merchant's purchase: no event.
    bought(0xF130000000000104ull, 1, 4);
    CHECK(ui.is("updates == 1 and select(5, GetMerchantItemInfo(1)) == 5"));
    bought(kVendor, 1, 4);
    CHECK(ui.is("updates == 2 and select(5, GetMerchantItemInfo(1)) == 4"));
    // The merchant closed puts down a row the cursor holds. (The cursor is the
    // process's own: an earlier case may leave one held.)
    ui.run("ClearCursor() PickupMerchantItem(1)");
    REQUIRE(ui.is("GetCursorInfo() == 'merchant'"));
    s.handler().closeVendor();
    CHECK(ui.is("GetCursorInfo() == nil"));
}

// The buyback ring reaches the merchant window through ONE watch over its twelve
// prices and twelve timestamps (registered 4): a sale's update block - the ring
// slot's guid, price and timestamp together - raises MERCHANT_UPDATE once
// (TESTER b9, V909 (d): twice).
TEST_CASE("a sale's buyback ring raises MERCHANT_UPDATE once", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto& gh = s.handler();
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_LIST_INVENTORY));
    list.writeUInt64(0xF130000000000103ull);
    list.writeUInt8(1);
    for (uint32_t v : {1u, 2901u, 100u, 5u, 10u, 0u, 1u, 0u}) list.writeUInt32(v);
    s.receive(list);
    constexpr uint64_t kWater = 0x4000000000000a01ull;
    constexpr uint32_t kWaterEntry = 159;
    s.receive(UpdateObject().create(kWater, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, kWaterEntry}, {UF::ITEM_FIELD_STACK_COUNT, 5}}));
    auto& water = gh.itemInfoCacheRef()[kWaterEntry];
    water.entry = kWaterEntry;
    water.valid = true;
    water.name = "Refreshing Spring Water";
    ui.run("updates = 0 local f = CreateFrame('Frame') f:RegisterEvent('MERCHANT_UPDATE') "
           "f:SetScript('OnEvent', function() updates = updates + 1 end)");
    const uint16_t bankBags = wowee::game::fieldIndex(UF::PLAYER_FIELD_BANKBAG_SLOT_1);
    const uint16_t price = wowee::game::fieldIndex(UF::PLAYER_FIELD_BUYBACK_PRICE_1);
    const uint16_t stamp = wowee::game::fieldIndex(UF::PLAYER_FIELD_BUYBACK_TIMESTAMP_1);
    REQUIRE(bankBags != 0xFFFF);
    REQUIRE(price != 0xFFFF);
    REQUIRE(stamp != 0xFFFF);
    const uint16_t ring = static_cast<uint16_t>(bankBags + 7 * 2);   // after the seven bank bags
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                      {{ring, static_cast<uint32_t>(kWater)},
                                       {static_cast<uint16_t>(ring + 1), static_cast<uint32_t>(kWater >> 32)},
                                       {price, 5},
                                       {stamp, 1000}}));
    CHECK(ui.is("updates == 1 and GetNumBuybackItems() == 1"));
}

// CloseTradeSkill raises TRADE_SKILL_CLOSE whether or not a trade skill window
// is open.
TEST_CASE("CloseTradeSkill says the window closed each time", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("closes = 0 local f = CreateFrame('Frame') f:RegisterEvent('TRADE_SKILL_CLOSE') "
           "f:SetScript('OnEvent', function() closes = closes + 1 end)");
    ui.run("CloseTradeSkill() CloseTradeSkill()");
    CHECK(ui.is("closes == 2"));
    // CloseTrainer only with a trainer held.
    ui.run("trainerCloses = 0 local g = CreateFrame('Frame') g:RegisterEvent('TRAINER_CLOSED') "
           "g:SetScript('OnEvent', function() trainerCloses = trainerCloses + 1 end)");
    ui.run("CloseTrainer() CloseTrainer()");
    CHECK(ui.is("trainerCloses == 0"));
}

// T350: PetCanBeRenamed reads the pet - the player's first controlled unit,
// summoned by the player - and its UNIT_CAN_BE_RENAMED bit
// (UNIT_FIELD_BYTES_2's third byte, 0x01), not a note SMSG_PET_RENAMEABLE left:
// that was nil for a renameable pet after a relog and 1 for any pet afterwards.
TEST_CASE("a pet can be renamed while its own field says so", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    constexpr uint64_t kPet = 0xF140000000000042ull;
    const auto summoner = static_cast<uint32_t>(Session::kPlayerGuid);
    const auto summonerHi = static_cast<uint32_t>(Session::kPlayerGuid >> 32);
    s.receive(UpdateObject().create(kPet, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 50},
                                     {UF::UNIT_FIELD_MAXHEALTH, 50},
                                     {UF::UNIT_FIELD_SUMMONEDBY_LO, summoner},
                                     {UF::UNIT_FIELD_SUMMONEDBY_HI, summonerHi},
                                     {UF::UNIT_FIELD_BYTES_2, 0x00010000u}}));
    s.handler().setActivePet(kPet);
    CHECK(ui.is("PetCanBeRenamed() == 1"));
    s.receive(UpdateObject().values(kPet, {{UF::UNIT_FIELD_BYTES_2, 0u}}));
    CHECK(ui.is("PetCanBeRenamed() == nil"));
    // The packet that opens the naming dialog makes no pet renameable.
    s.receive(wowee::network::Packet(wowee::game::wireOpcode(Opcode::SMSG_PET_RENAMEABLE)));
    CHECK(ui.is("PetCanBeRenamed() == nil"));
}

// T354: UnitName names an object that is not a unit by its kind
// - an item by its item record, a game object by its own name - before it
// says UNKNOWNOBJECT. A quest an item starts names the item as "questnpc", and
// the quest frame's title said "Unbekannt".
TEST_CASE("an item or a game object a token names is called by its name", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    constexpr uint64_t kSkin = 0x40000000003BC2A0ull;
    auto& info = s.handler().itemInfoCacheRef()[20310];
    info.entry = 20310;
    info.valid = true;
    info.name = "Geschundene Daemonenhaut";
    s.receive(UpdateObject().create(kSkin, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 20310}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    // The quest it starts, offered by the item (PlayerMenu::SendQuestGiverQuestDetails).
    wowee::network::Packet details(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_QUEST_DETAILS));
    details.writeUInt64(kSkin);
    details.writeUInt64(0);
    details.writeUInt32(7583);
    details.writeString("Der Verderber");
    details.writeString("Details.");
    details.writeString("Objectives.");
    details.writeUInt8(0);
    for (int i = 0; i < 2; ++i) details.writeUInt32(0);
    details.writeUInt8(0);
    for (int i = 0; i < 40; ++i) details.writeUInt32(0);
    s.receive(details);
    REQUIRE(ui.is("UnitGUID('questnpc') ~= nil"));
    CHECK(ui.is("UnitName('questnpc') == 'Geschundene Daemonenhaut'"));
}

// T355: SMSG_CANCEL_AUTO_REPEAT stops the player's own repeat only when the
// guid it names is the player's, and the client fires STOP_AUTOREPEAT_SPELL
// only while a repeat runs: the realm's answer to a stop the client made itself
// fires nothing, and another unit's cancel leaves the player shooting. It fired
// the event for any guid and twice per stop.
TEST_CASE("an auto-repeat stops once and only for the player's own cancel", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("stops = 0 local f = CreateFrame('Frame') f:RegisterEvent('STOP_AUTOREPEAT_SPELL') "
           "f:SetScript('OnEvent', function() stops = stops + 1 end)");
    auto cancel = [&](uint64_t guid) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CANCEL_AUTO_REPEAT));
        p.writePackedGuid(guid);
        s.receive(p);
    };
    s.handler().startAutoRepeat(5019);
    cancel(0xF130000000000101ull);
    CHECK(s.handler().isAutoRepeating());
    CHECK(ui.is("stops == 0"));
    s.handler().stopAutoRepeat(true);
    CHECK(ui.is("stops == 1"));
    cancel(Session::kPlayerGuid);
    CHECK(ui.is("stops == 1"));
    s.handler().startAutoRepeat(5019);
    cancel(Session::kPlayerGuid);
    CHECK_FALSE(s.handler().isAutoRepeating());
    CHECK(ui.is("stops == 2"));
}

// T356: SpellTargetItem hands the player's own item - by id, link or a name's
// beginning, case-blind - worn ones included, to the spell waiting for an item,
// as a click on it would, and answers nothing; an argument that is neither
// raises its usage error. It answered false and did nothing.
TEST_CASE("SpellTargetItem gives the waiting spell the named item", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    carry(s, 34336, 13, 0, 0x4000000000000901ull);
    {
        auto& info = gh.itemInfoCacheRef()[2000];
        info.entry = 2000;
        info.valid = true;
        info.name = "Mace 2000";
        info.inventoryType = 13;
        wowee::game::ItemDef def;
        def.itemId = 2000;
        def.name = info.name;
        def.inventoryType = 13;
        def.guid = 0x4000000000000902ull;
        REQUIRE(gh.inventoryRef().setEquipSlot(wowee::game::EquipSlot::MAIN_HAND, def));
    }
    constexpr uint32_t kStone = 999001;
    gh.spellNameCacheRef()[kStone].name = "Stone";
    gh.spellNameCacheRef()[kStone].effectIds[0] = 54;
    const auto casts = [&] { return s.sent().of(Opcode::CMSG_CAST_SPELL).size(); };

    gh.beginSpellItemTargeting(kStone, "spell");
    REQUIRE(gh.isAwaitingItemTarget());
    CHECK(ui.is("select('#', SpellTargetItem('no such thing')) == 0"));
    CHECK(gh.isAwaitingItemTarget());
    CHECK(casts() == 0);
    CHECK(ui.is("not pcall(SpellTargetItem, {})"));
    ui.run("SpellTargetItem(2000)");
    CHECK_FALSE(gh.isAwaitingItemTarget());
    CHECK(casts() == 1);

    gh.beginSpellItemTargeting(kStone, "spell");
    ui.run("SpellTargetItem('ITEM 343')");
    CHECK_FALSE(gh.isAwaitingItemTarget());
    CHECK(casts() == 2);

    // Without a spell waiting nothing is checked or done.
    CHECK(ui.is("pcall(SpellTargetItem, {})"));
}

// Holidays Flags bit 0: SMSG_LOGIN_SETTIMESPEED's third field and
// SMSG_GAMETIME_SET's second are the realm's zone, the game clock's +0x1c that
// the client moves such a holiday's dates by. It was not read.
TEST_CASE("the realm's time zone comes with its time", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    auto& gh = s.handler();
    wowee::network::Packet speed(wowee::game::wireOpcode(Opcode::SMSG_LOGIN_SETTIMESPEED));
    speed.writeUInt32((26u << 24) | (10u << 20) | (25u << 14) | (12u << 6));
    speed.writeFloat(1.0f / 60.0f);
    speed.writeUInt32(3);
    s.receive(speed);
    CHECK(gh.realmZoneHours() == 3);
    CHECK(gh.holidayZoneShift() != 0);
    wowee::network::Packet set(wowee::game::wireOpcode(Opcode::SMSG_GAMETIME_SET));
    set.writeUInt32((26u << 24) | (10u << 20) | (25u << 14) | (13u << 6));
    set.writeUInt32(0);
    s.receive(set);
    CHECK(gh.realmZoneHours() == 0);
    CHECK(gh.holidayZoneShift() == 0);
}

// The client has no LibStub and no CallbackHandler-1.0 (no such string in
// the client): an addon's own copies register. A built-in CallbackHandler of
// minor 7 refused the embedded one (Ace3 of 3.3.5: minor 6) and never called
// OnUsed, so AceEvent-3.0 registered no event.
TEST_CASE("an addon's own LibStub libraries register", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("rawget(_G, 'LibStub') == nil"));
    // LibStub.lua as Ace3 ships it (minor 2), then a library of minor 6.
    ui.run("local LIBSTUB_MAJOR, LIBSTUB_MINOR = 'LibStub', 2 "
           "local LibStub = _G[LIBSTUB_MAJOR] "
           "if not LibStub or LibStub.minor < LIBSTUB_MINOR then "
           "  LibStub = LibStub or {libs = {}, minors = {}} "
           "  _G[LIBSTUB_MAJOR] = LibStub LibStub.minor = LIBSTUB_MINOR "
           "  function LibStub:NewLibrary(major, minor) "
           "    minor = assert(tonumber(strmatch(minor, '%d+')), 'Minor version must either be a number or contain a number.') "
           "    local oldminor = self.minors[major] "
           "    if oldminor and oldminor >= minor then return nil end "
           "    self.minors[major], self.libs[major] = minor, self.libs[major] or {} "
           "    return self.libs[major], oldminor end "
           "  function LibStub:GetLibrary(major, silent) "
           "    if not self.libs[major] and not silent then error('no ' .. tostring(major), 2) end "
           "    return self.libs[major], self.minors[major] end "
           "  setmetatable(LibStub, { __call = LibStub.GetLibrary }) "
           "end "
           "ownCbh = LibStub:NewLibrary('CallbackHandler-1.0', 6)");
    CHECK(ui.is("ownCbh ~= nil"));
    CHECK(ui.is("LibStub('CallbackHandler-1.0') == ownCbh"));
}

// SMSG_GAMESPEED_SET is one float, the clock's speed; the time of day stays. It
// was read as a packed time and a float, so the realm's 4-byte packet changed
// nothing.
TEST_CASE("SMSG_GAMESPEED_SET sets the clock's speed only", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    auto& gh = s.handler();
    wowee::network::Packet login(wowee::game::wireOpcode(Opcode::SMSG_LOGIN_SETTIMESPEED));
    login.writeUInt32((26u << 24) | (10u << 20) | (25u << 14) | (12u << 6));
    login.writeFloat(1.0f / 60.0f);
    login.writeUInt32(0);
    s.receive(login);
    const auto date = gh.getGameDate();
    REQUIRE(date.has_value());
    wowee::network::Packet speed(wowee::game::wireOpcode(Opcode::SMSG_GAMESPEED_SET));
    speed.writeFloat(0.5f);
    s.receive(speed);
    CHECK(gh.getTimeSpeed() == 0.5f);
    CHECK(gh.getGameTime() >= 12.0f);
    CHECK(gh.getGameTime() < 12.1f);
    REQUIRE(gh.getGameDate().has_value());
    CHECK(gh.getGameDate()->hour == date->hour);
    wowee::network::Packet fast(wowee::game::wireOpcode(Opcode::SMSG_GAMESPEED_SET));
    fast.writeFloat(100.0f);
    s.receive(fast);
    CHECK(gh.getTimeSpeed() == 60.0f);
}

// T357: AutoEquipCursorItem wears the item ON the cursor (its bag and slot): a
// bind-on-equip one not yet bound is parked and AUTOEQUIP_BIND_CONFIRM asked
// with the item kept in the hand, else CMSG_AUTOEQUIP_ITEM. It used the first
// item of that entry instead.
TEST_CASE("AutoEquipCursorItem wears the held item", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("asked = nil local f = CreateFrame('Frame') f:RegisterEvent('AUTOEQUIP_BIND_CONFIRM') "
           "f:SetScript('OnEvent', function(self, event, index) asked = index end)");
    ui.run("ClearCursor()");  // the cursor is the process's, as the client's
    carry(s, 10019, 10, 2);  // hands, bind on equip
    ui.run("PickupContainerItem(0, 1)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    ui.run("AutoEquipCursorItem()");
    CHECK(ui.is("asked ~= nil"));
    CHECK(ui.is("CursorHasItem() == 1"));
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).empty());
    ui.run("ClearCursor()");
    carry(s, 2361, 17, 0);  // a two-hand mace, binds on nothing
    ui.run("PickupContainerItem(0, 1)");
    ui.run("AutoEquipCursorItem()");
    CHECK(s.sent().of(Opcode::CMSG_AUTOEQUIP_ITEM).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).empty());
    CHECK(ui.is("not CursorHasItem()"));
}

// T572: the client asks AUTOEQUIP_BIND_CONFIRM only for an item CanUseItem
// passes; a bind-on-equip piece the player may not wear goes to the realm
// unasked (CMSG_AUTOEQUIP_ITEM), which refuses it.
TEST_CASE("a bind-on-equip item the player may not use is sent unasked", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 10}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("asked = nil local f = CreateFrame('Frame') f:RegisterEvent('AUTOEQUIP_BIND_CONFIRM') "
           "f:SetScript('OnEvent', function(self, event, index) asked = index end)");
    carry(s, 13041, 17, 2);  // a two-hand sword, bind on equip
    s.handler().itemInfoCacheRef()[13041].requiredLevel = 21;
    ui.run("UseContainerItem(0, 1)");
    CHECK(ui.is("asked == nil"));
    CHECK(s.sent().of(Opcode::CMSG_AUTOEQUIP_ITEM).size() == 1);
    // One the player may use is asked about first.
    s.handler().itemInfoCacheRef()[13041].requiredLevel = 5;
    ui.run("UseContainerItem(0, 1)");
    CHECK(ui.is("asked ~= nil"));
    CHECK(s.sent().of(Opcode::CMSG_AUTOEQUIP_ITEM).size() == 1);
}

// T359: the bank's slots and its bags' contents were filled from the item's
// template alone, so a bound item there showed the template's bind line.
TEST_CASE("an item in the bank keeps its own bound flag", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    constexpr uint64_t kItem = 0x4000000000000931ull;
    s.receive(UpdateObject().create(kItem, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 50966}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    const uint16_t bank = wowee::game::fieldIndex(UF::PLAYER_FIELD_BANK_SLOT_1);
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                      {{bank, static_cast<uint32_t>(kItem)},
                                       {static_cast<uint16_t>(bank + 1), static_cast<uint32_t>(kItem >> 32)}}));
    // ITEM_FIELD_FLAGS, seven fields after the stack count: bound.
    const uint16_t flags = static_cast<uint16_t>(wowee::game::fieldIndex(UF::ITEM_FIELD_STACK_COUNT) + 7);
    s.receive(UpdateObject().valuesAt(kItem, {{flags, 1}}));
    const auto& slot = s.handler().getInventory().getBankSlot(0);
    REQUIRE(slot.item.itemId == 50966);
    CHECK(slot.item.soulbound);
    CHECK(slot.item.guid == kItem);
}

// The client has no handler for SMSG_PET_UNLEARN_CONFIRM (0x2f1) nor for
// SMSG_SPELL_CHANCE_PROC_LOG (0x3aa): not among the client's opcodes, no switch
// case. Ours opened a confirmation of its own and put up a PROC text.
TEST_CASE("packets the client does not handle do nothing", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    wowee::network::Packet unlearn(wowee::game::wireOpcode(Opcode::SMSG_PET_UNLEARN_CONFIRM));
    unlearn.writeUInt64(0xF140000001000001ull);
    unlearn.writeUInt32(10000);
    s.receive(unlearn);
    CHECK_FALSE(s.handler().showPetUnlearnDialog());
    const size_t texts = s.handler().getCombatText().size();
    wowee::network::Packet proc(wowee::game::wireOpcode(Opcode::SMSG_SPELL_CHANCE_PROC_LOG));
    proc.writePackedGuid(0xF130000C2E000010ull);
    proc.writePackedGuid(Session::kPlayerGuid);
    proc.writeUInt32(16870);
    for (int i = 0; i < 4; ++i) proc.writeUInt32(0);
    s.receive(proc);
    CHECK(s.handler().getCombatText().size() == texts);
}

// RegisterAllEvents is every event of the client's table; this client's WOWEE_*
// notices are not among them and reached such a frame all the same.
TEST_CASE("RegisterAllEvents does not take in this client's own notices", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("seen = {} local f = CreateFrame('Frame') f:RegisterAllEvents() "
           "f:SetScript('OnEvent', function(self, event) seen[event] = true end)");
    s.handler().fireAddonEvent("WOWEE_ITEM_INFO_RECEIVED", {"2589"});
    s.handler().fireAddonEvent("BAG_UPDATE", {"0"});
    CHECK(ui.is("seen.BAG_UPDATE == true"));
    CHECK(ui.is("seen.WOWEE_ITEM_INFO_RECEIVED == nil"));
}

// A haircut paid for is BARBER_SHOP_SUCCESS and nothing more - the shop stays
// open; the changed appearance bytes then raise BARBER_SHOP_APPEARANCE_APPLIED.
TEST_CASE("a haircut leaves the barber's window open", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    wowee::game::GameHandlerTestAccess::setCharacter(s.handler(), "A", "Locki", Session::kPlayerGuid);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>&) {
        if (name.rfind("BARBER_SHOP_", 0) == 0) events.push_back(name);
    });
    wowee::network::Packet ok(wowee::game::wireOpcode(Opcode::SMSG_BARBER_SHOP_RESULT));
    ok.writeUInt32(0);
    s.receive(ok);
    REQUIRE(events.size() == 1);
    CHECK(events[0] == "BARBER_SHOP_SUCCESS");
    events.clear();
    // One watcher per byte, each called only when its byte moved - and each
    // only queues the event, so the frame raises it once.
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_BYTES, 0x01020304}}));
    CHECK(std::count(events.begin(), events.end(), "BARBER_SHOP_APPEARANCE_APPLIED") == 1);
    events.clear();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_BYTES, 0x01020F04}}));
    CHECK(events.empty());
    // The preview writes the character record; the paid bytes arriving
    // afterwards still move the fields, so the watchers still answer.
    REQUIRE(s.handler().previewPlayerAppearance(0x07020F04, 0));
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_BYTES, 0x07020F04}}));
    CHECK(std::count(events.begin(), events.end(), "BARBER_SHOP_APPEARANCE_APPLIED") == 1);
    events.clear();
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_BYTES_2, 0x00000005}}));
    CHECK(std::count(events.begin(), events.end(), "BARBER_SHOP_APPEARANCE_APPLIED") == 1);
    s.handler().setAddonEventCallback(nullptr);
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_BYTES, 0x01020304},
                                                           {UF::PLAYER_BYTES_2, 0}}));
    // T462: what the unit wears is its fields, whatever a preview wrote to the
    // character record since - the barber starts from them and puts them
    // back on leaving the chair.
    REQUIRE(s.handler().previewPlayerAppearance(0x0A0B0C0D, 7));
    uint32_t bytes = 0;
    uint8_t facial = 0xFF;
    REQUIRE(s.handler().getPlayerAppearanceFromFields(bytes, facial));
    CHECK(bytes == 0x01020304u);
    CHECK(facial == 0);
}

// V659: the realm's PLAYER_BYTES reach the record the model is drawn from -
// the active character's, as previewPlayerAppearance and getActiveCharacter
// key it - even where that record's guid is not the player object's.
TEST_CASE("PLAYER_BYTES reach the drawn character record (V659)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    wowee::game::GameHandlerTestAccess::setCharacter(s.handler(), "A", "Locki", Session::kPlayerGuid + 1);
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_BYTES, 0x00050000},
                                                           {UF::PLAYER_BYTES_2, 0x00000003}}));
    const auto* ch = s.handler().getActiveCharacter();
    REQUIRE(ch != nullptr);
    CHECK(ch->appearanceBytes == 0x00050000u);
    CHECK(ch->facialFeatures == 3);
}

// V661: the realm's paid PLAYER_BYTES arrive before the stand-up; leaving the
// chair (takeBarberLeft -> barberResetSelections) put the pre-visit styles back
// on the record, and nothing redrew the paid ones after. The client resets to
// the unit's current values.
TEST_CASE("leaving the barber's chair keeps the paid style (V661)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    auto& gh = s.handler();
    wowee::game::GameHandlerTestAccess::setCharacter(gh, "A", "Locki", Session::kPlayerGuid + 1);
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_BYTES, 0x000F0000}}));
    const auto state = [&](uint8_t v) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_STANDSTATE_UPDATE));
        p.writeUInt8(v);
        s.receive(p);
    };
    s.receive(wowee::network::Packet(wowee::game::wireOpcode(Opcode::SMSG_ENABLE_BARBER_SHOP)));
    state(5);
    REQUIRE(gh.isBarberShopOpen());
    wowee::ui::WindowManager wm;
    (void)wm.barberSelection(gh);   // the chair's state, from the unit's fields
    // Paid: the realm's new hair style and colour, then the stand-up.
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_BYTES, 0x01000000}}));
    state(0);
    REQUIRE(gh.takeBarberLeft());
    wm.barberResetSelections(gh);
    const auto* ch = gh.getActiveCharacter();
    REQUIRE(ch != nullptr);
    CHECK(ch->appearanceBytes == 0x01000000u);
}

// BarberShopReset, isCurrent, the price and the buy read the player's fields on
// every call: a style the realm sets while the player still sits is the one
// Reset goes back to - not the hair worn when the chair opened.
TEST_CASE("the barber measures against the hair worn now, not at sitting down", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    auto& gh = s.handler();
    wowee::game::GameHandlerTestAccess::setCharacter(gh, "A", "Locki", Session::kPlayerGuid + 1);
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_BYTES, 0x000F0000},
                                                           {UF::PLAYER_BYTES_2, 0x00000002}}));
    wowee::network::Packet stand(wowee::game::wireOpcode(Opcode::SMSG_STANDSTATE_UPDATE));
    stand.writeUInt8(5);
    s.receive(wowee::network::Packet(wowee::game::wireOpcode(Opcode::SMSG_ENABLE_BARBER_SHOP)));
    s.receive(stand);
    REQUIRE(gh.isBarberShopOpen());
    wowee::ui::WindowManager wm;
    (void)wm.barberSelection(gh);   // the chair opens on 0x000F0000 / facial 2
    // The realm's new bytes while the player still sits (shop stays open).
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_BYTES, 0x01030000},
                                                           {UF::PLAYER_BYTES_2, 0x00000004}}));
    REQUIRE(gh.isBarberShopOpen());
    wm.barberResetSelections(gh);
    const auto* ch = gh.getActiveCharacter();
    REQUIRE(ch != nullptr);
    CHECK(ch->appearanceBytes == 0x01030000u);
    CHECK(ch->facialFeatures == 4);
    CHECK(wm.barberTotalCostCopper(gh) == 0);
}

// Sitting (any stand state but 0) closes and releases a loot as moving does -
// an item's loot stays - and stops an auto attack; standing up does neither.
TEST_CASE("sitting down closes the loot and stops the attack", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}, {UF::UNIT_FIELD_FLAGS, 0x8}});
    auto& gh = s.handler();
    const auto state = [&](uint8_t v) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_STANDSTATE_UPDATE));
        p.writeUInt8(v);
        s.receive(p);
    };
    const auto openLoot = [&](uint64_t guid) {
        wowee::network::Packet loot(wowee::game::wireOpcode(Opcode::SMSG_LOOT_RESPONSE));
        loot.writeUInt64(guid);
        loot.writeUInt8(1);
        loot.writeUInt32(25);
        loot.writeUInt8(0);
        s.receive(loot);
    };
    s.receive(UpdateObject().create(0xF130000BEC001511ull, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 0}, {UF::UNIT_FIELD_MAXHEALTH, 100}}, false));
    s.handler().lootTarget(0xF130000BEC001511ull);  // asked for, in sight
    openLoot(0xF130000BEC001511ull);
    REQUIRE(gh.isLootWindowOpen());
    state(1);
    CHECK_FALSE(gh.isLootWindowOpen());
    CHECK(s.sent().of(Opcode::CMSG_LOOT_RELEASE).size() == 1);
    state(0);
    // An item's loot (a clam opened) is not closed by sitting.
    s.receive(UpdateObject().create(0x4000000000000933ull, wowee::game::ObjectType::ITEM, {}, false));
    s.handler().lootTarget(0x4000000000000933ull);  // the opened item is the asked loot
    openLoot(0x4000000000000933ull);
    REQUIRE(gh.isLootWindowOpen());
    state(1);
    CHECK(gh.isLootWindowOpen());
    CHECK(s.sent().of(Opcode::CMSG_LOOT_RELEASE).size() == 1);
    gh.closeLoot();
    state(0);

    constexpr uint64_t kMammoth = 0xF130005D7C000002ull;
    s.receive(UpdateObject().create(kMammoth, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100},
                                     {UF::UNIT_FIELD_MAXHEALTH, 100},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 14}}));
    gh.startAutoAttack(kMammoth);
    REQUIRE(gh.isAutoAttacking());
    const size_t stops = s.sent().of(Opcode::CMSG_ATTACKSTOP).size();
    state(0);   // the same state: nothing
    CHECK(s.sent().of(Opcode::CMSG_ATTACKSTOP).size() == stops);
    state(8);   // kneel
    CHECK(s.sent().of(Opcode::CMSG_ATTACKSTOP).size() == stops + 1);
}

// T364: PickupInventoryItem takes the bank's slots (40-67) and its bags' slots
// (68-74) while a banker is open. It did nothing for any slot past 23.
TEST_CASE("PickupInventoryItem takes up a bank slot while the bank is open", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("ClearCursor()");
    constexpr uint64_t kItem = 0x4000000000000932ull;
    s.receive(UpdateObject().create(kItem, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 2589}, {UF::ITEM_FIELD_STACK_COUNT, 5}}));
    const uint16_t bank = static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_FIELD_BANK_SLOT_1) + 2);
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                      {{bank, static_cast<uint32_t>(kItem)},
                                       {static_cast<uint16_t>(bank + 1), static_cast<uint32_t>(kItem >> 32)}}));
    REQUIRE(s.handler().getInventory().getBankSlot(1).item.itemId == 2589);
    // Closed: refused.
    ui.run("PickupInventoryItem(41)");
    CHECK(ui.is("not CursorHasItem()"));
    wowee::network::Packet open(wowee::game::wireOpcode(Opcode::SMSG_SHOW_BANK));
    open.writeUInt64(0xF130000C2E000010ull);
    s.receive(open);
    ui.run("PickupInventoryItem(41)");
    CHECK(ui.is("CursorHasItem() == 1"));
    // T371: and the slot answers locked, as GetContainerItemInfo(-1, 2) does.
    CHECK(ui.is("IsInventoryItemLocked(41) == 1"));
    CHECK(ui.is("select(3, GetContainerItemInfo(-1, 2)) == 1"));
    ui.run("ClearCursor()");
    CHECK(ui.is("IsInventoryItemLocked(41) == nil"));
}

// T358: names the client's widgets do not have (later clients' SetShown, the
// animation's Play/Stop/Reset, FrameXML's data fields OnUpdate/UpdateTooltip,
// globals such as ShowUIPanel and SetBinding) answered on every frame and
// region with a silent no-op, so an addon's `if frame.SetShown` took the
// branch that does nothing. They are nil, as in the client's method tables.
TEST_CASE("a widget has no methods the client's widgets do not have", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("wf = CreateFrame('Frame') wt = wf:CreateTexture() ws = wf:CreateFontString()");
    for (const char* name : {"SetShown", "Play", "Stop", "Reset", "IsUnderMouse", "UpdateTooltip", "OnUpdate",
                             "ShowUIPanel", "SetBinding", "RunAttribute"}) {
        INFO(name);
        const std::string n = name;
        CHECK(ui.is("wf." + n + " == nil"));
        CHECK(ui.is("wt." + n + " == nil"));
        CHECK(ui.is("ws." + n + " == nil"));
    }
    // A real one still answers.
    CHECK(ui.is("type(wf.Show) == 'function' and type(wt.SetTexture) == 'function'"));
}

// T379: Blizzard_CombatLog's refilter walks the log from the newest entry back
// and adds each older line with backFill (AddMessage(text, r, g, b, nil, true)),
// which the client puts at the oldest end. Appended at the bottom instead, every
// refilter showed the combat log upside down.
TEST_CASE("a back-filled line goes above the ones there", "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.run("c = CreateFrame('ScrollingMessageFrame') c:AddMessage('A') c:AddMessage('B', 1, 1, 0, nil, true) "
           "function line(i) return (c:GetMessageInfo(i)) end");
    CHECK(ui.is("c:GetNumMessages() == 2 and line(1) == 'B' and line(2) == 'A'"));
    // A full ring: the back-filled line takes the oldest one's place.
    ui.run("c:SetMaxLines(2) c:Clear() c:AddMessage('A') c:AddMessage('C') c:AddMessage('B', 1, 1, 1, nil, true)");
    CHECK(ui.is("c:GetNumMessages() == 2 and line(1) == 'B' and line(2) == 'C'"));
    // Only a boolean true back-fills.
    ui.run("c:Clear() c:AddMessage('A') c:AddMessage('B', 1, 1, 1, nil, 1)");
    CHECK(ui.is("line(1) == 'A' and line(2) == 'B'"));
    // Without all three of r, g, b the rest move up: typeID, backFill, accessID.
    ui.run("c:Clear() c:AddMessage('A') c:AddMessage('B', 5, true, 7)");
    CHECK(ui.is("line(1) == 'B' and select(2, c:GetMessageInfo(1)) == 7 and select(3, c:GetMessageInfo(1)) == 5"));
}

// P's note (FIXER Q): a plain MessageFrame's AddMessage colours the line white
// unless r, g, b are all numbers, reads an alpha at 6, and that colour is the
// line's font string's one colour - the frame's font colour (ErrorFont's yellow
// on UIErrorsFrame) does not show. The alpha holds until the fade writes its
// own.
TEST_CASE("a plain message frame's line is white unless coloured, alpha at 6",
          "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.run("m = CreateFrame('MessageFrame', 'QPlainMessages') m:SetTextColor(1, 0.82, 0) "
           "m:SetTimeVisible(5) m:SetFadeDuration(2) "
           "m:AddMessage('A') m:AddMessage('B', 1, 0.1, 0.1, 0.5) m:AddMessage('C', 1, 0, 0, 'x')");
    const auto* w = ui.engine.widgets().findByName("QPlainMessages");
    REQUIRE(w);
    REQUIRE(w->messages.size() == 3);
    const auto& a = w->messages[0];
    const auto& b = w->messages[1];
    const auto& c = w->messages[2];
    CHECK(a.text == "A");
    CHECK(a.color[0] == 1.0f);
    CHECK(a.color[1] == 1.0f);
    CHECK(a.color[2] == 1.0f);
    CHECK(a.color[3] == 1.0f);
    CHECK(b.color[1] == Catch::Approx(0.1f));
    CHECK(b.color[3] == Catch::Approx(0.5f));
    CHECK(c.color[3] == 1.0f);
    // Held through the whole display time (5 s), then the fade's own alpha over
    // the 2 s after it.
    ui.engine.expireMessages(4.5f);
    CHECK(w->messages[0].color[3] == 1.0f);
    CHECK(w->messages[1].color[3] == Catch::Approx(0.5f));
    ui.engine.expireMessages(1.0f);   // 5.5 s: 1.5 of the 2 fade seconds left
    CHECK(w->messages[0].color[3] == Catch::Approx(0.75f));
    CHECK(w->messages[1].color[3] == Catch::Approx(0.75f));
    ui.engine.expireMessages(2.0f);   // 7.5 s: gone
    CHECK(w->messages[0].color[3] == 0.0f);
}

// A display time of 0 is no hold at all; with the fade 0 as well neither
// counter runs and the line stays.
TEST_CASE("a message frame with no display time fades its lines at once", "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.run("m = CreateFrame('MessageFrame', 'QNoHoldMessages') m:SetTimeVisible(0) m:SetFadeDuration(2) "
           "m:AddMessage('A') "
           "n = CreateFrame('MessageFrame', 'QNeverMessages') n:SetTimeVisible(0) n:SetFadeDuration(0) "
           "n:AddMessage('B')");
    const auto* m = ui.engine.widgets().findByName("QNoHoldMessages");
    const auto* n = ui.engine.widgets().findByName("QNeverMessages");
    REQUIRE(m);
    REQUIRE(n);
    REQUIRE(m->messages.size() == 1);
    REQUIRE(n->messages.size() == 1);
    ui.engine.expireMessages(0.5f);   // 1.5 of the 2 fade seconds left
    CHECK(m->messages[0].color[3] == Catch::Approx(0.75f));
    ui.engine.expireMessages(2.0f);
    CHECK(m->messages[0].color[3] == 0.0f);
    ui.engine.expireMessages(100.0f);
    CHECK(n->messages[0].color[3] == 1.0f);
}

// FIXER Q (trade review): the client's handler, case 1 takes a trade at once
// (CMSG_BEGIN_TRADE) without TRADE_REQUEST; case 9 only clears the partner's
// accept; case 12 says why the trade failed.
TEST_CASE("a trade asked for opens without a popup and says why it failed", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("seen = {} errors = {} local f = CreateFrame('Frame') "
           "for _, e in ipairs({'TRADE_REQUEST', 'TRADE_SHOW', 'TRADE_CLOSED', 'TRADE_ACCEPT_UPDATE'}) do f:RegisterEvent(e) end "
           "f:RegisterEvent('UI_ERROR_MESSAGE') "
           "f:SetScript('OnEvent', function(self, event, a, b) "
           "if event == 'UI_ERROR_MESSAGE' then errors[#errors + 1] = a else seen[#seen + 1] = event .. (a or '') .. (b or '') end end) "
           "ERR_TRADE_BAG_FULL = 'BAG_FULL' ERR_TRADE_TARGET_BAG_FULL = 'TARGET_BAG_FULL'");
    const auto status = [&](uint32_t code, auto&& more) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_TRADE_STATUS));
        p.writeUInt32(code);
        more(p);
        s.receive(p);
    };
    s.receive(UpdateObject().create(0x42, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    status(1, [](wowee::network::Packet& p) { p.writeUInt64(0x0000000000000042ull); });
    CHECK(s.sent().of(Opcode::CMSG_BEGIN_TRADE).size() == 1);
    CHECK(ui.is("#seen == 0"));
    status(2, [](wowee::network::Packet& p) { p.writeUInt32(0); });
    CHECK(ui.is("seen[1] == 'TRADE_SHOW'"));
    status(4, [](wowee::network::Packet&) {});
    status(4, [](wowee::network::Packet&) {});
    CHECK(ui.is("#seen == 2 and seen[2] == 'TRADE_ACCEPT_UPDATE01'"));
    // Taken back: the window stays.
    status(9, [](wowee::network::Packet&) {});
    CHECK(ui.is("#seen == 3 and seen[3] == 'TRADE_ACCEPT_UPDATE00'"));
    CHECK(s.handler().isTradeOpen());
    // BACK_TO_TRADE: each accept said as it goes, the player's own taken back
    // with CMSG_UNACCEPT_TRADE; nothing set, nothing said.
    s.handler().acceptTrade();
    status(4, [](wowee::network::Packet&) {});
    CHECK(ui.is("#seen == 5 and seen[4] == 'TRADE_ACCEPT_UPDATE10' and seen[5] == 'TRADE_ACCEPT_UPDATE11'"));
    status(7, [](wowee::network::Packet&) {});
    CHECK(ui.is("#seen == 7 and seen[6] == 'TRADE_ACCEPT_UPDATE01' and seen[7] == 'TRADE_ACCEPT_UPDATE00'"));
    CHECK(s.sent().of(Opcode::CMSG_UNACCEPT_TRADE).size() == 1);
    status(7, [](wowee::network::Packet&) {});
    CHECK(ui.is("#seen == 7"));
    CHECK(s.handler().isTradeOpen());
    status(12, [](wowee::network::Packet& p) {
        p.writeUInt32(4);
        p.writeUInt8(1);
        p.writeUInt32(0);
    });
    CHECK(ui.is("errors[1] ~= nil and seen[8] == 'TRADE_CLOSED'"));
}

// FIXER R (trade rest): the client's handler, case 1 answers busy for a dead asker,
// needs the asker known; case 12 result 0x1c is said only for this side and 0x54
// names the item's limit category; cases 22/23 empty the refused slot of this
// half; an offer raises no TRADE_UPDATE.
TEST_CASE("a refused trade slot is emptied, an offer raises no TRADE_UPDATE", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("seen = {} errors = {} local f = CreateFrame('Frame') "
           "for _, e in ipairs({'TRADE_UPDATE', 'TRADE_PLAYER_ITEM_CHANGED', 'TRADE_TARGET_ITEM_CHANGED', "
           "'PLAYER_TRADE_MONEY', 'TRADE_SHOW'}) do f:RegisterEvent(e) end "
           "f:RegisterEvent('UI_ERROR_MESSAGE') "
           "f:SetScript('OnEvent', function(self, event, a) "
           "if event == 'UI_ERROR_MESSAGE' then errors[#errors + 1] = a else seen[#seen + 1] = event .. (a or '') end end)");
    const auto status = [&](uint32_t code, auto&& more) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_TRADE_STATUS));
        p.writeUInt32(code);
        more(p);
        s.receive(p);
    };
    // Nobody known by that guid: no answer at all.
    status(1, [](wowee::network::Packet& p) { p.writeUInt64(0x43); });
    CHECK(s.sent().of(Opcode::CMSG_BEGIN_TRADE).empty());
    CHECK(s.sent().of(Opcode::CMSG_BUSY_TRADE).empty());
    // A dead asker: busy.
    s.receive(UpdateObject().create(0x43, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 0}, {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    status(1, [](wowee::network::Packet& p) { p.writeUInt64(0x43); });
    CHECK(s.sent().of(Opcode::CMSG_BEGIN_TRADE).empty());
    CHECK(s.sent().of(Opcode::CMSG_BUSY_TRADE).size() == 1);
    // A living one: taken.
    s.receive(UpdateObject().create(0x44, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    status(1, [](wowee::network::Packet& p) { p.writeUInt64(0x44); });
    CHECK(s.sent().of(Opcode::CMSG_BEGIN_TRADE).size() == 1);
    status(2, [](wowee::network::Packet& p) { p.writeUInt32(0); });
    // This player's offer with an item in slot 2 (index 1).
    wowee::network::Packet ext(wowee::game::wireOpcode(Opcode::SMSG_TRADE_STATUS_EXTENDED));
    ext.writeUInt8(0);
    ext.writeUInt32(0);
    ext.writeUInt32(7);
    ext.writeUInt32(7);
    ext.writeUInt32(0);
    ext.writeUInt32(0);
    for (uint8_t slot = 0; slot < 7; ++slot) {
        ext.writeUInt8(slot);
        ext.writeUInt32(slot == 1 ? 6948u : 0u);
        for (int i = 0; i < 3; ++i) ext.writeUInt32(slot == 1 ? 1u : 0u);
        ext.writeUInt64(0);
        for (int i = 0; i < 4; ++i) ext.writeUInt32(0);
        ext.writeUInt64(0);
        for (int i = 0; i < 6; ++i) ext.writeUInt32(0);
    }
    s.receive(ext);
    CHECK(ui.is("seen[1] == 'TRADE_SHOW' and seen[2] == 'TRADE_PLAYER_ITEM_CHANGED2' and #seen == 2"));
    // The realm refuses slot index 1: the error, and the slot is emptied.
    status(23, [](wowee::network::Packet& p) { p.writeUInt8(1); });
    CHECK(ui.is("#errors == 1 and seen[3] == 'TRADE_PLAYER_ITEM_CHANGED2'"));
    CHECK(s.handler().getMyTradeSlots()[1].itemId == 0);
    status(23, [](wowee::network::Packet& p) { p.writeUInt8(0xff); });
    CHECK(ui.is("seen[4] == 'PLAYER_TRADE_MONEY'"));
    // Failed with 0x1c: said for this side only.
    status(12, [](wowee::network::Packet& p) { p.writeUInt32(0x1c); p.writeUInt8(1); p.writeUInt32(0); });
    CHECK(ui.is("#errors == 2"));
    status(12, [](wowee::network::Packet& p) { p.writeUInt32(0x1c); p.writeUInt8(0); p.writeUInt32(0); });
    CHECK(ui.is("#errors == 3 and errors[3] ~= errors[1]"));
}

// FIXER Q (talent review): GetTalentInfo's empty answer and its usage line;
// GetUnspentTalentPoints of an inspect that has no record is 0, not the
// player's own.
TEST_CASE("GetTalentInfo answers no talent as the client does", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("a, b, c, d, e, f, g, h, i, j = GetTalentInfo(99, 99)");
    CHECK(ui.is("a == nil and b == nil and c == 1 and d == 1 and e == 0 and f == 0 and g == 0 "
                "and h == nil and i == 0 and j == nil"));
    CHECK(ui.is("select('#', GetTalentInfo(99, 99)) == 10"));
    CHECK(ui.is("not pcall(GetTalentInfo, 'x', 1)"));
    CHECK(ui.is("GetUnspentTalentPoints(true) == 0"));
    // T455: the client wants three numbers.
    CHECK(ui.is("not pcall(AddPreviewTalentPoints, 1, 1)"));
    CHECK(ui.is("select(2, pcall(AddPreviewTalentPoints, 'x', 1, 1)) == "
                "'Usage: AddPreviewTalentPoints(tabIndex, talentIndex, points[, isPet[, groupIndex]])'"));
    CHECK(ui.is("pcall(AddPreviewTalentPoints, 1, 1, 1)"));
}

// T381: SetQuestRewardSpell describes the quest frame's reward spell of the
// page shown; it read the detail page's record, empty on the reward page.
TEST_CASE("the reward page's spell is the one its tooltip describes", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_OFFER_REWARD));
    p.writeUInt64(0xF130000BEC00150Eull);
    p.writeUInt32(3639);
    p.writeString("Zeigt Eure Arbeit");
    p.writeString("Text");
    p.writeUInt8(0);
    for (int i = 0; i < 60; ++i) p.writeUInt32(i == 10 ? 20222u : 0u);
    s.receive(p);
    REQUIRE(s.handler().isQuestOfferRewardOpen());
    CHECK(s.handler().getQuestDetails().rewardSpellId == 0);
    CHECK(wowee::addons::questFrameRewardSpell(&s.handler()) == 20222);
}

// FIXER Q (quest review): past the end of the greeting's lists the title is
// nil, not "".
TEST_CASE("a greeting title past the end is nil", "[replay][interface]") {
    Session s;
    Interface ui(s);
    CHECK(ui.is("GetAvailableTitle(5) == nil and GetActiveTitle(5) == nil"));
}

// FIXER R (Q's quest #6): GetQuestItemInfo raises its error for a type other
// than reward/choice/required (any case) and for an index outside 1..7; an
// empty slot in range answers five values.
TEST_CASE("GetQuestItemInfo of an empty slot answers five values", "[replay][interface]") {
    Session s;
    Interface ui(s);
    CHECK(ui.is("not pcall(GetQuestItemInfo, 'bogus', 1)"));
    CHECK(ui.is("not pcall(GetQuestItemInfo, 'reward', 0)"));
    CHECK(ui.is("not pcall(GetQuestItemInfo, 'choice', 8)"));
    CHECK(ui.is("select('#', GetQuestItemInfo('REWARD', 7)) == 5"));
    ui.run("n, t, c, q, u = GetQuestItemInfo('required', 1)");
    CHECK(ui.is("n == '' and t == 'Interface\\\\Icons\\\\INV_Misc_QuestionMark' and c == 0 and q == 0 and u == 1"));
}

// FIXER R (Q's loot shapes): GetLootSlotInfo answers five values for every slot
// - quality -1 for an item not in the cache, nil/""/0/0/nil past the table;
// LootSlot on the coin empties it at once; an uncached item is not taken;
// ConfirmLootSlot acts only for the slot that asked.
TEST_CASE("a loot slot answers five values and the coin goes at once", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("cleared = {} local f = CreateFrame('Frame') f:RegisterEvent('LOOT_SLOT_CLEARED') "
           "f:SetScript('OnEvent', function(self, event, a) cleared[#cleared + 1] = a end)");
    s.receive(UpdateObject().create(0xF130000BEC001510ull, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 0}, {UF::UNIT_FIELD_MAXHEALTH, 100}}, false));
    s.handler().lootTarget(0xF130000BEC001510ull);  // asked for, in sight
    wowee::network::Packet loot(wowee::game::wireOpcode(Opcode::SMSG_LOOT_RESPONSE));
    loot.writeUInt64(0xF130000BEC001510ull);
    loot.writeUInt8(1);
    loot.writeUInt32(25);   // coin
    loot.writeUInt8(1);
    loot.writeUInt8(0);
    for (uint32_t v : {55555u, 2u, 1234u, 0u, 0u}) loot.writeUInt32(v);
    loot.writeUInt8(0);
    s.receive(loot);
    REQUIRE(s.handler().isLootWindowOpen());
    CHECK(ui.is("GetNumLootItems() == 2"));
    // The item, not in the cache: name "", quality -1.
    ui.run("t, n, c, q, l = GetLootSlotInfo(2)");
    CHECK(ui.is("t ~= nil and n == '' and c == 2 and q == -1 and l == nil"));
    CHECK(ui.is("select('#', GetLootSlotInfo(3)) == 5"));
    ui.run("t, n, c, q, l = GetLootSlotInfo(3)");
    CHECK(ui.is("t == nil and n == '' and c == 0 and q == -1 and l == nil"));
    ui.run("t, n, c, q, l = GetLootSlotInfo(40)");
    CHECK(ui.is("t == nil and n == '' and c == 0 and q == 0 and l == nil"));
    // Not in the cache: LootSlot takes nothing.
    ui.run("LootSlot(2)");
    CHECK(s.sent().of(Opcode::CMSG_AUTOSTORE_LOOT_ITEM).empty());
    // A confirmation with nothing asked takes nothing either.
    ui.run("ConfirmLootSlot(2)");
    CHECK(s.sent().of(Opcode::CMSG_AUTOSTORE_LOOT_ITEM).empty());
    // The coin: sent, and empty at once.
    ui.run("LootSlot(1)");
    CHECK(s.sent().of(Opcode::CMSG_LOOT_MONEY).size() == 1);
    CHECK(ui.is("cleared[1] == 1 and LootSlotIsCoin(1) == nil and GetLootSlotInfo(1) == nil"));
    CHECK(ui.is("select('#', GetLootSlotInfo(1)) == 5 and GetNumLootItems() == 2"));
    ui.run("LootSlot(1)");
    CHECK(s.sent().of(Opcode::CMSG_LOOT_MONEY).size() == 1);
}

// Event review 2: SMSG_LOOT_SLOT_CHANGED raises LOOT_SLOT_CHANGED at once only
// for an item the cache holds and with nothing else awaited; an unknown one
// waits for its answer. An item answer raises nothing for rows nobody waits on.
TEST_CASE("a changed loot slot is told once its item is known", "[replay][interface]") {
    constexpr uint64_t kCorpse = 0xF130000BEC001514ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    auto& info = s.handler().itemInfoCacheRef()[10940];
    info.valid = true;
    info.name = "Strange Dust";
    info.quality = 1;
    s.receive(UpdateObject().create(kCorpse, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 0}, {UF::UNIT_FIELD_MAXHEALTH, 100}}, false));
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name.rfind("LOOT_", 0) == 0) events.push_back(name + (args.empty() ? "" : " " + args[0]));
    });
    s.handler().lootTarget(kCorpse);
    wowee::network::Packet loot(wowee::game::wireOpcode(Opcode::SMSG_LOOT_RESPONSE));
    loot.writeUInt64(kCorpse);
    loot.writeUInt8(1);
    loot.writeUInt32(0);   // no coin
    loot.writeUInt8(1);
    loot.writeUInt8(0);
    for (uint32_t v : {10940u, 1u, 1234u, 0u, 0u}) loot.writeUInt32(v);
    loot.writeUInt8(0);
    s.receive(loot);
    CHECK(events == std::vector<std::string>{"LOOT_OPENED 0"});
    const auto slotChanged = [&](uint8_t slot, uint32_t item) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_LOOT_SLOT_CHANGED));
        p.writeUInt64(kCorpse);
        p.writeUInt8(slot);
        for (uint32_t v : {item, 1234u, 0u, 0u, 2u}) p.writeUInt32(v);
        s.receive(p);
    };
    const auto itemAnswer = [&](uint32_t entry) {
        wowee::network::Packet item(wowee::game::wireOpcode(Opcode::SMSG_ITEM_QUERY_SINGLE_RESPONSE));
        item.writeUInt32(entry);
        for (int i = 0; i < 3; ++i) item.writeUInt32(0);
        item.writeString("Thing");
        for (int i = 0; i < 3; ++i) item.writeString("");
        for (int i = 0; i < 160; ++i) item.writeUInt32(0);
        s.receive(item);
    };
    // A known item: at once.
    events.clear();
    slotChanged(0, 10940);
    CHECK(events == std::vector<std::string>{"LOOT_SLOT_CHANGED 1"});
    // An unknown one: nothing until its answer, then its row and the loot.
    events.clear();
    slotChanged(1, 55555);
    CHECK(events.empty());
    // Meanwhile a known item's change says nothing (the LOOT_OPENED draws it).
    slotChanged(0, 10940);
    CHECK(events.empty());
    itemAnswer(55555);
    CHECK(events == std::vector<std::string>{"LOOT_SLOT_CHANGED 2", "LOOT_OPENED 0"});
    // An answer nobody in the loot waits for: nothing.
    events.clear();
    itemAnswer(10940);
    CHECK(events.empty());
    s.handler().setAddonEventCallback({});
}

// Event review 1: CloseLoot of a disenchanted, prospected or milled loot (type
// 4, 7, 8) with anything left takes it first - no LOOT_OPENED from that - and
// lets it go; any other loot is only let go.
TEST_CASE("closing a disenchant loot takes what is left first", "[replay][interface]") {
    constexpr uint64_t kCorpse = 0xF130000BEC001512ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& info = s.handler().itemInfoCacheRef()[10940];
    info.valid = true;
    info.name = "Strange Dust";
    info.quality = 1;
    s.receive(UpdateObject().create(kCorpse, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 0}, {UF::UNIT_FIELD_MAXHEALTH, 100}}, false));
    ui.run("opened = 0 local f = CreateFrame('Frame') f:RegisterEvent('LOOT_OPENED') "
           "f:SetScript('OnEvent', function() opened = opened + 1 end)");
    const auto open = [&](uint8_t type) {
        s.handler().lootTarget(kCorpse);
        wowee::network::Packet loot(wowee::game::wireOpcode(Opcode::SMSG_LOOT_RESPONSE));
        loot.writeUInt64(kCorpse);
        loot.writeUInt8(type);
        loot.writeUInt32(0);
        loot.writeUInt8(1);
        loot.writeUInt8(0);
        for (uint32_t v : {10940u, 3u, 0u, 0u, 0u}) loot.writeUInt32(v);
        loot.writeUInt8(0);
        s.receive(loot);
        REQUIRE(s.handler().isLootWindowOpen());
    };
    open(1);
    ui.run("CloseLoot()");
    CHECK(s.sent().of(Opcode::CMSG_AUTOSTORE_LOOT_ITEM).empty());
    CHECK(s.sent().of(Opcode::CMSG_LOOT_RELEASE).size() == 1);
    open(4);
    ui.run("opened = 0 CloseLoot()");
    CHECK(s.sent().of(Opcode::CMSG_AUTOSTORE_LOOT_ITEM).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_LOOT_RELEASE).size() == 2);
    CHECK(ui.is("opened == 0"));
    CHECK_FALSE(s.handler().isLootWindowOpen());
}

// FIXER CL: a decided roll frees the open loot's slot, so LootSlot takes it
// instead of ERR_LOOT_ROLL_PENDING.
TEST_CASE("a decided roll frees the open loot's slot", "[replay][interface]") {
    constexpr uint64_t kCorpse = 0xF130000BEC001511ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& info = s.handler().itemInfoCacheRef()[6256];
    info.valid = true;
    info.name = "Fishing Pole";
    info.quality = 2;
    s.receive(UpdateObject().create(kCorpse, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 0}, {UF::UNIT_FIELD_MAXHEALTH, 100}}, false));
    s.handler().lootTarget(kCorpse);
    wowee::network::Packet loot(wowee::game::wireOpcode(Opcode::SMSG_LOOT_RESPONSE));
    loot.writeUInt64(kCorpse);
    loot.writeUInt8(1);
    loot.writeUInt32(0);
    loot.writeUInt8(2);
    for (uint8_t slot : {0, 1}) {
        loot.writeUInt8(slot);
        for (uint32_t v : {6256u, 1u, 0u, 0u, 0u}) loot.writeUInt32(v);
        loot.writeUInt8(1);  // a roll pending
    }
    s.receive(loot);
    REQUIRE(s.handler().isLootWindowOpen());
    ui.run("LootSlot(1)");
    CHECK(s.sent().of(Opcode::CMSG_AUTOSTORE_LOOT_ITEM).empty());
    // All passed on slot 0: it is free; slot 1 still rolled for.
    wowee::network::Packet passed(wowee::game::wireOpcode(Opcode::SMSG_LOOT_ALL_PASSED));
    passed.writeUInt64(kCorpse);
    for (uint32_t v : {0u, 6256u, 0u, 0u}) passed.writeUInt32(v);
    s.receive(passed);
    ui.run("LootSlot(2)");
    CHECK(s.sent().of(Opcode::CMSG_AUTOSTORE_LOOT_ITEM).empty());
    ui.run("LootSlot(1)");
    CHECK(s.sent().of(Opcode::CMSG_AUTOSTORE_LOOT_ITEM).size() == 1);
    // Won on slot 1 (the winner's line aside): free as well.
    wowee::network::Packet won(wowee::game::wireOpcode(Opcode::SMSG_LOOT_ROLL_WON));
    won.writeUInt64(kCorpse);
    for (uint32_t v : {1u, 6256u, 0u, 0u}) won.writeUInt32(v);
    won.writeUInt64(Session::kPlayerGuid);
    won.writeUInt8(77);
    won.writeUInt8(2);
    s.receive(won);
    ui.run("LootSlot(2)");
    CHECK(s.sent().of(Opcode::CMSG_AUTOSTORE_LOOT_ITEM).size() == 2);
}

// FIXER CL: SMSG_LOOT_MASTER_LIST in a raid puts each candidate in its
// subgroup's five places; a party's in the order sent.
TEST_CASE("the master loot list keeps raid candidates by subgroup", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    for (const auto& [guid, name] : {std::pair<uint64_t, const char*>{0x1001, "Achiles"}, {0x1002, "Bea"}}) {
        wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
        answer.writePackedGuid(guid);
        answer.writeUInt8(0);
        answer.writeString(name);
        answer.writeString("");
        for (int i = 0; i < 4; ++i) answer.writeUInt8(i == 0 ? 2 : 0);
        s.receive(answer);
    }
    wowee::network::Packet g(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    g.writeUInt8(2);   // a raid
    for (int i = 0; i < 3; ++i) g.writeUInt8(0);
    g.writeUInt64(0x1234);
    g.writeUInt32(1);
    g.writeUInt32(2);
    const std::tuple<const char*, uint64_t, uint8_t> members[] = {{"Achiles", 0x1001, 0}, {"Bea", 0x1002, 2}};
    for (const auto& [name, guid, group] : members) {
        g.writeString(name);
        g.writeUInt64(guid);
        g.writeUInt8(1);
        g.writeUInt8(group);
        g.writeUInt8(0);
        g.writeUInt8(0);
    }
    g.writeUInt64(Session::kPlayerGuid);
    for (int i = 0; i < 12; ++i) g.writeUInt8(0);
    s.receive(g);
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_LOOT_MASTER_LIST));
    list.writeUInt8(3);
    list.writeUInt64(0x1002);
    list.writeUInt64(0x1001);
    list.writeUInt64(0x9999);  // not in the raid: no place
    s.receive(list);
    CHECK(ui.is("GetMasterLootCandidate(1) == 'Achiles'"));
    CHECK(ui.is("GetMasterLootCandidate(2) == nil"));
    CHECK(ui.is("GetMasterLootCandidate(11) == 'Bea'"));
    CHECK(ui.is("GetMasterLootCandidate(3) == nil and GetMasterLootCandidate(12) == nil"));
}

// FIXER AT: IsFishingLoot is the loot type SMSG_LOOT_RESPONSE carried being 3,
// LOOT_FISHING; a pickpocket's (2) is not.
TEST_CASE("IsFishingLoot answers loot type 3, not pickpocketing", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.receive(UpdateObject().create(0xF130000BEC001510ull, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}}, false));
    const auto open = [&](uint8_t type) {
        wowee::network::Packet loot(wowee::game::wireOpcode(Opcode::SMSG_LOOT_RESPONSE));
        loot.writeUInt64(0xF130000BEC001510ull);
        loot.writeUInt8(type);
        loot.writeUInt32(25);   // coin
        loot.writeUInt8(0);     // no items
        s.receive(loot);
        REQUIRE(s.handler().isLootWindowOpen());
    };
    open(3);
    CHECK(ui.is("IsFishingLoot() == 1"));
    open(2);
    CHECK(ui.is("IsFishingLoot() == nil"));
}

// FIXER R: AcceptQuest sends CMSG_QUESTGIVER_ACCEPT_QUEST to the details' second
// guid (a sharer) where there is one, else to the giver.
TEST_CASE("a shared quest is accepted from the one who shared it", "[replay][interface]") {
    constexpr uint64_t kGiver = 0xF130000BEC00150Eull;
    constexpr uint64_t kSharer = 0x0000000000000077ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const auto details = [&](uint64_t inform) {
        wowee::network::Packet offer(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_QUEST_DETAILS));
        offer.writeUInt64(kGiver);
        offer.writeUInt64(inform);
        offer.writeUInt32(861);
        for (const char* text : {"The Way", "Details.", "Objectives."}) offer.writeString(text);
        offer.writeUInt8(0);
        for (int i = 0; i < 2; ++i) offer.writeUInt32(0);
        offer.writeUInt8(0);
        for (int i = 0; i < 2; ++i) offer.writeUInt32(0);
        for (int i = 0; i < 3; ++i) offer.writeUInt32(0);
        offer.writeFloat(0.0f);
        for (int i = 0; i < 22; ++i) offer.writeUInt32(0);
        s.receive(offer);
    };
    details(kSharer);
    ui.run("AcceptQuest()");
    auto sent = s.sent().of(Opcode::CMSG_QUESTGIVER_ACCEPT_QUEST);
    REQUIRE(sent.size() == 1);
    CHECK(sent.back().readUInt64() == kSharer);
}

// FIXER R (mail review): SetSendMailMoney takes only what the player has,
// SetSendMailCOD only with an item attached; a letter is emptied only by the
// realm's success, and every answer ends with MAIL_SUCCESS or MAIL_FAILED
// without arguments.
TEST_CASE("a refused letter keeps its money", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::PLAYER_FIELD_COINAGE, 500}});
    Interface ui(s);
    ui.run("seen = {} local f = CreateFrame('Frame') "
           "for _, e in ipairs({'MAIL_SUCCESS', 'MAIL_FAILED', 'MAIL_SEND_SUCCESS', 'SEND_MAIL_MONEY_CHANGED'}) do f:RegisterEvent(e) end "
           "f:SetScript('OnEvent', function(self, event, a) seen[#seen + 1] = event .. (a or '') end)");
    wowee::network::Packet box(wowee::game::wireOpcode(Opcode::SMSG_SHOW_MAILBOX));
    box.writeUInt64(0xF1100000000000AAull);
    s.receive(box);
    // Opening empties the letter and says so.
    CHECK(ui.is("seen[1] == 'SEND_MAIL_MONEY_CHANGED' and seen[2] == 'MAIL_SEND_SUCCESS'"));
    ui.run("seen = {}");
    CHECK(ui.is("SetSendMailMoney(600) == nil and GetSendMailMoney() == 0"));
    CHECK(ui.is("SetSendMailMoney(100) == 1 and GetSendMailMoney() == 100"));
    CHECK(ui.is("seen[1] == 'SEND_MAIL_MONEY_CHANGED'"));
    ui.run("SetSendMailCOD(50)");
    CHECK(ui.is("GetSendMailCOD() == 0"));
    CHECK(ui.is("not pcall(SendMail)"));
    const auto result = [&](uint32_t action, uint32_t error) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_SEND_MAIL_RESULT));
        p.writeUInt32(0);
        p.writeUInt32(action);
        p.writeUInt32(error);
        s.receive(p);
    };
    result(0, 3);
    CHECK(ui.is("seen[2] == 'MAIL_FAILED' and GetSendMailMoney() == 100"));
    result(0, 0);
    CHECK(ui.is("GetSendMailMoney() == 0 and seen[#seen] == 'MAIL_SUCCESS'"));
    CHECK(ui.is("seen[#seen - 1] == 'MAIL_SEND_SUCCESS'"));
    // A take answered: MAIL_SUCCESS too.
    result(1, 0);
    CHECK(ui.is("seen[#seen] == 'MAIL_SUCCESS'"));
}

// T383: CloseQuest from Lua fires QUEST_FINISHED once while a page is open;
// again with none open, nothing.
TEST_CASE("CloseQuest from a macro closes the quest frame", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("finished = 0 local f = CreateFrame('Frame') f:RegisterEvent('QUEST_FINISHED') "
           "f:SetScript('OnEvent', function() finished = finished + 1 end)");
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_OFFER_REWARD));
    p.writeUInt64(0xF130000BEC00150Eull);
    p.writeUInt32(3639);
    p.writeString("Zeigt Eure Arbeit");
    p.writeString("Text");
    p.writeUInt8(0);
    for (int i = 0; i < 60; ++i) p.writeUInt32(0);
    s.receive(p);
    REQUIRE(s.handler().isQuestOfferRewardOpen());
    ui.run("CloseQuest()");
    CHECK_FALSE(s.handler().isQuestOfferRewardOpen());
    CHECK(ui.is("finished == 1"));
    ui.run("CloseQuest()");
    CHECK(ui.is("finished == 1"));
}

// T382: GetAuctionItemInfo's level is the required level but 1 where there is
// none; canUse asks CanUseItem - an item not known yet is not refused.
TEST_CASE("an auction row without a required level says level 1", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.handler().getInventoryHandler()->openAuctionHouse(0x77);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AUCTION_LIST_RESULT));
    p.writeUInt32(1);
    p.writeUInt32(9);
    p.writeUInt32(10940);
    for (int i = 0; i < 21; ++i) p.writeUInt32(0);
    for (int i = 0; i < 2; ++i) p.writeUInt32(0);
    p.writeUInt32(2);
    for (int i = 0; i < 2; ++i) p.writeUInt32(0);
    p.writeUInt64(0x1001);
    for (uint32_t v : {150u, 0u, 300u, 60000u}) p.writeUInt32(v);
    p.writeUInt64(0);
    p.writeUInt32(0);
    p.writeUInt32(1);
    p.writeUInt32(300);
    s.receive(p);
    REQUIRE(ui.is("GetNumAuctionItems('list') == 1"));
    // Not in the cache yet: the empty row (FIXER R).
    CHECK(ui.is("select('#', GetAuctionItemInfo('list', 1)) == 13 and GetAuctionItemInfo('list', 1) == nil"));
    CHECK(ui.is("select(4, GetAuctionItemInfo('list', 1)) == -1 and select(6, GetAuctionItemInfo('list', 1)) == 0"));
    auto& dust = s.handler().itemInfoCacheRef()[10940];
    dust.entry = 10940;
    dust.valid = true;
    dust.name = "Seltsamer Staub";
    CHECK(ui.is("select(6, GetAuctionItemInfo('list', 1)) == 1"));
    CHECK(ui.is("select(5, GetAuctionItemInfo('list', 1)) == 1"));
    // An unknown seller is nil, not "".
    CHECK(ui.is("select(12, GetAuctionItemInfo('list', 1)) == nil"));
}

namespace {
// An item of `entry` in backpack slot `slot` (from 0), its template known and
// its object held, for the auction house's sell box.
void carryForAuction(Session& s, int slot, uint64_t guid, uint32_t entry, uint32_t count,
                     uint32_t templateFlags = 0, uint32_t fieldFlags = 0) {
    auto& gh = s.handler();
    auto& info = gh.itemInfoCacheRef()[entry];
    info.entry = entry;
    info.valid = true;
    info.name = "Item " + std::to_string(entry);
    info.itemFlags = templateFlags;
    info.maxStack = 20;
    wowee::game::ItemDef def;
    def.itemId = entry;
    def.name = info.name;
    def.guid = guid;
    def.stackCount = count;
    REQUIRE(gh.inventoryRef().setBackpackSlot(slot, def));
    gh.backpackSlotGuidsRef()[static_cast<size_t>(slot)] = guid;
    auto& held = gh.onlineItemsRef()[guid];
    held.entry = entry;
    held.stackCount = count;
    held.flags = fieldFlags;
}
}  // namespace

// FIXER S: ClickAuctionSellItemButton asks the client first - a conjured item
// is refused with ERR_AUCTION_CONJURED_ITEM and stays in the hand; an item
// offered while the box holds another takes the box and the old one comes up
// onto the cursor; a click with nothing carried lifts the boxed item out.
TEST_CASE("the auction sell box refuses and swaps", "[replay][interface][auction]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    s.handler().getInventoryHandler()->openAuctionHouse(0x77);
    ui.run("ClearCursor()");
    carryForAuction(s, 0, 0x4000000000000A01ull, 5512, 1, 0x2);   // conjured
    carryForAuction(s, 1, 0x4000000000000A02ull, 2589, 5);
    carryForAuction(s, 2, 0x4000000000000A03ull, 2592, 3);
    ui.run("PickupContainerItem(0, 1) ClickAuctionSellItemButton()");
    CHECK(ui.is("CursorHasItem() == 1"));
    CHECK(ui.is("GetAuctionSellItemInfo() == nil"));
    ui.run("ClearCursor() PickupContainerItem(0, 2) ClickAuctionSellItemButton()");
    CHECK(ui.is("not CursorHasItem()"));
    CHECK(ui.is("GetAuctionSellItemInfo() == 'Item 2589'"));
    ui.run("PickupContainerItem(0, 3) ClickAuctionSellItemButton()");
    CHECK(ui.is("GetAuctionSellItemInfo() == 'Item 2592'"));
    CHECK(ui.is("select(2, GetCursorInfo()) == 2589"));
    ui.run("ClearCursor() ClickAuctionSellItemButton()");
    CHECK(ui.is("select(2, GetCursorInfo()) == 2592"));
    CHECK(ui.is("GetAuctionSellItemInfo() == nil"));
    ui.run("ClearCursor()");
}

// UseContainerItem at an auctioneer with the Auctions tab showing puts the item
// into the sell box, the box's old item let go, NEW_AUCTION_UPDATE each time.
TEST_CASE("UseContainerItem fills the auction sell box on the Auctions tab",
          "[replay][interface][auction]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    s.handler().getInventoryHandler()->openAuctionHouse(0x77);
    carryForAuction(s, 0, 0x4000000000000A01ull, 5512, 1, 0x2);   // conjured
    carryForAuction(s, 1, 0x4000000000000A02ull, 2589, 5);
    carryForAuction(s, 2, 0x4000000000000A03ull, 2592, 3);
    ui.run("updates = 0 local f = CreateFrame('Frame') f:RegisterEvent('NEW_AUCTION_UPDATE') "
           "f:SetScript('OnEvent', function() updates = updates + 1 end) SetAuctionsTabShowing(true)");
    ui.run("UseContainerItem(0, 1)");
    CHECK(ui.is("GetAuctionSellItemInfo() == nil and updates == 0"));
    ui.run("UseContainerItem(0, 2)");
    CHECK(ui.is("GetAuctionSellItemInfo() == 'Item 2589' and updates == 1"));
    ui.run("UseContainerItem(0, 3)");
    CHECK(ui.is("GetAuctionSellItemInfo() == 'Item 2592' and updates == 2"));
    CHECK(ui.is("not select(3, GetContainerItemInfo(0, 2))"));
    CHECK(ui.is("select(3, GetContainerItemInfo(0, 3))"));
}

// MSG_AUCTION_HELLO lets a filled sell box go with NEW_AUCTION_UPDATE before
// AUCTION_HOUSE_SHOW, and any close of the house ends in the same - an empty
// box says nothing.
TEST_CASE("an auction hello or close lets the sell box go", "[replay][interface][auction]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    const auto hello = [&] {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::MSG_AUCTION_HELLO));
        p.writeUInt64(0x77);
        p.writeUInt32(2);
        p.writeUInt8(1);
        s.receive(p);
    };
    ui.run("ah = '' local f = CreateFrame('Frame') f:RegisterEvent('NEW_AUCTION_UPDATE') "
           "f:RegisterEvent('AUCTION_HOUSE_SHOW') f:RegisterEvent('AUCTION_HOUSE_CLOSED') "
           "f:SetScript('OnEvent', function(_, e) ah = ah .. e .. ';' end)");
    hello();
    CHECK(ui.is("ah == 'AUCTION_HOUSE_SHOW;'"));
    carryForAuction(s, 0, 0x4000000000000A11ull, 2589, 5);
    ui.run("ClearCursor() PickupContainerItem(0, 1) ClickAuctionSellItemButton() ah = ''");
    REQUIRE(ui.is("GetAuctionSellItemInfo() == 'Item 2589'"));
    hello();   // a hello while the house is open
    CHECK(ui.is("ah:match('NEW_AUCTION_UPDATE;AUCTION_HOUSE_SHOW;$') ~= nil"));
    CHECK(ui.is("GetAuctionSellItemInfo() == nil"));
    ui.run("ClearCursor() PickupContainerItem(0, 1) ClickAuctionSellItemButton() ah = ''");
    REQUIRE(ui.is("GetAuctionSellItemInfo() == 'Item 2589'"));
    s.handler().closeAuctionHouse();   // not through CloseAuctionHouse()
    CHECK(ui.is("ah == 'AUCTION_HOUSE_CLOSED;NEW_AUCTION_UPDATE;'"));
    hello();
    ui.run("ah = ''");
    ui.run("CloseAuctionHouse()");   // empty box: the close alone
    CHECK(ui.is("ah == 'AUCTION_HOUSE_CLOSED;'"));
    ui.run("ClearCursor()");
}

// Row 1a1: the world entry list lets a filled sell box go with
// NEW_AUCTION_UPDATE; an empty one says nothing.
TEST_CASE("the world entry lets the auction sell box go", "[replay][interface][auction]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    s.handler().getInventoryHandler()->openAuctionHouse(0x77);
    carryForAuction(s, 0, 0x4000000000000A21ull, 2589, 5);
    ui.run("ups = 0 local f = CreateFrame('Frame') f:RegisterEvent('NEW_AUCTION_UPDATE') "
           "f:SetScript('OnEvent', function() ups = ups + 1 end) "
           "ClearCursor() PickupContainerItem(0, 1) ClickAuctionSellItemButton() ups = 0");
    REQUIRE(ui.is("GetAuctionSellItemInfo() == 'Item 2589'"));
    s.handler().forgetWorldEntryList();
    s.handler().setInterfaceLoaded(true);
    REQUIRE(s.handler().worldEntryListRun());
    CHECK(ui.is("ups == 1 and GetAuctionSellItemInfo() == nil"));
    s.handler().forgetWorldEntryList();
    s.handler().setInterfaceLoaded(true);
    CHECK(ui.is("ups == 1"));
    ui.run("ClearCursor()");
}

// FIXER S: StartAuction - the first three arguments are required; a buyout
// under the bid is raised to it; a runTime outside 1..3 is 24 hours; one
// auction the boxed stack covers goes out from that stack alone.
TEST_CASE("StartAuction posts one stack from the boxed item", "[replay][interface][auction]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    s.handler().getInventoryHandler()->openAuctionHouse(0x77);
    constexpr uint64_t kBoxed = 0x4000000000000B01ull;
    carryForAuction(s, 0, kBoxed, 2589, 20);
    carryForAuction(s, 1, 0x4000000000000B02ull, 2589, 20);
    // The cursor is the bindings' static state: start with an empty hand.
    ui.run("ClearCursor() PickupContainerItem(0, 1) ClickAuctionSellItemButton()");
    REQUIRE(ui.is("GetAuctionSellItemInfo() == 'Item 2589'"));
    CHECK(ui.is("not pcall(StartAuction, 100, 50)"));
    ui.run("StartAuction(100, 50, 7, 5)");
    auto sells = s.sent().of(Opcode::CMSG_AUCTION_SELL_ITEM);
    REQUIRE(sells.size() == 1);
    auto& p = sells.back();
    CHECK(p.readUInt64() == 0x77);
    CHECK(p.readUInt32() == 1);
    CHECK(p.readUInt64() == kBoxed);
    CHECK(p.readUInt32() == 5);
    CHECK(p.readUInt32() == 100);
    CHECK(p.readUInt32() == 100);
    CHECK(p.readUInt32() == 1440);
    CHECK(ui.is("GetAuctionSellItemInfo() == nil"));
}

// FIXER S: GetAuctionItemTimeLeft answers 0 for no such row and counts a row
// down from when it came; a waiting sale at its end is dropped.
// GetNumAuctionItems wants its type; a search goes only once the last one's
// wait is over.
TEST_CASE("auction rows count down and searches wait", "[replay][interface][auction]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    s.handler().getInventoryHandler()->openAuctionHouse(0x77);
    CHECK(ui.is("not pcall(GetNumAuctionItems)"));
    ui.run("QueryAuctionItems('a') QueryAuctionItems('b')");
    CHECK(s.sent().of(Opcode::CMSG_AUCTION_LIST_ITEMS).size() == 1);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AUCTION_LIST_RESULT));
    p.writeUInt32(1);
    p.writeUInt32(9);
    p.writeUInt32(10940);
    for (int i = 0; i < 21; ++i) p.writeUInt32(0);
    for (int i = 0; i < 2; ++i) p.writeUInt32(0);
    p.writeUInt32(2);
    for (int i = 0; i < 2; ++i) p.writeUInt32(0);
    p.writeUInt64(0x1001);
    for (uint32_t v : {150u, 0u, 300u, 3u * 3600000u}) p.writeUInt32(v);
    p.writeUInt64(0);
    p.writeUInt32(0);
    p.writeUInt32(1);
    p.writeUInt32(300);
    s.receive(p);
    REQUIRE(ui.is("GetNumAuctionItems('list') == 1"));
    CHECK(ui.is("GetAuctionItemTimeLeft('list', 1) == 3"));
    CHECK(ui.is("GetAuctionItemTimeLeft('LIST', 1) == 3"));
    CHECK(ui.is("GetAuctionItemTimeLeft('list', 2) == 0"));
    // A sale waiting to pay out whose time is up: 1, and gone.
    wowee::network::Packet pending(wowee::game::wireOpcode(Opcode::SMSG_AUCTION_LIST_PENDING_SALES));
    pending.writeUInt32(1);
    pending.writeString("10940:0:2:19");
    pending.writeString("0000000000000002:150:300:0:0");
    pending.writeUInt32(0);
    pending.writeUInt32(0);
    pending.writeFloat(0.0f);
    s.receive(pending);
    REQUIRE(ui.is("GetNumAuctionItems('owner') == 1"));
    CHECK(ui.is("GetAuctionItemTimeLeft('owner', 1) == 1"));
    CHECK(ui.is("GetNumAuctionItems('owner') == 0"));
}

// T493: opening a mailbox asks for no list of itself; the interface's
// CheckInbox is the one request, and a second within its 60 seconds sends
// nothing.
TEST_CASE("a mailbox opened asks for its list once, through CheckInbox (T493)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    const auto lists = [&] { return s.sent().of(Opcode::CMSG_GET_MAIL_LIST).size(); };
    const size_t before = lists();
    wowee::network::Packet box(wowee::game::wireOpcode(Opcode::SMSG_SHOW_MAILBOX));
    box.writeUInt64(0xF1100000000000ABull);
    s.receive(box);
    CHECK(lists() == before);
    ui.run("CheckInbox()");
    CHECK(lists() == before + 1);
    ui.run("CheckInbox()");
    CHECK(lists() == before + 1);
}

// T495: OpenCalendar asks for the calendar once a session and never for the
// pending count, which goes at the first world entry.
TEST_CASE("the calendar is asked for once a session (T495)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    const auto asked = [&] { return s.sent().of(Opcode::CMSG_CALENDAR_GET_CALENDAR).size(); };
    const size_t pending = s.sent().of(Opcode::CMSG_CALENDAR_GET_NUM_PENDING).size();
    const size_t before = asked();
    ui.run("OpenCalendar() OpenCalendar()");
    CHECK(asked() <= before + 1);
    ui.run("OpenCalendar()");
    CHECK(asked() <= before + 1);
    CHECK(asked() >= 1);
    CHECK(s.sent().of(Opcode::CMSG_CALENDAR_GET_NUM_PENDING).size() == pending);
}

// FIXER S: SMSG_SEND_MAIL_RESULT asks for no new list - the inbox is brought up
// to date by the answer itself.
TEST_CASE("a mail answer asks for no list", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    wowee::network::Packet box(wowee::game::wireOpcode(Opcode::SMSG_SHOW_MAILBOX));
    box.writeUInt64(0xF1100000000000AAull);
    s.receive(box);
    const size_t asked = s.sent().of(Opcode::CMSG_GET_MAIL_LIST).size();
    for (uint32_t action : {0u, 1u, 4u}) {
        wowee::network::Packet r(wowee::game::wireOpcode(Opcode::SMSG_SEND_MAIL_RESULT));
        r.writeUInt32(7);
        r.writeUInt32(action);
        r.writeUInt32(0);
        s.receive(r);
    }
    CHECK(s.sent().of(Opcode::CMSG_GET_MAIL_LIST).size() == asked);
}

// The client marks the letter (+0x2940) and the client leaves the mark: a
// refused delete is not asked again until the next list.
TEST_CASE("a refused delete waits for the next list", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    s.handler().getInventoryHandler()->openMailbox(0xF110000000000099ull);
    const auto sendList = [&] {
        wowee::network::Packet m;
        m.writeUInt32(601);
        m.writeUInt8(0);
        m.writeUInt64(0x77);
        for (uint32_t v : {0u, 0u, 41u, 0u, 0u}) m.writeUInt32(v);
        m.writeFloat(29.0f);
        m.writeUInt32(0);
        m.writeString("Note");
        m.writeString("Hello");
        m.writeUInt8(0);
        wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_MAIL_LIST_RESULT));
        list.writeUInt32(1);
        list.writeUInt8(1);
        list.writeUInt16(static_cast<uint16_t>(m.getData().size() + 2));
        list.writeBytes(m.getData().data(), m.getData().size());
        s.receive(list);
    };
    sendList();
    REQUIRE(ui.is("GetInboxNumItems() == 1"));
    const auto deletes = [&] { return s.sent().of(Opcode::CMSG_MAIL_DELETE).size(); };
    ui.run("DeleteInboxItem(1)");
    REQUIRE(deletes() == 1);
    wowee::network::Packet refused(wowee::game::wireOpcode(Opcode::SMSG_SEND_MAIL_RESULT));
    for (uint32_t v : {601u, 4u, 6u}) refused.writeUInt32(v);
    s.receive(refused);
    CHECK(ui.is("GetInboxNumItems() == 1"));
    ui.run("DeleteInboxItem(1)");
    CHECK(deletes() == 1);
    sendList();
    ui.run("DeleteInboxItem(1)");
    CHECK(deletes() == 2);
}

// Event review: CloseMail says MAIL_CLOSED only with a mailbox held - a second
// CloseMail, as the frame's OnHide gives after the event, says nothing.
TEST_CASE("CloseMail says MAIL_CLOSED only with a mailbox held", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("mailClosed = 0 local f = CreateFrame('Frame') f:RegisterEvent('MAIL_CLOSED') "
           "f:SetScript('OnEvent', function() mailClosed = mailClosed + 1 end)");
    ui.run("CloseMail()");
    CHECK(ui.is("mailClosed == 0"));
    wowee::network::Packet box(wowee::game::wireOpcode(Opcode::SMSG_SHOW_MAILBOX));
    box.writeUInt64(0xF1100000000000ACull);
    s.receive(box);
    ui.run("CloseMail()");
    CHECK(ui.is("mailClosed == 1"));
    ui.run("CloseMail()");
    CHECK(ui.is("mailClosed == 1"));
}

// FIXER S (binding review): the unit, container and cast bindings answer a
// missing argument with the client's usage line - UnitIsEnemy has no one-argument
// form. SplitContainerItem takes nothing for more than the stack.
TEST_CASE("bindings without their arguments give the client's usage lines", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const auto usage = [&](const std::string& call, const std::string& line) {
        INFO(call);
        CHECK(ui.is("select(2, pcall(" + call + ")):find('" + line + "', 1, true) ~= nil"));
    };
    usage("UnitIsAFK", "Usage: UnitIsAFK(\"unit\")");
    usage("UnitIsDeadOrGhost", "Usage: UnitIsDeadOrGhost(\"unit\")");
    usage("UnitDamage", "Usage: UnitDamage(\"unit\")");
    usage("UnitAttackSpeed", "Usage: UnitAttackSpeed(\"unit\")");
    usage("UnitAttackPower", "Usage: UnitAttackPower(\"unit\")");
    usage("UnitIsEnemy, 'target'", "Usage: UnitIsEnemy(\"unit\", \"otherUnit\")");
    usage("UnitReaction, 'target'", "Usage: UnitReaction(\"unit\", \"otherUnit\")");
    usage("UnitCanAttack, 'player'", "Usage: UnitCanAttack(\"unit\", \"otherUnit\")");
    usage("UnitCanAssist, 'player'", "Usage: UnitCanAssist(\"unit\", \"otherUnit\")");
    usage("GetSpellBonusDamage, 9", "Usage: GetSpellBonusDamage(school)");
    usage("GetContainerItemCooldown, 0", "Usage: GetContainerItemCooldown(index, slot)");
    usage("PickupContainerItem, 0", "Usage: PickupContainerItem(index, slot)");
    usage("UseContainerItem, 0", "Usage: UseContainerItem(index, slot[, target])");
    usage("CastSpellByID", "Usage: CastSpellByID(spellID[, target])");
    usage("CastSpellByName", "Usage: CastSpellByName(name[, target])");
    usage("SpellTargetUnit", "Usage: SpellTargetUnit(\"unit\")");
    usage("PickupPetAction", "Usage: PickupPetAction(index)");
    CHECK(ui.is("UnitIsAFK('player') == nil and UnitIsEnemy('player', 'player') == nil"));
    // UnitPowerType's index past the first: 0 and "".
    CHECK(ui.is("select(1, UnitPowerType('player', 2)) == 0 and select(2, UnitPowerType('player', 2)) == ''"));
    carryForAuction(s, 0, 0x4000000000000C01ull, 2589, 5);
    ui.run("ClearCursor() SplitContainerItem(0, 1, 6)");
    CHECK(ui.is("not CursorHasItem()"));
    ui.run("SplitContainerItem(0, 1, 2)");
    CHECK(ui.is("CursorHasItem() == 1"));
    ui.run("ClearCursor()");
}

// Nine values; the tenth only for a CVar displayQuestID that is on.
TEST_CASE("GetQuestLogTitle answers nine values", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("select('#', GetQuestLogTitle(1)) == 9"));
    CHECK(ui.is("select('#', GetQuestLogTitle(0)) == 9"));
}

// The usage line for what is not two numbers or a group past 8, and nothing
// sent for a move within one group.
TEST_CASE("raid group moves within one group send nothing", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::network::Packet g(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    g.writeUInt8(2);   // a raid
    for (int i = 0; i < 3; ++i) g.writeUInt8(0);
    g.writeUInt64(0x1234);
    g.writeUInt32(1);
    g.writeUInt32(2);
    const std::tuple<const char*, uint64_t, uint8_t> members[] = {{"Achiles", 0x1001, 0}, {"Bea", 0x1002, 1}};
    for (const auto& [name, guid, group] : members) {
        g.writeString(name);
        g.writeUInt64(guid);
        g.writeUInt8(1);
        g.writeUInt8(group);
        g.writeUInt8(0);
        g.writeUInt8(0);
    }
    g.writeUInt64(Session::kPlayerGuid);
    for (int i = 0; i < 12; ++i) g.writeUInt8(0);
    s.receive(g);
    ui.run("at = {} for i = 1, GetNumRaidMembers() do local n, _, grp = GetRaidRosterInfo(i) "
           "if n then at[n] = i end end");
    REQUIRE(ui.is("at.Achiles ~= nil and at.Bea ~= nil"));
    CHECK(ui.is("not pcall(SetRaidSubgroup)"));
    CHECK(ui.is("not pcall(SetRaidSubgroup, at.Achiles, 9)"));
    CHECK(ui.is("not pcall(SwapRaidSubgroup, at.Achiles)"));
    const auto sent = [&](Opcode o) { return s.sent().of(o).size(); };
    ui.run("SetRaidSubgroup(at.Achiles, 1)");
    CHECK(sent(Opcode::CMSG_GROUP_CHANGE_SUB_GROUP) == 0);
    ui.run("SetRaidSubgroup(at.Achiles, 3)");
    CHECK(sent(Opcode::CMSG_GROUP_CHANGE_SUB_GROUP) == 1);
    ui.run("SwapRaidSubgroup(at.Bea, at.Bea)");
    CHECK(sent(Opcode::CMSG_GROUP_SWAP_SUB_GROUP) == 0);
    ui.run("SwapRaidSubgroup(at.Achiles, at.Bea)");
    CHECK(sent(Opcode::CMSG_GROUP_SWAP_SUB_GROUP) == 1);
}

// The player's own role is the group list's own byte, a member's its row's.
TEST_CASE("UnitGroupRolesAssigned answers the player's own role", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::network::Packet g(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    g.writeUInt8(0);      // a party
    g.writeUInt8(0);      // own subgroup
    g.writeUInt8(0);      // own flags
    g.writeUInt8(0x04);   // own roles: healer
    g.writeUInt64(0x1234);
    g.writeUInt32(1);
    g.writeUInt32(1);
    g.writeString("Achiles");
    g.writeUInt64(0x1001);
    g.writeUInt8(1);
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt8(0x02);   // tank
    g.writeUInt64(Session::kPlayerGuid);
    for (int i = 0; i < 12; ++i) g.writeUInt8(0);
    s.receive(g);
    CHECK(ui.is("select(2, UnitGroupRolesAssigned('player')) == true"));
    CHECK(ui.is("UnitGroupRolesAssigned('player') == false"));
    CHECK(ui.is("UnitGroupRolesAssigned('party1') == true"));
}

// A roster of the same group whose send counter is not above the
// last one taken (within 60 s) is passed over whole; a battleground's group is
// remembered apart from any other.
TEST_CASE("a group list not newer than the last of its group is passed over", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("changed = 0 local f = CreateFrame('Frame') f:RegisterEvent('PARTY_MEMBERS_CHANGED') "
           "f:SetScript('OnEvent', function() changed = changed + 1 end)");
    const auto list = [&](uint8_t type, uint64_t group, uint32_t counter, bool withMember) {
        wowee::network::Packet g(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
        g.writeUInt8(type);
        for (int i = 0; i < 3; ++i) g.writeUInt8(0);
        g.writeUInt64(group);
        g.writeUInt32(counter);
        g.writeUInt32(withMember ? 1 : 0);
        if (withMember) {
            g.writeString("Achiles");
            g.writeUInt64(0x1001);
            for (int i = 0; i < 4; ++i) g.writeUInt8(i == 0 ? 1 : 0);
        }
        g.writeUInt64(withMember ? Session::kPlayerGuid : 0);
        if (withMember) for (int i = 0; i < 13; ++i) g.writeUInt8(0);
        s.receive(g);
    };
    list(0, 0x1234, 5, true);
    REQUIRE(ui.is("UnitExists('party1') and changed == 1"));
    list(0, 0x1234, 5, false);   // the same counter again
    CHECK(ui.is("UnitExists('party1') and changed == 1"));
    list(0, 0x1234, 4, false);   // an older one
    CHECK(ui.is("UnitExists('party1') and changed == 1"));
    list(0, 0x5678, 2, false);   // another group: taken
    CHECK(ui.is("not UnitExists('party1') and changed == 2"));
    list(0, 0x5678, 3, true);
    REQUIRE(ui.is("UnitExists('party1') and changed == 3"));
    list(1, 0x5678, 1, false);   // a battleground's group is kept apart
    CHECK(ui.is("not UnitExists('party1') and changed == 4"));
    list(0, 0x5678, 3, true);    // still not above the other kind's 3
    CHECK(ui.is("changed == 4"));
    list(0, 0x5678, 0, true);    // no counter: never tested
    CHECK(ui.is("UnitExists('party1') and changed == 5"));
}

// T385: the answer that ends a ready check is still readable at its
// READY_CHECK_CONFIRM - the client ends the check (deadline into the past) only
// after its member loop raised the event.
TEST_CASE("the last ready check answer has its status at the confirm", "[replay][interface]") {
    constexpr uint64_t kMember = 0x1001;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::network::Packet g(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    g.writeUInt8(0);
    for (int i = 0; i < 3; ++i) g.writeUInt8(0);
    g.writeUInt64(0x1234);
    g.writeUInt32(1);
    g.writeUInt32(1);
    g.writeString("Achiles");
    g.writeUInt64(kMember);
    g.writeUInt8(1);
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt64(Session::kPlayerGuid);
    for (int i = 0; i < 12; ++i) g.writeUInt8(0);
    s.receive(g);
    REQUIRE(ui.is("UnitExists('party1')"));
    ui.run("seenStatus = 'none' local f = CreateFrame('Frame') f:RegisterEvent('READY_CHECK_CONFIRM') "
           "f:SetScript('OnEvent', function(self, event, unit) if unit == 'party1' then seenStatus = GetReadyCheckStatus('party1') end end)");
    wowee::network::Packet start(wowee::game::wireOpcode(Opcode::MSG_RAID_READY_CHECK));
    start.writeUInt64(Session::kPlayerGuid);
    s.receive(start);
    REQUIRE(ui.is("GetReadyCheckStatus('party1') == 'waiting'"));
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::MSG_RAID_READY_CHECK_CONFIRM));
    answer.writeUInt64(kMember);
    answer.writeUInt8(0);
    s.receive(answer);
    CHECK(ui.is("seenStatus == 'notready'"));
}

// T387: ClearFocus with no focus, or a focus set to what it is, raises no
// PLAYER_FOCUS_CHANGED.
TEST_CASE("an unchanged focus raises nothing", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("focusEvents = 0 local f = CreateFrame('Frame') f:RegisterEvent('PLAYER_FOCUS_CHANGED') "
           "f:SetScript('OnEvent', function() focusEvents = focusEvents + 1 end)");
    ui.run("ClearFocus()");
    CHECK(ui.is("focusEvents == 0"));
    s.handler().setFocus(Session::kPlayerGuid);
    s.handler().setFocus(Session::kPlayerGuid);
    CHECK(ui.is("focusEvents == 1"));
    s.handler().clearFocus();
    s.handler().clearFocus();
    CHECK(ui.is("focusEvents == 2"));
}

// T384: CompleteQuest sends once from the progress page and marks it sent; the
// page keeps its title and items until the realm answers.
TEST_CASE("the progress page keeps its data after CompleteQuest", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_REQUEST_ITEMS));
    p.writeUInt64(0xF130000C3E000001ull);
    p.writeUInt32(789);
    p.writeString("Stich des Skorpiden");
    p.writeString("Text");
    s.receive(p);
    REQUIRE(ui.is("GetTitleText() == 'Stich des Skorpiden'"));
    ui.run("CompleteQuest() CompleteQuest()");
    CHECK(s.sent().of(Opcode::CMSG_QUESTGIVER_REQUEST_REWARD).size() == 1);
    CHECK(ui.is("GetTitleText() == 'Stich des Skorpiden'"));
}

// GetTitleText/GetProgressText read static buffers the packets wrote: closing
// the window keeps them, a giver's greeting list clears them.
TEST_CASE("the quest texts outlive the quest window", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_REQUEST_ITEMS));
    p.writeUInt64(0xF130000C3E000001ull);
    p.writeUInt32(789);
    p.writeString("Stich des Skorpiden");
    p.writeString("Text");
    s.receive(p);
    REQUIRE(ui.is("GetProgressText() == 'Text'"));
    ui.run("CloseQuest()");
    CHECK(ui.is("GetTitleText() == 'Stich des Skorpiden'"));
    CHECK(ui.is("GetProgressText() == 'Text'"));
    CHECK(ui.is("GetRewardText() == ''"));
    wowee::network::Packet l(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_QUEST_LIST));
    l.writeUInt64(0xF130000C3E000001ull);
    l.writeString("Hallo");
    l.writeUInt32(0);
    l.writeUInt32(0);
    l.writeUInt8(0);
    s.receive(l);
    CHECK(ui.is("GetTitleText() == ''"));
    CHECK(ui.is("GetProgressText() == ''"));
    // The list's own text stays after the list closes.
    CHECK(ui.is("GetGreetingText() == 'Hallo'"));
    ui.run("CloseQuest()");
    CHECK(ui.is("GetGreetingText() == 'Hallo'"));
    // T465: the player's name and the rest filled in.
    wowee::network::Packet n(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_QUEST_LIST));
    n.writeUInt64(0xF130000C3E000001ull);
    n.writeString("Seid gegruesst, $N");
    n.writeUInt32(0);
    n.writeUInt32(0);
    n.writeUInt8(0);
    s.receive(n);
    CHECK(ui.is("GetGreetingText():find('$N', 1, true) == nil"));
    CHECK(ui.is("GetGreetingText():find('Seid gegruesst, ', 1, true) == 1"));
}

// T471: CloseTrainer zeroes the guid and the list sizes only; the shown count
// GetNumTrainerServices, the type IsTradeskillTrainer and the greeting the
// client stay until the world is left.
TEST_CASE("the trainer's count, type and greeting outlive the window", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 10}});
    Interface ui(s);
    s.setConnected(true);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_TRAINER_LIST));
    p.writeUInt64(0xF130001FC0003EEBull);
    p.writeUInt32(2);  // a tradeskill trainer
    p.writeUInt32(2);
    for (uint32_t spell : {2580u, 2575u}) {
        p.writeUInt32(spell);
        p.writeUInt8(0);
        for (uint32_t v : {10u, 0u, 0u}) p.writeUInt32(v);
        p.writeUInt8(1);
        for (uint32_t v : {0u, 0u, 0u, 0u, 0u}) p.writeUInt32(v);
    }
    p.writeString("Grabt tief, $N");
    s.handler().getInventoryHandler()->askTrainer(0xF130001FC0003EEBull);
    s.receive(p);
    REQUIRE(ui.is("IsTradeskillTrainer() == 1"));
    ui.run("shownOpen = GetNumTrainerServices()");
    ui.run("CloseTrainer()");
    CHECK(ui.is("GetNumTrainerServices() == shownOpen"));
    CHECK(ui.is("IsTradeskillTrainer() == 1"));
    CHECK(ui.is("GetTrainerGreetingText():find('Grabt tief, ', 1, true) == 1"));
    // The rows themselves go with the list's size.
    CHECK(ui.is("select(3, GetTrainerServiceInfo(1)) == nil"));
    // The count is the one the last rebuild wrote, not the one last asked for:
    // folded and asked, unfolded unasked, then closed.
    s.receive(p);
    ui.run("shownOpen = GetNumTrainerServices()");
    ui.run("CollapseTrainerSkillLine(0); shownFolded = GetNumTrainerServices()");
    REQUIRE(ui.is("shownFolded < shownOpen"));
    ui.run("ExpandTrainerSkillLine(0)");
    ui.run("CloseTrainer()");
    CHECK(ui.is("GetNumTrainerServices() == shownOpen"));
}

// SMSG_TRAINER_LIST is shown only for the trainer CMSG_TRAINER_LIST asked or
// for the unit whose gossip is held (the answer to a gossip option); any other
// list is read and dropped.
TEST_CASE("a trainer list shows only for the trainer asked or in gossip", "[replay][interface]") {
    constexpr uint64_t kTrainer = 0xF130000D2C000101ull;
    constexpr uint64_t kGossip = 0xF130000D2D000102ull;
    constexpr uint64_t kOther = 0xF130000D2E000103ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 10}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("shows = 0 local f = CreateFrame('Frame') f:RegisterEvent('TRAINER_SHOW') "
           "f:SetScript('OnEvent', function() shows = shows + 1 end)");
    const auto shown = [&](int n) { return ui.is("shows == " + std::to_string(n)); };
    const auto list = [&](uint64_t guid) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_TRAINER_LIST));
        p.writeUInt64(guid);
        p.writeUInt32(0);
        p.writeUInt32(1);
        p.writeUInt32(2580u);
        p.writeUInt8(0);
        for (uint32_t v : {10u, 0u, 0u}) p.writeUInt32(v);
        p.writeUInt8(1);
        for (uint32_t v : {0u, 0u, 0u, 0u, 0u}) p.writeUInt32(v);
        p.writeString("Hallo");
        s.receive(p);
    };
    // Nobody asked: dropped.
    list(kTrainer);
    CHECK(shown(0));
    CHECK_FALSE(s.handler().isTrainerWindowOpen());
    // OpenTrainer asks for the player.
    ui.run("OpenTrainer()");
    list(Session::kPlayerGuid);
    CHECK(shown(1));
    CHECK(s.handler().isTrainerWindowOpen());
    ui.run("CloseTrainer()");
    // The asked one, which stays asked.
    s.handler().getInventoryHandler()->askTrainer(kTrainer);
    list(kTrainer);
    CHECK(shown(2));
    ui.run("CloseTrainer()");
    list(kTrainer);
    CHECK(shown(3));
    // Asking again closes the open window first.
    s.handler().getInventoryHandler()->askTrainer(kTrainer);
    CHECK_FALSE(s.handler().isTrainerWindowOpen());
    // A list from the unit in gossip - the answer to its trainer option.
    wowee::network::Packet gossip(wowee::game::wireOpcode(Opcode::SMSG_GOSSIP_MESSAGE));
    gossip.writeUInt64(kGossip);
    for (uint32_t v : {0u, 1u, 0u}) gossip.writeUInt32(v);
    gossip.writeUInt32(0);
    s.receive(gossip);
    list(kOther);
    CHECK(shown(3));
    list(kGossip);
    CHECK(shown(4));
    CHECK(s.handler().getTrainerSpells().trainerGuid == kGossip);
    // Once the gossip is let go (SMSG_GOSSIP_COMPLETE) its unit is neither.
    ui.run("CloseTrainer()");
    s.receive(gossip);
    s.receive(wowee::network::Packet(wowee::game::wireOpcode(Opcode::SMSG_GOSSIP_COMPLETE)));
    list(kGossip);
    CHECK(shown(4));
}

// A service the client works out again (here on a money change) is used (2)
// where SMSG_SEND_UNLEARN_SPELLS named its spell, else available while its
// requirements are met.
TEST_CASE("a trainer service named by the unlearn list is used", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 10},
                   {UF::PLAYER_FIELD_COINAGE, 5000}});
    Interface ui(s);
    s.setConnected(true);
    constexpr uint32_t kSpell = 990001;
    auto& entry = s.handler().spellNameCacheRef()[kSpell];
    entry.name = "Lehrstueck";
    entry.effectIds[0] = 36;   // LEARN_SPELL, at the caster
    entry.effectTriggerSpell[0] = 990002;
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_TRAINER_LIST));
    p.writeUInt64(0xF130001FC0003EECull);
    s.handler().getInventoryHandler()->askTrainer(0xF130001FC0003EECull);
    p.writeUInt32(2);  // a tradeskill trainer
    p.writeUInt32(1);
    p.writeUInt32(kSpell);
    p.writeUInt8(0);
    for (uint32_t v : {10u, 0u, 0u}) p.writeUInt32(v);
    p.writeUInt8(1);
    for (uint32_t v : {0u, 0u, 0u, 0u, 0u}) p.writeUInt32(v);
    p.writeString("Hallo");
    s.receive(p);
    ui.run("SetTrainerServiceTypeFilter('available', 1) SetTrainerServiceTypeFilter('unavailable', 1) "
           "SetTrainerServiceTypeFilter('used', 1) "
           "function typeOf() for i = 1, GetNumTrainerServices() do local n, _, t = GetTrainerServiceInfo(i) "
           "if n == 'Lehrstueck' then return t end end end");
    REQUIRE(ui.is("typeOf() == 'available'"));
    const auto money = [&](uint32_t copper) {
        s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FIELD_COINAGE, copper}}));
    };
    money(4000);
    CHECK(ui.is("typeOf() == 'available'"));
    wowee::network::Packet unlearn(wowee::game::wireOpcode(Opcode::SMSG_SEND_UNLEARN_SPELLS));
    unlearn.writeUInt32(1);
    unlearn.writeUInt32(kSpell);
    s.receive(unlearn);
    money(3000);
    CHECK(ui.is("typeOf() == 'used'"));
}

// The client raises TRAINER_UPDATE (0x127) only while a trainer is open, from
// the spell learned, removed, superceded once, the money ahead of PLAYER_MONEY,
// a skill's value and its most - and not from SMSG_TRAINER_BUY_SUCCEEDED, which
// the client does not handle.
TEST_CASE("TRAINER_UPDATE comes from what changes a trainer's services", "[replay][interface]") {
    constexpr uint64_t kTrainer = 0xF130001FC0003EEDull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 10},
                   {UF::PLAYER_FIELD_COINAGE, 5000}});
    Interface ui(s);
    s.setConnected(true);
    const auto skill = static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_SKILL_INFO_START));
    const auto skills = [&](uint32_t value, uint32_t max) {
        s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                          {{skill, 393u}, {static_cast<uint16_t>(skill + 1), value | (max << 16)}}));
    };
    skills(1, 75);
    const auto money = [&](uint32_t copper) {
        s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FIELD_COINAGE, copper}}));
    };
    const auto spells = [&](Opcode op, std::initializer_list<uint32_t> ids) {
        wowee::network::Packet p(wowee::game::wireOpcode(op));
        for (uint32_t id : ids) p.writeUInt32(id);
        s.receive(p);
    };
    ui.run("seen = {} local f = CreateFrame('Frame') f:RegisterEvent('TRAINER_UPDATE') "
           "f:RegisterEvent('PLAYER_MONEY') f:SetScript('OnEvent', function(self, event) seen[#seen + 1] = event end) "
           "function updates() local n = 0 for _, e in ipairs(seen) do if e == 'TRAINER_UPDATE' then n = n + 1 end end "
           "return n end");
    const auto updates = [&](int n) { return ui.is("updates() == " + std::to_string(n)); };
    // No trainer: none.
    money(4500);
    spells(Opcode::SMSG_LEARNED_SPELL, {990010});
    CHECK(updates(0));
    s.handler().getInventoryHandler()->askTrainer(kTrainer);
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_TRAINER_LIST));
    list.writeUInt64(kTrainer);
    list.writeUInt32(0);
    list.writeUInt32(1);
    list.writeUInt32(2580u);
    list.writeUInt8(0);
    for (uint32_t v : {10u, 0u, 0u}) list.writeUInt32(v);
    list.writeUInt8(1);
    for (uint32_t v : {0u, 0u, 0u, 0u, 0u}) list.writeUInt32(v);
    list.writeString("Hallo");
    s.receive(list);
    REQUIRE(s.handler().isTrainerWindowOpen());
    ui.run("seen = {}");
    money(4000);
    CHECK(ui.is("#seen == 2 and seen[1] == 'TRAINER_UPDATE' and seen[2] == 'PLAYER_MONEY'"));
    spells(Opcode::SMSG_LEARNED_SPELL, {990011});
    CHECK(updates(2));
    spells(Opcode::SMSG_REMOVED_SPELL, {990010});
    CHECK(updates(3));
    spells(Opcode::SMSG_SUPERCEDED_SPELL, {990011, 990012});
    CHECK(updates(4));
    skills(2, 75);  // the value
    CHECK(updates(5));
    skills(2, 150);  // the most
    CHECK(updates(6));
    wowee::network::Packet bought(wowee::game::wireOpcode(Opcode::SMSG_TRAINER_BUY_SUCCEEDED));
    bought.writeUInt64(kTrainer);
    bought.writeUInt32(990013);
    s.receive(bought);
    CHECK(updates(6));
    CHECK_FALSE(s.handler().getSpellHandler()->hasKnownSpell(990013));
    ui.run("CloseTrainer()");
    money(3500);
    CHECK(updates(6));
}

// T626: GetContainerItemInfo answers as its seventh value the link
// GetContainerItemLink answers - both - and as its sixth 'lootable' the
// template's flag 0x4.
TEST_CASE("GetContainerItemInfo's link and lootable", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    carryForAuction(s, 0, 0x4000000000000B01ull, 7973, 1, 0x4);  // a clam
    carryForAuction(s, 1, 0x4000000000000B02ull, 2589, 5);
    s.handler().itemInfoCacheRef()[2589].quality = 9;  // past the colours
    CHECK(ui.is("select(6, GetContainerItemInfo(0, 1)) == 1"));
    CHECK(ui.is("select(6, GetContainerItemInfo(0, 2)) == nil"));
    CHECK(ui.is("select(7, GetContainerItemInfo(0, 1)) == GetContainerItemLink(0, 1)"));
    CHECK(ui.is("select(7, GetContainerItemInfo(0, 2)) == GetContainerItemLink(0, 2)"));
}

// Event review row 9a: the client never raises PLAYER_AURAS_CHANGED (0x9a); the
// player's auras moving say UNIT_AURA 'player' only.
TEST_CASE("an aura update of the player says no PLAYER_AURAS_CHANGED (row 9a)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("unitAura = 0 aurasChanged = 0 local f = CreateFrame('Frame') f:RegisterEvent('UNIT_AURA') "
           "f:RegisterEvent('PLAYER_AURAS_CHANGED') f:SetScript('OnEvent', function(self, event, unit) "
           "if event == 'UNIT_AURA' then if unit == 'player' then unitAura = unitAura + 1 end "
           "else aurasChanged = aurasChanged + 1 end end)");
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AURA_UPDATE));
    p.writePackedGuid(Session::kPlayerGuid);
    p.writeUInt8(0);
    p.writeUInt32(20217);
    p.writeUInt8(0x10 | 0x08 | 0x01);
    p.writeUInt8(80);
    p.writeUInt8(0);
    s.receive(p);
    CHECK(ui.is("unitAura >= 1"));
    CHECK(ui.is("aurasChanged == 0"));
}

// T472: CanSendAuctionQuery asks the throttle alone - no open auction house -
// so it answers 1 before any house was opened.
TEST_CASE("CanSendAuctionQuery asks only the throttle", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("CanSendAuctionQuery() == 1"));
    CHECK(ui.is("CanSendAuctionQuery('list') == 1"));
    CHECK(ui.is("CanSendAuctionQuery('owner') == 1"));
    CHECK(ui.is("CanSendAuctionQuery('nothing') == nil"));
}

// SetCurrentGuildBankTab takes tabs 1..6 only; another leaves the current one,
// which GetCurrentGuildBankTab answers plus one.
TEST_CASE("the current guild bank tab is one of six", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("SetCurrentGuildBankTab(3)");
    REQUIRE(ui.is("GetCurrentGuildBankTab() == 3"));
    ui.run("SetCurrentGuildBankTab(9)");
    CHECK(ui.is("GetCurrentGuildBankTab() == 3"));
    ui.run("SetCurrentGuildBankTab(0)");
    CHECK(ui.is("GetCurrentGuildBankTab() == 3"));
    ui.run("SetCurrentGuildBankTab(6.7)");
    CHECK(ui.is("GetCurrentGuildBankTab() == 6"));
}

// GetTradePlayerItemLink / GetTradeTargetItemLink answer nothing at all for an
// empty or unknown slot - no nil.
TEST_CASE("an empty trade slot has no link at all", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("select('#', GetTradePlayerItemLink(1)) == 0"));
    CHECK(ui.is("select('#', GetTradeTargetItemLink(1)) == 0"));
    CHECK(ui.is("select('#', GetTradePlayerItemLink(99)) == 0"));
    CHECK(ui.is("select('#', GetTradeTargetItemLink(0)) == 0"));
}

// GetNumAvailableQuests / GetNumActiveQuests and the titles and levels beside
// them read the greeting's own two tables, which only
// SMSG_QUESTGIVER_QUEST_LIST writes: they outlive the window and a gossip after
// it.
TEST_CASE("the quest greeting's list outlives the window", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::UNIT_FIELD_LEVEL, 10}});
    Interface ui(s);
    s.setConnected(true);
    auto list = [&](std::initializer_list<std::pair<uint32_t, const char*>> quests) {
        wowee::network::Packet l(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_QUEST_LIST));
        l.writeUInt64(0xF130000C3E000001ull);
        l.writeString("Hallo");
        l.writeUInt32(0);
        l.writeUInt32(0);
        l.writeUInt8(static_cast<uint8_t>(quests.size()));
        uint32_t id = 700;
        for (const auto& [icon, title] : quests) {
            for (uint32_t v : {id++, icon, 12u, 0u}) l.writeUInt32(v);
            l.writeUInt8(0);
            l.writeString(title);
        }
        s.receive(l);
    };
    list({{2, "Angeboten"}, {4, "Angenommen"}, {0, "Schlicht"}});
    REQUIRE(ui.is("GetNumAvailableQuests() == 2"));
    REQUIRE(ui.is("GetNumActiveQuests() == 1"));
    ui.run("CloseQuest()");
    CHECK(ui.is("GetNumAvailableQuests() == 2"));
    CHECK(ui.is("GetNumActiveQuests() == 1"));
    CHECK(ui.is("GetAvailableTitle(2) == 'Schlicht'"));
    CHECK(ui.is("GetActiveTitle(1) == 'Angenommen'"));
    CHECK(ui.is("GetAvailableLevel(1) == 12"));
    // A gossip has tables of its own.
    wowee::network::Packet gossip(wowee::game::wireOpcode(Opcode::SMSG_GOSSIP_MESSAGE));
    gossip.writeUInt64(0xF130000BEC00150Full);
    for (uint32_t v : {0u, 1u, 0u}) gossip.writeUInt32(v);
    gossip.writeUInt32(1);
    for (uint32_t v : {900u, 3u, 10u, 0u}) gossip.writeUInt32(v);
    gossip.writeUInt8(0);
    gossip.writeString("Geplauder");
    s.receive(gossip);
    REQUIRE(ui.is("GetNumGossipActiveQuests() == 1"));
    CHECK(ui.is("GetNumAvailableQuests() == 2"));
    CHECK(ui.is("GetNumActiveQuests() == 1"));
    CHECK(ui.is("GetAvailableTitle(1) == 'Angeboten'"));
    // The next list replaces them.
    list({});
    CHECK(ui.is("GetNumAvailableQuests() == 0"));
    CHECK(ui.is("GetNumActiveQuests() == 0"));
    CHECK(ui.is("GetAvailableTitle(1) == nil"));
    // ...and leaves the gossip's, as does closing the gossip.
    CHECK(ui.is("GetNumGossipActiveQuests() == 1"));
    ui.run("CloseGossip()");
    CHECK(ui.is("GetNumGossipActiveQuests() == 1"));
    CHECK(ui.is("select(1, GetGossipActiveQuests()) == 'Geplauder'"));
}

// GetQuestBackgroundMaterial asks the quest frame's subject, which every quest
// frame packet writes - a progress page opened from a board names the board,
// not the last details' giver - and only leaving the world clears.
TEST_CASE("the quest frame's subject is the last quest packet's", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    wowee::network::Packet l(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_QUEST_LIST));
    l.writeUInt64(0xF130000C3E000001ull);
    l.writeString("Hallo");
    l.writeUInt32(0);
    l.writeUInt32(0);
    l.writeUInt8(0);
    s.receive(l);
    CHECK(s.handler().questFrameTexts().giver == 0xF130000C3E000001ull);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_REQUEST_ITEMS));
    p.writeUInt64(0xF1100000AB000002ull);
    p.writeUInt32(789);
    p.writeString("Gesucht");
    p.writeString("Text");
    s.receive(p);
    CHECK(s.handler().questFrameTexts().giver == 0xF1100000AB000002ull);
    ui.run("CloseQuest()");
    CHECK(s.handler().questFrameTexts().giver == 0xF1100000AB000002ull);
}

// SMSG_QUEST_CONFIRM_ACCEPT -> the client's handler: QUEST_ACCEPT_CONFIRM
// (sharer's name, the quest's title) only when the name cache already knows the
// sharer - never the guid as a name.
TEST_CASE("QUEST_ACCEPT_CONFIRM needs the sharer's name", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("confirms = {} local f = CreateFrame('Frame') f:RegisterEvent('QUEST_ACCEPT_CONFIRM') "
           "f:SetScript('OnEvent', function(self, e, who, title) confirms[#confirms + 1] = who .. '|' .. title end)");
    const auto share = [&](uint64_t sharer) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUEST_CONFIRM_ACCEPT));
        p.writeUInt32(4321);
        p.writeString("Geleitschutz");
        p.writeUInt64(sharer);
        s.receive(p);
    };
    constexpr uint64_t kSharer = 0x0000000000000777ull;
    share(kSharer);
    CHECK(ui.is("#confirms == 0"));
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
    answer.writePackedGuid(kSharer);
    answer.writeUInt8(0);
    answer.writeString("Bert");
    answer.writeString("");
    for (int i = 0; i < 4; ++i) answer.writeUInt8(i == 0 ? 2 : 0);
    s.receive(answer);
    CHECK(ui.is("#confirms == 0"));   // nothing raised later either
    share(kSharer);
    CHECK(ui.is("#confirms == 1"));
    CHECK(ui.is("confirms[1] == 'Bert|Geleitschutz'"));
}

// GetNumQuestRewards/Choices, GetRewardMoney, GetRewardXP and
// GetQuestMoneyToGet read the quest frame's slots and globals: the reward
// packet writes them, closing the window keeps them, the progress packet writes
// only its required items and money to get.
TEST_CASE("the quest frame's rewards outlive the window", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::UNIT_FIELD_LEVEL, 10}});
    Interface ui(s);
    s.setConnected(true);
    auto offer = [&](int32_t money, uint32_t spell = 0, uint32_t title = 0) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_OFFER_REWARD));
        p.writeUInt64(0xF130000C3E000001ull);
        p.writeUInt32(300);
        p.writeString("Quest");
        p.writeString("Reward text");
        p.writeUInt8(1);
        p.writeUInt32(8);
        p.writeUInt32(0);
        p.writeUInt32(0);
        p.writeUInt32(2);
        p.writeUInt32(36926); p.writeUInt32(1); p.writeUInt32(9001);
        p.writeUInt32(36927); p.writeUInt32(1); p.writeUInt32(9002);
        p.writeUInt32(1);
        p.writeUInt32(35953); p.writeUInt32(2); p.writeUInt32(9003);
        p.writeUInt32(static_cast<uint32_t>(money));
        p.writeUInt32(20000);
        // Honour, its multiplier, a spare word, the spell shown, the spell
        // cast, the title, then the rest.
        for (int i = 0; i < 3; ++i) p.writeUInt32(0);
        p.writeUInt32(spell);
        p.writeUInt32(0);
        p.writeUInt32(title);
        for (int i = 0; i < 19; ++i) p.writeUInt32(0);
        s.receive(p);
    };
    constexpr uint32_t kRewardSpell = 33389;
    s.handler().spellNameCacheRef()[kRewardSpell].name = "Lehrling Reiten";
    offer(47400, kRewardSpell, 42);
    REQUIRE(s.handler().isQuestOfferRewardOpen());
    ui.run("CloseQuest()");
    REQUIRE_FALSE(s.handler().isQuestOfferRewardOpen());
    CHECK(ui.is("GetNumQuestRewards() == 1"));
    CHECK(ui.is("GetNumQuestChoices() == 2"));
    CHECK(ui.is("GetRewardMoney() == 47400"));
    CHECK(ui.is("GetRewardXP() == 20000"));
    CHECK(ui.is("GetQuestMoneyToGet() == 0"));
    // GetRewardSpell/GetQuestSpellLink/GetRewardTitle read, kept after the
    // close too.
    CHECK(s.handler().questFrameRewards().spell == kRewardSpell);
    CHECK(s.handler().questFrameRewards().title == 42u);
    CHECK(ui.is("select(2, GetRewardSpell()) == 'Lehrling Reiten'"));
    CHECK(ui.is("GetQuestSpellLink() ~= nil"));
    wowee::network::Packet r(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_REQUEST_ITEMS));
    r.writeUInt64(0xF130000C3E000001ull);
    r.writeUInt32(789);
    r.writeString("Stich des Skorpiden");
    r.writeString("Text");
    s.receive(r);
    CHECK(ui.is("GetNumQuestRewards() == 1"));
    CHECK(ui.is("GetNumQuestChoices() == 2"));
    CHECK(ui.is("GetNumQuestItems() == 0"));
    ui.run("CloseQuest()");
    // A charge: money to get, no reward money.
    offer(-500);
    CHECK(ui.is("GetRewardMoney() == 0"));
    CHECK(ui.is("GetQuestMoneyToGet() == 500"));
}

// UnitLevel: anything but a string (or a number, which Lua takes as one) is
// 'Usage: UnitLevel("unit")', no answer for the player.
TEST_CASE("UnitLevel without a unit is a usage error", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 12}});
    Interface ui(s);
    CHECK(ui.is("UnitLevel('player') == 12"));
    CHECK(ui.is("not pcall(UnitLevel)"));
    CHECK(ui.is("not pcall(UnitLevel, nil)"));
    CHECK(ui.is("not pcall(UnitLevel, {})"));
    CHECK(ui.is("select(2, pcall(UnitLevel)):find('Usage: UnitLevel', 1, true) ~= nil"));
}

// T467: the client sends an arena's join (BattlemasterList InstanceType 4) as
// CMSG_BATTLEMASTER_JOIN_ARENA - battlemaster, bracket byte (index - 1), group
// byte, rated byte - and a battleground's as CMSG_BATTLEMASTER_JOIN.
TEST_CASE("an arena is joined with the arena's packet (T467)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    wowee::game::GameHandlerTestAccess::addBattlemaster(gh, 6, 4);
    wowee::game::GameHandlerTestAccess::addBattlemaster(gh, 2, 3);
    constexpr uint64_t kMaster = 0xF130004DC8001132ull;
    const auto list = [&](uint32_t type) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_BATTLEFIELD_LIST));
        p.writeUInt64(kMaster);
        p.writeUInt8(0);
        p.writeUInt32(type);
        p.writeUInt8(0); p.writeUInt8(0);
        p.writeUInt8(0);
        p.writeUInt32(0); p.writeUInt32(0); p.writeUInt32(0);
        p.writeUInt8(0);
        p.writeUInt32(0);
        s.receive(p);
    };
    list(6);
    ui.run("JoinBattlefield(1)");   // ArenaFrame: a 2v2 skirmish, selection 4 - 3
    REQUIRE(s.sent().of(Opcode::CMSG_BATTLEMASTER_JOIN_ARENA).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_BATTLEMASTER_JOIN).empty());
    auto skirmish = s.sent().of(Opcode::CMSG_BATTLEMASTER_JOIN_ARENA).back();
    CHECK(skirmish.readUInt64() == kMaster);
    CHECK(skirmish.readUInt8() == 0);
    CHECK(skirmish.readUInt8() == 0);
    CHECK(skirmish.readUInt8() == 0);
    CHECK(skirmish.getRemainingSize() == 0);
    ui.run("JoinBattlefield(2, 1, 1)");   // rated 3v3 as a group
    REQUIRE(s.sent().of(Opcode::CMSG_BATTLEMASTER_JOIN_ARENA).size() == 2);
    auto rated = s.sent().of(Opcode::CMSG_BATTLEMASTER_JOIN_ARENA).back();
    CHECK(rated.readUInt64() == kMaster);
    CHECK(rated.readUInt8() == 1);
    CHECK(rated.readUInt8() == 1);
    CHECK(rated.readUInt8() == 1);
    // A battleground: the battleground's packet.
    list(2);
    ui.run("JoinBattlefield(0)");
    CHECK(s.sent().of(Opcode::CMSG_BATTLEMASTER_JOIN).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_BATTLEMASTER_JOIN_ARENA).size() == 2);
}

// A battleground's join names the list's instance index - 1 only while the list
// came from a battlemaster; the PvP panel's list (guid 0) always joins instance
// 0.
TEST_CASE("a battleground instance is joined only from a battlemaster's list",
          "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80}});
    Interface ui(s);
    s.setConnected(true);
    wowee::game::GameHandlerTestAccess::addBattlemaster(s.handler(), 2, 3);
    constexpr uint64_t kMaster = 0xF130004DC8001132ull;
    const auto list = [&](uint64_t master) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_BATTLEFIELD_LIST));
        p.writeUInt64(master);
        p.writeUInt8(0);
        p.writeUInt32(2);
        p.writeUInt8(0); p.writeUInt8(0);
        p.writeUInt8(0);
        p.writeUInt32(0); p.writeUInt32(0); p.writeUInt32(0);
        p.writeUInt8(0);
        p.writeUInt32(2);
        p.writeUInt32(11); p.writeUInt32(12);
        s.receive(p);
    };
    const auto lastJoin = [&](uint64_t master, uint32_t instance) {
        auto j = s.sent().of(Opcode::CMSG_BATTLEMASTER_JOIN).back();
        CHECK(j.readUInt64() == master);
        CHECK(j.readUInt32() == 2);
        CHECK(j.readUInt32() == instance);
        CHECK(j.readUInt8() == 0);
        CHECK(j.getRemainingSize() == 0);
    };
    list(kMaster);
    ui.run("JoinBattlefield(2)");
    REQUIRE(s.sent().of(Opcode::CMSG_BATTLEMASTER_JOIN).size() == 1);
    lastJoin(kMaster, 12);
    ui.run("JoinBattlefield(3)");   // past the list: first available
    REQUIRE(s.sent().of(Opcode::CMSG_BATTLEMASTER_JOIN).size() == 2);
    lastJoin(kMaster, 0);
    list(0);
    ui.run("JoinBattlefield(2)");
    REQUIRE(s.sent().of(Opcode::CMSG_BATTLEMASTER_JOIN).size() == 3);
    lastJoin(0, 0);
}

// T552: RequestInspectHonorData asks for the inspect target NotifyInspect set -
// the honour and the arena teams - even before any inspect answer is in.
TEST_CASE("RequestInspectHonorData asks for the inspect target", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    constexpr uint64_t kOther = 0x71;
    s.receive(UpdateObject().create(kOther, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    ui.run("RequestInspectHonorData()");
    CHECK(s.sent().of(Opcode::MSG_INSPECT_ARENA_TEAMS).empty());
    s.handler().inspectUnit(kOther);
    ui.run("RequestInspectHonorData()");
    const auto teams = s.sent().of(Opcode::MSG_INSPECT_ARENA_TEAMS);
    REQUIRE(teams.size() == 1);
    auto p = teams.front();
    CHECK(p.readUInt64() == kOther);
    CHECK(s.sent().of(Opcode::MSG_INSPECT_HONOR_STATS).size() == 1);
}

// The last battlemaster is let go as the interaction object when it is the one
// under way.
TEST_CASE("a battlefield list without a battlemaster lets the last one go", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80}});
    s.setConnected(true);
    auto& gh = s.handler();
    constexpr uint64_t kMaster = 0xF130004DC8001132ull;
    const auto list = [&](uint64_t master) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_BATTLEFIELD_LIST));
        p.writeUInt64(master);
        p.writeUInt8(0);
        p.writeUInt32(2);
        p.writeUInt8(0); p.writeUInt8(0);
        p.writeUInt8(0);
        p.writeUInt32(0); p.writeUInt32(0); p.writeUInt32(0);
        p.writeUInt8(0);
        p.writeUInt32(0);
        s.receive(p);
    };
    list(kMaster);
    REQUIRE(gh.getInteractionObject() == kMaster);
    list(0);
    CHECK(gh.getInteractionObject() == 0);
}

// T644: the realm's GOSSIP_COMPLETE lets the battlemaster go before its
// SMSG_BATTLEFIELD_LIST, whose the client makes it the interaction object
// again; it stays that while the list shows, and the every-frame reach check
// the client closes the list once it is left.
TEST_CASE("a battlemaster's list holds its battlemaster until it is left (T644)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100},
                   {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::UNIT_FIELD_LEVEL, 80},
                   {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    constexpr uint64_t kMaster = 0xF130004DC8001132ull;
    s.receive(UpdateObject().create(kMaster, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100},
                                     {UF::UNIT_NPC_FLAGS, 0x100001u},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}}));
    const auto master = gh.getEntityManager().getEntity(kMaster);
    REQUIRE(master);
    const auto& me = gh.playerMovementInfo();
    master->setPosition(me.x + 3.0f, me.y, me.z, 0.0f);
    ui.run("closed = 0 local f = CreateFrame('Frame') f:RegisterEvent('BATTLEFIELDS_CLOSED') "
           "f:SetScript('OnEvent', function() closed = closed + 1 end)");
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_BATTLEFIELD_LIST));
    p.writeUInt64(kMaster);
    p.writeUInt8(0);
    p.writeUInt32(2);
    p.writeUInt8(0); p.writeUInt8(0);
    p.writeUInt8(0);
    p.writeUInt32(0); p.writeUInt32(0); p.writeUInt32(0);
    p.writeUInt8(0);
    p.writeUInt32(0);
    s.receive(p);
    REQUIRE(gh.getInteractionObject() == kMaster);
    gh.update(0.016f);
    gh.update(0.016f);
    CHECK(gh.getInteractionObject() == kMaster);
    CHECK(gh.battlemasterGuid() == kMaster);
    CHECK(ui.is("closed == 0"));
    // Walked away: past its combat reach and four yards.
    master->setPosition(me.x + 9.0f, me.y, me.z, 0.0f);
    gh.update(0.016f);
    CHECK(gh.getInteractionObject() == 0);
    CHECK(gh.battlemasterGuid() == 0);
    CHECK(ui.is("closed == 1"));
}

// SetSelectedBattlefield keeps the instance's number, GetSelectedBattlefield
// where it stands in the list now: a new list moves it, one without it answers
// 0.
TEST_CASE("the selected battlefield is its instance, found again in each list", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80}});
    Interface ui(s);
    s.setConnected(true);
    wowee::game::GameHandlerTestAccess::addBattlemaster(s.handler(), 2, 3);
    const auto list = [&](std::initializer_list<uint32_t> instances) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_BATTLEFIELD_LIST));
        p.writeUInt64(0xF130004DC8001132ull);
        p.writeUInt8(0);
        p.writeUInt32(2);
        p.writeUInt8(0); p.writeUInt8(0);
        p.writeUInt8(0);
        p.writeUInt32(0); p.writeUInt32(0); p.writeUInt32(0);
        p.writeUInt8(0);
        p.writeUInt32(static_cast<uint32_t>(instances.size()));
        for (uint32_t id : instances) p.writeUInt32(id);
        s.receive(p);
    };
    list({11, 12, 13});
    REQUIRE(ui.is("GetNumBattlefields() == 3"));
    CHECK(ui.is("GetSelectedBattlefield() == 0"));
    ui.run("SetSelectedBattlefield(2)");
    CHECK(ui.is("GetSelectedBattlefield() == 2"));
    list({12, 13});
    CHECK(ui.is("GetSelectedBattlefield() == 1"));   // instance 12 moved up
    list({13});
    CHECK(ui.is("GetSelectedBattlefield() == 0"));   // gone
    ui.run("SetSelectedBattlefield(5)");
    CHECK(ui.is("GetSelectedBattlefield() == 0"));
    CHECK(ui.is("not pcall(SetSelectedBattlefield)"));
    // A world load clears the selection with the score: a list holding the
    // instance again does not bring the highlight back.
    list({11, 12, 13});
    ui.run("SetSelectedBattlefield(3)");
    REQUIRE(ui.is("GetSelectedBattlefield() == 3"));
    s.handler().setWorldEntryCallback([](uint32_t, float, float, float, bool) {});
    wowee::network::Packet world(wowee::game::wireOpcode(Opcode::SMSG_NEW_WORLD));
    world.writeUInt32(1);
    for (const float v : {-1431.29f, -68.57f, 156.87f, 0.4f}) world.writeFloat(v);
    s.receive(world);
    s.handler().setWorldEntryCallback({});
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80}});
    CHECK(ui.is("GetSelectedBattlefield() == 0"));
    list({11, 12, 13});
    CHECK(ui.is("GetSelectedBattlefield() == 0"));
}

// GetLFGCompletionReward answers nothing before a reward and hands the toast
// the base and per-stranger money and experience and the strangers that
// SMSG_LFG_PLAYER_REWARD carried.
TEST_CASE("the dungeon reward carries the strangers' share", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80}});
    Interface ui(s);
    s.setConnected(true);
    CHECK(ui.is("select('#', GetLFGCompletionReward()) == 0"));
    const auto reward = [&](uint32_t dungeon) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_LFG_PLAYER_REWARD));
        p.writeUInt32((6u << 24) | 262u);      // the random slot, type in the high byte
        p.writeUInt32((1u << 24) | dungeon);   // the dungeon done
        p.writeUInt8(1);
        for (uint32_t v : {2u, 1000u, 500u, 30u, 20u}) p.writeUInt32(v);  // strangers, money, xp, per stranger
        p.writeUInt8(0);
        s.receive(p);
    };
    // A dungeon with no LFGDungeons row: nothing, as before a reward.
    reward(205);
    CHECK(ui.is("select('#', GetLFGCompletionReward()) == 0"));
    wowee::game::GameHandlerTestAccess::addLfgDungeon(s.handler(), 205, "Utgarde Keep", 1, "UtgardeKeep");
    reward(205);
    REQUIRE(ui.is("select('#', GetLFGCompletionReward()) == 9"));
    CHECK(ui.is("select(1, GetLFGCompletionReward()) == 'Utgarde Keep'"));
    CHECK(ui.is("select(2, GetLFGCompletionReward()) == 1"));
    CHECK(ui.is("select(3, GetLFGCompletionReward()) == 'UtgardeKeep'"));
    CHECK(ui.is("select(4, GetLFGCompletionReward()) == 1000"));
    CHECK(ui.is("select(5, GetLFGCompletionReward()) == 30"));
    CHECK(ui.is("select(6, GetLFGCompletionReward()) == 500"));
    CHECK(ui.is("select(7, GetLFGCompletionReward()) == 20"));
    CHECK(ui.is("select(8, GetLFGCompletionReward()) == 2"));
    CHECK(ui.is("select(9, GetLFGCompletionReward()) == 0"));
    // Past the reward list: nothing at all.
    CHECK(ui.is("select('#', GetLFGCompletionRewardItem(1)) == 0"));
    // T607: the group size is MapDifficulty.dbc's for the row's map and
    // difficulty; with no such row, nil - not a size made up from the type.
    CHECK(ui.is("select('#', GetLFGDungeonInfo(205)) == 14"));
    CHECK(ui.is("(select(12, GetLFGDungeonInfo(205))) == nil"));
}

// The random dungeons' rewards from SMSG_LFG_PLAYER_INFO (case 0x36f of
// Money, xp, var money, var xp) as GetLFGDungeonRewards answers
// them (nothing without an LFGDungeons row; record keyed id |
// row type << 24) and GetLFGDungeonRewardInfo / Link (the client only for a
// type 6 or flag 4 row, the client keyed id | 0x6000000; nothing for an
// index without an item).
TEST_CASE("the random dungeon rewards keep their variable parts", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80}});
    Interface ui(s);
    s.setConnected(true);
    wowee::game::GameHandlerTestAccess::addLfgDungeon(s.handler(), 262, "Random Lich King Heroic", 6, "Random");
    wowee::game::GameHandlerTestAccess::addLfgDungeon(s.handler(), 205, "Utgarde Keep", 1, "UtgardeKeep");
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_LFG_PLAYER_INFO));
    p.writeUInt8(1);
    p.writeUInt32((6u << 24) | 262u);
    p.writeUInt8(1);                                                    // done today
    for (uint32_t v : {1000u, 500u, 30u, 20u}) p.writeUInt32(v);        // money, xp, var money, var xp
    p.writeUInt8(1);
    for (uint32_t v : {12345u, 0u, 2u}) p.writeUInt32(v);               // item, display, count
    p.writeUInt32(0);                                                   // no locks
    s.receive(p);

    // No LFGDungeons row: nothing at all.
    CHECK(ui.is("select('#', GetLFGDungeonRewards(999)) == 0"));
    REQUIRE(ui.is("select('#', GetLFGDungeonRewards(262)) == 6"));
    CHECK(ui.is("select(1, GetLFGDungeonRewards(262)) == true"));
    CHECK(ui.is("select(2, GetLFGDungeonRewards(262)) == 1000"));
    CHECK(ui.is("select(3, GetLFGDungeonRewards(262)) == 30"));
    CHECK(ui.is("select(4, GetLFGDungeonRewards(262)) == 500"));
    CHECK(ui.is("select(5, GetLFGDungeonRewards(262)) == 20"));
    CHECK(ui.is("select(6, GetLFGDungeonRewards(262)) == 1"));
    // A row without a record: false and noughts.
    REQUIRE(ui.is("select('#', GetLFGDungeonRewards(205)) == 6"));
    CHECK(ui.is("select(1, GetLFGDungeonRewards(205)) == false"));
    CHECK(ui.is("select(6, GetLFGDungeonRewards(205)) == 0"));

    REQUIRE(ui.is("select('#', GetLFGDungeonRewardInfo(262, 1)) == 3"));
    CHECK(ui.is("select(3, GetLFGDungeonRewardInfo(262, 1)) == 2"));
    CHECK(ui.is("select('#', GetLFGDungeonRewardInfo(262, 2)) == 0"));
    CHECK(ui.is("select('#', GetLFGDungeonRewardInfo(205, 1)) == 0"));
    CHECK(ui.is("select('#', GetLFGDungeonRewardInfo(999, 1)) == 0"));
    CHECK(ui.is("select('#', GetLFGDungeonRewardLink(262, 2)) == 0"));
    CHECK(ui.is("select('#', GetLFGDungeonRewardLink(205, 1)) == 0"));
}

// T463: the giver's quest list is a quest page: CloseQuest lets it go with
// QUEST_FINISHED, once.
TEST_CASE("CloseQuest closes a giver's quest list (T463)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("finished = 0 local f = CreateFrame('Frame') f:RegisterEvent('QUEST_FINISHED') "
           "f:SetScript('OnEvent', function() finished = finished + 1 end)");
    wowee::network::Packet l(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_QUEST_LIST));
    l.writeUInt64(0xF130000D3E000918ull);
    l.writeString("Hallo");
    l.writeUInt32(0);
    l.writeUInt32(0);
    l.writeUInt8(1);
    l.writeUInt32(812);
    l.writeUInt32(2);
    l.writeUInt32(10);
    l.writeUInt32(0);
    l.writeUInt8(0);
    l.writeString("Quest");
    s.receive(l);
    REQUIRE(s.handler().getQuestHandler()->isQuestGreetingOpen());
    ui.run("CloseQuest()");
    CHECK_FALSE(s.handler().getQuestHandler()->isQuestGreetingOpen());
    CHECK(ui.is("finished == 1"));
    ui.run("CloseQuest()");
    CHECK(ui.is("finished == 1"));
}

// T388: the login's roster arrives before this client's interface is built;
// once it is, the roster's events are raised for it.
TEST_CASE("an interface built after the roster hears the group (T388)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::network::Packet g(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    g.writeUInt8(2);
    for (int i = 0; i < 3; ++i) g.writeUInt8(0);
    g.writeUInt64(0x1234);
    g.writeUInt32(1);
    g.writeUInt32(1);
    g.writeString("Achiles");
    g.writeUInt64(0x1001);
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt64(Session::kPlayerGuid);
    for (int i = 0; i < 12; ++i) g.writeUInt8(0);
    s.receive(g);
    ui.run("groupEvents = {} local f = CreateFrame('Frame') "
           "for _, e in ipairs({'PARTY_MEMBERS_CHANGED', 'RAID_ROSTER_UPDATE', 'PARTY_LEADER_CHANGED'}) do f:RegisterEvent(e) end "
           "f:SetScript('OnEvent', function(self, e) groupEvents[e] = (groupEvents[e] or 0) + 1 end)");
    s.handler().setInterfaceLoaded(true);
    s.handler().raiseQueuedAddonEvents();   // the frame's end
    CHECK(ui.is("groupEvents.PARTY_MEMBERS_CHANGED == 1 and groupEvents.RAID_ROSTER_UPDATE == 1"));
    CHECK(ui.is("groupEvents.PARTY_LEADER_CHANGED == 1"));
    // T386: a member in sight answers its own level, whatever the roster's
    // stats say.
    s.receive(UpdateObject().create(0x1001, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_FIELD_LEVEL, 80}}));
    ui.run("achilesLevel = nil for i = 1, GetNumRaidMembers() do local n, _, _, l = GetRaidRosterInfo(i) "
           "if n == 'Achiles' then achilesLevel = l end end");
    CHECK(ui.is("achilesLevel == 80"));
}

// T389: UnitXPMax is the player's field as it is, 0 at the cap, and 0 for any
// other unit.
TEST_CASE("UnitXPMax is 0 at the cap and for others", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("UnitXPMax('player') == 0"));
    CHECK(ui.is("UnitXPMax('target') == 0"));
}

namespace {
// SMSG_BATTLEFIELD_STATUS for WotLK: the slot, its eight-byte record, the
// levels, instance, rated byte, status and the status' own tail.
wowee::network::Packet bgStatus(uint32_t slot, uint64_t record, uint32_t status, uint32_t map) {
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_BATTLEFIELD_STATUS));
    p.writeUInt32(slot);
    p.writeUInt64(record);
    p.writeUInt8(10); p.writeUInt8(19); p.writeUInt32(1); p.writeUInt8(0);
    p.writeUInt32(status);
    if (status == 2) { p.writeUInt32(map); p.writeUInt64(0); p.writeUInt32(80000); }
    if (status == 3) { p.writeUInt32(map); p.writeUInt64(0); p.writeUInt32(0); p.writeUInt32(1000); p.writeUInt8(0); }
    return p;
}
// Warsong Gulch: arena type 0, arena byte 0, type 2, 0x1F90.
constexpr uint64_t kWarsongRecord = (0x1F90ull << 48) | (2ull << 16);

uint64_t firstQword(wowee::network::Packet p) {
    p.setReadPos(0);
    return p.readUInt64();
}
}  // namespace

// Event review 19d/19e (FIXER EQ): a running battle's status shows both sides
// on the scoreboard again and says UPDATE_BATTLEFIELD_SCORE before
// UPDATE_BATTLEFIELD_STATUS; a queued status says the status only.
TEST_CASE("a running battle's status resets the score filter first", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("SetBattlefieldScoreFaction(1)");
    REQUIRE(s.handler().battlefieldScoreFactionRef() == 1);
    ui.run("seq = '' f = CreateFrame('Frame') f:RegisterEvent('UPDATE_BATTLEFIELD_SCORE') "
           "f:RegisterEvent('UPDATE_BATTLEFIELD_STATUS') "
           "f:SetScript('OnEvent', function(self, e) seq = seq .. (e == 'UPDATE_BATTLEFIELD_SCORE' and 'S' or 'U') end)");
    auto queued = bgStatus(0, kWarsongRecord, 1, 0);
    queued.writeUInt32(61234); queued.writeUInt32(1500);
    s.receive(queued);
    CHECK(ui.is("seq == 'U'"));
    CHECK(s.handler().battlefieldScoreFactionRef() == 1);
    s.receive(bgStatus(0, kWarsongRecord, 3, 489));
    CHECK(ui.is("seq == 'USU'"));
    CHECK(s.handler().battlefieldScoreFactionRef() == -1);
}

// T392: LeaveBattlefield the client writes the running slot's record as one
// uint64 (eight zeros without a battle); the opcode alone was dropped by the
// realm.
TEST_CASE("LeaveBattlefield carries the running slot's record", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("LeaveBattlefield()");
    REQUIRE(s.sent().of(Opcode::CMSG_LEAVE_BATTLEFIELD).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_LEAVE_BATTLEFIELD)[0].getSize() == 8);
    CHECK(firstQword(s.sent().of(Opcode::CMSG_LEAVE_BATTLEFIELD)[0]) == 0);
    s.receive(bgStatus(0, kWarsongRecord, 3, 489));
    ui.run("LeaveBattlefield()");
    REQUIRE(s.sent().of(Opcode::CMSG_LEAVE_BATTLEFIELD).size() == 2);
    CHECK(s.sent().of(Opcode::CMSG_LEAVE_BATTLEFIELD)[1].getSize() == 8);
    CHECK(firstQword(s.sent().of(Opcode::CMSG_LEAVE_BATTLEFIELD)[1]) == kWarsongRecord);
}

// T393: AcceptBattlefieldPort reads its answer, so StaticPopup's
// AcceptBattlefieldPort(data, 0) declines.
TEST_CASE("AcceptBattlefieldPort(i, 0) declines", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const auto answer = [&](size_t i) -> int {
        auto p = s.sent().of(Opcode::CMSG_BATTLEFIELD_PORT)[i];
        REQUIRE(p.getSize() == 9);
        CHECK(firstQword(p) == kWarsongRecord);
        return p.getData()[8];
    };
    s.receive(bgStatus(0, kWarsongRecord, 2, 489));
    ui.run("AcceptBattlefieldPort(1, 0)");
    REQUIRE(s.sent().of(Opcode::CMSG_BATTLEFIELD_PORT).size() == 1);
    CHECK(answer(0) == 0);
    s.receive(bgStatus(0, kWarsongRecord, 2, 489));
    ui.run("AcceptBattlefieldPort(1, 'false')");
    REQUIRE(s.sent().of(Opcode::CMSG_BATTLEFIELD_PORT).size() == 2);
    CHECK(answer(1) == 0);
    s.receive(bgStatus(0, kWarsongRecord, 2, 489));
    ui.run("portAnswer = AcceptBattlefieldPort(1, 1)");
    REQUIRE(s.sent().of(Opcode::CMSG_BATTLEFIELD_PORT).size() == 3);
    CHECK(answer(2) == 1);
    CHECK(ui.is("portAnswer == 1"));
    // Only two slots: a third answers nil and sends nothing.
    ui.run("portAnswer = AcceptBattlefieldPort(3, 1)");
    CHECK(ui.is("portAnswer == nil"));
    CHECK(s.sent().of(Opcode::CMSG_BATTLEFIELD_PORT).size() == 3);
}

// T390: RequestBattlefieldScoreData asks at most once in 5 s; the scoreboard
// calls it each frame. Not gated on a battle; after the first request a log with
// a winner, or an arena's running status, stops it.
TEST_CASE("RequestBattlefieldScoreData asks once in 5 s, until a winner or in an arena",
          "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto& gh = s.handler();
    // Outside any battle: the first call sends, then once in 5 s.
    ui.run("for i = 1, 3 do RequestBattlefieldScoreData() end");
    CHECK(s.sent().of(Opcode::MSG_PVP_LOG_DATA).size() == 1);
    wowee::core::advanceTestClock(4.9);
    ui.run("RequestBattlefieldScoreData()");
    CHECK(s.sent().of(Opcode::MSG_PVP_LOG_DATA).size() == 1);
    wowee::core::advanceTestClock(0.2);
    ui.run("RequestBattlefieldScoreData() RequestBattlefieldScoreData()");
    CHECK(s.sent().of(Opcode::MSG_PVP_LOG_DATA).size() == 2);
    // A battleground's log with a winner: no more requests, however long.
    wowee::network::Packet log(wowee::game::wireOpcode(Opcode::MSG_PVP_LOG_DATA));
    log.writeUInt8(0);    // a battleground
    log.writeUInt8(1);    // ended
    log.writeUInt8(1);    // winner
    log.writeUInt32(0);   // no rows
    s.receive(log);
    wowee::core::advanceTestClock(6.0);
    ui.run("RequestBattlefieldScoreData()");
    CHECK(s.sent().of(Opcode::MSG_PVP_LOG_DATA).size() == 2);
    // The world entry's reset lets the next one go at once.
    gh.clearBattlefieldScore();
    ui.run("RequestBattlefieldScoreData()");
    CHECK(s.sent().of(Opcode::MSG_PVP_LOG_DATA).size() == 3);
    // A running arena (Nagrand Arena, InstanceType 4): no repeat.
    gh.mapInstanceTypeCacheRef()[559] = 4;
    s.receive(bgStatus(0, kWarsongRecord, 3, 559));
    wowee::core::advanceTestClock(6.0);
    ui.run("RequestBattlefieldScoreData()");
    CHECK(s.sent().of(Opcode::MSG_PVP_LOG_DATA).size() == 3);
    // A battleground's running status repeats every 5 s.
    gh.mapInstanceTypeCacheRef()[489] = 3;
    s.receive(bgStatus(0, kWarsongRecord, 3, 489));
    ui.run("RequestBattlefieldScoreData()");
    CHECK(s.sent().of(Opcode::MSG_PVP_LOG_DATA).size() == 4);
}

// PetAbandon sends CMSG_PET_ABANDON with the pet bar's guid, 0 without a pet -
// no pet test.
TEST_CASE("PetAbandon sends with no pet as well", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("PetAbandon()");
    const auto sent = s.sent().of(Opcode::CMSG_PET_ABANDON);
    REQUIRE(sent.size() == 1);
    CHECK(firstQword(sent[0]) == 0);
}

// T510: ConfirmSummon answers the stored summoner with nothing pending, but
// never in combat, stunned, confused, fleeing or dead.
TEST_CASE("ConfirmSummon gates on the player, not on a pending summon (T510)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("ConfirmSummon()");
    REQUIRE(s.sent().of(Opcode::CMSG_SUMMON_RESPONSE).size() == 1);
    for (uint32_t flag : {0x80000u, 0x40000u, 0x400000u, 0x800000u}) {
        s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_FLAGS, flag}}));
        ui.run("ConfirmSummon()");
        CHECK(s.sent().of(Opcode::CMSG_SUMMON_RESPONSE).size() == 1);
    }
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_FLAGS, 0u}}));
    ui.run("CancelSummon() ConfirmSummon()");
    CHECK(s.sent().of(Opcode::CMSG_SUMMON_RESPONSE).size() == 3);
}

// T511, T512: ConfirmAcceptQuest and RespondInstanceLock send with nothing
// pending.
TEST_CASE("ConfirmAcceptQuest and RespondInstanceLock send unasked (T511, T512)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("ConfirmAcceptQuest()");
    const auto confirm = s.sent().of(Opcode::CMSG_QUEST_CONFIRM_ACCEPT);
    REQUIRE(confirm.size() == 1);
    auto first = confirm[0];
    first.setReadPos(0);
    CHECK(first.readUInt32() == 0);   // the id before any share
    ui.run("RespondInstanceLock(1) RespondInstanceLock(0)");
    CHECK(s.sent().of(Opcode::CMSG_INSTANCE_LOCK_RESPONSE).size() == 2);
}

// ChannelSilenceVoice / ChannelUnSilenceVoice: a channel named Party, Raid or
// Battleground (any case) silences the group member through SilenceMember's
// body; no channel does nothing.
TEST_CASE("the group's voice channel silences through the group", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    p.writeUInt8(0);   // a party
    for (int i = 0; i < 3; ++i) p.writeUInt8(0);
    p.writeUInt64(0x1234);
    p.writeUInt32(1);
    p.writeUInt32(1);
    p.writeString("Nahbert");
    p.writeUInt64(0x1001);
    for (int i = 0; i < 4; ++i) p.writeUInt8(i == 0 ? 1 : 0);
    p.writeUInt64(Session::kPlayerGuid);   // the player leads
    for (int i = 0; i < 12; ++i) p.writeUInt8(0);
    s.receive(p);
    REQUIRE(s.handler().isInGroup());
    ui.run("ChannelUnSilenceVoice('Party', 'Nahbert')");
    CHECK(s.sent().of(Opcode::CMSG_PARTY_UNSILENCE).size() == 1);
    ui.run("ChannelSilenceVoice('pArTy', 'nah')");   // a prefix, as the client takes it
    CHECK(s.sent().of(Opcode::CMSG_PARTY_SILENCE).size() == 1);
    ui.run("ChannelUnSilenceVoice('Raid', 'Niemand')");
    CHECK(s.sent().of(Opcode::CMSG_PARTY_UNSILENCE).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_CHANNEL_UNSILENCE_VOICE).empty());
    // No channel: nothing, not the usage line.
    CHECK(ui.is("pcall(ChannelUnSilenceVoice) == true"));
    CHECK(ui.is("pcall(ChannelSilenceVoice, '7', 'Nahbert') == true"));
    CHECK(s.sent().of(Opcode::CMSG_CHANNEL_SILENCE_VOICE).empty());
    ui.run("ChannelUnSilenceVoice('Handel', 'Nahbert')");
    CHECK(s.sent().of(Opcode::CMSG_CHANNEL_UNSILENCE_VOICE).size() == 1);
}

// unrev3 reviews (FIXER BW): GetStringHeight, the switch reader the client's
// code (low 32 bits), Animation SetScript / Alpha GetChange / Rotation
// SetOrigin, Font SetFontObject, Quit, ForceLogout, DetectWowMouse.
TEST_CASE("reviewed widget and system calls answer as the client (BW)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("bwF = CreateFrame('Frame', 'BwFrame', UIParent) bwS = bwF:CreateFontString()");
    CHECK(ui.is("bwS:GetStringHeight() == 0"));
    ui.run("bwB = CreateFrame('Button', nil, UIParent)");
    CHECK(ui.is("bwB:GetTextHeight() == 0"));   // no font string
    ui.run("bwSl = CreateFrame('Slider', nil, UIParent) bwEn = 0 "
           "bwSl:SetScript('OnEnable', function() bwEn = bwEn + 1 end) bwSl:Enable() bwSl:Enable()");
    CHECK(ui.is("bwEn == 2"));   // The client runs it every time
    ui.run("bwF:SetResizable(4294967296)");
    CHECK(ui.is("not bwF:IsResizable()"));
    ui.run("bwF:SetResizable(4294967297)");
    CHECK(ui.is("bwF:IsResizable()"));

    ui.run("bwG = bwF:CreateAnimationGroup() bwA = bwG:CreateAnimation('Alpha') bwR = bwG:CreateAnimation('Rotation')");
    CHECK(ui.is("not pcall(bwA.SetScript, bwA, 'OnPlay')"));
    CHECK(ui.is("pcall(bwA.SetScript, bwA, 'OnPlay', nil)"));
    CHECK(ui.is("bwA:HasScript('OnEvent') == 1 and pcall(bwG.SetScript, bwG, 'onevent', function() end)"));
    CHECK(ui.is("bwA:GetChange() == 0"));
    ui.run("bwA:SetChange(0.5)");
    CHECK(ui.is("math.abs(bwA:GetChange() - 127 / 255) < 1e-6"));
    ui.run("bwA:SetChange(3)");
    CHECK(ui.is("math.abs(bwA:GetChange() - 1) < 1e-6"));
    ui.run("bwR:SetOrigin('foo', '10', 20)");
    CHECK(ui.is("select(1, bwR:GetOrigin()) == 'CENTER'"));

    ui.run("bwFa = CreateFont('BwFontA') bwFb = CreateFont('BwFontB') bwFb:SetFontObject(bwFa)");
    CHECK(ui.is("not pcall(bwFb.SetFontObject, bwFb)"));
    CHECK(ui.is("bwFb:GetFontObject() == bwFa"));
    CHECK(ui.is("not pcall(bwFb.SetFontObject, bwFb, 'BwNoSuchFont') and bwFb:GetFontObject() == bwFa"));
    ui.run("bwFb:SetFontObject(nil)");
    CHECK(ui.is("bwFb:GetFontObject() == nil"));

    ui.run("bwMouse = 0 local f = CreateFrame('Frame') f:RegisterEvent('WOW_MOUSE_NOT_FOUND') "
           "f:SetScript('OnEvent', function() bwMouse = bwMouse + 1 end)");
    CHECK(ui.is("select('#', DetectWowMouse()) == 0 and bwMouse == 1"));

    ui.run("ForceLogout()");
    CHECK(s.sent().of(Opcode::CMSG_PLAYER_LOGOUT).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_LOGOUT_REQUEST).empty());
    s.handler().requestLogout(false);
    s.handler().requestLogout(true);   // a logout pending: nothing
    CHECK(s.sent().of(Opcode::CMSG_LOGOUT_REQUEST).size() == 1);
}

// BW's open items (FIXER BX): Button GetTextWidth, Rotation SetOrigin the
// client keeping x / (768 * sqrt(aspect^2 + 1)) for GetOrigin, implicit
// protection 0x20000 and SilenceMember('') = the target.
TEST_CASE("BW's open items answer as the client (BX)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);

    ui.run("bxB = CreateFrame('Button', nil, UIParent)");
    CHECK(ui.is("bxB:GetTextWidth() == 0"));
    ui.run("bxB:SetText('Hallo')");
    CHECK(ui.is("bxB:GetTextWidth() >= 1"));
    CHECK(ui.is("math.abs(bxB:GetTextWidth() - bxB:GetFontString():GetStringWidth()) < 1e-3"));
    ui.run("bxB:GetFontString():SetWidth(77)");
    CHECK(ui.is("math.abs(bxB:GetTextWidth() - 77) < 1e-3"));

    ui.run("bxG = bxB:CreateAnimationGroup() bxR = bxG:CreateAnimation('Rotation') bxR:SetOrigin('TOP', 100, -50)");
    CHECK(ui.is("select(1, bxR:GetOrigin()) == 'TOP'"));
    CHECK(ui.is("(function() local a = GetScreenWidth() / GetScreenHeight() "
                "local u = 768 * math.sqrt(a * a + 1) local _, x, y = bxR:GetOrigin() "
                "return math.abs(x - 100 / u) < 1e-6 and math.abs(y + 50 / u) < 1e-6 end)()"));

    ui.run("bxP = CreateFrame('Frame', nil, UIParent) bxC = CreateFrame('Button', nil, bxP) "
           "bxA = CreateFrame('Frame', nil, UIParent) bxO = CreateFrame('Frame', nil, UIParent) "
           "__WoweeSetProtected(bxC) bxC:SetPoint('TOP', bxA, 'BOTTOM')");
    CHECK(ui.is("select('#', bxC:IsProtected()) == 2 and bxC:IsProtected() == 1 and select(2, bxC:IsProtected()) == 1"));
    CHECK(ui.is("bxP:IsProtected() == 1 and select(2, bxP:IsProtected()) == nil"));   // its child
    CHECK(ui.is("bxA:IsProtected() == 1 and select(2, bxA:IsProtected()) == nil"));   // anchored to it
    CHECK(ui.is("bxO:IsProtected() == nil"));
    wowee::addons::taint::setCombatLockdown(true);
    CHECK(ui.is("bxA:CanChangeProtectedState() == nil and bxO:CanChangeProtectedState() == 1"));
    wowee::addons::taint::setCombatLockdown(false);
    ui.run("bxC:ClearAllPoints()");
    CHECK(ui.is("bxA:IsProtected() == nil"));

    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    p.writeUInt8(0);   // a party
    for (int i = 0; i < 3; ++i) p.writeUInt8(0);
    p.writeUInt64(0x1234);
    p.writeUInt32(1);
    p.writeUInt32(1);
    p.writeString("Nahbert");
    p.writeUInt64(0x1001);
    for (int i = 0; i < 4; ++i) p.writeUInt8(i == 0 ? 1 : 0);
    p.writeUInt64(Session::kPlayerGuid);   // the player leads
    for (int i = 0; i < 12; ++i) p.writeUInt8(0);
    s.receive(p);
    REQUIRE(s.handler().isInGroup());
    ui.run("SilenceMember('')");   // no target: ERR_TARGET_NOT_IN_GROUP_S
    CHECK(s.sent().of(Opcode::CMSG_PARTY_SILENCE).empty());
    s.handler().setTarget(0x1001);
    ui.run("SilenceMember('')");
    const auto sil = s.sent().of(Opcode::CMSG_PARTY_SILENCE);
    REQUIRE(sil.size() == 1);
    auto first = sil[0];
    first.setReadPos(0);
    CHECK(first.readUInt64() == 0x1001);
    s.handler().setTarget(0x7777);   // not in the party
    ui.run("SilenceMember('') UnSilenceMember('')");
    CHECK(s.sent().of(Opcode::CMSG_PARTY_SILENCE).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_PARTY_UNSILENCE).empty());
}

// SMSG handler review (FIXER BX): SMSG_EMOTE the client's handler (a unit, not
// asleep, not swimming), SMSG_QUERY_TIME_RESPONSE QUEST_LOG_UPDATE,
// SMSG_ACTION_BUTTONS the client's handler (mode 0 on an empty bar without unknown
// spells, mode 1 clears, mode 2 carries nothing).
TEST_CASE("SMSG handlers reviewed against the client (BX)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);

    std::vector<uint64_t> emoted;
    s.handler().setEmoteAnimCallback([&](uint64_t guid, uint32_t, bool) { emoted.push_back(guid); });
    const uint64_t kAwake = 0xF130000000000401ull, kAsleep = 0xF130000000000402ull;
    s.receive(UpdateObject().create(kAwake, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10}}, false));
    s.receive(UpdateObject().create(kAsleep, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_FIELD_BYTES_1, 3}}, false));
    // An explicit element type: uint64_t is unsigned long on Linux and the
    // literal unsigned long long, which GCC will not deduce one list from.
    for (uint64_t guid : std::initializer_list<uint64_t>{kAwake, kAsleep, 0xF130000000000403ull}) {
        wowee::network::Packet e(wowee::game::wireOpcode(Opcode::SMSG_EMOTE));
        e.writeUInt32(0);   // ONESHOT_NONE
        e.writeUInt64(guid);
        s.receive(e);
    }
    CHECK(emoted == std::vector<uint64_t>{kAwake});

    ui.run("bxQ = 0 local f = CreateFrame('Frame') f:RegisterEvent('QUEST_LOG_UPDATE') "
           "f:SetScript('OnEvent', function() bxQ = bxQ + 1 end)");
    wowee::network::Packet t(wowee::game::wireOpcode(Opcode::SMSG_QUERY_TIME_RESPONSE));
    t.writeUInt32(1700000000);
    t.writeUInt32(3600);
    s.receive(t);
    CHECK(ui.is("bxQ == 1"));

    const auto buttons = [&](uint8_t mode, const std::map<int, uint32_t>& slots) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ACTION_BUTTONS));
        p.writeUInt8(mode);
        if (mode != 2)
            for (int i = 0; i < 144; ++i) {
                const auto it = slots.find(i);
                p.writeUInt32(it == slots.end() ? 0 : it->second);
            }
        s.receive(p);
    };
    auto& gh = s.handler();
    gh.setActionBarSlot(9, wowee::game::ActionBarSlot::MACRO, 1);
    buttons(0, {{3, 0x40000001u}, {4, 133u}});   // a macro; a spell the player does not know
    CHECK(gh.getActionBar()[3].type == wowee::game::ActionBarSlot::MACRO);
    CHECK(gh.getActionBar()[4].isEmpty());
    CHECK(gh.getActionBar()[9].isEmpty());   // the bar starts empty
    CHECK(gh.getActionBar()[0].isEmpty());
    buttons(2, {});
    CHECK(gh.getActionBar()[3].type == wowee::game::ActionBarSlot::MACRO);
    buttons(1, {{5, 0x40000002u}});
    CHECK(gh.getActionBar()[3].isEmpty());   // empty in the new set: cleared
    CHECK(gh.getActionBar()[5].type == wowee::game::ActionBarSlot::MACRO);
}

// T518: a raid's SMSG_GROUP_LIST naming nobody else is a raid of one.
TEST_CASE("a raid list with no one else is a raid of one (T518)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    const auto list = [&](uint8_t type) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
        p.writeUInt8(type);
        for (int i = 0; i < 3; ++i) p.writeUInt8(0);
        p.writeUInt64(0x1234);
        p.writeUInt32(1);
        p.writeUInt32(0);        // nobody else
        p.writeUInt64(0x5555);   // a leader elsewhere
        s.receive(p);
    };
    // A raid made or left asks the quest givers again - and every list
    // empties the party slots first, which judges the player again and asks
    // too.
    const auto asked = [&] { return s.sent().of(Opcode::CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY).size(); };
    const size_t before = asked();
    list(0x03);   // a battleground raid, as Wintergrasp's
    CHECK(asked() == before + 2);
    CHECK(s.handler().isInGroup());
    CHECK(ui.is("GetNumRaidMembers() == 1"));
    CHECK(ui.is("UnitInRaid('player') ~= nil"));
    CHECK(ui.is("UnitIsUnit('raid1', 'player')"));
    CHECK(ui.is("GetNumPartyMembers() == 0"));
    list(0x00);   // a party naming nobody: no group
    CHECK(asked() == before + 4);
    CHECK_FALSE(s.handler().isInGroup());
    CHECK(ui.is("GetNumRaidMembers() == 0"));
    // V771 (b): SMSG_GROUP_DESTROYED before the empty list does not hide the
    // raid left - the count is the list's own.
    const auto listAgain = [&](uint8_t type) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
        p.writeUInt8(type);
        for (int i = 0; i < 3; ++i) p.writeUInt8(0);
        p.writeUInt64(0x1234);
        p.writeUInt32(2);        // a later copy of the group
        p.writeUInt32(0);
        p.writeUInt64(0x5555);
        s.receive(p);
    };
    listAgain(0x03);
    CHECK(asked() == before + 6);
    s.receive(wowee::network::Packet(wowee::game::wireOpcode(Opcode::SMSG_GROUP_DESTROYED)));
    CHECK(asked() == before + 7);   // its emptying
    listAgain(0x00);
    CHECK(asked() == before + 9);
}

// SMSG review (FIXER BX), second batch: SMSG_SET_FORCED_REACTIONS the client's
// code and SMSG_SET_FACTION_ATWAR, SMSG_UPDATE_INSTANCE_ENCOUNTER_UNIT the
// client's code (sorted list, said only on a change).
TEST_CASE("SMSG handlers reviewed against the client, second batch (BX)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("bxF, bxU, bxE = 0, 0, 0 local f = CreateFrame('Frame') f:RegisterEvent('UNIT_FACTION') "
           "f:RegisterEvent('UPDATE_FACTION') f:RegisterEvent('INSTANCE_ENCOUNTER_ENGAGE_UNIT') "
           "f:SetScript('OnEvent', function(_, e, u) if e == 'UNIT_FACTION' and u == 'player' then bxF = bxF + 1 "
           "elseif e == 'UPDATE_FACTION' then bxU = bxU + 1 elseif e == 'INSTANCE_ENCOUNTER_ENGAGE_UNIT' then bxE = bxE + 1 end end)");

    wowee::network::Packet fr(wowee::game::wireOpcode(Opcode::SMSG_SET_FORCED_REACTIONS));
    fr.writeUInt32(1);
    fr.writeUInt32(72);
    fr.writeUInt32(4);
    s.receive(fr);
    CHECK(ui.is("bxF == 1"));
    CHECK(s.sent().of(Opcode::CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY).size() == 1);

    wowee::network::Packet init(wowee::game::wireOpcode(Opcode::SMSG_INITIALIZE_FACTIONS));
    init.writeUInt32(4);
    for (int i = 0; i < 4; ++i) { init.writeUInt8(0x01); init.writeUInt32(0); }
    s.receive(init);
    ui.run("bxU, bxF = 0, 0");
    const auto atWar = [&](uint8_t flags) {
        wowee::network::Packet w(wowee::game::wireOpcode(Opcode::SMSG_SET_FACTION_ATWAR));
        w.writeUInt32(2);
        w.writeUInt8(flags);
        s.receive(w);
    };
    atWar(0x03);   // visible and at war
    CHECK(ui.is("bxU == 1 and bxF == 1"));
    CHECK((s.handler().initialFactionsRef()[2].flags & wowee::game::GameHandler::FACTION_FLAG_AT_WAR) != 0);
    atWar(0x01);   // the flags without at war: no longer at war
    CHECK((s.handler().initialFactionsRef()[2].flags & wowee::game::GameHandler::FACTION_FLAG_AT_WAR) == 0);
    CHECK(ui.is("bxU == 2"));

    const auto encounter = [&](uint32_t type, uint64_t guid, uint8_t priority) {
        wowee::network::Packet e(wowee::game::wireOpcode(Opcode::SMSG_UPDATE_INSTANCE_ENCOUNTER_UNIT));
        e.writeUInt32(type);
        if (type <= 2) {
            e.writePackedGuid(guid);
            e.writeUInt8(priority);
        }
        s.receive(e);
    };
    auto& gh = s.handler();
    encounter(0, 0xF130000000000A01ull, 2);
    encounter(0, 0xF130000000000A02ull, 1);
    CHECK(ui.is("bxE == 2"));
    CHECK(gh.getEncounterUnitGuid(0) == 0xF130000000000A02ull);   // the lower priority first
    CHECK(gh.getEncounterUnitGuid(1) == 0xF130000000000A01ull);
    encounter(0, 0xF130000000000A02ull, 0);   // already listed: nothing
    encounter(1, 0xF130000000000A03ull, 0);   // never listed: nothing
    CHECK(ui.is("bxE == 2"));
    encounter(1, 0xF130000000000A02ull, 0);
    CHECK(gh.getEncounterUnitGuid(0) == 0xF130000000000A01ull);
    CHECK(gh.getEncounterUnitGuid(1) == 0);
    encounter(7, 0, 0);
    CHECK(ui.is("bxE == 4"));
}

// SMSG_ALL_ACHIEVEMENT_DATA: the lists, then CRITERIA_UPDATE and
// RECEIVED_ACHIEVEMENT_LIST, bare, in that order.
TEST_CASE("the achievement list ends with CRITERIA_UPDATE then RECEIVED_ACHIEVEMENT_LIST", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("bxSeen = {} local f = CreateFrame('Frame') f:RegisterEvent('CRITERIA_UPDATE') "
           "f:RegisterEvent('RECEIVED_ACHIEVEMENT_LIST') "
           "f:SetScript('OnEvent', function(_, e, a) bxSeen[#bxSeen + 1] = e .. (a and '+' or '') end)");
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ALL_ACHIEVEMENT_DATA));
    p.writeUInt32(0xFFFFFFFFu);
    p.writeUInt32(0xFFFFFFFFu);
    s.receive(p);
    CHECK(ui.is("#bxSeen == 2 and bxSeen[1] == 'CRITERIA_UPDATE' and bxSeen[2] == 'RECEIVED_ACHIEVEMENT_LIST'"));
}

// T511 follow-up: neither AcceptQuest nor ConfirmAcceptQuest watches the quest;
// FrameXML's QuestLogFrame does on QUEST_ACCEPTED (AddQuestWatch(arg1) with
// AUTO_QUEST_WATCH "1") - once.
TEST_CASE("an accepted quest is watched by the interface alone, once (T511)", "[replay][interface]") {
    constexpr uint64_t kGiver = 0xF130000BEC00150Eull;
    constexpr uint32_t kQuest = 861, kShared = 4321;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 9}});
    Interface ui(s);
    s.setConnected(true);
    // QuestLogFrame_OnEvent's QUEST_ACCEPTED branch.
    ui.run("accepted = 0 local f = CreateFrame('Frame') f:RegisterEvent('QUEST_ACCEPTED') "
           "f:SetScript('OnEvent', function(self, e, index) accepted = accepted + 1 "
           "if GetNumQuestWatches() < 25 then AddQuestWatch(index) end end)");
    const auto known = [&](uint32_t questId, const char* title) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_QUEST_QUERY_RESPONSE));
        for (int i = 0; i < 65; ++i) p.writeUInt32(i == 0 ? questId : i == 1 ? 2u : i == 2 ? 9u : 0u);
        for (const char* text : {title, "Objectives.", "Details.", "", ""}) p.writeString(text);
        for (int i = 0; i < 16 + 12; ++i) p.writeUInt32(0);
        for (int i = 0; i < 4; ++i) p.writeString("");
        s.receive(p);
    };
    known(kQuest, "The Hunter's Way");
    known(kShared, "Geleitschutz");
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 0u}}));

    wowee::network::Packet details(wowee::game::wireOpcode(Opcode::SMSG_QUESTGIVER_QUEST_DETAILS));
    details.writeUInt64(kGiver);
    details.writeUInt64(0);
    details.writeUInt32(kQuest);
    details.writeString("The Hunter's Way");
    details.writeString("Details.");
    details.writeString("Objectives.");
    details.writeUInt8(0);
    for (int i = 0; i < 2; ++i) details.writeUInt32(0);
    details.writeUInt8(0);
    for (int i = 0; i < 40; ++i) details.writeUInt32(0);
    s.receive(details);
    s.handler().acceptQuest();
    REQUIRE(s.sent().of(Opcode::CMSG_QUESTGIVER_ACCEPT_QUEST).size() == 1);
    CHECK_FALSE(s.handler().isQuestTracked(kQuest));
    CHECK(ui.is("GetNumQuestWatches() == 0"));
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, kQuest}}));
    CHECK(ui.is("accepted == 1"));
    CHECK(s.handler().isQuestTracked(kQuest));
    CHECK(ui.is("GetNumQuestWatches() == 1"));

    // A shared quest: the confirm sends and watches nothing.
    wowee::network::Packet share(wowee::game::wireOpcode(Opcode::SMSG_QUEST_CONFIRM_ACCEPT));
    share.writeUInt32(kShared);
    share.writeString("Geleitschutz");
    share.writeUInt64(0x777);
    s.receive(share);
    ui.run("ConfirmAcceptQuest()");
    REQUIRE(s.sent().of(Opcode::CMSG_QUEST_CONFIRM_ACCEPT).size() == 1);
    CHECK_FALSE(s.handler().isQuestTracked(kShared));
    CHECK(ui.is("GetNumQuestWatches() == 1"));
}

// T513: PartyLFGStartBackfill: no role -> the error; in a dungeon-finder party
// of 1-3 others with an entry the record becomes that entry and CMSG_LFG_JOIN
// goes, answered true.
TEST_CASE("PartyLFGStartBackfill re-joins the party's dungeon (T513)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::game::Character self;
    self.guid = Session::kPlayerGuid;
    self.characterClass = wowee::game::Class::WARRIOR;
    s.handler().charactersRef().push_back(self);
    s.handler().setActiveCharacterGuid(self.guid);
    ui.run("SetLFGRoles(false, false, false, false)");
    CHECK(ui.is("PartyLFGStartBackfill() == nil"));
    CHECK(s.sent().of(Opcode::CMSG_LFG_JOIN).empty());
    ui.run("SetLFGRoles(false, false, false, true)");
    // No dungeon-finder party: nothing.
    CHECK(ui.is("PartyLFGStartBackfill() == nil"));
    CHECK(s.sent().of(Opcode::CMSG_LFG_JOIN).empty());
    constexpr uint32_t kEntry = (1u << 24) | 43u;
    wowee::network::Packet g(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    g.writeUInt8(0x08);   // a party with the finder's fields
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt8(0x08);   // own roles: damage
    g.writeUInt8(0);      // finder state
    g.writeUInt32(kEntry);
    g.writeUInt64(0x1234);
    g.writeUInt32(1);
    g.writeUInt32(1);
    g.writeString("Achiles");
    g.writeUInt64(0x1001);
    g.writeUInt8(1);
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt8(0x02);
    g.writeUInt64(Session::kPlayerGuid);
    for (int i = 0; i < 12; ++i) g.writeUInt8(0);
    s.receive(g);
    REQUIRE(s.handler().getPartyData().lfgDungeonEntry == kEntry);
    CHECK(ui.is("PartyLFGStartBackfill() == true"));
    const auto joins = s.sent().of(Opcode::CMSG_LFG_JOIN);
    REQUIRE(joins.size() == 1);
    auto join = joins[0];
    join.setReadPos(0);
    join.readUInt32();   // roles
    join.readUInt8(); join.readUInt8();
    REQUIRE(join.readUInt8() == 1);   // one slot
    CHECK(join.readUInt32() == kEntry);
}

// T391: the scoreboard's columns are WorldStateUI.dbc's: the first unbroken run
// of type-2 rows of the battle's map or -1, with their text, icon and tooltip.
TEST_CASE("battleground stat columns come from WorldStateUI", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const auto row = [](uint32_t id, int32_t map, uint32_t type, const char* text, const char* icon,
                        const char* tip) {
        wowee::game::world_state_ui::Row r;
        r.id = id; r.mapId = map; r.type = type; r.text = text; r.icon = icon; r.tooltip = tip;
        return r;
    };
    s.handler().setWorldStateUiRows({row(1, 489, 1, "x", "", ""),
                                     row(42, 489, 2, "Eroberte Flaggen", "IconCap", "TipCap"),
                                     row(44, 489, 2, "Zurueckgebrachte Flaggen", "IconRet", "TipRet"),
                                     row(50, 489, 1, "y", "", ""), row(51, 489, 2, "z", "", ""),
                                     row(60, 30, 2, "Alterac", "", "")});
    CHECK(ui.is("GetNumBattlefieldStats() == 0"));
    CHECK(ui.is("select('#', GetBattlefieldStatInfo(1)) == 3 and GetBattlefieldStatInfo(1) == nil"));
    s.receive(bgStatus(0, kWarsongRecord, 3, 489));
    CHECK(ui.is("GetNumBattlefieldStats() == 2"));
    CHECK(ui.is("select(1, GetBattlefieldStatInfo(1)) == 'Eroberte Flaggen' and "
                "select(2, GetBattlefieldStatInfo(1)) == 'IconCap' and "
                "select(3, GetBattlefieldStatInfo(1)) == 'TipCap'"));
    CHECK(ui.is("GetBattlefieldStatInfo(2) == 'Zurueckgebrachte Flaggen'"));
    CHECK(ui.is("GetBattlefieldStatInfo(3) == nil"));
}

// T394: flag arguments read as the client reads a switch: 0 and 'false' are
// off, and each setter's own default for none.
TEST_CASE("flag setters read 0 as off", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("eb = CreateFrame('EditBox') sm = CreateFrame('ScrollingMessageFrame') bt = CreateFrame('Button')");
    ui.run("eb:SetMultiLine(1) eb:SetMultiLine(0) eb:SetNumeric(1) eb:SetNumeric('false') "
           "eb:SetPassword(1) eb:SetPassword(0) eb:SetAutoFocus(0) eb:SetAltArrowKeyMode(0) "
           "eb:SetCountInvisibleLetters(0) sm:SetFading(0) sm:SetHyperlinksEnabled(0)");
    CHECK(ui.is("not eb:IsMultiLine() and not eb:IsNumeric() and not eb:IsPassword() and not eb:IsAutoFocus()"));
    CHECK(ui.is("not eb:GetAltArrowKeyMode() and not eb:GetCountInvisibleLetters()"));
    CHECK(ui.is("not sm:GetFading() and not sm:GetHyperlinksEnabled()"));
    // No argument: on for these...
    ui.run("eb:SetMultiLine() eb:SetNumeric() sm:SetFading()");
    CHECK(ui.is("eb:IsMultiLine() and eb:IsNumeric() and sm:GetFading()"));
    // ... off for SetMotionScriptsWhileDisabled.
    ui.run("bt:SetMotionScriptsWhileDisabled(1) bt:SetMotionScriptsWhileDisabled(0)");
    CHECK(ui.is("not bt:GetMotionScriptsWhileDisabled()"));
    ui.run("bt:SetMotionScriptsWhileDisabled(1) bt:SetMotionScriptsWhileDisabled()");
    CHECK(ui.is("not bt:GetMotionScriptsWhileDisabled()"));
}

// UnitIsAFK: the active player answers 1 while it has marked itself away,
// before the realm's PLAYER_FLAGS bit comes back.
TEST_CASE("UnitIsAFK answers the player's own away mark", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("UnitIsAFK('player') == nil and UnitIsDND('player') == nil"));
    s.handler().afkStatusRef() = true;
    CHECK(ui.is("UnitIsAFK('player') == 1"));
    CHECK(ui.is("UnitIsDND('player') == nil"));
    s.handler().afkStatusRef() = false;
}

// Entering the world takes away and busy anew from the player's own
// flags - an away mark kept from before a logout is gone when the
// new create block has no PLAYER_FLAGS at all (a zero field is left out), and
// one the realm still has is kept.
TEST_CASE("away and busy are taken from the player's own flags on entering the world",
          "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.handler().afkStatusRef() = true;
    s.handler().dndStatusRef() = true;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    CHECK_FALSE(s.handler().isAfk());
    CHECK_FALSE(s.handler().isDnd());
    CHECK(ui.is("UnitIsAFK('player') == nil and UnitIsDND('player') == nil"));
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::PLAYER_FLAGS, 0x2}});
    CHECK(s.handler().isAfk());
    CHECK_FALSE(s.handler().isDnd());
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::PLAYER_FLAGS, 0x4}});
    CHECK_FALSE(s.handler().isAfk());
    CHECK(s.handler().isDnd());
}

// SpellStopCasting: a charmed player stops nothing and answers nil (the first
// test, UNIT_FIELD_CHARMEDBY); free again, the cast is stopped.
TEST_CASE("SpellStopCasting stops nothing while charmed", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_CHARMEDBY, 0x77}});
    s.setConnected(true);
    Interface ui(s);
    wowee::network::Packet start(wowee::game::wireOpcode(Opcode::SMSG_SPELL_START));
    start.writePackedGuid(Session::kPlayerGuid);
    start.writePackedGuid(Session::kPlayerGuid);
    start.writeUInt8(1);
    start.writeUInt32(133);
    start.writeUInt32(0);
    start.writeUInt32(3000);
    start.writeUInt32(0);
    s.receive(start);
    REQUIRE(s.handler().getSpellHandler()->hasOwnCast());
    CHECK(ui.is("SpellStopCasting() == nil"));
    CHECK(s.sent().of(Opcode::CMSG_CANCEL_CAST).empty());
    CHECK(s.handler().getSpellHandler()->hasOwnCast());
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_CHARMEDBY, 0}}));
    CHECK(ui.is("SpellStopCasting() == 1"));
    CHECK_FALSE(s.handler().getSpellHandler()->hasOwnCast());
}

// The client's handler (the cast sent; a start not pending) and the client's handler
// (the pending cast ended) close - ACTIONBAR_UPDATE_STATE, then
// CURRENT_SPELL_CAST_CHANGED - for the player's cast with a cast count: after
// UNIT_SPELLCAST_SENT and after UNIT_SPELLCAST_START. Another unit's: nothing.
TEST_CASE("a player's cast redraws the bars' state as it is sent, starts and ends", "[replay][interface]") {
    constexpr uint32_t kBolt = 686;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    s.handler().spellNameCacheRef()[kBolt].name = "Bolt";
    wowee::network::Packet known(wowee::game::wireOpcode(Opcode::SMSG_INITIAL_SPELLS));
    known.writeUInt8(0);
    known.writeUInt16(1);
    known.writeUInt32(kBolt);
    known.writeUInt16(0);
    known.writeUInt16(0);
    s.receive(known);
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& e, const std::vector<std::string>&) {
        if (e == "ACTIONBAR_UPDATE_STATE" || e == "CURRENT_SPELL_CAST_CHANGED" || e == "UNIT_SPELLCAST_SENT" ||
            e == "UNIT_SPELLCAST_START")
            events.push_back(e);
    });
    const std::vector<std::string> pair{"ACTIONBAR_UPDATE_STATE", "CURRENT_SPELL_CAST_CHANGED"};
    const auto endsWithPair = [&] {
        return events.size() >= 2 && std::vector<std::string>(events.end() - 2, events.end()) == pair;
    };
    s.handler().castSpell(kBolt, 0);
    REQUIRE(s.sent().of(Opcode::CMSG_CAST_SPELL).size() == 1);
    CHECK(events == std::vector<std::string>{"UNIT_SPELLCAST_SENT", "ACTIONBAR_UPDATE_STATE",
                                             "CURRENT_SPELL_CAST_CHANGED"});
    const auto start = [&](uint64_t caster) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_SPELL_START));
        p.writePackedGuid(caster);
        p.writePackedGuid(caster);
        p.writeUInt8(1);
        p.writeUInt32(kBolt);
        p.writeUInt32(0);
        p.writeUInt32(3000);
        p.writeUInt32(0);
        s.receive(p);
    };
    events.clear();
    start(Session::kPlayerGuid);
    CHECK(endsWithPair());
    CHECK(std::count(events.begin(), events.end(), "CURRENT_SPELL_CAST_CHANGED") == 1);
    // Another unit's start: nothing of the pair.
    events.clear();
    start(0xF130000000000077ull);
    CHECK(std::count(events.begin(), events.end(), "ACTIONBAR_UPDATE_STATE") == 0);
    // The cast going off ends the pending cast: the pair once more.
    events.clear();
    wowee::network::Packet go(wowee::game::wireOpcode(Opcode::SMSG_SPELL_GO));
    go.writePackedGuid(Session::kPlayerGuid);
    go.writePackedGuid(Session::kPlayerGuid);
    go.writeUInt8(1);
    go.writeUInt32(kBolt);
    go.writeUInt32(0);
    go.writeUInt32(0);
    go.writeUInt8(0);
    go.writeUInt8(0);
    go.writeUInt32(0);
    s.receive(go);
    CHECK(endsWithPair());
    CHECK(std::count(events.begin(), events.end(), "ACTIONBAR_UPDATE_STATE") == 1);
    s.handler().setAddonEventCallback({});
}

// A spell the cursor takes for its place says CURSOR_UPDATE and then the
// client's pair; put down the cursor goes and the pair comes again.
TEST_CASE("a spell held for its place redraws the bars' state as it is held and put down",
          "[replay][interface]") {
    constexpr uint32_t kRain = 5740;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    auto& rain = s.handler().spellNameCacheRef()[kRain];
    rain.name = "Rain";
    rain.targetFlags = 0x40;
    wowee::network::Packet known(wowee::game::wireOpcode(Opcode::SMSG_INITIAL_SPELLS));
    known.writeUInt8(0);
    known.writeUInt16(1);
    known.writeUInt32(kRain);
    known.writeUInt16(0);
    known.writeUInt16(0);
    s.receive(known);
    std::vector<std::string> events;
    std::vector<std::string> quietArgs;
    s.handler().setAddonEventCallback([&](const std::string& e, const std::vector<std::string>& args) {
        if (e == "ACTIONBAR_UPDATE_STATE" || e == "CURRENT_SPELL_CAST_CHANGED" || e == "CURSOR_UPDATE" ||
            e == "UNIT_SPELLCAST_FAILED_QUIET")
            events.push_back(e);
        if (e == "UNIT_SPELLCAST_FAILED_QUIET") quietArgs = args;
    });
    const std::vector<std::string> held{"CURSOR_UPDATE", "ACTIONBAR_UPDATE_STATE", "CURRENT_SPELL_CAST_CHANGED"};
    s.handler().castSpell(kRain, 0);
    REQUIRE(s.handler().isGroundTargeting());
    CHECK(s.sent().of(Opcode::CMSG_CAST_SPELL).empty());
    CHECK(events == held);
    // T610: the held cast is in the pending list, so the spell is current and
    // its button lit while the cursor holds it.
    CHECK(s.handler().isCurrentSpell(kRain));
    events.clear();
    // Put down: the client's handler with 0x1b says FAILED_QUIET for the player
    // with the count the held cast was made with (the first, 1), then lets the
    // cursor go.
    CHECK(s.handler().cancelGroundTargeting());
    const std::vector<std::string> putDown{"UNIT_SPELLCAST_FAILED_QUIET", "CURSOR_UPDATE", "ACTIONBAR_UPDATE_STATE",
                                           "CURRENT_SPELL_CAST_CHANGED"};
    CHECK(events == putDown);
    REQUIRE(quietArgs.size() == 4);
    CHECK(quietArgs[0] == "player");
    CHECK(quietArgs[3] == "1");
    CHECK_FALSE(s.handler().isCurrentSpell(kRain));
    // Held again: a count of its own (2), sent with it when a place is
    // clicked - not a third one taken at the send.
    s.handler().castSpell(kRain, 0);
    REQUIRE(s.handler().isGroundTargeting());
    s.handler().placeGroundTarget(wowee::game::ground_target::Place{});
    REQUIRE_FALSE(s.handler().isGroundTargeting());
    const auto casts = s.sent().of(Opcode::CMSG_CAST_SPELL);
    REQUIRE(casts.size() == 1);
    auto cast = casts.back();
    CHECK(cast.readUInt8() == 2);
    CHECK(cast.readUInt32() == kRain);
    s.handler().setAddonEventCallback({});
}

// T622: an item whose spell wants a place (Raw Dynamite, spell 4054) is held by
// the cursor with its item, and the click sends CMSG_USE_ITEM at that place -
// not at once with none.
TEST_CASE("an item whose spell wants a place waits for the ground click (T622)", "[replay][interface]") {
    constexpr uint32_t kDynamite = 4358, kThrow = 4054;
    constexpr uint64_t kGuid = 0x4000000000000910ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& spell = s.handler().spellNameCacheRef()[kThrow];
    spell.name = "Dynamite";
    spell.targetFlags = 0x40;
    carryForAuction(s, 0, kGuid, kDynamite, 5);
    auto& info = s.handler().itemInfoCacheRef()[kDynamite];
    info.spells[0].spellId = kThrow;
    info.spells[0].spellTrigger = 0;
    ui.run("UseContainerItem(0, 1)");
    REQUIRE(s.handler().isGroundTargeting());
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).empty());
    s.handler().placeGroundTarget(wowee::game::ground_target::Place{});
    REQUIRE_FALSE(s.handler().isGroundTargeting());
    CHECK(s.sent().of(Opcode::CMSG_CAST_SPELL).empty());
    const auto uses = s.sent().of(Opcode::CMSG_USE_ITEM);
    REQUIRE(uses.size() == 1);
    auto use = uses[0];
    CHECK(use.readUInt8() == 0xFF);   // the backpack
    CHECK(use.readUInt8() == 23);     // its first slot
    use.readUInt8();                  // cast count
    CHECK(use.readUInt32() == kThrow);
    CHECK(use.readUInt64() == kGuid);
    CHECK(use.readUInt32() == 0);     // glyph socket
    CHECK(use.readUInt8() == 0);      // cast flags
    CHECK(use.readUInt32() == 0x40);  // TARGET_FLAG_DEST_LOCATION
}

// T625: an item whose spell wants a unit, used at "none", is held by the spell
// cursor with its item as CastSpellByName(spell, 'none') is: SpellIsTargeting,
// nothing sent; SpellStopTargeting puts it down; the unit taken
// (SpellTargetUnit) sends CMSG_USE_ITEM at it.
TEST_CASE("an item used at 'none' waits on the spell cursor for a unit (T625)", "[replay][interface]") {
    constexpr uint32_t kBandage = 1251, kFirstAid = 746;
    constexpr uint64_t kGuid = 0x4000000000000912ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& spell = s.handler().spellNameCacheRef()[kFirstAid];
    spell.name = "First Aid";
    spell.implicitTargetA = 21;  // TARGET_UNIT_TARGET_ALLY
    spell.implicitTargetsA[0] = 21;
    carryForAuction(s, 0, kGuid, kBandage, 5);
    auto& info = s.handler().itemInfoCacheRef()[kBandage];
    info.spells[0].spellId = kFirstAid;
    info.spells[0].spellTrigger = 0;
    std::vector<std::string> cursor;
    s.handler().setAddonEventCallback([&](const std::string& e, const std::vector<std::string>&) {
        if (e == "CURSOR_UPDATE") cursor.push_back(e);
    });
    ui.run("UseContainerItem(0, 1, 'none')");
    REQUIRE(s.handler().isUnitTargeting());
    CHECK(ui.is("SpellIsTargeting() == 1"));
    CHECK(cursor.size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).empty());
    ui.run("SpellStopTargeting()");
    CHECK_FALSE(s.handler().isUnitTargeting());
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).empty());
    ui.run("UseContainerItem(0, 1, 'none')");
    REQUIRE(s.handler().isUnitTargeting());
    s.handler().spellTargetUnit(Session::kPlayerGuid);
    CHECK_FALSE(s.handler().isUnitTargeting());
    CHECK(s.sent().of(Opcode::CMSG_CAST_SPELL).empty());
    const auto uses = s.sent().of(Opcode::CMSG_USE_ITEM);
    REQUIRE(uses.size() == 1);
    auto use = uses[0];
    CHECK(use.readUInt8() == 0xFF);  // the backpack
    CHECK(use.readUInt8() == 23);    // its first slot
    CHECK(use.readUInt8() != 0);     // the held cast's count
    CHECK(use.readUInt32() == kFirstAid);
    CHECK(use.readUInt64() == kGuid);
    s.handler().setAddonEventCallback({});
}

// V877 (b): an item whose spell wants a unit, used with none asked and nothing
// targeted, goes on the player only with autoSelfCast on; with it off, the
// cursor.
TEST_CASE("an item with nothing targeted goes on the player only with autoSelfCast",
          "[replay][interface]") {
    constexpr uint32_t kBandage = 1251, kFirstAid = 746;
    constexpr uint64_t kGuid = 0x4000000000000913ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& spell = s.handler().spellNameCacheRef()[kFirstAid];
    spell.name = "First Aid";
    spell.implicitTargetA = 21;
    spell.implicitTargetsA[0] = 21;
    carryForAuction(s, 0, kGuid, kBandage, 5);
    auto& info = s.handler().itemInfoCacheRef()[kBandage];
    info.spells[0].spellId = kFirstAid;
    info.spells[0].spellTrigger = 0;
    s.handler().setAutoSelfCast(false);
    ui.run("UseContainerItem(0, 1)");
    CHECK(s.handler().isUnitTargeting());
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).empty());
    ui.run("SpellStopTargeting()");
    s.handler().setAutoSelfCast(true);
    ui.run("UseContainerItem(0, 1)");
    CHECK_FALSE(s.handler().isUnitTargeting());
    const auto uses = s.sent().of(Opcode::CMSG_USE_ITEM);
    REQUIRE(uses.size() == 1);
    auto use = uses[0];
    use.readUInt8();
    use.readUInt8();
    use.readUInt8();
    CHECK(use.readUInt32() == kFirstAid);
}

// T631: with useUiScale off - including never written, its registered default
// "0" - SetCVar('uiScale') stores the value and leaves the interface at the
// screen's own scale; only ticking the box applies it.
TEST_CASE("SetCVar('uiScale') does not rescale the interface while useUiScale is off (T631)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("GetCVar('useUiScale') == '0'"));
    // The player's scale (uiScale() itself is worked out at the next layout).
    const float before = ui.engine.widgets().playerScale();
    ui.run("SetCVar('uiScale', '1.7', 'UI_SCALE')");
    CHECK(ui.engine.widgets().playerScale() == Catch::Approx(before));
    CHECK(ui.is("tonumber(GetCVar('uiScale')) == 1.7"));
    // Ticking the box applies it. (Unticking goes back to the screen's
    // default, which is worked out at the next layout - none runs here.)
    ui.run("SetCVar('useUiScale', '1')");
    CHECK(ui.engine.widgets().playerScale() == Catch::Approx(1.7f));
    ui.run("SetCVar('useUiScale', '0')");
    ui.run("SetCVar('uiScale', '1', 'UI_SCALE')");
}

// T627: the interface scale is stored as applied, 0.64 to 2.0, and
// CVAR_UPDATE says that value, not the one asked for.
TEST_CASE("SetCVar holds the interface scale to 0.64 - 2.0 before it is told (T627)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("said = nil local f = CreateFrame('Frame') f:RegisterEvent('CVAR_UPDATE') "
           "f:SetScript('OnEvent', function(self, e, name, value) said = value end)");
    ui.run("SetCVar('useUiScale', '0') SetCVar('uiScale', '2.5', 'UI_SCALE')");
    CHECK(ui.is("said ~= nil and tonumber(said) == 2"));
    CHECK(ui.is("tonumber(GetCVar('uiScale')) == 2"));
    ui.run("SetCVar('uiScale', '0.3', 'UI_SCALE')");
    CHECK(ui.is("math.abs(tonumber(said) - 0.64) < 0.001"));
    ui.run("SetCVar('uiScale', '1.5', 'UI_SCALE')");
    CHECK(ui.is("tonumber(said) == 1.5"));
    ui.run("SetCVar('uiScale', '1', 'UI_SCALE')");
}

// A cast the client turns down itself ('no target', out of reach) ends through
// the client like any: the client's event, then the client frees the cast and
// redraws the bars' state. Nothing goes out.
TEST_CASE("a cast the client refuses redraws the bars' state", "[replay][interface]") {
    constexpr uint32_t kBolt = 686;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    s.handler().spellNameCacheRef()[kBolt].name = "Bolt";
    std::vector<std::string> events;
    s.handler().setAddonEventCallback([&](const std::string& e, const std::vector<std::string>&) {
        if (e == "ACTIONBAR_UPDATE_STATE" || e == "CURRENT_SPELL_CAST_CHANGED" || e.rfind("UNIT_SPELLCAST_", 0) == 0)
            events.push_back(e);
    });
    REQUIRE(s.handler().getSpellHandler());
    s.handler().getSpellHandler()->reportLocalCastFailure(kBolt, 0x0c);  // SPELL_FAILED_BAD_TARGETS
    CHECK(events == std::vector<std::string>{"UNIT_SPELLCAST_FAILED", "ACTIONBAR_UPDATE_STATE",
                                             "CURRENT_SPELL_CAST_CHANGED"});
    CHECK(s.sent().of(Opcode::CMSG_CAST_SPELL).empty());
    s.handler().setAddonEventCallback({});
}

// UnitIsPVP / UnitIsPVPFreeForAll: a unit's PvP byte of UNIT_FIELD_BYTES_2
// (0x01 flagged, 0x04 free-for-all), not UNIT_FIELD_FLAGS.
TEST_CASE("UnitIsPVP reads the PvP byte of UNIT_FIELD_BYTES_2", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_FLAGS, 0x1000}});
    Interface ui(s);
    CHECK(ui.is("UnitIsPVP('player') == nil and UnitIsPVPFreeForAll('player') == nil"));
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_BYTES_2, 0x0100}}));
    CHECK(ui.is("UnitIsPVP('player') == 1 and UnitIsPVPFreeForAll('player') == nil"));
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_BYTES_2, 0x0400}}));
    CHECK(ui.is("UnitIsPVP('player') == nil and UnitIsPVPFreeForAll('player') == 1"));
}

// T397: the client fills the $-tokens of battleground announcements (0x24-0x26)
// and achievement lines (0x30, 0x31) with the message's target, as it does a
// monster's line.
TEST_CASE("a battleground announcement names its target for $n", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    wowee::game::GameHandlerTestAccess::setCharacter(s.handler(), "A", "Locki", Session::kPlayerGuid);
    Interface ui(s);
    ui.run("bgLine = nil local f = CreateFrame('Frame') f:RegisterEvent('CHAT_MSG_BG_SYSTEM_HORDE') "
           "f:SetScript('OnEvent', function(self, e, msg) bgLine = msg end)");
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_MESSAGECHAT));
    p.writeUInt8(0x26);
    p.writeUInt32(0);
    p.writeUInt64(0);
    p.writeUInt32(0);
    p.writeUInt64(Session::kPlayerGuid);
    const std::string text = "$n hat die Flagge der Allianz aufgenommen!";
    p.writeUInt32(static_cast<uint32_t>(text.size() + 1));
    p.writeString(text);
    p.writeUInt8(0);
    s.receive(p);
    CHECK(ui.is("bgLine == 'Locki hat die Flagge der Allianz aufgenommen!'"));
}

// The foreign whisper (0x08) is tested on the ignore list alone and dropped
// without a report; a whisper tagged 0x8 from someone neither a friend nor
// whispered lately (filled by WHISPER_INFORM) is refused with
// CMSG_CHAT_IGNORED(guid, 1).
TEST_CASE("whispers the client refuses itself", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    wowee::game::GameHandlerTestAccess::setCharacter(s.handler(), "A", "Locki", Session::kPlayerGuid);
    Interface ui(s);
    ui.run("told = 0 local f = CreateFrame('Frame') f:RegisterEvent('CHAT_MSG_WHISPER') "
           "f:SetScript('OnEvent', function() told = told + 1 end)");
    constexpr uint64_t kIgnored = 0x0000000000000777ull;
    constexpr uint64_t kStranger = 0x0000000000000888ull;
    s.handler().ignoreListGuidsRef().insert(kIgnored);
    const auto chat = [&](uint8_t type, uint64_t from, uint8_t tag) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_MESSAGECHAT));
        p.writeUInt8(type);
        p.writeUInt32(1);
        p.writeUInt64(from);
        p.writeUInt32(0);
        if (type == 0x08) {
            p.writeUInt32(5);
            p.writeString("Hugo");
        }
        p.writeUInt64(Session::kPlayerGuid);
        const std::string text = "hallo";
        p.writeUInt32(static_cast<uint32_t>(text.size() + 1));
        p.writeString(text);
        p.writeUInt8(tag);
        s.receive(p);
    };
    chat(0x08, kIgnored, 0);
    CHECK(s.sent().of(Opcode::CMSG_CHAT_IGNORED).empty());
    CHECK(ui.is("told == 0"));
    chat(0x07, kIgnored, 0);
    REQUIRE(s.sent().of(Opcode::CMSG_CHAT_IGNORED).size() == 1);
    {
        auto report = s.sent().of(Opcode::CMSG_CHAT_IGNORED).back();
        CHECK(report.readUInt64() == kIgnored);
        CHECK(report.readUInt8() == 0);
    }
    CHECK(ui.is("told == 0"));
    chat(0x07, kStranger, 0x8);
    REQUIRE(s.sent().of(Opcode::CMSG_CHAT_IGNORED).size() == 2);
    {
        auto report = s.sent().of(Opcode::CMSG_CHAT_IGNORED).back();
        CHECK(report.readUInt64() == kStranger);
        CHECK(report.readUInt8() == 1);
    }
    CHECK(ui.is("told == 0"));
    // Whispered first, the stranger is not refused (the line itself waits for
    // the sender's name, which this session never answers).
    chat(0x09, kStranger, 0);
    chat(0x07, kStranger, 0x8);
    CHECK(s.sent().of(Opcode::CMSG_CHAT_IGNORED).size() == 2);
}

// ComplainChat: the line's record sent back - the dword after the guid, the
// type, the channel, the age and its description - only with complaints on, and
// once: a second report says COMPLAINT_ADDED and sends nothing.
TEST_CASE("a chat line reported as spam sends its record once", "[replay][interface]") {
    Session s;
    s.setConnected(true);
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    wowee::game::GameHandlerTestAccess::setCharacter(s.handler(), "A", "Locki", Session::kPlayerGuid);
    Interface ui(s);
    constexpr uint64_t kSpammer = 0x0000000000000999ull;
    wowee::network::Packet name(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
    name.writePackedGuid(kSpammer);
    name.writeUInt8(0);
    name.writeString("Hugo");
    name.writeString("");
    for (int i = 0; i < 4; ++i) name.writeUInt8(i == 0 ? 2 : 0);
    s.receive(name);
    wowee::network::Packet say(wowee::game::wireOpcode(Opcode::SMSG_MESSAGECHAT));
    say.writeUInt8(0x01);
    say.writeUInt32(1);
    say.writeUInt64(kSpammer);
    say.writeUInt32(0x55);
    say.writeUInt64(kSpammer);
    const std::string text = "billig gold";
    say.writeUInt32(static_cast<uint32_t>(text.size() + 1));
    say.writeString(text);
    say.writeUInt8(0);
    s.receive(say);
    const auto complaints = [&] { return s.sent().of(Opcode::CMSG_COMPLAIN); };
    // Complaints off: nothing.
    ui.run("ComplainChat('Hugo')");
    CHECK(complaints().empty());
    wowee::network::Packet status(wowee::game::wireOpcode(Opcode::SMSG_FEATURE_SYSTEM_STATUS));
    status.writeUInt8(2);
    status.writeUInt8(0);
    s.receive(status);
    ui.run("ComplainChat('Hugo')");
    // Kept: complaints() returns a new vector, and a reference into it would
    // outlive it (macOS read an emptied packet).
    const auto sentComplaints = complaints();
    REQUIRE(sentComplaints.size() == 1);
    const auto& b = sentComplaints[0].getData();
    REQUIRE(b.size() > 1 + 8 + 16);
    CHECK(b[0] == 1);
    const auto u32 = [&](size_t at) {
        return static_cast<uint32_t>(b[at]) | (static_cast<uint32_t>(b[at + 1]) << 8) |
               (static_cast<uint32_t>(b[at + 2]) << 16) | (static_cast<uint32_t>(b[at + 3]) << 24);
    };
    CHECK(u32(1) == 0x999u);
    CHECK(u32(9) == 0x55u);     // the dword after the guid
    CHECK(u32(13) == 0x01u);    // SAY
    CHECK(u32(17) == 0u);       // no channel
    CHECK(u32(21) < 5u);        // seconds since it came
    const std::string described(b.begin() + 25, b.end() - 1);
    CHECK(described.rfind("Type: [1], Channel: [], Player Name: [Hugo], Sender GUID: [0000000000000999]", 0) == 0);
    CHECK(described.find("Text: [billig gold]") != std::string::npos);
    // Again: said, not sent.
    ui.run("ComplainChat('Hugo')");
    CHECK(complaints().size() == 1);
}

// T398: an incoming quest link is recoloured for the reader (the client's handler with
// The client's handler): a level-3 quest is grey at 80, -1 is the reader's own level,
// an escaped '||Hquest:' is text.
TEST_CASE("incoming quest links take the reader's colour", "[replay][interface]") {
    using wowee::game::recolourQuestLinks;
    CHECK(recolourQuestLinks("Q |cffffff00|Hquest:789:3|h[Stich]|h|r", 80) == "Q |cff808080|Hquest:789:3|h[Stich]|h|r");
    CHECK(recolourQuestLinks("|cff808080|Hquest:1:-1|h[a]|h|r", 80) == "|cffffff00|Hquest:1:-1|h[a]|h|r");
    CHECK(recolourQuestLinks("|cff808080|Hquest:1:85|h[a]|h|r", 80) == "|cffff2020|Hquest:1:85|h[a]|h|r");
    CHECK(recolourQuestLinks("abcdefghij||Hquest:1:3|h", 80) == "abcdefghij||Hquest:1:3|h");
}

// T400: answers as numbers/nil where the client pushes them - Texture IsDesaturated
// the client's handler (1/nil) and SetDesaturated (1), the guild
// right queries, IsConnectedToServer (1/nil); IsDebugBuild
// the client pushes false; IsInLFGDungeon the client answers nothing at all
// outside a finder dungeon.
TEST_CASE("number and nil answers as the client pushes them (T400)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("tx = UIParent:CreateTexture()");
    CHECK(ui.is("tx:IsDesaturated() == nil"));
    CHECK(ui.is("tx:SetDesaturated(1) == 1 and tx:IsDesaturated() == 1"));
    CHECK(ui.is("tx:SetDesaturated(0) == 1 and tx:IsDesaturated() == nil"));
    CHECK(ui.is("CanGuildPromote() == nil and CanGuildInvite() == nil and CanEditMOTD() == nil "
                "and CanViewOfficerNote() == nil and CanEditGuildInfo() == nil"));
    CHECK(ui.is("IsDebugBuild() == false"));
    CHECK(ui.is("select('#', IsInLFGDungeon()) == 0"));
    CHECK(ui.is("IsConnectedToServer() == nil"));
    s.setConnected(true);
    CHECK(ui.is("IsConnectedToServer() == 1"));
}

// T396: CalendarGetEventInfo the client answers the open event whatever its id
// - a new one being made too, with what CalendarEventSet* wrote into it; the
// date not given yet reads 0/0/0/1999 -1:-1, the maker's own row gives status 4
// and type 1.
TEST_CASE("CalendarGetEventInfo answers the event being made (T396)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    wowee::game::GameHandlerTestAccess::setCharacter(s.handler(), "A", "Locki", Session::kPlayerGuid);
    Interface ui(s);
    CHECK(ui.is("select(1, CalendarGetEventInfo()) == nil"));
    ui.run("CalendarNewEvent() CalendarEventSetTitle('E2 Titel') CalendarEventSetType(2) "
           "ev = {CalendarGetEventInfo()}");
    CHECK(ui.is("ev[1] == 'E2 Titel' and ev[2] == '' and ev[4] == 2 and ev[5] == 1"));
    CHECK(ui.is("type(ev[3]) == 'string'"));  // the maker's name from the name cache
    CHECK(ui.is("ev[8] == 0 and ev[9] == 0 and ev[10] == 0 and ev[11] == 1999 and ev[12] == -1 and ev[13] == -1"));
    CHECK(ui.is("ev[20] == nil and ev[21] == nil and ev[23] == 4 and ev[24] == 1 and ev[25] == 'PLAYER'"));
    ui.run("CalendarEventSetDate(12, 24, 2026) CalendarEventSetTime(20, 15) ev = {CalendarGetEventInfo()}");
    CHECK(ui.is("ev[9] == 12 and ev[10] == 24 and ev[11] == 2026 and ev[12] == 20 and ev[13] == 15"));
}

// Found by V in code: an opened (sent) event's lockout fields are its second
// packed time, not the event's date again; a field of all ones reads -1, so
// 0/0/0/1999 -1:-1.
TEST_CASE("CalendarGetEventInfo answers an opened event's lockout", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const auto packed = [](uint32_t year, uint32_t month, uint32_t day, uint32_t weekday,
                           uint32_t hour, uint32_t minute) {
        return minute | (hour << 6) | (weekday << 11) | ((day - 1) << 14) | ((month - 1) << 20) |
               ((year - 2000) << 24);
    };
    const auto sendEvent = [&](uint32_t lockout) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CALENDAR_SEND_EVENT));
        p.writeUInt8(0);
        p.writePackedGuid(0x070000000000ABCDull);
        p.writeUInt64(4242);
        p.writeString("Raid");
        p.writeString("");
        p.writeUInt8(1);
        p.writeUInt8(0);
        p.writeUInt32(25);
        p.writeUInt32(static_cast<uint32_t>(-1));
        p.writeUInt32(0);
        p.writeUInt32(packed(2026, 12, 24, 4, 20, 15));  // Thursday 24 Dec 2026 20:15
        p.writeUInt32(lockout);
        p.writeUInt32(0);
        p.writeUInt32(0);  // no invitees
        s.receive(p);
    };
    sendEvent(packed(2026, 12, 30, 3, 3, 0));  // Wednesday 30 Dec 2026 03:00
    ui.run("ev = {CalendarGetEventInfo()}");
    REQUIRE(ui.is("ev[1] == 'Raid'"));
    CHECK(ui.is("ev[8] == 5 and ev[9] == 12 and ev[10] == 24 and ev[11] == 2026 and ev[12] == 20 and ev[13] == 15"));
    CHECK(ui.is("ev[14] == 4 and ev[15] == 12 and ev[16] == 30 and ev[17] == 2026 and ev[18] == 3 and ev[19] == 0"));
    sendEvent(0x1FFFFFFFu);
    ui.run("ev = {CalendarGetEventInfo()}");
    CHECK(ui.is("ev[14] == 0 and ev[15] == 0 and ev[16] == 0 and ev[17] == 1999 and ev[18] == -1 and ev[19] == -1"));
}

// T399: the speaker's gesture: a whole-line LAUGH_WORD laughs (party lines only
// then), a yell shouts, a say ends in '?' or '!' or talks; the Emotes.dbc rows
// are chosen as the client does - the first row with each of the flags
// 0x8/0x10/0x20/0x40/0x100, a row counted for its first flag.
TEST_CASE("chat lines choose the speaker's gesture (T399)", "[replay][interface]") {
    using wowee::game::ChatGesture;
    using wowee::game::chatGestureFor;
    const std::vector<std::string> laugh{"lol", "haha"};
    CHECK(chatGestureFor(1, "Hallo", laugh) == ChatGesture::Talk);
    CHECK(chatGestureFor(1, "Wirklich?", laugh) == ChatGesture::Question);
    CHECK(chatGestureFor(1, "Hallo!", laugh) == ChatGesture::Exclamation);
    CHECK(chatGestureFor(6, "Hallo?", laugh) == ChatGesture::Shout);
    CHECK(chatGestureFor(1, "lol", laugh) == ChatGesture::Laugh);
    CHECK(chatGestureFor(1, "lol!", laugh) == ChatGesture::Exclamation);
    CHECK(chatGestureFor(2, "haha", laugh) == ChatGesture::Laugh);
    CHECK(chatGestureFor(0x33, "Hallo?", laugh) == ChatGesture::None);
    CHECK(chatGestureFor(7, "Hallo", laugh) == ChatGesture::None);
    const auto rows = wowee::rendering::EmoteRegistry::chatGestureRows(
        {{1, 0x8}, {2, 0x8}, {6, 0x10}, {5, 0x28}, {7, 0x20}, {22, 0x40}, {11, 0x100}, {12, 0x110}});
    CHECK(rows == std::array<uint32_t, 5>{1, 6, 7, 22, 11});
}

// T394 leftover: SetActionBarToggles reads its four flags, so 0 and 'false' are
// off; CMSG_SET_ACTIONBAR_TOGGLES carries them as bits 0-3.
TEST_CASE("SetActionBarToggles reads 0 as off", "[replay][interface]") {
    const int tag = 0;
    const std::filesystem::path root =
        wowee::test::tempRoot() /
        ("wowee_bar_toggles_" + std::to_string(reinterpret_cast<std::uintptr_t>(&tag)));
    std::filesystem::create_directories(root);
    wowee::core::setEnvVar("WOWEE_CONFIG_ROOT", root.string().c_str());
    {
        Session s;
        s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
        s.setConnected(true);
        Interface ui(s);
        ui.run("SetActionBarToggles(1, 0, 'false', 1)");
        const auto sent = s.sent().of(Opcode::CMSG_SET_ACTIONBAR_TOGGLES);
        REQUIRE(sent.size() == 1);
        wowee::network::Packet p = sent.back();
        p.setReadPos(0);
        CHECK(p.readUInt8() == 0x9);
    }
    wowee::core::unsetEnvVar("WOWEE_CONFIG_ROOT");
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

// UnitIsConnected: a unit this client has is connected; only without one does
// the member's status record (+8 bit 1) answer (found by U in code: a member in
// sight whose stats said offline answered nil).
TEST_CASE("UnitIsConnected answers 1 for a member in sight", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::network::Packet g(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    g.writeUInt8(0);
    for (int i = 0; i < 3; ++i) g.writeUInt8(0);
    g.writeUInt64(0x1234);
    g.writeUInt32(1);
    g.writeUInt32(1);
    g.writeString("Achiles");
    g.writeUInt64(0x1001);
    g.writeUInt8(0);  // offline by the roster
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt64(Session::kPlayerGuid);
    for (int i = 0; i < 12; ++i) g.writeUInt8(0);
    s.receive(g);
    CHECK(ui.is("UnitIsConnected('party1') == nil"));
    s.receive(UpdateObject().create(0x1001, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_FIELD_LEVEL, 80}}));
    CHECK(ui.is("UnitIsConnected('party1') == 1"));
}

// UnitIsConnected for a member's pet out of sight: not a
// member, so the client finds the pet record of an online member and answers 1;
// an offline member's pet nil (found by V in code).
TEST_CASE("UnitIsConnected answers a member's pet out of sight", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::network::Packet g(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    g.writeUInt8(0);
    for (int i = 0; i < 3; ++i) g.writeUInt8(0);
    g.writeUInt64(0x1234);
    g.writeUInt32(1);
    g.writeUInt32(1);
    g.writeString("Achiles");
    g.writeUInt64(0x1001);
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt64(Session::kPlayerGuid);
    for (int i = 0; i < 12; ++i) g.writeUInt8(0);
    s.receive(g);
    const auto stats = [&](uint16_t status) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PARTY_MEMBER_STATS));
        p.writePackedGuid(0x1001);
        p.writeUInt32(0x0001 | 0x0400 | 0x0800 | 0x2000 | 0x4000 | 0x8000 | 0x10000 | 0x20000);
        p.writeUInt16(status);
        p.writeUInt64(0xF140000100002001ull);
        p.writeString("Wolfi");
        p.writeUInt32(700);   // pet health
        p.writeUInt32(900);   // pet maximum
        p.writeUInt8(2);      // focus
        p.writeUInt16(80);
        p.writeUInt16(100);
        s.receive(p);
    };
    ui.run("seen = {} local f = CreateFrame('Frame') f:RegisterEvent('UNIT_HEALTH') "
           "f:SetScript('OnEvent', function(self, event, unit) seen[#seen + 1] = unit end)");
    stats(1);
    REQUIRE(ui.is("UnitGUID('partypet1') ~= nil"));
    CHECK(ui.is("UnitIsConnected('partypet1') == 1"));
    // The pet's own stats answer for it out of sight, and its health moving is
    // said for its token.
    CHECK(ui.is("UnitHealth('partypet1') == 700 and UnitHealthMax('partypet1') == 900"));
    CHECK(ui.is("UnitPower('partypet1') == 80 and UnitPowerMax('partypet1') == 100 "
                "and UnitPowerType('partypet1') == 2"));
    CHECK(ui.is("UnitName('partypet1') == 'Wolfi'"));
    CHECK(ui.is("(function() for _, u in ipairs(seen) do if u == 'partypet1' then return true end end end)()"));
    // The pet in sight, its owner not: still of the group, so its feigned death
    // shows as such.
    s.receive(UpdateObject().create(0xF140000100002001ull, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_DYNAMIC_FLAGS, 0x20}}));
    stats(1);
    CHECK(ui.is("UnitIsFeignDeath('partypet1') == 1 and UnitIsDead('partypet1') == nil"));
}

// UnitInRange: the player counts as of its group and stands at its own place -
// 1, as for a member at forty yards exactly; a stranger nil (found by U in
// code).
TEST_CASE("UnitInRange counts the player and forty yards", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("UnitInRange('player') == 1"));
    CHECK(ui.is("UnitInRange('target') == nil"));
}

// FIXER W (found by V in code): the item clicks do nothing while the player has
// no control of itself - feared, charmed - unless it rides a taxi:
// PickupContainerItem, SplitContainerItem, PickupInventoryItem;
// PickupBagFromSlot and PutItemInBackpack want the control itself, a taxi does
// not do there.
TEST_CASE("item clicks wait for the player's control or a taxi", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    carryForAuction(s, 0, 0x4000000000000C01ull, 2589, 5);
    const auto control = [&](bool on) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CLIENT_CONTROL_UPDATE));
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt8(on ? 1 : 0);
        s.receive(p);
    };
    control(false);
    REQUIRE_FALSE(s.handler().isServerMovementAllowed());
    ui.run("ClearCursor() PickupContainerItem(0, 1)");
    CHECK(ui.is("not CursorHasItem()"));
    ui.run("ClearCursor() SplitContainerItem(0, 1, 2)");
    CHECK(ui.is("not CursorHasItem()"));
    // On a taxi the pickup and the split are let through.
    s.receive(replay::UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_FLAGS, 0x100000u}}));
    ui.run("ClearCursor() PickupContainerItem(0, 1)");
    CHECK(ui.is("CursorHasItem() == 1"));
    // ... but not the drop into the backpack: the client wants the control.
    CHECK(ui.is("PutItemInBackpack() == nil"));
    ui.run("ClearCursor() SplitContainerItem(0, 1, 2)");
    CHECK(ui.is("CursorHasItem() == 1"));
    ui.run("ClearCursor()");
    s.receive(replay::UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_FLAGS, 0u}}));
    control(true);
    ui.run("ClearCursor() PickupContainerItem(0, 1)");
    CHECK(ui.is("CursorHasItem() == 1"));
    ui.run("ClearCursor()");
    // GetContainerNumSlots: the usage line for no number.
    CHECK(ui.is("select(2, pcall(GetContainerNumSlots)):find('Usage: GetContainerNumSlots(index)', 1, true) ~= nil"));
    CHECK(ui.is("GetContainerNumSlots(0) == 16"));
}

// FIXER W (found by V in code): CastSpellByID casts a spell of the player's own
// list as the player's; any other goes to the pet that has it - the slot of its
// bar holding it, else its book as state 1 - by CMSG_PET_ACTION, and one known
// to neither casts nothing. It sent CMSG_CAST_SPELL for any id.
TEST_CASE("CastSpellByID casts the pet's spell through the pet", "[replay][interface]") {
    constexpr uint64_t kImp = 0xCD;
    constexpr uint32_t kOwn = 686, kBar = 3110, kBook = 7812, kNobody = 133;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    for (uint32_t id : {kOwn, kBar, kBook, kNobody}) s.handler().spellNameCacheRef()[id].name = "Spell";
    wowee::network::Packet known(wowee::game::wireOpcode(Opcode::SMSG_INITIAL_SPELLS));
    known.writeUInt8(0);
    known.writeUInt16(1);
    known.writeUInt32(kOwn);
    known.writeUInt16(0);
    known.writeUInt16(0);
    s.receive(known);
    s.receive(UpdateObject().create(kImp, wowee::game::ObjectType::UNIT, {{UF::UNIT_FIELD_HEALTH, 100}}));
    wowee::network::Packet bar(wowee::game::wireOpcode(Opcode::SMSG_PET_SPELLS));
    bar.writeUInt64(kImp);
    bar.writeUInt16(0);
    bar.writeUInt32(0);
    bar.writeUInt8(0);
    bar.writeUInt8(0);
    bar.writeUInt16(0);
    for (int i = 0; i < 10; ++i) bar.writeUInt32(i == 3 ? (0xC1000000u | kBar) : 0u);
    bar.writeUInt8(2);
    bar.writeUInt32(0xC1000000u | kBar);
    bar.writeUInt32(0x01000000u | kBook);
    bar.writeUInt8(0);
    s.receive(bar);
    REQUIRE(s.handler().getPetGuid() == kImp);
    const auto actions = [&] { return s.sent().of(Opcode::CMSG_PET_ACTION); };
    const auto casts = [&] { return s.sent().of(Opcode::CMSG_CAST_SPELL).size(); };
    const auto actionValue = [&](size_t i) {
        auto p = actions().at(i);
        p.setReadPos(8);
        return p.readUInt32();
    };
    ui.run("CastSpellByID(" + std::to_string(kNobody) + ")");
    CHECK(casts() == 0);
    CHECK(actions().empty());
    ui.run("CastSpellByID(" + std::to_string(kBar) + ")");
    CHECK(casts() == 0);
    REQUIRE(actions().size() == 1);
    CHECK(actionValue(0) == (0xC1000000u | kBar));
    INFO("book ids " << s.handler().getPetSpells().size());
    ui.run("CastSpellByID(" + std::to_string(kBook) + ")");
    REQUIRE(actions().size() == 2);
    CHECK(actionValue(1) == (0x01000000u | kBook));
    ui.run("CastSpellByID(" + std::to_string(kOwn) + ")");
    CHECK(casts() == 1);
    CHECK(actions().size() == 2);
}

// CMSG review 6: the pet's attack (id 2) asks the client's handler of the pet
// first and sends nothing where it may not attack and is not attacking; other
// actions name the unit or the target, 0 for none (the pet itself was sent). A
// pet's spell named or clicked in its book goes as state 1, not as the player's
// cast.
TEST_CASE("the pet attacks only what it may and its spells go through it", "[replay][interface]") {
    constexpr uint64_t kImp = 0xCD, kFoe = 0xF130000299000003ull;
    constexpr uint32_t kBook = 7812;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80},
                   {UF::UNIT_FIELD_FLAGS, 0x8}});
    s.setConnected(true);
    Interface ui(s);
    s.handler().spellNameCacheRef()[kBook].name = "Sacrifice";
    s.receive(UpdateObject().create(kImp, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                                     {UF::UNIT_FIELD_FLAGS, 0x8}}));
    s.receive(UpdateObject().create(kFoe, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 5}, {UF::UNIT_FIELD_MAXHEALTH, 5},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 14}}));
    wowee::network::Packet bar(wowee::game::wireOpcode(Opcode::SMSG_PET_SPELLS));
    bar.writeUInt64(kImp);
    bar.writeUInt16(0);
    bar.writeUInt32(0);
    bar.writeUInt8(0);
    bar.writeUInt8(0);
    bar.writeUInt16(0);
    for (int i = 0; i < 10; ++i) bar.writeUInt32(i == 0 ? 0x07000002u : 0u);
    bar.writeUInt8(1);
    bar.writeUInt32(0x01000000u | kBook);
    bar.writeUInt8(0);
    s.receive(bar);
    REQUIRE(s.handler().getPetGuid() == kImp);
    REQUIRE(s.handler().unitMayAttack(kImp, kFoe));
    const auto actions = [&] { return s.sent().of(Opcode::CMSG_PET_ACTION); };
    const auto at = [&](size_t i) {
        auto p = actions().at(i);
        p.setReadPos(8);
        const uint32_t value = p.readUInt32();
        return std::make_pair(value, p.readUInt64());
    };
    // A name that finds nobody: nothing.
    ui.run("PetAttack('Nobody Here')");
    CHECK(actions().empty());
    // Stunned: nothing, and the attack flag stays off.
    s.receive(UpdateObject().values(kImp, {{UF::UNIT_FIELD_FLAGS, 0x40008}}));
    s.handler().setTarget(kFoe);
    ui.run("PetAttack()");
    CHECK(actions().empty());
    CHECK_FALSE(s.handler().isPetAttacking());
    // Able: at the target.
    s.receive(UpdateObject().values(kImp, {{UF::UNIT_FIELD_FLAGS, 0x8}}));
    ui.run("PetAttack()");
    REQUIRE(actions().size() == 1);
    CHECK(at(0) == std::make_pair(0x07000002u, kFoe));
    // Stay with no target names no unit.
    s.handler().clearTarget();
    s.handler().usePetSlot(0x07000000u, 0);
    REQUIRE(actions().size() == 2);
    CHECK(at(1) == std::make_pair(0x07000000u, uint64_t{0}));
    // The pet's spell by name and from its book.
    ui.run("CastSpellByName('Sacrifice')");
    REQUIRE(actions().size() == 3);
    CHECK(at(2).first == (0x01000000u | kBook));
    ui.run("CastSpell(1, 'pet')");
    REQUIRE(actions().size() == 4);
    CHECK(at(3).first == (0x01000000u | kBook));
    CHECK(s.sent().of(Opcode::CMSG_CAST_SPELL).empty());
}

// CMSG review 6: the client asks before CMSG_STANDSTATECHANGE - turning refuses
// sitting and sleeping, moving any state but standing, a channel without
// Attributes 0x8000000 every state, a dead player any.
TEST_CASE("a stand state is asked only where the client allows it", "[replay][interface]") {
    constexpr uint32_t kDrain = 689;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    auto& gh = s.handler();
    const auto stands = [&] { return s.sent().of(Opcode::CMSG_STANDSTATECHANGE).size(); };
    gh.setStandState(1);
    REQUIRE(stands() == 1);
    gh.movementInfoRef().flags = 0x10;   // turning left
    gh.setStandState(1);
    gh.setStandState(3);
    CHECK(stands() == 1);
    gh.setStandState(8);                 // kneeling is not refused
    CHECK(stands() == 2);
    gh.movementInfoRef().flags = 0x1;    // forward
    gh.setStandState(8);
    CHECK(stands() == 2);
    gh.setStandState(0);
    CHECK(stands() == 3);
    gh.movementInfoRef().flags = 0;
    gh.spellNameCacheRef()[kDrain].name = "Drain Life";
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_CHANNEL_SPELL, kDrain}}));
    gh.setStandState(0);
    CHECK(stands() == 3);
    gh.spellNameCacheRef()[kDrain].attr = 0x8000000u;
    gh.setStandState(1);
    CHECK(stands() == 4);
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_CHANNEL_SPELL, 0}, {UF::UNIT_FIELD_HEALTH, 0}}));
    gh.setStandState(0);
    CHECK(stands() == 4);
}

// V674 (b): the reagent -2 is one free bag slot. With every slot full the
// client fails REAGENTS naming -2, which the client says as the game error 0
// with an empty argument: ERR_INV_FULL, and no item is asked of the server.
TEST_CASE("the reagent -2 with full bags is said as ERR_INV_FULL", "[replay][interface]") {
    constexpr uint32_t kStone = 6201;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto& spell = s.handler().spellNameCacheRef()[kStone];
    spell.name = "Create Healthstone";
    spell.reagents[0] = {0xFFFFFFFEu, 1};
    wowee::network::Packet known(wowee::game::wireOpcode(Opcode::SMSG_INITIAL_SPELLS));
    known.writeUInt8(0);
    known.writeUInt16(1);
    known.writeUInt32(kStone);
    known.writeUInt16(0);
    known.writeUInt16(0);
    s.receive(known);
    for (int slot = 0; slot < 16; ++slot)
        carryForAuction(s, slot, 0x4000000000000D00ull + static_cast<uint64_t>(slot), 2589, 1);
    ui.run("errs = {} local g = CreateFrame('Frame') g:RegisterEvent('UI_ERROR_MESSAGE') "
           "g:SetScript('OnEvent', function(_, _, m) errs[#errs + 1] = m end)");
    // ... and, as every refusal the client says for the player, the cast ends:
    // UNIT_SPELLCAST_FAILED with the refused cast's own count, no STOP.
    ui.run("ends = {} local h = CreateFrame('Frame') h:RegisterEvent('UNIT_SPELLCAST_FAILED') "
           "h:RegisterEvent('UNIT_SPELLCAST_STOP') h:SetScript('OnEvent', function(_, e, unit, name, rank, id) "
           "ends[#ends + 1] = e .. ':' .. unit .. ':' .. name .. ':' .. tostring(id) end)");
    const auto queries = s.sent().of(Opcode::CMSG_ITEM_QUERY_SINGLE).size();
    ui.run("CastSpellByID(" + std::to_string(kStone) + ")");
    CHECK(s.sent().of(Opcode::CMSG_CAST_SPELL).size() == 0);
    CHECK(s.sent().of(Opcode::CMSG_ITEM_QUERY_SINGLE).size() == queries);
    REQUIRE(ui.is("#errs == 1"));
    CHECK(ui.is("errs[1] == (ERR_INV_FULL or 'Inventory is full.')"));
    REQUIRE(ui.is("#ends == 1"));
    CHECK(ui.is("ends[1]:match('^UNIT_SPELLCAST_FAILED:player:Create Healthstone:%d+$') ~= nil"));
    ui.run("CastSpellByID(" + std::to_string(kStone) + ")");
    REQUIRE(ui.is("#ends == 2"));
    CHECK(ui.is("tonumber(ends[2]:match('(%d+)$')) == tonumber(ends[1]:match('(%d+)$')) + 1"));
}

// BuyStableSlot asks for a stable master, fewer than four slots, a
// StableSlotPrices row for the next and its Cost in the purse; StablePet for
// the stable master alone, no pet.
TEST_CASE("BuyStableSlot only what can be bought, StablePet without a pet", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::PLAYER_FIELD_COINAGE, 5000}});
    s.setConnected(true);
    Interface ui(s);
    s.handler().getSpellHandler()->setStableSlotPrices({{2, 500}, {3, 50000}, {5, 1}});
    constexpr uint64_t kMaster = 0xF130000AB0000077ull;
    const auto list = [&](uint8_t slots) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::MSG_LIST_STABLED_PETS));
        p.writeUInt64(kMaster);
        p.writeUInt8(0);
        p.writeUInt8(slots);
        s.receive(p);
    };
    const auto buys = [&] { return s.sent().of(Opcode::CMSG_BUY_STABLE_SLOT).size(); };
    ui.run("BuyStableSlot()");
    CHECK(buys() == 0);  // no stable master yet
    list(1);
    ui.run("BuyStableSlot()");
    CHECK(buys() == 1);  // slot 2 for 500
    list(2);
    ui.run("BuyStableSlot()");
    CHECK(buys() == 1);  // slot 3 costs more than 5000
    list(4);
    ui.run("BuyStableSlot()");
    CHECK(buys() == 1);  // four bought: none, whatever row 5 says
    list(3);
    ui.run("BuyStableSlot()");
    CHECK(buys() == 1);  // no row 4
    ui.run("StablePet()");
    CHECK(s.sent().of(Opcode::CMSG_STABLE_PET).size() == 1);
}

// MSG_LIST_STABLED_PETS clears the clicked pet with every list, and takes any
// flag without 0x2 as the pet that is out.
TEST_CASE("every stable list clears the clicked pet", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    const auto list = [&] {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::MSG_LIST_STABLED_PETS));
        p.writeUInt64(0xF130000AB0000078ull);
        p.writeUInt8(2);
        p.writeUInt8(2);
        p.writeUInt32(11); p.writeUInt32(299); p.writeUInt32(70); p.writeString("Out"); p.writeUInt8(5);
        p.writeUInt32(12); p.writeUInt32(300); p.writeUInt32(71); p.writeString("Kept"); p.writeUInt8(2);
        s.receive(p);
    };
    list();
    REQUIRE(s.handler().getStabledPets().size() == 2);
    CHECK(s.handler().getStabledPets()[0].isActive);   // flag 5: no 0x2
    CHECK_FALSE(s.handler().getStabledPets()[1].isActive);
    CHECK(ui.is("GetSelectedStablePet() == -1"));
    ui.run("ClickStablePet(1)");
    CHECK(ui.is("GetSelectedStablePet() == 1"));
    list();
    CHECK(ui.is("GetSelectedStablePet() == -1"));
    ui.run("ClickStablePet(0)");
    CHECK(ui.is("GetSelectedStablePet() == 0"));
    list();
    CHECK(ui.is("GetSelectedStablePet() == -1"));
}

// The client also sends without a stable master while the player's aura-type
// bitset holds 292, SPELL_AURA_OPEN_STABLE; the client then asks for the list
// again after a pet stabled/unstabled or a slot bought (8, 9, 10), the last one
// counting the slot.
TEST_CASE("the Open Stable aura reaches the stable without a master", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    constexpr uint32_t kOpen = 62757;
    auto& e = s.handler().spellNameCacheRef()[kOpen];
    e.name = "Call Stabled Pet";
    e.effectIds[1] = 6;
    e.effectAuraIds[1] = 292;
    const auto aura = [&](uint8_t flags) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AURA_UPDATE));
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt8(0);
        p.writeUInt32(kOpen);
        p.writeUInt8(flags);
        p.writeUInt8(80);
        p.writeUInt8(0);
        s.receive(p);
    };
    const auto stables = [&] { return s.sent().of(Opcode::CMSG_STABLE_PET).size(); };
    const auto lists = [&] { return s.sent().of(Opcode::MSG_LIST_STABLED_PETS).size(); };
    const auto result = [&](uint8_t r) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_STABLE_RESULT));
        p.writeUInt8(r);
        s.receive(p);
    };
    ui.run("StablePet()");
    CHECK(stables() == 0);           // no master, no aura
    aura(0x10 | 0x08 | 0x01);        // effect 0 marked, but the 292 is effect 1
    ui.run("StablePet()");
    CHECK(stables() == 0);
    result(0x09);
    CHECK(lists() == 0);
    aura(0x10 | 0x08 | 0x02);        // effect 1 marked: the bit is set
    ui.run("StablePet()");
    CHECK(stables() == 1);
    const size_t before = lists();
    result(0x01);                    // money: said, no list asked
    CHECK(lists() == before);
    const uint8_t slots = s.handler().getStableSlots();
    result(0x0A);                    // slot bought: counted, list asked
    CHECK(s.handler().getStableSlots() == slots + 1);
    CHECK(lists() == before + 1);
    result(0x08);
    result(0x09);
    CHECK(lists() == before + 3);
    // The aura taken off: the stable closed although none is held -
    // PET_STABLE_CLOSED all the same.
    REQUIRE_FALSE(s.handler().isStableWindowOpen());
    ui.run("closed = 0 local f = CreateFrame('Frame') f:RegisterEvent('PET_STABLE_CLOSED') "
           "f:SetScript('OnEvent', function() closed = closed + 1 end)");
    wowee::network::Packet gone(wowee::game::wireOpcode(Opcode::SMSG_AURA_UPDATE));
    gone.writePackedGuid(Session::kPlayerGuid);
    gone.writeUInt8(0);
    gone.writeUInt32(0);
    s.receive(gone);
    CHECK(ui.is("closed == 1"));
}

// Shapes of a few answers without their state, as the client gives them: HasPetUI
// nil, nil without a pet record's unit; HasPetSpells nil, nil;
// GetRandomDungeonBestChoice and GetLFGRoleUpdateSlot nothing at all;
// GetLFGBootProposal false alone; IsListedInLFR false; the guild event log
// asked only by QueryGuildEventLog, and only in a guild; one flag carrier
// counted as one.
TEST_CASE("empty answers keep the client's shapes (HasPetUI, LFG, guild log, flags)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    CHECK(ui.is("select('#', HasPetUI()) == 2 and HasPetUI() == nil and select(2, HasPetUI()) == nil"));
    CHECK(ui.is("select('#', HasPetSpells()) == 2 and HasPetSpells() == nil"));
    CHECK(ui.is("select('#', GetRandomDungeonBestChoice()) == 0"));
    CHECK(ui.is("select('#', GetLFGRoleUpdateSlot(1)) == 0"));
    CHECK(ui.is("select('#', GetLFGBootProposal()) == 1 and GetLFGBootProposal() == false"));
    CHECK(ui.is("IsListedInLFR() == false"));
    const auto logAsks = [&] { return s.sent().of(Opcode::MSG_GUILD_EVENT_LOG_QUERY).size(); };
    CHECK(ui.is("GetNumGuildEvents() == 0"));
    ui.run("QueryGuildEventLog()");
    CHECK(logAsks() == 0);   // not in a guild
    CHECK(ui.is("GetNumBattlefieldFlagPositions() == 0"));
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::MSG_BATTLEGROUND_PLAYER_POSITIONS));
    p.writeUInt32(0);
    p.writeUInt32(1);
    p.writeUInt64(0x0000000000000042ull);
    p.writeFloat(1.0f);
    p.writeFloat(2.0f);
    s.receive(p);
    CHECK(ui.is("GetNumBattlefieldFlagPositions() == 1"));
}

// The client asks the name cache for each entry's players and counts those not
// known; GUILD_EVENT_LOG_UPDATE (0x231) fires at once when none is missing,
// else from the last answer's callback.
TEST_CASE("GUILD_EVENT_LOG_UPDATE waits for the log's names", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    ui.run("logUpdates = 0 local f = CreateFrame('Frame') f:RegisterEvent('GUILD_EVENT_LOG_UPDATE') "
           "f:SetScript('OnEvent', function() logUpdates = logUpdates + 1 end)");
    constexpr uint64_t kInviter = 0x0000000000000901ull, kJoiner = 0x0000000000000902ull;
    const auto log = [&] {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::MSG_GUILD_EVENT_LOG_QUERY));
        p.writeUInt8(2);
        p.writeUInt8(1);            // invite: two players
        p.writeUInt64(kInviter);
        p.writeUInt64(kJoiner);
        p.writeUInt32(60);
        p.writeUInt8(2);            // join: one
        p.writeUInt64(kJoiner);
        p.writeUInt32(30);
        s.receive(p);
    };
    const auto name = [&](uint64_t guid, const char* text) {
        wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
        answer.writePackedGuid(guid);
        answer.writeUInt8(0);
        answer.writeString(text);
        answer.writeString("");
        for (int i = 0; i < 4; ++i) answer.writeUInt8(i == 0 ? 2 : 0);
        s.receive(answer);
    };
    log();
    CHECK(ui.is("logUpdates == 0"));   // three names missing
    name(kInviter, "Anna");
    CHECK(ui.is("logUpdates == 0"));
    name(kJoiner, "Bert");             // answers both of its entries
    CHECK(ui.is("logUpdates == 1"));
    CHECK(ui.is("GetNumGuildEvents() == 2"));
    // Every name known: at once.
    log();
    CHECK(ui.is("logUpdates == 2"));
}

// CloseTrade: PLAYER_TRADE_MONEY unless the last window closed on a completed
// trade, an open window ended here with TRADE_CLOSED, and CMSG_CANCEL_TRADE in
// every case. CancelTrade is that packet alone, whatever the
// state.
TEST_CASE("CloseTrade and CancelTrade send the cancel whatever the state", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("seen = {} local f = CreateFrame('Frame') "
           "for _, e in ipairs({'TRADE_CLOSED', 'PLAYER_TRADE_MONEY'}) do f:RegisterEvent(e) end "
           "f:SetScript('OnEvent', function(self, event) seen[#seen + 1] = event end)");
    const auto status = [&](uint32_t code, bool withWord) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_TRADE_STATUS));
        p.writeUInt32(code);
        if (withWord) p.writeUInt32(0);
        s.receive(p);
    };
    const auto cancels = [&] { return s.sent().of(Opcode::CMSG_CANCEL_TRADE).size(); };
    // No trade at all.
    ui.run("CancelTrade()");
    CHECK(cancels() == 1);
    ui.run("CloseTrade()");
    CHECK(cancels() == 2);
    CHECK(ui.is("#seen == 1 and seen[1] == 'PLAYER_TRADE_MONEY'"));
    // An open window is ended here.
    status(2, true);
    ui.run("seen = {} CloseTrade()");
    CHECK(cancels() == 3);
    CHECK(ui.is("#seen == 2 and seen[1] == 'PLAYER_TRADE_MONEY' and seen[2] == 'TRADE_CLOSED'"));
    CHECK(ui.is("not seen[3]"));
    // A completed trade: its window's OnHide gives no PLAYER_TRADE_MONEY. The
    // realm's completion closes, which sends the cancel itself.
    status(2, true);
    status(8, false);
    CHECK(cancels() == 4);
    ui.run("seen = {} CloseTrade()");
    CHECK(cancels() == 5);
    CHECK(ui.is("#seen == 0"));
    // The realm's cancel (3) and a failed trade (12) close the same way, with
    // or without a window.
    status(3, false);
    CHECK(cancels() == 6);
    status(2, true);
    status(3, false);
    CHECK(cancels() == 7);
    status(2, true);
    {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_TRADE_STATUS));
        p.writeUInt32(12);
        p.writeUInt32(0);
        p.writeUInt8(0);
        p.writeUInt32(0);
        s.receive(p);
    }
    CHECK(cancels() == 8);
}

// BeginTrade and AcceptGuild the client send their one packet
// whatever the state, and nothing beside it.
TEST_CASE("BeginTrade and AcceptGuild send their packet alone", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    ui.run("BeginTrade()");
    CHECK(s.sent().of(Opcode::CMSG_BEGIN_TRADE).size() == 1);
    ui.run("AcceptGuild()");
    CHECK(s.sent().of(Opcode::CMSG_GUILD_ACCEPT).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_GUILD_ROSTER).empty());
}

// LeaveParty the client sends CMSG_GROUP_DISBAND and keeps the group until the
// realm answers; SMSG_GROUP_DESTROYED then empties it with ERR_GROUP_DISBANDED.
TEST_CASE("LeaveParty waits for the realm's answer", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    wowee::network::Packet g(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    g.writeUInt8(0);
    for (int i = 0; i < 3; ++i) g.writeUInt8(0);
    g.writeUInt64(0x1234);
    g.writeUInt32(1);
    g.writeUInt32(1);
    g.writeString("Nah");
    g.writeUInt64(0x1001);
    g.writeUInt8(1);
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt64(Session::kPlayerGuid);
    for (int i = 0; i < 12; ++i) g.writeUInt8(0);
    s.receive(g);
    REQUIRE(ui.is("GetNumPartyMembers() == 1"));
    ui.run("LeaveParty()");
    CHECK(s.sent().of(Opcode::CMSG_GROUP_DISBAND).size() == 1);
    CHECK(ui.is("GetNumPartyMembers() == 1"));
    s.receive(wowee::network::Packet(wowee::game::wireOpcode(Opcode::SMSG_GROUP_DESTROYED)));
    CHECK(ui.is("GetNumPartyMembers() == 0"));
}

// Dismount: CMSG_CANCEL_MOUNT_AURA, but nothing on a flight path
// (UNIT_FLAG_TAXI_FLIGHT).
TEST_CASE("Dismount does nothing on a flight path", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::UNIT_FIELD_FLAGS, 0x00100000}});
    s.setConnected(true);
    Interface ui(s);
    ui.run("Dismount()");
    CHECK(s.sent().of(Opcode::CMSG_CANCEL_MOUNT_AURA).empty());
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_FLAGS, 0}}));
    ui.run("Dismount()");
    CHECK(s.sent().of(Opcode::CMSG_CANCEL_MOUNT_AURA).size() == 1);
}

// StartDuel casts the duel spell through the ordinary cast, at the player it
// names; no one named, nothing.
TEST_CASE("StartDuel casts the duel spell at the player", "[replay][interface]") {
    constexpr uint64_t kOther = 0x0000000000000777ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    s.receive(UpdateObject().create(kOther, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    ui.run("StartDuel('target')");
    CHECK(s.sent().of(Opcode::CMSG_CAST_SPELL).empty());
    s.handler().setTarget(kOther);
    ui.run("StartDuel('target')");
    const auto casts = s.sent().of(Opcode::CMSG_CAST_SPELL);
    REQUIRE(casts.size() == 1);
    auto p = casts.front();
    p.setReadPos(1);
    CHECK(p.readUInt32() == 7266);
}

// T542 (user decision): a creature may be challenged only when it is an NPCBot,
// told by the player race in its UNIT_FIELD_BYTES_0; any other creature is no
// unit for StartDuel, as the client treats every creature (mask 0x10).
TEST_CASE("StartDuel challenges a bot but no other creature (T542)", "[replay][interface]") {
    constexpr uint64_t kGuard = 0xF1300003F1D00001ull;
    constexpr uint64_t kBot = 0xF13008F19E0032B1ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    s.receive(UpdateObject().create(kGuard, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_FIELD_BYTES_0, 1u << 8}}));
    s.receive(UpdateObject().create(kBot, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_FIELD_BYTES_0, (3u << 8) | 10u}}));
    s.handler().setTarget(kGuard);
    ui.run("StartDuel('target')");
    CHECK(s.sent().of(Opcode::CMSG_CAST_SPELL).empty());
    s.handler().setTarget(kBot);
    ui.run("StartDuel('target')");
    REQUIRE(s.sent().of(Opcode::CMSG_CAST_SPELL).size() == 1);
    auto p = s.sent().of(Opcode::CMSG_CAST_SPELL).front();
    p.setReadPos(1);
    CHECK(p.readUInt32() == 7266);
}

// T550: a cast at a game object goes out as any cast, which gets the player
// down first - a node mined from the mount.
TEST_CASE("a cast at a game object gets the player down first (T550)", "[replay][interface]") {
    constexpr uint64_t kNode = 0xF110000000000321ull;
    constexpr uint32_t kMining = 2575;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::UNIT_FIELD_MOUNTDISPLAYID, 2404}});
    s.setConnected(true);
    s.handler().spellNameCacheRef()[kMining].name = "Mining";
    REQUIRE(s.handler().isMounted());
    Interface ui(s);
    ui.run("sent = {} local f = CreateFrame('Frame') f:RegisterEvent('UNIT_SPELLCAST_SENT') "
           "f:SetScript('OnEvent', function(self, e, u, name, rank, target) "
           "sent[#sent + 1] = u .. '/' .. name .. '/' .. tostring(target) end)");
    REQUIRE(s.handler().getSpellHandler()->castAtGameObject(kMining, kNode));
    const auto& sent = s.sent();
    const auto down = sent.of(Opcode::CMSG_CANCEL_MOUNT_AURA);
    const auto casts = sent.of(Opcode::CMSG_CAST_SPELL);
    CHECK(down.size() == 1);
    REQUIRE(casts.size() == 1);
    // T621: the cast's own count (never 0) and UNIT_SPELLCAST_SENT naming the
    // object (an unknown one is UNKNOWNOBJECT, not empty).
    auto p = casts.front();
    p.setReadPos(0);
    CHECK(p.readUInt8() != 0);
    CHECK(p.readUInt32() == kMining);
    CHECK(ui.is("#sent == 1 and sent[1]:match('^player/Mining/') ~= nil and not sent[1]:match('/$')"));
}

namespace {
// SMSG_AURA_UPDATE(_ALL) for one of the player's own auras: positive (0x10),
// no caster guid (0x08), the first effect (0x01).
void giveOwnAura(Session& s, uint8_t slot, uint32_t spell, Opcode op = Opcode::SMSG_AURA_UPDATE) {
    wowee::network::Packet p(wowee::game::wireOpcode(op));
    p.writePackedGuid(Session::kPlayerGuid);
    p.writeUInt8(slot);
    p.writeUInt32(spell);
    p.writeUInt8(0x10 | 0x08 | 0x01);
    p.writeUInt8(80);
    p.writeUInt8(0);
    s.receive(p);
}
void learnSpells(Session& s, const std::vector<uint32_t>& ids) {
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
constexpr uint32_t kDreadsteed = 23161, kDreadsteedCreature = 14505, kFelArmor = 28176, kFindMinerals = 2580;
// Spell.dbc's rows as far as these tests read them.
void mountRows(Session& s) {
    auto& cache = s.handler().spellNameCacheRef();
    auto& steed = cache[kDreadsteed];
    steed.name = "Schreckensross";
    steed.effectIds[0] = 6;
    steed.effectAuraIds[0] = 78;
    steed.effectMiscValues[0] = kDreadsteedCreature;
    auto& armor = cache[kFelArmor];
    armor.name = "Teufelsruestung";
    armor.effectIds[0] = 6;
    armor.effectAuraIds[0] = 135;
    auto& minerals = cache[kFindMinerals];
    minerals.name = "Mineraliensuche";
    minerals.attr = 0x01000000;
    minerals.effectIds[0] = 6;
    minerals.effectAuraIds[0] = 45;
}
}  // namespace

// Neither cast route asks whether the spell's aura is already on the
// player (the in-effect test calls a buff with no ActiveIconID never in
// effect): a buff renewed in the saddle gets the
// player down and is cast in the same press; a spell castable while mounted
// (Attributes 0x01000000) is cast with the player left up.
TEST_CASE("a buff already carried is cast from the saddle, not only a dismount", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::UNIT_FIELD_MOUNTDISPLAYID, 2404}});
    s.setConnected(true);
    mountRows(s);
    learnSpells(s, {kDreadsteed, kFelArmor, kFindMinerals});
    giveOwnAura(s, 0, kDreadsteed, Opcode::SMSG_AURA_UPDATE_ALL);
    giveOwnAura(s, 1, kFelArmor);
    giveOwnAura(s, 2, kFindMinerals);
    auto& gh = s.handler();
    REQUIRE(gh.isMounted());
    REQUIRE(gh.playerCarriesAura(kFelArmor));
    // The tracking menu's cast: stays up.
    gh.castSpell(kFindMinerals, 0);
    CHECK(s.sent().of(Opcode::CMSG_CANCEL_MOUNT_AURA).empty());
    CHECK(s.sent().of(Opcode::CMSG_CAST_SPELL).size() == 1);
    // /cast of the armour: not in effect, so cast - down first.
    gh.useSpell(kFelArmor, 0);
    CHECK(s.sent().of(Opcode::CMSG_CANCEL_MOUNT_AURA).size() == 1);
    const auto casts = s.sent().of(Opcode::CMSG_CAST_SPELL);
    REQUIRE(casts.size() == 2);
    auto p = casts.back();
    p.setReadPos(1);
    CHECK(p.readUInt32() == kFelArmor);
}

// The mount ridden, pressed, gets the player down and is not cast again -
// also after a login already mounted, where no cast of the player's own
// named it: the aura's positive flag (0x10) in the aura packet does. A
// mount of the same creature is the same mount; an item that casts it
// asks the same.
TEST_CASE("the mount ridden dismounts from its button after a login mounted", "[replay][interface]") {
    constexpr uint64_t kReins = 0x4000000000000B44ull;
    for (const bool fromItem : {false, true}) {
        Session s;
        s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                       {UF::UNIT_FIELD_MOUNTDISPLAYID, 2404}});
        s.setConnected(true);
        mountRows(s);
        learnSpells(s, {kDreadsteed, kFelArmor});
        // Logged in mounted: the armour's aura arrives after the mount's, so
        // the client's guess at the mount spell is no help.
        giveOwnAura(s, 0, kDreadsteed, Opcode::SMSG_AURA_UPDATE_ALL);
        giveOwnAura(s, 1, kFelArmor);
        auto& gh = s.handler();
        REQUIRE(gh.isMounted());
        REQUIRE(gh.formSpellInEffect(kDreadsteed));
        CHECK_FALSE(gh.formSpellInEffect(kFelArmor));
        if (fromItem) {
            // The same mount from an item in the bags.
            carryForAuction(s, 0, kReins, 13086, 1);
            auto& info = gh.itemInfoCacheRef()[13086];
            info.spells[0].spellId = kDreadsteed;
            info.spells[0].spellTrigger = 0;
            Interface ui(s);
            ui.run("UseContainerItem(0, 1)");
            CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).empty());
        } else {
            gh.useSpell(kDreadsteed, 0);
        }
        CHECK(s.sent().of(Opcode::CMSG_CANCEL_MOUNT_AURA).size() == 1);
        CHECK(s.sent().of(Opcode::CMSG_CAST_SPELL).empty());
        CHECK_FALSE(gh.isMounted());
    }
}

// ClosePetitionVendor shuts the arena registrar only, with
// PETITION_VENDOR_CLOSED; CloseGuildRegistrar the guild one, with
// GUILD_REGISTRAR_CLOSED. Neither closes the other's window.
TEST_CASE("each registrar close shuts its own window", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    ui.run("seen = '' local f = CreateFrame('Frame') f:RegisterEvent('PETITION_VENDOR_CLOSED') "
           "f:RegisterEvent('GUILD_REGISTRAR_CLOSED') f:SetScript('OnEvent', function(_, e) seen = seen .. e .. ';' end)");
    // FIXER CL: a window only for a registrar in sight, which
    // one by its NPC flags (0x40000 | 0x80000 the guild's).
    const auto offer = [&](uint32_t itemId, uint64_t npc = 0xF130000000000777ull) {
        if (npc != 0xF130000000000778ull)
            s.receive(UpdateObject().create(npc, wowee::game::ObjectType::UNIT,
                                            {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                                             {UF::UNIT_NPC_FLAGS, itemId == 5863 ? 0xC0000u : 0x40000u}}, false));
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PETITION_SHOWLIST));
        p.writeUInt64(npc);
        p.writeUInt8(1);
        for (uint32_t v : {1u, itemId, 16161u, 1000u, 0u, 9u}) p.writeUInt32(v);
        s.receive(p);
    };
    offer(5863, 0xF130000000000778ull);        // a registrar not in sight: nothing
    CHECK_FALSE(s.handler().hasPetitionShowlist());
    offer(5863);                               // a guild charter: the guild registrar
    ui.run("ClosePetitionVendor()");
    CHECK(ui.is("seen == ''"));
    CHECK(s.handler().hasPetitionShowlist());
    ui.run("CloseGuildRegistrar()");
    CHECK(ui.is("seen == 'GUILD_REGISTRAR_CLOSED;'"));
    CHECK_FALSE(s.handler().hasPetitionShowlist());
    offer(23560, 0xF130000000000779ull);       // an arena charter
    ui.run("CloseGuildRegistrar()");
    CHECK(ui.is("seen == 'GUILD_REGISTRAR_CLOSED;'"));
    ui.run("ClosePetitionVendor()");
    CHECK(ui.is("seen == 'GUILD_REGISTRAR_CLOSED;PETITION_VENDOR_CLOSED;'"));
    CHECK_FALSE(s.handler().hasPetitionShowlist());
}

// The arena registrar's window empties the charter slot and says
// PETITION_VENDOR_UPDATE before PETITION_VENDOR_SHOW, every time it is shown;
// the guild registrar's says GUILD_REGISTRAR_SHOW alone.
TEST_CASE("a petition vendor's show empties its charter slot first", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    ui.run("seen = '' local f = CreateFrame('Frame') f:RegisterEvent('PETITION_VENDOR_UPDATE') "
           "f:RegisterEvent('PETITION_VENDOR_SHOW') f:RegisterEvent('GUILD_REGISTRAR_SHOW') "
           "f:SetScript('OnEvent', function(_, e) seen = seen .. e .. ';' end)");
    const auto offer = [&](uint32_t itemId, uint64_t npc) {
        s.receive(UpdateObject().create(npc, wowee::game::ObjectType::UNIT,
                                        {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                                         {UF::UNIT_NPC_FLAGS, itemId == 5863 ? 0xC0000u : 0x40000u}}, false));
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PETITION_SHOWLIST));
        p.writeUInt64(npc);
        p.writeUInt8(1);
        for (uint32_t v : {1u, itemId, 16161u, 1000u, 0u, 9u}) p.writeUInt32(v);
        s.receive(p);
    };
    const uint32_t before = s.handler().petitionVendorShows();
    offer(23560, 0xF130000000000779ull);
    CHECK(ui.is("seen == 'PETITION_VENDOR_UPDATE;PETITION_VENDOR_SHOW;'"));
    offer(23560, 0xF130000000000779ull);       // the same vendor again: emptied again
    CHECK(ui.is("seen == 'PETITION_VENDOR_UPDATE;PETITION_VENDOR_SHOW;PETITION_VENDOR_UPDATE;PETITION_VENDOR_SHOW;'"));
    CHECK(s.handler().petitionVendorShows() == before + 2);
    ui.run("seen = ''");
    offer(5863, 0xF130000000000777ull);
    CHECK(ui.is("seen == 'GUILD_REGISTRAR_SHOW;'"));
    CHECK(s.handler().petitionVendorShows() == before + 2);
}

// Asked by RepopMe and UseSoulstone: an active aura of type 314
// (PREVENT_RESURRECTION) refuses with SPELL_FAILED_CUSTOM_ERROR_<misc> through
// ERR_SPELL_FAILED_S, unless the self-resurrect spell has AttributesEx7
// 0x08000000.
TEST_CASE("a prevent-resurrection aura refuses RepopMe", "[replay][interface]") {
    constexpr uint32_t kPrevent = 72445, kStone = 20707;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 0}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    auto& e = s.handler().spellNameCacheRef()[kPrevent];
    e.name = "No Resurrection";
    e.effectIds[2] = 6;
    e.effectAuraIds[2] = 314;
    e.effectMiscValues[2] = 42;
    s.handler().spellNameCacheRef()[kStone].name = "Soulstone Resurrection";
    ui.run("errs = {} local g = CreateFrame('Frame') g:RegisterEvent('UI_ERROR_MESSAGE') "
           "g:SetScript('OnEvent', function(_, _, m) errs[#errs + 1] = m end)");
    const auto repops = [&] { return s.sent().of(Opcode::CMSG_REPOP_REQUEST).size(); };
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_AURA_UPDATE));
    p.writePackedGuid(Session::kPlayerGuid);
    p.writeUInt8(0);
    p.writeUInt32(kPrevent);
    p.writeUInt8(0x08 | 0x04);       // effect 2 marked: bitset +0xf47 & 4
    p.writeUInt8(80);
    p.writeUInt8(0);
    s.receive(p);
    ui.run("RepopMe()");
    CHECK(repops() == 0);
    CHECK(ui.is("#errs == 1 and errs[1] == 'SPELL_FAILED_CUSTOM_ERROR_42'"));
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_SELF_RES_SPELL, kStone}}));
    ui.run("RepopMe() UseSoulstone()");     // a self-res spell without the bypass
    CHECK(repops() == 0);
    CHECK(s.sent().of(Opcode::CMSG_SELF_RES).empty());
    CHECK(ui.is("#errs == 3"));
    s.handler().spellNameCacheRef()[kStone].attrEx7 = 0x08000000;
    ui.run("RepopMe()");
    CHECK(repops() == 1);
    CHECK(ui.is("#errs == 3"));
}

// ClosePetition: someone else's charter, known and not signed, is declined
// (MSG_PETITION_DECLINE with its guid); a signed or own one is only let go.
// PETITION_CLOSED either way. SignPetition sends the slot, 1 without one.
TEST_CASE("ClosePetition declines an unsigned charter", "[replay][interface]") {
    constexpr uint64_t kOther = 0x1001, kCharter = 0x4000000000000444ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    ui.run("closed = 0 local f = CreateFrame('Frame') f:RegisterEvent('PETITION_CLOSED') "
           "f:SetScript('OnEvent', function() closed = closed + 1 end)");
    const auto show = [&](uint64_t owner) {
        wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_PETITION_SHOW_SIGNATURES));
        list.writeUInt64(kCharter);
        list.writeUInt64(owner);
        list.writeUInt32(77);
        list.writeUInt8(0);
        s.receive(list);
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PETITION_QUERY_RESPONSE));
        p.writeUInt32(77);
        p.writeUInt64(owner);
        p.writeString("The Seven");
        writeCharterRest(p, {});
        s.receive(p);
    };
    const auto declines = [&] { return s.sent().of(Opcode::MSG_PETITION_DECLINE); };
    show(kOther);
    ui.run("ClosePetition()");
    REQUIRE(declines().size() == 1);
    CHECK(declines()[0].readUInt64() == kCharter);
    CHECK(ui.is("closed == 1"));
    ui.run("ClosePetition()");          // nothing shown any more
    CHECK(declines().size() == 1);
    CHECK(ui.is("closed == 1"));
    show(kOther);
    ui.run("SignPetition() ClosePetition()");
    auto signs = s.sent().of(Opcode::CMSG_PETITION_SIGN);
    REQUIRE(signs.size() == 1);
    CHECK(signs[0].readUInt64() == kCharter);
    CHECK(signs[0].readUInt8() == 1);
    CHECK(declines().size() == 1);
    CHECK(ui.is("closed == 2"));
    show(Session::kPlayerGuid);
    ui.run("ClosePetition()");
    CHECK(declines().size() == 1);
    CHECK(ui.is("closed == 3"));
    // A new charter shown closes the one before.
    show(kOther);
    show(kOther);
    CHECK(declines().size() == 2);
    CHECK(ui.is("closed == 4"));
    // Its owner's player object going away closes it too: declined,
    // PETITION_CLOSED; another player's going does not.
    s.receive(UpdateObject().create(kOther, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}}));
    s.receive(UpdateObject().create(0x1002, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}}));
    const auto destroy = [&](uint64_t guid) {
        wowee::network::Packet gone(wowee::game::wireOpcode(Opcode::SMSG_DESTROY_OBJECT));
        gone.writeUInt64(guid);
        gone.writeUInt8(0);
        s.receive(gone);
    };
    destroy(0x1002);
    CHECK(declines().size() == 2);
    CHECK(ui.is("closed == 4"));
    destroy(kOther);
    CHECK(declines().size() == 3);
    CHECK(ui.is("closed == 5"));
}

// StopTradeSkillRepeat: UPDATE_TRADESKILL_RECAST only when a repeat was set;
// nothing without one.
TEST_CASE("StopTradeSkillRepeat says so only with a repeat set", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("recast = 0 local f = CreateFrame('Frame') f:RegisterEvent('UPDATE_TRADESKILL_RECAST') "
           "f:SetScript('OnEvent', function() recast = recast + 1 end)");
    ui.run("StopTradeSkillRepeat()");
    CHECK(ui.is("recast == 0"));
}

// GuildControlAddRank the client sends only below ten ranks and takes the name;
// GuildControlDelRank the client only above five; GuildControlSaveRank the
// client only for a rank the guild has. None of them asks for the roster (the
// realm's rank event does that).
TEST_CASE("guild rank edits are sent only within the rank limits", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    auto& gh = s.handler();
    wowee::game::Character self;
    self.guid = Session::kPlayerGuid;
    self.guildId = 5;
    gh.charactersRef().push_back(self);
    gh.setActiveCharacterGuid(self.guid);
    const auto roster = [&s](uint32_t ranks) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_GUILD_ROSTER));
        p.writeUInt32(0);
        p.writeString("");
        p.writeString("");
        p.writeUInt32(ranks);
        for (uint32_t r = 0; r < ranks; ++r)
            for (int i = 0; i < 14; ++i) p.writeUInt32(0);
        s.receive(p);
    };
    roster(5);
    REQUIRE(ui.is("GuildControlGetNumRanks() == 5"));
    ui.run("GuildControlDelRank()");
    CHECK(s.sent().of(Opcode::CMSG_GUILD_DEL_RANK).empty());
    ui.run("GuildControlAddRank('Ab|cffNeu\\nZweite')");
    ui.run("GuildControlAddRank('abcdefghijklmnopqrst')");
    auto added = s.sent().of(Opcode::CMSG_GUILD_ADD_RANK);
    REQUIRE(added.size() == 2);
    CHECK(added[0].readString() == "AbcffNeu");
    CHECK(added[1].readString() == "abcdefghijklmno");
    ui.run("GuildControlSetRank(6) GuildControlSaveRank('Neu')");
    CHECK(s.sent().of(Opcode::CMSG_GUILD_RANK).empty());
    ui.run("GuildControlSetRank(5) GuildControlSaveRank('Neu')");
    CHECK(s.sent().of(Opcode::CMSG_GUILD_RANK).size() == 1);

    roster(10);
    REQUIRE(ui.is("GuildControlGetNumRanks() == 10"));
    ui.run("GuildControlAddRank('Elf')");
    CHECK(s.sent().of(Opcode::CMSG_GUILD_ADD_RANK).size() == 2);
    ui.run("GuildControlDelRank()");
    CHECK(s.sent().of(Opcode::CMSG_GUILD_DEL_RANK).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_GUILD_ROSTER).empty());
}

// GetGlyphLink answers nothing at all past the six sockets or for a talent
// group the player does not have.
TEST_CASE("GetGlyphLink answers nothing out of range", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("select('#', GetGlyphLink(7)) == 0"));
    CHECK(ui.is("select('#', GetGlyphLink(0)) == 0"));
    CHECK(ui.is("select('#', GetGlyphLink(1, 3)) == 0"));
    CHECK(ui.is("not pcall(GetGlyphLink)"));
}

// T438: the client asks its handler before the unit and the cursor: a
// reagent not carried fails the cast there (SPELL_FAILED_REAGENTS with the
// item), so no CMSG_CAST_SPELL goes out and UNIT_SPELLCAST_SENT is not raised.
// With the reagent carried it is sent.
TEST_CASE("a spell whose reagent is not carried is refused before it is sent (T438)", "[replay][interface]") {
    constexpr uint32_t kEnslave = 1098, kShard = 6265;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto& spell = s.handler().spellNameCacheRef()[kEnslave];
    spell.name = "Enslave";
    spell.reagents[0] = {kShard, 1};
    wowee::network::Packet known(wowee::game::wireOpcode(Opcode::SMSG_INITIAL_SPELLS));
    known.writeUInt8(0);
    known.writeUInt16(1);
    known.writeUInt32(kEnslave);
    known.writeUInt16(0);
    known.writeUInt16(0);
    s.receive(known);
    ui.run("sent = 0 local f = CreateFrame('Frame') f:RegisterEvent('UNIT_SPELLCAST_SENT') "
           "f:SetScript('OnEvent', function() sent = sent + 1 end)");
    const auto casts = [&] { return s.sent().of(Opcode::CMSG_CAST_SPELL).size(); };
    ui.run("errs = {} local g = CreateFrame('Frame') g:RegisterEvent('UI_ERROR_MESSAGE') "
           "g:SetScript('OnEvent', function(_, _, m) errs[#errs + 1] = m end)");
    ui.run("CastSpellByID(" + std::to_string(kEnslave) + ")");
    CHECK(casts() == 0);
    CHECK(ui.is("sent == 0"));
    // The reagent is neither carried nor cached: its name is asked for and the
    // line comes with the answer - V581: nothing was said at all.
    REQUIRE(s.sent().of(Opcode::CMSG_ITEM_QUERY_SINGLE).size() >= 1);
    // The entry alone: the client's item cache writes no guid after it (its +0x44
    // flag is 0).
    CHECK(s.sent().of(Opcode::CMSG_ITEM_QUERY_SINGLE)[0].getSize() == 4);
    CHECK(ui.is("#errs == 0"));
    answerItem(s, kShard, "Soul Shard");
    CHECK(ui.is("#errs == 1"));
    CHECK(ui.is("errs[1] ~= nil and errs[1] ~= ''"));
    carryForAuction(s, 0, 0x4000000000000C41ull, kShard, 1);
    ui.run("CastSpellByID(" + std::to_string(kEnslave) + ")");
    CHECK(casts() == 1);
    // The client right after it: a spell wanting a weapon (class 2, a sword's
    // bit) with none worn fails as EQUIPPED_ITEM_CLASS, nothing sent.
    constexpr uint32_t kStrike = 12294;
    auto& strike = s.handler().spellNameCacheRef()[kStrike];
    strike.name = "Strike";
    strike.equippedItemClass = 2;
    strike.equippedItemSubClassMask = 1u << 7;
    wowee::network::Packet more(wowee::game::wireOpcode(Opcode::SMSG_INITIAL_SPELLS));
    more.writeUInt8(0);
    more.writeUInt16(1);
    more.writeUInt32(kStrike);
    more.writeUInt16(0);
    more.writeUInt16(0);
    s.receive(more);
    ui.run("CastSpellByID(" + std::to_string(kStrike) + ")");
    CHECK(casts() == 1);
    // A wand's Shoot refused for the wand it lacks starts no repeat:
    // START_AUTOREPEAT_SPELL comes as the repeat runs, not from the press (V581
    // c).
    constexpr uint32_t kShoot = 5019;
    auto& shoot = s.handler().spellNameCacheRef()[kShoot];
    shoot.name = "Shoot";
    shoot.attrEx2 = 0x20;
    shoot.equippedItemClass = 2;
    shoot.equippedItemSubClassMask = 0x80000u;
    wowee::network::Packet wand(wowee::game::wireOpcode(Opcode::SMSG_INITIAL_SPELLS));
    wand.writeUInt8(0);
    wand.writeUInt16(1);
    wand.writeUInt32(kShoot);
    wand.writeUInt16(0);
    wand.writeUInt16(0);
    s.receive(wand);
    ui.run("rep = 0 local r = CreateFrame('Frame') r:RegisterEvent('START_AUTOREPEAT_SPELL') "
           "r:SetScript('OnEvent', function() rep = rep + 1 end)");
    ui.run("CastSpellByID(" + std::to_string(kShoot) + ")");
    CHECK(casts() == 1);
    CHECK(ui.is("rep == 0"));
}

// T591: a Shoot refused at a dead target is never sent and starts no repeat;
// the next Shoot at a live one is a cast, not the stale repeat's toggle-off.
TEST_CASE("a Shoot refused at its unit starts no repeat (T591)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80},
                   {UF::UNIT_FIELD_FLAGS, 0x8}});
    auto& gh = s.handler();
    constexpr uint64_t kCorpse = 0xF1300008CC000001ull, kOgre = 0xF1300008CC000002ull;
    s.receive(UpdateObject().create(kCorpse, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 0},
                                     {UF::UNIT_FIELD_MAXHEALTH, 100},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 14}}));
    s.receive(UpdateObject().create(kOgre, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100},
                                     {UF::UNIT_FIELD_MAXHEALTH, 100},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 14}}));
    REQUIRE(gh.unitMayAttack(Session::kPlayerGuid, kOgre));
    constexpr uint32_t kShoot = 5019;
    auto& shoot = gh.spellNameCacheRef()[kShoot];
    shoot.name = "Shoot";
    shoot.attrEx2 = 0x20;
    shoot.implicitTargetsA[0] = 6;
    shoot.hasRangeRow = true;
    shoot.rangeMax[0] = shoot.rangeMax[1] = 30.0f;
    wowee::network::Packet known(wowee::game::wireOpcode(Opcode::SMSG_INITIAL_SPELLS));
    known.writeUInt8(0);
    known.writeUInt16(1);
    known.writeUInt32(kShoot);
    known.writeUInt16(0);
    known.writeUInt16(0);
    s.receive(known);
    Interface ui(s);
    ui.run("rep = 0 local r = CreateFrame('Frame') r:RegisterEvent('START_AUTOREPEAT_SPELL') "
           "r:SetScript('OnEvent', function() rep = rep + 1 end)");
    ui.run("errs = '' local g = CreateFrame('Frame') g:RegisterEvent('UI_ERROR_MESSAGE') "
           "g:SetScript('OnEvent', function(_, _, m) errs = errs .. tostring(m) .. ';' end)");
    const auto casts = [&] { return s.sent().of(Opcode::CMSG_CAST_SPELL).size(); };
    gh.setTarget(kCorpse);
    ui.run("CastSpellByID(" + std::to_string(kShoot) + ")");
    CHECK(casts() == 0);
    CHECK(ui.is("rep == 0"));
    CHECK_FALSE(gh.isAutoRepeating());
    CHECK(ui.is("errs ~= ''"));  // said, as the client says it
    ui.run("errs = ''");
    gh.setTarget(kOgre);
    ui.run("CastSpellByID(" + std::to_string(kShoot) + ")");
    CHECK(ui.is("errs == ''"));
    CHECK(casts() == 1);
    CHECK(ui.is("rep == 1"));
    CHECK(gh.isAutoRepeating());
    CHECK(s.sent().of(Opcode::CMSG_CANCEL_AUTO_REPEAT_SPELL).empty());
    // START only when the repeat spell changes - the same one again says
    // nothing, another one (any AttributesEx2 0x20 spell, not only Auto Shot
    // and Shoot) says it again; the stop says STOP once.
    gh.startAutoRepeat(kShoot);
    CHECK(ui.is("rep == 1"));
    gh.startAutoRepeat(9999);
    CHECK(ui.is("rep == 2"));
    ui.run("stops = 0 local t = CreateFrame('Frame') t:RegisterEvent('STOP_AUTOREPEAT_SPELL') "
           "t:SetScript('OnEvent', function() stops = stops + 1 end)");
    gh.stopAutoRepeat(false);
    gh.stopAutoRepeat(false);
    CHECK(ui.is("stops == 1"));
    gh.startAutoRepeat(kShoot);
    CHECK(ui.is("rep == 3"));
}

// The auto-repeat stop runs the client's handler: a Shoot sent and not yet
// answered ends with it, FAILED_QUIET; another spell's pending cast stays.
TEST_CASE("the auto-repeat stop ends its spell's pending cast", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80},
                   {UF::UNIT_FIELD_FLAGS, 0x8}});
    s.setConnected(true);
    auto& gh = s.handler();
    constexpr uint64_t kOgre = 0xF1300008CC000002ull;
    s.receive(UpdateObject().create(kOgre, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100},
                                     {UF::UNIT_FIELD_MAXHEALTH, 100},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 14}}));
    REQUIRE(gh.unitMayAttack(Session::kPlayerGuid, kOgre));
    constexpr uint32_t kShoot = 5019;
    auto& shoot = gh.spellNameCacheRef()[kShoot];
    shoot.name = "Shoot";
    shoot.attrEx2 = 0x20;
    shoot.implicitTargetsA[0] = 6;
    shoot.hasRangeRow = true;
    shoot.rangeMax[0] = shoot.rangeMax[1] = 30.0f;
    wowee::network::Packet known(wowee::game::wireOpcode(Opcode::SMSG_INITIAL_SPELLS));
    known.writeUInt8(0);
    known.writeUInt16(1);
    known.writeUInt32(kShoot);
    known.writeUInt16(0);
    known.writeUInt16(0);
    s.receive(known);
    Interface ui(s);
    ui.run("quiet = {} local f = CreateFrame('Frame') f:RegisterEvent('UNIT_SPELLCAST_FAILED_QUIET') "
           "f:SetScript('OnEvent', function(self, e, u, name) quiet[#quiet + 1] = u .. '/' .. name end)");
    gh.setTarget(kOgre);
    ui.run("CastSpellByID(" + std::to_string(kShoot) + ")");
    REQUIRE(s.sent().of(Opcode::CMSG_CAST_SPELL).size() == 1);
    REQUIRE(gh.isAutoRepeating());
    // Another spell's stop leaves the Shoot pending.
    if (auto* spells = gh.getSpellHandler()) spells->cancelCastsOfSpell(9999);
    CHECK(ui.is("#quiet == 0"));
    gh.stopAutoRepeat(true);
    CHECK(s.sent().of(Opcode::CMSG_CANCEL_AUTO_REPEAT_SPELL).size() == 1);
    CHECK(ui.is("#quiet == 1 and quiet[1] == 'player/Shoot'"));
    // Gone from the list: a second stop finds nothing.
    if (auto* spells = gh.getSpellHandler()) spells->cancelCastsOfSpell(kShoot);
    CHECK(ui.is("#quiet == 1"));
}

// ReplaceTradeEnchant sends the waiting spell at the trade slot, then ends it
// on the client's side: the client's handler - FAILED_QUIET for the player, no
// CMSG_CANCEL_CAST.
TEST_CASE("ReplaceTradeEnchant ends the cast it sent", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    auto& gh = s.handler();
    constexpr uint32_t kEnchant = 13890;
    gh.spellNameCacheRef()[kEnchant].name = "Enchant";
    Interface ui(s);
    ui.run("quiet = {} sent = 0 local f = CreateFrame('Frame') f:RegisterEvent('UNIT_SPELLCAST_FAILED_QUIET') "
           "f:RegisterEvent('UNIT_SPELLCAST_SENT') "
           "f:SetScript('OnEvent', function(self, e, u, name) "
           "if e == 'UNIT_SPELLCAST_SENT' then sent = sent + 1 else quiet[#quiet + 1] = u .. '/' .. name end end)");
    gh.beginSpellItemTargeting(kEnchant, "Enchant");
    ui.run("ReplaceTradeEnchant()");
    REQUIRE(s.sent().of(Opcode::CMSG_CAST_SPELL).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_CANCEL_CAST).empty());
    CHECK(ui.is("#quiet == 1 and quiet[1] == 'player/Enchant'"));
    // Sent as any cast: the record's own count, UNIT_SPELLCAST_SENT, then the
    // trade slot targets.
    auto p = s.sent().of(Opcode::CMSG_CAST_SPELL).front();
    p.setReadPos(0);
    CHECK(p.readUInt8() != 0);
    CHECK(p.readUInt32() == kEnchant);
    CHECK(p.readUInt8() == 0);
    CHECK(p.readUInt32() == 0x1000u);
    CHECK(ui.is("sent == 1"));
    // Nothing waits any more: a second Yes sends nothing.
    ui.run("ReplaceTradeEnchant()");
    CHECK(s.sent().of(Opcode::CMSG_CAST_SPELL).size() == 1);
}

// ResetChatWindows: the colour table back to its defaults, then
// UPDATE_CHAT_WINDOWS and after it every type's UPDATE_CHAT_COLOR and
// UPDATE_CHAT_COLOR_NAME_BY_CLASS - no UPDATE_FLOATING_CHAT_WINDOWS (that is
// the interface scale's).
TEST_CASE("ResetChatWindows says the windows, then every chat colour", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("SetChatColorNameByClass('SAY', true) ChangeChatColor('SAY', 0, 0, 0)");
    ui.run("seq = {} say = nil sayClass = 'unset' local f = CreateFrame('Frame') "
           "f:RegisterEvent('UPDATE_CHAT_WINDOWS') f:RegisterEvent('UPDATE_FLOATING_CHAT_WINDOWS') "
           "f:RegisterEvent('UPDATE_CHAT_COLOR') f:RegisterEvent('UPDATE_CHAT_COLOR_NAME_BY_CLASS') "
           "f:SetScript('OnEvent', function(_, e, t, a) seq[#seq + 1] = e "
           "if t == 'SAY' and e == 'UPDATE_CHAT_COLOR' then say = a end "
           "if t == 'SAY' and e == 'UPDATE_CHAT_COLOR_NAME_BY_CLASS' then sayClass = a end end)");
    ui.run("ResetChatWindows()");
    CHECK(ui.is("seq[1] == 'UPDATE_CHAT_WINDOWS'"));
    CHECK(ui.is("seq[2] == 'UPDATE_CHAT_COLOR' and seq[3] == 'UPDATE_CHAT_COLOR_NAME_BY_CLASS'"));
    CHECK(ui.is("#seq == 1 + 2 * 72"));
    CHECK(ui.is("say == 1"));
    CHECK(ui.is("sayClass == nil"));
}

// Event review f2: every way out of SMSG_PET_SPELLS ends, which says
// SPELLS_CHANGED - an empty packet (no pet) and a pet's list alike.
TEST_CASE("SMSG_PET_SPELLS always ends in SPELLS_CHANGED", "[replay][interface]") {
    constexpr uint64_t kImp = 0xCD;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.receive(UpdateObject().create(kImp, wowee::game::ObjectType::UNIT, {{UF::UNIT_FIELD_HEALTH, 100}}));
    ui.run("changed = 0 local f = CreateFrame('Frame') f:RegisterEvent('SPELLS_CHANGED') "
           "f:SetScript('OnEvent', function() changed = changed + 1 end)");
    wowee::network::Packet bar(wowee::game::wireOpcode(Opcode::SMSG_PET_SPELLS));
    bar.writeUInt64(kImp);
    bar.writeUInt16(0);
    bar.writeUInt32(0);
    bar.writeUInt8(0);
    bar.writeUInt8(0);
    bar.writeUInt16(0);
    for (int i = 0; i < 10; ++i) bar.writeUInt32(0);
    bar.writeUInt8(0);
    bar.writeUInt8(0);
    s.receive(bar);
    CHECK(ui.is("changed == 1"));
    wowee::network::Packet none(wowee::game::wireOpcode(Opcode::SMSG_PET_SPELLS));
    s.receive(none);  // no pet
    CHECK(ui.is("changed == 2"));
}

// FIXER W (found in code): IsSpellKnown(id, isPet) also finds a spell on a slot
// of the pet's bar that its book lacks.
TEST_CASE("IsSpellKnown of the pet sees its bar", "[replay][interface]") {
    constexpr uint64_t kImp = 0xCD;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.receive(UpdateObject().create(kImp, wowee::game::ObjectType::UNIT, {{UF::UNIT_FIELD_HEALTH, 100}}));
    wowee::network::Packet bar(wowee::game::wireOpcode(Opcode::SMSG_PET_SPELLS));
    bar.writeUInt64(kImp);
    bar.writeUInt16(0);
    bar.writeUInt32(0);
    bar.writeUInt8(0);
    bar.writeUInt8(0);
    bar.writeUInt16(0);
    for (int i = 0; i < 10; ++i) bar.writeUInt32(i == 0 ? 0x07000002u : i == 4 ? (0x81000000u | 3110u) : 0u);
    bar.writeUInt8(0);
    bar.writeUInt8(0);
    s.receive(bar);
    CHECK(ui.is("IsSpellKnown(3110, true) == true"));
    CHECK(ui.is("IsSpellKnown(3110) == false"));
    CHECK(ui.is("IsSpellKnown(2, true) == false"));
}

// FIXER W (found in code): HasFullControl answers nil while the player looks
// through another's eyes - the player's +0x1858 0x1, set as CMSG_FAR_SIGHT 1
// goes.
TEST_CASE("HasFullControl is nil while looking through another", "[replay][interface]") {
    constexpr uint64_t kEye = 0xAB;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("HasFullControl() == 1"));
    s.receive(UpdateObject().create(kEye, wowee::game::ObjectType::UNIT, {{UF::UNIT_FIELD_HEALTH, 100}}));
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FARSIGHT, static_cast<uint32_t>(kEye)}}));
    REQUIRE(s.sent().of(Opcode::CMSG_FAR_SIGHT).size() == 1);
    CHECK(ui.is("HasFullControl() == nil"));
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FARSIGHT, 0u}}));
    CHECK(ui.is("HasFullControl() == 1"));
}

// FIXER W (found in code): a member out of view is in a vehicle by its stats'
// status 0x200.
TEST_CASE("UnitInVehicle answers a member out of view by its status", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::network::Packet g(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    g.writeUInt8(0);
    for (int i = 0; i < 3; ++i) g.writeUInt8(0);
    g.writeUInt64(0x1234);
    g.writeUInt32(1);
    g.writeUInt32(1);
    g.writeString("Achiles");
    g.writeUInt64(0x1001);
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt8(0);
    g.writeUInt64(Session::kPlayerGuid);
    for (int i = 0; i < 12; ++i) g.writeUInt8(0);
    s.receive(g);
    const auto status = [&](uint16_t flags) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_PARTY_MEMBER_STATS));
        p.writePackedGuid(0x1001);
        p.writeUInt32(0x0001);
        p.writeUInt16(flags);
        s.receive(p);
    };
    status(0x0001);
    REQUIRE(ui.is("UnitGUID('party1') ~= nil"));
    CHECK(ui.is("UnitInVehicle('party1') == nil and UnitUsingVehicle('party1') == nil"));
    status(0x0001 | 0x0200);
    CHECK(ui.is("UnitInVehicle('party1') == 1 and UnitUsingVehicle('party1') == 1"));
}

// T403: CHANNEL_ROSTER_UPDATE / CHANNEL_COUNT_UPDATE name the channel's row in
// the pane, headers counted - ChannelRoster_Update reads
// GetChannelDisplayInfo(id) of it. They carried the channel's number.
TEST_CASE("the roster events name the channel's row in the pane (T403)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const auto joined = [&](const std::string& name) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CHANNEL_NOTIFY));
        p.writeUInt8(0x02);
        p.writeString(name);
        p.writeUInt8(0);
        p.writeUInt32(0);
        p.writeUInt32(0);
        s.receive(p);
    };
    ui.run("JoinChannelByName('alpha') JoinChannelByName('beta')");
    joined("alpha");
    joined("beta");
    ui.run("seen = {} local f = CreateFrame('Frame') f:RegisterEvent('CHANNEL_ROSTER_UPDATE') "
           "f:RegisterEvent('CHANNEL_COUNT_UPDATE') "
           "f:SetScript('OnEvent', function(self, event, id, count) seen[#seen + 1] = event .. ' ' .. tostring(id) end)");
    REQUIRE(ui.is("GetChannelDisplayInfo(5) == 'beta'"));
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_CHANNEL_LIST));
    list.writeUInt8(1);
    list.writeString("beta");
    list.writeUInt8(0);
    list.writeUInt32(0);
    s.receive(list);
    // The count's first.
    CHECK(ui.is("#seen == 2 and seen[1] == 'CHANNEL_COUNT_UPDATE 5' and seen[2] == 'CHANNEL_ROSTER_UPDATE 5'"));
}

// A /chatwho list (byte 0) is printed only once every member's name is
// answered, and a member the realm has no name for is left out; before,
// "(unknown)" was printed at once.
TEST_CASE("a channel's member list waits for its names before it is printed", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("JoinChannelByName('alpha')");
    {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CHANNEL_NOTIFY));
        p.writeUInt8(0x02);
        p.writeString("alpha");
        p.writeUInt8(0);
        p.writeUInt32(0);
        p.writeUInt32(0);
        s.receive(p);
    }
    const auto lines = [&] {
        size_t n = 0;
        for (const auto& m : s.handler().getChatHistory()) n += m.type == wowee::game::ChatType::CHANNEL_LIST;
        return n;
    };
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_CHANNEL_LIST));
    list.writeUInt8(0);
    list.writeString("alpha");
    list.writeUInt8(0);
    list.writeUInt32(2);
    list.writeUInt64(0x51);
    list.writeUInt8(0x01);
    list.writeUInt64(0x52);
    list.writeUInt8(0x00);
    s.receive(list);
    CHECK(lines() == 0);
    const auto answer = [&](uint64_t guid, const char* name) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
        p.writePackedGuid(guid);
        if (!name) {
            p.writeUInt8(1);
        } else {
            p.writeUInt8(0);
            p.writeString(name);
            p.writeString("");
            for (int i = 0; i < 3; ++i) p.writeUInt8(1);
            p.writeUInt8(0);
        }
        s.receive(p);
    };
    answer(0x52, nullptr);   // not found: answered all the same
    CHECK(lines() == 0);
    answer(0x51, "Aona");
    REQUIRE(lines() == 1);
    CHECK(s.handler().getChatHistory().back().message == "*Aona");
}

// A member's flags changing says, for a known name, SET_/UNSET_MODERATOR (2),
// _VOICE (4), _SPEAK (0x10) as CHANNEL_NOTICE_USER lines; an unknown name says
// nothing.
TEST_CASE("a channel member's mode change is said per flag", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("words = {} local f = CreateFrame('Frame') f:RegisterEvent('CHAT_MSG_CHANNEL_NOTICE_USER') "
           "f:SetScript('OnEvent', function(self, e, word, who) words[#words + 1] = word .. ' ' .. who end)");
    const auto mode = [&](uint64_t guid, uint8_t was, uint8_t now) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CHANNEL_NOTIFY));
        p.writeUInt8(0x0C);
        p.writeString("alpha");
        p.writeUInt64(guid);
        p.writeUInt8(was);
        p.writeUInt8(now);
        s.receive(p);
    };
    mode(0x61, 0x00, 0x02);
    CHECK(ui.is("#words == 0"));
    wowee::network::Packet name(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
    name.writePackedGuid(0x61);
    name.writeUInt8(0);
    name.writeString("Aona");
    name.writeString("");
    for (int i = 0; i < 3; ++i) name.writeUInt8(1);
    name.writeUInt8(0);
    s.receive(name);
    mode(0x61, 0x02 | 0x10, 0x04 | 0x10);
    CHECK(ui.is("#words == 2 and words[1] == 'UNSET_MODERATOR Aona' and words[2] == 'SET_VOICE Aona'"));
}

// A member joining, leaving or changing is heard only for the channel the pane
// shows; before, every channel's roster took them, so a channel never shown
// counted the one joiner as all its members.
TEST_CASE("member changes are heard only for the channel the pane shows", "[replay][interface]") {
    Session s;
    s.setConnected(true);
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    auto* chat = s.handler().getChatHandler();
    REQUIRE(chat != nullptr);
    const auto userlist = [&](Opcode op, const char* channel, uint64_t guid) {
        wowee::network::Packet p(wowee::game::wireOpcode(op));
        p.writeUInt64(guid);
        if (op != Opcode::SMSG_USERLIST_REMOVE) p.writeUInt8(0x00);
        p.writeUInt8(0x18);
        p.writeUInt32(1);
        p.writeString(channel);
        s.receive(p);
    };
    userlist(Opcode::SMSG_USERLIST_ADD, "Handel", 0x51);
    CHECK(s.handler().getChannelRoster("Handel").empty());

    chat->displayChannelRoster("Handel");
    chat->displayChannelRoster("handel");   // the one it shows: not asked again
    CHECK(s.sent().of(Opcode::CMSG_CHANNEL_DISPLAY_LIST).size() == 1);
    userlist(Opcode::SMSG_USERLIST_ADD, "HANDEL", 0x51);
    userlist(Opcode::SMSG_USERLIST_ADD, "Allgemein", 0x52);
    CHECK(s.handler().getChannelRoster("HANDEL").size() == 1);
    CHECK(s.handler().getChannelRoster("Allgemein").empty());
    userlist(Opcode::SMSG_USERLIST_REMOVE, "HANDEL", 0x51);
    CHECK(s.handler().getChannelRoster("HANDEL").empty());

    chat->displayChannelRoster("Allgemein");
    CHECK(s.sent().of(Opcode::CMSG_CHANNEL_DISPLAY_LIST).size() == 2);
    CHECK_FALSE(chat->isDisplayedChannel("Handel"));
    CHECK(chat->isDisplayedChannel("allgemein"));
}

// T404: GetBarberShopStyleInfo(4) answers nothing for a race without skin
// styles, as SetNextBarberShopStyle(4) does.
TEST_CASE("the barber's skin row is nothing for a race without one (T404)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    bool skins = false;
    wowee::addons::LuaServices services;
    services.getBarberStyleInfo = [](int, std::string& name, std::string& description, uint32_t& cost,
                                     bool& isCurrent) {
        name = "Current";
        description.clear();
        cost = 111173;
        isCurrent = true;
        return true;
    };
    services.barberCanAlterSkin = [&] { return skins; };
    ui.engine.setLuaServices(services);
    // Out of the chair: nothing, not even the usage line.
    CHECK(ui.is("select('#', GetBarberShopStyleInfo(3)) == 0"));
    CHECK(ui.is("pcall(GetBarberShopStyleInfo, 'x') == true"));
    {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ENABLE_BARBER_SHOP));
        s.receive(p);
    }
    REQUIRE(s.handler().isBarberShopOpen());
    CHECK(ui.is("select('#', GetBarberShopStyleInfo(4)) == 0"));
    CHECK(ui.is("select('#', GetBarberShopStyleInfo(3)) == 4"));
    // Rounded, 1 to 4, and a non-number is the usage line.
    CHECK(ui.is("select('#', GetBarberShopStyleInfo(2.6)) == 4"));
    CHECK(ui.is("select('#', GetBarberShopStyleInfo(0.4)) == 0"));
    CHECK(ui.is("select('#', GetBarberShopStyleInfo(5)) == 0"));
    CHECK(ui.is("select(2, pcall(GetBarberShopStyleInfo, 'x')):find('Usage: GetBarberShopInfo%(type%)') ~= nil"));
    skins = true;
    CHECK(ui.is("select('#', GetBarberShopStyleInfo(4)) == 4"));
}

// T461: SetNextBarberShopStyle(type[, backward]): no second argument steps
// forward (the Next arrow), a true one back (Prev's 1).
TEST_CASE("the barber's second argument steps backward (T461)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    std::vector<std::pair<int, int>> steps;
    wowee::addons::LuaServices services;
    services.setNextBarberStyle = [&](int selector, int direction) { steps.emplace_back(selector, direction); };
    ui.engine.setLuaServices(services);
    ui.run("SetNextBarberShopStyle(1) SetNextBarberShopStyle(2, 1) SetNextBarberShopStyle(3, nil)"
           " SetNextBarberShopStyle(1, false) SetNextBarberShopStyle(2, 0)");
    REQUIRE(steps.size() == 5);
    CHECK(steps[0] == std::make_pair(1, 1));
    CHECK(steps[1] == std::make_pair(2, -1));
    CHECK(steps[2] == std::make_pair(3, 1));
    CHECK(steps[3] == std::make_pair(1, 1));
    CHECK(steps[4] == std::make_pair(2, 1));
}

// FIXER X (W's open item): IsUsableAction's slot test lets a slot that casts
// nothing - a macro showing no spell, an item without a use spell, an equipment
// set - be used only while the player has control of itself; an equipment set
// also wants the manager on, its items unlocked, and is usable on a taxi as it
// stands. A macro the slot names that is gone is (nil, nil). All of these were
// (1, nil) whatever the state.
TEST_CASE("a slot casting nothing is usable only in control", "[replay][interface]") {
    using wowee::game::ActionBarSlot;
    constexpr uint64_t kCloth = 0x4000000000000C21ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto& gh = s.handler();
    carryForAuction(s, 0, kCloth, 2589, 5);
    gh.setMacroMeta(1, "Hi", "");
    gh.setMacroText(1, "/say hi");
    gh.setActionBarSlot(0, ActionBarSlot::MACRO, 1);
    gh.setActionBarSlot(1, ActionBarSlot::ITEM, 2589);
    gh.setActionBarSlot(2, ActionBarSlot::MACRO, 7);   // no macro 7
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_EQUIPMENT_SET_LIST));
    list.writeUInt32(1);
    list.writePackedGuid(0x70);
    list.writeUInt32(0);
    list.writeString("Tank");
    list.writeString("INV_Shield_06");
    for (int slot = 0; slot < 19; ++slot) list.writePackedGuid(slot == 4 ? 1 : slot == 0 ? kCloth : 0);
    s.receive(list);
    gh.setActionBarSlot(3, ActionBarSlot::EQUIPMENT_SET, 0);
    const auto control = [&](bool on) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CLIENT_CONTROL_UPDATE));
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt8(on ? 1 : 0);
        s.receive(p);
    };
    const auto usable = [&](int slot) {
        return "select('#', IsUsableAction(" + std::to_string(slot) + ")) == 2 and IsUsableAction(" +
               std::to_string(slot) + ") == 1";
    };
    const auto refused = [&](int slot) {
        const std::string n = std::to_string(slot);
        return "IsUsableAction(" + n + ") == nil and select(2, IsUsableAction(" + n + ")) == nil";
    };
    ui.run("SetCVar('equipmentManager', '0')");
    CHECK(ui.is(usable(1)));
    CHECK(ui.is(usable(2)));
    CHECK(ui.is(refused(3)));
    CHECK(ui.is(refused(4)));       // the manager is off
    ui.run("SetCVar('equipmentManager', '1')");
    CHECK(ui.is(usable(4)));
    // A set's item held on the cursor is locked.
    ui.run("ClearCursor() PickupContainerItem(0, 1)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    CHECK(ui.is(refused(4)));
    CHECK(ui.is("EquipmentSetContainsLockedItems('Tank') == true"));
    ui.run("ClearCursor()");
    CHECK(ui.is(usable(4)));
    CHECK(ui.is("EquipmentSetContainsLockedItems('Tank') == nil"));
    control(false);
    REQUIRE_FALSE(gh.isServerMovementAllowed());
    CHECK(ui.is(refused(1)));
    CHECK(ui.is(refused(2)));
    CHECK(ui.is(refused(4)));
    // On a taxi the set is usable; the rest still wants the control.
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_FLAGS, 0x100000u}}));
    CHECK(ui.is(usable(4)));
    CHECK(ui.is(refused(1)));
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_FLAGS, 0u}}));
    control(true);
    CHECK(ui.is(usable(1)));
    CHECK(ui.is(usable(2)));
    CHECK(ui.is(usable(4)));
}

// T406 (FIXER X): GetInventoryItemCount answers 0 for a container - a bag on
// the bag bar showed "1" - and 1 for a slot holding nothing; a plain item its
// stack.
TEST_CASE("a bag's inventory count is no stack (T406)", "[replay][interface]") {
    using wowee::game::EquipSlot;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto& gh = s.handler();
    wowee::game::ItemDef bag;
    bag.itemId = 4500;
    bag.name = "Traveler's Backpack";
    bag.bagSlots = 16;
    bag.stackCount = 1;
    REQUIRE(gh.inventoryRef().setEquipSlot(EquipSlot::BAG1, bag));
    wowee::game::ItemDef ring;
    ring.itemId = 2589;
    ring.name = "Linen Cloth";
    ring.stackCount = 7;
    REQUIRE(gh.inventoryRef().setEquipSlot(EquipSlot::RING1, ring));
    CHECK(ui.is("GetInventoryItemCount('player', 20) == 0"));
    CHECK(ui.is("GetInventoryItemCount('player', 21) == 1"));    // nothing there
    CHECK(ui.is("GetInventoryItemCount('player', 11) == 7"));
}

// FIXER X (found in code): the action predicates read what the slot casts or
// uses, not only a bare spell or item slot. IsAttackAction is Effect[0] 78 of
// that spell; IsConsumableAction also a spell paid in reagents, and
// GetActionCount then how many casts the carried reagents pay for - a summon
// paid in shards showed no number.
TEST_CASE("the action predicates read the slot's spell", "[replay][interface]") {
    using wowee::game::ActionBarSlot;
    constexpr uint32_t kSummon = 697, kShard = 6265, kSwing = 9999;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto& gh = s.handler();
    auto& summon = gh.spellNameCacheRef()[kSummon];
    summon.name = "Summon";
    summon.reagents[0] = {kShard, 1};
    auto& swing = gh.spellNameCacheRef()[kSwing];
    swing.name = "Swing";
    swing.effectIds[0] = 78;
    carryForAuction(s, 0, 0x4000000000000C31ull, kShard, 3);
    gh.setActionBarSlot(0, ActionBarSlot::SPELL, kSummon);
    gh.setActionBarSlot(1, ActionBarSlot::SPELL, kSwing);
    CHECK(ui.is("IsConsumableAction(1) == 1"));
    CHECK(ui.is("GetActionCount(1) == 3"));
    CHECK(ui.is("IsConsumableAction(2) == nil"));
    CHECK(ui.is("IsAttackAction(2) == 1"));
    CHECK(ui.is("IsAttackAction(1) == nil"));
}

// T408 (FIXER Y): GetLFGProposal answers no value at all without a proposal;
// with one, hasResponded is the player's own row's answered flag.
// AcceptProposal/RejectProposal mark the own row answered+accepted, or drop the
// proposal, at once and fire LFG_PROPOSAL_UPDATE; GetLFGProposalMember answers
// nothing without a proposal and 'UNKNOWN' for a mask without a role bit.
TEST_CASE("a dungeon proposal answers as the client holds it (T408)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto& gh = s.handler();
    CHECK(ui.is("select('#', GetLFGProposal()) == 0"));
    CHECK(ui.is("select('#', GetLFGProposalMember(1)) == 0"));

    const auto offer = [&](uint32_t id) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_LFG_PROPOSAL_UPDATE));
        p.writeUInt32(261u | (1u << 24));   // dungeon entry (type 1)
        p.writeUInt8(0);                    // initiating
        p.writeUInt32(id);
        p.writeUInt32(0);                   // encounters done
        p.writeUInt8(0);                    // not silent
        p.writeUInt8(2);
        p.writeUInt32(0x08); for (int b : {1, 0, 0, 0, 0}) p.writeUInt8(static_cast<uint8_t>(b));
        p.writeUInt32(0x00); for (int b : {0, 0, 0, 0, 0}) p.writeUInt8(static_cast<uint8_t>(b));
        s.receive(p);
    };
    offer(77);
    REQUIRE(ui.is("select('#', GetLFGProposal()) == 12"));
    CHECK(ui.is("select(6, GetLFGProposal()) == 'DAMAGER'"));
    CHECK(ui.is("select(7, GetLFGProposal()) == false"));
    CHECK(ui.is("select(2, GetLFGProposalMember(2)) == 'UNKNOWN'"));
    CHECK(ui.is("select('#', GetLFGProposalMember(6)) == 0"));

    ui.run("updates = 0 local f = CreateFrame('Frame') f:RegisterEvent('LFG_PROPOSAL_UPDATE') "
           "f:SetScript('OnEvent', function() updates = updates + 1 end)");
    gh.lfgAcceptProposal(77, true);
    CHECK(s.sent().of(Opcode::CMSG_LFG_PROPOSAL_RESULT).size() == 1);
    CHECK(ui.is("updates == 1"));
    CHECK(ui.is("select(7, GetLFGProposal()) == true"));
    CHECK(ui.is("select(4, GetLFGProposalMember(1)) == true and select(5, GetLFGProposalMember(1)) == true"));

    offer(78);
    gh.lfgAcceptProposal(78, false);
    CHECK(ui.is("updates == 3"));   // the offer's own update, then the refusal's
    CHECK(ui.is("select('#', GetLFGProposal()) == 0"));
    CHECK(gh.getLfgProposalId() == 0);
}

// A role check that is only starting names every member who has chosen already
// (LFG_ROLE_CHECK_ROLE_CHOSEN, 0x1fe), by the name cache - an unknown name says
// nothing; a later restatement says none.
TEST_CASE("a role check as it starts names who has chosen", "[replay][interface]") {
    constexpr uint64_t kLeader = 0x0000000000000B01ull, kStranger = 0x0000000000000B02ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
    answer.writePackedGuid(kLeader);
    answer.writeUInt8(0);
    answer.writeString("Palala");
    answer.writeString("");
    for (int i = 0; i < 4; ++i) answer.writeUInt8(i == 0 ? 2 : 0);
    s.receive(answer);
    ui.run("chosen = {} local f = CreateFrame('Frame') f:RegisterEvent('LFG_ROLE_CHECK_ROLE_CHOSEN') "
           "f:SetScript('OnEvent', function(_, _, n, t, h, d) "
           "chosen[#chosen + 1] = n .. (t and 'T' or 'F') .. (h and 'T' or 'F') .. (d and 'T' or 'F') end)");
    const auto check = [&](bool starting) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_LFG_ROLE_CHECK_UPDATE));
        p.writeUInt32(2);                    // beginning
        p.writeUInt8(starting ? 1 : 0);
        p.writeUInt8(1);
        p.writeUInt32(261u | (1u << 24));
        p.writeUInt8(3);
        const auto member = [&](uint64_t guid, bool picked, uint32_t roles) {
            p.writeUInt64(guid); p.writeUInt8(picked ? 1 : 0); p.writeUInt32(roles); p.writeUInt8(80);
        };
        member(kLeader, true, 0x01 | 0x04);      // leader + healer
        member(kStranger, true, 0x02);           // name unknown
        member(Session::kPlayerGuid, false, 0);
        s.receive(p);
    };
    check(true);
    CHECK(ui.is("#chosen == 1 and chosen[1] == 'PalalaFTF'"));
    check(false);
    CHECK(ui.is("#chosen == 1"));
}

// T407 (FIXER Y): AcceptBattlefieldPort only sends; the slot stays as the realm
// last described it until its next status - a queue left from the minimap menu
// read as gone at once while the realm kept it.
TEST_CASE("leaving a battleground queue waits for the realm (T407)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto queued = bgStatus(0, kWarsongRecord, 1, 0);
    queued.writeUInt32(60000); queued.writeUInt32(1000);   // average wait, time queued
    s.receive(queued);
    REQUIRE(ui.is("GetBattlefieldStatus(1) == 'queued'"));
    ui.run("statusEvents = 0 local f = CreateFrame('Frame') f:RegisterEvent('UPDATE_BATTLEFIELD_STATUS') "
           "f:SetScript('OnEvent', function() statusEvents = statusEvents + 1 end)");
    ui.run("AcceptBattlefieldPort(1, nil)");
    REQUIRE(s.sent().of(Opcode::CMSG_BATTLEFIELD_PORT).size() == 1);
    CHECK(ui.is("GetBattlefieldStatus(1) == 'queued'"));
    CHECK(ui.is("statusEvents == 0"));
    wowee::network::Packet none(wowee::game::wireOpcode(Opcode::SMSG_BATTLEFIELD_STATUS));
    none.writeUInt32(0);
    none.writeUInt64(0);
    s.receive(none);
    CHECK(ui.is("GetBattlefieldStatus(1) == 'none'"));
    CHECK(ui.is("statusEvents >= 1"));

    // An acceptance leaves the invitation as it is too.
    s.receive(bgStatus(0, kWarsongRecord, 2, 489));
    ui.run("AcceptBattlefieldPort(1, 1)");
    CHECK(ui.is("GetBattlefieldStatus(1) == 'confirm'"));
}

// The queue clocks (FIXER BF review): the client keeps the average wait as it
// came in ms (+0x2c) and stamps the clock less the time waited (+0x30) only for
// a queued slot, zeroing both for any other state; the client answer them, the
// index rounded. GetBattlefieldStatus answers nil past the slots and "error"
// for an unknown state.
TEST_CASE("the queue clocks are the queued status's own", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto queued = bgStatus(0, kWarsongRecord, 1, 0);
    queued.writeUInt32(61234); queued.writeUInt32(1500);   // average wait, time queued (ms)
    s.receive(queued);
    REQUIRE(ui.is("GetBattlefieldStatus(1) == 'queued'"));
    CHECK(ui.is("GetBattlefieldEstimatedWaitTime(1) == 61234"));
    CHECK(ui.is("GetBattlefieldTimeWaited(1) >= 1500 and GetBattlefieldTimeWaited(1) < 61500"));
    CHECK(ui.is("GetBattlefieldEstimatedWaitTime(1.4) == 61234"));
    CHECK(ui.is("GetBattlefieldEstimatedWaitTime(1.6) == 0"));   // rounds to slot 2
    CHECK(ui.is("GetBattlefieldStatus(0.6) == 'queued'"));
    CHECK(ui.is("GetBattlefieldStatus(0) == nil and select(3, GetBattlefieldStatus(0)) == 0"));
    CHECK(ui.is("GetBattlefieldStatus(99) == nil"));
    // Invited: both clocks gone.
    s.receive(bgStatus(0, kWarsongRecord, 2, 489));
    REQUIRE(ui.is("GetBattlefieldStatus(1) == 'confirm'"));
    CHECK(ui.is("GetBattlefieldEstimatedWaitTime(1) == 0"));
    CHECK(ui.is("GetBattlefieldTimeWaited(1) == 0"));
    // An unknown state is "error", not read as a battle under way.
    s.receive(bgStatus(0, kWarsongRecord, 4, 0));
    CHECK(ui.is("GetBattlefieldStatus(1) == 'error'"));
}

// T412 (FIXER Z): GetLatestThreeSenders names each letter as the inbox does: an
// auction house by its AuctionHouse.dbc row, a creature or object by its cached
// name, a GM letter (paper 61) as GM_EMAIL_NAME - and nil when there is no
// name, never 'Auction House' or 'Unknown' in English. A slot with neither guid
// nor entry is skipped. Each letter of MSG_QUERY_NEXT_MAIL_TIME is 24 bytes;
// the last one was dropped for want of 28.
TEST_CASE("the minimap mail senders are named as the inbox names them (T412)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::network::Packet next(wowee::game::wireOpcode(Opcode::MSG_QUERY_NEXT_MAIL_TIME));
    next.writeFloat(0.0f);
    next.writeUInt32(3);
    const auto letter = [&next](uint64_t guid, uint32_t entry, uint32_t type, uint32_t paper) {
        next.writeUInt64(guid);
        next.writeUInt32(entry);
        next.writeUInt32(type);
        next.writeUInt32(paper);
        next.writeFloat(0.0f);
    };
    letter(0, 2, 2, 62);           // an auction house; no AuctionHouse.dbc here
    letter(0, 987654, 3, 41);      // a creature nobody has asked about
    letter(0x1234, 0, 0, 61);      // a GM's letter
    s.receive(next);
    CHECK(ui.is("select('#', GetLatestThreeSenders()) == 3"));
    CHECK(ui.is("select(1, GetLatestThreeSenders()) == nil"));
    CHECK(ui.is("select(2, GetLatestThreeSenders()) == nil"));
    CHECK(ui.is("select(3, GetLatestThreeSenders()) ~= nil"));
    CHECK(ui.is("select(3, GetLatestThreeSenders()) ~= 'Unknown'"));
}

// The sender name's callback: UPDATE_PENDING_MAIL at once, MAIL_INBOX_UPDATE
// queued to the frame's end.
TEST_CASE("a mail sender's name says UPDATE_PENDING_MAIL before MAIL_INBOX_UPDATE",
          "[replay][interface]") {
    constexpr uint64_t kSender = 0x0000000000000C01ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::network::Packet next(wowee::game::wireOpcode(Opcode::MSG_QUERY_NEXT_MAIL_TIME));
    next.writeFloat(0.0f);
    next.writeUInt32(1);
    next.writeUInt64(kSender);
    next.writeUInt32(0);
    next.writeUInt32(0);    // a player's letter
    next.writeUInt32(41);
    next.writeFloat(0.0f);
    s.receive(next);
    ui.run("seen = '' local f = CreateFrame('Frame') f:RegisterEvent('UPDATE_PENDING_MAIL') "
           "f:RegisterEvent('MAIL_INBOX_UPDATE') "
           "f:SetScript('OnEvent', function(_, e) seen = seen .. (e == 'UPDATE_PENDING_MAIL' and 'P' or 'I') end)");
    REQUIRE(ui.is("select(1, GetLatestThreeSenders()) == nil"));
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
    answer.writePackedGuid(kSender);
    answer.writeUInt8(0);
    answer.writeString("Palala");
    answer.writeString("");
    for (int i = 0; i < 4; ++i) answer.writeUInt8(i == 0 ? 2 : 0);
    s.receive(answer);
    CHECK(ui.is("seen == 'PI'"));
}

// 1388 -> the client's handler: an empty inbox while mail is said to be there now
// asks the next mail time again; otherwise nothing is asked.
TEST_CASE("an empty mail list while mail is waiting asks the next mail time", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::network::Packet next(wowee::game::wireOpcode(Opcode::MSG_QUERY_NEXT_MAIL_TIME));
    next.writeFloat(0.0f);   // mail there now
    next.writeUInt32(0);
    s.receive(next);
    const auto emptyList = [&]() {
        wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_MAIL_LIST_RESULT));
        list.writeUInt32(0);
        list.writeUInt8(0);
        s.receive(list);
    };
    const size_t asked = s.sent().of(Opcode::MSG_QUERY_NEXT_MAIL_TIME).size();
    emptyList();
    CHECK(s.sent().of(Opcode::MSG_QUERY_NEXT_MAIL_TIME).size() == asked + 1);
    emptyList();   // the time is unknown (-1) until the answer: nothing more
    CHECK(s.sent().of(Opcode::MSG_QUERY_NEXT_MAIL_TIME).size() == asked + 1);
}

// T410 (FIXER Z): a battleground row has no side on the wire; the client gives it
// one from the name cache and the faction tabs count only that side's rows.
// Both tabs listed every row.
TEST_CASE("the scoreboard's faction tabs split a battleground's rows (T410)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::network::Packet log(wowee::game::wireOpcode(Opcode::MSG_PVP_LOG_DATA));
    log.writeUInt8(0);    // a battleground
    log.writeUInt8(0);    // no winner yet
    log.writeUInt32(2);
    for (uint64_t guid : {0xF130000000000101ull, 0xF130000000000102ull}) {
        log.writeUInt64(guid);
        for (int k = 0; k < 6; ++k) log.writeUInt32(1);   // kb, hk, deaths, honour, damage, healing
        log.writeUInt32(0);   // no objectives
    }
    s.receive(log);
    ui.run("SetBattlefieldScoreFaction(nil)");
    REQUIRE(ui.is("GetNumBattlefieldScores() == 2"));
    CHECK(ui.is("select(6, GetBattlefieldScore(1)) == 0"));
    ui.run("SetBattlefieldScoreFaction(1)");
    CHECK(ui.is("GetNumBattlefieldScores() == 0"));
    ui.run("SetBattlefieldScoreFaction(0)");
    CHECK(ui.is("GetNumBattlefieldScores() == 2"));
    ui.run("SetBattlefieldScoreFaction(nil)");
}

// T411 (FIXER Z): several stacks go one at a time: AUCTION_MULTISELL_START and
// the first post; each auction the realm takes (SMSG_AUCTION_COMMAND_RESULT)
// raises AUCTION_MULTISELL_UPDATE done/total and sends the next; a refusal
// gives up. All stacks went at once and the bar ran to the end before any
// answer.
TEST_CASE("a multisell posts the next stack on the realm's answer (T411)", "[replay][interface][auction]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    s.handler().getInventoryHandler()->openAuctionHouse(0x77);
    carryForAuction(s, 0, 0x4000000000000C01ull, 2589, 20);
    carryForAuction(s, 1, 0x4000000000000C02ull, 2589, 20);
    carryForAuction(s, 2, 0x4000000000000C03ull, 2589, 20);
    ui.run("ClearCursor() PickupContainerItem(0, 1) ClickAuctionSellItemButton()");
    REQUIRE(ui.is("GetAuctionSellItemInfo() == 'Item 2589'"));
    ui.run("ms = '' local f = CreateFrame('Frame') "
           "for _, e in ipairs({'AUCTION_MULTISELL_START', 'AUCTION_MULTISELL_UPDATE', 'AUCTION_MULTISELL_FAILURE'}) "
           "do f:RegisterEvent(e) end "
           "f:SetScript('OnEvent', function(_, e, a, b) ms = ms .. e:sub(19) .. (a or '') .. '/' .. (b or '') .. ';' end)");
    const auto answer = [&s](uint32_t error) {
        wowee::network::Packet r(wowee::game::wireOpcode(Opcode::SMSG_AUCTION_COMMAND_RESULT));
        r.writeUInt32(1000);
        r.writeUInt32(0);   // a post
        r.writeUInt32(error);
        if (error == 1) r.writeUInt32(0);
        s.receive(r);
    };
    ui.run("StartAuction(100, 200, 1, 20, 3)");
    CHECK(s.sent().of(Opcode::CMSG_AUCTION_SELL_ITEM).size() == 1);
    CHECK(ui.is("ms == 'START3/;'"));
    CHECK(ui.is("GetAuctionSellItemInfo() == 'Item 2589'"));
    answer(0);
    CHECK(s.sent().of(Opcode::CMSG_AUCTION_SELL_ITEM).size() == 2);
    CHECK(ui.is("ms == 'START3/;UPDATE1/3;'"));
    // The second post refused (no money for the deposit): given up, nothing more.
    answer(3);
    CHECK(s.sent().of(Opcode::CMSG_AUCTION_SELL_ITEM).size() == 2);
    CHECK(ui.is("ms == 'START3/;UPDATE1/3;FAILURE/;'"));
    CHECK(ui.is("GetAuctionSellItemInfo() == nil"));
    answer(0);
    CHECK(s.sent().of(Opcode::CMSG_AUCTION_SELL_ITEM).size() == 2);

    // Two stacks taken both: two updates, the box let go after the last.
    ui.run("ClearCursor() PickupContainerItem(0, 1) ClickAuctionSellItemButton() ms = ''");
    REQUIRE(ui.is("GetAuctionSellItemInfo() == 'Item 2589'"));
    ui.run("StartAuction(100, 200, 1, 20, 2)");
    answer(0);
    CHECK(ui.is("GetAuctionSellItemInfo() == 'Item 2589'"));
    answer(0);
    CHECK(s.sent().of(Opcode::CMSG_AUCTION_SELL_ITEM).size() == 4);
    CHECK(ui.is("ms == 'START2/;UPDATE1/2;UPDATE2/2;'"));
    CHECK(ui.is("GetAuctionSellItemInfo() == nil"));
    ui.run("ClearCursor()");
}

// Y's open item (FIXER Z): AcceptBattlefieldPort's acceptance outside a
// battleground is refused before anything is sent: UNIT_FLAG 0x800 is
// ERR_NOT_IN_COMBAT, the fatigue timer running down (scale below 0)
// ERR_NOT_WHILE_FATIGUED; it answers nil. A refusal of the invitation is not
// checked.
TEST_CASE("AcceptBattlefieldPort refuses an acceptance the player cannot make",
          "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_FLAGS, 0x800}});
    Interface ui(s);
    s.receive(bgStatus(0, kWarsongRecord, 2, 489));
    ui.run("portErrors = {} local f = CreateFrame('Frame') f:RegisterEvent('UI_ERROR_MESSAGE') "
           "f:SetScript('OnEvent', function(_, _, a) portErrors[#portErrors + 1] = a end)");
    ui.run("portAnswer = AcceptBattlefieldPort(1, 1)");
    CHECK(ui.is("portAnswer == nil"));
    CHECK(ui.is("#portErrors == 1"));
    CHECK(s.sent().of(Opcode::CMSG_BATTLEFIELD_PORT).empty());

    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::UNIT_FIELD_FLAGS, 0}}));
    wowee::network::Packet fatigue(wowee::game::wireOpcode(Opcode::SMSG_START_MIRROR_TIMER));
    fatigue.writeUInt32(0);        // EXHAUSTION
    fatigue.writeUInt32(60000);
    fatigue.writeUInt32(60000);
    fatigue.writeUInt32(static_cast<uint32_t>(-1));   // running down
    fatigue.writeUInt8(0);
    fatigue.writeUInt32(0);
    s.receive(fatigue);
    ui.run("portAnswer = AcceptBattlefieldPort(1, 1)");
    CHECK(ui.is("portAnswer == nil"));
    CHECK(ui.is("#portErrors == 2"));
    CHECK(s.sent().of(Opcode::CMSG_BATTLEFIELD_PORT).empty());
    // The refusal of the invitation goes all the same.
    ui.run("portAnswer = AcceptBattlefieldPort(1, nil)");
    CHECK(ui.is("portAnswer == 1"));
    CHECK(s.sent().of(Opcode::CMSG_BATTLEFIELD_PORT).size() == 1);

    // LFGTeleport asks the same timer by its scale too; the value was asked,
    // which is never below 0.
    ui.run("lfgAnswer = LFGTeleport(true)");
    CHECK(ui.is("lfgAnswer == false"));
    CHECK(s.sent().of(Opcode::CMSG_LFG_TELEPORT).empty());

    wowee::network::Packet stop(wowee::game::wireOpcode(Opcode::SMSG_STOP_MIRROR_TIMER));
    stop.writeUInt32(0);
    s.receive(stop);
    ui.run("portAnswer = AcceptBattlefieldPort(1, 1)");
    CHECK(ui.is("portAnswer == 1"));
    CHECK(s.sent().of(Opcode::CMSG_BATTLEFIELD_PORT).size() == 2);
}

// Arena team review (found by Z in code): GetArenaTeam asks for a team it has
// no record of and answers without stats (zero until they come); a change of
// the arena team fields asks for the rosters (once in 10 s per slot) and raises
// ARENA_TEAM_UPDATE; ArenaTeamRoster keeps the same 10 s; an arena team event
// lets each slot ask again with ARENA_TEAM_ROSTER_UPDATE(1).
TEST_CASE("the own arena teams are asked for as the client asks", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::PLAYER_FIELD_ARENA_TEAM_INFO_1_1, 7}});
    Interface ui(s);
    ui.run("teamUpdates, rosterUpdates = 0, '' local f = CreateFrame('Frame') "
           "f:RegisterEvent('ARENA_TEAM_UPDATE') f:RegisterEvent('ARENA_TEAM_ROSTER_UPDATE') "
           "f:SetScript('OnEvent', function(_, e, a) if e == 'ARENA_TEAM_UPDATE' then teamUpdates = teamUpdates + 1 "
           "else rosterUpdates = rosterUpdates .. tostring(a) .. ';' end end)");
    CHECK(ui.is("GetArenaTeam(1) == nil"));
    CHECK(ui.is("GetArenaTeam(1) == nil"));
    REQUIRE(s.sent().of(Opcode::CMSG_ARENA_TEAM_QUERY).size() == 1);
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_ARENA_TEAM_QUERY_RESPONSE));
    answer.writeUInt32(7);
    answer.writeString("Die Sieben");
    answer.writeUInt32(2);
    for (int k = 0; k < 5; ++k) answer.writeUInt32(0);
    s.receive(answer);
    CHECK(ui.is("teamUpdates == 1"));
    CHECK(ui.is("GetArenaTeam(1) == 'Die Sieben'"));
    CHECK(ui.is("select(2, GetArenaTeam(1)) == 2 and select(3, GetArenaTeam(1)) == 0"));

    const uint16_t rating =
        static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_FIELD_ARENA_TEAM_INFO_1_1) + 6);
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{rating, 1500}}));
    CHECK(ui.is("teamUpdates == 2"));
    CHECK(s.sent().of(Opcode::CMSG_ARENA_TEAM_ROSTER).size() == 1);
    ui.run("ArenaTeamRoster(1) ArenaTeamRoster(1) ArenaTeamRoster(2)");
    CHECK(s.sent().of(Opcode::CMSG_ARENA_TEAM_ROSTER).size() == 1);

    wowee::network::Packet event(wowee::game::wireOpcode(Opcode::SMSG_ARENA_TEAM_EVENT));
    event.writeUInt8(4);
    event.writeUInt8(2);
    event.writeString("Egon");
    event.writeString("Die Sieben");
    s.receive(event);
    CHECK(ui.is("rosterUpdates == '1;1;1;'"));
    ui.run("ArenaTeamRoster(1)");
    CHECK(s.sent().of(Opcode::CMSG_ARENA_TEAM_ROSTER).size() == 2);

    // A slot without a team is still sent, as team 0.
    s.setConnected(true);
    ui.run("ArenaTeamLeave(3)");
    const auto leaves = s.sent().of(Opcode::CMSG_ARENA_TEAM_LEAVE);
    REQUIRE(leaves.size() == 1);
    auto leave = leaves.back();
    CHECK(leave.readUInt32() == 0);
}

// T413 (FIXER Z): every world load clears the battleground score state: no
// rows, no winner, both factions. After the realm's port home the scoreboard
// reopened itself from the old winner (WorldStateScoreFrame_Update) and asked
// for scores each frame.
TEST_CASE("the battleground score is gone after a world load (T413)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const auto board = [](bool won) {
        wowee::network::Packet log(wowee::game::wireOpcode(Opcode::MSG_PVP_LOG_DATA));
        log.writeUInt8(0);
        log.writeUInt8(won ? 1 : 0);
        if (won) log.writeUInt8(1);
        log.writeUInt32(1);
        log.writeUInt64(0xF130000000000201ull);
        for (int k = 0; k < 6; ++k) log.writeUInt32(1);
        log.writeUInt32(0);
        return log;
    };
    s.receive(board(true));
    REQUIRE(ui.is("GetBattlefieldWinner() == 1"));
    REQUIRE(ui.is("GetNumBattlefieldScores() == 1"));
    ui.run("SetBattlefieldScoreFaction(1)");
    s.handler().setWorldEntryCallback([](uint32_t, float, float, float, bool) {});
    wowee::network::Packet world(wowee::game::wireOpcode(Opcode::SMSG_NEW_WORLD));
    world.writeUInt32(1);
    for (const float v : {-1431.29f, -68.57f, 156.87f, 0.4f}) world.writeFloat(v);
    s.receive(world);
    s.handler().setWorldEntryCallback({});
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    CHECK(ui.is("GetBattlefieldWinner() == nil"));
    CHECK(ui.is("GetNumBattlefieldScores() == 0"));
    // The filter is both again: a new board's row is counted.
    s.receive(board(false));
    CHECK(ui.is("GetNumBattlefieldScores() == 1"));
}

// SMSG_NEW_WORLD's deferred body starts: a logout asked is over -
// LOGOUT_CANCEL, nothing sent - so the next /logout asks again.
TEST_CASE("a new world calls off a logout asked", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("cancels = 0 local f = CreateFrame('Frame') f:RegisterEvent('LOGOUT_CANCEL') "
           "f:SetScript('OnEvent', function() cancels = cancels + 1 end)");
    s.handler().setWorldEntryCallback([](uint32_t, float, float, float, bool) {});
    const auto newWorld = [&] {
        wowee::network::Packet world(wowee::game::wireOpcode(Opcode::SMSG_NEW_WORLD));
        world.writeUInt32(1);
        for (const float v : {-1431.29f, -68.57f, 156.87f, 0.4f}) world.writeFloat(v);
        s.receive(world);
        s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    };
    // None asked: nothing told.
    newWorld();
    CHECK(ui.is("cancels == 0"));
    s.handler().requestLogout(false);
    REQUIRE(s.handler().isLoggingOut());
    newWorld();
    CHECK(ui.is("cancels == 1"));
    CHECK_FALSE(s.handler().isLoggingOut());
    CHECK(s.sent().of(Opcode::CMSG_LOGOUT_CANCEL).empty());
    s.handler().requestLogout(false);
    CHECK(s.sent().of(Opcode::CMSG_LOGOUT_REQUEST).size() == 2);
    s.handler().setWorldEntryCallback({});
}

// The client starts with the cinematic: one still playing when the world goes
// says CINEMATIC_STOP, lets its camera go and is over - with nothing sent.
TEST_CASE("a cinematic playing ends with the world it was in", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    int abandoned = 0;
    s.handler().setCinematicAbandonCallback([&] {
        ++abandoned;
        s.handler().setInCinematic(false);
    });
    std::vector<std::string> heard;
    s.handler().setAddonEventCallback([&](const std::string& event, const std::vector<std::string>&) {
        if (event.rfind("CINEMATIC_", 0) == 0) heard.push_back(event);
    });
    s.handler().setWorldEntryCallback([](uint32_t, float, float, float, bool) {});
    const auto newWorld = [&] {
        wowee::network::Packet world(wowee::game::wireOpcode(Opcode::SMSG_NEW_WORLD));
        world.writeUInt32(1);
        for (const float v : {-1431.29f, -68.57f, 156.87f, 0.4f}) world.writeFloat(v);
        s.receive(world);
        s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    };
    // None playing: nothing.
    newWorld();
    CHECK(heard.empty());
    CHECK(abandoned == 0);
    s.handler().setInCinematic(true);
    newWorld();
    s.handler().setAddonEventCallback({});
    s.handler().setWorldEntryCallback({});
    s.handler().setCinematicAbandonCallback({});
    CHECK(heard == std::vector<std::string>{"CINEMATIC_STOP"});
    CHECK(abandoned == 1);
    CHECK_FALSE(s.handler().inCinematic());
    CHECK(s.sent().of(Opcode::CMSG_COMPLETE_CINEMATIC).empty());
}

// A refused logout (result != 0) says ERR_LOGOUT_FAILED and clears the pending
// flag +0x2f59 - for Quit (quit flag +0x2f58) too: the client stays in the
// world, the next Quit asks again.
TEST_CASE("a refused Quit keeps the client in the world", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    int closed = 0;
    s.handler().setLogoutCompleteCallback([&closed](bool) { ++closed; });
    ui.run("errs = {} local g = CreateFrame('Frame') g:RegisterEvent('UI_ERROR_MESSAGE') "
           "g:SetScript('OnEvent', function(_, _, m) errs[#errs + 1] = m end)");
    s.handler().requestLogout(true);
    REQUIRE(s.handler().isLoggingOut());
    wowee::network::Packet refused(wowee::game::wireOpcode(Opcode::SMSG_LOGOUT_RESPONSE));
    refused.writeUInt32(1);
    refused.writeUInt8(0);
    s.receive(refused);
    CHECK(closed == 0);
    CHECK_FALSE(s.handler().isLoggingOut());
    REQUIRE(ui.is("#errs == 1"));
    CHECK(ui.is("errs[1] == (ERR_LOGOUT_FAILED or \"You can't logout now.\")"));
    s.handler().requestLogout(true);
    CHECK(s.sent().of(Opcode::CMSG_LOGOUT_REQUEST).size() == 2);
    s.handler().setLogoutCompleteCallback({});
}

// Arena team review (found by Z in code): the roster's order is a list of the
// seven columns: the clicked one to the front with its own direction, the front
// one clicked again turns round, ties go to the next column; names start it;
// the column names compare without case and each roster with rows is announced
// after a sort.
TEST_CASE("the arena roster sorts by a column list", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::PLAYER_FIELD_ARENA_TEAM_INFO_1_1, 7}});
    Interface ui(s);
    wowee::network::Packet roster(wowee::game::wireOpcode(Opcode::SMSG_ARENA_TEAM_ROSTER));
    roster.writeUInt32(7);
    roster.writeUInt8(0);
    roster.writeUInt32(3);
    roster.writeUInt32(2);
    const auto member = [&roster](uint64_t guid, const char* name, uint32_t played, uint32_t rating) {
        roster.writeUInt64(guid);
        roster.writeUInt8(1);
        roster.writeString(name);
        roster.writeUInt32(1);
        roster.writeUInt8(80);
        roster.writeUInt8(9);
        for (const uint32_t v : {played, 0u, played, 0u, rating}) roster.writeUInt32(v);
    };
    member(0x101, "Bert", 5, 1500);
    member(0x102, "Anna", 5, 1600);
    member(0x103, "Carl", 9, 1400);
    s.receive(roster);
    const auto order = [&ui]() {
        ui.run("order = '' for i = 1, 3 do order = order .. (GetArenaTeamRosterInfo(1, i) or '-') .. ';' end");
        return ui.is("order");
    };
    ui.run("rosterEvents = 0 local f = CreateFrame('Frame') f:RegisterEvent('ARENA_TEAM_ROSTER_UPDATE') "
           "f:SetScript('OnEvent', function() rosterEvents = rosterEvents + 1 end)");
    order();
    CHECK(ui.is("order == 'Anna;Bert;Carl;'"));
    ui.run("SortArenaTeamRoster('played')");
    order();
    CHECK(ui.is("order == 'Carl;Anna;Bert;'"));
    CHECK(ui.is("rosterEvents == 1"));
    ui.run("SortArenaTeamRoster('PLAYED')");
    order();
    CHECK(ui.is("order == 'Anna;Bert;Carl;'"));
    ui.run("SortArenaTeamRoster('rating')");
    order();
    CHECK(ui.is("order == 'Anna;Bert;Carl;'"));
    ui.run("SortArenaTeamRoster('rating')");
    order();
    CHECK(ui.is("order == 'Carl;Bert;Anna;'"));
}

// The client ends guild events 0-11 (and unknown ones): GuildRoster's ten
// seconds given up and GUILD_ROSTER_UPDATE raised with 1 - no CMSG_GUILD_ROSTER
// of the client's own. Signing on and off (0xc/0xd) return before it.
TEST_CASE("a guild event lets the interface ask for the roster", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    ui.run("ups = {} local f = CreateFrame('Frame') f:RegisterEvent('GUILD_ROSTER_UPDATE') "
           "f:SetScript('OnEvent', function(_, _, a) ups[#ups + 1] = a end)");
    const auto rosters = [&] { return s.sent().of(Opcode::CMSG_GUILD_ROSTER).size(); };
    const auto event = [&](uint8_t type, const char* name) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_GUILD_EVENT));
        p.writeUInt8(type);
        p.writeUInt8(1);
        p.writeString(name);
        if (type == 12 || type == 13) p.writeUInt64(0x1001);
        s.receive(p);
    };
    ui.run("GuildRoster() GuildRoster()");
    REQUIRE(rosters() == 1);
    event(3, "Anna");                      // joined
    CHECK(rosters() == 1);
    CHECK(ui.is("#ups == 1 and (ups[1] == true or ups[1] == 1)"));
    ui.run("GuildRoster()");               // the ten seconds were given up
    CHECK(rosters() == 2);
    event(12, "Anna");                     // signed on: nothing
    event(13, "Anna");
    CHECK(ui.is("#ups == 1"));
    CHECK(rosters() == 2);
    event(2, "Neue Nachricht");            // the MOTD too
    CHECK(ui.is("#ups == 2"));
    event(0x10, "0");                      // a bank event: not
    CHECK(ui.is("#ups == 2"));
    CHECK(rosters() == 2);
}

// Guild bank review (found by Z in code): guild event 0x10 gives the tab its
// new name and icon before GUILDBANK_UPDATE_TABS; the tab kept its old name
// until the next full list.
TEST_CASE("a renamed guild bank tab shows its new name at once", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.handler().setGuildBankTabCount(1);
    wowee::network::Packet event(wowee::game::wireOpcode(Opcode::SMSG_GUILD_EVENT));
    event.writeUInt8(0x10);
    event.writeUInt8(3);
    event.writeString("0");
    event.writeString("Kräuter");
    event.writeString("INV_Misc_Herb_01");
    s.receive(event);
    CHECK(ui.is("GetGuildBankTabInfo(1) == 'Kräuter'"));
    CHECK(ui.is("select(2, GetGuildBankTabInfo(1)):find('INV_Misc_Herb_01') ~= nil"));
}

// T594: guild event 2 (MOTD) says GUILD_MOTD and then keeps the message as the
// guild's, which GetGuildRosterMOTD answers - the old one during GUILD_MOTD,
// the new one after.
TEST_CASE("a new guild MOTD is the roster's at once", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("during = nil local f = CreateFrame('Frame') f:RegisterEvent('GUILD_MOTD') "
           "f:SetScript('OnEvent', function() during = GetGuildRosterMOTD() end)");
    wowee::network::Packet event(wowee::game::wireOpcode(Opcode::SMSG_GUILD_EVENT));
    event.writeUInt8(2);
    event.writeUInt8(1);
    event.writeString("Neue Nachricht");
    s.receive(event);
    CHECK(ui.is("during == ''"));
    CHECK(ui.is("GetGuildRosterMOTD() == 'Neue Nachricht'"));
}

// A guild query answer with an empty name is a not-found one; the cached guild
// goes. WoWee kept its ranks and emblem.
TEST_CASE("a guild query answer with no name drops the cached guild", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    auto& gh = s.handler();
    const auto answer = [&s](const char* name) {
        wowee::network::Packet query(wowee::game::wireOpcode(Opcode::SMSG_GUILD_QUERY_RESPONSE));
        query.writeUInt32(917);
        query.writeString(name);
        for (int i = 0; i < 10; ++i) query.writeString(i == 0 ? "Meister" : "");
        for (int i = 0; i < 5; ++i) query.writeUInt32(0);
        query.writeUInt32(1);
        s.receive(query);
    };
    answer("Fremde Gilde");
    REQUIRE(gh.lookupGuildName(917) == "Fremde Gilde");
    answer("");
    CHECK(gh.lookupGuildName(917).empty());
}

// T609: the guild's query answered before the player's guild was known (the
// character list's query, a relog) - the roster then takes the names from the
// guild's cache entry by the player's guild id, as the client reads them; every rank
// name was ''.
TEST_CASE("the own guild's ranks come from its cached answer (T609)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto& gh = s.handler();
    wowee::network::Packet query(wowee::game::wireOpcode(Opcode::SMSG_GUILD_QUERY_RESPONSE));
    query.writeUInt32(6);
    query.writeString("Testgilde");
    const char* ranks[10] = {"Meister", "Offizier", "Mitglied", "", "", "", "", "", "", ""};
    for (const char* r : ranks) query.writeString(r);
    for (int i = 0; i < 5; ++i) query.writeUInt32(0);
    query.writeUInt32(3);
    s.receive(query);
    CHECK(ui.is("GuildControlGetRankName(1) == ''"));
    wowee::game::Character self;
    self.guid = Session::kPlayerGuid;
    self.guildId = 6;
    gh.charactersRef().push_back(self);
    gh.setActiveCharacterGuid(self.guid);
    wowee::network::Packet roster(wowee::game::wireOpcode(Opcode::SMSG_GUILD_ROSTER));
    roster.writeUInt32(0);
    roster.writeString("");
    roster.writeString("");
    roster.writeUInt32(3);
    for (int r = 0; r < 3; ++r)
        for (int i = 0; i < 14; ++i) roster.writeUInt32(0);
    s.receive(roster);
    CHECK(ui.is("GuildControlGetRankName(1) == 'Meister'"));
    CHECK(ui.is("GuildControlGetRankName(3) == 'Mitglied'"));
}

// T433: the client's handler, case 10 writes the event's rank name (string 1) at
// its rank (string 0) into the guild's cache entry, and the rank count (string
// 2); the roster carries no names, so an added or renamed rank kept none or its
// old one.
TEST_CASE("a guild rank event names the rank", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    auto& gh = s.handler();
    wowee::game::Character self;
    self.guid = Session::kPlayerGuid;
    self.guildId = 5;
    gh.charactersRef().push_back(self);
    gh.setActiveCharacterGuid(self.guid);
    wowee::network::Packet query(wowee::game::wireOpcode(Opcode::SMSG_GUILD_QUERY_RESPONSE));
    query.writeUInt32(5);
    query.writeString("Testgilde");
    const char* ranks[10] = {"Meister", "Offizier", "Veteran", "Mitglied", "Anfänger", "", "", "", "", ""};
    for (const char* r : ranks) query.writeString(r);
    for (int i = 0; i < 5; ++i) query.writeUInt32(0);
    query.writeUInt32(5);
    s.receive(query);
    REQUIRE(ui.is("GuildControlGetRankName(5) == 'Anfänger'"));
    const auto rankEvent = [&s](const char* rank, const char* name, const char* count) {
        wowee::network::Packet event(wowee::game::wireOpcode(Opcode::SMSG_GUILD_EVENT));
        event.writeUInt8(10);
        event.writeUInt8(3);
        event.writeString(rank);
        event.writeString(name);
        event.writeString(count);
        s.receive(event);
    };
    rankEvent("5", "TestRang", "6");
    CHECK(ui.is("GuildControlGetRankName(6) == 'TestRang'"));
    rankEvent("4", "Anfaenger2", "6");
    CHECK(ui.is("GuildControlGetRankName(5) == 'Anfaenger2'"));
    CHECK(ui.is("GuildControlGetRankName(1) == 'Meister'"));
    // T437: a roster with four ranks (a rank deleted) - the client answers ""
    // past the roster's rank count, not the old name still cached.
    wowee::network::Packet roster(wowee::game::wireOpcode(Opcode::SMSG_GUILD_ROSTER));
    roster.writeUInt32(0);
    roster.writeString("");
    roster.writeString("");
    roster.writeUInt32(4);
    for (int r = 0; r < 4; ++r)
        for (int i = 0; i < 14; ++i) roster.writeUInt32(0);
    s.receive(roster);
    REQUIRE(ui.is("GuildControlGetNumRanks() == 4"));
    CHECK(ui.is("GuildControlGetRankName(4) == 'Mitglied'"));
    CHECK(ui.is("GuildControlGetRankName(5) == ''"));
    CHECK(ui.is("GuildControlGetRankName(6) == ''"));
    CHECK(ui.is("GuildControlGetRankName(1.4) == 'Meister'"));

    // Found by AL in code: GetGuildRosterInfo answers eleven values past the
    // roster - nil, nil, 0, 0, five nils, "", nil - the usage line for a
    // non-number, and an offline member's row whole.
    wowee::network::Packet members(wowee::game::wireOpcode(Opcode::SMSG_GUILD_ROSTER));
    members.writeUInt32(2);
    members.writeString("");
    members.writeString("");
    members.writeUInt32(4);
    for (int r = 0; r < 4; ++r)
        for (int i = 0; i < 14; ++i) members.writeUInt32(0);
    const auto member = [&members](uint64_t guid, uint8_t status, const char* name, uint8_t gender) {
        members.writeUInt64(guid);
        members.writeUInt8(status);
        members.writeString(name);
        members.writeUInt32(3);       // rank
        members.writeUInt8(70);       // level
        members.writeUInt8(9);        // class
        members.writeUInt8(gender);
        members.writeUInt32(1637);    // zone
        if (status == 0) members.writeFloat(2.5f);
        members.writeString("note");
        members.writeString("");
    };
    member(0x11, 1, "Aona", 1);
    member(0x12, 0, "Bern", 0);
    s.receive(members);
    ui.run("SetGuildRosterShowOffline(1)");
    REQUIRE(ui.is("GetNumGuildMembers(true) == 2"));
    CHECK(ui.is("select('#', GetGuildRosterInfo(3)) == 11"));
    CHECK(ui.is("select('#', GetGuildRosterInfo(0)) == 11"));
    CHECK(ui.is("select(3, GetGuildRosterInfo(3)) == 0 and select(4, GetGuildRosterInfo(3)) == 0"));
    CHECK(ui.is("select(10, GetGuildRosterInfo(3)) == '' and select(1, GetGuildRosterInfo(3)) == nil"));
    CHECK(ui.is("(function() local ok, e = pcall(GetGuildRosterInfo, 'x') "
                "return not ok and e:find('Usage: GetGuildRosterInfo%(index%)') ~= nil end)()"));
    CHECK(ui.is("select(1, GetGuildRosterInfo(1.4)) == 'Aona' and select(9, GetGuildRosterInfo(1)) == 1"));
    CHECK(ui.is("select(1, GetGuildRosterInfo(2)) == 'Bern' and select(9, GetGuildRosterInfo(2)) == nil"));
    CHECK(ui.is("select(4, GetGuildRosterInfo(2)) == 70 and select(11, GetGuildRosterInfo(2)) == 'WARLOCK'"));
    // SortGuildRoster: the key to the front, the first one asked again turned
    // round, GUILD_ROSTER_UPDATE every time - the column headers call nothing
    // else. SetGuildRosterShowOffline raises it on a change only. Left with the
    // name forward in front.
    ui.run("ups = 0 local f = CreateFrame('Frame') f:RegisterEvent('GUILD_ROSTER_UPDATE') "
           "f:SetScript('OnEvent', function() ups = ups + 1 end)");
    ui.run("SortGuildRoster('name')");
    CHECK(ui.is("ups == 1 and select(1, GetGuildRosterInfo(1)) == 'Aona'"));
    ui.run("SortGuildRoster('NAME')");
    CHECK(ui.is("ups == 2 and select(1, GetGuildRosterInfo(1)) == 'Bern'"));
    ui.run("SortGuildRoster('name')");
    CHECK(ui.is("ups == 3 and select(1, GetGuildRosterInfo(1)) == 'Aona'"));
    ui.run("SetGuildRosterShowOffline(1)");
    CHECK(ui.is("ups == 3"));
    ui.run("SetGuildRosterShowOffline(0)");
    CHECK(ui.is("ups == 4 and GetNumGuildMembers() == 1"));
    ui.run("SetGuildRosterShowOffline(1)");
    CHECK(ui.is("ups == 5 and GetNumGuildMembers() == 2"));
    // It writes the guildShowOffline CVar, whose setter is the one that acts -
    // SetCVar too.
    ui.run("SetGuildRosterShowOffline(0)");
    CHECK(ui.is("ups == 6 and GetCVar('guildShowOffline') == '0'"));
    ui.run("SetCVar('guildShowOffline', '1')");
    CHECK(ui.is("ups == 7 and GetNumGuildMembers() == 2 and GetGuildRosterShowOffline() == 1"));
    ui.run("SetCVar('guildShowOffline', '1')");
    CHECK(ui.is("ups == 7"));
    // The panel's tick passes its checked state - nil or a boolean (V824 (a)
    // STOP: GetCVar's usage error raised from inside the binding).
    CHECK(ui.is("pcall(SetGuildRosterShowOffline, nil) and ups == 8 and GetCVar('guildShowOffline') == '0'"));
    CHECK(ui.is("pcall(SetGuildRosterShowOffline, false) and ups == 8"));
    CHECK(ui.is("pcall(SetGuildRosterShowOffline, true) and ups == 9 and GetCVar('guildShowOffline') == '1'"));
    CHECK(ui.is("pcall(SetGuildRosterShowOffline, 1) and ups == 9"));
    // The zone is the roster's for a member offline too (+0x44 read without
    // the online flag); no area names here, so the binding itself.
    const std::string api = wowee::test::slurp("src/addons/lua_social_api.cpp");
    REQUIRE_FALSE(api.empty());
    CHECK(api.find("m.zoneId != 0 && m.online") == std::string::npos);
    CHECK(api.find("localizedClassName(gh, m.classId, m.gender)") != std::string::npos);
}

// SMSG_INVALIDATE_PLAYER: a guild roster member's roster asked again at once,
// anybody else's not; a guild's guid only drops the guild's record.
// SetGuildInfoText sends the text alone, no roster.
TEST_CASE("an invalidated guild member asks the roster again", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    wowee::network::Packet members(wowee::game::wireOpcode(Opcode::SMSG_GUILD_ROSTER));
    members.writeUInt32(1);
    members.writeString("");
    members.writeString("");
    members.writeUInt32(1);
    for (int i = 0; i < 14; ++i) members.writeUInt32(0);
    members.writeUInt64(0x12);
    members.writeUInt8(1);
    members.writeString("Aona");
    members.writeUInt32(0);
    members.writeUInt8(70);
    members.writeUInt8(9);
    members.writeUInt8(1);
    members.writeUInt32(1637);
    members.writeString("");
    members.writeString("");
    s.receive(members);
    REQUIRE(s.handler().getGuildRoster().members.size() == 1);
    const auto rosters = [&] { return s.sent().of(Opcode::CMSG_GUILD_ROSTER).size(); };
    const size_t before = rosters();
    const auto invalidate = [&](uint64_t guid) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_INVALIDATE_PLAYER));
        p.writeUInt64(guid);
        s.receive(p);
    };
    invalidate(0x99);
    CHECK(rosters() == before);
    invalidate(0x12);
    CHECK(rosters() == before + 1);
    invalidate(0x1FF6000000000012ull);   // a guild's guid
    CHECK(rosters() == before + 1);
    ui.run("SetGuildInfoText('Neu')");
    CHECK(s.sent().of(Opcode::CMSG_GUILD_INFO_TEXT).size() == 1);
    CHECK(rosters() == before + 1);
    // CMSG review 6: each player's name asked again at once, the guild's not;
    // and the maker of a calendar event has the calendar asked for again,
    // anybody else not.
    const auto names = [&] { return s.sent().of(Opcode::CMSG_NAME_QUERY).size(); };
    const auto calendars = [&] { return s.sent().of(Opcode::CMSG_CALENDAR_GET_CALENDAR).size(); };
    wowee::network::Packet cal(wowee::game::wireOpcode(Opcode::SMSG_CALENDAR_SEND_CALENDAR));
    cal.writeUInt32(0);                  // invites
    cal.writeUInt32(1);                  // events
    cal.writeUInt64(1001);
    cal.writeString("Naxx");
    cal.writeUInt32(1);
    cal.writeUInt32(0x09E1C000u);
    cal.writeUInt32(0x40);               // a guild announcement: listed with no invite
    cal.writeUInt32(533);
    cal.writePackedGuid(0x55);
    for (uint32_t v : {1290000000u, 0x09E1C000u, 0u, 0u, 0u, 0u}) cal.writeUInt32(v);
    s.receive(cal);
    REQUIRE(s.handler().getCalendarData().events.size() == 1);
    const size_t namesBefore = names();
    const size_t calendarsBefore = calendars();
    invalidate(0x98);
    CHECK(names() == namesBefore + 1);
    CHECK(calendars() == calendarsBefore);
    invalidate(0x55);
    CHECK(calendars() == calendarsBefore + 1);
    CHECK(names() == namesBefore + 2);
    invalidate(0x1FF6000000000013ull);
    CHECK(names() == namesBefore + 2);
}

// CMSG review 6: GuildRosterSetPublicNote / SetOfficerNote send nothing for the
// note the row has, and cut a longer one as the client cuts it with 32 (31
// characters and the end).
TEST_CASE("a guild note is sent only when it changes, cut as the client cuts it", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    wowee::network::Packet members(wowee::game::wireOpcode(Opcode::SMSG_GUILD_ROSTER));
    members.writeUInt32(1);
    members.writeString("");
    members.writeString("");
    members.writeUInt32(1);
    for (int i = 0; i < 14; ++i) members.writeUInt32(0);
    members.writeUInt64(0x12);
    members.writeUInt8(1);
    members.writeString("Aona");
    members.writeUInt32(0);
    members.writeUInt8(70);
    members.writeUInt8(9);
    members.writeUInt8(1);
    members.writeUInt32(1637);
    members.writeString("Alt");
    members.writeString("");
    s.receive(members);
    REQUIRE(s.handler().getGuildRoster().members.size() == 1);
    const auto publics = [&] { return s.sent().of(Opcode::CMSG_GUILD_SET_PUBLIC_NOTE); };
    const auto officers = [&] { return s.sent().of(Opcode::CMSG_GUILD_SET_OFFICER_NOTE); };
    ui.run("GuildRosterSetPublicNote(1, 'Alt')");
    CHECK(publics().empty());
    ui.run("GuildRosterSetPublicNote(1.4, 'Main')");
    REQUIRE(publics().size() == 1);
    auto p = publics().back();
    CHECK(p.readString() == "Aona");
    CHECK(p.readString() == "Main");
    ui.run("GuildRosterSetOfficerNote(1, '')");
    CHECK(officers().empty());
    ui.run("GuildRosterSetOfficerNote(1, string.rep('x', 40))");
    REQUIRE(officers().size() == 1);
    auto o = officers().back();
    CHECK(o.readString() == "Aona");
    CHECK(o.readString() == std::string(31, 'x'));   // the 32nd place is the end
}

// T414 (FIXER AA, found in code beside it): GetMapLandmarkInfo for an index
// with no landmark ends in the client's tail - seven values, nil, nil, 0, 0, 0,
// nil, nil - not a single nil.
TEST_CASE("GetMapLandmarkInfo answers seven values past the last landmark", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("select('#', GetMapLandmarkInfo(999)) == 7"));
    CHECK(ui.is("select('#', GetMapLandmarkInfo(0)) == 7"));
    CHECK(ui.is("select(3, GetMapLandmarkInfo(999)) == 0"));
    CHECK(ui.is("select(5, GetMapLandmarkInfo(999)) == 0"));
    CHECK(ui.is("select(2, GetMapLandmarkInfo(999)) == nil"));
    CHECK(ui.is("select(7, GetMapLandmarkInfo(999)) == nil"));
}

namespace {
// A guild bank at banker 0x77 for rank 0: tab 1 deposit and ten a day, tab
// 2 view only, tab 3 deposit and none a day. Tab 1 holds 5 and 18 of 2589
// (a stack of twenty) in slots 1 and 2 and one 4306 in slot 3.
void openTestGuildBank(Session& s) {
    auto& gh = s.handler();
    wowee::game::Character self;
    self.guid = Session::kPlayerGuid;
    self.guildId = 5;
    gh.charactersRef().push_back(self);
    gh.setActiveCharacterGuid(self.guid);
    wowee::network::Packet perms(wowee::game::wireOpcode(Opcode::MSG_GUILD_PERMISSIONS));
    perms.writeUInt32(0);           // rank
    perms.writeUInt32(0);           // rights
    perms.writeUInt32(0);           // gold a day
    perms.writeUInt8(3);            // tabs bought
    const uint32_t tabs[6][2] = {{0x3, 10}, {0x1, 10}, {0x3, 0}, {0, 0}, {0, 0}, {0, 0}};
    for (const auto& t : tabs) {
        perms.writeUInt32(t[0]);
        perms.writeUInt32(t[1]);
    }
    s.receive(perms);
    auto& info = gh.itemInfoCacheRef()[2589];
    info.entry = 2589;
    info.valid = true;
    info.maxStack = 20;
    gh.openGuildBank(0x77);
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_GUILD_BANK_LIST));
    list.writeUInt64(0);            // money
    list.writeUInt8(0);             // tab
    list.writeUInt32(10);           // withdrawals left
    list.writeUInt8(1);             // full update, with the tab names
    list.writeUInt8(3);
    for (int i = 0; i < 3; ++i) {
        list.writeString("Tab");
        list.writeString("INV_Misc_QuestionMark");
    }
    const uint32_t slots[3][3] = {{0, 2589, 5}, {1, 2589, 18}, {2, 4306, 1}};
    list.writeUInt8(3);
    for (const auto& sl : slots) {
        list.writeUInt8(static_cast<uint8_t>(sl[0]));
        list.writeUInt32(sl[1]);
        list.writeUInt32(0);        // flags
        list.writeUInt32(0);        // random property
        list.writeUInt32(sl[2]);    // stack
        list.writeUInt32(0);        // enchantment
        list.writeUInt8(0);         // charges
        list.writeUInt8(0);         // sockets
    }
    s.receive(list);
}

struct BankMove {
    uint8_t bankToBank, destTab, destSlot;
    uint32_t destEntry;
    uint8_t srcTab, srcSlot;
    uint32_t srcEntry;
    uint8_t zero;
    uint32_t amount;
};
BankMove readBankMove(wowee::network::Packet p) {
    BankMove m{};
    p.readUInt64();
    m.bankToBank = p.readUInt8();
    m.destTab = p.readUInt8();
    m.destSlot = p.readUInt8();
    m.destEntry = p.readUInt32();
    m.srcTab = p.readUInt8();
    m.srcSlot = p.readUInt8();
    m.srcEntry = p.readUInt32();
    m.zero = p.readUInt8();
    m.amount = p.readUInt32();
    return m;
}
} // namespace

// Z's open guild bank item (FIXER AA): a guild bank item put down on another
// slot of the bank is moved there - bankToBank 1, onto the same item what its
// stack has room for, onto an empty slot the whole stack; a tab without the
// deposit right 0x02 answers ERR_GUILD_PERMISSIONS and the item stays held.
// WoWee dropped the cursor and sent nothing.
TEST_CASE("a guild bank item is moved inside the bank", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    openTestGuildBank(s);
    ui.run("bagslots = 0; local f = CreateFrame('Frame'); f:RegisterEvent('GUILDBANKBAGSLOTS_CHANGED');"
           " f:SetScript('OnEvent', function() bagslots = bagslots + 1 end)");
    const auto moves = [&] { return s.sent().of(Opcode::CMSG_GUILD_BANK_SWAP_ITEMS); };
    ui.run("PickupGuildBankItem(1, 1)");
    CHECK(ui.is("CursorHasItem() == 1"));
    ui.run("PickupGuildBankItem(1, 2)");
    REQUIRE(moves().size() == 1);
    {
        const BankMove m = readBankMove(moves().back());
        CHECK(m.bankToBank == 1);
        CHECK(m.destTab == 0);
        CHECK(m.destSlot == 1);
        CHECK(m.destEntry == 2589);
        CHECK(m.srcTab == 0);
        CHECK(m.srcSlot == 0);
        CHECK(m.srcEntry == 2589);
        CHECK(m.zero == 0);
        CHECK(m.amount == 2);       // twenty less the eighteen there
    }
    CHECK(ui.is("CursorHasItem() == nil"));
    CHECK(ui.is("bagslots == 1"));
    // Onto an empty slot: the whole of an item whose stack is not known.
    ui.run("PickupGuildBankItem(1, 3)");
    ui.run("PickupGuildBankItem(1, 50)");
    REQUIRE(moves().size() == 2);
    {
        const BankMove m = readBankMove(moves().back());
        CHECK(m.destSlot == 49);
        CHECK(m.destEntry == 0);
        CHECK(m.srcSlot == 2);
        CHECK(m.srcEntry == 4306);
        CHECK(m.amount == 0);
    }
    // A view-only tab: refused, the item still held.
    ui.run("PickupGuildBankItem(1, 2)");
    ui.run("PickupGuildBankItem(2, 1)");
    CHECK(moves().size() == 2);
    CHECK(ui.is("CursorHasItem() == 1"));
    ui.run("ClearCursor()");
    // Out of range: nothing at all.
    ui.run("PickupGuildBankItem(7, 1)");
    ui.run("PickupGuildBankItem(1, 99)");
    CHECK(ui.is("CursorHasItem() == nil"));
}

// T536 (FIXER CL): a bag item dropped in the guild bank carries the amount the
// client writes - the cursor's split onto an empty slot, onto the same item the
// split or the stack up to the room left - and the bank slot's item.
TEST_CASE("a split bag stack deposits only the split (T536)", "[replay][interface]") {
    constexpr uint64_t kLinen = 0x4000000000000D01ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    carryForAuction(s, 0, kLinen, 2589, 20);
    auto& info = s.handler().itemInfoCacheRef()[2589];
    info.valid = true;
    info.name = "Linen Cloth";
    info.maxStack = 20;
    openTestGuildBank(s);
    const auto moves = [&] { return s.sent().of(Opcode::CMSG_GUILD_BANK_SWAP_ITEMS); };
    const auto deposit = [&] {
        wowee::network::Packet p = moves().back();
        p.readUInt64();
        struct { uint8_t bankToBank, tab, slot; uint32_t destEntry; uint8_t autoStore, bag, bagSlot, toChar; uint32_t amount; } d{};
        d.bankToBank = p.readUInt8();
        d.tab = p.readUInt8();
        d.slot = p.readUInt8();
        d.destEntry = p.readUInt32();
        d.autoStore = p.readUInt8();
        d.bag = p.readUInt8();
        d.bagSlot = p.readUInt8();
        d.toChar = p.readUInt8();
        d.amount = p.readUInt32();
        return d;
    };
    ui.run("SplitContainerItem(0, 1, 3)");
    ui.run("PickupGuildBankItem(1, 50)");
    REQUIRE(moves().size() == 1);
    {
        const auto d = deposit();
        CHECK(d.bankToBank == 0);
        CHECK(d.slot == 49);
        CHECK(d.destEntry == 0);
        CHECK(d.toChar == 0);
        CHECK(d.amount == 3);
    }
    // The whole stack onto five of the same: what fifteen of room take.
    ui.run("PickupContainerItem(0, 1)");
    ui.run("PickupGuildBankItem(1, 1)");
    REQUIRE(moves().size() == 2);
    {
        const auto d = deposit();
        CHECK(d.slot == 0);
        CHECK(d.destEntry == 2589);
        CHECK(d.amount == 15);
    }
}

// Z's open guild bank item (FIXER AA): AutoStoreGuildBankItem sends autoStore 1
// with the slot's entry and stack - WoWee sent autoStore 0 to bag 0 slot 0,
// which the realm refuses - then GUILDBANKBAGSLOTS_CHANGED; a tab with no items
// a day for the rank answers ERR_GUILD_PERMISSIONS.
TEST_CASE("AutoStoreGuildBankItem sends the slot to the bags", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    openTestGuildBank(s);
    ui.run("bagslots = 0; local f = CreateFrame('Frame'); f:RegisterEvent('GUILDBANKBAGSLOTS_CHANGED');"
           " f:SetScript('OnEvent', function() bagslots = bagslots + 1 end)");
    ui.run("AutoStoreGuildBankItem(1, 1)");
    const auto sent = s.sent().of(Opcode::CMSG_GUILD_BANK_SWAP_ITEMS);
    REQUIRE(sent.size() == 1);
    auto p = sent.back();
    CHECK(p.readUInt64() == 0x77);
    CHECK(p.readUInt8() == 0);      // bankToBank
    CHECK(p.readUInt8() == 0);      // tab
    CHECK(p.readUInt8() == 0);      // slot
    CHECK(p.readUInt32() == 2589);
    CHECK(p.readUInt8() == 1);      // autoStore
    CHECK(p.readUInt32() == 5);     // the stack
    CHECK(p.readUInt8() == 1);      // toChar
    CHECK(p.readUInt32() == 0);
    CHECK(ui.is("bagslots == 1"));
    // An empty slot sends nothing.
    ui.run("AutoStoreGuildBankItem(1, 60)");
    CHECK(s.sent().of(Opcode::CMSG_GUILD_BANK_SWAP_ITEMS).size() == 1);
}

// CMSG review 6: a bank item put on a backpack slot (// The client's handler) is bag 255 and that slot with autoStore 0 and the item's entry
// - WoWee sent an auto-store with entry 0 for every backpack drop.
TEST_CASE("a guild bank item put into the backpack names the slot", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    openTestGuildBank(s);
    ui.run("PickupGuildBankItem(1, 1)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    ui.run("PickupContainerItem(0, 5)");
    const auto sent = s.sent().of(Opcode::CMSG_GUILD_BANK_SWAP_ITEMS);
    REQUIRE(sent.size() == 1);
    auto p = sent.back();
    CHECK(p.readUInt64() == 0x77);
    CHECK(p.readUInt8() == 0);      // bankToBank
    CHECK(p.readUInt8() == 0);      // tab
    CHECK(p.readUInt8() == 0);      // slot
    CHECK(p.readUInt32() == 2589);  // its entry
    CHECK(p.readUInt8() == 0);      // autoStore
    CHECK(p.readUInt8() == 255);    // the backpack
    CHECK(p.readUInt8() == 27);     // its fifth slot
    CHECK(p.readUInt8() == 1);      // toChar
    CHECK(p.readUInt32() == 0);     // all of it
}

// T411's open part (FIXER AA): the bag items a multisell draws from are locked
// from its start to its end or give-up; WoWee locked the sell box's item alone.
TEST_CASE("a multisell's source items are locked while it runs (T411)", "[replay][interface][auction]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    s.handler().getInventoryHandler()->openAuctionHouse(0x77);
    carryForAuction(s, 0, 0x4000000000000C01ull, 2589, 20);
    carryForAuction(s, 1, 0x4000000000000C02ull, 2589, 20);
    carryForAuction(s, 2, 0x4000000000000C03ull, 2589, 20);
    ui.run("ClearCursor() PickupContainerItem(0, 1) ClickAuctionSellItemButton()");
    REQUIRE(ui.is("GetAuctionSellItemInfo() == 'Item 2589'"));
    CHECK(ui.is("select(3, GetContainerItemInfo(0, 2)) == nil"));
    ui.run("StartAuction(100, 200, 1, 20, 3)");
    // The first post took the last source; the one left is locked.
    CHECK(ui.is("select(3, GetContainerItemInfo(0, 2)) == 1"));
    wowee::network::Packet r(wowee::game::wireOpcode(Opcode::SMSG_AUCTION_COMMAND_RESULT));
    r.writeUInt32(1000);
    r.writeUInt32(0);
    r.writeUInt32(3);   // refused: given up
    s.receive(r);
    CHECK(ui.is("select(3, GetContainerItemInfo(0, 2)) == nil"));
}

// Trade skill review (found by AA in code): GetTradeskillRepeatCount answers
// the count left only for the selected recipe, else 1; DoTradeSkill wants a
// number first.
TEST_CASE("the trade skill repeat count is the selected recipe's", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.handler().startCraftQueue(2329, 5);
    REQUIRE(s.handler().getCraftQueueRemaining() == 5);
    CHECK(ui.is("GetTradeskillRepeatCount() == 1"));   // no recipe selected
    CHECK(ui.is("select(2, pcall(DoTradeSkill)):find('Usage: DoTradeSkill%(index %[, repeat%]%)') ~= nil"));
}

// T546: a refused cast of the repeated recipe ends the repeat with
// UPDATE_TRADESKILL_RECAST, so the next Create casts again instead of only
// recounting a repeat that never ran. Another spell's refusal leaves it.
TEST_CASE("a refused craft ends its trade skill repeat (T546)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("recast = 0 local f = CreateFrame('Frame') f:RegisterEvent('UPDATE_TRADESKILL_RECAST') "
           "f:SetScript('OnEvent', function() recast = recast + 1 end)");
    auto& gh = s.handler();
    gh.startCraftQueue(2329, 5);
    REQUIRE(gh.getCraftQueueRemaining() == 5);
    auto* spells = gh.getSpellHandler();
    REQUIRE(spells != nullptr);
    spells->reportLocalCastFailure(133, 0x64);   // another spell
    CHECK(gh.getCraftQueueRemaining() == 5);
    CHECK(ui.is("recast == 0"));
    spells->reportLocalCastFailure(2329, 0x64);  // missing reagent
    CHECK(gh.getCraftQueueRemaining() == 0);
    CHECK(spells->getCraftQueueSpellId() == 0);
    CHECK(ui.is("recast == 1"));
}

// T415 (FIXER AA): SetBattlefieldScoreFaction and SortBattlefieldScoreData end
// - the board sorted over the 17-key list (killing blows first from the first
// board on) and UPDATE_BATTLEFIELD_SCORE, which redraws the rows. Neither
// raised the event; the rows kept the packet's order until a header was
// clicked, one key only, and 'class'/'statN' did not sort.
TEST_CASE("the scoreboard is sorted and announced as the client does (T415)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("scores = 0; local f = CreateFrame('Frame'); f:RegisterEvent('UPDATE_BATTLEFIELD_SCORE');"
           " f:SetScript('OnEvent', function() scores = scores + 1 end)");
    struct Row { uint64_t guid; const char* name; uint8_t cls; uint32_t kb; uint32_t flags; };
    const Row rows[3] = {{0xF130000000000101ull, "Anna", 1, 1, 2},
                         {0xF130000000000102ull, "Bert", 8, 3, 0},
                         {0xF130000000000103ull, "Carl", 4, 2, 1}};
    wowee::network::Packet log(wowee::game::wireOpcode(Opcode::MSG_PVP_LOG_DATA));
    log.writeUInt8(0);    // a battleground
    log.writeUInt8(0);    // no winner yet
    log.writeUInt32(3);
    for (const auto& r : rows) {
        log.writeUInt64(r.guid);
        log.writeUInt32(r.kb);
        for (int k = 0; k < 5; ++k) log.writeUInt32(1);   // hk, deaths, honour, damage, healing
        log.writeUInt32(1);   // one objective
        log.writeUInt32(r.flags);
    }
    s.receive(log);
    for (const auto& r : rows) {
        wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
        answer.writePackedGuid(r.guid);
        answer.writeUInt8(0);
        answer.writeString(r.name);
        answer.writeString("");
        answer.writeUInt8(2);     // race
        answer.writeUInt8(0);     // gender
        answer.writeUInt8(r.cls);
        answer.writeUInt8(0);
        s.receive(answer);
    }
    REQUIRE(ui.is("scores == 1"));
    const auto order = [&] {
        ui.run("order = '' for i = 1, GetNumBattlefieldScores() do order = order .. GetBattlefieldScore(i) .. ';' end");
    };
    order();
    CHECK(ui.is("order == 'Bert;Carl;Anna;'"));   // killing blows, most first
    ui.run("SetBattlefieldScoreFaction(nil)");
    CHECK(ui.is("scores == 2"));
    ui.run("SetBattlefieldScoreFaction(5)");      // ignored, nothing raised
    CHECK(ui.is("scores == 2"));
    ui.run("SortBattlefieldScoreData('kills')");  // at the front: turned round
    CHECK(ui.is("scores == 3"));
    order();
    CHECK(ui.is("order == 'Anna;Carl;Bert;'"));
    ui.run("SortBattlefieldScoreData('CLASS')");  // mage 8, rogue 4, warrior 1: the highest first
    order();
    CHECK(ui.is("order == 'Bert;Carl;Anna;'"));
    ui.run("SortBattlefieldScoreData('stat1')");
    order();
    CHECK(ui.is("order == 'Anna;Carl;Bert;'"));
    ui.run("SortBattlefieldScoreData('stat9')");  // past stat8: nothing at all
    CHECK(ui.is("scores == 5"));
    ui.run("SortBattlefieldScoreData('name')");
    order();
    CHECK(ui.is("order == 'Anna;Bert;Carl;'"));
    ui.run("SortBattlefieldScoreData('name')");
    order();
    CHECK(ui.is("order == 'Carl;Bert;Anna;'"));
    // Back to killing blows (V536 b): the moved key's direction goes into the
    // front slot before the shift, so kills comes with the 0 that 'class' left
    // on it (most first again, its earlier turn lost) and the turned 'name' is
    // pushed to the second place carrying that 0.
    ui.run("SortBattlefieldScoreData('bogus')");
    order();
    CHECK(ui.is("order == 'Bert;Carl;Anna;'"));
    ui.run("SortBattlefieldScoreData('name')");
    order();
    CHECK(ui.is("order == 'Anna;Bert;Carl;'"));
}

// AB's open item (FIXER AC): GetNextAchievement walks the Achievement rows in
// the file's order and answers the first whose Supercedes (field 3) is the id -
// the earlier of two rows following one id, and for 0 the first row that
// follows nothing. WoWee kept a map whose later row won and answered nothing
// for 0.
TEST_CASE("GetNextAchievement answers the first row that follows the id", "[replay][interface]") {
    using wowee::game::AchievementRow;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::game::GameHandlerTestAccess::setAchievementRows(s.handler(), {{.id = 6, .previous = 0},
                                                             {.id = 7, .previous = 6},
                                                             {.id = 1200, .previous = 6},
                                                             {.id = 8, .previous = 7}});
    CHECK(ui.is("GetNextAchievement(6) == 7"));
    CHECK(ui.is("select('#', GetNextAchievement(6)) == 1"));
    CHECK(ui.is("GetNextAchievement(7.9) == 8"));
    CHECK(ui.is("GetNextAchievement(0) == 6"));
    CHECK(ui.is("select('#', GetNextAchievement(8)) == 0"));
    CHECK(ui.is("select(2, pcall(GetNextAchievement)):find('Usage: GetNextAchievement') ~= nil"));
}

// Achievement review (found by AA in code): GetAchievementInfoFromCriteria
// wants a number - the usage line, not a silent nil.
TEST_CASE("GetAchievementInfoFromCriteria wants a number", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("select(2, pcall(GetAchievementInfoFromCriteria)):find('Usage: GetAchievementInfoFromCriteria%(criteriaID%)') ~= nil"));
    CHECK(ui.is("select('#', GetAchievementInfoFromCriteria(987654)) == 0"));
}

// Talent review (found by AA in code): LearnTalent wants two numbers - the
// usage line - and sends nothing for a talent it cannot find.
TEST_CASE("LearnTalent wants a tab and an index", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("select(2, pcall(LearnTalent, 1)):find('Usage: LearnTalent%(tabIndex, talentIndex%[, isPet%]%)') ~= nil"));
    ui.run("LearnTalent(1, 1)");
    CHECK(s.sent().of(Opcode::CMSG_LEARN_TALENT).empty());
}

// Glyph review (found by AA in code): RemoveGlyphFromSocket sends
// CMSG_REMOVE_GLYPH only for a socket holding a glyph (PLAYER_FIELD_GLYPHS,
// +0x1230); an empty one sent it too.
TEST_CASE("RemoveGlyphFromSocket asks only for a socket with a glyph", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::PLAYER_FIELD_GLYPHS_1, 165}});
    Interface ui(s);
    ui.run("RemoveGlyphFromSocket(2)");
    CHECK(s.sent().of(Opcode::CMSG_REMOVE_GLYPH).empty());
    ui.run("RemoveGlyphFromSocket(1)");
    REQUIRE(s.sent().of(Opcode::CMSG_REMOVE_GLYPH).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_REMOVE_GLYPH).back().readUInt32() == 0);
}

// Z's open guild bank items (FIXER AA): opening sends CMSG_GUILD_BANKER_ACTIVATE
// alone with the first tab's full-list flag; QueryGuildBankTab takes tabs 1..6
// and sends each tab's own flag - cleared by a list of it; QueryGuildBankText
// asks once while the text is stale, else answers GUILDBANK_UPDATE_TEXT at once.
TEST_CASE("the guild bank asks for a tab's list and text as the client asks", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    openTestGuildBank(s);
    const auto sent = [&](Opcode op) { return s.sent().of(op); };
    REQUIRE(sent(Opcode::CMSG_GUILD_BANKER_ACTIVATE).size() == 1);
    {
        auto p = sent(Opcode::CMSG_GUILD_BANKER_ACTIVATE).back();
        p.readUInt64();
        CHECK(p.readUInt8() == 1);
    }
    CHECK(sent(Opcode::CMSG_GUILD_BANK_QUERY_TAB).empty());
    // The vault already open at this banker asks nothing more.
    s.handler().openGuildBank(0x77);
    CHECK(sent(Opcode::CMSG_GUILD_BANKER_ACTIVATE).size() == 1);
    const auto lastFull = [&] {
        auto p = sent(Opcode::CMSG_GUILD_BANK_QUERY_TAB).back();
        p.readUInt64();
        p.readUInt8();
        return p.readUInt8();
    };
    ui.run("QueryGuildBankTab(1)");
    REQUIRE(sent(Opcode::CMSG_GUILD_BANK_QUERY_TAB).size() == 1);
    CHECK(lastFull() == 0);     // tab 1's list came
    ui.run("QueryGuildBankTab(2)");
    REQUIRE(sent(Opcode::CMSG_GUILD_BANK_QUERY_TAB).size() == 2);
    CHECK(lastFull() == 1);
    ui.run("QueryGuildBankTab(7)");
    CHECK(sent(Opcode::CMSG_GUILD_BANK_QUERY_TAB).size() == 2);
    ui.run("texts = 0; local f = CreateFrame('Frame'); f:RegisterEvent('GUILDBANK_UPDATE_TEXT');"
           " f:SetScript('OnEvent', function(_, _, tab) texts = texts + 1; textTab = tab end)");
    ui.run("QueryGuildBankText(1)");
    CHECK(sent(Opcode::MSG_QUERY_GUILD_BANK_TEXT).size() == 1);
    CHECK(ui.is("texts == 0"));
    ui.run("QueryGuildBankText(1)");
    CHECK(sent(Opcode::MSG_QUERY_GUILD_BANK_TEXT).size() == 1);
    CHECK(ui.is("texts == 1 and textTab == 1"));
    // SetGuildBankText keeps 2047 characters and asks only for a bought tab.
    ui.run("SetGuildBankText(1, string.rep('a', 3000))");
    REQUIRE(sent(Opcode::CMSG_SET_GUILD_BANK_TEXT).size() == 1);
    {
        auto p = sent(Opcode::CMSG_SET_GUILD_BANK_TEXT).back();
        CHECK(p.readUInt8() == 0);
        CHECK(p.readString().size() == 2047);
    }
    ui.run("SetGuildBankText(5, 'x')");
    CHECK(sent(Opcode::CMSG_SET_GUILD_BANK_TEXT).size() == 1);
}

// T417 (FIXER AA): SMSG_AUCTION_COMMAND_RESULT raises no PLAYER_MONEY; the
// money event comes with the coinage field alone.
TEST_CASE("an auction command result raises no PLAYER_MONEY (T417)", "[replay][interface][auction]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    s.handler().getInventoryHandler()->openAuctionHouse(0x77);
    ui.run("money = 0; local f = CreateFrame('Frame'); f:RegisterEvent('PLAYER_MONEY');"
           " f:SetScript('OnEvent', function() money = money + 1 end)");
    wowee::network::Packet r(wowee::game::wireOpcode(Opcode::SMSG_AUCTION_COMMAND_RESULT));
    r.writeUInt32(1000);
    r.writeUInt32(0);   // a post
    r.writeUInt32(0);   // taken
    s.receive(r);
    CHECK(ui.is("money == 0"));
}

// T418 (FIXER AB): SMSG_LFG_QUEUE_STATUS raises LFG_QUEUE_STATUS_UPDATE alone
// and leaves the queue state to the update packets; its first wait is the
// player's own, the second the average, and the time queued becomes a moment
// when it comes. GetLFGQueueStats answers nothing unless the server's record
// says joined and queued; GetLFGInfoServer reads that record.
TEST_CASE("the dungeon finder queue status is read as the client reads it (T418)", "[replay][interface][lfg]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("seen = {} local f = CreateFrame('Frame') f:RegisterEvent('LFG_UPDATE') "
           "f:RegisterEvent('LFG_QUEUE_STATUS_UPDATE') "
           "f:SetScript('OnEvent', function(self, e) seen[#seen + 1] = e end)");
    const auto status = [&](uint32_t queuedFor) {
        wowee::network::Packet q(wowee::game::wireOpcode(Opcode::SMSG_LFG_QUEUE_STATUS));
        q.writeUInt32(261);   // dungeon
        q.writeUInt32(111);   // the player's own wait
        q.writeUInt32(222);   // the average
        q.writeUInt32(static_cast<uint32_t>(-1));   // tanks: not known
        q.writeUInt32(44);
        q.writeUInt32(55);
        q.writeUInt8(0); q.writeUInt8(0); q.writeUInt8(0);   // nobody needed
        q.writeUInt32(queuedFor);
        s.receive(q);
    };
    status(60);
    auto& gh = s.handler();
    CHECK(gh.getLfgMyWaitSec() == 111);
    CHECK(gh.getLfgAvgWaitSec() == 222);
    CHECK(gh.getLfgWaitTank() == -1);
    CHECK(gh.getLfgNeedDps() == 1);
    CHECK(ui.is("#seen == 1 and seen[1] == 'LFG_QUEUE_STATUS_UPDATE'"));
    CHECK(ui.is("select('#', GetLFGQueueStats()) == 0"));   // the record says nothing yet
    CHECK(ui.is("select(3, GetLFGInfoServer()) == false"));

    // SMSG_LFG_UPDATE_PLAYER: joined (extra info) and queued, one dungeon.
    wowee::network::Packet u(wowee::game::wireOpcode(Opcode::SMSG_LFG_UPDATE_PLAYER));
    u.writeUInt8(wowee::game::lfg_update_type::kAddedToQueue);
    u.writeUInt8(1);   // extra info
    u.writeUInt8(1);   // queued
    u.writeUInt8(0); u.writeUInt8(1);
    u.writeUInt8(1);
    u.writeUInt32(261u | (1u << 24));
    u.writeString("hi");
    s.receive(u);
    CHECK(ui.is("select('#', GetLFGQueueStats()) == 13"));
    CHECK(ui.is("select(5, GetLFGQueueStats()) == 1"));
    ui.run("local i = {GetLFGInfoServer()} info = i");
    CHECK(ui.is("info[2] == true and info[3] == true and info[4] == false and info[5] == true"));
    CHECK(ui.is("info[6] == 'hi' and info[7] == 1"));
    ui.run("seen = {}");
    status(60);
    CHECK(ui.is("#seen == 1 and seen[1] == 'LFG_QUEUE_STATUS_UPDATE'"));
    const double since = gh.getLfgQueuedSince();
    CHECK(since == Catch::Approx(wowee::core::appTimeSeconds() - 60.0).margin(1.0));
}

// An update that leaves the queue forgets the last queue status, so a new queue
// answers no stats until its own status comes.
TEST_CASE("leaving the dungeon finder queue forgets its queue status", "[replay][interface][lfg]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const auto update = [&](uint8_t type, bool queued) {
        wowee::network::Packet u(wowee::game::wireOpcode(Opcode::SMSG_LFG_UPDATE_PLAYER));
        u.writeUInt8(type);
        u.writeUInt8(queued ? 1 : 0);   // extra info
        if (queued) {
            u.writeUInt8(1);   // queued
            u.writeUInt8(0); u.writeUInt8(1);
            u.writeUInt8(1);
            u.writeUInt32(261u | (1u << 24));
            u.writeString("");
        }
        s.receive(u);
    };
    update(wowee::game::lfg_update_type::kAddedToQueue, true);
    wowee::network::Packet q(wowee::game::wireOpcode(Opcode::SMSG_LFG_QUEUE_STATUS));
    q.writeUInt32(261);
    for (int i = 0; i < 5; ++i) q.writeUInt32(100);
    q.writeUInt8(1); q.writeUInt8(1); q.writeUInt8(3);
    q.writeUInt32(600);
    s.receive(q);
    REQUIRE(ui.is("select('#', GetLFGQueueStats()) == 13"));
    update(wowee::game::lfg_update_type::kRemovedFromQueue, false);
    auto& gh = s.handler();
    CHECK(gh.getLfgQueueStatusDungeon() == 0);
    CHECK(gh.getLfgAvgWaitSec() == 0);
    CHECK(gh.getLfgNeedDps() == 0);
    update(wowee::game::lfg_update_type::kAddedToQueue, true);
    CHECK(ui.is("select('#', GetLFGQueueStats()) == 0"));   // no status for this queue yet
}

// ITEM_LOCKED / ITEM_UNLOCKED (FIXER AB, AA's open item): the client raises
// ITEM_LOCK_CHANGED and then ITEM_LOCKED or ITEM_UNLOCKED, with the same place,
// whenever an item's lock bit changes; ClearCursor unlocks the held item before
// its CURSOR_UPDATE. WoWee raised neither event, and a held bag item put down
// with ClearCursor raised no lock change at all.
TEST_CASE("an item's lock is announced as the client announces it", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    carry(s, 1251, 0, 0);
    ui.run("seen = {} local f = CreateFrame('Frame') "
           "for _, e in ipairs({'ITEM_LOCK_CHANGED', 'ITEM_LOCKED', 'ITEM_UNLOCKED', 'CURSOR_UPDATE'}) do "
           "f:RegisterEvent(e) end "
           "f:SetScript('OnEvent', function(self, e, a, b) "
           "seen[#seen + 1] = e .. ' ' .. tostring(a) .. ' ' .. tostring(b) .. ' ' .. "
           "tostring(select(3, GetContainerItemInfo(0, 1))) end)");
    ui.run("PickupContainerItem(0, 1)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    CHECK(ui.is("seen[#seen - 1] == 'ITEM_LOCK_CHANGED 0 1 1' and seen[#seen] == 'ITEM_LOCKED 0 1 1'"));
    ui.run("seen = {} ClearCursor()");
    INFO(ui.is("seen[1] == 'ITEM_LOCK_CHANGED 0 1 nil'"));
    CHECK(ui.is("seen[1] == 'ITEM_LOCK_CHANGED 0 1 nil'"));
    CHECK(ui.is("seen[2] == 'ITEM_UNLOCKED 0 1 nil'"));
    CHECK(ui.is("seen[3] ~= nil and seen[3]:sub(1, 13) == 'CURSOR_UPDATE'"));
    CHECK(ui.is("#seen == 3"));
}

// AB's open item (FIXER AC): the GameUI wrappers around an item's lock and
// unlock rewrite the action bars' usability right after it, so
// ACTIONBAR_UPDATE_USABLE follows ITEM_LOCKED / ITEM_UNLOCKED in the same call
// when a slot's answer moved - here an equipment set whose item is picked up.
// WoWee only found it at its next tenth-of-a-second rescan.
TEST_CASE("a lock that changes an action's use announces it at once", "[replay][interface]") {
    using wowee::game::ActionBarSlot;
    constexpr uint64_t kCloth = 0x4000000000000C21ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    carryForAuction(s, 0, kCloth, 2589, 5);
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_EQUIPMENT_SET_LIST));
    list.writeUInt32(1);
    list.writePackedGuid(0x70);
    list.writeUInt32(0);
    list.writeString("Tank");
    list.writeString("INV_Shield_06");
    for (int slot = 0; slot < 19; ++slot) list.writePackedGuid(slot == 0 ? kCloth : 0);
    s.receive(list);
    gh.setActionBarSlot(3, ActionBarSlot::EQUIPMENT_SET, 0);
    ui.run("SetCVar('equipmentManager', '1')");
    REQUIRE(ui.is("IsUsableAction(4) == 1"));
    // Once round, so the remembered answers are this session's.
    ui.run("PickupContainerItem(0, 1) ClearCursor()");
    ui.run("seen = {} local f = CreateFrame('Frame') "
           "for _, e in ipairs({'ITEM_LOCKED', 'ITEM_UNLOCKED', 'ACTIONBAR_UPDATE_USABLE'}) do "
           "f:RegisterEvent(e) end "
           "f:SetScript('OnEvent', function(self, e) seen[#seen + 1] = e .. ' ' .. tostring(IsUsableAction(4)) end)");
    ui.run("PickupContainerItem(0, 1)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    CHECK(ui.is("seen[1] == 'ITEM_LOCKED nil'"));
    CHECK(ui.is("seen[2] == 'ACTIONBAR_UPDATE_USABLE nil'"));
    CHECK(ui.is("#seen == 2"));
    ui.run("seen = {} ClearCursor()");
    CHECK(ui.is("seen[1] == 'ITEM_UNLOCKED 1'"));
    CHECK(ui.is("seen[2] == 'ACTIONBAR_UPDATE_USABLE 1'"));
    CHECK(ui.is("#seen == 2"));
    // A lock that moves no answer says nothing more.
    gh.setActionBarSlot(3, ActionBarSlot::EMPTY, 0);
    ui.run("PickupContainerItem(0, 1) ClearCursor()");
    ui.run("seen = {} PickupContainerItem(0, 1)");
    CHECK(ui.is("#seen == 1"));
    ui.run("ClearCursor()");
}

// Row 27e: the client sets the swap pending, says EQUIPMENT_SWAP_PENDING and
// rewrites the bars' usability at once; while it is pending the manager is off
// for the sets' buttons and CanUseEquipmentSets. The answer says
// EQUIPMENT_SWAP_FINISHED and rewrites them again.
TEST_CASE("a pending set swap leaves the sets' buttons unusable until it is answered",
          "[replay][interface]") {
    using wowee::game::ActionBarSlot;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_EQUIPMENT_SET_LIST));
    list.writeUInt32(1);
    list.writePackedGuid(0x70);
    list.writeUInt32(0);
    list.writeString("Tank");
    list.writeString("INV_Shield_06");
    for (int slot = 0; slot < 19; ++slot) list.writePackedGuid(0);
    s.receive(list);
    gh.setActionBarSlot(3, ActionBarSlot::EQUIPMENT_SET, 0);
    ui.run("SetCVar('equipmentManager', '1')");
    REQUIRE(ui.is("IsUsableAction(4) == 1"));
    const auto answer = [&](uint8_t result = 0) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_EQUIPMENT_SET_USE_RESULT));
        p.writeUInt8(result);
        s.receive(p);
    };
    // Once round, so the remembered answers are this session's.
    ui.run("UseEquipmentSet('Tank')");
    answer();
    ui.run("seen = {} local f = CreateFrame('Frame') "
           "for _, e in ipairs({'EQUIPMENT_SWAP_PENDING', 'EQUIPMENT_SWAP_FINISHED', 'ACTIONBAR_UPDATE_USABLE'}) do "
           "f:RegisterEvent(e) end "
           "f:SetScript('OnEvent', function(self, e) seen[#seen + 1] = e .. ' ' .. tostring(IsUsableAction(4)) end)");
    ui.run("UseEquipmentSet('Tank')");
    CHECK(ui.is("seen[1] == 'EQUIPMENT_SWAP_PENDING nil'"));
    CHECK(ui.is("seen[2] == 'ACTIONBAR_UPDATE_USABLE nil'"));
    CHECK(ui.is("#seen == 2"));
    ui.run("seen = {}");
    answer();
    CHECK(ui.is("seen[1] == 'EQUIPMENT_SWAP_FINISHED 1'"));
    CHECK(ui.is("seen[2] == 'ACTIONBAR_UPDATE_USABLE 1'"));
    CHECK(ui.is("#seen == 2"));
    CHECK(ui.is("CanUseEquipmentSets() == 1"));
    // Bags too full (4): EQUIPMENT_MANAGER_BAGS_FULL comes between the event
    // and the rewrite.
    ui.run("UseEquipmentSet('Tank') g = CreateFrame('Frame') g:RegisterEvent('UI_ERROR_MESSAGE') "
           "g:SetScript('OnEvent', function(self, e) seen[#seen + 1] = e end) seen = {}");
    answer(4);
    CHECK(ui.is("seen[1] == 'EQUIPMENT_SWAP_FINISHED 1'"));
    CHECK(ui.is("seen[2] == 'UI_ERROR_MESSAGE'"));
    CHECK(ui.is("seen[3] == 'ACTIONBAR_UPDATE_USABLE 1'"));
    CHECK(ui.is("#seen == 3"));
    ui.run("g:UnregisterAllEvents()");
    ui.run("UseEquipmentSet('Tank')");
    CHECK(ui.is("CanUseEquipmentSets() == 0"));
    answer();
    // CanUseEquipmentSets' own change of answer: ACTIONBAR_UPDATE_USABLE only
    // where a button's answer moved.
    ui.run("CanUseEquipmentSets() seen = {} SetCVar('equipmentManager', '0') CanUseEquipmentSets()");
    CHECK(ui.is("#seen == 1 and seen[1] == 'ACTIONBAR_UPDATE_USABLE nil'"));
    gh.setActionBarSlot(3, ActionBarSlot::EMPTY, 0);
    ui.run("seen = {} SetCVar('equipmentManager', '1') CanUseEquipmentSets()");
    CHECK(ui.is("#seen == 0"));
}

// A right-click with the bank open sends CMSG_AUTOBANK_ITEM and locks
// the item until the realm answers: a refusal lets
// it go; one the realm drops unanswered goes with the bank's window.
TEST_CASE("an item right-clicked into the bank is locked until the realm answers", "[replay][interface]") {
    constexpr uint64_t kLinen = 0x4000000000000B71ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    carryForAuction(s, 0, kLinen, 2589, 5);
    wowee::network::Packet open(wowee::game::wireOpcode(Opcode::SMSG_SHOW_BANK));
    open.writeUInt64(0xF130000C2E000010ull);
    s.receive(open);
    REQUIRE(s.handler().isBankOpen());
    ui.engine.dispatchOnUpdate(0.0f);
    ui.run("seen = {} local f = CreateFrame('Frame') "
           "for _, e in ipairs({'ITEM_LOCKED', 'ITEM_UNLOCKED'}) do f:RegisterEvent(e) end "
           "f:SetScript('OnEvent', function(self, e, a, b) seen[#seen + 1] = e .. ' ' .. a .. ' ' .. b end)");
    auto* inv = s.handler().getInventoryHandler();
    ui.run("UseContainerItem(0, 1)");
    REQUIRE(s.sent().of(Opcode::CMSG_AUTOBANK_ITEM).size() == 1);
    CHECK(inv->itemAwaitsRealm(kLinen));
    ui.engine.dispatchOnUpdate(0.0f);
    CHECK(ui.is("seen[1] == 'ITEM_LOCKED 0 1'"));
    CHECK(ui.is("select(3, GetContainerItemInfo(0, 1)) == 1"));
    // Locked: a second right-click sends nothing.
    ui.run("UseContainerItem(0, 1)");
    CHECK(s.sent().of(Opcode::CMSG_AUTOBANK_ITEM).size() == 1);
    // The bank is full: refused, and let go.
    wowee::network::Packet failure(wowee::game::wireOpcode(Opcode::SMSG_INVENTORY_CHANGE_FAILURE));
    failure.writeUInt8(51);       // EQUIP_ERR_BANK_FULL
    failure.writeUInt64(kLinen);
    failure.writeUInt64(0);
    failure.writeUInt8(0);
    s.receive(failure);
    CHECK_FALSE(inv->itemAwaitsRealm(kLinen));
    ui.engine.dispatchOnUpdate(0.0f);
    CHECK(ui.is("seen[2] == 'ITEM_UNLOCKED 0 1'"));
    // Asked again, and the realm says nothing (the banker out of reach as it
    // arrived): the bank's closing lets it go.
    ui.run("UseContainerItem(0, 1)");
    REQUIRE(s.sent().of(Opcode::CMSG_AUTOBANK_ITEM).size() == 2);
    CHECK(inv->itemAwaitsRealm(kLinen));
    ui.run("CloseBankFrame()");
    CHECK_FALSE(inv->itemAwaitsRealm(kLinen));
    ui.engine.dispatchOnUpdate(0.0f);
    CHECK(ui.is("select(3, GetContainerItemInfo(0, 1)) == nil"));
}

// IsInventoryItemLocked takes the bank's bag slots (68-74) and the keyring
// (87-118) as well; the bank's slots and bag slots only while a banker is
// open. A bank bag dragged out is
// locked from the drop until the realm answers, as the other places are.
TEST_CASE("IsInventoryItemLocked answers the bank's bag slots and the keyring", "[replay][interface]") {
    constexpr uint64_t kBag = 0x4000000000000B91ull, kKey = 0x4000000000000B92ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    for (const auto& [entry, name] : {std::pair{4245u, "Bag"}, std::pair{5517u, "Key"}}) {
        auto& info = gh.itemInfoCacheRef()[entry];
        info.entry = entry;
        info.valid = true;
        info.name = name;
        info.maxStack = 1;
    }
    gh.itemInfoCacheRef()[4245].containerSlots = 6;
    gh.itemInfoCacheRef()[4245].inventoryType = 18;
    s.receive(UpdateObject().create(kBag, wowee::game::ObjectType::CONTAINER,
                                    {{UF::OBJECT_FIELD_ENTRY, 4245}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    s.receive(UpdateObject().create(kKey, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 5517}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    const uint16_t bankBags = wowee::game::fieldIndex(UF::PLAYER_FIELD_BANKBAG_SLOT_1);
    const auto bagField = static_cast<uint16_t>(bankBags + 2);          // the second bank bag slot, 69
    const auto keyField = static_cast<uint16_t>(bankBags + 14 + 24 + 6);  // keyring slot 4, 90
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                      {{bagField, static_cast<uint32_t>(kBag)},
                                       {static_cast<uint16_t>(bagField + 1), static_cast<uint32_t>(kBag >> 32)},
                                       {keyField, static_cast<uint32_t>(kKey)},
                                       {static_cast<uint16_t>(keyField + 1), static_cast<uint32_t>(kKey >> 32)}}));
    REQUIRE(gh.getInventoryHandler()->ownedItemGuidAtWire(0xFF, 68) == kBag);
    REQUIRE(gh.getInventoryHandler()->ownedItemGuidAtWire(0xFF, 89) == kKey);
    // The keyring's key while it is on the cursor.
    CHECK(ui.is("IsInventoryItemLocked(90) == nil"));
    ui.run("PickupContainerItem(-2, 4)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    CHECK(ui.is("IsInventoryItemLocked(90) == 1"));
    ui.run("ClearCursor()");
    CHECK(ui.is("IsInventoryItemLocked(90) == nil"));

    wowee::network::Packet open(wowee::game::wireOpcode(Opcode::SMSG_SHOW_BANK));
    open.writeUInt64(0xF130000C2E000010ull);
    s.receive(open);
    REQUIRE(gh.isBankOpen());
    CHECK(ui.is("IsInventoryItemLocked(69) == nil"));
    ui.run("PickupBagFromSlot(69)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    CHECK(ui.is("IsInventoryItemLocked(69) == 1"));
    // Dropped into the backpack: the realm has not answered, so still locked
    // where it lies.
    ui.run("PickupContainerItem(0, 8)");
    CHECK(ui.is("not CursorHasItem()"));
    REQUIRE(gh.getInventoryHandler()->itemAwaitsRealm(kBag));
    CHECK(ui.is("IsInventoryItemLocked(69) == 1"));
    // With no banker open the bank's slots answer nothing.
    ui.run("CloseBankFrame()");
    CHECK(ui.is("IsInventoryItemLocked(69) == nil"));
}

// A bag lifted from its slot is announced where the client places that
// slot - a bank bag slot as BANK_CONTAINER -1 with 28 + n, which is what
// BankFrame's bag buttons wait for; a worn bag as its slot alone.
TEST_CASE("a bag lifted from the bank's bag slot is announced as (-1, 28 + n)", "[replay][interface]") {
    constexpr uint64_t kBankBag = 0x4000000000000BA1ull, kWornBag = 0x4000000000000BA2ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    auto& info = gh.itemInfoCacheRef()[4245];
    info.entry = 4245;
    info.valid = true;
    info.name = "Bag";
    info.maxStack = 1;
    info.containerSlots = 6;
    info.inventoryType = 18;
    for (const uint64_t guid : {kBankBag, kWornBag})
        s.receive(UpdateObject().create(guid, wowee::game::ObjectType::CONTAINER,
                                        {{UF::OBJECT_FIELD_ENTRY, 4245}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    const auto bankField = static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_FIELD_BANKBAG_SLOT_1) + 2);
    const auto wornField = static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_FIELD_INV_SLOT_HEAD) + 2 * 19);
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                      {{bankField, static_cast<uint32_t>(kBankBag)},
                                       {static_cast<uint16_t>(bankField + 1), static_cast<uint32_t>(kBankBag >> 32)},
                                       {wornField, static_cast<uint32_t>(kWornBag)},
                                       {static_cast<uint16_t>(wornField + 1), static_cast<uint32_t>(kWornBag >> 32)}}));
    wowee::network::Packet open(wowee::game::wireOpcode(Opcode::SMSG_SHOW_BANK));
    open.writeUInt64(0xF130000C2E000010ull);
    s.receive(open);
    REQUIRE(gh.isBankOpen());
    ui.run("seen = {} local f = CreateFrame('Frame') "
           "for _, e in ipairs({'ITEM_LOCK_CHANGED', 'ITEM_LOCKED', 'ITEM_UNLOCKED'}) do f:RegisterEvent(e) end "
           "f:SetScript('OnEvent', function(self, e, a, b) "
           "seen[#seen + 1] = e .. ' ' .. tostring(a) .. ' ' .. tostring(b) end)");
    // The second bank bag slot, inventory slot 69: (-1, 30).
    ui.run("PickupBagFromSlot(69)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    INFO(ui.is("seen[1] == 'ITEM_LOCK_CHANGED -1 30'"));
    CHECK(ui.is("seen[1] == 'ITEM_LOCK_CHANGED -1 30' and seen[2] == 'ITEM_LOCKED -1 30' and #seen == 2"));
    ui.run("seen = {} ClearCursor()");
    CHECK(ui.is("seen[1] == 'ITEM_LOCK_CHANGED -1 30' and seen[2] == 'ITEM_UNLOCKED -1 30' and #seen == 2"));
    // The first worn bag, inventory slot 20: the slot alone.
    ui.run("seen = {} PickupBagFromSlot(20)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    CHECK(ui.is("seen[1] == 'ITEM_LOCK_CHANGED 20 nil' and seen[2] == 'ITEM_LOCKED 20 nil' and #seen == 2"));
    ui.run("seen = {} ClearCursor()");
    CHECK(ui.is("seen[1] == 'ITEM_LOCK_CHANGED 20 nil' and seen[2] == 'ITEM_UNLOCKED 20 nil' and #seen == 2"));
}

// The way out of the bank locks as the way in - a right-click from a bank
// slot sends CMSG_AUTOSTORE_BANK_ITEM, a drag from one a move - and the lock
// is shown where the item lies, the client's places: the bank's slots and bag
// slots under -1, a bank bag's contents 5-11, the keyring -2.
TEST_CASE("an item taken out of the bank is locked where it lies until the realm answers",
          "[replay][interface]") {
    constexpr uint64_t kLinen = 0x4000000000000B81ull, kWool = 0x4000000000000B82ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    for (const auto& [guid, entry] : {std::pair{kLinen, 2589u}, std::pair{kWool, 2592u}}) {
        auto& info = gh.itemInfoCacheRef()[entry];
        info.entry = entry;
        info.valid = true;
        info.name = "Item " + std::to_string(entry);
        info.maxStack = 20;
        s.receive(UpdateObject().create(guid, wowee::game::ObjectType::ITEM,
                                        {{UF::OBJECT_FIELD_ENTRY, entry}, {UF::ITEM_FIELD_STACK_COUNT, 5}}));
    }
    const uint16_t bank = wowee::game::fieldIndex(UF::PLAYER_FIELD_BANK_SLOT_1);
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                      {{bank, static_cast<uint32_t>(kLinen)},
                                       {static_cast<uint16_t>(bank + 1), static_cast<uint32_t>(kLinen >> 32)},
                                       {static_cast<uint16_t>(bank + 2), static_cast<uint32_t>(kWool)},
                                       {static_cast<uint16_t>(bank + 3), static_cast<uint32_t>(kWool >> 32)}}));
    REQUIRE(gh.getInventory().getBankSlot(0).item.guid == kLinen);
    REQUIRE(gh.getInventory().getBankSlot(1).item.guid == kWool);
    wowee::network::Packet open(wowee::game::wireOpcode(Opcode::SMSG_SHOW_BANK));
    open.writeUInt64(0xF130000C2E000010ull);
    s.receive(open);
    REQUIRE(gh.isBankOpen());
    ui.engine.dispatchOnUpdate(0.0f);
    ui.run("seen = {} local f = CreateFrame('Frame') "
           "for _, e in ipairs({'ITEM_LOCKED', 'ITEM_UNLOCKED'}) do f:RegisterEvent(e) end "
           "f:SetScript('OnEvent', function(self, e, a, b) seen[#seen + 1] = e .. ' ' .. a .. ' ' .. tostring(b) end)");
    auto* inv = gh.getInventoryHandler();
    // Right-click out of the bank.
    ui.run("UseContainerItem(-1, 1)");
    REQUIRE(s.sent().of(Opcode::CMSG_AUTOSTORE_BANK_ITEM).size() == 1);
    CHECK(inv->itemAwaitsRealm(kLinen));
    ui.engine.dispatchOnUpdate(0.0f);
    CHECK(ui.is("seen[1] == 'ITEM_LOCKED -1 1'"));
    CHECK(ui.is("select(3, GetContainerItemInfo(-1, 1)) == 1"));
    ui.run("UseContainerItem(-1, 1)");
    CHECK(s.sent().of(Opcode::CMSG_AUTOSTORE_BANK_ITEM).size() == 1);
    // Dragged out of the bank into the backpack: locked from the pick-up on,
    // and still after the drop until the realm answers.
    ui.run("PickupContainerItem(-1, 2)");
    ui.engine.dispatchOnUpdate(0.0f);
    CHECK(ui.is("seen[2] == 'ITEM_LOCKED -1 2'"));
    ui.run("PickupContainerItem(0, 1)");
    ui.engine.dispatchOnUpdate(0.0f);
    CHECK(ui.is("not CursorHasItem()"));
    CHECK(inv->itemAwaitsRealm(kWool));
    CHECK(ui.is("select(3, GetContainerItemInfo(-1, 2)) == 1"));
    CHECK(ui.is("#seen == 2"));
    // The bank's closing lets the right-click's go; the moved one
    // waits on the realm.
    ui.run("CloseBankFrame()");
    ui.engine.dispatchOnUpdate(0.0f);
    CHECK(ui.is("seen[3] == 'ITEM_UNLOCKED -1 1'"));
    CHECK(inv->itemAwaitsRealm(kWool));
    // The other places the client names.
    auto& items = gh.inventoryRef();
    wowee::game::ItemDef def;
    def.itemId = 2589;
    def.stackCount = 1;
    def.guid = 0x4000000000000B83ull;
    REQUIRE(items.setKeyringSlot(3, def));
    def.guid = 0x4000000000000B84ull;
    items.setBankBagSize(1, 8);
    REQUIRE(items.setBankBagSlot(1, 2, def));
    def.guid = 0x4000000000000B85ull;
    items.setBankBagItem(4, def);
    const auto at = [&](uint64_t guid) {
        const auto p = wowee::addons::placeOfItem(&gh, guid);
        return p ? std::to_string(p->bag) + "/" + std::to_string(p->slot) + (p->worn ? "w" : "") : std::string("-");
    };
    CHECK(at(kLinen) == "-1/1");
    CHECK(at(0x4000000000000B83ull) == "-2/4");
    CHECK(at(0x4000000000000B84ull) == "6/3");
    CHECK(at(0x4000000000000B85ull) == "-1/33");
}

// AB's open item (FIXER AC): an item put down by a move the client sends stays
// locked - the client drops the cursor with ClearCursor(0, 1), no unlock -
// until the realm answers: the slot field that now holds it, a stack change or
// SMSG_INVENTORY_CHANGE_FAILURE naming it. WoWee unlocked it at the drop.
TEST_CASE("a moved item stays locked until the realm answers", "[replay][interface]") {
    constexpr uint64_t kLinen = 0x4000000000000B01ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    carryForAuction(s, 0, kLinen, 2589, 5);
    ui.engine.dispatchOnUpdate(0.0f);
    ui.run("seen = {} local f = CreateFrame('Frame') "
           "for _, e in ipairs({'ITEM_LOCKED', 'ITEM_UNLOCKED'}) do f:RegisterEvent(e) end "
           "f:SetScript('OnEvent', function(self, e, a, b) seen[#seen + 1] = e .. ' ' .. a .. ' ' .. b end)");
    ui.run("PickupContainerItem(0, 1)");
    REQUIRE(ui.is("seen[1] == 'ITEM_LOCKED 0 1'"));
    ui.run("seen = {} PickupContainerItem(0, 3)");
    // Two backpack slots are both the player's: CMSG_SWAP_INV_ITEM, the
    // destination's slot then the source's.
    CHECK(s.sent().of(Opcode::CMSG_SWAP_ITEM).empty());
    const auto moves = s.sent().of(Opcode::CMSG_SWAP_INV_ITEM);
    REQUIRE(moves.size() == 1);
    REQUIRE(moves.front().getSize() == 2);
    CHECK(moves.front().getData()[0] == 25);       // backpack slot 3
    CHECK(moves.front().getData()[1] == 23);       // from backpack slot 1
    CHECK(ui.is("not CursorHasItem()"));
    CHECK(ui.is("#seen == 0"));                    // no unlock at the drop
    ui.engine.dispatchOnUpdate(0.0f);
    CHECK(ui.is("#seen == 0"));                    // nor a second lock
    CHECK(s.handler().getInventoryHandler()->itemAwaitsRealm(kLinen));
    // The realm moves it: slot 1 empty, slot 3 holds it.
    const auto pack = static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_FIELD_PACK_SLOT_1));
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                      {{pack, 0u}, {static_cast<uint16_t>(pack + 1), 0u},
                                       {static_cast<uint16_t>(pack + 4), static_cast<uint32_t>(kLinen)},
                                       {static_cast<uint16_t>(pack + 5), static_cast<uint32_t>(kLinen >> 32)}}));
    CHECK_FALSE(s.handler().getInventoryHandler()->itemAwaitsRealm(kLinen));
    ui.engine.dispatchOnUpdate(0.0f);
    CHECK(ui.is("seen[1] == 'ITEM_UNLOCKED 0 3'"));
    // Refused: the failure's items are let go.
    ui.run("PickupContainerItem(0, 3)");
    ui.run("seen = {} PickupContainerItem(0, 5)");
    REQUIRE(s.handler().getInventoryHandler()->itemAwaitsRealm(kLinen));
    wowee::network::Packet failure(wowee::game::wireOpcode(Opcode::SMSG_INVENTORY_CHANGE_FAILURE));
    failure.writeUInt8(22);       // EQUIP_ERR_ITEM_LOCKED, any refusal
    failure.writeUInt64(kLinen);
    failure.writeUInt64(0);
    failure.writeUInt8(0);
    s.receive(failure);
    CHECK_FALSE(s.handler().getInventoryHandler()->itemAwaitsRealm(kLinen));
}

// T569: the realm turns an item into another in place by its entry field - a
// wrap makes it the gift (3207 -> 5043), opening turns it back. The bag reads
// the new entry at once.
TEST_CASE("an item whose entry the realm changes shows the new item (T569)", "[replay][interface]") {
    constexpr uint64_t kItem = 0x4000000000000C01ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    for (const uint32_t entry : {3207u, 5043u}) {
        auto& info = s.handler().itemInfoCacheRef()[entry];
        info.entry = entry;
        info.valid = true;
        info.name = "Item " + std::to_string(entry);
    }
    s.receive(UpdateObject().create(kItem, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 3207}, {UF::ITEM_FIELD_STACK_COUNT, 1}}));
    const auto pack = static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_FIELD_PACK_SLOT_1));
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                      {{pack, static_cast<uint32_t>(kItem)},
                                       {static_cast<uint16_t>(pack + 1), static_cast<uint32_t>(kItem >> 32)}}));
    REQUIRE(ui.is("GetContainerItemID(0, 1) == 3207"));
    const auto entry = static_cast<uint16_t>(wowee::game::fieldIndex(UF::OBJECT_FIELD_ENTRY));
    s.receive(UpdateObject().valuesAt(kItem, {{entry, 5043u}}));
    CHECK(ui.is("GetContainerItemID(0, 1) == 5043"));
    s.receive(UpdateObject().valuesAt(kItem, {{entry, 3207u}}));
    CHECK(ui.is("GetContainerItemID(0, 1) == 3207"));
}

// T568: the paper taken up to wrap is locked while wrapping lasts, so a click
// on the paper itself sends nothing; a click on another item wraps it.
TEST_CASE("wrapping paper does not wrap itself (T568)", "[replay][interface]") {
    constexpr uint64_t kPaper = 0x4000000000000C02ull, kBracers = 0x4000000000000C03ull;
    Session s;
    s.setConnected(true);
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    carryForAuction(s, 0, kPaper, 5042, 1, 0x200);
    carryForAuction(s, 1, kBracers, 3207, 1);
    ui.run("ClearCursor() UseContainerItem(0, 1)");
    REQUIRE(s.handler().wrappingItem());
    CHECK(ui.is("select(3, GetContainerItemInfo(0, 1))"));   // the paper locked
    ui.run("PickupContainerItem(0, 1)");
    CHECK(s.sent().of(Opcode::CMSG_WRAP_ITEM).empty());
    ui.run("PickupContainerItem(0, 2)");
    CHECK(s.sent().of(Opcode::CMSG_WRAP_ITEM).size() == 1);
}

// FIXER CJ: SMSG_INVENTORY_CHANGE_FAILURE naming the loot the player asked for
// (+0x18e0) lets the open loot go; a loot still waiting to be taken at once
// (+0x18e8) is shown instead (event 0xf9 with 1).
TEST_CASE("an inventory refusal of the looted item closes the loot", "[replay][interface]") {
    constexpr uint64_t kCorpse = 0xF130000BEC00160Aull;
    const auto failure = [](uint8_t code, uint64_t item) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_INVENTORY_CHANGE_FAILURE));
        p.writeUInt8(code);
        p.writeUInt64(item);
        p.writeUInt64(0);
        p.writeUInt8(0);
        return p;
    };
    const auto lootAnswer = [](uint32_t itemId) {
        wowee::network::Packet loot(wowee::game::wireOpcode(Opcode::SMSG_LOOT_RESPONSE));
        loot.writeUInt64(kCorpse);
        loot.writeUInt8(1);
        loot.writeUInt32(0);
        loot.writeUInt8(1);
        loot.writeUInt8(0);
        for (uint32_t v : {itemId, 1u, 0u, 0u, 0u}) loot.writeUInt32(v);
        loot.writeUInt8(0);
        return loot;
    };
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    s.receive(UpdateObject().create(kCorpse, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 0}, {UF::UNIT_FIELD_MAXHEALTH, 100}}, false));
    ui.run("seen = {} local f = CreateFrame('Frame') "
           "for _, e in ipairs({'LOOT_OPENED', 'LOOT_CLOSED'}) do f:RegisterEvent(e) end "
           "f:SetScript('OnEvent', function(self, e, a) seen[#seen + 1] = e .. ' ' .. tostring(a) end)");
    s.handler().lootTarget(kCorpse);
    s.receive(lootAnswer(12047));
    REQUIRE(s.handler().getInventoryHandler()->isLootWindowOpen());
    // A refusal of another item leaves it open.
    s.receive(failure(50, 0x4000000000000C01ull));
    CHECK(s.handler().getInventoryHandler()->isLootWindowOpen());
    CHECK(s.sent().of(Opcode::CMSG_LOOT_RELEASE).empty());
    // One of the looted object lets it go.
    ui.run("seen = {}");
    s.receive(failure(50, kCorpse));
    CHECK_FALSE(s.handler().getInventoryHandler()->isLootWindowOpen());
    CHECK(s.sent().of(Opcode::CMSG_LOOT_RELEASE).size() == 1);
    CHECK(ui.is("seen[1] == 'LOOT_CLOSED nil' and #seen == 1"));

    // Auto looted, its item not known yet: a refusal shows the loot.
    ui.run("seen = {}");
    s.handler().lootTarget(kCorpse);
    s.handler().setAutoLoot(true);
    s.receive(lootAnswer(990001));
    REQUIRE(s.handler().getInventoryHandler()->isLootWindowOpen());
    CHECK(ui.is("#seen == 0"));
    s.receive(failure(50, 0));
    CHECK(ui.is("seen[1] == 'LOOT_OPENED 1'"));
}

// FIXER CK: MSG_MOVE_TELEPORT_ACK lets an open loot go as moving does, and its
// answer carries the client's own clock, not the teleport's time.
TEST_CASE("a teleport closes the open loot and answers with the client's clock", "[replay][interface]") {
    constexpr uint64_t kCorpse = 0xF130000BEC00160Bull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    s.receive(UpdateObject().create(kCorpse, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 0}, {UF::UNIT_FIELD_MAXHEALTH, 100}}, false));
    s.handler().lootTarget(kCorpse);
    wowee::network::Packet loot(wowee::game::wireOpcode(Opcode::SMSG_LOOT_RESPONSE));
    loot.writeUInt64(kCorpse);
    loot.writeUInt8(1);
    loot.writeUInt32(0);
    loot.writeUInt8(1);
    loot.writeUInt8(0);
    for (uint32_t v : {12047u, 1u, 0u, 0u, 0u}) loot.writeUInt32(v);
    loot.writeUInt8(0);
    s.receive(loot);
    REQUIRE(s.handler().getInventoryHandler()->isLootWindowOpen());

    constexpr uint32_t kTeleportTime = 0x7FFF0000u;
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::MSG_MOVE_TELEPORT_ACK));
    p.writePackedGuid(Session::kPlayerGuid);
    p.writeUInt32(5);
    p.writeUInt32(0);
    p.writeUInt16(0);
    p.writeUInt32(kTeleportTime);
    for (float f : {-100.0f, 200.0f, 30.0f, 1.0f}) p.writeFloat(f);
    p.writeUInt32(0);
    s.receive(p);
    CHECK_FALSE(s.handler().getInventoryHandler()->isLootWindowOpen());
    CHECK(s.sent().of(Opcode::CMSG_LOOT_RELEASE).size() == 1);
    auto acks = s.sent().of(Opcode::MSG_MOVE_TELEPORT_ACK);
    REQUIRE(acks.size() == 1);
    auto& ack = acks.front();
    CHECK(ack.readPackedGuid() == Session::kPlayerGuid);
    CHECK(ack.readUInt32() == 5u);
    CHECK(ack.readUInt32() != kTeleportTime);
}

// FIXER CJ: SMSG_INIT_WORLD_STATES sets each value as a single update does and
// empties nothing: the client's table of held values is only ever written. WoWee
// cleared it at every INIT_WORLD_STATES and every new world.
TEST_CASE("INIT_WORLD_STATES keeps the values it does not name", "[replay][interface]") {
    const auto init = [](uint32_t map, uint32_t zone, std::vector<std::pair<uint32_t, uint32_t>> pairs) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_INIT_WORLD_STATES));
        p.writeUInt32(map);
        p.writeUInt32(zone);
        p.writeUInt32(0);
        p.writeUInt16(static_cast<uint16_t>(pairs.size()));
        for (const auto& [k, v] : pairs) {
            p.writeUInt32(k);
            p.writeUInt32(v);
        }
        return p;
    };
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    // The interface is there from the start: nothing owed until it goes.
    s.handler().setInterfaceLoaded(true);
    ui.run("n = 0 local f = CreateFrame('Frame') f:RegisterEvent('UPDATE_WORLD_STATES') "
           "f:SetScript('OnEvent', function() n = n + 1 end)");
    s.receive(init(489, 3277, {{1581, 2}, {1582, 3}}));
    CHECK(s.handler().getWorldState(1581) == 2u);
    CHECK(ui.is("n == 1"));
    // The next place's packet names only one of them.
    s.receive(init(1, 14, {{1581, 0}, {3191, 8}}));
    CHECK(s.handler().getWorldState(1581) == 0u);
    CHECK(s.handler().getWorldState(1582) == 3u);
    CHECK(s.handler().getWorldState(3191) == 8u);
    CHECK(ui.is("n == 2"));
    // The same again moves nothing: no event.
    s.receive(init(1, 14, {{1581, 0}, {3191, 8}}));
    CHECK(ui.is("n == 2"));
    // A key not held yet that comes with 0 is no change either.
    s.receive(init(1, 14, {{4000, 0}}));
    CHECK(ui.is("n == 2"));
    s.receive(init(1, 14, {{4001, 1}}));
    CHECK(ui.is("n == 3"));
    // V829 (c): said while no interface was loaded (a login's INIT), it is
    // said again when the interface is there - once per packet that raised
    // it (the INIT and a single update here), as the client hears each.
    s.handler().setInterfaceLoaded(false);
    s.receive(init(530, 3483, {{4001, 1}}));
    CHECK(ui.is("n == 4"));
    wowee::network::Packet single(wowee::game::wireOpcode(Opcode::SMSG_UPDATE_WORLD_STATE));
    single.writeUInt32(4002);
    single.writeUInt32(7);
    s.receive(single);
    CHECK(ui.is("n == 5"));
    s.handler().sayWorldStatesUnheard();
    CHECK(ui.is("n == 7"));
    s.handler().sayWorldStatesUnheard();
    CHECK(ui.is("n == 7"));
    // Heard at once: nothing owed.
    s.handler().setInterfaceLoaded(true);
    s.receive(init(571, 4395, {{4001, 1}}));
    CHECK(ui.is("n == 8"));
    s.handler().sayWorldStatesUnheard();
    CHECK(ui.is("n == 8"));
    // Row 163: each first draws the map's areas again for its view, which says
    // WORLD_MAP_UPDATE.
    ui.run("seq = {} local g = CreateFrame('Frame') g:RegisterEvent('WORLD_MAP_UPDATE') "
           "g:RegisterEvent('UPDATE_WORLD_STATES') g:SetScript('OnEvent', function(self, e) seq[#seq + 1] = e end)");
    s.receive(init(571, 4395, {{4001, 2}}));
    CHECK(ui.is("#seq == 2 and seq[1] == 'WORLD_MAP_UPDATE' and seq[2] == 'UPDATE_WORLD_STATES'"));
    s.receive(single);
    CHECK(ui.is("#seq == 4 and seq[3] == 'WORLD_MAP_UPDATE' and seq[4] == 'UPDATE_WORLD_STATES'"));
}

// FIXER CJ: SMSG_SPIRIT_HEALER_CONFIRM asks only a ghost, and only with the
// spirit healer in sight within its combat reach plus 4 yards; a packet naming
// no one accepts for the one named last at once (CMSG_SPIRIT_HEALER_ACTIVATE).
TEST_CASE("SPIRIT_HEALER_CONFIRM asks a ghost beside the healer", "[replay][interface]") {
    constexpr uint64_t kHealer = 0xF13000177D000501ull;
    const auto confirm = [](uint64_t guid) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_SPIRIT_HEALER_CONFIRM));
        p.writeUInt64(guid);
        return p;
    };
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 1}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::PLAYER_FLAGS, 0x10}});
    Interface ui(s);
    s.setConnected(true);
    s.receive(UpdateObject().create(kHealer, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}}, false));
    REQUIRE(s.handler().isPlayerGhost());
    auto healer = s.handler().getEntityManager().getEntity(kHealer);
    auto me = s.handler().getEntityManager().getEntity(Session::kPlayerGuid);
    REQUIRE(healer);
    REQUIRE(me);
    // Too far: nothing.
    healer->setPosition(me->getX() + 20.0f, me->getY(), me->getZ(), 0.0f);
    s.receive(confirm(kHealer));
    CHECK(s.handler().spiritHealerConfirmGuid() == 0);
    // Beside the ghost: asked.
    healer->setPosition(me->getX() + 3.0f, me->getY(), me->getZ(), 0.0f);
    s.receive(confirm(kHealer));
    CHECK(s.handler().spiritHealerConfirmGuid() == kHealer);
    CHECK(s.sent().of(Opcode::CMSG_SPIRIT_HEALER_ACTIVATE).empty());
    // None named: the last one, accepted at once.
    s.receive(confirm(0));
    CHECK(s.sent().of(Opcode::CMSG_SPIRIT_HEALER_ACTIVATE).size() == 1);
}

// SMSG_BINDER_CONFIRM -> the client's handler: CONFIRM_BINDER only with the
// innkeeper a unit in sight within its combat reach plus 4 yards (event review
// 1c3).
TEST_CASE("CONFIRM_BINDER asks only beside the innkeeper", "[replay][interface]") {
    constexpr uint64_t kInnkeeper = 0xF13000197A000601ull;
    const auto confirm = [](uint64_t guid) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_BINDER_CONFIRM));
        p.writeUInt64(guid);
        return p;
    };
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("asked = 0 local f = CreateFrame('Frame') f:RegisterEvent('CONFIRM_BINDER') "
           "f:SetScript('OnEvent', function() asked = asked + 1 end)");
    s.receive(UpdateObject().create(kInnkeeper, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}}, false));
    auto inn = s.handler().getEntityManager().getEntity(kInnkeeper);
    auto me = s.handler().getEntityManager().getEntity(Session::kPlayerGuid);
    REQUIRE(inn);
    REQUIRE(me);
    inn->setPosition(me->getX() + 20.0f, me->getY(), me->getZ(), 0.0f);
    s.receive(confirm(kInnkeeper));
    CHECK(ui.is("asked == 0"));
    s.receive(confirm(0xF13000197A000999ull));   // nobody in sight
    CHECK(ui.is("asked == 0"));
    inn->setPosition(me->getX() + 3.0f, me->getY(), me->getZ(), 0.0f);
    s.receive(confirm(kInnkeeper));
    CHECK(ui.is("asked == 1"));
    CHECK(s.handler().getBinderGuid() == kInnkeeper);
}

// T540: the spirit healer and a resurrect offer are two things: AcceptResurrect
// answers the offer whatever the healer asked since, and AcceptXPLoss the
// healer.
TEST_CASE("a resurrect offer is not taken over by the spirit healer (T540)", "[replay][interface]") {
    constexpr uint64_t kHealer = 0xF13000195B001937ull;
    constexpr uint64_t kPriest = 0xF13001123A000016ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 1}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::PLAYER_FLAGS, 0x10}});
    s.setConnected(true);
    s.receive(UpdateObject().create(kHealer, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}}, false));
    auto healer = s.handler().getEntityManager().getEntity(kHealer);
    auto me = s.handler().getEntityManager().getEntity(Session::kPlayerGuid);
    REQUIRE(healer);
    REQUIRE(me);
    healer->setPosition(me->getX() + 3.0f, me->getY(), me->getZ(), 0.0f);
    {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_RESURRECT_REQUEST));
        p.writeUInt64(kPriest);
        p.writeUInt32(8);
        p.writeString("Laurena");
        p.writeUInt8(0);
        p.writeUInt8(1);
        s.receive(p);
    }
    {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_SPIRIT_HEALER_CONFIRM));
        p.writeUInt64(kHealer);
        s.receive(p);
    }
    REQUIRE(s.handler().spiritHealerConfirmGuid() == kHealer);
    s.handler().acceptResurrect();
    CHECK(s.sent().of(Opcode::CMSG_SPIRIT_HEALER_ACTIVATE).empty());
    REQUIRE(s.sent().of(Opcode::CMSG_RESURRECT_RESPONSE).size() == 1);
    // AcceptXPLoss's call: the healer, beside it.
    s.handler().confirmSpiritHealer(0);
    CHECK(s.sent().of(Opcode::CMSG_SPIRIT_HEALER_ACTIVATE).size() == 1);
}

// T423 (FIXER AD): an item's use goes out through the cast routine, which fires
// UNIT_SPELLCAST_SENT with the spell's name and rank; WoWee raised it for spell
// casts only.
TEST_CASE("using an item raises UNIT_SPELLCAST_SENT (T423)", "[replay][interface]") {
    constexpr uint64_t kWater = 0x4000000000000B31ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    carryForAuction(s, 0, kWater, 159, 5);
    auto& info = gh.itemInfoCacheRef()[159];
    info.spells[0].spellId = 430;
    info.spells[0].spellTrigger = 0;
    gh.spellNameCacheRef()[430].name = "Drink";
    ui.run("sent = nil local f = CreateFrame('Frame') f:RegisterEvent('UNIT_SPELLCAST_SENT') "
           "f:SetScript('OnEvent', function(self, e, u, name, rank, target) sent = u .. '/' .. name .. '/' .. target end)");
    ui.run("UseContainerItem(0, 1)");
    REQUIRE(s.sent().of(Opcode::CMSG_USE_ITEM).size() == 1);
    CHECK(ui.is("sent ~= nil and sent:sub(1, 13) == 'player/Drink/'"));
}

// T583: an item that begins a quest is asked about, not used, however it is
// used - /use and UseItemByName sent CMSG_USE_ITEM, which the realm answers
// with nothing.
TEST_CASE("a quest-starting item offers its quest by name too (T583)", "[replay][interface]") {
    constexpr uint64_t kStarter = 0x4000000000000B32ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    carryForAuction(s, 0, kStarter, 18706, 1);
    gh.itemInfoCacheRef()[18706].startQuestId = 7810;
    wowee::game::ItemDef def = gh.inventoryRef().getBackpackSlot(0).item;
    def.startQuestId = 7810;
    REQUIRE(gh.inventoryRef().setBackpackSlot(0, def));
    gh.useItemBySlot(0);
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).empty());
    CHECK(s.sent().of(Opcode::CMSG_QUESTGIVER_QUERY_QUEST).size() == 1);
    ui.run("UseItemByName('Item 18706')");
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).empty());
    CHECK(s.sent().of(Opcode::CMSG_QUESTGIVER_QUERY_QUEST).size() == 2);
}

// T602: an item with nothing to use (no use spell, no text, no loot) is no cast
// - the client returns and sends nothing; with control lost it says
// ERR_CLIENT_LOCKED_OUT (game error 0x88) first.
TEST_CASE("an item with nothing to use sends nothing (T602)", "[replay][interface]") {
    constexpr uint64_t kFlour = 0x4000000000000B33ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    carryForAuction(s, 0, kFlour, 30817, 15);
    ui.run("said = nil local f = CreateFrame('Frame') f:RegisterEvent('UI_ERROR_MESSAGE') "
           "f:SetScript('OnEvent', function(self, e, msg) said = msg end)");
    gh.useItemBySlot(0);
    ui.run("UseContainerItem(0, 1)");
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).empty());
    CHECK(ui.is("said == nil"));
    // Given a use spell, it is used.
    auto& info = gh.itemInfoCacheRef()[30817];
    info.spells[0].spellId = 430;
    info.spells[0].spellTrigger = 0;
    gh.spellNameCacheRef()[430].name = "Drink";
    gh.useItemBySlot(0);
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).size() == 1);
}

// T580: the use goes out as a cast does, which gets the player down first
// (autoDismount) - the hearthstone from the saddle.
TEST_CASE("using an item while mounted gets the player down first (T580)", "[replay][interface]") {
    constexpr uint64_t kStone = 0x4000000000000B32ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::UNIT_FIELD_MOUNTDISPLAYID, 2404}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    REQUIRE(gh.isMounted());
    carryForAuction(s, 0, kStone, 6948, 1);
    auto& info = gh.itemInfoCacheRef()[6948];
    info.spells[0].spellId = 8690;
    info.spells[0].spellTrigger = 0;
    gh.spellNameCacheRef()[8690].name = "Hearthstone";
    ui.run("UseContainerItem(0, 1)");
    CHECK(s.sent().of(Opcode::CMSG_CANCEL_MOUNT_AURA).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).size() == 1);
}

// FIXER CL: the client reads the name by its length, then the byte
// ResurrectHasSickness answers and the byte ResurrectHasTimer answers; the
// client turns a summon down at once while dead.
TEST_CASE("resurrect offer flags and a summon while dead", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 0}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    REQUIRE(s.handler().isPlayerDead());
    ui.run("offers = {} summons = 0 local f = CreateFrame('Frame') f:RegisterEvent('RESURRECT_REQUEST') "
           "f:RegisterEvent('CONFIRM_SUMMON') f:SetScript('OnEvent', function(self, e, a) "
           "if e == 'CONFIRM_SUMMON' then summons = summons + 1 else offers[#offers + 1] = a end end)");
    const auto offer = [&](uint8_t first, uint8_t second) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_RESURRECT_REQUEST));
        p.writeUInt64(0xF130000000000A01ull);
        p.writeUInt32(5);
        p.writeString("Anna");
        p.writeUInt8(first);
        p.writeUInt8(second);
        s.receive(p);
    };
    offer(0, 1);
    CHECK(ui.is("offers[1] == 'Anna'"));
    CHECK(ui.is("ResurrectHasSickness() == nil and ResurrectHasTimer() == 1"));
    offer(1, 0);
    CHECK(ui.is("ResurrectHasSickness() == 1 and ResurrectHasTimer() == nil"));

    wowee::network::Packet summon(wowee::game::wireOpcode(Opcode::SMSG_SUMMON_REQUEST));
    summon.writeUInt64(0x0000000000001001ull);
    summon.writeUInt32(1519);
    summon.writeUInt32(120000);
    s.receive(summon);
    const auto answers = s.sent().of(Opcode::CMSG_SUMMON_RESPONSE);
    REQUIRE(answers.size() == 1);
    CHECK(ui.is("summons == 0"));
}

// FIXER CL: the use of an item is a pending cast that keeps its item; an
// inventory refusal naming the item cancels it before it started
// (FAILED_QUIET).
TEST_CASE("an inventory refusal cancels the item's not started use", "[replay][interface]") {
    constexpr uint64_t kWater = 0x4000000000000B31ull;
    const auto failure = [](uint64_t item) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_INVENTORY_CHANGE_FAILURE));
        p.writeUInt8(50);
        p.writeUInt64(item);
        p.writeUInt64(0);
        p.writeUInt8(0);
        return p;
    };
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    carryForAuction(s, 0, kWater, 159, 5);
    auto& info = gh.itemInfoCacheRef()[159];
    info.spells[0].spellId = 430;
    info.spells[0].spellTrigger = 0;
    gh.spellNameCacheRef()[430].name = "Drink";
    ui.run("quiet = {} local f = CreateFrame('Frame') f:RegisterEvent('UNIT_SPELLCAST_FAILED_QUIET') "
           "f:SetScript('OnEvent', function(self, e, u, name, rank, count) quiet[#quiet + 1] = u .. '/' .. name end)");
    ui.run("UseContainerItem(0, 1)");
    REQUIRE(s.sent().of(Opcode::CMSG_USE_ITEM).size() == 1);
    // Another item's refusal leaves the use.
    s.receive(failure(0x4000000000000C01ull));
    CHECK(ui.is("#quiet == 0"));
    // The item's own ends it, once.
    s.receive(failure(kWater));
    CHECK(ui.is("#quiet == 1 and quiet[1] == 'player/Drink'"));
    s.receive(failure(kWater));
    CHECK(ui.is("#quiet == 1"));
}

// The item's own teardown puts its not started use down too; another item's
// going leaves it.
TEST_CASE("an item gone cancels its not started use", "[replay][interface]") {
    constexpr uint64_t kWater = 0x4000000000000B35ull, kOther = 0x4000000000000B36ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    carryForAuction(s, 0, kWater, 159, 5);
    carryForAuction(s, 1, kOther, 2589, 5);
    auto& info = gh.itemInfoCacheRef()[159];
    info.spells[0].spellId = 430;
    info.spells[0].spellTrigger = 0;
    gh.spellNameCacheRef()[430].name = "Drink";
    ui.run("quiet = {} local f = CreateFrame('Frame') f:RegisterEvent('UNIT_SPELLCAST_FAILED_QUIET') "
           "f:SetScript('OnEvent', function(self, e, u, name) quiet[#quiet + 1] = u .. '/' .. name end)");
    ui.run("UseContainerItem(0, 1)");
    REQUIRE(s.sent().of(Opcode::CMSG_USE_ITEM).size() == 1);
    const auto destroy = [&](uint64_t guid) {
        wowee::network::Packet gone(wowee::game::wireOpcode(Opcode::SMSG_DESTROY_OBJECT));
        gone.writeUInt64(guid);
        gone.writeUInt8(0);
        s.receive(gone);
    };
    destroy(kOther);
    CHECK(ui.is("#quiet == 0"));
    destroy(kWater);
    CHECK(ui.is("#quiet == 1 and quiet[1] == 'player/Drink'"));
}

// A unit's death fails the player's pending casts aimed at it, TARGETS_DEAD ->
// UNIT_SPELLCAST_FAILED; another unit's death leaves them.
TEST_CASE("a unit's death fails the casts aimed at it", "[replay][interface]") {
    constexpr uint32_t kBolt = 686;
    constexpr uint64_t kWolf = 0xF130000BEC001601ull, kBoar = 0xF130000BEC001602ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80},
                   {UF::UNIT_FIELD_FLAGS, 0x8}});
    s.setConnected(true);
    Interface ui(s);
    s.handler().spellNameCacheRef()[kBolt].name = "Bolt";
    s.handler().spellNameCacheRef()[kBolt].implicitTargetsA[0] = 6;  // the enemy targeted
    wowee::network::Packet known(wowee::game::wireOpcode(Opcode::SMSG_INITIAL_SPELLS));
    known.writeUInt8(0);
    known.writeUInt16(1);
    known.writeUInt32(kBolt);
    known.writeUInt16(0);
    known.writeUInt16(0);
    s.receive(known);
    for (uint64_t guid : {kWolf, kBoar})
        s.receive(UpdateObject().create(guid, wowee::game::ObjectType::UNIT,
                                        {{UF::UNIT_FIELD_HEALTH, 50}, {UF::UNIT_FIELD_MAXHEALTH, 50},
                                         {UF::UNIT_FIELD_FACTIONTEMPLATE, 14}}));
    REQUIRE(s.handler().unitMayAttack(Session::kPlayerGuid, kWolf));
    ui.run("failed = {} local f = CreateFrame('Frame') f:RegisterEvent('UNIT_SPELLCAST_FAILED') "
           "f:SetScript('OnEvent', function(self, e, u, name) failed[#failed + 1] = u .. '/' .. name end)");
    s.handler().castSpell(kBolt, kWolf);
    REQUIRE(s.sent().of(Opcode::CMSG_CAST_SPELL).size() == 1);
    s.receive(UpdateObject().values(kBoar, {{UF::UNIT_FIELD_HEALTH, 0}}));
    CHECK(ui.is("#failed == 0"));
    s.receive(UpdateObject().values(kWolf, {{UF::UNIT_FIELD_HEALTH, 0}}));
    CHECK(ui.is("#failed == 1 and failed[1] == 'player/Bolt'"));
}

// T482: the client asks the client first; an unmet requirement is the client's
// game error (0xa9 ERR_CANT_USE_ITEM), nothing sent.
TEST_CASE("an item whose requirements are not met is not used (T482)", "[replay][interface]") {
    constexpr uint64_t kDummy = 0x4000000000000B41ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    carryForAuction(s, 0, kDummy, 4392, 1);
    auto& info = gh.itemInfoCacheRef()[4392];
    info.spells[0].spellId = 4072;
    info.spells[0].spellTrigger = 0;
    info.requiredSkill = 202;  // Engineering, not learnt
    info.requiredSkillRank = 185;
    gh.spellNameCacheRef()[4072].name = "Advanced Target Dummy";
    ui.run("said, sent = nil, nil local f = CreateFrame('Frame') f:RegisterEvent('UI_ERROR_MESSAGE') "
           "f:RegisterEvent('UNIT_SPELLCAST_SENT') "
           "f:SetScript('OnEvent', function(self, e, msg) if e == 'UI_ERROR_MESSAGE' then said = msg else sent = 1 end end)");
    ui.run("UseContainerItem(0, 1)");
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).empty());
    CHECK(ui.is("sent == nil and said ~= nil and (said == ERR_CANT_USE_ITEM or said == \"You can't use that item.\")"));
    info.requiredSkill = 0;
    info.requiredSkillRank = 0;
    ui.run("UseContainerItem(0, 1)");
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).size() == 1);
}

// T482's rest: the client's honor rank (PLAYER_FIELD_BYTES byte 3) and, on an
// arena map, the client's arena test before it (0xaa).
TEST_CASE("an item's honor rank and the arena test refuse its use (T482)", "[replay][interface]") {
    constexpr uint64_t kPotion = 0x4000000000000B42ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    carryForAuction(s, 0, kPotion, 33447, 5);
    auto& info = gh.itemInfoCacheRef()[33447];
    info.spells[0].spellId = 43185;
    info.spells[0].spellTrigger = 0;
    info.spells[0].charges = -1;
    gh.spellNameCacheRef()[43185].name = "Healing Potion";
    ui.run("said = nil local f = CreateFrame('Frame') f:RegisterEvent('UI_ERROR_MESSAGE') "
           "f:SetScript('OnEvent', function(self, e, msg) said = msg end)");

    info.requiredHonorRank = 5;
    ui.run("UseContainerItem(0, 1)");
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).empty());
    CHECK(ui.is("said == ERR_CANT_USE_ITEM or said == \"You can't use that item.\""));
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_FIELD_BYTES, 5u << 24}}));
    ui.run("UseContainerItem(0, 1)");
    REQUIRE(s.sent().of(Opcode::CMSG_USE_ITEM).size() == 1);
    info.requiredHonorRank = 0;

    // Nagrand Arena (InstanceType 4): charges under zero are refused.
    gh.currentMapIdRef() = 559;
    gh.mapInstanceTypeCacheRef()[559] = 4;
    ui.run("said = nil UseContainerItem(0, 1)");
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).size() == 1);
    CHECK(ui.is("said == ERR_CANT_USE_ITEM_IN_ARENA or said == \"You can't use that item in an arena.\""));
    // ItemFlags 0x200000 lifts the arena test.
    info.itemFlags |= 0x00200000u;
    ui.run("UseContainerItem(0, 1)");
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).size() == 2);
    info.itemFlags &= ~0x00200000u;
    // Charges kept, a cooldown over 15 minutes refused; 15 minutes is not.
    info.spells[0].charges = 0;
    info.spells[0].cooldown = 900001;
    ui.run("UseContainerItem(0, 1)");
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).size() == 2);
    info.spells[0].cooldown = 900000;
    info.spells[0].categoryCooldown = 900001;
    ui.run("UseContainerItem(0, 1)");
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).size() == 2);
    info.spells[0].categoryCooldown = 900000;
    ui.run("UseContainerItem(0, 1)");
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).size() == 3);
}

// UseInventoryItem's slots: the worn slots, the bank and the key ring, not the
// backpack; the worn item is used where it is worn, not the first copy of its
// entry in the bags.
TEST_CASE("UseInventoryItem uses the slot's own item, in the client's ranges", "[replay][interface]") {
    constexpr uint64_t kCarried = 0x4000000000000C01ull, kWorn = 0x4000000000000C02ull,
                       kKey = 0x4000000000000C03ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    carryForAuction(s, 0, kCarried, 21180, 1);
    auto& info = gh.itemInfoCacheRef()[21180];
    info.inventoryType = 12;  // trinket
    info.spells[0].spellId = 25746;
    info.spells[0].spellTrigger = 0;
    gh.spellNameCacheRef()[25746].name = "Damage Absorb";
    wowee::game::ItemDef worn;
    worn.itemId = 21180;
    worn.name = info.name;
    worn.guid = kWorn;
    worn.stackCount = 1;
    REQUIRE(gh.inventoryRef().setEquipSlot(wowee::game::EquipSlot::TRINKET1, worn));
    gh.equipSlotGuidsRef()[12] = kWorn;
    auto& key = gh.itemInfoCacheRef()[7146];
    key.entry = 7146;
    key.valid = true;
    key.name = "Key";
    // With a use of its own: one with nothing to use sends nothing (T602).
    key.spells[0].spellId = 25746;
    key.spells[0].spellTrigger = 0;
    wowee::game::ItemDef keyDef;
    keyDef.itemId = 7146;
    keyDef.name = "Key";
    keyDef.guid = kKey;
    keyDef.stackCount = 1;
    REQUIRE(gh.inventoryRef().setKeyringSlot(0, keyDef));
    ui.run("UseInventoryItem(24)");  // the backpack's first slot: refused
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).empty());
    ui.run("UseInventoryItem(0)");   // the ammo's -1: nothing
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).empty());
    ui.run("UseInventoryItem(24.9)");  // truncated: still the backpack
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).empty());
    ui.run("UseInventoryItem(13.9)");  // truncated: slot 13
    auto uses = s.sent().of(Opcode::CMSG_USE_ITEM);
    REQUIRE(uses.size() == 1);
    CHECK(uses[0].readUInt8() == 0xFF);
    CHECK(uses[0].readUInt8() == 12);
    ui.run("UseInventoryItem(87)");  // the key ring's first slot
    uses = s.sent().of(Opcode::CMSG_USE_ITEM);
    REQUIRE(uses.size() == 2);
    CHECK(uses[1].readUInt8() == 0xFF);
    CHECK(uses[1].readUInt8() == 86);
}

// T478: an item whose use spell is still in the history - here the equip
// cooldown SMSG_ITEM_COOLDOWN puts there - is refused by the cast routine's
// checks with SPELL_FAILED_NOT_READY, and nothing is sent.
TEST_CASE("an item on cooldown is not used (T478)", "[replay][interface]") {
    constexpr uint64_t kWater = 0x4000000000000B41ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    carryForAuction(s, 0, kWater, 159, 5);
    auto& info = gh.itemInfoCacheRef()[159];
    info.spells[0].spellId = 430;
    info.spells[0].spellTrigger = 0;
    gh.spellNameCacheRef()[430].name = "Drink";
    ui.run("UseContainerItem(0, 1)");
    REQUIRE(s.sent().of(Opcode::CMSG_USE_ITEM).size() == 1);
    wowee::network::Packet cooldown(wowee::game::wireOpcode(Opcode::SMSG_ITEM_COOLDOWN));
    cooldown.writeUInt64(kWater);
    cooldown.writeUInt32(430);
    s.receive(cooldown);
    ui.run("said = nil local f = CreateFrame('Frame') f:RegisterEvent('UI_ERROR_MESSAGE') "
           "f:SetScript('OnEvent', function(self, e, msg) said = msg end)");
    ui.run("UseContainerItem(0, 1)");
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).size() == 1);
    // T624: an item's refusal is ITEM_NOT_READY.
    CHECK(ui.is("said ~= nil and (said == ERR_ITEM_COOLDOWN or said == 'Item is not ready yet.')"));
}

// T623: an item's use goes through the cast routine's checks: on the move a
// spell broken by moving is refused (0x33) and nothing is sent; standing, it
// goes.
TEST_CASE("an item's spell broken by moving is refused on the move (T623)", "[replay][interface]") {
    constexpr uint64_t kStone = 0x4000000000000B51ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    carryForAuction(s, 0, kStone, 6948, 1);
    auto& info = gh.itemInfoCacheRef()[6948];
    info.spells[0].spellId = 8690;
    info.spells[0].spellTrigger = 0;
    auto& spell = gh.spellNameCacheRef()[8690];
    spell.name = "Hearthstone";
    spell.interruptFlags = 0x1;
    spell.auraInterruptFlags = 0x8;
    gh.movementInfoRef().flags |= static_cast<uint32_t>(wowee::game::MovementFlags::FORWARD);
    ui.run("UseContainerItem(0, 1)");
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).empty());
    gh.movementInfoRef().flags &= ~static_cast<uint32_t>(wowee::game::MovementFlags::FORWARD);
    ui.run("UseContainerItem(0, 1)");
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).size() == 1);
}

// T480: the key ring's inventory slots 87-118 are slots the client takes
// (0x56-0x75), so GetInventoryItem* and GameTooltip:SetInventoryItem read the
// key there - the key ring's tooltip comes only that way in containerframe.lua.
TEST_CASE("a key ring slot answers as an inventory slot (T480)", "[replay][interface]") {
    constexpr uint64_t kKey = 0x4000000000000B31ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    auto& info = gh.itemInfoCacheRef()[7146];
    info.entry = 7146;
    info.valid = true;
    info.name = "Key";
    wowee::game::ItemDef key;
    key.itemId = 7146;
    key.name = "Key";
    key.guid = kKey;
    key.stackCount = 1;
    REQUIRE(gh.inventoryRef().setKeyringSlot(1, key));
    gh.keyringSlotGuidsRef()[1] = kKey;
    CHECK(ui.is("KeyRingButtonIDToInvSlotID(2) == 88"));
    CHECK(ui.is("GetInventoryItemLink('player', 88) ~= nil"));
    CHECK(ui.is("GetInventoryItemLink('player', 88):find('item:7146') ~= nil"));
    CHECK(ui.is("GetInventoryItemID('player', 88) == 7146"));
    CHECK(ui.is("GetInventoryItemCount('player', 88) == 1"));
    CHECK(ui.is("GetInventoryItemLink('player', 87) == nil"));
    ui.run("krTip = CreateFrame('GameTooltip', 'KeyRingAnswerTip', UIParent) "
           "krTip:SetOwner(UIParent, 'ANCHOR_NONE') "
           "kr = krTip:SetInventoryItem('player', 88)");
    CHECK(ui.is("kr == 1"));
    CHECK(ui.is("krTip:NumLines() > 0"));
}

// Reviews against the client: FontString:GetFieldSize is 8191;
// SetBackdropColor the client reads the colour and keeps it only with a
// backdrop; ColorSelect:GetColorRGB the client answers bytes; a Font's GetAlpha
// the client's handler a byte * 0.00392156; Animation:IsDelaying
// is false while stopped; the Battle.net getters check their arguments only
// when connected, so off it they raise nothing. T488: SendChatMessage's own
// checks; T490: usage lines.
TEST_CASE("SendChatMessage and the usage lines as the client's (T488, T490)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    const auto err = [&](const std::string& call, const std::string& text) {
        return ui.is("select(2, pcall(function() " + call + " end)):find('" + text + "', 1, true) ~= nil");
    };
    CHECK(err("SendChatMessage()", "Usage: SendChatMessage(text [,type] [,language] [,targetPlayer])"));
    CHECK(err("SendChatMessage('x', 'FOOBAR')", "SendChatMessage(): Unknown chat type"));
    CHECK(err("SendChatMessage('x', 'WHISPER')", "SendChatMessage(): Whisper message missing target player!"));
    CHECK(err("SendChatMessage('x', 'CHANNEL', nil, '')", "SendChatMessage(): Channel send missing channel number"));
    ui.run("SendChatMessage('x', 'CHANNEL', nil, 'nochannel') SendChatMessage('', 'SAY')");
    CHECK(s.sent().of(Opcode::CMSG_MESSAGECHAT).empty());
    CHECK(err("NotifyInspect()", "Usage: NotifyInspect(unit)"));
    CHECK(err("GetAchievementLink()", "Usage: GetAchievementLink(achievementID)"));
    CHECK(err("SelectStationery()", "Usage: SelectStationery(index)"));
    CHECK(err("UpdateMapHighlight(1)", "Usage: UpdateMapHighlight(x, y)"));
    CHECK(err("TakeTaxiNode()", "Usage: TakeTaxiNode(slot)"));
    CHECK(err("ClickTradeButton()", "Usage: ClickTradeButton(index)"));
    CHECK(err("GetGuildBankTabPermissions()", "Usage: GetGuildBankTabPermissions(tab)"));
    CHECK(err("CanEditGuildTabInfo()", "Usage: CanEditGuildTabInfo(tab)"));
    CHECK(err("GetUnitHealthModifier()", "Usage: GetUnitHealthModifier(\"unit\")"));
    CHECK(err("GetUnitMaxHealthModifier()", "Usage: GetUnitMaxHealthModifier(\"unit\")"));
    CHECK(err("GetUnitPowerModifier()", "Usage: GetUnitPowerModifier(\"unit\")"));
    CHECK(err("UnitRangedAttackPower()", "Usage: UnitAttackPower(\"unit\")"));
    CHECK(err("GetBattlefieldFlagPosition()", "Usage: GetBattlefieldFlagPosition(index)"));
    CHECK(err("GetLFDLockInfo(1)", "Usage: GetLFDLockInfo(dungeonID, playerIndex)"));
    CHECK(err("GetCompanionCooldown('MOUNT', 0)", "Usage: GetCompanionCooldown(type, index)"));
    CHECK(err("SearchLFGGetResults()", "Usage: SearchLFGGetResults(index)"));
    CHECK(err("SearchLFGGetEncounterResults(1)", "Usage: SearchLFGGetEncounterResults(index, encounterIndex)"));
    CHECK(err("SetDungeonMapLevel()", "Usage: SetDungeonMapLevel(level)"));
    CHECK(err("SetSelectedMute()", "Usage: SetSelectedMute(index)"));
}

// T488 rest: the UTF-8 test before the language, the group's types asked of the
// group (leader types on the wire), the line cut at its first break and its
// escapes walked after the tokens.
TEST_CASE("SendChatMessage's text, group and escape checks as the client's (T488)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    const auto err = [&](const std::string& call, const std::string& text) {
        return ui.is("select(2, pcall(function() " + call + " end)):find('" + text + "', 1, true) ~= nil");
    };
    const auto chats = [&] { return s.sent().of(Opcode::CMSG_MESSAGECHAT); };
    const auto lastType = [&] {
        auto p = chats().back();
        return p.readUInt32();
    };
    // The UTF-8 test comes before the language is read.
    CHECK(err("SendChatMessage('a\\200b', 'SAY', 'NoSuchLanguage')", "SendChatMessage(): Chat message must be UTF-8 text"));
    CHECK(err("SendChatMessage('x', 'SAY', 'NoSuchLanguage', '')", "SendChatMessage(): Unknown language"));
    // The language before the whisper's target.
    CHECK(err("SendChatMessage('x', 'WHISPER', 'NoSuchLanguage')", "SendChatMessage(): Unknown language"));
    CHECK(err("SendChatMessage('a |Tx|t', 'SAY')", "SendChatMessage(): Invalid escape code in chat message"));
    CHECK(err("SendChatMessage('a |', 'SAY')", "SendChatMessage(): Invalid escape code in chat message"));
    CHECK(chats().empty());
    // Not in a group: party, raid and battleground are refused here.
    ui.run("SendChatMessage('x', 'PARTY') SendChatMessage('x', 'RAID') SendChatMessage('x', 'BATTLEGROUND') "
           "SendChatMessage('x', 'RAID_WARNING')");
    CHECK(chats().empty());
    // A line break ends the line; an escape after it is never seen.
    ui.run("SendChatMessage('one\\ntwo |T', 'SAY')");
    REQUIRE(chats().size() == 1);
    // "||" and a closed "|c" pass; an open "|c" cuts the line.
    ui.run("SendChatMessage('a || |cff00ff00|Hitem:1|h[x]|h|r b', 'SAY') SendChatMessage('keep |cff00ff00 cut', 'SAY')");
    CHECK(chats().size() == 3);
    {
        auto p = chats()[0];
        CHECK(p.readUInt32() == static_cast<uint32_t>(wowee::game::ChatType::SAY));
        p.readUInt32();
        CHECK(p.readString() == "one");
        auto q = chats()[2];
        q.readUInt32();
        q.readUInt32();
        CHECK(q.readString() == "keep ");
    }
    // In a party the player leads: PARTY goes out as PARTY_LEADER; RAID still
    // needs a raid.
    wowee::network::Packet g(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
    g.writeUInt8(0);
    for (int i = 0; i < 3; ++i) g.writeUInt8(0);
    g.writeUInt64(0x1234);
    g.writeUInt32(1);
    g.writeUInt32(1);
    g.writeString("Nah");
    g.writeUInt64(0x1001);
    for (int i = 0; i < 4; ++i) g.writeUInt8(i == 0 ? 1 : 0);
    g.writeUInt64(Session::kPlayerGuid);
    for (int i = 0; i < 12; ++i) g.writeUInt8(0);
    s.receive(g);
    ui.run("SendChatMessage('x', 'PARTY')");
    REQUIRE(chats().size() == 4);
    CHECK(lastType() == static_cast<uint32_t>(wowee::game::ChatType::PARTY_LEADER));
    ui.run("SendChatMessage('x', 'RAID') SendChatMessage('x', 'BATTLEGROUND')");
    CHECK(chats().size() == 4);
    ui.run("SendChatMessage('x', 'RAID_WARNING')");   // to the party outside a raid
    REQUIRE(chats().size() == 5);
    CHECK(lastType() == static_cast<uint32_t>(wowee::game::ChatType::RAID_WARNING));
}

// Seen by FIXER BQ, decided against the client (FIXER BR): SetJustifyH/V of the
// other axis keep none of their own bits, which the getters answer as
// 'UNKNOWN'; Button:GetNormalFontObject is no value without a normal font;
// GetVoiceStatus is nothing for a name that names nobody.
TEST_CASE("justify of the other axis, a button without a font, voice of nobody (BR)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("brf = CreateFont('PlayBrFont') brf:SetJustifyH('TOP') brf:SetJustifyV('left')");
    CHECK(ui.is("brf:GetJustifyH() == 'UNKNOWN' and brf:GetJustifyV() == 'UNKNOWN'"));
    ui.run("brf:SetJustifyH('right')");
    CHECK(ui.is("brf:GetJustifyH() == 'RIGHT'"));
    ui.run("brs = UIParent:CreateFontString() brs:SetJustifyH('BOTTOM') brs:SetJustifyV('CENTER')");
    CHECK(ui.is("brs:GetJustifyH() == 'UNKNOWN' and brs:GetJustifyV() == 'UNKNOWN'"));
    ui.run("brs:SetJustifyV('BOTTOM')");
    CHECK(ui.is("brs:GetJustifyV() == 'BOTTOM'"));
    ui.run("brb = CreateFrame('Button', 'PlayBrButton', UIParent)");
    CHECK(ui.is("select('#', brb:GetNormalFontObject()) == 0"));
    CHECK(ui.is("select('#', GetVoiceStatus('PlayBrNobody')) == 0"));
    CHECK(ui.is("select('#', GetVoiceStatus('player')) == 1 and GetVoiceStatus('player') == nil"));
}

// T484: FollowUnit of oneself is nothing at all; T485: DepositGuildBankMoney
// asks the money before any bank.
TEST_CASE("following oneself is silent, a deposit too large says so (T484, T485)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("said = nil local f = CreateFrame('Frame') f:RegisterEvent('UI_ERROR_MESSAGE') "
           "f:SetScript('OnEvent', function(self, e, msg) said = msg end)");
    ui.run("FollowUnit('player')");
    CHECK(ui.is("said == nil"));
    ui.run("DepositGuildBankMoney(GetMoney() + 1)");
    CHECK(ui.is("said == ERR_NOT_ENOUGH_MONEY or said == \"You don't have enough money.\""));
    CHECK(s.sent().of(Opcode::CMSG_GUILD_BANK_DEPOSIT_MONEY).empty());
}

// Reviews (FIXER BQ): GetNumMessages, SetScrollChild, GameTooltip:SetSpell the
// client's code and SetQuestLogRewardSpell, the voice getters, the quest blob
// setters, CalendarGetMonth.
TEST_CASE("frame and tooltip methods as the client's (reviews BQ)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("mf = CreateFrame('ScrollingMessageFrame', 'PlayBqMf', UIParent) mf:AddMessage('A') mf:AddMessage('B')");
    CHECK(ui.is("mf:GetNumMessages() == 2 and mf:GetNumMessages(0) == 2 and mf:GetNumMessages(0.5) == 2 "
                "and mf:GetNumMessages(7) == 0"));

    ui.run("sf = CreateFrame('ScrollFrame', 'PlayBqSf', UIParent) kid = CreateFrame('Frame', 'PlayBqKid', sf)");
    ui.run("sf:SetScrollChild('PlayBqKid')");
    CHECK(ui.is("sf:GetScrollChild() == kid"));
    ui.run("sf:SetScrollChild('PlayBqNoSuchFrame')");
    CHECK(ui.is("sf:GetScrollChild() == kid"));
    ui.run("sf:SetScrollChild(nil)");
    CHECK(ui.is("sf:GetScrollChild() == nil"));
    CHECK(ui.is("not pcall(sf.SetScrollChild, sf, sf:CreateTexture()) and "
                "select(2, pcall(sf.SetScrollChild, sf, sf:CreateTexture())):find('Wrong child object type, expected frame') ~= nil"));
    CHECK(ui.is("select(2, pcall(sf.SetScrollChild, sf, {})):find(\"Couldn't find 'this' in child object\") ~= nil"));
    CHECK(ui.is("select(2, pcall(sf.SetScrollChild, sf, true)):find(\"Couldn't find frame named\") ~= nil"));
    ui.run("outer = CreateFrame('Frame', 'PlayBqOuter', UIParent) sf2 = CreateFrame('ScrollFrame', 'PlayBqSf2', outer)");
    CHECK(ui.is("select(2, pcall(sf2.SetScrollChild, sf2, outer)):find('Would create a loop adding child PlayBqOuter') ~= nil"));

    ui.run("tip = CreateFrame('GameTooltip', 'PlayBqTip', UIParent)");
    CHECK(ui.is("select(2, pcall(tip.SetSpell, tip, 0, 'spell')):find('Invalid spell slot in PlayBqTip:SetSpell') ~= nil"));
    CHECK(ui.is("select(2, pcall(tip.SetSpell, tip, 1025, 'spell')):find('Invalid spell slot') ~= nil"));
    CHECK(ui.is("select(2, pcall(tip.SetSpell, tip, 1)):find('Invalid spell slot') ~= nil"));
    CHECK(ui.is("select('#', tip:SetSpell(1024, 'spell')) == 1 and tip:SetSpell(1024, 'spell') == nil"));
    CHECK(ui.is("select('#', tip:SetQuestLogRewardSpell()) == 0"));

    CHECK(ui.is("select('#', GetVoiceSessionInfo(1)) == 1 and select('#', GetVoiceSessionInfo(32)) == 0 "
                "and select('#', GetVoiceSessionInfo()) == 0"));
    CHECK(ui.is("select('#', GetNumVoiceSessionMembersBySessionID(1)) == 0"));
    CHECK(ui.is("select('#', GetVoiceStatus()) == 0 and select('#', GetVoiceStatus('player')) == 1 "
                "and select('#', GetMuteStatus()) == 0 and select('#', UnitIsTalking()) == 0 "
                "and select('#', UnitIsTalking('player')) == 1"));
    CHECK(ui.is("select('#', CalendarGetMonth('x')) == 4 and CalendarGetMonth('x') == CalendarGetMonth(0)"));
}

TEST_CASE("widget getters as the client's (reviews)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("rf = CreateFrame('Frame', nil, UIParent) rfs = rf:CreateFontString()");
    CHECK(ui.is("rfs:GetFieldSize() == 8191"));
    // A new font's face is none; one set, or one a font follows, is answered.
    ui.run("nf = CreateFont('PlayNewFont')");
    CHECK(ui.is("select('#', nf:GetFont()) == 3 and nf:GetFont() == nil and select(2, nf:GetFont()) == 0 "
                "and select(3, nf:GetFont()) == ''"));
    ui.run("nf:SetFont('Fonts/ARIALN.TTF', 14, 'OUTLINE')");
    CHECK(ui.is("nf:GetFont() == 'Fonts/ARIALN.TTF' and select(2, nf:GetFont()) == 14"));
    ui.run("nf2 = CreateFont('PlayNewFont2') nf2:SetFontObject(nf)");
    CHECK(ui.is("nf2:GetFont() == 'Fonts/ARIALN.TTF'"));
    ui.run("rf:SetBackdropColor(0.5, 0.5, 0.5, 0.5)");
    CHECK(ui.is("select('#', rf:GetBackdropColor()) == 0"));
    ui.run("rf:SetBackdrop({bgFile = 'Interface/Tooltips/UI-Tooltip-Background'}) "
           "rf:SetBackdropColor(0.5, nil, 2) br, bg, bb, ba = rf:GetBackdropColor()");
    CHECK(ui.is("math.abs(br - 128 * 0.00392156) < 1e-6 and bg == 0 and math.abs(bb - 255 * 0.00392156) < 1e-6 "
                "and math.abs(ba - 255 * 0.00392156) < 1e-6"));
    ui.run("cs = CreateFrame('ColorSelect') cs:SetColorRGB(0.5, 0.25, nil) cr, cg, cb = cs:GetColorRGB()");
    CHECK(ui.is("cr == 128 * 0.00392156862745098 and cg == 64 * 0.00392156862745098 and cb == 0"));
    ui.run("rfont = CreateFont('ReviewAlphaFont')");
    CHECK(ui.is("math.abs(rfont:GetAlpha() - 255 * 0.00392156) < 1e-9"));
    ui.run("rg = rf:CreateAnimationGroup() ra = rg:CreateAnimation('Alpha') ra:SetStartDelay(1) ra:SetDuration(1)");
    CHECK(ui.is("ra:IsDelaying() == false"));
    CHECK(ui.is("pcall(BNGetFriendInfo) and pcall(BNGetToonInfo) and pcall(BNGetNumFOF)"));
    // A new font's colour is white, answered as bytes.
    CHECK(ui.is("select('#', rfont:GetTextColor()) == 4 and select(4, rfont:GetTextColor()) == 255 * 0.00392156 "
                "and rfont:GetTextColor() == 255 * 0.00392156 and select(3, rfont:GetTextColor()) == 255 * 0.00392156"));
    // Its shadow none, its text centred in the middle (flags 0x212).
    CHECK(ui.is("select('#', rfont:GetShadowColor()) == 4 and rfont:GetShadowColor() == 0 "
                "and select(4, rfont:GetShadowColor()) == 0"));
    CHECK(ui.is("rfont:GetJustifyH() == 'CENTER' and rfont:GetJustifyV() == 'MIDDLE'"));
    ui.run("rfont:SetTextColor(0.5, 0, 0.25)");
    CHECK(ui.is("rfont:GetTextColor() == 128 * 0.00392156 and select(2, rfont:GetTextColor()) == 0"));
    // Off Battle.net nothing at all.
    CHECK(ui.is("select('#', BNGetFriendToonInfo(1, 1)) == 0 and select('#', BNGetCustomMessageTable({})) == 0"));
}

// T422 (FIXER AD): a key lifted off the keyring (container -2) read as an item
// off the action bar - the no-source marker was -2 too - so the drop put it
// back and nothing was sent. The client swaps it like any bag item (the
// keyring's slots 86.. are of the player's slot array, both sides the player's,
// so CMSG_SWAP_INV_ITEM).
TEST_CASE("a key moves inside the keyring (T422)", "[replay][interface]") {
    constexpr uint64_t kKey = 0x4000000000000B21ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    auto& gh = s.handler();
    auto& info = gh.itemInfoCacheRef()[7146];
    info.entry = 7146;
    info.valid = true;
    info.name = "Key";
    wowee::game::ItemDef key;
    key.itemId = 7146;
    key.name = "Key";
    key.guid = kKey;
    key.stackCount = 1;
    REQUIRE(gh.inventoryRef().setKeyringSlot(0, key));
    gh.keyringSlotGuidsRef()[0] = kKey;
    gh.onlineItemsRef()[kKey].entry = 7146;
    ui.run("PickupContainerItem(-2, 1)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    ui.run("PickupContainerItem(-2, 2)");
    CHECK(s.sent().of(Opcode::CMSG_SWAP_ITEM).empty());
    const auto swaps = s.sent().of(Opcode::CMSG_SWAP_INV_ITEM);
    REQUIRE(swaps.size() == 1);
    auto p = swaps.front();
    REQUIRE(p.getSize() == 2);
    CHECK(p.readUInt8() == 87);     // destination: keyring slot 2
    CHECK(p.readUInt8() == 86);     // from keyring slot 1
    CHECK(ui.is("not CursorHasItem()"));
}

// T420 (FIXER AD): a split's source (then ClearCursor(0, 1), no unlock) waits
// for its new count. AzerothCore sends that count in a CREATE block of the
// known item, which the client reads as a values update; WoWee let the lock go only
// for a values block and the source stayed locked for good. A worn item put
// back on its own slot is put down and unlocked (ClearCursor(1, 1)) - WoWee
// refused it as locked.
TEST_CASE("a split's source and a worn put-back are let go (T420)", "[replay][interface]") {
    constexpr uint64_t kLinen = 0x4000000000000B11ull, kRod = 0x4000000000000B12ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    carryForAuction(s, 0, kLinen, 2589, 17);
    ui.engine.dispatchOnUpdate(0.0f);
    ui.run("seen = {} local f = CreateFrame('Frame') "
           "for _, e in ipairs({'ITEM_LOCKED', 'ITEM_UNLOCKED'}) do f:RegisterEvent(e) end "
           "f:SetScript('OnEvent', function(self, e, a, b) seen[#seen + 1] = e .. ' ' .. a .. ' ' .. tostring(b) end)");
    ui.run("SplitContainerItem(0, 1, 5)");
    ui.run("seen = {} PickupContainerItem(0, 3)");
    REQUIRE(s.sent().of(Opcode::CMSG_SPLIT_ITEM).size() == 1);
    REQUIRE(s.handler().getInventoryHandler()->itemAwaitsRealm(kLinen));
    // The realm: the source re-sent whole with its new count.
    s.receive(UpdateObject().create(kLinen, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 2589u}, {UF::ITEM_FIELD_STACK_COUNT, 12u}}));
    CHECK_FALSE(s.handler().getInventoryHandler()->itemAwaitsRealm(kLinen));
    ui.engine.dispatchOnUpdate(0.0f);
    CHECK(ui.is("seen[1] == 'ITEM_UNLOCKED 0 1'"));
    // ...and the same by a values block.
    ui.run("SplitContainerItem(0, 1, 2) PickupContainerItem(0, 4)");
    REQUIRE(s.handler().getInventoryHandler()->itemAwaitsRealm(kLinen));
    s.receive(UpdateObject().values(kLinen, {{UF::ITEM_FIELD_STACK_COUNT, 10u}}));
    CHECK_FALSE(s.handler().getInventoryHandler()->itemAwaitsRealm(kLinen));
    // A key the realm puts in a keyring slot: the same slot array's callback.
    constexpr uint64_t kKey = 0x4000000000000B13ull;
    s.handler().getInventoryHandler()->lockItemUntilRealmAnswers(kKey);
    // 3.3.5a: PLAYER_FIELD_KEYRING_SLOT_1 = 0x1f0, after the seven bank bags
    // and the twelve buyback slots (the layout file names no ring).
    const auto ring = static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_FIELD_BANKBAG_SLOT_1) + 14 + 24);
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                      {{static_cast<uint16_t>(ring + 2), static_cast<uint32_t>(kKey)},
                                       {static_cast<uint16_t>(ring + 3), static_cast<uint32_t>(kKey >> 32)}}));
    CHECK_FALSE(s.handler().getInventoryHandler()->itemAwaitsRealm(kKey));

    // A worn fishing rod lifted and put back on its slot.
    auto& gh = s.handler();
    gh.itemInfoCacheRef()[6256].entry = 6256;
    gh.itemInfoCacheRef()[6256].valid = true;
    gh.itemInfoCacheRef()[6256].name = "Rod";
    wowee::game::ItemDef rod;
    rod.itemId = 6256;
    rod.name = "Rod";
    rod.guid = kRod;
    REQUIRE(gh.inventoryRef().setEquipSlot(wowee::game::EquipSlot::MAIN_HAND, rod));
    gh.equipSlotGuidsRef()[15] = kRod;
    gh.onlineItemsRef()[kRod].entry = 6256;
    ui.engine.dispatchOnUpdate(0.0f);
    ui.run("seen = {} PickupInventoryItem(16)");
    REQUIRE(ui.is("seen[1] == 'ITEM_LOCKED 16 nil'"));
    const size_t sentBefore = s.sent().all().size();
    ui.run("seen = {} PickupInventoryItem(16)");
    CHECK(ui.is("not CursorHasItem()"));
    CHECK(ui.is("seen[1] == 'ITEM_UNLOCKED 16 nil'"));
    CHECK(ui.is("not IsInventoryItemLocked(16)"));
    CHECK(s.sent().all().size() == sentBefore);   // nothing goes out
}

namespace {
// One SMSG_GUILD_BANK_LIST of tab 1 (not full) naming the given slots.
void listGuildBankSlots(Session& s, const std::vector<std::array<uint32_t, 3>>& slots) {
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_GUILD_BANK_LIST));
    list.writeUInt64(0);
    list.writeUInt8(0);
    list.writeUInt32(10);
    list.writeUInt8(0);
    list.writeUInt8(static_cast<uint8_t>(slots.size()));
    for (const auto& sl : slots) {
        list.writeUInt8(static_cast<uint8_t>(sl[0]));
        list.writeUInt32(sl[1]);
        if (sl[1] == 0) continue;
        list.writeUInt32(0);
        list.writeUInt32(0);
        list.writeUInt32(sl[2]);
        list.writeUInt32(0);
        list.writeUInt8(0);
        list.writeUInt8(0);
    }
    s.receive(list);
}
}  // namespace

// AA's open guild bank items (FIXER AB): the client's events. The first list
// opens the vault with GUILDBANKFRAME_OPENED alone (and GUILDBANK_UPDATE_TABS
// once per tab name before it) - no GUILDBANKBAGSLOTS_CHANGED, no
// GUILDBANK_UPDATE_MONEY; with the vault open a list announces
// GUILDBANKBAGSLOTS_CHANGED at once, or, when an item template is not cached,
// only when the last one waited on comes.
TEST_CASE("a guild bank list announces itself as the client does", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("seen = '' local f = CreateFrame('Frame') "
           "for _, e in ipairs({'GUILDBANKFRAME_OPENED', 'GUILDBANKBAGSLOTS_CHANGED', 'GUILDBANK_UPDATE_TABS', "
           "'GUILDBANK_UPDATE_MONEY'}) do f:RegisterEvent(e) end "
           "f:SetScript('OnEvent', function(self, e) seen = seen .. e .. ';' end)");
    openTestGuildBank(s);
    CHECK(ui.is("seen == 'GUILDBANK_UPDATE_TABS;GUILDBANK_UPDATE_TABS;GUILDBANK_UPDATE_TABS;GUILDBANKFRAME_OPENED;'"));
    ui.run("seen = ''");
    listGuildBankSlots(s, {{4, 2589, 3}});   // a template already cached
    CHECK(ui.is("seen == 'GUILDBANKBAGSLOTS_CHANGED;'"));
    ui.run("seen = ''");
    listGuildBankSlots(s, {{5, 7001, 1}, {6, 7001, 1}, {7, 7002, 1}});
    CHECK(ui.is("seen == ''"));
    answerItem(s, 7001, "Eins");
    CHECK(ui.is("seen == ''"));
    answerItem(s, 7002, "Zwei");
    CHECK(ui.is("seen == 'GUILDBANKBAGSLOTS_CHANGED;'"));
}

// AA's open guild bank items (FIXER AB): a listed slot whose item is on the
// cursor puts the cursor down; the local player made anew resets every tab's
// slots and flags, so the next tab query asks for the full list again.
TEST_CASE("a guild bank list lets the held slot go, a new player starts the bank again", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    openTestGuildBank(s);
    ui.run("PickupGuildBankItem(1, 1)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    listGuildBankSlots(s, {{1, 2589, 18}});   // another slot: still held
    CHECK(ui.is("CursorHasItem() == 1"));
    listGuildBankSlots(s, {{0, 2589, 4}});    // the held one
    CHECK(ui.is("not CursorHasItem()"));
    CHECK(ui.is("select(3, GetGuildBankItemInfo(1, 1)) == nil"));

    const auto fullByte = [&s]() {
        const auto q = s.sent().of(Opcode::CMSG_GUILD_BANK_QUERY_TAB);
        REQUIRE(!q.empty());
        wowee::network::Packet p = q.back();
        p.readUInt64();
        p.readUInt8();
        return p.readUInt8();
    };
    ui.run("QueryGuildBankTab(1)");
    CHECK(fullByte() == 0);                   // tab 1 was listed
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    CHECK(ui.is("GetNumGuildBankTabs() == 0"));
    s.handler().getInventoryHandler()->openGuildBank(0x77);
    ui.run("QueryGuildBankTab(1)");
    CHECK(fullByte() == 1);
}

// T430: a guild bank slot's lock (+0x24) is set at the pickup and let go by
// every drop: ClearCursor, and a move's own put-down too - the client ends,
// which clears +0x24. A slot put back on itself or dropped stayed locked for
// good, waiting on a list the realm never sends for nothing moved. T429: the
// client refuses a deposit before anything is sent and returns - the item stays
// on the cursor as it was picked up. Here the tab's deposit right: tab 2 is
// view only.
TEST_CASE("a refused guild bank deposit leaves the item on the cursor", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    openTestGuildBank(s);
    carry(s, 1251, 0, 0);
    ui.run("PickupContainerItem(0, 1)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    ui.run("PickupGuildBankItem(2, 10)");
    CHECK(s.sent().of(Opcode::CMSG_GUILD_BANK_SWAP_ITEMS).empty());
    CHECK(ui.is("CursorHasItem() == 1"));
    ui.run("PickupGuildBankItem(1, 10)");            // tab 1 takes it
    CHECK(s.sent().of(Opcode::CMSG_GUILD_BANK_SWAP_ITEMS).size() == 1);
    CHECK(ui.is("not CursorHasItem()"));
    // T432: the sent deposit lets the bag item's lock go with the cursor.
    CHECK(ui.is("select(3, GetContainerItemInfo(0, 1)) == nil"));
}

TEST_CASE("a guild bank slot is let go by every drop", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    openTestGuildBank(s);
    ui.run("PickupGuildBankItem(1, 1)");
    REQUIRE(ui.is("CursorHasItem() == 1"));
    ui.run("PickupGuildBankItem(1, 1)");               // back on its own slot
    CHECK(ui.is("not CursorHasItem()"));
    ui.run("PickupGuildBankItem(1, 1)");
    CHECK(ui.is("CursorHasItem() == 1"));
    ui.run("ClearCursor() PickupGuildBankItem(1, 1)");
    CHECK(ui.is("CursorHasItem() == 1"));
    ui.run("PickupGuildBankItem(1, 50)");              // a move to an empty slot
    REQUIRE(s.sent().of(Opcode::CMSG_GUILD_BANK_SWAP_ITEMS).size() >= 1);
    CHECK(ui.is("not CursorHasItem()"));
    ui.run("PickupGuildBankItem(1, 1)");               // no list yet: free all the same
    CHECK(ui.is("CursorHasItem() == 1"));
}

// AA's open guild bank item (FIXER AB): tab names and texts are kept as
// The client keeps them - every '|' left behind, a name ends at
// its first line break and holds 15 characters (16, 64 bytes, flag 1:
// The client's handler), a text 2047.
TEST_CASE("guild bank tab names and texts are taken as the client takes them", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.handler().setGuildBankTabCount(1);
    wowee::network::Packet event(wowee::game::wireOpcode(Opcode::SMSG_GUILD_EVENT));
    event.writeUInt8(0x10);
    event.writeUInt8(3);
    event.writeString("0");
    event.writeString("|cffff0000Rot|r\nZweite");
    event.writeString("INV_Misc_Herb_01");
    s.receive(event);
    CHECK(ui.is("GetGuildBankTabInfo(1) == 'cffff0000Rotr'"));
    event = wowee::network::Packet(wowee::game::wireOpcode(Opcode::SMSG_GUILD_EVENT));
    event.writeUInt8(0x10);
    event.writeUInt8(3);
    event.writeString("0");
    event.writeString("ABCDEFGHIJKLMNOPQRST");
    event.writeString("INV_Misc_Herb_01");
    s.receive(event);
    CHECK(ui.is("GetGuildBankTabInfo(1) == 'ABCDEFGHIJKLMNO'"));
    wowee::network::Packet text(wowee::game::wireOpcode(Opcode::MSG_QUERY_GUILD_BANK_TEXT));
    text.writeUInt8(0);
    text.writeString("a|Hitem:1|h[b]|h\nzwei");
    s.receive(text);
    CHECK(ui.is("GetGuildBankText(1) == 'aHitem:1h[b]h' .. string.char(10) .. 'zwei'"));
    CHECK(wowee::game::clientTextCopy("x\ny", 16, 64, true) == "x");
    CHECK(wowee::game::clientTextCopy("x\\ny", 16, 64, true) == "x");
    CHECK(wowee::game::clientTextCopy(std::string(100, 'a'), 0x800, 0x40, false).size() == 63);
}

// AB's open item (FIXER AC): SetGuildBankTabInfo puts the name - letters of one
// alphabet, spaces and digits, the apostrophe/space/three-letter rules off, so
// an empty name passes - and a refused one is worded on the error line with
// nothing sent; the request goes only for a bought tab. WoWee sent any name (an
// underscore too) and refused the empty one.
TEST_CASE("a guild bank tab name passes the client before it is sent", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    openTestGuildBank(s);
    ui.run("GetMacroIconInfo = function(i) if i == 1 then return 'Interface\\\\Icons\\\\INV_Misc_Herb_01' end end");
    ui.run("errors = {} local f = CreateFrame('Frame') f:RegisterEvent('UI_ERROR_MESSAGE') "
           "f:SetScript('OnEvent', function(self, e, a) errors[#errors + 1] = a end)");
    const auto names = [&] {
        std::vector<std::string> out;
        for (auto p : s.sent().of(Opcode::CMSG_GUILD_BANK_UPDATE_TAB)) {
            p.readUInt64();
            p.readUInt8();
            out.push_back(p.readString());
        }
        return out;
    };
    ui.run("SetGuildBankTabInfo(1, 'Kr\\195\\164uter 2', 1)");
    REQUIRE(names().size() == 1);
    CHECK(names().back() == "Kr\xC3\xA4uter 2");
    ui.run("SetGuildBankTabInfo(1, 'Tab_1', 1)");      // '_' is not allowed
    CHECK(names().size() == 1);
    CHECK(ui.is("#errors == 1"));
    ui.run("SetGuildBankTabInfo(1, 'Fooo  ', 1)");     // the strict rules are off
    REQUIRE(names().size() == 2);
    CHECK(names().back() == "Fooo  ");
    ui.run("SetGuildBankTabInfo(2, '', 1)");           // empty passes
    REQUIRE(names().size() == 3);
    CHECK(names().back().empty());
    ui.run("SetGuildBankTabInfo(4, 'Vier', 1)");       // three tabs bought
    ui.run("SetGuildBankTabInfo(1, 'Tab_1', 2)");      // no such icon: not even checked
    CHECK(names().size() == 3);
    CHECK(ui.is("#errors == 1"));
    CHECK(wowee::game::name_rules::checkGuildBankTabName(std::string(17, 'a')) == wowee::game::name_rules::kTooLong);
    CHECK(wowee::game::name_rules::checkGuildBankTabName("a'b") == wowee::game::name_rules::kInvalidCharacter);
}

// LFG review (found by AB in code): GetLFGRoleUpdate answers a boolean first,
// false without a role check (was nil); UnitHasLFGDeserter /
// UnitHasLFGRandomCooldown of a unit naming nobody answer nothing (was false).
TEST_CASE("LFG answers of an idle player are the client's", "[replay][interface][lfg]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("GetLFGRoleUpdate() == false"));
    CHECK(ui.is("select('#', GetLFGRoleUpdate()) == 3"));
    CHECK(ui.is("select('#', UnitHasLFGDeserter('party3')) == 0"));
    CHECK(ui.is("select('#', UnitHasLFGRandomCooldown('party3')) == 0"));
    CHECK(ui.is("UnitHasLFGDeserter('player') == false"));
}

// Equipment manager review (found by AB in code): SaveEquipmentSet does
// nothing - no usage line either - before the session's set list came
// a set name is taken as
// The client takes it - every '|' left behind, so "|n" is no line break and
// the name the server is told has no pipe; a real line break still refuses.
TEST_CASE("equipment set names and the set list gate are the client's", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    CHECK(ui.is("pcall(SaveEquipmentSet) == true"));   // no list yet: not even the usage line
    wowee::network::Packet list(wowee::game::wireOpcode(Opcode::SMSG_EQUIPMENT_SET_LIST));
    list.writeUInt32(0);
    s.receive(list);
    CHECK(ui.is("pcall(SaveEquipmentSet) == false"));
    CHECK(ui.is("pcall(SaveEquipmentSet, 'a' .. string.char(10) .. 'b', 1) == false"));
    const size_t before = s.sent().of(Opcode::CMSG_EQUIPMENT_SET_SAVE).size();
    ui.run("SaveEquipmentSet('Tank|nSet', 1)");
    const auto saves = s.sent().of(Opcode::CMSG_EQUIPMENT_SET_SAVE);
    REQUIRE(saves.size() == before + 1);
    wowee::network::Packet p = saves.back();
    p.readPackedGuid();
    p.readUInt32();
    CHECK(p.readString() == "TanknSet");
}

// T419: an empty script element clears the handler, the template's too; a named
// function that is not one does the same after its warning.
// Blizzard_AuctionUI.xml's AuctionProgressBar turns CastingBarFrameTemplate's
// OnEvent/OnShow/OnUpdate off so - WoWee skipped the empty elements and the
// casting bar's handlers ran on every multisell.
TEST_CASE("an empty script element clears the inherited handler (T419)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    wowee::ui::XmlNode root;
    std::string error;
    REQUIRE(wowee::ui::parseXml(
        "<Ui><Frame name=\"PlayBarTemplate\" virtual=\"true\"><Scripts>"
        "<OnShow>shownBy = 'template'</OnShow><OnUpdate>ticks = (ticks or 0) + 1</OnUpdate>"
        "<OnHide>hiddenBy = 'template'</OnHide></Scripts></Frame>"
        "<Frame name=\"PlayBar\" inherits=\"PlayBarTemplate\" hidden=\"true\"><Scripts>"
        "<OnShow></OnShow><OnUpdate function=\"PlayNoSuchFunction\"/></Scripts></Frame></Ui>",
        root, error));
    CHECK(ui.engine.buildElements(wowee::ui::emitFrameXml(root), "t.xml", [](const auto&) {}));
    CHECK(ui.is("PlayBar:GetScript('OnShow') == nil"));
    CHECK(ui.is("PlayBar:GetScript('OnUpdate') == nil"));
    CHECK(ui.is("type(PlayBar:GetScript('OnHide')) == 'function'"));
    ui.run("PlayBar:Show()");
    CHECK(ui.is("shownBy == nil"));
}

// Found by AE in code: GetQuestLogTimeLeft reads the quest log slot of the
// selected row - slot 0 with nothing selected - and answers its timer less now,
// less one; nil for no timer or a failed slot.
TEST_CASE("GetQuestLogTimeLeft answers slot 0 with nothing selected", "[replay][interface][quest]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const auto field = [](uint16_t slot, uint16_t word) {
        return static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_QUEST_LOG_START) + slot * 5 + word);
    };
    const auto expiry = static_cast<uint32_t>(std::time(nullptr) + 600);
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_QUEST_LOG_START, 9387}}));
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{field(0, 4), expiry}}));
    REQUIRE(s.handler().getSelectedQuest() == nullptr);
    ui.run("left = GetQuestLogTimeLeft()");
    CHECK(ui.is("type(left) == 'number' and left >= 597 and left <= 599"));
    // A failed slot has no timer.
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{field(0, 1), 2}}));
    CHECK(ui.is("GetQuestLogTimeLeft() == nil"));
    // Run out: zero, not under it.
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{field(0, 1), 0}, {field(0, 4), 1}}));
    CHECK(ui.is("GetQuestLogTimeLeft() == 0"));
}

// Found by AE in code: GetWhoInfo names a race, class or zone the tables lack
// with the localized UNKNOWN, never an empty string.
TEST_CASE("GetWhoInfo names an unknown zone UNKNOWN", "[replay][interface][who]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("SetWhoToUI(1)");
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_WHO));
    p.writeUInt32(1);
    p.writeUInt32(1);
    p.writeString("Locki");
    p.writeString("");
    p.writeUInt32(80);
    p.writeUInt32(8);
    p.writeUInt32(10);
    p.writeUInt8(1);
    p.writeUInt32(987654);  // no such area
    s.receive(p);
    CHECK(ui.is("GetNumWhoResults() == 1"));
    CHECK(ui.is("select(6, GetWhoInfo(1)) == 'Unknown'"));
    CHECK(ui.is("select(1, GetWhoInfo(1)) == 'Locki'"));
}

// Found by AE in code: GetSpellTabInfo for a tab out of range answers nil, nil
// and four zeroes, not two empty strings.
TEST_CASE("GetSpellTabInfo out of range: nil name and texture, zero counts", "[replay][interface][spell]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("(function() local n, t, o, c, ho, hc = GetSpellTabInfo(9) "
                "return n == nil and t == nil and o == 0 and c == 0 and ho == 0 and hc == 0 end)()"));
    CHECK(ui.is("select('#', GetSpellTabInfo(9)) == 6"));
}

// T427: CloseItemText is the client's handler: a book used from the bags is let go
// and ITEM_TEXT_CLOSED (0x117) goes out, once - closed again with nothing open
// it is silent.
TEST_CASE("CloseItemText closes a book read from the bags", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("closed = 0; local f = CreateFrame('Frame'); f:RegisterEvent('ITEM_TEXT_CLOSED');"
           "f:SetScript('OnEvent', function() closed = closed + 1 end)");
    s.handler().openBook(77, 0x4000000000000123ull);
    wowee::network::Packet page(wowee::game::wireOpcode(Opcode::SMSG_PAGE_TEXT_QUERY_RESPONSE));
    page.writeUInt32(77);
    page.writeString("Page one");
    page.writeUInt32(0);
    s.receive(page);
    REQUIRE(ui.is("ItemTextGetText() == 'Page one'"));
    ui.run("CloseItemText()");
    CHECK(ui.is("closed == 1"));
    CHECK(ui.is("ItemTextGetText() == ''"));
    ui.run("CloseItemText()");
    CHECK(ui.is("closed == 1"));
}

// A page that comes from the server opens the held book again - ITEM_TEXT_BEGIN
// and READY on a turned page as well.
TEST_CASE("a turned page that has to be asked for begins the text again", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("begun, ready = 0, 0; local f = CreateFrame('Frame'); f:RegisterEvent('ITEM_TEXT_BEGIN');"
           "f:RegisterEvent('ITEM_TEXT_READY'); f:SetScript('OnEvent', function(_, e) "
           "if e == 'ITEM_TEXT_BEGIN' then begun = begun + 1 else ready = ready + 1 end end)");
    const auto pageAnswer = [](uint32_t id, const char* text, uint32_t next) {
        wowee::network::Packet page(wowee::game::wireOpcode(Opcode::SMSG_PAGE_TEXT_QUERY_RESPONSE));
        page.writeUInt32(id);
        page.writeString(text);
        page.writeUInt32(next);
        return page;
    };
    s.handler().openBook(77, 0x4000000000000123ull);
    s.receive(pageAnswer(77, "Page one", 78));
    REQUIRE(ui.is("begun == 1 and ready == 1"));
    s.handler().turnBookPage(true);
    CHECK(ui.is("begun == 1 and ready == 1"));  // nothing until the page comes
    s.receive(pageAnswer(78, "Page two", 0));
    CHECK(ui.is("ItemTextGetText() == 'Page two'"));
    CHECK(ui.is("begun == 2 and ready == 2"));
    // Back to a page held: drawn only.
    s.handler().turnBookPage(false);
    CHECK(ui.is("begun == 2 and ready == 3"));
}

namespace {
std::vector<std::pair<std::string, std::string>>& chatWindowLines() {
    static std::vector<std::pair<std::string, std::string>> lines;
    return lines;
}
}  // namespace

// MCP wish: what the interface writes into a chat window itself (/played's
// lines, print's) reaches the MCP server's chat; the lines the chat frames
// write for chat and combat log events, which it has as events, do not.
TEST_CASE("a chat window's own lines are told to the MCP server once", "[replay][interface][mcp]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    chatWindowLines().clear();
    wowee::mcp::gate::heardChatWindowLine = [](const std::string& window, const std::string& text) {
        chatWindowLines().emplace_back(window, text);
    };
    struct Unhook {
        ~Unhook() { wowee::mcp::gate::heardChatWindowLine = nullptr; }
    } unhook;
    ui.run("cf = CreateFrame('ScrollingMessageFrame', 'ChatFrame5') "
           "other = CreateFrame('ScrollingMessageFrame', 'NotAChatFrame') "
           "local f = CreateFrame('Frame') f:RegisterEvent('CHAT_MSG_SAY') f:RegisterEvent('TIME_PLAYED_MSG') "
           "f:RegisterEvent('COMBAT_LOG_EVENT') "
           "f:SetScript('OnEvent', function(self, event, a) cf:AddMessage(event .. ':' .. tostring(a)) end)");
    ui.engine.fireEvent("CHAT_MSG_SAY", {"hallo", "Bern"});
    ui.engine.fireEvent("COMBAT_LOG_EVENT", {"1", "SWING_DAMAGE"});
    CHECK(chatWindowLines().empty());
    ui.engine.fireEvent("TIME_PLAYED_MSG", {"3600", "60"});
    REQUIRE(chatWindowLines().size() == 1);
    CHECK(chatWindowLines()[0].first == "ChatFrame5");
    CHECK(chatWindowLines()[0].second == "TIME_PLAYED_MSG:3600");
    // Not a chat window; a line filled in from before; then a plain print.
    ui.run("other:AddMessage('x') cf:AddMessage('y', 1, 1, 1, 0, true) cf:AddMessage('z')");
    REQUIRE(chatWindowLines().size() == 2);
    CHECK(chatWindowLines()[1].second == "z");
}

// T446: a skill field moving runs the client's handler, which ends -
// TRADE_SKILL_UPDATE while a trade skill window is open - so the window's rank
// bar shows the skill-up at once.
TEST_CASE("a skill-up redraws an open trade skill window (T446)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const auto skill = static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_SKILL_INFO_START));
    constexpr uint32_t kMining = 186;
    const auto rank = [&](uint32_t value, uint32_t max) {
        s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                          {{skill, kMining}, {static_cast<uint16_t>(skill + 1), value | (max << 16)}}));
    };
    rank(5, 75);
    ui.run("updates = 0 local f = CreateFrame('Frame') f:RegisterEvent('TRADE_SKILL_UPDATE') "
           "f:SetScript('OnEvent', function() updates = updates + 1 end)");
    rank(6, 75);
    CHECK(ui.is("updates == 0"));  // no window open
    s.handler().getSpellHandler()->openCraftingWindow(kMining, 2656);
    REQUIRE(s.handler().isCraftingWindowOpen());
    ui.run("updates = 0");
    rank(7, 75);
    CHECK(ui.is("updates == 1"));
    rank(7, 150);  // the most moving too
    CHECK(ui.is("updates == 2"));
}

// The trade skill search word is kept in lower case and the next one compared
// with it case-blind - only a different word filters again and says
// TRADE_SKILL_FILTER_UPDATE.
TEST_CASE("the trade skill search word is compared case-blind", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    constexpr uint32_t kMining = 186;
    s.handler().getSpellHandler()->openCraftingWindow(kMining, 2656);
    REQUIRE(s.handler().isCraftingWindowOpen());
    ui.run("filtered = 0 local f = CreateFrame('Frame') f:RegisterEvent('TRADE_SKILL_FILTER_UPDATE') "
           "f:SetScript('OnEvent', function() filtered = filtered + 1 end)");
    ui.run("SetTradeSkillItemNameFilter('Kupferbarren')");
    CHECK(ui.is("filtered == 1"));
    ui.run("SetTradeSkillItemNameFilter('kupferbarren') SetTradeSkillItemNameFilter('KUPFERBARREN')");
    CHECK(ui.is("filtered == 1"));
    ui.run("SetTradeSkillItemNameFilter('Zinnbarren')");
    CHECK(ui.is("filtered == 2"));
    ui.run("SetTradeSkillItemNameFilter('') SetTradeSkillItemNameFilter('')");
    CHECK(ui.is("filtered == 3"));
}

// Event review 1: as the client has it, a skill's value moving, raises
// UNIT_ATTACK, UNIT_DEFENSE and UNIT_RANGED_ATTACK_POWER for the player - its
// most alone does not, the watcher is on the value's two bytes.
TEST_CASE("a skill's value moving redraws the player's combat numbers", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const auto skill = static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_SKILL_INFO_START));
    constexpr uint32_t kDefense = 95;
    const auto rank = [&](uint32_t value, uint32_t max) {
        s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                          {{skill, kDefense}, {static_cast<uint16_t>(skill + 1), value | (max << 16)}}));
    };
    rank(5, 75);
    ui.run("seen = {} local f = CreateFrame('Frame') "
           "for _, e in ipairs({'UNIT_ATTACK', 'UNIT_DEFENSE', 'UNIT_RANGED_ATTACK_POWER'}) do f:RegisterEvent(e) end "
           "f:SetScript('OnEvent', function(self, event, unit) seen[#seen + 1] = event .. unit end)");
    rank(6, 75);
    CHECK(ui.is("#seen == 3 and seen[1] == 'UNIT_ATTACKplayer' and seen[2] == 'UNIT_DEFENSEplayer' "
                "and seen[3] == 'UNIT_RANGED_ATTACK_POWERplayer'"));
    rank(6, 150);
    CHECK(ui.is("#seen == 3"));
}

// Event review f7 (redone after V876 (b)): each of a skill's watched halves
// that moves makes the skill list again - the value, the most and the permanent
// bonus, the temporary bonus (after UNIT_ATTACK, UNIT_DEFENSE,
// UNIT_RANGED_ATTACK_POWER) - and only once the new values are stored, so a
// handler reading the skills inside the event sees the new rank.
TEST_CASE("each moved half of a skill makes the skill list again, after it is stored",
          "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const auto skill = static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_SKILL_INFO_START));
    constexpr uint32_t kDefense = 95;
    const auto send = [&](uint32_t value, uint32_t max, uint32_t temp, uint32_t perm) {
        s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                          {{skill, kDefense},
                                           {static_cast<uint16_t>(skill + 1), value | (max << 16)},
                                           {static_cast<uint16_t>(skill + 2), temp | (perm << 16)}}));
    };
    send(5, 75, 0, 0);
    // What the handler holds at the moment the list is said.
    uint32_t heldAtList = 0;
    auto& callback = s.handler().addonEventCallbackRef();
    const auto inner = callback;
    callback = [&s, &heldAtList, inner](const std::string& event, const std::vector<std::string>& args) {
        if (event == "SKILL_LINES_CHANGED") {
            const auto& skills = s.handler().getPlayerSkills();
            const auto it = skills.find(95u);  // Defense
            heldAtList = it != skills.end() ? it->second.value : 0;
        }
        if (inner) inner(event, args);
    };
    ui.run("lines = 0 ranged = 0 local f = CreateFrame('Frame') "
           "f:RegisterEvent('SKILL_LINES_CHANGED') f:RegisterEvent('UNIT_RANGED_ATTACK_POWER') "
           "f:SetScript('OnEvent', function(self, event) "
           "if event == 'SKILL_LINES_CHANGED' then lines = lines + 1 else ranged = ranged + 1 end end)");
    send(5, 150, 0, 0);  // the most
    CHECK(ui.is("lines == 1 and ranged == 0"));
    send(5, 150, 3, 0);  // the temporary bonus
    CHECK(ui.is("lines == 2 and ranged == 1"));
    send(5, 150, 3, 2);  // the permanent bonus
    CHECK(ui.is("lines == 3 and ranged == 1"));
    send(6, 150, 3, 2);  // the value
    CHECK(ui.is("lines == 4 and ranged == 2"));
    CHECK(heldAtList == 6);
    send(6, 150, 3, 2);  // nothing moved
    CHECK(ui.is("lines == 4 and ranged == 2"));
}

// Event review 208: the combat ratings, PLAYER_SHIELD_BLOCK and
// PLAYER_FIELD_MOD_TARGET_RESISTANCE are each one range: COMBAT_RATING_UPDATE,
// then the skill list made again (SKILL_LINES_CHANGED), once per range that
// moved.
TEST_CASE("each watched rating range says COMBAT_RATING_UPDATE and the list", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("ratings = 0 lines = 0 local f = CreateFrame('Frame') "
           "f:RegisterEvent('COMBAT_RATING_UPDATE') f:RegisterEvent('SKILL_LINES_CHANGED') "
           "f:SetScript('OnEvent', function(self, event) "
           "if event == 'COMBAT_RATING_UPDATE' then ratings = ratings + 1 else lines = lines + 1 end end)");
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_SHIELD_BLOCK, 30}}));
    CHECK(ui.is("ratings == 1 and lines == 1"));
    const auto rating = static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_FIELD_COMBAT_RATING_1));
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                      {{static_cast<uint16_t>(rating + 5), 10},
                                       {static_cast<uint16_t>(rating + 6), 12}}));  // one range
    CHECK(ui.is("ratings == 2 and lines == 2"));
    s.receive(UpdateObject().values(Session::kPlayerGuid,
                                    {{UF::PLAYER_FIELD_MOD_TARGET_RESISTANCE, 5}, {UF::PLAYER_SHIELD_BLOCK, 31}}));
    CHECK(ui.is("ratings == 4 and lines == 4"));
    s.receive(UpdateObject().values(Session::kPlayerGuid, {{UF::PLAYER_SHIELD_BLOCK, 31}}));  // nothing moved
    CHECK(ui.is("ratings == 4 and lines == 4"));
}

// Event review 1: PLAYER_XP and PLAYER_NEXT_LEVEL_XP are both watched by the
// client's code with PLAYER_XP_UPDATE and the unit "player" - not the value -
// and only a value that moved raises it.
TEST_CASE("PLAYER_XP_UPDATE carries 'player' for either XP field", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::PLAYER_XP, 10}, {UF::PLAYER_NEXT_LEVEL_XP, 400}});
    Interface ui(s);
    ui.run("seen = {} local f = CreateFrame('Frame') f:RegisterEvent('PLAYER_XP_UPDATE') "
           "f:SetScript('OnEvent', function(self, event, unit) seen[#seen + 1] = tostring(unit) end)");
    const auto xp = static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_XP));
    const auto next = static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_NEXT_LEVEL_XP));
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{xp, 20}}));
    CHECK(ui.is("#seen == 1 and seen[1] == 'player'"));
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{next, 900}}));
    CHECK(ui.is("#seen == 2 and seen[2] == 'player'"));
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid, {{xp, 20}}));
    CHECK(ui.is("#seen == 2"));
}

// A stance bar place answers its own spell's cooldown, by id - two forms of one
// name are two cooldowns.
TEST_CASE("GetShapeshiftFormCooldown answers the place's spell by id", "[replay][interface][stancebar]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80},
                   {UF::UNIT_FIELD_BYTES_0, 1u | (11u << 8)}});
    constexpr uint32_t kCat = 768, kTravel = 783;
    for (const auto& [id, order] : {std::pair<uint32_t, int32_t>{kCat, 2}, {kTravel, 3}}) {
        auto& e = s.handler().spellNameCacheRef()[id];
        e.name = "Gestalt";
        e.effectIds[0] = 6;
        e.effectAuraIds[0] = 36;
        e.stanceBarOrder = order;
        e.activeIconId = 122;
        e.recoveryMs = 10000;
    }
    Interface ui(s);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_INITIAL_SPELLS));
    p.writeUInt8(0);
    p.writeUInt16(2);
    for (uint32_t id : {kCat, kTravel}) {
        p.writeUInt32(id);
        p.writeUInt16(0);
    }
    p.writeUInt16(1);
    p.writeUInt32(kTravel);
    p.writeUInt16(0);
    p.writeUInt16(0);
    p.writeUInt32(8000);
    p.writeUInt32(0);
    s.receive(p);
    REQUIRE(s.handler().stanceBarSpells() == std::vector<uint32_t>{kCat, kTravel});
    CHECK(ui.is("select(2, GetShapeshiftFormCooldown(2)) == 10"));
    CHECK(ui.is("select(2, GetShapeshiftFormCooldown(2.9)) == 10"));
    CHECK(ui.is("select(2, GetShapeshiftFormCooldown(1)) == 0"));
    CHECK(ui.is("(function() local a, b, c = GetShapeshiftFormCooldown(3) return a == 0 and b == 0 and c == 1 end)()"));
    CHECK(ui.is("(function() local a, b, c = GetShapeshiftFormCooldown(-1) return a == 0 and b == 0 and c == 1 end)()"));
    CHECK(ui.is("not pcall(GetShapeshiftFormCooldown, 'x')"));
}

// An officer is a raid roster row of rank 1 or 2 - the player's own and the
// leader's too. The leader's place among the four party slots, none for one in
// another subgroup.
TEST_CASE("raid officers and the party leader's place", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    uint32_t sendCounter = 0;   // one on per roster
    const auto roster = [&](uint64_t leader) {
        wowee::network::Packet g(wowee::game::wireOpcode(Opcode::SMSG_GROUP_LIST));
        g.writeUInt8(2);      // a raid
        g.writeUInt8(0);      // own subgroup
        g.writeUInt8(0x01);   // own flags: assistant
        g.writeUInt8(0);      // own roles
        g.writeUInt64(0x1234);
        g.writeUInt32(++sendCounter);
        g.writeUInt32(2);
        const std::pair<const char*, uint64_t> members[] = {{"Achiles", 0x1001}, {"Bea", 0x1002}};
        for (size_t i = 0; i < 2; ++i) {
            g.writeString(members[i].first);
            g.writeUInt64(members[i].second);
            g.writeUInt8(1);
            g.writeUInt8(static_cast<uint8_t>(i));   // Achiles in the player's subgroup, Bea in the next
            g.writeUInt8(0);
            g.writeUInt8(0);
        }
        g.writeUInt64(leader);
        for (int i = 0; i < 12; ++i) g.writeUInt8(0);
        s.receive(g);
    };
    roster(0x1002);
    REQUIRE(ui.is("GetNumRaidMembers() == 3"));
    CHECK(ui.is("UnitIsRaidOfficer('player') == 1"));
    CHECK(ui.is("IsRaidOfficer() == 1"));
    CHECK(ui.is("UnitIsRaidOfficer('raid2') == 1"));   // the leader
    CHECK(ui.is("UnitIsRaidOfficer('raid1') == nil"));
    CHECK(ui.is("GetPartyLeaderIndex() == 0"));
    roster(0x1001);
    CHECK(ui.is("GetPartyLeaderIndex() == 1"));
    CHECK(ui.is("UnitIsPartyLeader('party1') == 1"));
    CHECK(ui.is("UnitIsPartyLeader('player') == nil"));
}

// A text that is not a string is no text, and no argument error.
TEST_CASE("tooltip lines take what is not a string as no text", "[replay][interface][tooltip]") {
    Session s;
    Interface ui(s);
    ui.run("tip = CreateFrame('GameTooltip', 'AddTip', UIParent) tip:SetOwner(UIParent, 'ANCHOR_NONE')");
    CHECK(ui.is("pcall(tip.AddLine, tip, true)"));
    CHECK(ui.is("pcall(tip.AddLine, tip, {})"));
    CHECK(ui.is("tip:NumLines() == 0"));
    CHECK(ui.is("pcall(tip.AddDoubleLine, tip, false, 'rechts')"));
    CHECK(ui.is("tip:NumLines() == 1"));
    CHECK(ui.is("pcall(tip.AddLine, tip, 12)"));
    CHECK(ui.is("tip:NumLines() == 2"));
}

// The client splits gold and silver only off an amount at least their size;
// copper is what is left, a negative amount too - so GetCoinText(-250) is
// copper alone, and so is the coin texture string.
TEST_CASE("GetCoinText leaves a negative amount to copper", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("GOLD_AMOUNT, SILVER_AMOUNT, COPPER_AMOUNT = '%d G', '%d S', '%d C'");
    ui.run("COPPER_AMOUNT_TEXTURE, SILVER_AMOUNT_TEXTURE, GOLD_AMOUNT_TEXTURE = '%dc', '%ds', '%dg'");
    CHECK(ui.is("GetCoinText(123456) == '12 G, 34 S, 56 C'"));
    CHECK(ui.is("GetCoinText(10000, '/') == '1 G'"));
    CHECK(ui.is("GetCoinText(0) == ''"));
    CHECK(ui.is("GetCoinText(-250) == '-250 C'"));
    CHECK(ui.is("GetCoinTextureString(-250) == '-250c'"));
    CHECK(ui.is("GetCoinTextureString(0) == '0c'"));
    CHECK(ui.is("GetCoinTextureString(10203) == '1g 2s 3c'"));
}

// A unit string and a number, the index 0-6 (a negative one is a huge
// unsigned), else an error; any unit gets four numbers.
TEST_CASE("UnitResistance refuses a bad index", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("select('#', UnitResistance('player', 6)) == 4"));
    CHECK(ui.is("select('#', UnitResistance('target', 2)) == 4"));
    CHECK(ui.is("strfind(select(2, pcall(UnitResistance, 'player', 7)), 'Invalid resistance index', 1, true) ~= nil"));
    CHECK(ui.is("strfind(select(2, pcall(UnitResistance, 'player', -1)), 'Invalid resistance index', 1, true) ~= nil"));
    CHECK(ui.is("strfind(select(2, pcall(UnitResistance, 'player')), 'Usage: UnitResistance', 1, true) ~= nil"));
    CHECK(ui.is("strfind(select(2, pcall(UnitResistance)), 'Usage: UnitResistance', 1, true) ~= nil"));
}

// A unit string or the usage line; six answers, the last the percent (1 with no
// modifier sent).
TEST_CASE("UnitRangedDamage asks for a unit", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    CHECK(ui.is("select('#', UnitRangedDamage('player')) == 6"));
    CHECK(ui.is("select(6, UnitRangedDamage('player')) == 1"));
    CHECK(ui.is("strfind(select(2, pcall(UnitRangedDamage)), 'Usage: UnitRangedDamage', 1, true) ~= nil"));
}

// FIXER AX: the quest log's rewards by their raw slot (GetQuestLogItemLink),
// counted up to the first empty one, and an item not in the cache answered nil,
// nil, 1, 0, nil until its record raises QUEST_LOG_UPDATE.
TEST_CASE("the quest log's rewards are read by their raw slot", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80}});
    Interface ui(s);
    auto* quests = s.handler().getQuestHandler();
    quests->addQuestToLocalLogIfMissing(911, "Quest", "");
    s.receive(questRecordAnswer(911));
    for (auto& q : quests->questLogRef()) {
        q.level = 78;
        q.rewardItems[1] = {.itemId = 25002, .count = 3};
        q.rewardChoiceItems[0] = {.itemId = 25003, .count = 1};
        q.rewardChoiceItems[1] = {.itemId = 25004, .count = 2};
    }
    ui.run("for i = 1, GetNumQuestLogEntries() do local _, _, _, _, h = GetQuestLogTitle(i) "
           "if not h then SelectQuestLogEntry(i) end end");
    ui.run("updates = 0 f = CreateFrame('Frame') f:RegisterEvent('QUEST_LOG_UPDATE') "
           "f:SetScript('OnEvent', function() updates = updates + 1 end)");
    // An empty first slot ends the count; the second is still slot 2.
    CHECK(ui.is("GetNumQuestLogRewards() == 0"));
    CHECK(ui.is("GetNumQuestLogChoices() == 2"));
    ui.run("n, t, c, q, u = GetQuestLogRewardInfo(2) k = select('#', GetQuestLogRewardInfo(2))");
    CHECK(ui.is("k == 5 and n == nil and t == nil and c == 1 and q == 0 and u == nil"));
    CHECK(ui.is("select(3, GetQuestLogRewardInfo(1)) == 1 and select(3, GetQuestLogRewardInfo(5)) == 1"));
    CHECK(ui.is("GetQuestLogItemLink('reward', 2) == nil"));
    answerItem(s, 25002, "Kalynastachel");
    CHECK(ui.is("updates == 1"));
    ui.run("n, t, c, q, u = GetQuestLogRewardInfo(2)");
    CHECK(ui.is("n == 'Kalynastachel' and type(t) == 'string' and c == 3 and q == -1 and u == 1"));
    CHECK(ui.is("GetQuestLogItemLink('REWARD', 2):find('Hitem:25002', 1, true) ~= nil"));
    CHECK(ui.is("GetQuestLogItemLink('reward', 1) == nil and GetQuestLogItemLink('other', 2) == nil"));
    // An answer nobody waited for raises nothing.
    answerItem(s, 25002, "Kalynastachel");
    CHECK(ui.is("updates == 1"));
    // All four reward slots filled: the client never stores its count
    // and answers 0; WoWee answers 4 (user decision 2026-11-28).
    for (auto& q : quests->questLogRef())
        for (uint32_t i = 0; i < 4; ++i) q.rewardItems[i] = {.itemId = 25010 + i, .count = 1};
    CHECK(ui.is("GetNumQuestLogRewards() == 4"));
}

// The client reads an edit box's number with SStrToFloat, not atof.
TEST_CASE("GetNumber reads the text as the client's own reader does", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("nb = CreateFrame('EditBox', 'PlayNumberBox', UIParent) "
           "function nb.at(t) nb:SetText(t) return nb:GetNumber() end");
    CHECK(ui.is("nb.at('12abc') == 12 and nb.at('-3.25') == -3.25 and nb.at('.5') == 0.5"));
    CHECK(ui.is("nb.at('1e3') == 1000 and nb.at('2E+2') == 200 and nb.at('5e-1') == 0.5"));
    CHECK(ui.is("nb.at(' 5') == 0 and nb.at('+5') == 0 and nb.at('0x10') == 0 and nb.at('') == 0"));
    CHECK(ui.is("nb.at('4294967296') == 4294967296 and nb.at('12345678901234') == 12345678901234"));
}

// Model:SetFogColor keeps a byte a part and GetFogColor gives each back times
// 0.00392156.
TEST_CASE("a model's fog colour reads back in the client's bytes", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("fm = CreateFrame('Model', 'PlayFogModel', UIParent) fm:SetFogColor(1, 0.5, 0.2) "
           "fr, fg, fb, fa = fm:GetFogColor()");
    CHECK(ui.is("math.abs(fr - 255 * 0.00392156) < 1e-6 and math.abs(fa - 255 * 0.00392156) < 1e-6"));
    CHECK(ui.is("math.abs(fg - 128 * 0.00392156) < 1e-6 and math.abs(fb - 51 * 0.00392156) < 1e-6"));
    CHECK(ui.is("fr < 1"));
}

// SetFormattedText fills a font string and a button through the client's
// formatter, not string.format: values read with lua_tonumber / lua_tolstring
// (a nil one 0 or "(null)"), "%N$" names one and the next counts on from it, %d
// truncates, an unknown conversion raises.
TEST_CASE("SetFormattedText goes through the client's formatter", "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.run("w = UIParent:CreateFontString() w:SetFont('Fonts\\\\FRIZQT__.TTF', 12)");
    ui.run("w:SetFormattedText('Level %d %s', nil, nil)");
    CHECK(ui.is("w:GetText() == 'Level 0 (null)'"));
    ui.run("w:SetFormattedText('%2$s-%1$s-%s', 'a', 'b', 'c')");
    CHECK(ui.is("w:GetText() == 'b-a-b'"));
    ui.run("w:SetFormattedText('%d|%5.1f|%x|%%', 7.9, 2.25, 255.6)");
    CHECK(ui.is("w:GetText() == '7|  2.2|100|%' or w:GetText() == '7|  2.3|100|%'"));
    ui.run("w:SetFormattedText('%02d.%d', '3', -1.7)");
    CHECK(ui.is("w:GetText() == '03.-1'"));
    ui.run("w:SetFormattedText(nil)");
    CHECK(ui.is("(w:GetText() or '') == ''"));
    ui.run("ok, why = pcall(w.SetFormattedText, w, 'x %q', 1)");
    CHECK(ui.is("not ok and why:find(\"invalid option in `format'\", 1, true) ~= nil"));
    ui.run("b = CreateFrame('Button') b:SetFormattedText('%s/%d', 'x', nil)");
    CHECK(ui.is("b:GetText() == 'x/0'"));
}

// The calendar's setters write only to an open event the player may change;
// with none open nothing is kept.
TEST_CASE("the calendar's setters need an event the player may change", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    wowee::game::GameHandlerTestAccess::setCharacter(s.handler(), "A", "Locki", Session::kPlayerGuid);
    Interface ui(s);
    // Nothing open: nothing kept, and nothing raised.
    ui.run("CalendarEventSetTitle('Nobody') CalendarEventSetType(3) CalendarEventSetRepeatOption(2) "
           "CalendarEventSetDescription('none')");
    ui.run("CalendarNewEvent() ev = {CalendarGetEventInfo()}");
    CHECK(ui.is("ev[1] == '' and ev[2] == ''"));
    ui.run("CalendarEventSetTitle('Mine') ev = {CalendarGetEventInfo()}");
    CHECK(ui.is("ev[1] == 'Mine'"));
}

// SendChatMessage takes the player out of away (autoClearAFK) before its dead
// test, so a line refused to the dead clears it.
TEST_CASE("SendChatMessage clears away before the dead test", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::PLAYER_FLAGS, 0}});
    s.setConnected(true);
    Interface ui(s);
    auto& gh = s.handler();
    gh.toggleAfk();
    REQUIRE(gh.isAfk());
    gh.playerDeadRef() = true;
    const auto said = [&] { return s.sent().of(Opcode::CMSG_MESSAGECHAT).size(); };
    const size_t before = said();
    ui.run("SendChatMessage('hello', 'SAY')");
    CHECK_FALSE(gh.isAfk());
    // The empty away line only; the dead one's SAY not sent.
    CHECK(said() == before + 1);
}

// BattlefieldMgrExitRequest sends the number it is given as __ftol2 makes it -
// none is 0 - and no battle of its own.
TEST_CASE("BattlefieldMgrExitRequest sends the number it is given", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const auto sent = [&] { return s.sent().of(Opcode::CMSG_BATTLEFIELD_MGR_EXIT_REQUEST); };
    ui.run("BattlefieldMgrExitRequest(7.9) BattlefieldMgrExitRequest() BattlefieldMgrExitRequest('x')");
    const auto all = sent();
    REQUIRE(all.size() == 3);
    const uint32_t want[3] = {7u, 0u, 0u};
    for (size_t i = 0; i < 3; ++i) {
        auto p = all.at(i);
        CHECK(p.readUInt32() == want[i]);
    }
}

// CMSG review 7: SetChannelPassword takes its channel - a number naming no
// joined channel sends nothing; a name goes as it is, an empty password too.
// DepositGuildBankMoney rounds its amount (fistp) before the money test.
TEST_CASE("SetChannelPassword's channel and the deposit's amount as the client's", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("SetChannelPassword('7', 'geheim')");
    CHECK(s.sent().of(Opcode::CMSG_CHANNEL_PASSWORD).empty());
    ui.run("SetChannelPassword('Handel', '')");
    auto sent = s.sent().of(Opcode::CMSG_CHANNEL_PASSWORD);
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].readString() == "Handel");
    CHECK(sent[0].readString().empty());
    // GetMoney() + 0.4 rounds to the money held: no error said.
    ui.run("said = nil local f = CreateFrame('Frame') f:RegisterEvent('UI_ERROR_MESSAGE') "
           "f:SetScript('OnEvent', function(self, e, msg) said = msg end)");
    ui.run("DepositGuildBankMoney(GetMoney() + 0.4)");
    CHECK(ui.is("said == nil"));
    ui.run("DepositGuildBankMoney(GetMoney() + 0.6)");
    CHECK_FALSE(ui.is("said == nil"));
}

// T500: alone, SetRaidTarget with the icon the unit already wears takes it off;
// another icon moves it. Nothing is sent.
TEST_CASE("alone, the same raid icon again takes it off (T500)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("SetRaidTarget('player', 3)");
    CHECK(ui.is("GetRaidTargetIndex('player') == 3"));
    ui.run("SetRaidTarget('player', 5)");
    CHECK(ui.is("GetRaidTargetIndex('player') == 5"));
    ui.run("SetRaidTarget('player', 5)");
    CHECK(ui.is("GetRaidTargetIndex('player') == nil"));
    CHECK(s.sent().of(Opcode::MSG_RAID_TARGET_UPDATE).empty());
}

// SetRaidTarget: the index rounded and taken as a byte - 1-8 a mark (257 is 1),
// anything else clears the unit's mark; the usage error without a unit string
// and an index number.
TEST_CASE("SetRaidTarget clears for an index outside 1-8 and rounds it", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("SetRaidTarget('player', 3)");
    CHECK(ui.is("GetRaidTargetIndex('player') == 3"));
    ui.run("SetRaidTarget('player', 9)");
    CHECK(ui.is("GetRaidTargetIndex('player') == nil"));
    ui.run("SetRaidTarget('player', 257)");
    CHECK(ui.is("GetRaidTargetIndex('player') == 1"));
    ui.run("SetRaidTarget('player', -1)");
    CHECK(ui.is("GetRaidTargetIndex('player') == nil"));
    ui.run("SetRaidTarget('player', 2.6)");
    CHECK(ui.is("GetRaidTargetIndex('player') == 3"));
    ui.run("ok = pcall(SetRaidTarget, 'player')");
    CHECK(ui.is("ok == false"));
    CHECK(s.sent().of(Opcode::MSG_RAID_TARGET_UPDATE).empty());
}

// T501: AddFriend sends whatever string it is given, an empty one too; nothing
// only without one.
TEST_CASE("AddFriend sends an empty name too (T501)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("AddFriend() AddFriend('')");
    CHECK(s.sent().of(Opcode::CMSG_ADD_FRIEND).size() == 1);
}

// T498: ConfirmReadyCheck answers only in a group while a ready check runs.
// T499: RepopMe only for the dead; UninviteUnit sends only
// CMSG_GROUP_UNINVITE_GUID, for 'player' its own guid, and nothing for a name
// it cannot resolve.
TEST_CASE("ready check, release and uninvite send only where the client does (T498, T499)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    wowee::game::GameHandlerTestAccess::setCharacter(s.handler(), "A", "Locki", Session::kPlayerGuid);
    s.setConnected(true);
    Interface ui(s);
    ui.run("ConfirmReadyCheck(1) RepopMe()");
    CHECK(s.sent().of(Opcode::MSG_RAID_READY_CHECK).empty());
    CHECK(s.sent().of(Opcode::CMSG_REPOP_REQUEST).empty());
    s.handler().playerDeadRef() = true;
    ui.run("RepopMe()");
    CHECK(s.sent().of(Opcode::CMSG_REPOP_REQUEST).size() == 1);
    s.handler().playerDeadRef() = false;
    ui.run("UninviteUnit('NobodyHere')");
    CHECK(s.sent().of(Opcode::CMSG_GROUP_UNINVITE).empty());
    CHECK(s.sent().of(Opcode::CMSG_GROUP_UNINVITE_GUID).empty());
    ui.run("UninviteUnit('player')");
    REQUIRE(s.sent().of(Opcode::CMSG_GROUP_UNINVITE_GUID).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_GROUP_UNINVITE_GUID).at(0).readUInt64() == Session::kPlayerGuid);
    CHECK(s.sent().of(Opcode::CMSG_GROUP_UNINVITE).empty());
}

// T502: SetTradeMoney has no trade-state test; it sends what is at most the
// player's coinage, the amount rounded and taken as 32 bits unsigned (so -1 is
// too much).
TEST_CASE("SetTradeMoney sends without a trade, up to the player's money (T502)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::PLAYER_FIELD_COINAGE, 500}});
    s.setConnected(true);
    Interface ui(s);
    ui.run("SetTradeMoney(501) SetTradeMoney(-1)");
    CHECK(s.sent().of(Opcode::CMSG_SET_TRADE_GOLD).empty());
    ui.run("SetTradeMoney(499.6)");
    REQUIRE(s.sent().of(Opcode::CMSG_SET_TRADE_GOLD).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_SET_TRADE_GOLD).at(0).readUInt32() == 500);
    CHECK(ui.is("GetPlayerTradeMoney() == 500"));
}

// T503: AssistUnit names its refusals - ERR_GENERIC_NO_TARGET for none or
// 'target', ERR_UNIT_NOT_FOUND for any other name - and with assistAttack set
// starts the attack on what it targeted; an attack on a friendly unit is not
// turned toward its target any more.
TEST_CASE("AssistUnit says why it cannot and attacks with assistAttack (T503)", "[replay][interface]") {
    Session s;
    // UNIT_FLAG_PLAYER_CONTROLLED and faction 14, so the foe may be attacked.
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80},
                   {UF::UNIT_FIELD_FLAGS, 0x8}});
    s.setConnected(true);
    constexpr uint64_t kFriend = 0xF130000299000002ull, kFoe = 0xF130000299000003ull;
    s.receive(UpdateObject().create(kFoe, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 5}, {UF::UNIT_FIELD_MAXHEALTH, 5},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 14}}));
    REQUIRE(s.handler().unitMayAttack(Session::kPlayerGuid, kFoe));
    s.receive(UpdateObject().create(kFriend, wowee::game::ObjectType::UNIT,
                                    {{UF::UNIT_FIELD_HEALTH, 5}, {UF::UNIT_FIELD_MAXHEALTH, 5},
                                     {UF::UNIT_FIELD_TARGET_LO, static_cast<uint32_t>(kFoe)},
                                     {UF::UNIT_FIELD_TARGET_HI, static_cast<uint32_t>(kFoe >> 32)}}));
    Interface ui(s);
    ui.run("errs = {} local g = CreateFrame('Frame') g:RegisterEvent('UI_ERROR_MESSAGE') "
           "g:SetScript('OnEvent', function(_, _, m) errs[#errs + 1] = m end)");
    ui.run("AssistUnit() AssistUnit('target') AssistUnit('u4nobody')");
    // ERR_UNIT_NOT_FOUND has no English fallback text, so without the
    // client's GlobalStrings only the two no-target lines show here.
    REQUIRE(ui.is("#errs == 2"));
    CHECK(ui.is("errs[1] == (ERR_GENERIC_NO_TARGET or 'You have no target.')"));
    CHECK(ui.is("errs[2] == errs[1]"));
    s.handler().setTarget(kFriend);
    ui.run("SetCVar('assistAttack', '0') AssistUnit()");
    CHECK(s.handler().getTargetGuid() == kFoe);
    CHECK(s.sent().of(Opcode::CMSG_ATTACKSWING).empty());
    s.handler().setTarget(kFriend);
    ui.run("SetCVar('assistAttack', '1') AssistUnit()");
    CHECK(s.handler().getTargetGuid() == kFoe);
    CHECK(s.sent().of(Opcode::CMSG_ATTACKSWING).size() == 1);
    ui.run("SetCVar('assistAttack', '0')");
}

// T505: ERR_COMMAND_NEEDS_TARGET (row 0x145) and ERR_UNKNOWN_MACRO_OPTION_S
// (row 0x23e) are line type 0 in the client's table - system chat lines, not UI
// errors.
TEST_CASE("a guild command without a name and an unknown macro option are chat lines (T505)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("errs, says = 0, 0 local g = CreateFrame('Frame') g:RegisterEvent('UI_ERROR_MESSAGE') "
           "g:RegisterEvent('CHAT_MSG_SYSTEM') g:SetScript('OnEvent', function(_, e) "
           "if e == 'UI_ERROR_MESSAGE' then errs = errs + 1 else says = says + 1 end end)");
    ui.run("GuildInvite() GuildPromote() SecureCmdOptionParse('[wowee_nonsense] a; b')");
    CHECK(ui.is("errs == 0"));
    CHECK(ui.is("says == 3"));
}

// Reviews: EditBox:SetFocus takes the focus only for a visible box; ClearFocus
// only lets go of it from the box that has it. Button:RegisterForClicks stops
// at the first argument that is no string.
TEST_CASE("edit box focus and RegisterForClicks as the client takes them", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("a = CreateFrame('EditBox', 'WoweeFocusA', UIParent) b = CreateFrame('EditBox', 'WoweeFocusB', UIParent) "
           "a:SetAutoFocus(false) b:SetAutoFocus(false) a:Show() b:Show()");
    ui.run("a:SetFocus()");
    REQUIRE(ui.is("a:HasFocus()"));
    ui.run("b:ClearFocus()");
    CHECK(ui.is("a:HasFocus()"));
    ui.run("a:ClearFocus()");
    CHECK_FALSE(ui.is("a:HasFocus()"));
    ui.run("b:Hide() b:SetFocus()");
    CHECK_FALSE(ui.is("b:HasFocus()"));
    ui.run("c = CreateFrame('Button') c:RegisterForClicks('LeftButtonUp', nil, 'RightButtonUp')");
    CHECK(ui.is("c.__clicks.LeftButtonUp == true and c.__clicks.RightButtonUp == nil"));
    ui.run("c:RegisterForClicks(nil)");
    CHECK(ui.is("next(c.__clicks) == nil"));
}

// CalendarEventHaveSettingsChanged answers the open event's +0x501 byte: set by
// a setter that changed a value, clear when the event is read from the server
// and after CalendarUpdateEvent, which sends only with it set.
TEST_CASE("an opened event's settings count as changed only when a setter changed one", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    wowee::game::GameHandlerTestAccess::setCharacter(s.handler(), "A", "Locki", Session::kPlayerGuid);
    s.setConnected(true);
    Interface ui(s);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CALENDAR_SEND_EVENT));
    p.writeUInt8(0);
    p.writePackedGuid(Session::kPlayerGuid);
    p.writeUInt64(4242);
    p.writeString("Raid");
    p.writeString("Bring food");
    p.writeUInt8(1);
    p.writeUInt8(0);
    p.writeUInt32(25);
    p.writeUInt32(static_cast<uint32_t>(-1));
    p.writeUInt32(0);
    p.writeUInt32((15u) | (20u << 6) | (4u << 11) | (23u << 14) | (11u << 20) | (26u << 24));
    p.writeUInt32(0x1FFFFFFFu);
    p.writeUInt32(0);
    p.writeUInt32(0);
    s.receive(p);
    CHECK_FALSE(ui.is("CalendarEventHaveSettingsChanged()"));
    ui.run("CalendarEventSetTitle('Raid') CalendarEventSetType(2)");   // the values it has
    CHECK_FALSE(ui.is("CalendarEventHaveSettingsChanged()"));
    ui.run("CalendarUpdateEvent()");
    CHECK(s.sent().of(Opcode::CMSG_CALENDAR_UPDATE_EVENT).empty());
    ui.run("CalendarEventSetTitle('Raid 2')");
    CHECK(ui.is("CalendarEventHaveSettingsChanged()"));
    CHECK(ui.is("select(1, CalendarGetEventInfo()) == 'Raid 2' and select(2, CalendarGetEventInfo()) == 'Bring food'"));
    ui.run("CalendarUpdateEvent()");
    REQUIRE(s.sent().of(Opcode::CMSG_CALENDAR_UPDATE_EVENT).size() == 1);
    auto sent = s.sent().of(Opcode::CMSG_CALENDAR_UPDATE_EVENT).at(0);
    CHECK(sent.readUInt64() == 4242);
    sent.readUInt64();
    CHECK(sent.readString() == "Raid 2");
    CHECK(sent.readString() == "Bring food");
    CHECK_FALSE(ui.is("CalendarEventHaveSettingsChanged()"));
}

// T504: UseContainerItem with a trade going offers the item: an unbound one
// into the first free own slot; a bound quest item is refused. ClickTradeButton
// refuses a bound item for slots 1-6.
TEST_CASE("a right-click offers a bag item to the trade, a bound one is refused (T504)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("ClearCursor()");
    carryForAuction(s, 0, 0x4000000000000B01ull, 2589, 1);
    {
        wowee::game::ItemDef def;
        def.itemId = 2592;
        def.name = "Bound";
        def.guid = 0x4000000000000B02ull;
        def.stackCount = 1;
        def.soulbound = true;
        def.bindType = 4;
        REQUIRE(s.handler().inventoryRef().setBackpackSlot(1, def));
        s.handler().backpackSlotGuidsRef()[1] = def.guid;
        auto& held = s.handler().onlineItemsRef()[def.guid];
        held.entry = 2592;
        held.flags = 0x1;
        auto& info = s.handler().itemInfoCacheRef()[2592];
        info.entry = 2592;
        info.valid = true;
        info.bindType = 4;
    }
    wowee::network::Packet open(wowee::game::wireOpcode(Opcode::SMSG_TRADE_STATUS));
    open.writeUInt32(2);
    open.writeUInt32(0);
    s.receive(open);
    REQUIRE(s.handler().isTradeOpen());
    const auto offers = [&] { return s.sent().of(Opcode::CMSG_SET_TRADE_ITEM); };
    ui.run("UseContainerItem(0, 1)");
    REQUIRE(offers().size() == 1);
    auto first = offers().at(0);
    CHECK(first.readUInt8() == 0);   // the first own slot
    CHECK(s.sent().of(Opcode::CMSG_USE_ITEM).empty());
    ui.run("UseContainerItem(0, 2)");
    CHECK(offers().size() == 1);
    ui.run("PickupContainerItem(0, 2)");
    REQUIRE(ui.is("CursorHasItem()"));
    ui.run("ClickTradeButton(2)");
    CHECK(offers().size() == 1);
}

// A bag slot whose bag leaves says BAG_CLOSED with its number; a bag put into
// an empty slot closes nothing.
TEST_CASE("a bag leaving its slot says BAG_CLOSED", "[replay][interface]") {
    constexpr uint64_t kBag = 0x4000000000000F01ull, kOther = 0x4000000000000F02ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("closed = {} local f = CreateFrame('Frame') f:RegisterEvent('BAG_CLOSED') "
           "f:SetScript('OnEvent', function(_, e, n) closed[#closed + 1] = n end)");
    const uint16_t bag2 = static_cast<uint16_t>(wowee::game::fieldIndex(UF::PLAYER_FIELD_INV_SLOT_HEAD) + 2 * 20);
    const auto put = [&](uint64_t guid) {
        s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                          {{bag2, static_cast<uint32_t>(guid)},
                                           {static_cast<uint16_t>(bag2 + 1), static_cast<uint32_t>(guid >> 32)}}));
    };
    put(kBag);
    CHECK(ui.is("#closed == 0"));
    put(kOther);
    CHECK(ui.is("#closed == 1 and tostring(closed[1]) == '2'"));
    put(0);
    CHECK(ui.is("#closed == 2 and tostring(closed[2]) == '2'"));
}

// An own item in the trade window whose fields change says
// TRADE_PLAYER_ITEM_CHANGED with its trade slot.
TEST_CASE("an own trade item that changes says TRADE_PLAYER_ITEM_CHANGED", "[replay][interface]") {
    constexpr uint64_t kItem = 0x4000000000000F11ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("ClearCursor()");
    auto& info = s.handler().itemInfoCacheRef()[2589];
    info.entry = 2589;
    info.valid = true;
    info.name = "Item 2589";
    info.maxStack = 20;
    s.receive(UpdateObject().create(kItem, wowee::game::ObjectType::ITEM,
                                    {{UF::OBJECT_FIELD_ENTRY, 2589}, {UF::ITEM_FIELD_STACK_COUNT, 5}}));
    const uint16_t pack = wowee::game::fieldIndex(UF::PLAYER_FIELD_PACK_SLOT_1);
    s.receive(UpdateObject().valuesAt(Session::kPlayerGuid,
                                      {{pack, static_cast<uint32_t>(kItem)},
                                       {static_cast<uint16_t>(pack + 1), static_cast<uint32_t>(kItem >> 32)}}));
    wowee::network::Packet open(wowee::game::wireOpcode(Opcode::SMSG_TRADE_STATUS));
    open.writeUInt32(2);
    open.writeUInt32(0);
    s.receive(open);
    REQUIRE(s.handler().isTradeOpen());
    ui.run("seen = {} local f = CreateFrame('Frame') f:RegisterEvent('TRADE_PLAYER_ITEM_CHANGED') "
           "f:SetScript('OnEvent', function(self, event, a) seen[#seen + 1] = tostring(a) end)");
    ui.run("PickupContainerItem(0, 1)");
    REQUIRE(ui.is("CursorHasItem()"));
    ui.run("ClickTradeButton(3)");
    REQUIRE(ui.is("#seen == 1 and seen[1] == '3'"));
    s.receive(UpdateObject().values(kItem, {{UF::ITEM_FIELD_STACK_COUNT, 4}}));
    CHECK(ui.is("#seen == 2 and seen[2] == '3'"));
}

// T605: GetInventoryItemsForSlot offers only what fits the slot
// and the player could put on: proficiency, required level;
// a carried item's location has the player bit (0x300000 | slot).
TEST_CASE("the equipment flyout offers only what the player can wear (T605)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 10}});
    Interface ui(s);
    wowee::network::Packet prof(wowee::game::wireOpcode(Opcode::SMSG_SET_PROFICIENCY));
    prof.writeUInt8(4);
    prof.writeUInt32(0x3);   // miscellaneous and cloth
    s.receive(prof);
    const auto head = [&](int slot, uint64_t guid, uint32_t entry, uint32_t subClass, uint32_t level) {
        carryForAuction(s, slot, guid, entry, 1);
        auto& info = s.handler().itemInfoCacheRef()[entry];
        info.itemClass = 4;
        info.subClass = subClass;
        info.inventoryType = 1;
        info.requiredLevel = level;
    };
    head(0, 0x4000000000000E01ull, 39496, 1, 1);    // cloth: offered
    head(1, 0x4000000000000E02ull, 18718, 4, 1);    // plate: not
    head(2, 0x4000000000000E03ull, 39497, 1, 80);   // cloth, level 80: not
    ui.run("t = GetInventoryItemsForSlot(1) n = 0 for k, v in pairs(t) do n = n + 1 loc = k id = v end");
    CHECK(ui.is("n == 1 and id == 39496 and loc == 3145729"));
}

// T553: the own half of the trade window is the item put there - the realm
// sends this side's SMSG_TRADE_STATUS_EXTENDED to the partner only. The slot
// says TRADE_PLAYER_ITEM_CHANGED, the bag item is locked, and clearing lets it
// go.
TEST_CASE("an item put into the trade shows on the own side and is locked (T553)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("ClearCursor()");
    carryForAuction(s, 7, 0x4000000000000D01ull, 2589, 7);
    wowee::network::Packet open(wowee::game::wireOpcode(Opcode::SMSG_TRADE_STATUS));
    open.writeUInt32(2);
    open.writeUInt32(0);
    s.receive(open);
    REQUIRE(s.handler().isTradeOpen());
    ui.run("seen = {} local f = CreateFrame('Frame') f:RegisterEvent('TRADE_PLAYER_ITEM_CHANGED') "
           "f:SetScript('OnEvent', function(self, event, a) seen[#seen + 1] = a end)");
    ui.run("PickupContainerItem(0, 8)");
    REQUIRE(ui.is("CursorHasItem()"));
    ui.run("ClickTradeButton(1)");
    REQUIRE(s.sent().of(Opcode::CMSG_SET_TRADE_ITEM).size() == 1);
    CHECK(ui.is("#seen == 1 and tostring(seen[1]) == '1'"));
    CHECK(s.handler().getMyTradeSlots()[0].itemId == 2589);
    CHECK(ui.is("select(1, GetTradePlayerItemInfo(1)) == 'Item 2589'"));
    CHECK(ui.is("select(3, GetTradePlayerItemInfo(1)) == 7"));
    CHECK(ui.is("select(3, GetContainerItemInfo(0, 8))"));
    ui.run("ClickTradeButton(1, true)");
    REQUIRE(s.sent().of(Opcode::CMSG_CLEAR_TRADE_ITEM).size() == 1);
    CHECK(ui.is("#seen == 2 and tostring(seen[2]) == '1'"));
    CHECK(s.handler().getMyTradeSlots()[0].itemId == 0);
    CHECK(ui.is("not select(3, GetContainerItemInfo(0, 8))"));
}

// Money on the cursor clicked onto a player in the world: an unfriendly one is
// refused (ERR_PLAYER_WRONG_FACTION) and the money stays held; a friendly one
// is asked to trade, and as the window opens the money goes onto the offer, the
// cursor is put down and PLAYER_TRADE_MONEY, PLAYER_MONEY come ahead of
// TRADE_SHOW.
TEST_CASE("money dropped on a player asks for a trade and goes onto the offer",
          "[replay][interface]") {
    constexpr uint64_t kFriend = 0x1001, kFoe = 0x1002;
    Session s;
    s.setConnected(true);
    s.handler().setFactionTemplates({{35u, {.id = 35, .faction = 31, .factionGroup = 1, .friendGroup = 1}},
                                     {36u, {.id = 36, .faction = 32, .factionGroup = 2, .friendGroup = 2}}});
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}, {UF::PLAYER_FIELD_COINAGE, 5000}});
    s.receive(UpdateObject().create(kFriend, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}}));
    s.receive(UpdateObject().create(kFoe, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 36}}));
    Interface ui(s);
    ui.run("ClearCursor() PickupPlayerMoney(300)");
    REQUIRE(ui.is("GetCursorMoney() == 300"));
    ui.run("seen = {} errors = {} local f = CreateFrame('Frame') "
           "for _, e in ipairs({'PLAYER_TRADE_MONEY', 'PLAYER_MONEY', 'TRADE_SHOW', 'UI_ERROR_MESSAGE'}) do "
           "f:RegisterEvent(e) end "
           "f:SetScript('OnEvent', function(self, event, a) "
           "if event == 'UI_ERROR_MESSAGE' then errors[#errors + 1] = a else seen[#seen + 1] = event end end)");
    ui.engine.worldClickDropsCursorOnPlayer(kFoe);
    CHECK(s.sent().of(Opcode::CMSG_INITIATE_TRADE).empty());
    CHECK(ui.is("#errors == 1 and GetCursorMoney() == 300"));
    ui.engine.worldClickDropsCursorOnPlayer(kFriend);
    REQUIRE(s.sent().of(Opcode::CMSG_INITIATE_TRADE).size() == 1);
    CHECK(ui.is("GetCursorMoney() == 300 and #seen == 0"));
    wowee::network::Packet open(wowee::game::wireOpcode(Opcode::SMSG_TRADE_STATUS));
    open.writeUInt32(2);
    open.writeUInt32(0);
    s.receive(open);
    REQUIRE(s.handler().isTradeOpen());
    CHECK(s.sent().of(Opcode::CMSG_SET_TRADE_GOLD).size() == 1);
    CHECK(ui.is("GetCursorMoney() == 0 and GetPlayerTradeMoney() == 300"));
    CHECK(ui.is("seen[1] == 'PLAYER_TRADE_MONEY' and seen[2] == 'PLAYER_MONEY' and seen[3] == 'TRADE_SHOW'"));
    // With the window open to them, the client places only an item: money
    // dropped on them again stays held and the offer is unchanged.
    ui.run("PickupPlayerMoney(200)");
    ui.engine.worldClickDropsCursorOnPlayer(kFriend);
    CHECK(s.sent().of(Opcode::CMSG_SET_TRADE_GOLD).size() == 1);
    CHECK(ui.is("GetCursorMoney() == 200 and GetPlayerTradeMoney() == 300"));
}

// Event review 1: coins taken onto the cursor and put back are told to the
// purse, a trade cancelled says PLAYER_MONEY ahead of its other events, a
// completed one and a sale none - the coinage field does.
TEST_CASE("coins on the cursor and a cancelled trade raise PLAYER_MONEY as the client does (event review)",
          "[replay][interface]") {
    Session s;
    s.setConnected(true);
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::PLAYER_FIELD_COINAGE, 5000}});
    Interface ui(s);
    ui.run("seen = {} local f = CreateFrame('Frame') "
           "for _, e in ipairs({'PLAYER_MONEY', 'CURSOR_UPDATE', 'TRADE_REQUEST_CANCEL', 'TRADE_CLOSED'}) do "
           "f:RegisterEvent(e) end "
           "f:SetScript('OnEvent', function(self, event) seen[#seen + 1] = event .. GetCursorMoney() end)");
    // The cursor is the interface's own static state: an earlier case may
    // have left coins on it.
    ui.run("ClearCursor() seen = {} PickupPlayerMoney(300)");
    CHECK(ui.is("#seen == 2 and seen[1] == 'CURSOR_UPDATE300' and seen[2] == 'PLAYER_MONEY300'"));
    ui.run("seen = {} ClearCursor()");
    CHECK(ui.is("#seen == 2 and seen[1] == 'PLAYER_MONEY0' and seen[2] == 'CURSOR_UPDATE0'"));
    ui.run("PickupPlayerMoney(100) seen = {} DropCursorMoney()");
    CHECK(ui.is("#seen == 2 and seen[1] == 'PLAYER_MONEY0' and seen[2] == 'CURSOR_UPDATE0'"));
    // No coins held, no purse to tell.
    ui.run("seen = {} ClearCursor()");
    CHECK(ui.is("seen[1] ~= 'PLAYER_MONEY0' and seen[2] == nil"));

    const auto status = [&](uint32_t code) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_TRADE_STATUS));
        p.writeUInt32(code);
        if (code == 2) p.writeUInt32(0);
        s.receive(p);
    };
    status(2);
    REQUIRE(s.handler().isTradeOpen());
    ui.run("seen = {}");
    status(3);
    CHECK(ui.is("seen[1] == 'PLAYER_MONEY0' and seen[2] == 'TRADE_REQUEST_CANCEL0' and seen[3] == 'TRADE_CLOSED0'"));
    status(2);
    ui.run("seen = {}");
    status(8);
    CHECK(ui.is("#seen == 1 and seen[1] == 'TRADE_CLOSED0'"));
}

// An item held by the interface's cursor and clicked onto a player in the
// world: refused for an unfriendly one; for a friendly one a trade is asked for
// and the item stays held until the window opens, when it goes into the first
// slot and the cursor is put down.
TEST_CASE("an item dropped on a player waits on the cursor for the trade",
          "[replay][interface]") {
    constexpr uint64_t kFriend = 0x1001, kFoe = 0x1002;
    Session s;
    s.setConnected(true);
    s.handler().setFactionTemplates({{35u, {.id = 35, .faction = 31, .factionGroup = 1, .friendGroup = 1}},
                                     {36u, {.id = 36, .faction = 32, .factionGroup = 2, .friendGroup = 2}}});
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}});
    s.receive(UpdateObject().create(kFriend, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 35}}));
    s.receive(UpdateObject().create(kFoe, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10},
                                     {UF::UNIT_FIELD_FACTIONTEMPLATE, 36}}));
    Interface ui(s);
    ui.run("ClearCursor()");
    carryForAuction(s, 7, 0x4000000000000D01ull, 2589, 7);
    ui.run("errors = {} local f = CreateFrame('Frame') f:RegisterEvent('UI_ERROR_MESSAGE') "
           "f:SetScript('OnEvent', function(self, event, a) errors[#errors + 1] = a end)");
    ui.run("PickupContainerItem(0, 8)");
    REQUIRE(ui.is("CursorHasItem()"));
    ui.engine.worldClickDropsCursorOnPlayer(kFoe);
    CHECK(s.sent().of(Opcode::CMSG_INITIATE_TRADE).empty());
    CHECK(ui.is("#errors == 1 and CursorHasItem()"));
    ui.engine.worldClickDropsCursorOnPlayer(kFriend);
    REQUIRE(s.sent().of(Opcode::CMSG_INITIATE_TRADE).size() == 1);
    CHECK(ui.is("CursorHasItem()"));
    CHECK(s.sent().of(Opcode::CMSG_SET_TRADE_ITEM).empty());
    // The client puts it in without TRADE_PLAYER_ITEM_CHANGED; TRADE_SHOW comes
    // after.
    ui.run("tradeSeen = {} local t = CreateFrame('Frame') t:RegisterEvent('TRADE_PLAYER_ITEM_CHANGED') "
           "t:RegisterEvent('TRADE_SHOW') "
           "t:SetScript('OnEvent', function(self, event) tradeSeen[#tradeSeen + 1] = event end)");
    wowee::network::Packet open(wowee::game::wireOpcode(Opcode::SMSG_TRADE_STATUS));
    open.writeUInt32(2);
    open.writeUInt32(0);
    s.receive(open);
    REQUIRE(s.handler().isTradeOpen());
    REQUIRE(s.sent().of(Opcode::CMSG_SET_TRADE_ITEM).size() == 1);
    CHECK(ui.is("not CursorHasItem()"));
    CHECK(ui.is("#tradeSeen == 1 and tradeSeen[1] == 'TRADE_SHOW'"));
    CHECK(ui.is("GetTradePlayerItemLink(1) ~= nil or GetTradePlayerItemInfo(1) ~= nil"));
    // Already on the table: picked up again and dropped on them, it is not
    // placed a second time.
    ui.run("PickupContainerItem(0, 8)");
    ui.engine.worldClickDropsCursorOnPlayer(kFriend);
    CHECK(s.sent().of(Opcode::CMSG_SET_TRADE_ITEM).size() == 1);
}

// T504 rest: ClickTradeButton lets a soulbound item still tradeable (0x100,
// made within two hours of played time) into slots 1-6; with the partner's slot
// 7 filled, a right-click on an item whose use spell enchants is used and
// locked instead of offered, and let go when the partner's slot 7 changes.
TEST_CASE("a tradeable bound item is offered, an enchanting one is used on the partner's slot 7 (T504)",
          "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("ClearCursor()");
    carryForAuction(s, 0, 0x4000000000000C01ull, 2589, 1, 0, 0x101);   // bound, still tradeable
    carryForAuction(s, 1, 0x4000000000000C02ull, 2590, 1);
    auto& stone = s.handler().itemInfoCacheRef()[2590];
    stone.spells[0].spellId = 77001;
    stone.spells[0].spellTrigger = 0;
    s.handler().spellNameCacheRef()[77001].effectIds[0] = 0x36;
    wowee::network::Packet open(wowee::game::wireOpcode(Opcode::SMSG_TRADE_STATUS));
    open.writeUInt32(2);
    open.writeUInt32(0);
    s.receive(open);
    REQUIRE(s.handler().isTradeOpen());
    const auto offers = [&] { return s.sent().of(Opcode::CMSG_SET_TRADE_ITEM); };
    ui.run("PickupContainerItem(0, 1)");
    REQUIRE(ui.is("CursorHasItem()"));
    ui.run("ClickTradeButton(1)");
    REQUIRE(offers().size() == 1);
    // The partner's offer with an item in its slot 7.
    const auto partner = [&](uint32_t slot7) {
        wowee::network::Packet ext(wowee::game::wireOpcode(Opcode::SMSG_TRADE_STATUS_EXTENDED));
        ext.writeUInt8(1);
        ext.writeUInt32(0);
        ext.writeUInt32(7);
        ext.writeUInt32(7);
        ext.writeUInt32(0);
        ext.writeUInt32(0);
        for (uint8_t slot = 0; slot < 7; ++slot) {
            ext.writeUInt8(slot);
            ext.writeUInt32(slot == 6 ? slot7 : 0u);
            for (int i = 0; i < 3; ++i) ext.writeUInt32(slot == 6 && slot7 ? 1u : 0u);
            ext.writeUInt64(0);
            for (int i = 0; i < 4; ++i) ext.writeUInt32(0);
            ext.writeUInt64(0);
            for (int i = 0; i < 6; ++i) ext.writeUInt32(0);
        }
        s.receive(ext);
    };
    partner(6948);
    REQUIRE(s.handler().getPeerTradeSlots()[6].itemId == 6948);
    ui.run("UseContainerItem(0, 2)");
    CHECK(offers().size() == 1);
    auto* inv = s.handler().getInventoryHandler();
    REQUIRE(inv);
    CHECK(inv->tradeEnchantItem() == 0x4000000000000C02ull);
    CHECK(ui.is("select(3, GetContainerItemInfo(0, 2))"));
    partner(0);
    CHECK(inv->tradeEnchantItem() == 0);
    // With the partner's slot 7 empty it is offered like any other.
    ui.run("UseContainerItem(0, 2)");
    CHECK(offers().size() == 2);
}

// An offer naming another trade id than OPEN_WINDOW's is not read, and
// CMSG_CANCEL_TRADE goes.
TEST_CASE("a trade offer of another trade id cancels the trade", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    wowee::network::Packet open(wowee::game::wireOpcode(Opcode::SMSG_TRADE_STATUS));
    open.writeUInt32(2);
    open.writeUInt32(5);
    s.receive(open);
    REQUIRE(s.handler().isTradeOpen());
    const auto offer = [&](uint32_t tradeId) {
        wowee::network::Packet ext(wowee::game::wireOpcode(Opcode::SMSG_TRADE_STATUS_EXTENDED));
        ext.writeUInt8(1);
        ext.writeUInt32(tradeId);
        ext.writeUInt32(7);
        ext.writeUInt32(7);
        ext.writeUInt32(0);
        ext.writeUInt32(0);
        for (uint8_t slot = 0; slot < 7; ++slot) {
            ext.writeUInt8(slot);
            ext.writeUInt32(slot == 0 ? 6948u : 0u);
            for (int i = 0; i < 3; ++i) ext.writeUInt32(slot == 0 ? 1u : 0u);
            ext.writeUInt64(0);
            for (int i = 0; i < 4; ++i) ext.writeUInt32(0);
            ext.writeUInt64(0);
            for (int i = 0; i < 6; ++i) ext.writeUInt32(0);
        }
        s.receive(ext);
    };
    offer(6);
    CHECK(s.sent().of(Opcode::CMSG_CANCEL_TRADE).size() == 1);
    CHECK(s.handler().getPeerTradeSlots()[0].itemId == 0);
    offer(5);
    CHECK(s.sent().of(Opcode::CMSG_CANCEL_TRADE).size() == 1);
    CHECK(s.handler().getPeerTradeSlots()[0].itemId == 6948);
}

// A temporary enchant that picks the weapon in hand itself asks
// END_BOUND_TRADEABLE 'spellenchant' for a weapon bound but still tradeable and
// sends nothing; EndBoundTradeable('spellenchant') casts it again answered and
// lets the spell go.
TEST_CASE("a weapon's temporary enchant asks first on a bound tradeable weapon",
          "[replay][interface]") {
    constexpr uint32_t kOil = 77003;
    constexpr uint64_t kSword = 0x4000000000000103ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    Interface ui(s);
    auto& gh = s.handler();
    auto& oil = gh.spellNameCacheRef()[kOil];
    oil.name = "Oil";
    oil.attr = 0x200u;
    oil.targetFlags = 0x10u;
    oil.effectIds[0] = 54;
    wowee::network::Packet known(wowee::game::wireOpcode(Opcode::SMSG_INITIAL_SPELLS));
    known.writeUInt8(0);
    known.writeUInt16(1);
    known.writeUInt32(kOil);
    known.writeUInt16(0);
    known.writeUInt16(0);
    s.receive(known);
    gh.equipSlotGuidsRef()[15] = kSword;
    gh.onlineItemsRef()[kSword].entry = 25;
    gh.onlineItemsRef()[kSword].flags = 0x101u;   // bound, still tradeable
    std::vector<std::string> asked;
    gh.setAddonEventCallback([&](const std::string& e, const std::vector<std::string>& args) {
        if (e == "END_BOUND_TRADEABLE") asked.push_back(args.empty() ? std::string() : args[0]);
    });
    gh.castSpell(kOil, 0);
    CHECK(s.sent().of(Opcode::CMSG_CAST_SPELL).empty());
    REQUIRE(asked == std::vector<std::string>{"spellenchant"});
    ui.run("EndBoundTradeable('spellenchant')");
    CHECK(s.sent().of(Opcode::CMSG_CAST_SPELL).size() == 1);
    CHECK(asked.size() == 1);
    // Answered once: nothing is held any more.
    ui.run("EndBoundTradeable('spellenchant')");
    CHECK(s.sent().of(Opcode::CMSG_CAST_SPELL).size() == 1);
}

// CalendarUpdateEvent sends the invite id the event keeps for the player
// (+0x28: their own row's, with a rank), and for an event whose date is now or
// gone by the game clock says CALENDAR_ERROR_EVENT_PASSED and sends nothing -
// the change flag cleared either way.
TEST_CASE("CalendarUpdateEvent sends the own invite id and refuses a passed event",
          "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    wowee::game::GameHandlerTestAccess::setCharacter(s.handler(), "A", "Locki", Session::kPlayerGuid);
    s.setConnected(true);
    Interface ui(s);
    wowee::network::Packet speed(wowee::game::wireOpcode(Opcode::SMSG_LOGIN_SETTIMESPEED));
    speed.writeUInt32((26u << 24) | (10u << 20) | (25u << 14) | (12u << 6));   // 2026-11-26 12:00
    speed.writeFloat(1.0f / 60.0f);
    speed.writeUInt32(0);
    s.receive(speed);
    REQUIRE(s.handler().getGameDate());
    const auto event = [&](uint32_t packedTime) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CALENDAR_SEND_EVENT));
        p.writeUInt8(0);
        p.writePackedGuid(0x99);   // made by another
        p.writeUInt64(4343);
        p.writeString("Raid");
        p.writeString("");
        p.writeUInt8(1);
        p.writeUInt8(0);
        p.writeUInt32(25);
        p.writeUInt32(static_cast<uint32_t>(-1));
        p.writeUInt32(0);
        p.writeUInt32(packedTime);
        p.writeUInt32(0x1FFFFFFFu);
        p.writeUInt32(0);
        p.writeUInt32(1);
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt8(80);
        p.writeUInt8(1);
        p.writeUInt8(1);     // a moderator
        p.writeUInt8(0);
        p.writeUInt64(777);  // the player's invite
        p.writeUInt32(0);
        p.writeString("");
        s.receive(p);
    };
    event((15u) | (20u << 6) | (4u << 11) | (23u << 14) | (11u << 20) | (26u << 24));   // 2026-12-24
    ui.run("CalendarEventSetTitle('Raid 2') CalendarUpdateEvent()");
    REQUIRE(s.sent().of(Opcode::CMSG_CALENDAR_UPDATE_EVENT).size() == 1);
    auto sent = s.sent().of(Opcode::CMSG_CALENDAR_UPDATE_EVENT).at(0);
    CHECK(sent.readUInt64() == 4343);
    CHECK(sent.readUInt64() == 777);
    // The answer clears the pending request; an event of yesterday is passed.
    event((15u) | (20u << 6) | (24u << 14) | (10u << 20) | (26u << 24));   // 2026-11-25
    s.handler().setCalendarActionPending(false);
    ui.run("errs = 0 local f = CreateFrame('Frame') f:RegisterEvent('CALENDAR_UPDATE_ERROR') "
           "f:SetScript('OnEvent', function() errs = errs + 1 end)");
    ui.run("CalendarEventSetTitle('Raid 3') CalendarUpdateEvent()");
    CHECK(s.sent().of(Opcode::CMSG_CALENDAR_UPDATE_EVENT).size() == 1);
    CHECK(ui.is("errs == 1"));
    CHECK_FALSE(ui.is("CalendarEventHaveSettingsChanged()"));
}

// T506: PetRename runs its pet checks before the name: with no pet ERR_NO_PET
// for '' and nil alike, nothing sent; a name is held to the pet rules. T507:
// GuildInvite('') sends CMSG_GUILD_INVITE. T508: AddIgnore and AddMute send '',
// DelIgnore, RemoveFriend and DelMute say not found; nil is nothing for all of
// them.
TEST_CASE("empty names reach the checks and the realm as in the client (T506-T508)", "[replay][interface]") {
    namespace nr = wowee::game::name_rules;
    CHECK(nr::checkPetName("Bob") == nr::kOk);
    CHECK(nr::checkPetName("") == nr::kNoName);
    CHECK(nr::checkPetName("B") == nr::kTooShort);
    CHECK(nr::checkPetName("Abcdefghijkl") == nr::kOk);
    CHECK(nr::checkPetName("Abcdefghijklm") == nr::kTooLong);
    CHECK(nr::checkPetName("Bo b") == nr::kInvalidCharacter);
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("errs = 0 says = 0 local f = CreateFrame('Frame') f:RegisterEvent('UI_ERROR_MESSAGE') "
           "f:RegisterEvent('CHAT_MSG_SYSTEM') "
           "f:SetScript('OnEvent', function(self, e) if e == 'UI_ERROR_MESSAGE' then errs = errs + 1 "
           "else says = says + 1 end end)");
    ui.run("PetRename('') PetRename()");
    CHECK(ui.is("errs == 2"));
    CHECK(s.sent().of(Opcode::CMSG_PET_RENAME).empty());
    ui.run("GuildInvite('')");
    CHECK(s.sent().of(Opcode::CMSG_GUILD_INVITE).size() == 1);
    ui.run("AddIgnore() AddMute() DelIgnore() DelMute()");
    CHECK(s.sent().of(Opcode::CMSG_ADD_IGNORE).empty());
    CHECK(s.sent().of(Opcode::CMSG_ADD_VOICE_IGNORE).empty());
    CHECK(ui.is("says == 0"));
    ui.run("AddIgnore('') AddMute('')");
    CHECK(s.sent().of(Opcode::CMSG_ADD_IGNORE).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_ADD_VOICE_IGNORE).size() == 1);
    ui.run("DelIgnore('') RemoveFriend('') DelMute('')");
    CHECK(ui.is("says == 3"));
}

// Review: CalendarRemoveEvent. One who may edit the open event deletes it;
// anyone else has their own invitation removed.
TEST_CASE("CalendarRemoveEvent deletes an own event, else removes the own invitation",
          "[replay][interface]") {
    const auto event = [](Session& s, uint64_t creator, uint8_t rank) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CALENDAR_SEND_EVENT));
        p.writeUInt8(0);
        p.writePackedGuid(creator);
        p.writeUInt64(4444);
        p.writeString("Raid");
        p.writeString("");
        p.writeUInt8(1);
        p.writeUInt8(0);
        p.writeUInt32(25);
        p.writeUInt32(static_cast<uint32_t>(-1));
        p.writeUInt32(0);
        p.writeUInt32((15u) | (20u << 6) | (4u << 11) | (23u << 14) | (11u << 20) | (26u << 24));
        p.writeUInt32(0x1FFFFFFFu);
        p.writeUInt32(0);
        p.writeUInt32(1);
        p.writePackedGuid(Session::kPlayerGuid);
        p.writeUInt8(80);
        p.writeUInt8(1);
        p.writeUInt8(rank);
        p.writeUInt8(0);
        p.writeUInt64(888);
        p.writeUInt32(0);
        p.writeString("");
        s.receive(p);
    };
    {
        Session s;
        s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
        wowee::game::GameHandlerTestAccess::setCharacter(s.handler(), "A", "Locki", Session::kPlayerGuid);
        s.setConnected(true);
        Interface ui(s);
        event(s, Session::kPlayerGuid, 2);
        ui.run("CalendarRemoveEvent()");
        REQUIRE(s.sent().of(Opcode::CMSG_CALENDAR_REMOVE_EVENT).size() == 1);
        auto sent = s.sent().of(Opcode::CMSG_CALENDAR_REMOVE_EVENT).at(0);
        CHECK(sent.readUInt64() == 4444);
        CHECK(sent.readUInt64() == 888);
        CHECK(sent.readUInt8() == 0);
        CHECK_FALSE(sent.hasRemaining(1));
    }
    {
        Session s;
        s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
        wowee::game::GameHandlerTestAccess::setCharacter(s.handler(), "A", "Locki", Session::kPlayerGuid);
        s.setConnected(true);
        Interface ui(s);
        event(s, 0x99, 0);
        ui.run("CalendarRemoveEvent()");
        CHECK(s.sent().of(Opcode::CMSG_CALENDAR_REMOVE_EVENT).empty());
        CHECK(s.sent().of(Opcode::CMSG_CALENDAR_EVENT_REMOVE_INVITE).size() == 1);
    }
}

// Reviews: the GM ticket calls are gated on the ticket id and the GM response
// id: DeleteGMTicket only for an open ticket with no response,
// GMResponseResolve only with one. SMSG_GMRESPONSE_RECEIVED is response id,
// ticket id, the ticket's text and four response pieces. CancelSell does
// nothing without a multisell; DropCursorMoney only drops money.
TEST_CASE("GM ticket state gates its calls, CancelSell and DropCursorMoney as the client", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("ClearCursor()");
    ui.run("DeleteGMTicket() GMResponseResolve()");
    CHECK(s.sent().of(Opcode::CMSG_GMTICKET_DELETETICKET).empty());
    CHECK(s.sent().of(Opcode::CMSG_GMRESPONSE_RESOLVE).empty());
    ui.run("got = nil local f = CreateFrame('Frame') f:RegisterEvent('GMRESPONSE_RECEIVED') "
           "f:SetScript('OnEvent', function(self, e, a, b) got = a .. '|' .. b end)");
    wowee::network::Packet r(wowee::game::wireOpcode(Opcode::SMSG_GMRESPONSE_RECEIVED));
    r.writeUInt32(1);
    r.writeUInt32(55);
    r.writeString("Stuck");
    r.writeString("Try ");
    r.writeString("this");
    r.writeString("");
    r.writeString("");
    s.receive(r);
    CHECK(ui.is("got == 'Stuck|Try this'"));
    CHECK(s.handler().gmTicketId() == 55);
    CHECK(s.handler().gmResponseId() == 1);
    ui.run("DeleteGMTicket() GMResponseResolve()");
    CHECK(s.sent().of(Opcode::CMSG_GMTICKET_DELETETICKET).empty());
    CHECK(s.sent().of(Opcode::CMSG_GMRESPONSE_RESOLVE).size() == 1);
    ui.run("DropCursorMoney() CancelSell()");
    CHECK(ui.is("not CursorHasItem()"));
}

// SMSG_READ_ITEM_OK / _FAILED: OK marks the item read (ITEM_FIELD_FLAGS 0x2) and
// draws its page again (ITEM_TEXT_READY) if it is the item being read; a refusal
// of reason 0 or 1 draws it too, without the mark; nothing for another item or
// one this client does not hold.
TEST_CASE("a read item's page is drawn again on SMSG_READ_ITEM_OK", "[replay][interface]") {
    constexpr uint64_t kBook = 0x4000000000000123ull, kOther = 0x4000000000000124ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.handler().onlineItemsRef()[kBook] = {};
    s.handler().bookRef().arrived(77, "Seite eins", 0);
    s.handler().openBook(77, kBook);
    ui.run("byReady = 0 byTrans = 0 local f = CreateFrame('Frame') f:RegisterEvent('ITEM_TEXT_READY') "
           "f:RegisterEvent('ITEM_TEXT_TRANSLATION') "
           "f:SetScript('OnEvent', function(_, e) if e == 'ITEM_TEXT_READY' then byReady = byReady + 1 "
           "else byTrans = byTrans + 1 end end)");
    const auto ok = [&](uint64_t guid) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_READ_ITEM_OK));
        p.writeUInt64(guid);
        s.receive(p);
    };
    ok(kOther);
    CHECK(ui.is("byReady == 0"));
    CHECK(s.handler().getItemFieldFlags(kBook) == 0u);
    ok(kBook);
    CHECK(ui.is("byReady == 1"));
    CHECK(s.handler().getItemFieldFlags(kBook) == 0x2u);
    const auto failed = [&](uint8_t reason) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_READ_ITEM_FAILED));
        p.writeUInt64(kBook);
        p.writeUInt8(reason);
        if (reason == 1) p.writeUInt32(2500);
        s.receive(p);
    };
    failed(0);
    CHECK(ui.is("byReady == 2 and byTrans == 0"));
    failed(1);
    CHECK(ui.is("byReady == 3 and byTrans == 1"));
    // Not held any more: nothing.
    s.handler().onlineItemsRef().erase(kBook);
    ok(kBook);
    CHECK(ui.is("byReady == 3"));
}

// SMSG_ACTION_BUTTONS mode 2 locks the bar on the player object (+0x1954): the
// slot setters / the client change nothing until a mode 1 list clears it.
TEST_CASE("the action bar is locked between ACTION_BUTTONS modes 2 and 1 (+0x1954)", "[replay][interface]") {
    using Slot = wowee::game::ActionBarSlot;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    const auto buttons = [&](uint8_t mode) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ACTION_BUTTONS));
        p.writeUInt8(mode);
        if (mode != 2)
            for (int i = 0; i < 144; ++i) p.writeUInt32(0);
        s.receive(p);
    };
    s.handler().setActionBarSlot(5, Slot::MACRO, 3);
    CHECK(s.handler().getActionBar()[5].type == Slot::MACRO);
    buttons(2);
    CHECK(s.handler().actionBarLocked());
    s.handler().setActionBarSlot(5, Slot::EMPTY, 0);
    CHECK(s.handler().getActionBar()[5].type == Slot::MACRO);
    s.handler().setActionBarSlot(6, Slot::MACRO, 4);
    CHECK(s.handler().getActionBar()[6].type == Slot::EMPTY);
    buttons(1);
    CHECK_FALSE(s.handler().actionBarLocked());
    s.handler().setActionBarSlot(6, Slot::MACRO, 4);
    CHECK(s.handler().getActionBar()[6].type == Slot::MACRO);
}

// SMSG_QUERY_TIME_RESPONSE asks again an hour on, or at the daily reset if
// sooner; GetQuestResetTime or the quest log rebuild sends CMSG_QUERY_TIME once
// it is due, and only once.
TEST_CASE("the server time is asked again at the daily reset", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    const auto answer = [&](uint32_t resetIn) {
        wowee::network::Packet t(wowee::game::wireOpcode(Opcode::SMSG_QUERY_TIME_RESPONSE));
        t.writeUInt32(1700000000);
        t.writeUInt32(resetIn);
        s.receive(t);
    };
    const size_t before = s.sent().of(Opcode::CMSG_QUERY_TIME).size();
    answer(3600);   // an hour on: not due yet
    ui.run("GetQuestResetTime()");
    CHECK(s.sent().of(Opcode::CMSG_QUERY_TIME).size() == before);
    answer(0);      // the reset is now: due at once
    ui.run("GetQuestResetTime()");
    CHECK(s.sent().of(Opcode::CMSG_QUERY_TIME).size() == before + 1);
    ui.run("GetQuestResetTime()");
    CHECK(s.sent().of(Opcode::CMSG_QUERY_TIME).size() == before + 1);
}

// The client answers - now: before any reply the client's handler is 0, so minus
// the time (no local midnight); after one, arrival + offset - now, not clamped
// at the reset.
TEST_CASE("GetQuestResetTime is the reply's reset minus now", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    CHECK(ui.is("GetQuestResetTime() < -1000000000"));
    wowee::network::Packet t(wowee::game::wireOpcode(Opcode::SMSG_QUERY_TIME_RESPONSE));
    t.writeUInt32(1700000000);
    t.writeUInt32(5000);
    s.receive(t);
    CHECK(ui.is("GetQuestResetTime() > 4990 and GetQuestResetTime() <= 5000"));
    wowee::network::Packet z(wowee::game::wireOpcode(Opcode::SMSG_QUERY_TIME_RESPONSE));
    z.writeUInt32(1700000000);
    z.writeUInt32(0);
    s.receive(z);
    CHECK(ui.is("GetQuestResetTime() <= 0 and GetQuestResetTime() > -10"));
}

// SMSG_ARENA_TEAM_ROSTER and SMSG_ARENA_TEAM_STATS are kept and told only for
// one of the player's own teams (from PLAYER_FIELD_ARENA_TEAM_INFO); another
// team's are dropped.
TEST_CASE("arena roster and stats of a team not the player's are dropped", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100},
                   {UF::PLAYER_FIELD_ARENA_TEAM_INFO_1_1, 7}});
    Interface ui(s);
    ui.run("byR = 0 byU = 0 local f = CreateFrame('Frame') f:RegisterEvent('ARENA_TEAM_ROSTER_UPDATE') "
           "f:RegisterEvent('ARENA_TEAM_UPDATE') "
           "f:SetScript('OnEvent', function(_, e) if e == 'ARENA_TEAM_UPDATE' then byU = byU + 1 "
           "else byR = byR + 1 end end)");
    const auto roster = [&](uint32_t team) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ARENA_TEAM_ROSTER));
        p.writeUInt32(team);
        p.writeUInt8(0);
        p.writeUInt32(0);
        p.writeUInt32(2);
        s.receive(p);
    };
    const auto stats = [&](uint32_t team) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ARENA_TEAM_STATS));
        p.writeUInt32(team);
        for (int i = 0; i < 6; ++i) p.writeUInt32(1);
        s.receive(p);
    };
    roster(9);
    stats(9);
    CHECK(ui.is("byR == 0 and byU == 0"));
    roster(7);
    stats(7);
    CHECK(ui.is("byR == 1 and byU == 1"));
}

// T520: FactionToggleAtWar sends CMSG_SET_FACTION_ATWAR and then, with the
// player's object, judges the units again: UNIT_FACTION and the quest givers
// asked again.
TEST_CASE("toggling a faction's at war judges the units again (T520)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    wowee::network::Packet init(wowee::game::wireOpcode(Opcode::SMSG_INITIALIZE_FACTIONS));
    init.writeUInt32(4);
    for (int i = 0; i < 4; ++i) { init.writeUInt8(0x01); init.writeUInt32(0); }
    s.receive(init);
    ui.run("byF = 0 local f = CreateFrame('Frame') f:RegisterEvent('UNIT_FACTION') "
           "f:SetScript('OnEvent', function(_, e, u) if u == 'player' then byF = byF + 1 end end)");
    const size_t asked = s.sent().of(Opcode::CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY).size();
    s.handler().setFactionAtWar(2, true);
    CHECK(s.sent().of(Opcode::CMSG_SET_FACTION_ATWAR).size() == 1);
    CHECK(s.sent().of(Opcode::CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY).size() == asked + 1);
    CHECK(ui.is("byF == 1"));
    s.handler().setFactionAtWar(2, false);
    CHECK(s.sent().of(Opcode::CMSG_QUESTGIVER_STATUS_MULTIPLE_QUERY).size() == asked + 2);
    CHECK(ui.is("byF == 2"));
}

// The client keeps no pending state: a taxi reply nobody waited for still says
// its error (1..12), and nothing past 12.
TEST_CASE("a taxi reply says its error unasked", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("errs = {} local g = CreateFrame('Frame') g:RegisterEvent('UI_ERROR_MESSAGE') "
           "g:SetScript('OnEvent', function(_, _, m) errs[#errs + 1] = m end)");
    const auto reply = [&](uint32_t result) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_ACTIVATETAXIREPLY));
        p.writeUInt32(result);
        s.receive(p);
    };
    reply(13);
    CHECK(ui.is("#errs == 0"));
    reply(7);
    REQUIRE(ui.is("#errs == 1"));
    CHECK(ui.is("errs[1] == (ERR_TAXIPLAYERBUSY or \"You are busy and can't use the taxi service now.\")"));
    reply(0);
    CHECK(ui.is("#errs == 1"));
}

// SMSG_SHOWTAXINODES: a first word 0 carries the mask alone and opens nothing;
// with a window asked and fewer than two nodes known, ERR_TAXINOPATHS and the
// held gossip let go (GOSSIP_CLOSED).
TEST_CASE("a flight master with one known node lets the gossip go", "[replay][interface]") {
    constexpr uint64_t kMaster = 0xF130000D2F000104ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    ui.run("errs = {} closed = 0 local g = CreateFrame('Frame') g:RegisterEvent('UI_ERROR_MESSAGE') "
           "g:RegisterEvent('GOSSIP_CLOSED') "
           "g:SetScript('OnEvent', function(_, e, m) if e == 'GOSSIP_CLOSED' then closed = closed + 1 "
           "else errs[#errs + 1] = m end end)");
    wowee::network::Packet gossip(wowee::game::wireOpcode(Opcode::SMSG_GOSSIP_MESSAGE));
    gossip.writeUInt64(kMaster);
    for (uint32_t v : {0u, 1u, 0u}) gossip.writeUInt32(v);
    gossip.writeUInt32(0);
    s.receive(gossip);
    REQUIRE(s.handler().isGossipWindowOpen());
    // No window: the mask follows the first word at once, nothing said.
    wowee::network::Packet bare(wowee::game::wireOpcode(Opcode::SMSG_SHOWTAXINODES));
    bare.writeUInt32(0);
    bare.writeUInt32(1u);
    for (int i = 1; i < 12; ++i) bare.writeUInt32(0);
    s.receive(bare);
    CHECK(ui.is("#errs == 0"));
    CHECK(ui.is("closed == 0"));
    CHECK(s.handler().isGossipWindowOpen());
    // A window asked, one node known.
    wowee::network::Packet one(wowee::game::wireOpcode(Opcode::SMSG_SHOWTAXINODES));
    one.writeUInt32(1);
    one.writeUInt64(kMaster);
    one.writeUInt32(1);
    one.writeUInt32(1u);
    for (int i = 1; i < 12; ++i) one.writeUInt32(0);
    s.receive(one);
    REQUIRE(ui.is("#errs == 1"));
    CHECK(ui.is("errs[1] == (ERR_TAXINOPATHS or \"You don't know any flight locations connected to this one.\")"));
    CHECK(ui.is("closed == 1"));
    CHECK_FALSE(s.handler().isGossipWindowOpen());
}

// CMSG review: a purchase ends in the byte BuyMerchantItem passes as 1; an
// invitee's status and moderator rank go as words after the packed invitee and
// three ids.
TEST_CASE("buy and calendar status packets as the client writes them", "[replay][interface]") {
    Session s;
    s.setConnected(true);
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.handler().buyItem(0xF130000001000001ull, 25, 1, 1);
    // Kept: of() returns a new vector, and a reference into it would outlive it.
    const auto buys = s.sent().of(Opcode::CMSG_BUY_ITEM);
    REQUIRE(buys.size() == 1);
    const auto& buy = buys[0];
    REQUIRE(buy.getSize() == 21);
    CHECK(buy.getData()[20] == 1);
    // CMSG_CHAR_CREATE: the name, then nine bytes - the outfit byte last,
    // nothing after it.
    wowee::game::CharCreateData create;
    create.name = "Abc";
    CHECK(wowee::game::CharCreatePacket::build(create).getSize() == 4 + 9);
}

// CMSG review (FIXER DI): CalendarEventSetStatus / SetModerator / ClearModerator
// send the invitee (packed), the event, their invite, the invite id the event
// keeps for the player (+0x28: their own row's, with a rank) and the status or
// rank as a word; a status 0, 6, 7 or 9+ or the row's own sends nothing, and
// neither marks a request pending.
TEST_CASE("an invitee's status and rank carry the player's own invite id", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    wowee::game::GameHandlerTestAccess::setCharacter(s.handler(), "A", "Locki", Session::kPlayerGuid);
    s.setConnected(true);
    Interface ui(s);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CALENDAR_SEND_EVENT));
    p.writeUInt8(0);
    p.writePackedGuid(0x99);   // made by another
    p.writeUInt64(4545);
    p.writeString("Raid");
    p.writeString("");
    p.writeUInt8(1);
    p.writeUInt8(0);
    p.writeUInt32(25);
    p.writeUInt32(static_cast<uint32_t>(-1));
    p.writeUInt32(0);
    p.writeUInt32((15u) | (20u << 6) | (4u << 11) | (23u << 14) | (11u << 20) | (26u << 24));
    p.writeUInt32(0x1FFFFFFFu);
    p.writeUInt32(0);
    p.writeUInt32(2);
    const auto row = [&p](uint64_t guid, uint8_t status, uint8_t rank, uint64_t inviteId) {
        p.writePackedGuid(guid);
        p.writeUInt8(80);
        p.writeUInt8(status);
        p.writeUInt8(rank);
        p.writeUInt8(0);
        p.writeUInt64(inviteId);
        p.writeUInt32(0);
        p.writeString("");
    };
    row(Session::kPlayerGuid, 1, 1, 777);   // the player, a moderator
    row(0x55, 0, 0, 778);
    s.receive(p);
    // Invited (1 -> 0), out (7 -> 6) and past the list: nothing.
    ui.run("CalendarEventSetStatus(2, 1) CalendarEventSetStatus(2, 7) CalendarEventSetStatus(3, 3)");
    CHECK(s.sent().of(Opcode::CMSG_CALENDAR_EVENT_STATUS).empty());
    ui.run("CalendarEventSetStatus(2, 3)");
    auto status = s.sent().of(Opcode::CMSG_CALENDAR_EVENT_STATUS);
    REQUIRE(status.size() == 1);
    REQUIRE(status[0].getSize() == 2 + 24 + 4);
    CHECK(status[0].readPackedGuid() == 0x55);
    CHECK(status[0].readUInt64() == 4545);
    CHECK(status[0].readUInt64() == 778);
    CHECK(status[0].readUInt64() == 777);
    CHECK(status[0].readUInt32() == 2);
    CHECK_FALSE(s.handler().isCalendarActionPending());
    // The rank: already 0 is nothing, 1 goes.
    ui.run("CalendarEventClearModerator(2)");
    CHECK(s.sent().of(Opcode::CMSG_CALENDAR_EVENT_MODERATOR_STATUS).empty());
    ui.run("CalendarEventSetModerator(2)");
    auto rank = s.sent().of(Opcode::CMSG_CALENDAR_EVENT_MODERATOR_STATUS);
    REQUIRE(rank.size() == 1);
    REQUIRE(rank[0].getSize() == 2 + 24 + 4);
    CHECK(rank[0].readPackedGuid() == 0x55);
    CHECK(rank[0].readUInt64() == 4545);
    CHECK(rank[0].readUInt64() == 778);
    CHECK(rank[0].readUInt64() == 777);
    CHECK(rank[0].readUInt32() == 1);
    CHECK_FALSE(s.handler().isCalendarActionPending());
}

// T586: a game object's tooltip whose record has not come has no name line, and
// its Show hides a tooltip with no line - not an empty one shown.
TEST_CASE("a game object without its record shows no empty tooltip", "[replay][interface]") {
    constexpr uint64_t kChest = 0xF110000000000AB1ull;
    constexpr uint32_t kEntry = 4711;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("tip = CreateFrame('GameTooltip', 'GameTooltip', UIParent) "
           "tip:SetScript('OnTooltipSetDefaultAnchor', function(self) self:SetOwner(UIParent, 'ANCHOR_NONE') end)");
    s.receive(UpdateObject().create(kChest, wowee::game::ObjectType::GAMEOBJECT, {{UF::OBJECT_FIELD_ENTRY, kEntry}}));
    using Kind = wowee::addons::LuaEngine::MouseoverKind;
    ui.engine.worldMouseoverChanged(0, kChest, Kind::GameObject);
    CHECK(ui.is("not GameTooltip:IsShown()"));
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_GAMEOBJECT_QUERY_RESPONSE));
    answer.writeUInt32(kEntry);
    answer.writeUInt32(9);
    answer.writeUInt32(2059);
    answer.writeString("Truhe");
    for (int i = 0; i < 6; ++i) answer.writeString("");
    for (int i = 0; i < 24; ++i) answer.writeUInt32(0);
    answer.writeFloat(1.0f);
    for (int i = 0; i < 6; ++i) answer.writeUInt32(0);
    s.receive(answer);
    CHECK(ui.is("not GameTooltip:IsShown()"));   // nothing builds it again
    ui.engine.worldMouseoverChanged(kChest, 0, Kind::None);
    ui.engine.worldMouseoverChanged(0, kChest, Kind::GameObject);
    CHECK(ui.is("GameTooltip:IsShown()"));
    CHECK(ui.is("GameTooltip:NumLines() == 1"));
}

// T597: a unit's tooltip begins by emptying the tooltip and its Show hides one
// with no line - so a mouseover whose name has not come shows no box, not an
// empty one or the lines held before; once the name is there (and it is still
// the mouseover) the tooltip is built.
TEST_CASE("a unit without its name shows no empty tooltip and is built when it comes (T597)", "[replay][interface]") {
    constexpr uint64_t kMob = 0xF1300003D70037DAull;
    Session s;
    s.setConnected(true);
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("tip = CreateFrame('GameTooltip', 'GameTooltip', UIParent) "
           "tip:SetScript('OnTooltipSetDefaultAnchor', function(self) self:SetOwner(UIParent, 'ANCHOR_NONE') end)");
    s.receive(UpdateObject().create(kMob, wowee::game::ObjectType::UNIT,
                                    {{UF::OBJECT_FIELD_ENTRY, 983}, {UF::UNIT_FIELD_HEALTH, 10},
                                     {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    ui.run("GameTooltip:SetOwner(UIParent, 'ANCHOR_NONE') GameTooltip:AddLine('Vorher') GameTooltip:Show()");
    REQUIRE(ui.is("GameTooltip:IsShown()"));
    s.handler().setMouseoverGuid(kMob);
    using Kind = wowee::addons::LuaEngine::MouseoverKind;
    ui.engine.worldMouseoverChanged(0, kMob, Kind::Unit);
    CHECK(ui.is("not GameTooltip:IsShown()"));
    CHECK(ui.is("GameTooltip:NumLines() == 0"));
    ui.engine.retryCorpseTooltip(kMob);
    CHECK(ui.is("not GameTooltip:IsShown()"));
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CREATURE_QUERY_RESPONSE));
    p.writeUInt32(983);
    p.writeString("Thultazor");
    for (int i = 0; i < 5; ++i) p.writeString("");
    for (uint32_t v : {0u, 0u, 0u, 0u, 0u, 0u, 2405u, 0u, 0u, 0u}) p.writeUInt32(v);
    for (int i = 0; i < 20; ++i) p.writeUInt32(0);
    s.receive(p);
    ui.engine.retryCorpseTooltip(kMob);
    CHECK(ui.is("GameTooltip:IsShown()"));
    CHECK(ui.is("GameTooltip:NumLines() >= 1"));
}

// V814: the first who list of a session comes in the start order of the
// client's key stack (zone, level, class, group, name,... ascending), not the
// realm's; a key not yet first, asked by SortWho, comes to the front in its own
// direction (ascending at first).
TEST_CASE("the first who list is in the key stack's start order", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("SetWhoToUI(1)");
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_WHO));
    p.writeUInt32(5);
    p.writeUInt32(5);
    // The realm's order: level down, then names.
    const auto row = [&p](const char* name, uint32_t level, uint32_t cls) {
        p.writeString(name);
        p.writeString("");
        p.writeUInt32(level);
        p.writeUInt32(cls);
        p.writeUInt32(2);
        p.writeUInt8(0);
        p.writeUInt32(1637);
    };
    row("Borolo", 78, 9);
    row("Ronatt", 78, 4);
    row("Adamerick", 77, 4);
    row("Cinde", 77, 11);
    row("Ivango", 70, 6);
    s.receive(p);
    const char* order =
        "o = {} for i = 1, GetNumWhoResults() do o[#o + 1] = (GetWhoInfo(i)) end o = table.concat(o, ' ')";
    // Level up, ties by class name (Druid before Rogue before Warlock).
    ui.run(order);
    CHECK(ui.is("o == 'Ivango Cinde Adamerick Ronatt Borolo'"));
    ui.run("SortWho('level')");
    ui.run(order);
    CHECK(ui.is("o == 'Ivango Cinde Adamerick Ronatt Borolo'"));
    ui.run("SortWho('level')");
    ui.run(order);
    CHECK(ui.is("o == 'Ronatt Borolo Cinde Adamerick Ivango'"));
}

// Event review row 17b: SMSG_CLEAR_COOLDOWN / SMSG_COOLDOWN_EVENT /
// SMSG_MODIFY_COOLDOWN end - SPELL_UPDATE_COOLDOWN, then the rescan
// SPELL_UPDATE_USABLE, then the bags' cooldown; SMSG_COOLDOWN_CHEAT has no
// rescan.
TEST_CASE("a cooldown packet rescans what may be cast", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    ui.run("seen = '' local f = CreateFrame('Frame') f:RegisterEvent('SPELL_UPDATE_COOLDOWN') "
           "f:RegisterEvent('SPELL_UPDATE_USABLE') f:RegisterEvent('BAG_UPDATE_COOLDOWN') "
           "f:SetScript('OnEvent', function(_, e) seen = seen .. e .. ';' end)");
    wowee::network::Packet clear(wowee::game::wireOpcode(Opcode::SMSG_CLEAR_COOLDOWN));
    clear.writeUInt32(133);
    clear.writeUInt64(Session::kPlayerGuid);
    s.receive(clear);
    CHECK(ui.is("seen == 'SPELL_UPDATE_COOLDOWN;SPELL_UPDATE_USABLE;BAG_UPDATE_COOLDOWN;'"));
    ui.run("seen = ''");
    wowee::network::Packet modify(wowee::game::wireOpcode(Opcode::SMSG_MODIFY_COOLDOWN));
    modify.writeUInt32(133);
    modify.writeUInt64(Session::kPlayerGuid);
    modify.writeUInt32(static_cast<uint32_t>(-1000));
    s.receive(modify);
    CHECK(ui.is("seen == 'SPELL_UPDATE_COOLDOWN;SPELL_UPDATE_USABLE;BAG_UPDATE_COOLDOWN;'"));
    ui.run("seen = ''");
    wowee::network::Packet cheat(wowee::game::wireOpcode(Opcode::SMSG_COOLDOWN_CHEAT));
    cheat.writeUInt64(Session::kPlayerGuid);
    s.receive(cheat);
    CHECK(ui.is("seen == 'SPELL_UPDATE_COOLDOWN;BAG_UPDATE_COOLDOWN;'"));
}

// Event review row 13c: SMSG_CAST_FAILED NOT_READY (0x43) whose first argument
// came as 0 lets a cooldown held until an event go; without the argument
// (0xffffffff) it stays held.
TEST_CASE("NOT_READY with its 0 lets a held cooldown go", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    constexpr uint32_t kHeld = 5384;
    auto& row = s.handler().spellNameCacheRef()[kHeld];
    row.attr = 0x2000000u;
    row.recoveryMs = 30000;
    wowee::network::Packet cooldown(wowee::game::wireOpcode(Opcode::SMSG_SPELL_COOLDOWN));
    cooldown.writeUInt64(Session::kPlayerGuid);
    cooldown.writeUInt8(0);
    cooldown.writeUInt32(kHeld);
    cooldown.writeUInt32(0);
    s.receive(cooldown);
    auto* spells = s.handler().getSpellHandler();
    REQUIRE(spells->historyHeld(kHeld, 0, 0));
    ui.run("seen = '' local f = CreateFrame('Frame') f:RegisterEvent('SPELL_UPDATE_USABLE') "
           "f:RegisterEvent('BAG_UPDATE_COOLDOWN') "
           "f:SetScript('OnEvent', function(_, e) seen = seen .. e .. ';' end)");
    const auto notReady = [](uint8_t count, bool withArg) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CAST_FAILED));
        p.writeUInt8(count);
        p.writeUInt32(kHeld);
        p.writeUInt8(0x43);
        if (withArg) p.writeUInt32(0);
        return p;
    };
    s.receive(notReady(1, false));
    CHECK(spells->historyHeld(kHeld, 0, 0));
    CHECK(ui.is("seen:find('BAG_UPDATE_COOLDOWN', 1, true) == nil"));
    ui.run("seen = ''");
    s.receive(notReady(2, true));
    CHECK_FALSE(spells->historyHeld(kHeld, 0, 0));
    CHECK(ui.is("seen:find('SPELL_UPDATE_USABLE;BAG_UPDATE_COOLDOWN;', 1, true) == 1"));
}

// T614: EnumerateFrames hands out each of the interface's frames once - the
// stand-ins made before it (UIParent, WorldFrame) leave the list as its own
// take their names, and WoWee's helper frames are never in it.
TEST_CASE("EnumerateFrames lists the interface's UIParent and WorldFrame once (T614)", "[replay][interface]") {
    Session s;
    Interface ui(s);
    ui.engine.noteGlobalsBefore();
    ui.run("standIn = UIParent "
           "local u = CreateFrame('Frame', 'UIParent') "
           "local w = CreateFrame('WorldFrame', 'WorldFrame') "
           "count = {} helper = false "
           "local f = EnumerateFrames() "
           "while f do local n = f:GetName() "
           "  if n then count[n] = (count[n] or 0) + 1 "
           "    if n:find('__Wowee', 1, true) == 1 then helper = true end end "
           "  f = EnumerateFrames(f) end "
           "fine = UIParent == u and WorldFrame == w and UIParent ~= standIn");
    CHECK(ui.is("fine"));
    CHECK(ui.is("count.UIParent == 1"));
    CHECK(ui.is("count.WorldFrame == 1"));
    CHECK(ui.is("count.GameTooltip == 1"));
    CHECK_FALSE(ui.is("helper"));
    CHECK(ui.is("(function() local n = 0 local f = EnumerateFrames() "
                "while f do n = n + 1 f = EnumerateFrames(f) end return n == GetNumFrames() end)()"));
}

// An event removed takes the copy CalendarContextEventCopy kept with it;
// another event's removal leaves it.
TEST_CASE("an event removed takes its copied event with it", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    const uint32_t november22 = (10u << 24) | (10u << 20) | (21u << 14);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CALENDAR_SEND_CALENDAR));
    p.writeUInt32(1);  // invites: the player's own, answered
    p.writeUInt64(77);
    p.writeUInt64(500);
    p.writeUInt8(1);  // status
    p.writeUInt8(2);  // rank
    p.writeUInt8(0);
    p.writePackedGuid(Session::kPlayerGuid);
    p.writeUInt32(1);  // events
    p.writeUInt64(77);
    p.writeString("Raid");
    for (uint32_t v : {0u, november22, 0u, 0xFFFFFFFFu}) p.writeUInt32(v);
    p.writePackedGuid(Session::kPlayerGuid);
    for (uint32_t v : {1290000000u, november22, 0u, 0u, 0u, 0u}) p.writeUInt32(v);
    s.receive(p);
    REQUIRE(s.handler().getCalendarData().events.size() == 1);
    s.handler().calendarCopyEvent(77);
    REQUIRE(s.handler().calendarHasCopiedEvent());
    const auto removed = [](uint64_t id) {
        wowee::network::Packet r(wowee::game::wireOpcode(Opcode::SMSG_CALENDAR_EVENT_REMOVED_ALERT));
        r.writeUInt8(1);
        r.writeUInt64(id);
        r.writeUInt32(0);
        return r;
    };
    s.receive(removed(78));
    CHECK(s.handler().calendarHasCopiedEvent());
    s.receive(removed(77));
    CHECK_FALSE(s.handler().calendarHasCopiedEvent());
}

// The client keeps the menu's record by its id: another row taken away before
// it leaves the menu on the same event at its new index, and the event's own
// removal lets the selection go - a verb without a row is the usage error
// again.
TEST_CASE("the calendar menu's event is kept by its id", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    const uint32_t november22 = (10u << 24) | (10u << 20) | (21u << 14);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CALENDAR_SEND_CALENDAR));
    p.writeUInt32(2);  // invites: the player's own, answered
    for (uint64_t id : {77ull, 78ull}) {
        p.writeUInt64(id);
        p.writeUInt64(id + 400);
        p.writeUInt8(1);  // status
        p.writeUInt8(2);  // rank
        p.writeUInt8(0);
        p.writePackedGuid(Session::kPlayerGuid);
    }
    p.writeUInt32(2);  // events: 'Late' at 20:00, 'Early' at 10:00
    for (const auto& [id, title, hour] : {std::tuple{77ull, "Late", 20u}, std::tuple{78ull, "Early", 10u}}) {
        p.writeUInt64(id);
        p.writeString(title);
        for (uint32_t v : {0u, november22 | (hour << 6), 0u, 0xFFFFFFFFu}) p.writeUInt32(v);
        p.writePackedGuid(Session::kPlayerGuid);
    }
    for (uint32_t v : {1290000000u, november22, 0u, 0u, 0u, 0u}) p.writeUInt32(v);
    s.receive(p);
    REQUIRE(s.handler().getCalendarData().events.size() == 2);
    ui.run("CalendarSetAbsMonth(11, 2010) early, late = nil, nil "
           "for i = 1, CalendarGetNumDayEvents(0, 22) do local t = CalendarGetDayEvent(0, 22, i) "
           "  if t == 'Early' then early = i elseif t == 'Late' then late = i end end "
           "CalendarContextSelectEvent(0, 22, late or 0)");
    REQUIRE(ui.is("early ~= nil and late ~= nil and early < late"));
    CHECK(ui.is("(function() local o, d, i = CalendarContextGetEventIndex() "
                "return o == 0 and d == 22 and i == late end)()"));
    const auto removed = [](uint64_t id) {
        wowee::network::Packet r(wowee::game::wireOpcode(Opcode::SMSG_CALENDAR_EVENT_REMOVED_ALERT));
        r.writeUInt8(1);
        r.writeUInt64(id);
        r.writeUInt32(0);
        return r;
    };
    s.receive(removed(78));
    REQUIRE(s.handler().getCalendarData().events.size() == 1);
    CHECK(ui.is("(function() local o, d, i = CalendarContextGetEventIndex() "
                "return o == 0 and d == 22 and i == late - 1 end)()"));
    CHECK(ui.is("pcall(CalendarContextEventCanEdit)"));
    s.receive(removed(77));
    CHECK(ui.is("(function() local o, d, i = CalendarContextGetEventIndex() "
                "return o == 0 and d == 0 and i == 0 end)()"));
    CHECK_FALSE(ui.is("pcall(CalendarContextEventCanEdit)"));
    ui.run("CalendarContextDeselectEvent()");
}

// A calendar complaint names the row's sender, not the event's maker; a row the
// player sent cannot be complained about.
TEST_CASE("a calendar complaint names the row's sender", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    constexpr uint64_t kSender = 0x777, kMaker = 0x888;
    const uint32_t november22 = (10u << 24) | (10u << 20) | (21u << 14);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CALENDAR_SEND_CALENDAR));
    p.writeUInt32(2);  // invites: 77 sent by another, 78 by the player
    for (const auto& [id, sender] : {std::pair{77ull, kSender}, std::pair{78ull, Session::kPlayerGuid}}) {
        p.writeUInt64(id);
        p.writeUInt64(id + 400);
        p.writeUInt8(1);  // status
        p.writeUInt8(0);  // rank
        p.writeUInt8(0);
        p.writePackedGuid(sender);
    }
    p.writeUInt32(2);  // events, both made by another
    for (const auto& [id, title, hour] : {std::tuple{77ull, "Late", 20u}, std::tuple{78ull, "Early", 10u}}) {
        p.writeUInt64(id);
        p.writeString(title);
        for (uint32_t v : {0u, november22 | (hour << 6), 0u, 0xFFFFFFFFu}) p.writeUInt32(v);
        p.writePackedGuid(kMaker);
    }
    for (uint32_t v : {1290000000u, november22, 0u, 0u, 0u, 0u}) p.writeUInt32(v);
    s.receive(p);
    REQUIRE(s.handler().getCalendarData().events.size() == 2);
    wowee::network::Packet status(wowee::game::wireOpcode(Opcode::SMSG_FEATURE_SYSTEM_STATUS));
    status.writeUInt8(2);
    status.writeUInt8(0);
    s.receive(status);
    ui.run("CalendarSetAbsMonth(11, 2010) early, late = nil, nil "
           "for i = 1, CalendarGetNumDayEvents(0, 22) do local t = CalendarGetDayEvent(0, 22, i) "
           "  if t == 'Early' then early = i elseif t == 'Late' then late = i end end");
    REQUIRE(ui.is("early ~= nil and late ~= nil"));
    CHECK_FALSE(ui.is("CalendarContextEventCanComplain(0, 22, early)"));
    REQUIRE(ui.is("CalendarContextEventCanComplain(0, 22, late)"));
    ui.run("CalendarContextEventComplain(0, 22, late)");
    const auto sent = s.sent().of(Opcode::CMSG_CALENDAR_COMPLAIN);
    REQUIRE(sent.size() == 1);
    wowee::network::Packet c = sent[0];
    CHECK(c.readUInt64() == kSender);
    CHECK(c.readUInt64() == 77ull);
    CHECK(c.readUInt64() == 477ull);
}

// CalendarGetDayEvent's invitedBy is the row's sender, asked for while unknown;
// its arrival says CALENDAR_UPDATE_EVENT_LIST.
TEST_CASE("a calendar row's unknown sender is asked for and said on arrival",
          "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    constexpr uint64_t kSender = 0x777, kMaker = 0x888;
    const uint32_t november22 = (10u << 24) | (10u << 20) | (21u << 14);
    wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_CALENDAR_SEND_CALENDAR));
    p.writeUInt32(1);
    p.writeUInt64(77);
    p.writeUInt64(477);
    p.writeUInt8(1);  // status
    p.writeUInt8(0);  // rank
    p.writeUInt8(0);
    p.writePackedGuid(kSender);
    p.writeUInt32(1);
    p.writeUInt64(77);
    p.writeString("Late");
    for (uint32_t v : {0u, november22 | (20u << 6), 0u, 0xFFFFFFFFu}) p.writeUInt32(v);
    p.writePackedGuid(kMaker);
    for (uint32_t v : {1290000000u, november22, 0u, 0u, 0u, 0u}) p.writeUInt32(v);
    s.receive(p);
    REQUIRE(s.handler().getCalendarData().events.size() == 1);
    ui.run("heard = 0 local f = CreateFrame('Frame') f:RegisterEvent('CALENDAR_UPDATE_EVENT_LIST') "
           "f:SetScript('OnEvent', function() heard = heard + 1 end) CalendarSetAbsMonth(11, 2010)");
    CHECK(ui.is("select(10, CalendarGetDayEvent(0, 22, 1)) == ''"));
    ui.run("heard = 0");
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
    answer.writePackedGuid(kSender);
    answer.writeUInt8(0);
    answer.writeString("Palala");
    answer.writeString("");
    for (int i = 0; i < 4; ++i) answer.writeUInt8(i == 0 ? 2 : 0);
    s.receive(answer);
    CHECK(ui.is("heard == 1"));
    CHECK(ui.is("select(10, CalendarGetDayEvent(0, 22, 1)) == 'Palala'"));
}

// Row 93: an item object of the player's made in the world ends with
// UNIT_INVENTORY_CHANGED for every token of its owner - a bag item too; not
// before the world is entered, and for an unknown template only once it
// arrives.
TEST_CASE("a new item object says UNIT_INVENTORY_CHANGED for its owner (row 93)", "[replay][inventory]") {
    constexpr uint64_t kEarly = 0x40000000000000B0ull, kBagItem = 0x40000000000000B1ull,
                       kLater = 0x40000000000000B2ull;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 181}, {UF::UNIT_FIELD_MAXHEALTH, 181}});
    s.setConnected(true);
    std::vector<std::string> heard;
    s.handler().setAddonEventCallback([&](const std::string& name, const std::vector<std::string>& args) {
        if (name == "UNIT_INVENTORY_CHANGED") heard.push_back(args.empty() ? std::string() : args[0]);
    });
    s.handler().itemInfoCacheRef()[2589].entry = 2589;
    const auto made = [&](uint64_t guid, uint32_t entry) {
        s.receive(UpdateObject().create(guid, wowee::game::ObjectType::ITEM,
                                        {{UF::OBJECT_FIELD_ENTRY, entry}, {UF::ITEM_FIELD_STACK_COUNT, 1},
                                         {UF::UNIT_FIELD_CHARM, static_cast<uint32_t>(Session::kPlayerGuid)}}));
    };
    made(kEarly, 2589);
    CHECK(heard.empty());   // the world not entered yet
    s.handler().setInterfaceLoaded(true);
    REQUIRE(s.handler().worldEntryListRun());
    heard.clear();
    made(kBagItem, 2589);
    CHECK(heard == std::vector<std::string>{"player"});
    // Every token of the owner, in the client's order.
    s.handler().setTarget(Session::kPlayerGuid);
    heard.clear();
    made(kLater, 2592);
    CHECK(heard.empty());   // its template is not known yet
    s.handler().itemInfoCacheRef()[2592].entry = 2592;
    s.handler().itemTemplateArrivedForRefund(2592);
    CHECK(heard == std::vector<std::string>{"player", "target"});
}

// T692: the errors raised from C++ with strings, lists or shared pointers
// alive are raised once those are gone (lua_deferred_error.hpp) - a longjmp
// past them left their memory behind. The messages are the ones luaL_error
// gave, word for word, after the caller's position as luaL_where puts it.
TEST_CASE("deferred Lua errors keep luaL_error's messages (T692)", "[replay][interface]") {
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    Interface ui(s);
    s.setConnected(true);
    // The whole message after the position, as the protected call hands it back.
    const auto err = [&](const std::string& call, const std::string& text) {
        return ui.is("tostring(select(2, pcall(function() " + call + " end))):match('^%[string .-%]:%d+: (.*)$') == [[" +
                     text + "]]");
    };
    const auto has = [&](const std::string& call, const std::string& text) {
        return ui.is("tostring(select(2, pcall(function() " + call + " end))):find([[" + text + "]], 1, true) ~= nil");
    };
    const std::string longName = "NoSuchNameLongEnoughToLiveOnTheHeap";
    CHECK(err("SendChatMessage('x', 'SAY', 'NoSuchLanguageLongEnoughForTheHeap')",
              "SendChatMessage(): Unknown language"));
    CHECK(err("SendChatMessage('x', 'NO_SUCH_CHAT_TYPE_LONG_ENOUGH_FOR_THE_HEAP')",
              "SendChatMessage(): Unknown chat type"));
    CHECK(err("SendChatMessage('a |Tx|t long enough to sit on the heap', 'SAY')",
              "SendChatMessage(): Invalid escape code in chat message"));
    CHECK(err("SendAddonMessage('prefix', 'a message long enough for the heap', 'OFFICER')",
              "Unknown addon chat type"));
    CHECK(err("GetCVarDefault('" + longName + "')", "Couldn't find CVar named '" + longName + "'"));
    CHECK(err("GetCVarAbsoluteMax('" + longName + "')", "Couldn't find CVar named '" + longName + "'"));
    CHECK(err("SetCVar('" + longName + "', 1)", "Couldn't find CVar named '" + longName + "'"));
    CHECK(err("CreateFrame('Frame', nil, UIParent, '" + longName + "')",
              "CreateFrame(): Couldn't find inherited node \"" + longName + "\""));
    CHECK(has("CreateFrame('Frame'):SetFrameStrata('" + longName + "')",
              ":SetFrameStrata(): Unknown frame strata: " + longName));
    CHECK(err("GetInventorySlotInfo('" + longName + "')", "Invalid inventory slot in GetInventorySlotInfo"));
    CHECK(err("GetQuestItemInfo('" + longName + "', 1)",
              "Invalid quest item in GetQuestItemInfo(\"type\", index)"));
    ui.run("w = UIParent:CreateFontString() w:SetFont('Fonts\\\\FRIZQT__.TTF', 12)");
    CHECK(err("w:SetFormattedText('a text long enough for the heap %q', 1)", "invalid option in `format'"));
    CHECK(err("__WoweeClientFormat('a text long enough for the heap %q', 1)", "invalid option in `format'"));
    // After all of them the formatter and the chat still work.
    ui.run("w:SetFormattedText('%d-%s', 3, 'x')");
    CHECK(ui.is("w:GetText() == '3-x'"));
}

// The client names the partner in ERR_PLAYER_BUSY_S (statuses 0 and 5) and
// ERR_IGNORING_YOU_S (14) only while it holds them as a player object;
// without one it says nothing.
TEST_CASE("a trade refusal names the partner only while they are in view", "[replay][interface]") {
    constexpr uint64_t kMuh = 0x77;
    Session s;
    s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}});
    s.setConnected(true);
    wowee::network::Packet answer(wowee::game::wireOpcode(Opcode::SMSG_NAME_QUERY_RESPONSE));
    answer.writePackedGuid(kMuh);
    answer.writeUInt8(0);
    answer.writeString("Muh");
    answer.writeString("");
    for (int i = 0; i < 4; ++i) answer.writeUInt8(i == 0 ? 2 : 0);
    s.receive(answer);
    const auto status = [&](uint32_t code) {
        wowee::network::Packet p(wowee::game::wireOpcode(Opcode::SMSG_TRADE_STATUS));
        p.writeUInt32(code);
        s.receive(p);
    };
    const auto lines = [&](const char* what) {
        int n = 0;
        for (const auto& m : s.handler().getChatHistory()) n += m.message.find(what) != std::string::npos;
        return n;
    };
    s.receive(UpdateObject().create(kMuh, wowee::game::ObjectType::PLAYER,
                                    {{UF::UNIT_FIELD_HEALTH, 10}, {UF::UNIT_FIELD_MAXHEALTH, 10}}));
    s.handler().initiateTrade(kMuh);
    CHECK(s.sent().of(Opcode::CMSG_INITIATE_TRADE).size() == 1);
    status(0);
    CHECK(lines("Muh is busy") == 1);
    wowee::core::advanceTestClock(2.0);
    s.handler().initiateTrade(kMuh);
    status(14);
    CHECK(lines("Muh is ignoring") == 1);
    // Gone from view while the request is out: no line.
    wowee::core::advanceTestClock(2.0);
    s.handler().initiateTrade(kMuh);
    wowee::network::Packet gone(wowee::game::wireOpcode(Opcode::SMSG_DESTROY_OBJECT));
    gone.writeUInt64(kMuh);
    gone.writeUInt8(0);
    s.receive(gone);
    status(5);
    CHECK(lines("Muh is busy") == 1);
}
