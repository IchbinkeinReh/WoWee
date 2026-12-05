// lua_system_api.cpp - System, time, sound, locale, map, addons, instances, and utilities Lua API bindings.
// Extracted from lua_engine.cpp as part of §5.1 (Tame LuaEngine).
#include <array>
#include "addons/lua_text_functions.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/world_map/coordinate_projection.hpp"
#include "game/battleground_rules.hpp"
#include "game/spell_visual_choice.hpp"
#include "game/game_utils.hpp"
#include <chrono>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <sstream>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <unordered_set>
#include <utility>
#include <vector>
#include "game/chat_handler.hpp"
#include "game/inventory_handler.hpp"
#include "game/group_defines.hpp"
#include "game/interface_text.hpp"
#include "game/client_text_copy.hpp"
#include "game/battleground_flag.hpp"
#include "game/minimap_tracking.hpp"
#include "game/known_titles.hpp"
#include "game/movement_handler.hpp"   // the client-control table, for GetBattlefieldVehicleInfo's seventh value
#include "core/open_url.hpp"
#include "core/pointer_speed.hpp"
#include "core/version.hpp"
#include "core/config_paths.hpp"
#include "ui/settings_schema.hpp"
#include "ui/settings_i18n.hpp"
#include "imgui.h"
#include "game/opcode_table.hpp"
#include "network/packet.hpp"
#include "addons/lua_api_helpers.hpp"
#include "addons/lua_time.hpp"
#include "addons/modifier_keys.hpp"
#include "addons/object_type.hpp"
#include "ui/layout_cache.hpp"
#include "game/chat_log.hpp"
#include "mcp/gate.hpp"
#include "addons/lua_api_registrations.hpp"
#include "addons/chat_color_table.hpp"
#include "addons/lua_taint.hpp"
#include "addons/chat_window_background.hpp"
#include "addons/camera_cvar_ranges.hpp"
#include "addons/character_config.hpp"
#include "addons/client_cvar_registry.hpp"
#include "ui/display_modes.hpp"
#include "ui/fullscreen_scale.hpp"
#include "ui/widget_tree.hpp"
#include "rendering/camera_controller.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_layout.hpp"
#include "addons/lua_engine.hpp"
#include "game/bg_score_defs.hpp"
#include "game/calendar_month.hpp"
#include "game/calendar_data.hpp"
#include "game/lfg_update.hpp"
#include "game/pet_action.hpp"
#include "game/server_notices.hpp"
#include "audio/ambient_sound_manager.hpp"
#include "audio/audio_coordinator.hpp"
#include "audio/audio_engine.hpp"
#include "audio/combat_sound_manager.hpp"
#include "audio/footstep_manager.hpp"
#include "audio/music_manager.hpp"
#include "audio/npc_voice_manager.hpp"
#include "audio/player_voice_manager.hpp"
#include "audio/ui_sound_manager.hpp"
#include "core/app_clock.hpp"
#include "core/window.hpp"

#include <SDL3/SDL.h>
#include "game/expansion_profile.hpp"
#include "core/coordinates.hpp"
#include "rendering/minimap_zoom.hpp"
#include "rendering/minimap_blips.hpp"
#include "core/local_time.hpp"

extern "C" int luaStr_decimalcomma;   // lstrlib.c (0x00d413b8)

namespace wowee::addons {

// The game-error rows below are named bare, as they are inside game/.
namespace server_notice = game::server_notice;

// CombatLog_Object_IsA(unitFlags, mask) - does a combat log unit match a filter.
//
// The flags are four exclusive categories packed together (affiliation,
// reaction, control, unit type) plus a set of non-exclusive special bits, and a
// filter names every value it accepts within a category. COMBATLOG_FILTER_MINE
// is AFFILIATION_MINE + REACTION_FRIENDLY + CONTROL_PLAYER + TYPE_PLAYER +
// TYPE_OBJECT, and a player only ever carries one of those two type bits - so
// the obvious (flags & mask) == mask never matches anything, and the whole
// combat log filters itself empty.
//
// A category the mask says nothing about is not a constraint.
/// The month the calendar is looking at, as (month, year).
///
/// State, because it is state in WoW as well: CalendarSetMonth moves it by an
/// offset and CalendarGetMonth reads it back. Recomputing it from the clock on
/// every call would answer correctly once and make the month buttons do
/// nothing. Seeded from the local clock the first time it is asked, which is
/// the month the calendar opens on.
static std::pair<int, int>& calendarViewedMonthState() {
    static std::pair<int, int> viewed{0, 0};
    if (viewed.first == 0) {
        const std::time_t now = std::time(nullptr);
        const std::tm t = core::localTime(now);
        viewed = {t.tm_mon + 1, t.tm_year + 1900};
    }
    return viewed;
}

static std::pair<int, int> calendarViewedMonth() {
    return calendarViewedMonthState();
}

static void calendarSetViewedMonth(int month, int year) {
    if (month < 1 || month > 12) return;
    calendarViewedMonthState() = {month, year};
}

/// One end of the range the calendar offers, as weekday, month, day, year -
/// the order the interface unpacks it in.
static int pushCalendarBoundDate(lua_State* L, int monthOffset) {
    // From today's month rather than the viewed one: a bound that moved as the
    // player paged would let them page for ever.
    const std::time_t now = std::time(nullptr);
    const std::tm t = core::localTime(now);
    const int baseMonth = t.tm_mon + 1;
    const int baseYear  = t.tm_year + 1900;
    const auto info =
        wowee::game::calendarMonthAt(baseMonth, baseYear, monthOffset);
    // The first of that month at the near end, its last day at the far end, so
    // the whole bounding month is inside the range rather than half of it.
    const int day = (monthOffset < 0) ? 1 : info.numDays;
    lua_pushnumber(L, wowee::game::weekdayOf(info.month, day, info.year));
    lua_pushnumber(L, info.month);
    lua_pushnumber(L, day);
    lua_pushnumber(L, info.year);
    return 4;
}

static std::unordered_map<std::string, std::string>& cvarStore();

/// The calendarShow* CVars as the day lists read them (0x005c0240): the
/// stored value, else the client's default, and 0 hides that kind of row.
static wowee::game::CalendarShowFilter calendarShowFilter() {
    auto on = [](const char* lower) {
        std::string v;
        if (auto it = cvarStore().find(lower); it != cvarStore().end()) {
            v = it->second;
        } else if (auto d = clientCVarDefault(lower)) {
            v = std::string(*d);
        }
        return std::atof(v.c_str()) != 0.0;
    };
    wowee::game::CalendarShowFilter f;
    f.weeklyHolidays = on("calendarshowweeklyholidays");
    f.darkmoon = on("calendarshowdarkmoon");
    f.battlegrounds = on("calendarshowbattlegrounds");
    f.lockouts = on("calendarshowlockouts");
    f.resets = on("calendarshowresets");
    return f;
}

/// The rows on the day an interface call is asking about.
///
/// Every day-indexed calendar getter takes (monthOffset, day) and indexes the
/// same list, so resolving it lives here once - three getters computing "which
/// month is offset -1 of the viewed one" separately is how they would drift
/// apart on the first month that ends on a Sunday.
/// What the month shown is looked at as: its date, the player's side
/// (0x006d6e90: 1 the Alliance, 2 the Horde), the game's date.
static wowee::game::CalendarView calendarView(const wowee::game::GameHandler& gh) {
    const auto viewed = calendarViewedMonth();
    wowee::game::CalendarView view;
    view.month = viewed.first;
    view.year = viewed.second;
    const int team = wowee::game::bg_flag::raceTeam(gh.getPlayerRace());
    view.teamMask = team == 1 ? 1u : team == 0 ? 2u : 0u;
    if (const auto now = gh.getGameDate()) view.now = *now;
    view.player = gh.getPlayerGuid();
    view.holidayZoneShift = gh.holidayZoneShift();
    return view;
}

static std::vector<wowee::game::CalendarDayEntry> calendarDayRows(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return {};
    const int monthOffset = static_cast<int>(luaL_optnumber(L, 1, 0));
    const int day = static_cast<int>(luaL_optnumber(L, 2, 0));
    if (day < 1) return {};
    const auto viewed = calendarViewedMonth();
    const auto info = wowee::game::calendarMonthAt(viewed.first, viewed.second,
                                                   monthOffset);
    if (day > info.numDays) return {};
    return wowee::game::calendarEntriesForDay(gh->getCalendarData(), info.month,
                                              day, info.year, calendarShowFilter(), calendarView(*gh));
}

/// The event being built up before it is sent.
///
/// State, because the interface builds one over several calls and commits it
/// with another: CalendarNewEvent starts it, CalendarEventSetTitle and the
/// rest fill it in, CalendarAddEvent sends it. Nothing is carried between
/// those calls except this.
static wowee::game::CalendarEventDraft& calendarDraft() {
    static wowee::game::CalendarEventDraft draft;
    return draft;
}

/// 12340 edits the open event in place (0x00c207ec): the setters compare the
/// value with the event's and copy it, raising the event's +0x501 byte when it
/// differed (0x005f1130 and the rest); CalendarEventHaveSettingsChanged answers
/// that byte (0x005b8a10) and CalendarUpdateEvent sends only with it set,
/// clearing it (0x005f1ef0). A new event starts with it clear (0x005f1060) and
/// so does an event read from the server (0x005f2c00).
///
/// Here the draft stands for the open event: for a new one it is the event;
/// for one the server sent, it is filled from that event, and filled again
/// whenever what the server sent changes (a fresh SMSG_CALENDAR_SEND_EVENT).
struct CalendarEditState {
    bool changed = false;          ///< +0x501
    uint64_t seededFrom = 0;       ///< the sent event the draft was filled from
    std::string seenTitle, seenDescription;
    uint32_t seenTime = 0, seenLockout = 0, seenMax = 0;
    int32_t seenDungeon = -1;
    uint8_t seenType = 0, seenRepeat = 0;
    bool timesEdited = false;      ///< a setter gave the sent event a date or time
};
static CalendarEditState& calendarEdit() {
    static CalendarEditState state;
    return state;
}

/// The fields the setters change: the new event's draft, or an opened event's
/// draft, filled from it when it is new or has been sent again.
static wowee::game::CalendarEventDraft& calendarOpenFields(wowee::game::GameHandler* gh) {
    auto& d = calendarDraft();
    if (!gh || gh->isCalendarDraftOpen()) return d;
    const auto& ev = gh->getCalendarEventDetail();
    if (ev.eventId == 0) return d;
    auto& st = calendarEdit();
    const bool same = st.seededFrom == ev.eventId && st.seenTitle == ev.title &&
                      st.seenDescription == ev.description && st.seenType == ev.type &&
                      st.seenRepeat == ev.repeatOption && st.seenMax == ev.maxInvites &&
                      st.seenDungeon == ev.dungeonId && st.seenTime == ev.eventTimePacked &&
                      st.seenLockout == ev.timeZoneTimePacked;
    if (same) return d;
    d = wowee::game::CalendarEventDraft{};
    d.title = ev.title;
    d.description = ev.description;
    d.type = ev.type;
    d.repeatOption = ev.repeatOption;
    d.maxInvites = ev.maxInvites;
    d.dungeonId = ev.dungeonId;
    d.flags = ev.flags;
    d.eventTime = ev.eventTime;
    d.hasDate = d.hasTime = true;
    d.lockoutTime = ev.timeZoneTime;
    // A part of all ones is unset (0x0076c970): day, month, year; hour, minute.
    const uint32_t lp = ev.timeZoneTimePacked;
    d.hasLockoutDate = ((lp >> 14) & 0x3F) != 0x3F && ((lp >> 20) & 0x0F) != 0x0F && ((lp >> 24) & 0x1F) != 0x1F;
    d.hasLockoutTime = ((lp >> 6) & 0x1F) != 0x1F && (lp & 0x3F) != 0x3F;
    st = CalendarEditState{};
    st.seededFrom = ev.eventId;
    st.seenTitle = ev.title;
    st.seenDescription = ev.description;
    st.seenType = ev.type;
    st.seenRepeat = ev.repeatOption;
    st.seenMax = ev.maxInvites;
    st.seenDungeon = ev.dungeonId;
    st.seenTime = ev.eventTimePacked;
    st.seenLockout = ev.timeZoneTimePacked;
    return d;
}

/// A new event's draft starts clear (0x005f1060).
static void calendarStartNew() {
    calendarDraft() = wowee::game::CalendarEventDraft{};
    calendarEdit() = CalendarEditState{};
}

/// 0x005bb210 / 0x005bb280 / 0x005bb2f0 / 0x005bb380: an event open
/// (0x00c207ec) that the player may change (GameHandler::
/// calendarCanEditOpenEvent).
static bool calendarMayChangeOpenEvent(lua_State* L) {
    auto* gh = getGameHandler(L);
    return gh && gh->calendarCanEditOpenEvent();
}

/// CalendarEventSetLocked and its three siblings: the open event's flag,
/// where the player may (GameHandler::calendarSetOpenEventFlag), and the
/// draft's to match, which is what an edit sends.
static int calendarSetOpenEventFlag(lua_State* L, uint32_t flag, bool on) {
    auto* gh = getGameHandler(L);
    if (gh) {
        auto& d = calendarOpenFields(gh);
        const bool had = (d.flags & flag) != 0;
        if (gh->calendarSetOpenEventFlag(flag, on)) {
            // 0x005f13b0 / 0x005f13e0: +0x501 when the bit changed.
            if (had != on) calendarEdit().changed = true;
            if (on) d.flags |= flag;
            else d.flags &= ~flag;
        }
    }
    return 0;
}

/// A row of a day as the interface names it: which month, which day, which entry.
struct CalendarContextRow { int monthOffset = 0; int day = 0; int index = 0; };

/// The record a right-click menu is about (0x00c20f90, its record 0x00c207e8):
/// kept by what it is - an event by its id, a holiday or a lockout by its day
/// and id (0x005b97d0) - not by where it stood, so a row added or taken away
/// before it does not move the menu onto another record. Nothing selected
/// with neither an event id nor an id.
static wowee::game::CalendarOpenRow& calendarContextSelection() {
    static wowee::game::CalendarOpenRow selection;
    return selection;
}

/// The rows of a day, for a caller that already has the handler and the day.
static std::vector<wowee::game::CalendarDayEntry> calendarRowsFor(
        wowee::game::GameHandler& gh, int monthOffset, int day) {
    if (day < 1) return {};
    const auto viewed = calendarViewedMonth();
    const auto info = wowee::game::calendarMonthAt(viewed.first, viewed.second,
                                                   monthOffset);
    if (day > info.numDays) return {};
    return wowee::game::calendarEntriesForDay(gh.getCalendarData(), info.month,
                                              day, info.year, calendarShowFilter(), calendarView(gh));
}

/// 0x005b9000: where a record kept by what it is stands now among the three
/// months around the viewed one - its own day where it has one - or nothing.
static std::optional<CalendarContextRow> calendarFindRow(wowee::game::GameHandler& gh,
                                                         const wowee::game::CalendarOpenRow& open) {
    if (open.eventId == 0 && open.id == 0) return std::nullopt;
    const auto viewed = calendarViewedMonth();
    for (int offset = -1; offset <= 1; ++offset) {
        const auto info = wowee::game::calendarMonthAt(viewed.first, viewed.second, offset);
        if (open.day != 0 && (info.month != open.month || info.year != open.year)) continue;
        for (int day = 1; day <= info.numDays; ++day) {
            if (open.day != 0 && day != open.day) continue;
            const auto rows = calendarRowsFor(gh, offset, day);
            for (size_t i = 0; i < rows.size(); ++i) {
                if (!wowee::game::calendarIsOpenRow(gh.getCalendarData(), rows[i], open)) continue;
                return CalendarContextRow{offset, day, static_cast<int>(i + 1)};
            }
        }
    }
    return std::nullopt;
}

/// A day's row kept by what it is (0x005b97d0's copy of the record's id,
/// date, +0x90, +0x94 and flags).
static wowee::game::CalendarOpenRow calendarRowIdentity(const wowee::game::CalendarData& data,
                                                        const wowee::game::CalendarDayEntry& row, int year,
                                                        int month, int day) {
    wowee::game::CalendarOpenRow id;
    id.year = year;
    id.month = month;
    id.day = day;
    id.kind = row.kind;
    switch (row.kind) {
    case wowee::game::CalendarEntryKind::Holiday: id.id = data.holidays[row.index].id; break;
    case wowee::game::CalendarEntryKind::RaidLockout:
        id.id = data.lockouts[row.index].mapId;
        id.difficulty = data.lockouts[row.index].difficulty;
        break;
    case wowee::game::CalendarEntryKind::Event: id.eventId = data.events[row.index].eventId; break;
    }
    return id;
}

/// Whether the menu is about a record (0x00c207e8 set): one was selected, and
/// - an event - it is still in the calendar; 0x005c0cf0 and 0x005c0ae0 let
/// the selection go with the event they drop.
static bool calendarContextSelected(wowee::game::GameHandler* gh) {
    const auto& sel = calendarContextSelection();
    if (sel.eventId == 0 && sel.id == 0) return false;
    if (sel.kind != wowee::game::CalendarEntryKind::Event || !gh) return true;
    const auto& events = gh->getCalendarData().events;
    return std::any_of(events.begin(), events.end(),
                       [&](const wowee::game::CalendarEvent& e) { return e.eventId == sel.eventId; });
}

/// The menu's record as a day's row: where it stands now, else - an event out
/// of the three months - the event itself, which the record still is.
static std::optional<wowee::game::CalendarDayEntry> calendarContextEntry(wowee::game::GameHandler& gh) {
    const auto& sel = calendarContextSelection();
    if (const auto at = calendarFindRow(gh, sel)) {
        const auto rows = calendarRowsFor(gh, at->monthOffset, at->day);
        return rows[static_cast<size_t>(at->index) - 1];
    }
    if (sel.kind != wowee::game::CalendarEntryKind::Event) return std::nullopt;
    const auto& events = gh.getCalendarData().events;
    for (size_t i = 0; i < events.size(); ++i) {
        if (events[i].eventId != sel.eventId) continue;
        wowee::game::CalendarDayEntry entry;
        entry.kind = wowee::game::CalendarEntryKind::Event;
        entry.index = i;
        return entry;
    }
    return std::nullopt;
}

/// The row three numbers name, or - with any of them missing - the menu's
/// record. False with neither (the verb's usage error); `out` empty where no
/// row answers.
static bool calendarNamedOrContextEntry(lua_State* L, std::optional<wowee::game::CalendarDayEntry>& out) {
    out.reset();
    auto* gh = getGameHandler(L);
    if (lua_isnumber(L, 1) && lua_isnumber(L, 2) && lua_isnumber(L, 3)) {
        const int offset = static_cast<int>(std::lround(lua_tonumber(L, 1)));
        const int day = static_cast<int>(std::lround(lua_tonumber(L, 2)));
        const int index = static_cast<int>(std::lround(lua_tonumber(L, 3)));
        if (!gh) return true;
        const auto rows = calendarRowsFor(*gh, offset, day);
        if (index >= 1 && static_cast<size_t>(index) <= rows.size()) out = rows[static_cast<size_t>(index) - 1];
        return true;
    }
    if (!calendarContextSelected(gh)) return false;
    if (gh) out = calendarContextEntry(*gh);
    return true;
}

/// Which of the kinds of row this event is, as the string the interface
/// compares against: 0x005b7fd0 of the event's flags (+0x98), as
/// CalendarGetDayEvent (0x005c1070) and CalendarContextEventGetCalendarType
/// (0x005bafc0) ask it. Its type (+0x9c: raid, dungeon, PvP, meeting, other)
/// is not looked at - type 4 is 'other', not an announcement (T440).
static const char* calendarTypeName(const wowee::game::CalendarEvent& ev) {
    return wowee::game::calendarTypeForFlags(ev.flags);
}

/// Answer the invitation on the menu's row, if that row has one.
///
/// The invite id comes from the invite list the calendar arrived with - the
/// server wants both it and the event id, and an event the player was never
/// invited to has no invite to answer. Silent when there is none rather than
/// sending a request the server would refuse.
static int calendarRespondToContextInvite(lua_State* L, uint64_t eventId, uint32_t status) {
    auto* gh = getGameHandler(L);
    if (!gh || eventId == 0) return 0;
    const auto& cal = gh->getCalendarData();
    for (const auto& invite : cal.invites) {
        if (invite.eventId != eventId) continue;
        gh->respondToCalendarInvite(eventId, invite.inviteId, status);
        return 0;
    }
    return 0;
}

/// The event a context verb names: three numbers name a row of a day, else
/// the row the menu is about (0x00c207e8). False with neither - the verb's
/// usage error; true with an event id of 0 where the row is not an event.
static bool calendarNamedOrContextEvent(lua_State* L, uint64_t& eventId) {
    eventId = 0;
    std::optional<wowee::game::CalendarDayEntry> entry;
    if (!calendarNamedOrContextEntry(L, entry)) return false;
    auto* gh = getGameHandler(L);
    if (gh && entry && entry->kind == wowee::game::CalendarEntryKind::Event)
        eventId = gh->getCalendarData().events[entry->index].eventId;
    return true;
}

/// A day's record as the calendar keeps it (0x005b9260): its row, the
/// event behind it where it is one, the event's flags (+0x98) and its
/// invite flags and status (+0x9c, +0xa8).
struct CalendarRecord {
    wowee::game::CalendarDayEntry entry;
    const wowee::game::CalendarEvent* event = nullptr;
    uint32_t flags = 0;
    wowee::game::CalendarInviteState invite;
};

/// The record three numbers name - a row of a day of the viewed month,
/// counted from its offset - or, without them, the one the menu is about
/// (0x00c207e8). False with neither, the caller's usage error; `out` empty
/// where no record answers.
static bool calendarRecordArg(lua_State* L, std::optional<CalendarRecord>& out) {
    out.reset();
    std::optional<wowee::game::CalendarDayEntry> entry;
    if (!calendarNamedOrContextEntry(L, entry)) return false;
    auto* gh = getGameHandler(L);
    if (!gh || !entry) return true;
    CalendarRecord rec;
    rec.entry = *entry;
    const auto& cal = gh->getCalendarData();
    namespace cf = wowee::game::calendar_flag;
    switch (rec.entry.kind) {
        case wowee::game::CalendarEntryKind::Holiday: rec.flags = cf::kHoliday; break;
        case wowee::game::CalendarEntryKind::RaidLockout: rec.flags = cf::kRaidLockout; break;
        case wowee::game::CalendarEntryKind::Event: {
            rec.event = &cal.events[rec.entry.index];
            rec.flags = rec.event->flags;
            const auto now = gh->getGameDate();
            rec.invite = wowee::game::calendarInviteState(cal, *rec.event, gh->getPlayerGuid(), now ? &*now : nullptr);
            if (!rec.invite.kept) return true;
            break;
        }
    }
    out = rec;
    return true;
}

/// 0x005b8080: "CREATOR" for invite flags 4, "MODERATOR" for 2.
static const char* calendarModeratorText(uint32_t inviteFlags) {
    if ((inviteFlags & 4u) != 0) return "CREATOR";
    return (inviteFlags & 2u) != 0 ? "MODERATOR" : "";
}

/// 0x005b80b0's invite type: 2 for a guild event's (flags 0x400) where its
/// invite flags hold 8, else 1.
static int calendarInviteType(const CalendarRecord& rec) {
    return (rec.flags & wowee::game::calendar_flag::kGuildEvent) != 0 && (rec.invite.flags & 8u) != 0 ? 2 : 1;
}

/// CalendarContextInviteAvailable / Decline / Tentative (0x005bab50,
/// 0x005bad00, 0x005bcf30): the RSVP (0x005b9860) - except on a guild event
/// the player signed up to (flags 0x400, invite flags 8), which takes no
/// RSVP: Tentative there is EVENT_SIGNUP with 1 (0x005bc5e0(row, 1)),
/// Available and Decline send nothing.
static int calendarRespondFromContext(lua_State* L, uint32_t status, const char* usage) {
    std::optional<CalendarRecord> rec;
    if (!calendarRecordArg(L, rec)) return luaL_error(L, "%s", usage);
    auto* gh = getGameHandler(L);
    if (!gh || !rec || !rec->event) return 0;
    if (calendarInviteType(*rec) == 2) {
        if (status == 8) gh->calendarContextSignUp(rec->event->eventId, 1);
        return 0;
    }
    return calendarRespondToContextInvite(L, rec->event->eventId, status);
}

/// 0x005b8040: a holiday's (flags 8) day of a run of two or more - its
/// first "START", its last "END", the rest "ONGOING" - else "".
/// A Holidays.dbc row's name, description and texture (0x005b9430,
/// 0x005b9490): through HolidayNames (column 49) and HolidayDescriptions (50),
/// nothing where either is missing.
struct HolidayText { std::string name, description, texture; };
static const HolidayText* holidayText(wowee::game::GameHandler* gh, uint32_t holidayId) {
    static std::unordered_map<uint32_t, HolidayText> texts;
    static bool loaded = false;
    if (!loaded && gh) {
        if (auto* am = gh->services().assetManager; am && am->isInitialized()) {
            loaded = true;
            std::unordered_map<uint32_t, std::string> names, descriptions;
            if (auto d = am->loadDBC("HolidayNames.dbc"); d && d->isLoaded() && d->getFieldCount() >= 2)
                for (uint32_t i = 0; i < d->getRecordCount(); ++i) names[d->getUInt32(i, 0)] = d->getString(i, 1);
            if (auto d = am->loadDBC("HolidayDescriptions.dbc"); d && d->isLoaded() && d->getFieldCount() >= 2)
                for (uint32_t i = 0; i < d->getRecordCount(); ++i)
                    descriptions[d->getUInt32(i, 0)] = d->getString(i, 1);
            if (auto d = am->loadDBC("Holidays.dbc"); d && d->isLoaded() && d->getFieldCount() > 51) {
                for (uint32_t i = 0; i < d->getRecordCount(); ++i) {
                    const auto n = names.find(d->getUInt32(i, 49));
                    const auto ds = descriptions.find(d->getUInt32(i, 50));
                    if (n == names.end() || ds == descriptions.end()) continue;
                    texts[d->getUInt32(i, 0)] = {n->second, ds->second, d->getString(i, 51)};
                }
            }
        }
    }
    const auto it = texts.find(holidayId);
    return it != texts.end() ? &it->second : nullptr;
}

static const char* calendarSequenceType(uint32_t flags, uint32_t index, uint32_t count) {
    if ((flags & wowee::game::calendar_flag::kHoliday) == 0 || count < 2) return "";
    if (index == 0) return "START";
    return index == count - 1 ? "END" : "ONGOING";
}

/// A global string of the interface's, or its key where it has none -
/// what the client's string lookup (0x00819d40) answers.
static void pushGlobalText(lua_State* L, const char* key) {
    lua_getglobal(L, key);
    if (!lua_isstring(L, -1)) {
        lua_pop(L, 1);
        lua_pushstring(L, key);
    }
}

/// CombatLog_Object_IsA(unitFlags, mask) (0x0074d600): 1 when the flags
/// have one of the mask's special bits, or something of it in each of the
/// four categories - nil otherwise, not false.
static int lua_CombatLog_Object_IsA(lua_State* L) {
    const auto flags = static_cast<uint32_t>(std::llround(lua_tonumber(L, 1)));
    const auto mask = static_cast<uint32_t>(std::llround(lua_tonumber(L, 2)));
    if (!wowee::game::combat_log::maskComplete(flags & mask)) return luaReturnNil(L);
    lua_pushnumber(L, 1);
    return 1;
}

/// PlaySound(sound) (0x009858b0): a SoundEntries row on the SFX channel
/// (0x004c8fc0), named by its id (a number, or a string that reads as one) or
/// by its Name (0x004ccaa0). Anything else is the usage error. Returns
/// nothing.
static int lua_PlaySound(lua_State* L) {
    if (!lua_isnumber(L, 1) && !lua_isstring(L, 1)) return luaL_error(L, "Usage: PlaySound(\"sound\")");

    // Silent while the interface is building itself, before anything else -
    // including the log below, so a line here means a sound that was played.
    // See LuaEngine::setUiSoundsSuppressed and AddonManager::loadAllAddons.
    if (LuaEngine::uiSoundsSuppressed()) return 0;

    // Which sound the interface asked for, and who asked.
    //
    // A sound reported as playing loudly on every world entry turned out to be
    // igMainMenuOpen - uEscapeScreenOpen.wav - played seven times inside
    // thirty milliseconds, which stacks into one hit. Seven callers or one
    // caller seven times is the question a byte count cannot answer, and there
    // are seven separate PlaySound("igMainMenuOpen") sites in the interface.
    // The traceback names it in one line.
    if (core::Logger::getInstance().shouldLog(core::LogLevel::INFO)) {
        const char* asked = lua_isstring(L, 1) ? lua_tostring(L, 1) : "<id>";
        // From the C side rather than through debug.traceback: this Lua is
        // sandboxed and has no debug table, so the traceback came back empty
        // and named nothing. lua_getstack walks the same frames without it.
        std::string where;
        lua_Debug ar;
        for (int level = 1; level <= 3 && lua_getstack(L, level, &ar); ++level) {
            if (!lua_getinfo(L, "Sl", &ar)) break;
            if (!where.empty()) where += " <- ";
            where += ar.short_src;
            where += ":" + std::to_string(ar.currentline);
        }
        LOG_INFO("PlaySound: ", asked, " <- ", where);
    }

    auto* svc = getLuaServices(L);
    auto* ac = svc ? svc->audioCoordinator : nullptr;
    if (!ac) return 0;
    auto* sfx = ac->getUiSoundManager();
    if (!sfx) return 0;

    // Accept numeric sound ID or string name
    std::string sound;
    if (lua_isnumber(L, 1)) {
        const auto id = static_cast<int32_t>(lua_tonumber(L, 1));
        // A row that asked for one instance at a time and is still playing is
        // answered with silence by the client, so Refused stops here too - only
        // a row this install cannot play at all falls through to a stand-in.
        if (id > 0 && sfx->playById(static_cast<uint32_t>(id)) != audio::UiSoundManager::UiPlayResult::Unavailable)
            return 0;
        // Without the row: the ids that have a stand-in here.
        switch (id) {
            case 856: case 1115: sfx->playButtonClick(); return 0; // igMainMenuOption
            case 840: sfx->playQuestActivate(); return 0;          // igQuestListOpen
            case 841: sfx->playQuestComplete(); return 0;           // igQuestListComplete
            case 862: sfx->playBagOpen(); return 0;                // igBackPackOpen
            case 863: sfx->playBagClose(); return 0;               // igBackPackClose
            case 867: sfx->playError(); return 0;                  // igPlayerInvite
            case 888: sfx->playLevelUp(); return 0;                // LEVELUP (LevelUp.wav)
            default: return 0;
        }
    } else {
        const char* name = luaL_optstring(L, 1, "");
        // The real sound first. These names are SoundEntries.dbc rows - the
        // interface is naming one, and the row names the files - so looking it
        // up plays what WoW plays rather than the nearest thing this client had
        // already loaded, and it covers all sixty-eight rather than the
        // forty-four below.
        //
        // The table below stays as the fallback: an install without the sound,
        // or without the dbc, still gets something for the names it can be
        // approximated for.
        // As above: the client answers a refused one-at-a-time ask with silence,
        // so only an unresolvable name reaches the hand-mapped fallback.
        if (sfx->playByName(name) != audio::UiSoundManager::UiPlayResult::Unavailable) return 0;

        sound = name;
        for (char& c : sound) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));

        // FrameXML asks for eighty-nine names across the files that load -
        // sixty-eight when this was written - and nine of them were answered,
        // so nearly every panel this branch has handed over opened, closed and
        // was clicked in silence. The sound manager already had most of these
        // under its own names; only the mapping was missing.
        //
        // Mapped where the client has the sound the name asks for, and left
        // alone where it does not. Substituting something that merely exists
        // is worse than silence: a wrong sound is a wrong sound forever, while
        // a missing one is a gap someone can still hear.
        struct Mapping { const char* name; void (audio::UiSoundManager::*play)(); };
        static const Mapping kMappings[] = {
            // A click is a click, and these are all buttons.
            {"IGMAINMENUOPTION",            &audio::UiSoundManager::playButtonClick},
            {"IGMAINMENUOPTIONCHECKBOXON",  &audio::UiSoundManager::playButtonClick},
            {"IGMAINMENUOPTIONCHECKBOXOFF", &audio::UiSoundManager::playButtonClick},
            {"IGPLAYERINVITEACCEPTED",      &audio::UiSoundManager::playButtonClick},
            {"IGCHARACTERINFOTAB",          &audio::UiSoundManager::playButtonClick},
            {"UCHATSCROLLBUTTON",           &audio::UiSoundManager::playButtonClick},
            {"IGCHATSCROLLUP",              &audio::UiSoundManager::playButtonClick},
            {"IGCHATSCROLLDOWN",            &audio::UiSoundManager::playButtonClick},
            {"IGCHATBOTTOM",                &audio::UiSoundManager::playButtonClick},
            {"IGMAINMENUOPEN",              &audio::UiSoundManager::playMenuButtonClick},
            {"IGMAINMENUCLOSE",             &audio::UiSoundManager::playMenuButtonClick},
            {"IGMAINMENUCONTINUE",          &audio::UiSoundManager::playMenuButtonClick},
            {"GSTITLEOPTIONOK",             &audio::UiSoundManager::playButtonClick},
            {"GSTITLEOPTIONEXIT",           &audio::UiSoundManager::playButtonClick},
            // The panels, each of which has its own pair here already.
            {"IGCHARACTERINFOOPEN",         &audio::UiSoundManager::playCharacterSheetOpen},
            {"IGCHARACTERINFOCLOSE",        &audio::UiSoundManager::playCharacterSheetClose},
            {"TALENTSCREENOPEN",            &audio::UiSoundManager::playCharacterSheetOpen},
            {"TALENTSCREENCLOSE",           &audio::UiSoundManager::playCharacterSheetClose},
            // The guild vault, which was not silent: GuildVaultOpen and
            // GuildVaultClose are rows in SoundEntries.dbc, so playByName above
            // has been finding and playing them all along.
            //
            // What was missing is the fallback this table is for. Its two
            // samples were preloaded from a fixed path and had no method to
            // reach them, so an install with the wavs but no SoundEntries.dbc -
            // the case the table exists to cover - had them in memory and no
            // way to ask for them.
            {"GUILDVAULTOPEN",              &audio::UiSoundManager::playGuildBankOpen},
            {"GUILDVAULTCLOSE",             &audio::UiSoundManager::playGuildBankClose},
            {"IGBACKPACKOPEN",              &audio::UiSoundManager::playBagOpen},
            {"IGBACKPACKCLOSE",             &audio::UiSoundManager::playBagClose},
            {"KEYRINGOPEN",                 &audio::UiSoundManager::playBagOpen},
            {"KEYRINGCLOSE",                &audio::UiSoundManager::playBagClose},
            {"IGQUESTLOGOPEN",              &audio::UiSoundManager::playQuestLogOpen},
            {"IGQUESTLOGCLOSE",             &audio::UiSoundManager::playQuestLogClose},
            {"IGQUESTLISTOPEN",             &audio::UiSoundManager::playQuestActivate},
            {"IGQUESTLISTCOMPLETE",         &audio::UiSoundManager::playQuestComplete},
            {"IGQUESTLOGABANDONQUEST",      &audio::UiSoundManager::playQuestFailed},
            {"IGQUESTCANCEL",               &audio::UiSoundManager::playQuestFailed},
            {"WRITEQUEST",                  &audio::UiSoundManager::playQuestUpdate},
            {"IGSPELLBOOKOPEN",             &audio::UiSoundManager::playPickupBook},
            {"IGSPELLBOOKCLOSE",            &audio::UiSoundManager::playPickupBook},
            {"IGABILITYOPEN",               &audio::UiSoundManager::playPickupBook},
            {"IGABILITYCLOSE",              &audio::UiSoundManager::playPickupBook},
            {"IGABILIITYPAGETURN",          &audio::UiSoundManager::playPickupBook},
            {"AUCTIONWINDOWOPEN",           &audio::UiSoundManager::playAuctionHouseOpen},
            {"AUCTIONWINDOWCLOSE",          &audio::UiSoundManager::playAuctionHouseClose},
            // The rest, each with an exact counterpart.
            {"LEVELUPSOUND",                &audio::UiSoundManager::playLevelUp},
            {"MAPPING",                     &audio::UiSoundManager::playMinimapPing},
            {"TELLMESSAGE",                 &audio::UiSoundManager::playWhisperReceived},
            {"IGCHARACTERNPCSELECT",        &audio::UiSoundManager::playTargetSelect},
            {"IGCREATUREAGGROSELECT",       &audio::UiSoundManager::playTargetSelect},
            {"IGCREATURENEUTRALSELECT",     &audio::UiSoundManager::playTargetSelect},
            {"INTERFACESOUND_LOSTTARGETUNIT", &audio::UiSoundManager::playTargetDeselect},
            {"IGBACKPACKCOINSELECT",        &audio::UiSoundManager::playLootCoinSmall},
            {"IGBACKPACKCOINOK",            &audio::UiSoundManager::playLootCoinSmall},
            {"LOOTWINDOWOPENEMPTY",         &audio::UiSoundManager::playError},
            {"LFG_DENIED",                  &audio::UiSoundManager::playError},
            {"LFG_REWARDS",                 &audio::UiSoundManager::playQuestComplete},
        };
        bool mapped = false;
        for (const Mapping& m : kMappings) {
            if (sound == m.name) { (sfx->*m.play)(); mapped = true; break; }
        }
        // Said once per name, because a sound that resolves to nothing is the
        // one gap in this file that leaves no trace at all: the row is missing
        // from the dbc and the name is not in the table above, so the call
        // returns having done nothing and the panel is silent.
        //
        // Silence is the right answer - substituting a sound that merely
        // exists would be wrong forever, where a missing one can still be
        // heard - but it should be possible to find out which name it was
        // without guessing from a quiet button. The interface asks for eighty
        // nine of these across the files that load, and the table below covers
        // the ones the client has an equivalent for.
        if (!mapped) {
            static std::set<std::string> saidAlready;
            if (saidAlready.insert(sound).second) {
                LOG_WARNING("PlaySound: '", name, "' names no row this install "
                            "has and nothing here stands in for it, so it is "
                            "silent");
            }
        }
    }
    return 0;
}

/// PlaySoundFile(file) (0x009859b0): the file once on the SCRIPTSOUND
/// channel (0x004c9110(file, 4)). A second argument is not read. Returns 1.
///
/// One caller in the interface, on the login screen, and a great many in
/// addons: it is how an addon ships a sound of its own.
static int lua_PlaySoundFile(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: PlaySoundFile(\"soundfile\")");
    auto* svc = getLuaServices(L);
    auto* ac = svc ? svc->audioCoordinator : nullptr;
    auto* sfx = ac ? ac->getUiSoundManager() : nullptr;
    const char* path = lua_tostring(L, 1);
    if (sfx && path && *path) sfx->playFile(path);
    lua_pushnumber(L, 1);
    return 1;
}

/// PlayMusic(file) (0x00985950): the file looping on the SCRIPTMUSIC channel
/// (0x004c9110(file, 5)), and the zone music held off until StopMusic.
/// Returns 1.
static int lua_PlayMusic(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: PlayMusic(\"musicfile\")");
    auto* svc = getLuaServices(L);
    auto* ac = svc ? svc->audioCoordinator : nullptr;
    const char* path = lua_tostring(L, 1);
    if (ac && path) ac->playScriptMusic(path);
    lua_pushnumber(L, 1);
    return 1;
}

/// StopMusic() (0x00985a10 -> 0x004c8680): PlayMusic's file falls over half
/// a second and the zone music may start again. Returns nothing.
static int lua_StopMusic(lua_State* L) {
    auto* svc = getLuaServices(L);
    if (auto* ac = svc ? svc->audioCoordinator : nullptr) ac->stopScriptMusic();
    return 0;
}

/// GetPlayerMapPosition(unit) → where that unit is on the map now showing,
/// as a fraction across it.
///
/// Two faults, both silent. It answered raw world coordinates, and
/// worldmapframe.lua multiplies what it gets by WorldMapDetailFrame's width -
/// so the player arrow was placed some thousands of pixels off the parchment
/// rather than on it. And it ignored the unit it was asked about, so the four
/// party markers and the forty raid ones all described the player.
///
/// Zero and zero is the answer for "not on this map": every caller tests
/// `if ( x == 0 and y == 0 )` and hides its marker, which is what should happen
/// for someone in another zone.
static int lua_GetPlayerMapPosition(lua_State* L) {
    // 0x00545880: a unit or the usage line.
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetPlayerMapPosition(\"player\")");
    auto* gh = getGameHandler(L);
    auto* svc = getLuaServices(L);
    const char* uid = lua_tostring(L, 1);
    if (!gh || !svc || !svc->mapUVForWorldPos || !uid) {
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 0);
        return 2;
    }
    float wx = 0.0f, wy = 0.0f, wz = 0.0f;
    std::string unit(uid);
    toLowerInPlace(unit);
    if (unit == "player") {
        const auto& mi = gh->getMovementInfo();
        wx = mi.x; wy = mi.y; wz = mi.z;
    } else if (const uint64_t guid = resolveUnitGuid(gh, unit)) {
        // Through the entity when it is in range, and the group list when it is
        // not - a raid member across the zone is exactly who this is asked
        // about, and they have no entity here.
        if (auto e = gh->getEntityManager().getEntity(guid)) {
            wx = e->getX(); wy = e->getY(); wz = e->getZ();
        } else if (const auto* m = findPartyMember(gh, guid)) {
            // The group list carries a coarse position - SMSG_PARTY_MEMBER_STATS
            // truncates it to a pair of int16 yards - which is ample for a dot
            // on a zone map and is the only position there is for someone out
            // of range.
            wx = static_cast<float>(m->posX);
            wy = static_cast<float>(m->posY);
        }
    }
    float u = 0.0f, v = 0.0f;
    if ((wx == 0.0f && wy == 0.0f) || !svc->mapUVForWorldPos(wx, wy, wz, u, v)) {
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 0);
        return 2;
    }
    lua_pushnumber(L, u);
    lua_pushnumber(L, v);
    return 2;
}

// GetPlayerFacing() → radians (0 = north, increasing counter-clockwise)
static int lua_GetPlayerFacing(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (gh) {
        // The movement info holds the canonical yaw; Lua is given the
        // server orientation, as the original client gives it.
        lua_pushnumber(L, core::coords::canonicalToPlayerFacing(
                              gh->getMovementInfo().orientation));
    } else {
        lua_pushnumber(L, 0);
    }
    return 1;
}

// GetCVar(name) → value string (stub for most, real for a few)
/// CVars the player or the interface has actually set, which win over the
/// defaults below.
///
/// SetCVar was a no-op, so every option the interface changed reverted the
/// instant it was read back: ticking a box in the interface options did
/// nothing, and any code that writes a CVar and then reads it to confirm - of
/// which FrameXML has a fair amount - saw its own write disappear.
static std::unordered_map<std::string, std::string>& cvarStore() {
    static std::unordered_map<std::string, std::string> store;
    return store;
}

/// The file as storedCVarValue last read it, for the CVars the store does not
/// hold: one never set is not in it, and asking for one read the whole file
/// every time - twice a frame for the nameplates alone, ~0.9 ms on Windows.
/// Dropped whenever this process loads or writes the file.
struct CVarFileSnapshot {
    std::unordered_map<std::string, std::string> values;
    bool valid = false;
};
static CVarFileSnapshot& cvarFileSnapshot() {
    static CVarFileSnapshot snapshot;
    return snapshot;
}

/// What each CVar held when this session read its file, kept apart from the
/// store because the store moves and this does not.
///
/// It is the client's "startup value": the string its cvar object holds at
/// +0x4c, which `cvar_reset` (0x00767840) puts back and `cvarlist` (0x00767220)
/// prints in parentheses. The client takes it from Config.wtf as each CVar is
/// registered and never refreshes it, so resetting the same CVar twice lands on
/// the same value however many times it was changed in between - and a name that
/// Config.wtf did not mention has no startup value at all, which is why the
/// reset falls back to the registered default rather than to nothing.
static std::unordered_map<std::string, std::string>& cvarStartupValues() {
    static std::unordered_map<std::string, std::string> values;
    return values;
}

/// Where the CVars live between runs.
///
/// Its own file rather than settings.cfg, which this client's own panel writes
/// whole from its own fields: a CVar written into that file would be dropped
/// the next time that panel saved.
static std::string cvarStorePath() {
    return core::getConfigRoot() + "/cvars.cfg";
}

/// Read the stored CVars back. Called once, before the interface loads,
/// because a panel reads its checkbox out of the CVar as it is built and
/// anything arriving later leaves the box disagreeing with the setting.
///
/// Storing them in memory alone made every interface option last exactly one
/// session. That is not a small thing: the equipment manager is off until its
/// box is ticked, the box writes equipmentManager, and the paperdoll reads that
/// on VARIABLES_LOADED - so it came back off on every login, and so did every
/// other option the player had set.
/// Whether loadStoredCVars has run in this process. A write before it - the
/// login screen's graphics sheet, a preset chosen before the interface is up -
/// would otherwise save a store holding only that one value over the file.
static bool& cvarStoreLoaded() {
    static bool loaded = false;
    return loaded;
}

/// The original client's WTF folder, read and never written: under
/// WOWEE_CLIENT_ROOT where that names the client's folder, else in the game
/// folder (the working directory), as the client finds it beside itself.
/// Matched without regard to case, as an install copied off Windows has it.
static std::filesystem::path clientWtfFolder() {
    namespace fs = std::filesystem;
    const auto child = [](const fs::path& base, const std::string& name) -> fs::path {
        std::error_code ec;
        if (fs::is_directory(base / name, ec)) return base / name;
        std::string wanted = name;
        toLowerInPlace(wanted);
        for (const auto& entry : fs::directory_iterator(base, ec)) {
            std::string have = entry.path().filename().string();
            toLowerInPlace(have);
            if (have == wanted && entry.is_directory(ec)) return entry.path();
        }
        return {};
    };
    const char* root = std::getenv("WOWEE_CLIENT_ROOT");
    std::error_code ec;
    const fs::path base = (root && *root) ? fs::path(root) : fs::current_path(ec);
    return base.empty() ? fs::path() : child(base, "WTF");
}

/// One console file of the client's: its SET lines into the store (the other
/// commands such a file can hold have nothing to set here). The client runs
/// each line as a console command (0x00766530); `SET name "value"` is what
/// Config.wtf and a RunOnce file are made of, the quotes optional.
static size_t readClientConsoleFile(const std::filesystem::path& file) {
    std::ifstream in(file);
    if (!in.is_open()) return 0;
    size_t set = 0;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::istringstream words(line);
        std::string verb, name;
        if (!(words >> verb >> name)) continue;
        toLowerInPlace(verb);
        if (verb != "set") continue;
        std::string value;
        std::getline(words, value);
        const size_t first = value.find_first_not_of(" \t");
        value = first == std::string::npos ? std::string() : value.substr(first);
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') value = value.substr(1, value.size() - 2);
        toLowerInPlace(name);
        cvarStore()[name] = value;
        cvarStartupValues()[name] = value;
        ++set;
    }
    return set;
}

static void loadStoredCVars() {
    cvarStoreLoaded() = true;
    cvarFileSnapshot().valid = false;
    // The original's own CVars first: WTF\Config.wtf, as the client reads it
    // at start (0x004067f0 -> 0x00768340). Read only - this client writes its
    // CVars to its own file, never into the WTF folder - so what the player set
    // here since, in cvars.cfg below, is laid over it.
    const std::filesystem::path wtf = clientWtfFolder();
    if (!wtf.empty()) {
        if (const size_t n = readClientConsoleFile(wtf / "Config.wtf"); n > 0)
            LOG_INFO("CVars: ", n, " from ", (wtf / "Config.wtf").string());
    }
    std::ifstream in(cvarStorePath());
    std::string line;
    size_t loaded = 0;
    while (in.is_open() && std::getline(in, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        std::string key = line.substr(0, eq);
        toLowerInPlace(key);
        cvarStore()[key] = line.substr(eq + 1);
        // The same string twice, for two questions that are not the same: what
        // the CVar is now, and what it was when the session started.
        cvarStartupValues()[key] = line.substr(eq + 1);
        ++loaded;
    }
    // Mouse Look Speed was stored in this client's own units until now: the
    // number written was the degrees-per-movement the camera was handed, so a
    // config from before the two were separated says 0.2 where the CVar means
    // 180. Read back as it stands it multiplies by 0.00125 again and the view
    // stops turning, so anything under the shipped slider's own minimum of 90
    // can only be the old scale and is converted - which keeps the rate that
    // config had rather than replacing it with this build's default. Not saved
    // from here: the conversion is the same every time it runs over that line,
    // and the next CVar change writes the store anyway.
    if (auto it = cvarStore().find("camerayawmovespeed"); it != cvarStore().end()) {
        const float stored = std::atof(it->second.c_str());
        if (stored > 0.0f && stored < 90.0f) {
            const std::string moved = ui::settingNumberText(stored / 0.00125);
            it->second = moved;
            cvarStartupValues()["camerayawmovespeed"] = moved;
        }
    }
    // mouseSpeed held the camera's mouse-look sensitivity until it became the
    // pointer's speed (core/pointer_speed): the store has the camera's number
    // under it, 0.225 by default. Under the shipped slider's own minimum of
    // 0.5 it can only be that, and as a pointer speed it would slow the cursor
    // to a crawl, so it is dropped and the desktop's own speed is the value.
    if (auto it = cvarStore().find("mousespeed"); it != cvarStore().end()) {
        const float stored = static_cast<float>(std::atof(it->second.c_str()));
        if (stored < 0.5f) {
            cvarStore().erase(it);
            cvarStartupValues().erase("mousespeed");
        }
    }
    // The minimap's levels under the client's names, from the names WoWee
    // kept them under before T348 (V469; see adoptLegacyLevels).
    rendering::minimap_zoom::adoptLegacyLevels(cvarStore(), [](const char* name, const std::string& value) {
        cvarStartupValues()[name] = value;
    });
    LOG_INFO("CVars: loaded ", loaded, " from ", cvarStorePath());
    // Then WTF\RunOnce*.wtf, each file in name order, over everything else
    // (0x00406740: the files sorted by 0x00403300, each run by 0x00766530).
    if (!wtf.empty()) {
        std::vector<std::filesystem::path> runOnce;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(wtf, ec)) {
            std::string name = entry.path().filename().string();
            toLowerInPlace(name);
            if (name.rfind("runonce", 0) == 0 && name.size() >= 4 &&
                name.compare(name.size() - 4, 4, ".wtf") == 0) {
                runOnce.push_back(entry.path());
            }
        }
        std::sort(runOnce.begin(), runOnce.end(), [](const auto& a, const auto& b) {
            return a.filename().string() < b.filename().string();
        });
        for (const auto& file : runOnce) {
            if (const size_t n = readClientConsoleFile(file); n > 0)
                LOG_INFO("CVars: ", n, " from ", file.string());
        }
    }
}

/// Write them back. Called on every change rather than at shutdown: the file is
/// a few hundred bytes, and a setting that survives only a clean exit is not
/// one a player can rely on.
/// The character whose CVars these are: its file, and what it has.
static std::string& characterConfigPath() { static std::string path; return path; }
static std::string& characterConfigWritten() { static std::string text; return text; }

static void writeCharacterConfig() {
    if (characterConfigPath().empty()) return;
    std::string text = accountConfigText(true);
    if (text == characterConfigWritten()) return;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(characterConfigPath()).parent_path(), ec);
    std::ofstream out(characterConfigPath(), std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        LOG_WARNING("Could not save the character's CVars to ", characterConfigPath());
        return;
    }
    out << text;
    characterConfigWritten() = std::move(text);
}

static void saveStoredCVars() {
    writeCharacterConfig();
    const std::string path = cvarStorePath();
    std::error_code ec;
    std::filesystem::create_directories(
        std::filesystem::path(path).parent_path(), ec);
    std::ofstream out(path);
    if (!out.is_open()) {
        LOG_WARNING("Could not save CVars to ", path);
        return;
    }
    // Sorted, so a diff of the file reads as a change of settings rather than
    // as the hash order moving underneath it.
    std::vector<const std::pair<const std::string, std::string>*> rows;
    rows.reserve(cvarStore().size());
    for (const auto& kv : cvarStore()) rows.push_back(&kv);
    std::sort(rows.begin(), rows.end(),
              [](const auto* a, const auto* b) { return a->first < b->first; });
    for (const auto* kv : rows) {
        // A value with a newline in it would come back as two broken lines.
        if (kv->second.find('\n') != std::string::npos) continue;
        out << kv->first << '=' << kv->second << '\n';
    }
    cvarFileSnapshot().valid = false;
}

/// A tutorial id from Lua, counted from 1 as the frames count it, as the
/// client's own count from 0 - or -1 for one past the sixty (the Lua
/// functions check `id - 1 < 0x3c`).
static int tutorialArg(lua_State* L) {
    const int id = static_cast<int>(luaL_optnumber(L, 1, 0)) - 1;
    return (id >= 0 && id < static_cast<int>(game::TutorialState::kCount)) ? id : -1;
}

/// A sound CVar's value, or the stock client's default for it.
///
/// The defaults matter as much as the store does. Sound_MasterVolumeUp reads
/// the CVar, runs it through tonumber and adds a step - with nothing stored and
/// no default it reads nil, the `if (volume)` guard below it fails, and the
/// volume keys do nothing at all rather than anything visible.
static float soundCVar(const char* key, float fallback) {
    if (auto it = cvarStore().find(key); it != cvarStore().end()) {
        try {
            return std::stof(it->second);
        } catch (const std::exception&) {
            return fallback;
        }
    }
    return fallback;
}

/// Push the sound CVars at the audio system, which is what makes them settings
/// rather than a record of what was clicked.
///
/// Every channel is recomputed from the store rather than from the one CVar
/// that changed, so enable and volume compose and the order they arrive in does
/// not matter - Sound_ToggleSound writes EnableSFX and EnableAmbience one after
/// the other, and the interface's options panel writes a volume and an enable
/// together on apply.
///
/// This client splits sound finer than the interface does: it has separate
/// volumes for combat, spells, movement, footsteps and the rest, where FrameXML
/// has one "sound effects". Turning SFX off and on again therefore levels those
/// channels rather than restoring them. That is the retail behaviour - there is
/// no finer control there to restore - and the client's own settings panel
/// re-applies its sliders whenever it is used, so neither owner is stuck with
/// the other's answer.
static void applySoundCVars(lua_State* L) {
    auto* svc = getLuaServices(L);
    auto* ac = svc ? svc->audioCoordinator : nullptr;
    if (!ac) return;

    // The sliders first, then the switches on top. Each switch is applied by
    // zeroing a channel and zeroing has no inverse, so without this the "on"
    // case wrote nothing at all: turning sound effects off and on again left
    // all nine effect channels silent until the client's own settings window
    // was touched. Recomputing from the store is what the note above says this
    // does, and now does.
    if (svc->reapplyAudioVolumes) svc->reapplyAudioVolumes();

    // Master, music and ambience are the client's own settings now, reached
    // through SetCVar above - this function must not write them too, or the two
    // fight and the last writer wins.
    //
    // What is left here are the three enable switches, which the client's panel
    // has no equivalent for. They multiply whatever the settings applied.
    // Music off is the MUSIC category muted and the music stopped, the slots
    // picking nothing until it is on again (0x004d1590, 0x004c88b0).
    // How many sounds are heard at once (0x0087c710 sets FMOD up with
    // Sound_NumChannels real voices); the rest play on silent.
    audio::AudioEngine::instance().setMaxRealVoices(
        static_cast<int>(soundCVar("sound_numchannels", static_cast<float>(audio::voice_priority::kDefaultRealVoices))));
    const bool musicOn = soundCVar("sound_enablemusic", 1.0f) != 0.0f;
    if (!musicOn) {
        if (auto* music = ac->getMusicManager()) music->setVolume(0);
    }
    ac->setMusicEnabled(musicOn);
    ac->setZoneMusicNoDelay(soundCVar("sound_zonemusicnodelay", 0.0f) != 0.0f);

    const bool ambOn = soundCVar("sound_enableambience", 1.0f) != 0.0f;
    if (!ambOn) {
        if (auto* ambient = ac->getAmbientSoundManager()) ambient->setVolumeScale(0.0f);
    }

    // The character's own voice lines for a refused action - "I can't do that
    // yet", "Not enough rage". PlayerVoiceManager has carried an enabled_ flag
    // all along and playError honours it; nothing ever set it, so the switch in
    // the Sound panel was a checkbox that moved and changed nothing.
    //
    // Not folded into the sfx switch below: this is the one people actually
    // reach for, and turning it off should leave every other effect alone.
    if (auto* voice = ac->getPlayerVoiceManager()) {
        voice->setEnabled(soundCVar("sound_enableerrorspeech", 1.0f) != 0.0f);
    }

    // The volume itself is a client setting now, reached through SetCVar, and
    // applied by applyAudioVolumes as one scale over the effect volumes
    // this client keeps separately. Only the switch is left here, and it zeroes
    // them on top of whatever that applied.
    // The world's reverb (0x004d0bc0, Sound_EnableReverb, off by default).
    audio::AudioEngine::instance().setReverbEnabled(soundCVar("sound_enablereverb", 0.0f) != 0.0f);
    const bool sfxOn = soundCVar("sound_enablesfx", 1.0f) != 0.0f;
    if (!sfxOn) {
        if (auto* m = ac->getUiSoundManager())        m->setVolumeScale(0.0f);
        if (auto* m = ac->getCombatSoundManager())    m->setVolumeScale(0.0f);
        if (auto* m = ac->getFootstepManager())       m->setVolumeScale(0.0f);
        if (auto* m = ac->getNpcVoiceManager())       m->setVolumeScale(0.0f);
        if (auto* m = ac->getPlayerVoiceManager())    m->setVolumeScale(0.0f);
        // The Effects channel: a doodad's fire or a spell's sound, which
        // went on through the switch (0x004c6a40 refuses every SFX play).
        audio::AudioEngine::instance().setEffectsVolume(0.0f);
    }
}


/// The value a CVar has when nobody has set it.
///
/// Split out so GetCVarDefault can answer it. That was aliased straight to
/// GetCVar, which answers the *current* value - and every options panel
/// captures control.defaultValue from it as the panel loads, so the Defaults
/// button restored each control to whatever it had been when the panel was
/// opened. Nothing looked broken: the button worked, it just always agreed
/// with wherever the controls already were.

/// The eight camera views' cvars (registered by 0x005fd910):
/// "camera" + Distance, Pitch or Yaw + the view's suffix, and the defaults
/// the client registers them with (0x00ad1ba8); pitch and yaw in degrees.
constexpr const char* kCameraViewSuffix[8] = {"", "A", "B", "C", "D", "E", "Com", "Barber Shop"};
constexpr const char* kCameraViewPart[3] = {"Distance", "Pitch", "Yaw"};
constexpr const char* kCameraViewDefault[8][3] = {
    {"0.0", "0.0", "0.0"},   {"0.0", "0.0", "0.0"},    {"5.55", "10.0", "0.0"},
    {"5.55", "20.0", "0.0"}, {"13.88", "30.0", "0.0"}, {"13.88", "10.0", "0.0"},
    {"0.0", "0.0", "0.0"},   {"5.0", "10.0", "0.0"},
};

static std::string cameraViewCVar(int view, int part) {
    return std::string("camera") + kCameraViewPart[part] + kCameraViewSuffix[view];
}

/// A camera view cvar's registered default, or null for any other name.
static const char* cameraViewCVarDefault(const std::string& lowerName) {
    for (int view = 0; view < 8; ++view) {
        for (int part = 0; part < 3; ++part) {
            std::string name = cameraViewCVar(view, part);
            toLowerInPlace(name);
            if (name == lowerName) return kCameraViewDefault[view][part];
        }
    }
    return nullptr;
}

/// The CVars RegisterCVar made, by lower-case name, with the default each was
/// registered with ("0" when none was given, 0x0050fea0).
static std::unordered_map<std::string, std::string>& scriptRegisteredCVars() {
    static std::unordered_map<std::string, std::string> registered;
    return registered;
}

/// Client CVars RegisterCVar was called on again. Registering an existing CVar
/// rewrites its storage bits with the ones given (0x00767fc0 keeps all but
/// 0x30 and ors the new ones in), and RegisterCVar gives none - so such a CVar
/// is no longer kept on the server.
static std::unordered_set<std::string>& reregisteredClientCVars() {
    static std::unordered_set<std::string> names;
    return names;
}

static int lua_GetLocale(lua_State* L);

/// `stated`, when given, comes back false for a name this chain does not name.
/// The "0" at the end of it is a stand-in for an unanswered CVar rather than a
/// value the client registered the CVar with, and the CVar listing has to tell
/// the two apart: it prints `(default "0")` only where the client actually holds
/// a default string on the object (+0x40 null means print nothing).
static void pushCvarDefault(lua_State* L, const std::string& n,
                            bool* stated = nullptr) {
    if (stated) *stated = true;
    // A CVar an addon registered has the default it was registered with.
    if (auto it = scriptRegisteredCVars().find(n); it != scriptRegisteredCVars().end()) {
        lua_pushstring(L, it->second.c_str());
        return;
    }
    // The camera's views, and which one it is on and how it moves to another
    // (0x005fd910: cameraView "2", cameraViewBlendStyle "1").
    if (const char* view = cameraViewCVarDefault(n)) { lua_pushstring(L, view); return; }
    if (n == "cameraview") { lua_pushstring(L, "2"); return; }
    if (n == "cameraviewblendstyle") { lua_pushstring(L, "1"); return; }
    // The frame caps as the client registers them (maxFPS "200", maxFPSBk
    // "30") - the defaults the frame loop reads them with.
    if (n == "maxfps") { lua_pushstring(L, "200"); return; }
    if (n == "maxfpsbk") { lua_pushstring(L, "30"); return; }
    // And the others the client reads where it uses them: no core mask, the
    // footprints on (00780000.c:10440 registers "1"), and a pet's and an
    // emote's sounds on - which the sound_enable rule below answers too, said
    // here by name so the two sides can be checked against each other.
    if (n == "processaffinitymask") { lua_pushstring(L, "0"); return; }
    if (n == "showfootprints") { lua_pushstring(L, "1"); return; }
    if (n == "sound_enableemotesounds" || n == "sound_enablepetsounds") { lua_pushstring(L, "1"); return; }
    // Return sensible defaults for commonly queried CVars
    // The sound ones read back as on and at full, which is what this client
    // starts as. Volume up/down step from whatever is read here, so answering
    // nothing leaves those keys inert rather than merely at a default.
    // Off, as the real client has it: alt-tabbing away silences the game.
    // Ahead of the sound_enable prefix below, which would otherwise answer it
    // "1" - that rule swallows every name it starts with, so a default of any
    // other value has to be stated before it rather than after.
    if (n == "sound_enablesoundwhengameisinbg") lua_pushstring(L, "0");
    // Five more the client registers off (0x004d0000): backend modes this
    // client has no equivalent of, answered as the original has them.
    else if (n == "sound_enablehardware" || n == "sound_enablemixmode2" ||
             n == "sound_enablemode2" || n == "sound_enablereverb" ||
             n == "sound_enablesoftwarehrtf") {
        lua_pushstring(L, "0");
    }
    else if (n.rfind("sound_enable", 0) == 0) lua_pushstring(L, "1");
    // Master at full, but the client registers its other three scales at
    // different levels (0x004d0000): music 0.4 and ambience 0.6 against master
    // and effects at 1.0. Answering full for all of them put the Sound panel's
    // Music and Ambience sliders at their top on a fresh profile and made the
    // zone's music as loud as the effects over it, which is what the original
    // does not do. The settings behind those two rows are the same numbers as
    // percentages; see the Sound page of the schema.
    //
    // Each in the words it is registered with: GetCVarDefault (0x00510150)
    // answers the CVar's default string (+0x40) as given, so "1.0", not "1".
    else if (n == "sound_mastervolume") lua_pushstring(L, "1.0");
    else if (n == "sound_musicvolume") lua_pushstring(L, "0.4");
    else if (n == "sound_ambiencevolume") lua_pushstring(L, "0.6");
    // Both at their maximum, because this client has no lower setting to be
    // at. miniaudio mixes every voice it is given at the device's own rate:
    // there is no channel cap to raise and no quality tier to pick. Falling
    // through to the "0" at the end of this chain parked both sliders at the
    // far left of the Sound panel - 32 channels and Low quality - which read
    // as a client running at its worst and was not a setting at all.
    //
    // On by default (0x004d1600 registers it "1"): a spell effect's model
    // sound on the active player plays at the listener (M2EventSounds).
    else if (n == "sound_listeneratcharacter") lua_pushstring(L, "1");
    // On (0x00747860 registers it "1"): every unit's footfalls play
    // (0x00747240).
    else if (n == "footstepsounds") lua_pushstring(L, "1");
    // On (0x0051d9b0 registers it "1"): a tutorial not yet triggered pops
    // out rather than being flagged unseen (0x00530840).
    else if (n == "showtutorials") lua_pushstring(L, "1");
    else if (n == "checkaddonversion") lua_pushstring(L, "1");
    // Nothing filled yet (registered "0"): a bit per totem bar element the
    // client has already filled with its first spell (0x005ab9d0).
    else if (n == "autofilledmulticastslots") lua_pushstring(L, "0");
    // The AFK report system on (00510000.c:11514 registers "1"); the realm's
    // REPORT_PVP_AFK_RESULT 5/6 switch it (0x006e2e90 case 0x3e5).
    else if (n == "enablepvpnotifyafk") lua_pushstring(L, "1");
    // The client registers both (0x007f3a10, 0x0078e400): violenceLevel at
    // its locale's limit, 2 here, which shows a spell's first SpellVisual
    // (0x007fa290); spellEffectLevel ("Spell Detail") at 9, which drops all
    // of a kit's falling models (0x007fb5b0).
    else if (n == "violencelevel") lua_pushstring(L, "2");
    else if (n == "spelleffectlevel") lua_pushstring(L, "9");
    // On (0x0051d9b0): UnitPower and the cast read the predicted power.
    else if (n == "predictedpower") lua_pushstring(L, "1");
    // On (0x00510000 "1"): UnitHealth reads the predicted health (0x0071c2c0).
    else if (n == "predictedhealth") lua_pushstring(L, "1");
    // 0x004d0000's registration: "32" (0x009e21dc), the real voices the
    // sound engine is set up with (audio/voice_priority.hpp).
    else if (n == "sound_numchannels") lua_pushstring(L, "32");
    // As registered ("1"); this client mixes every voice it is given, so which
    // quality tier the original would have asked its backend for changes
    // nothing here - it is answered because cvarlist prints it.
    else if (n == "sound_outputquality") lua_pushstring(L, "1");
    // As registered (0x00520000 "1.0").
    else if (n == "uiscale") lua_pushstring(L, "1.0");
    // The tracking menu's own entry, by name; none (0x0057e070).
    else if (n == "minimaptrackedinfo") lua_pushstring(L, "");
    // The tracked achievements, none (0x005b1fa0 writes the list at logout).
    else if (n == "trackedachievements") lua_pushstring(L, "");
    // Off, as registered (0x00520000 "0", setter FUN_005237e0): the scale the
    // interface uses is the one its own code picks for the resolution, and the
    // "Use UI Scale" checkbox is what makes uiscale override that.
    else if (n == "useuiscale") lua_pushstring(L, "0");
    else if (n == "screenwidth" || n == "gxresolution") {
        auto* svc = getLuaServices(L);
        auto* win = svc ? svc->window : nullptr;
        lua_pushstring(L, std::to_string(win ? win->getWidth() : 1920).c_str());
    } else if (n == "screenheight" || n == "gxfullscreenresolution") {
        auto* svc = getLuaServices(L);
        auto* win = svc ? svc->window : nullptr;
        lua_pushstring(L, std::to_string(win ? win->getHeight() : 1080).c_str());
    // Both nameplate switches start off (0x00511xxx); V and Shift-V turn them
    // on.
    } else if (n == "nameplateshowfriends") lua_pushstring(L, "0");
    else if (n == "nameplateshowenemies") lua_pushstring(L, "0");
    else if (n == "sound_enablesfx") lua_pushstring(L, "1");
    else if (n == "sound_enableerrorspeech") lua_pushstring(L, "1");
    // On with two processors or more (0x004d1600 registers it by 0x0086b240).
    else if (n == "sound_enabledspeffects") lua_pushstring(L, "1");
    // One, not zero: the slider is a multiple of the original client's limit
    // and zero is not a position on it. Answering zero pinned it at minimum.
    // Registered "1.0" (0x005f0000), and answered in those words.
    else if (n == "cameradistancemaxfactor") lua_pushstring(L, "1.0");
    // The zoom limit's other half, as registered and as the camera reads it.
    else if (n == "cameradistancemax") lua_pushstring(L, "15.0");
    else if (n == "weatherdensity") lua_pushstring(L, "2");
    // Both registered "1.0" (0x00780000).
    else if (n == "particledensity") lua_pushstring(L, "1.0");
    else if (n == "environmentdetail") lua_pushstring(L, "1.0");
    // The top of the slider: this client has always drawn at 16x, so anything
    // less would be a quality setting the player never asked for.
    else if (n == "texturefilteringmode") lua_pushstring(L, "5");
    // As registered (0x00767fc0, "70.0"): 70 yards of clutter.
    else if (n == "groundeffectdist") lua_pushstring(L, "70.0");
    // Registered as level 0 (0x00767fc0), but unset this renderer builds its
    // shadow map at level 2 (Renderer::initialize, 2048 a side) - the answer
    // is what is drawn, which the Shadows page's row shows too.
    else if (n == "extshadowquality") lua_pushstring(L, "2");
    // As registered (client_cvar_registry), the low end of the shipped
    // slider's 8..9.
    else if (n == "componenttexturelevel") lua_pushstring(L, "8");
    // The horizon past the far clip at four times it, as registered and as
    // the renderer reads it.
    else if (n == "horizonfarclipscale") lua_pushstring(L, "4.0");
    // The desktop's own pointer speed over ten, as the client registers it
    // (0x00869630 into "%1.1f"): left alone, mouseSpeed changes nothing.
    else if (n == "mousespeed") lua_pushstring(L, core::pointer_speed::desktopDefault());
    // As registered (0x00767fc0) and read by the screenshot (0x004a8570).
    else if (n == "screenshotformat") lua_pushstring(L, "jpeg");
    else if (n == "screenshotquality") lua_pushstring(L, "3");
    // Clicking open ground clears the target, which is the real client's
    // behaviour and this one's. Without saying so it fell to the generic zero,
    // and zero here means sticky targeting - so the checkbox would have shown
    // itself ticked while the client went on clearing, the panel and the game
    // disagreeing about the same switch.
    else if (n == "deselectonclick") lua_pushstring(L, "1");
    // Registered by the locale (0x0051xxxx registration block): auto-move to
    // the interact target on only in koKR; 12-hour time in enUS, koKR and esMX,
    // 24-hour time everywhere else.
    else if (n == "autointeract" || n == "timemgrusemilitarytime") {
        lua_GetLocale(L);
        const std::string locale = lua_tostring(L, -1) ? lua_tostring(L, -1) : "enUS";
        lua_pop(L, 1);
        bool on;
        if (n == "autointeract") on = locale == "koKR";
        else on = !(locale == "enUS" || locale == "koKR" || locale == "esMX");
        lua_pushstring(L, on ? "1" : "0");
    }
    // Off, as registered (0x0051dd63 pushes the string "0" for it): FrameXML's
    // error handler - _ERRORMESSAGE, basiccontrols.xml - puts a script error in
    // BasicScriptErrors only while this says so, and the interface's Advanced
    // panel is what turns it on. Named here because the handler is now reached
    // for every script error, and this one switch says whether it shows one.
    else if (n == "scripterrors") lua_pushstring(L, "0");
    // "Unit shadow LOD": 1, the blob shadows under the units, as the client
    // registers it (0x007e4a40); 0 turns them off.
    else if (n == "shadowlod") lua_pushstring(L, "1");
    // On, which is what this client has always done and what the real one
    // defaults to. Unset it fell to zero, so the checkbox would have shown the
    // numbers switched off while they were drawn.
    else if (n == "enablecombattext") lua_pushstring(L, "1");
    // Damage and healing on, which is what this client drew before either was
    // read; unset they fell to zero, which would have shown the boxes unticked
    // while the numbers were on screen. Dodges, parries and misses are the one
    // of the three the client registers off (0x00510000), so a fresh profile
    // does not say why a swing missed until the player asks it to.
    else if (n == "fctdamage" || n == "fcthealing") lua_pushstring(L, "1");
    else if (n == "fctdodgeparrymiss") lua_pushstring(L, "0");
    // Names over players on both sides are on; over creatures and critters
    // off (0x007e6150).
    else if (n == "unitnameenemyplayername" || n == "unitnamefriendlyplayername")
        lua_pushstring(L, "1");
    else if (n == "unitnamenpc" || n == "unitnamenoncombatcreaturename")
        lua_pushstring(L, "0");
    // Locked, as the client registers it (0x00510000 "1"). Interface Options
    // declares 0 for the same name in its uvarInfo table, but that table never
    // writes the CVar on load - InterfaceOptionsFrame_LoadUVars only calls
    // SetCVar when the player has already changed the global - so the engine's
    // registration is what a fresh account runs on, and a player who wants the
    // bars free unlocks them.
    else if (n == "lockactionbars") lua_pushstring(L, "1");
    // Off, as registered. The level is this client's own line to draw and it
    // has always drawn it; the row stays in the schema, and the original's
    // fresh profile has the checkbox unticked.
    else if (n == "showitemlevel") lua_pushstring(L, "0");
    // Off: trades arrive as they always have unless the player says otherwise.
    else if (n == "blocktrades") lua_pushstring(L, "0");
    // On, which is what the aura icons have always drawn.
    else if (n == "buffdurations") lua_pushstring(L, "1");
    // Off, which is the behaviour there has been: changing target leaves the
    // swing running and it follows to whoever is selected next.
    else if (n == "stopautoattackontargetchange") lua_pushstring(L, "0");
    // On, which is what has always been printed.
    else if (n == "showlootspam") lua_pushstring(L, "1");
    // On, as the real client has it: coming back and talking takes the flag
    // off rather than leaving it for the player to notice.
    else if (n == "autoclearafk") lua_pushstring(L, "1");
    // Off, as registered (0x00510000): a guild member arriving or leaving is
    // announced only to the player who asked for it.
    else if (n == "guildmembernotify") lua_pushstring(L, "0");
    // As registered (0x004d9c00, 0x00510000): the tips on the loading screen, and
    // no role chosen.
    else if (n == "gametip" || n == "lfgselectedroles") lua_pushstring(L, "0");
    else if (n == "showgametips" || n == "camerawatercollision" || n == "camerapivot") lua_pushstring(L, "1");
    else if (n == "camerapivotdxmax") lua_pushstring(L, "0.05");
    else if (n == "camerapivotdymin") lua_pushstring(L, "0.00");
    // Off, as the real client has it: attacking an ally does nothing unless
    // the player has asked for it to mean assist.
    else if (n == "assistattack") lua_pushstring(L, "0");
    // On, as registered (0x00510000 "1"): losing the top of the threat list
    // makes a noise unless the player has turned that off.
    else if (n == "threatplaysounds") lua_pushstring(L, "1");
    // On, as registered: the threat floaters over a unit (0x00719220).
    else if (n == "threatworldtext") lua_pushstring(L, "1");
    // Two that were relying on the generic zero rather than saying so. Both
    // want off, so the behaviour was right - but by coincidence, and the rule
    // this file keeps proving is that a value nobody registers is a value
    // nobody has checked. Stated, they agree by construction.
    else if (n == "autodismountflying") lua_pushstring(L, "0");
    // On, as the client registers it (0x0051d9b0: autoDismount "1").
    else if (n == "autodismount") lua_pushstring(L, "1");
    // The saved camera (0x005ff320/0x005ff3e0), at the client's defaults for
    // its default camera style (the table at 0x00ad1ba8, row 2).
    else if (n == "camerasaveddistance") lua_pushstring(L, "5.55");
    else if (n == "camerasavedpitch") lua_pushstring(L, "10.0");
    else if (n == "camerasavedvehicledistance") lua_pushstring(L, "-1.0");
    // On, as the client registers it; 0x007464d0 plays a model's armour
    // foley while it is.
    else if (n == "sound_enablearmorfoleysoundforothers") lua_pushstring(L, "1");
    // On, as the client registers them (0x0051d9b0: autoStand and
    // autoUnshift "1"), which 0x00739650 reads.
    else if (n == "autostand") lua_pushstring(L, "1");
    else if (n == "autounshift") lua_pushstring(L, "1");
    else if (n == "colorblindmode") lua_pushstring(L, "0");
    // On, as registered (0x00510000 "1" - "Whether you should be protected
    // against accidentally double-clicking an aura"). The client's own version
    // of that protection is the half-second guard on the Attack button, so a
    // fresh profile has the guard up and the row unticks it.
    else if (n == "secureabilitytoggle") lua_pushstring(L, "1");
    // A quest whose progress changes starts being watched (autoQuestWatch "1"),
    // but quest titles on the world map are not coloured by difficulty until the
    // player says so (mapQuestDifficulty registered "0", 0x00510000).
    else if (n == "mapquestdifficulty") lua_pushstring(L, "0");
    else if (n == "autoquestprogress") lua_pushstring(L, "1");
    else if (n == "consolidatebuffs") lua_pushstring(L, "0");
    // On where the card can draw it (0x007ea260 registers "1", else "0"),
    // which every card this client runs on can; the renderer reads it so.
    else if (n == "ffxdeath") lua_pushstring(L, "1");
    else if (n == "watchframewidth") lua_pushstring(L, "0");
    // Nameplates and names for totems: plates on both sides, names on
    // neither (0x00511xxx, 0x007e6150).
    else if (n == "nameplateshowenemytotems") lua_pushstring(L, "1");
    else if (n == "nameplateshowfriendlytotems") lua_pushstring(L, "1");
    else if (n == "unitnameenemytotemname") lua_pushstring(L, "0");
    else if (n == "unitnamefriendlytotemname") lua_pushstring(L, "0");
    // Reaction, not class, is what a world-space bar is for here; the setting
    // is offered and honoured, but green stays the default.
    else if (n == "showclasscolorinnameplate") lua_pushstring(L, "0");
    // The Combat Text panel's own filters, each as 0x00510000 registers it:
    // spell mechanics on the player's own target registered "0" as are the
    // same events on anyone else, so the line saying a swing was absorbed or
    // reflected is opt-in at both ends.
    else if (n == "combatdamage") lua_pushstring(L, "1");
    else if (n == "combathealing") lua_pushstring(L, "1");
    else if (n == "combatlogperiodicspells") lua_pushstring(L, "1");
    else if (n == "petmeleedamage") lua_pushstring(L, "1");
    else if (n == "fctspellmechanics") lua_pushstring(L, "0");
    else if (n == "fctspellmechanicsother") lua_pushstring(L, "0");
    // Camera Following Style, its style while click-to-move steers, and
    // Camera Following Speed (degrees a second), at the client's own
    // defaults as wow.exe registers them: "4" (PTR_DAT_00ad1c2c, both
    // styles) and "180" (0x00a1e7a8). The camera reads both styles
    // (0x00602760).
    else if (n == "camerasmoothstyle" || n == "camerasmoothtrackingstyle") lua_pushstring(L, "4");
    else if (n == "camerayawsmoothspeed") lua_pushstring(L, "180");
    // The same group's other rates, and the window a view blend is held to.
    // These are not left for the generic stand-in because this client does
    // read them: SetView's blend times itself by distance /
    // cameraDistanceSmoothSpeed and pitch / cameraPitchSmoothSpeed and then
    // clamps to cameraSmoothTimeMin and cameraSmoothTimeMax (0x00603330 ->
    // 0x00600e00, 0x00601190), and MoveView{In,Out,Up,Down}Start move at
    // cameraDistanceMoveSpeed yards and cameraPitchMoveSpeed degrees a second
    // (0x005ff080 ff.). Each of those reads names the same fallback the client
    // registers, so the answer has to be that number or GetCVar shows one
    // value while the camera moves at another.
    else if (n == "cameradistancesmoothspeed") lua_pushstring(L, "8.33");
    else if (n == "camerapitchsmoothspeed") lua_pushstring(L, "45");
    else if (n == "camerasmoothtimemin") lua_pushstring(L, "0.1");
    else if (n == "camerasmoothtimemax") lua_pushstring(L, "2.0");
    else if (n == "cameradistancemovespeed") lua_pushstring(L, "8.33");
    else if (n == "camerapitchmovespeed") lua_pushstring(L, "90");
    // Whether a view the player has moved still blends (Controls > "Camera
    // Following Style"'s second style). Registered "0" like the rest of the
    // group, and read by refreshViewSmoothing, so it is said here for the same
    // reason as the rates above - the read and the answer are one number.
    else if (n == "cameracustomviewsmoothing") lua_pushstring(L, "0");
    // Titles on player names, as the real client shows them.
    else if (n == "unitnameplayerpvptitle") lua_pushstring(L, "1");
    // Cast bars over enemy nameplates are on, and so are bubbles over the
    // party's heads (0x00510000 registers chatBubblesParty "1" beside
    // chatBubbles "1"). The row unticks them for a player who does not want
    // their raid's conversation floating over the boss.
    else if (n == "showvkeycastbar") lua_pushstring(L, "1");
    else if (n == "chatbubblesparty") lua_pushstring(L, "1");
    // Clicking anywhere in a chat window starts typing, on, as 0x00510000
    // registers it. Nothing in the C++ reads the name: the shipped FrameXML
    // does, and only while chatStyle is "im" - the always-visible chat box - so
    // this is one of the rows whose whole effect is in the interface's own
    // click handling. Answered because the Chat page has the row on the CVar,
    // and a row showing "off" over a game that behaves as "on" is the kind of
    // disagreement this file keeps having to fix.
    else if (n == "wholechatwindowclickable") lua_pushstring(L, "1");
    // Pets and guardians plated on both sides; pets named, guardians not
    // (0x00511xxx, 0x007e6150).
    else if (n == "nameplateshowenemypets") lua_pushstring(L, "1");
    else if (n == "nameplateshowfriendlypets") lua_pushstring(L, "1");
    else if (n == "nameplateshowenemyguardians") lua_pushstring(L, "1");
    else if (n == "nameplateshowfriendlyguardians") lua_pushstring(L, "1");
    else if (n == "unitnameenemypetname") lua_pushstring(L, "1");
    else if (n == "unitnamefriendlypetname") lua_pushstring(L, "1");
    else if (n == "unitnameenemyguardianname") lua_pushstring(L, "0");
    else if (n == "unitnamefriendlyguardianname") lua_pushstring(L, "0");
    // Guild names over players are shown; your own name over your own head is
    // not, both as the real client has them.
    else if (n == "unitnameplayerguild") lua_pushstring(L, "1");
    else if (n == "unitnameown") lua_pushstring(L, "0");
    // Plates may overlap; "0" is the old never-overlapping placement
    // (0x00511xxx registers it "1").
    else if (n == "nameplateallowoverlap") lua_pushstring(L, "1");
    // Both on, as registered (0x00510000): spam is filtered and so is mature
    // language, each behind a checkbox worded as a switch-off.
    else if (n == "spamfilter") lua_pushstring(L, "1");
    else if (n == "profanityfilter") lua_pushstring(L, "1");
    // Off, as it ships: a zone track stops at its end and the next one starts
    // when the zone asks for it.
    else if (n == "sound_zonemusicnodelay") lua_pushstring(L, "0");
    // Mouse Look Speed, counted the way the client counts it. It registers 180,
    // and the view turns 0.00125 degrees per movement of the mouse for each
    // degree of that number (0x006020b0 - which first divides the two deltas by
    // a factor pair built from the resolution's own ratio, 0x0047c020 and
    // 0x0047bf90 reading 0x0050f7c0, which sscanf's gxResolution). This client
    // keeps one sensitivity number, measured in degrees per movement, so the
    // kClientCVars entry below carries the 0.00125 between the two and the
    // setting behind it starts at 180 * 0.00125 = 0.225.
    //
    // Answering the setting's own number here instead - which is what this line
    // used to do - made the Mouse Look Speed slider offer this client's scale
    // rather than its own, and left MoveViewLeft/Right reading the same name as
    // degrees a second: a player who had ever touched the slider got a view that
    // turned 0.2 degrees a second.
    else if (n == "camerayawmovespeed") lua_pushstring(L, "180");
    // Joined by default: 0x00510000 registers it "1" and gives it a setter
    // (0x00512750), because the channel is how a guild finds its next member -
    // a player in no guild is in it from the first login and leaves by unticking
    // the row, which is what that setter is for.
    else if (n == "guildrecruitmentchannel") lua_pushstring(L, "1");
    // Combat log entries are kept 300 seconds unless set (0x0074d9e0).
    else if (n == "combatlogretentiontime") lua_pushstring(L, "300");

    // The uvarInfo table's own defaults, for the CVars it names that nothing
    // here answered. An unanswered CVar is not "off": GetCVar gives back
    // nothing, which is neither "0" nor "1", so InterfaceOptionsFrame_LoadUVars
    // compares it against the default, finds them unequal, and takes the arm
    // meant for a value the player has changed - on the very first login,
    // before anyone has touched the panel.
    //
    // The interface's uvarInfo table names these CVars and gives each a
    // default of its own, and for several of them that default is not what the
    // client registers (lockActionBars, lootUnderMouse, questFadingDisable,
    // displayWorldPVPObjectives...). The engine's registration is the one a
    // fresh profile runs on: InterfaceOptionsFrame_LoadUVars compares
    // GetCVar against the table's default and only calls SetCVar when the
    // player has already changed the global, so on the first login nothing in
    // FrameXML writes any of these. What follows is therefore the registered
    // string, not the table's, and where the two differ the table is answered
    // by that comparison rather than by GetCVar.
    else if (n == "alwaysshowactionbars") lua_pushstring(L, "0");
    else if (n == "autoquestwatch") lua_pushstring(L, "1");
    else if (n == "combattextfloatmode") lua_pushstring(L, "1");
    else if (n == "displayworldpvpobjectives") lua_pushstring(L, "1");
    else if (n == "fctauras") lua_pushstring(L, "0");
    else if (n == "fctcombatstate") lua_pushstring(L, "0");
    else if (n == "fctcombopoints") lua_pushstring(L, "0");
    else if (n == "fctdamagereduction") lua_pushstring(L, "0");
    else if (n == "fctenergygains") lua_pushstring(L, "0");
    else if (n == "fctfriendlyhealers") lua_pushstring(L, "0");
    else if (n == "fcthonorgains") lua_pushstring(L, "0");
    else if (n == "fctlowmanahealth") lua_pushstring(L, "1");
    else if (n == "fctperiodicenergygains") lua_pushstring(L, "0");
    else if (n == "fctreactives") lua_pushstring(L, "0");
    else if (n == "fctrepchanges") lua_pushstring(L, "0");
    else if (n == "hidepartyinraid") lua_pushstring(L, "0");
    else if (n == "lootundermouse") lua_pushstring(L, "1");
    else if (n == "questfadingdisable") lua_pushstring(L, "1");
    else if (n == "removechatdelay") lua_pushstring(L, "0");
    else if (n == "showarenaenemyframes") lua_pushstring(L, "1");
    else if (n == "showarenaenemycastbar") lua_pushstring(L, "1");
    else if (n == "showarenaenemypets") lua_pushstring(L, "1");
    else if (n == "showpartybackground") lua_pushstring(L, "0");
    else if (n == "showpartypets") lua_pushstring(L, "1");
    else if (n == "showtargetoftarget") lua_pushstring(L, "0");
    else if (n == "targetoftargetmode") lua_pushstring(L, "5");
    else if (n == "sound_enablemusic") lua_pushstring(L, "1");
    else if (n == "chatbubbles") lua_pushstring(L, "1");
    // Off, which is what a stock client has and what interfaceoptionsframe.lua
    // itself declares as the default. Only reached before the handler exists;
    // once it does, the branch above answers from the setting itself.
    else if (n == "autolootdefault") lua_pushstring(L, "0");
    // On, as it is for a fresh account. The XP bar and the unit frames put
    // their whole tooltip behind this one: GameTooltip_AddNewbieTip is called
    // with noNormalText set, so with tips off it does nothing at all and
    // hovering the experience bar says nothing.
    else if (n == "shownewbietips") lua_pushstring(L, "1");
    // Off, which is what the real client ships and is a decision here rather
    // than an accident. GearManagerDialog_OnEvent shows GearManagerToggleButton
    // only `if ( GetCVarBool("equipmentManager") )`, and that button is the only
    // way onto the character sheet's gear manager - so this looks at first like
    // an unanswered CVar hiding a feature this client implements in full.
    //
    // It is not hidden, it is opt-in, exactly as in 3.3.5: Interface >
    // Features > Use Equipment Manager is a real panel here, its checkbox
    // writes this CVar, the store answers ahead of these defaults, and the
    // button appears on the next VARIABLES_LOADED. Turning it on by default
    // would be this client deciding something the real one leaves to the
    // player.
    //
    // Answered rather than left silent so the reasoning is on record: reading
    // as off by accident and reading as off on purpose look identical from
    // Lua and are not the same thing to whoever reads this next.
    else if (n == "equipmentmanager") lua_pushstring(L, "0");
    // Off, as 0x00510000 registers it - "Show only Debuffs that the player can
    // dispel. Only applies to raids." Interface Options declares 1 for it in
    // uvarInfo, but that table never writes the CVar on load (see the note
    // above its own block), so the registration decides what a fresh account
    // runs: every debuff is listed until a raider ticks the box.
    //
    // Answered only now that it drives something. UnitDebuff took the "RAID"
    // filter FrameXML passes and ignored it, so turning this on before would
    // have claimed a filter that does not filter - which is worse than the
    // wrong default, because it reads as working.
    else if (n == "showdispeldebuffs") lua_pushstring(L, "0");
    // Off, also as declared. It asks the same "RAID" filter of *buffs* - only
    // the ones this character could cast - and that half is not implemented,
    // so this stays where the real client leaves it rather than being turned
    // on into a filter that would not filter.
    else if (n == "showcastablebuffs") lua_pushstring(L, "0");
    // The numbers on a unit frame's bars. Off, as 0x00510000 registers each of
    // the four: a stock client writes them only while the mouse is over the
    // bar, and the four Status Text checkboxes are what write them permanently.
    // They were answered "1" here for a while, which showed the numbers from
    // the first login - the same kind of switch that previewTalents and
    // showKeyring had, and the same reason to leave it to the player.
    // The unit frames each ask about their own, not about "statusText" - the
    // player frame's bars carry cvar = "playerStatusText" - so answering only
    // the general one leaves every bar's numbers hidden, correct text and all.
    else if (n == "statustext" || n == "playerstatustext" ||
             n == "targetstatustext" || n == "petstatustext" ||
             n == "partystatustext") {
        lua_pushstring(L, "0");
    }
    else if (n == "statustextpercentage") lua_pushstring(L, "0");
    // The game's own red edge, on: 0x00510000 registers "1". Nothing in the C++
    // reads this one - it is the shipped FrameXML that does. playerframe.lua
    // calls CombatFeedback_StartFullscreenStatus() as PLAYER_REGEN_DISABLED
    // goes out and StopFullscreenStatus as PLAYER_REGEN_ENABLED does, and those
    // two are combatfeedback.lua calling LowHealthFrame_StartFlashing(0.7, 0.7)
    // and LowHealthFrame_StopFlashing() on WorldFrame's own LowHealthFrame. So
    // with this answered "0" - which the generic stand-in did - a player stood
    // in combat at half health with no edge at all, and the interface's own
    // checkbox for it had never been touched. This client's low-health pulse is
    // a separate setting and stays as it was; the game's flash is not it.
    else if (n == "screenedgeflash") lua_pushstring(L, "1");
    // Whether a conversation opens in its own window or in the chat frame -
    // registered "popout" (0x00510000 gives the string straight to the
    // registrar, with "popout" and "inline" named in its help text). "0"
    // behaved as "inline", because the only test is against "popout", so this
    // is the first time the name is answered at all.
    else if (n == "conversationmode") lua_pushstring(L, "popout");
    // Who last spoke to you as a GM, and empty means nobody has.
    //
    // uiparent.lua does `if ( lastTalkedToGM ~= "" )` at login and, when that
    // passes, loads Blizzard_GMChatUI and *shows* it with a "your last session"
    // line. Falling through to "0" made that test pass every time, so the GM
    // chat window opened on every login for a player no GM had ever contacted.
    //
    // The empty string is not a placeholder here - it is the value the client
    // stores until a GM actually writes.
    else if (n == "lasttalkedtogm") lua_pushstring(L, "");
    // Off, as WotLK registers it (0x00510000, with the setter LAB_005127d0).
    // The staging flow behind it is all built - AddPreviewTalentPoints stages
    // against the real max rank, GetGroupPreviewTalentPointsSpent totals the
    // staging map, LearnPreviewTalents sends one request per rank,
    // ResetGroupPreviewTalentPoints clears it and fires the event the frame
    // redraws on, and GetTalentInfo answers previewRank - so the feature is
    // there for the player who ticks the row; the original leaves the ticking
    // to them, on the talent sheet's own "Talent Preview" checkbox.
    else if (n == "previewtalents") lua_pushstring(L, "0");
    // On, as registered (chatMouseScroll "1"). The chat frame only calls
    // EnableMouseWheel(true) inside that test, so "0" was not a quiet
    // preference - it was the wheel doing nothing over chat.
    else if (n == "chatmousescroll") lua_pushstring(L, "1");
    // Off, as registered ("0", 0x00510000): the keyring button beside the bags
    // is opt-in behind the Filters dropdown, both in the original and here.
    else if (n == "showkeyring")     lua_pushstring(L, "0");
    // The quest tracker's filter, and it is not a preference - it is a bitmask
    // fed to bit.band. watchframe.lua starts it at 0 on load and then, on
    // VARIABLES_LOADED, overwrites it with tonumber(GetCVar("trackerFilter")).
    // An unanswered CVar makes that nil, and bit.band(nil, x) raises: the
    // tracker worked until the login event that is supposed to configure it,
    // then went down on its next update, every session.
    //
    // Seven, the default the client registers it with (0x00510000 area,
    // "trackerFilter" -> 0x00a01c0c "7"): achievements, completed quests and
    // quests from other zones. With the last bit clear watchframe.lua keeps
    // only the quests CURRENT_MAP_QUESTS holds, which WatchFrame_GetCurrentMapQuests
    // builds from QuestMapUpdateAllQuests and QuestPOIGetQuestIDByVisibleIndex -
    // the client's POI icon list, not the log's zone headers.
    else if (n == "trackerfilter") lua_pushstring(L, "7");
    // The trainer's service type filter (0x00bd09e4): available and
    // unavailable shown, used hidden.
    else if (n == "servicetypefilter") lua_pushstring(L, "3");
    // Quest POI marks of completed quests fanned out by this much
    // (0x005e71a0: "POIShiftComplete", 0x009f3548 "0.6").
    else if (n == "poishiftcomplete") lua_pushstring(L, "0.6");
    // Manual, which is WATCHFRAME_SORT_MANUAL. Only ever compared with ==, so
    // nil was survivable here - it is answered for the same reason its
    // neighbour is, and because the sort menu's ticks read it.
    else if (n == "trackersorting") lua_pushstring(L, "0");
    // The narrow tracker, which is what a stock client has.
    // WatchFrame_SetWidth tests `width == "0"` and takes the wide branch for
    // anything else, so nil quietly chose the wide one.
    else if (n == "watchframewidth") lua_pushstring(L, "0");
    // Opaque. WorldMapFrame_SetOpacity computes 0.5 + (1.0 - opacity) * 0.5,
    // which raises on a nil - and WorldMap_ToggleSizeDown calls it, so putting
    // the map into windowed mode took it down. Zero is opaque here: the
    // arithmetic reads the value as how transparent to be.
    else if (n == "worldmapopacity") lua_pushstring(L, "0");
    // Half, as the arena frames have it. The same arithmetic-on-nil shape,
    // reached only if the arena addon loads, which is why it is a default
    // rather than a fix.
    else if (n == "partybackgroundopacity") lua_pushstring(L, "0.5");
    // Full volume and sound on, which is what a fresh client has. These are
    // read as numbers by the sound options, where zero reads as silence
    // rather than as "unset".
    else if (n == "sound_mastervolume")   lua_pushstring(L, "1");
    else if (n == "sound_enableallsound") lua_pushstring(L, "1");
    // On, as a stock client has it. ActionButton_SetTooltip branches on this:
    // with it off the tooltip is anchored to the right of the button itself, so
    // an action bar tooltip appeared at the bottom of the screen across the
    // icons. On, it goes through GameTooltip_SetDefaultAnchor to the
    // bottom-right corner, clear of the bar, which is where WoW puts it.
    else if (n == "ubertooltips") lua_pushstring(L, "1");
    // The target's cast bar, which a stock client shows. targetframe.lua tests
    // this as `if ( GetCVar("showTargetCastbar") == "0" )` and sets
    // showCastbar false - and an unrecognised name answers exactly "0" here,
    // so that branch was taken every time and the target frame is one of the
    // elements FrameXML draws by default. Nothing about it looked broken: the
    // bar was switched off by a setting nobody had touched.
    else if (n == "showtargetcastbar") lua_pushstring(L, "1");
    // Quest markers on the world map, on in a stock WotLK client. The
    // objectives checkbox reads this for its initial state, so "0" started it
    // unchecked and the markers off.
    else if (n == "questpoi") lua_pushstring(L, "1");
    // The aggro warning on the unit frames. Three is "always", which is what
    // the Display panel lists first and what a stock WotLK client ships with;
    // one is "in an instance", two "in a party", zero never. Falling through
    // to the "0" below would have left the indicator off with the option
    // reading Never, which is a preference nobody chose.
    else if (n == "threatwarning") lua_pushstring(L, "3");
    // Only reached with no client behind the call, because GetCVar answers this
    // one from the "Chat box always visible" setting. A word, not a number: the
    // social options panel branches on it and raises on anything it does not
    // recognise, so the blanket "0" below took its whole update down.
    //
    // "im" keeps the box on screen - ChatEdit_SetDeactivated hides it only for
    // "classic", and otherwise leaves it at a third alpha with its text
    // cleared, which is a box you can click into. That is the whole of what
    // this switch does, and it is why the setting is phrased as visibility
    // rather than as a style.
    else if (n == "chatstyle") lua_pushstring(L, "im");
    // "none", which is the word this one is switched off with - and the blanket
    // default below is a number, which is not off but a format string.
    //
    // This is not a preference that read wrong. Timestamps are held as the
    // strftime format to print, and the interface tests the *word* "none" for
    // off: anything else is truthy and gets printed. So the fallback "0" became
    // CHAT_TIMESTAMP_FORMAT = "0", strftime copied that digit through as a
    // literal, and every line of chat in the game arrived with a 0 stuck to the
    // front of it.
    //
    // Worth remembering when adding a CVar here: the fallback answers "0" for
    // everything unlisted, which is right for a flag and wrong for any setting
    // whose value is a word.
    else if (n == "showtimestamps") lua_pushstring(L, "none");
    // The selection circle under the target and the highlight circle under the
    // mouseover unit, both registered on (0x00740000 "ObjectSelectionCircle"
    // &DAT_009e1464 = "1"; 0x00510000 "unitHighlights" "1") and both drawn by
    // this client regardless: GameScreen's target circle is unconditional
    // (0x00743ec0, "while ObjectSelectionCircle is on - its default"), and the
    // unit highlight follows the mouseover whenever the interface is shown,
    // which here is always. Falling through to "0" left either control reading
    // off while the circle was on screen.
    else if (n == "objectselectioncircle") lua_pushstring(L, "1");
    else if (n == "unithighlights") lua_pushstring(L, "1");
    // Helpful spells self-cast when nothing friendly is targeted, as the client
    // registers it (0x00510000 "autoSelfCast" "1") and as this client does:
    // GameHandler::autoSelfCast_ starts true and GetCVar answers "1" from it,
    // so only GetCVarDefault was left on "0" - the value the Combat panel's
    // Defaults button would have restored, turning off a feature that is on.
    else if (n == "autoselfcast") lua_pushstring(L, "1");
    // Stopping an attack stops Auto Shot with it, as the client registers it
    // (0x00510000 "autoRangedCombat" "1") and as CombatHandler::stopAutoAttack
    // reads it.
    else if (n == "autorangedcombat") lua_pushstring(L, "1");
    // Offline guild members are listed, as the client registers it (0x00510000
    // "guildShowOffline" "1") and as this client's roster shows them
    // (guildShowOffline() starts true, and the roster it is given holds
    // everyone); the default answered "0" against a list that shows them.
    else if (n == "guildshowoffline") lua_pushstring(L, "1");
    // Nothing stated this name: the stand-in, and the one answer here that is not
    // something the client registered the CVar with.
    // Everything else as the client registers it. Answering "0" for all of
    // these turned on what the client has off and the reverse: the clock, the
    // Real ID toasts, the spellbook's ranks and the calendar's filters were all
    // off on a fresh profile, and the Defaults button switched them off.
    else if (auto registered = clientCVarDefault(n)) {
        lua_pushlstring(L, registered->data(), registered->size());
    }
    else { lua_pushstring(L, "0"); if (stated) *stated = false; }
}


/// The CVars whose value is a client setting.
///
/// FrameXML's Video and Interface panels are bound to CVar names. The values
/// behind these names are settings this client already had - they simply had
/// never been introduced, so the panels wrote to a store nothing read and the
/// controls did nothing.
///
/// A row here, a key in Application's bridge, and the control works. The
/// alternative - which the entries below this table still are - is a getter and
/// a setter on LuaServices, a lambda in Application, and a branch in each of
/// GetCVar and SetCVar, four places per option.
struct ClientCVarBinding {
    const char* cvar;      ///< lower case, as both sides fold it
    const char* setting;   ///< the key Application's bridge answers to
    /// What the setting reads when the CVar reads one, where the two are not
    /// counting the same thing.
    ///
    /// Almost always they are: a volume is 0 to 1 on both sides, a checkbox is
    /// 0 or 1. Ground clutter is not. Blizzard's Ground Density slider counts
    /// doodads and runs 16 to 64; this client's setting is a proportion and
    /// runs 0 to 1.5. Handing one straight to the other put 64 into a field
    /// that stops at 1.5, so every position of that slider - all seven of them
    /// - came out as the most clutter the client will draw, and stayed there:
    /// the value written to the config was clamped back down on the next load,
    /// which made it permanent.
    double scale = 1.0;
};

// NOLINTBEGIN(modernize-use-designated-initializers) - read as text by
// tools/settings_without_a_control.py and tools/cvar_slider_range_fit.py,
// which match {"cvar", "setting"} to find which settings a Blizzard slider
// drives. Naming the fields makes both of them see an empty table.
constexpr ClientCVarBinding kClientCVars[] = {
    {"farclip",              "viewdistance"},
    // Mouse Look Speed, the camera's mouse-look sensitivity setting counted the way the client
    // counts it: it turns the view cameraYawMoveSpeed * 0.00125 degrees per
    // movement of the mouse (0x006020b0), so its shipped 90..270 slider is
    // 0.1125..0.3375 of this client's degrees. Scaled through the table rather
    // than converted at one call site, so GetCVar, the shipped slider, the
    // console and the setting are one number in each of its two units.
    {"camerayawmovespeed",   "mousespeed",  0.00125},
    {"showclock",            "minimapclock"},
    {"nameplateshowfriends", "friendlyplates"},
    // Not gxWindow: it is the fullscreen row the other way round, which a scale
    // cannot say, so GetCVar and SetCVar carry it by hand.
    // 64 doodads is the most Blizzard's slider asks for and 150 percent the
    // most this client draws, so one of theirs is 150/64 of ours. It was
    // 1.5/64 while the setting travelled as a fraction; the setting is the
    // percentage the panel shows now, and this is the one place that knows.
    {"groundeffectdensity",  "groundclutter", 150.0 / 64.0},
    // The rest of what the game's own Effects panel used to drive. That
    // panel is retired and these are rows in the schema now, but the cvars
    // stay bound to them: an addon or a macro writing particleDensity still
    // reaches the setting the panel shows, rather than a second store that
    // quietly disagrees with it.
    //
    // The scales are the difference between a fraction and a percentage.
    // Blizzard's particle and environment sliders run 0.1-1 and 0.5-1.5;
    // these settings are percentages, so one of theirs is a hundred of ours.
    {"groundeffectdist",     "groundclutterdistance"},
    {"particledensity",      "particledensity", 100.0},
    {"weatherdensity",       "weatherdetail"},
    {"environmentdetail",    "environmentdetail", 100.0},
    // Six levels on their slider and five here: theirs ends on 16x twice,
    // every card stopping there, so the top two both land on this one's 4.
    {"texturefilteringmode", "texturefiltering"},
    // Their slider is 0 to 1 and this setting is a percentage.
    {"sound_sfxvolume",      "effectsvolume", 100.0},
    // The switches off the game's own Sound panel, now rows in the schema.
    // Bound rather than converted because applySoundCVars reads the store:
    // the setting writes the cvar, the panel asks for a re-apply, and the
    // one piece of code that knows what each switch silences stays where it
    // is. Not master, mute or the effects volume - those three are bridged
    // through getAudioSetting already, and a second route would have the two
    // fight over the same value.
    {"sound_enablesoundwhengameisinbg", "soundinbackground"},
    {"sound_enablemusic",    "enablemusic"},
    {"sound_zonemusicnodelay", "loopmusic"},
    {"sound_enableambience", "enableambience"},
    {"sound_enableerrorspeech", "errorspeech"},
    {"sound_enablesfx",      "enablesoundeffects"},
    // Three that were each written out four times over - a getter and a setter
    // on LuaServices, a lambda in Application, and a branch in each of GetCVar
    // and SetCVar - because the client had no key for them when they were
    // added. It has now, so they are rows like the rest.
    {"gxvsync",              "vsync"},
    {"mouseinvertpitch",     "invertmouse"},
    // The pair's other half, which the game never put on a slider: its
    // mouse-look handler signs the yaw delta by this CVar and nothing else
    // does (0x006020b0), so the row this points at is the only way to reach it
    // besides typing the name. Bound rather than read at the look site so the
    // panel, the console, an addon's SetCVar and settings.cfg all land on one
    // value, as every other row here does.
    {"mouseinvertyaw",       "invertyaw"},
    // The client keeps this one and pushes it at the game handler each frame,
    // so writing the setting is what makes the checkbox stick across a session
    // as well as within one. The branch it replaces wrote the handler directly
    // and never saved.
    {"autolootdefault",      "autoloot"},
    // The client's own cvar of that name (0x0078e1a0), read at start-up.
    {"specular",             "specular"},
    // How far back the camera may be pulled. The row counts yards; the CVar
    // the game's slider wrote counts multiples of cameraDistanceMax's 15, so
    // a 1 here is 15 there and the slider's 2 is 30.
    {"cameradistancemaxfactor", "cameramaxdistance", 15.0},
    // Read by the client's own attack handling, not by FrameXML's buttons.
    {"secureabilitytoggle",  "secureabilitytoggle"},
    // The bubbles are drawn by this client, so both boxes are its own.
    {"chatbubbles",          "chatbubbles"},
    {"chatbubblesparty",     "chatbubblesparty"},
    // Both owned by the client and turned by a key or a menu as well as by
    // the row - which is why each has a field, and why the field is what
    // the CVar answers from.
    {"nameplateshowenemies", "enemyplates"},
    {"rotateminimap",        "minimaprotate"},
    // The video panel's "full screen glow" box (videooptionspanels.xml): the
    // glow's own CVar, which 0x008c1270 asks before the effect is drawn - the
    // row the renderer reads for it.
    {"ffxglow",              "screenglow"},
};
// NOLINTEND(modernize-use-designated-initializers)

/// What another CVar currently reads as, for the settings that only mean
/// something in pairs. The store first, then the default, which is the same
/// order GetCVar answers in.
std::string cvarValueOr(lua_State* L, const char* name, const char* fallback) {
    (void)L;
    if (auto it = cvarStore().find(name); it != cvarStore().end()) return it->second;
    return fallback;
}

/// Set while a CVar is being applied to the setting it drives.
///
/// The store already holds the value in that direction, and echoing it back
/// rewrites it with whatever survives the trip: ground clutter is kept as a
/// whole percent, so a Ground Density of 24 came back as 23.893333 and the
/// store no longer said what the player picked - nor any position that slider
/// can be put in.
static bool g_applyingCVarToSetting = false;

/// Set while the stored CVars are being replayed into client state at startup.
///
/// That replay is for the CVars the interface owns and the client follows. A
/// CVar the client owns runs the other way, and replaying one writes a stale
/// echo over the setting it is supposed to be reading: the store keeps whatever
/// the options panel last wrote, which for chatStyle is a value from before the
/// setting existed. Left alone it turned "Chat box always visible" off at every
/// launch, on the player's behalf.
static bool g_replayingStoredCVars = false;

const ClientCVarBinding* findClientCVar(const std::string& lowerName) {
    for (const auto& b : kClientCVars) {
        if (lowerName == b.cvar) return &b;
    }
    return nullptr;
}

/// RegisterForSave("variable") (0x0052b470) and
/// RegisterForSavePerCharacter("variable") (0x0052b4e0): the global kept in
/// the account's or the character's SavedVariables.lua. Blizzard's scripts
/// only - a tainted caller is refused.
static int registerForSave(lua_State* L, bool perCharacter) {
    if (taint::current() != 0) {
        return luaL_error(L, perCharacter
            ? "RegisterForSavePerCharacter() is only available to Blizzard scripts"
            : "RegisterForSave() is only available to Blizzard scripts");
    }
    if (!lua_isstring(L, 1)) {
        return luaL_error(L, perCharacter ? "Usage: RegisterForSavePerCharacter(\"variable\")"
                                          : "Usage: RegisterForSave(\"variable\")");
    }
    lua_getfield(L, LUA_REGISTRYINDEX, "wowee_lua_engine");
    auto* engine = static_cast<LuaEngine*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (!engine) return 0;
    const std::string name = lua_tostring(L, 1);
    auto& list = engine->registeredForSave(perCharacter);
    if (std::find(list.begin(), list.end(), name) == list.end()) list.push_back(name);
    return 0;
}
static int lua_RegisterForSave(lua_State* L) { return registerForSave(L, false); }
static int lua_RegisterForSavePerCharacter(lua_State* L) { return registerForSave(L, true); }

static int lua_GetLocale(lua_State* L);

static std::optional<uint32_t> registeredCVarFlags(const std::string& lower);

static int lua_GetCVar(lua_State* L) {
    // 0x00510040: a string or the usage line; a CVar that is not registered,
    // or is hidden (flag 0x40), answers nil (0x00767460).
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetCVar(\"cvar\")");
    const char* name = lua_tostring(L, 1);
    {
        std::string lower(name);
        toLowerInPlace(lower);
        const auto flags = registeredCVarFlags(lower);
        if (!flags || (*flags & kCVarHidden)) {
            lua_pushnil(L);
            return 1;
        }
    }
    // Folded to lower case, because the client's CVar names are not
    // case-sensitive and the interface does not spell them consistently.
    // uidropdownmenu.lua asks for "uiscale" where everything else says
    // "uiScale"; an exact match answered "0" for it, tonumber("0") is 0, and
    // every dropdown menu in the interface opened at SetScale(0) - laid out,
    // drawn, and invisible.
    std::string n(name);
    toLowerInPlace(n);
    // The language the client is running in: registered as "****" and
    // overwritten with it before anything can ask, so it is what GetLocale says.
    if (n == "locale") return lua_GetLocale(L);
    // Asked of the client before the store, for the settings it owns outright.
    // Enemy nameplates and the minimap's rotation used to be here too - the V
    // key and the minimap's menu turn them without SetCVar - and are rows
    // bound in kClientCVars now, which answers from the row the same way.
    if (n == "gxwindow") {
        // The schema's fullscreen row the other way round: 1 is windowed. The
        // Windowed box on the Resolution page is retired for that row, and
        // RestartGx reads this on Okay - so it has to be the window's live
        // state, not a store nothing writes any more.
        if (auto* svc = getLuaServices(L); svc && svc->getFullscreen) {
            lua_pushstring(L, svc->getFullscreen() ? "0" : "1");
            return 1;
        }
    } else if (n == "sound_mastervolume" || n == "sound_musicvolume" ||
               n == "sound_ambiencevolume" || n == "sound_enableallsound") {
        // FrameXML's Sound options are bound to these, and the client owns the
        // values. Answering from the CVar store would report whatever the panel
        // last wrote and drift from what is actually playing - the same fault
        // the nameplate and minimap entries above exist for.
        if (auto* svc = getLuaServices(L); svc && svc->getAudioSetting) {
            const bool isSwitch = (n == "sound_enableallsound");
            const char* key = n == "sound_mastervolume"   ? "master"
                            : n == "sound_musicvolume"    ? "music"
                            : n == "sound_ambiencevolume" ? "ambient"
                                                          : "enableall";
            const float v = svc->getAudioSetting(key);
            // A switch answers "1" or "0" and nothing else. The options panels
            // compare the string exactly - `if ( value == "1" )` - so a float
            // formatted as "1.000000" reads as off, and the box unticks itself
            // the moment the panel is opened again.
            if (isSwitch) {
                lua_pushstring(L, v != 0.0f ? "1" : "0");
            } else {
                lua_pushstring(L, ui::settingNumberText(v).c_str());
            }
            return 1;
        }
    } else if (n == "chatstyle") {
        // Above the store, like the nameplate and minimap rows: the client owns
        // this one now, under "Chat box always visible", and the store holds
        // whatever the social options panel last wrote.
        //
        // It writes on load as well as on a change - so a config saved before
        // that setting existed already says chatstyle=classic, and answering
        // from the store meant the new setting was read once at the default and
        // never again. The box stayed hidden with the box ticked.
        if (auto* svc = getLuaServices(L); svc && svc->getClientSetting) {
            const std::string visible = svc->getClientSetting("chatboxvisible");
            if (!visible.empty()) {
                lua_pushstring(L, visible == "0" ? "classic" : "im");
                return 1;
            }
        }
    } else if (n == "autoselfcast") {
        if (auto* gh = getGameHandler(L)) {
            lua_pushstring(L, gh->isAutoSelfCast() ? "1" : "0");
            return 1;
        }
    } else if (n == "showtimestamps") {
        // A stored "0" here was never chosen. It is what the old default
        // answered, and the options panel writes back whatever it read, so a
        // config saved while that default was live has the fault baked into
        // it - and fixing only the default would leave those players with the
        // 0 in front of every line for good. The word for off is "none"; a
        // digit is a strftime format that prints itself.
        if (auto it = cvarStore().find(n); it != cvarStore().end() &&
            (it->second.empty() || it->second == "0")) {
            lua_pushstring(L, "none");
            return 1;
        }
    }
    // While useUiScale is off the stored value, as 12340 reads the CVar: the
    // scale in use is then the screen's, and the slider shows what ticking
    // the box will apply (T619). uidropdownmenu asks only with it on.
    if (n == "uiscale" && cvarValueOr(L, "useuiscale", "0") != "0") {
        // From the tree, above the store. The tree clamps to the range the
        // slider offers, so a stored value would report back what was asked for
        // rather than what was applied - which is how a control comes to show a
        // number the interface is not using.
        if (auto* tree = getWidgetTree(L)) {
            lua_pushstring(L, ui::settingNumberText(tree->playerScale()).c_str());
            return 1;
        }
    }
    if (const auto* binding = findClientCVar(n)) {
        if (auto* svc = getLuaServices(L); svc && svc->getClientSetting) {
            const std::string v = svc->getClientSetting(binding->setting);
            if (!v.empty()) {
                // Back into the units the slider is built in. Left alone when
                // the two count the same thing, so a "1" stays "1" rather than
                // becoming "1.000000" on its way through a double.
                if (binding->scale != 1.0) {
                    lua_pushstring(L, ui::settingNumberText(std::atof(v.c_str()) /
                                                           binding->scale).c_str());
                } else {
                    lua_pushstring(L, v.c_str());
                }
                return 1;
            }
        }
    }
    if (auto it = cvarStore().find(n); it != cvarStore().end()) {
        lua_pushstring(L, it->second.c_str());
        return 1;
    }
    pushCvarDefault(L, n);
    return 1;
}

/// GetCVarDefault(name) → what it would be if nobody had set it.
///
/// Not the same question as GetCVar, and it used to be answered by the same
/// function. The options panels capture control.defaultValue from this as they
/// load and the Defaults button writes it back, so aliasing the two made that
/// button restore each control to the value it already had.
static int lua_GetCVarDefault(lua_State* L) {
    // 0x00510150: the usage line without a string, and an error for a CVar
    // that is not registered or is hidden.
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetCVarDefault(\"cvar\")");
    std::string n(lua_tostring(L, 1));
    toLowerInPlace(n);
    const auto flags = registeredCVarFlags(n);
    if (!flags || (*flags & kCVarHidden))
        return luaL_error(L, "Couldn't find CVar named '%s'", lua_tostring(L, 1));
    pushCvarDefault(L, n);
    return 1;
}

/// The client's reading of a setting as yes or no (0x00815400 with no
/// default, through 0x008154e0): a leading 0, F or N (any case) is no and a
/// leading 1-9, T or Y yes; otherwise "off" and "disabled" are no and "on"
/// and "enabled" yes, without regard to case, and anything else no.
static bool cvarTruth(const char* v) {
    if (!v) return false;
    switch (*v) {
        case '0': case 'F': case 'N': case 'f': case 'n': return false;
        case '1': case '2': case '3': case '4': case '5': case '6': case '7': case '8': case '9':
        case 'T': case 'Y': case 't': case 'y': return true;
        default: break;
    }
    std::string s(v);
    toLowerInPlace(s);
    return s == "on" || s == "enabled";
}

/// GetCVarBool(name) → the setting as a boolean.
///
/// FrameXML branches on this, and one of those branches decides how a unit
/// frame's health bar keeps itself current: predictedHealth sends it down an
/// OnUpdate poll instead of registering UNIT_HEALTH. Unimplemented, the call
/// answered nil through the fallback and took the event branch by luck - which
/// is the branch that works here, but only until the fallback is off, when the
/// same call errors instead.
static int lua_GetCVarBool(lua_State* L) {
    // 0x005100c0: the usage line without a string; nil for a CVar that is not
    // registered or is hidden; else 1 or nil by the client's reading of it.
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetCVarBool(\"cvar\")");
    lua_pushvalue(L, 1);
    lua_GetCVar(L);
    const bool on = !lua_isnil(L, -1) && cvarTruth(lua_tostring(L, -1));
    lua_settop(L, 1);
    luaPushOneOrNil(L, on);
    return 1;
}

/// The registration flags of the CVar by that lower-case name (0x00767460 and
/// the CVar's +0x1c), or none when no CVar has that name.
///
/// Registered are the client's own, the ones RegisterCVar made, and the ones
/// in the saved file or set since - the client registers every name it reads
/// from Config.wtf (0x007681f0), with no flags.
static std::optional<uint32_t> registeredCVarFlags(const std::string& lower) {
    if (auto flags = clientCVarFlags(lower)) {
        if (reregisteredClientCVars().count(lower)) {
            return *flags & ~(kCVarStoredWithAccount | kCVarStoredWithCharacter);
        }
        return flags;
    }
    if (scriptRegisteredCVars().count(lower) || cvarStore().count(lower)) return 0u;
    return std::nullopt;
}

// RegisterCVar("cvar" [, default]) (0x0050ff30 -> 0x0050fea0): a CVar of the
// addon's own, with no flags, defaulting to the value given or to "0". One
// that exists keeps its value and default and loses its server storage.
static int lua_RegisterCVar(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: RegisterCVar(\"cvar\" [, default])");
    std::string n = lua_tostring(L, 1);
    if (n.empty()) return 0;
    toLowerInPlace(n);
    if (clientCVarFlags(n)) {
        reregisteredClientCVars().insert(n);
        return 0;
    }
    if (scriptRegisteredCVars().count(n)) return 0;
    scriptRegisteredCVars()[n] = lua_isstring(L, 2) ? lua_tostring(L, 2) : "0";
    return 0;
}

// GetCVarInfo("cvar") → value, defaultValue, storedWithAccount, storedWithCharacter
// (0x0050ff50): the two flags 1 or nil; all four nil for a CVar that is not
// there, a hidden one included.
static int lua_GetCVarInfo(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetCVarInfo(\"cvar\")");
    std::string n = lua_tostring(L, 1);
    toLowerInPlace(n);
    const auto flags = registeredCVarFlags(n);
    if (!flags || (*flags & kCVarHidden)) {
        for (int i = 0; i < 4; ++i) lua_pushnil(L);
        return 4;
    }
    lua_pushvalue(L, 1);
    lua_GetCVar(L);
    lua_remove(L, -2);
    lua_pushvalue(L, 1);
    lua_GetCVarDefault(L);
    lua_remove(L, -2);
    if (*flags & kCVarStoredWithAccount) lua_pushnumber(L, 1); else lua_pushnil(L);
    if (*flags & kCVarStoredWithCharacter) lua_pushnumber(L, 1); else lua_pushnil(L);
    return 4;
}

/// GetCVarAbsoluteMin and GetCVarAbsoluteMax (0x00514f60, 0x00515010): only
/// extShadowQuality has bounds, the lowest level and the highest the renderer
/// takes; every other CVar answers nil, and a name that is no CVar raises.
static int cvarAbsoluteBound(lua_State* L, bool max, const char* usage) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "%s", usage);
    std::string n = lua_tostring(L, 1);
    toLowerInPlace(n);
    const auto flags = registeredCVarFlags(n);
    if (!flags || (*flags & kCVarHidden)) {
        return luaL_error(L, "Couldn't find CVar named '%s'", lua_tostring(L, 1));
    }
    if (n != "extshadowquality") {
        lua_pushnil(L);
        return 1;
    }
    // The client's device answers 5 (0x00873f50); this renderer's levels stop
    // at 4 (Renderer::initialize clamps the stored level to 0-4), and a level
    // above that would be one nothing draws.
    lua_pushnumber(L, max ? 4 : 0);
    return 1;
}
static int lua_GetCVarAbsoluteMin(lua_State* L) {
    return cvarAbsoluteBound(L, false, "Usage: GetCVarAbsoluteMin(\"cvar\")");
}
static int lua_GetCVarAbsoluteMax(lua_State* L) {
    return cvarAbsoluteBound(L, true, "Usage: GetCVarAbsoluteMax(\"cvar\")");
}

/// The payload this client announces a CVar change with, for the changes *it*
/// makes - its own settings window, which is not one of FrameXML's panels.
///
/// A change the interface makes needs none of this: SetCVar's third argument is
/// the announcement and the binding forwards it (see lua_SetCVar), so a panel
/// that declares `event = "SHOW_BUFF_DURATION_TEXT"` gets heard as that. What is
/// written here is what this window announces instead, and it is only ever as
/// right as the pairs below: FrameXML's settings tables say what a CVar is
/// announced as, in two places -
///
///     ["REMOVE_CHAT_DELAY"] = { default = "0", cvar = "removeChatDelay",
///                               event = "REMOVE_CHAT_DELAY_TEXT" }
///
/// in interfaceoptionsframe.lua, and self.cvar beside self.cvarLabel in the
/// status-text bars' OnLoad. Framing this as a name-to-label mapping the binary
/// was assumed to hold was what made it wrong: the transform below answers
/// BUFF_DURATIONS for buffDurations, and every listener compares
/// SHOW_BUFF_DURATION_TEXT, so a change made in this window reached the CVar and
/// never the frames listening for it. tools/framexml_cvar_label_check.py reads
/// those declarations and reports where this table disagrees with them.
///
/// The transform is the fallback for the CVars that have no declared pair, where
/// the only evidence of what the interface expects is the comparison itself:
/// `arg1 == "DISPLAY_FREE_BAG_SLOTS"` has no settings table entry beside it, and
/// a window-driven change to displayFreeBagSlots is the only way that setting
/// ever moves here.
static std::string cvarLabelFor(const std::string& name) {
    // The pairs FrameXML declares, which the transform below would get wrong.
    static const std::pair<const char*, const char*> kNamed[] = {
        // The status-text bars, which set both halves in their OnLoad.
        {"playerstatustext",       "STATUS_TEXT_PLAYER"},
        {"partystatustext",        "STATUS_TEXT_PARTY"},
        {"petstatustext",          "STATUS_TEXT_PET"},
        {"targetstatustext",       "STATUS_TEXT_TARGET"},
        // Compared in TextStatusBar_OnEvent with no declaration beside it; the
        // percent text has no checkbox of its own, which is why.
        {"statustextpercentage",   "STATUS_TEXT_PERCENT"},
        // interfaceoptionsframe.lua's table, which is where the panels that use
        // the old SetBinding-style rows say what each CVar is announced as.
        {"alwaysshowactionbars",   "ALWAYS_SHOW_MULTIBARS_TEXT"},
        {"autolootdefault",        "AUTO_LOOT_DEFAULT_TEXT"},
        {"autoquestwatch",         "AUTO_QUEST_WATCH_TEXT"},
        {"buffdurations",          "SHOW_BUFF_DURATION_TEXT"},
        {"displayworldpvpobjectives", "WORLD_PVP_OBJECTIVES_DISPLAY"},
        {"enablecombattext",       "SHOW_COMBAT_TEXT_TEXT"},
        {"fctauras",               "COMBAT_TEXT_SHOW_AURAS_TEXT"},
        {"fctcombatstate",         "COMBAT_TEXT_SHOW_COMBAT_STATE_TEXT"},
        {"fctcombopoints",         "COMBAT_TEXT_SHOW_COMBO_POINTS_TEXT"},
        {"fctdamagereduction",     "COMBAT_TEXT_SHOW_RESISTANCES_TEXT"},
        {"fctdodgeparrymiss",      "COMBAT_TEXT_SHOW_DODGE_PARRY_MISS_TEXT"},
        {"fctenergygains",         "COMBAT_TEXT_SHOW_ENERGIZE_TEXT"},
        {"fctfriendlyhealers",     "COMBAT_TEXT_SHOW_FRIENDLY_NAMES_TEXT"},
        {"fcthonorgains",          "COMBAT_TEXT_SHOW_HONOR_GAINED_TEXT"},
        {"fctlowmanahealth",       "COMBAT_TEXT_SHOW_LOW_HEALTH_MANA_TEXT"},
        {"fctperiodicenergygains", "COMBAT_TEXT_SHOW_PERIODIC_ENERGIZE_TEXT"},
        {"fctreactives",           "COMBAT_TEXT_SHOW_REACTIVES_TEXT"},
        {"fctrepchanges",          "COMBAT_TEXT_SHOW_REPUTATION_TEXT"},
        {"hidepartyinraid",        "HIDE_PARTY_INTERFACE_TEXT"},
        {"lockactionbars",         "LOCK_ACTIONBAR_TEXT"},
        {"lootundermouse",         "LOOT_UNDER_MOUSE_TEXT"},
        {"questfadingdisable",     "SHOW_QUEST_FADING_TEXT"},
        {"removechatdelay",        "REMOVE_CHAT_DELAY_TEXT"},
        {"showarenaenemycastbar",  "SHOW_ARENA_ENEMY_CASTBAR_TEXT"},
        {"showarenaenemyframes",   "SHOW_ARENA_ENEMY_FRAMES_TEXT"},
        {"showarenaenemypets",     "SHOW_ARENA_ENEMY_PETS_TEXT"},
        {"showcastablebuffs",      "SHOW_CASTABLE_BUFFS_TEXT"},
        {"showcastabledebuffs",    "SHOW_CASTABLE_DEBUFFS_TEXT"},
        {"showdispeldebuffs",      "SHOW_DISPELLABLE_DEBUFFS_TEXT"},
        {"shownewbietips",         "SHOW_NEWBIE_TIPS_TEXT"},
        {"showpartybackground",    "SHOW_PARTY_BACKGROUND_TEXT"},
        {"showpartypets",          "SHOW_PARTY_PETS_TEXT"},
        {"showtargetoftarget",     "SHOW_TARGET_OF_TARGET_TEXT"},
        {"targetoftargetmode",     "SHOW_TARGET_OF_TARGET_STATE"},
        // Not a label at all: the one writer of chatStyle announces it as its
        // own name (interfaceoptionspanels.lua:962), and floatingchatframe's
        // Click-anywhere button compares exactly that.
        {"chatstyle",              "chatStyle"},
        // Compared by that same Click-anywhere button, and declared nowhere:
        // the social panel row for this CVar names its text and no event, so
        // the original client never announces it and the button only ever
        // updates from the chatStyle change beside it. This window drives the
        // CVar (settings_schema.cpp), and the comparison says what the frame is
        // waiting for, so that is what this announces - under the transform it
        // would be WHOLE_CHAT_WINDOW_CLICKABLE, which nothing reads.
        {"wholechatwindowclickable", "CHAT_WHOLE_WINDOW_CLICKABLE"},
    };
    std::string key(name);
    toLowerInPlace(key);
    for (const auto& [cvar, label] : kNamed) {
        if (key == cvar) return label;
    }
    // showTargetCastbar → SHOW_TARGET_CASTBAR, displayFreeBagSlots →
    // DISPLAY_FREE_BAG_SLOTS, xpBarText → XP_BAR_TEXT.
    std::string out;
    for (size_t i = 0; i < name.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        if (i > 0 && std::isupper(c) && !std::isupper(static_cast<unsigned char>(name[i - 1]))) {
            out += '_';
        }
        out += static_cast<char>(std::toupper(c));
    }
    return out;
}

// SetCVar(name, value [, scriptCVar])
/// Everything a CVar does besides being remembered.
///
/// Split out of lua_SetCVar so the same work can be done for the values
/// restored from disk. loadStoredCVars fills the map directly - it has to, it
/// runs before any of these services exist - so without this every setting
/// here was saved on exit and never applied again. The panel read the stored
/// value back and showed it correctly while the client ran on the default,
/// which is the shape of "I set it, it looks set, and nothing happened".
///
/// CVAR_UPDATE is deliberately left behind in lua_SetCVar: that event says
/// somebody changed a setting, which is not what restoring one is.
static void applyCVarSideEffects(lua_State* L, const std::string& key,
                                 const std::string& value) {
    // A sound CVar is a setting, not a note. Without this the interface's
    // volume keys and its Sound options both wrote to a map nobody read, so
    // turning music off left it playing.
    // The interface's own scale, which is the widget tree's to keep - not a
    // client setting, and not the ImGui window scale beside it in the settings
    // window. Those are two different interfaces that happen to share a word.
    // The power UnitPower and the cast read (0x0071c2e0).
    // 0x007f39b0: below level 2 the blood spurt's texture is its low or
    // medium one.
    // 0x0052a930: taintLog above 0 turns the taint log on, written beside
    // the session log as taint.log (the client's Logs\\taint.log).
    if (key == "taintlog") {
        const auto dir = core::Logger::getInstance().logDirectory();
        taint::setLogLevel(std::atoi(value.c_str()),
                           dir.empty() ? std::string() : (dir / "taint.log").string());
    }
    if (key == "violencelevel") {
        const int level = game::spell_visual::violenceLevel(value);
        static constexpr const char* kSpurt[2] = {"BloodSpurtSmall01_Low.blp", "BloodSpurtSmall01_Medium.blp"};
        if (level >= 2) rendering::M2Renderer::setTextureSubstitution({}, {});
        else rendering::M2Renderer::setTextureSubstitution("BloodSpurtSmall01.blp", kSpurt[level]);
    }
    if (key == "predictedpower") {
        if (auto* gh = getGameHandler(L)) gh->setPredictedPowerEnabled(value != "0");
    }
    // 0x00512750 -> 0x00508260(value, 0): Guild Recruitment joined or left
    // with the option.
    if (key == "guildrecruitmentchannel" && !g_replayingStoredCVars) {
        if (auto* gh = getGameHandler(L))
            if (auto* chat = gh->getChatHandler()) chat->guildRecruitmentOptionSet(std::atoi(value.c_str()) != 0);
    }
    // 0x00512730 -> 0x005ca870: the guild roster lists those offline or not.
    if (key == "guildshowoffline") guildShowOfflineCVarSet(L, std::atoi(value.c_str()) != 0);
    if (key == "uiscale") {
        if (auto* tree = getWidgetTree(L)) {
            // Only when the switch beside it is on. Otherwise the stored value
            // is kept for when it is turned back on, but not applied. A switch
            // never written is off: useUiScale's registered default is "0", as
            // GetCVar reads it above (T631 - a "1" fallback here applied every
            // SetCVar('uiScale') while the box showed unticked).
            const std::string useIt = cvarValueOr(L, "useuiscale", "0");
            if (useIt != "0") {
                tree->setUserScale(static_cast<float>(std::atof(value.c_str())));
            }
        }
    }
    // The minimap's zoom (minimapZoom, minimapInsideZoom) is not put back
    // here: each world entry takes both levels from the CVars and says
    // MINIMAP_UPDATE_ZOOM once (0x007f6730, Application::takeMinimapZoomOnEntry).
    // A SetCVar while playing moves no map, as the CVar has no callback.
    // Unticking it puts the interface back to the size the screen's own height
    // gives, which is what the tick means: use a scale of mine rather than the
    // default. It did nothing at all before - the box moved and the interface
    // stayed exactly as it was, at whatever scale had been set.
    // Camera Following Style, whose one meaningful distinction here is its
    // first option: "Never adjust camera" against the three that do. The
    // client has the same switch already, reached from its own panel, so this
    // is routed into that setting rather than to the camera directly - two
    // controls over one value, which is what setSettingValue exists for, and
    // it persists on the way past.
    // Chat Style, which is this client's "Chat box always visible" seen from
    // the interface's own Social panel. Routed into the setting so the two
    // controls cannot disagree - and so the read above, which answers from the
    // setting, sees what the panel chose.
    if (key == "chatstyle" && !g_replayingStoredCVars) {
        if (auto* svc = getLuaServices(L); svc && svc->setClientSetting) {
            svc->setClientSetting("chatboxvisible", value == "classic" ? "0" : "1");
        }
    }
    // Windowed mode, which is the fullscreen row the other way round. Applied
    // to the row at once rather than left for RestartGx: with the Resolution
    // page's box retired, an addon's write is the only kind there is.
    if (key == "gxwindow" && !g_replayingStoredCVars) {
        if (auto* svc = getLuaServices(L); svc && svc->setClientSetting) {
            svc->setClientSetting("fullscreen", value == "0" ? "1" : "0");
        }
    }
    // Mouse Look Speed needs nothing here: it is bound to the mouse sensitivity
    // setting in kClientCVars with the client's own 0.00125 between the two
    // units, and that table converts in both directions. Handled here it passed
    // its number through unchanged, which only stayed safe because the shipped
    // slider was redrawn on this client's scale - on its own 90 to 270 it would
    // have handed the camera 90 degrees per movement of the mouse.
    // Pitch, for the writes that name only it - the console's SetCVar, an addon.
    // The shipped slider never writes this name on its own (it writes it as half
    // its own value, and the yaw row above takes that share through the
    // setting), so this is the whole of what such a write does: the client turns
    // 1/600 of a degree per movement of the mouse per unit of it (0x006020b0).
    // Touching the look slider afterwards takes the pitch back to its share, as
    // moving that slider in the original writes its half of the pair too.
    // Mouse Sensitivity: the pointer's own speed while the game has the focus
    // (0x004015e0 -> 0x0086a070), not the camera's - see core/pointer_speed.
    if (key == "mousespeed") core::pointer_speed::setMouseSpeed(static_cast<float>(std::atof(value.c_str())));
    if (key == "camerapitchmovespeed") {
        if (auto* svc = getLuaServices(L); svc && svc->getCameraController) {
            if (auto* cc = svc->getCameraController()) {
                cc->setMousePitchSensitivity(
                    static_cast<float>(std::atof(value.c_str())) * 0.0016666667f);
            }
        }
    }
    // Loop Music. The checkbox says Loop Music and the CVar behind it says
    // ZoneMusicNoDelay: the zone's next track follows without the silence
    // between them (0x004c87d0). A track still plays once.
    if (key == "sound_zonemusicnodelay") {
        if (auto* svc = getLuaServices(L); svc && svc->setZoneMusicNoDelay) {
            svc->setZoneMusicNoDelay(value != "0");
        }
    }
    // Ground Clutter Radius, in yards and used as it stands.
    if (key == "groundeffectdist") {
        if (auto* svc = getLuaServices(L); svc && svc->setGroundDetailDistance) {
            svc->setGroundDetailDistance(static_cast<float>(std::atof(value.c_str())));
        }
    }

    // Texture Filtering, offered as levels 0 to 5 rather than as a number of
    // samples: each step doubles, and the last two are both the 16x that is
    // every desktop GPU's maximum. The panel marks this one gameRestart, so
    // what it changes is the textures loaded from here on.
    if (key == "texturefilteringmode") {
        if (auto* svc = getLuaServices(L); svc && svc->setAnisotropyLimit) {
            const int level = std::clamp(std::atoi(value.c_str()), 0, 5);
            svc->setAnisotropyLimit(static_cast<float>(std::min(1 << level, 16)));
        }
    }

    // Environment Detail, offered as 0.5 to 1.5 and passed on as it stands.
    if (key == "environmentdetail") {
        if (auto* svc = getLuaServices(L); svc && svc->setEnvironmentDetail) {
            svc->setEnvironmentDetail(static_cast<float>(std::atof(value.c_str())));
        }
    }

    // Particle Density, which the panel already offers as a fraction - 0.1 to
    // 1 - so it needs no conversion, only passing on.
    if (key == "particledensity") {
        if (auto* svc = getLuaServices(L); svc && svc->setParticleDensity) {
            svc->setParticleDensity(static_cast<float>(std::atof(value.c_str())));
        }
    }

    // weatherDensity, 0 to 3, as the client takes it (0x00784040).
    if (key == "weatherdensity") {
        if (auto* svc = getLuaServices(L); svc && svc->setWeatherDensity) {
            svc->setWeatherDensity(static_cast<float>(std::atof(value.c_str())));
        }
    }
    if (key == "useuiscale") {
        if (auto* tree = getWidgetTree(L)) {
            if (value == "0") {
                // The default: the client's for the screen (0x0051fb80), or on
                // a phone the largest the frames fit at.
                tree->useDefaultUserScale();
            } else {
                tree->setUserScale(
                    static_cast<float>(std::atof(cvarValueOr(L, "uiscale", "1").c_str())));
            }
        }
    }
    // The table first: these are settings the client owns and the panels drive.
    if (const auto* binding = findClientCVar(key)) {
        if (auto* svc = getLuaServices(L); svc && svc->setClientSetting) {
            // The store is the source here, so what the setting does with the
            // value must not come back and overwrite it.
            g_applyingCVarToSetting = true;
            if (binding->scale != 1.0) {
                svc->setClientSetting(binding->setting,
                                      ui::settingNumberText(std::atof(value.c_str()) *
                                                            binding->scale));
            } else {
                svc->setClientSetting(binding->setting, value);
            }
            g_applyingCVarToSetting = false;
        }
    }
    // The four the client owns go to its settings, which then apply and save.
    // Both systems used to write the same AudioEngine - the CVar store from
    // here and the settings panel from its own sliders - and whichever ran last
    // won. A client left muted by its own setting came back silent however the
    // interface's Sound panel was set, because the next thing to touch the
    // settings slammed the master volume back to zero.
    if (key == "sound_mastervolume" || key == "sound_musicvolume" ||
        key == "sound_ambiencevolume" || key == "sound_enableallsound") {
        if (auto* svc = getLuaServices(L); svc && svc->setAudioSetting) {
            const char* which = key == "sound_mastervolume"   ? "master"
                              : key == "sound_musicvolume"    ? "music"
                              : key == "sound_ambiencevolume" ? "ambient"
                                                              : "enableall";
            svc->setAudioSetting(which, static_cast<float>(std::atof(value.c_str())));
            return;
        }
        applySoundCVars(L);
    }
    else if (key.rfind("sound_", 0) == 0) applySoundCVars(L);
    // The one other CVar this client acts on. "0" is the only false value a
    // CVar carries - and it arrives as a string, which in Lua would be true.
    else if (key == "autoselfcast") {
        if (auto* gh = getGameHandler(L)) gh->setAutoSelfCast(value != "0");
    }
    // A modified click, kept in the store so it survives a restart. The Lua
    // table the click handlers read is written here as well, both when the
    // store is replayed at start-up - after Bindings.xml has put the defaults
    // in it - and when an addon writes the CVar itself.
    else if (key.rfind("modifiedclick_", 0) == 0) {
        std::string action = key.substr(14);
        for (char& c : action) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        lua_getglobal(L, "__WoweeModifiedClick");
        if (lua_istable(L, -1)) {
            lua_pushstring(L, value.c_str());
            lua_setfield(L, -2, action.c_str());
        }
        lua_pop(L, 1);
    }
}

/// Apply what was loaded from disk, once the services behind it exist.
///
/// Called after the interface is up rather than at load: the store is filled
/// before any renderer, camera or audio manager is wired, and every branch
/// above checks its service and would quietly do nothing that early - which is
/// indistinguishable from the fault this exists to fix.
std::string storedCVarValue(const std::string& key, const std::string& fallback) {
    // The store first, for a call made after the interface is up; the file
    // otherwise, which is the case this exists for - read once and kept
    // (cvarFileSnapshot) until this process loads or writes it again.
    std::string wanted = key;
    toLowerInPlace(wanted);
    if (auto it = cvarStore().find(wanted); it != cvarStore().end()) return it->second;

    CVarFileSnapshot& snapshot = cvarFileSnapshot();
    if (!snapshot.valid) {
        snapshot.values.clear();
        snapshot.valid = true;
        std::ifstream in(cvarStorePath());
        std::string line;
        while (in.is_open() && std::getline(in, line)) {
            const size_t eq = line.find('=');
            if (eq == std::string::npos || eq == 0) continue;
            std::string k = line.substr(0, eq);
            toLowerInPlace(k);
            // The first row for a key, as reading line by line answered.
            snapshot.values.emplace(std::move(k), line.substr(eq + 1));
        }
    }
    if (auto it = snapshot.values.find(wanted); it != snapshot.values.end()) return it->second;
    return fallback;
}

/// What the MCP server's doing has changed of the account's CVars, as it was -
/// nothing for one that had no value -, to be put back as the client ends.
static std::map<std::string, std::optional<std::string>>& cvarsToPutBack() {
    static std::map<std::string, std::optional<std::string>> cvars;
    return cvars;
}

/// A CVar by its lower-case name is about to be another.
static void noteCVarChange(const std::string& key, const std::string& value) {
    const auto existing = cvarStore().find(key);
    const bool had = existing != cvarStore().end();
    const std::string before = had ? existing->second : std::string(clientCVarDefault(key).value_or(""));
    if (before == value) return;
    const auto flags = registeredCVarFlags(key).value_or(0u);
    const int kind = (flags & kCVarStoredWithAccount) != 0 ? 0 : (flags & kCVarStoredWithCharacter) != 0 ? 1 : -1;
    if (!mcp::gate::noteSetting(key, before, value, kind)) {
        // A person's: it stays.
        cvarsToPutBack().erase(key);
        return;
    }
    if (kind == 0)
        cvarsToPutBack().try_emplace(key, had ? std::optional<std::string>(existing->second) : std::nullopt);
}

void putBackCVars() {
    if (cvarsToPutBack().empty()) return;
    for (const auto& [key, value] : cvarsToPutBack()) {
        if (value) cvarStore()[key] = *value;
        else cvarStore().erase(key);
    }
    cvarsToPutBack().clear();
    saveStoredCVars();
}

void setStoredCVar(const std::string& key, const std::string& value) {
    if (!cvarStoreLoaded()) loadStoredCVars();
    std::string k = key;
    toLowerInPlace(k);
    const auto existing = cvarStore().find(k);
    if (existing != cvarStore().end() && existing->second == value) return;
    noteCVarChange(k, value);
    cvarStore()[k] = value;
    saveStoredCVars();
}

std::string accountConfigText(bool perCharacter) {
    // config-cache.wtf (AccountData type 0 or 1): a SET line for every CVar
    // the player has set whose registration keeps it with the account or with
    // the character.
    if (!cvarStoreLoaded()) loadStoredCVars();
    const uint32_t want = perCharacter ? kCVarStoredWithCharacter : kCVarStoredWithAccount;
    std::vector<const std::pair<const std::string, std::string>*> rows;
    for (const auto& kv : cvarStore()) {
        const auto flags = registeredCVarFlags(kv.first);
        if (flags && (*flags & want) && kv.second.find('\n') == std::string::npos) rows.push_back(&kv);
    }
    std::sort(rows.begin(), rows.end(), [](const auto* a, const auto* b) { return a->first < b->first; });
    std::string out;
    for (const auto* kv : rows) out += "SET " + kv->first + " \"" + kv->second + "\"\n";
    return out;
}

/// CVars by lower-case name, and what hangs on them.
static void takeCVars(lua_State* L, const std::vector<std::pair<std::string, std::string>>& values) {
    for (const auto& [key, value] : values) {
        const auto it = cvarStore().find(key);
        if (it != cvarStore().end() ? it->second == value : clientCVarDefault(key) == std::string_view(value)) continue;
        cvarStore()[key] = value;
        if (L) applyCVarSideEffects(L, key, value);
    }
}

void applyAccountConfigText(lua_State* L, bool perCharacter, const std::string& text) {
    // What the realm keeps wins over what this computer has: the account's one
    // CVar at a time, the character's all of them (0x00518bf0), and only for a
    // CVar that belongs in that copy.
    if (!cvarStoreLoaded()) loadStoredCVars();
    const uint32_t want = perCharacter ? kCVarStoredWithCharacter : kCVarStoredWithAccount;
    std::vector<std::pair<std::string, std::string>> values;
    if (perCharacter) values = characterCVars(text);
    else for (const auto& [key, value] : configCacheValues(text)) values.emplace_back(key, value);
    std::erase_if(values, [want](const auto& kv) {
        const auto flags = registeredCVarFlags(kv.first);
        return !flags || (*flags & want) == 0;
    });
    takeCVars(L, values);
    saveStoredCVars();
}

bool beginCharacterConfig(lua_State* L, const std::string& path, bool keepWithout) {
    if (path.empty()) return false;
    std::error_code ec;
    if (characterConfigPath() == path) return std::filesystem::exists(path, ec);
    if (!cvarStoreLoaded()) loadStoredCVars();
    std::ifstream in(path, std::ios::binary);
    const bool kept = in.is_open();
    std::stringstream text;
    if (kept) text << in.rdbuf();
    in.close();
    characterConfigPath() = path;
    characterConfigWritten() = text.str();
    if (kept || !keepWithout) applyAccountConfigText(L, true, text.str());
    else saveStoredCVars();
    return kept;
}

void noteClientSettingChanged(const std::string& settingKey, const std::string& value) {
    if (g_applyingCVarToSetting) return;
    for (const auto& binding : kClientCVars) {
        if (settingKey != binding.setting) continue;
        if (!cvarStoreLoaded()) loadStoredCVars();
        // Back into the CVar's own units, the same conversion GetCVar makes.
        const std::string text =
            binding.scale != 1.0
                ? ui::settingNumberText(std::atof(value.c_str()) / binding.scale)
                : value;
        auto it = cvarStore().find(binding.cvar);
        if (it != cvarStore().end() && it->second == text) return;
        noteCVarChange(binding.cvar, text);
        cvarStore()[binding.cvar] = text;
        saveStoredCVars();
        return;
    }
}

void applySoundCVarSideEffects(lua_State* L) { applySoundCVars(L); }

bool replayingStoredCVars() { return g_replayingStoredCVars; }

void applyStoredCVarSideEffects(lua_State* L) {
    g_replayingStoredCVars = true;
    for (const auto& [key, value] : cvarStore()) {
        applyCVarSideEffects(L, key, value);
    }
    g_replayingStoredCVars = false;
    LOG_INFO("CVars: applied ", cvarStore().size(), " stored values");
}

/// What GetCVar answers for an already lower-cased name.
///
/// The listing and the two console setters read through this rather than out of
/// the store, because the store is only one of the places an answer comes from:
/// the interface's own scale, the client settings behind the kClientCVars
/// bindings and the switches the game handler keeps each answer for themselves.
/// A listing that read the map would print values the panels are not using,
/// which is the disagreement this file keeps having to chase down.
static std::string cVarAnswer(lua_State* L, const std::string& lower) {
    // In a frame of its own: GetCVar reads its argument at index 1, which
    // inside a binding (SetGuildRosterShowOffline) is that binding's own
    // first argument - a checkbox's nil or boolean raised GetCVar's usage.
    lua_pushcfunction(L, lua_GetCVar);
    lua_pushstring(L, lower.c_str());
    lua_call(L, 1, 1);
    const char* v = lua_tostring(L, -1);
    std::string out = v ? v : "";
    lua_pop(L, 1);
    return out;
}

/// The default string the client holds on the CVar object (+0x40), or false when
/// it states none for the name.
static bool cVarStatedDefault(lua_State* L, const std::string& lower, std::string& out) {
    bool stated = false;
    pushCvarDefault(L, lower, &stated);
    const char* v = lua_tostring(L, -1);
    const bool answered = stated && v != nullptr;
    if (answered) out = v;
    lua_pop(L, 1);
    return answered;
}

/// A camera CVar's range check (0x005fd630-0x005fd8c0): false, with the
/// console told, when the value is outside it and must not be written.
static bool cvarValueInRange(const std::string& lower, const std::string& value) {
    if (cameraCVarAccepts(lower, value)) return true;
    const auto range = cameraCVarRange(lower);
    char line[96];
    std::snprintf(line, sizeof(line), "Value out of range (%f - %f)",
                  static_cast<double>(range->min), static_cast<double>(range->max));
    LOG_INFO("Console: ", line);
    return false;
}

/// The console commands' write: the store, the file, and back into whatever
/// reads the CVar - and nothing else. No CVAR_UPDATE, because the client's
/// reset path assigns the CVar's own string (0x0047cf80) and raises no event;
/// see the note on resetStoredCVar in the header.
static void writeCVarFromConsole(lua_State* L, const std::string& lower,
                                 const std::string& target) {
    // And before any of it, for a CVar registered read-only - the `>> 2 & 1` test
    // both setters make on the registration flags (kCVarReadOnly). Bit 8, which
    // the interface's SetCVar treats as read-only as well, is not part of that
    // test, so it is not part of this one either.
    if (auto flags = clientCVarFlags(lower); flags && (*flags & kCVarReadOnly)) return;
    // 0x00766990 and 0x00766a20 both stop short when the value the CVar already
    // has is the one they were about to write, and compare case-insensitively
    // doing it (0x0076e780 is the A-Z fold - not the case-sensitive compare
    // 0x00767220 uses to decide which parentheticals to print).
    std::string current = cVarAnswer(L, lower);
    std::string wanted = target;
    toLowerInPlace(current);
    toLowerInPlace(wanted);
    if (current == wanted) return;
    if (!cvarValueInRange(lower, target)) return;
    cvarStore()[lower] = target;
    saveStoredCVars();
    applyCVarSideEffects(L, lower, target);
}

void setCVarFromConsole(lua_State* L, const std::string& name, const std::string& value) {
    if (!L || name.empty()) return;
    // The client's lookup of the name is the case-insensitive one (0x0055f4d0),
    // and a lookup that fails is not an error here: 0x007681f0 goes on to
    // register the name with no flags and assign the value anyway. The store is
    // the same kind of list, so writing the key is the registration.
    std::string lower = name;
    toLowerInPlace(lower);
    writeCVarFromConsole(L, lower, value);
}

std::vector<CVarConsoleRow> cVarConsoleRows(lua_State* L) {
    std::vector<CVarConsoleRow> rows;
    if (!L) return rows;
    // The client walks one linked list of every CVar object it owns, so the
    // listing is every name in it: the client's own, the ones RegisterCVar made,
    // and every name a config line or a SetCVar mentioned - the client registers
    // those as it reads them too (0x007681f0), with no flags. Hidden CVars
    // included: the list is the client's own inventory, not what an addon may
    // ask about, so GetCVarInfo's reticence about a hidden name does not reach
    // it.
    std::vector<std::pair<std::string, std::string>> names;  // spelling, key
    std::unordered_set<std::string> seen;
    const auto add = [&](std::string spelling, std::string key) {
        if (!seen.insert(key).second) return;
        names.emplace_back(std::move(spelling), std::move(key));
    };
    for (std::string_view registered : clientCVarNames()) {
        std::string key(registered);
        toLowerInPlace(key);
        add(std::string(registered), std::move(key));   // the client's own spelling
    }
    for (const auto& [key, value] : scriptRegisteredCVars()) add(key, key);
    for (const auto& [key, value] : cvarStore()) add(key, key);
    // Alphabetically, which is this table's order rather than the client's
    // registration order; see clientCVarNames.
    std::sort(names.begin(), names.end(),
              [](const auto& a, const auto& b) { return a.second < b.second; });

    rows.reserve(names.size());
    for (const auto& [spelling, key] : names) {
        CVarConsoleRow row;
        row.name = spelling;
        row.value = cVarAnswer(L, key);
        // Both halves are left empty when they are not to be printed: no default
        // string on the object at all (this client states one per name it has
        // looked at, and the stand-in at the end of that chain is not one), or
        // the same string the CVar already has. That compare is case-sensitive in
        // the client, unlike the setters' - so a value differing only in case is
        // listed as changed, and no write is made for it.
        std::string def;
        if (cVarStatedDefault(L, key, def) && def != row.value) row.defaultValue = def;
        if (auto it = cvarStartupValues().find(key);
            it != cvarStartupValues().end() && it->second != row.value) {
            row.resetValue = it->second;
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

bool cVarConsoleHas(const std::string& name) {
    std::string key(name);
    toLowerInPlace(key);
    // The client's lookup (0x0055f4d0) is a hash table keyed on the lower-cased
    // name compared case-insensitively, and it answers for a hidden CVar as
    // readily as for any other - unlike SetCVar's own lookup, which hides those.
    return clientCVarFlags(key).has_value() || scriptRegisteredCVars().count(key) ||
           cvarStore().count(key);
}

void resetStoredCVar(lua_State* L, const std::string& name) {
    if (!L) return;
    std::string key(name);
    toLowerInPlace(key);
    // +0x4c then +0x40: the startup value, or the registered default for a name
    // this session's file did not mention. Neither is not "set it to nothing" -
    // 0x00766990 returns without writing at all.
    if (auto it = cvarStartupValues().find(key); it != cvarStartupValues().end()) {
        writeCVarFromConsole(L, key, it->second);
        return;
    }
    std::string def;
    if (cVarStatedDefault(L, key, def)) writeCVarFromConsole(L, key, def);
}

void restoreCVarDefault(lua_State* L, const std::string& name) {
    if (!L) return;
    std::string key(name);
    toLowerInPlace(key);
    // The mirror: 0x00766a20 reads +0x40 first and +0x4c only when there is no
    // registered default to put back.
    std::string def;
    if (cVarStatedDefault(L, key, def)) {
        writeCVarFromConsole(L, key, def);
        return;
    }
    if (auto it = cvarStartupValues().find(key); it != cvarStartupValues().end()) {
        writeCVarFromConsole(L, key, it->second);
    }
}

static int lua_SetCVar(lua_State* L) {
    // 0x00514c10: one that is not registered, or hidden, raises, and one that
    // is not to be written.
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: SetCVar(\"cvar\", value [, \"scriptCvar\")");
    const char* name = lua_tostring(L, 1);
    {
        std::string lower(name);
        toLowerInPlace(lower);
        const auto flags = registeredCVarFlags(lower);
        if (!flags || (*flags & kCVarHidden)) return luaL_error(L, "Couldn't find CVar named '%s'", name);
        if (*flags & (kCVarReadOnly | 0x100u)) return luaL_error(L, "\"%s\" is read-only", name);
    }
    // A number is as valid as a string here and FrameXML passes both; a
    // boolean is neither (0x0084e0e0), so that true writes "0" as nil does.
    std::string value;
    if (lua_isstring(L, 2)) {
        value = lua_tostring(L, 2);
    } else {
        // nil is how an unticked box reports itself, and these are written
        // straight through: SetCVar("questPOI", self:GetChecked()). Storing
        // the empty string for it would make GetCVar answer something that is
        // neither "0" nor a number, so tonumber(GetCVar(...)) - which the
        // options panels do - would give nil where it wanted a zero.
        value = "0";
    }
    // The same folding as the read side, or a value written as "uiScale"
    // would be invisible to a read of "uiscale".
    std::string key(name);
    toLowerInPlace(key);
    // T627: the interface scale is held to the slider's 0.64 to 2.0 (the
    // user's ceiling, WidgetTree::kMaxUserScale) as it is stored, so the
    // store, CVAR_UPDATE and the settings window's label say what is applied.
    if (key == "uiscale") {
        const char* text = value.c_str();
        char* end = nullptr;
        const double v = std::strtod(text, &end);
        if (end != text)
            value = ui::settingNumberText(std::clamp(v, static_cast<double>(ui::WidgetTree::kMinUserScale),
                                                     static_cast<double>(ui::WidgetTree::kMaxUserScale)));
    }
    // A camera CVar refuses a value outside its range and keeps the one it
    // had (0x007668c0 asks the CVar's check first); CVAR_UPDATE below goes
    // out all the same, as 0x00514c10 raises it whatever the write did.
    if (cvarValueInRange(key, value)) {
        const auto existing = cvarStore().find(key);
        const bool changed = (existing == cvarStore().end() || existing->second != value);
        if (changed) noteCVarChange(key, value);
        cvarStore()[key] = value;
        // Only on a real change. A slider drag calls SetCVar on every frame it
        // moves, and most of those calls set the value it already has.
        if (changed) saveStoredCVars();
        applyCVarSideEffects(L, key, value);
    }
    // What is announced is the caller's *third argument*, not a spelling of the
    // name. SetCVar's binding in the binary (FUN_00514c10, and the fire at
    // 0x00514cff) tests that argument for being a string or a number
    // (FUN_0084df60 - the argument slot's type against 3 and 4) and raises
    // CVAR_UPDATE only when it is, with that argument itself: the interface's
    // panels pass the label their own settings table declares, and a SetCVar
    // called without one says nothing to anyone. Inferring a label instead was
    // guessing at a payload the caller had already chosen: SetCVar("chatStyle",
    // v, "chatStyle") - the only writer floatingchatframe's Click-anywhere
    // button answers to - arrived as CHAT_STYLE and matched nothing, and the
    // thirty-plus pairs FrameXML spells out (buffDurations is announced as
    // SHOW_BUFF_DURATION_TEXT) arrived as BUFF_DURATIONS and matched nothing
    // either. lua_isstring answers true for a number, which is the binary's
    // rule: both types announce.
    //
    // The second event argument is this client's rather than the binary's. That
    // fire pushes one string under a "%s%s" format (0x009e1ad0), so the `value`
    // every FrameXML handler unpacks - TextStatusBar_OnEvent branches on it -
    // reads past the argument list. Sending the value is the answer the
    // handlers were written for; matching what the stack happened to hold is
    // not something worth reproducing.
    //
    // Through the engine in the registry, which is where the event puts itself;
    // the event tables are its business rather than this file's.
    if (!lua_isstring(L, 3)) return 0;
    const std::string payload = lua_tostring(L, 3);
    lua_getfield(L, LUA_REGISTRYINDEX, "wowee_lua_engine");
    auto* engine = static_cast<LuaEngine*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (engine) engine->fireEvent("CVAR_UPDATE", {payload, value});
    return 0;
}


static int lua_GetNumAddOns(lua_State* L) {
    lua_getfield(L, LUA_REGISTRYINDEX, "wowee_addon_count");
    return 1;
}

/// How many addons have an index (0x005f4ff0); the rest are known by name.
int listedAddonCount(lua_State* L) {
    lua_getfield(L, LUA_REGISTRYINDEX, "wowee_addon_count");
    const int count = static_cast<int>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    return count;
}

/// Pushes the addon registry table and resolves argument `arg` to a 1-based
/// index into it.
///
/// FrameXML passes either an index or a name to every addon query, so both
/// GetAddOnInfo and GetAddOnMetadata had to accept both, and each carried its
/// own copy of the search.
///
/// On success the table is left on the stack and the caller indexes it. On
/// failure the stack is left exactly as it was found and the answer is 0, so
/// the caller only has to push its own nil. Getting that asymmetry wrong is
/// how a binding leaks a table per call and the interpreter grows all session.
///
/// Names are matched exactly. FrameXML's own addon list passes back the name
/// it was given, so a case difference here would be one it introduced itself.
int pushAddonRegistryAndIndex(lua_State* L, int arg) {
    lua_getfield(L, LUA_REGISTRYINDEX, "wowee_addon_info");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        return 0;
    }

    int idx = 0;
    if (lua_isnumber(L, arg)) {
        idx = static_cast<int>(lua_tonumber(L, arg));
        if (idx > listedAddonCount(L)) idx = 0;
    } else if (lua_isstring(L, arg)) {
        const char* wanted = lua_tostring(L, arg);
        const int count = static_cast<int>(lua_objlen(L, -1));
        for (int i = 1; i <= count; i++) {
            lua_rawgeti(L, -1, i);
            lua_getfield(L, -1, "name");
            const char* name = lua_tostring(L, -1);
            lua_pop(L, 1);
            if (name && strcmp(name, wanted) == 0) { idx = i; lua_pop(L, 1); break; }
            lua_pop(L, 1);
        }
    }

    if (idx < 1) {
        lua_pop(L, 1);
        return 0;
    }
    return idx;
}

/// The index-or-name argument EnableAddOn, DisableAddOn and GetAddOnMetadata
/// take (0x00511840, 0x00511940, 0x00511430): a number, rounded, must be one
/// of the addons ("AddOn index must be in the range of 1 to %d"); a string is
/// taken as the name; anything else raises the call's usage line. Answers
/// the addon's name. Raises through lua_error, so it does not return then.
static std::string addonNameArg(lua_State* L, int arg, const char* usage) {
    if (lua_isnumber(L, arg)) {
        const long n = std::lround(lua_tonumber(L, arg));
        lua_getfield(L, LUA_REGISTRYINDEX, "wowee_addon_info");
        const int count = lua_istable(L, -1) ? listedAddonCount(L) : 0;
        if (n < 1 || n > count) {
            lua_pop(L, 1);
            luaL_error(L, "AddOn index must be in the range of 1 to %d", count);
            return {};
        }
        lua_rawgeti(L, -1, static_cast<int>(n));
        lua_getfield(L, -1, "name");
        std::string name = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
        lua_pop(L, 3);
        return name;
    }
    if (lua_isstring(L, arg)) return lua_tostring(L, arg);
    luaL_error(L, "%s", usage);
    return {};
}

static int lua_GetAddOnInfo(lua_State* L) {
    // Accept index (1-based) or addon name
    const int idx = pushAddonRegistryAndIndex(L, 1);
    if (idx < 1) { lua_pushnil(L); return 1; }

    lua_rawgeti(L, -1, idx);
    if (!lua_istable(L, -1)) { lua_pop(L, 2); lua_pushnil(L); return 1; }

    // name, title, notes, enabled, loadable, reason, security - seven, as
    // 0x00511240 gives them. addonlist.lua reads them in that order, the
    // fourth as the checkbox: a url there (a later client's) read every
    // addon as switched off.
    lua_getfield(L, -1, "name");
    lua_getfield(L, -2, "title");
    lua_getfield(L, -3, "notes");

    // The registry table and the entry are still underneath, and `return 7`
    // takes the top seven of the stack whatever they are. Leaving them there
    // shifted the answer by one: the entry table arrived as the name, the name
    // as the title, and loadable came back nil - falsy - so every addon read
    // as unloadable while the security string landed in newVersion. The pop
    // this replaces removed the last value pushed rather than either of them.
    lua_remove(L, -4);              // the addon info entry
    lua_remove(L, -4);              // the registry table

    // 4: enabled for this character, 1 or nil.
    {
        const char* name = lua_tostring(L, -3);
        auto* svc = getLuaServices(L);
        luaPushOneOrNil(L, !name || !svc || !svc->isAddOnEnabled || svc->isAddOnEnabled(name));
    }
    // 5 - 7: loadable, why not, and security (0x00511240, 0x005f4c90): one that
    // is loaded, or may be (0x005f7e90); an addon the server banned in
    // SMSG_ADDON_INFO is BANNED; a Blizzard one, whose signature the client
    // checks, is SECURE; anything else INSECURE.
    {
        const std::string name = lua_tostring(L, -4) ? lua_tostring(L, -4) : "";
        auto* gh = getGameHandler(L);
        auto* svc = getLuaServices(L);
        const auto* verdict = gh ? gh->addonVerdict(name) : nullptr;
        const bool finished = svc && svc->isAddOnFinished && svc->isAddOnFinished(name);
        const std::string why = !finished && svc && svc->addOnRefusal ? svc->addOnRefusal(name) : std::string();
        luaPushOneOrNil(L, why.empty());
        if (why.empty()) lua_pushnil(L);
        else lua_pushstring(L, why.c_str());
        lua_pushstring(L, verdict && verdict->banned          ? "BANNED"
                          : name.rfind("Blizzard_", 0) == 0 ? "SECURE"
                                                             : "INSECURE");
    }
    return 7;
}

/// The addon entry an IsAddOnLoadOnDemand or GetAddOnDependencies argument
/// names, left on the stack, as 0x00511a60 and 0x005179b0 resolve it: an index
/// out of range raises, a name nothing has answers false. Usage raised for
/// neither.
static bool pushAddonEntryForQuery(lua_State* L, const char* usage) {
    if (lua_type(L, 1) != LUA_TNUMBER && !lua_isstring(L, 1)) {
        luaL_error(L, "%s", usage);
        return false;
    }
    if (lua_type(L, 1) == LUA_TNUMBER) {
        const int count = listedAddonCount(L);
        const int64_t index = std::llround(lua_tonumber(L, 1));
        if (index < 1 || index > count) {
            luaL_error(L, "AddOn index must be in the range of 1 to %d", count);
            return false;
        }
    }
    const int idx = pushAddonRegistryAndIndex(L, 1);
    if (idx < 1) return false;
    lua_rawgeti(L, -1, idx);
    lua_remove(L, -2);
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return false; }
    return true;
}

// IsAddOnLoadOnDemand(index or "name") (0x00511a60): 1 for an addon whose
// TOC says LoadOnDemand, nil otherwise.
static int lua_IsAddOnLoadOnDemand(lua_State* L) {
    bool onDemand = false;
    if (pushAddonEntryForQuery(L, "Usage: IsAddOnLoadOnDemand(index or \"name\")")) {
        lua_getfield(L, -1, "loadOnDemand");
        onDemand = lua_toboolean(L, -1) != 0;
        lua_pop(L, 2);
    }
    if (onDemand) lua_pushnumber(L, 1); else lua_pushnil(L);
    return 1;
}

// GetAddOnDependencies(index or "name") (0x005179b0): the addons it requires,
// one value each.
static int lua_GetAddOnDependencies(lua_State* L) {
    if (!pushAddonEntryForQuery(L, "Usage: GetAddOnDependencies(index or \"name\")")) return 0;
    lua_getfield(L, -1, "dependencies");
    lua_remove(L, -2);
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return 0; }
    const int n = static_cast<int>(lua_objlen(L, -1));
    if (!lua_checkstack(L, n + 1)) { lua_pop(L, 1); return 0; }
    for (int i = 1; i <= n; ++i) lua_rawgeti(L, -i, i);
    lua_remove(L, -n - 1);
    return n;
}

// GetAddOnMetadata(addonNameOrIndex, key) → value
static int lua_GetAddOnMetadata(lua_State* L) {
    // 0x00511430: the addon, then the field as a string, or the usage line.
    static constexpr const char* kUsage = "Usage: GetAddOnMetadata(index or \"name\", \"variable\")";
    if (!lua_isnumber(L, 1) && !lua_isstring(L, 1)) return luaL_error(L, "%s", kUsage);
    const std::string addon = addonNameArg(L, 1, kUsage);
    if (!lua_isstring(L, 2)) return luaL_error(L, "%s", kUsage);
    const std::string key = lua_tostring(L, 2);
    lua_pushstring(L, addon.c_str());
    const int idx = pushAddonRegistryAndIndex(L, lua_gettop(L));
    if (idx < 1) { lua_pop(L, 1); lua_pushnil(L); return 1; }
    lua_rawgeti(L, -1, idx);
    if (!lua_istable(L, -1)) { lua_pop(L, 3); lua_pushnil(L); return 1; }
    lua_getfield(L, -1, "metadata");
    if (!lua_istable(L, -1)) { lua_pop(L, 4); lua_pushnil(L); return 1; }
    lua_getfield(L, -1, key.c_str());
    return 1;
}

// UnitBuff(unitId, index) / UnitDebuff(unitId, index)
// Returns: name, rank, icon, count, debuffType, duration, expirationTime, caster, isStealable, shouldConsolidate, spellId

static int lua_GetLocale(lua_State* L) {
    auto* svc = getLuaServices(L);
    auto* profile = svc && svc->expansionRegistry
        ? svc->expansionRegistry->getActive() : nullptr;
    lua_pushstring(L, profile ? profile->locale.c_str() : "enUS");
    return 1;
}

static int lua_GetBuildInfo(lua_State* L) {
    auto* svc = getLuaServices(L);
    auto* profile = svc && svc->expansionRegistry
        ? svc->expansionRegistry->getActive() : nullptr;
    if (!profile || profile->majorVersion >= 3) {
        // 0x0050f890: the version, the build and the build date as strings,
        // and the interface version.
        lua_pushstring(L, "3.3.5");
        lua_pushstring(L, "12340");
        lua_pushstring(L, "Jun 24 2010");
        lua_pushnumber(L, 30300);
        return 4;
    }

    const std::string version = profile->versionString();
    uint32_t tocVersion = 11200;
    if (profile->majorVersion == 2) tocVersion = 20400;
    else if (profile->majorVersion >= 3) tocVersion = 30300;

    lua_pushstring(L, version.c_str());
    lua_pushnumber(L, profile->build);
    lua_pushstring(L, "");
    lua_pushnumber(L, tocVersion);
    return 4;
}

static int lua_GetCurrentMapAreaID(lua_State* L) {
    // One past the WorldMapArea id shown (0x00544e10): the zone's, or on a
    // continent the continent's own row (Kalimdor 14), and 0 with no
    // continent shown (world, cosmic). The interface takes this minus one
    // and hands it to SetMapByID.
    //
    // The physical map id was answered instead - 0 for Eastern Kingdoms, 571
    // for Northrend - which is a different number in a different space. It
    // made the Wintergrasp check (area 502) never true, and the windowed-size
    // toggle reopen the map somewhere else.
    if (auto* svc = getLuaServices(L)) {
        if (svc->getMapWorldAreaId) {
            const uint32_t wma = svc->getMapWorldAreaId();
            lua_pushnumber(L, wma == 0 ? 0 : static_cast<lua_Number>(wma + 1));
            return 1;
        }
    }
    auto* gh = getGameHandler(L);
    lua_pushnumber(L, gh ? gh->getCurrentMapId() : 0);
    return 1;
}

// The zone's name from its id, the way the texts were answered before the
// client's own texts were worked out here, for where they are not known.
static std::string zoneNameFromId(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return {};
    // The terrain under the player first, and the server's zone only as a
    // fallback: the server's reaches us on SMSG_INIT_WORLD_STATES alone, sent
    // when the server notices a zone change and not otherwise.
    uint32_t zoneId = 0;
    if (auto* svc = getLuaServices(L)) {
        if (svc->getLiveZoneId) zoneId = svc->getLiveZoneId();
    }
    if (zoneId == 0) zoneId = gh->getWorldStateZoneId();
    return zoneId != 0 ? gh->getWhoAreaName(zoneId) : std::string();
}

bool flyableHere(lua_State* L, uint64_t unit) {
    auto* gh = getGameHandler(L);
    auto* svc = getLuaServices(L);
    if (!gh || !svc || !svc->getZoneTexts) return false;
    const auto t = svc->getZoneTexts();
    if (!t.known) return false;
    // The subzone's row where it has one, the zone's otherwise.
    const uint32_t area = (t.subzoneId != 0 && !gh->getAreaName(t.subzoneId).empty())
        ? t.subzoneId : t.zoneId;
    const uint32_t flags = gh->getAreaFlags(area);
    if ((flags & 0x400u) == 0 || (flags & 0x20000000u) != 0) return false;
    if (unit == 0) return true;
    const auto e = gh->getEntityManager().getEntity(unit);
    constexpr uint32_t kNorthrend = 571;
    constexpr uint32_t kColdWeatherFlying = 54197;
    if (e && e->getType() == game::ObjectType::PLAYER && gh->getCurrentMapId() == kNorthrend &&
        !(gh->getSpellHandler() && gh->getSpellHandler()->hasKnownSpell(kColdWeatherFlying))) {
        return false;
    }
    return true;
}

/// IsFlyableArea() (0x00612260) → 1 where the player may fly, else nil.
static int lua_IsFlyableArea(lua_State* L) {
    auto* gh = getGameHandler(L);
    const uint64_t player = gh && gh->getEntityManager().getEntity(gh->getPlayerGuid())
        ? gh->getPlayerGuid() : 0;
    if (flyableHere(L, player)) lua_pushnumber(L, 1);
    else lua_pushnil(L);
    return 1;
}

static LuaServices::ZoneTexts zoneTexts(lua_State* L) {
    if (auto* svc = getLuaServices(L)) {
        if (svc->getZoneTexts) return svc->getZoneTexts();
    }
    return {};
}

// GetZoneText (0x00515570), GetRealZoneText (0x005155a0), GetSubZoneText
// (0x005155d0) and GetMinimapZoneText (0x00515600): the four texts 0x005204c0
// keeps, "" for none. Four different answers - in Dalaran the zone is
// Dalaran and the subzone the district or shop the player is in, where all
// four used to be the zone of the chunk under the city, Crystalsong Forest.
static int lua_GetZoneText(lua_State* L) {
    const auto t = zoneTexts(L);
    lua_pushstring(L, t.known ? t.zone.c_str() : zoneNameFromId(L).c_str());
    return 1;
}

static int lua_GetRealZoneText(lua_State* L) {
    const auto t = zoneTexts(L);
    lua_pushstring(L, t.known ? t.realZone.c_str() : zoneNameFromId(L).c_str());
    return 1;
}

static int lua_GetSubZoneText(lua_State* L) {
    const auto t = zoneTexts(L);
    lua_pushstring(L, t.known ? t.subzone.c_str() : "");
    return 1;
}

static int lua_GetMinimapZoneText(lua_State* L) {
    const auto t = zoneTexts(L);
    lua_pushstring(L, t.known ? t.minimap.c_str() : zoneNameFromId(L).c_str());
    return 1;
}

// SetupFullscreenScale(frame) - the scale of a full-screen frame.
//
// The client's own (0x0054ed80): frame:SetScale(min(1, aspect * 0.75)) for a
// frame that sits outside UIParent's scale (fullscreenFrameScale), whose screen
// is 768 units high at any interface scale. WorldMapFrame_OnShow is the caller
// that matters - the full-size map takes the whole height of the screen,
// whatever the interface scale.
static int lua_SetupFullscreenScale(lua_State* L) {
    if (!lua_istable(L, 1)) return luaL_error(L, "Usage: SetupFullscreenScale(frame)");
    auto* tree = getWidgetTree(L);
    const auto* root = tree ? tree->get(tree->rootId()) : nullptr;
    if (!root) return 0;
    // Through the frame's own SetScale, so the change goes wherever any other
    // scale change goes.
    lua_getfield(L, 1, "SetScale");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return 0; }
    lua_pushvalue(L, 1);
    lua_pushnumber(L, ui::fullscreenFrameScale(root->rectW, root->rectH));
    if (lua_pcall(L, 2, 0, 0) != 0) {
        LOG_WARNING("SetupFullscreenScale: ", lua_tostring(L, -1));
        lua_pop(L, 1);
    }
    return 0;
}

// --- World Map Navigation API ---
// --- World Map Navigation API ---

// Map ID → continent mapping
static int mapIdToContinent(uint32_t mapId) {
    switch (mapId) {
        case 0:   return 2; // Eastern Kingdoms
        case 1:   return 1; // Kalimdor
        case 530: return 3; // Outland
        case 571: return 4; // Northrend
        default:  return 0; // Instance or unknown
    }
}

// Internal tracked map state (which continent/zone the map UI is viewing)
static int s_mapContinent = 0;
static int s_mapZone = 0;

/// The map view changed, so say so.
///
/// Fired unconditionally, including when the view was already what it is being
/// set to. That is not laziness - watchframe.lua calls SetMapToCurrentZone
/// purely for the side effect, and says so beside the call: "forces WatchFrame
/// event via the WORLD_MAP_UPDATE event, needed to restore the POIs in the
/// tracker to the current zone". Firing only on a change would drop exactly the
/// case that line exists for.
static void fireWorldMapUpdate(lua_State* L) {
    lua_getfield(L, LUA_REGISTRYINDEX, "wowee_lua_engine");
    auto* engine = static_cast<LuaEngine*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (engine) engine->fireEvent("WORLD_MAP_UPDATE", {});
}

// SetMapToCurrentZone() - sets map view to the player's current zone
static int lua_SetMapToCurrentZone(lua_State* L) {
    // Called every time the map is shown. It set two statics that nothing
    // reads any more and never told the map, so a map left on another zone
    // stayed there when reopened.
    if (auto* svc = getLuaServices(L)) {
        if (svc->showPlayerMapZone) svc->showPlayerMapZone();
    }
    auto* gh = getGameHandler(L);
    if (gh) {
        s_mapContinent = mapIdToContinent(gh->getCurrentMapId());
        s_mapZone = static_cast<int>(gh->getWorldStateZoneId());
    }
    fireWorldMapUpdate(L);
    return 0;
}

// GetCurrentMapContinent() → continentId (1=Kalimdor, 2=EK, 3=Outland, 4=Northrend)
static int lua_GetCurrentMapContinent(lua_State* L) {
    // What the map is showing, asked of the map. This kept a static of its
    // own instead, set from the player's position on first use and from
    // SetMapZoom after that, and the map itself was never consulted or told -
    // so the two dropdowns and the zoom-out button moved a number no one drew
    // from while the map stayed where it was.
    if (auto* svc = getLuaServices(L)) {
        if (svc->getMapContinentIndex) {
            const int shown = svc->getMapContinentIndex();
            // Said once per disagreement, because this one is asked from
            // WorldMapFrame_OnUpdate and a line per frame is not a report.
            //
            // Zero from the map means WORLD or COSMIC level, and both
            // dropdowns answer it with UIDropDownMenu_ClearAll - so a pick
            // that moved the number here but did not move the map leaves the
            // dropdown blank, which reads as the dropdown not working.
            static int lastReported = -1;
            if (shown == 0 && s_mapContinent != 0 && lastReported != s_mapContinent) {
                lastReported = s_mapContinent;
                LOG_WARNING("GetCurrentMapContinent: asked for continent ",
                            s_mapContinent, " and the map is showing none, so"
                            " both dropdowns clear themselves");
            } else if (shown != 0) {
                lastReported = -1;
            }
            lua_pushnumber(L, shown);
            return 1;
        }
    }
    if (s_mapContinent == 0) {
        auto* gh = getGameHandler(L);
        if (gh) s_mapContinent = mapIdToContinent(gh->getCurrentMapId());
    }
    lua_pushnumber(L, s_mapContinent);
    return 1;
}

// GetCurrentMapZone() → zoneId
static int lua_GetCurrentMapZone(lua_State* L) {
    // A row in the zone dropdown, not an area id. The fallback below answered
    // the area id - a number in the thousands where the dropdown wanted a
    // position in a list of a few dozen - so the selected row was never the
    // one being shown. SetMapZoom, meanwhile, wrote a row number into the same
    // static, and the two meanings sat in one variable.
    if (auto* svc = getLuaServices(L)) {
        if (svc->getMapZoneIndex) {
            lua_pushnumber(L, svc->getMapZoneIndex());
            return 1;
        }
    }
    if (s_mapZone == 0) {
        auto* gh = getGameHandler(L);
        if (gh) s_mapZone = static_cast<int>(gh->getWorldStateZoneId());
    }
    lua_pushnumber(L, s_mapZone);
    return 1;
}

// SetMapZoom(continent [, zone]) - sets map view to continent/zone
static int lua_SetMapZoom(lua_State* L) {
    // 0x005469e0: a number or the usage line; a continent from -1 (the
    // cosmic map) to the last one, or the same line saying it is out of
    // bounds.
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetMapZoom(continentIndex [,zoneIndex])");
    {
        auto* svc = getLuaServices(L);
        const int continents = svc && svc->getMapContinentNames ? static_cast<int>(svc->getMapContinentNames().size()) : 0;
        const auto asked = static_cast<int>(lua_tonumber(L, 1));
        if (asked < -1 || asked > continents)
            return luaL_error(L, "Usage: SetMapZoom(continentIndex [,zoneIndex]) .. requested continent out of bounds");
    }
    s_mapContinent = static_cast<int>(lua_tonumber(L, 1));
    s_mapZone = static_cast<int>(luaL_optnumber(L, 2, 0));
    // Tell the map, which this never did. Every route out of a zone map runs
    // through here - the zone dropdown, the continent dropdown, and four of
    // the zoom-out button's six branches - so none of them changed what was
    // drawn.
    // At warning when the map turns the pair down, because every symptom of
    // that is a non-event: the dropdown keeps the row it was clicked on, the
    // map stays where it was, and nothing is written down. An unknown
    // continent and a zone row past the end of that continent's list are the
    // two ways in, and they are the two the dropdowns can produce.
    if (auto* svc = getLuaServices(L)) {
        if (!svc->setMapByIndex) {
            LOG_WARNING("SetMapZoom(", s_mapContinent, ", ", s_mapZone,
                        "): no map to tell - the view number moved and nothing"
                        " drew from it");
        } else if (!svc->setMapByIndex(s_mapContinent, s_mapZone)) {
            LOG_WARNING("SetMapZoom(", s_mapContinent, ", ", s_mapZone,
                        "): the map refused the pair, so it stays where it was");
        }
    }
    fireWorldMapUpdate(L);
    return 0;
}

// GetMapContinents() (0x00544b20): the continents' names
static int lua_GetMapContinents(lua_State* L) {
    auto* svc = getLuaServices(L);
    const auto names = svc && svc->getMapContinentNames ? svc->getMapContinentNames() : std::vector<std::string>();
    if (!lua_checkstack(L, static_cast<int>(names.size()) + 1)) return 0;
    for (const auto& name : names) lua_pushstring(L, name.c_str());
    return static_cast<int>(names.size());
}

// GetMapZones(continent) → the zones on that continent, in dropdown order
//
// Four made-up names per continent before this - "a minimal representative
// set", which is a list nobody's zone is on. The row picked from it was then
// handed to SetMapZoom as the zone to show, so the dropdown offered four
// zones out of dozens and choosing one of them did nothing anyway.
static int lua_GetMapZones(lua_State* L) {
    // 0x00544b90: a number or the usage line.
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetMapZones(continentIndex)");
    const int cont = static_cast<int>(lua_tonumber(L, 1));
    auto* zonesSvc = getLuaServices(L);
    if (!zonesSvc || !zonesSvc->getMapZoneNames) {
        LOG_WARNING("GetMapZones(", cont, "): no map to ask, so the zone"
                    " dropdown is built empty");
    }
    if (auto* svc = zonesSvc) {
        if (svc->getMapZoneNames) {
            const auto names = svc->getMapZoneNames(cont);
            // Lua promises a C function twenty free slots and no more. Four
            // hard-coded names never came near it; a continent's real zone
            // list is dozens, and pushing them unasked writes past the stack.
            if (!names.empty() &&
                !lua_checkstack(L, static_cast<int>(names.size()))) {
                LOG_WARNING("GetMapZones(", cont, "): no room on the Lua stack"
                            " for ", names.size(), " zones, so the dropdown is"
                            " built empty");
                return 0;
            }
            // An empty list is a blank zone dropdown and no other trace. The
            // continent may be one this client has no zone data for, or the
            // map data may not be loaded yet - either way the dropdown that
            // opens is the same empty one.
            if (names.empty()) {
                LOG_WARNING("GetMapZones(", cont, "): the map lists no zones on"
                            " that continent, so the zone dropdown is empty");
            }
            for (const auto& n : names) lua_pushstring(L, n.c_str());
            return static_cast<int>(names.size());
        }
    }
    return 0;
}

// GetNumMapLandmarks() → how many pins the map being shown has
static int lua_GetNumMapLandmarks(lua_State* L) {
    auto* svc = getLuaServices(L);
    lua_pushnumber(L, (svc && svc->getMapLandmarks)
        ? static_cast<lua_Number>(svc->getMapLandmarks().size()) : 0);
    return 1;
}

/// GetMapLandmarkInfo(i) → name, description, textureIndex, x, y, mapLinkID
///
/// The area POIs on whatever the map is showing. Answered zero of them while
/// the client had them loaded from AreaPOI.dbc and was drawing them on its own
/// map, so FrameXML's map came up with no pins on it at all.
///
/// The pins FrameXML draws here are the same rows the reference draws - AreaPOI
/// - but it reaches them its own way, and the way says what is missing.  Its
/// list is rebuilt inside the routine that *changes* the shown map (0x00546310,
/// which fills 0x00be8ee0 entries of id, x, y and two kind dwords, stride 0x14)
/// from a copy of the AreaPOI rows: 0x00ad3118 records at 0x00ad312c, stride
/// 0x58 - twenty-two dwords, which is why the stride is not the file's 216-byte
/// record size: the client's copy stops after the map link and has the localised
/// string blocks folded in.  Field for field the reads land on AreaPOI's own
/// columns: +0x40 the flags, +0x44 the area id, +0x48 the name, +0x4c the
/// description, +0x50 a world state, +0x54 the map link, and the nine Icon
/// columns from +0x8.
///
/// What it does with them: 0x005445f0 projects the row into the map's space and
/// one that lands outside is not in the list; the area id has to be at least 1
/// and resolve through the index at 0x00ad3154 to a row whose +0x28 is negative
/// or whose +0xc answers at 0x00546150; and a row naming a world state is in the
/// list only while that state is satisfied (0x00548d10), the same rule the
/// minimap already follows (minimap_blips.hpp, areaPoiIcon).  Read back out at
/// 0x00545a30 the icon comes from that state's value minus one, clamped to the
/// nine - and in this install's AreaPOI.dbc every row reads zero for the state
/// column, of all 738 rows, so the reference takes Icon[0] like this does.  The
/// flag word answers bit 0x200 as the seventh value.
///
/// Alongside them the reference keeps one record per map built from the player's
/// own position, and a second kind of entry - marked in the entry's third dword,
/// and the only kind ClickLandmark walks - answered from a table it looks an id
/// up in, with a fixed textureIndex of 6, no description, and no link.  That
/// table (0x00ad4f0c rows, 0x00ad4f20, stride 0x44) is still unnamed: its rows
/// carry a map's id second and up to four area ids third to sixth.
static int lua_GetMapLandmarkInfo(lua_State* L) {
    // 0x00545a30: a number or the usage line, rounded.
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetMapLandmarkInfo(index)");
    auto* svc = getLuaServices(L);
    const int index = static_cast<int>(std::lround(lua_tonumber(L, 1)));
    // 0x00545a30's tail for an index with no landmark: seven values, not one -
    // nil, nil, 0, 0, 0, nil, nil.
    const auto none = [](lua_State* S) {
        lua_pushnil(S);
        lua_pushnil(S);
        for (int i = 0; i < 3; ++i) lua_pushnumber(S, 0);
        lua_pushnil(S);
        lua_pushnil(S);
        return 7;
    };
    if (!svc || !svc->getMapLandmarks || index < 1) return none(L);
    const auto marks = svc->getMapLandmarks();
    if (index > static_cast<int>(marks.size())) return none(L);
    const auto& m = marks[static_cast<size_t>(index) - 1];

    lua_pushstring(L, m.name.c_str());          // 1: name
    lua_pushstring(L, m.description.c_str());   // 2: description
    // Which cell of the POI icon atlas to draw. AreaPOI's icon type is that
    // index in the client's own drawing too.
    lua_pushnumber(L, m.icon);                  // 3: textureIndex
    lua_pushnumber(L, m.x);                     // 4: x across the map
    lua_pushnumber(L, m.y);                     // 5: y down the map
    // A landmark that leads to another map - AreaPOI's map link column, +0x54
    // of the client's record, and a per-row number in the file (its first rows
    // carry 1, 12, 26, 40, 49, 63 there).  Still nil, deliberately: answering
    // it sends worldmapframe.lua's WorldMapPOI_OnClick down its ClickLandmark
    // branch instead of the plain map click, and ClickLandmark does nothing
    // here yet - the table it walks to turn a link into a map is the unnamed
    // one above.  So the link waits for the verb.
    lua_pushnil(L);                             // 6: mapLinkID
    // Whether the battlefield minimap shows it too. Seven values, not six:
    // blizzard_battlefieldminimap.lua gates every pin on this one, so a false
    // there hides it on the smaller map - and the flag is AreaPOI's own, bit
    // 0x200 of the word the client reads at +0x40.  This install's file has the
    // bit set for 681 of its 738 rows and clear for 57, so the always-true
    // answer here was not a safe default but a different list: 57 pins the
    // reference does not draw on that window were drawn here.
    lua_pushboolean(L, (m.flags & rendering::minimap_blips::kPoiOnBattleMap) != 0
        ? 1 : 0);                               // 7: showInBattleMap
    return 7;
}

/// GetNumMapOverlays() / GetMapOverlayInfo(i)
///
/// The explored-area art: one entry per overlay, each a texture prefix and the
/// pixel rectangle it occupies on the zone map. The interface slices it into
/// 256-pixel tiles named prefix1, prefix2 and so on, which is the same
/// arrangement the client's own map renderer reads.
///
/// The count answered zero, so the loop that builds them never ran once and
/// the map was drawn with nothing on it but its background.
static int lua_GetNumMapOverlays(lua_State* L) {
    auto* svc = getLuaServices(L);
    lua_pushnumber(L, (svc && svc->getMapOverlays)
        ? static_cast<lua_Number>(svc->getMapOverlays().size()) : 0);
    return 1;
}

static int lua_GetMapOverlayInfo(lua_State* L) {
    // 0x00545c80: a number or the usage line, rounded.
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetMapOverlayInfo(index)");
    auto* svc = getLuaServices(L);
    const int index = static_cast<int>(std::lround(lua_tonumber(L, 1)));
    // 0x00545c80: nil and six zeros for an index with no overlay.
    const auto none = [](lua_State* S) {
        lua_pushnil(S);
        for (int i = 0; i < 6; ++i) lua_pushnumber(S, 0);
        return 7;
    };
    if (!svc || !svc->getMapOverlays || index < 1) return none(L);
    const auto overlays = svc->getMapOverlays();
    if (index > static_cast<int>(overlays.size())) return none(L);
    const auto& o = overlays[static_cast<size_t>(index) - 1];

    lua_pushstring(L, o.texture.c_str());   // 1: texture prefix
    lua_pushnumber(L, o.width);             // 2: width in pixels
    lua_pushnumber(L, o.height);            // 3: height in pixels
    lua_pushnumber(L, o.offsetX);           // 4: x offset on the zone map
    lua_pushnumber(L, o.offsetY);           // 5: y offset
    // The "map point" pair, which WorldMapFrame_Update reads and never uses.
    lua_pushnumber(L, 0);                   // 6
    lua_pushnumber(L, 0);                   // 7
    return 7;
}

/// GetTrackingTexture() → the icon for what the minimap is tracking, or nil.
///
/// Nothing is tracked here: tracking is a spell effect this client does not
/// model, and GetNumTrackingTypes already answers none. Said explicitly
/// because the missing-API fallback answers with an object, and an object is
/// not nil - MiniMapTrackingIcon:SetTexture(GetTrackingTexture()) would then
/// be handed a table where a path belongs and the button would show the
/// tracking icon for a tracking type that does not exist.
// ── Minimap tracking ───────────────────────────────────────────────────────
//
// The tracking menu is not a fixed list. It is whatever tracking the player
// has learned, which is the known spells applying aura 44 (creatures) or 45
// (resources) - Spell.dbc's EffectApplyAuraName, and the only thing in the
// spell data that tells a tracking spell from any other buff. The effect id
// beside it says an aura is applied but never which one.
//
// All three of these used to be stubs: no texture, no types, and no binding
// at all for the count. GetNumTrackingTypes being absent was the worst of
// them, because a missing global answers nil and the initialiser opens with
// `for id = 1, count`, which raises on nil and took the whole menu down.

/// Aura ids that make a spell a tracking spell.
static constexpr uint32_t kAuraTrackCreatures = 44;
static constexpr uint32_t kAuraTrackResources = 45;

/// The player's tracking spells, ordered by name.
///
/// Sorted rather than left in the known-spell set's own order, which is a hash
/// order: the menu would otherwise list the same spells differently from one
/// session to the next.
static std::vector<uint32_t> trackingSpells(game::GameHandler* gh) {
    std::vector<uint32_t> out;
    if (!gh) return out;
    for (uint32_t sid : gh->getKnownSpells()) {
        // Asking for the name is what fills the cache; the entry is not there
        // to be read until something has.
        gh->getSpellName(sid);
        auto it = gh->spellNameCacheRef().find(sid);
        if (it == gh->spellNameCacheRef().end()) continue;
        for (uint32_t aura : it->second.effectAuraIds) {
            if (aura == kAuraTrackCreatures || aura == kAuraTrackResources) {
                out.push_back(sid);
                break;
            }
        }
    }
    std::sort(out.begin(), out.end(), [gh](uint32_t a, uint32_t b) {
        return gh->getSpellName(a) < gh->getSpellName(b);
    });
    return out;
}

/// Whether that tracking is the one currently running.
static bool trackingActive(game::GameHandler* gh, uint32_t spellId) {
    if (!gh) return false;
    for (const auto& aura : gh->getPlayerAuras()) {
        if (aura.spellId == spellId) return true;
    }
    return false;
}

/// The picture of a tracking spell (0x0057f1b0, 0x0057f4f0): while it runs its
/// ActiveIconID's, where it has one (Spell.dbc +0x218), else its SpellIconID's.
static std::string trackingIcon(game::GameHandler* gh, uint32_t spellId, bool active) {
    if (!gh) return {};
    if (active) {
        const auto it = gh->spellNameCacheRef().find(spellId);
        if (it != gh->spellNameCacheRef().end() && it->second.activeIconId != 0)
            return gh->getIconPath(it->second.activeIconId);
    }
    return gh->getSpellIconPath(spellId);
}

// The menu's own entries after the spells (0x00a11c50, offered by class by
// 0x0057eb00): the town services, the mailbox and low-level quests. 3.x's;
// the earlier menus are the spells alone.
static std::vector<int> otherTrackingEntries(lua_State* L, game::GameHandler* gh) {
    if (!gh || interfaceVersion(L) < 30000) return {};
    return game::minimap_tracking::offered(gh->getPlayerClass());
}

/// The chosen entry, read back from minimapTrackedInfo the first time it is
/// asked for (0x0057e070 keeps it there by name).
static int otherTrackingActive(lua_State* L, game::GameHandler* gh) {
    static bool restored = false;
    if (gh && !restored) {
        restored = true;
        const int stored = game::minimap_tracking::byName(storedCVarValue("minimapTrackedInfo", "").c_str());
        const auto offered = otherTrackingEntries(L, gh);
        if (stored >= 0 && std::find(offered.begin(), offered.end(), stored) != offered.end()) {
            gh->setMinimapOtherTracking(stored);
        }
    }
    return gh ? gh->minimapOtherTracking() : -1;
}

/// Choose an entry, or none (0x0057e070): kept by name, and the menu told.
static void setOtherTracking(game::GameHandler* gh, int index) {
    if (!gh) return;
    gh->setMinimapOtherTracking(index);
    setStoredCVar("minimapTrackedInfo",
                  index >= 0 ? game::minimap_tracking::kOther[static_cast<size_t>(index)].name : "");
    gh->fireAddonEvent("MINIMAP_UPDATE_TRACKING", {});
}

static std::string otherTrackingTexture(int index) {
    return std::string("Interface\\Minimap\\Tracking\\") +
           game::minimap_tracking::kOther[static_cast<size_t>(index)].icon;
}

/// GetTrackingTexture() → the icon on the minimap button.
///
/// The button's own art is empty in the XML and comes entirely from here, so
/// answering nil left a blank square on the minimap. Nothing tracked is not
/// nothing to draw: it is the magnifying glass, which is what a stock client
/// shows and what makes the button look like something to click. The menu's
/// own entry, when one is chosen, before a spell's (0x0057f4f0).
static int lua_GetTrackingTexture(lua_State* L) {
    auto* gh = getGameHandler(L);
    const int other = otherTrackingActive(L, gh);
    if (other >= 0) {
        lua_pushstring(L, otherTrackingTexture(other).c_str());
        return 1;
    }
    for (uint32_t sid : trackingSpells(gh)) {
        if (!trackingActive(gh, sid)) continue;
        const std::string icon = trackingIcon(gh, sid, true);
        if (!icon.empty()) { lua_pushstring(L, icon.c_str()); return 1; }
    }
    // Nothing tracked, and what a stock client shows for that is not the same
    // picture in every expansion. 3.x has a button whose art is empty in the
    // XML and a magnifying glass to fill it with. 1.12 has neither: its
    // Minimap.xml hides the tracking frame outright when this answers nil, and
    // the 1.12 archives carry no Interface\Minimap\Tracking folder at all -
    // interface.MPQ, patch.MPQ and patch-2.MPQ hold nothing under that path. So
    // on turtle the answer named a file that does not exist, and the frame was
    // shown with an empty icon in it rather than hidden.
    //
    // Only 1.12 changes. The tracking dropdown and its None entry are 2.x's and
    // nothing here has been checked against a 2.4.3 tree, so every other
    // interface keeps the answer it already had.
    if (interfaceVersion(L) < 20000) return luaReturnNil(L);
    lua_pushstring(L, "Interface\\Minimap\\Tracking\\None");
    return 1;
}

/// GetNumTrackingTypes() → the spells the player knows, then the menu's own
/// entries the class is offered.
static int lua_GetNumTrackingTypes(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushnumber(L, static_cast<lua_Number>(trackingSpells(gh).size() + otherTrackingEntries(L, gh).size()));
    return 1;
}

/// GetTrackingInfo(index) → name, texture, active, category.
///
/// "spell" for the category, because these are spell icons and the menu uses
/// that to crop the icon's border - the same trim the action bar gives them.
/// The menu's own entries after them are "other" (0x0057f100): their
/// GlobalStrings name and their picture under Interface\Minimap\Tracking.
///
/// Four values and not five. The spell id would have been useful to
/// GameTooltip:SetTrackingSpell and belongs in none of them: 4.x defines a
/// fifth of its own - whether the entry nests under the one above it - and a
/// number in that position would be read as that. __WoweeActiveTrackingSpell
/// carries it instead, under a name no interface will ever call.
static int lua_GetTrackingInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    // 0x0057f1b0: the index rounded to the nearest.
    const int index = static_cast<int>(std::lround(lua_tonumber(L, 1)));
    const auto spells = trackingSpells(gh);
    if (index >= 1 && index <= static_cast<int>(spells.size())) {
        const uint32_t sid = spells[static_cast<size_t>(index - 1)];
        const bool active = trackingActive(gh, sid);
        lua_pushstring(L, gh->getSpellName(sid).c_str());
        // Nil for a SpellIcon row that is not there.
        if (const std::string icon = trackingIcon(gh, sid, active); !icon.empty()) lua_pushstring(L, icon.c_str());
        else lua_pushnil(L);
        luaPushOneOrNil(L, active ? 1 : 0);
        lua_pushstring(L, "spell");
        return 4;
    }
    const auto others = otherTrackingEntries(L, gh);
    const int o = index - 1 - static_cast<int>(spells.size());
    if (o < 0 || o >= static_cast<int>(others.size())) return 0;
    const int entry = others[static_cast<size_t>(o)];
    const char* key = game::minimap_tracking::kOther[static_cast<size_t>(entry)].name;
    lua_getglobal(L, key);
    if (!lua_isstring(L, -1)) {
        lua_pop(L, 1);
        lua_pushstring(L, key);
    }
    lua_pushstring(L, otherTrackingTexture(entry).c_str());
    luaPushOneOrNil(L, otherTrackingActive(L, gh) == entry ? 1 : 0);
    lua_pushstring(L, "other");
    return 4;
}

/// __WoweeActiveTrackingSpell() → the spell id of the tracking now running.
///
/// This client's own and not an interface function: GameTooltip:SetTrackingSpell
/// needs the id to render the spell's own tooltip, and every real API that
/// could have carried it is a shape some expansion has already defined.
static int lua_ActiveTrackingSpell(lua_State* L) {
    auto* gh = getGameHandler(L);
    for (uint32_t sid : trackingSpells(gh)) {
        if (!trackingActive(gh, sid)) continue;
        lua_pushnumber(L, static_cast<lua_Number>(sid));
        return 1;
    }
    return luaReturnNil(L);
}

/// SetTracking(index), as 0x0057f380 does it: a spell is cast - casting is
/// how tracking is turned on, there is no separate message. One of the menu's
/// own entries takes the place of any tracking spell running, whose aura is
/// cancelled. Nil, the menu's "None", cancels both.
static int lua_SetTracking(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const auto spells = trackingSpells(gh);
    const auto cancelSpellTracking = [&]() {
        for (uint32_t sid : spells) {
            if (trackingActive(gh, sid)) gh->cancelAura(sid);
        }
    };
    if (!lua_isnumber(L, 1)) {
        cancelSpellTracking();
        setOtherTracking(gh, -1);
        return 0;
    }
    const int index = static_cast<int>(std::lround(lua_tonumber(L, 1)));   // 0x0057f380 rounds
    if (index >= 1 && index <= static_cast<int>(spells.size())) {
        // 0x0057f380 -> 0x0080da40: a tracking spell's cast asks the taint
        // check like any other.
        const uint32_t spell = spells[static_cast<size_t>(index - 1)];
        if (spellCastAllowed(L, gh, spell)) gh->castSpell(spell, 0);
        return 0;
    }
    const auto others = otherTrackingEntries(L, gh);
    const int o = index - 1 - static_cast<int>(spells.size());
    if (o < 0 || o >= static_cast<int>(others.size())) return 0;
    cancelSpellTracking();
    setOtherTracking(gh, others[static_cast<size_t>(o)]);
    return 0;
}


static int lua_GetGameTime(lua_State* L) {
    // Returns server game time as hours, minutes
    auto* gh = getGameHandler(L);
    float gt = gh ? gh->getGameTime() : -1.0f;
    if (gt < 0.0f) {
        // The server has not said yet. Answer with the local clock rather than
        // a negative hour, which is what the interface's own clock would then
        // print - and it is the same clock the sky falls back to, so the two
        // agree until the server's time arrives.
        const std::time_t now = std::time(nullptr);
        const std::tm lt = core::localTime(now);
        gt = static_cast<float>(lt.tm_hour) + static_cast<float>(lt.tm_min) / 60.0f;
    }
    const int hours = static_cast<int>(gt) % 24;
    const int mins = static_cast<int>((gt - static_cast<int>(gt)) * 60.0f);
    lua_pushnumber(L, hours);
    lua_pushnumber(L, mins);
    return 2;
}


/// IsInInstance() (0x005156a0): whether the map the player is on is an
/// instance, and which kind - Map.dbc's type as "none", "party", "raid",
/// "pvp" or "arena", the same reading GetInstanceInfo makes. It answered
/// "party" for every instance, battlegrounds and raids included.
static int lua_IsInInstance(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto info = gh ? gh->getInstanceInfo() : game::GameHandler::InstanceInfo{};
    const std::string type = info.known ? info.type : std::string("none");
    luaPushOneOrNil(L, type != "none");
    lua_pushstring(L, type.c_str());
    return 2;
}

/// GetInstanceInfo() (0x0051a8c0): name, instanceType, difficultyIndex,
/// difficultyName, maxPlayers, playerDifficulty, isDynamicInstance - the
/// instance's own difficulty (SMSG_INSTANCE_DIFFICULTY), counted from one, and
/// its MapDifficulty.dbc row's name and size. A map Map.dbc has no row for
/// answers nil, "none", 0, "", 0, 0, nil.
static int lua_GetInstanceInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto info = gh ? gh->getInstanceInfo() : game::GameHandler::InstanceInfo{};
    if (!info.known) {
        lua_pushnil(L);
        lua_pushstring(L, "none");
        lua_pushnumber(L, 0);
        lua_pushstring(L, "");
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 0);
        lua_pushnil(L);
        return 7;
    }
    lua_pushstring(L, info.name.c_str());
    lua_pushstring(L, info.type.c_str());
    lua_pushnumber(L, info.difficulty + 1);
    lua_pushstring(L, info.difficultyName.c_str());
    lua_pushnumber(L, info.maxPlayers);
    lua_pushnumber(L, info.playerDifficulty);
    lua_pushboolean(L, info.dynamic ? 1 : 0);
    return 7;
}

static int lua_GetInstanceDifficulty(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushnumber(L, gh ? (gh->getInstanceDifficulty() + 1) : 1);
    return 1;
}

// strsplit(delimiters, text[, pieces]) (0x00816a60): any character of the
// first argument splits; a piece count stops after that many pieces, the
// last holding the rest. "strsplit(): Stack overflow" when the stack cannot
// grow.
static int lua_strsplit(lua_State* L) {
    const char* delims = luaL_checkstring(L, 1);
    const char* text = luaL_checkstring(L, 2);
    const int limit = static_cast<int>(luaL_optinteger(L, 3, 0));
    lua_settop(L, 0);
    int n = 0;
    const char* start = text;
    if (limit == 0 || limit > 1) {
        for (const char* p = text; *p; ++p) {
            if (!std::strchr(delims, *p) || *delims == '\0') continue;
            ++n;
            if (!lua_checkstack(L, n)) return luaL_error(L, "strsplit(): Stack overflow");
            lua_pushlstring(L, start, static_cast<size_t>(p - start));
            start = p + 1;
            if (n == limit - 1) break;
        }
    }
    if (!lua_checkstack(L, n + 1)) return luaL_error(L, "strsplit(): Stack overflow");
    lua_pushstring(L, start);
    return n + 1;
}

// setglobal(name, value) (0x008168d0): the name must be a string (a number
// is stored under its text).
static int lua_wowSetglobal(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    lua_settop(L, 2);
    lua_setglobal(L, name);
    return 0;
}

// strtrim(text[, chars]) (0x00816960): the characters (by default space, tab,
// CR and LF) taken off both ends; text must be a string or a number.
static int lua_strtrim(lua_State* L) {
    size_t len = 0;
    const char* s = luaL_checklstring(L, 1, &len);
    const char* chars = luaL_optstring(L, 2, " \t\r\n");
    size_t b = 0, e = len;
    while (b < e && *chars && std::strchr(chars, s[b])) ++b;
    while (e > b && *chars && std::strchr(chars, s[e - 1])) --e;
    lua_pushlstring(L, s + b, e - b);
    return 1;
}

/// strlenutf8(s) - the number of characters, where string.len counts bytes.
///
/// Unbound, it answered nil through the fallback, and both callers do
/// arithmetic on the result rather than checking it: autocomplete.lua and
/// chatframe.lua compute an offset as
/// `GetUTF8CursorPosition() - strlenutf8(command) - 1`. A nil there raises, so
/// typing a slash command or a player name took chat autocomplete down.
static int lua_strlenutf8(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: strlenutf8(string)");   // 0x00817c70
    size_t len = 0;
    const char* s = luaL_optlstring(L, 1, "", &len);
    int chars = 0;
    for (size_t i = 0; i < len; ++i) {
        // A continuation byte is 10xxxxxx; every other byte opens a character.
        if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) ++chars;
    }
    lua_pushnumber(L, chars);
    return 1;
}

/// strconcat(...) - every argument joined, as one string (0x00816d80: a
/// lua_concat of the whole stack). With none it is the empty string.
static int lua_strconcat(lua_State* L) {
    lua_concat(L, lua_gettop(L));
    return 1;
}

/// strreplace(s, find, replace [, max]) -> result, count (0x00816c40).
///
/// A plain substring rather than a pattern, replaced up to `max` times (0 or
/// none is every one), into the client's 4096-byte buffer: what does not fit
/// is cut. No replacement answers `s` itself. The client's loop never ends on
/// an empty `find` with no limit; this one stops once the buffer is full, or
/// at once where an empty replacement would never fill it.
static int lua_strreplace(lua_State* L) {
    size_t sLen = 0, findLen = 0, replLen = 0;
    const char* s = luaL_checklstring(L, 1, &sLen);
    const char* find = luaL_checklstring(L, 2, &findLen);
    const char* repl = luaL_checklstring(L, 3, &replLen);
    const lua_Integer limit = luaL_optinteger(L, 4, 0);
    constexpr size_t kBuffer = 0x1000;
    std::string out;
    size_t room = kBuffer;
    size_t pos = 0;
    int count = 0;
    for (; limit == 0 || count < limit; ++count) {
        const char* hit = std::strstr(s + pos, find);
        if (!hit) break;
        if (findLen == 0 && (room == 0 || replLen == 0)) break;
        const size_t lead = std::min(static_cast<size_t>(hit - (s + pos)), room);
        out.append(s + pos, lead);
        room -= lead;
        const size_t put = std::min(replLen, room);
        out.append(repl, put);
        room -= put;
        pos = static_cast<size_t>(hit - s) + findLen;
    }
    if (count < 1) {
        lua_pushlstring(L, s, sLen);
    } else {
        out.append(s + pos, std::min(sLen - pos, room));
        lua_pushlstring(L, out.data(), out.size());
    }
    lua_pushnumber(L, count);
    return 2;
}

/// difftime(t1 [, t2]) - t1 - t2 in seconds, t2 defaulting to 0 (0x008178a0).
/// Both are taken as whole seconds first.
static int lua_wow_difftime(lua_State* L) {
    const auto t2 = static_cast<std::time_t>(static_cast<int32_t>(luaL_optnumber(L, 2, 0)));
    const auto t1 = static_cast<std::time_t>(static_cast<int32_t>(luaL_checknumber(L, 1)));
    lua_pushnumber(L, std::difftime(t1, t2));
    return 1;
}

/// debugprofilestart() / debugprofilestop() (0x00817350, 0x00817370): the
/// performance counter kept, and the milliseconds since. Until a start the
/// counter's own zero is the mark, as the client's static starts out.
static std::chrono::steady_clock::duration& debugProfileMark() {
    static std::chrono::steady_clock::duration mark{};
    return mark;
}

static int lua_debugprofilestart(lua_State* L) {
    (void)L;
    debugProfileMark() = std::chrono::steady_clock::now().time_since_epoch();
    return 0;
}

static int lua_debugprofilestop(lua_State* L) {
    const auto since = std::chrono::steady_clock::now().time_since_epoch() - debugProfileMark();
    lua_pushnumber(L, std::chrono::duration<double, std::milli>(since).count());
    return 1;
}

/// The one function the shipped client registers under every name whose
/// body was compiled out of it (0x008e5250): it answers nothing. The debug
/// family beside these - debugload, debuginfo, debugprint, debugdump,
/// debugbreak, debughook, debugtimestamp - and the developer toggles
/// Bindings.xml and the world map still name.
static int lua_compiledOutNothing(lua_State* L) {
    (void)L;
    return 0;
}

// wipe(table) - clear all entries from a table
static int lua_wipe(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    // Remove all integer keys
    int len = static_cast<int>(lua_objlen(L, 1));
    for (int i = len; i >= 1; i--) {
        lua_pushnil(L);
        lua_rawseti(L, 1, i);
    }
    // Remove all string keys
    lua_pushnil(L);
    while (lua_next(L, 1) != 0) {
        lua_pop(L, 1);       // pop value
        lua_pushvalue(L, -1); // copy key
        lua_pushnil(L);
        lua_rawset(L, 1);    // table[key] = nil
    }
    lua_pushvalue(L, 1);
    return 1;
}

// time() - current unix timestamp
// time([table]) (0x00817650): now, or the time a date table gives, as os.time.
static int lua_wow_time(lua_State* L) { return luaTimeOf(L); }

// GetTime() (0x006081f0): the live clock's whole milliseconds (0x0086ae20,
// GetTickCount or the performance counter) times 0.001 - not a value held
// for the frame, so a long script sees it move; here on the shared epoch.
static int lua_wow_gettime(lua_State* L) {
    lua_pushnumber(L, std::floor(luaGetTimeNow() * 1000.0) * 0.001);
    return 1;
}

// Names FrameXML reaches for that this client has no state behind yet.
//
// Found by running the load with the missing-API fallback off, which is the
// only way to see them: with it on they answer and the gap is invisible.
// IsThreatWarningEnabled alone was asked 58 times in one load.
//
// Answering falsely is the point. Each returns what the feature being absent
// looks like - no threat warnings, no runes, nobody to pass loot to - so the
// caller takes the branch it would take on a client where that feature is off,
// rather than dividing by a nil.
static int lua_ReturnFalse(lua_State* L) { lua_pushboolean(L, 0); return 1; }
static int lua_ReturnNil(lua_State* L)   { lua_pushnil(L); return 1; }
static int lua_ReturnZero(lua_State* L)  { lua_pushnumber(L, 0.0); return 1; }

static int lua_ReturnNothing(lua_State*) { return 0; }

/// Which channel the channel-list panel has highlighted. Panel state with no
/// counterpart in the game, kept here so the getter and setter agree.
static int& selectedDisplayChannel() { static int selected = 0; return selected; }

/// The channel pane's roster request (0x00504490): the channel's name on
/// CMSG_CHANNEL_DISPLAY_LIST, sent when the pane turns to a channel other
/// than the one it shows - not on every redraw. The chat handler keeps which
/// one that is, as the SMSG_USERLIST_* handlers act for it alone.
static void requestDisplayRoster(game::GameHandler* gh, const std::string& name) {
    if (!gh || name.empty()) return;
    if (auto* chat = gh->getChatHandler()) chat->displayChannelRoster(name);
}

/// One row of the channel pane, as 0x00504840 lays them out (0x20 bytes each
/// at 0xb74468): the Group, World and Custom headers in that order, each
/// followed - unless collapsed - by its rows. Group holds, off a battleground,
/// a Raid row in a raid (GetNumRaidMembers, 0xbeb608) and else a Party row
/// while the player's party has anyone else in it; on a battleground or arena
/// map (0x00572f50) the Party row and a Battleground row - the Raid row there
/// is voice chat's, which this client has none of. The header counts the
/// three flags, so a raid's Group says 2 over its one row, as the client's.
/// World holds the joined zone channels (slot +0x94), Custom the others not
/// being left (+0xa0). A header's count is every row of its kind, shown or
/// collapsed.
struct ChannelDisplayRow {
    enum class Kind { Header, Channel, Party, Raid, Battleground } kind = Kind::Header;
    int category = 0;                                      // header: 0 group, 1 world, 2 custom
    const game::chat_channels::Slot* slot = nullptr;       // channel rows
    uint32_t count = 0;                                    // header: rows of its kind; group rows: members
    bool world = false;
};
static std::array<bool, 3>& channelHeaderCollapsed() { static std::array<bool, 3> c{}; return c; }

static std::vector<ChannelDisplayRow> channelDisplayRows(game::GameHandler* gh) {
    std::vector<ChannelDisplayRow> rows;
    if (!gh) return rows;
    const auto& collapsed = channelHeaderCollapsed();
    const auto& party = gh->getPartyData();
    const bool inGroup = gh->isInGroup();
    const bool raid = inGroup && game::groupIsRaid(party.groupType);
    const uint64_t self = gh->getPlayerGuid();
    uint32_t subgroupOthers = 0;
    for (const auto& m : party.members)
        if (m.guid != self && (!raid || m.subGroup == party.subGroup)) ++subgroupOthers;
    const bool partyFlag = inGroup && subgroupOthers > 0;
    const int mapType = gh->currentMapInstanceType();
    const bool bgRow = raid && (mapType == 3 || mapType == 4);
    const bool raidRow = raid && !bgRow;
    const uint32_t raidCount = static_cast<uint32_t>(party.members.size()) + 1;
    rows.push_back({ChannelDisplayRow::Kind::Header, 0, nullptr,
                    static_cast<uint32_t>(partyFlag) + static_cast<uint32_t>(raidRow) +
                        static_cast<uint32_t>(bgRow),
                    false});
    if (!collapsed[0]) {
        if (raidRow) rows.push_back({ChannelDisplayRow::Kind::Raid, 0, nullptr, raidCount, false});
        else if (partyFlag)
            rows.push_back({ChannelDisplayRow::Kind::Party, 0, nullptr, subgroupOthers + 1, false});
        if (bgRow)
            rows.push_back({ChannelDisplayRow::Kind::Battleground, 0, nullptr,
                            static_cast<uint32_t>(party.members.size()) + 1, false});
    }
    const auto* chat = gh->getChatHandler();
    for (int category = 1; category <= 2; ++category) {
        const size_t header = rows.size();
        rows.push_back({ChannelDisplayRow::Kind::Header, category, nullptr, 0, false});
        if (!chat) continue;
        for (const auto& slot : chat->channelSlots().all()) {
            if (slot.number == 0) continue;
            const bool world = slot.zoneChannelId != 0;
            if (category == 1 ? !world : (world || slot.leaving)) continue;
            ++rows[header].count;
            if (!collapsed[static_cast<size_t>(category)])
                rows.push_back({ChannelDisplayRow::Kind::Channel, category, &slot, 0, world});
        }
    }
    return rows;
}

/// 0x004ff4f0 for the roster events: the channel row of that name (case
/// aside), one-based among all rows, 0 for none shown.
static int channelDisplayIndexOf(game::GameHandler* gh, const std::string& name) {
    const auto rows = channelDisplayRows(gh);
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto& row = rows[i];
        if (row.kind == ChannelDisplayRow::Kind::Channel && row.slot &&
            game::chat_channels::sameName(row.slot->name, name))
            return static_cast<int>(i) + 1;
    }
    return 0;
}

/// Expand/CollapseChannelHeader's shared half.
static int setChannelHeader(lua_State* L, bool collapse) {
    if (!lua_isnumber(L, 1)) return 0;
    auto* gh = getGameHandler(L);
    const long long index = std::llround(lua_tonumber(L, 1));
    const auto rows = channelDisplayRows(gh);
    if (index < 1 || static_cast<size_t>(index) > rows.size()) return 0;
    const auto& row = rows[static_cast<size_t>(index) - 1];
    if (row.kind != ChannelDisplayRow::Kind::Header) return 0;
    channelHeaderCollapsed()[static_cast<size_t>(row.category)] = collapse;
    if (gh) gh->fireAddonEvent("CHANNEL_UI_UPDATE", {});
    return 0;
}

/// The channel a pane row (one-based) names, or nullptr for a header, a group
/// row or no row at all.
static const game::chat_channels::Slot* displayChannelSlot(game::GameHandler* gh, long long index) {
    const auto rows = channelDisplayRows(gh);
    if (index < 1 || static_cast<size_t>(index) > rows.size()) return nullptr;
    const auto& row = rows[static_cast<size_t>(index) - 1];
    return row.kind == ChannelDisplayRow::Kind::Channel ? row.slot : nullptr;
}

/// Which of the four extra action bars are switched on: bottom-left,
/// bottom-right, right and the second right, in that order.
///
/// The real client mirrors these from the server's account data. Here they are
/// a preference with nowhere else to live, so they are kept beside the pair of
/// calls that read and write them - the setter used to accept them and forget,
/// which left the getter with nothing to answer.
static std::array<bool, 4>& actionBarToggles() {
    static std::array<bool, 4> shown{};
    return shown;
}

/// SetLayoutMode's value (frame manager +0xd08).
static int32_t& layoutMode() {
    static int32_t mode = 0;
    return mode;
}


/// The resolutions this client offers, as "WIDTHxHEIGHT" strings, and which of
/// them is current. One entry - the window as it actually is - because this
/// client does not enumerate modes.
///
/// UpdateMenuBarTop reads them together and immediately divides:
///   string.match((({GetScreenResolutions()})[GetCurrentResolution()] or ""),
///                "(%d+).-(%d+)")
/// then tonumber(width) / tonumber(height). An empty list makes both nil.
// GetScreenResolutions() → every mode, as "WxH", one return value each.
//
// It used to answer the window's current size and nothing else, so the video
// panel's dropdown had a single row and there was nothing to pick. The list is
// the one this client's own settings panel offers, shared rather than written
// twice, because the dropdown carries a *position* in it: it hands that index
// straight back to SetScreenResolution.
static int lua_GetScreenResolutions(lua_State* L) {
    for (int i = 0; i < ui::kNumDisplayResolutions; ++i)
        lua_pushstring(L, ui::displayResolutionLabel(i).c_str());
    return ui::kNumDisplayResolutions;
}

// GetCurrentResolution() → which of those the window is, counted from one.
static int lua_GetCurrentResolution(lua_State* L) {
    auto* svc = getLuaServices(L);
    const int idx = (svc && svc->getResolutionIndex) ? svc->getResolutionIndex() : 0;
    lua_pushnumber(L, idx + 1);
    return 1;
}

// SetScreenResolution(index) - the dropdown's row, counted from one.
//
// A no-op before this, which is why the comment beside RestoreVideoResolutionDefaults
// could say nothing above it was settable. Both records are moved together, so
// this client's own options do not show the size it had before.
/// The four anti-aliasing modes, in the shape the video panel reads them.
///
/// VideoOptionsResolutionPanel_GetMultisampleFormats walks its varargs in
/// threes - colour bits, depth bits, sample count - and formats each into
/// MULTISAMPLING_FORMAT_STRING. The colour and depth numbers are this client's
/// swapchain and depth buffer, which do not change with the mode; only the
/// sample count does, and those are the same four the client's own
/// Anti-aliasing setting offers.
static int lua_GetMultisampleFormats(lua_State* L) {
    static constexpr int kSamples[] = {1, 2, 4, 8};
    for (int samples : kSamples) {
        lua_pushnumber(L, 32);        // colour bits
        lua_pushnumber(L, 24);        // depth bits
        lua_pushnumber(L, samples);
    }
    return 3 * static_cast<int>(sizeof(kSamples) / sizeof(kSamples[0]));
}

/// The row of the list above that is in force, counted from one.
static int lua_GetCurrentMultisampleFormat(lua_State* L) {
    auto* svc = getLuaServices(L);
    const int row = (svc && svc->getAntiAliasingIndex) ? svc->getAntiAliasingIndex() : 0;
    lua_pushnumber(L, std::clamp(row, 0, 3) + 1);
    return 1;
}

/// SetMultisampleFormat(row) - the dropdown's row, counted from one.
static int lua_SetMultisampleFormat(lua_State* L) {
    auto* svc = getLuaServices(L);
    // 0x0054f980: anything but a number is row 1.
    const int row = lua_isnumber(L, 1) ? static_cast<int>(lua_tonumber(L, 1)) : 1;
    if (svc && svc->setAntiAliasingIndex && row >= 1) svc->setAntiAliasingIndex(row - 1);
    return 0;
}

/// GetRefreshRates() - one zero, which is this API's own word for "none".
///
/// Not nothing. VideoOptionsResolutionPanel_GetRefreshRates tests for exactly
/// one argument equal to zero and, finding it, disables the dropdown and greys
/// its label and text - which is what the real client does in windowed mode,
/// where the desktop owns the refresh rate. Returning nothing instead runs its
/// loop zero times, and the control was left blank, enabled and clickable with
/// nothing behind it.
///
/// The general rule that a list-returning function says "none" by returning
/// nothing still holds; this one is a caller that defined its own sentinel and
/// checks for it first.
/// The sound output drivers the Sound panel can offer, which is one.
///
/// AudioOptionsSoundPanelHardwareDropDown_Initialize loops from 0 to num-1 and
/// adds a button per driver. With num zero it added none, and an empty
/// dropdown does not draw empty - UIDropDownMenu_Refresh walks the shared
/// DropDownList1 buttons, so it reads whichever list was built last and takes
/// its text. The same shape that put a screen resolution in the Multisampling
/// box put someone else's answer in Game Sound Output.
///
/// This client opens whichever playback device the system offers and does not
/// switch between them, so the list is that one device by name - the truth
/// rather than a stub, and the shape GetScreenResolutions already takes.
static int lua_Sound_GetNumOutputDrivers(lua_State* L) {
    lua_pushnumber(L, audio::AudioEngine::instance().isInitialized() ? 1 : 0);
    return 1;
}

/// The driver at that index, counted from zero as the panel counts it.
static int lua_Sound_GetOutputDriverNameByIndex(lua_State* L) {
    // 0x00985ca0, whose usage line drops the "GameSystem_" from its name.
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: Sound_GetOutputDriverNameByIndex(OutputDriverIndex)");
    const int index = static_cast<int>(luaL_optnumber(L, 1, -1));
    std::string name = audio::AudioEngine::instance().getOutputDeviceName();
    if (index != 0 || name.empty()) { lua_pushnil(L); return 1; }
    lua_pushstring(L, name.c_str());
    return 1;
}

/// The voice chat system's drivers by index. There are none here, so no
/// name; the index must still be a number, or the usage line
/// (0x00985a50, 0x00985b10).
static int lua_Sound_ChatSystem_GetInputDriverNameByIndex(lua_State* L) {
    if (!lua_isnumber(L, 1))
        return luaL_error(L, "Usage: Sound_ChatSystem_GetInputDriverNameByIndex(InputDriverIndex)");
    lua_pushnil(L);
    return 1;
}
static int lua_Sound_ChatSystem_GetOutputDriverNameByIndex(lua_State* L) {
    if (!lua_isnumber(L, 1))
        return luaL_error(L, "Usage: Sound_ChatSystem_GetOutputDriverNameByIndex(OutputDriverIndex)");
    lua_pushnil(L);
    return 1;
}

static int lua_GetRefreshRates(lua_State* L) {
    lua_pushnumber(L, 0);
    return 1;
}

static int lua_SetScreenResolution(lua_State* L) {
    auto* svc = getLuaServices(L);
    // 0x0054f570: anything but a number is row 1.
    const int row = lua_isnumber(L, 1) ? static_cast<int>(lua_tonumber(L, 1)) : 1;
    if (svc && svc->setResolutionIndex && row >= 1) svc->setResolutionIndex(row - 1);
    return 0;
}

/// The battleground position list carries two kinds of entry, and the packet
/// says which by the block it arrived in.
///
/// AzerothCore's writer sends `m_numPlayerPositions` first - a count it always
/// writes as zero, with a commented-out loop beside it - and then the flag
/// carriers. So group 0 is the team positions, which no AzerothCore realm
/// sends, and group 1 is the carriers. The parser has recorded which all along
/// and the first version of these accessors ignored it, which would have drawn
/// flag carriers as ordinary party dots.
static const game::BgPlayerPosition* bgEntryAt(game::GameHandler* gh,
                                               int group, int index) {
    if (!gh || index < 1) return nullptr;
    int seen = 0;
    for (const auto& p : gh->getBgPlayerPositions()) {
        if (p.group != group) continue;
        if (++seen == index) return &p;
    }
    return nullptr;
}

static int bgCount(game::GameHandler* gh, int group) {
    if (!gh) return 0;
    int n = 0;
    for (const auto& p : gh->getBgPlayerPositions()) if (p.group == group) ++n;
    return n;
}

/// GetBattlefieldPosition(index) → where a team mate is, as a fraction across
/// the map, and their name.
///
/// Origin and no name past the end, because WorldMapFrame_Update's loop is
/// bounded by MAX_RAID_MEMBERS rather than by how many are present and hides
/// each frame whose position comes back as zero. On an AzerothCore realm that
/// is every one of them: the server writes the count and never the entries.
/// A canonical place on a map of the world on the map being shown, as the two
/// below push it (0x00544140): x and y, or 0 and 0 where it is not on this one.
/// Wherever the player is: a ghost on another continent sees its corpse there.
static int pushMapUV(lua_State* L, bool known, uint32_t mapId, const glm::vec3& at) {
    auto* svc = getLuaServices(L);
    float u = 0.0f, v = 0.0f;
    if (!known || !svc || !svc->mapUVForPlace || !svc->mapUVForPlace(mapId, at.x, at.y, at.z, u, v)) {
        u = 0.0f;
        v = 0.0f;
    }
    lua_pushnumber(L, u);
    lua_pushnumber(L, v);
    return 2;
}

// GetCorpseMapPosition() (0x00545950): where the player's corpse lies on the
// map being shown.
static int lua_GetCorpseMapPosition(lua_State* L) {
    auto* gh = getGameHandler(L);
    uint32_t mapId = 0;
    glm::vec3 at{0.0f};
    const bool known = gh && gh->getCorpsePlace(mapId, at);
    return pushMapUV(L, known, mapId, at);
}

// GetDeathReleasePosition() (0x005459c0): where a release would put the
// player - the spirit healer SMSG_DEATH_RELEASE_LOC named.
static int lua_GetDeathReleasePosition(lua_State* L) {
    auto* gh = getGameHandler(L);
    uint32_t mapId = 0;
    glm::vec3 at{0.0f};
    const bool known = gh && gh->getDeathReleaseLocation(mapId, at);
    return pushMapUV(L, known, mapId, at);
}

static int lua_GetBattlefieldPosition(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetBattlefieldPosition(index)");   // 0x0054c2e0
    auto* gh = getGameHandler(L);
    auto* svc = getLuaServices(L);
    const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
    float u = 0.0f, v = 0.0f;
    if (const auto* p = bgEntryAt(gh, 0, index)) {
        if (svc && svc->mapUVForWorldPos &&
            svc->mapUVForWorldPos(p->wowX, p->wowY, 0.0f, u, v)) {
            lua_pushnumber(L, u);
            lua_pushnumber(L, v);
            // A name not yet known is asked for, and its answer raises
            // WORLD_MAP_NAME_UPDATE (0x0054c2e0 -> 0x005496c0).
            // nil until it arrives.
            const std::string name = gh->nameOrAsk(p->guid, "WORLD_MAP_NAME_UPDATE", false);
            if (name.empty()) lua_pushnil(L);
            else lua_pushstring(L, name.c_str());
            return 3;
        }
    }
    lua_pushnumber(L, 0.0);
    lua_pushnumber(L, 0.0);
    lua_pushnil(L);
    return 3;
}

/// GetBattlefieldFlagPosition(index) → where a carried flag is, and which flag.
///
/// The third value names a texture under Interface\\WorldStateFrame, picked
/// as 0x0054d010 picks it (game::bg_flag): by the carrier's own team where it
/// is in sight, else by whether it is in the player's raid - so one carrier
/// alone is drawn with its flag as two are. The client keeps the carriers
/// last first (0x0054b3f0), and an index past them has no texture. The place
/// is the carrier's own while it is in sight (0x0054dcc0 -> 0x005444f0),
/// else the one the server's positions packet gave.
static int lua_GetBattlefieldFlagPosition(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetBattlefieldFlagPosition(index)");   // 0x0054dcc0
    auto* gh = getGameHandler(L);
    auto* svc = getLuaServices(L);
    const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
    float u = 0.0f, v = 0.0f;
    const auto* p = bgEntryAt(gh, 1, index);
    const char* flag = nullptr;
    std::optional<glm::vec2> carrierInSight;
    if (p) {
        std::optional<uint8_t> raceInSight;
        if (auto carrier = gh->getEntityManager().getEntity(p->guid);
            carrier && carrier->getType() == game::ObjectType::PLAYER) {
            raceInSight = static_cast<uint8_t>(
                carrier->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_0)) & 0xFF);
            carrierInSight = glm::vec2(carrier->getX(), carrier->getY());
        }
        bool inRaid = false;
        const auto& group = gh->getPartyData();
        if (game::groupIsRaid(group.groupType)) {
            for (const auto& m : group.members) inRaid = inRaid || m.guid == p->guid;
        }
        flag = game::bg_flag::texture(
            game::bg_flag::carrierTeam(raceInSight, gh->getPlayerRace(), inRaid), gh->getCurrentMapId());
    }
    if (p && flag && svc && svc->mapUVForWorldPos) {
        // The carrier's own place while it is in sight, else the packet's.
        if (const auto uv = game::bg_flag::mapPosition(
                carrierInSight, glm::vec2(p->wowX, p->wowY),
                [svc](float x, float y, float& mu, float& mv) {
                    return svc->mapUVForWorldPos(x, y, 0.0f, mu, mv);
                })) {
            u = uv->x;
            v = uv->y;
            lua_pushnumber(L, u);
            lua_pushnumber(L, v);
            lua_pushstring(L, flag);
            return 3;
        }
    }
    lua_pushnumber(L, 0.0);
    lua_pushnumber(L, 0.0);
    lua_pushnil(L);   // nobody carrying it (0x0054dcc0)
    return 3;
}

/// GetNumBattlefieldVehicles() / GetBattlefieldVehicleInfo(index)
///
/// The vehicles the world map and the battleground minimap draw their pins for.
/// Both loops ask for a count, then walk it, and hide whatever answers no
/// position - so "no vehicles" is an answer those windows act on, and the
/// answer they had here for years.
///
/// The client's list is unit-side and is never sent: see
/// game::vehicle::kVehicleFlagShownOnMap for how a guid gets onto it and off
/// again. Asking the units in view says the same set here; the client keeps its
/// entries in the order the units came onto it, while these come back by guid,
/// which is stable between frames. Both callers draw every entry the count
/// admits rather than holding one entry to one slot, so nothing that is drawn
/// moves because the order changed. The client stops at 40 (0x0054aba0); the
/// same stop is kept here.
static std::vector<uint64_t> battlefieldVehicleGuids(game::GameHandler* gh) {
    std::vector<uint64_t> out;
    if (!gh) return out;
    const auto* tables = gh->vehicleRoster().tables();
    if (!tables) return out;
    for (const auto& [guid, entity] : gh->getEntityManager().getEntities()) {
        const uint32_t vehicleId = gh->vehicleRoster().vehicleId(guid);
        if (vehicleId == 0) continue;
        const auto* row = tables->vehicle(vehicleId);
        if (!row || (row->flags & game::vehicle::kVehicleFlagShownOnMap) == 0) continue;
        out.push_back(guid);
    }
    std::ranges::sort(out);
    if (out.size() > 40) out.resize(40);
    return out;
}

static int lua_GetNumBattlefieldVehicles(lua_State* L) {
    lua_pushnumber(L, static_cast<double>(battlefieldVehicleGuids(getGameHandler(L)).size()));
    return 1;
}

/// Eight values, in the client's order (0x0054c4d0): the place on the map now
/// showing, the unit's name, whether it is driven, what kind of vehicle it is,
/// which way it faces, whether the local player is the one driving it, and
/// whether it is still about.
///
/// No position is no answer at all - the client looks both coordinates up
/// before it pushes anything and returns zero values when either fails, and
/// worldmapframe.lua tests `if ( vehicleX and … )` and hides the pin.
///
/// The three that are not straight reads of the unit:
///
///   4 (isPossessed) picks the "Occupied" half of the texture pair. The client
///     reads a bit of its own there - the byte at +0xd7 of the unit block that
///     also carries the creator guid, read five times over in the decompile and
///     written nowhere it shows - so the seats are asked instead: anyone sitting
///     in one of them counts as driving it. An airship nobody drives stays
///     unoccupied, which is the case the two maps show most.
///
///   7 (isPlayer) is the client's "+0xa30 0x400", whether the client controls
///     that unit (0x00714ac0) - which is how a vehicle the player is standing
///     in is not drawn a second time on top of the player's own marker. It is
///     not a check of the guid's type, and WoWee has the same bit already:
///     MovementHandler's client-control table, which SMSG_CLIENT_CONTROL_UPDATE
///     fills.
///
///   6 is the facing. worldmapframe.lua hands it straight to SetRotation, so it
///     is given in the same system the player arrow's facing is given in -
///     GetPlayerFacing's converted one - and not raw.
static int lua_GetBattlefieldVehicleInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    auto* svc = getLuaServices(L);
    const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
    if (!gh || !svc || index < 1) return luaReturnNil(L);
    const auto guids = battlefieldVehicleGuids(gh);
    if (index > static_cast<int>(guids.size())) return luaReturnNil(L);
    const uint64_t guid = guids[static_cast<size_t>(index) - 1];
    auto entity = gh->getEntityManager().getEntity(guid);
    // A vehicle is a unit, and its name and health are the unit's.
    if (!entity || !entity->isUnit()) return luaReturnNil(L);
    const auto* unit = static_cast<const game::Unit*>(entity.get());

    float u = 0.0f, v = 0.0f;
    if (!svc->mapUVForWorldPos ||
        !svc->mapUVForWorldPos(entity->getX(), entity->getY(), entity->getZ(), u, v)) {
        return luaReturnNil(L);
    }

    const uint32_t vehicleId = gh->vehicleRoster().vehicleId(guid);
    const auto* row = gh->vehicleRoster().tables() ? gh->vehicleRoster().tables()->vehicle(vehicleId)
                                                   : nullptr;
    bool occupied = false;
    for (uint32_t seat = 0; seat < game::vehicle::kSeatCount && !occupied; ++seat) {
        occupied = gh->vehicleRoster().occupant(guid, static_cast<uint8_t>(seat)) != 0;
    }
    auto* mh = gh->getMovementHandler();

    lua_pushnumber(L, u);                                   // 1: x across the map
    lua_pushnumber(L, v);                                   // 2: y down the map
    lua_pushstring(L, unit->getName().c_str());             // 3: unitName
    lua_pushboolean(L, occupied ? 1 : 0);                   // 4: isPossessed
    if (row && row->uiLocomotionType < game::vehicle::kUiLocomotionNames.size()) {
        lua_pushstring(L, game::vehicle::kUiLocomotionNames[row->uiLocomotionType]);
    } else {
        lua_pushnil(L);                                     // 5: vehicleType
    }
    lua_pushnumber(L, core::coords::canonicalToPlayerFacing(entity->getOrientation()));
                                                            // 6: orientation
    lua_pushboolean(L, mh && mh->unitHasClientControl(guid) ? 1 : 0);  // 7: isPlayer
    // The client asks its dead-or-ghost vtable slot (+0x128) and inverts it;
    // no health is how that reads here, the same test UnitIsDeadOrGhost makes.
    lua_pushboolean(L, unit->getHealth() != 0 ? 1 : 0);     // 8: isAlive
    return 8;
}

// ---- Chat window settings ----
//
// The three getters here answered with fixed numbers and every setter was
// missing, so the interface could read a chat window's settings and never save
// one. Moving a window, resizing it, recolouring it or closing it all went
// through a setter that did nothing, and the next FCF_LoadChatSettings read
// back the same defaults it read the first time.
//
// This is entirely client-side - WoW keeps it in the config, not on the server
// - so a store here is the whole feature rather than a stand-in for one.
struct ChatWindowSettings {
    std::string name;
    float fontSize = 14.0f;
    // Black at a quarter alpha, which is what the interface seeds a fresh
    // window with: DEFAULT_CHATFRAME_COLOR is {0,0,0} and
    // DEFAULT_CHATFRAME_ALPHA is 0.25, both in floatingchatframe.lua.
    //
    // These were white at full alpha. FCF_LoadChatSettings hands whatever is
    // here to FCF_SetWindowColor and FCF_SetWindowAlpha for every window that
    // has no saved settings of its own, so the chat opened behind an opaque
    // white panel with the text on it. Installs that ran such a build saved
    // that white, and loadInterfaceState repairs it on the way back in.
    float r = kChatBackgroundDefault[0], g = kChatBackgroundDefault[1];
    float b = kChatBackgroundDefault[2], alpha = kChatBackgroundDefault[3];
    bool shown = false;
    bool locked = false;
    int  docked = 0;            // 0 = not docked; otherwise its place on the dock
    bool uninteractable = false;
    // Saved geometry. Absent until something saves it, which is not the same as
    // zero: FCF_RestorePositionAndDimensions only restores what it is given,
    // and a zero width is a window with no width.
    bool hasPosition = false;
    std::string point = "TOPLEFT";
    float xOffset = 0.0f, yOffset = 0.0f;
    bool hasDimensions = false;
    float width = 0.0f, height = 0.0f;
    /// Which of ChatTypeGroup's names this window shows, and which chat
    /// channels it carries. Both are read once per login and are the whole of
    /// what a chat window listens to: ChatFrame_RegisterForMessages walks the
    /// first list and calls RegisterEvent for every event in each group, and
    /// nothing else in FrameXML registers a chat frame for a CHAT_MSG_ event.
    std::vector<std::string> messageGroups;
    std::vector<std::pair<std::string, int>> channels;
};

/// Every group name ChatTypeGroup defines in 3.3.5, which is what the General
/// window shows by default - say and yell through to loot, experience and the
/// error line. Names FrameXML does not know are skipped by the reader rather
/// than raising, so the cost of listing one too many is nothing and the cost of
/// missing one is that kind of message never appearing.
inline constexpr const char* kDefaultChatGroups[] = {
    "SYSTEM", "SAY", "EMOTE", "YELL", "WHISPER", "PARTY", "PARTY_LEADER",
    "RAID", "RAID_LEADER", "RAID_WARNING", "BATTLEGROUND",
    "BATTLEGROUND_LEADER", "GUILD", "OFFICER", "MONSTER_SAY", "MONSTER_YELL",
    "MONSTER_EMOTE", "MONSTER_WHISPER", "MONSTER_BOSS_EMOTE",
    "MONSTER_BOSS_WHISPER", "ERRORS", "AFK", "DND", "IGNORED", "BG_HORDE",
    "BG_ALLIANCE", "BG_NEUTRAL", "COMBAT_XP_GAIN", "COMBAT_HONOR_GAIN",
    "COMBAT_FACTION_CHANGE", "SKILL", "LOOT", "MONEY", "OPENING",
    "TRADESKILLS", "PET_INFO", "COMBAT_MISC_INFO", "ACHIEVEMENT",
    "GUILD_ACHIEVEMENT", "CHANNEL", "TARGETICONS",
};

/// NUM_CHAT_WINDOWS in 3.3.5. Indices are one-based from Lua.
static constexpr int kNumChatWindows = 10;

static std::array<ChatWindowSettings, kNumChatWindows>& chatWindows() {
    static std::array<ChatWindowSettings, kNumChatWindows> windows = [] {
        std::array<ChatWindowSettings, kNumChatWindows> w{};
        // WoW's default layout docks General and the combat log and leaves the
        // rest neither shown nor docked. Which window is being asked about
        // matters: docked is that window's place on the dock, and FCF_DockFrame
        // asserts that whatever claims position one is the dock's primary, so
        // answering one for every window claimed each was first.
        w[0].shown = true; w[0].docked = 1;
        w[1].shown = true; w[1].docked = 2;
        // General carries everything; the combat log window is driven by
        // Blizzard_CombatLog and registers its own events, so its list is
        // empty here exactly as it is in the real client.
        for (const char* g : kDefaultChatGroups) w[0].messageGroups.emplace_back(g);
        // The channels the default layout carries are filled in when they are
        // first asked for (settleWindowChannels): they are ChatChannels.dbc's
        // shortcuts and ids, in the client's language, and the file is not
        // read yet when this runs.
        return w;
    }();
    return windows;
}

/// Where the chat layout and the action-bar toggles live between runs.
///
/// The CVars got their own file first and these two stores were left in memory,
/// which is the same defect twice: a player who moves a chat window, renames a
/// tab, sends whispers to their own window or turns on the right-hand action
/// bars finds all of it back to default on the next login. Nothing about that
/// looks like a bug - it looks like the setting never took.
///
/// One file for both, because they are the same kind of thing: interface state
/// the real client keeps in account data this one has no equivalent of.
static std::string interfaceStatePath() {
    return core::getConfigRoot() + "/interface_state.cfg";
}

static void saveInterfaceState();

/// Make a window's channel list what the frame can match lines against.
///
/// FrameXML never adds a channel by itself - ChatFrame_RegisterForChannels
/// reads this list and nothing else fills it - so the first window starts
/// with the zone channels the client joins by itself, by shortcut and
/// ChatChannels.dbc id (0x00508320 hands them to 0x00501a70). The frame finds
/// a zone channel's lines by that id, since the line names it "Allgemein -
/// Dalaran" and the list "Allgemein"; a channel of the player's own it finds
/// by name. An empty first window is the defaults, not a setting: the
/// interface's reset empties it and expects the client to put them back.
///
/// A layout saved by builds that joined the channels by English name holds
/// "General" with no id, which matches nothing on a client in any other
/// language. Each is put back as its row's shortcut and id.
static void settleWindowChannels(lua_State* L, ChatWindowSettings& w, bool first) {
    auto* gh = getGameHandler(L);
    auto* ch = gh ? gh->getChatHandler() : nullptr;
    if (!ch || ch->channelRows().empty()) return;
    bool changed = false;
    if (first && w.channels.empty()) {
        for (const auto& c : ch->defaultWindowChannels()) w.channels.push_back(c);
        changed = !w.channels.empty();
    }
    for (auto& c : w.channels) {
        if (c.second != 0) continue;
        if (const auto* r = game::chat_channels::rowForLegacyName(ch->channelRows(), c.first)) {
            c = {r->shortcut, static_cast<int>(r->id)};
            changed = true;
        }
    }
    if (changed) saveInterfaceState();
}

/// The window a one-based index names, or nullptr if it names none. The
/// client rounds the index to the nearest whole number (0x004fbd90 and the
/// rest of the family); one outside 1 - 10 names no window.
static ChatWindowSettings* chatWindow(lua_State* L, int argIndex) {
    const double d = luaL_optnumber(L, argIndex, 0);
    if (!(d >= 0.5 && d < kNumChatWindows + 0.5)) return nullptr;
    const int id = static_cast<int>(std::lround(d));
    if (id < 1 || id > kNumChatWindows) return nullptr;
    return &chatWindows()[static_cast<size_t>(id - 1)];
}

/// The usage error when the index is not a number, as each of the family
/// raises it.
static bool chatWindowUsage(lua_State* L, const char* usage) {
    if (lua_isnumber(L, 1)) return true;
    luaL_error(L, "%s", usage);
    return false;
}

/// The message groups a chat window can take, in the client's order (the
/// table at 0x009fb7c0). Add and Remove match a name in any case against it
/// and ignore one not in it; GetChatWindowMessages answers in this order.
static constexpr const char* kChatMessageGroups[] = {
    "SYSTEM", "SYSTEM_NOMENU", "SAY", "EMOTE", "YELL", "WHISPER", "PARTY",
    "PARTY_LEADER", "RAID", "RAID_LEADER", "RAID_WARNING", "BATTLEGROUND",
    "BATTLEGROUND_LEADER", "GUILD", "OFFICER", "MONSTER_SAY", "MONSTER_YELL",
    "MONSTER_EMOTE", "MONSTER_WHISPER", "MONSTER_BOSS_EMOTE",
    "MONSTER_BOSS_WHISPER", "ERRORS", "AFK", "DND", "IGNORED", "BG_HORDE",
    "BG_ALLIANCE", "BG_NEUTRAL", "COMBAT_FACTION_CHANGE", "SKILL", "LOOT",
    "MONEY", "CHANNEL", "ACHIEVEMENT", "GUILD_ACHIEVEMENT", "TARGETICONS",
    "BN_WHISPER", "BN_WHISPER_INFORM", "BN_CONVERSATION",
    "BN_INLINE_TOAST_ALERT", "OPENING", "TRADESKILLS", "PET_INFO",
    "COMBAT_XP_GAIN", "COMBAT_HONOR_GAIN", "COMBAT_MISC_INFO"};

static const char* canonicalChatGroup(const char* name) {
    for (const char* g : kChatMessageGroups) {
        const char* a = name;
        const char* b = g;
        for (; *a && *b; ++a, ++b)
            if (std::toupper(static_cast<unsigned char>(*a)) != *b) break;
        if (!*a && !*b) return g;
    }
    return nullptr;
}

/// A colour component as the chat window keeps it (0x004fc470): round(v x
/// 255) as a byte, answered as that byte over 255.
static float chatColourByte(double v) {
    const long long b = std::llround(v * 255.0) & 0xff;
    return static_cast<float>(b) * 0.003921569f;
}

/// Write the chat layout and the bar toggles out.
///
/// Sorted and one key per line, the same shape as the CVar file beside it, so
/// the two read alike and a diff shows a settings change rather than hash order
/// moving. A name with a newline in it is dropped rather than written, since it
/// would come back as two broken lines.
static void saveInterfaceState() {
    const std::string path = interfaceStatePath();
    std::error_code ec;
    std::filesystem::create_directories(
        std::filesystem::path(path).parent_path(), ec);
    std::ofstream out(path);
    if (!out.is_open()) {
        LOG_WARNING("Could not save interface state to ", path);
        return;
    }
    const auto& bars = actionBarToggles();
    for (size_t i = 0; i < bars.size(); ++i)
        out << "bar." << (i + 1) << "=" << (bars[i] ? 1 : 0) << "\n";
    const auto& windows = chatWindows();
    for (size_t i = 0; i < windows.size(); ++i) {
        const auto& w = windows[i];
        const std::string k = "chat." + std::to_string(i + 1) + ".";
        if (w.name.find('\n') == std::string::npos)
            out << k << "name=" << w.name << "\n";
        out << k << "shown="   << (w.shown ? 1 : 0) << "\n";
        out << k << "locked="  << (w.locked ? 1 : 0) << "\n";
        out << k << "docked="  << w.docked << "\n";
        out << k << "uninteractable=" << (w.uninteractable ? 1 : 0) << "\n";
        out << k << "fontSize=" << w.fontSize << "\n";
        out << k << "colour=" << w.r << "," << w.g << "," << w.b << "," << w.alpha << "\n";
        // Position and dimensions only once something has saved them. Absent is
        // not zero: FCF_RestorePositionAndDimensions restores what it is given,
        // and a zero width is a window with no width.
        if (w.hasPosition)
            out << k << "position=" << w.point << "," << w.xOffset << "," << w.yOffset << "\n";
        if (w.hasDimensions)
            out << k << "size=" << w.width << "," << w.height << "\n";
        // Written even when empty, because empty is a real setting: a window
        // whose groups were all removed must come back empty rather than
        // falling to the defaults and refilling itself on the next login.
        std::string groups;
        for (const auto& g : w.messageGroups) {
            if (g.find_first_of(",\n") != std::string::npos) continue;
            if (!groups.empty()) groups += ",";
            groups += g;
        }
        out << k << "groups=" << groups << "\n";
        std::string chans;
        for (const auto& c : w.channels) {
            if (c.first.find_first_of(",:\n") != std::string::npos) continue;
            if (!chans.empty()) chans += ",";
            chans += c.first + ":" + std::to_string(c.second);
        }
        out << k << "channels=" << chans << "\n";
    }
}

/// Read them back, before the interface loads: a chat window is built from
/// these as it is created, and a value arriving later leaves the window
/// disagreeing with the setting.
static void loadInterfaceState() {
    std::ifstream in(interfaceStatePath());
    if (!in.is_open()) return;
    auto& bars = actionBarToggles();
    auto& windows = chatWindows();
    std::string line;
    size_t loaded = 0;
    bool repaired = false;
    while (std::getline(in, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        const std::string key = line.substr(0, eq);
        const std::string value = line.substr(eq + 1);
        auto num = [&value] {
            try { return std::stof(value); } catch (const std::exception&) { return 0.0f; }
        };
        if (key.rfind("bar.", 0) == 0) {
            const int idx = std::atoi(key.c_str() + 4);
            if (idx >= 1 && idx <= static_cast<int>(bars.size()))
                bars[static_cast<size_t>(idx - 1)] = (value == "1");
            ++loaded;
            continue;
        }
        if (key.rfind("chat.", 0) != 0) continue;
        const size_t dot = key.find('.', 5);
        if (dot == std::string::npos) continue;
        const int idx = std::atoi(key.substr(5, dot - 5).c_str());
        if (idx < 1 || idx > kNumChatWindows) continue;
        auto& w = windows[static_cast<size_t>(idx - 1)];
        const std::string field = key.substr(dot + 1);
        if      (field == "name")     w.name = value;
        else if (field == "shown")    w.shown = (value == "1");
        else if (field == "locked")   w.locked = (value == "1");
        else if (field == "docked")   w.docked = std::atoi(value.c_str());
        else if (field == "uninteractable") w.uninteractable = (value == "1");
        else if (field == "fontSize") {
            // Only a height text can be read at. num() answers 0 for anything
            // it cannot parse, and a zero here reaches SetFont as the size of
            // every line in the window. The interface offers 12 through 18.
            const float size = num();
            if (std::isfinite(size) && size >= 6.0f && size <= 32.0f) w.fontSize = size;
        }
        else if (field == "colour") {
            // Read into locals and only kept if all four are numbers, for the
            // same reason position and size below do it: this file is written
            // back out verbatim, so a nan taken in here is a nan saved again
            // every session after. On a miss the window keeps the fresh-window
            // colour the struct already holds.
            float cr = 0.0f, cg = 0.0f, cb = 0.0f, ca = 0.0f;
            if (std::sscanf(value.c_str(), "%f,%f,%f,%f", &cr, &cg, &cb, &ca) == 4 &&
                std::isfinite(cr) && std::isfinite(cg) && std::isfinite(cb) &&
                std::isfinite(ca)) {
                // A white panel is the one this client wrote before it had the
                // interface's own default, not one anybody picked, and at full
                // alpha it covers the chat with the text lost in it.
                if (repairChatBackground(cr, cg, cb, ca)) {
                    LOG_WARNING("Chat window ", idx,
                                " had a white background saved, which hides the "
                                "text; restoring the default.");
                    repaired = true;
                }
                w.r = cr;
                w.g = cg;
                w.b = cb;
                w.alpha = ca;
            }
        } else if (field == "position") {
            char pt[32] = {0};
            float px = 0.0f, py = 0.0f;
            // Read into locals and only kept if they are numbers. A file
            // written before this was refused on the way out still holds a
            // nan, and taking it back would restore the frame that swallows
            // every hit test - see lua_SetChatWindowSavedPosition.
            if (std::sscanf(value.c_str(), "%31[^,],%f,%f", pt, &px, &py) == 3 &&
                std::isfinite(px) && std::isfinite(py)) {
                w.point = pt;
                w.xOffset = px;
                w.yOffset = py;
                w.hasPosition = true;
            }
        } else if (field == "size") {
            float pw = 0.0f, ph = 0.0f;
            if (std::sscanf(value.c_str(), "%f,%f", &pw, &ph) == 2 &&
                std::isfinite(pw) && std::isfinite(ph)) {
                w.width = pw;
                w.height = ph;
                w.hasDimensions = true;
            }
        } else if (field == "groups") {
            w.messageGroups.clear();
            for (size_t at = 0; at <= value.size();) {
                const size_t comma = value.find(',', at);
                const std::string one = value.substr(at, comma - at);
                if (!one.empty()) w.messageGroups.push_back(one);
                if (comma == std::string::npos) break;
                at = comma + 1;
            }
        } else if (field == "channels") {
            w.channels.clear();
            for (size_t at = 0; at <= value.size();) {
                const size_t comma = value.find(',', at);
                const std::string one = value.substr(at, comma - at);
                const size_t colon = one.rfind(':');
                if (colon != std::string::npos && colon > 0) {
                    w.channels.emplace_back(one.substr(0, colon),
                                            std::atoi(one.c_str() + colon + 1));
                }
                if (comma == std::string::npos) break;
                at = comma + 1;
            }
        } else continue;
        ++loaded;
    }
    LOG_INFO("Interface state: loaded ", loaded, " value(s) from ",
             interfaceStatePath());
    // Written back at once rather than left for whatever saves next, so the
    // repair happens once and a player reading the file sees what the client
    // is actually using.
    if (repaired) saveInterfaceState();
}

/// A chat window's saved settings. FCF_SetWindowAlpha takes the alpha from
/// here and remembers it as oldAlpha, which the fade handlers then hand to
/// max() on every mouse-over - so a missing alpha is not a cosmetic gap, it is
/// an error every time the cursor crosses the frame.
static int lua_GetChatWindowInfo(lua_State* L) {
    if (!chatWindowUsage(L, "Usage: GetChatWindowInfo(index)")) return 0;
    const ChatWindowSettings* w = chatWindow(L, 1);
    if (!w) return 0;   // 0x004fbd90: nothing for an index past the ten

    lua_pushstring(L, w->name.c_str());
    lua_pushnumber(L, w->fontSize);
    lua_pushnumber(L, chatColourByte(w->r));
    lua_pushnumber(L, chatColourByte(w->g));
    lua_pushnumber(L, chatColourByte(w->b));
    lua_pushnumber(L, chatColourByte(w->alpha));
    // Numbers and nil, not booleans. docked is a dock position, not a flag -
    // FCF_LoadChatSettings hands it straight to FCF_DockFrame as the index to
    // insert at, and that compares it against a count. A boolean there is a
    // comparison between a boolean and a number, which is an error rather than
    // a wrong answer.
    if (w->shown) lua_pushnumber(L, 1.0); else lua_pushnil(L);
    if (w->locked) lua_pushnumber(L, 1.0); else lua_pushnil(L);
    if (w->docked > 0) lua_pushnumber(L, w->docked); else lua_pushnil(L);
    if (w->uninteractable) lua_pushnumber(L, 1.0); else lua_pushnil(L);
    return 10;
}

// GetChatWindowSavedPosition(index) → point, xOffset, yOffset
static int lua_GetChatWindowSavedPosition(lua_State* L) {
    if (!chatWindowUsage(L, "Usage: GetChatWindowSavedPosition(index)")) return 0;
    const ChatWindowSettings* w = chatWindow(L, 1);
    if (!w || !w->hasPosition) return luaReturnNil(L);
    lua_pushstring(L, w->point.c_str());
    lua_pushnumber(L, w->xOffset);
    lua_pushnumber(L, w->yOffset);
    return 3;
}

// GetChatWindowSavedDimensions(index) → width, height
static int lua_GetChatWindowSavedDimensions(lua_State* L) {
    if (!chatWindowUsage(L, "Usage: GetChatWindowSavedDimensions(index)")) return 0;
    const ChatWindowSettings* w = chatWindow(L, 1);
    if (!w || !w->hasDimensions) return luaReturnNil(L);
    lua_pushnumber(L, w->width);
    lua_pushnumber(L, w->height);
    return 2;
}

/// SetChatWindowName (0x004fc330): a string, or "" for anything else, kept to
/// 127 characters.
static int lua_SetChatWindowName(lua_State* L) {
    if (!chatWindowUsage(L, "Usage: SetChatWindowName(index, \"name\")")) return 0;
    if (auto* w = chatWindow(L, 1)) {
        w->name = lua_isstring(L, 2) ? lua_tostring(L, 2) : "";
        if (w->name.size() > 127) w->name.resize(127);
    }
    saveInterfaceState();
    return 0;
}
/// SetChatWindowSize (0x004fc3d0): two numbers, the size cut to a whole
/// number and kept only when it is more than 0.
static int lua_SetChatWindowSize(lua_State* L) {
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
        return luaL_error(L, "Usage: SetChatWindowSize(index, size)");
    if (auto* w = chatWindow(L, 1)) {
        const int size = luaToClientInt(L, 2);
        if (size > 0) w->fontSize = static_cast<float>(size);
    }
    saveInterfaceState();
    return 0;
}
/// SetChatWindowColor(index, r, g, b) (0x004fc470): all four numbers or the
/// usage error, each component kept as a byte. (GetChatWindowInfo answers
/// numbers for every window there is, so FCF_SetWindowColor always has them.)
static int lua_SetChatWindowColor(lua_State* L) {
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2) || !lua_isnumber(L, 3) || !lua_isnumber(L, 4))
        return luaL_error(L, "Usage: SetChatWindowColor(index, r, g, b)");
    if (auto* w = chatWindow(L, 1)) {
        w->r = chatColourByte(lua_tonumber(L, 2));
        w->g = chatColourByte(lua_tonumber(L, 3));
        w->b = chatColourByte(lua_tonumber(L, 4));
    }
    saveInterfaceState();
    return 0;
}
static int lua_SetChatWindowAlpha(lua_State* L) {
    // 0x004fc5b0: two numbers or the usage error.
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
        return luaL_error(L, "Usage: SetChatWindowAlpha(index, alpha)");
    if (auto* w = chatWindow(L, 1)) w->alpha = chatColourByte(lua_tonumber(L, 2));
    saveInterfaceState();
    return 0;
}
/// SetChatWindowShown, Locked and Uninteractable (0x004fc810, 0x004fc660,
/// 0x004fc6e0): the flag as the client reads one - none is yes for Shown and
/// no for the other two.
static int lua_SetChatWindowShown(lua_State* L) {
    if (!chatWindowUsage(L, "Usage: SetChatWindowShown(index, shown)")) return 0;
    if (auto* w = chatWindow(L, 1)) w->shown = luaClientSwitchArg(L, 2, true);
    saveInterfaceState();
    return 0;
}
static int lua_SetChatWindowLocked(lua_State* L) {
    if (!chatWindowUsage(L, "Usage: SetChatWindowLocked(index, locked)")) return 0;
    if (auto* w = chatWindow(L, 1)) w->locked = luaClientSwitchArg(L, 2, false);
    saveInterfaceState();
    return 0;
}
/// The dock position, which is a number and not a flag - see GetChatWindowInfo.
/// Anything but a number is undocked, 0 (0x004fc760: the number rounded).
static int lua_SetChatWindowDocked(lua_State* L) {
    if (!chatWindowUsage(L, "Usage: SetChatWindowDocked(index, docked)")) return 0;
    if (auto* w = chatWindow(L, 1))
        w->docked = lua_isnumber(L, 2) ? static_cast<int>(std::lround(lua_tonumber(L, 2))) : 0;
    saveInterfaceState();
    return 0;
}
static int lua_SetChatWindowUninteractable(lua_State* L) {
    if (!chatWindowUsage(L, "Usage: SetChatWindowUninteractable(index, uninteractable)")) return 0;
    if (auto* w = chatWindow(L, 1)) w->uninteractable = luaClientSwitchArg(L, 2, false);
    saveInterfaceState();
    return 0;
}
/// SetChatWindowSavedPosition(index, "point", x, y) (0x004fc890): all four
/// or the usage error, and a point the client knows - any case - or
/// "Unknown Region Point".
static int lua_SetChatWindowSavedPosition(lua_State* L) {
    if (!lua_isnumber(L, 1) || !lua_isstring(L, 2) || !lua_isnumber(L, 3) || !lua_isnumber(L, 4))
        return luaL_error(L, "Usage: SetChatWindowSavedPosition(index, \"point\", xOffsetRatio, yOffsetRatio)");
    auto* w = chatWindow(L, 1);
    if (!w) return 0;
    const int pointIndex = ui::layout_cache::pointIndex(lua_tostring(L, 2));
    if (pointIndex < 0) return luaL_error(L, "Unknown Region Point");
    const std::string point = ui::layout_cache::kPoints[static_cast<size_t>(pointIndex)];
    const float x = static_cast<float>(lua_tonumber(L, 3));
    const float y = static_cast<float>(lua_tonumber(L, 4));
    // A position is saved as a fraction of the screen, so anything that made
    // the screen zero for a frame makes this nan - and a nan written out is
    // permanent, because it is read back on every login and put straight into
    // the frame's rect. From there it is not a misplaced window: a rect with a
    // nan in it matches every hit test, since every comparison against a nan
    // is false, and one mouse-enabled frame answering every hit test stops the
    // camera turning for good. Refused rather than stored.
    if (!std::isfinite(x) || !std::isfinite(y)) {
        LOG_WARNING("Refusing a chat window position that is not a number: ",
                    x, ",", y);
        return 0;
    }
    w->point   = point;
    w->xOffset = x;
    w->yOffset = y;
    w->hasPosition = true;
    saveInterfaceState();
    return 0;
}
/// SetChatWindowSavedDimensions(index, width, height) (0x004fc9a0): three
/// numbers or the usage error.
static int lua_SetChatWindowSavedDimensions(lua_State* L) {
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2) || !lua_isnumber(L, 3))
        return luaL_error(L, "Usage: SetChatWindowSavedDimensions(index, width, height)");
    auto* w = chatWindow(L, 1);
    if (!w) return 0;
    const float wd = static_cast<float>(lua_tonumber(L, 2));
    const float ht = static_cast<float>(lua_tonumber(L, 3));
    if (!std::isfinite(wd) || !std::isfinite(ht)) {
        LOG_WARNING("Refusing chat window dimensions that are not numbers: ",
                    wd, "x", ht);
        return 0;
    }
    w->width  = wd;
    w->height = ht;
    w->hasDimensions = true;
    saveInterfaceState();
    return 0;
}

/// ResetChatWindows() (0x00501f00) - back to the layout a new character
/// starts with, and the chat colour table with it: every type's colour and
/// class flag from the defaults (0x009fa598), CHANNEL1..10 in CHANNEL's.
///
/// Then announced as 12340 does: UPDATE_CHAT_WINDOWS (0x182) - every chat
/// frame re-reads its settings and its message groups and channels on it,
/// the floating ones as on UPDATE_FLOATING_CHAT_WINDOWS - and after it one
/// UPDATE_CHAT_COLOR (0xbd) and one UPDATE_CHAT_COLOR_NAME_BY_CLASS (0x28e)
/// per type and channel.
static int lua_ResetChatWindows(lua_State* L) {
    auto& windows = chatWindows();
    windows = std::array<ChatWindowSettings, kNumChatWindows>{};
    windows[0].shown = true; windows[0].docked = 1;
    windows[1].shown = true; windows[1].docked = 2;
    chatColorTable().setDefaults();

    lua_getfield(L, LUA_REGISTRYINDEX, "wowee_lua_engine");
    auto* engine = static_cast<LuaEngine*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (engine) {
        engine->fireEvent("UPDATE_CHAT_WINDOWS", {});
        char r[16], g[16], b[16];
        for (const auto& c : chatColorTable().entries()) {
            std::snprintf(r, sizeof(r), "%.3f", c.r / 255.0);
            std::snprintf(g, sizeof(g), "%.3f", c.g / 255.0);
            std::snprintf(b, sizeof(b), "%.3f", c.b / 255.0);
            engine->fireEvent("UPDATE_CHAT_COLOR", {c.name, r, g, b});
            engine->fireEvent("UPDATE_CHAT_COLOR_NAME_BY_CLASS", {c.name, game::eventBool(c.nameByClass)});
        }
    }
    saveInterfaceState();
    return 0;
}

/// SetChatColorNameByClass(chatType, on) (0x004fedc0): the type's class
/// flag in the chat colour table, and UPDATE_CHAT_COLOR_NAME_BY_CLASS when a
/// type of that name exists.
static int lua_SetChatColorNameByClass(lua_State* L) {
    if (!lua_isstring(L, 1)) {
        return luaL_error(L, "Usage: SetChatColorNameByClass(chatType, colorNameByClass)");
    }
    const std::string type = lua_tostring(L, 1);
    const bool on = luaClientSwitchArg(L, 2, false);
    if (!chatColorTable().setNameByClass(type, on)) return 0;
    if (auto* gh = getGameHandler(L)) {
        gh->fireAddonEvent("UPDATE_CHAT_COLOR_NAME_BY_CLASS", {type, game::eventBool(on)});
    }
    return 0;
}

/// ResetChatColors() (0x004fed10): every chat type back to its colour. The
/// class flags stay, and nothing is said - the interface asks again.
static int lua_ResetChatColors(lua_State* L) {
    (void)L;
    chatColorTable().resetColors();
    return 0;
}

/// Names FrameXML reached for and did not find, harvested from a run rather
/// than guessed at: the fallback records each once and reports the list at
/// shutdown. Each answers with what the feature being absent looks like, so
/// the caller takes the branch it would take on a client where that feature is
/// switched off.
static int lua_GetMapInfo(lua_State* L) {
    // mapFileName, textureHeight, textureWidth - always three (0x00544ca0).
    // WorldMapFrame builds every detail tile's path out of the first:
    // "Interface\\WorldMap\\"..name.."\\"..name..i. Answered as an empty
    // string, that came out as "Interface\\WorldMap\\\\1" and the map was
    // drawn with no background at all - and because "" is true in Lua, the
    // interface's own fallback to the world map never ran either. Nil
    // (0x00543c60: no WorldMapArea row, Azeroth's and the cosmic map) is what
    // it wants there.
    auto* svc = getLuaServices(L);
    const std::string name = (svc && svc->getMapFileName) ? svc->getMapFileName()
                                                          : std::string();
    if (name.empty()) lua_pushnil(L);
    else lua_pushstring(L, name.c_str());
    // The second is the map's height in the 1002-wide frame (0x00543cd0), the
    // third that with its low byte raised to a power of two: 668 -> 768.
    const uint32_t height = (svc && svc->getMapInfoHeight) ? svc->getMapInfoHeight() : 0u;
    lua_pushnumber(L, static_cast<double>(height));
    lua_pushnumber(L, static_cast<double>(rendering::world_map::mapInfoPaddedHeight(height)));
    return 3;
}

/// The expansion this client speaks. Two is Wrath, which is what the wire
/// format and the DBC layouts here assume.
/// The expansion, counted from zero: 0 vanilla, 1 TBC, 2 Wrath. That is the
/// numbering LFGDungeons.dbc's expansion column uses and the one
/// MAX_PLAYER_LEVEL_TABLE is keyed by - [0]=60, [1]=70, [2]=80.
static int expansionLevelZeroBased(lua_State* L) {
    auto* svc = getLuaServices(L);
    auto* reg = svc ? svc->expansionRegistry : nullptr;
    auto* prof = reg ? reg->getActive() : nullptr;
    if (!prof) return 2;
    if (prof->id == "wotlk") return 2;
    if (prof->id == "tbc") return 1;
    return 0;   // classic and turtle
}

static int lua_GetExpansionLevel(lua_State* L) {
    lua_pushnumber(L, expansionLevelZeroBased(L));
    return 1;
}


// The always-up battleground score lines, in the order FrameXML asks for them.
// The server sends world states as bare key/value pairs, so the labels come
// from the shared table this client's own heads-up display also reads.
struct WorldStateLine {
    std::string text;
};

static std::vector<WorldStateLine> worldStateLines(game::GameHandler* gh) {
    std::vector<WorldStateLine> out;
    if (!gh) return out;
    const game::BgScoreDef* def = game::findBgScoreDef(gh->getWorldStateMapId());
    if (!def) return out;

    auto alliance = gh->getWorldState(def->allianceKey);
    auto horde    = gh->getWorldState(def->hordeKey);
    if (!alliance && !horde) return out;

    uint32_t maxScore = def->hardcodedMax;
    if (def->maxKey != 0) {
        if (auto mv = gh->getWorldState(def->maxKey)) maxScore = *mv;
    }
    const bool showMax = maxScore > 0 && def->unit && def->unit[0] != '\0';

    char buf[96];
    for (int side = 0; side < 2; ++side) {
        const char* label = side == 0 ? "Alliance" : "Horde";
        const uint32_t score = (side == 0 ? alliance : horde).value_or(0);
        if (showMax) snprintf(buf, sizeof(buf), "%s: %u/%u", label, score, maxScore);
        else         snprintf(buf, sizeof(buf), "%s: %u", label, score);
        out.push_back({buf});
    }
    return out;
}

// GetNumWorldStateUI() - how many always-up lines there are to draw: the
// WorldStateUI.dbc rows for the place and the player's phases (0x00548720);
// the battleground's two scores where this install has no such file.
static int lua_GetNumWorldStateUI(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (const auto lines = gh ? gh->worldStateUiLines() : std::nullopt) {
        lua_pushnumber(L, static_cast<double>(lines->size()));
        return 1;
    }
    lua_pushinteger(L, static_cast<lua_Integer>(worldStateLines(gh).size()));
    return 1;
}

/// GetWorldStateUIInfo from the file's row (0x00548d40): its type, the
/// state its variable holds (1 where it names none), the text with the
/// world states put in, the icons, tooltips and extended UI, and the
/// extended UI's three states.
static int pushWorldStateUiRow(lua_State* L, game::GameHandler& gh, const game::world_state_ui::Row& row) {
    const auto state = [&gh](uint32_t id) { return gh.getWorldState(id).value_or(0u); };
    lua_pushnumber(L, row.type);
    lua_pushnumber(L, row.stateVariable == 0 ? 1.0 : static_cast<double>(state(row.stateVariable)));
    lua_pushstring(L, game::world_state_ui::text(row.text, state, gh.worldStateNow()).c_str());
    lua_pushstring(L, row.icon.c_str());
    lua_pushstring(L, row.dynamicIcon.c_str());
    lua_pushstring(L, row.tooltip.c_str());
    lua_pushstring(L, row.dynamicTooltip.c_str());
    lua_pushstring(L, row.extendedUI.c_str());
    for (uint32_t variable : row.extendedUIState) lua_pushnumber(L, static_cast<double>(state(variable)));
    return 11;
}

// GetWorldStateUIInfo(index) → uiType, state, text, icon, dynamicIcon, tooltip,
// dynamicTooltip, extendedUI, extendedUIState1, extendedUIState2, extendedUIState3
//
// uiType 0 keeps worldstateframe.lua out of its world-PvP branch, which is the
// one gated on a CVar and on IsSubZonePVPPOI. state 1 means "show, no flash".
static int lua_GetWorldStateUIInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (const auto rows = gh ? gh->worldStateUiLines() : std::nullopt) {
        if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetWorldStateUIInfo(index)");
        const auto at = static_cast<int64_t>(std::llround(lua_tonumber(L, 1))) - 1;
        if (at < 0 || at >= static_cast<int64_t>(rows->size())) {
            lua_pushnumber(L, 0);
            return 1;
        }
        return pushWorldStateUiRow(L, *gh, *(*rows)[static_cast<size_t>(at)]);
    }
    const int index = static_cast<int>(luaL_optinteger(L, 1, 0));
    const auto lines = worldStateLines(getGameHandler(L));
    if (index < 1 || index > static_cast<int>(lines.size())) return 0;

    lua_pushinteger(L, 0);                              // uiType
    lua_pushinteger(L, 1);                              // state
    lua_pushstring(L, lines[index - 1].text.c_str());   // text
    lua_pushstring(L, "");                              // icon
    lua_pushstring(L, "");                              // dynamicIcon
    lua_pushstring(L, "");                              // tooltip
    lua_pushstring(L, "");                              // dynamicTooltip
    lua_pushstring(L, "");                              // extendedUI
    lua_pushinteger(L, 0);                              // extendedUIState1
    lua_pushinteger(L, 0);                              // extendedUIState2
    lua_pushinteger(L, 0);                              // extendedUIState3
    return 11;
}

static int lua_GetDefaultLanguage(lua_State* L) {
    auto* gh = getGameHandler(L);
    static const std::set<uint8_t> kHordeRaces = {2, 5, 6, 8, 10};
    const bool horde = gh && kHordeRaces.count(gh->getPlayerRace()) > 0;
    // Named from Languages.dbc, as every chat line's language is. ChatFrame
    // prints "[language]" in front of any line whose language differs from
    // this, and an English "Common" beside a German "Gemeinsprache" from the
    // file differed on every line - so a localized client headed everything
    // the player's own faction said, and their custom emotes, with it.
    // Orcish is language 1 and Common 7; the English names when the file
    // has neither.
    const std::string& fromFile = gh ? gh->getLanguageName(horde ? 1u : 7u) : std::string();
    lua_pushstring(L, !fromFile.empty() ? fromFile.c_str() : (horde ? "Orcish" : "Common"));
    return 1;
}

/// No enchant on either hand: four values per hand, and MainMenuBar reads the
/// expiry as a number.
/// GetWeaponEnchantInfo() → per hand: hasEnchant, expiration, charges.
///
/// It answered no for both hands unconditionally, so TemporaryEnchantFrame
/// took its early exit and hid itself - a sharpening stone or an oil showed
/// nothing at all. The buff bar is handed over, so this client's own weapon
/// enchant display beside it is suppressed and this was the only one left.
///
/// The enchant is tracked per equipped item; its remaining time is not, and
/// the frame reads expiration only to write a countdown under an icon it has
/// already decided to show. Zero there costs the countdown, not the icon.
static int lua_GetWeaponEnchantInfo(lua_State* L) {
    // 0x005eaca0: per hand 1 or nil, the ms left and the charges - nil, nil
    // for a hand without a temporary enchant; six nils without a player.
    auto* gh = getGameHandler(L);
    if (!gh || !gh->getEntityManager().getEntity(gh->getPlayerGuid())) {
        for (int i = 0; i < 6; ++i) lua_pushnil(L);
        return 6;
    }
    const game::EquipSlot kHands[2] = {game::EquipSlot::MAIN_HAND,
                                       game::EquipSlot::OFF_HAND};
    for (const game::EquipSlot hand : kHands) {
        const uint64_t guid = gh->getEquipSlotGuid(static_cast<int>(hand));
        if (guid == 0 || gh->getItemEnchantIds(guid).second == 0) {
            lua_pushnil(L); lua_pushnil(L); lua_pushnil(L);
            continue;
        }
        const auto [ms, charges] = gh->getItemTempEnchantTime(guid);
        lua_pushnumber(L, 1);
        // The time left only while the duration field is set (0x005e8290 != 0);
        // a temporary enchant without a duration answers nil, not 0.
        if (gh->itemTempEnchantHasDuration(guid)) lua_pushnumber(L, ms);
        else lua_pushnil(L);
        lua_pushnumber(L, charges);
    }
    return 6;
}

/// Which modifier keys are held. Answered from the real keyboard rather than
/// falsely, because a shift-click means something different from a click and
/// FrameXML asks these on every button press.
static int lua_IsShiftKeyDown(lua_State* L) {
    luaPushOneOrNil(L, (interfaceModifiers() & (kLeftShift | kRightShift)) != 0);
    return 1;
}
static int lua_IsControlKeyDown(lua_State* L) {
    luaPushOneOrNil(L, (interfaceModifiers() & (kLeftCtrl | kRightCtrl)) != 0);
    return 1;
}
static int lua_IsAltKeyDown(lua_State* L) {
    luaPushOneOrNil(L, (interfaceModifiers() & (kLeftAlt | kRightAlt)) != 0);
    return 1;
}
// The one-sided forms (0x005144c0 and its five siblings): each its own key.
template <uint32_t Modifier>
static int lua_IsSidedKeyDown(lua_State* L) {
    luaPushOneOrNil(L, (interfaceModifiers() & Modifier) != 0);
    return 1;
}
static int lua_IsModifierKeyDown(lua_State* L) {
    luaPushOneOrNil(L, interfaceModifiers() != 0);
    return 1;
}

/// Whether an addon is loaded. Real rather than false: the registry holds the
/// addons that were enabled and loaded this session, and FrameXML asks before
/// deciding whether a feature exists - answering no where the answer is yes
/// hides an addon from the interface that is meant to work with it.
static int lua_IsAddOnLoaded(lua_State* L) {
    // Loaded, from the moment its files begin, and whether they have all run
    // (0x00511b30: +0x18, +0x19).
    const std::string name = addonNameArg(L, 1, "Usage: IsAddOnLoaded(index or \"name\")");
    auto* svc = getLuaServices(L);
    luaPushOneOrNil(L, svc && svc->isAddOnLoaded && svc->isAddOnLoaded(name));
    luaPushOneOrNil(L, svc && svc->isAddOnFinished && svc->isAddOnFinished(name));
    return 2;
}

/// GetTime() → seconds since the client started, as a float.
///
/// The interface's shared reference for anything timed: a cooldown records
/// GetTime() + duration and something else compares against it later. It was
/// never implemented, so every one of those comparisons was against nil -
/// including the ones in this client's own bootstrap.
/// LoadAddOn(name) → loaded, reason.
///
/// The reason is not optional when loaded is false: UIParentLoadAddOn builds
/// an error message out of _G["ADDON_" .. reason], so nil there is a
/// concatenation against nothing. These are Blizzard's own load-on-demand
/// panels - the talent frame and its like - which this client does not ship,
/// and MISSING is the reason string for exactly that.
/// LoadAddOn(name) → loaded, reason
///
/// How the interface reaches half its own panels: the talent tree, the
/// achievement window, the macro editor, the key bindings, the trade skill and
/// glyph frames are all load-on-demand addons that FrameXML asks for the first
/// time one is opened. This answered "MISSING" unconditionally, so none of them
/// ever appeared - and an addon that ships an optional module got the same.
// LoadAddOn(index or "name") (0x00528920): the index or the name, or the
// usage line and the range error; 1, nil when it loads, else nil and the
// reason - UNKNOWN_ERROR when there is none to give.
static int lua_LoadAddOn(lua_State* L) {
    const std::string addon = addonNameArg(L, 1, "Usage: LoadAddOn(index or \"name\")");
    const char* name = addon.c_str();
    auto* svc = getLuaServices(L);
    if (!svc || !svc->loadAddOn) {
        lua_pushnil(L);
        lua_pushstring(L, "UNKNOWN_ERROR");
        return 2;
    }
    // Blizzard_Calendar loads. It was refused for a long time, and the note
    // that stood here is worth keeping in outline: the minimap's date button
    // calls Calendar_LoadUI, whose CalendarFrame_OnShow calls OpenCalendar, so
    // loading the addon with its verbs missing raised on one click. Saying no
    // made the button do nothing, which was the truth.
    //
    // What changed is that there is a calendar behind it now - the packet is
    // parsed into CalendarData, and the month grid, the day lists and the
    // holidays are answered from it. The write side is still missing, and a
    // missing global is a callable stand-in rather than a raise, so creating
    // an event does nothing rather than breaking the window it is in.
    std::string reason;
    const bool ok = svc->loadAddOn(name, reason);
    luaPushOneOrNil(L, ok ? 1 : 0);
    if (ok) { lua_pushnil(L); return 2; }
    // Only a reason the interface has a string for. UIParentLoadAddOn does
    //
    //     message(format(ADDON_LOAD_FAILED, name, _G["ADDON_"..reason]))
    //
    // so a token globalstrings does not define makes that lookup nil and
    // format raise - the report of a failed load failing, inside whichever
    // panel was being opened. Every load-on-demand panel opens this way.
    //
    // The list is globalstrings' own ADDON_* names, which is where the far
    // side reads them from. Anything else is UNKNOWN_ERROR, as 0x00528920
    // answers when it has no reason of its own.
    static const char* kKnown[] = {
        "BANNED", "CORRUPT", "DEMAND_LOADED", "DEP_BANNED", "DEP_CORRUPT",
        "DEP_DEMAND_LOADED", "DEP_DISABLED", "DEP_INCOMPATIBLE",
        "DEP_INSECURE", "DEP_INTERFACE_VERSION", "DEP_MISSING", "DISABLED",
        "INCOMPATIBLE", "INSECURE", "INTERFACE_VERSION", "MISSING", "UNKNOWN_ERROR",
    };
    bool known = false;
    for (const char* k : kKnown) {
        if (reason == k) { known = true; break; }
    }
    lua_pushstring(L, known ? reason.c_str() : "UNKNOWN_ERROR");
    return 2;
}

/// A cooldown that is not running. Three values, in the order the reference
/// client's GetSummonFriendCooldown (0x00511d30) pushes them: start, duration,
/// and a third the caller ignores - FrameXML reads the first two and adds them
/// (`local start, duration = GetSummonFriendCooldown(); start + duration`), so
/// one of them missing is arithmetic on nil.
///
/// The client asks its own cooldown store for the spell id it was taught
/// (0x00809000, whose instructions push the three outputs in the order
/// duration, start, enabled and so hand back start and duration swapped unless
/// the caller swaps them back), and that store sets enabled to 1 before it looks
/// anything up - so a client holding no such spell still answers "enabled", with
/// 0 and 0 for the times. Hence the third value here: 0, 0, 1 and not 0, 0.
/// See the CanSummonFriend row in lua_social_api.cpp for why no realm of this
/// client's ever supplies that spell id.
static int lua_ReturnNoCooldown(lua_State* L) {
    lua_pushnumber(L, 0.0);
    lua_pushnumber(L, 0.0);
    lua_pushnumber(L, 1.0);
    return 3;
}

/// Whether this realm lets players fight anywhere: Cfg_Configs'
/// PlayerKillingAllowed for the realm's type (0x00405540), or, without the
/// file, the two PvP types.
static bool pvpRealm(game::GameHandler* gh) {
    const uint8_t type = gh->getRealmType();
    auto* am = gh->services().assetManager;
    if (am && am->isInitialized()) {
        // Cfg_Configs: ID, RealmType, PlayerKillingAllowed, Roleplaying.
        if (auto cfg = am->loadDBCOptional("Cfg_Configs.dbc"); cfg && cfg->isLoaded() && cfg->getFieldCount() > 2) {
            for (uint32_t r = 0; r < cfg->getRecordCount(); ++r)
                if (cfg->getUInt32(r, 1) == type) return cfg->getUInt32(r, 2) != 0;
            return false;
        }
    }
    return type == 1 || type == 8;
}

/// GetZonePVPInfo() (0x0051ba50). The subzone's AreaTable flags, or the
/// zone's when the subzone has no row. Sanctuary (0x800), arena (0x80) and
/// combat (0x1000000) are answered with whether the subzone said so. Else
/// nothing at all, unless the realm is a PvP one or the zone is flagged
/// for world PvP (0x10). Then the zone's faction mask against the player's
/// faction template decides: friendly when its friend groups meet it (or
/// with no template), hostile when its enemy groups do, contested otherwise
/// or when the area is marked so (0x40000). The third answer is the first
/// FactionGroup in the mask with a name.
static int lua_GetZonePVPInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const auto t = zoneTexts(L);
    const uint32_t zoneId = t.known ? t.zoneId : gh->getWorldStateZoneId();
    const auto sub = t.known ? gh->getAreaPvpFields(t.subzoneId) : std::nullopt;
    const auto zone = gh->getAreaPvpFields(zoneId);
    const bool fromSub = sub.has_value();
    const uint32_t flags = sub ? sub->first : (zone ? zone->first : 0u);
    const auto named = [L, fromSub](const char* type) {
        lua_pushstring(L, type);
        if (fromSub) lua_pushnumber(L, 1); else lua_pushnil(L);
        return 2;
    };
    if (flags & 0x800u) return named("sanctuary");
    if (flags & 0x80u) return named("arena");
    if (flags & 0x1000000u) return named("combat");
    const auto player = gh->getEntityManager().getEntity(gh->getPlayerGuid());
    if (!zone || !player || (!pvpRealm(gh) && (zone->first & 0x10u) == 0)) return 0;
    const uint32_t mask = zone->second;
    auto* am = gh->services().assetManager;
    const bool assets = am && am->isInitialized();
    const char* type = "contested";
    if ((flags & 0x40000u) == 0) {
        type = "friendly";
        const uint32_t templateId = player->getField(game::fieldIndex(game::UF::UNIT_FIELD_FACTIONTEMPLATE));
        auto templates = assets ? am->loadDBCOptional("FactionTemplate.dbc") : nullptr;
        const auto* layouts = pipeline::getActiveDBCLayout();
        const auto* ftL = layouts ? layouts->getLayout("FactionTemplate") : nullptr;
        const uint32_t friendF = ftL ? ftL->tryField("FriendGroup") : 4u;
        const uint32_t enemyF = ftL ? ftL->tryField("EnemyGroup") : 5u;
        if (templates && templates->isLoaded() && friendF < templates->getFieldCount() &&
            enemyF < templates->getFieldCount()) {
            if (const int32_t row = templates->findRecordById(templateId); row >= 0) {
                const auto r = static_cast<uint32_t>(row);
                if ((templates->getUInt32(r, friendF) & mask) != 0) type = "friendly";
                else if ((templates->getUInt32(r, enemyF) & mask) != 0) type = "hostile";
                else type = "contested";
            }
        }
    }
    std::string faction;
    if (auto groups = assets ? am->loadDBCOptional("FactionGroup.dbc") : nullptr;
        groups && groups->isLoaded() && groups->getFieldCount() > 3) {
        // FactionGroup: ID, MaskID, InternalName, Name.
        for (uint32_t r = 0; r < groups->getRecordCount() && faction.empty(); ++r) {
            const uint32_t bit = groups->getUInt32(r, 1);
            if (bit < 32 && (mask & (1u << bit)) != 0) faction = groups->getString(r, 3);
        }
    }
    lua_pushstring(L, type);
    lua_pushnil(L);
    lua_pushstring(L, faction.c_str());
    return 3;
}

/// UnitFactionGroup(unit) (0x0060d0a0) → the internal and the localized name of
/// the first FactionGroup.dbc row, in file order, whose mask bit the unit's
/// faction template carries and whose name is not empty - "Alliance" and its
/// name for a Stormwind guard as much as for a human - and nil, nil without
/// one. The template is the unit's own; a player out of sight is taken from
/// the name cache's race (ChrRaces FactionID).
///
/// "player" is never asked of an object: the client answers it from the race
/// of the character it logged in with (0x006b1070) through ChrRaces, before
/// the player's object exists and whatever its faction template says later.
/// Answered from the object here, it was nil, nil for the first events of a
/// login - and PVPBattlegroundFrame's UPDATE_BATTLEFIELD_STATUS handler
/// concatenates it ("PVP-Currency-"..UnitFactionGroup("player")), so every
/// login raised "attempt to concatenate a nil value" at its line 123.
static int lua_UnitFactionGroup(lua_State* L) {
    auto* gh = getGameHandler(L);
    std::string uid(luaL_checkstring(L, 1));
    toLowerInPlace(uid);
    auto nothing = [L]() { lua_pushnil(L); lua_pushnil(L); return 2; };
    if (!gh) return nothing();
    auto* am = gh->services().assetManager;
    const bool assets = am && am->isInitialized();
    const uint64_t guid = uid == "player" ? 0 : resolveUnitGuid(gh, uid);
    uint32_t templateId = 0;
    if (auto entity = guid != 0 ? gh->getEntityManager().getEntity(guid) : nullptr; entity && entity->isUnit()) {
        templateId = entity->getField(game::fieldIndex(game::UF::UNIT_FIELD_FACTIONTEMPLATE));
    } else if (const uint8_t race = unitRaceOf(gh, uid); race != 0 && assets) {
        // ChrRaces' FactionID, the third column.
        if (auto races = am->loadDBCOptional("ChrRaces.dbc"); races && races->isLoaded() && races->getFieldCount() > 2)
            if (const int32_t r = races->findRecordById(race); r >= 0)
                templateId = races->getUInt32(static_cast<uint32_t>(r), 2);
    }
    auto templates = assets && templateId != 0 ? am->loadDBCOptional("FactionTemplate.dbc") : nullptr;
    auto groups = assets ? am->loadDBCOptional("FactionGroup.dbc") : nullptr;
    const auto* layouts = pipeline::getActiveDBCLayout();
    const auto* ftL = layouts ? layouts->getLayout("FactionTemplate") : nullptr;
    const uint32_t groupF = ftL ? ftL->tryField("FactionGroup") : 0xFFFFFFFFu;
    if (templates && templates->isLoaded() && groups && groups->isLoaded() &&
        groupF < templates->getFieldCount() && groups->getFieldCount() > 3) {
        const int32_t t = templates->findRecordById(templateId);
        if (t < 0) return nothing();
        const uint32_t mask = templates->getUInt32(static_cast<uint32_t>(t), groupF);
        // FactionGroup: ID, MaskID, InternalName, Name.
        for (uint32_t r = 0; r < groups->getRecordCount(); ++r) {
            const uint32_t bit = groups->getUInt32(r, 1);
            const std::string name = groups->getString(r, 3);
            if (bit < 32 && (mask & (1u << bit)) != 0 && !name.empty()) {
                lua_pushstring(L, groups->getString(r, 2).c_str());
                lua_pushstring(L, name.c_str());
                return 2;
            }
        }
        return nothing();
    }
    // Without the files: by race, Orc, Undead, Tauren, Troll and Blood Elf
    // the Horde.
    static const std::set<uint8_t> kHordeRaces = {2, 5, 6, 8, 10};
    const uint8_t race = unitRaceOf(gh, uid);
    if (race == 0) return nothing();
    const bool horde = kHordeRaces.count(race) > 0;
    lua_pushstring(L, horde ? "Horde" : "Alliance");
    lua_pushstring(L, horde ? "Horde" : "Alliance");
    return 2;
}

// RunScript(body) → compiles and runs Lua, the way /script does (0x00510b30)
//
// Under the taint every /run carries (PTR_DAT_00ac804c), whoever calls it, so
// what it does is refused as MACRO_ACTION_FORBIDDEN rather than run as the
// interface's own code. A compile failure is reported the same way a runtime
// one is, through the error handler (0x00819210), because to whoever typed it
// they are the same mistake.
static int lua_RunScript(lua_State* L) {
    if (!lua_isstring(L, 1)) return 0;
    const char* body = lua_tostring(L, 1);
    if (!body || !*body) return 0;
    if (!mcp::gate::luaAllowed()) return 0;
    taint::execute(L, body, body, taint::macro());
    return 0;
}

// IsMouseButtonDown(button) → whether it is held right now
//
// Named as WoW names them - "LeftButton", "RightButton", "MiddleButton" - and
// answers for any button when asked for none, which is what a bare call means.
static int lua_IsMouseButtonDown(lua_State* L) {
    // 0x005148b0: a button number (1 left, 2 right, 3 middle, 4 and up the
    // extra buttons, 0x005eec20), a button's name (LeftButton, RightButton,
    // MiddleButton, Button4...), or with neither any button at all. Wowee
    // sees the five buttons the platform reports.
    static constexpr ImGuiMouseButton kByNumber[5] = {
        ImGuiMouseButton_Left, ImGuiMouseButton_Right, ImGuiMouseButton_Middle, 3, 4};
    int button = -1;
    bool any = false;
    if (lua_isnumber(L, 1)) {
        const int n = static_cast<int>(lua_tonumber(L, 1));
        if (n >= 1 && n <= 5) button = kByNumber[n - 1];
    } else if (lua_isstring(L, 1)) {
        const char* name = lua_tostring(L, 1);
        for (int i = 0; i < 5; ++i)
            if (sameTypeName(name, kMouseButtonNames[i])) button = kByNumber[i];
    } else {
        any = true;
    }
    bool down = false;
    if (any) {
        for (int i = 0; i < 5 && !down; ++i) down = ImGui::IsMouseDown(i);
    } else if (button >= 0) {
        down = ImGui::IsMouseDown(button);
    }
    luaPushOneOrNil(L, down ? 1 : 0);
    return 1;
}

// Screenshot() → saves one where the client's own binding puts it
static int lua_Screenshot(lua_State* L) {
    auto* svc = getLuaServices(L);
    if (svc && svc->takeScreenshot) svc->takeScreenshot();
    return 0;
}

// ToggleAutoRun(), TurnLeftStart() / TurnLeftStop(), TurnRightStart() /
// TurnRightStop() - the movement bindings, acting as their keys do.
static int lua_ToggleAutoRun(lua_State* L) {
    if (!taint::allowed(L, 0)) return 0;   // 0x005fc190
    auto* svc = getLuaServices(L);
    if (svc && svc->toggleAutoRun) svc->toggleAutoRun();
    return 0;
}
// ToggleRun() - the walk/run binding (0x005faae0): flips the mover's walk mode.
//
// It first asks 0x005191c0(0), the protected-function check that ~50 client
// functions share (see taint::allowed): kind 0, like every movement binding,
// is refused outright to insecure code and uses up the hardware event.
static int lua_ToggleRun(lua_State* L) {
    if (!taint::allowed(L, 0)) return 0;
    if (auto* gh = getGameHandler(L)) gh->toggleRun();
    return 0;
}
// CameraZoomIn(yards) / CameraZoomOut(yards) - the camera's distance from the
// player, as the zoom bindings move it.
template <int Sign>
static int lua_CameraZoom(lua_State* L) {
    auto* svc = getLuaServices(L);
    const float yards = static_cast<float>(luaL_optnumber(L, 1, 1.0));
    if (svc && svc->cameraZoom) svc->cameraZoom(Sign * yards);
    return 0;
}
// ---- The camera's saved views ----
//
// Eight views on the camera (+0xb8), read from their cvars when it is made
// (0x005fd910) and kept: SaveView writes both, ResetView only the view. The
// bindings reach the five third-person ones, 1-5; which one is current is
// cameraView (+0xb4).
struct CameraViews {
    bool loaded = false;
    std::array<rendering::CameraController::ViewPose, 8> views{};
    int current = 2;
};

static float storedCVarFloat(const std::string& name, const char* fallback) {
    return static_cast<float>(std::atof(storedCVarValue(name, fallback).c_str()));
}

static CameraViews& cameraViews() {
    static CameraViews views;
    if (!views.loaded) {
        views.loaded = true;
        for (int i = 0; i < 8; ++i) {
            views.views[static_cast<size_t>(i)] = {
                .distance = storedCVarFloat(cameraViewCVar(i, 0), kCameraViewDefault[i][0]),
                .pitch = storedCVarFloat(cameraViewCVar(i, 1), kCameraViewDefault[i][1]),
                .yaw = storedCVarFloat(cameraViewCVar(i, 2), kCameraViewDefault[i][2])};
        }
        views.current = static_cast<int>(storedCVarFloat("cameraView", "2"));
    }
    return views;
}

static rendering::CameraController* luaCamera(lua_State* L) {
    auto* svc = getLuaServices(L);
    return svc && svc->getCameraController ? svc->getCameraController() : nullptr;
}

/// Whether the follow smoothing runs on the view the camera is on (0x005fff40):
/// with cameraCustomViewSmoothing, or while the view is still its default -
/// distance, pitch and yaw each within a thousandth of it (0x005ff8e0).
static void refreshViewSmoothing(rendering::CameraController& cc) {
    const auto& views = cameraViews();
    bool allowed = storedCVarFloat("cameraCustomViewSmoothing", "0") != 0.0f;
    const int i = views.current;
    if (!allowed && i >= 0 && i < 8) {
        const auto& v = views.views[static_cast<size_t>(i)];
        const float parts[3] = {v.distance, v.pitch, v.yaw};
        allowed = true;
        for (int k = 0; k < 3; ++k) {
            const float def = static_cast<float>(std::atof(kCameraViewDefault[i][k]));
            // Pitch and yaw are kept in radians by the client, distance in yards.
            const float scale = k == 0 ? 1.0f : 0.017453292f;
            if (std::fabs((parts[k] - def) * scale) >= 0.001f) allowed = false;
        }
    }
    cc.setViewAllowsFollowSmoothing(allowed);
}

/// 0x00603330 from the bindings: view `index` taken by cameraViewBlendStyle -
/// 1 eased, 2 at once, anything else not at all - the current one again at
/// once while the player has not moved it since. A new one is kept in
/// cameraView.
static void setCameraView(rendering::CameraController& cc, int index) {
    auto& views = cameraViews();
    int style = static_cast<int>(storedCVarFloat("cameraViewBlendStyle", "1"));
    if (views.current == index && !cc.viewMovedByPlayer() && style != 0) style = 2;
    if (views.current != index) {
        views.current = index;
        setStoredCVar("cameraView", std::to_string(index));
    }
    const auto& to = views.views[static_cast<size_t>(index)];
    refreshViewSmoothing(cc);
    if (style == 2) {
        cc.goToViewPose(to, 0.0f);
        return;
    }
    if (style != 1) return;
    // Each part that moves takes its distance over its smoothing speed
    // (cameraDistanceSmoothSpeed yards, cameraPitchSmoothSpeed and
    // cameraYawSmoothSpeed degrees a second: 0x00600e00, 0x00601190,
    // 0x00601410); all take the longest, held to cameraSmoothTimeMin and
    // cameraSmoothTimeMax. Measured from where the camera is now: 0x00603330
    // first resets each part's end to its present value, so a view set part
    // way through another blend is timed from the middle of it.
    const auto from = cc.presentViewPose();
    const float dDistance = std::fabs(to.distance - from.distance);
    const float dPitch = std::fabs(to.pitch - from.pitch);
    const float dYaw = std::fabs(std::remainder(to.yaw - from.yaw, 360.0f));
    constexpr float kRadian = 57.29578f;
    float seconds = 0.0f;
    if (dDistance >= 0.001f)
        seconds = std::max(seconds, dDistance / storedCVarFloat("cameraDistanceSmoothSpeed", "8.33"));
    if (dPitch / kRadian >= 0.001f)
        seconds = std::max(seconds, dPitch / storedCVarFloat("cameraPitchSmoothSpeed", "45"));
    if (dYaw / kRadian >= 0.001f)
        seconds = std::max(seconds, dYaw / storedCVarFloat("cameraYawSmoothSpeed", "180"));
    seconds = std::max(seconds, storedCVarFloat("cameraSmoothTimeMin", "0.1"));
    seconds = std::min(seconds, storedCVarFloat("cameraSmoothTimeMax", "2.0"));
    cc.goToViewPose(to, seconds);
}

/// The view number the bindings pass, 1-5, or a usage error.
static int cameraViewArg(lua_State* L, const char* usage) {
    if (!lua_isnumber(L, 1)) luaL_error(L, "%s", usage);  // does not return
    return static_cast<int>(lua_tonumber(L, 1));
}

// SetView(index) (0x006039b0).
static int lua_SetView(lua_State* L) {
    const int index = cameraViewArg(L, "Usage: SetView(viewModeIndex)");
    auto* cc = luaCamera(L);
    if (cc && index >= 1 && index <= 5) setCameraView(*cc, index);
    return 0;
}

// SaveView(index) (0x005ff260 -> 0x005fe440): where the camera is going kept
// as that view, and in its cvars.
static int lua_SaveView(lua_State* L) {
    const int index = cameraViewArg(L, "Usage: SaveView(viewModeIndex)");
    auto* cc = luaCamera(L);
    if (!cc || index < 1 || index > 5) return 0;
    const auto pose = cc->currentViewPose();
    cameraViews().views[static_cast<size_t>(index)] = pose;
    const float parts[3] = {pose.distance, pose.pitch, pose.yaw};
    for (int part = 0; part < 3; ++part) {
        char text[40];
        std::snprintf(text, sizeof(text), "%f", static_cast<double>(parts[part]));
        setStoredCVar(cameraViewCVar(index, part), text);
    }
    refreshViewSmoothing(*cc);
    return 0;
}

// ResetView(index) (0x00604c80 -> 0x006048a0): that view back to its default
// - the view only, the cvars keep what was saved - and taken again if it is
// the one the camera is on.
static int lua_ResetView(lua_State* L) {
    const int index = cameraViewArg(L, "Usage: ResetView(viewModeIndex)");
    auto* cc = luaCamera(L);
    if (!cc || index < 1 || index > 5) return 0;
    auto& views = cameraViews();
    views.views[static_cast<size_t>(index)] = {
        .distance = static_cast<float>(std::atof(kCameraViewDefault[index][0])),
        .pitch = static_cast<float>(std::atof(kCameraViewDefault[index][1])),
        .yaw = static_cast<float>(std::atof(kCameraViewDefault[index][2]))};
    if (views.current == index) setCameraView(*cc, index);
    refreshViewSmoothing(*cc);
    return 0;
}

// NextView() / PrevView() (0x00604ce0, 0x00604d10): the next view up to 5,
// the one before down to 1.
template <int Step>
static int lua_StepView(lua_State* L) {
    auto* cc = luaCamera(L);
    if (!cc) return 0;
    const int current = cameraViews().current;
    if (Step > 0 ? current < 5 : current > 1) setCameraView(*cc, current + Step);
    return 0;
}

/// A CVar's value as a number, through GetCVar as the interface reads it.
static double cvarNumber(lua_State* L, const char* name) {
    lua_getglobal(L, "GetCVar");
    lua_pushstring(L, name);
    lua_call(L, 1, 1);
    const double v = lua_isnumber(L, -1) ? lua_tonumber(L, -1) : 0.0;
    lua_pop(L, 1);
    return v;
}
static void setCVarText(lua_State* L, const char* name, const std::string& value) {
    lua_getglobal(L, "SetCVar");
    lua_pushstring(L, name);
    lua_pushstring(L, value.c_str());
    lua_call(L, 2, 0);
}

// The graphics settings' own calls (0x00510200 ff.): GetFarclip and
// GetTexLodBias read farclip and texLodBias, GetBaseMip one less than
// baseMip; the setters write them back - farclip and texLodBias as "%f",
// baseMip as the whole number given. Water detail is no setting: Get 0,
// Set only checks its argument (0x00608560, 0x005101d0).
static int lua_GetFarclip(lua_State* L) {
    lua_pushnumber(L, cvarNumber(L, "farclip"));
    return 1;
}
static int lua_SetFarclip(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetFarclip(value)");
    char text[32];
    std::snprintf(text, sizeof(text), "%f", lua_tonumber(L, 1));
    setCVarText(L, "farclip", text);
    return 0;
}
static int lua_GetTexLodBias(lua_State* L) {
    lua_pushnumber(L, cvarNumber(L, "texLodBias"));
    return 1;
}
static int lua_SetTexLodBias(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetTexLodBias(value)");
    char text[32];
    std::snprintf(text, sizeof(text), "%f", lua_tonumber(L, 1));
    setCVarText(L, "texLodBias", text);
    return 0;
}
static int lua_GetBaseMip(lua_State* L) {
    lua_pushnumber(L, 1.0 - static_cast<double>(static_cast<float>(cvarNumber(L, "baseMip"))));
    return 1;
}
static int lua_SetBaseMip(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetBaseMip(value)");
    setCVarText(L, "baseMip", std::to_string(static_cast<int>(lua_tonumber(L, 1))));
    return 0;
}
static int lua_GetWaterDetail(lua_State* L) {
    lua_pushnumber(L, 0);
    return 1;
}
static int lua_SetWaterDetail(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetWaterDetail(value)");
    return 0;
}

// MoveView{In,Out,Left,Right,Up,Down}Start([speed]) and Stop (0x005ff080
// ff., 0x005ff000): the camera's view moves that way at speed (1 by default)
// times cameraDistanceMoveSpeed (yards, 8.33) for in and out,
// cameraYawMoveSpeed (degrees, 180) for left and right, and
// cameraPitchMoveSpeed (90) for up and down, until stopped.
template <int Direction>
static int lua_MoveViewStart(lua_State* L) {
    const float speed = lua_isnumber(L, 1) ? static_cast<float>(lua_tonumber(L, 1)) : 1.0f;
    static constexpr const char* kRates[3][2] = {
        {"cameraDistanceMoveSpeed", "8.33"}, {"cameraYawMoveSpeed", "180"}, {"cameraPitchMoveSpeed", "90"}};
    const auto& r = kRates[Direction / 2];
    if (auto* cc = luaCamera(L)) cc->startViewMove(Direction, speed, storedCVarFloat(r[0], r[1]));
    return 0;
}
template <int Direction>
static int lua_MoveViewStop(lua_State* L) {
    if (auto* cc = luaCamera(L)) cc->stopViewMove(Direction);
    return 0;
}

// WoweeSetCamera(distance, pitch, yaw): the camera as /gps reports it (its
// "Camera:" line, ui::client_gps), at once - for scripts that put a report's
// view back. Not the client's.
static int lua_WoweeSetCamera(lua_State* L) {
    const float distance = static_cast<float>(luaL_checknumber(L, 1));
    const float pitch = static_cast<float>(luaL_checknumber(L, 2));
    const float yaw = static_cast<float>(luaL_checknumber(L, 3));
    if (auto* cc = luaCamera(L)) cc->goToViewPose({distance, pitch, yaw}, 0.0f);
    return 0;
}

// FlipCameraYaw(degrees) (0x005ff2c0).
static int lua_FlipCameraYaw(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: FlipCameraYaw(degrees)");
    if (auto* cc = luaCamera(L)) cc->flipYaw(static_cast<float>(lua_tonumber(L, 1)));
    return 0;
}

// JumpOrAscendStart() (0x005fbf80): holds ascend (0x2000) until AscendStop,
// and jumps.
static int lua_JumpOrAscendStart(lua_State* L) {
    if (!taint::allowed(L, 0)) return 0;   // after the player is found
    auto* svc = getLuaServices(L);
    if (svc && svc->setBindingControl)
        svc->setBindingControl(rendering::CameraController::kControlAscend, true);
    if (svc && svc->pressJump) svc->pressJump();
    return 0;
}
// The held movement bindings (0x005fc0a0-0x005fc560): each Start sets its
// input-control bit and each Stop clears it - MoveForward 0x10, MoveBackward
// 0x20, StrafeLeft 0x40, StrafeRight 0x80; AscendStop 0x2000, DescendStop
// 0x4000.
//
// Every one asks 0x005191c0(0) first, and does nothing for insecure code -
// all but the mouselook pair (0x005fcc10, 0x005fc890), which ask nothing.
template <uint32_t Bit, bool Held, bool Asks = true>
static int lua_BindingControl(lua_State* L) {
    if (Asks && !taint::allowed(L, 0)) return 0;
    auto* svc = getLuaServices(L);
    if (svc && svc->setBindingControl) svc->setBindingControl(Bit, Held);
    return 0;
}
// SitStandOrDescendStart() (0x0051b1d0): holds descend (0x005fc0f0), and out
// of flight sits or stands, as a press of X.
static int lua_SitStandOrDescendStart(lua_State* L) {
    lua_BindingControl<rendering::CameraController::kControlDescend, true>(L);
    if (auto* cc = luaCamera(L)) cc->pressBindingSitStand();
    return 0;
}
// MouselookStart() (0x005fcc10) / MouselookStop() (0x005fc890) hold and
// release the right button's control, 0x1. MoveAndSteerStart() (0x005fc780)
// holds both buttons' controls, 0x2 and 0x1, which is a run forward steered by
// the mouse; MoveAndSteerStop() (0x005fc830) lets go of both. PitchUp/Down
// Start/Stop hold 0x400 / 0x800 (0x005fc8e0, 0x005fc920, 0x005fc570,
// 0x005fc5c0).
using CC = rendering::CameraController;
constexpr uint32_t kMoveAndSteer = CC::kControlLeftMouse | CC::kControlMouselook;
// IsMouselooking() (0x005f9dd0): 1 while 0x2000001 is held, else nil.
static int lua_IsMouselooking(lua_State* L) {
    auto* cc = luaCamera(L);
    if (cc && cc->isMouselooking()) lua_pushnumber(L, 1.0);
    else lua_pushnil(L);
    return 1;
}
template <int Direction, bool Held>
static int lua_BindingTurn(lua_State* L) {
    if (!taint::allowed(L, 0)) return 0;   // 0x005fc320-0x005fc3f0, kind 0
    auto* svc = getLuaServices(L);
    if (svc && svc->setBindingTurn) svc->setBindingTurn(Direction, Held);
    return 0;
}

// HasLFGRestrictions() → whether the group the player is in is *restricted*
//
// Not "am I in a finder group", which is what this answered until the roster's
// own restriction bit was read. The client has two getters side by side and the
// FrameXML uses both: 0x0052c310 answers from 0xbd19a4, the finder dungeon the
// roster carried, and that is IsPartyLFG (below, and used by `minimap.lua:242`
// and `uiparent.lua:3585, :3587`); 0x0052c350 pushes the boolean of 0xbd19a8,
// which is this one. The second byte is written only by the roster handler -
// 0x006d8870:6994 hands it the type byte's bit 2 - and zeroed whenever the party
// is emptied (0x0052d6e0:10375), so it says what the *server* says this group may
// not do, which is not the same as being a finder group at all: a normal group the
// server restricts answers here and not at IsPartyLFG.
//
// Answering it from the finder state cost half of uiparent/unitpopup. That pair
// gates the leave-disband and convert-to-raid buttons, the whisper-guild and
// unit-dissmiss lines and the raid-convert line on this one name
// (`uiparent.lua:3562`, `unitpopup.lua:599, :603, :631, :635, :663, :1060,
// :1068, :1096`, `raidframe.lua:70`, `partymemberframe.lua:190`,
// `playerframe.lua:64`, `targetframe.lua:118`, `chatframe.lua:2880`), and every
// one of them saw "restricted" for a plain finder party and hid what it gates.
static int lua_HasLFGRestrictions(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushboolean(L, gh && gh->getPartyData().lfgRestricted ? 1 : 0);
    return 1;
}

// GetLFGProposal() → proposalExists, typeID, id, name, texture, role,
//                    hasResponded, totalEncounters, completedEncounters,
//                    numMembers, isLeader, isHoliday
//
// Twelve values while a proposal is held (0x00554170, `return 0xc`), and none
// at all without one (`if (DAT_00bea980 == 0) return 0;`) - not twelve nils,
// which `select('#', GetLFGProposal())` tells apart (T408).  lfdframe's
// select(8, ...) / select(12, ...) of an empty return are empty, not errors.
//
// The tenth is WoWee's own: the client pushes the constant 5.0 (0x00554170:3510)
// and lets GetLFGProposalMember answer nil for the empty seats of a five-seat
// offer.  The real count is the same answer for a full party and a shorter loop
// for anything else.
static int lua_GetLFGProposal(lua_State* L) {
    auto* gh = getGameHandler(L);
    // A proposal refused here is gone at once (0x00554450 zeroes 0x00bea980),
    // which clears the id while the queue state waits for the realm.
    const bool pending = gh && gh->getLfgState() == game::LfgState::Proposal
                         && gh->getLfgProposalId() != 0;
    if (!pending) return 0;

    // Nils here are not survivable, which only showed once the dialog could
    // actually open. LFDDungeonReadyPopup_Update builds a path with
    // "UI-LFG-BACKGROUND-"..texture, and concatenating nil raises; numMembers
    // goes into `for i = numMembers+1, ...`, where nil is arithmetic on
    // nothing; completedEncounters is compared with > 0. The dialog was
    // unreachable before, so none of it had ever run.
    const uint32_t dungeonId = gh->getLfgDungeonId();
    const game::LfgDungeon* dungeon = nullptr;
    for (const auto& d : gh->getLfgDungeons()) {
        if (d.id == dungeonId) { dungeon = &d; break; }
    }

    // The role the player has in the offered party, which is what the dialog
    // names and icons: the client scans the proposal's own member rows for the
    // one flagged self and reads that row's mask (0x00554170:3470-3484).  Not
    // the local role selection, which is what this read until now - the two
    // differ for a pre-made party, whose members are offered the role each of
    // them walks in with rather than what each had ticked in the queue.  The
    // selection stays as the fallback for a proposal that carries no self row,
    // which is the case the client's scan leaves a leftover in.
    const auto& members = gh->getLfgProposalMembers();
    const auto self = std::find_if(members.begin(), members.end(),
                                   [](const game::LfgProposalMember& m) { return m.isSelf; });
    const uint32_t roles = self != members.end() ? self->role
                                                 : gh->getLfgOfferedRoles();
    // The same mask's bit 0 is the group leader, which is why the client tests
    // 2/4/8 for the three role names and 1 on its own for its eleventh value
    // (0x00554170:3480, :3511).  lfdframe.lua:541 draws the leader mark with it.
    const bool isLeader = (roles & 0x01) != 0;
    // 'UNKNOWN' for a mask without any of the three role bits (0x00554170:3477).
    const char* role = (roles & 0x02) ? "TANK"
                     : (roles & 0x04) ? "HEALER"
                     : (roles & 0x08) ? "DAMAGER"
                                      : "UNKNOWN";
    // hasResponded is the player's own row's answered flag (0x00554170:3473,
    // 0x00bea9a4 of the row flagged self): after AcceptProposal the dialog
    // turns to the status view of who has answered.
    const bool hasResponded = self != members.end() && self->answered;

    lua_pushboolean(L, 1);                                       // 1: proposalExists
    lua_pushnumber(L, dungeon ? dungeon->typeId : 1);            // 2: typeID
    // The dungeon, not the proposal: LFDDungeonReadyPopup keeps this as
    // dungeonID and looks the dungeon up by it.
    lua_pushnumber(L, dungeonId);                                // 3: id
    lua_pushstring(L, dungeon ? dungeon->name.c_str()
                              : gh->getCurrentLfgDungeonName().c_str());  // 4: name
    // TextureFilename from LFGDungeons.dbc, which is exactly the suffix that
    // path is built from.
    lua_pushstring(L, dungeon ? dungeon->texture.c_str() : "");  // 5: texture
    lua_pushstring(L, role);                                     // 6: role
    lua_pushboolean(L, hasResponded ? 1 : 0);                    // 7: hasResponded
    // Bosses there are and bosses done. The client derives both rather than
    // reading them: it walks DungeonEncounter.dbc for the offered dungeon's map
    // and difficulty and counts the rows against the mask the proposal carries
    // (0x00554170:3483-3500, the same walk countLfgEncounters makes for the raid
    // browser). Two kinds of row skip that walk - a "Random" row answers nought
    // bosses, and one with flag bit 2 set, which is the four holiday rows and
    // nothing else, answers exactly one - and both spell "done" as "the mask is
    // not empty", so a holiday offer reads as cleared or not rather than partly
    // cleared. Nothing is answered for either number without an LFGDungeons row
    // to walk from, which is what the client's own early return leaves the pair
    // as: nought, since the values are pushed as numbers and not nils.
    //
    // These two are what the ready dialog draws its "Bosses Killed: %d of %d"
    // line from (lfdframe.lua:478,534) and what bounds the boss list its tooltip
    // builds, so while they were both nought the tooltip was skipped by its own
    // `if ( numBosses == 0 … )` and GetLFGProposalEncounter never ran.
    uint32_t totalEncounters = 0, doneEncounters = 0;
    const uint32_t doneMask = gh->getLfgProposalEncountersDone();
    if (dungeon) {
        if (dungeon->typeId == static_cast<uint32_t>(game::LfgTypeId::Random)) {
            doneEncounters = doneMask != 0 ? 1u : 0u;
        } else if ((dungeon->flags & 0x04) != 0) {
            totalEncounters = 1;
            doneEncounters  = doneMask != 0 ? 1u : 0u;
        } else {
            const auto counts = game::countLfgEncounters(gh->getDungeonEncounters(),
                                                         dungeon->mapId, dungeon->difficulty,
                                                         doneMask);
            totalEncounters = counts.total;
            doneEncounters  = counts.complete;
        }
    }
    lua_pushnumber(L, totalEncounters);                          // 8: totalEncounters
    lua_pushnumber(L, doneEncounters);                           // 9: completedEncounters
    // The real count now that the roster is parsed - each row is a role icon
    // and a tick, both of which GetLFGProposalMember can answer.
    lua_pushnumber(L, static_cast<double>(gh->getLfgProposalMembers().size()));  // 10

    lua_pushboolean(L, isLeader ? 1 : 0);                        // 11: isLeader
    // Whether this is one of the four seasonal bosses. The client answers it off
    // flag bit 2 of the dungeon's own row (0x00554170:3505); lfdframe.lua reads
    // it as the twelfth value and drops the boss tooltip for those offers,
    // whose single "boss" is not a boss at all.
    lua_pushboolean(L, dungeon && (dungeon->flags & 0x04) != 0);  // 12: isHoliday
    return 12;
}

// GetLFGInfoServer() → inParty, joined, queued, noPartialClear, achievements,
//                      lfgComment, slotCount, and three bytes
//
// 0x00552f30 reads the server's record for the player's side - the party's
// in a group (0x00acdac0), the player's otherwise (0x00acd9a0): +0 joined,
// +2 queued, +4, +5, the comment (+0x1c), the dungeon count (+0x18) and the
// bytes +6..+8. WoWee answered its own queue state for both flags, an empty
// comment, one slot and three zeros.
static int lua_GetLFGInfoServer(lua_State* L) {
    auto* gh = getGameHandler(L);
    const bool inParty = gh && gh->isInGroup();
    static const game::LfgUpdateBody kNone;
    const game::LfgUpdateBody* rec = gh ? gh->getLfgServerRecord() : nullptr;
    if (!rec) rec = &kNone;
    lua_pushboolean(L, inParty ? 1 : 0);                                 // 1: inParty
    lua_pushboolean(L, rec->extraInfo ? 1 : 0);                          // 2: joined
    lua_pushboolean(L, rec->queued ? 1 : 0);                             // 3: queued
    lua_pushboolean(L, rec->unk1 ? 1 : 0);                               // 4: noPartialClear
    lua_pushboolean(L, rec->unk2 ? 1 : 0);                               // 5: achievements
    lua_pushstring(L, rec->comment.c_str());                             // 6: lfgComment
    lua_pushnumber(L, static_cast<double>(rec->dungeons.size()));        // 7: slotCount
    for (uint8_t b : rec->partyBytes) lua_pushnumber(L, b);              // 8-10
    return 10;
}

// GetLFGRoleUpdate() → roleCheckInProgress, slots, members
//
// The last two were nil, and nil is not a harmless blank here.
// LFDRoleCheckPopupDescription_OnEnter opens with `if ( slots <= 1 )`, which
// compares nil to a number and raises - hovering the role-check popup took the
// file down with it. LFDRoleCheckPopup_Update branches on `slots == 1` too, so
// every check also described itself as being for multiple dungeons.
//
// Both come off SMSG_LFG_ROLE_CHECK_UPDATE, which carries the dungeon list and
// the group size behind the count the handler used to stop at.
static int lua_GetLFGRoleUpdate(lua_State* L) {
    auto* gh = getGameHandler(L);
    // 0x00554610: a boolean, false when no check runs (was nil).
    const bool checking = gh && gh->getLfgState() == game::LfgState::RoleCheck;
    lua_pushboolean(L, checking ? 1 : 0);
    lua_pushnumber(L, gh ? static_cast<double>(gh->getLfgRoleCheckDungeons().size()) : 0.0);
    lua_pushnumber(L, gh ? gh->getLfgRoleCheckMembers() : 0);
    return 3;
}

// GetAllowLowLevelRaid() (0x0051d5a0): PLAYER_FLAGS 0x10000.
static int lua_GetAllowLowLevelRaid(lua_State* L) { return pushPlayerFlagBit(L, 0x10000); }

// GetTaxiBenchmarkMode() (0x0051d100): PLAYER_FLAGS 0x20000.
static int lua_GetTaxiBenchmarkMode(lua_State* L) { return pushPlayerFlagBit(L, 0x20000); }

/// A request of one opcode and one byte, the way the client's setters build
/// them.
static void sendByteRequest(game::GameHandler* gh, game::Opcode op, uint8_t value) {
    if (!gh || game::wireOpcode(op) == 0xFFFF) return;
    network::Packet packet(game::wireOpcode(op));
    packet.writeUInt8(value);
    gh->sendInterfaceRequest(packet);
}

// SetAllowLowLevelRaid([on]) (0x0051d600): with a player, the switch twice -
// CMSG_SET_ALLOW_LOW_LEVEL_RAID1 and _RAID2, a byte each.
static int lua_SetAllowLowLevelRaid(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!playerFlagsOf(gh)) return 0;
    const uint8_t on = luaClientSwitchArg(L, 1, true) ? 1 : 0;
    sendByteRequest(gh, game::Opcode::CMSG_SET_ALLOW_LOW_LEVEL_RAID1, on);
    sendByteRequest(gh, game::Opcode::CMSG_SET_ALLOW_LOW_LEVEL_RAID2, on);
    return 0;
}

// OpeningCinematic() (0x005166f0): CMSG_OPENING_CINEMATIC, which asks the
// server for the race's opening cinematic.
static int lua_OpeningCinematic(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh || game::wireOpcode(game::Opcode::CMSG_OPENING_CINEMATIC) == 0xFFFF) {
        LOG_WARNING("OpeningCinematic: no CMSG_OPENING_CINEMATIC to send");
        return 0;
    }
    network::Packet packet(game::wireOpcode(game::Opcode::CMSG_OPENING_CINEMATIC));
    gh->sendInterfaceRequest(packet);
    return 0;
}

// OpenTrainer() (0x00595040 -> 0x006d1f20): with a player, CMSG_TRAINER_LIST
// for the player's own guid - the trainer window asked of oneself, which a
// server answers only for a character it lets train itself.
static int lua_OpenTrainer(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!playerFlagsOf(gh) || game::wireOpcode(game::Opcode::CMSG_TRAINER_LIST) == 0xFFFF) {
        LOG_WARNING("OpenTrainer: no player to ask for, or no CMSG_TRAINER_LIST");
        return 0;
    }
    // 0x006d1f20: the trainer asked is the one whose list will be shown.
    if (auto* inv = gh->getInventoryHandler()) inv->askTrainer(gh->getPlayerGuid());
    network::Packet packet(game::wireOpcode(game::Opcode::CMSG_TRAINER_LIST));
    packet.writeUInt64(gh->getPlayerGuid());
    gh->sendInterfaceRequest(packet);
    return 0;
}

/// A DBC this API reads, loaded, or null.
static std::shared_ptr<pipeline::DBCFile> loadedDBC(game::GameHandler* gh, const char* name) {
    auto* am = gh ? gh->services().assetManager : nullptr;
    if (!am || !am->isInitialized()) return nullptr;
    auto file = am->loadDBCOptional(name);
    return file && file->isLoaded() ? file : nullptr;
}

/// A localized string column, from whichever locale slot the client's file
/// fills (sixteen of them, then the flags).
static std::string localizedDBCString(const pipeline::DBCFile& dbc, uint32_t row, uint32_t first) {
    const uint32_t fields = dbc.getFieldCount();
    for (uint32_t i = 0; i < 16 && first + i < fields; ++i) {
        std::string text = dbc.getString(row, first + i);
        if (!text.empty()) return text;
    }
    return {};
}

// CanMapChangeDifficulty([mapID]) (0x00517d70): 1 when Map.dbc flags the map,
// the current one unless another is named, 0x100; nil otherwise.
static int lua_CanMapChangeDifficulty(lua_State* L) {
    auto* gh = getGameHandler(L);
    const uint32_t mapId = lua_isnumber(L, 1) ? static_cast<uint32_t>(luaToClientInt(L, 1))
                                              : (gh ? gh->getCurrentMapId() : 0);
    auto maps = loadedDBC(gh, "Map.dbc");
    const int32_t row = maps && maps->getFieldCount() > 3 ? maps->findRecordById(mapId) : -1;
    constexpr uint32_t kMapFlagCanChangeDifficulty = 0x100;
    if (row >= 0 && (maps->getUInt32(static_cast<uint32_t>(row), 3) & kMapFlagCanChangeDifficulty))
        lua_pushnumber(L, 1);
    else
        lua_pushnil(L);
    return 1;
}

// GetGMTicketCategories() → id1, name1, id2, name2, ... (0x00516aa0): every
// row of GMTicketCategory.dbc.
static int lua_GetGMTicketCategories(lua_State* L) {
    auto categories = loadedDBC(getGameHandler(L), "GMTicketCategory.dbc");
    if (!categories || categories->getFieldCount() < 2) return 0;
    const uint32_t n = categories->getRecordCount();
    if (!lua_checkstack(L, static_cast<int>(n) * 2 + 1)) return 0;
    for (uint32_t r = 0; r < n; ++r) {
        lua_pushnumber(L, categories->getUInt32(r, 0));
        lua_pushstring(L, localizedDBCString(*categories, r, 1).c_str());
    }
    return static_cast<int>(n) * 2;
}

/// An Achievement.dbc row's flags and points (fields 41 and 39), for an
/// achievement that is not hidden (flag 2); none otherwise.
static std::optional<uint32_t> shownAchievementPoints(lua_State* L, uint32_t id) {
    auto achievements = loadedDBC(getGameHandler(L), "Achievement.dbc");
    if (!achievements || achievements->getFieldCount() <= 41) return std::nullopt;
    const int32_t row = achievements->findRecordById(id);
    if (row < 0) return std::nullopt;
    constexpr uint32_t kAchievementFlagHidden = 0x2;
    if (achievements->getUInt32(static_cast<uint32_t>(row), 41) & kAchievementFlagHidden) return std::nullopt;
    return achievements->getUInt32(static_cast<uint32_t>(row), 39);
}

// GetAchievementNumRewards(achievementID) (0x005b1970): 1 for one that is
// shown, nil for a hidden one or none.
static int lua_GetAchievementNumRewards(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetAchievementNumRewards(achievementID)");
    if (shownAchievementPoints(L, static_cast<uint32_t>(luaToClientInt(L, 1)))) lua_pushnumber(L, 1);
    else lua_pushnil(L);
    return 1;
}

// GetAchievementReward(achievementID, index) (0x005b1a00): its points, which
// are its one reward; nil for a hidden one or none.
static int lua_GetAchievementReward(lua_State* L) {
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2)) {
        // The client's own words, the other function's name and all (0x00a17638).
        return luaL_error(L, "Usage: GetAchievementNumRewards(achievementID, rewardIndex)");
    }
    if (const auto points = shownAchievementPoints(L, static_cast<uint32_t>(luaToClientInt(L, 1))))
        lua_pushnumber(L, *points);
    else
        lua_pushnil(L);
    return 1;
}

// GetNumPetitionItems() (0x005a1f70): how many charters the petition vendor
// offers, of the ten the client keeps.
static int lua_GetNumPetitionItems(lua_State* L) {
    auto* gh = getGameHandler(L);
    int count = 0;
    uint32_t itemId = 0, displayId = 0, cost = 0;
    while (gh && count < 10 && gh->getPetitionCharter(count, itemId, displayId, cost)) ++count;
    lua_pushnumber(L, count);
    return 1;
}

// GetLFGRoleUpdateMember(index) → chosen, level, name, className, leader,
// tank, healer, damage (0x00554750): a member of the role check, the four
// roles nil until they have chosen; the name and class nil and "" for one the
// name cache does not know yet.
static int lua_GetLFGRoleUpdateMember(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetLFGRoleUpdateMember(index)");
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(std::llround(lua_tonumber(L, 1)));
    if (!gh) return 0;
    const auto& members = gh->getLfgRoleCheckMemberList();
    if (index < 1 || index > static_cast<int>(members.size())) return 0;
    const auto& m = members[static_cast<size_t>(index) - 1];
    lua_pushboolean(L, m.chosen ? 1 : 0);
    lua_pushnumber(L, m.level);
    const std::string& name = gh->lookupName(m.guid);
    if (name.empty()) {
        lua_pushnil(L);
        lua_pushnil(L);
    } else {
        lua_pushstring(L, name.c_str());
        const uint8_t classId = gh->lookupPlayerClass(m.guid);
        lua_pushstring(L, luaClassToken(classId) ? localizedClassName(gh, classId, 2).c_str() : "");
    }
    if (m.chosen) {
        for (uint32_t bit : {1u, 2u, 4u, 8u}) lua_pushboolean(L, (m.roles & bit) ? 1 : 0);
    } else {
        for (int i = 0; i < 4; ++i) lua_pushnil(L);
    }
    return 8;
}

static int lua_IsListedInLFR(lua_State* L) {
    // 0x005586d0: the server's LFG record (the party's in a group, else the
    // player's - 0x00acdac0 / 0x00acd9a0, which SMSG_LFG_UPDATE_PARTY /
    // _PLAYER fill) through 0x00557260: its first byte set and one of its
    // dungeons an LFGDungeons row of type 2, a raid. Not the raid browser's
    // search list (0x00beaa14), which only says which list is browsed.
    auto* gh = getGameHandler(L);
    const game::LfgUpdateBody* rec = gh ? gh->getLfgServerRecord() : nullptr;
    bool listed = false;
    if (rec && rec->extraInfo) {
        for (const uint32_t slot : rec->dungeons) {
            const uint32_t id = slot & 0xffffffu;
            for (const auto& d : gh->getLfgDungeons())
                if (d.id == id && d.typeId == 2) { listed = true; break; }
            if (listed) break;
        }
    }
    lua_pushboolean(L, listed ? 1 : 0);
    return 1;
}

// IsPartyLFG() → 1 while the party has a dungeon finder dungeon, else nil
// (0x0052c310 reads 0xbd19a4).
static int lua_IsPartyLFG(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (gh && gh->getPartyData().lfgDungeonEntry != 0) lua_pushnumber(L, 1);
    else lua_pushnil(L);
    return 1;
}

// The two cooldowns that gate re-queuing. Neither is tracked, and both are read
// as `if ( expiration )` - so nil, because a zero would read as a live cooldown
// and park the queue frame behind a countdown that never ends.
// GetLFGDeserterExpiration() / GetLFGRandomCooldownExpiration() (0x005580e0,
// 0x00558060): the end of the player's Dungeon Deserter (71041) or Dungeon
// Cooldown (71328) aura, in GetTime's seconds; nothing without the aura.
static int pushPlayerAuraExpiration(lua_State* L, uint32_t spellId) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    for (const auto& aura : gh->getPlayerAuras()) {
        if (aura.spellId != spellId) continue;
        if (aura.durationMs <= 0) { lua_pushnumber(L, 0); return 1; }
        const auto nowMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
        lua_pushnumber(L, luaGetTimeNow() + aura.getRemainingMs(nowMs) / 1000.0);
        return 1;
    }
    return 0;
}
static int lua_GetLFGDeserterExpiration(lua_State* L) { return pushPlayerAuraExpiration(L, 71041); }
static int lua_GetLFGRandomCooldownExpiration(lua_State* L) { return pushPlayerAuraExpiration(L, 71328); }

// RefreshLFGList() (0x0055d280) - the raid browser's refresh button: the rows
// received since the panel last took them become the ones it shows, and
// UPDATE_LFG_LIST is raised.
static int lua_RefreshLFGList(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->refreshLfgList();
    return 0;
}

// GetTrackedAchievements() → the achievement ids being watched, as separate
// values. The watch frame counts them by return count.
static int lua_GetTrackedAchievements(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const auto& tracked = gh->getTrackedAchievements();
    // The watch frame shows ten, but nothing here enforces that, and Lua
    // guarantees twenty free slots.
    if (!tracked.empty() && !lua_checkstack(L, static_cast<int>(tracked.size()))) {
        return 0;
    }
    for (uint32_t id : tracked) lua_pushnumber(L, id);
    return static_cast<int>(tracked.size());
}

// IsPVPTimerRunning() - 0x0051bd60. Not the countdown: the test is the realm's
// PvP flag bit in PLAYER_FLAGS (0x40000) and nothing else, so a player who is
// flagged answers 1 even after their time is up and GetPVPTimer has started
// answering 999. Without a local player it is the usual nil, not false.
static int lua_IsPVPTimerRunning(lua_State* L) { return pushPlayerFlagBit(L, 0x00040000); }

// GetPVPTimer() - 0x0051bd00, which is 0x006de7a0's remaining time plus a second.
// The realm never sends the remaining time; the client works it out from a
// deadline it arms itself when the flag bit arrives (0x006de750, five minutes
// from the moment the flag is seen), which is what the PLAYER_FLAGS watch keeps
// in pvpFlagDeadlineMs_. So the answer is the full five minutes whenever the
// flag bit is clear, whatever is left of it while it runs, and 999 once the
// deadline has passed - and 0 with no local player, where the client skips the
// extra second because it never calls the countdown at all.
static int lua_GetPVPTimer(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto flags = playerFlagsOf(gh);
    double ms = 0;
    if (flags) {
        if ((*flags & 0x00040000) == 0) {
            ms = 300000;
        } else {
            const int64_t deadline = gh->pvpFlagDeadlineMs();
            const auto now = static_cast<int64_t>(core::appTimeSeconds() * 1000.0);
            ms = (deadline != 0 && now < deadline) ? static_cast<double>(deadline - now) : -1.0;
        }
        ms += 1000;
    }
    lua_pushnumber(L, ms);
    return 1;
}

// GetCurrentArenaSeason() → the season number, or NO_ARENA_SEASON.
//
// Zero is the right answer here rather than the usual trap: arenaframe compares
// it with == and ~= against NO_ARENA_SEASON, which is itself 0, so a nil would
// fail both tests instead of meaning "no season".
// GetCurrentArenaSeason() / GetPreviousArenaSeason() (0x005a2a40,
// 0x005a2a70): world states 3191 and 3901 (0x00548d10), zero when absent.
static int lua_GetCurrentArenaSeason(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushnumber(L, gh ? gh->getWorldState(3191).value_or(0) : 0);
    return 1;
}
static int lua_GetPreviousArenaSeason(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushnumber(L, gh ? gh->getWorldState(3901).value_or(0) : 0);
    return 1;
}

// GetPVPRankProgress() → how far through the current rank, 0..1.
// Fed straight to HonorFrameProgressBar:SetValue, which needs a number.
static int lua_GetPVPRankProgress(lua_State* L) { lua_pushnumber(L, 0); return 1; }

// ---- Arena team roster ----
//
// Which team an index names comes from the same list GetArenaTeam reads.
// ArenaTeamRoster(index) - ask the server for the roster.
static int lua_ArenaTeamRoster(lua_State* L) {
    // 0x005a3cf0
    if (!lua_isnumber(L, 1))
        return luaL_error(L, "Usage: ArenaTeamRoster(team)");
    // 0x005a3600 for slot round(team) - 1: once in 10 s, nothing for an
    // empty slot.
    auto* gh = getGameHandler(L);
    const long slot = std::lround(lua_tonumber(L, 1)) - 1;
    if (gh && slot >= 0 && slot < 3) gh->requestArenaTeamRosterOfSlot(static_cast<uint32_t>(slot));
    return 0;
}

// GetArenaTeamRosterInfo(teamIndex, memberIndex) →
//   name, rank, level, class, online, played, win, seasonPlayed, seasonWin, rating
//
// The six counts are numbers rather than nil: the panel subtracts them the line
// after - `loss = played - win` - so a nil raises there. Class stays nil, which
// the panel does test before using, and rank and level are zero because the
// roster carries neither.
static int lua_GetArenaTeamRosterInfo(lua_State* L) {
    // 0x005a2fc0
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
        return luaL_error(L, "Usage: GetArenaTeamRosterInfo(team, index)");
    auto* gh = getGameHandler(L);
    const uint32_t teamId = arenaTeamIdAtIndex(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
    const int member = static_cast<int>(luaL_optnumber(L, 2, 0));
    // A bad team or member (0x005a2fc0): nil, 0, 0, nil, nil and five zeros.
    const auto none = [L]() {
        lua_pushnil(L); lua_pushnumber(L, 0); lua_pushnumber(L, 0); lua_pushnil(L); lua_pushnil(L);
        for (int i = 0; i < 5; ++i) lua_pushnumber(L, 0);
        return 10;
    };
    if (!gh || teamId == 0 || member < 1) return none();
    const auto* roster = gh->getArenaTeamRoster(teamId);
    if (!roster || member > static_cast<int>(roster->members.size())) return none();
    const auto& m = roster->members[static_cast<size_t>(member) - 1];

    // 0x005a3080: the rank the roster carries (0 the captain), the level, and
    // the class in the member's gender where the name cache knows it.
    lua_pushstring(L, m.name.c_str());                       // 1: name
    lua_pushnumber(L, m.isCaptain ? 0 : 1);                  // 2: rank
    lua_pushnumber(L, m.level);                              // 3: level
    if (luaClassToken(m.classId))                            // 4: class
        lua_pushstring(L, localizedClassName(gh, m.classId, gh->lookupPlayerGender(m.guid) == 1 ? 1 : 0).c_str());
    else
        lua_pushnil(L);
    luaPushOneOrNil(L, m.online ? 1 : 0);    // 5: online
    lua_pushnumber(L, m.weekGames);          // 6: played
    lua_pushnumber(L, m.weekWins);           // 7: win
    lua_pushnumber(L, m.seasonGames);        // 8: seasonPlayed
    lua_pushnumber(L, m.seasonWins);         // 9: seasonWin
    lua_pushnumber(L, m.personalRating);     // 10: rating
    return 10;
}

// Which roster row is selected (0x005a3410, 0x005a3370): one member guid
// for all three teams (0xc0f838) - Set keeps the guid of the team's row, or
// none for a row it does not have; Get answers that guid's row in the team
// asked about, plus one, 0 where it is not there. Nothing is sent.
static uint64_t& arenaRosterSelection() { static uint64_t guid = 0; return guid; }
static int lua_GetArenaTeamRosterSelection(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetArenaTeamRosterSelection(team)");
    auto* gh = getGameHandler(L);
    const uint32_t teamId = arenaTeamIdAtIndex(gh, static_cast<int>(lua_tonumber(L, 1)));
    const auto* roster = gh && teamId != 0 ? gh->getArenaTeamRoster(teamId) : nullptr;
    int row = 0;
    if (roster && arenaRosterSelection() != 0) {
        for (size_t i = 0; i < roster->members.size(); ++i)
            if (roster->members[i].guid == arenaRosterSelection()) { row = static_cast<int>(i) + 1; break; }
    }
    lua_pushnumber(L, row);
    return 1;
}
static int lua_SetArenaTeamRosterSelection(lua_State* L) {
    if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
        return luaL_error(L, "Usage: SetArenaTeamRosterSelection(team, index)");
    auto* gh = getGameHandler(L);
    const uint32_t teamId = arenaTeamIdAtIndex(gh, static_cast<int>(lua_tonumber(L, 1)));
    const int index = static_cast<int>(lua_tonumber(L, 2));
    const auto* roster = gh && teamId != 0 ? gh->getArenaTeamRoster(teamId) : nullptr;
    arenaRosterSelection() = roster && index >= 1 && index <= static_cast<int>(roster->members.size())
                                 ? roster->members[static_cast<size_t>(index) - 1].guid : 0;
    return 0;
}
static int lua_CloseArenaTeamRoster(lua_State* L) { (void)L; return 0; }

// IsArenaTeamCaptain(index) (0x0060dc70): 1 where the player's
// PLAYER_FIELD_ARENA_TEAM_INFO slot for that team (seven fields each) holds a
// member rank - its third field - of 0, the captain's; nil otherwise.
static int lua_IsArenaTeamCaptain(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: IsArenaTeamCaptain(index)");
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(lua_tonumber(L, 1));
    const uint16_t base = game::fieldIndex(game::UF::PLAYER_FIELD_ARENA_TEAM_INFO_1_1);
    auto me = gh ? gh->getEntityManager().getEntity(gh->getPlayerGuid()) : nullptr;
    if (!me || base == 0xFFFF || index < 1 || index > 3) return luaReturnNil(L);
    const uint32_t rank = me->getField(static_cast<uint16_t>(base + (index - 1) * 7 + 2));
    if (rank == 0) lua_pushnumber(L, 1);
    else lua_pushnil(L);
    return 1;
}

// CloseBattlefield() (0x00549b40) - the battlemaster's window closing:
// BATTLEFIELDS_CLOSED, and the interaction with that battlemaster let go when
// it is the one under way (0x00518d50), the battlemaster forgotten.
static int lua_CloseBattlefield(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    gh->fireAddonEvent("BATTLEFIELDS_CLOSED", {});
    const uint64_t battlemaster = gh->battlemasterGuid();
    if (battlemaster != 0 && gh->getInteractionObject() == battlemaster) gh->setInteractionObject(0);
    gh->clearBattlemasterGuid();
    return 0;
}

// CanExitVehicle(): 1 where the player's seat has Flags 0x2000000, else nil
// (0x005fb9c0).
static int lua_CanExitVehicle(lua_State* L) {
    if (playerVehicleSeatHasFlag(getGameHandler(L), 0x2000000)) lua_pushnumber(L, 1.0);
    else lua_pushnil(L);
    return 1;
}
// CanSwitchVehicleSeats(): 1 where the player's seat has Flags 0x4000000,
// else nil (0x005fba10).
static int lua_CanSwitchVehicleSeats(lua_State* L) {
    if (playerVehicleSeatHasFlag(getGameHandler(L), 0x4000000)) lua_pushnumber(L, 1.0);
    else lua_pushnil(L);
    return 1;
}
// VehiclePrevSeat() / VehicleNextSeat(): where the player's seat lets it
// switch (Flags 0x4000000), CMSG_REQUEST_VEHICLE_PREV_SEAT / NEXT_SEAT
// (0x005fb6d0 -> 0x0074c8b0, 0x005fb720 -> 0x0074c9a0).
static int lua_VehiclePrevSeat(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (playerVehicleSeatHasFlag(gh, 0x4000000)) gh->sendRequestVehicleSeatStep(false);
    return 0;
}
static int lua_VehicleNextSeat(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (playerVehicleSeatHasFlag(gh, 0x4000000)) gh->sendRequestVehicleSeatStep(true);
    return 0;
}
// IsUsingVehicleControls(): the seat's Flags 0x800000 (0x005fb970).
static int lua_IsUsingVehicleControls(lua_State* L) {
    if (playerVehicleSeatHasFlag(getGameHandler(L), 0x800000)) lua_pushnumber(L, 1.0);
    else lua_pushnil(L);
    return 1;
}
// The vehicle's aim, on the unit 0x005f9d20 names: the player, or the
// vehicle whose control seat it sits in.
//
// IsVehicleAimAngleAdjustable() / IsVehicleAimPowerAdjustable(): 1 where that
// unit's Vehicle.dbc row has Flags 0x400 / 0x800, else nil (0x005f9f70,
// 0x005f9fe0).
static int pushAimRowFlag(lua_State* L, uint32_t flag) {
    auto* gh = getGameHandler(L);
    const auto* row = gh ? gh->vehicleRowOf(gh->vehicleAimUnit()) : nullptr;
    if (row && (row->flags & flag)) lua_pushnumber(L, 1.0);
    else lua_pushnil(L);
    return 1;
}
static int lua_IsVehicleAimAngleAdjustable(lua_State* L) {
    return pushAimRowFlag(L, game::vehicle::kVehicleFlagAimAngle);
}
static int lua_IsVehicleAimPowerAdjustable(lua_State* L) {
    return pushAimRowFlag(L, game::vehicle::kVehicleFlagAimPower);
}
// VehicleAimGetAngle(): that unit's pitch (0x005f9e10).
static int lua_VehicleAimGetAngle(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushnumber(L, gh ? gh->unitPitch(gh->vehicleAimUnit()) : 0.0);
    return 1;
}
// VehicleAimGetNormAngle(): the pitch as a share of its row's limits
// (0x005f9e60).
static int lua_VehicleAimGetNormAngle(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return luaReturnZero(L);
    const uint64_t unit = gh->vehicleAimUnit();
    lua_pushnumber(L, game::vehicle::normalizedAim(gh->vehicleRowOf(unit), gh->unitPitch(unit)));
    return 1;
}
// VehicleAimSetNormPower(p) / VehicleAimGetNormPower(): kept, 0..1
// (0x005f9f10, 0x005f9550).
static int lua_VehicleAimSetNormPower(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (gh && lua_isnumber(L, 1)) gh->setVehicleAimPower(static_cast<float>(lua_tonumber(L, 1)));
    return 0;
}
static int lua_VehicleAimGetNormPower(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushnumber(L, gh ? gh->vehicleAimPower() : 0.0);
    return 1;
}
// VehicleAimIncrement([d]) / VehicleAimDecrement([d]): the mover's pitch
// moved by d, 0.1 unless given (0x005fb770, 0x005fb7d0 -> 0x005fb4b0).
static int stepVehicleAim(lua_State* L, float sign) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const float d = lua_isnumber(L, 1) ? static_cast<float>(lua_tonumber(L, 1)) : 0.1f;
    // From the pitch a pitch over time is on its way to, else the mover's.
    gh->requestVehicleAim(gh->activeMover(), gh->vehicleAimBasePitch() + sign * d);
    return 0;
}
static int lua_VehicleAimIncrement(lua_State* L) { return stepVehicleAim(L, 1.0f); }
static int lua_VehicleAimDecrement(lua_State* L) { return stepVehicleAim(L, -1.0f); }
// VehicleAimRequestAngle(a): where the mover's row has Flags 0x400
// (0x005fb820).
static int lua_VehicleAimRequestAngle(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const uint64_t mover = gh->activeMover();
    const auto* row = gh->vehicleRowOf(mover);
    if (row && (row->flags & game::vehicle::kVehicleFlagAimAngle) && lua_isnumber(L, 1)) {
        gh->requestVehicleAim(mover, static_cast<float>(lua_tonumber(L, 1)));
    }
    return 0;
}
// VehicleAimRequestNormAngle(n): the aim unit's limits' share n, where its
// row has Flags 0x400 (0x005fb8c0).
static int lua_VehicleAimRequestNormAngle(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const uint64_t unit = gh->vehicleAimUnit();
    const auto* row = gh->vehicleRowOf(unit);
    if (row && (row->flags & game::vehicle::kVehicleFlagAimAngle) && lua_isnumber(L, 1)) {
        const auto limits = game::vehicle::aimLimits(row);
        const float n = static_cast<float>(lua_tonumber(L, 1));
        gh->requestVehicleAim(unit, limits.min + (limits.max - limits.min) * n);
    }
    return 0;
}

// HasKey() (0x0051ae80): 1 while the player carries a key - an item whose
// BagFamily has the Keys bit (0x100) - in the keyring, the backpack or the
// worn bags (0x00754ac0); nil otherwise, which hides the keyring button.
static int lua_HasKey(lua_State* L) {
    auto* gh = getGameHandler(L);
    bool key = false;
    if (gh) {
        const auto& inv = gh->getInventory();
        auto isKey = [&](const game::ItemSlot& slot) {
            if (slot.empty()) return false;
            const auto* info = gh->getItemInfo(slot.item.itemId);
            return info && info->valid && (info->bagFamily & 0x100u) != 0;
        };
        for (int i = 0; i < inv.getKeyringSize() && !key; ++i) key = isKey(inv.getKeyringSlot(i));
        for (int i = 0; i < inv.getBackpackSize() && !key; ++i) key = isKey(inv.getBackpackSlot(i));
        for (int b = 0; b < game::Inventory::NUM_BAG_SLOTS && !key; ++b)
            for (int sl = 0; sl < inv.getBagSize(b) && !key; ++sl) key = isKey(inv.getBagSlot(b, sl));
    }
    if (key) lua_pushnumber(L, 1);
    else lua_pushnil(L);
    return 1;
}

// GetArenaTeam(index) →
//   teamName, teamSize, teamRating, teamPlayed, teamWins, seasonTeamPlayed,
//   seasonTeamWins, playerPlayed, seasonPlayerPlayed, teamRank, playerRating,
//   backgroundR, backgroundG, backgroundB, emblem, emblemR, emblemG, emblemB,
//   border, borderR, borderG, borderB
//
// Twenty-two, because PVPTeam_Update unpacks every one of them on a single line
// and then feeds the colour components straight to SetVertexColor. Answering
// just the name - which is all the promote and kick confirmations need - left
// twenty-one nils behind it and took the team list down.
//
// The tabard is not tracked: SMSG_ARENA_TEAM_QUERY_RESPONSE carries the emblem
// style and colours and nothing here reads them. Those eight answer zero rather
// than nil, so the tabard draws black instead of raising mid-arithmetic.
static int lua_GetArenaTeam(lua_State* L) {
    // 0x005a3860: the team in that slot - its cached name and size (asked
    // for when not cached, 0x00680170: the answer raises ARENA_TEAM_UPDATE),
    // the stats SMSG_ARENA_TEAM_STATS gave (the slot table 0x00c0f840, zero
    // until they come), the player's own games and rating from the slot's
    // fields, and the banner colours as 0..1 with the emblem and border
    // styles. No team or no record yet: nil and 21 zeros.
    if (!lua_isnumber(L, 1))
        return luaL_error(L, "Usage: GetArenaTeam(team)");
    auto* gh = getGameHandler(L);
    const int idx = static_cast<int>(std::lround(lua_tonumber(L, 1)));
    const uint32_t teamId = arenaTeamIdAtIndex(gh, idx);
    const game::ArenaTeamStats* stats = nullptr;
    if (gh && teamId) {
        for (const auto& t : gh->getArenaTeamStats())
            if (t.teamId == teamId) { stats = &t; break; }
    }
    const auto* record = (gh && teamId) ? gh->ownArenaTeamQuery(teamId) : nullptr;
    const uint16_t base = game::fieldIndex(game::UF::PLAYER_FIELD_ARENA_TEAM_INFO_1_1);
    const auto me = gh ? gh->getEntityManager().getEntity(gh->getPlayerGuid()) : nullptr;
    static const game::ArenaTeamStats kNoStats{};
    if (!stats) stats = &kNoStats;
    if (!record || !me || base == 0xFFFF) {
        lua_pushnil(L);
        for (int i = 0; i < 21; ++i) lua_pushnumber(L, 0);
        return 22;
    }
    const auto slotField = [&](int k) {
        return static_cast<double>(me->getField(static_cast<uint16_t>(base + (idx - 1) * 7 + k)));
    };
    const auto colour = [L](uint32_t argb) {
        lua_pushnumber(L, static_cast<float>((argb >> 16) & 0xFF) * 0.003921569f);
        lua_pushnumber(L, static_cast<float>((argb >> 8) & 0xFF) * 0.003921569f);
        lua_pushnumber(L, static_cast<float>(argb & 0xFF) * 0.003921569f);
    };
    lua_pushstring(L, record->name.c_str());  // 1: teamName
    lua_pushnumber(L, record->size);          // 2: teamSize
    lua_pushnumber(L, stats->rating);         // 3: teamRating
    lua_pushnumber(L, stats->weekGames);      // 4: teamPlayed
    lua_pushnumber(L, stats->weekWins);       // 5: teamWins
    lua_pushnumber(L, stats->seasonGames);    // 6: seasonTeamPlayed
    lua_pushnumber(L, stats->seasonWins);     // 7: seasonTeamWins
    lua_pushnumber(L, slotField(3));          // 8: playerPlayed
    lua_pushnumber(L, slotField(4));          // 9: seasonPlayerPlayed
    lua_pushnumber(L, stats->rank);           // 10: teamRank
    lua_pushnumber(L, slotField(6));          // 11: playerRating
    colour(record->background);               // 12-14
    lua_pushnumber(L, record->emblem);        // 15
    colour(record->emblemColor);              // 16-18
    lua_pushnumber(L, record->border);        // 19
    colour(record->borderColor);              // 20-22
    return 22;
}

// The daily-win bonus on a random or holiday battleground.
//
// → hasWin, winHonor, winArena, lossHonor, lossArena
//
// Zero rather than nil for the four amounts, and the difference matters: the
// frame writes `if (winHonor ~= 0)` and shows a reward line when that passes.
// nil passes it - nil is not zero - and the line appears with nothing in it.
// Zero says "no bonus" and the line is correctly skipped.
//
// The bonus itself is a per-character daily the server tracks and does not
// volunteer, so "none available" is the honest answer rather than a placeholder
// for one. Reachable, unlike most of this file's absences: the random
// battleground row is drawn from GetBattlegroundInfo, which answers for real.
// GetHolidayBGHonorCurrencyBonuses / GetRandomBGHonorCurrencyBonuses
// (0x0054a300, 0x0054a370) → hasWin, winHonor, winArena, lossHonor, lossArena:
// the rewards the last battleground list carried, the last always 0.
static int pushBgRewards(lua_State* L, bool random) {
    auto* gh = getGameHandler(L);
    const auto* list = gh ? gh->lastBattlefieldList() : nullptr;
    const game::BattlefieldListData::Rewards none{};
    const auto& r = list ? (random ? list->random : list->holiday) : none;
    lua_pushboolean(L, r.hasWin ? 1 : 0);
    lua_pushnumber(L, r.winHonor);
    lua_pushnumber(L, r.winArena);
    lua_pushnumber(L, r.lossHonor);
    lua_pushnumber(L, 0);
    return 5;
}
static int lua_GetHolidayBGHonorCurrencyBonuses(lua_State* L) { return pushBgRewards(L, false); }

/// GetRandomBGHonorCurrencyBonuses() → hasWin, winHonor, winArena, lossHonor,
/// lossArena - what the random battleground pays on top of the match itself.
///
/// The five zeroes above are what this answered, and the panel hides an amount
/// that is zero - so the random battleground's rewards box was drawn empty,
/// which is the whole reason a player picks that row.
///
/// The figures are the stock ones: thirty honour and twenty-five arena points
/// for the day's first win, five honour for a loss. They are the server's to
/// decide and it never sends them, so a realm that has changed its
/// Battleground.RewardWinner* settings will be described by this as though it
/// had not - which is a great deal closer than nothing at all, and is what the
/// real client shows, since it does not ask either.
///
/// hasWin is false because whether *today's* first win is still waiting is
/// per-character daily state the server keeps to itself. The panel does not
/// read it; it is the fifth return only because the API has five.
static int lua_GetRandomBGHonorCurrencyBonuses(lua_State* L) { return pushBgRewards(L, true); }

// GetBattlefieldInstanceInfo(index) → which numbered instance that row is.
//
// Zero, which the list reads as unnumbered - the same "first available" the
// selection means. The server numbers instances only for a client that asks to
// pick one, and nothing here does.
static int lua_GetBattlefieldInstanceInfo(lua_State* L) {
    // 0x0054d8f0: the instance number of the list's index-th instance, from
    // one; nothing for an index past it. Its usage line names
    // GetBattlefieldInfo, as the client's does.
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetBattlefieldInfo(index)");
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(std::lround(lua_tonumber(L, 1)));
    const auto* list = gh ? gh->lastBattlefieldList() : nullptr;
    if (!list || index < 1 || index > static_cast<int>(list->instanceIds.size())) return 0;
    lua_pushnumber(L, list->instanceIds[static_cast<size_t>(index) - 1]);
    return 1;
}

/// The battleground the last list was of (0x00bea53c): what the interface's
/// battleground calls are all about. Not the last of the lists kept - they
/// are kept by battleground, and one asked for again stays where it was.
static uint32_t currentBattlefieldType(game::GameHandler* gh) {
    if (!gh) return 0;
    if (const auto* list = gh->lastBattlefieldList(); list && list->bgTypeId != 0) return list->bgTypeId;
    // 3.3.5a keeps every list there, and a world load empties the type
    // (0x0054ca50): none then. The kept lists are the older clients' only
    // record.
    if (!game::isPreWotlk()) return 0;
    const auto& bgs = gh->getAvailableBgs();
    return bgs.empty() ? 0 : bgs.back().bgTypeId;
}

// GetNumBattlefields() - how many instances of it there are to choose between.
static int lua_GetNumBattlefields(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { lua_pushnumber(L, 0); return 1; }
    // Of the battleground the last list was of.
    const uint32_t type = currentBattlefieldType(gh);
    size_t count = 0;
    for (const auto& bg : gh->getAvailableBgs())
        if (bg.bgTypeId == type) count = bg.instanceIds.size();
    lua_pushnumber(L, static_cast<lua_Number>(count));
    return 1;
}

// IsInLFGDungeon() - standing inside the dungeon the finder put the group in
// (0x00555660): the group roster's finder dungeon (0xbd19a4) has an
// LFGDungeons.dbc row, and that row's map (+0x1c) and difficulty (+0x20) are
// the current map and the current dungeon difficulty. Nothing at all for no
// finder dungeon or one without a row. Not the finder's state, which stays
// "in dungeon" while the player is teleported out to the entrance.
static int lua_IsInLFGDungeon(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const uint32_t entry = gh->getPartyData().lfgDungeonEntry;
    if (entry == 0) return 0;
    const uint32_t row = entry & 0xFFFFFFu;
    for (const auto& d : gh->getLfgDungeons()) {
        if (d.id != row) continue;
        lua_pushboolean(L, d.mapId == gh->getCurrentMapId() &&
                               d.difficulty == gh->getInstanceDifficulty() ? 1 : 0);
        return 1;
    }
    return 0;
}

// LFGTeleport(out) - out to the dungeon's entrance, or back in.
// LFGTeleport([out]) (0x00556bc0): the argument is whether to leave the
// dungeon - LFDFrame's "teleport out" passes true. Refused, with the error
// line, in combat, dead or a ghost (vtable +0x128), falling, on a transport
// (0x0054a430: vtable +0x40, the transport's guid - 0x00717c50 looks it up
// as a game object) or with the fatigue timer running down (0x00513f20(0)
// +0xc, its scale, below 0); more than two calls inside ten seconds answer
// false silently. True once it is sent.
static int lua_LFGTeleport(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto me = gh ? gh->getEntityManager().getEntity(gh->getPlayerGuid()) : nullptr;
    if (!me) return 0;
    static int s_calls = 0;
    static double s_since = 0.0;
    const double now = luaGetTimeNow();
    if (++s_calls > 2) {
        if (now - s_since < 10.0) { lua_pushboolean(L, 0); return 1; }
        s_since = now;
        s_calls = 0;
    }
    const auto refuse = [&](const char* key, const char* enUS) {
        gh->playGameErrorSound(key);
        gh->addUIError(game::interfaceString(key, enUS));
        lua_pushboolean(L, 0);
        return 1;
    };
    if (gh->isInCombat()) return refuse("ERR_NOT_IN_COMBAT", "You can't do that while in combat");
    if (gh->isPlayerDead() || gh->isPlayerGhost())
        return refuse("ERR_PLAYER_DEAD", "You can't do that when you're dead.");
    if (gh->getMovementInfo().flags & 0x1000u) return refuse("ERR_NOT_WHILE_FALLING", "You can't do that while jumping or falling");
    if (gh->getPlayerTransportGuid() != 0 || gh->getMovementInfo().transportGuid != 0)
        return refuse("ERR_CLIENT_LOCKED_OUT", "You can't do that right now.");
    if (gh->getMirrorTimer(0).scale < 0)
        return refuse("ERR_NOT_WHILE_FATIGUED", "You can't do that while fatigued");
    gh->lfgTeleport(!luaClientSwitchArg(L, 1, false));
    lua_pushboolean(L, 1);
    return 1;
}

// Whether the world the player is standing in is an arena.
//
// From BattlemasterList.dbc, which names each row's maps and which this client
// already reads for the queue list - the arena rows are loaded alongside the
// battleground ones and only the battlegrounds are kept in the queue list, so
// the arena maps were sitting there unasked.
//
// Both of these answered nil, which the battlefield frame and the arena frame
// each read as "not an arena". That is right until the player is in one.
/// A column of the BattlemasterList row of the battleground the last list
/// offered (0x00bea53c): 9 InstanceType, 10 GroupsAllowed.
static uint32_t offeredBattlemasterField(lua_State* L, uint32_t field) {
    auto* gh = getGameHandler(L);
    const auto* list = gh ? gh->lastBattlefieldList() : nullptr;
    auto* am = gh ? gh->services().assetManager : nullptr;
    if (!list || !am || !am->isInitialized()) return 0;
    auto dbc = am->loadDBCOptional("BattlemasterList.dbc");
    if (!dbc || !dbc->isLoaded() || field >= dbc->getFieldCount()) return 0;
    const int32_t row = dbc->findRecordById(list->bgTypeId);
    return row < 0 ? 0 : dbc->getUInt32(static_cast<uint32_t>(row), field);
}

// IsBattlefieldArena() (0x0054bae0): the offered battleground is an arena
// (its InstanceType 4).
static int lua_IsBattlefieldArena(lua_State* L) {
    luaPushOneOrNil(L, offeredBattlemasterField(L, 9) == 4 ? 1 : 0);
    return 1;
}

// IsActiveBattlefieldArena() → isArena, isRegistered
//
// The second is whether the team is a registered one rather than a skirmish,
// which needs the arena team the server never mentions outside a match. Left
// nil, and the frame treats that as unregistered - which a skirmish is.
// IsActiveBattlefieldArena() (0x00549ad0) → in an arena, and whether the
// battle the player is in is a rated one (the active queue's rated flag).
static int lua_IsActiveBattlefieldArena(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (gh && gh->isArenaMap(gh->getCurrentMapId())) luaPushOneOrNil(L, 1);
    else lua_pushnil(L);
    bool rated = false;
    if (gh) {
        constexpr uint32_t kStatusActive = 3;
        for (const auto& q : gh->getBgQueues())
            if (q.statusId == kStatusActive) { rated = q.isRated; break; }
    }
    luaPushOneOrNil(L, rated ? 1 : 0);
    return 2;
}

// CanHearthAndResurrectFromArea() → 1 where the zone's AreaTable row carries
// 0x08000000, else nil (0x0054c810 reads the zone at 0x00bd080c) - the
// combined hearth-and-release button, which is Wintergrasp's.
static int lua_CanHearthAndResurrectFromArea(lua_State* L) {
    auto* gh = getGameHandler(L);
    auto* svc = getLuaServices(L);
    const uint32_t zoneId = svc && svc->getLiveZoneId ? svc->getLiveZoneId() : 0;
    if (gh && zoneId != 0 && (gh->getAreaFlags(zoneId) & 0x08000000u) != 0) {
        lua_pushnumber(L, 1);
    } else {
        lua_pushnil(L);
    }
    return 1;
}

// HearthAndResurrectFromArea() - asks for it, and answers nothing
// (0x0054c7a0: CMSG_HEARTH_AND_RESURRECT, empty).
static int lua_HearthAndResurrectFromArea(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->sendHearthAndResurrect();
    return 0;
}

// GetWorldPVPQueueStatus(i) → status, mapName, queueID
//
// "none", not nil. An empty world PvP queue is a status of its own, and the
// interface tests for it by name:
//
//     status, mapName, queueID = GetWorldPVPQueueStatus(i);
//     if ( status ~= "none" ) then numberQueues = numberQueues + 1; end
//
// nil is not "none", so this counted a queue that did not exist on every pass -
// and BattlefieldFrame_UpdateStatus ends by hiding the minimap's battlefield
// icon only when numberQueues reaches zero, which it now never did. The icon
// sat beside the minimap permanently, with no queue behind it and so nothing in
// its tooltip: a queue tracker that was always there and never tracked
// anything.
//
// The client's shape (0x0054c8a0): index 1 alone answers - status, the
// zone's name (nil for none), the queue id and the seconds left to accept,
// both numbers, both 0 with nothing queued.
static int lua_GetWorldPVPQueueStatus(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetWorldPVPQueueStatus(index)");   // 0x0054c8a0
    if (static_cast<int>(luaL_checknumber(L, 1)) != 1) return 0;
    // The battle the realm last told of (0x00bea4a8..): its status, its zone's
    // name (nil without a zone), the battle id, and while an invitation is out the
    // seconds left to accept it by the server's time - which StaticPopup's
    // BFMGR_INVITED_TO_ENTER counts down in its text (T341).
    auto* gh = getGameHandler(L);
    const wowee::game::world_pvp_queue::State q = gh ? gh->worldPvpQueue() : wowee::game::world_pvp_queue::State{};
    lua_pushstring(L, q.statusName());
    const std::string zone = gh && q.zoneId != 0 ? gh->getAreaName(q.zoneId) : std::string{};
    if (zone.empty()) lua_pushnil(L); else lua_pushstring(L, zone.c_str());
    lua_pushnumber(L, static_cast<double>(q.battleId));
    lua_pushnumber(L, static_cast<double>(q.secondsLeft(gh ? gh->worldStateNow() : 0)));
    return 4;
}

// LeaveBattlefield() - walk out of the battleground currently being played.
static int lua_LeaveBattlefield(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (gh) gh->leaveBattlefield();
    return 0;
}

// ---- World map player arrow and ping ----
//
// The world map's arrow and ping as the client makes them (WorldMap.cpp):
// two model frames, PlayerArrowFrame and PlayerArrowEffectFrame, showing
// Interface\Minimap\MinimapArrow.mdx at a model scale of the screen's DDC
// height * 1.6666 (0x00544750), held at the middle of their frames
// (0x005446f0) and turned to the player's facing (0x005449f0); and the
// FrameXML's WorldMapPing model held at the middle of its frame (0x00545ff0).
// Each is a short chunk run with the call's arguments, compiled once.
static int runChunk(lua_State* L, const char* key, const char* code) {
    lua_getfield(L, LUA_REGISTRYINDEX, key);
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        if (luaL_loadstring(L, code) != 0) return lua_error(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, key);
    }
    lua_insert(L, 1);
    lua_call(L, lua_gettop(L) - 1, 0);
    return 0;
}
// The two arrow pairs' names and model scale factors: the world map's
// (0x00544750, * 1.6666) and the battlefield minimap's (0x005448a0, * 1.1111).
struct ArrowPair { const char* arrow; const char* effect; double factor; };
static constexpr ArrowPair kWorldArrows{"PlayerArrowFrame", "PlayerArrowEffectFrame", 1.6666666};
static constexpr ArrowPair kMiniArrows{"PlayerMiniArrowFrame", "PlayerMiniArrowEffectFrame", 1.1111112};
/// runChunk with the pair's names (and factor) ahead of the call's arguments.
static int runArrowChunk(lua_State* L, const ArrowPair& pair, bool withFactor, const char* key, const char* code) {
    int at = 1;
    lua_pushstring(L, pair.arrow);
    lua_insert(L, at++);
    lua_pushstring(L, pair.effect);
    lua_insert(L, at++);
    if (withFactor) {
        lua_pushnumber(L, pair.factor);
        lua_insert(L, at++);
    }
    return runChunk(L, key, code);
}
static constexpr const char* kCreateArrowsLua =
    "local an, en, factor, parent = ...\n"
    "if type(parent) ~= 'table' then error('Usage: CreateWorldMapArrowFrame(parent)') end\n"
    "local w, h = GetScreenWidth(), GetScreenHeight()\n"
    "local a = (h and h > 0) and w / h or 4 / 3\n"
    "for _, name in ipairs({an, en}) do\n"
    "  local f = _G[name]\n"
    "  if not f then f = CreateFrame('Model', name, parent) else f:SetParent(parent) end\n"
    "  f:SetModel('Interface\\\\Minimap\\\\MinimapArrow.mdx')\n"
    "  f:SetModelScale(1 / math.sqrt(a * a + 1) * factor)\n"
    "  __WoweeModelCentered(f)\n"
    "end\n";
static constexpr const char* kShowArrowsLua =
    "local an, en, show = ...\n"
    "local a, e = _G[an], _G[en]\n"
    "if not a or not e or not a.GetModel or not a:GetModel() then return end\n"
    "if show then a:Show() e:Show() else a:Hide() e:Hide() end\n";
// The offsets are the frames' own units, as SetPoint's are, and there with a
// point of the other frame alone (0x005430a0 / 0x005432c0).
static constexpr const char* kPositionArrowsLua =
    "local an, en, point, rel, relPoint, x, y = ...\n"
    "local a, e = _G[an], _G[en]\n"
    "if not a or not e or not a:GetModel() then return end\n"
    "if type(point) ~= 'string' or type(rel) ~= 'string' then\n"
    "  error('Usage: PositionWorldMapArrowFrame(\"point\" \"frame\" [, relativePoint] [, offsetX, offsetY])')\n"
    "end\n"
    "if not _G[rel] then error(\"Couldn't find frame named '\" .. rel .. \"'\") end\n"
    "local dx, dy = tonumber(x), tonumber(y)\n"
    "if type(relPoint) ~= 'string' then relPoint, dx = point, nil end\n"
    "if not dx or not dy then dx, dy = 0, 0 end\n"
    "for _, f in ipairs({a, e}) do f:SetPoint(point, rel, relPoint, dx, dy) end\n";
// 0x00545e60 -> 0x00544750; 0x00545f20 -> 0x005448a0.
static int lua_CreateWorldMapArrowFrame(lua_State* L) {
    return runArrowChunk(L, kWorldArrows, true, "wowee.CreateArrows", kCreateArrowsLua);
}
static int lua_CreateMiniWorldMapArrowFrame(lua_State* L) {
    return runArrowChunk(L, kMiniArrows, true, "wowee.CreateArrows", kCreateArrowsLua);
}
// 0x005434e0 / 0x00543540: both shown or both hidden.
static int lua_ShowWorldMapArrowFrame(lua_State* L) {
    return runArrowChunk(L, kWorldArrows, false, "wowee.ShowArrows", kShowArrowsLua);
}
static int lua_ShowMiniWorldMapArrowFrame(lua_State* L) {
    return runArrowChunk(L, kMiniArrows, false, "wowee.ShowArrows", kShowArrowsLua);
}
static int lua_PositionWorldMapArrowFrame(lua_State* L) {
    return runArrowChunk(L, kWorldArrows, false, "wowee.PositionArrows", kPositionArrowsLua);
}
static int lua_PositionMiniWorldMapArrowFrame(lua_State* L) {
    return runArrowChunk(L, kMiniArrows, false, "wowee.PositionArrows", kPositionArrowsLua);
}
// 0x00545ff0: the parent's WorldMapPing, held at the middle of its frame.
static int lua_InitWorldMapPing(lua_State* L) {
    return runChunk(L, "wowee.InitWorldMapPing",
        "local parent = ...\n"
        "if type(parent) ~= 'table' then error('Usage: InitWorldMapPing(parent)') end\n"
        "if WorldMapPing then __WoweeModelCentered(WorldMapPing) end\n");
}
// 0x00545fe0 -> 0x005449f0: the arrows turned to the player's facing.
static int lua_UpdateWorldMapArrowFrames(lua_State* L) {
    return runChunk(L, "wowee.UpdateWorldMapArrowFrames",
        "local facing = GetPlayerFacing()\n"
        "for _, name in ipairs({'PlayerArrowFrame', 'PlayerArrowEffectFrame', 'PlayerMiniArrowFrame',\n"
        "                       'PlayerMiniArrowEffectFrame'}) do\n"
        "  local f = _G[name]\n"
        "  if f and f.SetFacing then f:SetFacing(facing) end\n"
        "end\n");
}

// ---- The stored combat log (UnitCombatLog_C.cpp) ----
//
// The entries the client keeps for combatLogRetentionTime, walked by the
// interface when it refilters: Blizzard_CombatLog_RefilterUpdate starts at
// the newest (CombatLogSetCurrentEntry(0)) and steps back through it with
// CombatLogAdvanceEntry(-1) while that answers 1.

static wowee::game::combat_log::Log* combatLogOf(lua_State* L) {
    auto* gh = getGameHandler(L);
    return gh ? &gh->combatLogFeed().log() : nullptr;
}

/// 1 when there is a current entry, nil when there is none.
static int pushHasCurrent(lua_State* L, bool has) {
    if (!has) return luaReturnNil(L);
    lua_pushnumber(L, 1);
    return 1;
}

/// CombatLogGetNumEntries([ignoreFilter]) (0x0074fa70).
static int lua_CombatLogGetNumEntries(lua_State* L) {
    auto* log = combatLogOf(L);
    lua_pushnumber(L, log ? log->numEntries(luaClientSwitchArg(L, 1, false)) : 0);  // 0x0074fa70
    return 1;
}

/// CombatLogGetCurrentEntry() (0x0074f2b0): the entry's arguments, as
/// COMBAT_LOG_EVENT has them, or nothing at all.
static int lua_CombatLogGetCurrentEntry(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto* entry = gh ? gh->combatLogFeed().log().current() : nullptr;
    if (!entry) return 0;
    const auto args = gh->combatLogFeed().argsOf(*entry);
    luaL_checkstack(L, static_cast<int>(args.size()), "CombatLogGetCurrentEntry");
    for (const auto& arg : args) {
        using Kind = wowee::game::combat_log::Arg::Kind;
        if (arg.kind == Kind::Number) lua_pushnumber(L, arg.number);
        else if (arg.kind == Kind::String) lua_pushlstring(L, arg.text.data(), arg.text.size());
        else lua_pushnil(L);
    }
    return static_cast<int>(args.size());
}

/// CombatLogSetCurrentEntry(index [,ignoreFilter]) (0x0074fae0): the
/// index-th from the oldest, or for 0 and below from the newest back.
static int lua_CombatLogSetCurrentEntry(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: CombatLogSetCurrentEntry(index [,ignoreFilter])");
    auto* log = combatLogOf(L);
    return pushHasCurrent(L, log && log->setCurrent(static_cast<int>(lua_tonumber(L, 1)), luaClientSwitchArg(L, 2, false)));
}

/// CombatLogAdvanceEntry(count [,ignoreFilter]) (0x0074fc20): on toward the
/// newest, or back for a negative count; off either end is no entry.
static int lua_CombatLogAdvanceEntry(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: CombatLogAdvanceEntry(count [,ignoreFilter])");
    auto* log = combatLogOf(L);
    return pushHasCurrent(L, log && log->advance(static_cast<int>(lua_tonumber(L, 1)), luaClientSwitchArg(L, 2, false)));
}

/// CombatLogAddFilter(events, srcMaskOrGuid, dstMaskOrGuid [,spell])
/// (0x0074ff70): events a list of names (nil is all); each side a mask,
/// which has to say something of every category, or a guid; the spell an id
/// or a name.
static int lua_CombatLogAddFilter(lua_State* L) {
    namespace cl = wowee::game::combat_log;
    cl::Filter filter;
    const char* events = lua_tostring(L, 1);
    filter.setEvents(events ? std::optional<std::string>(events) : std::nullopt);
    const auto side = [L](int idx, uint64_t& guid, uint32_t& mask, const char* which) {
        if (lua_type(L, idx) == LUA_TNUMBER) {
            mask = static_cast<uint32_t>(std::llround(lua_tonumber(L, idx)));
            if (!cl::maskComplete(mask)) {
                luaL_error(L, "CombatLogAddFilter(): incomplete filter for %s", which);
                return false;
            }
        } else if (lua_type(L, idx) == LUA_TSTRING) {
            guid = cl::parseGuid(lua_tostring(L, idx));
            mask = 0;
        } else {
            mask = 0xFFFFFFFFu;
        }
        return true;
    };
    if (!side(2, filter.srcGuid, filter.srcMask, "srcMask")) return 0;
    if (!side(3, filter.dstGuid, filter.dstMask, "dstMask")) return 0;
    if (lua_type(L, 4) == LUA_TNUMBER) filter.spellId = static_cast<uint32_t>(std::llround(lua_tonumber(L, 4)));
    else if (lua_type(L, 4) == LUA_TSTRING) filter.spellName = lua_tostring(L, 4);
    if (auto* log = combatLogOf(L)) log->addFilter(std::move(filter));
    return 0;
}

/// CombatLogResetFilter() (0x0074fa60).
static int lua_CombatLogResetFilter(lua_State* L) {
    if (auto* log = combatLogOf(L)) log->resetFilters();
    return 0;
}

/// CombatLogClearEntries() (0x00751120).
static int lua_CombatLogClearEntries(lua_State* L) {
    if (auto* log = combatLogOf(L)) log->clearEntries();
    return 0;
}

// CombatTextSetActiveUnit(unit) (0x0074d580) - which unit the floating combat
// text follows: COMBAT_TEXT_UPDATE is raised for what happens to that unit
// (0x0074d430), which the interface switches to the vehicle while the player
// drives one.
static int lua_CombatTextSetActiveUnit(lua_State* L) {
    auto* gh = getGameHandler(L);
    const char* uid = lua_tostring(L, 1);
    if (!gh) return 0;
    std::string unit(uid ? uid : "");
    toLowerInPlace(unit);
    gh->setCombatTextUnit(unit.empty() ? 0 : resolveUnitGuid(gh, unit));
    return 0;
}

// GetBattlefieldMapIconScale() (0x0054c740) → what to multiply the map's icon
// sizes by: the minimap icon scale of the running battle's Map.dbc row (1.25
// for Arathi Basin, 1 for the rest), and 1 with no row.
static int lua_GetBattlefieldMapIconScale(lua_State* L) {
    auto* gh = getGameHandler(L);
    auto* am = gh ? gh->services().assetManager : nullptr;
    double scale = 1.0;
    if (am && am->isInitialized()) {
        if (auto dbc = am->loadDBC("Map.dbc"); dbc && dbc->isLoaded()) {
            const auto* layout = pipeline::getActiveDBCLayout()
                ? pipeline::getActiveDBCLayout()->getLayout("Map") : nullptr;
            const uint32_t field = layout ? layout->tryField("MinimapIconScale") : 0xFFFFFFFFu;
            const int32_t row = dbc->findRecordById(gh->battlefieldMapId());
            if (row >= 0 && field != 0xFFFFFFFFu) scale = dbc->getFloat(static_cast<uint32_t>(row), field);
        }
    }
    lua_pushnumber(L, scale);
    return 1;
}

// PlayerIsPVPInactive(unit) (0x00612e20) → whether the unit carries the
// battleground's Inactive aura (43681): read off the player's own auras, the
// target's, or the aura list kept for a party or raid member.
static int lua_PlayerIsPVPInactive(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: PlayerIsPVPInactive(\"unit\")");
    constexpr uint32_t kInactive = 43681;
    auto* gh = getGameHandler(L);
    bool inactive = false;
    if (gh) {
        std::string uid(lua_tostring(L, 1));
        toLowerInPlace(uid);
        const uint64_t guid = resolveUnitGuid(gh, uid);
        const std::vector<game::AuraSlot>* auras = nullptr;
        if (guid != 0 && guid == gh->getPlayerGuid()) auras = &gh->getPlayerAuras();
        else if (guid != 0 && guid == gh->getTargetGuid()) auras = &gh->getTargetAuras();
        else if (guid != 0) auras = gh->getUnitAuras(guid);
        if (auras)
            for (const auto& a : *auras)
                if (!a.isEmpty() && a.spellId == kInactive) { inactive = true; break; }
    }
    lua_pushboolean(L, inactive ? 1 : 0);
    return 1;
}

// ---- The battlemaster's battleground list ----
//
/// Whether the player's level may enter a battleground (0x0054ba00).
static bool battlegroundCanEnter(game::GameHandler* gh, const game::GameHandler::BattlemasterEntry& bg) {
    namespace rules = game::battleground_rules;
    static std::vector<rules::Bracket> brackets;
    static bool bracketsLoaded = false;
    if (!bracketsLoaded) {
        if (auto* am = gh->services().assetManager; am && am->isInitialized()) {
            bracketsLoaded = true;
            if (auto dbc = am->loadDBC("PvpDifficulty.dbc"); dbc && dbc->isLoaded() && dbc->getFieldCount() >= 5)
                for (uint32_t i = 0; i < dbc->getRecordCount(); ++i)
                    brackets.push_back({dbc->getUInt32(i, 1), dbc->getUInt32(i, 3), dbc->getUInt32(i, 4)});
        }
    }
    if (bg.mapIds.empty() && bg.id != rules::kRandomBattleground) return false;
    return rules::canEnter(bg.id, bg.mapIds.empty() ? 0 : bg.mapIds.front(), gh->getPlayerLevel(), brackets);
}

/// The player's side by its race's faction (0x006d6e90): 0 the Horde's, 1 the
/// Alliance's, -1 neither.
static int playerFactionSide(game::GameHandler* gh) {
    auto races = loadedDBC(gh, "ChrRaces.dbc");
    auto templates = loadedDBC(gh, "FactionTemplate.dbc");
    if (!races || !templates || races->getFieldCount() < 3 || templates->getFieldCount() < 4) return -1;
    const int32_t race = races->findRecordById(gh->getPlayerRace());
    const int32_t faction = race >= 0 ? templates->findRecordById(races->getUInt32(static_cast<uint32_t>(race), 2)) : -1;
    if (faction < 0) return -1;
    const uint32_t group = templates->getUInt32(static_cast<uint32_t>(faction), 3);
    return (group & 4u) != 0 ? 0 : (group & 2u) != 0 ? 1 : -1;
}

// GetBattlefieldInfo() (0x0054d770) → mapName, mapDescription, maxGroup,
//                        canEnter, isHoliday, isRandom
//
// About the battleground the last list was of (0x00bea53c): its name and the
// size of a group it takes, its first map's description for the player's side
// - the panel's text - whether the player's level may enter, whether its
// holiday's world state is set, and whether it is the random one.
static int lua_GetBattlefieldInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    const uint32_t type = currentBattlefieldType(gh);
    const auto* info = type != 0 ? gh->getBattlemasterInfo(type) : nullptr;
    if (!info || info->name.empty()) return 0;
    lua_pushstring(L, info->name.c_str());
    // What Map.dbc says of its first map to the player's side.
    auto maps = loadedDBC(gh, "Map.dbc");
    const int32_t map = maps && !info->mapIds.empty() ? maps->findRecordById(info->mapIds.front()) : -1;
    const int side = playerFactionSide(gh);
    constexpr uint32_t kMapDescription[2] = {23, 40};
    if (map >= 0 && side >= 0 && maps->getFieldCount() > kMapDescription[1])
        lua_pushstring(L, maps->getString(static_cast<uint32_t>(map), kMapDescription[side]).c_str());
    else
        lua_pushnil(L);
    lua_pushnumber(L, info->maxGroupSize);
    luaPushOneOrNil(L, battlegroundCanEnter(gh, *info) ? 1 : 0);
    const bool holiday = info->holidayWorldState != 0 && gh->getWorldState(info->holidayWorldState).value_or(0) != 0;
    luaPushOneOrNil(L, holiday ? 1 : 0);
    luaPushOneOrNil(L, type == game::GameHandler::kRandomBattleground ? 1 : 0);
    return 6;
}

// GetNumBattlegroundTypes() → how many battlegrounds there are to queue for.
//
// This is the PvP frame's own list, not the battlemaster's offering, and it
// comes from BattlemasterList.dbc - which this client already loads. It was
// answering zero from the counting stub, so the list drew no rows, nothing was
// ever assigned frame.BGindex, and the click handler read that field as nil.
//
// Arenas are excluded: they share the table with battlegrounds and are told
// apart by the instance type, so offering them here would queue the player for
// the wrong thing.
static int lua_GetNumBattlegroundTypes(lua_State* L) {
    auto* gh = getGameHandler(L);
    lua_pushnumber(L, gh ? static_cast<double>(gh->getBattlegroundTypes().size()) : 0.0);
    return 1;
}

// GetBattlegroundInfo(index) → localizedName, canEnter, isHoliday, isRandom, id
//
// canEnter is the level range from the row, which is what the client itself
// knows; the server still has the final say when the queue request arrives.
// isHoliday would need the call-to-arms world state, which nothing here parses,
// and claiming a holiday that is not running is worse than not mentioning one.
static int lua_GetBattlegroundInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(luaL_checknumber(L, 1));
    if (!gh) return luaReturnNil(L);
    const auto& list = gh->getBattlegroundTypes();
    if (index < 1 || index > static_cast<int>(list.size())) return luaReturnNil(L);
    const auto& bg = list[static_cast<size_t>(index - 1)];

    constexpr uint32_t kRandomBattleground = game::GameHandler::kRandomBattleground;
    lua_pushstring(L, bg.name.c_str());
    luaPushOneOrNil(L, battlegroundCanEnter(gh, bg) ? 1 : 0);
    // isHoliday: the value of the world state the row names (0x00548d10).
    const bool holiday = bg.holidayWorldState != 0 && gh->getWorldState(bg.holidayWorldState).value_or(0) != 0;
    luaPushOneOrNil(L, holiday ? 1 : 0);
    luaPushOneOrNil(L, bg.id == kRandomBattleground ? 1 : 0); // isRandom (0x0054e010)
    lua_pushnumber(L, bg.id);
    return 5;
}

// RequestBattlegroundInstanceInfo(index) - ask which instances are running.
//
// The reply is SMSG_BATTLEFIELD_LIST, which this client already handled and
// had no way to ask for. The index is a row in the list above, not a
// battleground id, so it is translated before it goes on the wire.
static int lua_RequestBattlegroundInstanceInfo(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: RequestBattlegroundInstanceInfo(index)");   // 0x0054e6d0
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
    if (!gh) return 0;
    const auto& list = gh->getBattlegroundTypes();
    if (index < 1 || index > static_cast<int>(list.size())) return 0;
    gh->requestBattlefieldList(list[static_cast<size_t>(index - 1)].id);
    return 0;
}

// Which instance of a battleground is picked in the list.
//
// Kept here because the pair has to round-trip: the frame highlights the row
// matching what it last set, so a getter that always answered zero left the
// first row highlighted whatever was clicked.
//
// Zero remains the default and still means "first available", which is what
// the server understands as no preference - the list opens on it, and nothing
// here queues for a specific instance regardless. This is the selection the
// interface is showing, not an instruction to the server.
//
// 12340 keeps the instance's number, not the row (0x00bea538): Set stores
// the list's index-th instance id, 0 past it (0x0054bb40, the index rounded);
// Get answers where that instance stands in the list now, from one, 0 where
// it is not in it (0x0054bbd0) - so a new list moves the highlight with the
// instance, or takes it away. The world's reset clears it (0x00528010 ->
// 0x0054ca50), so it lives with the list in the social handler.
static uint32_t& selectedBattlefield(game::GameHandler* gh) {
    static uint32_t none = 0;
    return gh ? gh->selectedBattlefieldRef() : (none = 0);
}

static int lua_GetSelectedBattlefield(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto* list = gh ? gh->lastBattlefieldList() : nullptr;
    int at = 0;
    if (list) {
        for (size_t i = 0; i < list->instanceIds.size(); ++i) {
            if (list->instanceIds[i] == selectedBattlefield(gh)) {
                at = static_cast<int>(i) + 1;
                break;
            }
        }
    }
    lua_pushnumber(L, at);
    return 1;
}

// SetSelectedBattlefield(index) - called unguarded from two places, so it has
// to exist before it has to do anything.
static int lua_SetSelectedBattlefield(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetSelectedBattlefield(index)");   // 0x0054bb40
    auto* gh = getGameHandler(L);
    const auto* list = gh ? gh->lastBattlefieldList() : nullptr;
    const long long index = std::llround(lua_tonumber(L, 1));
    selectedBattlefield(gh) = list && index >= 1 && index <= static_cast<long long>(list->instanceIds.size())
                                ? list->instanceIds[static_cast<size_t>(index - 1)]
                                : 0u;
    return 0;
}

// JoinBattlefield(index, asGroup, isRated) - queue for it.
//
// The index names an instance of the selected battleground, and zero means the
// first available one - which is what both join buttons pass.
//
// The client reads all three of them (0x0054d990 takes arg 1 as a number and
// hands args 2 and 3 over through FUN_00815500(L,2,0) and FUN_00815500(L,3,0)
// to FUN_0054cc70(index - 1, isGroup, isRated)), and the third one is read by
// the queue worker only on the arena path: the worker picks the opcode with
// `(-isArena & 0x6a) + 0x2ee`, so 0x2ee CMSG_BATTLEMASTER_JOIN becomes 0x358
// CMSG_BATTLEMASTER_JOIN_ARENA, and the two packets differ in more than the
// number - the arena one is guid, then a *byte* for the bracket index instead
// of the instance dword, then the group byte, then the rated byte. The worker
// decides it before looking at any argument: the selected type's
// BattlemasterList row (0x00ad3274, by 0x00bea53c), InstanceType (+0x24) == 4.
// JoinBattlefield's refusals before it asks (0x0054cc70): queued as a group,
// a party with more others in it than the battleground's MaxGroupSize, or a
// raid with more members, is ERR_GROUP_JOIN_BATTLEGROUND_TOO_MANY; and a
// battleground - not an arena - is not queued for from inside one
// (ERR_BATTLEGROUND_NOT_IN_BATTLEGROUND).
static bool battlefieldJoinAllowed(game::GameHandler* gh, uint32_t bgTypeId, bool asGroup) {
    const auto* row = gh->getBattlemasterInfo(bgTypeId);
    const bool arena = row && row->instanceType == 4;
    if (asGroup && row) {
        const auto& party = gh->getPartyData();
        const size_t others = game::groupIsRaid(party.groupType) ? 0 : party.members.size();
        const size_t raid = game::groupIsRaid(party.groupType) ? party.members.size() + 1 : 0;
        if (row->maxGroupSize < others || row->maxGroupSize < raid) {
            gh->playGameErrorSound("ERR_GROUP_JOIN_BATTLEGROUND_TOO_MANY");
            gh->addUIError(game::interfaceString("ERR_GROUP_JOIN_BATTLEGROUND_TOO_MANY",
                                                 "Your group has too many players to join this battleground."));
            return false;
        }
    }
    if (!arena && gh->currentMapInstanceType() == 3) {
        gh->playGameErrorSound("ERR_BATTLEGROUND_NOT_IN_BATTLEGROUND");
        gh->addUIError(game::interfaceString("ERR_BATTLEGROUND_NOT_IN_BATTLEGROUND",
                                             "You can't do that in a battleground."));
        return false;
    }
    return true;
}

static int lua_JoinBattlefield(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: JoinBattlefield(index)");   // 0x0054d990
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const int index = static_cast<int>(std::llround(lua_tonumber(L, 1)));   // ROUND, 0x0054d990
    const bool asGroup = luaClientSwitchArg(L, 2, false);

    const uint32_t bgTypeId = currentBattlefieldType(gh);   // 0x00bea53c
    if (bgTypeId == 0) {
        LOG_WARNING("JoinBattlefield: no battleground has been listed, so there is "
                    "nothing to queue for");
        return 0;
    }

    // The battlemaster the list came from (0x00bea568), none for the panel's.
    const auto* list = gh->lastBattlefieldList();
    const uint64_t battlemaster = list ? list->battlemasterGuid : 0;

    // The instance (0x0054cc70): entry index - 1 of the last list (0x00bea5c4,
    // count 0x00bea5c0), and only while that list came from a battlemaster -
    // with the PvP panel's own list (guid 0) it is always 0, first available.
    uint32_t instanceId = 0;
    if (list && battlemaster != 0 && index > 0 && index <= static_cast<int>(list->instanceIds.size()))
        instanceId = list->instanceIds[static_cast<size_t>(index) - 1];
    // An arena (BattlemasterList InstanceType 4, the record 0x0054cc70 reads
    // by 0x00bea53c): CMSG_BATTLEMASTER_JOIN_ARENA with index - 1 as the
    // bracket byte (ArenaFrame passes selection - 3 for a skirmish,
    // selection with 1, 1 for a rated match) and the third argument as the
    // rated byte (T467).
    if (const auto* row = gh->getBattlemasterInfo(bgTypeId); row && row->instanceType == 4) {
        const bool rated = luaClientSwitchArg(L, 3, false);
        const auto bracket = static_cast<uint8_t>(index - 1);
        LOG_WARNING("CMSG_BATTLEMASTER_JOIN_ARENA: bracket=", static_cast<int>(bracket), " asGroup=", asGroup,
                    " rated=", rated, " battlemaster=0x", std::hex, battlemaster, std::dec);
        if (battlefieldJoinAllowed(gh, bgTypeId, asGroup)) gh->joinArena(battlemaster, bgTypeId, bracket, asGroup, rated);
        return 0;
    }
    LOG_WARNING("CMSG_BATTLEMASTER_JOIN: bgTypeId=", bgTypeId, " instance=", instanceId,
             " asGroup=", asGroup, " battlemaster=0x", std::hex, battlemaster, std::dec);
    if (battlefieldJoinAllowed(gh, bgTypeId, asGroup))
        gh->joinBattlefield(battlemaster, bgTypeId, instanceId, asGroup);
    return 0;
}

// GetLFGCompletionReward() →
//   name, typeID, textureFilename, moneyBase, moneyVar, experienceBase,
//   experienceVar, numStrangers, numRewards
//
// What a finished dungeon finder run paid out, from SMSG_LFG_PLAYER_REWARD.
//
// The alert frame does not test the six counts, it does arithmetic with
// them -
//
//     local moneyAmount = moneyBase + moneyVar * numStrangers
//
// so 12340 answers either nothing (no reward yet, or no LFGDungeons row for
// the dungeon done) or all nine.
//
// The variable halves and numStrangers are SMSG_LFG_PLAYER_REWARD's
// (0x0055bdc0 case 0x1ff -> 0x00acdc24..34).
static int lua_GetLFGCompletionReward(lua_State* L) {
    auto* gh = getGameHandler(L);
    const game::LfgCompletionReward* r = gh ? &gh->getLfgCompletionReward() : nullptr;
    // 0x00557e40: nothing at all before a reward came, or for a slot that
    // names no LFGDungeons row; else the row's name, type and texture, the
    // base and per-stranger money and experience, the strangers and the
    // items.
    if (!r || !r->valid || r->dungeonId == 0) return 0;
    // The dungeon finished, not the random entry queued for: the toast names
    // the instance the player actually walked out of.
    const game::LfgDungeon* d = nullptr;
    for (const auto& e : gh->getLfgDungeons()) {
        if (e.id == r->dungeonId) { d = &e; break; }
    }
    // No row for the slot (0x00ad4050..0x00ad404c bounds, an empty entry):
    // nothing at all, as before a reward - not nine values with nil names.
    if (!d) return 0;
    // Pushed once each and in order, rather than an if/else per slot: two
    // pushes on one line read as two return values to anything counting them,
    // this file's own return-order sweep included.
    // The row's strings as they stand (+4, +0x30). The texture is appended to
    // "Interface\\LFGFrame\\LFGIcon-" by the frame, so it is the bare suffix
    // out of LFGDungeons.dbc and not a path.
    lua_pushstring(L, d->name.c_str());                                        // 1
    lua_pushinteger(L, static_cast<lua_Integer>(d->typeId));                   // 2 (+0x28)
    lua_pushstring(L, d->texture.c_str());                                     // 3
    lua_pushnumber(L, static_cast<double>(static_cast<int32_t>(r->money)));    // 4: moneyBase
    lua_pushnumber(L, static_cast<double>(static_cast<int32_t>(r->varMoney))); // 5: moneyVar
    lua_pushnumber(L, static_cast<double>(static_cast<int32_t>(r->xp)));       // 6: experienceBase
    lua_pushnumber(L, static_cast<double>(static_cast<int32_t>(r->varXp)));    // 7: experienceVar
    lua_pushnumber(L, static_cast<double>(r->strangers));                      // 8: numStrangers
    lua_pushnumber(L, static_cast<double>(r->items.size()));  // 9: numRewards
    return 9;
}

// GetLFGCompletionRewardItem(index) → texturePath, quantity
//
// One-based, and the index runs over the rewards the call above counted. The
// texture is the item's own icon, which is where the display id in the packet
// earns its place - the reward can name an item the bags have never held and
// so have no cached query behind it.
static int lua_GetLFGCompletionRewardItem(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetLFGCompletionRewardItem(index)");   // 0x00557f70
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
    const game::LfgCompletionReward* r = gh ? &gh->getLfgCompletionReward() : nullptr;
    // Nothing at all past the list (0x00557f70 walks it and returns 0).
    if (!r || !r->valid || index < 1 ||
        index > static_cast<int>(r->items.size())) {
        return 0;
    }
    const auto& item = r->items[static_cast<size_t>(index) - 1];
    const std::string icon = gh->getItemIconPath(item.displayId);
    if (!icon.empty()) lua_pushstring(L, icon.c_str()); else lua_pushnil(L);
    lua_pushnumber(L, static_cast<double>(item.count));
    return 2;
}

// RunMacroText(body) - run a macro body, one command per line.
//
// The same path the action bar takes for a macro button, so a macro run from a
// party frame's click behaves as one run from the bar: /stopmacro is honoured,
// and each line goes through the slash dispatch rather than being sent as chat.
static int lua_RunMacroText(lua_State* L) {
    auto* svc = getLuaServices(L);
    const char* body = luaL_optstring(L, 1, "");
    // 0x00566400 -> 0x00564db0, which asks the taint check (kind 3): a
    // macro is never run by insecure code.
    if (!taint::allowed(L, 3)) return 0;
    if (svc && svc->runMacroText && body && *body) {
        // A macro of its own, no saved one, with the button it was given.
        RunningMacroScope running(0, lua_isstring(L, 2) ? lua_tostring(L, 2) : nullptr);
        svc->runMacroText(body);
    }
    return 0;
}

// RunMacro(id or name) - run a saved macro by which one it is.
static int lua_RunMacro(lua_State* L) {
    auto* svc = getLuaServices(L);
    auto* gh = getGameHandler(L);
    if (!svc || !svc->runMacroText || !gh) return 0;
    if (!taint::allowed(L, 3)) return 0;   // 0x00566e80 -> 0x00564db0
    const uint32_t macroId = macroIdArg(L, 1);
    if (macroId == 0) return 0;
    const std::string body = gh->getMacroText(macroId);
    if (!body.empty()) {
        // 0x00566e80 hands 0x00564db0 the second argument as the button the
        // macro runs with, for GetRunningMacroButton.
        RunningMacroScope running(static_cast<int>(macroId),
                                  lua_isstring(L, 2) ? lua_tostring(L, 2) : nullptr);
        svc->runMacroText(body);
    }
    return 0;
}

// GetRunningMacro() → index of the saved macro running now, or nil
// (0x00564c10). Nil inside RunMacroText, whose macro is no saved one.
static int lua_GetRunningMacro(lua_State* L) {
    const RunningMacro& m = runningMacro();
    auto* gh = getGameHandler(L);
    if (m.running && m.index > 0 && gh)
        lua_pushnumber(L, game::macro_list::indexOf(gh->macroList(), static_cast<uint32_t>(m.index)));
    else lua_pushnil(L);
    return 1;
}

// GetRunningMacroButton() → the button the running macro, or the CLICK binding
// being pressed, was run with (0x00564c70 answers 0x00beaf48), or nil.
static int lua_GetRunningMacroButton(lua_State* L) {
    const RunningMacro& m = runningMacro();
    if (m.hasButton) lua_pushstring(L, m.button.c_str());
    else lua_pushnil(L);
    return 1;
}

// TriggerTutorial(id) - show one of the interface's tutorial pop-outs.
//
// The server keeps which have been seen (SMSG_TUTORIAL_FLAGS); one not yet
// triggered pops out through TUTORIAL_TRIGGER (game/tutorials.hpp).
static int lua_TriggerTutorial(lua_State* L) {
    // 0x005308d0 -> 0x00530840.
    const int id = tutorialArg(L);
    if (auto* gh = getGameHandler(L); gh && id >= 0) gh->triggerTutorial(static_cast<uint32_t>(id));
    return 0;
}

// Quit() - leave the game, as the game menu's Exit button does.
//
// The same path /exit takes: a clean logout that ends the process rather than
// dropping to character select.
static int lua_Quit(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (gh) {
        gh->requestLogout(/*exitAfterLogout=*/true);
        return 0;
    }
    // No handler to route through - the login screen, or before one exists.
    // Exit Game still has to exit; returning here left the button inert.
    if (auto* svc = getLuaServices(L); svc && svc->quitApplication) {
        svc->quitApplication();
    }
    return 0;
}

/// ForceQuit() / ForceLogout() - leave now rather than after the timer.
///
/// QUIT's OnAccept calls the first (the popup's "exit now").
///
/// 12340: ForceQuit (0x00510a00 -> 0x004033c0(0)) ends the process at once,
/// no packet; ForceLogout (0x005109f0 -> 0x006b21f0 -> 0x006b1930(0, 1))
/// sends an empty CMSG_PLAYER_LOGOUT, pending logout or not, and starts no
/// logout of its own.
static int lua_ForceQuit(lua_State* L) {
    if (auto* svc = getLuaServices(L); svc && svc->quitApplication) svc->quitApplication();
    return 0;
}

static int lua_ForceLogout(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh || game::wireOpcode(game::Opcode::CMSG_PLAYER_LOGOUT) == 0xFFFF) return 0;
    network::Packet packet(game::wireOpcode(game::Opcode::CMSG_PLAYER_LOGOUT));
    gh->sendInterfaceRequest(packet);
    return 0;
}

// ReloadUI() - rebuild the interface, as /reload does.
//
// Only asks. The reload shuts this Lua state down and builds a new one, and
// every caller is inside it: a static popup's OnAccept after a setting that
// needs one, or /reload typed at the interface rather than at the client's own
// command handler. Doing the work here would free the state mid-call.
static int lua_ReloadUI(lua_State* L) {
    // 0x005222e0: insecure code reloads only inside a hardware event.
    if (!taint::allowedInHardwareEvent(L)) return 0;
    auto* svc = getLuaServices(L);
    if (svc && svc->requestReloadUI) svc->requestReloadUI();
    return 0;
}

// WoweeSettingList() - every client setting FrameXML has no control for.
//
// Answers an array of { key, label, kind, min, max, step, category }, from the
// one schema in ui/settings_schema.hpp. The Wowee options category is built
// from this rather than written out in Lua, so adding a setting is a row in the
// schema and nothing else.
// A string global's text, or "" where it is not a string: the interface's
// GlobalStrings, for the settings the original client has an option for.
static std::string globalStringText(lua_State* L, const char* name) {
    lua_getglobal(L, name);
    std::string text = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    return text;
}

static int lua_WoweeSettingList(lua_State* L) {
    std::size_t count = 0;
    const auto* schema = ui::clientSettingsSchema(count);
    auto* svc = getLuaServices(L);
    // The words in the client's language: German for a German client, with
    // the interface's own GlobalStrings text for the options the original
    // client has; the schema's English otherwise.
    const auto* profile = svc && svc->expansionRegistry ? svc->expansionRegistry->getActive() : nullptr;
    const bool german = profile && ui::settingsLocaleGerman(profile->locale);
    const ui::GlobalStringLookup globals = [L](const char* name) { return globalStringText(L, name); };
    lua_newtable(L);
    for (std::size_t i = 0; i < count; ++i) {
        const auto& d = schema[i];
        const ui::SettingText text = ui::settingText(d, german, globals);
        lua_newtable(L);
        lua_pushstring(L, d.key);      lua_setfield(L, -2, "key");
        lua_pushstring(L, text.label.c_str()); lua_setfield(L, -2, "label");
        lua_pushstring(L, d.kind == ui::SettingKind::Bool  ? "bool"
                        : d.kind == ui::SettingKind::Int   ? "int"
                        : d.kind == ui::SettingKind::Enum  ? "enum"
                                                           : "float");
        lua_setfield(L, -2, "kind");
        lua_pushnumber(L, d.minValue); lua_setfield(L, -2, "min");
        lua_pushnumber(L, d.maxValue); lua_setfield(L, -2, "max");
        lua_pushnumber(L, d.step);     lua_setfield(L, -2, "step");
        // category and section stay the schema's: they name the panels'
        // frames and group the rows. What a person reads is beside them.
        lua_pushstring(L, d.category); lua_setfield(L, -2, "category");
        lua_pushstring(L, d.section);  lua_setfield(L, -2, "section");
        lua_pushstring(L, text.category.c_str()); lua_setfield(L, -2, "categorylabel");
        lua_pushstring(L, text.section.c_str());  lua_setfield(L, -2, "sectionlabel");
        lua_pushstring(L, text.tooltip.c_str());  lua_setfield(L, -2, "tooltip");
        lua_pushstring(L, text.choices.c_str());  lua_setfield(L, -2, "choices");
        lua_pushnumber(L, d.defaultValue); lua_setfield(L, -2, "default");
        lua_pushstring(L, d.enabledWhen);  lua_setfield(L, -2, "enabledwhen");
        lua_pushstring(L, d.store);        lua_setfield(L, -2, "store");
        // What the ray traced lighting makes of it while it is on, where it
        // makes it moot (rayTracingIgnoredReason); absent otherwise.
        if (const char* moot = ui::rayTracingIgnoredText(d.key, german)) {
            lua_pushstring(L, moot);
            lua_setfield(L, -2, "rtignored");
        }
        // Why this device cannot use it, where it cannot; absent otherwise.
        if (svc && svc->settingUnavailable) {
            const std::string why = svc->settingUnavailable(d.key);
            if (!why.empty()) {
                lua_pushstring(L, why.c_str());
                lua_setfield(L, -2, "unavailable");
            }
        }
        lua_rawseti(L, -2, static_cast<int>(i) + 1);
    }
    return 1;
}

// WoweeVersion() - what this client calls itself, and when it was built.
//
// The same string the login screen shows. Here so the options panel can say it
// without the version being written out a second time in Lua, where it would go
// stale the first time a tag was cut.
static int lua_WoweeVersion(lua_State* L) {
    lua_pushstring(L, core::kVersionString);
    return 1;
}

// WoweeOpenURL(url) -> true when the browser was asked.
//
// The same opener a chat link uses, checks and all: http(s) only, safe ASCII
// only, and no shell anywhere in it. The About box is the caller this was
// added for, and its address is checked like any other.
static int lua_WoweeOpenURL(lua_State* L) {
    const char* url = luaL_checkstring(L, 1);
    lua_pushboolean(L, core::openExternalUrl(url ? url : "") ? 1 : 0);
    return 1;
}

// The schema row behind a key, or nullptr.
static const ui::SettingDesc* schemaRow(const std::string& key) {
    std::size_t count = 0;
    const auto* schema = ui::clientSettingsSchema(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (key == schema[i].key) return &schema[i];
    }
    return nullptr;
}

static std::vector<std::string> splitBar(const char* text) {
    std::vector<std::string> out;
    std::string all = text ? text : "";
    for (std::size_t at = 0; ; ) {
        const std::size_t bar = all.find('|', at);
        out.push_back(all.substr(at, bar == std::string::npos ? bar : bar - at));
        if (bar == std::string::npos) break;
        at = bar + 1;
    }
    return out;
}

// One Lua global called with the arguments already pushed, its one result
// left as a string. Empty when the global is not a function or raised.
static std::string callGlobal(lua_State* L, const char* name, int nargs) {
    // The function has to sit under its arguments.
    lua_getglobal(L, name);
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1 + nargs);
        return {};
    }
    lua_insert(L, -(nargs + 1));
    std::string out;
    if (lua_pcall(L, nargs, 1, 0) == 0) {
        if (lua_isboolean(L, -1)) out = lua_toboolean(L, -1) ? "1" : "0";
        else if (const char* text = lua_tostring(L, -1)) out = text;
    } else {
        LOG_WARNING("Setting store: ", name, " raised: ",
                    lua_tostring(L, -1) ? lua_tostring(L, -1) : "?");
    }
    lua_pop(L, 1);
    return out;
}

// A row on a store - see SettingDesc::store - read in the units its control
// shows: the index of its choice for an enum with `values`, the raw text
// otherwise. What the game's own control read.
static std::string readStoredSetting(lua_State* L, const ui::SettingDesc& row) {
    const std::string store = row.store;
    std::string raw;
    if (store.rfind("cvar:", 0) == 0) {
        lua_pushstring(L, store.c_str() + 5);
        raw = callGlobal(L, "GetCVar", 1);
    } else if (store.rfind("click:", 0) == 0) {
        lua_pushstring(L, store.c_str() + 6);
        raw = callGlobal(L, "GetModifiedClick", 1);
    } else if (store.rfind("lua:", 0) == 0) {
        const std::string spec = store.substr(4);
        raw = callGlobal(L, spec.substr(0, spec.find('|')).c_str(), 0);
    }
    if (row.values[0] == '\0') return raw;
    const auto values = splitBar(row.values);
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (values[i] == raw) return std::to_string(i);
    }
    return ui::settingNumberText(row.defaultValue);
}

// And written, the way the control wrote it: the CVar, then the global the
// interface reads and the refresh that shows it, from `after` with the new
// value in `v`.
static void writeStoredSetting(lua_State* L, const ui::SettingDesc& row, const std::string& value) {
    std::string stored = value;
    if (row.values[0] != '\0') {
        const auto values = splitBar(row.values);
        const int last = static_cast<int>(values.size()) - 1;
        const int index = std::clamp(static_cast<int>(std::atof(value.c_str()) + 0.5), 0, last);
        stored = values[static_cast<std::size_t>(index)];
    }
    const std::string store = row.store;
    if (store.rfind("cvar:", 0) == 0) {
        lua_pushstring(L, store.c_str() + 5);
        lua_pushstring(L, stored.c_str());
        // The third argument is what the change is announced as, and without
        // one the write is silent: the binary fires CVAR_UPDATE only for a
        // SetCVar that was given that argument. A panel of the interface's
        // chooses it from its own settings table; this window is not one of
        // those panels, so it chooses it here, from the pairs the interface
        // declares (cvarLabelFor). A row whose CVar nobody announces is a row
        // whose change only the `after` chunk below can make visible.
        lua_pushstring(L, cvarLabelFor(store.c_str() + 5).c_str());
        callGlobal(L, "SetCVar", 3);
    } else if (store.rfind("click:", 0) == 0) {
        lua_pushstring(L, store.c_str() + 6);
        lua_pushstring(L, stored.c_str());
        callGlobal(L, "SetModifiedClick", 2);
    } else if (store.rfind("lua:", 0) == 0) {
        const std::string spec = store.substr(4);
        const std::size_t bar = spec.find('|');
        if (bar != std::string::npos) {
            lua_pushboolean(L, stored != "0" ? 1 : 0);
            callGlobal(L, spec.substr(bar + 1).c_str(), 1);
        }
    }
    if (row.after[0] == '\0') return;
    std::string quoted = "\"";
    for (char c : stored) {
        if (c == '\\' || c == '"') quoted += '\\';
        quoted += c;
    }
    quoted += '"';
    const std::string chunk = "local v = " + quoted + "\n" + row.after;
    if (luaL_loadstring(L, chunk.c_str()) != 0 || lua_pcall(L, 0, 0, 0) != 0) {
        LOG_WARNING("Setting '", row.key, "': after-write Lua failed: ",
                    lua_tostring(L, -1) ? lua_tostring(L, -1) : "?");
        lua_pop(L, 1);
    }
}

// WoweeGetSetting(key) / WoweeSetSetting(key, value) - the values behind that
// list. Strings both ways, as a CVar is. A row on a store is answered from
// the store; the rest from the client's own fields.
static int lua_WoweeGetSetting(lua_State* L) {
    const char* key = luaL_checkstring(L, 1);
    if (const auto* row = schemaRow(key); row && row->store[0] != '\0') {
        lua_pushstring(L, readStoredSetting(L, *row).c_str());
        return 1;
    }
    auto* svc = getLuaServices(L);
    if (svc && svc->getClientSetting) {
        lua_pushstring(L, svc->getClientSetting(key).c_str());
        return 1;
    }
    return luaReturnNil(L);
}

static int lua_WoweeSetSetting(lua_State* L) {
    const char* key = luaL_checkstring(L, 1);
    std::string value;
    if (lua_isboolean(L, 2)) value = lua_toboolean(L, 2) ? "1" : "0";
    else if (lua_isstring(L, 2) || lua_isnumber(L, 2)) value = lua_tostring(L, 2);
    else value = "0";
    if (const auto* row = schemaRow(key); row && row->store[0] != '\0') {
        writeStoredSetting(L, *row, value);
        return 0;
    }
    if (auto* svc = getLuaServices(L); svc && svc->setClientSetting) {
        svc->setClientSetting(key, value);
    }
    return 0;
}

// WoweeSaveVariables() - write the loaded addons' SavedVariables out now.
//
// WoW writes them at logout and so does this client, which is enough for a
// client that is only ever exited tidily. This one is killed, rebuilt under
// itself and crashed in a renderer under development, and each of those loses
// whatever the player set that session - a bag window dragged somewhere is back
// where it was on the next start, which reads as "it does not remember".
//
// So an addon with something worth keeping says so, and it is on disk before
// the next thing happens. The CVar file beside it is written the same way and
// for the same reason.
static int lua_WoweeSaveVariables(lua_State* L) {
    if (auto* svc = getLuaServices(L); svc && svc->saveAddOnVariables) {
        svc->saveAddOnVariables();
    }
    return 0;
}

// WoweeShowSettings(tab) - open this client's settings window.
//
// FrameXML's game menu has Video, Sound and Interface buttons, and the frames
// they open are shells in this shim: InterfaceOptionsFrame exists so addons can
// register panels against it, and nothing draws it. The settings themselves -
// sixty-odd of them - are in this client's own window, so the menu's buttons
// come here instead of opening an empty frame.
//
// The tab name is optional and matches the window's own tab labels.
static int lua_WoweeShowSettings(lua_State* L) {
    auto* svc = getLuaServices(L);
    const char* tab = lua_isstring(L, 1) ? lua_tostring(L, 1) : nullptr;
    if (svc && svc->openSettings) svc->openSettings(tab ? tab : "");
    return 0;
}

// GetGamma() / SetGamma(value) - screen brightness, as the video options mean
// it. One is neutral. Backed by the client's own brightness setting, so the
// two sliders move together instead of disagreeing.
static int lua_GetGamma(lua_State* L) {
    auto* svc = getLuaServices(L);
    lua_pushnumber(L, (svc && svc->getGamma) ? svc->getGamma() : 1.0);
    return 1;
}

static int lua_SetGamma(lua_State* L) {
    // 0x0054ea90: a number or the usage line.
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetGamma(value)");
    auto* svc = getLuaServices(L);
    if (svc && svc->setGamma) svc->setGamma(static_cast<float>(lua_tonumber(L, 1)));
    return 0;
}

// GetVideoCaps() →
//   anisotropic, pixelShaders, vertexShaders, trilinear, buffering,
//   maxAnisotropy, hardwareCursor
//
// Everything here runs on Vulkan, so the capability questions all answer yes -
// they were written for a Direct3D 9 client that could genuinely lack them.
// maxAnisotropy is the one real number, and sixteen is the ceiling every
// device this client will start on supports; the options panel uses it only to
// bound its own dropdown.
/// Terrain texture detail, as the video panel's TerrainDetail slider sets it.
///
/// Both halves were missing, and the slider reads its own value on every
/// refresh of the panel - `self.GetCurrentValue = function (self) return
/// GetTerrainMip(); end` - so opening Video Options called nil, and moving the
/// slider called nil again.
///
/// Held rather than applied: nothing in the terrain renderer takes a mip bias
/// yet. The slider works and remembers where it was put, which is the whole of
/// what the panel can observe, and a value is here for the renderer to read
/// when it grows one.
// The client keeps it as the shadowLevel CVar, the other way up: GetTerrainMip
// (0x0054eb10) is 1 - shadowLevel, and SetTerrainMip (0x0054eb40) a number,
// truncated, or the usage line, stored as 1 - value.
static int lua_GetTerrainMip(lua_State* L) {
    lua_pushnumber(L, 1.0 - static_cast<double>(static_cast<int>(cvarNumber(L, "shadowLevel"))));
    return 1;
}

static int lua_SetTerrainMip(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetTerrainMip(value)");
    setCVarText(L, "shadowLevel", std::to_string(1 - static_cast<int>(lua_tonumber(L, 1))));
    return 0;
}

static int lua_GetVideoCaps(lua_State* L) {
    luaPushOneOrNil(L, 1);   // 1: anisotropic
    luaPushOneOrNil(L, 1);   // 2: pixelShaders
    luaPushOneOrNil(L, 1);   // 3: vertexShaders
    luaPushOneOrNil(L, 1);   // 4: trilinear
    luaPushOneOrNil(L, 1);   // 5: buffering
    lua_pushnumber(L, 16);   // 6: maxAnisotropy
    luaPushOneOrNil(L, 1);   // 7: hardwareCursor
    return 7;
}

// GetCVarMin/GetCVarMax("cvar") (0x00514d40, 0x00514e30): a number for
// the two CVars the client bounds here - farclip 177 to 1277, and
// extShadowQuality from 0 to the highest level the card does - nil for any
// other. The highest shadow level is the last of the four this renderer has.
static int cvarBoundArg(lua_State* L, const char* usage) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "%s", usage);
    const char* name = lua_tostring(L, 1);
    if (sameTypeName(name, "farclip")) return 1;
    if (sameTypeName(name, "extShadowQuality")) return 2;
    return 0;
}
static int lua_GetCVarMin(lua_State* L) {
    switch (cvarBoundArg(L, "Usage: GetCVarMin(\"cvar\")")) {
        case 1: lua_pushnumber(L, 177); return 1;
        case 2: lua_pushnumber(L, 0); return 1;
        default: return luaReturnNil(L);
    }
}
static int lua_GetCVarMax(lua_State* L) {
    switch (cvarBoundArg(L, "Usage: GetCVarMax(\"cvar\")")) {
        case 1: lua_pushnumber(L, 1277); return 1;
        case 2: lua_pushnumber(L, 4); return 1;
        default: return luaReturnNil(L);
    }
}

// ---- Voice chat ----
//
// There is no voice chat in this client and no plan for one. These are answered
// rather than left missing because the panels that ask are otherwise perfectly
// usable: the audio options page reads the microphone level from an OnUpdate,
// so one absent global there raises every frame the page is open.
// IsVoiceChatAllowedByServer (0x004fccb0): 1 while the realm's last
// SMSG_VOICE_CHAT_STATUS allowed voice (0x00bcf004), else nil.
static int lua_IsVoiceChatAllowedByServer(lua_State* L) {
    auto* gh = getGameHandler(L);
    luaPushOneOrNil(L, gh && gh->isVoiceChatAllowedByServer() ? 1 : 0);
    return 1;
}
// Numbers, 0 with nothing looped back (0x00985e00, 0x00985e30).
static int lua_VoiceChat_IsRecordingLoopbackSound(lua_State* L) { lua_pushnumber(L, 0); return 1; }
static int lua_VoiceChat_IsPlayingLoopbackSound(lua_State* L) { lua_pushnumber(L, 0); return 1; }
static int lua_VoiceChat_GetCurrentMicrophoneSignalLevel(lua_State* L) { lua_pushnumber(L, 0); return 1; }

// GetVoiceSessionInfo(session) → name, active (0x007db0b0): a session number of 0 - 31 not
// among the sessions (0x00d31aa0, none without voice chat) is one nil;
// anything else nothing.
static int lua_GetVoiceSessionInfo(lua_State* L) {
    if (!lua_isnumber(L, 1)) return 0;
    const int32_t n = luaToClientInt(L, 1);
    if (n < 0 || n >= 0x20) return 0;
    lua_pushnil(L);
    return 1;
}

// GetNumVoiceSessionMembersBySessionID(session) (0x007db370): the members of
// that session, and nothing for one that is not there - every one here.
static int lua_GetNumVoiceSessionMembersBySessionID(lua_State* L) {
    (void)L;
    return 0;
}

// GetMuteStatus(unit [, channel]) (0x004fcdf0): nothing without a unit name
// (lua_isstring), else nil - no voice session holds anyone (0x00c79f98).
static int lua_VoiceUnitStatus(lua_State* L) {
    if (!lua_isstring(L, 1)) return 0;
    lua_pushnil(L);
    return 1;
}

// GetVoiceStatus(unit [, channel]) (0x007db8d0): nothing without a string;
// the name is resolved by 0x004fb580 - a player name the client's name table
// holds (0x0066ffe0 over 0x00c5d938, any case), else a unit token
// (0x0060abf0) - and one that names nobody is nothing as well; anyone else
// nil, as no voice session holds anyone. WoWee's name table is its name cache.
static int lua_GetVoiceStatus(lua_State* L) {
    if (!lua_isstring(L, 1)) return 0;
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    std::string asked = lua_tostring(L, 1);
    toLowerInPlace(asked);
    bool named = false;
    for (const auto& [guid, name] : gh->getPlayerNameCache()) {
        std::string lower = name;
        toLowerInPlace(lower);
        if (guid != 0 && !lower.empty() && lower == asked) { named = true; break; }
    }
    if (!named && resolveUnitGuid(gh, asked) == 0) return 0;
    lua_pushnil(L);
    return 1;
}

// GetVoiceSessionMemberInfoBySessionID(session, member) (0x007deef0): a
// member of one of the voice sessions (0x00d31aa0), of which there are none
// without voice chat - nothing, as for a session that is not there.
static int lua_GetVoiceSessionMemberInfoBySessionID(lua_State* L) {
    (void)L;
    return 0;
}

// SetActiveVoiceChannel(displayIndex) (0x00500ae0). 0 leaves the active one -
// none here, so display 1 (0x00b743cc + 1) - and says so with
// CHANNEL_VOICE_UPDATE; another index makes that channel active only where it
// has voice on (+0x14 of its display row), which none has.
static int lua_SetActiveVoiceChannel(lua_State* L) {
    if (!lua_isnumber(L, 1)) return 0;
    if (static_cast<int>(lua_tonumber(L, 1)) != 0) return 0;
    if (auto* gh = getGameHandler(L)) gh->fireAddonEvent("CHANNEL_VOICE_UPDATE", {"1"});
    return 0;
}

// ChannelVoiceOn("channel") / ChannelVoiceOff("channel") (0x004fea70,
// 0x004fea90 -> 0x004fe460): CMSG_CHANNEL_VOICE_ON or _OFF with the channel's
// name - a number names the channel joined at it, and none sends nothing.
template <bool On>
static int lua_ChannelVoice(lua_State* L) {
    if (!lua_isstring(L, 1))
        return luaL_error(L, On ? "Usage: ChannelVoiceOn(\"channel\")"
                                : "Usage: ChannelVoiceOff(\"channel\")");
    std::string name = lua_tostring(L, 1);
    auto* gh = getGameHandler(L);
    if (!gh || name.empty()) return 0;
    if (const int number = std::atoi(name.c_str()); number != 0) {
        const auto& joined = gh->getJoinedChannels();
        if (number < 0 || static_cast<size_t>(number) > joined.size()) return 0;
        name = joined[static_cast<size_t>(number) - 1];
    }
    gh->sendChannelVoice(name, On);
    return 0;
}

// DisplayChannelVoiceOn(displayIndex) / DisplayChannelVoiceOff(displayIndex)
// (0x004feab0, 0x004fead0 -> 0x004fe530): the same for the channel on that
// row of the channel list; a row that is not a channel sends nothing.
template <bool On>
static int lua_DisplayChannelVoice(lua_State* L) {
    if (!lua_isnumber(L, 1))
        return luaL_error(L, On ? "Usage: DisplayChannelVoiceOn(\"displayIndex\")"
                                : "Usage: DisplayChannelVoiceOff(\"displayIndex\")");
    const auto index = std::llround(lua_tonumber(L, 1));
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    if (const auto* slot = displayChannelSlot(gh, index)) gh->sendChannelVoice(slot->name, On);
    return 0;
}

// VoiceChat_RecordLoopbackSound(seconds) / VoiceChat_PlayLoopbackSound()
// (0x00985d60, 0x00985de0): nothing without the voice sound system
// (0x00878cc0), which this client does not start.
static int lua_VoiceChat_RecordLoopbackSound(lua_State* L) {
    if (!lua_isnumber(L, 1))
        return luaL_error(L, "Usage: VoiceChat_RecordLoopbackSound(MaxRecordTimeInSeconds)");
    return 0;
}
static int lua_VoiceChat_PlayLoopbackSound(lua_State* L) {
    (void)L;
    return 0;
}

// RequestRaidInfo() - ask the server for saved instance lockouts. The reply is
// SMSG_RAID_INSTANCE_INFO, which the client already parses for
// GetSavedInstanceInfo; nothing was asking for it.
static int lua_RequestRaidInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (gh) gh->requestRaidInfo();
    return 0;
}

// CanShowAchievementUI() → whether the achievement panel may open
static int lua_CanShowAchievementUI(lua_State* L) {
    // 0x005b0ce0: whether the achievement data has come.
    auto* gh = getGameHandler(L);
    lua_pushboolean(L, gh && gh->achievementDataReceived() ? 1 : 0);
    return 1;
}

// GetAddOnMemoryUsage(index) → kilobytes, and UpdateAddOnMemoryUsage() to
// refresh them
//
// Zero rather than nothing. The performance bar's tooltip adds these up -
// `totalMem = totalMem + mem` for every addon loaded - and nil there is an
// error, on an interface element that is drawn by default. Nothing here
// measures per-addon memory, and zero is what an unmeasured addon costs as far
// as this client knows.
/// What UpdateAddOnMemoryUsage last counted, in bytes by taint (the list at
/// global state +0x58 in the client).
static std::unordered_map<int, size_t>& addonMemoryByTaint() {
    static std::unordered_map<int, size_t> bytes;
    return bytes;
}

// UpdateAddOnMemoryUsage() (0x00511510 -> 0x0085b4e0): every Lua object is
// charged to the addon whose code made it, by the taint it carries; secure
// (Blizzard) objects to no one.
static int lua_UpdateAddOnMemoryUsage(lua_State* L) {
    auto& bytes = addonMemoryByTaint();
    for (auto& [taint, n] : bytes) n = 0;
    lua_taintedsizes(L, [](void* ud, int taint, size_t n) {
        (*static_cast<std::unordered_map<int, size_t>*>(ud))[taint] += n;
    }, &bytes);
    return 0;
}

// GetAddOnMemoryUsage(index or "name") (0x00511530): the addon's share of the
// last count, in kilobytes.
static int lua_GetAddOnMemoryUsage(lua_State* L) {
    const std::string name = addonNameArg(L, 1, "Usage: GetAddOnMemoryUsage(index or \"name\")");
    const auto& bytes = addonMemoryByTaint();
    const auto it = name.empty() ? bytes.end() : bytes.find(taint::intern(name));
    lua_pushnumber(L, it == bytes.end() ? 0.0 : static_cast<double>(it->second) / 1024.0);
    return 1;
}

// IsXPUserDisabled() → whether the player has turned experience off
//
// Nothing here can turn it off, so this is a definite no rather than an absent
// answer - the reputation panel reads it to decide whether to offer the bar.
static int lua_IsXPUserDisabled(lua_State* L) {
    // PLAYER_FLAGS_NO_XP_GAIN (0x02000000), nothing without a player
    // (0x00614140).
    auto* gh = getGameHandler(L);
    const auto me = gh ? gh->getEntityManager().getEntity(gh->getPlayerGuid()) : nullptr;
    if (!me) return 0;
    lua_pushboolean(L, (me->getField(game::fieldIndex(game::UF::PLAYER_FLAGS)) & 0x02000000u) ? 1 : 0);
    return 1;
}

/// The node at a one-based place in the flight map's list, or 0 for no such node.
static uint32_t taxiNodeAt(game::GameHandler* gh, int index) {
    const game::TaxiMapNode* node = gh ? gh->getTaxiMap().at(index) : nullptr;
    return node ? node->id : 0;
}

/// One end of one leg of a flight, as a fraction of the map.
///
/// `End` is 0 for the leg's start and 1 for its finish; `Horizontal` picks x
/// over y. Four names, one body - they differ only in which number they read.
template <int End, bool Horizontal>
static int lua_TaxiLegCoord(lua_State* L) {
    auto* gh = getGameHandler(L);
    const uint32_t dest = taxiNodeAt(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
    const int hop = static_cast<int>(luaL_optnumber(L, 2, 0));
    if (dest == 0 || hop < 1 || !gh) { lua_pushnumber(L, 0); return 1; }

    const auto route = gh->getTaxiRouteTo(dest);
    // Hop N runs from route[N-1] to route[N], so the last hop is size-1.
    if (hop >= static_cast<int>(route.size())) { lua_pushnumber(L, 0); return 1; }

    const auto [u, v] = gh->taxiLegPosition(route[static_cast<size_t>(hop - 1 + End)]);
    lua_pushnumber(L, Horizontal ? u : v);
    return 1;
}

/// The hops of the route the flight map is drawing lines for.
///
/// TaxiNodeSetCurrent names the node the player is hovering, and the frame then
/// asks for each leg of the journey to it in turn. Kept here rather than asked
/// for again per leg because getTaxiRouteTo searches, and the frame asks for the
/// same route once per hop and again for every line it draws.
static std::vector<uint32_t>& taxiRouteShown() {
    static std::vector<uint32_t> route;
    return route;
}

void registerSystemLuaAPI(lua_State* L) {
    game::chat_channels::displayIndexHook = &channelDisplayIndexOf;
    // Before any binding is registered, so the first GetCVar of the run - which
    // happens while a panel is being built - sees what the player last set.
    loadStoredCVars();
    loadInterfaceState();
    static const struct { const char* name; lua_CFunction func; } api[] = {
                {"Screenshot",               lua_Screenshot},
                {"CameraZoomIn",             lua_CameraZoom<1>},
                {"CameraZoomOut",            lua_CameraZoom<-1>},
                // The same two functions under the vehicle's binding names
                // (0x006018a0, 0x006018b0 jump to 0x006017e0, 0x00601840).
                {"VehicleCameraZoomIn",      lua_CameraZoom<1>},
                {"VehicleCameraZoomOut",     lua_CameraZoom<-1>},
                {"SetView",                  lua_SetView},
                {"SaveView",                 lua_SaveView},
                {"ResetView",                lua_ResetView},
                {"NextView",                 lua_StepView<1>},
                {"PrevView",                 lua_StepView<-1>},
                {"FlipCameraYaw",            lua_FlipCameraYaw},
                {"WoweeSetCamera",           lua_WoweeSetCamera},
                {"GetFarclip",               lua_GetFarclip},
                {"SetFarclip",               lua_SetFarclip},
                {"GetTexLodBias",            lua_GetTexLodBias},
                {"SetTexLodBias",            lua_SetTexLodBias},
                {"GetBaseMip",               lua_GetBaseMip},
                {"SetBaseMip",               lua_SetBaseMip},
                {"GetWaterDetail",           lua_GetWaterDetail},
                {"SetWaterDetail",           lua_SetWaterDetail},
                {"MoveViewInStart",          lua_MoveViewStart<0>},
                {"MoveViewInStop",           lua_MoveViewStop<0>},
                {"MoveViewOutStart",         lua_MoveViewStart<1>},
                {"MoveViewOutStop",          lua_MoveViewStop<1>},
                {"MoveViewLeftStart",        lua_MoveViewStart<2>},
                {"MoveViewLeftStop",         lua_MoveViewStop<2>},
                {"MoveViewRightStart",       lua_MoveViewStart<3>},
                {"MoveViewRightStop",        lua_MoveViewStop<3>},
                {"MoveViewUpStart",          lua_MoveViewStart<4>},
                {"MoveViewUpStop",           lua_MoveViewStop<4>},
                {"MoveViewDownStart",        lua_MoveViewStart<5>},
                {"MoveViewDownStop",         lua_MoveViewStop<5>},
                {"ToggleAutoRun",            lua_ToggleAutoRun},
                {"ToggleRun",                lua_ToggleRun},
                {"JumpOrAscendStart",        lua_JumpOrAscendStart},
                {"TurnLeftStart",            lua_BindingTurn<-1, true>},
                {"TurnLeftStop",             lua_BindingTurn<-1, false>},
                {"TurnRightStart",           lua_BindingTurn<1, true>},
                {"TurnRightStop",            lua_BindingTurn<1, false>},
                {"MoveForwardStart",  lua_BindingControl<rendering::CameraController::kControlForward, true>},
                {"MoveForwardStop",   lua_BindingControl<rendering::CameraController::kControlForward, false>},
                {"MoveBackwardStart", lua_BindingControl<rendering::CameraController::kControlBackward, true>},
                {"MoveBackwardStop",  lua_BindingControl<rendering::CameraController::kControlBackward, false>},
                {"StrafeLeftStart",   lua_BindingControl<rendering::CameraController::kControlStrafeLeft, true>},
                {"StrafeLeftStop",    lua_BindingControl<rendering::CameraController::kControlStrafeLeft, false>},
                {"StrafeRightStart",  lua_BindingControl<rendering::CameraController::kControlStrafeRight, true>},
                {"StrafeRightStop",   lua_BindingControl<rendering::CameraController::kControlStrafeRight, false>},
                {"AscendStop",        lua_BindingControl<rendering::CameraController::kControlAscend, false>},
                {"DescendStop",       lua_BindingControl<rendering::CameraController::kControlDescend, false>},
                {"SitStandOrDescendStart", lua_SitStandOrDescendStart},
                {"MouselookStart",    lua_BindingControl<CC::kControlMouselook, true, false>},
                {"MouselookStop",     lua_BindingControl<CC::kControlMouselook, false, false>},
                {"IsMouselooking",    lua_IsMouselooking},
                {"MoveAndSteerStart", lua_BindingControl<kMoveAndSteer, true>},
                {"MoveAndSteerStop",  lua_BindingControl<kMoveAndSteer, false>},
                {"PitchUpStart",      lua_BindingControl<CC::kControlPitchUp, true>},
                {"PitchUpStop",       lua_BindingControl<CC::kControlPitchUp, false>},
                {"PitchDownStart",    lua_BindingControl<CC::kControlPitchDown, true>},
                {"PitchDownStop",     lua_BindingControl<CC::kControlPitchDown, false>},
                {"WoweeShowSettings",        lua_WoweeShowSettings},
                {"WoweeSettingList",         lua_WoweeSettingList},
                {"WoweeVersion",             lua_WoweeVersion},
                {"WoweeOpenURL",             lua_WoweeOpenURL},
                {"WoweeGetSetting",          lua_WoweeGetSetting},
                {"WoweeSetSetting",          lua_WoweeSetSetting},
                {"WoweeSaveVariables",       lua_WoweeSaveVariables},
                {"HasLFGRestrictions",       lua_HasLFGRestrictions},
                {"GetLFGProposal",           lua_GetLFGProposal},
                {"GetLFGInfoServer",         lua_GetLFGInfoServer},
                {"GetLFGRoleUpdate",         lua_GetLFGRoleUpdate},
                {"GetLFGRoleUpdateMember",   lua_GetLFGRoleUpdateMember},
                {"GetAllowLowLevelRaid",     lua_GetAllowLowLevelRaid},
                {"SetAllowLowLevelRaid",     lua_SetAllowLowLevelRaid},
                {"GetTaxiBenchmarkMode",     lua_GetTaxiBenchmarkMode},
                {"OpeningCinematic",         lua_OpeningCinematic},
                {"OpenTrainer",              lua_OpenTrainer},
                {"CanMapChangeDifficulty",   lua_CanMapChangeDifficulty},
                {"GetGMTicketCategories",    lua_GetGMTicketCategories},
                {"GetAchievementNumRewards", lua_GetAchievementNumRewards},
                {"GetAchievementReward",     lua_GetAchievementReward},
                {"GetNumPetitionItems",      lua_GetNumPetitionItems},
                {"IsListedInLFR",            lua_IsListedInLFR},
                {"IsPartyLFG",               lua_IsPartyLFG},
                {"GetLFGDeserterExpiration", lua_GetLFGDeserterExpiration},
                {"GetLFGRandomCooldownExpiration", lua_GetLFGRandomCooldownExpiration},
                {"RefreshLFGList",           lua_RefreshLFGList},
                {"GetTrackedAchievements",   lua_GetTrackedAchievements},
                {"RequestRaidInfo",          lua_RequestRaidInfo},
                {"IsPVPTimerRunning",        lua_IsPVPTimerRunning},
                {"GetPVPTimer",              lua_GetPVPTimer},
                {"GetCurrentArenaSeason",    lua_GetCurrentArenaSeason},
                {"GetPVPRankProgress",       lua_GetPVPRankProgress},
                {"ArenaTeamRoster",              lua_ArenaTeamRoster},
                {"GetArenaTeamRosterInfo",       lua_GetArenaTeamRosterInfo},
                // How many rows that reader has. Unbound, so opening a team's
                // details called a nil global and raised before the first row
                // was read - the reader beside it worked the whole time.
                //
                // GetNumArenaTeamMembers(team [, showOffline]) (0x005a2930):
                // with offline members hidden and showOffline not asked for,
                // only the online - who are the first rows then.
                {"GetNumArenaTeamMembers", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) {
                return luaL_error(L, "Usage: GetNumArenaTeamMembers(team [,showOffline])");
            }
            auto* gh = getGameHandler(L);
            const uint32_t teamId =
                arenaTeamIdAtIndex(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
            const auto* roster = (gh && teamId) ? gh->getArenaTeamRoster(teamId) : nullptr;
            size_t count = 0;
            if (roster) {
                if (!gh->arenaRosterShowOffline() && !luaClientSwitchArg(L, 2, false)) {
                    for (const auto& m : roster->members) count += m.online ? 1 : 0;
                } else {
                    count = roster->members.size();
                }
            }
            lua_pushnumber(L, static_cast<lua_Number>(count));
            return 1;
        }},
                // GetBattlefieldArenaFaction() (0x0054a280): 1 when the arena
                // side byte of the battle under way is set, otherwise nil.
                {"GetBattlefieldArenaFaction", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh && gh->battlefieldArenaFaction() != 0) lua_pushnumber(L, 1);
            else lua_pushnil(L);
            return 1;
        }},
                // Get/SetArenaTeamRosterShowOffline (0x005a2a00, 0x005a35e0).
                {"GetArenaTeamRosterShowOffline", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh || gh->arenaRosterShowOffline()) lua_pushnumber(L, 1);
            else lua_pushnil(L);
            return 1;
        }},
                {"SetArenaTeamRosterShowOffline", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) {
                gh->setArenaRosterShowOffline(luaClientSwitchArg(L, 1, true));
            }
            return 0;
        }},
                // GetArenaTeamGdfInfo(team, index) (0x005a3260): the two
                // floats the roster carried for that member, nil and nil past
                // the end of it.
                {"GetArenaTeamGdfInfo", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2)) {
                return luaL_error(L, "Usage: GetArenaTeamGdfInfo(team, index)");
            }
            auto* gh = getGameHandler(L);
            const int team = static_cast<int>(lua_tonumber(L, 1));
            const int member = static_cast<int>(lua_tonumber(L, 2));
            const uint32_t teamId = (team >= 1 && team <= 3) ? arenaTeamIdAtIndex(gh, team) : 0;
            const auto* roster = (gh && teamId) ? gh->getArenaTeamRoster(teamId) : nullptr;
            if (!roster || member < 1 || member > static_cast<int>(roster->members.size())) {
                lua_pushnil(L);
                lua_pushnil(L);
                return 2;
            }
            const auto& m = roster->members[static_cast<size_t>(member) - 1];
            lua_pushnumber(L, m.gdfValue1);
            lua_pushnumber(L, m.gdfValue2);
            return 2;
        }},
                // SortArenaTeamRoster(column) - the details frame's column
                // headers. Unbound, every one of them raised on click.
                {"SortArenaTeamRoster", [](lua_State* L) -> int {
            // 0x005a3490
            if (!lua_isstring(L, 1))
                return luaL_error(L, "Usgae: SortArenaTeamRoster(\"type\")");
            auto* gh = getGameHandler(L);
            const char* key = luaL_optstring(L, 1, "");
            if (gh && key) gh->sortArenaTeamRosters(key);
            return 0;
        }},
                {"GetArenaTeamRosterSelection",  lua_GetArenaTeamRosterSelection},
                {"SetArenaTeamRosterSelection",  lua_SetArenaTeamRosterSelection},
                {"CloseArenaTeamRoster",         lua_CloseArenaTeamRoster},
                {"IsArenaTeamCaptain",           lua_IsArenaTeamCaptain},
                {"CloseBattlefield",             lua_CloseBattlefield},
                {"CanExitVehicle",               lua_CanExitVehicle},
                {"IsUsingVehicleControls",       lua_IsUsingVehicleControls},
                {"CanSwitchVehicleSeats",        lua_CanSwitchVehicleSeats},
                {"VehiclePrevSeat",              lua_VehiclePrevSeat},
                {"VehicleNextSeat",              lua_VehicleNextSeat},
                {"IsVehicleAimAngleAdjustable",  lua_IsVehicleAimAngleAdjustable},
                {"IsVehicleAimPowerAdjustable",  lua_IsVehicleAimPowerAdjustable},
                {"VehicleAimGetAngle",           lua_VehicleAimGetAngle},
                {"VehicleAimSetNormPower",       lua_VehicleAimSetNormPower},
                {"VehicleAimIncrement",          lua_VehicleAimIncrement},
                {"VehicleAimDecrement",          lua_VehicleAimDecrement},
                {"VehicleAimRequestAngle",       lua_VehicleAimRequestAngle},
                {"VehicleAimRequestNormAngle",   lua_VehicleAimRequestNormAngle},
                {"HasKey",                       lua_HasKey},
                {"GetArenaTeam",             lua_GetArenaTeam},
                {"GetRandomBGHonorCurrencyBonuses",  lua_GetRandomBGHonorCurrencyBonuses},
                {"GetHolidayBGHonorCurrencyBonuses", lua_GetHolidayBGHonorCurrencyBonuses},
                {"GetBattlefieldInstanceInfo",       lua_GetBattlefieldInstanceInfo},
                {"GetNumBattlefields",       lua_GetNumBattlefields},
                // SortBGList() (0x0054c9f0): the battleground list put back in
                // the client's order, so a holiday that started since the list
                // was built moves up. PVPBattlegroundFrame_OnShow calls it.
                {"SortBGList", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) {
                gh->getBattlegroundTypes();
                gh->sortBattlegroundTypes();
            }
            return 0;
        }},
                // How many papers the compose frame offers. That is Stationery
                // .dbc filtered by the client's own rule - the row whose flag
                // says no paper need be bought, plus every row whose item is
                // lying about in the bags - so the count is that list's length
                // and nothing else.
                //
                // It used to answer one: the plain parchment. A popup with
                // nothing in it cannot be clicked, and SendMailFrame_CanSend
                // will not enable the Send button until a paper is picked, so
                // the honest zero at the time was what stopped letters going
                // out at all. See InventoryHandler::stationeryOptions.
                {"GetNumStationeries",       [](lua_State* L) -> int {
                    auto* gh = getGameHandler(L);
                    auto* inv = gh ? gh->getInventoryHandler() : nullptr;
                    const size_t count = inv ? inv->stationeryOptions().size() : 0;
                    lua_pushnumber(L, static_cast<lua_Number>(count));
                    return 1;
                }},
                // GetNumMutes used to answer zero here, because the ignore tab's
                // update reads it on a line of its own with nothing guarding it
                // and an unbound global took the whole tab with it. The real
                // count is bound in the social table, where the rest of the mute
                // list is - and this table registers after that one, so leaving
                // the stub here would have hidden it again.
                {"IsInLFGDungeon",           lua_IsInLFGDungeon},
                {"LFGTeleport",              lua_LFGTeleport},
                {"IsBattlefieldArena",       lua_IsBattlefieldArena},
                {"IsActiveBattlefieldArena", lua_IsActiveBattlefieldArena},
                {"CanHearthAndResurrectFromArea", lua_CanHearthAndResurrectFromArea},
                {"HearthAndResurrectFromArea", lua_HearthAndResurrectFromArea},
                // The Recruit-a-Friend level grant LEVEL_GRANT_PROPOSED offers:
                // accepted (0x00523360) or let go (0x00517d20).
                {"AcceptLevelGrant", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->acceptLevelGrant();
            return 0;
        }},
                {"DeclineLevelGrant", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->declineLevelGrant();
            return 0;
        }},
                {"GetWorldPVPQueueStatus",   lua_GetWorldPVPQueueStatus},
                {"LeaveBattlefield",         lua_LeaveBattlefield},
                {"CreateWorldMapArrowFrame",   lua_CreateWorldMapArrowFrame},
                {"ShowWorldMapArrowFrame",     lua_ShowWorldMapArrowFrame},
                {"PositionWorldMapArrowFrame", lua_PositionWorldMapArrowFrame},
                {"InitWorldMapPing",           lua_InitWorldMapPing},
                {"CreateMiniWorldMapArrowFrame",   lua_CreateMiniWorldMapArrowFrame},
                {"PositionMiniWorldMapArrowFrame", lua_PositionMiniWorldMapArrowFrame},
                {"ShowMiniWorldMapArrowFrame",     lua_ShowMiniWorldMapArrowFrame},
                {"GetBattlefieldMapIconScale",     lua_GetBattlefieldMapIconScale},
                {"PlayerIsPVPInactive",            lua_PlayerIsPVPInactive},
                {"CombatTextSetActiveUnit",        lua_CombatTextSetActiveUnit},
                {"CombatLogGetNumEntries",         lua_CombatLogGetNumEntries},
                {"CombatLogGetCurrentEntry",       lua_CombatLogGetCurrentEntry},
                {"CombatLogAdvanceEntry",          lua_CombatLogAdvanceEntry},
                // How long combat log entries are kept: the CVar
                // combatLogRetentionTime, 300 seconds by default (0x0074d9e0,
                // 0x0074d5b0 sets it).
                {"CombatLogGetRetentionTime", [](lua_State* L) -> int {
            lua_pushnumber(L, std::atoi(storedCVarValue("combatlogretentiontime", "300").c_str()));
            return 1;
        }},
                {"CombatLogSetRetentionTime", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: CombatLogSetRetentionTime(seconds)");
            const std::string value = std::to_string(static_cast<int>(lua_tonumber(L, 1)));
            auto& stored = cvarStore()["combatlogretentiontime"];
            if (stored != value) {
                stored = value;
                saveStoredCVars();
            }
            return 0;
        }},
                {"CombatLogClearEntries",          lua_CombatLogClearEntries},
                {"CombatLogSetCurrentEntry",       lua_CombatLogSetCurrentEntry},
                {"CombatLogAddFilter",             lua_CombatLogAddFilter},
                {"CombatLogResetFilter",           lua_CombatLogResetFilter},
                {"GetBattlefieldInfo",       lua_GetBattlefieldInfo},
                {"SetSelectedBattlefield",   lua_SetSelectedBattlefield},
                {"GetSelectedBattlefield",   lua_GetSelectedBattlefield},
                {"JoinBattlefield",          lua_JoinBattlefield},
                {"GetLFGCompletionReward",     lua_GetLFGCompletionReward},
                {"GetLFGCompletionRewardItem", lua_GetLFGCompletionRewardItem},
                {"RunMacroText",             lua_RunMacroText},
                // This client's own slash commands, for the bootstrap chunk
                // that puts them into SlashCmdList. Not WoW API - the names
                // are prefixed so nothing in FrameXML can collide with them.
                {"__WoweeClientCommandNames", [](lua_State* L) -> int {
            auto* svc = getLuaServices(L);
            lua_newtable(L);
            if (!svc || !svc->clientChatCommandNames) return 1;
            int i = 1;
            for (const auto& name : svc->clientChatCommandNames()) {
                lua_pushstring(L, name.c_str());
                lua_rawseti(L, -2, i++);
            }
            return 1; }},
                {"__WoweeRunClientCommand", [](lua_State* L) -> int {
            auto* svc = getLuaServices(L);
            const char* alias = luaL_optstring(L, 1, "");
            const char* args  = luaL_optstring(L, 2, "");
            bool ok = false;
            if (svc && svc->runClientChatCommand && alias && *alias)
                ok = svc->runClientChatCommand(alias, args);
            lua_pushboolean(L, ok ? 1 : 0);
            return 1; }},
                {"RunMacro",                 lua_RunMacro},
                {"GetRunningMacro",          lua_GetRunningMacro},
                {"GetRunningMacroButton",    lua_GetRunningMacroButton},
                {"TriggerTutorial",          lua_TriggerTutorial},
                {"Quit",                     lua_Quit},
                {"ForceQuit",                lua_ForceQuit},
                {"ForceLogout",              lua_ForceLogout},
                {"ReloadUI",                 lua_ReloadUI},
                {"GetGamma",                 lua_GetGamma},
                {"GetTerrainMip",            lua_GetTerrainMip},
                {"SetTerrainMip",            lua_SetTerrainMip},
                {"SetGamma",                 lua_SetGamma},
                {"GetVideoCaps",             lua_GetVideoCaps},
                {"GetCVarMin",               lua_GetCVarMin},
                {"GetCVarMax",               lua_GetCVarMax},
                {"IsVoiceChatAllowedByServer", lua_IsVoiceChatAllowedByServer},
                {"VoiceChat_IsRecordingLoopbackSound", lua_VoiceChat_IsRecordingLoopbackSound},
                {"VoiceChat_IsPlayingLoopbackSound",   lua_VoiceChat_IsPlayingLoopbackSound},
                {"VoiceChat_GetCurrentMicrophoneSignalLevel", lua_VoiceChat_GetCurrentMicrophoneSignalLevel},
                {"GetVoiceSessionInfo",      lua_GetVoiceSessionInfo},
                {"GetNumVoiceSessionMembersBySessionID", lua_GetNumVoiceSessionMembersBySessionID},
                {"GetVoiceSessionMemberInfoBySessionID", lua_GetVoiceSessionMemberInfoBySessionID},
                {"SetActiveVoiceChannel",    lua_SetActiveVoiceChannel},
                {"ChannelVoiceOn",           lua_ChannelVoice<true>},
                {"ChannelVoiceOff",          lua_ChannelVoice<false>},
                {"DisplayChannelVoiceOn",    lua_DisplayChannelVoice<true>},
                {"DisplayChannelVoiceOff",   lua_DisplayChannelVoice<false>},
                {"VoiceChat_RecordLoopbackSound", lua_VoiceChat_RecordLoopbackSound},
                {"VoiceChat_PlayLoopbackSound",   lua_VoiceChat_PlayLoopbackSound},
                {"CanShowAchievementUI",     lua_CanShowAchievementUI},
                {"IsXPUserDisabled",         lua_IsXPUserDisabled},
                {"GetAddOnMemoryUsage",      lua_GetAddOnMemoryUsage},
                {"UpdateAddOnMemoryUsage",   lua_UpdateAddOnMemoryUsage},
                {"RunScript",                lua_RunScript},
                {"IsMouseButtonDown",        lua_IsMouseButtonDown},
                {"GetCVarDefault",           lua_GetCVarDefault},
                {"GetCVarInfo",              lua_GetCVarInfo},
                {"GetCVarAbsoluteMin",       lua_GetCVarAbsoluteMin},
                {"GetCVarAbsoluteMax",       lua_GetCVarAbsoluteMax},
                {"RegisterCVar",             lua_RegisterCVar},
                {"IsAddOnLoaded",            lua_IsAddOnLoaded},
                {"LoadAddOn",                lua_LoadAddOn},
                {"UIParentLoadAddOn",        lua_LoadAddOn},
                // This is the whole of whether the achievement micro button is
                // clickable: mainmenubarmicrobuttons.lua disables it unless
                // this and CanShowAchievementUI both answer yes, and the other
                // already did. A flat false left the button greyed out while
                // the client knew exactly which achievements were earned.
                {"HasCompletedAnyAchievement", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, gh && !gh->getEarnedAchievements().empty() ? 1 : 0);
            return 1;
        }},
                // GetMovieResolution() (0x004dd610): the width read out of
                // gxResolution's "WxH" - which here is the window's.
                {"GetMovieResolution", [](lua_State* L) -> int {
            auto* svc = getLuaServices(L);
            auto* win = svc ? svc->window : nullptr;
            lua_pushnumber(L, win ? win->getWidth() : 1920);
            return 1;
        }},
                // SetEuropeanNumbers([on]) (0x00510de0 -> 0x0084f010): on by
                // default; "%F" then writes a comma (lstrlib.c).
                {"SetEuropeanNumbers", [](lua_State* L) -> int {
            luaStr_decimalcomma = luaClientSwitchArg(L, 1, true) ? 1 : 0;
            return 0;
        }},
                // SetLayoutMode([mode]) (0x0050f8f0): the frame manager's layout
                // mode, 1 when none is given. Kept; nothing here lays out by it.
                {"SetLayoutMode", [](lua_State* L) -> int {
            layoutMode() = lua_isnumber(L, 1) ? luaToClientInt(L, 1) : 1;
            return 0;
        }},
                // SetConsoleKey(key) (0x0050f990) names the key that opens the
                // developer console. This client has no console to open.
                {"SetConsoleKey", lua_ReturnNothing},
                // UploadSettings() and DownloadSettings() (0x006b9c60,
                // 0x006b9ca0) push the account data that has changed to the
                // server, or ask for what it holds. This client keeps its
                // settings locally and has no server copy to sync.
                {"UploadSettings",   lua_ReturnNothing},
                {"DownloadSettings", lua_ReturnNothing},
                // PlayDance(name) (0x005761f0 -> 0x00576100): a dance from the
                // dance studio's own cache, sent as opcode 1099. That studio
                // and its dances were never shipped, so no name finds one; the
                // usage error is the client's.
                {"PlayDance", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: PlayDance(\"dance name\")");
            return 0;
        }},
                // The pitch keys' control bits (0x005fc8e0 -> 0x005fa170,
                // 0x400 and 0x800): the mover pitches up or down at its
                // pitch rate while one is held (0x005fb1a0).
                {"VehicleAimUpStart", [](lua_State* L) -> int {
            if (!taint::allowed(L, 0)) return 0;   // as the pitch keys
            if (auto* gh = getGameHandler(L)) gh->setVehicleAimKey(true, true);
            return 0;
        }},
                {"VehicleAimUpStop", [](lua_State* L) -> int {
            if (!taint::allowed(L, 0)) return 0;   // as the pitch keys
            if (auto* gh = getGameHandler(L)) gh->setVehicleAimKey(true, false);
            return 0;
        }},
                {"VehicleAimDownStart", [](lua_State* L) -> int {
            if (!taint::allowed(L, 0)) return 0;   // as the pitch keys
            if (auto* gh = getGameHandler(L)) gh->setVehicleAimKey(false, true);
            return 0;
        }},
                {"VehicleAimDownStop", [](lua_State* L) -> int {
            if (!taint::allowed(L, 0)) return 0;   // as the pitch keys
            if (auto* gh = getGameHandler(L)) gh->setVehicleAimKey(false, false);
            return 0;
        }},
                // CMSG_REQUEST_VEHICLE_EXIT where the player's seat lets it
                // out, Flags 0x2000000 (0x005fb660 -> 0x0074c7f0); else the
                // error SPELL_FAILED_CANT_DO_THAT_RIGHT_NOW (0x005216f0).
                {"VehicleExit", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            if (playerVehicleSeatHasFlag(gh, 0x2000000)) {
                gh->sendRequestVehicleExit();
                return 0;
            }
            lua_getglobal(L, "SPELL_FAILED_CANT_DO_THAT_RIGHT_NOW");
            const char* text = lua_tostring(L, -1);
            gh->addUIError(text ? text : "You can't do that right now.");
            lua_pop(L, 1);
            return 0;
        }},
                {"VehicleAimGetNormAngle",   lua_VehicleAimGetNormAngle},
                {"VehicleAimGetNormPower",   lua_VehicleAimGetNormPower},
                {"GetMapInfo",               lua_GetMapInfo},
                {"GetExpansionLevel",        lua_GetExpansionLevel},
                // The difficulty the player is set to, which this client is
                // told by SMSG_INSTANCE_DIFFICULTY and kept answering as one.
                // A dropdown reading a constant shows the wrong tick and, worse,
                // sends a change nobody asked for when the menu is opened.
                // The wire counts difficulties from zero and the interface from
                // one: DUNGEON_DIFFICULTY_NORMAL is 0 on AzerothCore, and the
                // popup checks its menu entry with `GetDungeonDifficulty() ==
                // index`, index being the 1-based row. Answering the stored
                // value straight made Heroic read as Normal - `d ? d : 1` turns
                // both 0 and 1 into 1 - so the tick sat on the wrong row and
                // unitpopup's `GetDungeonDifficulty() == 1` heroic-lockout
                // check was true inside a heroic.
                //
                // GetDungeonDifficulty (0x00515790): the dungeon difficulty in
                // force and the player's own, from MSG_SET_DUNGEON_DIFFICULTY -
                // not the instance's, which GetInstanceInfo answers.
                {"GetDungeonDifficulty", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const auto dungeon = gh ? gh->getDungeonDifficulty() : std::pair<uint32_t, uint32_t>{0, 0};
            lua_pushnumber(L, dungeon.first + 1u);
            lua_pushnumber(L, dungeon.second + 1u);
            return 2;
        }},
                // GetRaidDifficulty (0x00515810): the raid difficulty in
                // force and the player's own, from MSG_SET_RAID_DIFFICULTY.
                {"GetRaidDifficulty", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const auto raid = gh ? gh->getRaidDifficulty() : std::pair<uint32_t, uint32_t>{0, 0};
            lua_pushnumber(L, raid.first + 1u);
            lua_pushnumber(L, raid.second + 1u);
            return 2;
        }},
                // GetChatTypeIndex("type") (0x004feee0): where the chat type
                // stands in the client's own table (0x009fa558, copied at
                // 0x00500000), counting from 1 and matched in any case;
                // CHANNEL1 - CHANNEL10 come after it from 63, and anything
                // else is 0. It answered 1 for every type.
                {"GetChatTypeIndex", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetChatTypeIndex(type)");
            std::string type = lua_tostring(L, 1);
            for (auto& c : type) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            const auto& kChatTypes = game::chat_log::kTypeNames;
            for (size_t i = 0; i < kChatTypes.size(); ++i) {
                if (type == kChatTypes[i]) { lua_pushnumber(L, static_cast<double>(i + 1)); return 1; }
            }
            for (int n = 1; n <= 10; ++n) {
                if (type == "CHANNEL" + std::to_string(n)) { lua_pushnumber(L, 62 + n); return 1; }
            }
            lua_pushnumber(L, 0);
            return 1;
        }},
                {"GetDefaultLanguage",       lua_GetDefaultLanguage},
                {"GetWeaponEnchantInfo",     lua_GetWeaponEnchantInfo},
                // The PvP reclaim timer, which this client already tracks.
                // Stubbed to zero this read as "reclaim now" and made the
                // delay text on FrameXML's corpse prompt always empty.
                {"GetCorpseRecoveryDelay", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // 0x00516280: whole seconds, the milliseconds left divided down.
            lua_pushnumber(L, gh ? std::floor(gh->getCorpseReclaimDelaySec()) : 0.0);
            return 1;
        }},
                // Which party slot holds the leader, in the same 1-to-4
                // ordering resolveUnitGuid gives "party1".."party4": members
                // other than the player, in order. Zero means the player leads
                // it, which is what WoW answers and what the crown reads as
                // "not on this frame".
                //
                // A constant zero meant PartyMemberFrame_UpdateLeader hid the
                // icon on every frame it ran for, so no party ever showed who
                // was leading it - while partyData has carried leaderGuid all
                // along.
                {"GetPartyLeaderIndex", [](lua_State* L) -> int {
            // 0x0052c270: 0x00acc6c4 + 1, the leader's place among the four
            // party slots (0x00bd1948) as 0x0052bc80 finds it, -1 when the
            // leader is in none - the player, or in a raid another subgroup.
            // Every other member was counted, so a raid leader outside the
            // player's subgroup answered a place past 4.
            // Kept: 12340's emptier (0x0052d6e0) leaves 0, so after a group
            // it answers 1; this answers 0 without a group.
            auto* gh = getGameHandler(L);
            if (!gh) { lua_pushnumber(L, 0); return 1; }
            const auto& pd = gh->getPartyData();
            if (pd.leaderGuid != 0) {
                for (int slot = 1; slot <= 4; ++slot) {
                    if (game::partySlotGuid(pd, gh->getPlayerGuid(), slot) == pd.leaderGuid) {
                        lua_pushnumber(L, slot);
                        return 1;
                    }
                }
            }
            lua_pushnumber(L, 0);
            return 1;
        }},
                // How many of the five arena opponent slots are filled - which the
                // client answers as a prefix, not a tally: 0x0054a2c0 takes its
                // number from 0x00549630, a walk that stops at the first slot whose
                // opponent pair (0x00be9f48) and pet pair (0x00be9ef8) are both
                // empty, the owner pair not counted. Both consumers then use it as
                // an index into "ArenaEnemyFrame"..N, so the frame the watch list
                // and the enemy background anchor under is the last one the panel
                // has rather than the highest one with a unit in it. Arena rosters
                // are filled as opponents come into sight (arenaRoster_, which also
                // names them arena1..5 / arenapet1..5 for resolveUnit), and this
                // answered zero outside an arena as much as inside one - which hid
                // the enemy background and left the watch frame under the minimap
                // cluster in a fight where the panel was up.
                {"GetNumArenaOpponents", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, static_cast<double>(gh ? gh->arenaRoster().numOpponents() : 0));
            return 1;
        }},
                {"GetCurrentMultisampleFormat", lua_GetCurrentMultisampleFormat},
                // These hand back a list, not a value: the caller walks it with
                // select("#", ...) and reads it in groups. One number makes the
                // loop run once against nils, which is worse than an empty
                // list - for anything returning a list, nothing is the right
                // way to say there is none.
                // The anti-aliasing dropdown, which used to be left empty on
                // the argument that offering modes was worse than offering
                // none. Empty was worse than either: UIDropDownMenu_Refresh
                // walks the shared DropDownList1 buttons, so a dropdown that
                // adds none of its own reads whichever list was built last and
                // takes its text. Multisampling showed "1280x720 (Wide)",
                // copied from the Resolution dropdown three controls away.
                //
                // The four modes are real and are the same four this client's
                // own panel offers, so choosing one applies it. MSAA is moot
                // while FSR is upscaling - which is why the client's own combo
                // disables itself there - but the choice is still recorded and
                // still takes effect when FSR is off, which is what that combo
                // does with it too.
                {"GetMultisampleFormats",    lua_GetMultisampleFormats},
                {"GetRefreshRates",          lua_GetRefreshRates},
                // ---- The options panels behind the game menu ----
                //
                // Every reader here was bound and none of the writers were, so
                // opening Video or Sound and touching anything raised. The
                // panels sit one click inside the game menu, which is a handed-
                // over element, and none of their files was scanned by the
                // readiness report until the question "which FrameXML files
                // does no element reach" was asked.
                //
                // The answers are shaped by what the readers already say.
                // GetScreenResolutions offers exactly one mode -- the window
                // this client is already in -- and GetMultisampleFormats offers
                // none, so choosing from either list can only ever re-choose
                // what is set. These accept the call and change nothing, which
                // is the truth rather than a stub.
                {"SetScreenResolution",      lua_SetScreenResolution},
                {"SetMultisampleFormat",     lua_SetMultisampleFormat},
                // Resolution and windowed mode are settable now, so this one
                // has something to put back and does not do it. Left rather
                // than guessed: the defaults live as function-local constants
                // in the settings panel, and a Restore that picks its own would
                // disagree with the Defaults button beside it.
                {"RestoreVideoResolutionDefaults", lua_ReturnNothing},
                {"RestoreVideoEffectsDefaults",    lua_ReturnNothing},
                {"RestoreVideoStereoDefaults",     lua_ReturnNothing},
                // Applying video settings restarts the graphics device on the
                // real client. This one applies what it can as it goes and has
                // no device to tear down.
                // RestartGx() - apply the display CVars marked `restart`.
                //
                // The video panel writes every changed CVar and then, if any of
                // them wanted it, restarts the device once so they take effect
                // together; gxWindow is one of those, so the SetCVar that
                // precedes this is deliberately not where the change lands.
                // A no-op here meant ticking Windowed wrote a value and left
                // the window exactly as it was.
                //
                // Only gxWindow is acted on. gxResolution is a dropdown whose
                // value format has not been read off the control here, and a
                // resolution applied from a misread string is a window nobody
                // can put back.
                {"RestartGx", [](lua_State* L) -> int {
            auto* svc = getLuaServices(L);
            if (!svc || !svc->setFullscreen) return 0;
            lua_getglobal(L, "GetCVar");
            lua_pushstring(L, "gxWindow");
            if (lua_pcall(L, 1, 1, 0) != 0) { lua_pop(L, 1); return 0; }
            const char* windowed = lua_tostring(L, -1);
            const bool wantFullscreen = windowed && std::string(windowed) == "0";
            lua_pop(L, 1);
            svc->setFullscreen(wantFullscreen);
            return 0;
        }},
                {"Sound_GameSystem_RestartSoundSystem", lua_ReturnNothing},
                // A separate render scale for the player model, which this
                // client does not have. False disables the control rather than
                // leaving it offering something that would do nothing.
                {"IsPlayerResolutionAvailable", luaReturnNil},
                // Which extra action bars are shown. FrameXML draws the bars
                // and MultiActionBar_Update decides from the SHOW_MULTI_ACTIONBAR_*
                // globals, which are CVars and persist on their own - so the
                // C-side toggle this mirrors has nothing left to do here.
                // Set/GetActionBarToggles - which of the four extra action
                // bars are shown.
                //
                // The setter was a no-op and the getter was not bound at all.
                // Each of the four checkboxes in Interface Options reads its
                // own state with
                //     self.value or ((select(n, GetActionBarToggles()) ...
                // and self.value is nil until something sets it, so opening
                // that panel called nil four times.
                // The Interface Options checkboxes for the extra bars.
                //
                // These were stored here and nowhere else. This client draws
                // its own action bars and suppresses FrameXML's MultiBar
                // frames, so the toggle changed a number that only this file
                // read: ticking "Bottom Left Bar" did nothing at all, which is
                // the whole of "no way to add action bars".
                //
                // Only the two the client has a bar for are passed on. Bottom
                // Right and Right Bar 2 have nothing to drive, so they are
                // still remembered but move nothing - saying so here rather
                // than mapping them onto a bar that is not theirs.
                {"SetActionBarToggles", [](lua_State* L) -> int {
            auto& shown = actionBarToggles();
            // Read as the client reads a flag (0x005a8290 -> 0x00815500 for
            // arguments 1 to 4): 0 and '0'/'false' are off.
            shown[0] = luaClientSwitchArg(L, 1, false);   // Bottom Left
            shown[1] = luaClientSwitchArg(L, 2, false);   // Bottom Right
            shown[2] = luaClientSwitchArg(L, 3, false);   // Right
            shown[3] = luaClientSwitchArg(L, 4, false);   // Right 2
            // The fifth is ALWAYS_SHOW_MULTIBARS, which asks for the empty
            // slots of a shown bar to stay visible. This client draws its bars
            // whole, so there is nothing for it to change - read here so it is
            // plainly ignored rather than silently dropped.
            const bool alwaysShow = lua_toboolean(L, 5) != 0;
            (void)alwaysShow;
            saveInterfaceState();
            // And the server keeps them for the character (0x005a8290,
            // CMSG_SET_ACTIONBAR_TOGGLES): the four as bits 0 to 3 of a byte.
            if (auto* gh = getGameHandler(L)) {
                uint8_t mask = 0;
                for (int i = 0; i < 4; ++i) {
                    if (shown[i]) mask |= static_cast<uint8_t>(1u << i);
                }
                gh->sendActionBarToggles(mask);
            }
            // The fourth is this client's left bar, despite being labelled
            // "Right Bar 2" where the player ticks it: the interface's fourth
            // multi-bar is MultiBarLeft, which is action page 4, which is the
            // upright bar this client draws at the left edge. Without it the
            // tick did nothing and the bar could only be turned on from this
            // client's own panel, where its checkbox then disagreed.
            if (auto* svc = getLuaServices(L); svc && svc->setClientSetting) {
                svc->setClientSetting("showbar2",     shown[0] ? "1" : "0");
                svc->setClientSetting("showrightbar", shown[2] ? "1" : "0");
                svc->setClientSetting("showleftbar",  shown[3] ? "1" : "0");
            }
            return 0;
        }},
                // Read back from the client's own settings for the two that
                // drive a bar, so the checkbox shows what is on screen rather
                // than what this file last stored. The two disagreed whenever
                // the bar was turned on from the client's own settings window.
                {"GetActionBarToggles", [](lua_State* L) -> int {
            // 0x005a8790: the active player's PLAYER_FIELD_BYTES byte 2, the
            // bars the realm keeps for the character - 1 for a bar that is on,
            // nil for one that is off, four of them.
            if (auto* gh = getGameHandler(L)) {
                if (const auto bars = gh->getActionBarToggles()) {
                    for (int i = 0; i < 4; ++i) {
                        if ((*bars & (1u << i)) != 0) lua_pushnumber(L, 1);
                        else lua_pushnil(L);
                    }
                    return 4;
                }
            }
            // Before the player's fields have arrived there is nothing kept to
            // read; what this client last had stands in.
            auto shown = actionBarToggles();
            if (auto* svc = getLuaServices(L); svc && svc->getClientSetting) {
                const auto readBool = [&svc](const char* key, bool fallback) {
                    const std::string v = svc->getClientSetting(key);
                    return v.empty() ? fallback : (v != "0");
                };
                shown[0] = readBool("showbar2", shown[0]);
                shown[2] = readBool("showrightbar", shown[2]);
                shown[3] = readBool("showleftbar", shown[3]);
            }
            for (bool on : shown) luaPushOneOrNil(L, on ? 1 : 0);
            return 4;
        }},
                // Voice chat, which this client has none of. The enumerations
                // hand back lists, so they answer with nothing rather than with
                // a zero; IsVoiceChatEnabled already answers false beside them.
                {"VoiceIsDisabledByClient",  luaReturnOne},
                {"VoiceEnumerateCaptureDevices", lua_ReturnNothing},
                {"VoiceEnumerateOutputDevices",  lua_ReturnNothing},
                {"VoiceSelectCaptureDevice", lua_ReturnNothing},
                {"VoiceSelectOutputDevice",  lua_ReturnNothing},
                {"VoiceChat_StopPlayingLoopbackSound",   lua_ReturnNothing},
                {"VoiceChat_StopRecordingLoopbackSound", lua_ReturnNothing},
                // GetCompanionInfo(type, index) → creatureID, creatureName,
                // spellID, icon, active
                //
                // "MOUNT" or "CRITTER". Both are spells the player knows, told
                // apart by what the spell does - see rebuildCompanions.
                // GetCompanionInfo(type, index) (0x0053e2c0): the type and a
                // non-zero index, or the usage line; the index rounded. An
                // index past the list answers nothing at all (index - 1 not
                // below the count: return 0), not a nil.
                {"GetCompanionInfo", [](lua_State* L) -> int {
            const int type = companionTypeArg(L, 1);
            const long idx = companionIndexArg(L, 2);
            if (type < 0 || idx == 0) return luaL_error(L, "Usage: GetCompanionInfo(type, index)");
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(idx);
            if (!gh || index < 1) return 0;
            const bool mounts = type == 1;
            const auto& list = gh->getCompanions(mounts);
            if (index > static_cast<int>(list.size())) return 0;
            const auto& c = list[static_cast<size_t>(index) - 1];
            // The creature itself, for a critter and a mount alike, and its
            // name - nil until the cache has it, which is asked here
            // (0x0053e2c0 -> 0x0067b6a0). What it looks like is SetCreature's
            // to find out; this answered its display, which was 0 until the
            // answer came, and 0 is what the window took for the creature
            // shown and never asked again.
            gh->getCreatureDisplayIdForEntry(c.creatureId);
            lua_pushnumber(L, c.creatureId);
            if (const std::string name = gh->getCachedCreatureName(c.creatureId); !name.empty())
                lua_pushstring(L, name.c_str());
            else
                lua_pushnil(L);
            lua_pushnumber(L, c.spellId);
            lua_pushstring(L, gh->getSpellIconPath(c.spellId).c_str());
            // Whether it is out (0x00802cb0): a critter by the entry of the
            // player's UNIT_FIELD_CRITTER - a summon leaves no aura - a mount
            // by its aura.
            luaPushOneOrNil(L, gh->companionInEffect(c.spellId) ? 1 : 0);
            return 5;
        }},
                // Counts, and the count is the whole point: each of these is
                // read straight into `for i = 1, X()`, where a nil limit is
                // not an empty loop but an error - "'for' limit must be a
                // number" - that takes down the handler around it. Unbound,
                // the fallback answered nil and the character sheet's title
                // list, the companion tab and the token frame each raised
                // rather than showing nothing.
                //
                // GetNumTitles() - how many title ids there are to ask about,
                // not how many are owned. paperdollframe.lua walks
                // 1..GetNumTitles() calling IsTitleKnown on each, and reaches
                // strtrim(GetTitleName(i)) behind that test.
                //
                // The client answers its CharTitles table's row count plus one
                // (0x005165e0 pushes DAT_00ad337c + 1, and that same global is
                // the exclusive bound of that table's row scans), which is a
                // table bound rather than the reach of the known-titles mask.
                // This install's table has 142 rows, so that client asks about
                // 1..143 even though the three 64-bit groups of
                // PLAYER_FIELD_KNOWN_TITLES reach 192.
                //
                // Answering the mask reach instead - which is what this did -
                // costs nothing in the common case: the mask holds no bit for a
                // title that does not exist, so the extra 49 iterations were 49
                // IsTitleKnown answers of no. It is not nothing in the one
                // shape where a realm does set a bit above the row count: the
                // reference never asks about that title, and this asked, handed
                // back the nil no row is behind it, and strtrim raised. Asking
                // the same number asks about that title neither place, which is
                // also what the reference does with it: unreachable through the
                // title list.
                //
                // While the table has not been read at all - no assets yet -
                // the mask reach stays the answer, which beats a bound of one.
                {"GetNumTitles", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const uint32_t rows = gh ? gh->charTitlesRowCount() : 0u;
            lua_pushnumber(L, rows != 0 ? static_cast<double>(rows + 1)
                                        : static_cast<double>(game::kKnownTitleCount));
            return 1;
        }},
                // GetNumCompanions(type) (0x0053c2a0): CRITTER or MOUNT in any
                // case, or the usage line.
                {"GetNumCompanions", [](lua_State* L) -> int {
            const int type = companionTypeArg(L, 1);
            if (type < 0) return luaL_error(L, "Usage: GetNumCompanions(type)");
            auto* gh = getGameHandler(L);
            const bool mounts = type == 1;
            lua_pushnumber(L, gh ? static_cast<double>(gh->getCompanions(mounts).size()) : 0.0);
            return 1;
        }},
                // The knowledge base is bound in lua_absent_api.cpp, as the
                // client answers while it is never loaded.
                // Three more counts read straight into a comparison or a
                // format, with the same result: the socketing window walks
                // `i <= numSockets`, the PvP frame formats the season number
                // into its off-season line, and the achievement comparison
                // concatenates its total. None of the three has data behind it
                // here - no socketing, no arena seasons, and no way to read
                // another player's achievements - so zero is what is true.
                // Three battlefield timers, all read as `X()/1000`. This
                // client has partial battlefield support - status, score,
                // winner and positions are all bound - so these are gaps in a
                // system a player reaches rather than one that does not exist,
                // and each raises the moment a battleground is queued for or
                // entered. Zero reads correctly at every call site: no time in
                // queue, no shutdown pending, no elapsed run time.
                // Both timers are read as X()/1000, so milliseconds. The
                // queue slot carries each in seconds and this answered zero for
                // both - a queue that always read as just-joined with no
                // estimate, which is the whole content of that window.
                {"GetBattlefieldTimeWaited", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetBattlefieldTimeWaited(index)");   // 0x00549dd0
            auto* gh = getGameHandler(L);
            // The index rounded; the clock less the stamp the status left
            // (the packet's time waited, in ms, counted on from its arrival),
            // 0 where there is no stamp - every slot not queued.
            const long long index = std::llround(lua_tonumber(L, 1));
            double ms = 0.0;
            if (gh && index >= 1 && index <= static_cast<long long>(gh->getBgQueues().size())) {
                const auto& q = gh->getBgQueues()[static_cast<size_t>(index - 1)];
                if (q.queueTimeReceivedAt != std::chrono::steady_clock::time_point{}) {
                    ms = static_cast<double>(static_cast<uint32_t>(
                        q.timeInQueueMs + static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now() - q.queueTimeReceivedAt).count())));
                }
            }
            lua_pushnumber(L, ms);
            return 1;
        }},
                {"GetBattlefieldEstimatedWaitTime", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetBattlefieldEstimatedWaitTime(index)");   // 0x00549d30
            auto* gh = getGameHandler(L);
            // The packet's average wait as it came, in ms (+0x2c), the index
            // rounded; 0 for a slot not queued.
            const long long index = std::llround(lua_tonumber(L, 1));
            double ms = 0.0;
            if (gh && index >= 1 && index <= static_cast<long long>(gh->getBgQueues().size()))
                ms = gh->getBgQueues()[static_cast<size_t>(index - 1)].avgWaitTimeMs;
            lua_pushnumber(L, ms);
            return 1;
        }},
                // CanJoinBattlefieldAsGroup() - whether the queue button offers
                // to take the party in.
                //
                // The server decides for itself when the request arrives; this
                // only says whether it is worth offering, which is a party the
                // player leads. Solo, there is no group to bring.
                // CanJoinBattlefieldAsGroup() (0x0054c6e0): the offered
                // battleground lets a group queue together (GroupsAllowed).
                {"CanJoinBattlefieldAsGroup", [](lua_State* L) -> int {
            luaPushOneOrNil(L, offeredBattlemasterField(L, 10) != 0 ? 1 : 0);
            return 1;
        }},
                // The instance's own two clocks, answered in **milliseconds**:
                // battlefieldframe.lua keeps `GetBattlefieldInstanceExpiration()
                // /1000` as its shutdown timer (:303) and the scoreboard prints
                // SecondsToTime(GetBattlefieldInstanceRunTime()/1000) beside
                // "Time elapsed" (worldstateframe.lua:824), so each divides the
                // seconds out itself and answering seconds would count the
                // shutdown down a thousand times too fast.
                //
                // Both are stamps, not values: the status packet's two tail
                // dwords went onto the client's clock as `clock + remaining` and
                // `clock - elapsed` (0x0054ae40), which is what lets them keep
                // running on their own between the server's periodic ticks -
                // WoWee was answering nought for both, so a battle in progress
                // had no shutdown timer and a scoreboard time of 0:00.
                {"GetBattlefieldInstanceExpiration", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->battlefieldInstanceExpirationMs() : 0);
            return 1;
        }},
                {"GetBattlefieldInstanceRunTime", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->battlefieldInstanceRunTimeMs() : 0);
            return 1;
        }},
                // The aspect ratio the Mac options panel builds its recording
                // resolution from: `"640x"..floor(640*ratio)`. Answering the
                // window's own ratio is both truthful and what makes that read
                // 640x360 on a 16:9 display rather than raising.
                // The rest of the movie recorder, which this client does not
                // have. Not stubs standing in for something - "we are not
                // recording" is simply true, and the two toggles have nothing
                // to toggle.
                //
                // Bound because they hang off keybindings. Those are declared
                // platform="mac" and so should never be reachable here, but a
                // binding is dispatched by name at the moment a key is pressed
                // and answering nothing there raises in the key handler, which
                // is a bad place to find out the filter was not applied.
                {"MovieRecording_IsRecording",   lua_ReturnFalse},
                {"MovieRecording_IsCompressing", lua_ReturnFalse},
                {"MovieRecording_Toggle",        lua_ReturnNothing},
                {"MovieRecording_ToggleGUI",     lua_ReturnNothing},
                {"MovieRecording_Cancel",        lua_ReturnNothing},
                {"MovieRecording_GetAspectRatio", [](lua_State* L) -> int {
            auto* svc = getLuaServices(L);
            auto* win = svc ? svc->window : nullptr;
            const float w = win ? static_cast<float>(win->getWidth())  : 1920.0f;
            const float h = win ? static_cast<float>(win->getHeight()) : 1080.0f;
            lua_pushnumber(L, (w > 0.0f) ? (h / w) : 0.5625);
            return 1;
        }},
                // GetNumSockets answered zero here, which said every item has
                // no sockets. It is real now, and in lua_socket_api.cpp.
                {"GetPreviousArenaSeason",      lua_GetPreviousArenaSeason},
                // GetInstanceBootTimeRemaining() - the countdown on the
                // "you are not in this instance's group" dialog, which reads
                // it on show and hides itself when it is not positive.
                {"GetInstanceBootTimeRemaining", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->getInstanceBootTimeRemaining() : 0);
            return 1;
        }},
                // The tutorial popups. Both raise where they are called -
                // FlagTutorial from TutorialFrame_Update as a tutorial is
                // shown, IsTutorialFlagged from TutorialFrame_NewTutorial
                // before one is queued.
                {"FlagTutorial", [](lua_State* L) -> int {
            // 0x00530750 -> 0x00530450; no text is the usage line (T490).
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: FlagTutorial(\"tutorial\")");
            const int id = tutorialArg(L);
            if (auto* gh = getGameHandler(L); gh && id >= 0) gh->flagTutorial(static_cast<uint32_t>(id));
            return 0;
        }},
                // Walking the tutorials already seen. Both answer an id or
                // nothing, and nothing is what disables the button - so a
                // wrong answer here is a button that looks available and does
                // not move.
                // ClearTutorials() (0x00530820 -> 0x00530510): every one of
                // the sixty marked seen, and CMSG_TUTORIAL_CLEAR.
                {"ClearTutorials", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->clearTutorials();
            return 0;
        }},
                {"GetNextCompleatedTutorial", [](lua_State* L) -> int {
            // 0x005301d0 -> 0x00530140: the one seen after it this session.
            auto* gh = getGameHandler(L);
            const int from = static_cast<int>(luaL_optnumber(L, 1, 0)) - 1;
            const uint32_t next = gh && from >= 0 ? gh->tutorials().nextSeen(static_cast<uint32_t>(from)) : 0;
            if (next == 0) return 0;
            lua_pushnumber(L, next);
            return 1;
        }},
                {"GetPrevCompleatedTutorial", [](lua_State* L) -> int {
            // 0x00530240 -> 0x00530190: the one seen before it.
            auto* gh = getGameHandler(L);
            const int from = static_cast<int>(luaL_optnumber(L, 1, 0)) - 1;
            const uint32_t prev = gh && from >= 0 ? gh->tutorials().prevSeen(static_cast<uint32_t>(from)) : 0;
            if (prev == 0) return 0;
            lua_pushnumber(L, prev);
            return 1;
        }},
                {"IsTutorialFlagged", [](lua_State* L) -> int {
            // 0x005307a0: 1 or nil, for an id of 1 to 60.
            const int id = tutorialArg(L);
            if (id < 0) return 0;
            auto* gh = getGameHandler(L);
            if (gh && gh->tutorials().flagged(static_cast<uint32_t>(id))) lua_pushnumber(L, 1);
            else lua_pushnil(L);
            return 1;
        }},
                // GetDebugStats() fills the debug stats overlay, which is one
                // SetText of whatever string this hands back. Framerate is the
                // part of it this client actually knows.
                {"GetDebugStats", [](lua_State* L) -> int {
            const double fps = static_cast<double>(ImGui::GetIO().Framerate);
            char line[64];
            std::snprintf(line, sizeof(line), "%.1f fps", fps);
            lua_pushstring(L, line);
            return 1;
        }},
                // GMSurveyQuestion(index) (0x005ac750): the current survey's
                // question text, nil outside 1-10 or with none there.
                {"GMSurveyQuestion", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GMSurveyGetQuestion(index)");
            auto* gh = getGameHandler(L);
            const auto text = gh ? gh->gmSurveyQuestion(luaToClientInt(L, 1)) : std::nullopt;
            if (text) lua_pushstring(L, text->c_str()); else lua_pushnil(L);
            return 1;
        }},
                // GMSurveyAnswer(question, answer) (0x005ac7d0). Its usage
                // check passes when either argument is a number.
                {"GMSurveyAnswer", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) && !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: GMSurveyGetAnswer(questionIndex, answerIndex)");
            auto* gh = getGameHandler(L);
            const auto text = gh ? gh->gmSurveyAnswer(luaToClientInt(L, 1), luaToClientInt(L, 2))
                                 : std::nullopt;
            if (text) lua_pushstring(L, text->c_str()); else lua_pushnil(L);
            return 1;
        }},
                // GMSurveyNumAnswers(question) (0x005ac870).
                {"GMSurveyNumAnswers", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GMSurveyGetNumAnswers(questionIndex)");
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->gmSurveyNumAnswers(luaToClientInt(L, 1)) : 0);
            return 1;
        }},
                // GMSurveyAnswerSubmit(question, rank, comment) (0x005ac390):
                // questions 1-10, kept until GMSurveySubmit sends them.
                {"GMSurveyAnswerSubmit", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2) || !lua_isstring(L, 3))
                return luaL_error(L, "Usage: GMSurveyAnswerSubmit(question, rank, comment)");
            const long question = std::lround(lua_tonumber(L, 1));
            const long rank = std::lround(lua_tonumber(L, 2));
            if (question < 1 || question > 10)
                return luaL_error(L, "GMSurveyAnswerSubmit: Questions limited from %d to %d", 1, 10);
            if (auto* gh = getGameHandler(L))
                gh->setGmSurveyAnswer(static_cast<uint32_t>(question - 1), static_cast<uint8_t>(rank),
                                      lua_tostring(L, 3));
            return 0;
        }},
                // GMSurveyCommentSubmit(comment) (0x005ac480).
                {"GMSurveyCommentSubmit", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GMSurveyCommentSubmit(comment)");
            if (auto* gh = getGameHandler(L)) gh->setGmSurveyComment(lua_tostring(L, 1));
            return 0;
        }},
                // GMSurveySubmit() (0x005ad230 -> 0x005acd50).
                {"GMSurveySubmit", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->submitGmSurvey();
            return 0;
        }},
                // Movie recording, which is a Mac client feature this build
                // does not have. Its siblings above already answer; these are
                // the ones MacOptionsFrame reaches as it loads, so each one
                // was a raise on opening the Mac options panel.
                {"MovieRecording_IsSupported",  lua_ReturnFalse},
                {"MovieRecording_IsCursorRecordingSupported", lua_ReturnFalse},
                {"MovieRecording_DataRate",     lua_ReturnZero},
                {"MovieRecording_MaxLength",    lua_ReturnZero},
                {"MovieRecording_GetMovieFullPath", [](lua_State* L) -> int {
            lua_pushstring(L, "");
            return 1;
        }},
                {"MovieRecording_GetViewportWidth", [](lua_State* L) -> int {
            auto* svc = getLuaServices(L);
            auto* win = svc ? svc->window : nullptr;
            lua_pushnumber(L, win ? win->getWidth() : 1920);
            return 1;
        }},
                {"GetVoiceStatus",           lua_GetVoiceStatus},
                {"GetMuteStatus",            lua_VoiceUnitStatus},
                {"GetActiveVoiceChannel",    lua_ReturnNil},
                {"GetVoiceCurrentSessionID", lua_ReturnNil},
                // GetPartyMember(1-4) -> 1 when that party slot holds someone,
                // else nil (0x0052c1d0). PartyMemberFrame_UpdateMember shows a
                // party frame on this and nothing else, so answering false for
                // every slot kept all four frames hidden in every group.
                {"GetPartyMember", [](lua_State* L) -> int {
            const int slot = lua_isnumber(L, 1) ? static_cast<int>(lua_tonumber(L, 1) + 0.5) : 0;
            if (slot < 1 || slot > 4) return luaL_error(L, "Usage: GetPartyMember(1-4)");
            auto* gh = getGameHandler(L);
            if (!gh || !gh->isInGroup() ||
                game::partySlotGuid(gh->getPartyData(), gh->getPlayerGuid(), slot) == 0)
                return luaReturnNil(L);
            lua_pushnumber(L, 1);
            return 1;
        }},
                // GetZonePVPInfo() → pvpType, isSubZonePvP, factionName
                // (0x0051ba50).
                {"GetZonePVPInfo", lua_GetZonePVPInfo},
                // GetMouseButtonClicked() (0x0050f950): the button of the
                // click the interface was last handed.
                {"GetMouseButtonClicked", [](lua_State* L) -> int {
            lua_pushstring(L, lastClickButton().c_str());
            return 1;
        }},
                {"GetChatWindowSavedPosition",   lua_GetChatWindowSavedPosition},
                {"GetChatWindowSavedDimensions", lua_GetChatWindowSavedDimensions},
                {"SetChatWindowSavedPosition",   lua_SetChatWindowSavedPosition},
                {"SetChatWindowSavedDimensions", lua_SetChatWindowSavedDimensions},
                {"SetChatWindowSize",            lua_SetChatWindowSize},
                {"SetChatWindowColor",           lua_SetChatWindowColor},
                {"SetChatWindowAlpha",           lua_SetChatWindowAlpha},
                {"SetChatWindowShown",           lua_SetChatWindowShown},
                {"SetChatWindowLocked",          lua_SetChatWindowLocked},
                {"SetChatWindowDocked",          lua_SetChatWindowDocked},
                {"SetChatWindowUninteractable",  lua_SetChatWindowUninteractable},
                {"ResetChatWindows",             lua_ResetChatWindows},
                {"SetChatColorNameByClass",      lua_SetChatColorNameByClass},
                {"ResetChatColors",              lua_ResetChatColors},
                // GetExistingLocales() (0x00511c80): each locale whose data is
                // installed. Wowee runs on one, the one GetLocale names.
                {"GetExistingLocales",       lua_GetLocale},
                // GetNumDeclensionSets("name" [, gender]) (0x00511dd0) and
                // DeclineName("name", gender, set) (0x00511e80). The client
                // declines names through a table only a Russian install loads
                // (0x00c5de9c); with none there are no sets, and DeclineName
                // answers its five cases as nil. Wowee loads no such table.
                {"GetNumDeclensionSets", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetNumDeclensionSets(\"name\", gender)");
            lua_pushnumber(L, 0);
            return 1;
        }},
                {"DeclineName", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1) || !lua_isnumber(L, 3))
                return luaL_error(L, "Usage: DeclineName(\"name\", gender, declensionSet)");
            for (int i = 0; i < 5; ++i) lua_pushnil(L);
            return 5;
        }},
                // Read from the real keyboard: a shift-click means something
                // different from a click, and FrameXML asks on every press.
                {"IsShiftKeyDown",           lua_IsShiftKeyDown},
                {"IsLeftShiftKeyDown", lua_IsSidedKeyDown<kLeftShift>},
                {"IsRightShiftKeyDown", lua_IsSidedKeyDown<kRightShift>},
                {"IsControlKeyDown",         lua_IsControlKeyDown},
                {"IsLeftControlKeyDown", lua_IsSidedKeyDown<kLeftCtrl>},
                {"IsRightControlKeyDown", lua_IsSidedKeyDown<kRightCtrl>},
                {"IsAltKeyDown",             lua_IsAltKeyDown},
                {"IsLeftAltKeyDown", lua_IsSidedKeyDown<kLeftAlt>},
                {"IsRightAltKeyDown", lua_IsSidedKeyDown<kRightAlt>},
                {"IsModifierKeyDown",        lua_IsModifierKeyDown},
                // The four predicates actionbutton.lua asks about a slot.
                //
                // All answered false, and the pair below the first is why a
                // stack of potions on the bar showed no number: the count is
                // drawn only inside `if ( IsConsumableAction(action) or
                // IsStackableAction(action) )`, and GetActionCount underneath
                // it has been counting across every bag the whole time.
                {"IsAttackAction", [](lua_State* L) -> int {
            // 0x005a9ba0 -> 0x005a96d0: the spell the slot casts (0x005a8c30 -
            // its own, an item's, a macro's) has Effect[0] 78, the attack -
            // so a macro showing Auto Attack flashes as the spell does.
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: IsAttackAction(slot)");
            auto* gh = getGameHandler(L);
            const int slot = static_cast<int>(luaL_optnumber(L, 1, 0)) - 1;
            bool attack = false;
            if (gh && slot >= 0 && slot < 0x90) {
                if (const uint32_t spell = actionSlotSpell(L, gh, slot)) {
                    gh->getSpellName(spell);
                    const auto it = gh->spellNameCacheRef().find(spell);
                    attack = it != gh->spellNameCacheRef().end() ? it->second.effectIds[0] == 78
                                                                 : spell == game::SPELL_ID_ATTACK;
                }
            }
            luaPushOneOrNil(L, attack);
            return 1;
        }},
                {"IsConsumableAction", [](lua_State* L) -> int {
            // 0x005a9c80 -> 0x005a9360: the slot's item (its own or its
            // macro's) is ammunition or thrown (InventoryType 24, 25) or its
            // first use spell is spent with it (charges under 0); else the
            // spell the slot casts takes reagents - a spell paid in shards
            // counts too, and GetActionCount then shows how many.
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: IsConsumableAction(slot)");
            auto* gh = getGameHandler(L);
            const int slot = static_cast<int>(luaL_optnumber(L, 1, 0)) - 1;
            bool consumable = false;
            if (gh && slot >= 0 && slot < 0x90) {
                const uint32_t item = actionSlotItem(L, gh, slot);
                const auto* info = item ? gh->getItemInfo(item) : nullptr;
                if (info && info->valid) {
                    if (info->inventoryType == 24 || info->inventoryType == 25) consumable = true;
                    for (const auto& sp : info->spells) {
                        if (sp.spellId == 0 || sp.spellTrigger != 0) continue;
                        if (sp.charges < 0) consumable = true;
                        break;
                    }
                }
                if (!consumable) consumable = spellHasReagents(gh, actionSlotSpell(L, gh, slot));
            }
            luaPushOneOrNil(L, consumable);
            return 1;
        }},
                {"IsEquippedAction", [](lua_State* L) -> int {
            // 0x005a8bc0
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: IsEquippedAction(slot)");
            auto* gh = getGameHandler(L);
            const int slot = static_cast<int>(luaL_optnumber(L, 1, 0)) - 1;
            if (!gh || slot < 0) { luaPushOneOrNil(L, 0); return 1; }
            const auto& bar = gh->getActionBar();
            bool worn = false;
            // 0x005a88b0: the slot's item (0x005a8070 - its own or the one its
            // macro shows) is worn.
            const uint32_t item = slot < static_cast<int>(bar.size()) ? actionSlotItem(L, gh, slot) : 0u;
            if (item != 0) {
                const auto& inv = gh->getInventory();
                for (int e = 0; e < game::Inventory::NUM_EQUIP_SLOTS && !worn; ++e) {
                    const auto& s = inv.getEquipSlot(static_cast<game::EquipSlot>(e));
                    worn = !s.empty() && s.item.itemId == item;
                }
            }
            luaPushOneOrNil(L, worn);
            return 1;
        }},
                {"IsStackableAction", [](lua_State* L) -> int {
            // 0x005a8720 -> 0x005a8470: the slot's item (0x005a8070, its own
            // or its macro's) stacks (record +0x5c over 1).
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: IsStackableAction(slot)");
            auto* gh = getGameHandler(L);
            const int slot = static_cast<int>(luaL_optnumber(L, 1, 0)) - 1;
            bool stackable = false;
            if (gh && slot >= 0 && slot < 0x90) {
                const uint32_t item = actionSlotItem(L, gh, slot);
                const auto* info = item ? gh->getItemInfo(item) : nullptr;
                stackable = info && info->valid && info->maxStack > 1;
            }
            luaPushOneOrNil(L, stackable);
            return 1;
        }},
                {"IsFlyableArea",            lua_IsFlyableArea},
                // The renderer knows whether the camera is inside a WMO, and
                // the macro conditionals [indoors] / [outdoors] have read it
                // all along. These two answered a flat false and a flat true.
                // Both nil without a player (0x00612360).
                {"IsIndoors", [](lua_State* L) -> int {
            auto* svc = getLuaServices(L);
            auto* gh = getGameHandler(L);
            const bool me = gh && gh->getEntityManager().getEntity(gh->getPlayerGuid());
            luaPushOneOrNil(L, me && svc && svc->isPlayerIndoors && svc->isPlayerIndoors());
            return 1;
        }},
                {"IsOutdoors", [](lua_State* L) -> int {
            auto* svc = getLuaServices(L);
            auto* gh = getGameHandler(L);
            const bool me = gh && gh->getEntityManager().getEntity(gh->getPlayerGuid());
            luaPushOneOrNil(L, me && !(svc && svc->isPlayerIndoors && svc->isPlayerIndoors()));
            return 1;
        }},
                // IsPossessBarVisible() (0x005a8820): the possess bar's spell
                // (0xc234e0) is there and applies no CONTROL_VEHICLE (236,
                // 0x007fde50) - a vehicle has its own bar.
                {"IsPossessBarVisible", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const uint32_t spellId = gh ? gh->getPossessSpellId() : 0;
            bool visible = false;
            if (spellId != 0) {
                visible = true;
                gh->getSpellName(spellId);  // fills the cache
                const auto it = gh->spellNameCacheRef().find(spellId);
                if (it != gh->spellNameCacheRef().end())
                    for (uint32_t type : it->second.effectAuraIds)
                        if (type == 236) visible = false;
            }
            lua_pushboolean(L, visible ? 1 : 0);
            return 1;
        }},
                // GetPossessInfo(index) → texture, name, enabled (0x005d5820),
                // of the possess bar's spell, with a player and the spell
                // there. 1 is the spell: its ActiveIconID's icon, else its
                // SpellIconID's. 2 is the way out: SpellIcon 693's icon, the
                // spell's name, and enabled unless the spell cannot be
                // cancelled (Attributes 0x80000000). Anything else, three nils.
                {"GetPossessInfo", [](lua_State* L) -> int {
            const long index = std::lround(lua_isnumber(L, 1) ? lua_tonumber(L, 1) : 0.0);
            if (index == 0) return luaL_error(L, "Usage: GetPossessInfo(index)");
            auto* gh = getGameHandler(L);
            const uint32_t spellId = gh ? gh->getPossessSpellId() : 0;
            if (gh && spellId != 0 && gh->getEntityManager().getEntity(gh->getPlayerGuid())) {
                const std::string name = gh->getSpellName(spellId);
                const auto it = gh->spellNameCacheRef().find(spellId);
                const bool known = it != gh->spellNameCacheRef().end();
                if (index == 1 && known) {
                    const std::string icon = it->second.activeIconId != 0
                        ? gh->getIconPath(it->second.activeIconId) : gh->getSpellIconPath(spellId);
                    if (icon.empty()) lua_pushnil(L); else lua_pushstring(L, icon.c_str());
                    lua_pushstring(L, name.c_str());
                    lua_pushboolean(L, 1);
                    return 3;
                }
                if (index == 2) {
                    constexpr uint32_t kCancelIcon = 0x2b5;
                    const std::string icon = gh->getIconPath(kCancelIcon);
                    if (icon.empty()) lua_pushnil(L); else lua_pushstring(L, icon.c_str());
                    const auto attrs = gh->getSpellAttributes(spellId);
                    lua_pushstring(L, name.c_str());
                    lua_pushboolean(L, attrs && (*attrs & 0x80000000u) != 0 ? 0 : 1);
                    return 3;
                }
            }
            lua_pushnil(L);
            lua_pushnil(L);
            lua_pushnil(L);
            return 3;
        }},
                // IsRaidOfficer() - whether this player is an assistant.
                //
                // The same question UnitIsRaidOfficer already answers for
                // anyone else, and off the same bit: MEMBER_FLAG_ASSISTANT is
                // 0x01 in AzerothCore's Group.h, and the party members carry
                // their flags. Only the player's own answer was hardcoded no.
                //
                // It gates the assistant-only entries on the unit menus and,
                // with IsPartyLeader beside it, whether the chat frame offers
                // to send a raid warning at all.
                {"IsRaidOfficer", [](lua_State* L) -> int {
            // 0x00573b00: the player's raid roster row (0x00549670) with a
            // rank above 0 - assistant or leader. The member rows were
            // searched for the player, who is never among them, so this was
            // always nil and a raid assistant's raid frame buttons stayed off.
            auto* gh = getGameHandler(L);
            if (!gh) { luaPushOneOrNil(L, 0); return 1; }
            const uint64_t self = gh->getPlayerGuid();
            const int row = gh->raidRosterIndex(self);
            const auto member = row != 0 ? gh->raidRosterMember(row) : std::nullopt;
            constexpr uint8_t kMemberFlagAssistant = 0x01;
            luaPushOneOrNil(L, member && (gh->getPartyData().leaderGuid == self ||
                                          (member->flags & kMemberFlagAssistant) != 0) ? 1 : 0);
            return 1;
        }},
                // IsReferAFriendLinked moved to lua_unit_api.cpp: it is one bit
                // of UNIT_DYNAMIC_FLAGS (0x40) read off the guid's own object.
                {"IsStereoVideoAvailable",   luaReturnNil},
                {"IsVoiceChatEnabled",       luaReturnNil},
                // False always, which is what disabled the zoom-out button at
                // every level of the map. The only way back out of a zone was
                // the right-click that reaches the same handler without
                // asking this first.
                {"IsZoomOutAvailable", [](lua_State* L) -> int {
            auto* svc = getLuaServices(L);
            const bool can = svc && svc->canZoomMapOut && svc->canZoomMapOut();
            lua_pushboolean(L, can ? 1 : 0);
            return 1;
        }},
                // False, which is what the client answers - a shared 3-byte
                // `return 0` for this name and GetMapDebugObjectInfo; the note
                // sits at GetNumMapDebugObjects.
                {"HasDebugZoneMap",          luaReturnNil},
                // IsDesaturateSupported() (0x00511fb0): 1 where the device
                // can draw a texture desaturated (0x00483290), as every one
                // here does; nothing otherwise.
                {"IsDesaturateSupported", [](lua_State* L) -> int {
            lua_pushnumber(L, 1);
            return 1;
        }},
                // Whether Wintergrasp queueing is on offer, which is the
                // battleground frame's timer icon and its tooltip. 0x00543600
                // answers the number 1 when world state 4375 holds a non-zero
                // value and nil otherwise - never false, which is what stood
                // here; the interface only tests it for truth, so both read
                // the same there, but the world state is the thing deciding it.
                {"CanQueueForWintergrasp", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh || gh->getWorldState(game::world_state_ui::kWintergraspQueueState).value_or(0) == 0)
                return luaReturnNil(L);
            lua_pushnumber(L, 1.0);
            return 1;
        }},
                // ConvertToRaid() (0x00574a00): the party's leader, level 10
                // or more, asks for a raid; anyone else, nothing.
                {"ConvertToRaid", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->convertToRaid();
            return 0;
        }},
                // FillLocalizedClassList(table[, isFemale]) (0x0060a510):
                // for each ChrClasses row, table[Filename] = its name in the
                // asked gender, the other where that one is empty
                // (0x007159e0), the plain name where both are.
                {"FillLocalizedClassList", [](lua_State* L) -> int {
            if (!lua_istable(L, 1))
                return luaL_error(L, "Usage: FillLocalizedClassList(classTable[, isFemale])");
            const bool female = luaClientSwitchArg(L, 2, false);  // 0x0060a510
            auto* gh = getGameHandler(L);
            auto* am = gh ? gh->services().assetManager : nullptr;
            const auto* layouts = pipeline::getActiveDBCLayout();
            const auto* layout = layouts ? layouts->getLayout("ChrClasses") : nullptr;
            const uint32_t nameF = layout ? layout->tryField("Name") : 0xFFFFFFFFu;
            auto dbc = am && am->isInitialized() ? am->loadDBCOptional("ChrClasses.dbc") : nullptr;
            // Name, Name_female, Name_male and Filename, seventeen apart (one
            // localized block each) - the WotLK shape.
            if (!dbc || !dbc->isLoaded() || nameF == 0xFFFFFFFFu || nameF + 51 >= dbc->getFieldCount())
                return 0;
            for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) {
                const std::string file = dbc->getString(r, nameF + 51);
                if (file.empty()) continue;
                std::string fem = dbc->getString(r, nameF + 17);
                std::string male = dbc->getString(r, nameF + 34);
                std::string name = female ? (!fem.empty() ? fem : male) : (!male.empty() ? male : fem);
                if (name.empty()) name = dbc->getString(r, nameF);
                lua_pushstring(L, file.c_str());
                lua_pushstring(L, name.c_str());
                lua_rawset(L, 1);
            }
            return 0;
        }},
                // Sends the request rather than doing nothing. The reply is
                // parsed, fires GUILD_EVENT_LOG_UPDATE and friendsframe
                // listens for it, so answering nothing here was the one link
                // missing at this end - and FrameXML's own call to it is
                // commented out, which is the link missing at the other.
                // 0x005cc470: MSG_GUILD_EVENT_LOG_QUERY only for a player in a
                // guild (PLAYER_GUILDID set).
                {"QueryGuildEventLog", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L); gh && gh->isInGuild()) gh->requestGuildEventLog();
            return 0;
        }},
                {"RegisterForSave",          lua_RegisterForSave},
                {"RegisterForSavePerCharacter", lua_RegisterForSavePerCharacter},
                {"RegisterStaticConstants",  [](lua_State* L) -> int {
            // 0x005ac320: a table, nothing else.
            if (lua_type(L, 1) != LUA_TTABLE)
                return luaL_error(L, "Usage: RegisterStaticConstants(table)");
            // The seven constants of 0x00acfac0, written into the table.
            static constexpr std::pair<const char*, int> kConstants[] = {
                {"STATIC_CONSTANTS", 0}, {"Loot", 1}, {"AuctionHouse", 2}, {"Mail", 3},
                {"Chat", 4}, {"Movement", 5}, {"Spell", 6}};
            for (const auto& [key, value] : kConstants) {
                lua_pushnumber(L, value);
                lua_setfield(L, 1, key);
            }
            return 0;
        }},
                {"SetChatWindowName",        lua_SetChatWindowName},
                {"SetupFullscreenScale",     lua_SetupFullscreenScale},
                // DropCursorMoney is real now, and lives with the rest of the
                // money cursor in lua_inventory_api.cpp. Two registrations of
                // one name would be settled by load order.
                // AchievementMicroButton_Update() - called by the achievement
                // addon and defined nowhere. mainmenubarmicrobuttons.lua has
                // AchievementMicroButton_OnEvent but not this, so it is a hole
                // in this FrameXML rather than a binding this client owes. A
                // no-op, because what it would do is show a micro button that
                // is hidden, and leaving it hidden is the honest outcome.
                {"AchievementMicroButton_Update", [](lua_State* L) -> int {
            (void)L; return 0; }},
                {"BNFeaturesEnabled", [](lua_State* L) -> int { lua_pushboolean(L, 0); return 1; }},
                {"BNFeaturesEnabledAndConnected", [](lua_State* L) -> int { lua_pushboolean(L, 0); return 1; }},
                {"BNGetMaxPlayersInConversation", lua_ReturnNothing},
                {"GetSummonFriendCooldown",  lua_ReturnNoCooldown},
                {"GetScreenResolutions",     lua_GetScreenResolutions},
                {"GetCurrentResolution",     lua_GetCurrentResolution},
                // Counts a loop bounds itself with. FrameXML writes
                // "for i = 0, num-1" straight after asking, so nothing is not
                // an answer - it is arithmetic on nil and the file is lost.
                // The channel list panel walks these two, and both answered
                // "there are none" while the client knew exactly which
                // channels the player had joined - GetChannelList reports them
                // from the same vector. A stub saying empty is how a working
                // panel shows nothing.
                {"GetNumDisplayChannels", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // 0x00504e10: the rows 0x00504840 laid out, headers included.
            lua_pushnumber(L, static_cast<double>(channelDisplayRows(gh).size()));
            return 1;
        }},
                {"GetNumMapOverlays",        lua_GetNumMapOverlays},
                // The debug-object trio (this, GetMapDebugObjectInfo and
                // HasDebugZoneMap) - and the reference answers "none" for all
                // three, in the shipped binary and not by any table:
                // GetNumMapDebugObjects is one call that pushes the number 0
                // (0x00608560), and a single 3-byte `return 0` answers the other
                // two names, reached from both entries of its method table
                // (0x008e5250 at 0x00acd02c and 0x00acd03c). Nothing anywhere in
                // the executable names a table they could read, and none is in
                // this install's dbfilesclient, so worldmapframe.lua's
                // NUM_WORLDMAP_DEBUG_OBJECTS loop - which fills the frames it
                // then walks for a pin and a tooltip - never ran there either.
                // Zero is not a stand-in here; it is what the client says.
                {"GetNumMapDebugObjects",    lua_ReturnZero},
                // How many team mates the battleground has reported. The loop
                // that draws them does not use this - it walks to
                // MAX_RAID_MEMBERS and hides whatever answers zero - but the
                // count is asked for beside it and a flat zero said the
                // positions were not there while they were.
                {"GetNumBattlefieldPositions", [](lua_State* L) -> int {
            lua_pushnumber(L, bgCount(getGameHandler(L), 0));
            return 1;
        }},
                {"GetBattlefieldPosition",   lua_GetBattlefieldPosition},
                // Both of these want a position normalised to the map frame
                // currently on screen, which only the map that is drawing knows
                // - and this client draws its own, so FrameXML's WorldMapFrame
                // is suppressed and neither is reached.
                //
                // Zero is not a placeholder here, it is the answer: both call
                // sites read `if ( x == 0 and y == 0 )` and hide the marker.
                // The corpse and the spirit healer are drawn by this client's
                // own map, from getCorpseCanonicalPos and
                // getDeathReleaseLocation. Handing the world map over means
                // giving these the projection, not just filling them in.
                {"GetCorpseMapPosition",     lua_GetCorpseMapPosition},
                {"GetDeathReleasePosition",  lua_GetDeathReleasePosition},
                {"GetNumBattlefieldVehicles", lua_GetNumBattlefieldVehicles},
                {"GetBattlefieldVehicleInfo", lua_GetBattlefieldVehicleInfo},
                {"GetChatWindowInfo",        lua_GetChatWindowInfo},
                // What a chat window listens to, and the whole reason chat
                // shows anything. ChatFrame_OnLoad registers a chat frame for
                // no CHAT_MSG_ event at all - every one of them comes from
                // ChatFrame_RegisterForMessages walking this list on
                // UPDATE_CHAT_WINDOWS. Answering nothing registered nothing,
                // so every message the client parsed, coloured and routed
                // arrived at a frame that had not asked for it: the chat
                // window stayed empty from login to logout.
                {"GetChatWindowMessages", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetChatWindowMessages(index)");
            const ChatWindowSettings* w = chatWindow(L, 1);
            if (!w) return 0;
            // One value per group, as many as the client has.
            if (!lua_checkstack(L, static_cast<int>(std::size(kChatMessageGroups)))) return 0;
            // An empty General is unset, not configured, and answers the
            // defaults - which is what the real client does and what FrameXML
            // is written against.
            //
            // FCF_ResetChatWindows calls ChatFrame_RemoveAllMessageGroups on
            // ChatFrame1 and never adds anything back; the defaults it expects
            // to reappear come from the client. Ours took the removals
            // literally, wrote "groups=" empty to disk, and answered nothing
            // ever after - so ChatFrame_RegisterForMessages registered for no
            // event at all and every line of chat was filtered out. The window
            // was not blank because nothing arrived: it was blank because
            // nothing was listening.
            //
            // Only window one, and only when it holds nothing. A window the
            // player has emptied one group at a time is a real setting and is
            // left alone; General with none at all is the wipe above.
            if (w->messageGroups.empty() && lua_tonumber(L, 1) == 1) {
                for (const char* g : kDefaultChatGroups) lua_pushstring(L, g);
                return static_cast<int>(std::size(kDefaultChatGroups));
            }
            // 0x004fc0c0: in the client's order, whatever order they came in.
            int n = 0;
            for (const char* g : kChatMessageGroups) {
                for (const auto& have : w->messageGroups) {
                    if (canonicalChatGroup(have.c_str()) == g) {
                        lua_pushstring(L, g);
                        ++n;
                        break;
                    }
                }
            }
            return n;
        }},
                // Name and zone-channel id in pairs, which is the shape
                // ChatFrame_RegisterForChannels reads: it steps two at a time
                // and fills channelList and zoneChannelList together.
                {"GetChatWindowChannels", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetChatWindowChannels(index)");   // 0x004feff0
            ChatWindowSettings* w = chatWindow(L, 1);
            if (!w) return 0;
            // Same rule, same reason: ChatFrame_RemoveAllChannels runs beside
            // the group wipe in FCF_ResetChatWindows, and a General with no
            // channels matched every channel line against nothing.
            settleWindowChannels(L, *w, lua_tonumber(L, 1) == 1);
            for (const auto& c : w->channels) {
                lua_pushstring(L, c.first.c_str());
                lua_pushnumber(L, c.second);
            }
            return static_cast<int>(w->channels.size()) * 2;
        }},
                // The four the chat settings panel edits. Ticking a message
                // group or joining a channel goes through these, and they did
                // nothing - so a change made in the panel lasted until the
                // frame was next asked what it listened to, which is the next
                // login, and then went back.
                // 0x004fc170, 0x004fc250: an index and a name or the usage
                // error; a name the client has no group for changes nothing.
                {"AddChatWindowMessages", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) || !lua_isstring(L, 2))
                return luaL_error(L, "Usage: AddChatWindowMessages(index, \"messageGroup\")");
            ChatWindowSettings* w = chatWindow(L, 1);
            const char* group = canonicalChatGroup(lua_tostring(L, 2));
            if (!w || !group) return 0;
            for (const auto& g : w->messageGroups) if (canonicalChatGroup(g.c_str()) == group) return 0;
            w->messageGroups.emplace_back(group);
            saveInterfaceState();
            return 0;
        }},
                {"RemoveChatWindowMessages", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) || !lua_isstring(L, 2))
                return luaL_error(L, "Usage: RemoveChatWindowMessages(index, \"messageGroup\")");
            ChatWindowSettings* w = chatWindow(L, 1);
            const char* group = canonicalChatGroup(lua_tostring(L, 2));
            if (!w || !group) return 0;
            auto& v = w->messageGroups;
            v.erase(std::remove_if(v.begin(), v.end(), [group](const std::string& g) {
                        return canonicalChatGroup(g.c_str()) == group;
                    }), v.end());
            saveInterfaceState();
            return 0;
        }},
                // Answers the zone channel id, and has to: ChatFrame_AddChannel
                // puts the channel into the frame's own list only `if
                // ( zoneChannel )`, so returning nothing meant the channel was
                // recorded here and never reached the frame that shows it.
                // Zero is a real answer for a channel that is not zone based,
                // and passes that test - zero being true in Lua.
                //
                // 0x00501db0: a ChatChannels.dbc row whose shortcut is the
                // name (case-blind) gives its id and its own spelling - and
                // while there is no real zone text (0x00bd0780) nothing at all
                // is added or answered; any other name is kept as given with
                // id 0. A name the window holds already (case-blind,
                // 0x00501a70) is left as it is; the answer is still the row's
                // id. Only two arguments are read.
                {"AddChatWindowChannel", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) || !lua_isstring(L, 2))
                return luaL_error(L, "Usage: AddChatWindowChannel(index, \"channel\")");
            ChatWindowSettings* w = chatWindow(L, 1);
            if (!w) return 0;
            std::string name = lua_tostring(L, 2);
            int zone = 0;
            if (auto* gh = getGameHandler(L); gh && gh->getChatHandler()) {
                for (const auto& r : gh->getChatHandler()->channelRows()) {
                    if (!game::chat_channels::sameName(r.shortcut, name)) continue;
                    const auto t = zoneTexts(L);
                    if ((t.known ? t.realZone : zoneNameFromId(L)).empty()) return 0;
                    name = r.shortcut;
                    zone = static_cast<int>(r.id);
                    break;
                }
            }
            settleWindowChannels(L, *w, lua_tonumber(L, 1) == 1);
            lua_pushnumber(L, zone);
            for (const auto& c : w->channels)
                if (game::chat_channels::sameName(c.first, name)) return 1;
            w->channels.emplace_back(name, zone);
            saveInterfaceState();
            return 1;
        }},
                {"RemoveChatWindowChannel", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) || !lua_isstring(L, 2))   // 0x004ff0d0
                return luaL_error(L, "Usage: RemoveChatWindowChannel(index, \"channel\")");
            ChatWindowSettings* w = chatWindow(L, 1);
            const char* name = lua_isstring(L, 2) ? lua_tostring(L, 2) : nullptr;
            if (!w || !name) return 0;
            auto& v = w->channels;
            v.erase(std::remove_if(v.begin(), v.end(),
                        [&](const std::pair<std::string, int>& c) { return c.first == name; }),
                    v.end());
            saveInterfaceState();
            return 0;
        }},
                {"GetNumBattlefieldFlagPositions", [](lua_State* L) -> int {
            // Only when both are carried, for the reason the accessor gives:
            // one carrier cannot be told from the other, and the loop this
            // bounds draws a named flag texture per entry.
            // 0x0054a0e0: two when the second carrier slot holds a guid, one
            // when only the first does (0x0054b3f0 fills them from the last
            // back and clears the second for a single carrier).
            auto* gh = getGameHandler(L);
            const auto* first = bgEntryAt(gh, 1, 1);
            const auto* second = bgEntryAt(gh, 1, 2);
            lua_pushnumber(L, second && second->guid != 0 ? 2 : (first && first->guid != 0 ? 1 : 0));
            return 1;
        }},
                {"GetBattlefieldFlagPosition",     lua_GetBattlefieldFlagPosition},
                // Time left on a loot roll that is not running, which
                // GroupLootFrame compares against a bar range at once.
                // How many levels the map being shown has, which is all that
                // shows or hides the world map's level dropdown and its two
                // arrows (WorldMapLevelDropDown_Update). Answering none had both
                // hidden everywhere - including on Northrend, whose map has two.
                //
                // 0x00546190 counts the distinct floor numbers of every
                // DungeonMap.dbc row on the shown area's *map* - the floors
                // belong to the map, not to the area, so every Northrend zone
                // answers two and a Kalimdor zone none - and adds a level of its
                // own for the areas whose WorldMapArea default floor is the -1
                // that means "a surface sits above these floors".
                {"GetNumDungeonMapLevels", [](lua_State* L) -> int {
            auto* svc = getLuaServices(L);
            lua_pushnumber(L, svc && svc->getMapDungeonLevelCount
                                 ? svc->getMapDungeonLevelCount() : 0);
            return 1;
        }},
                // Which page a multi-cast button reads its actions from, added
                // to NUM_ACTIONBAR_PAGES by ActionButton_CalculateAction for a
                // button whose buttonType is MULTICASTACTIONBUTTON
                // (actionbutton.lua:146). It is not a state and was never read
                // as one: the client's binding (0x005b71e0) is one fldl of the
                // double 6.0 at 0x00a0b708 and a push of it - nothing read
                // first. So those nine buttons sit on page 12, slots 133..141,
                // bar on screen or not; the zero here did not mean "no
                // multi-cast bar", it put them on page 6, on top of the main
                // bar's own buttons. WoWee draws that bar itself (the Totems
                // takeover covers MultiCastActionBarFrame), so this only
                // decides where a FrameXML-side button looks.
                //
                // The same address is what the table hands GetNumGlyphSockets,
                // whose body here is six as well (lua_quest_api.cpp): the
                // linker folded two bindings that each push the one pooled
                // 6.0, so both sixes are the client's own number and not a
                // count either of them works out.
                {"GetMultiCastBarOffset", [](lua_State* L) -> int {
            lua_pushnumber(L, 6.0);
            return 1;
        }},
                // Which extra action bar the current form or stance uses.
                // actionbutton.lua adds it to NUM_ACTIONBAR_PAGES to pick the
                // page a bonus button reads from, so a flat zero left a druid
                // or a warrior looking at the wrong page in every form.
                //
                // 0x005a7f20 answers DAT_00c1e59c, which 0x005a83c0 sets from
                // the form's SpellShapeshiftForm.dbc BonusActionBar (5 for the
                // pet's actions or a form's preset spells).
                {"GetBonusBarOffset", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? static_cast<double>(gh->getBonusActionBarOffset()) : 0.0);
            return 1;
        }},
                {"GetNumBattlegroundTypes",  lua_GetNumBattlegroundTypes},
                {"GetBattlegroundInfo",      lua_GetBattlegroundInfo},
                {"RequestBattlegroundInstanceInfo", lua_RequestBattlegroundInstanceInfo},
                // Which of those levels is showing, one-based, or zero for
                // none - the number the dropdown lights, the quest log passes on
                // to open a map (questlogframe.lua) and the battlefield minimap
                // picks its art with. 0x00544fc0 reads the DungeonMap row the
                // map has selected and answers its floor, shifted up by one for
                // the areas that carry a surface level - where no selection
                // answers one rather than none, which is what the arrows count
                // on: they step from one to two and never back off the bottom.
                {"GetCurrentMapDungeonLevel", [](lua_State* L) -> int {
            auto* svc = getLuaServices(L);
            lua_pushnumber(L, svc && svc->getMapDungeonLevel
                                 ? svc->getMapDungeonLevel() : 0);
            return 1;
        }},
                {"Sound_GameSystem_GetNumOutputDrivers", lua_Sound_GetNumOutputDrivers},
                {"Sound_ChatSystem_GetNumInputDrivers",  lua_ReturnZero},
                {"Sound_ChatSystem_GetNumOutputDrivers", lua_ReturnZero},
                {"Sound_ChatSystem_GetInputDriverNameByIndex",  lua_Sound_ChatSystem_GetInputDriverNameByIndex},
                {"Sound_ChatSystem_GetOutputDriverNameByIndex", lua_Sound_ChatSystem_GetOutputDriverNameByIndex},
                // Nothing selected, which is a number rather than
                // nothing: SkillFrame passes the result straight to
                // GetSkillLineInfo as an index.
                // Which row the skill list has selected. The client has no
                // opinion about it - it is what the player last clicked - so
                // it is held here, the way the friends and ignore lists are.
                //
                // Answering a constant zero meant no row ever matched, because
                // the list is one-based: SkillFrame_SetStatusBar compares each
                // row against this to decide which border to light, so nothing
                // ever looked selected however many times it was clicked.
                // Whether the floors being named sit under a surface level,
                // which decides whether the level dropdown names its entries by
                // the floor or by one below it (WorldMapLevelDropDown_Initialize
                // looks the label up as DUNGEON_FLOOR_<map><n> either way).
                // 0x00544c40 asks one question of the area being shown: is its
                // default floor the -1 that also adds a level above the floors.
                // Two maps in 3.3.5 answer it, and the rest answer nothing - not
                // false, which is what a flat answer here said for all of them.
                {"DungeonUsesTerrainMap", [](lua_State* L) -> int {
            auto* svc = getLuaServices(L);
            if (svc && svc->mapDungeonUsesTerrainMap && svc->mapDungeonUsesTerrainMap()) {
                luaPushOneOrNil(L, 1);
                return 1;
            }
            return 0;
        }},
                // GetChannelDisplayInfo(i) → name, header, collapsed,
                //   channelNumber, count, active, category, voiceEnabled,
                //   voiceActive
                //
                // header is FALSE, not "". An empty string is true in Lua, so
                // returning one marks every channel as a category header:
                // channelframe.lua does `if ( self.header )` and would draw
                // each row as a heading, then call ExpandChannelHeader on it.
                // GetChannelDisplayInfo(index) (0x004ff580) → name, header,
                // collapsed, channelNumber, count, active, category,
                // voiceEnabled, voiceActive for the pane's row: a header names
                // its category (CHANNEL_CATEGORY_GROUP/WORLD/CUSTOM, localized)
                // with its collapse flag and count; the group rows are
                // CHAT_MSG_PARTY, CHAT_MSG_RAID and CHAT_MSG_BATTLEGROUND with
                // their members;
                // a channel row gives its name and number under WORLD or
                // CUSTOM. The last is the selected row's 1.
                {"GetChannelDisplayInfo", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetChannelDisplayInfo(index)");
            auto* gh = getGameHandler(L);
            const long long index = std::llround(lua_tonumber(L, 1));
            const auto rows = channelDisplayRows(gh);
            if (index < 1 || static_cast<size_t>(index) > rows.size()) return 0;
            const auto& row = rows[static_cast<size_t>(index) - 1];
            static constexpr const char* kCategories[] = {
                "CHANNEL_CATEGORY_GROUP", "CHANNEL_CATEGORY_WORLD", "CHANNEL_CATEGORY_CUSTOM"};
            auto pushCount = [L](uint32_t n) { if (n) lua_pushnumber(L, n); else lua_pushnil(L); };
            const bool selected = selectedDisplayChannel() == index;
            if (row.kind == ChannelDisplayRow::Kind::Header) {
                const char* key = kCategories[row.category];
                lua_pushstring(L, game::interfaceString(key, key).c_str());
                lua_pushnumber(L, 1);
                if (channelHeaderCollapsed()[static_cast<size_t>(row.category)]) lua_pushnumber(L, 1);
                else lua_pushnil(L);
                lua_pushnil(L);
                pushCount(row.count);
                for (int i = 0; i < 4; ++i) lua_pushnil(L);
                return 9;
            }
            if (row.kind == ChannelDisplayRow::Kind::Channel) {
                lua_pushstring(L, row.slot->name.c_str());
                lua_pushnil(L);
                lua_pushnil(L);
                lua_pushnumber(L, row.slot->number);
                // The roster's size once it has come - the panel asks for it
                // with GetNumChannelMembers on the row it draws.
                pushCount(static_cast<uint32_t>(gh->getChannelRoster(row.slot->name).size()));
                const bool active = row.world ? !row.slot->pending : !row.slot->leaving;
                if (active) lua_pushnumber(L, 1); else lua_pushnil(L);
                lua_pushstring(L, row.world ? kCategories[1] : kCategories[2]);
            } else {
                const char* key = row.kind == ChannelDisplayRow::Kind::Party ? "CHAT_MSG_PARTY"
                                  : row.kind == ChannelDisplayRow::Kind::Raid  ? "CHAT_MSG_RAID"
                                                                               : "CHAT_MSG_BATTLEGROUND";
                lua_pushstring(L, game::interfaceString(key, key).c_str());
                lua_pushnil(L);
                lua_pushnil(L);
                lua_pushnil(L);
                pushCount(row.count);
                lua_pushnumber(L, 1);
                lua_pushstring(L, kCategories[0]);
            }
            lua_pushnil(L);                               // voiceEnabled
            if (selected) lua_pushnumber(L, 1); else lua_pushnil(L);
            return 9;
        }},
                // Whether the unit frames should draw their threat
                // indicator, which is the threatWarning CVar read against
                // where the player is. A flat false meant the Display panel's
                // aggro-warning dropdown set a value nothing ever looked at.
                {"IsThreatWarningEnabled", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            int setting = 3;
            if (auto it = cvarStore().find("threatwarning"); it != cvarStore().end()) {
                try { setting = std::stoi(it->second); } catch (const std::exception&) {}
            }
            bool on = false;
            switch (setting) {
                case 1: on = gh && gh->isInInstance(); break;
                case 2: on = gh && !gh->getPartyData().members.empty(); break;
                case 0: on = false; break;
                default: on = true; break;    // 3 and anything else (0x00519df0)
            }
            luaPushOneOrNil(L, on ? 1 : 0);
            return 1;
        }},
                // IsAutoRepeatAction(slot) (0x005a9c10 -> 0x005a9470): 1 while
                // the slot's spell is the repeating one running (0x007fe130,
                // DAT_00d397d0), not whenever Auto Shot or Shoot sits there.
                {"IsAutoRepeatAction", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int slot = static_cast<int>(luaL_optnumber(L, 1, 0)) - 1;
            bool repeating = false;
            if (gh && slot >= 0) {
                const auto& bar = gh->getActionBar();
                if (slot < static_cast<int>(bar.size()) &&
                    bar[slot].type == game::ActionBarSlot::SPELL) {
                    repeating = bar[slot].id != 0 && bar[slot].id == gh->autoRepeatSpellId();
                }
            }
            luaPushOneOrNil(L, repeating);
            return 1;
        }},
                // No, and deliberately no even on macOS, which this client does
                // run on. It gates two things. The first is the game menu's Mac
                // Options button, and the panel behind it is Blizzard's movie
                // recorder and compression settings - every one of which this
                // client has nothing behind, so answering yes would add a
                // button that opens a window of dead controls. The second is
                // the Mac spelling of key names in binding text, which is
                // cosmetic and wrong in the smaller direction.
                //
                // Turn this on with the recorder, not before it.
                // nil, 0x00510b90 - the same function the Windows build
                // registers for IsLinuxClient.
                {"IsMacClient",              lua_ReturnNil},
                {"IsLinuxClient",            lua_ReturnNil},
                // IsWindowsClient() (0x004dce40): 1. IsDebugBuild()
                // (0x0050fe80): false.
                {"IsWindowsClient", [](lua_State* L) -> int { lua_pushnumber(L, 1); return 1; }},
                {"IsDebugBuild", [](lua_State* L) -> int { lua_pushboolean(L, 0); return 1; }},
                // GameMovieFinished() (0x0051d590 -> 0x00518870):
                // CMSG_COMPLETE_MOVIE, only while the server's movie plays
                // (0x00bd0800).
                {"GameMovieFinished", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->gameMovieFinished();
            return 0;
        }},
                // ReplaceTradeEnchant() (0x00510b80 -> 0x0080c5f0): the Yes
                // on TRADE_REPLACE_ENCHANT. The spell is still waiting for its
                // item, and goes at the trade window's untraded slot now -
                // then ends on the client's side (0x00806200(cast, 0, 0, 0x1b)).
                {"ReplaceTradeEnchant", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (auto* inv = gh ? gh->getInventoryHandler() : nullptr) inv->castPendingAtTradeSlot(true);
            return 0;
        }},
                // IsPartyLeader() - whether *this* player leads the group.
                //
                // The client has known this all along: the party data carries a
                // leader guid and PARTY_LEADER_CHANGED is fired when it moves.
                // Answering a flat false told FrameXML the player never leads,
                // which is what gates the leader-only entries on the unit
                // right-click menus and the loot-method controls.
                {"IsPartyLeader", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) { luaPushOneOrNil(L, 0); return 1; }
            const uint64_t leader = gh->getPartyData().leaderGuid;
            luaPushOneOrNil(L, leader != 0 && leader == gh->getPlayerGuid());
            return 1;
        }},
                {"UnitFactionGroup",         lua_UnitFactionGroup},
                // HasPetSpells() → numSpells, petToken
                //
                // Answering nil meant the pet tab was never set up, so a hunter
                // or a warlock with a pet out had no pet spell book at all -
                // SpellBookFrame_Update only calls SpellBookFrame_SetTabType
                // for it when this says there are spells.
                //
                // Both values or neither: the tab's label is built as
                // _G["PET_TYPE_"..token], which raises on a nil token. Only two
                // of those globals exist, DEMON and PET, and WoW picks the
                // first for warlocks and the second for everyone else.
                {"HasPetSpells", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // 0x0053dd30: nil, nil without pet spells.
            if (!gh) { lua_pushnil(L); lua_pushnil(L); return 2; }
            const auto spells = gh->getPetBookSpells();
            if (spells.empty()) { lua_pushnil(L); lua_pushnil(L); return 2; }
            lua_pushnumber(L, static_cast<lua_Number>(spells.size()));
            constexpr uint8_t kWarlock = 9;
            lua_pushstring(L, gh->getPlayerClass() == kWarlock ? "DEMON" : "PET");
            return 2;
        }},
                // The death knight rune bar, which this client has tracked
                // since it started parsing rune state and never answered for.
                // runeframe.lua is reached through the player frame, handed
                // over by default, so a death knight has been looking at six
                // runes drawn from a nil type and no cooldown at all.
                //
                // RuneType here is Blood, Unholy, Frost, Death from zero;
                // runeframe.lua numbers the same four from one.
                {"GetRuneType", [](lua_State* L) -> int {
            // 0x006131e0 asks for the slot only once there is a player to ask about,
            // and its usage line carries the C name.
            if (auto* g = getGameHandler(L); g && g->isInWorld() && !lua_isnumber(L, 1))
                return luaL_error(L, "Usage: Script_GetRuneType(slot)");
            auto* gh = getGameHandler(L);
            const int id = static_cast<int>(luaL_optinteger(L, 1, 0));
            if (!gh || id < 1 || id > game::runes::kMax) { lua_pushnil(L); return 1; }
            lua_pushinteger(L, static_cast<lua_Integer>(gh->getPlayerRunes().type[static_cast<size_t>(id) - 1]) + 1);
            return 1;
        }},
                // GetRuneCooldown(id) -> start, duration, runeReady
                // (0x00613020): when its cooldown began, in seconds of
                // GetTime's clock, the inverse of its type's regen rate
                // (PLAYER_RUNE_REGEN, 0 under 0.01), and whether it has none
                // running.
                {"GetRuneCooldown", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // A slot past the eight is the error 'Invalid slot', asked before
            // the player is (0x00613053 -> 0x00613113); no player, nothing.
            const long long id = luaTruncated(lua_tonumber(L, 1));
            if (id < 1 || id > game::runes::kMax) return luaL_error(L, "Invalid slot");
            if (!gh || !gh->isInWorld()) return 0;
            const auto& runes = gh->getPlayerRunes();
            const auto i = static_cast<size_t>(id) - 1;
            const float rate = gh->runeRegen()[runes.type[i] & 3];
            lua_pushnumber(L, static_cast<double>(runes.start[i]) * 0.001);
            lua_pushnumber(L, rate <= 0.01f ? 0.0 : 1.0 / rate);
            lua_pushboolean(L, runes.start[i] == 0);
            return 3;
        }},
                // GetRuneCount(id) (0x00613140): 1 for a ready rune, else 0.
                {"GetRuneCount", [](lua_State* L) -> int {
            // No player: nothing, before the slot is looked at; then the
            // usage line for a non-number; a slot past the eight, nothing.
            auto* gh = getGameHandler(L);
            if (!gh || !gh->isInWorld()) return 0;
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetRuneCount(slot)");
            const long long id = luaTruncated(lua_tonumber(L, 1));
            if (id < 1 || id > game::runes::kMax) return 0;
            lua_pushnumber(L, (gh->getPlayerRunes().ready & (1u << (id - 1))) != 0 ? 1.0 : 0.0);
            return 1;
        }},
                // The selection is the panel's own state and nothing else
                // reads it, so it lives here and round-trips. Answering nil
                // for the getter meant the highlight never moved.
                // GetSelectedDisplayChannel (0x004ffa10): the selected row, or
                // nil with none selected - where this answered 0.
                {"GetSelectedDisplayChannel", [](lua_State* L) -> int {
            if (selectedDisplayChannel() > 0) lua_pushnumber(L, selectedDisplayChannel());
            else lua_pushnil(L);
            return 1;
        }},
                // Whether the player owns the channel that panel has selected.
                // It answered a flat false, and that is the whole of whether
                // Make Moderator and Remove Moderator appear on the unit menu -
                // so ChannelModerator and ChannelUnmoderator were built and
                // could not be reached from the place that names them.
                //
                // Ownership comes from SMSG_CHANNEL_NOTIFY's OWNER_CHANGED,
                // whose guid is the new owner's: Channel::MakeOwnerChanged
                // writes _ownerGUID into it. The index is the panel's own
                // one-based one, the same GetChannelDisplayInfo reads.
                {"IsDisplayChannelOwner", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int sel = selectedDisplayChannel();
            if (!gh || sel < 1) { luaPushOneOrNil(L, 0); return 1; }
            const auto* slot = displayChannelSlot(gh, sel);
            luaPushOneOrNil(L, slot && gh->ownsChatChannel(slot->name) ? 1 : 0);
            return 1;
        }},
                // IsDisplayChannelModerator() (0x004ffae0): the same channel
                // lookup as the binding above and one flag test wider - the
                // byte is read as & 3 instead of & 1, so the owner counts here.
                //
                // The byte itself is the local player's own row of that
                // channel's roster: the roster walk copies the whole thing, wire
                // flags and the three bits the client ORs on for itself at
                // 0x20/0x40/0x80 (00500000.c:3186-3220, none of which & 1 or & 3
                // can see), and does it into one global only for the row whose
                // guid pair matches the local player's. Whose channel that byte
                // describes is therefore whichever roster arrived last, and a
                // channel switch can leave it behind; reading the selected
                // channel's own roster says what is meant and cannot go stale.
                // The roster only exists once something asked for it, which the
                // panel does with GetNumChannelMembers when a row is clicked -
                // before the menu that asks this is built.
                //
                // The reference tests one dword of the channel record first and
                // answers nil when it reads above -1. No instruction carries
                // that address but the two bindings themselves, so it is not
                // modelled here - the same call the binding above made.
                //
                // Outside voice chat this is reached for one thing: the "Invite"
                // entry a custom channel's row menu gets (channelframe.lua:459),
                // which leads to InviteToChannel. The unit menu asks it twice
                // more (unitpopup.lua:853,865), both under IsVoiceChatEnabled()
                // and GetVoiceStatus(), which are answered no, so those two stay
                // out of reach either way.
                {"IsDisplayChannelModerator", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int sel = selectedDisplayChannel();
            if (!gh || sel < 1) return luaReturnNil(L);
            const auto* slot = displayChannelSlot(gh, sel);
            if (!slot) return luaReturnNil(L);
            const uint64_t self = gh->getPlayerGuid();
            bool moderator = false;
            for (const auto& m : gh->getChannelRoster(slot->name)) {
                if (m.guid != self) continue;
                moderator = m.owner || m.moderator;
                break;
            }
            luaPushOneOrNil(L, moderator ? 1 : 0);
            return 1;
        }},
                // SetSelectedDisplayChannel(row) (0x00504e50): the row, rounded,
                // selected, and its roster asked for.
                {"SetSelectedDisplayChannel", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return 0;
            selectedDisplayChannel() = static_cast<int>(std::lround(lua_tonumber(L, 1)));
            if (auto* gh = getGameHandler(L)) {
                if (const auto* slot = displayChannelSlot(gh, selectedDisplayChannel()))
                    requestDisplayRoster(gh, slot->name);
            }
            return 0;
        }},
                // ExpandChannelHeader(index) / CollapseChannelHeader(index)
                // (0x00505360, 0x005052e0): the category of the header on that
                // row opens or closes, the rows are laid out again and
                // CHANNEL_UI_UPDATE fires (0x00504840(1)); a row that is not
                // a header does nothing.
                {"ExpandChannelHeader", [](lua_State* L) -> int { return setChannelHeader(L, false); }},
                {"CollapseChannelHeader", [](lua_State* L) -> int { return setChannelHeader(L, true); }},
                // Who is in a channel. The server sends a roster only on
                // request and this client never asks, so there is nobody to
                // report; the count above is zero for the same reason.
                // GetNumChannelMembers(channelIndex) - how many are in it, and
                // the request that makes that true. The panel calls this in
                // statement position when a channel row is clicked, which is
                // the only thing that asks the server for a roster at all.
                // GetNumChannelMembers(row) (0x00505190): the count, or nil
                // when there is none yet - the roster asked for once, when the
                // row names a channel other than the one last asked about.
                {"GetNumChannelMembers", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh || !lua_isnumber(L, 1)) return luaReturnNil(L);
            const int channel = static_cast<int>(std::lround(lua_tonumber(L, 1)));
            const auto* slot = displayChannelSlot(gh, channel);
            if (!slot) return luaReturnNil(L);
            requestDisplayRoster(gh, slot->name);
            const size_t n = gh->getChannelRoster(slot->name).size();
            if (n == 0) return luaReturnNil(L);
            lua_pushnumber(L, static_cast<lua_Number>(n));
            return 1;
        }},
                // GetChannelRosterInfo(channelIndex, rosterIndex) →
                //   name, owner, moderator, muted, active, enabled
                //
                // The list was printed to chat and dropped, so the channel
                // panel had nothing to draw and reported every channel as
                // empty. The last two are about voice chat, which this client
                // has none of.
                {"GetChannelRosterInfo", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int channel = static_cast<int>(luaL_optnumber(L, 1, 0));
            const int member = static_cast<int>(luaL_optnumber(L, 2, 0));
            if (!gh || channel < 1 || member < 1) { return luaReturnNil(L); }
            const auto* slot = displayChannelSlot(gh, channel);
            if (!slot) { return luaReturnNil(L); }
            const auto& roster = gh->getChannelRoster(slot->name);
            if (member > static_cast<int>(roster.size())) { return luaReturnNil(L); }
            const auto& m = roster[static_cast<size_t>(member) - 1];
            // 0x00504f30: a member whose name is not known yet is UNKNOWN.
            if (m.name.empty()) lua_getglobal(L, "UNKNOWN");
            else lua_pushstring(L, m.name.c_str());     // 1: name
            if (lua_isnil(L, -1)) { lua_pop(L, 1); lua_pushstring(L, "Unknown"); }
            luaPushOneOrNil(L, m.owner ? 1 : 0);        // 2: owner
            luaPushOneOrNil(L, m.moderator ? 1 : 0);    // 3: moderator
            luaPushOneOrNil(L, m.muted ? 1 : 0);        // 4: muted
            luaPushOneOrNil(L, 0);                      // 5: active (voice)
            luaPushOneOrNil(L, 0);                      // 6: enabled (voice)
            return 6;
        }},
                // The countdown the Wintergrasp zone-info line and the
                // battleground frame's timer both print, in whole seconds.
                //
                // 0x005435a0 asks 0x00548d10 for two world states. It looks at
                // 3801 first: absent or zero, the binding returns without
                // pushing anything, which is the nil both lines test. Then
                // 4354 minus the world state clock - time() shifted by whatever
                // SMSG_WORLD_STATE_UI_TIMER_UPDATE said the server's time is
                // (0x005486e0 sets the shift, 0x00548700 reads through it) -
                // and the record holds an absolute epoch second, so the
                // difference is the time left. The result is clamped at zero,
                // and an absent 4354 counts as a zero value rather than as
                // missing, so that answers 0: the battleground frame's
                // WINTERGRASP_IN_PROGRESS branch.
                {"GetWintergraspWaitTime", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return luaReturnNil(L);
            if (gh->getWorldState(game::world_state_ui::kWintergraspTrackedState).value_or(0) == 0)
                return luaReturnNil(L);
            const int64_t endsAt = static_cast<int32_t>(
                gh->getWorldState(game::world_state_ui::kWintergraspNextBattleState).value_or(0));
            const int64_t left = endsAt - gh->worldStateNow();
            lua_pushnumber(L, static_cast<double>(left < 0 ? 0 : left));
            return 1;
        }},
                {"GetNumWorldStateUI",       lua_GetNumWorldStateUI},
                {"GetWorldStateUIInfo",      lua_GetWorldStateUIInfo},
                // Whether the player is standing on a world PvP objective.
                //
                // This gates the whole of uiType 1 in worldstateframe, and the
                // CVar it is gated behind defaults to "2" - show these only in
                // a PvP area - so a flat false hid every world PvP objective
                // display anywhere but inside a battleground, where the
                // instanceType check lets them through instead. The note that
                // stood here said the branch is unreachable; the branch is
                // reachable and this was what closed it.
                //
                // Answered from AreaTable's Flags against the *area* under the
                // player rather than the zone: the bit sits on the subzone -
                // Halaa, The Overlook, the Plaguelands towers - and resolving
                // to the zone loses it. Wintergrasp is marked with a flag of
                // its own and is the one that would have survived either way.
                {"IsSubZonePVPPOI", [](lua_State* L) -> int {
            auto* svc = getLuaServices(L);
            const bool on = svc && svc->isOnOutdoorPvpObjective &&
                            svc->isOnOutdoorPvpObjective();
            luaPushOneOrNil(L, on ? 1 : 0);
            return 1;
        }},
                {"GetNumVoiceSessions",      lua_ReturnZero},
                // Asked from WorldMapFrame_OnUpdate, so every frame the map is
                // open. The handler throttles and refuses outside a
                // battleground; before this nothing ever asked, and the reply
                // that fills the position list is only ever sent on request -
                // so the list was empty for FrameXML's map and for this
                // client's own minimap alike.
                {"RequestBattlefieldPositions", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->requestBattlefieldPositions();
            return 0;
        }},
                // Re-positions four arrow actors the client keeps for itself,
                // which are not the arrows this interface draws. 0x00545fe0 is
                // a thunk onto 0x005449f0: it walks four objects held at
                // 0x00be8ee8, 0x00be8ef0, 0x00be8eec and 0x00be8ef4, updates one
                // only while it exists, holds something at +0x2a0 and a
                // 0x00824f00(0, 0) lookup succeeds, and the same routine copies
                // what the unit's vtable slot 0x34 answers - the facing, of the
                // same pair that answers a map position - into each object's
                // float at +0x328. One of the four is built around
                // "Interface\\Minimap\\MinimapArrow.mdx". The player arrow and
                // the quest pins this tree moves are named frames, and the two
                // verbs for those (ShowWorldMapArrowFrame and
                // PositionWorldMapArrowFrame, above) are both answered.
                {"UpdateWorldMapArrowFrames",   lua_UpdateWorldMapArrowFrames},
                {"Sound_GameSystem_GetOutputDriverNameByIndex", lua_Sound_GetOutputDriverNameByIndex},
                {"PlaySound",           lua_PlaySound},
                {"PlaySoundFile",       lua_PlaySoundFile},
                {"PlayMusic",           lua_PlayMusic},
                {"StopMusic",           lua_StopMusic},
                {"GetPlayerMapPosition", lua_GetPlayerMapPosition},
                {"GetPlayerFacing",     lua_GetPlayerFacing},
                {"GetCVar",             lua_GetCVar},
                {"GetCVarBool",         lua_GetCVarBool},
                {"SetCVar",             lua_SetCVar},
                {"GetLocale",         lua_GetLocale},
                // ReportBug(text) and ReportSuggestion(text) (0x00510930,
                // 0x00510980): CMSG_BUG with the client's report.
                {"ReportBug", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: ReportBug(\"description\")");
            if (auto* gh = getGameHandler(L)) gh->sendBugReport(0, lua_tostring(L, 1));
            return 0;
        }},
                {"ReportSuggestion", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: ReportSuggestion(\"description\")");
            if (auto* gh = getGameHandler(L)) gh->sendBugReport(1, lua_tostring(L, 1));
            return 0;
        }},
                // Gender-aware lookup of a global string by token name.
                //
                // The reputation list is the caller that matters:
                // ReputationFrame_Update builds each row's standing label as
                // GetText("FACTION_STANDING_LABEL"..standingID, gender), and an
                // unbound global there is not a blank label but an error that
                // takes the whole list down with it.
                {"GetText", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetText(\"token\" [,gender] [,ordinal])");   // 0x0081b720
            const char* token = luaL_optstring(L, 1, nullptr);
            if (!token) { lua_pushstring(L, ""); return 1; }
            // globalstrings.lua carries FACTION_STANDING_LABEL3_FEMALE beside
            // FACTION_STANDING_LABEL3, so a gendered token wins when it exists.
            // 2 = male, 3 = female; 1 and absent mean neuter/unknown.
            const int gender = static_cast<int>(luaL_optnumber(L, 2, 0));
            const char* suffix = gender == 3 ? "_FEMALE" : (gender == 2 ? "_MALE" : nullptr);
            if (suffix) {
                lua_getglobal(L, (std::string(token) + suffix).c_str());
                if (lua_isstring(L, -1)) return 1;
                lua_pop(L, 1);
            }
            lua_getglobal(L, token);
            if (lua_isstring(L, -1)) return 1;
            lua_pop(L, 1);
            // A token with no string behind it shows as itself rather than as
            // nil, which would clear whatever label asked for it.
            lua_pushstring(L, token);
            return 1; }},
                {"GetBuildInfo",      lua_GetBuildInfo},
                // FrameXML_Debug([level]) (0x0050f830): the XML loader's debug
                // level, set from a number (cut to a whole one) and answered
                // either way. WoWee's loader logs the same at every level.
                {"FrameXML_Debug", [](lua_State* L) -> int {
            static int level = 0;
            if (lua_isnumber(L, 1)) level = luaToClientInt(L, 1);
            lua_pushnumber(L, level);
            return 1;
        }},
                {"GetCurrentMapAreaID", lua_GetCurrentMapAreaID},
                {"SetMapToCurrentZone", lua_SetMapToCurrentZone},
                {"GetCurrentMapContinent", lua_GetCurrentMapContinent},
                {"GetCurrentMapZone",   lua_GetCurrentMapZone},
                {"SetMapZoom",          lua_SetMapZoom},
                {"GetMapContinents",    lua_GetMapContinents},
                {"GetMapZones",         lua_GetMapZones},
                {"GetNumMapLandmarks",  lua_GetNumMapLandmarks},
                // The rest of the world map's own calls. None of them was
                // bound, and two run on every open: WorldMapFrame_OnUpdate
                // asks UpdateMapHighlight for whatever is under the cursor on
                // every frame the mouse is over the map, and the zoom-out
                // button reaches ZoomOut whenever the map is not a continent.
                //
                // Answered rather than filled in. This client draws its own
                // world map and keeps its zones, overlays and area POIs in
                // rendering/world_map, which no callback reaches from here yet
                // - so these say "nothing there" honestly instead of raising,
                // and the map opens empty rather than not at all.
                //
                // Nothing under the cursor: eight values, and the first is the
                // area name the label is set from. Nil leaves it blank, which
                // is what a cursor over no zone should do.
                // UpdateMapHighlight(x, y) →
                //   name, fileName, texPercentageX, texPercentageY,
                //   textureX, textureY, scrollChildX, scrollChildY
                //
                // Asked on every frame the cursor is over the map, and only
                // the first value is read for anything this client can answer:
                // WorldMapFrame_OnUpdate sets the area label from it. The
                // other seven place a highlight *texture* over the zone, which
                // needs the per-zone highlight art the client's own map layer
                // loads on demand - nil leaves the label named and the glow
                // off, which is the honest half.
                {"UpdateMapHighlight", [](lua_State* L) -> int {
            // 0x00545110 (T490): two numbers or the usage line.
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2)) return luaL_error(L, "Usage: UpdateMapHighlight(x, y)");
            auto* svc = getLuaServices(L);
            const float u = static_cast<float>(luaL_optnumber(L, 1, -1.0));
            const float v = static_cast<float>(luaL_optnumber(L, 2, -1.0));
            // 0x00545110: the name, and where the highlight is to be drawn -
            // its texture's folder, the part of the texture used, its size
            // and its place on the map - which WorldMapButton_OnUpdate hands
            // WorldMapHighlight. Nil for the texture and zeros where there
            // is no highlight, and two nils where there is nothing at all.
            LuaServices::MapHighlightAnswer a;
            if (svc && svc->getMapHighlightAt) a = svc->getMapHighlightAt(u, v);
            if (a.name.empty()) lua_pushnil(L); else lua_pushstring(L, a.name.c_str());
            if (a.fileName.empty()) lua_pushnil(L); else lua_pushstring(L, a.fileName.c_str());
            for (float f : {a.texCoordX, a.texCoordY, a.textureX, a.textureY, a.scrollX, a.scrollY})
                lua_pushnumber(L, f);
            return 8;
        }},
                // Clicking a continent drills into the zone under the point.
                // Doing nothing leaves the map where it was, which is a map
                // that does not zoom rather than one that zooms wrongly.
                // Clicking a continent drills into the zone under the point,
                // which is the same ZMP lookup the hover uses.
                // ProcessMapClick(x, y) (0x00546e80): two numbers or the usage line.
                {"ProcessMapClick", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: ProcessMapClick(x, y)");
            auto* svc = getLuaServices(L);
            if (svc && svc->clickMapPoint) {
                svc->clickMapPoint(static_cast<float>(luaL_optnumber(L, 1, -1.0)),
                                   static_cast<float>(luaL_optnumber(L, 2, -1.0)));
            }
            fireWorldMapUpdate(L);
            return 0;
        }},
                // Zoom out one step. SetMapZoom answers the continent and
                // cosmic cases beside it, and FrameXML only reaches this one
                // once a dungeon level is showing - which is what the three
                // floor bindings now let it pick. From a floor the map does not
                // step out a level at all: it shows the area that floor's own
                // row belongs to.
                {"ZoomOut", [](lua_State* L) -> int {
            auto* svc = getLuaServices(L);
            if (svc && svc->zoomMapOut) svc->zoomMapOut();
            fireWorldMapUpdate(L);
            return 0;
        }},
                // Show a zone by its WorldMapArea id. Nothing at all before,
                // which is how the quest log's "show on map" and the map's own
                // windowed-size toggle both landed wherever the map already
                // was.
                // SetMapByID(mapID) (0x00546c50): a number or the usage line.
                {"SetMapByID", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetMapByID(mapID)");
            auto* svc = getLuaServices(L);
            const auto id = static_cast<uint32_t>(lua_tonumber(L, 1));
            if (svc && svc->setMapWorldAreaId && id != 0) svc->setMapWorldAreaId(id);
            fireWorldMapUpdate(L);
            return 0;
        }},
                // The level dropdown's pick and its two arrows, which hand the
                // level straight over. It is one-based, one past the floor for
                // the areas that carry a surface level (there, level one is no
                // floor at all - the client stores -1 for it), and a level that
                // no floor row of this map answers changes nothing whatever
                // (0x00547b80, then the row scan at 0x00547a70).
                //
                // Nothing is answered either way. What the client does after a
                // pick that took is re-run its whole map refresh (0x0050f490 ->
                // 0x00546310), which is the update below.
                {"SetDungeonMapLevel", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetDungeonMapLevel(level)");   // 0x00547b80
            auto* svc = getLuaServices(L);
            const int level = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (svc && svc->setMapDungeonLevel && svc->setMapDungeonLevel(level))
                fireWorldMapUpdate(L);
            return 0;
        }},
                // ClickLandmark(mapLinkID) - clicking a pin that leads
                // somewhere.  0x00546ef0 looks the link up by key in a table of
                // its own (key range 0x00ad36e4..0x00ad36e0, key to row at
                // 0x00ad36f4), then walks the *other* list the map change built:
                // 0x00546310 fills a second array alongside the pins -
                // 0x00be8ee4 ids at 0x00be8f2c - by going over the table at
                // 0x00ad4f0c rows / 0x00ad4f20 (stride 0x44), keeping a row
                // whose second dword is the map being shown and, of the
                // up-to-four ids in its dwords 2..5, the first that lands on a
                // row with +0x28 at zero or above whose +0xc answers at
                // 0x00546100 for this player.  What is stored is that row's own
                // id.  Clicking then looks each stored id up at 0x00ad4edc and
                // wants the row it finds to have its second dword equal the
                // clicked link's second dword, and hands the map-change routine
                // that row's first dword with the link as its third argument -
                // which is how a pin opens a map instead of a tooltip.  Neither
                // table is named; AreaGroup.dbc's shape (an id, a map, four area
                // ids) is the nearest thing to the 0x44-stride one and it is not
                // it, being 8 fields and 32-byte records.  And no pin answered
                // here carries a mapLinkID, so nothing is clickable yet.
                //
                // Two steps of 0x00546ef0 are worth having written down for
                // whoever names that table: the argument is checked against the
                // WorldMapLink table's own id range first (0x00ad36e4 below,
                // 0x00ad36e0 above, the index array at 0x00ad36f4) and a link
                // outside it answers nothing at all rather than a failed lookup;
                // and the map-change routine is then called as
                // 0x00546310(-2, area id, link id).  That routine is the world
                // map's one way to change what is shown - twenty-three call sites
                // across the map code, five of them passing the same -2 - so an
                // answer here has somewhere to go; it is the id table, not the
                // missing verb, that holds this up.
                // ClickLandmark(mapLinkID) (0x00546ef0): a number or the usage
                // line, rounded. The link is a DungeonMap row: the map shows
                // the WorldMapArea of that row's map, at the row's floor
                // (0x00546310 with -2). A link with no row, or no area for
                // its map, does nothing.
                {"ClickLandmark", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: ClickLandmark(mapLinkID)");
            const long link = std::lround(lua_tonumber(L, 1));
            auto* gh = getGameHandler(L);
            auto* svc = getLuaServices(L);
            auto* am = gh ? gh->services().assetManager : nullptr;
            if (!svc || !svc->setMapWorldAreaId || !am || !am->isInitialized() || link <= 0) return 0;
            // DungeonMap: ID, MapID, FloorIndex. WorldMapArea: ID, MapID, ...
            auto floors = am->loadDBCOptional("DungeonMap.dbc");
            auto areas = am->loadDBCOptional("WorldMapArea.dbc");
            if (!floors || !floors->isLoaded() || floors->getFieldCount() < 3 ||
                !areas || !areas->isLoaded() || areas->getFieldCount() < 2) return 0;
            const int32_t row = floors->findRecordById(static_cast<uint32_t>(link));
            if (row < 0) return 0;
            const uint32_t mapId = floors->getUInt32(static_cast<uint32_t>(row), 1);
            const uint32_t floor = floors->getUInt32(static_cast<uint32_t>(row), 2);
            for (uint32_t r = 0; r < areas->getRecordCount(); ++r) {
                if (areas->getUInt32(r, 1) != mapId) continue;
                svc->setMapWorldAreaId(areas->getUInt32(r, 0));
                if (svc->setMapDungeonLevel) svc->setMapDungeonLevel(static_cast<int>(floor));
                fireWorldMapUpdate(L);
                break;
            }
            return 0;
        }},
                // The pins on the shown map: counted by GetNumMapLandmarks and
                // described by GetMapLandmarkInfo, whose note above is where the
                // reference's own families are worked out.
                {"GetMapLandmarkInfo",  lua_GetMapLandmarkInfo},
                {"GetMapOverlayInfo",   lua_GetMapOverlayInfo},
                // Which map a quest wants opened, and on which dungeon floor
                // (0x005e56c0 -> 0x005e2b60). Chosen off the quest POI list -
                // the areas the server sent for the quests in the log - and
                // against the map that is showing, which is why FrameXML shows
                // WorldMapFrame before asking: with the map closed the answer
                // is the pair of zeroes. Those zeroes are also what "no such
                // map" answers with, and it is a pair of zeroes rather than
                // nil because that is what the caller tests:
                // WorldMap_OpenToQuest asks `if ( mapID ~= 0 )` and then
                // `if ( floorNumber ~= 0 )`, and nil ~= 0 is true in Lua - so
                // answering nil ran both branches, on the path the quest
                // tracker takes every time a tracked quest is clicked.
                //
                // What is not here is the reference's last resort: with no
                // area listed for the quest it walks the quest's zone up its
                // AreaTable parents and opens the WorldMapArea row of the
                // top of that chain at floor 0, which needs both tables where
                // this has only the POI list. So a quest the server gave no
                // points of interest for leaves the map where it was.
                {"GetQuestWorldMapAreaID", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) {
                return luaL_error(L, "Usage: GetQuestWorldMapAreaID(questID)");
            }
            const auto [mapId, floorNumber] =
                questPoiOpenTarget(L, static_cast<int32_t>(lua_tonumber(L, 1)));
            lua_pushnumber(L, mapId);      // a WorldMapArea id
            lua_pushnumber(L, floorNumber);  // a DungeonMap floor
            return 2; }},
                // GetNumQuestItemDrops and GetQuestLogItemDrop are registered
                // with the rest of the quest log's readers (lua_quest_api.cpp):
                // both are asked about a quest log index, and the quest's items
                // live with its objectives rather than with the map.
                // Two debug readers, for the zone-map overlay Blizzard ships
                // switched off. Nothing here has a debug zone map at all, and
                // the client agrees: one 3-byte `return 0` stands behind both
                // GetMapDebugObjectInfo and HasDebugZoneMap in its method table
                // (0x008e5250) - see the note at GetNumMapDebugObjects.
                {"GetDebugZoneMap",        lua_ReturnNil},
                {"GetMapDebugObjectInfo",  lua_ReturnNil},
                {"GetTrackingTexture",  lua_GetTrackingTexture},
                {"GetNumTrackingTypes", lua_GetNumTrackingTypes},
                {"GetTrackingInfo",     lua_GetTrackingInfo},
                {"__WoweeActiveTrackingSpell", lua_ActiveTrackingSpell},
                {"SetTracking",         lua_SetTracking},
                {"GetZoneText",          lua_GetZoneText},
                {"GetRealZoneText",      lua_GetRealZoneText},
                {"GetSubZoneText",       lua_GetSubZoneText},
                {"GetMinimapZoneText",   lua_GetMinimapZoneText},
                {"GetGameTime",             lua_GetGameTime},
                {"CombatLog_Object_IsA", lua_CombatLog_Object_IsA},
                {"GetNumAddOns",      lua_GetNumAddOns},
                {"GetAddOnInfo",      lua_GetAddOnInfo},
                // Turning an addon off, which the "an addon did something it
                // is not allowed to" popup offers as its first button before
                // reloading. Answered with nothing, that button reloaded and
                // brought the same addon back.
                //
                // The change lands on the next run rather than at once: an
                // addon already loaded has its functions in the state and its
                // frames on screen, and neither can be taken back out.
                {"DisableAddOn", [](lua_State* L) -> int {
            const std::string name = addonNameArg(L, 1, "Usage: DisableAddOn(index or \"name\")");
            auto* svc = getLuaServices(L);
            if (svc && svc->setAddOnEnabled && !name.empty())
                svc->setAddOnEnabled(name, false);
            return 0;
        }},
                {"EnableAddOn", [](lua_State* L) -> int {
            const std::string name = addonNameArg(L, 1, "Usage: EnableAddOn(index or \"name\")");
            auto* svc = getLuaServices(L);
            if (svc && svc->setAddOnEnabled && !name.empty())
                svc->setAddOnEnabled(name, true);
            return 0;
        }},
                // ResetDisabledAddOns() (0x00511a40): reads this character's
                // AddOns.txt back over the list (0x005f91e0), so enable changes
                // not yet saved by a reload or logout are gone.
                {"ResetDisabledAddOns", [](lua_State* L) -> int {
            auto* svc = getLuaServices(L);
            if (svc && svc->resetAddOnsEnabled) svc->resetAddOnsEnabled();
            return 0;
        }},
                {"GetAddOnMetadata",  lua_GetAddOnMetadata},
                {"IsAddOnLoadOnDemand", lua_IsAddOnLoadOnDemand},
                {"GetAddOnDependencies", lua_GetAddOnDependencies},
                {"IsInInstance",         lua_IsInInstance},
                {"GetInstanceInfo",      lua_GetInstanceInfo},
                {"GetInstanceDifficulty", lua_GetInstanceDifficulty},
                // CanShowResetInstances() (0x0051a880 -> 0x005194e0): nil, in
                // every state this build can reach. Read off the code rather
                // than the name: with the reset flag set (0xbd0890) and the
                // current map a party or raid instance, it first requires the
                // map's MapDifficulty row for the difficulty to have a reset
                // time (+0x10) and then, for the previous instance, that the
                // same row - of the *current* map, still in esi - has none; out
                // of an instance it fails the second test of the current map's
                // type outright. The two cannot both hold, so the button it
                // guards never shows.
                {"CanShowResetInstances", lua_ReturnNil},
                {"strsplit",          lua_strsplit},
                {"strjoin",           luaStrJoin},
                {"setglobal",         lua_wowSetglobal},
                {"strtrim",           lua_strtrim},
                {"strlenutf8",        lua_strlenutf8},
                {"wipe",              lua_wipe},
                {"strconcat",         lua_strconcat},
                {"strreplace",        lua_strreplace},
                {"date",              luaDate},
                {"time",              lua_wow_time},
                {"difftime",          lua_wow_difftime},
                {"debugprofilestart", lua_debugprofilestart},
                {"debugprofilestop",  lua_debugprofilestop},
                {"debugload",         lua_compiledOutNothing},
                {"debuginfo",         lua_compiledOutNothing},
                {"debugprint",        lua_compiledOutNothing},
                {"debugdump",         lua_compiledOutNothing},
                {"debugbreak",        lua_compiledOutNothing},
                {"debughook",         lua_compiledOutNothing},
                {"debugtimestamp",    lua_compiledOutNothing},
                {"ResetPerformanceValues",   lua_compiledOutNothing},
                {"TeleportToDebugObject",    lua_compiledOutNothing},
                {"ToggleCollision",          lua_compiledOutNothing},
                {"ToggleCollisionDisplay",   lua_compiledOutNothing},
                {"TogglePerformanceDisplay", lua_compiledOutNothing},
                {"TogglePerformancePause",   lua_compiledOutNothing},
                {"TogglePerformanceValues",  lua_compiledOutNothing},
                {"TogglePlayerBounds",       lua_compiledOutNothing},
                {"TogglePortals",            lua_compiledOutNothing},
                {"ToggleTris",               lua_compiledOutNothing},
                {"CloseGuildRoster",         lua_compiledOutNothing},
                {"GetExtendedItemInfo",      lua_compiledOutNothing},
                {"QuestPOIUpdateTexture",    lua_compiledOutNothing},
                {"GetTime",           lua_wow_gettime},
                // IsConnectedToServer() (0x004dda50): 1 while connected, else nil.
                {"IsConnectedToServer", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh && gh->isConnected()) lua_pushnumber(L, 1.0);
            else lua_pushnil(L);
            return 1;
        }},
                // GetRealmName() - the realmName cvar (0x00510e00 ->
                // 0x006b0dc0): the list name of the realm last connected to,
                // "" before any.
                {"GetRealmName", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushstring(L, gh ? gh->getRealmName().c_str() : "");
            return 1;
        }},
                // ShowHelm(show) and ShowCloak(show) are setters, and these
                // toggled regardless of what they were passed.
                //
                // interfaceoptionspanels.xml drives both from a checkbox:
                // `self:SetChecked(value); ShowHelm(value)`. Toggling on a set
                // inverts the answer whenever the state already matched - the
                // box would tick and the helm would go away - and the panel
                // re-applies its value on every open, so it flipped again each
                // time the options were shown.
                //
                // The client only has a toggle, so this toggles only when that
                // lands on what was asked for. Same shape as SetPVP.
                // The two getters beside ShowHelm and ShowCloak below, which
                // have worked all along - so the checkbox wrote the setting
                // correctly and could not show it, and reading it raised as
                // the Display panel was built.
                {"ShowingHelm", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            luaPushOneOrNil(L, (gh && gh->isHelmVisible()) ? 1 : 0);
            return 1;
        }},
                {"ShowingCloak", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            luaPushOneOrNil(L, (gh && gh->isCloakVisible()) ? 1 : 0);
            return 1;
        }},
                // The equipment manager exists here - GetNumEquipmentSets and
                // the rest of its API are bound - so the panel's checkbox is
                // offering something real.
                // CanUseEquipmentSets() (0x005ad880): 1 with the
                // equipmentManager CVar on and no set's swap pending
                // (0x00c1e956), else 0; a change of answer redraws the
                // bars' usability (0x005aa470, ACTIONBAR_UPDATE_USABLE).
                {"CanUseEquipmentSets",         [](lua_State* L) -> int {
            bool on = false;
            lua_getglobal(L, "GetCVarBool");
            if (lua_isfunction(L, -1)) {
                lua_pushstring(L, "equipmentManager");
                if (lua_pcall(L, 1, 1, 0) == 0) on = lua_toboolean(L, -1) != 0;
            }
            lua_pop(L, 1);
            if (auto* gh = getGameHandler(L)) {
                if (const auto* inv = gh->getInventoryHandler(); inv && inv->equipmentSwapPending()) on = false;
            }
            static bool s_last = false;
            if (on != s_last) {
                s_last = on;
                // 0x005aa470: the bars' answers rewritten, and
                // ACTIONBAR_UPDATE_USABLE only where one of them moved.
                if (auto* gh = getGameHandler(L); gh && gh->isInWorld() && rescanActionUsability(L))
                    gh->fireAddonEvent("ACTIONBAR_UPDATE_USABLE", {});
            }
            lua_pushnumber(L, on ? 1 : 0);
            return 1;
        }},
                // 0x00530700: 1 when any has been triggered, else nil.
                {"CanResetTutorials", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh && gh->tutorials().anyTriggered()) lua_pushnumber(L, 1);
            else lua_pushnil(L);
            return 1;
        }},
                // 0x00530830 -> 0x00530630.
                {"ResetTutorials", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->resetTutorials();
            return 0;
        }},
                // DetectWowMouse() (0x005fa050 -> 0x005f9790): enableWowMouse
                // "1", and with no such mouse found WOW_MOUSE_NOT_FOUND and the
                // CVar back to "0" (none is ever found here). No values.
                {"DetectWowMouse", [](lua_State* L) -> int {
            auto& store = cvarStore();
            if (const auto it = store.find("enablewowmouse"); it != store.end() && it->second != "0") {
                noteCVarChange("enablewowmouse", "0");
                it->second = "0";
                saveStoredCVars();
            }
            if (auto* gh = getGameHandler(L)) gh->fireAddonEvent("WOW_MOUSE_NOT_FOUND", {});
            return 0;
        }},
                // No Battle.net, so no chat to filter.
                {"BNSetMatureLanguageFilter",   lua_ReturnNothing},
                // ShowHelm([show]) (0x0051c0b0): the flag as the client
                // reads one - none at all is show - and the request only when
                // it changes what is shown.
                {"ShowHelm", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const bool want = luaClientSwitchArg(L, 1, true);
            if (want != gh->isHelmVisible()) gh->toggleHelm();
            return 0;
        }},
                // ShowCloak([show]) (0x0051c100): the flag as the client
                // reads one - none at all is show - and the request only when
                // it changes what is shown.
                {"ShowCloak", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const bool want = luaClientSwitchArg(L, 1, true);
            if (want != gh->isCloakVisible()) gh->toggleCloak();
            return 0;
        }},
                {"TogglePVP", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->togglePvp();
            return 0;
        }},
                {"Minimap_Ping", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            float x = static_cast<float>(luaL_optnumber(L, 1, 0));
            float y = static_cast<float>(luaL_optnumber(L, 2, 0));
            if (gh) gh->sendMinimapPing(x, y);
            return 0;
        }},
                {"RequestTimePlayed", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->requestPlayedTime();
            return 0;
        }},
                {"Logout", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->requestLogout();
            return 0;
        }},
                {"CancelLogout", [](lua_State* L) -> int {
            // 0x0051ac90: insecure code only inside a hardware event.
            if (!taint::allowedInHardwareEvent(L)) return 0;
            auto* gh = getGameHandler(L);
            if (gh) gh->cancelLogout();
            return 0;
        }},
                {"NumTaxiNodes", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? static_cast<double>(gh->getTaxiMap().nodes.size()) : 0.0);
            return 1;
        }},
                {"TaxiNodeName", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: TaxiNodeName(slot)");   // 0x00590d60
            auto* gh = getGameHandler(L);
            const uint32_t id = taxiNodeAt(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
            if (id == 0) { lua_pushstring(L, "INVALID"); return 1; }
            const auto& nodes = gh->getTaxiNodes();
            const auto it = nodes.find(id);
            lua_pushstring(L, it != nodes.end() ? it->second.name.c_str() : "");
            return 1;
        }},
                // TaxiNodeGetType(index) → "CURRENT" | "REACHABLE" | "DISTANT" | "NONE"
                //
                // A name, not a number. The flight map compares this against
                // those four words - to pick the pin's colour, and first of all
                // to decide whether the node is on the map at all. Answering 0
                // or 1 is never equal to any of them, so every node counted as
                // shown, including the ones the player has never been to.
                {"TaxiNodeGetType", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: TaxiNodeGetType(slot)");   // 0x00590ed0
            auto* gh = getGameHandler(L);
            const uint32_t id = taxiNodeAt(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
            if (id == 0) { lua_pushstring(L, "NONE"); return 1; }
            if (id == gh->getTaxiCurrentNode())  { lua_pushstring(L, "CURRENT"); return 1; }
            // 0x00590c70: "DISTANT" is a flight to a node outside the mask, and
            // the list holds the mask's only; one no flight reaches is "NONE".
            lua_pushstring(L, gh->hasTaxiRouteTo(id) ? "REACHABLE" : "NONE");
            return 1;
        }},
                {"TakeTaxiNode", [](lua_State* L) -> int {
            // 0x00591680 (T490): a number or the usage line.
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: TakeTaxiNode(slot)");
            auto* gh = getGameHandler(L);
            const uint32_t id = taxiNodeAt(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
            if (id != 0) gh->activateTaxi(id);
            return 0;
        }},
                // TaxiNodePosition(index) → x, y as fractions of the map.
                {"TaxiNodePosition", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: TaxiNodePosition(slot)");   // 0x00590e00
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(lua_tonumber(L, 1));
            const game::TaxiMapNode* node = gh ? gh->getTaxiMap().at(index) : nullptr;
            if (!node) return luaL_error(L, "Invalid taxi node slot");
            lua_pushnumber(L, node->u);
            lua_pushnumber(L, node->v);
            return 2;
        }},
                // TaxiNodeSetCurrent(index) - the node the map is drawing a
                // route to. Works out the journey once; the frame then asks
                // about each leg of it.
                {"TaxiNodeSetCurrent", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: TaxiNodeSetCurrent(slot)");   // 0x00591e60
            auto* gh = getGameHandler(L);
            const uint32_t id = taxiNodeAt(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
            taxiRouteShown() = (id != 0 && gh) ? gh->getTaxiRouteTo(id)
                                               : std::vector<uint32_t>{};
            return 0;
        }},
                // GetNumRoutes(index) → how many hops the flight takes.
                //
                // The map draws one line per hop, and reads this to decide how
                // many. It also asks about every node in the list to find the
                // ones a single hop away, so this answers for the node asked
                // about rather than for whatever was last set current.
                {"GetNumRoutes", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const uint32_t id = taxiNodeAt(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
            if (id == 0 || !gh) { lua_pushnumber(L, 0); return 1; }
            const auto route = gh->getTaxiRouteTo(id);
            // A route of N nodes is N-1 hops; one of fewer than two is no
            // journey at all.
            lua_pushnumber(L, route.size() >= 2
                                  ? static_cast<double>(route.size() - 1) : 0.0);
            return 1;
        }},
                // TaxiGetSrcX/Y(index, hop) and TaxiGetDestX/Y(index, hop) -
                // the ends of one leg, on the same scale as TaxiNodePosition.
                //
                // The index names the destination and the hop names the leg, so
                // these route afresh rather than trusting whatever was last set
                // current: DrawOneHopLines walks every node without ever
                // calling TaxiNodeSetCurrent.
                {"TaxiGetSrcX",  lua_TaxiLegCoord<0, true>},
                {"TaxiGetSrcY",  lua_TaxiLegCoord<0, false>},
                {"TaxiGetDestX", lua_TaxiLegCoord<1, true>},
                {"TaxiGetDestY", lua_TaxiLegCoord<1, false>},
                // SetTaxiMap(texture) - the continent behind the flight points.
                //
                // TaxiFrame_OnEvent hands its TaxiMap texture to this and
                // expects the picture of the continent to come back on it; the
                // node buttons are then placed over it by TaxiNodePosition,
                // which answers a fraction of the map rather than a position on
                // screen. A no-op here left those buttons floating on an empty
                // panel, which is not a flight map - it is a set of unlabelled
                // dots with nothing to read them against.
                //
                // The files are keyed by map id, not by name: this install has
                // taximap0, taximap1, taximap530 and taximap571 - Eastern
                // Kingdoms, Kalimdor, Outland and Northrend. So the id is the
                // whole of the lookup and no table of continent names is
                // needed, which is as well, because a name table would be a
                // second place for the same fact to be written down.
                //
                // The map is the one the current node is shown on
                // (0x005924b0), which in Silvermoon is not the one it is on.
                {"SetTaxiMap", [](lua_State* L) -> int {
            auto* tree = getWidgetTree(L);
            if (!tree || !lua_istable(L, 1)) return 0;
            // The widget id the frame table carries, read the same way
            // SetPortraitTexture reads it - widgetIdOf is not visible here.
            lua_getfield(L, 1, "__wid");
            const uint32_t id = static_cast<uint32_t>(lua_tointeger(L, -1));
            lua_pop(L, 1);
            if (id == 0) return 0;
            auto* w = tree->get(id);
            if (!w) return 0;
            w->solidColor = false;
            // The handler is not required to reach this: without one the map
            // id is zero, which is a real map rather than a refusal, and a
            // client with nobody logged in has no flight window to draw
            // anyway. Requiring it would only make the wiring untestable
            // outside a session.
            auto* gh = getGameHandler(L);
            w->texturePath = "Interface\\TaxiFrame\\TaxiMap" +
                             std::to_string(gh ? gh->getTaxiMap().mapId : 0u);
            // A texture is sized from its file; see WidgetTree::markMeasureDirty.
            tree->markMeasureDirty(id);
            return 0;
        }},
                {"CloseTaxiMap", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->closeTaxi();
            return 0;
        }},
                // TaxiNodeCost(index) → the fare in copper, for the tooltip.
                {"TaxiNodeCost", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: TaxiNodeCost(slot)");   // 0x005915e0
            auto* gh = getGameHandler(L);
            const uint32_t id = taxiNodeAt(gh, static_cast<int>(luaL_optnumber(L, 1, 0)));
            if (id == 0) return luaL_error(L, "Invalid taxi node slot");
            lua_pushnumber(L, static_cast<double>(gh->getTaxiCostTo(id)));
            return 1;
        }},
                {"GetNetStats", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            uint32_t ms = gh ? gh->getLatencyMs() : 0;
            lua_pushnumber(L, 0);   // bandwidthIn
            lua_pushnumber(L, 0);   // bandwidthOut
            lua_pushnumber(L, ms);  // latency - three values, as 0x00510ac0
            return 3;
        }},
                {"GetCurrentTitle", [](lua_State* L) -> int {
            // 0x0051b3b0: the player's PLAYER_CHOSEN_TITLE (+0x2b4) as it is,
            // 0 without a title or a player - never -1, which is only what
            // SetCurrentTitle asks for (T346).
            auto* gh = getGameHandler(L);
            const auto player = gh ? gh->getEntityManager().getEntity(gh->getPlayerGuid()) : nullptr;
            const uint16_t field = game::fieldIndex(game::UF::PLAYER_CHOSEN_TITLE);
            lua_pushnumber(L, player && field != 0xFFFF ? static_cast<double>(static_cast<int32_t>(player->getField(field)))
                                                        : 0.0);
            return 1;
        }},
                // GetTitleName(titleMaskID) - the client's own usage line, and
                // the argument is a bit of the known-titles mask rather than a
                // CharTitles row id. The two are not the same number in this
                // table (the row with id 155 carries bit 122), and the title
                // list hands the same loop index to IsTitleKnown, which reads a
                // mask bit, and to this, and works - so this one matches on the
                // bit, which is the TitleBit column and not the first one.
                //
                // The words come back in the gender of the player whose title
                // list this is, which is the local player: the client's
                // GetTitleName reads its own object's gender byte.
                {"GetTitleName", [](lua_State* L) -> int {
            // 0x0051b4e0: a number or the usage line; nothing at all for a
            // bit no row carries. The name hole is taken out rather than
            // filled - a '%' and what follows it up to a space - so the
            // list reads "Sergeant " and " the Explorer".
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetTitleName(titleMaskID)");
            auto* gh = getGameHandler(L);
            const int bit = static_cast<int>(lua_tonumber(L, 1));
            const auto fmt = (gh && bit >= 0) ? gh->getTitleTemplate(static_cast<uint32_t>(bit))
                                              : std::nullopt;
            if (!fmt) return 0;
            std::string out;
            bool inHole = false;
            for (const char c : *fmt) {
                if (c == '%') { inHole = true; continue; }
                if (inHole) {
                    if (c != ' ') continue;
                    inHole = false;
                }
                out += c;
            }
            lua_pushstring(L, out.c_str());
            return 1;
        }},
                // SetCurrentTitle(bit) - and the comment that used to sit here
                // saying CMSG_SET_TITLE was not exposed was stale:
                // sendSetTitle builds and sends it, and has for a while.
                //
                // The server validates it. HandleSetTitleOpcode refuses any bit
                // the character does not own and silently sets none, so there
                // is nothing to check here that the server does not check
                // better.
                {"SetCurrentTitle", [](lua_State* L) -> int {
            // 0x00522e30: a number, else the usage line.
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetCurrentTitle(titleMaskID)");
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            // Insecure code only inside a hardware event.
            if (!taint::allowedInHardwareEvent(L)) return 0;
            // More than ten within a minute (0x00acc600 / 0x00bd0cb8):
            // ERR_CLIENT_LOCKED_OUT (0x88) and nothing sent. As 0x00522e30
            // counts it: the stamp starts at 0 and is set only by the call
            // that finds the count past ten and the minute over; the clock
            // is the machine's (0x0086d400: GetTickCount / QPC, seconds since
            // boot), not the game's - so a session's first eleven go out and
            // the window counts from the eleventh (T562, as 12340).
            static int sends = 0;
            static double windowStart = 0.0;
            if (++sends > 10) {
                const double now = std::chrono::duration<double>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                if (now - windowStart < 60.0) {
                    gh->playGameErrorSound("ERR_CLIENT_LOCKED_OUT");
                    gh->addUIError(game::interfaceString("ERR_CLIENT_LOCKED_OUT",
                                                         "You can't do that right now."));
                    return 0;
                }
                windowStart = now;
                sends = 0;
            }
            gh->sendSetTitle(static_cast<int32_t>(lua_tonumber(L, 1)));
            return 0;
        }},
                // GetInspectArenaTeamData(index) → name, size, rating,
                //   played, won, playerPlayed, playerRating, then the banner:
                //   background r, g, b, emblem, its r, g, b, border, its r, g, b
                //   (0x005e8030). The slot's figures came with the inspect; the
                //   name, size and banner are the team's query answer, asked
                //   for when not known - nothing until it arrives, and its
                //   arrival raises INSPECT_HONOR_UPDATE to ask again.
                {"GetInspectArenaTeamData", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // The inspect target's slots, talent answer or not (T552).
            const auto* ir = gh ? gh->getInspectHonorResult() : nullptr;
            const int index = static_cast<int>(luaL_checknumber(L, 1));
            if (!ir || index < 1 || index > 3) return 0;
            const auto& t = ir->arenaTeams[static_cast<size_t>(index - 1)];
            const auto* team = t.teamId ? gh->arenaTeamQuery(t.teamId) : nullptr;
            if (!team) return 0;
            const auto colour = [L](uint32_t argb) {
                lua_pushnumber(L, ((argb >> 16) & 0xFF) / 255.0);
                lua_pushnumber(L, ((argb >> 8) & 0xFF) / 255.0);
                lua_pushnumber(L, (argb & 0xFF) / 255.0);
            };
            lua_pushstring(L, team->name.c_str());
            lua_pushnumber(L, team->size);
            lua_pushnumber(L, t.rating);
            lua_pushnumber(L, t.seasonGames);
            lua_pushnumber(L, t.seasonWins);
            lua_pushnumber(L, t.playerSeasonGames);
            lua_pushnumber(L, t.personalRating);
            colour(team->background);
            lua_pushnumber(L, team->emblem);
            colour(team->emblemColor);
            lua_pushnumber(L, team->border);
            colour(team->borderColor);
            return 18;
        }},
                // CanInspect(unit [, showError]) - 0x00522710. The answer is
                // 0x00520410's: the unit has to be a player object, the player
                // may not be allowed to attack them (0x00729740, and the
                // `push %edi; mov %esi,%ecx` at 0x005227a1 says which way round
                // the pair goes - the player asking about the unit, so a hostile
                // player cannot be inspected), and the two have to be within
                // 30 yards: the three squared axis differences against 900.0,
                // which is the float at DAT_00ac8a6c.
                //
                // showError says nothing about the answer. It decides whether
                // the reason is told to the player first, and which row of the
                // game error table tells it - and which of the two complaints an
                // unresolved unit gets depends on the argument's own text, so
                // the text is read before it is thrown away. "target", or no
                // text at all, is "no target selected"; anything else is
                // "unknown unit". That is the case-blind compare 0x0076e780 does
                // at 0x00522816, which the lower-casing the token is looked up
                // in its own name already gives the same judgement as.
                {"CanInspect", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* uid = luaL_optstring(L, 1, "target");
            const bool showError = luaClientSwitchArg(L, 2, false);
            if (!gh) { luaPushOneOrNil(L, 0); return 1; }
            const auto complain = [&](const server_notice::GameError& why) {
                if (showError) gh->sayGameError(why);
            };
            std::string uidStr(uid);
            for (char& c : uidStr) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            const bool namedNobody = uidStr.empty() || uidStr == "target";
            const auto nobodyHere = [&] {
                complain(namedNobody ? server_notice::kNoTarget
                                     : server_notice::kUnitNotFound);
            };
            const uint64_t guid = resolveUnitGuid(gh, uidStr);
            if (guid == 0) {
                nobodyHere();
                luaPushOneOrNil(L, 0);
                return 1;
            }
            // High word 0x0000 marks a player guid in this range; creatures
            // carry 0xF13/0xF14 and cannot be inspected at all. That is this
            // client's way of asking the flag test at 0x00522792, which reads
            // bit 0x10 of the object's own type flags.
            const bool isPlayer = ((guid >> 48) & 0xFFFF) == 0;
            if (!isPlayer || gh->unitMayAttack(gh->getPlayerGuid(), guid)) {
                complain(server_notice::kInspectInvalidTarget);
                luaPushOneOrNil(L, 0);
                return 1;
            }
            // A unit this client has no object for is the one thing the
            // reference cannot express: its step from the text to the object
            // (0x0060c1f0) has no answer in that case either, and the answer it
            // gives there is the complaint above - so it is used here too rather
            // than reporting somebody unseen as somebody out of range.
            auto& em = gh->getEntityManager();
            const auto mine = em.getEntity(gh->getPlayerGuid());
            const auto theirs = em.getEntity(guid);
            if (!mine || !theirs) {
                nobodyHere();
                luaPushOneOrNil(L, 0);
                return 1;
            }
            const float dx = mine->getX() - theirs->getX();
            const float dy = mine->getY() - theirs->getY();
            const float dz = mine->getZ() - theirs->getZ();
            constexpr float kInspectRange = 30.0f;  // squared, as the compare is
            const bool reachable =
                dx * dx + dy * dy + dz * dz <= kInspectRange * kInspectRange;
            if (!reachable) complain(server_notice::kInspectOutOfRange);
            luaPushOneOrNil(L, reachable ? 1 : 0);
            return 1;
        }},
                // Honour data for an inspected player is not in the reply this
                // client parses, so it says so plainly rather than reporting
                // zeros as though they were the answer: HasInspectHonorData is
                // false, and the panel's honour section stays empty instead of
                // claiming the player has never won anything.
                {"HasInspectHonorData", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const auto* r = gh ? gh->getInspectHonorResult() : nullptr;
            luaPushOneOrNil(L, (r && r->hasHonorData) ? 1 : 0);
            return 1;
        }},
                // The tab asks for these when it opens and redraws on
                // INSPECT_HONOR_UPDATE. It did nothing, so the answer never
                // came and the tab sat empty behind a HasInspectHonorData that
                // was false for good.
                {"RequestInspectHonorData", [](lua_State* L) -> int {
            // 0x005e9140: for the inspect target NotifyInspect set
            // (0x00c24220), not the last answer's player - before the talent
            // answer was in, nothing (or the last player) was asked (T552).
            auto* gh = getGameHandler(L);
            if (gh && gh->inspectTargetGuid() != 0) gh->requestInspectHonorData(gh->inspectTargetGuid());
            return 0;
        }},
                {"GetInspectHonorData", [](lua_State* L) -> int {
            // Six: today's kills and honour, yesterday's, lifetime kills, and
            // the lifetime *rank*, which inspecthonorframe feeds straight into
            // GetPVPRankInfo and shows NONE for when that answers nothing.
            //
            // The rank byte is what the server puts in that slot, and what it
            // puts there is the honour points truncated to eight bits - the
            // rank ladder was retired in this expansion and the field was
            // reused rather than removed. Passed on as sent rather than
            // interpreted here.
            auto* gh = getGameHandler(L);
            const auto* r = gh ? gh->getInspectHonorResult() : nullptr;
            if (!r || !r->hasHonorData) {
                for (int i = 0; i < 6; ++i) lua_pushnumber(L, 0);
                return 6;
            }
            lua_pushnumber(L, r->honorTodayKills);
            lua_pushnumber(L, r->honorTodayContribution);
            lua_pushnumber(L, r->honorYesterdayKills);
            lua_pushnumber(L, r->honorYesterdayContribution);
            lua_pushnumber(L, r->honorLifetimeKills);
            lua_pushnumber(L, r->honorRank);
            return 6;
        }},
                {"GetInspectPVPRankProgress", [](lua_State* L) -> int {
            lua_pushnumber(L, 0);
            return 1;
        }},
                // UnitPVPRank(unit) - 0x00611c40. It makes sure the argument is
                // a string, resolves the unit it names, then pushes 0 whatever
                // that resolved to: an unknown token and a unit standing right
                // there answer the same. The rank ladder left the client itself
                // rather than going unsent by the realm, which is why nothing
                // here can look a rank up; PLAYER_PVP_RANK_CHANGED, still raised
                // off the four bytes that used to carry one, recomputes nothing
                // either (see entity_controller.cpp). honourframe.lua feeds the 0
                // to GetPVPRankInfo, which answers nothing for it, and the panel
                // reads NONE with no badge - as it does under the reference.
                {"UnitPVPRank", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1))
                return luaL_error(L, "Usage: UnitPVPRank(\"unit\")");
            lua_pushnumber(L, 0);
            return 1;
        }},
                // NotifyInspect(unit) - ask the server for this player's gear,
                // talents and achievements. The inspect window calls it as it
                // opens and again whenever it is pointed at someone else, and
                // it is the only request either of those makes.
                //
                // This did nothing, on the reasoning that the client inspects
                // by itself when a player is targeted. It does, but that is a
                // different thing: a background queue that keeps gear visuals
                // right, throttled to one request every two seconds and only
                // for players already spawned nearby. So the window opened on
                // whatever that queue happened to have fetched last - often
                // another player entirely, and on a first inspect nothing.
                //
                // inspectUnit sends the achievements query alongside on Wrath,
                // which is what the comparison tab reads.
                {"NotifyInspect", [](lua_State* L) -> int {
            // 0x00522870 (T490): a unit (lua_isstring) or the usage line.
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: NotifyInspect(unit)");
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const uint64_t guid = resolveUnitGuid(gh, luaL_optstring(L, 1, "target"));
            if (guid) gh->inspectUnit(guid);
            return 0;
        }},
                // ClearInspectPlayer() (0x005e7890) zeroes the inspect target
                // (DAT_00c24220) and the honour state behind it, then hands the
                // emptied pair to the talent code (0x005c9f70), which finds no
                // record for it and raises nothing. From then on only the player
                // answers GetInventoryItem* (0x005e7a00) and the inspect answers
                // still on their way are dropped (0x006ce0c0).
                {"ClearInspectPlayer", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->clearInspectPlayer();
            return 0;
        }},
                // Both answer the amount held *and the cap*. staticpopup.lua
                // does `MerchantFrame.honorPoints + currentHonor > maxHonor`
                // when confirming a PvP refund, and comparing a number against
                // a nil raises - so refunding a honour purchase took the
                // confirmation down rather than showing it.
                //
                // The caps are the client's own constants for this expansion,
                // not something the server sends: 75000 honour, 5000 arena
                // points. They are only ever used to warn that a refund would
                // overflow, which is exactly what they are right for.
                {"GetHonorCurrency", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->getHonorPoints() : 0);
            lua_pushnumber(L, 75000);
            return 2;
        }},
                // GetMaxArenaCurrency() (0x005d6ff0): 10000.
                {"GetMaxArenaCurrency", [](lua_State* L) -> int { lua_pushnumber(L, 10000); return 1; }},
                // GetDamageBonusStat() (0x0051afb0): the player's class row in
                // ChrClasses, its second column + 1; 0 without one.
                {"GetDamageBonusStat", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            auto* am = gh ? gh->services().assetManager : nullptr;
            double stat = 0;
            if (am && am->isInitialized() && gh->getPlayerClass() != 0) {
                auto classes = am->loadDBCOptional("ChrClasses.dbc");
                const int32_t row = classes && classes->isLoaded() && classes->getFieldCount() >= 2
                                        ? classes->findRecordById(gh->getPlayerClass()) : -1;
                if (row >= 0) stat = static_cast<double>(classes->getInt32(static_cast<uint32_t>(row), 1)) + 1;
            }
            lua_pushnumber(L, stat);
            return 1;
        }},
                {"GetArenaCurrency", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->getArenaPoints() : 0);
            lua_pushnumber(L, 10000);   // the cap (0x0060fcc0)
            return 2;
        }},
                // GetBindLocation() (0x00516b20): the bind area's name, or the
                // interface's HOME_INN when the area is not known.
                {"GetBindLocation", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const std::string area = gh ? gh->getWhoAreaName(gh->getHomeBindZoneId()) : std::string();
            if (!area.empty()) { lua_pushstring(L, area.c_str()); return 1; }
            lua_getglobal(L, "HOME_INN");
            if (!lua_isstring(L, -1)) { lua_pop(L, 1); lua_pushstring(L, "HOME_INN"); }
            return 1;
        }},
                // SetSavedInstanceExtend(index, doExtend) - the Extend button
                // on the raid lockout list, which raidframe.lua enables for any
                // selected row. Everything around it was bound; this one was
                // not, so pressing it raised.
                //
                // The call gives a position in the list and the wire wants the
                // map and difficulty, which is what the lockout at that
                // position holds.
                // SetSavedInstanceExtend(index, extend) (0x0050dc10): a number
                // and a true boolean, or the usage error; the index rounded.
                {"SetSavedInstanceExtend", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) || lua_type(L, 2) != LUA_TBOOLEAN)
                return luaL_error(L, "Usage: SetSavedInstanceExtend(index, extend)");
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(std::lround(lua_tonumber(L, 1)));
            if (!gh || index < 1) return 0;
            const auto& locks = gh->getInstanceLockouts();
            if (index > static_cast<int>(locks.size())) return 0;
            const auto& l = locks[static_cast<size_t>(index) - 1];
            gh->setSavedInstanceExtend(l.mapId, l.difficulty, lua_toboolean(L, 2) != 0);
            return 0;
        }},
                {"GetNumSavedInstances", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->getInstanceLockouts().size() : 0);
            return 1;
        }},
                {"GetSavedInstanceInfo", [](lua_State* L) -> int {
            // GetSavedInstanceInfo(index) → name, id, reset, difficulty, locked, extended, instanceIDMostSig, isRaid, maxPlayers
            auto* gh = getGameHandler(L);
            int index = static_cast<int>(luaL_checknumber(L, 1));
            if (!gh || index < 1) { return luaReturnNil(L); }
            const auto& lockouts = gh->getInstanceLockouts();
            if (index > static_cast<int>(lockouts.size())) { return luaReturnNil(L); }
            const auto& l = lockouts[index - 1];
            // The real name, out of Map.dbc, which the client already reads for
            // its own loading screens. The number was a placeholder and it
            // reached the Raid Info panel as the instance's name.
            std::string mapName = gh->getMapName(l.mapId);
            if (mapName.empty()) mapName = "Instance " + std::to_string(l.mapId);
            // As 0x004ff2c0 returns them: the instance id's two halves, the
            // difficulty counted from one, raid from Map.dbc's InstanceType,
            // the size and difficulty name from MapDifficulty.dbc.
            lua_pushstring(L, mapName.c_str());     // name
            lua_pushnumber(L, static_cast<double>(static_cast<uint32_t>(l.instanceId)));  // id
            const int64_t left = static_cast<int64_t>(l.resetTime) - static_cast<int64_t>(time(nullptr));
            lua_pushnumber(L, static_cast<double>(left > 0 ? left : 0)); // reset (seconds until)
            lua_pushnumber(L, l.difficulty + 1);    // difficulty
            lua_pushboolean(L, l.locked ? 1 : 0);  // locked
            lua_pushboolean(L, l.extended ? 1 : 0); // extended
            lua_pushnumber(L, static_cast<double>(static_cast<uint32_t>(l.instanceId >> 32))); // instanceIDMostSig
            lua_pushboolean(L, gh->mapInstanceType(l.mapId) == 2 ? 1 : 0); // isRaid
            lua_pushnumber(L, gh->savedInstanceMaxPlayers(l.mapId, l.difficulty)); // maxPlayers
            lua_pushstring(L, gh->savedInstanceDifficultyName(l.mapId, l.difficulty).c_str());
            return 10;
        }},
                {"CalendarGetDate", [](lua_State* L) -> int {
            // CalendarGetDate() → weekday, month, day, year: the realm's game
            // date (0x005b8160, 0x00d37fa0..), which reads 1, 1, 1, 2000
            // before the server has given one.
            auto* gh = getGameHandler(L);
            const auto date = gh ? gh->getGameDate() : std::nullopt;
            lua_pushnumber(L, date ? date->weekday + 1 : 1);
            lua_pushnumber(L, date ? date->month : 1);
            lua_pushnumber(L, date ? date->day : 1);
            lua_pushnumber(L, date ? date->fullYear() : 2000);
            return 4;
        }},
                // How many calendar invites are waiting to be answered. The
                // calendar addon is refused by name, but this is not only its
                // question: gametime.lua asks it for the indicator on the
                // minimap's date button, and that file is core FrameXML. A
                // constant zero left the button dark however many invites had
                // arrived.
                {"CalendarGetNumPendingInvites", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? static_cast<double>(gh->getCalendarPendingInvites()) : 0);
            return 1;
        }},
                {"CalendarGetNumDayEvents", [](lua_State* L) -> int {
            // 0x005b9bf0
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: CalendarGetNumDayEvents([-1,0,1], monthDay)");
            lua_pushnumber(L, static_cast<double>(calendarDayRows(L).size()));
            return 1;
        }},
                // Fifteen values, in the order the interface unpacks them:
                //
                //   title, hour, minute, calendarType, sequenceType, eventType,
                //   texture, modStatus, inviteStatus, invitedBy, difficulty,
                //   inviteType, sequenceIndex, numSequenceDays, difficultyName
                //
                // A nil title is how the list ends - the interface tests
                // `if ( title and sequenceType ~= "ONGOING" )` - with the other
                // fourteen blank (0x005c1070).
                {"CalendarGetDayEvent", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2) || !lua_isnumber(L, 3))
                return luaL_error(L, "Usage: CalendarGetDayEvent([-1.0.1], monthDay, index)");
            const auto none = [L]() {
                lua_pushnil(L);
                for (const char v : std::string_view("00ss0ss0s0000s")) {
                    if (v == '0') lua_pushnumber(L, 0);
                    else lua_pushstring(L, "");
                }
                return 15;
            };
            const auto rows = calendarDayRows(L);
            const int index = luaToClientInt(L, 3);
            if (index < 1 || static_cast<size_t>(index) > rows.size()) return none();
            const auto& row = rows[static_cast<size_t>(index) - 1];
            auto* gh = getGameHandler(L);
            if (!gh) return none();
            const wowee::game::CalendarData& cal = gh->getCalendarData();

            if (row.kind == wowee::game::CalendarEntryKind::RaidLockout) {
                const auto& lock = cal.lockouts[row.index];
                lua_pushstring(L, gh->getMapName(lock.mapId).c_str());
                lua_pushnumber(L, row.hour);
                lua_pushnumber(L, row.minute);
                lua_pushstring(L, "RAID_LOCKOUT");
                lua_pushstring(L, "");             // sequenceType
                lua_pushnumber(L, 0);              // eventType
                lua_pushstring(L, "");             // texture
                lua_pushstring(L, "");             // modStatus
                lua_pushnumber(L, 1);              // inviteStatus
                lua_pushstring(L, "");             // invitedBy
                lua_pushnumber(L, lock.difficulty + 1);
                lua_pushnumber(L, 1);              // inviteType
                lua_pushnumber(L, row.sequenceIndex + 1);
                lua_pushnumber(L, row.numSequenceDays);
                lua_pushstring(L, gh->savedInstanceDifficultyName(lock.mapId, lock.difficulty).c_str());
                return 15;
            }
            const auto texture = [gh](uint32_t flags, int32_t dungeonId, const std::string& holiday) {
                return wowee::game::calendarRowTexture(flags, dungeonId, holiday, [gh](int32_t id) {
                    for (const auto& d : gh->getLfgDungeons())
                        if (d.id == static_cast<uint32_t>(id)) return d.texture;
                    return std::string();
                });
            };
            if (row.kind == wowee::game::CalendarEntryKind::Holiday) {
                const auto& holiday = cal.holidays[row.index];
                // Its HolidayNames name (0x005b9430).
                const HolidayText* text = holidayText(gh, holiday.id);
                lua_pushstring(L, text ? text->name.c_str() : "");
                lua_pushnumber(L, row.hour);
                lua_pushnumber(L, row.minute);
                lua_pushstring(L, "HOLIDAY");
                // Its day of the run (0x005b8040): the interface draws the
                // name on its first day and skips the "ONGOING" ones. A
                // holiday's record carries no invitation: status 0 and type
                // 1, each from 1 (0x005c1070).
                lua_pushstring(L, calendarSequenceType(wowee::game::calendar_flag::kHoliday, row.sequenceIndex,
                                                       row.numSequenceDays));
                lua_pushnumber(L, 0);              // eventType
                lua_pushstring(L, texture(wowee::game::calendar_flag::kHoliday, -1,
                                          holiday.textureFilename.empty() && text ? text->texture
                                                                                  : holiday.textureFilename).c_str());
                lua_pushstring(L, "");             // modStatus
                lua_pushnumber(L, 1);              // inviteStatus
                lua_pushstring(L, "");             // invitedBy
                lua_pushnumber(L, 0);              // difficulty
                lua_pushnumber(L, 1);              // inviteType
                lua_pushnumber(L, row.sequenceIndex + 1);
                lua_pushnumber(L, row.numSequenceDays);
                lua_pushstring(L, "");             // difficultyName
                return 15;
            }

            const auto& ev = cal.events[row.index];
            // The invite flags and status the calendar keeps for it
            // (0x005c2e30): moderator text (0x005b8080), status from 1, and
            // the invite type (0x005b80b0).
            const auto now = gh->getGameDate();
            CalendarRecord rec;
            rec.flags = ev.flags;
            rec.invite = wowee::game::calendarInviteState(cal, ev, gh->getPlayerGuid(), now ? &*now : nullptr);
            lua_pushstring(L, ev.title.c_str());
            lua_pushnumber(L, ev.eventTime.hour);
            lua_pushnumber(L, ev.eventTime.minute);
            lua_pushstring(L, calendarTypeName(ev));
            lua_pushstring(L, "");                 // sequenceType: single day
            lua_pushnumber(L, static_cast<double>(ev.type) + 1);
            lua_pushstring(L, texture(ev.flags, ev.dungeonId, {}).c_str());
            lua_pushstring(L, calendarModeratorText(rec.invite.flags));
            lua_pushnumber(L, rec.invite.status + 1);
            // invitedBy: the row's sender (+0xb8), asked for when unknown
            // (0x0067d770 with 0x005b78d0).
            lua_pushstring(L, gh->calendarListName(gh->calendarRowSender(ev.eventId)).c_str());
            lua_pushnumber(L, 0);                  // difficulty
            lua_pushnumber(L, calendarInviteType(rec));
            lua_pushnumber(L, row.sequenceIndex + 1);
            lua_pushnumber(L, row.numSequenceDays);
            lua_pushstring(L, "");                 // difficultyName
            return 15;
        }},
                // name, description, texture - indexed into the same day list
                // as CalendarGetDayEvent, so a row that is not a holiday
                // answers nothing rather than the wrong holiday.
                {"CalendarGetHolidayInfo", [](lua_State* L) -> int {
            const auto rows = calendarDayRows(L);
            const int index = static_cast<int>(luaL_optnumber(L, 3, 0));
            if (index < 1 || static_cast<size_t>(index) > rows.size()) return 0;
            const auto& row = rows[static_cast<size_t>(index) - 1];
            if (row.kind != wowee::game::CalendarEntryKind::Holiday) return 0;
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const auto& holiday = gh->getCalendarData().holidays[row.index];
            // 0x005c1480: the Holidays row's name and description, through
            // HolidayNames (column 49) and HolidayDescriptions (50) - three
            // nils where either is missing - and the texture the server named
            // for it (+0xe0), else the row's own (51).
            const HolidayText* text = holidayText(gh, holiday.id);
            if (!text) {
                lua_pushnil(L);
                lua_pushnil(L);
                lua_pushnil(L);
                return 3;
            }
            lua_pushstring(L, text->name.c_str());
            lua_pushstring(L, text->description.c_str());
            lua_pushstring(L, holiday.textureFilename.empty() ? text->texture.c_str()
                                                              : holiday.textureFilename.c_str());
            return 3;
        }},
                // name, calendarType, raidID, hour, minute, difficulty,
                // difficultyName - the seven the raid view unpacks. Indexed
                // into the same day list as the other two readers, so a row
                // that is not a lockout answers nothing rather than the wrong
                // raid.
                {"CalendarGetRaidInfo", [](lua_State* L) -> int {
            // 0x005ba000
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2) || !lua_isnumber(L, 3))
                return luaL_error(L, "Usage: CalendarGetRaidInfo([-1,0,1], monthDay, index)");
            // No such row: nil, "", 0, 0, 0, 0, "" (0x005ba000). The sixth is
            // the difficulty counted from one and the seventh its
            // MapDifficulty name.
            const auto none = [L]() {
                lua_pushnil(L); lua_pushstring(L, "");
                for (int i = 0; i < 4; ++i) lua_pushnumber(L, 0);
                lua_pushstring(L, "");
                return 7;
            };
            const auto rows = calendarDayRows(L);
            const int index = static_cast<int>(std::lround(lua_tonumber(L, 3)));
            if (index < 1 || static_cast<size_t>(index) > rows.size()) return none();
            const auto& row = rows[static_cast<size_t>(index) - 1];
            if (row.kind != wowee::game::CalendarEntryKind::RaidLockout) return none();
            auto* gh = getGameHandler(L);
            if (!gh) return none();
            const auto& lock = gh->getCalendarData().lockouts[row.index];
            lua_pushstring(L, gh->getMapName(lock.mapId).c_str());
            lua_pushstring(L, "RAID_LOCKOUT");
            lua_pushnumber(L, static_cast<double>(lock.mapId));
            lua_pushnumber(L, row.hour);
            lua_pushnumber(L, row.minute);
            lua_pushnumber(L, lock.difficulty + 1);
            lua_pushstring(L, gh->savedInstanceDifficultyName(lock.mapId, lock.difficulty).c_str());
            return 7;
        }},
                // Ask the server for the calendar. The addon's OnShow calls
                // this, and the answer arrives as CALENDAR_UPDATE_EVENT_LIST.
                {"OpenCalendar", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->requestCalendar();
            return 0;
        }},
                // Whether a calendar request is out and unanswered - set by
                // every calendar send, cleared by the server's answer or error
                // (0x005b8c10 pushes 0x00c207f3 as a boolean).
                {"CalendarIsActionPending", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, gh && gh->isCalendarActionPending() ? 1 : 0);
            return 1;
        }},
                // minLevel, maxLevel, rank - the default filter a guild event
                // is created with. The whole guild, which is what the server
                // defaults to as well.
                // 0x005bcda0: the expansion's level cap twice and the guild's
                // rank count; 0, 0, 0 without a player.
                {"CalendarDefaultGuildFilter", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const bool me = gh && gh->getEntityManager().getEntity(gh->getPlayerGuid());
            const double cap = me ? 80.0 : 0.0;
            lua_pushnumber(L, cap);
            lua_pushnumber(L, cap);
            lua_pushnumber(L, me ? static_cast<double>(gh->getGuildQueryData().rankCount) : 0.0);
            return 3;
        }},
                // Whether the player may put an event on the guild's calendar.
                // The server decides for real; this is the guild-membership
                // half of it, which is the half that gates the button.
                // CanEditGuildEvent() (0x005cc360): the rank's calendar right
                // (0x100000).
                {"CanEditGuildEvent", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            luaPushOneOrNil(L, gh && gh->isInGuild() && (gh->getPlayerGuildRankRights() & 0x00100000u));
            return 1;
        }},
                // Arena team events need a team. No arena team is tracked, so
                // the honest answer is no and the option stays out of the
                // create menu rather than leading to a request that fails.
                // IsInArenaTeam() (0x0060dbf0): any of the player's three
                // arena team slots holds a team.
                {"IsInArenaTeam", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            bool any = false;
            for (int i = 1; i <= 3 && gh; ++i) any = any || arenaTeamIdAtIndex(gh, i) != 0;
            lua_pushboolean(L, any ? 1 : 0);
            return 1;
        }},
                // ---- Opening one event ----
                //
                // The interface names a row, this turns it into an event id
                // and asks the server; the answer arrives as
                // CALENDAR_UPDATE_EVENT and CalendarGetEventInfo reads it.
                {"CalendarOpenEvent", [](lua_State* L) -> int {
            // 0x005b9eb0
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2) || !lua_isnumber(L, 3))
                return luaL_error(L, "Usage: CalendarOpenEvent([-1,0,1], monthDay, index)");
            const auto rows = calendarDayRows(L);
            const int index = static_cast<int>(luaL_optnumber(L, 3, 0));
            auto* gh = getGameHandler(L);
            if (!gh || index < 1 || static_cast<size_t>(index) > rows.size()) return 0;
            const auto& row = rows[static_cast<size_t>(index) - 1];
            // A holiday, a lockout or a reset is opened as it stands (0x005b9310).
            const auto viewed = calendarViewedMonth();
            const auto info = wowee::game::calendarMonthAt(viewed.first, viewed.second,
                                                           static_cast<int>(luaL_optnumber(L, 1, 0)));
            if (const auto opened = wowee::game::calendarOpenedRow(gh->getCalendarData(), row, info.year, info.month,
                                                                   static_cast<int>(luaL_optnumber(L, 2, 0)))) {
                gh->openCalendarRow(opened->first, opened->second);
                return 0;
            }
            gh->requestCalendarEvent(gh->getCalendarData().events[row.index].eventId);
            return 0;
        }},
                {"CalendarCloseEvent", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->closeCalendarRow();
            return 0;
        }},
                // Twenty-five values, in the order the view frame unpacks
                // them. A nil title is how it knows there is nothing to show -
                // `if ( not title ) then return end` - so an unopened event
                // answers nothing rather than a row of blanks.
                {"CalendarGetEventInfo", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // No open event: nil, nil, "", sixteen zeros, three nils, 0, 0,
            // "" (0x005bd8a0).
            const auto none = [L]() {
                lua_pushnil(L); lua_pushnil(L); lua_pushstring(L, "");
                for (int i = 0; i < 16; ++i) lua_pushnumber(L, 0);
                lua_pushnil(L); lua_pushnil(L); lua_pushnil(L);
                lua_pushnumber(L, 0); lua_pushnumber(L, 0);
                lua_pushstring(L, "");
                return 25;
            };
            if (!gh || !gh->isCalendarEventOpen()) return none();
            const auto& ev = gh->getCalendarEventDetail();
            // 0x005bd8a0 reads the one open event (0x00c207ec) whatever its
            // id: a new one being made (0x005bbe50) answers too, and the
            // CalendarEventSet* calls have written into it - here the draft
            // they write holds those fields while the event is not yet sent.
            const bool draftOpen = gh->isCalendarDraftOpen();
            if (!draftOpen && ev.eventId == 0) return none();
            // An opened event's fields as the setters left them (in place in
            // 12340); its dates from the packed times until one is set.
            const auto& d = calendarOpenFields(gh);
            const std::string& title = d.title;
            const std::string& description = d.description;
            const uint8_t type = d.type;
            const uint8_t repeatOption = d.repeatOption;
            const uint32_t maxInvites = d.maxInvites;
            const int32_t dungeonId = d.dungeonId;
            lua_pushstring(L, title.c_str());
            lua_pushstring(L, description.c_str());
            // The creator, asked for when unknown (0x005bd8a0: 0x0067d770
            // with 0x005b78d0).
            lua_pushstring(L, gh->calendarListName(ev.creatorGuid).c_str());
            lua_pushnumber(L, type + 1);          // wire counts from zero
            lua_pushnumber(L, repeatOption + 1);  // and so does this
            lua_pushnumber(L, maxInvites);
            // textureIndex: the dungeon's 1-based place in the event type's
            // CalendarEventGetTextures list, 0 off it (0x005b9700 + 1).
            {
                long place = 0;
                if (type <= 1) {
                    const auto rows = gh->calendarEventTextures(type == 0 ? 1 : 2);
                    for (size_t i = 0; i < rows.size(); ++i) {
                        if (static_cast<int32_t>(rows[i].dungeonId) == dungeonId) {
                            place = static_cast<long>(i) + 1;
                            break;
                        }
                    }
                }
                lua_pushnumber(L, static_cast<lua_Number>(place));
            }
            // A date part not given yet is -1 in the event (0x0076c190), so
            // weekday, month and day answer 0, the year 1999, hour and
            // minute -1.
            const auto pushDate = [L](const wowee::game::WowDate& t, bool hasDate, bool hasTime) {
                lua_pushnumber(L, hasDate ? t.weekday + 1 : 0);
                lua_pushnumber(L, hasDate ? t.month : 0);
                lua_pushnumber(L, hasDate ? t.day : 0);
                lua_pushnumber(L, hasDate ? t.fullYear() : 1999);
                lua_pushnumber(L, hasTime ? t.hour : -1);
                lua_pushnumber(L, hasTime ? t.minute : -1);
            };
            if (draftOpen || calendarEdit().timesEdited) {
                pushDate(d.eventTime, d.hasDate, d.hasTime);
                pushDate(d.lockoutTime, d.hasLockoutDate, d.hasLockoutTime);
            } else {
                // A sent event's two packed times as 0x005f2c00 / 0x005f14b0
                // keep them (0x0076cab0 -> 0x0076c970): a field of all ones is
                // -1, the year five bits wide; 0x005bd8a0 answers weekday,
                // month and day + 1, the year + 2000, hour and minute as they
                // are. The second is the lockout (+0x4dc), not the event's
                // date again.
                const auto pushPacked = [L](uint32_t p) {
                    const auto field = [p](int shift, uint32_t mask) {
                        const uint32_t v = (p >> shift) & mask;
                        return v == mask ? -1 : static_cast<int>(v);
                    };
                    lua_pushnumber(L, field(11, 0x07) + 1);
                    lua_pushnumber(L, field(20, 0x0F) + 1);
                    lua_pushnumber(L, field(14, 0x3F) + 1);
                    lua_pushnumber(L, field(24, 0x1F) + 2000);
                    lua_pushnumber(L, field(6, 0x1F));
                    lua_pushnumber(L, field(0, 0x3F));
                };
                pushPacked(ev.eventTimePacked);
                pushPacked(ev.timeZoneTimePacked);
            }
            // locked 0x10, autoApprove 0x20 (0x005bd8a0, +0x4fc).
            luaPushOneOrNil(L, (ev.flags & wowee::game::calendar_flag::kInvitesLocked) ? 1 : 0);
            luaPushOneOrNil(L, (ev.flags & 0x20u) ? 1 : 0);
            luaPushOneOrNil(L, 0);              // pendingInvite
            // The player's own row on the event's list (0x005b8d60): its
            // status and invite type, each + 1; without one 8 and 2 for a
            // guild event, else 0 and 0. A new event lists its maker
            // (0x005f2a20).
            const wowee::game::CalendarEventInvitee* mine = nullptr;
            for (const auto& inv : ev.invitees)
                if (inv.guid == gh->getPlayerGuid()) { mine = &inv; break; }
            if (mine) {
                lua_pushnumber(L, mine->status + 1);
                lua_pushnumber(L, mine->isGuildMember ? 2 : 1);
            } else if (ev.flags & wowee::game::calendar_flag::kGuildEvent) {
                lua_pushnumber(L, 8);
                lua_pushnumber(L, 2);
            } else {
                lua_pushnumber(L, 0);
                lua_pushnumber(L, 0);
            }
            lua_pushstring(L, wowee::game::calendarTypeForFlags(ev.flags));
            return 25;
        }},
                // CalendarCanSendInvite() - may an invitation go now
                // (0x005b8b30): no calendar request pending and the last
                // invitation two seconds gone (0x00c207f8). Nothing about who
                // may invite - the create-event frame that asks is the
                // editor's - where this answered from the player's own row on
                // the open event's list, and so said no to every invitation to
                // an event still being made.
                {"CalendarCanSendInvite", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, gh && gh->calendarCanSendInvite() ? 1 : 0);
            return 1;
        }},
                {"CalendarEventGetNumInvites", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? static_cast<double>(
                gh->getCalendarEventDetail().invitees.size()) : 0);
            return 1;
        }},
                // CalendarEventGetInvite(index) → name, level, className,
                //   classFilename, inviteStatus, modStatus, inviteIsMine,
                //   inviteType, note (0x005ba220).
                {"CalendarEventGetInvite", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (!gh) return 0;
            const auto& list = gh->getCalendarEventDetail().invitees;
            if (index < 1 || static_cast<size_t>(index) > list.size()) return 0;
            const auto& inv = list[static_cast<size_t>(index) - 1];
            lua_pushstring(L, gh->lookupName(inv.guid).c_str());
            lua_pushnumber(L, inv.level);
            // The class from the name cache, "" and "" while it is not known.
            const uint8_t classId = gh->lookupPlayerClass(inv.guid);
            if (const char* token = luaClassToken(classId)) {
                lua_pushstring(L, localizedClassName(gh, classId, 2).c_str());
                lua_pushstring(L, token);
            } else {
                lua_pushstring(L, "");
                lua_pushstring(L, "");
            }
            lua_pushnumber(L, inv.status + 1);   // wire counts from zero
            // The moderation rank as the list's word for it.
            constexpr uint8_t kModerator = 1, kCreator = 2;
            lua_pushstring(L, inv.rank == kModerator ? "MODERATOR" : inv.rank == kCreator ? "CREATOR" : "");
            lua_pushboolean(L, inv.guid == gh->getPlayerGuid() ? 1 : 0);  // inviteIsMine
            lua_pushnumber(L, inv.isGuildMember ? 2 : 1);                // inviteType
            lua_pushstring(L, inv.note.c_str());
            return 9;
        }},
                // The open event's own questions (0x005b8a50, 0x005b8aa0):
                // whether the player may edit it, and its calendarType - nil
                // with none open.
                {"CalendarEventCanEdit", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, gh && gh->calendarCanEditOpenEvent() ? 1 : 0);
            return 1;
        }},
                {"CalendarEventGetCalendarType", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh || !gh->isCalendarEventOpen()) {
                lua_pushnil(L);
                return 1;
            }
            lua_pushstring(L, wowee::game::calendarTypeForFlags(
                gh->getCalendarEventDetail().flags));
            return 1;
        }},
                // The selected row of the invite list, by its invite id
                // (0x005b8ae0, 0x005bbb00): 0 where no row carries it, or with
                // no event open.
                {"CalendarEventSelectInvite", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: CalendarEventSelectInvite(index)");
            const auto index = static_cast<int>(lua_tointeger(L, 1));
            auto* gh = getGameHandler(L);
            if (gh && index >= 1) gh->calendarSelectInvite(static_cast<size_t>(index) - 1);
            return 0;
        }},
                {"CalendarEventGetSelectedInvite", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            int selected = 0;
            if (gh && gh->isCalendarEventOpen()) {
                const auto& open = gh->getCalendarEventDetail();
                for (size_t i = 0; i < open.invitees.size(); ++i) {
                    if (open.invitees[i].inviteId == open.selectedInviteId) {
                        selected = static_cast<int>(i) + 1;
                        break;
                    }
                }
            }
            lua_pushinteger(L, selected);
            return 1;
        }},
                // The invite list's order, as its criterion and whether it is
                // reversed (0x005b8690): "" and false with no event open.
                {"CalendarEventGetInviteSortCriterion", [](lua_State* L) -> int {
            static constexpr std::array<const char*, 6> kCriteria{
                "name", "level", "class", "status", "party", "notes"};
            auto* gh = getGameHandler(L);
            if (!gh || !gh->isCalendarEventOpen()) {
                lua_pushstring(L, "");
                lua_pushboolean(L, 0);
                return 2;
            }
            const auto& open = gh->getCalendarEventDetail();
            const size_t criterion = open.inviteSortCriterion;
            lua_pushstring(L, criterion < kCriteria.size() ? kCriteria[criterion] : "");
            lua_pushboolean(L, criterion < kCriteria.size() &&
                                   open.inviteSortReversed[criterion] ? 1 : 0);
            return 2;
        }},
                // CalendarEventSortInvites("criterion"[, reverse]) (0x005b8570):
                // one of the six words, anything else "status"; `reverse`
                // turns that one's reversal over, and left out does so too
                // (0x00815500 defaults it to 1).
                {"CalendarEventSortInvites", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1))
                return luaL_error(L, "Usage: CalendarEventSortInvites(\"criteria\", reverse)");
            static constexpr std::array<const char*, 6> kCriteria{
                "name", "level", "class", "status", "party", "notes"};
            std::string word = lua_tostring(L, 1);
            toLowerInPlace(word);
            uint8_t criterion = 3;
            for (size_t i = 0; i < kCriteria.size(); ++i)
                if (word == kCriteria[i]) { criterion = static_cast<uint8_t>(i); break; }
            const bool toggle = luaClientSwitchArg(L, 2, true);
            if (auto* gh = getGameHandler(L)) gh->calendarSortOpenInvites(criterion, toggle);
            return 0;
        }},
                // The player's own answer to the open event (0x005bd6e0,
                // 0x005bd760, 0x005bd750, 0x005bd7d0).
                {"CalendarEventAvailable", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->calendarRespondToOpenEvent(1);
            return 0;
        }},
                {"CalendarEventDecline", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->calendarRespondToOpenEvent(2);
            return 0;
        }},
                {"CalendarEventTentative", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->calendarRespondToOpenEvent(8);
            return 0;
        }},
                {"CalendarEventSignUp", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->calendarSignUpToOpenEvent();
            return 0;
        }},
                // The open event's lock (0x10) and auto-approve (0x20) flags
                // (0x005bb870 - 0x005bb930), on the draft the edit commits as
                // well.
                {"CalendarEventSetLocked", [](lua_State* L) -> int {
            return calendarSetOpenEventFlag(L, 0x10, true);
        }},
                {"CalendarEventClearLocked", [](lua_State* L) -> int {
            return calendarSetOpenEventFlag(L, 0x10, false);
        }},
                {"CalendarEventSetAutoApprove", [](lua_State* L) -> int {
            return calendarSetOpenEventFlag(L, 0x20, true);
        }},
                {"CalendarEventClearAutoApprove", [](lua_State* L) -> int {
            return calendarSetOpenEventFlag(L, 0x20, false);
        }},
                // CalendarEventRemoveInvite(index) (0x005bb0c0).
                {"CalendarEventRemoveInvite", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: CalendarEventRemoveInvite(index)");
            const auto index = static_cast<long long>(std::lround(lua_tonumber(L, 1))) - 1;
            auto* gh = getGameHandler(L);
            if (gh && index >= 0) gh->calendarRemoveOpenInvite(static_cast<size_t>(index));
            return 0;
        }},
                // CalendarEventGetInviteResponseTime(index) → weekday, month,
                // day, year, hour, minute (0x005ba420): when that row answered,
                // all six 0 where it has no time or there is no such row.
                {"CalendarEventGetInviteResponseTime", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: CalendarEventGetInviteResponseTime(index)");
            const auto index = static_cast<long long>(std::lround(lua_tonumber(L, 1))) - 1;
            auto* gh = getGameHandler(L);
            const wowee::game::CalendarEventInvitee* row = nullptr;
            if (gh && gh->isCalendarEventOpen() && index >= 0) {
                const auto& list = gh->getCalendarEventDetail().invitees;
                if (static_cast<size_t>(index) < list.size()) row = &list[static_cast<size_t>(index)];
            }
            if (!row || wowee::game::packWowPackedTime(row->statusTime) == 0) {
                for (int i = 0; i < 6; ++i) lua_pushnumber(L, 0);
                return 6;
            }
            const auto& t = row->statusTime;
            lua_pushnumber(L, t.weekday + 1);
            lua_pushnumber(L, t.month);
            lua_pushnumber(L, t.day);
            lua_pushnumber(L, t.fullYear());
            lua_pushnumber(L, t.hour);
            lua_pushnumber(L, t.minute);
            return 6;
        }},
                // CalendarEventGetTextures(eventType) → name, texture,
                // expansion, difficulty per row (0x005bb970): raids for 1,
                // dungeons for 2, nothing for any other.
                {"CalendarEventGetTextures", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: CalendarEventGetTextures(eventType)");
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const auto rows = gh->calendarEventTextures(
                static_cast<int>(std::lround(lua_tonumber(L, 1))));
            if (rows.empty() || !lua_checkstack(L, static_cast<int>(rows.size() * 4))) return 0;
            for (const auto& r : rows) {
                lua_pushstring(L, r.name.c_str());
                lua_pushstring(L, r.texture.c_str());
                lua_pushinteger(L, static_cast<lua_Integer>(r.expansion));
                lua_pushstring(L, r.difficulty.c_str());
            }
            return static_cast<int>(rows.size() * 4);
        }},
                // Whether the open event is among the invitations still
                // waiting on an answer (0x005bdd90); false with none open.
                {"CalendarEventHasPendingInvite", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, gh && gh->calendarOpenEventHasPendingInvite() ? 1 : 0);
            return 1;
        }},
                // Whether an event has been copied to paste (0x005b8540).
                {"CalendarContextEventClipboard", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, gh && gh->calendarHasCopiedEvent() ? 1 : 0);
            return 1;
        }},
                // ---- Creating an event ----
                //
                // The staging half of the calendar's write side. Each of these
                // writes one field of the draft and CalendarAddEvent sends it;
                // none of them talks to the server on its own, which is what
                // lets the create form be filled in in any order and cancelled
                // without trace.
                // The new event becomes the open one (0x005bbe50), which is
                // what CalendarEventInvite and CalendarAddEvent act on. Its
                // date and time start unset (0x005f2a20): CalendarAddEvent
                // refuses it until they are given.
                {"CalendarNewEvent", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh || !gh->openCalendarNewEvent(wowee::game::CalendarNewKind::Player)) return 0;
            calendarStartNew();
            calendarDraft().flags = gh->getCalendarEventDetail().flags;
            return 0;
        }},
                // Only in a guild; otherwise the error dialog and nothing
                // opened (0x005bcd80 -> 0x005bbf20). Flagged 0x40, with no
                // one on its list and no invitations to it.
                {"CalendarNewGuildAnnouncement", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh || !gh->openCalendarNewEvent(wowee::game::CalendarNewKind::Announcement)) return 0;
            calendarStartNew();
            calendarDraft().flags = gh->getCalendarEventDetail().flags;
            return 0;
        }},
                // Only in a guild; otherwise the error dialog and nothing
                // opened (0x005bc030). CALENDAR_FLAG_GUILD_EVENT, which is
                // what the server reads to decide the event belongs to the
                // guild rather than the player.
                {"CalendarNewGuildEvent", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh || !gh->openCalendarNewEvent(wowee::game::CalendarNewKind::GuildEvent)) return 0;
            calendarStartNew();
            calendarDraft().flags = gh->getCalendarEventDetail().flags;
            return 0;
        }},
                // CalendarEventSetTitle(title) (0x005bb210 -> 0x005f1130): a
                // string, else nothing changes; taken as 0x007e1830 takes it -
                // 32 characters, 128 bytes, one line, no '|'. Only to an open
                // event the player may change: a guild event's with the
                // rank's right to make one (0x005cbca0, 0x100000), any
                // other's where they keep an invite id or made it
                // (0x005f1b30) - the gate all four setters share.
                {"CalendarEventSetTitle", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return 0;
            if (!calendarMayChangeOpenEvent(L)) return 0;
            auto& d = calendarOpenFields(getGameHandler(L));
            // 0x005f1130: compared as given, then copied cut.
            if (d.title != lua_tostring(L, 1)) {
                d.title = wowee::game::clientTextCopy(lua_tostring(L, 1), 0x20, 0x80, true);
                calendarEdit().changed = true;
            }
            return 0;
        }},
                // CalendarEventSetDescription(text) (0x005bb280 -> 0x005f1180):
                // 256 characters, 1024 bytes, line breaks kept.
                {"CalendarEventSetDescription", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return 0;
            if (!calendarMayChangeOpenEvent(L)) return 0;
            auto& d = calendarOpenFields(getGameHandler(L));
            if (d.description != lua_tostring(L, 1)) {   // 0x005f1180
                d.description = wowee::game::clientTextCopy(lua_tostring(L, 1), 0x100, 0x400, false);
                calendarEdit().changed = true;
            }
            return 0;
        }},
                // Interface types count from one and the wire counts from
                // zero, in the same order: constants.lua has
                // CALENDAR_EVENTTYPE_RAID = 1 where CalendarMgr.h has
                // CALENDAR_TYPE_RAID = 0. Passed straight through, every event
                // would be created as the next type along - a raid saved as a
                // dungeon, with nothing to see but the wrong icon.
                // 0x005bb2f0 -> 0x005f11d0: a number, else nothing; the type
                // is the number less one when that is under 5.
                {"CalendarEventSetType", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return 0;
            if (!calendarMayChangeOpenEvent(L)) return 0;
            const int type = luaToClientInt(L, 1) - 1;
            auto& d = calendarOpenFields(getGameHandler(L));
            if (type < 5 && static_cast<uint8_t>(type) != d.type) {   // 0x005f11d0
                d.type = static_cast<uint8_t>(type);
                calendarEdit().changed = true;
            }
            return 0;
        }},
                {"CalendarEventSetDate", [](lua_State* L) -> int {
            // 0x005bb4a0
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2) || !lua_isnumber(L, 3))
                return luaL_error(L, "Usage: CalendarEventSetDate(month, day, year)");
            auto& d = calendarOpenFields(getGameHandler(L));
            const int month = static_cast<int>(luaL_optnumber(L, 1, d.eventTime.month));
            const int day = static_cast<int>(luaL_optnumber(L, 2, d.eventTime.day));
            const int year    = static_cast<int>(luaL_optnumber(L, 3, d.eventTime.fullYear()));
            // 0x005f1260: +0x501 when any of the three differs.
            if (!d.hasDate || month != d.eventTime.month || day != d.eventTime.day ||
                year != d.eventTime.fullYear())
                calendarEdit().changed = true;
            calendarEdit().timesEdited = true;
            d.eventTime.month = month;
            d.eventTime.day = day;
            d.eventTime.yearSince2000 = year - 2000;
            // The weekday is part of the packed field, so it has to follow the
            // date rather than be left at whatever the last one was.
            d.eventTime.weekday = wowee::game::weekdayOf(
                d.eventTime.month, d.eventTime.day, d.eventTime.fullYear()) - 1;
            d.hasDate = true;
            return 0;
        }},
                {"CalendarEventSetTime", [](lua_State* L) -> int {
            // 0x005bb5a0
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: CalendarEventSetTime(hour, minute)");
            auto& d = calendarOpenFields(getGameHandler(L));
            const int hour = static_cast<int>(luaL_optnumber(L, 1, d.eventTime.hour));
            const int minute = static_cast<int>(luaL_optnumber(L, 2, d.eventTime.minute));
            // 0x005f12a0: +0x501 when either differs.
            if (!d.hasTime || hour != d.eventTime.hour || minute != d.eventTime.minute)
                calendarEdit().changed = true;
            calendarEdit().timesEdited = true;
            d.eventTime.hour = hour;
            d.eventTime.minute = minute;
            d.hasTime = true;
            return 0;
        }},
                // The same boundary as the type. The interface hands over a
                // dropdown button id, which counts from one, and the wire's
                // CalendarRepeatType counts from zero - so "Never" would have
                // been sent as "Weekly".
                // 0x005bb380 -> 0x005f1200: the same, under 4.
                {"CalendarEventSetRepeatOption", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return 0;
            if (!calendarMayChangeOpenEvent(L)) return 0;
            const int option = luaToClientInt(L, 1) - 1;
            auto& d = calendarOpenFields(getGameHandler(L));
            if (option < 4 && static_cast<uint8_t>(option) != d.repeatOption) {   // 0x005f1200
                d.repeatOption = static_cast<uint8_t>(option);
                calendarEdit().changed = true;
            }
            return 0;
        }},
                // CalendarEventSetTextureID(textureIndex) (0x005bb800 ->
                // 0x005b9630): the dungeon at that 1-based place in the list
                // CalendarEventGetTextures gives for the event's type - a raid
                // (wire type 0) the raids', a dungeon (1) the dungeons'. Any
                // other type, or a place off the list, changes nothing.
                {"CalendarEventSetTextureID", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: CalendarEventSetTextureID(textureIndex)");
            auto* gh = getGameHandler(L);
            auto& draft = calendarOpenFields(gh);
            if (!gh || draft.type > 1) return 0;
            const long index = std::lround(lua_tonumber(L, 1)) - 1;
            const auto rows = gh->calendarEventTextures(draft.type == 0 ? 1 : 2);
            if (index >= 0 && static_cast<size_t>(index) < rows.size()) {
                const auto id = static_cast<int32_t>(rows[static_cast<size_t>(index)].dungeonId);
                if (id != draft.dungeonId) calendarEdit().changed = true;   // 0x005f1390
                draft.dungeonId = id;
            }
            return 0;
        }},
                // Editing the open event, and deleting it.
                //
                // Both act on whichever event is open rather than on the
                // draft, which is what the interface means: the edit form is
                // filled from the open event and CalendarUpdateEvent commits
                // it back. With nothing open there is nothing to change, so
                // both do nothing rather than inventing an id.
                {"CalendarUpdateEvent", [](lua_State* L) -> int {
            // 0x005bced0 asks the taint check first (kind 0x13: insecure code
            // only inside a hardware event).
            if (!taint::allowed(L, 0x13)) return 0;
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            // 0x005bc310: nothing while a request is out (0xc207f3), with no
            // event open or with a new one open (+0x500); without the right
            // to edit it (0x005b7d20), CALENDAR_ERROR_PERMISSIONS.
            if (gh->isCalendarActionPending() || gh->isCalendarDraftOpen()) return 0;
            const auto& open = gh->getCalendarEventDetail();
            if (open.eventId == 0) return 0;
            if (!gh->calendarCanEditOpenEvent()) {
                gh->calendarSayError("CALENDAR_ERROR_PERMISSIONS", "You do not have permission to do that.");
                return 0;
            }
            // 0x005f1ef0: nothing unless +0x501 is set, which it clears; an
            // event whose date (+0x4bc) is now or gone by the game clock
            // (0x0076ccc0: 0x0076c890 equal or 0x0076c6d0 earlier) says
            // CALENDAR_ERROR_EVENT_PASSED. Otherwise the event id and the
            // invite id it keeps for the player (+0x28).
            auto& fields = calendarOpenFields(gh);
            if (!calendarEdit().changed) return 0;
            calendarEdit().changed = false;
            if (const auto now = gh->getGameDate();
                now && wowee::game::calendarMinuteKey(fields.eventTime) <= wowee::game::calendarMinuteKey(*now)) {
                gh->calendarSayError("CALENDAR_ERROR_EVENT_PASSED", "This event has passed.");
                return 0;
            }
            gh->updateCalendarEvent(open.eventId, wowee::game::calendarOwnInviteId(open, gh->getPlayerGuid()),
                                    fields);
            return 0;
        }},
                {"CalendarRemoveEvent", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->removeOpenCalendarEvent();   // 0x005ba5a0 -> 0x005b96a0
            return 0;
        }},
                // Whether the edit form has anything to commit. The interface
                // greys its save button on this, so answering true always
                // would offer to save an event nobody had touched.
                {"CalendarEventHaveSettingsChanged", [](lua_State* L) -> int {
            // 0x005b8a10: the open event's +0x501 byte, false with none open.
            auto* gh = getGameHandler(L);
            if (!gh || !gh->isCalendarEventOpen()) { lua_pushboolean(L, 0); return 1; }
            calendarOpenFields(gh);
            lua_pushboolean(L, calendarEdit().changed ? 1 : 0);
            return 1;
        }},
                // Setting another invitee's status or moderator rank, which
                // is what an event's owner does to confirm, bench or promote
                // someone. The player's own answer is a different packet
                // (CMSG_CALENDAR_EVENT_RSVP) and goes through the RSVP verbs.
                //
                // The index is into the open event's invite list, and the
                // status arrives one-based from the interface where the wire
                // counts from zero. Both rounded and less one (0x005b8730);
                // the checks are 0x005b7d60 / 0x005f2750's.
                {"CalendarEventSetStatus", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: CalendarEventSetStatus(index, status)");
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(std::llround(lua_tonumber(L, 1))) - 1;
            const int status = static_cast<int>(std::llround(lua_tonumber(L, 2))) - 1;
            if (gh) gh->calendarSetOpenInviteStatus(index, status);
            return 0;
        }},
                {"CalendarEventSetModerator", [](lua_State* L) -> int {
            // 0x005b87d0 -> 0x005b7dc0(index - 1, 1)
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: CalendarEventSetModerator(index)");
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(std::llround(lua_tonumber(L, 1))) - 1;
            if (gh) gh->calendarSetOpenInviteModerator(index, 1);
            return 0;
        }},
                {"CalendarEventClearModerator", [](lua_State* L) -> int {
            // 0x005b8840 -> 0x005b7dc0(index - 1, 0)
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: CalendarEventClearModerator(index)");
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(std::llround(lua_tonumber(L, 1))) - 1;
            if (gh) gh->calendarSetOpenInviteModerator(index, 0);
            return 0;
        }},
                // CalendarEventInvite(name) - invite someone to the open event
                // (0x005bcf00 -> 0x005bc360): to a new one before it exists,
                // or to the one opened. Which, and whether the player may, is
                // the open event's; the checks are calendarEventInvite's.
                {"CalendarEventInvite", [](lua_State* L) -> int {
            const char* name = lua_tostring(L, 1);
            auto* gh = getGameHandler(L);
            if (!gh || !name) return 0;
            gh->calendarEventInvite(name);
            return 0;
        }},
                // The three bounds go on the wire: this has its own opcode
                // rather than being an invitation with the name left out, and
                // the server picks the members from them. The rank counts from
                // 1 here and from 0 on the wire (0x005bccb0).
                {"CalendarMassInviteGuild", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) && !lua_isnumber(L, 2) && !lua_isnumber(L, 3))
                return luaL_error(L, "Usage: CalendarMassInviteGuild(minLevel, maxLevel, minRank)");
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            gh->massInviteGuildToCalendarEvent(
                static_cast<uint32_t>(std::lround(lua_tonumber(L, 1))),
                static_cast<uint32_t>(std::lround(lua_tonumber(L, 2))),
                static_cast<uint32_t>(std::lround(lua_tonumber(L, 3)) - 1));
            return 0;
        }},
                // CalendarMassInviteArenaTeam(index) (0x005bce60): arena team
                // 1-3 (its usage text names CalendarNewArenaTeamEvent).
                {"CalendarMassInviteArenaTeam", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: CalendarNewArenaTeamEvent(index)");
            if (auto* gh = getGameHandler(L))
                gh->massInviteArenaTeamToCalendarEvent(
                    static_cast<uint32_t>(std::lround(lua_tonumber(L, 1)) - 1));
            return 0;
        }},
                // And the commit (0x005bcc70), held five seconds after the
                // last (createCalendarEvent).
                {"CalendarAddEvent", [](lua_State* L) -> int {
            if (!taint::allowed(L, 0x13)) return 0;   // 0x005bcc70
            if (auto* gh = getGameHandler(L)) {
                gh->createCalendarEvent(calendarDraft());
            }
            return 0;
        }},
                // CalendarCanAddEvent() - may an event be added now
                // (0x005b8ba0): no calendar request pending and the last added
                // five seconds gone (0x00c207fc).
                {"CalendarCanAddEvent", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, gh && gh->calendarCanAddEvent() ? 1 : 0);
            return 1;
        }},
                // ---- The right-click menu on a day's event ----
                //
                // CalendarContextSelectEvent names the row the menu is about
                // and every verb below acts on that one. Kept as state because
                // the menu asks for it back - the dropdown is built in one
                // call and clicked in another, with nothing carried between.
                {"CalendarContextSelectEvent", [](lua_State* L) -> int {
            // 0x005ba5b0
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2) || !lua_isnumber(L, 3))
                return luaL_error(L, "Usage: CalendarContextSelectEvent([-1.0.1], monthDay, index)");
            // 0x005b97d0: the record the row holds now is kept by what it
            // is; a row that holds none leaves the selection as it was.
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const int offset = static_cast<int>(luaL_optnumber(L, 1, 0));
            const int day = static_cast<int>(std::lround(luaL_optnumber(L, 2, 0)));
            const int index = static_cast<int>(std::lround(luaL_optnumber(L, 3, 0)));
            const auto rows = calendarRowsFor(*gh, offset, day);
            if (index < 1 || static_cast<size_t>(index) > rows.size()) return 0;
            const auto viewed = calendarViewedMonth();
            const auto info = wowee::game::calendarMonthAt(viewed.first, viewed.second, offset);
            calendarContextSelection() = calendarRowIdentity(gh->getCalendarData(),
                                                             rows[static_cast<size_t>(index) - 1], info.year,
                                                             info.month, day);
            return 0;
        }},
                {"CalendarContextGetEventIndex", [](lua_State* L) -> int {
            // 0x005ba680: where the record is now (0x005b9000), 0, 0, 0
            // with none or none found.
            auto* gh = getGameHandler(L);
            std::optional<CalendarContextRow> row;
            if (gh && calendarContextSelected(gh)) row = calendarFindRow(*gh, calendarContextSelection());
            if (!row) {
                lua_pushinteger(L, 0); lua_pushinteger(L, 0); lua_pushinteger(L, 0);
                return 3;
            }
            lua_pushnumber(L, row->monthOffset);
            lua_pushnumber(L, row->day);
            lua_pushnumber(L, row->index);
            return 3;
        }},
                // Answering an invitation, which is the one calendar action
                // that needs nothing staged first. The status values are the
                // server's CalendarInviteStatus (CalendarMgr.h:73).
                // The record's invitation (0x005ba700, 0x005ba7f0, 0x005ba910,
                // 0x005baa20): still to answer (invite flags 1); "CREATOR" or
                // "MODERATOR"; its status, from 1 (0 for no record); its
                // type.
                {"CalendarContextInviteIsPending", [](lua_State* L) -> int {
            std::optional<CalendarRecord> rec;
            if (!calendarRecordArg(L, rec))
                return luaL_error(L, "Usage: CalendarContextInviteIsPending([-1.0.1], monthDay, index)");
            lua_pushboolean(L, rec && (rec->invite.flags & 1u) != 0 ? 1 : 0);
            return 1;
        }},
                {"CalendarContextInviteModeratorStatus", [](lua_State* L) -> int {
            std::optional<CalendarRecord> rec;
            if (!calendarRecordArg(L, rec))
                return luaL_error(L, "Usage: CalendarContextInviteModeratorStatus([-1.0.1], monthDay, index)");
            if (rec && (rec->invite.flags & 6u) != 0) lua_pushstring(L, calendarModeratorText(rec->invite.flags));
            else lua_pushnil(L);
            return 1;
        }},
                {"CalendarContextInviteStatus", [](lua_State* L) -> int {
            std::optional<CalendarRecord> rec;
            if (!calendarRecordArg(L, rec))
                return luaL_error(L, "Usage: CalendarContextInviteStatus([-1.0.1], monthDay, index)");
            lua_pushnumber(L, rec ? rec->invite.status + 1 : 0);
            return 1;
        }},
                {"CalendarContextInviteType", [](lua_State* L) -> int {
            std::optional<CalendarRecord> rec;
            if (!calendarRecordArg(L, rec))
                return luaL_error(L, "Usage: CalendarContextInviteType([-1.0.1], monthDay, index)");
            lua_pushnumber(L, rec ? calendarInviteType(*rec) : 0);
            return 1;
        }},
                // CalendarGetDayEventSequenceInfo (0x005b9ca0): the day's
                // place in the record's run (from 0), the run's length, and
                // the sequence type; 0, 0, "" for no record.
                {"CalendarGetDayEventSequenceInfo", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2) || !lua_isnumber(L, 3))
                return luaL_error(L, "Usage: CalendarGetDayEventSequenceInfo([-1.0.1], monthDay, index)");
            std::optional<CalendarRecord> rec;
            calendarRecordArg(L, rec);
            if (!rec) {
                lua_pushnumber(L, 0);
                lua_pushnumber(L, 0);
                lua_pushstring(L, "");
                return 3;
            }
            lua_pushnumber(L, rec->entry.sequenceIndex);
            lua_pushnumber(L, rec->entry.numSequenceDays);
            lua_pushstring(L, calendarSequenceType(rec->flags, rec->entry.sequenceIndex,
                                                   rec->entry.numSequenceDays));
            return 3;
        }},
                // The open event's moderation (0x005b88b0, 0x005b88e0).
                {"CalendarEventIsModerator", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, gh && gh->calendarIsModerator() ? 1 : 0);
            return 1;
        }},
                {"CalendarEventCanModerate", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: CalendarEventCanModerate(index)");
            auto* gh = getGameHandler(L);
            const auto index = static_cast<int>(std::lround(lua_tonumber(L, 1)));
            lua_pushboolean(L, gh && index >= 1 && gh->calendarCanModerate(static_cast<size_t>(index) - 1) ? 1 : 0);
            return 1;
        }},
                // CalendarEventSetSize(size) (0x005bb410 -> 0x005f1230): where
                // the player may edit the open event, the most it may hold -
                // more than one, and not for an announcement or a guild event
                // (0x440).
                {"CalendarEventSetSize", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return 0;
            auto* gh = getGameHandler(L);
            const auto size = static_cast<uint32_t>(std::lround(lua_tonumber(L, 1)));
            if (!gh || !gh->calendarCanEditOpenEvent()) return 0;
            constexpr uint32_t kNoSize = wowee::game::calendar_flag::kAnnouncement |
                                         wowee::game::calendar_flag::kGuildEvent;
            auto& d = calendarOpenFields(gh);
            if ((gh->getCalendarEventDetail().flags & kNoSize) == 0 && size > 1 && size != d.maxInvites) {
                d.maxInvites = size;   // 0x005f1230
                calendarEdit().changed = true;
            }
            return 0;
        }},
                // CalendarEventSetLockoutDate(month, day, year) and
                // CalendarEventSetLockoutTime(hour, minute) (0x005bb650,
                // 0x005bb750 -> 0x005f12e0, 0x005f1340): the open event's
                // second time, where the player may edit it and it is no
                // announcement or guild event; else, or for a date or time
                // that is none, CALENDAR_ERROR_INVALID_DATE / _TIME.
                {"CalendarEventSetLockoutDate", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2) || !lua_isnumber(L, 3))
                return luaL_error(L, "Usage: CalendarEventSetLockoutDate(month, day, year)");
            auto* gh = getGameHandler(L);
            const int month = static_cast<int>(std::lround(lua_tonumber(L, 1)));
            const int day = static_cast<int>(std::lround(lua_tonumber(L, 2)));
            const int year = static_cast<int>(std::lround(lua_tonumber(L, 3)));
            constexpr uint32_t kNoLockout = wowee::game::calendar_flag::kAnnouncement |
                                            wowee::game::calendar_flag::kGuildEvent;
            const bool editable = gh && gh->calendarCanEditOpenEvent() &&
                                  (gh->getCalendarEventDetail().flags & kNoLockout) == 0;
            // 0x0076c480: a day of a month of 2000 to 2031.
            const bool valid = month >= 1 && month <= 12 && year >= 2000 && year < 2032 && day >= 1 &&
                               day <= wowee::game::calendarMonthAt(month, year, 0).numDays;
            if (!editable || !valid) {
                if (gh) gh->calendarSayError("CALENDAR_ERROR_INVALID_DATE", "Enter a valid date.");
                return 0;
            }
            auto& d = calendarOpenFields(gh);
            // 0x005f12e0: +0x501 when any part differs.
            if (!d.hasLockoutDate || month != d.lockoutTime.month || day != d.lockoutTime.day ||
                year - 2000 != d.lockoutTime.yearSince2000)
                calendarEdit().changed = true;
            calendarEdit().timesEdited = true;
            d.lockoutTime.month = month;
            d.lockoutTime.day = day;
            d.lockoutTime.yearSince2000 = year - 2000;
            d.lockoutTime.weekday = wowee::game::weekdayOf(month, day, year) - 1;
            d.hasLockoutDate = true;
            return 0;
        }},
                {"CalendarEventSetLockoutTime", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: CalendarEvenSettLockoutTime(hour, minute)");
            auto* gh = getGameHandler(L);
            const auto hour = static_cast<uint32_t>(std::lround(lua_tonumber(L, 1)));
            const auto minute = static_cast<uint32_t>(std::lround(lua_tonumber(L, 2)));
            constexpr uint32_t kNoLockout = wowee::game::calendar_flag::kAnnouncement |
                                            wowee::game::calendar_flag::kGuildEvent;
            const bool editable = gh && gh->calendarCanEditOpenEvent() &&
                                  (gh->getCalendarEventDetail().flags & kNoLockout) == 0;
            // 0x0076c3c0: an hour under 24 and a minute under 60.
            if (!editable || hour >= 24 || minute >= 60) {
                if (gh) gh->calendarSayError("CALENDAR_ERROR_INVALID_TIME", "Enter a valid time.");
                return 0;
            }
            auto& d = calendarOpenFields(gh);
            if (!d.hasLockoutTime || static_cast<int>(hour) != d.lockoutTime.hour ||
                static_cast<int>(minute) != d.lockoutTime.minute)
                calendarEdit().changed = true;   // 0x005f1340
            calendarEdit().timesEdited = true;
            d.lockoutTime.hour = static_cast<int>(hour);
            d.lockoutTime.minute = static_cast<int>(minute);
            d.hasLockoutTime = true;
            return 0;
        }},
                {"CalendarContextInviteAvailable", [](lua_State* L) -> int {
            // 0x005bab50: three numbers naming a row, or the row the menu
            // is about; with neither, the usage error.
            return calendarRespondFromContext(L, 1,   // accepted
                                              "Usage: CalendarContextInviteAvailable([-1.0.1], monthDay, index)");
        }},
                {"CalendarContextInviteDecline", [](lua_State* L) -> int {
            // 0x005bad00: as Available.
            return calendarRespondFromContext(L, 2,   // declined
                                              "Usage: CalendarContextInviteDecline([-1.0.1], monthDay, index)");
        }},
                {"CalendarContextInviteTentative", [](lua_State* L) -> int {
            // 0x005bcf30: as Available.
            return calendarRespondFromContext(
                L, 8, "Usage: Script_CalendarContextInviteTentative([-1.0.1], monthDay, index)");   // tentative
        }},
                {"CalendarContextInviteRemove", [](lua_State* L) -> int {
            // 0x005bd040: three numbers naming a row, or the row the menu
            // is about; with neither, the usage error.
            uint64_t named = 0;
            if (!calendarNamedOrContextEvent(L, named))
                return luaL_error(L, "Usage: CalendarContextInviteRemove([-1.0.1], monthDay, index)");
            // 0x005bc4d0: CMSG_CALENDAR_EVENT_REMOVE_INVITE for the player's
            // own invitation (this sent an RSVP with status 9).
            if (auto* gh = getGameHandler(L)) gh->calendarContextRemoveInvite(named);
            return 0;
        }},
                // Whether the player may edit or delete the row the menu is
                // about, which is whether they created it. The server decides
                // for real and refuses otherwise; this is what greys the menu
                // entry rather than letting it be clicked and rejected.
                {"CalendarContextEventCanEdit", [](lua_State* L) -> int {
            // 0x005baeb0: the record three numbers name, or the menu's; with
            // neither, the usage error. A guild event or announcement (flags
            // 0x440) asks the rank's calendar right, anything else the
            // invite's creator or moderator bits (0x6).
            std::optional<CalendarRecord> rec;
            if (!calendarRecordArg(L, rec))
                return luaL_error(L, "Usage: CalendarContextEventCanEdit([-1.0.1], monthDay, index)");
            auto* gh = getGameHandler(L);
            bool can = false;
            if (gh && rec) {
                if (rec->flags & 0x440u) can = gh->isInGuild() && (gh->getPlayerGuildRankRights() & 0x00100000u);
                else can = (rec->invite.flags & 0x6u) != 0;
            }
            lua_pushboolean(L, can ? 1 : 0);
            return 1;
        }},
                // CalendarContextEventCanComplain([monthOffset, day, index])
                // (0x005bd4f0) and CalendarContextEventComplain (0x005bd600):
                // the row named, or the one the menu is about, a usage error
                // with neither. Whether and how is calendarCanComplain's and
                // calendarComplain's.
                {"CalendarContextEventCanComplain", [](lua_State* L) -> int {
            uint64_t eventId = 0;
            if (!calendarNamedOrContextEvent(L, eventId))
                return luaL_error(L, "Usage: CalendarContextEventCanComplain([-1.0.1], monthDay, index)");
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, gh && eventId && gh->calendarCanComplain(eventId) ? 1 : 0);
            return 1;
        }},
                {"CalendarContextEventComplain", [](lua_State* L) -> int {
            uint64_t eventId = 0;
            if (!calendarNamedOrContextEvent(L, eventId))
                return luaL_error(L, "Usage: CalendarContextEventComplain([-1.0.1], monthDay, index)");
            if (auto* gh = getGameHandler(L); gh && eventId) gh->calendarComplain(eventId);
            return 0;
        }},
                // CalendarContextDeselectEvent() (0x005b8510): the menu is
                // about no event any more.
                {"CalendarContextDeselectEvent", [](lua_State*) -> int {
            calendarContextSelection() = {};
            return 0;
        }},
                // CalendarGetMonthNames() / CalendarGetWeekdayNames()
                // (0x005b80e0, 0x005b8120): the interface's MONTH_JANUARY ..
                // MONTH_DECEMBER and WEEKDAY_SUNDAY .. WEEKDAY_SATURDAY.
                {"CalendarGetMonthNames", [](lua_State* L) -> int {
            static constexpr const char* kMonths[12] = {
                "MONTH_JANUARY", "MONTH_FEBRUARY", "MONTH_MARCH", "MONTH_APRIL",
                "MONTH_MAY", "MONTH_JUNE", "MONTH_JULY", "MONTH_AUGUST",
                "MONTH_SEPTEMBER", "MONTH_OCTOBER", "MONTH_NOVEMBER", "MONTH_DECEMBER"};
            for (const char* key : kMonths) pushGlobalText(L, key);
            return 12;
        }},
                {"CalendarGetWeekdayNames", [](lua_State* L) -> int {
            static constexpr const char* kDays[7] = {
                "WEEKDAY_SUNDAY", "WEEKDAY_MONDAY", "WEEKDAY_TUESDAY", "WEEKDAY_WEDNESDAY",
                "WEEKDAY_THURSDAY", "WEEKDAY_FRIDAY", "WEEKDAY_SATURDAY"};
            for (const char* key : kDays) pushGlobalText(L, key);
            return 7;
        }},
                // Delete the row the menu is about.
                {"CalendarContextEventRemove", [](lua_State* L) -> int {
            // 0x005bd220: three numbers naming a row, or the row the menu
            // is about; with neither, the usage error.
            std::optional<CalendarRecord> rec;
            if (!calendarRecordArg(L, rec))
                return luaL_error(L, "Usage: Script_CalendarContextEventRemove([-1.0.1], monthDay, index)");
            auto* gh = getGameHandler(L);
            if (!gh || !rec) return 0;
            // A guild event or announcement (0x440) asks the rank's calendar
            // right (0x005cbca0), anything else the row's creator or
            // moderator bits (+0x9c & 6); refused, CALENDAR_ERROR_PERMISSIONS.
            const bool may = (rec->flags & 0x440u)
                ? gh->isInGuild() && (gh->getPlayerGuildRankRights() & 0x00100000u) != 0
                : (rec->invite.flags & 0x6u) != 0;
            if (!may) {
                gh->calendarSayError("CALENDAR_ERROR_PERMISSIONS", "You do not have permission to do that.");
                return 0;
            }
            if (!rec->event) return 0;
            // 0x005bc6d0: the event, the row's invite id (+0xb0) and its flags.
            uint64_t inviteId = 0;
            for (const auto& inv : gh->getCalendarData().invites)
                if (inv.eventId == rec->event->eventId) { inviteId = inv.inviteId; break; }
            gh->removeCalendarEventRow(rec->event->eventId, inviteId, rec->flags);
            return 0;
        }},
                // CalendarContextEventCopy([monthOffset, day, index]) - keep
                // an event to paste (0x005bd340): the row named, or with any
                // of the three missing the one the menu is about (0x00c207e8),
                // a usage error with neither. Whether the player may is
                // calendarCopyEvent's.
                {"CalendarContextEventCopy", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const bool named = !lua_isnoneornil(L, 1) && !lua_isnoneornil(L, 2) &&
                               !lua_isnoneornil(L, 3);
            std::optional<wowee::game::CalendarDayEntry> entry;
            if (named) {
                const auto rows = calendarRowsFor(*gh, static_cast<int>(std::lround(lua_tonumber(L, 1))),
                                                  static_cast<int>(std::lround(lua_tonumber(L, 2))));
                const int index = static_cast<int>(std::lround(lua_tonumber(L, 3)));
                if (index >= 1 && static_cast<size_t>(index) <= rows.size())
                    entry = rows[static_cast<size_t>(index) - 1];
            } else if (!calendarContextSelected(gh)) {
                return luaL_error(L, "Usage: Script_CalendarContextEventCopy([-1.0.1], monthDay, index)");
            } else {
                entry = calendarContextEntry(*gh);
            }
            if (!entry || entry->kind != wowee::game::CalendarEntryKind::Event) return 0;
            gh->calendarCopyEvent(gh->getCalendarData().events[entry->index].eventId);
            return 0;
        }},
                // CalendarContextEventPaste(monthOffset, day) - the copied
                // event onto that day at its own hour (0x005bd460 ->
                // 0x005bc870), held five seconds after the last event added
                // or pasted, as CalendarAddEvent is.
                {"CalendarContextEventPaste", [](lua_State* L) -> int {
            if (lua_isnoneornil(L, 1) || lua_isnoneornil(L, 2))
                return luaL_error(L, "Usage: Script_CalendarContextEventPaste([-1.0.1], monthDay)");
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const auto viewed = calendarViewedMonth();
            const auto info = wowee::game::calendarMonthAt(
                viewed.first, viewed.second, static_cast<int>(std::lround(lua_tonumber(L, 1))));
            gh->calendarPasteEvent(info.month, info.year,
                                   static_cast<int>(std::lround(lua_tonumber(L, 2))), info.numDays);
            return 0;
        }},
                // Signing up to a guild event: CMSG_CALENDAR_EVENT_SIGNUP
                // (0x005bc5e0(row, 0)), not an RSVP - this sent RSVP status 6.
                {"CalendarContextEventSignUp", [](lua_State* L) -> int {
            // 0x005bd130: three numbers naming a row, or the row the menu
            // is about; with neither, the usage error.
            uint64_t named = 0;
            if (!calendarNamedOrContextEvent(L, named))
                return luaL_error(L, "Usage: CalendarContextEventSignUp([-1.0.1], monthDay, index)");
            if (auto* gh = getGameHandler(L)) gh->calendarContextSignUp(named);
            return 0;
        }},
                // Which of the six kinds the menu's row is, so the menu can
                // offer the right verbs. Read from the same day list the row
                // was chosen out of.
                {"CalendarContextEventGetCalendarType", [](lua_State* L) -> int {
            // 0x005bafc0: the record three numbers name, or the menu's; with
            // neither, the usage error. Its kind by its flags (0x005b7fd0).
            std::optional<CalendarRecord> rec;
            if (!calendarRecordArg(L, rec))
                return luaL_error(L, "Usage: CalendarContextEventGetCalendarType([-1.0.1], monthDay, index)");
            auto* gh = getGameHandler(L);
            if (!gh || !rec) { lua_pushnil(L); return 1; }
            if (rec->entry.kind == wowee::game::CalendarEntryKind::Holiday) lua_pushstring(L, "HOLIDAY");
            else if (rec->event) lua_pushstring(L, calendarTypeName(*rec->event));
            else lua_pushnil(L);
            return 1;
        }},
                // Which event is selected, as monthOffset, day, index.
                //
                // Nothing is selected until an event view exists to select
                // into, so all three are nil - but three nils rather than no
                // values at all. The interface unpacks it as a group, and a
                // binding that answers short is the shape framexml_short_returns
                // is pinned at zero to catch: it reads as correct here only
                // because Lua happens to fill the rest with nil.
                // CalendarGetEventIndex() (0x005b9f80): where the open event
                // sits - month offset, day, index - or 0, 0, 0.
                // CalendarEventGetStatusOptions(index) (0x005bb130): for the
                // open event's invitee at that index, the statuses the player
                // may set as (status index, text) pairs - 1-5 and 8, not 1
                // or 2 on a guild event (0x400), never the one they have.
                // Not allowed to edit: CALENDAR_ERROR_PERMISSIONS and nothing.
                {"CalendarEventGetStatusOptions", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: CalendarEventGetStatusOptions(index)");
            auto* gh = getGameHandler(L);
            if (!gh || !gh->isCalendarEventOpen()) return 0;
            if (!gh->calendarCanEditOpenEvent()) {
                gh->calendarSayError("CALENDAR_ERROR_PERMISSIONS", "You do not have permission to do that.");
                return 0;
            }
            static constexpr const char* kStatus[9] = {
                "CALENDAR_STATUS_INVITED", "CALENDAR_STATUS_ACCEPTED", "CALENDAR_STATUS_DECLINED",
                "CALENDAR_STATUS_CONFIRMED", "CALENDAR_STATUS_OUT", "CALENDAR_STATUS_STANDBY",
                "CALENDAR_STATUS_SIGNEDUP", "CALENDAR_STATUS_NOT_SIGNEDUP", "CALENDAR_STATUS_TENTATIVE"};
            const auto& detail = gh->getCalendarEventDetail();
            const int index = static_cast<int>(std::lround(lua_tonumber(L, 1))) - 1;
            if (index < 0 || static_cast<size_t>(index) >= detail.invitees.size()) return 0;
            const uint8_t current = detail.invitees[static_cast<size_t>(index)].status;
            int n = 0;
            for (uint32_t s = 1; s < 9; ++s) {
                if (s == 6 || s == 7) continue;
                if ((detail.flags & 0x400u) && (s == 1 || s == 2)) continue;
                if (s == current) continue;
                lua_pushinteger(L, s + 1);
                pushGlobalText(L, kStatus[s]);
                n += 2;
            }
            return n;
        }},
                {"CalendarGetEventIndex", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const auto open = gh ? gh->getCalendarOpenRow() : wowee::game::CalendarOpenRow{};
            if (open.eventId != 0 || open.day != 0) {
                const auto viewed = calendarViewedMonth();
                for (int offset = -1; offset <= 1; ++offset) {
                    const auto info = wowee::game::calendarMonthAt(viewed.first, viewed.second, offset);
                    // A holiday's or a lockout's day is its own.
                    if (open.day != 0 && (info.month != open.month || info.year != open.year)) continue;
                    for (int day = 1; day <= info.numDays; ++day) {
                        if (open.day != 0 && day != open.day) continue;
                        const auto rows = calendarRowsFor(*gh, offset, day);
                        for (size_t i = 0; i < rows.size(); ++i) {
                            if (!wowee::game::calendarIsOpenRow(gh->getCalendarData(), rows[i], open)) continue;
                            lua_pushinteger(L, offset);
                            lua_pushinteger(L, day);
                            lua_pushinteger(L, static_cast<lua_Integer>(i + 1));
                            return 3;
                        }
                    }
                }
            }
            lua_pushinteger(L, 0);
            lua_pushinteger(L, 0);
            lua_pushinteger(L, 0);
            return 3;
        }},
                // The first unanswered invite on a day, or zero.
                //
                // A number always, never nothing: the interface compares it
                // straight away - `if ( pendingInviteIndex > 0 )` with no
                // guard in front - so nil raises rather than reading as "no
                // invite". The invite list the server sends is not per-day, so
                // a day has one only when one of its events is in it.
                {"CalendarGetFirstPendingInvite", [](lua_State* L) -> int {
            // 0x005b9e10
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: CalendarGetDay([-1,0,1], monthDay)");
            const auto rows = calendarDayRows(L);
            auto* gh = getGameHandler(L);
            if (!gh) { lua_pushnumber(L, 0); return 1; }
            const auto& cal = gh->getCalendarData();
            for (size_t i = 0; i < rows.size(); ++i) {
                if (rows[i].kind != wowee::game::CalendarEntryKind::Event) continue;
                const uint64_t id = cal.events[rows[i].index].eventId;
                for (const auto& invite : cal.invites) {
                    // 0 is CALENDAR_INVITESTATUS_INVITED - still unanswered.
                    if (invite.eventId == id && invite.status == 0) {
                        lua_pushnumber(L, static_cast<double>(i + 1));
                        return 1;
                    }
                }
            }
            lua_pushnumber(L, 0);
            return 1;
        }},
                // ---- The month the grid is drawn from ----
                //
                // The viewed month is the interface's own state in WoW too:
                // CalendarSetMonth and CalendarSetAbsMonth move it and
                // CalendarGetMonth reads it back, so it is kept here rather
                // than recomputed from the clock on every call - which would
                // make the previous-month button do nothing.
                {"CalendarGetMonth", [](lua_State* L) -> int {
            // The offset is optional: CalendarGetMonth() means the viewed
            // month, and the interface calls it that way and with -1 and 1 in
            // the same breath to fill the leading and trailing cells.
            // 0x005b99f0: a number truncated, anything else 0 - not an error.
            const int offset = lua_isnumber(L, 1) ? luaToClientInt(L, 1) : 0;
            const auto viewed = calendarViewedMonth();
            const auto info = wowee::game::calendarMonthAt(
                viewed.first, viewed.second, offset);
            lua_pushnumber(L, info.month);
            lua_pushnumber(L, info.year);
            lua_pushnumber(L, info.numDays);
            lua_pushnumber(L, info.firstWeekday);
            return 4;
        }},
                {"CalendarSetMonth", [](lua_State* L) -> int {
            // 0x005bcc00
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: CalendarSetMonth(offsetMonths)");
            const int offset = static_cast<int>(luaL_checknumber(L, 1));
            const auto viewed = calendarViewedMonth();
            const auto info = wowee::game::calendarMonthAt(
                viewed.first, viewed.second, offset);
            calendarSetViewedMonth(info.month, info.year);
            return 0;
        }},
                {"CalendarSetAbsMonth", [](lua_State* L) -> int {
            // 0x005c43b0
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: CalendarSetAbsMonth(month[, year])");
            // The year is optional and stays the one viewed (0x005c43b0).
            calendarSetViewedMonth(static_cast<int>(lua_tonumber(L, 1)),
                                   lua_isnumber(L, 2) ? static_cast<int>(lua_tonumber(L, 2))
                                                      : calendarViewedMonth().second);
            return 0;
        }},
                // The ends of the range, both as weekday, month, day, year.
                //
                // Nothing on the wire says how far the server will let the
                // player look or book, so this client offers the year either
                // side of today. A year ahead is the limit the interface
                // already has a string for - CALENDAR_ERROR_CREATEDATE_AFTER_MAX
                // - and the same span back keeps past events reachable, which
                // is what the previous-month button is for.
                // CalendarGetMaxDate() (0x005b82a0): the last day there is,
                // 31 December 2030 - the day before 1 January 2031 - as
                // weekday, month, day, year.
                {"CalendarGetMaxDate", [](lua_State* L) -> int {
            lua_pushnumber(L, wowee::game::weekdayOf(12, 31, 2030));
            lua_pushnumber(L, 12);
            lua_pushnumber(L, 31);
            lua_pushnumber(L, 2030);
            return 4;
        }},
                // CalendarGetMinHistoryDate() (0x005b8350): the game clock's
                // date (0x00d37f98) fourteen days back - with none, its
                // unset fields: 0, 0, 0, 1999.
                {"CalendarGetMinHistoryDate", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const auto now = gh ? gh->getGameDate() : std::nullopt;
            if (!now) {
                lua_pushnumber(L, 0);
                lua_pushnumber(L, 0);
                lua_pushnumber(L, 0);
                lua_pushnumber(L, 1999);
                return 4;
            }
            std::tm t{};
            t.tm_year = now->fullYear() - 1900;
            t.tm_mon = now->month - 1;
            t.tm_mday = now->day - 14;
            t.tm_isdst = -1;
            const std::time_t back = std::mktime(&t);
            const std::tm b = core::localTime(back);
            lua_pushnumber(L, b.tm_wday + 1);
            lua_pushnumber(L, b.tm_mon + 1);
            lua_pushnumber(L, b.tm_mday);
            lua_pushnumber(L, b.tm_year + 1900);
            return 4;
        }},
                // CalendarGetAbsMonth(month[, year]) (0x005b9ac0 ->
                // 0x005b8f70) → month, year, numDays, firstWeekday: the year
                // given, else the game year the first call saw (0x00acff90,
                // 2004 with none), held within five of the game year and to
                // 2004-2030; the month taken within its year, not carried.
                {"CalendarGetAbsMonth", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: CalendarGetAbsMonth(month[, year])");
            auto* gh = getGameHandler(L);
            const auto now = gh ? gh->getGameDate() : std::nullopt;
            const int gameYear = now ? now->yearSince2000 : -1;
            static int defaultYear = -1;
            if (defaultYear < 0) defaultYear = gameYear < 0 ? 4 : gameYear;
            const int month = static_cast<int>(lua_tonumber(L, 1));
            int year = lua_isnumber(L, 2) ? static_cast<int>(lua_tonumber(L, 2)) - 2000 : defaultYear;
            year = std::clamp(year, gameYear - 5, gameYear + 5);
            year = std::clamp(year, 4, 30);
            const int month0 = std::abs((month - 1) % 12);
            const auto info = wowee::game::calendarMonthAt(month0 + 1, year + 2000, 0);
            lua_pushnumber(L, month0 + 1);
            lua_pushnumber(L, year + 2000);
            lua_pushnumber(L, info.numDays);
            lua_pushnumber(L, info.firstWeekday);
            return 4;
        }},
                // CalendarGetMinDate() (0x005b81f0): 24 November 2004, as
                // weekday, month, day, year.
                {"CalendarGetMinDate", [](lua_State* L) -> int {
            lua_pushnumber(L, wowee::game::weekdayOf(11, 24, 2004));
            lua_pushnumber(L, 11);
            lua_pushnumber(L, 24);
            lua_pushnumber(L, 2004);
            return 4;
        }},
                {"CalendarGetMaxCreateDate", [](lua_State* L) -> int {
            return pushCalendarBoundDate(L, 12);
        }},
                // Counted from zero, like GetExpansionLevel beside it and like
                // the table it is used to index. This answered one higher, and
                // reputationframe.lua does
                //     MAX_PLAYER_LEVEL = MAX_PLAYER_LEVEL_TABLE[GetAccountExpansionLevel()]
                // against a table holding only 0, 1 and 2 - so on Wrath it read
                // nothing and MAX_PLAYER_LEVEL became nil, which
                // `newLevel < MAX_PLAYER_LEVEL` then raised on every level gained.
                // On the earlier two it simply came out an expansion too high,
                // and a level 60 was never treated as capped.
                // ... and it comes from the account, not from the client.  The
                // binding beside it answers the expansion this build speaks;
                // this one answers the byte the realm chose for *this* account,
                // which is the only thing that ever writes the client's +0x2f2d
                // (0x004ddc20 reads that and nothing else).  The two agree for
                // an upgraded account and part company for a trial one: the
                // realm sends 0 there, and MAX_PLAYER_LEVEL_TABLE[0] is 60, so
                // a trial character caps at 60 in the original and at 80 here.
                // Clamping is deliberately not done - a byte outside 0..2 makes
                // the table read nil in the original too, and that is what it
                // should do here.
                {"GetAccountExpansionLevel", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh && gh->accountState().present) {
                lua_pushnumber(L, gh->accountState().accountExpansion);
                return 1;
            }
            // No block in the response - the result was neither OK nor the
            // queue - so the realm never said anything about the account.  The
            // original would be reading a zero it never filled; there is no
            // session to notice that in, and the build's own expansion is the
            // least wrong answer to give a frame that is asking.
            lua_pushnumber(L, expansionLevelZeroBased(L));
            return 1;
        }},
    };
    for (const auto& [name, func] : api) {
        lua_pushcfunction(L, func);
        lua_setglobal(L, name);
    }
}

} // namespace wowee::addons
