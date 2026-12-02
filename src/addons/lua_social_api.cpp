// lua_social_api.cpp - Chat, guild, friends, ignore, gossip, party management, and emotes Lua API bindings.
// Extracted from lua_engine.cpp as part of §5.1 (Tame LuaEngine).
#include "addons/row_selection.hpp"
#include "addons/unit_or_name.hpp"
#include "game/mail_text.hpp"
#include "game/packed_time.hpp"
#include "game/gossip_icon.hpp"
#include "game/gossip_quest_status.hpp"
#include "game/quest_objectives.hpp"
#include "game/name_rules.hpp"
#include "game/spell_mods.hpp"
#include "pipeline/dbc_layout.hpp"
#include "pipeline/asset_manager.hpp"
#include "game/grey_triviality.hpp"
#include "game/interface_text.hpp"
#include "game/client_text_copy.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <vector>
#include "game/opcode_table.hpp"
#include "network/packet.hpp"
#include "addons/lua_api_helpers.hpp"
#include "addons/chat_color_table.hpp"
#include "addons/lua_taint.hpp"
#include "addons/lua_api_registrations.hpp"
#include "game/chat_handler.hpp"
#include "game/chat_outgoing.hpp"
#include "game/group_defines.hpp"
#include "game/inventory_handler.hpp"
#include "game/difficulty_change.hpp"
#include "game/reputation_standing.hpp"
#include "game/server_notices.hpp"
#include "rendering/animation_controller.hpp"

namespace wowee::addons {

/// The channel commands - ChannelInvite, Kick, Ban, Unban, Mute, Unmute,
/// Moderator, Unmoderator and SetChannelOwner - share one body in the client
/// (0x004fe330): two strings or "Usage: %s(\"channel\", \"name\")", a
/// player name of at most 48 characters or "Name too long", and then the
/// packet, sent whatever the name.
static int channelCommand(lua_State* L, game::Opcode opcode, const char* label) {
    if (!lua_isstring(L, 1) || !lua_isstring(L, 2))
        return luaL_error(L, "Usage: %s(\"channel\", \"name\")", label);
    const char* ch = lua_tostring(L, 1);
    const char* who = lua_tostring(L, 2);
    // The channel first (0x004fe160): a number is the joined channel with
    // that number, and one that names none does nothing - not even the
    // name's length is looked at then.
    auto* gh = getGameHandler(L);
    auto* chat = gh ? gh->getChatHandler() : nullptr;
    const std::string channel = chat ? chat->resolveChannelArg(ch) : std::string();
    if (channel.empty()) return 0;
    if (std::strlen(who) > 48) return luaL_error(L, "Name too long");
    gh->channelModeration(opcode, channel, who, /*allowEmptyTarget=*/true);
    return 0;
}

namespace { uint64_t resolveGroupMember(game::GameHandler* gh, const std::string& text, bool exact); }

/// Whom the silence verbs mean (0x00520190 with mask 0x10 and mode 5 party /
/// 6 raid): '' is the current target, as 0x0060abf0 answers an empty text
/// with its third argument set; a unit (token or '') counts only when it is
/// in the party (0x0052c680, the player included) or the raid roster
/// (0x00512a00) - 0x00518e40 / 0x005130d0 cases 5 and 6. Names go through
/// the group's list by prefix as before.
static uint64_t resolveSilenceMember(game::GameHandler* gh, const std::string& who) {
    if (!gh) return 0;
    const uint64_t guid = who.empty() ? gh->getTargetGuid() : resolveGroupMember(gh, who, false);
    if (guid == 0 || guid == gh->getPlayerGuid()) return guid;
    for (const auto& m : gh->getPartyData().members)
        if (m.guid == guid) return guid;
    return 0;
}

/// ChannelSilenceVoice / ChannelUnSilenceVoice (0x00501140 / 0x005012f0):
/// the channel first (0x004fe160 - none, or a number naming no joined
/// channel, does nothing at all); one called "Party", "Raid",
/// "Battleground" or the interface's PARTY, RAID or BATTLEFIELDS text (any
/// case, 0x0076e780) is the group's voice channel, and its member is
/// silenced through 0x00500d80 - SilenceMember's body (0x0052d9c0) without
/// its string test; any other channel goes through 0x004fe330.
static int channelSilenceVoice(lua_State* L, game::Opcode opcode, bool silence, const char* label) {
    auto* gh = getGameHandler(L);
    auto* chat = gh ? gh->getChatHandler() : nullptr;
    const char* ch = lua_tostring(L, 1);
    if (!chat || !ch) return 0;
    const std::string channel = chat->resolveChannelArg(ch);
    if (channel.empty()) return 0;
    const auto same = [&channel](const std::string& name) {
        return channel.size() == name.size() &&
               std::equal(channel.begin(), channel.end(), name.begin(), [](char a, char b) {
                   return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
               });
    };
    const auto globalText = [L](const char* key) {
        lua_getglobal(L, key);
        std::string text = lua_isstring(L, -1) ? lua_tostring(L, -1) : key;
        lua_pop(L, 1);
        return text;
    };
    if (same("Party") || same("Raid") || same("Battleground") || same(globalText("PARTY")) ||
        same(globalText("RAID")) || same(globalText("BATTLEFIELDS"))) {
        const std::string who = lua_tostring(L, 2) ? lua_tostring(L, 2) : "";
        gh->silenceGroupMember(who, resolveSilenceMember(gh, who), silence);
        return 0;
    }
    return channelCommand(L, opcode, label);
}

/// The one-string channel commands (0x004fe460): a string or
/// "Usage: %s(\"channel\")", then the opcode and the channel's name.
static int channelNameCommand(lua_State* L, game::Opcode opcode, const char* label) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: %s(\"channel\")", label);
    if (auto* gh = getGameHandler(L); gh && gh->getChatHandler())
        gh->getChatHandler()->sendChannelNameCommand(opcode, lua_tostring(L, 1));
    return 0;
}


// The game-error rows below are named bare, as they are inside game/.
namespace server_notice = game::server_notice;

/// A unit token as 0x0060c1c0 reads it: any case.
static std::string lowered(const char* unit) {
    std::string s(unit ? unit : "");
    toLowerInPlace(s);
    return s;
}

// The languages a character can speak: their racial one, plus the faction
// tongue every member of that faction is taught. Human and Orc are the two
// where those are the same, so they know exactly one.
//
// Returned as (name, id) pairs rather than read from Languages.dbc: the wire
// ids are fixed across every expansion this client speaks, and the dbc adds
// nothing but a localised name we do not have a table for.
struct LanguageEntry { const char* name; int id; };

// The right each guild control permission checkbox stands for, in the panel's
// order rather than the mask's.
//
// The two orders are not the same and must not be confused: the panel lists
// Promote and Demote fifth and sixth while their bits are 0x80 and 0x100, above
// Invite's 0x10 and Remove's 0x20 - so walking the mask in order would tick the
// wrong four boxes. The names come from GUILDCONTROL_OPTION1..17, which is what
// GuildControlPopupFrame_OnLoad labels each checkbox with; the bits from
// AzerothCore's GuildRankRights.
//
// Seventeen entries, of which the fourteenth has no checkbox - its option
// string exists but the frame was never given the button, and FrameXML's update
// loop skips the gap with a comment saying the flag is deprecated. The slot is
// filled anyway because everything after it is found by counting: drop it and
// the two guild bank rights land on the wrong boxes.
//
// One table for the getter and the setter both. They are inverses over the same
// order, so two copies of it is two chances to renumber only one.
static constexpr uint32_t kGuildRankFlagBits[] = {
    0x00000001u,  // 1  Guildchat Listen
    0x00000002u,  // 2  Guildchat Speak
    0x00000004u,  // 3  Officerchat Listen
    0x00000008u,  // 4  Officerchat Speak
    0x00000080u,  // 5  Promote
    0x00000100u,  // 6  Demote
    0x00000010u,  // 7  Invite Member
    0x00000020u,  // 8  Remove Member
    0x00001000u,  // 9  Set MOTD
    0x00002000u,  // 10 Edit Public Note
    0x00004000u,  // 11 View Officer Note
    0x00008000u,  // 12 Edit Officer Note
    0x00010000u,  // 13 Modify Guild Info
    0u,           // 14 deprecated, no checkbox
    0x00040000u,  // 15 Repair - GR_RIGHT_WITHDRAW_REPAIR
    0x00080000u,  // 16 Gold - GR_RIGHT_WITHDRAW_GOLD
    0x00100000u,  // 17 Create Guild Event
};
static constexpr size_t kGuildRankFlagCount = std::size(kGuildRankFlagBits);

/// How many ranks the guild has (DAT_00c22ab8, GuildControlGetNumRanks): the
/// roster's, else the query's names up to the last one that has one - the
/// query pads to ten with empty strings.
static int guildRankCount(game::GameHandler* gh) {
    if (!gh) return 0;
    if (const auto& ranks = gh->getGuildRoster().ranks; !ranks.empty()) return static_cast<int>(ranks.size());
    const auto& names = gh->getGuildRankNames();
    size_t named = 0;
    for (size_t i = 0; i < names.size(); ++i)
        if (!names[i].empty()) named = i + 1;
    return static_cast<int>(named);
}

static void collectKnownLanguages(uint8_t raceId, std::vector<LanguageEntry>& out) {
    const bool horde = (raceId == 2 || raceId == 5 || raceId == 6 ||
                        raceId == 8 || raceId == 10);
    // Racial language first - that is the order the dropdown shows them in.
    switch (raceId) {
        case 1:  out.push_back({"Common", 7});      break;
        case 2:  out.push_back({"Orcish", 1});      break;
        case 3:  out.push_back({"Dwarvish", 6});    break;
        case 4:  out.push_back({"Darnassian", 2});  break;
        case 5:  out.push_back({"Gutterspeak", 33}); break;
        case 6:  out.push_back({"Taurahe", 3});     break;
        case 7:  out.push_back({"Gnomish", 13});    break;
        case 8:  out.push_back({"Troll", 14});      break;
        case 10: out.push_back({"Thalassian", 10}); break;
        case 11: out.push_back({"Draenei", 35});    break;
        default: break;
    }
    const LanguageEntry faction = horde ? LanguageEntry{"Orcish", 1}
                                        : LanguageEntry{"Common", 7};
    // Skipped when it is the racial one, so Human does not list Common twice.
    if (out.empty() || out[0].id != faction.id) out.push_back(faction);
}

/// The first carried item of these entries - the backpack, then the worn bags
/// in order, as 0x006dd3a0 and 0x006dd680 walk them - by its guid, or zero.
static uint64_t carriedCharterGuid(game::GameHandler* gh, std::initializer_list<uint32_t> ids) {
    const auto& inv = gh->getInventory();
    auto wanted = [&](uint32_t id) { return std::find(ids.begin(), ids.end(), id) != ids.end(); };
    for (int i = 0; i < inv.getBackpackSize(); ++i) {
        if (wanted(inv.getBackpackSlot(i).item.itemId)) return gh->getBackpackItemGuid(i);
    }
    for (int b = 0; b < game::Inventory::NUM_BAG_SLOTS; ++b) {
        for (int sl = 0; sl < inv.getBagSize(b); ++sl) {
            if (wanted(inv.getBagSlot(b, sl).item.itemId)) return gh->getBagItemGuid(b, sl);
        }
    }
    return 0;
}

/// BuyGuildCharter's own refusals (0x0059a050): not for a player already in a
/// guild, nor one who cannot pay for the charter. True when it may be bought.
static bool guildCharterPurchaseAllowed(game::GameHandler* gh) {
    if (gh->isInGuild()) {
        gh->playGameErrorSound("ERR_ALREADY_IN_GUILD");
        gh->addSystemChatMessage(game::interfaceString("ERR_ALREADY_IN_GUILD", "You are already in a guild."));
        return false;
    }
    if (gh->getMoneyCopper() < gh->getPetitionCost()) {
        gh->playGameErrorSound("ERR_NOT_ENOUGH_MONEY");
        gh->addUIError(game::interfaceString("ERR_NOT_ENOUGH_MONEY", "You don't have enough money."));
        return false;
    }
    return true;
}

/// BuyPetition's (0x005a2350), in its order, for the charter a registrar
/// offers at `row`: a guild charter is not for a player in a guild; an arena
/// one not for a player already in a team of that size; below level 60, 70
/// or 80 exactly the next of 70 and 80 is named - said, and the charter
/// bought all the same; and none for a player who cannot pay. A row the
/// registrar did not offer is refused by the lookup itself, as the client's
/// index bound refuses it.
static bool petitionPurchaseAllowed(game::GameHandler* gh, int row) {
    uint32_t itemId = 0, displayId = 0, cost = 0;
    const bool offered = gh->getPetitionCharter(row, itemId, displayId, cost);
    const int teamSize = itemId == 23560 ? 2 : itemId == 23561 ? 3 : itemId == 23562 ? 5 : 0;
    if (offered && teamSize == 0 && gh->isInGuild()) {
        gh->playGameErrorSound("ERR_ALREADY_IN_GUILD");
        gh->addSystemChatMessage(game::interfaceString("ERR_ALREADY_IN_GUILD", "You are already in a guild."));
        return false;
    }
    if (offered && teamSize != 0) {
        for (const auto& team : gh->getArenaTeamStats()) {
            if (team.teamType == static_cast<uint32_t>(teamSize)) {
                gh->playGameErrorSound("ERR_ALREADY_IN_ARENA_TEAM");
                gh->addSystemChatMessage(game::interfaceString(
                    "ERR_ALREADY_IN_ARENA_TEAM", "You are already in an arena team of that size."));
                return false;
            }
        }
        const uint32_t level = gh->getPlayerLevel();
        if (level != 60 && level != 70 && level != 80) {
            const int needed = (level > 70 && level < 80) ? 80 : 70;
            gh->playGameErrorSound("ERR_ARENA_TEAM_LEVEL_TOO_LOW_I");
            gh->addSystemChatMessage(game::interfaceFormat(
                "ERR_ARENA_TEAM_LEVEL_TOO_LOW_I", "You must be level %d to form an arena team.",
                {std::to_string(needed)}));
        }
    }
    if (offered && gh->getMoneyCopper() < cost) {
        gh->playGameErrorSound("ERR_NOT_ENOUGH_MONEY");
        gh->addUIError(game::interfaceString("ERR_NOT_ENOUGH_MONEY", "You don't have enough money."));
        return false;
    }
    return offered;
}

/// Whether the player's guild rank holds one right. Shared by the nine Can*
/// queries, which differ only in which bit they ask about.
// The Can* guild right queries (CanGuildPromote 0x005cbcf0 and its
// neighbours up to 0x005cc200): 1 when the player's rank has the bit, else nil.
static int luaGuildRight(lua_State* L, uint32_t bit) {
    auto* gh = getGameHandler(L);
    if (gh && (gh->getPlayerGuildRankRights() & bit)) lua_pushnumber(L, 1.0);
    else lua_pushnil(L);
    return 1;
}

static int lua_GetNumLanguages(lua_State* L) {
    auto* gh = getGameHandler(L);
    std::vector<LanguageEntry> langs;
    if (gh) collectKnownLanguages(gh->getPlayerRace(), langs);
    if (langs.empty()) langs.push_back({"Common", 7});
    lua_pushnumber(L, static_cast<double>(langs.size()));
    return 1;
}

static int lua_GetLanguageByIndex(lua_State* L) {
    auto* gh = getGameHandler(L);
    std::vector<LanguageEntry> langs;
    if (gh) collectKnownLanguages(gh->getPlayerRace(), langs);
    if (langs.empty()) langs.push_back({"Common", 7});

    const int idx = static_cast<int>(luaL_optnumber(L, 1, 1));
    if (idx < 1 || idx > static_cast<int>(langs.size())) return 0;
    // Languages.dbc's name where the file is there - the interface hands it
    // back to SendChatMessage, which looks it up there.
    const std::string& dbcName =
        gh ? gh->getLanguageName(static_cast<uint32_t>(langs[static_cast<size_t>(idx) - 1].id))
           : std::string();
    lua_pushstring(L, !dbcName.empty() ? dbcName.c_str() : langs[static_cast<size_t>(idx) - 1].name);
    return 1;   // the name alone (0x00500810)
}

static int lua_SendChatMessage(lua_State* L) {
    // 0x0050d170 asks the taint check with kind 0xa, which no rule names:
    // chat is never refused for taint, and the hardware event is left alone.
    taint::allowed(L, 0xa);
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    // 0x0050d170 (T488): the text a string, else its usage line; a type only
    // when it is one (SAY otherwise), the target only when it is one.
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: SendChatMessage(text [,type] [,language] [,targetPlayer])");
    const char* msg = lua_tostring(L, 1);
    const char* chatType = lua_isstring(L, 2) ? lua_tostring(L, 2) : "SAY";
    const char* target = lua_isstring(L, 4) ? lua_tostring(L, 4) : "";

    std::string typeStr(chatType);
    for (char& c : typeStr) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));

    // Eight of the thirteen were mapped and the rest fell to the SAY this is
    // initialised with, which is the worst possible default: a message meant
    // for a channel or a raid warning went to everyone standing nearby, and
    // nothing about it looked like a failure.
    //
    // CHANNEL is the one that mattered most. Every numbered channel - General,
    // Trade, LookingForGroup - sends through here, so with FrameXML drawing
    // the chat every channel line was said out loud instead.
    game::ChatType ct = game::ChatType::SAY;
    bool known = true;
    if (typeStr == "SAY")            ct = game::ChatType::SAY;
    else if (typeStr == "YELL")      ct = game::ChatType::YELL;
    else if (typeStr == "PARTY")     ct = game::ChatType::PARTY;
    else if (typeStr == "GUILD")     ct = game::ChatType::GUILD;
    else if (typeStr == "OFFICER")   ct = game::ChatType::OFFICER;
    else if (typeStr == "RAID")      ct = game::ChatType::RAID;
    else if (typeStr == "WHISPER")   ct = game::ChatType::WHISPER;
    else if (typeStr == "BATTLEGROUND") ct = game::ChatType::BATTLEGROUND;
    else if (typeStr == "CHANNEL")   ct = game::ChatType::CHANNEL;
    else if (typeStr == "RAID_WARNING") ct = game::ChatType::RAID_WARNING;
    // The custom emote, /e and /me. A different thing from DoEmote: this one
    // carries the player's own words rather than an EmotesText row.
    else if (typeStr == "EMOTE")     ct = game::ChatType::EMOTE;
    // The messages sent to whoever whispers while away. Their own chat types
    // on the wire, and said aloud if they are not.
    else if (typeStr == "AFK")       ct = game::ChatType::AFK;
    else if (typeStr == "DND")       ct = game::ChatType::DND;
    else known = false;
    if (!known) return luaL_error(L, "SendChatMessage(): Unknown chat type");
    // An empty text sends nothing - the away and busy replies aside, where
    // it means the default or clearing them.
    if (!*msg && ct != game::ChatType::AFK && ct != game::ChatType::DND) return 0;

    // 0x007e0ec0: the text must decode as UTF-8, before anything else is read.
    if (!game::chat_outgoing::wellFormedUtf8(msg))
        return luaL_error(L, "SendChatMessage(): Chat message must be UTF-8 text");

    // The third argument names the language (0x0050d170, before the target is
    // read): a name Languages.dbc does not carry is a Lua error, and one the
    // player does not speak (0x006e0640) is refused with
    // ERR_CANT_SPEAK_LANGAGE (error 0x224, a system line without a sound).
    uint32_t languageId = 0;
    if (lua_type(L, 3) == LUA_TSTRING || lua_type(L, 3) == LUA_TNUMBER) {
        const std::string name = lua_tostring(L, 3);
        std::vector<LanguageEntry> langs;
        collectKnownLanguages(gh->getPlayerRace(), langs);
        languageId = gh->languageIdByName(name);
        // Without the file, the names GetLanguageByIndex gave.
        auto sameName = [](const char* a, const std::string& b) {
            const size_t n = std::strlen(a);
            if (n != b.size()) return false;
            for (size_t i = 0; i < n; ++i) {
                if (std::tolower(static_cast<unsigned char>(a[i])) !=
                    std::tolower(static_cast<unsigned char>(b[i]))) return false;
            }
            return true;
        };
        for (const auto& e : langs) {
            if (languageId == 0 && sameName(e.name, name)) languageId = static_cast<uint32_t>(e.id);
        }
        if (languageId == 0) return luaL_error(L, "SendChatMessage(): Unknown language");
        const bool speaks = std::any_of(langs.begin(), langs.end(), [&](const LanguageEntry& e) {
            return static_cast<uint32_t>(e.id) == languageId;
        });
        if (!speaks) {
            gh->addSystemChatMessage(game::interfaceString("ERR_CANT_SPEAK_LANGAGE",
                                                           "You can't speak that language."));
            return 0;
        }
    }

    std::string targetStr(target && *target ? target : "");
    // The group's types are asked of the group first (0x0050d170): the party
    // needs someone in party slot 1 (0x004fb0b0) or, in a raid, a battleground
    // or arena map (0x00572f50, Map.dbc InstanceType 3 or 4); a raid warning
    // the raid's leader or an assistant (0x00572740) - outside a raid it goes
    // to the party, which needs its slot 1; the raid and the battleground a
    // raid. Each refusal is a system line (ERR_NOT_IN_GROUP 0x50,
    // ERR_NOT_LEADER 0x54, ERR_NOT_IN_RAID 0x1bd, ERR_NOT_IN_BATTLEGROUND
    // 0x227, table 0x00ac8af0 route 0). The leader's party, raid and
    // battleground lines go out as the leader's types (0x33, 0x27, 0x2d).
    const auto& group = gh->getPartyData();
    const uint64_t me = gh->getPlayerGuid();
    const bool inRaid = gh->raidRosterSize() != 0;
    const bool partySlot = game::partySlotGuid(group, me, 1) != 0;
    const bool leader = group.leaderGuid != 0 && group.leaderGuid == me;
    auto refuse = [&](const char* key, const char* enUS) {
        gh->addSystemChatMessage(game::interfaceString(key, enUS));
        return 0;
    };
    if (ct == game::ChatType::WHISPER) {
        if (targetStr.empty())
            return luaL_error(L, "SendChatMessage(): Whisper message missing target player!");
    } else if (ct == game::ChatType::PARTY) {
        const int instanceType = gh->currentMapInstanceType();
        if (!partySlot && (!inRaid || (instanceType != 3 && instanceType != 4)))
            return refuse("ERR_NOT_IN_GROUP", "You aren't in a party.");
        if (leader) ct = game::ChatType::PARTY_LEADER;
    } else if (ct == game::ChatType::RAID_WARNING) {
        if (!inRaid) {
            if (!partySlot) return refuse("ERR_NOT_IN_GROUP", "You aren't in a party.");
        } else if (!game::leadsOrAssists(group, me)) {
            return refuse("ERR_NOT_LEADER", "You are not the party leader.");
        }
    } else if (ct == game::ChatType::RAID || ct == game::ChatType::BATTLEGROUND) {
        if (!inRaid) {
            return ct == game::ChatType::RAID
                       ? refuse("ERR_NOT_IN_RAID", "You are not in a raid group.")
                       : refuse("ERR_NOT_IN_BATTLEGROUND", "You aren't in a battleground.");
        }
        if (leader) ct = ct == game::ChatType::RAID ? game::ChatType::RAID_LEADER
                                                    : game::ChatType::BATTLEGROUND_LEADER;
    } else if (ct == game::ChatType::CHANNEL) {
        // A channel is named on the wire and numbered in the interface.
        // ChatEdit_ParseText stores what GetChannelName answered - an index
        // into the joined list - as the edit box's channelTarget and hands
        // that back here, so the number is turned into the name before it is
        // sent. The number is the channel's slot (0x004fe160), not a place in
        // a list: channel 3 stays 3 when channel 2 is left.
        //
        // 0x0050d170 (T488): the target is a number by atoi (0x0076f0d0) - a
        // name is 0 and sends nothing, "3x" is channel 3 - and none is an
        // error.
        if (targetStr.empty()) return luaL_error(L, "SendChatMessage(): Channel send missing channel number");
        const int index = std::atoi(targetStr.c_str());
        targetStr = index >= 1 ? gh->getChannelByIndex(index) : std::string();
        if (targetStr.empty()) {
            LOG_WARNING("SendChatMessage: no joined channel has number ", index, ", not sending");
            return 0;
        }
    } else if (ct == game::ChatType::AFK) {
        // The away reply is set or cleared and nothing more (0x006dc640 /
        // 0x006d52d0): it returns before the dead test and the line's checks.
        gh->sendChatMessage(ct, msg, targetStr, languageId);
        return 0;
    }
    // Away, any other line takes the player out of it first where
    // autoClearAFK says so (0x006d52d0(0): CLEARED_AFK and the empty AFK
    // line) - before the dead test, so a refused line clears it too.
    if (gh->isAfk() && addons::storedCVarValue("autoClearAFK", "1") != "0") gh->toggleAfk("");
    // The dead may still whisper and talk to their party, raid, guild,
    // officers, channels and battleground, and set a DND reply; anything
    // said aloud (say, yell, emote) is refused with ERR_CHAT_WHILE_DEAD
    // (0x0050d170, error 0xfe, the red line).
    if (gh->isPlayerDead() || gh->isPlayerGhost()) {
        const bool allowed = ct != game::ChatType::SAY && ct != game::ChatType::YELL &&
                             ct != game::ChatType::EMOTE;
        if (!allowed) {
            gh->addUIError(game::interfaceString("ERR_CHAT_WHILE_DEAD", "You can't chat when you're dead!"));
            return 0;
        }
    }
    // Tutorial 0x16 marked seen (0x00530450, its CMSG_TUTORIAL_FLAG the first
    // time) right after the dead test (0x0050d170).
    gh->flagTutorial(0x16);
    // Then the line as it goes out: tokens named and slurred (0x00577d00,
    // 0x00577f60), cut at its first line break (0x007e1640), and its escapes
    // walked - "||" and "|c...|r" pass, a "|c" without "|r" cuts the line,
    // anything else is a Lua error.
    std::string line = msg;
    if (auto* ch = gh->getChatHandler()) line = ch->preparedLine(line);
    game::chat_outgoing::cutAtLineBreak(line);
    if (!game::chat_outgoing::escapesAllowed(line))
        return luaL_error(L, "SendChatMessage(): Invalid escape code in chat message");
    gh->sendChatMessage(ct, line, targetStr, languageId, true);
    return 0;
}

// JoinChannelByName(name, password, frameId, private) → zoneChannel, shortcut
// (0x0050d900, which JoinPermanentChannel and JoinTemporaryChannel share -
// 0x0050dac0 and 0x0050daa0 are 20-byte wrappers that hand the shared half the
// permanent flag, which is a row of the client's own chat cache and never
// reaches the wire). The fourth value the panel passes is read after all:
// 0x00815500(L,4,0) is the boolean reader with a zero default, and what it
// answers goes out as the second of the two bytes over the channel name.
// A shortcut joins its zone channel by id with the place in the name; anything
// else is a channel of the player's own. The answer is the row's id - zero
// for one of the player's own - and the shortcut for a zone channel; nothing
// when nothing was joined, which /join reports as an invalid name.
//
// The third argument is a chat frame id, and it is the one argument of the
// three this client has no use for. The join gates on it - 0x00507a80's
// `param_3 < 10` is the ten chat frames, and a nil third argument reaches that
// test as 0xffffffff and fails it, which is what channelframe.lua:107 is
// asking for when it joins a global channel with no frame named - and then
// appends the channel's name and number to *that frame's own* arrays: the
// instructions after the gate pick the frame out of an array of 0x100-byte
// windows at 0x00bcf0b0 (`shl $0x8` on the index, then the frame in %ecx), call
// 0x00501a70 - ChatFrame.cpp's channel list, which declines a name the frame
// already carries - and set the dirty flag at 0x00bcefe0. There is no frame-side list here to append to: the
// routing is the interface's own. A window shows a channel line only when that
// window's `channelList` names it (chatframe.lua:2707), and FrameXML writes
// that list itself - straight after a join (channelframe.lua:136,
// chatframe.lua:1548) and from the chat config and the floating-frame menu
// through ChatFrame_AddChannel (chatframe.lua:2361, which this interface
// defines in Lua rather than leaving to the bootstrap stand-in). So the
// reference does the attach twice, in C and in Lua, and this client does it
// once; a second copy here would have no reader.
static int lua_JoinChannelByName(lua_State* L) {
    auto* gh = getGameHandler(L);
    auto* ch = gh ? gh->getChatHandler() : nullptr;
    const char* name = luaL_optstring(L, 1, "");
    const char* pass = luaL_optstring(L, 2, "");
    if (!ch) return 0;
    // The name and password checks are the handler's (0x0050d900): one word,
    // neither half 128 bytes long - a long password is refused as a long name
    // is, rather than going out - and no profanity in the name.
    //
    // The fourth argument goes on the wire rather than being dropped: the byte
    // over the name that says whether this was a join somebody asked for, which
    // every call site in the installed tree spells as 1 and a nil as 0.
    const bool byPlayer = lua_toboolean(L, 4) != 0;
    const auto join = ch->joinChannelByName(name ? name : "", pass ? pass : "", byPlayer);
    if (!join) return 0;
    lua_pushnumber(L, join->zoneChannelId);
    if (join->shortcut.empty()) lua_pushnil(L);
    else lua_pushstring(L, join->shortcut.c_str());
    return 2;
}

/// SendAddonMessage("prefix", "message" [, "type"] [, "target"]) (0x00500560).
///
/// "prefix<TAB>message", at most 2999 characters, on CMSG_MESSAGECHAT in the
/// addon language. The type is PARTY unless one is given, and one of PARTY,
/// RAID, GUILD, BATTLEGROUND or WHISPER - any other, OFFICER included, is
/// "Unknown addon chat type". RAID outside a raid goes to the party, and the
/// party outside one goes nowhere: nothing is sent. A whisper needs its
/// target. Only a prefix and a message both empty is the usage error.
static int lua_SendAddonMessage(lua_State* L) {
    const char* prefix = lua_isstring(L, 1) ? lua_tostring(L, 1) : "";
    const char* text = lua_isstring(L, 2) ? lua_tostring(L, 2) : "";
    if (!*prefix && !*text)
        return luaL_error(L, "Usage: SendAddonMessage(\"prefix\", \"message\" [,\"type\"] [,\"target\"])");
    std::string encoded = std::string(prefix) + "\t" + text;
    if (encoded.size() > 2999) encoded.resize(2999);

    game::ChatType ct = game::ChatType::PARTY;
    if (lua_isstring(L, 3)) {
        std::string typeStr = lua_tostring(L, 3);
        for (char& c : typeStr) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (typeStr == "PARTY")             ct = game::ChatType::PARTY;
        else if (typeStr == "RAID")         ct = game::ChatType::RAID;
        else if (typeStr == "GUILD")        ct = game::ChatType::GUILD;
        else if (typeStr == "BATTLEGROUND") ct = game::ChatType::BATTLEGROUND;
        else if (typeStr == "WHISPER")      ct = game::ChatType::WHISPER;
        else return luaL_error(L, "Unknown addon chat type");
    }
    auto* gh = getGameHandler(L);
    const bool inGroup = gh && gh->isInGroup();
    if (ct == game::ChatType::RAID && !(inGroup && game::groupIsRaid(gh->getPartyData().groupType)))
        ct = game::ChatType::PARTY;
    if (ct == game::ChatType::PARTY && !inGroup) return 0;
    const char* target = lua_isstring(L, 4) ? lua_tostring(L, 4) : "";
    if (ct == game::ChatType::WHISPER && !*target)
        return luaL_error(L, "SendAddonMessage(): Whisper message missing target player!");
    if (gh) gh->sendAddonMessage(ct, encoded, ct == game::ChatType::WHISPER ? target : "");
    return 0;
}

static int lua_GetNumFriends(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { lua_pushnumber(L, 0); lua_pushnumber(L, 0); return 2; }
    // Two values. FrameXML reads the second and adds it to another count on
    // the same line - local _, numWoWOnline = GetNumFriends() - so returning
    // only the total leaves that arithmetic against nil.
    int count = 0, online = 0;
    for (const auto& c : gh->getContacts()) {
        if (!c.isFriend()) continue;
        ++count;
        if (c.status != 0) ++online;   // 0 is offline; 1/2/3 are on, AFK, DND
    }
    lua_pushnumber(L, count);
    lua_pushnumber(L, online);
    return 2;
}

// GetFriendInfo(index or name) → name, level, class, area, connected, status, note, RAF
//
// A name as well as a row, because both are passed. The friends list asks by
// row; the right-click menu's Set Note stores the name in FriendsFrame.NotesID
// and the note dialog reads it back through here - and an index-only reading
// through luaL_checknumber raises on a name rather than answering it, which
// took the dialog down as it opened.
static int lua_GetFriendInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    const bool byName = lua_isstring(L, 1) && !lua_isnumber(L, 1);
    std::string wanted = byName ? lua_tostring(L, 1) : std::string();
    toLowerInPlace(wanted);
    // 0x006b4130: the index rounded as the FPU rounds (fistp, to nearest),
    // a name compared without case (0x006b3570 -> 0x0076ea40).
    const int index = byName ? 0 : static_cast<int>(std::lrint(luaL_optnumber(L, 1, 0)));
    if (!gh || (!byName && index < 1)) {
        return luaReturnNil(L);
    }
    const auto sameName = [&wanted](std::string name) {
        toLowerInPlace(name);
        return name == wanted;
    };
    int found = 0;
    for (const auto& c : gh->getContacts()) {
        if (!c.isFriend()) continue;
        if (byName ? sameName(c.name) : (++found == index)) {
            lua_pushstring(L, c.name.c_str());      // 1: name
            lua_pushnumber(L, c.level);              // 2: level

            lua_pushstring(L, c.classId < 12 ? localizedClassName(gh, c.classId, 2).c_str() : "Unknown"); // 3: class
            std::string area;
            if (c.areaId != 0) area = gh->getWhoAreaName(c.areaId);
            lua_pushstring(L, area.c_str());         // 4: area
            luaPushOneOrNil(L, c.isOnline());        // 5: connected, 1 or nil (0x006b4130)
            // The bits, not the number: an away friend is online|away, which
            // is 3, and comparing that for equality named them busy instead.
            // friendsframe tests these against CHAT_FLAG_AFK and CHAT_FLAG_DND,
            // which are these strings.
            constexpr uint8_t kAway = 0x02, kBusy = 0x04;
            lua_pushstring(L, (c.status & kAway) ? "<AFK>"
                            : ((c.status & kBusy) ? "<DND>" : ""));  // 6: status
            // 7: note, nil when there is none; 8: recruited through
            // Recruit-a-Friend, the status bit 0x08 - both as 0x006b4130.
            if (c.note.empty()) lua_pushnil(L);
            else lua_pushstring(L, c.note.c_str());
            constexpr uint8_t kReferAFriend = 0x08;
            luaPushOneOrNil(L, (c.status & kReferAFriend) != 0);
            return 8;
        }
    }
    lua_pushnil(L);
    return 1;
}

// --- Guild API ---

/// The guild roster as the panel is currently asking to see it: offline members
/// dropped if the tick is clear, and ordered by whichever column was last
/// clicked. Everything that takes a roster row index reads it from here.
///
/// The roster arrives in the server's order and used to be handed over in it,
/// with SortGuildRoster and SetGuildRosterShowOffline both doing nothing. That
/// is the whole of the guild panel's sorting and filtering - FrameXML keeps no
/// order of its own, it re-reads the API and redraws - so every column header
/// was a button that played a click and changed nothing, and the "show offline"
/// tick could be cleared with the offline members still listed beneath it.
///
/// Pointers into the roster, which is owned by the handler and outlives the
/// call; the view is rebuilt per call rather than cached, because the roster is
/// replaced wholesale whenever SMSG_GUILD_ROSTER arrives and a cache would go
/// stale exactly when the panel redraws.
namespace {
/// The name the guild commands take (GuildInvite, GuildUninvite, GuildPromote,
/// GuildDemote, GuildSetLeader - 0x00522a20 to 0x00522d60): none is
/// ERR_COMMAND_NEEDS_TARGET rather than a raise - row 0x145, line type 0, a
/// system chat line (0x005216f0 -> 0x00509dd0, T505) - and past 48
/// characters is the "Name too long" raise. Null when nothing is to be sent.
const char* guildCommandName(lua_State* L, game::GameHandler* gh) {
    const char* name = lua_isstring(L, 1) ? lua_tostring(L, 1) : nullptr;
    if (!name) {
        if (gh) gh->addSystemChatMessage(game::interfaceString("ERR_COMMAND_NEEDS_TARGET",
                                                               "That command requires a target."));
        return nullptr;
    }
    if (std::strlen(name) > 0x30) luaL_error(L, "Name too long");
    return name;
}

/// The direction argument these targeting commands take: Bindings.xml gives
/// each of them two keys, one plain and one with a 1 for backwards.
inline bool wantsReverseArg(lua_State* L) {
    return lua_toboolean(L, 1) != 0 || (lua_isnumber(L, 1) && lua_tonumber(L, 1) != 0);
}
}  // namespace

namespace {

/// Turn every addon this client knows about on or off.
///
/// The list is the registry table GetAddOnInfo reads, so the two cannot come to
/// disagree about which addons exist.
int setAllAddOnsEnabled(lua_State* L, bool enabled) {
    auto* svc = getLuaServices(L);
    if (!svc || !svc->setAddOnEnabled) return 0;
    lua_getfield(L, LUA_REGISTRYINDEX, "wowee_addon_info");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return 0; }
    const int count = listedAddonCount(L);
    for (int i = 1; i <= count; ++i) {
        lua_rawgeti(L, -1, i);
        if (lua_istable(L, -1)) {
            lua_getfield(L, -1, "name");
            const char* name = lua_tostring(L, -1);
            if (name && *name) svc->setAddOnEnabled(name, enabled);
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return 0;
}


/// Whether an npc a dialog is waiting on is still close enough to talk to.
///
/// Five yards is AzerothCore's INTERACTION_DISTANCE, which is the figure the
/// server itself refuses a request beyond - so a dialog that stays open past
/// it is offering a button that cannot work.
///
/// An npc with no entity here answers *yes*, and the distinction matters: not
/// knowing where someone is is not the same as knowing they are far away. Both
/// callers close a dialog on a no, and the note this replaces warned about
/// exactly that - a client that cannot measure the distance and answers no
/// shuts the dialog the instant it opens. Closing on ignorance would bring
/// that back for any npc briefly missing from the entity list.
/// Whether the player is close enough to the npc a dialog names
/// (0x006d1fc0, 0x006d2070, 0x006d2290, 0x006db010): within the npc's combat reach
/// (UNIT_FIELD_COMBATREACH) plus four yards, measured in three dimensions.
/// An npc that is not known here - none named, or out of sight - is not in
/// range: the client's lookup finds nothing and answers no.
bool npcWithinInteractRange(game::GameHandler* gh, uint64_t npcGuid) {
    if (!gh || npcGuid == 0) return false;
    auto npc = gh->getEntityManager().getEntity(npcGuid);
    auto player = gh->getEntityManager().getEntity(gh->getPlayerGuid());
    if (!npc || !player) return false;
    const float dx = player->getX() - npc->getX();
    const float dy = player->getY() - npc->getY();
    const float dz = player->getZ() - npc->getZ();
    float reach = 0.0f;
    if (auto unit = std::dynamic_pointer_cast<game::Unit>(npc)) reach = unit->getCombatReach();
    const float range = reach + 4.0f;
    return dx * dx + dy * dy + dz * dz <= range * range;
}

/// Whose group roster entry the text names, which is how `0x00520190` answers
/// the group verbs: the unit tokens first, and then the text matched case-blind
/// against the group's own list - the party's members besides the player when it
/// is a party, the whole raid roster when it is a raid (`0x0052bc50` gives the
/// four, `DAT_00beb568` the roster). `exact` is the verb's exactMatch argument:
/// with it the whole name has to match, without it the client compares
/// `strlen(text)` characters and so "/maintank Bo" is Bob.
///
/// The group's list and not the units nearby is what it searches, and that cuts
/// both ways: a member logged out, or a town away, is still nameable, and a
/// stranger standing right here is not nameable at all - which is the complaint
/// the verb makes rather than a request sent for the wrong person.
///
/// What is not modelled is the tie-break: the reference keeps the *nearest* of
/// the members a prefix could mean (`0x0051ffe0` compares each candidate's
/// distance and replaces only a worse one), where this takes the first member in
/// roster order - which differs only for a prefix two members share.
uint64_t resolveGroupMember(game::GameHandler* gh, const std::string& text, bool exact) {
    if (!gh || text.empty()) return 0;
    std::string lower = text;
    toLowerInPlace(lower);
    if (const uint64_t byToken = resolveUnitGuid(gh, lower)) return byToken;
    const auto& pd = gh->getPartyData();
    const bool raid = game::groupIsRaid(pd.groupType);
    // A text with a '-' in it names the realm as well, and the reference
    // switches what it compares: 0x0076e6e0(text,'-') picks the "%s-%s"
    // spelling of each candidate over the bare name, so "/mt Bob-Icecrown"
    // reaches the Bob from another server. The realm appended here is the one
    // the name query answered, so a member whose query has not come back -
    // usually an offline one - cannot be named that way, and the bare-name
    // comparison below still runs for everyone.
    const bool namesARealm = lower.find('-') != std::string::npos;
    for (const auto& m : pd.members) {
        if (m.guid == 0 || m.name.empty()) continue;
        if (!raid && m.guid == gh->getPlayerGuid()) continue;  // see above: the party list
        std::string name = m.name;
        toLowerInPlace(name);
        if (namesARealm) {
            std::string realm = gh->getCachedPlayerRealm(m.guid);
            if (!realm.empty()) {
                toLowerInPlace(realm);
                name += "-" + realm;
            }
        }
        if (exact ? name == lower : name.compare(0, lower.size(), lower) == 0) return m.guid;
    }
    return 0;
}

/// Whether the player is the one who may change the group's loot rules: the
/// leader, and nothing else (0x0052dc20 and 0x0052de60 compare only the leader,
/// and let the realm refuse anybody else). The assignment pair is looser - see
/// maySetPartyAssignment.
bool isGroupLeader(game::GameHandler* gh) {
    return gh && gh->getPartyData().leaderGuid != 0 &&
           gh->getPartyData().leaderGuid == gh->getPlayerGuid();
}

/// Whether the player may set the group's assignments: the leader, or a raid
/// officer (0x0052e1b0 asks 0x00572740, which reads each raid member's rank and
/// accepts one of rank 1 or above - an assistant - and only insists on the
/// leader for rank 0). WoWee keeps that rank as the roster flag's assistant bit,
/// which is what UnitIsRaidOfficer reads too. A party has no raid roster to be
/// an officer of, so there it is the leader alone.
bool maySetPartyAssignment(game::GameHandler* gh) {
    return gh && game::leadsOrAssists(gh->getPartyData(), gh->getPlayerGuid());
}

/// Whether the group has any members at all, which is what the three verbs
/// check before anything else (`DAT_00bd1948/194c` - the party's first slot -
/// and the raid roster count, all empty). WoWee has one member list for both,
/// and a group the realm says is empty reports no members in it.
bool inAGroup(game::GameHandler* gh) {
    if (!gh) return false;
    const auto& pd = gh->getPartyData();
    return !pd.members.empty() || !pd.isEmpty();
}

/// Which arena team a one-based index names, or zero for none.
///
/// The interface counts teams 1, 2, 3 for the three bracket sizes and passes
/// that position; the wire wants the team's own id, which is what every arena
/// command is addressed by. The same mapping the roster request uses.
bool& guildShowOffline() { static bool show = true; return show; }

/// The guild roster's sort keys (0x00c22a70): eight pairs of key and
/// direction, set up by 0x005cd0b0's tail as rank, level, name, zone, class,
/// group, online, note - all forward. SortGuildRoster (0x005ca8b0) turns the
/// first round when it is asked again, or moves the asked one to the front
/// with the direction it had.
enum class GuildKey { Rank, Level, Name, Zone, Class, Group, Online, Note };
struct GuildSortKey { GuildKey key; bool reverse; };
std::array<GuildSortKey, 8>& guildSortKeys() {
    static std::array<GuildSortKey, 8> keys = {{{GuildKey::Rank, false},   {GuildKey::Level, false},
                                                {GuildKey::Name, false},   {GuildKey::Zone, false},
                                                {GuildKey::Class, false},  {GuildKey::Group, false},
                                                {GuildKey::Online, false}, {GuildKey::Note, false}}};
    return keys;
}

int whoTextOrder(const std::string& a, const std::string& b);

std::vector<const game::GuildRosterMember*> guildRosterView(game::GameHandler* gh) {
    std::vector<const game::GuildRosterMember*> view;
    if (!gh) return view;
    const auto& roster = gh->getGuildRoster();
    view.reserve(roster.members.size());
    for (const auto& m : roster.members) {
        if (!guildShowOffline() && !m.online) continue;
        view.push_back(&m);
    }
    // 0x005ca490, key by key until one tells the two apart: rank by its
    // number, the higher first; level, the lower first; the name by code
    // point; zone and class by their names (0x0076ec80), passed over where
    // either has none; group never tells; online before offline, two offline
    // by time away - the shorter first; the note.
    using Member = game::GuildRosterMember;
    const auto order = [&](GuildKey key, const Member* a, const Member* b) -> int {
        switch (key) {
        case GuildKey::Rank:
            return a->rankIndex == b->rankIndex ? 0 : b->rankIndex < a->rankIndex ? -1 : 1;
        case GuildKey::Level:
            return a->level == b->level ? 0 : a->level >= b->level ? 1 : -1;
        case GuildKey::Name:
            return a->name.compare(b->name) < 0 ? -1 : a->name.compare(b->name) > 0 ? 1 : 0;
        case GuildKey::Zone: {
            const std::string za = gh->getWhoAreaName(a->zoneId);
            const std::string zb = gh->getWhoAreaName(b->zoneId);
            return za.empty() || zb.empty() ? 0 : whoTextOrder(za, zb);
        }
        case GuildKey::Class: {
            if (a->classId >= 12 || b->classId >= 12) return 0;
            const std::string ca = localizedClassName(gh, a->classId, 2);
            const std::string cb = localizedClassName(gh, b->classId, 2);
            return ca.empty() || cb.empty() ? 0 : whoTextOrder(ca, cb);
        }
        case GuildKey::Group:
            return 0;
        case GuildKey::Online:
            if (a->online && b->online) return 0;
            if (a->online != b->online) return a->online ? -1 : 1;
            // A tie is left to the next key here: 12340's "after" both ways
            // would break the strict order a sort needs.
            if (a->lastOnline == b->lastOnline) return 0;
            return b->lastOnline < a->lastOnline ? 1 : -1;
        case GuildKey::Note:
            return whoTextOrder(a->publicNote, b->publicNote);
        }
        return 0;
    };
    const auto keys = guildSortKeys();
    std::stable_sort(view.begin(), view.end(), [&](const Member* a, const Member* b) {
        for (const GuildSortKey& k : keys) {
            const int o = order(k.key, a, b);
            if (o != 0) return k.reverse ? o > 0 : o < 0;
        }
        return false;
    });
    return view;
}

/// The who results in the order the panel last asked for. Same story as the
/// guild roster: the list arrives in the server's order, every column header
/// calls SortWho with its field and nothing else, and FrameXML keeps no order
/// of its own - so the headers and the sort dropdown were both inert.
///
/// The client keeps all seven keys in a stack, each with its own direction
/// (0x00c79f9c, set up by 0x006b8990: zone, level, class, group, name, race,
/// guild, all ascending), and sorts by the first key that tells two rows
/// apart (0x006b4c80). SortWho (0x006b4eb0) turns the first key round when it
/// is asked again, or moves the asked key to the front with the direction it
/// had. So the list starts in zone order, not the server's.
enum class WhoKey { Zone, Level, Class, Group, Name, Race, Guild };
struct WhoSortKey { WhoKey key; bool reverse; };
std::array<WhoSortKey, 7>& whoSortKeys() {
    static std::array<WhoSortKey, 7> keys = {{{WhoKey::Zone, false},  {WhoKey::Level, false},
                                              {WhoKey::Class, false}, {WhoKey::Group, false},
                                              {WhoKey::Name, false},  {WhoKey::Race, false},
                                              {WhoKey::Guild, false}}};
    return keys;
}

/// 0x0076ec80's order for the names of zones, classes, races and guilds:
/// without case first, then by case.
int whoTextOrder(const std::string& a, const std::string& b) {
    const size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
        const int ca = std::tolower(static_cast<unsigned char>(a[i]));
        const int cb = std::tolower(static_cast<unsigned char>(b[i]));
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
    return a.compare(b) < 0 ? -1 : a.compare(b) > 0 ? 1 : 0;
}

std::vector<const game::WhoEntry*> whoResultsView(game::GameHandler* gh) {
    std::vector<const game::WhoEntry*> view;
    if (!gh) return view;
    for (const auto& w : gh->getWhoResults()) view.push_back(&w);
    // One key's answer: below 0 for a first, 0 when it cannot tell them
    // apart (a zone, class or race either row lacks is passed over; SMSG_WHO
    // carries no group, so that key never tells).
    const auto order = [&](WhoKey key, const game::WhoEntry* a, const game::WhoEntry* b) -> int {
        switch (key) {
        case WhoKey::Zone: {
            const std::string za = gh->getWhoAreaName(a->zoneId);
            const std::string zb = gh->getWhoAreaName(b->zoneId);
            return za.empty() || zb.empty() ? 0 : whoTextOrder(za, zb);
        }
        case WhoKey::Level:
            return a->level == b->level ? 0 : a->level < b->level ? -1 : 1;
        case WhoKey::Class: {
            if (a->classId >= 12 || b->classId >= 12) return 0;
            return whoTextOrder(localizedClassName(gh, a->classId, 2), localizedClassName(gh, b->classId, 2));
        }
        case WhoKey::Race: {
            const std::string ra = localizedRaceName(gh, a->raceId, 2);
            const std::string rb = localizedRaceName(gh, b->raceId, 2);
            return ra.empty() || rb.empty() ? 0 : whoTextOrder(ra, rb);
        }
        case WhoKey::Name:   // 0x0076ea40: by code point, with case
            return a->name.compare(b->name) < 0 ? -1 : a->name.compare(b->name) > 0 ? 1 : 0;
        case WhoKey::Guild:
            return whoTextOrder(a->guildName, b->guildName);
        case WhoKey::Group:
            return 0;
        }
        return 0;
    };
    const auto keys = whoSortKeys();
    std::stable_sort(view.begin(), view.end(), [&](const game::WhoEntry* a, const game::WhoEntry* b) {
        for (const WhoSortKey& k : keys) {
            const int o = order(k.key, a, b);
            if (o != 0) return k.reverse ? o > 0 : o < 0;
        }
        return false;
    });
    return view;
}

}  // namespace

void guildShowOfflineCVarSet(lua_State* L, bool show) {
    // 0x00512730 -> 0x005ca870: a change only - the roster sorted again and
    // GUILD_ROSTER_UPDATE, when it holds anyone; the panel redraws from that.
    if (show == guildShowOffline()) return;
    guildShowOffline() = show;
    if (auto* gh = getGameHandler(L); gh && !gh->getGuildRoster().members.empty())
        gh->fireAddonEvent("GUILD_ROSTER_UPDATE", {});
}

// Declared in lua_api_helpers.hpp: the system API asks the same question and
// had its own copy under another name.
//
// The index is the player's arena team slot (PLAYER_FIELD_ARENA_TEAM_INFO,
// seven fields each, the team id first), as every client function that takes
// a team index reads it (0x005a3860 and its neighbours).
uint32_t arenaTeamIdAtIndex(game::GameHandler* gh, int index) {
    if (!gh || index < 1 || index > 3) return 0;
    const uint16_t base = game::fieldIndex(game::UF::PLAYER_FIELD_ARENA_TEAM_INFO_1_1);
    const auto me = gh->getEntityManager().getEntity(gh->getPlayerGuid());
    if (!me || base == 0xFFFF) return 0;
    return me->getField(static_cast<uint16_t>(base + (index - 1) * 7));
}

/// The arena team commands that take a team row and a name (0x00515cc0 and
/// its neighbours): a number and a string or the usage error, the name at most
/// 48 characters, nothing sent for an empty one.
template <typename Send>
static int arenaTeamNameCommand(lua_State* L, const char* usage, Send send) {
    if (!lua_isnumber(L, 1) || !lua_isstring(L, 2)) return luaL_error(L, "%s", usage);
    const char* name = lua_tostring(L, 2);
    if (!*name) return 0;
    if (std::strlen(name) > 48) return luaL_error(L, "Name too long");
    if (auto* gh = getGameHandler(L))
        send(gh, arenaTeamIdAtIndex(gh, static_cast<int>(std::lround(lua_tonumber(L, 1)))), name);
    return 0;
}

/// The raid member the roster has selected, by guid (0x00beb610).
static uint64_t& raidRosterSelection() {
    static uint64_t guid = 0;
    return guid;
}

/// ChannelSilenceAll and its pair: a channel that names nothing is left
/// alone without a word (0x004fe160 answers null); one that does is sent with
/// the member, both strings or the usage error (0x004fe330).
static int channelSilenceAll(lua_State* L, bool silence, const char* fn) {
    auto* gh = getGameHandler(L);
    auto* chat = gh ? gh->getChatHandler() : nullptr;
    if (!chat || !lua_isstring(L, 1) || chat->resolveChannelArg(lua_tostring(L, 1)).empty()) {
        return 0;
    }
    if (!lua_isstring(L, 2)) return luaL_error(L, "Usage: %s(\"channel\", \"name\")", fn);
    chat->channelSilenceAll(lua_tostring(L, 1), lua_tostring(L, 2), silence);
    return 0;
}

// IsInGuild() → boolean
static int lua_IsInGuild(lua_State* L) {
    // 0x0060db20: the player's PLAYER_GUILDID, nothing else - what
    // PLAYER_GUILD_UPDATE is raised on (0x006e1bb0).
    auto* gh = getGameHandler(L);
    luaPushOneOrNil(L, gh && gh->getEntityGuildId(gh->getPlayerGuid()) != 0);
    return 1;
}

// GetGuildInfo("player") → guildName, guildRankName, guildRankIndex
static int lua_GetGuildInfoFunc(lua_State* L) {
    // 0x005eaaf0: for any unit that is a player in a guild whose record is
    // known - its name, the unit's rank name and rank index; else nil, nil, 0.
    if (!lua_isstring(L, 1))
        return luaL_error(L, "Usage: GetGuildInfo(\"unit\")");
    auto* gh = getGameHandler(L);
    std::string unit(lua_tostring(L, 1));
    toLowerInPlace(unit);
    const uint64_t guid = gh ? resolveUnitGuid(gh, unit) : 0;
    const auto entity = guid ? gh->getEntityManager().getEntity(guid) : nullptr;
    // PLAYER_GUILDRANK, the word after PLAYER_GUILDID (UNIT_END + 3).
    const uint16_t unitEnd = game::fieldIndex(game::UF::UNIT_END);
    const uint16_t rankField = unitEnd != 0xFFFF ? static_cast<uint16_t>(unitEnd + 4) : 0xFFFF;
    const uint32_t guildId = (entity && entity->getType() == game::ObjectType::PLAYER) ? gh->getEntityGuildId(guid) : 0;
    const std::string name = guildId ? gh->lookupGuildName(guildId) : std::string();
    if (name.empty()) {
        // An unknown guild is asked for with the callback 0x005e7760, one
        // per call: PLAYER_GUILD_UPDATE for the unit's tokens when it comes.
        if (guildId != 0) gh->askGuildInfoFor(guildId, guid);
        lua_pushnil(L); lua_pushnil(L); lua_pushnumber(L, 0);
        return 3;
    }
    const uint32_t rank = rankField != 0xFFFF ? entity->getField(rankField) : 0;
    lua_pushstring(L, name.c_str());
    lua_pushstring(L, gh->guildRankNameById(guildId, rank).c_str());
    lua_pushnumber(L, rank);
    return 3;
}

// GetNumGuildMembers(includeOffline) → the number of rows (0x005ca130): every
// member when asked for them or when the roster shows those offline, else
// those online - one count, the one the panel loops 1..n over.
static int lua_GetNumGuildMembers(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { return luaReturnZero(L); }
    if (luaClientSwitchArg(L, 1, false)) lua_pushnumber(L, gh->getGuildRoster().members.size());
    else lua_pushnumber(L, guildRosterView(gh).size());
    return 1;
}

// GetGuildRosterInfo(index) → name, rank, rankIndex, level, class, zone, note,
// officerNote, online, status, classFileName (0x005cc9c0): the usage line for
// a non-number; the index rounded; past the roster (or before it) eleven
// values all the same - nil, nil, 0, 0, five nils, "", nil.
static int lua_GetGuildRosterInfo(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetGuildRosterInfo(index)");
    auto* gh = getGameHandler(L);
    const long index = std::lrint(lua_tonumber(L, 1));
    const auto view = guildRosterView(gh);
    if (!gh || index < 1 || index > static_cast<long>(view.size())) {
        lua_pushnil(L);
        lua_pushnil(L);
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 0);
        for (int i = 0; i < 5; ++i) lua_pushnil(L);
        lua_pushstring(L, "");
        lua_pushnil(L);
        return 11;
    }
    const auto& m = *view[static_cast<size_t>(index) - 1];

    lua_pushstring(L, m.name.c_str());                      // 1: name
    const auto& rankNames = gh->getGuildRankNames();
    lua_pushstring(L, m.rankIndex < rankNames.size()
        ? rankNames[m.rankIndex].c_str() : "");              // 2: rank name
    lua_pushnumber(L, m.rankIndex);                          // 3: rankIndex
    lua_pushnumber(L, m.level);                              // 4: level
    // 5: the class's name for the member's gender (0x007159e0 with the
    // roster's gender at +0x40: the female name for a woman where the row
    // has one), nil for a class without a row.
    const std::string className = m.classId < 12 ? localizedClassName(gh, m.classId, m.gender) : std::string();
    if (className.empty()) lua_pushnil(L);
    else lua_pushstring(L, className.c_str());
    // 6: the zone the roster gives (+0x44, AreaTable), for a member offline
    // as well - where they were last - nil when it has no name.
    const std::string zone = m.zoneId != 0 ? gh->getWhoAreaName(m.zoneId) : std::string();
    if (zone.empty()) lua_pushnil(L);
    else lua_pushstring(L, zone.c_str());
    lua_pushstring(L, m.publicNote.c_str());                 // 7: note
    lua_pushstring(L, m.officerNote.c_str());                // 8: officerNote
    luaPushOneOrNil(L, m.online);                            // 9: online, 1 or nil
    // 10: status - CHAT_FLAG_DND for busy (0x04), CHAT_FLAG_AFK for away
    // (0x02), else the empty string (0x005cc9c0).
    constexpr uint8_t kAway = 0x02, kBusy = 0x04;
    if (m.statusFlags & kBusy)
        lua_pushstring(L, game::interfaceString("CHAT_FLAG_DND", "<DND>").c_str());
    else if (m.statusFlags & kAway)
        lua_pushstring(L, game::interfaceString("CHAT_FLAG_AFK", "<AFK>").c_str());
    else
        lua_pushstring(L, "");
    // The uppercase token, not the id. This position is classFileName and it
    // is a key, not a number:
    //
    //     if ( classFileName ) then
    //         classTextColor = RAID_CLASS_COLORS[classFileName];
    //     else
    //         classTextColor = NORMAL_FONT_COLOR;
    //     end
    //     ... buttonText:SetTextColor(classTextColor.r, ...)
    //
    // An id is truthy, so it took the first branch, found no such key, and
    // read .r off a nil one line later - inside GuildStatus_Update, which
    // takes the whole roster down with it. Only on the online branch, so a
    // guild whose members were all offline drew fine and one with anybody on
    // showed nothing, which is what "mostly unpopulated" looks like.
    //
    // The guard is there because the value can be absent. A binding that
    // answers something of the wrong kind defeats it, the same way "UNKNOWN"
    // did in UnitClass and a boolean did in GetChecked.
    // The refusal as well as the answer, from one place: "" is truthy in Lua
    // and would pass the same guard and fail the same lookup as the id did.
    luaPushClassToken(L, m.classId);                          // 11: classFileName
    return 11;
}

// GetGuildRosterMOTD() → motd
static int lua_GetGuildRosterMOTD(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) { lua_pushstring(L, ""); return 1; }
    lua_pushstring(L, gh->getGuildRoster().motd.c_str());
    return 1;
}

/// The rows of one contact list, in the order the client's own array holds them.
///
/// The client keeps a separate fifty-row array per list in its contact store -
/// ignore at +0xd490, mute at +0xd7c0 - and every change to either ends in the
/// same qsort with the same comparator: 0x006b3a30 for the ignore array,
/// 0x006b3b60 for the mute array, both handing the rows to 0x006b3a60. That
/// comparator resolves each row's name record and compares the "%s-%s" display
/// names, putting a row whose record cannot be found after the rows that have
/// one and the empty slots after those. It is a byte compare (strncmp at
/// 0x006b3b0d, whose two arguments the decompile prints the wrong way round -
/// the machine code pushes the first row's name first, which is the order the
/// friends list's own comparator uses too); folding the case here cannot
/// disagree with it for the capitalised names a realm hands out.
///
/// The order is not decorative. GetIgnoreName and GetMuteName index it,
/// GetSelectedIgnore and GetSelectedMute answer a position in it, and
/// IgnoreList_Update draws a row from one and unmutes the player named by the
/// other - so the index and the name have to come out of one order, or the
/// button takes a different player off the list than the row it was clicked on.
static std::vector<const game::ContactEntry*> contactRows(game::GameHandler* gh, uint32_t listMask) {
    std::vector<const game::ContactEntry*> rows;
    if (!gh) return rows;
    for (const auto& c : gh->getContacts())
        if (c.flags & listMask) rows.push_back(&c);
    std::stable_sort(rows.begin(), rows.end(),
                     [](const game::ContactEntry* a, const game::ContactEntry* b) {
        // A row with no name yet sorts last, and two of them keep the order the
        // realm sent them in - which is what stable_sort is for here.
        if (a->name.empty() != b->name.empty()) return !a->name.empty();
        std::string la = a->name, lb = b->name;
        toLowerInPlace(la); toLowerInPlace(lb);
        return la < lb;
    });
    return rows;
}

static std::vector<const game::ContactEntry*> ignoredRows(game::GameHandler* gh) {
    return contactRows(gh, 0x2);
}
static std::vector<const game::ContactEntry*> mutedRows(game::GameHandler* gh) {
    return contactRows(gh, 0x4);
}

// GetNumIgnores() → count
static int lua_GetNumIgnores(lua_State* L) {
    lua_pushnumber(L, static_cast<lua_Number>(ignoredRows(getGameHandler(L)).size()));
    return 1;
}

// GetIgnoreName(index) → name, one-based into that sorted array.
//
// "UNKNOWN" rather than nil for what cannot be answered: 0x006b4620 checks the
// index against the array, and an index outside it, a row with nothing in it,
// and a row whose name record the client never got an answer for all reach the
// same tail - FUN_00819d40("UNKNOWN", -1, 0) and a push. GetMuteName's function
// ends the same way. A missing argument is the one thing that answers nothing:
// the client prints "Usage: GetIgnoreName(index)" and returns no values.
/// The name at a one-based index into one half of the contact store, which is
/// what GetIgnoreName (0x006b4620) and GetMuteName (0x006b4760) both do - the
/// two client functions are the same walk over the same sorted array with a
/// different mask, right down to their tails, so this is one function and the
/// two bindings name the mask.
static int pushContactNameAt(lua_State* L, uint32_t listMask) {
    // Rounded to nearest as 0x006b4620 reads it (fistp).
    const int index = static_cast<int>(std::lrint(luaL_optnumber(L, 1, 0)));
    const auto rows = contactRows(getGameHandler(L), listMask);
    if (index >= 1 && index <= static_cast<int>(rows.size()) && !rows[index - 1]->name.empty()) {
        const auto& name = rows[index - 1]->name;
        lua_pushlstring(L, name.data(), name.size());
    } else {
        lua_pushstring(L, game::interfaceString("UNKNOWN", "Unknown").c_str());
    }
    return 1;
}

static int lua_GetIgnoreName(lua_State* L) { return pushContactNameAt(L, 0x2); }

// --- Talent API ---

// GetNumTalentTabs() → count (usually 3)

/// Battle.net friends: none, and none online. Two values, because FriendsFrame
/// reads them together and does arithmetic on the second the line it is read -
/// numBNetTotal - numBNetOnline.
// ── Battle.net, which this client has none of ──────────────────────────────
//
// Answering rather than omitting. An unbound name is a raise, and these are
// not all behind BNFeaturesEnabled the way the takeover notes assumed:
// IgnoreList_Update opens with GetNumIgnores, BNGetNumBlocked and
// BNGetNumBlockedToons on three consecutive lines with no guard between them,
// so the ignore tab died on the second of the three. FriendsFrameTooltip_Show
// and FriendsFriendsList_Update are unguarded in the same way.
//
// Zero friends, zero blocks and nil rows is what a client with no Battle.net
// honestly has, and every reader above them treats that as an empty list.
static int lua_BNZero(lua_State* L)  { lua_pushnumber(L, 0.0); return 1; }
static int lua_BNFalse(lua_State* L) { lua_pushboolean(L, 0); return 1; }
static int lua_BNNothing(lua_State* L) { (void)L; return 0; }

static int lua_BNGetNumFriends(lua_State* L) {
    lua_pushnumber(L, 0.0);
    lua_pushnumber(L, 0.0);
    return 2;
}


// Three string walks over *characters* rather than bytes, because a cursor
// position and the offsets around it are counted in characters in the client:
// 0x0076eea0 counts the lead bytes, 0x0076ef30(s, n) steps n characters, and
// both stop at the end of the string instead of running past it. Names here are
// player names, which are ASCII apart from accented letters - a two-byte
// sequence counted as one is what such a name costs in the reference too.
static size_t utf8Characters(const std::string& s) {
    size_t chars = 0;
    for (char c : s)
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++chars;
    return chars;
}

/// The byte at character number `chars`.
static size_t utf8ByteAt(const std::string& s, size_t chars) {
    size_t seen = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        if (seen == chars) return i;
        if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) ++seen;
    }
    return s.size();
}

/// Where the character after the one at `i` begins - 0x0076ef30(s, 1) takes the
/// same step.
static size_t utf8After(const std::string& s, size_t i) {
    do {
        ++i;
    } while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80);
    return i;
}

// GetAutoCompleteResults(text, include, exclude, max [, cursorPos [, allowFullMatch]])
//   → names
//
// What the box under a whisper or a mail address offers as you type. Returns
// the names themselves, one value each, because AutoComplete_UpdateResults
// reads them with select rather than out of a table.
//
// The sources are the ones this client actually knows: the group, the guild
// roster and the friends list. Battle.net has none here, so its flag matches
// nothing rather than pretending.
//
// 0x0057b3a0 tests all four leading arguments before it reads any of them - a
// text it can take a string from and three numbers - and answers the literal
// below otherwise. The two optional ones are optional in the same call: absent
// is a value, not an error.
//
// cursorPos is a **character** offset, not a byte one, and the binding clamps
// it: absent, negative, or past the end of the text all read as the end. What
// it does with it is behind the CVar autoCompleteWhenEditingFromCenter (the
// setter at 0x00512850, registered with the default "1"), and picks between a
// plain prefix match of the whole text and the one below. That CVar is one of
// the names this client registers and never acts on, so the on branch is the
// only one reachable here - as is the other one of those three, whose setter
// (0x00512870) lets a player turn the include and exclude masks off entirely
// (:8633 tests them only while it is on). Off would answer every name the text
// completes regardless of where it is known from; that is not implemented, and
// the mask question is asked here whatever the CVar says.
//
// allowFullMatch is read for truth at 0x0084e0b0 - nil off, anything else as
// Lua sees it - and decides whether a name that equals the text is a result.
// Without it such a name is dropped, since there is nothing left to complete,
// which is why chatframe.lua:4125 passes 1 to ask whether a typed name exists
// at all.
static int lua_GetAutoCompleteResults(lua_State* L) {
    if (!lua_isstring(L, 1) || !lua_isnumber(L, 2) || !lua_isnumber(L, 3) ||
        !lua_isnumber(L, 4))
        return luaL_error(L,
            "Usage: GetAutoCompleteResults(text, includeBitField, excludeBitField, "
            "numReturns[, cursorPosition[, allowFullMatch]])");
    auto* gh = getGameHandler(L);
    const std::string text = luaL_checkstring(L, 1);
    const uint32_t include = static_cast<uint32_t>(luaToClientInt(L, 2));
    const uint32_t exclude = static_cast<uint32_t>(luaToClientInt(L, 3));
    const int wanted = luaToClientInt(L, 4);
    if (!gh || wanted <= 0) return 0;
    const bool allowFullMatch = lua_toboolean(L, 6) != 0;
    const size_t textChars = utf8Characters(text);
    size_t cursor = textChars;
    if (lua_isnumber(L, 5)) {
        const int typed = luaToClientInt(L, 5);
        if (typed >= 0 && static_cast<size_t>(typed) <= textChars)
            cursor = static_cast<size_t>(typed);
    }

    constexpr uint32_t kInGroup = 0x01, kInGuild = 0x02, kFriend = 0x04, kOnline = 0x20;

    // Every comparison below is case-blind: 0x0076ea40 folds as it walks, through
    // 0x0076e8d0 - whose table turns a à into an A among the rest, so this ASCII
    // half is narrower than the client's. It is the same fold the rest of this
    // file uses, and it changes no byte's length, which is what lets the
    // character offsets be taken on the folded copies rather than the originals.
    auto fold = [](const std::string& v) {
        std::string out = v;
        for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return out;
    };
    const std::string foldedText = fold(text);
    const size_t textCut = utf8ByteAt(foldedText, cursor);

    // 0x0057aca0's match test on one name. Its other two tests - the flag mask
    // and "is this me" - are settled over the names themselves below.
    auto completes = [&](const std::string& name) {
        const std::string folded = fold(name);
        // A name equal to the whole text is not a result unless the caller asked
        // for those: the reference compares the two whole strings first and
        // returns no for them when the flag is clear.
        if (!allowFullMatch && folded == foldedText) return false;
        if (cursor == textChars) {
            // Nothing after the cursor to place anywhere, so the whole text has
            // to be the name's beginning - and that is true of an exactly equal
            // name too, which the reference answers yes for at :8655 rather than
            // running the search below with nothing to search for.
            return folded.compare(0, foldedText.size(), foldedText) == 0;
        }
        // Editing from the middle of the text: the name has to carry the text up
        // to the cursor as its own beginning, and the rest of the text - the part
        // the player has already typed past the cursor - has to turn up again at
        // or after the cursor inside the name. A name shorter than the text is
        // out before any of that (:8653), and the search runs from the cursor for
        // as many starts as the name has left over, one character at a time.
        const size_t nameChars = utf8Characters(folded);
        if (textChars > nameChars) return false;
        const size_t nameCut = utf8ByteAt(folded, cursor);
        if (folded.compare(0, nameCut, foldedText, 0, textCut) != 0) return false;
        const size_t tail = foldedText.size() - textCut;
        for (size_t at = nameCut, steps = nameChars - (textChars - cursor) - cursor;
             steps; --steps, at = utf8After(folded, at)) {
            if (folded.compare(at, tail, foldedText, textCut) == 0) return true;
        }
        return false;
    };

    // One name may be a guildmate and a friend both, so what it is comes first
    // and the flags are merged before anything is decided about it.
    std::map<std::string, uint32_t> byName;
    const uint64_t self = gh->getPlayerGuid();
    auto note = [&](const std::string& name, uint32_t flag, bool online) {
        if (name.empty()) return;
        if (!completes(name)) return;
        byName[name] |= flag | (online ? kOnline : 0u);
    };

    // The local player is never a completion. The reference compares the name
    // node's presence identity against the player's own (0x006b1050 hands back
    // one fixed pair); the guid is the same identity here, and it is what both
    // of the lists below carry.
    for (const auto& mbr : gh->getPartyData().members)
        if (mbr.guid != self) note(mbr.name, kInGroup, mbr.isOnline != 0);
    // The guild's names are the completion's own (every roster's members, a
    // join added, a leave or removal dropped - 0x005cc5d0, 0x006d92d0), not
    // the last roster alone.
    gh->forEachGuildCompletionName([&](const std::string& name, uint64_t guid, bool online) {
        if (guid != self) note(name, kInGuild, online);
    });
    for (const auto& c : gh->getContacts()) {
        if (c.isFriend()) note(c.name, kFriend, c.isOnline());
    }

    // `wanted` comes from the caller and nothing bounds it; the names come
    // from a guild roster, which can be a thousand. Room first - pushing past
    // the stack top corrupts the heap rather than raising.
    if (!lua_checkstack(L, wanted + 1)) return 0;
    // The reference asks the flag question first (:8633) and the match question
    // after, in one walk that stops once numReturns names are pushed; here the
    // match went first and the flags come last, over the merged list. Same names
    // either way, and the order is this map's - the reference's list is by name
    // as well, and its third CVar (autoCompleteResortNamesOnRecency) can put the
    // ones the player picked lately in front, which is state nothing here keeps.
    int pushed = 0;
    for (const auto& [name, flags] : byName) {
        if (pushed >= wanted) break;
        if ((flags & exclude) != 0) continue;
        if (include != 0 && (flags & include) == 0) continue;
        lua_pushstring(L, name.c_str());
        ++pushed;
    }
    return pushed;
}



/// Which row the friends and ignore lists have selected. The client has no
/// opinion about either; they are what the player last clicked.
/// The selected friend and ignore, by guid so the selection follows the entry
/// when the list reorders (0x006b4400, 0x006b48a0).
static uint64_t& selectedFriendGuid() { static uint64_t v = 0; return v; }
static uint64_t& selectedIgnoreGuid() { static uint64_t v = 0; return v; }
/// The n-th contact (from 1) with that flag, or null.
static const game::ContactEntry* contactAt(game::GameHandler* gh, uint32_t flag, int index) {
    if (!gh || index < 1) return nullptr;
    int n = 0;
    for (const auto& c : gh->getContacts())
        if ((c.flags & flag) && ++n == index) return &c;
    return nullptr;
}
/// Where a guid sits in that list, from 1; 0 for nowhere.
static int contactIndexOf(game::GameHandler* gh, uint32_t flag, uint64_t guid) {
    if (!gh || guid == 0) return 0;
    int n = 0;
    for (const auto& c : gh->getContacts()) {
        if (!(c.flags & flag)) continue;
        ++n;
        if (c.guid == guid) return n;
    }
    return 0;
}

// SendSystemMessage(text) - put a line in the chat as the client itself would
/// SendSystemMessage("message") (0x0050d8a0): a string or the usage error,
/// then a system line - an empty one too.
static int lua_SendSystemMessage(lua_State* L) {
    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: SendSystemMessage(\"message\")");
    if (auto* gh = getGameHandler(L)) gh->addSystemChatMessage(lua_tostring(L, 1));
    return 0;
}

// AddOrRemoveFriend(name, note) / AddOrDelIgnore(name) - the slash commands
//
// /friend and /ignore both toggle: naming someone already on the list takes
// them off it. That is what the "OrRemove" and "OrDel" in the names mean, and
// getting it backwards would remove the friend the player was trying to add.
static int lua_AddOrRemoveFriend(lua_State* L) {
    auto* gh = getGameHandler(L);
    // T508: only a missing name is nothing (0x006b7b70); '' walks the list
    // like any other and, matching no named row, is added.
    const char* arg = lua_tostring(L, 1);
    if (!gh || !arg) return 0;
    const std::string name = arg;
    const std::string note = luaL_optstring(L, 2, "");
    // 0x006b7b70 -> 0x006b6e10: a friend whose name matches without case
    // (0x0076ea40) is removed, else the name is added.
    std::string wanted = name;
    toLowerInPlace(wanted);
    for (const auto& c : gh->getContacts()) {
        std::string have = c.name;
        toLowerInPlace(have);
        if (c.isFriend() && !have.empty() && have == wanted) { gh->removeFriend(c.name); return 0; }
    }
    gh->addFriend(name, note);
    return 0;
}

static int lua_AddOrDelIgnore(lua_State* L) {
    auto* gh = getGameHandler(L);
    const char* arg = lua_tostring(L, 1);   // T508: nil only is nothing (0x006b6ba0)
    if (!gh || !arg) return 0;
    const std::string name = arg;
    // 0x006b6ba0 -> 0x006b5de0: the same match without case (0x0076ea40).
    std::string wanted = name;
    toLowerInPlace(wanted);
    for (const auto& c : gh->getContacts()) {
        std::string have = c.name;
        toLowerInPlace(have);
        if (c.isIgnored() && !have.empty() && have == wanted) { gh->removeIgnore(c.name); return 0; }
    }
    gh->addIgnore(name);
    return 0;
}

// --- The confirmations that answer another player ---
//
// Every one of these popups already appears: the client fires
// PARTY_INVITE_REQUEST, GUILD_INVITE_REQUEST, RESURRECT_REQUEST and
// DUEL_REQUESTED, and StaticPopup draws them. None of the buttons did anything,
// because the functions behind them were never bound - so an invitation could
// be seen and not taken.
/// The role mask InviteUnit and AcceptGroup read from three flags at `first`
/// (0x0051a6e0, 0x0051ab20): tank 2, healer 4, damage 8.
static uint32_t groupRolesArg(lua_State* L, int first) {
    uint32_t roles = 0;
    if (luaClientSwitchArg(L, first, false)) roles |= 2;
    if (luaClientSwitchArg(L, first + 1, false)) roles |= 4;
    if (luaClientSwitchArg(L, first + 2, false)) roles |= 8;
    return roles;
}

/// AcceptGroup([tank, healer, damage]) (0x0051ab20): the role mask in the
/// acceptance.
static int lua_AcceptGroup(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->acceptGroupInvite(groupRolesArg(L, 1));
    return 0;
}
static int lua_DeclineGroup(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->declineGroupInvite();
    return 0;
}
static int lua_AcceptGuild(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->acceptGuildInvite();
    return 0;
}
static int lua_DeclineGuild(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->declineGuildInvite();
    return 0;
}
static int lua_AcceptResurrect(lua_State* L) {
    // The other end of the same question: whether the popup's Accept button
    // reached this at all. StaticPopup_OnClick decides accept from the
    // button's GetID, so a button answering zero would run OnCancel instead
    // and decline the offer while looking like it accepted.
    LOG_INFO("AcceptResurrect called from the interface");
    if (auto* gh = getGameHandler(L)) gh->acceptResurrect();
    return 0;
}
static int lua_DeclineResurrect(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->declineResurrect();
    return 0;
}
static int lua_AcceptDuel(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->acceptDuel();
    return 0;
}
// A duel is refused by forfeiting it, which is the only way this client has to
// say no and is what the server reads as a decline before it starts.
static int lua_CancelDuel(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->forfeitDuel();
    return 0;
}

// --- Reputation ---
//
// The panel is a list of factions with a bar showing how far through the
// current standing the player is. The bands are the game's own and fixed:
// hated starts at -42000 and exalted at 42000, with the rest between.
namespace {

/// Give or take raid assistant for the group member with this name.
///
/// 0x00573ef0 and 0x00573fd0 are the same shape as PromoteToLeader: a string
/// for the first argument or the Usage line of whichever verb it is, then the
/// name resolver with the verb's exactMatch flag - which the only caller,
/// unitpopup.lua, sets because it hands over a whole name.
///
/// Names are how the unit popup identifies people here, and the group roster is
/// the only name-to-guid map this client keeps - which is enough, because only
/// a group member can be an assistant. It used to be searched case-fully, so a
/// menu name whose capitalisation differed from the roster's chose nobody.
static void setGroupAssistantByName(lua_State* L, bool apply) {
    auto* gh = getGameHandler(L);
    if (!gh) return;
    if (!lua_isstring(L, 1))
        luaL_error(L, apply ? "Usage: PromoteToAssistant(name)"
                            : "Usage: DemoteAssistant(name)");
    const std::string who(lua_tostring(L, 1));
    if (who.empty()) return;   // a zero-length text scores every candidate
    if (const uint64_t guid =
            resolveGroupMember(gh, who, lua_toboolean(L, 2) != 0))
        gh->setGroupAssistant(guid, apply);
}


/// The selected guild member, as its guid (0x00c22ac0, 0x005caf40). Every dialog
/// that edits a note reads the selection to know whose note it is.
RowSelection<uint64_t>& selectedGuildMember() {
    static RowSelection<uint64_t> selected;
    return selected;
}
uint64_t guildMemberKey(const game::GuildRosterMember* m) { return m ? m->guid : 0; }

/// Whether the player has opted out of loot rolls. The server is told and
/// keeps the real state; nothing sends it back, so it is remembered here for
/// the menu that shows a tick beside it.
bool& optOutOfLoot() { static bool out = false; return out; }

/// The selected faction, as its id (0x00c2347c, 0x005d07b0).
RowSelection<uint32_t>& selectedFaction() {
    static RowSelection<uint32_t> selected;
    return selected;
}
uint32_t factionRowKey(const game::GameHandler::ReputationRow& row) { return row.factionId; }

}  // namespace

namespace {
/// A unit token's unit's name, else the argument as given.
std::string unitOrNameArg(lua_State* /*L*/, game::GameHandler* gh, const char* arg) {
    return unitOrName(arg ? arg : "", [gh](const std::string& token) -> std::string {
        const uint64_t guid = resolveUnitGuid(gh, token);
        return guid != 0 ? gh->lookupName(guid) : std::string();
    });
}
}  // namespace

// --- Gossip quest lists ---
//
// Which of an NPC's quests are on offer and which are already taken is decided
// by the icon the server sent, not by anything the client tracks. The values
// are the server's QUEST_STATUS enum and are the same ones quest_handler.cpp
// classifies by - kept in step with it deliberately, since a quest sorted into
// the wrong list is offered twice or not at all.
namespace {

/// Daily quests take a different icon in the list. Protocol-defined, WotLK.
constexpr uint32_t kQuestFlagsDaily = 0x1000;

/// "Show me this NPC's window even when there is one thing to click." Bit 27 of
/// the creature type flags - `>> 0x1b & 1` of the flag dword at +0xc of the
/// record the client hangs off the unit at +0x964 (FUN_00715e10, one of a family
/// of such getters). Named here rather than spelled out at the one use because
/// the number is the whole answer and the reason is the comment.
constexpr uint32_t kTypeFlagForceGossip = 0x08000000;

bool gossipQuestIsAvailable(uint32_t icon) { return game::gossip_quest::listIsAvailable(icon); }
/// Taken already, finished or not - which is one list in the gossip window.
bool gossipQuestIsActive(uint32_t icon) { return game::gossip_quest::listIsActive(icon); }

/// Whether a taken quest of the list is ready to hand in: the yellow "?"
/// rather than the grey one. A 3.3.5 server sends the same icon for both, so
/// the quest log's complete flag decides (gossip_quest_status.hpp).
bool gossipQuestIsComplete(game::GameHandler* gh, const game::GossipQuestItem& q) {
    // 0x0058b490 / 0x0058bcb0: the quest's place in the log (0x005deeb0), none
    // for one not there, and then 0x005e0ea0(index, 1) || 0x005e10b0(index) -
    // the icon is not asked. A quest with nothing to do but hand it in is
    // ready whatever its slot's complete bit says.
    if (!gh) return false;
    for (const auto& entry : gh->getQuestLog()) {
        if (entry.questId == q.questId) return game::questReadyToHandIn(entry);
    }
    return false;
}

/// Which list a quest index means: the gossip window's (GetGossip*,
/// SelectGossip*) or the quest frame's greeting list (GetNumAvailableQuests,
/// GetAvailableTitle, SelectAvailableQuest...). 12340 keeps the latter in its
/// own tables, which SMSG_QUESTGIVER_QUEST_LIST alone writes and which outlive
/// the window and any gossip after it (QuestFrameTexts::greetingQuests).
enum class QuestList { Gossip, Greeting };

const std::vector<game::GossipQuestItem>& questListOf(game::GameHandler* gh, QuestList list) {
    return list == QuestList::Greeting ? gh->questFrameTexts().greetingQuests
                                       : gh->gossipTables().quests;
}

/// The i-th quest of one kind, or null past the end. One walk shared by
/// everything that indexes these lists, so they cannot disagree about which
/// quest is second.
const game::GossipQuestItem* gossipQuestAt(lua_State* L, bool available, int index,
                                           QuestList list = QuestList::Greeting) {
    auto* gh = getGameHandler(L);
    if (!gh || index < 1) return nullptr;
    int seen = 0;
    for (const auto& q : questListOf(gh, list)) {
        const bool matches = available ? gossipQuestIsAvailable(q.questIcon)
                                       : gossipQuestIsActive(q.questIcon);
        if (matches && ++seen == index) return &q;
    }
    return nullptr;
}

/// 0x0058aba0, which IsActiveQuestTrivial and IsAvailableQuestTrivial ask: a
/// quest level (not -1) more than the table at 0x00a12fd0 allows for the
/// player's level / 5 below it - 8 from level 100 - is grey. A row that is not
/// there counts as level 0.
static bool greetingQuestIsTrivial(game::GameHandler* gh, int questLevel) {
    return gh && game::triviality::questIsGrey(static_cast<int>(gh->getPlayerLevel()), questLevel);
}

/// IsActiveQuestTrivial / IsAvailableQuestTrivial (0x0058d420, 0x0058d370):
/// the greeting's quest at the index, 1 or nil.
template <bool Available>
static int lua_GreetingQuestTrivial(lua_State* L) {
    if (!lua_isnumber(L, 1))
        return luaL_error(L, Available ? "Usage: IsAvailableQuestTrivial(index)"
                                       : "Usage: IsActiveQuestTrivial(index)");
    const auto* q = gossipQuestAt(L, Available, static_cast<int>(lua_tonumber(L, 1)));
    if (greetingQuestIsTrivial(getGameHandler(L), q ? q->questLevel : 0)) lua_pushnumber(L, 1);
    else lua_pushnil(L);
    return 1;
}

/// GetAvailableLevel / GetActiveLevel (0x0058bf70, 0x0058c010): the
/// greeting's quest's level at the index, 0 past the list.
template <bool Available>
static int lua_GreetingQuestLevel(lua_State* L) {
    if (!lua_isnumber(L, 1))
        return luaL_error(L, Available ? "Usage: GetGetAvailableLevel(index)"
                                       : "Usage: GetGetActiveLevel(index)");
    const auto* q = gossipQuestAt(L, Available, static_cast<int>(lua_tonumber(L, 1)));
    lua_pushnumber(L, q ? q->questLevel : 0);
    return 1;
}

int countGossipQuests(lua_State* L, bool available, QuestList list) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    int n = 0;
    for (const auto& q : questListOf(gh, list)) {
        if (available ? gossipQuestIsAvailable(q.questIcon)
                      : gossipQuestIsActive(q.questIcon)) ++n;
    }
    return n;
}

/// GetAvailableTitle(index) -> title; GetActiveTitle(index) -> title,
/// isComplete. QuestFrameGreetingPanel_OnShow reads the second value of the
/// active one to choose the yellow "?" over the grey: returned alone, the
/// title left every quest there drawn as unfinished.
int pushGossipQuestTitle(lua_State* L, bool available) {
    const int index = static_cast<int>(luaL_checknumber(L, 1));
    const auto* q = gossipQuestAt(L, available, index);
    // Past the end the title is nil (0x0058be30 / 0x0058bed0 push a null
    // string), not "".
    if (q) lua_pushstring(L, q->title.c_str());
    else lua_pushnil(L);
    if (available) return 1;
    lua_pushboolean(L, q && gossipQuestIsComplete(getGameHandler(L), *q) ? 1 : 0);
    return 2;
}

/// Index into whichever of the two lists the caller means, then ask for that
/// quest by id - the position in the filtered list is not the position in the
/// packet, so the id is the only thing safe to send.
int selectGossipQuestAt(lua_State* L, bool available, QuestList list) {
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(luaL_checknumber(L, 1));
    if (!gh || index < 1) return 0;
    int seen = 0;
    for (const auto& q : questListOf(gh, list)) {
        const bool matches = available ? gossipQuestIsAvailable(q.questIcon)
                                       : gossipQuestIsActive(q.questIcon);
        if (!matches) continue;
        if (++seen != index) continue;
        gh->selectGossipQuest(q.questId);
        return 0;
    }
    return 0;
}

}  // namespace

// --- GM tickets ---
//
// GetGMTicket asks; it does not answer. The reply arrives as UPDATE_TICKET,
// fired from the SMSG_GMTICKET_GETTICKET handler, with no arguments at all when
// there is no ticket - which is how the help frame tells the two apart.

// GetGMTicket() → asks the server what ticket this player has open
static int lua_GetGMTicket(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->requestGmTicket();
    return 0;
}

// NewGMTicket(text, needResponse) → opens one
// NewGMTicket(ticketDescription, needResponse)
//
// needResponse is the whole second half of the request: 0x005ad080 forwards it
// to the sender 0x005ac8f0, which writes `1 + (needResponse ? 0x10 : 0)` after
// the text (see GmTicketCreatePacket), so the three buttons that set it - "have
// me contacted", "don't contact me", and the default - are three different
// tickets on the wire. It used to be read and thrown away, with the packet
// saying 1, which is what "no reply wanted" looks like: the checkbox decided
// nothing.
//
// The reference checks the arguments *before* the taint gate, and it wants that
// argument to be a boolean: 0x0084deb0 answers argument 2's type tag, and
// anything other than boolean raises the Usage line and sends nothing. The help
// frame always passes a boolean (helpframe.lua:43 starts it at true and its
// three buttons set true or false), so insisting costs nothing and matches what
// the reference does to anything else.
/// A ticket's text as 0x005ac170 takes it, for NewGMTicket and
/// UpdateGMTicket alike: no more than 500 characters (UTF-8 lead bytes
/// counted, 0x0076eea0) - ERR_TICKET_TEXT_TOO_LONG - and something besides
/// spaces, tabs and line breaks - ERR_TICKET_NO_TEXT.
static bool gmTicketTextAllowed(game::GameHandler* gh, const char* text) {
    size_t chars = 0;
    bool blank = true;
    for (const char* c = text; *c; ++c) {
        if ((static_cast<unsigned char>(*c) & 0xC0u) != 0x80u) ++chars;
        if (*c != ' ' && *c != '\t' && *c != '\r' && *c != '\n') blank = false;
    }
    if (chars > 500) {
        gh->playGameErrorSound("ERR_TICKET_TEXT_TOO_LONG");
        gh->addUIError(game::interfaceString("ERR_TICKET_TEXT_TOO_LONG", "Your ticket text is too long."));
        return false;
    }
    if (blank) {
        gh->playGameErrorSound("ERR_TICKET_NO_TEXT");
        gh->addUIError(game::interfaceString("ERR_TICKET_NO_TEXT", "You must enter text for your ticket."));
        return false;
    }
    return true;
}

static int lua_NewGMTicket(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return 0;
    const char* text = luaL_checkstring(L, 1);
    if (!lua_isboolean(L, 2))
        return luaL_error(L, "Usage: NewGMTicket(ticketDescription, needResponse)");
    // The ticket verbs ask the taint check (0x005ad080, 0x005ad0f0,
    // 0x005ad150: kind 0x11, refused to insecure code).
    if (!taint::allowed(L, 0x11)) return 0;
    if (gmTicketTextAllowed(gh, text)) gh->submitGmTicket(text, lua_toboolean(L, 2) != 0, false);
    return 0;
}

// DeleteGMTicket() → withdraws it
static int lua_DeleteGMTicket(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->deleteGmTicket();
    return 0;
}

// --- Icon pickers ---
//
// The client keeps two lists (0x00565840, addons/macro_icon_lists.hpp): the
// macro icons - Ability_ and Spell_ - and the item icons - INV_ - each with
// the question mark first. Numbered from one.

// GetNumMacroIcons() (0x00566490) / GetNumMacroItemIcons() (0x005664e0):
// the list's size, built on this first ask.
static int lua_GetNumMacroIcons(lua_State* L) {
    const auto* lists = macroIconLists(L);
    lua_pushnumber(L, lists ? static_cast<double>(lists->macro.size()) : 0.0);
    return 1;
}
static int lua_GetNumMacroItemIcons(lua_State* L) {
    const auto* lists = macroIconLists(L);
    lua_pushnumber(L, lists ? static_cast<double>(lists->item.size()) : 0.0);
    return 1;
}

// GetMacroIconInfo(index) (0x00564e90) / GetMacroItemIconInfo(index)
// (0x00564f60): the index rounded to nearest, "Interface\Icons\" and the
// name - the empty string past the end, not nil.
static int macroIconAt(lua_State* L, const std::vector<std::string>* list) {
    const long long index = std::llrint(lua_tonumber(L, 1));
    if (!list || index < 1 || index > static_cast<long long>(list->size()) ||
        (*list)[static_cast<size_t>(index - 1)].empty()) {
        lua_pushstring(L, "");
        return 1;
    }
    lua_pushstring(L, ("Interface\\Icons\\" + (*list)[static_cast<size_t>(index - 1)]).c_str());
    return 1;
}
static int lua_GetMacroIconInfo(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetMacroIconInfo(index)");   // 0x00564e90
    const auto* lists = macroIconLists(L);
    return macroIconAt(L, lists ? &lists->macro : nullptr);
}
static int lua_GetMacroItemIconInfo(lua_State* L) {
    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetMacroItemIconInfo(index)");   // 0x00564f60
    const auto* lists = macroIconLists(L);
    return macroIconAt(L, lists ? &lists->item : nullptr);
}

// ── Guild and arena charters ──────────────────────────────────────────
//
// Every one of these was missing while the client underneath had the whole
// flow: it parses the signature list, tracks who has signed, and its own popup
// signs and turns in. SMSG_PETITION_SHOW_SIGNATURES already fires PETITION_SHOW,
// so the interface's frame opened on cue and then raised on the first call it
// made, which is worse than never opening.
//
// This client only ever holds a guild charter - arena charters are bought
// through a registrar it does not implement - so the type is reported as
// "guild" rather than guessed from the signature count. Saying "arena" wrongly
// would relabel the whole frame and ask for a team size that is not there.

/// The petition currently being shown, or nullptr when there is none.
static const game::PetitionInfo* shownPetition(lua_State* L) {
    auto* gh = getGameHandler(L);
    if (!gh) return nullptr;
    const auto& info = gh->getPetitionInfo();
    return info.petitionGuid != 0 ? &info : nullptr;
}

// GetPetitionInfo() → type, title, bodyText, maxSignatures, originatorName,
//                     isOriginator, minSignatures
static int lua_GetPetitionInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto* info = shownPetition(L);
    if (!gh || !info) return 0;
    const bool isOwner = info->ownerGuid == gh->getPlayerGuid();
    const std::string& owner = gh->lookupName(info->ownerGuid);
    // The record's type word (+0x13bc): 0 guild, 1 arena, any other "other"
    // (0x005cece0); then name, body, maxSignatures (+0x1114), owner, whether
    // it is ours and minSignatures (+0x1110).
    lua_pushstring(L, info->charterType == 0 ? "guild" : info->charterType == 1 ? "arena" : "other");
    lua_pushstring(L, info->guildName.c_str());
    lua_pushstring(L, info->bodyText.c_str());
    lua_pushnumber(L, info->signaturesMax);
    // The owner's name, nil while not known (0x005cece0).
    if (owner.empty()) lua_pushnil(L);
    else lua_pushstring(L, owner.c_str());
    luaPushOneOrNil(L, isOwner ? 1 : 0);
    lua_pushnumber(L, info->signaturesRequired);
    return 7;
}

// CanSignPetition() (0x005cf040) → whether the Sign button should be live: not
// for the charter's owner, for whoever is among its signatures, for a full one,
// nor for one in a guild where it is a guild's.
static int lua_CanSignPetition(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto* info = shownPetition(L);
    // No charter record: no check stops it and no signer is listed - 1.
    if (!gh || !info) { luaPushOneOrNil(L, 1); return 1; }
    const uint64_t me = gh->getPlayerGuid();
    // 0x005cf040: only a guild (0) or arena (1) charter is refused for a guild
    // charter while in a guild, or once it holds maxSignatures (+0x1114).
    const bool full = (info->charterType == 0 || info->charterType == 1) &&
                      ((info->charterType == 0 && gh->isInGuild()) ||
                       static_cast<int32_t>(info->signaturesMax) <= static_cast<int32_t>(info->signatureCount));
    if (info->ownerGuid == me || full) { luaPushOneOrNil(L, 0); return 1; }
    for (const auto& sig : info->signatures) {
        if (sig.playerGuid == me) { luaPushOneOrNil(L, 0); return 1; }
    }
    luaPushOneOrNil(L, 1);
    return 1;
}

static int lua_GetNumPetitionNames(lua_State* L) {
    const auto* info = shownPetition(L);
    lua_pushnumber(L, info ? static_cast<double>(info->signatures.size()) : 0.0);
    return 1;
}

// GetPetitionNameInfo(index) → the signer's name.
//
// Only GUIDs come down the wire, so the name is resolved the same way this
// client's own popup resolves it. A signer who has never been seen has no name
// to give, and the row says so rather than going blank.
static int lua_GetPetitionNameInfo(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto* info = shownPetition(L);
    const int index = static_cast<int>(luaL_checknumber(L, 1));
    if (!gh || !info || index < 1 || index > static_cast<int>(info->signatures.size())) {
        lua_pushnil(L);
        return 1;
    }
    const std::string& name = gh->lookupName(info->signatures[static_cast<size_t>(index - 1)].playerGuid);
    // Nothing until the name cache has it (0x005cee30), not an English
    // placeholder: the frame is not shown before every signer is named.
    if (name.empty()) lua_pushnil(L);
    else lua_pushstring(L, name.c_str());
    return 1;
}

static int lua_SignPetition(lua_State* L) {
    auto* gh = getGameHandler(L);
    // 0x005cf140: the slot rounded, 1 without a number.
    const uint8_t slot = lua_isnumber(L, 1) ? static_cast<uint8_t>(std::lrint(lua_tonumber(L, 1))) : 1;
    if (const auto* info = shownPetition(L); gh && info) gh->signPetition(info->petitionGuid, slot);
    return 0;
}

// OfferPetition() → hand the charter to the current target to sign.
//
// 0x005cf220, with a charter and a target: a target not in sight is
// ERR_OUT_OF_RANGE; a player target is refused when it is the player
// (ERR_PETITION_CREATOR), not of the player's side and peaceable
// (0x00729b30, ERR_GUILD_NOT_ALLIED) or, for a guild charter, already in a
// guild (ERR_ALREADY_IN_GUILD_S naming them); otherwise the offer goes and
// ERR_PETITION_OFFERED_S names who it went to. Anything else targeted is
// passed over in silence, as is no target at all.
static bool petitionOfferAllowed(game::GameHandler* gh, const game::PetitionInfo& info, uint64_t target) {
    auto entity = gh->getEntityManager().getEntity(target);
    if (!entity) {
        gh->playGameErrorSound("ERR_OUT_OF_RANGE");
        gh->addUIError(game::interfaceString("ERR_OUT_OF_RANGE", "Out of range."));
        return false;
    }
    if (entity->getType() != game::ObjectType::PLAYER) return false;
    if (target == gh->getPlayerGuid()) {
        gh->playGameErrorSound("ERR_PETITION_CREATOR");
        gh->addUIError(game::interfaceString("ERR_PETITION_CREATOR", "You can't sign your own charter."));
        return false;
    }
    if (!gh->unitsCooperate(gh->getPlayerGuid(), target)) {
        gh->playGameErrorSound("ERR_GUILD_NOT_ALLIED");
        gh->addSystemChatMessage(game::interfaceString("ERR_GUILD_NOT_ALLIED",
                                                       "You cannot invite players from the opposing alliance."));
        return false;
    }
    const std::string name = gh->lookupName(target);
    if (info.charterType == 0 && gh->getEntityGuildId(target) != 0) {
        gh->playGameErrorSound("ERR_ALREADY_IN_GUILD_S");
        gh->addSystemChatMessage(game::interfaceFormat("ERR_ALREADY_IN_GUILD_S", "%s is already in a guild.", {name}));
        return false;
    }
    // The record's level bounds (+0x1130 / +0x1134), each only when above 0.
    const auto unit = std::dynamic_pointer_cast<game::Unit>(entity);
    const int32_t level = unit ? static_cast<int32_t>(unit->getLevel()) : 0;
    if (info.minLevel > 0 && level < info.minLevel) {
        gh->playGameErrorSound("ERR_ARENA_TEAM_TARGET_TOO_LOW_S");
        gh->addSystemChatMessage(game::interfaceFormat("ERR_ARENA_TEAM_TARGET_TOO_LOW_S",
                                                       "%s is not high enough level to join your team", {name}));
        return false;
    }
    if (info.maxLevel > 0 && info.maxLevel < level) {
        gh->playGameErrorSound("ERR_ARENA_TEAM_TARGET_TOO_HIGH_S");
        gh->addSystemChatMessage(game::interfaceFormat("ERR_ARENA_TEAM_TARGET_TOO_HIGH_S",
                                                       "%s is too high level to join your team", {name}));
        return false;
    }
    return true;
}

static int lua_OfferPetition(lua_State* L) {
    auto* gh = getGameHandler(L);
    const auto* info = shownPetition(L);
    const uint64_t target = gh ? gh->getTargetGuid() : 0;
    if (info && target != 0 && petitionOfferAllowed(gh, *info, target)) {
        gh->offerPetition(info->petitionGuid, target,
                          info->charterType == 1 ? info->signaturesRequired + 1 : 0);
        gh->playGameErrorSound("ERR_PETITION_OFFERED_S");
        gh->addSystemChatMessage(game::interfaceFormat("ERR_PETITION_OFFERED_S", "You have requested %s's signature.",
                                                       {gh->lookupName(target)}));
    }
    return 0;
}

// ClosePetition 0x005cf020 -> 0x005ceef0(0): this cleared a copy nothing
// read, so the charter stayed shown, an unsigned one was never declined and
// PETITION_CLOSED never came.
static int lua_ClosePetition(lua_State* L) {
    if (auto* gh = getGameHandler(L)) gh->closePetition();
    return 0;
}

// GetNumGuildEvents() / GetGuildEventInfo(i) → the guild's event log.
//
// The log arrives as MSG_GUILD_EVENT_LOG_QUERY and is parsed against
// AzerothCore's own writer rather than guessed - see handleGuildEventLog.
//
// GetGuildEventInfo answers type, player1, player2, rank, year, month, day,
// hour. The wire sends an age in seconds, not a date, so the four time fields
// are derived from it the way the interface expects them: year and month count
// backwards from now in whole units, day is days-ago within the month, hour is
// hours-ago within the day. That is what FriendsFrame formats, and it is why a
// log entry reads "3 days ago" rather than a calendar date.
static int lua_GetNumGuildEvents(lua_State* L) {
    auto* gh = getGameHandler(L);
    // 0x005ca350 only counts (0x00c22acc); the request is the tab's own
    // OnShow="QueryGuildEventLog" (friendsframe.xml:4726).
    lua_pushnumber(L, gh ? static_cast<double>(gh->getGuildEventLog().size()) : 0.0);
    return 1;
}

static int lua_GetGuildEventInfo(lua_State* L) {
    // 0x005ccd90
    if (!lua_isnumber(L, 1))
        return luaL_error(L, "Usage: GetGuildEventInfo(index)");
    auto* gh = getGameHandler(L);
    const int index = static_cast<int>(luaL_checknumber(L, 1));
    // Out of range: four nils and four zeros. An unknown type is "none", a
    // player not known nil, and the fourth value the rank's name (0x005ccd90).
    const auto none = [L]() {
        for (int i = 0; i < 4; ++i) lua_pushnil(L);
        for (int i = 0; i < 4; ++i) lua_pushnumber(L, 0);
        return 8;
    };
    if (!gh) return none();
    const auto& log = gh->getGuildEventLog();
    if (index < 1 || index > static_cast<int>(log.size())) return none();
    const auto& e = log[static_cast<size_t>(index - 1)];

    static const char* kTypes[] = {
        "none", "invite", "join", "promote", "demote", "remove", "quit"
    };
    lua_pushstring(L, (e.type < 7) ? kTypes[e.type] : "none");
    const auto pushName = [L, gh](uint64_t guid) {
        const std::string& n = guid ? gh->lookupName(guid) : std::string();
        if (n.empty()) lua_pushnil(L); else lua_pushstring(L, n.c_str());
    };
    pushName(e.playerGuid);
    pushName(e.otherGuid);
    const auto& ranks = gh->getGuildRankNames();
    if (e.newRank < ranks.size()) lua_pushstring(L, ranks[e.newRank].c_str());
    else lua_pushnil(L);

    // Whole units of age, largest first, each within its parent.
    const uint32_t secs = e.secondsAgo;
    lua_pushnumber(L, secs / (365u * 86400u));            // years ago
    lua_pushnumber(L, (secs / (30u * 86400u)) % 12u);     // months within the year
    lua_pushnumber(L, (secs / 86400u) % 30u);             // days within the month
    lua_pushnumber(L, (secs / 3600u) % 24u);              // hours within the day
    return 8;
}

namespace {

/// A spell of the pet's book (0x005410e0 ...) put into a state, or toggled:
/// 0x005d5e10 with -1, 1 or 0, which sends the state even when it already is.
int setPetAutocast(lua_State* L, int state) {
    auto* gh = getGameHandler(L);
    const SpellArgs args = spellArgs(L, gh);
    if (args.pet && args.spell != 0)
        gh->togglePetSpellAutocast(args.spell, state);
    return 0;
}

}  // namespace

/// The player a name or unit token names, as 0x004fb580 finds one: the name
/// cache first (names compared without case, 0x006701f0), then a unit.
static uint64_t playerGuidForNameOrUnit(game::GameHandler* gh, const char* text) {
    if (!gh || !text || !*text) return 0;
    std::string want = text;
    toLowerInPlace(want);
    for (const auto& [guid, name] : gh->getPlayerNameCache()) {
        std::string lower = name;
        toLowerInPlace(lower);
        if (lower == want) return guid;
    }
    return resolveUnitGuid(gh, want);
}

/// IsIgnored(name) (0x006b6c60) / IsIgnoredOrMuted(name) (0x006b6d80): that
/// player is on the ignore list (0x006b52e0), or for the second the mute list
/// too (0x006b5350). 1 or nil. The client also counts the spam-report list
/// (+0xdaf0) under a mode (DAT_00bceffc == 2) this client has neither of.
template <uint32_t ContactFlags>
static int lua_IsIgnoredContact(lua_State* L) {
    auto* gh = getGameHandler(L);
    const uint64_t guid = playerGuidForNameOrUnit(gh, lua_tostring(L, 1));
    bool listed = false;
    if (guid != 0) {
        for (const auto& c : gh->getContacts()) {
            if (c.guid == guid && (c.flags & ContactFlags) != 0) { listed = true; break; }
        }
    }
    if (listed) lua_pushnumber(L, 1); else lua_pushnil(L);
    return 1;
}

/// GetMuteName(index) (0x006b4760), one-based into the mute half of the same
/// sorted array the ignore list is drawn from - which is why it is the same
/// function as GetIgnoreName with a different mask.
static int lua_GetMuteName(lua_State* L) { return pushContactNameAt(L, 0x4); }

/// The row the mute list has selected. The client stores that row's GUID (its
/// contact store +0xdae8/+0xdaec) rather than its position, and GetSelectedMute
/// (0x006b4a40) answers the position the GUID has in the sorted array - 0 when
/// nothing is selected or the row is gone. GetSelectedFriend and
/// GetSelectedIgnore keep a position here instead, which those two panels never
/// notice; the mute list is the one drawn from a sorted array, so holding the
/// GUID is what keeps a selection across the list being reordered underneath it.
static uint64_t& selectedMuteGuid() { static uint64_t v = 0; return v; }

/// Whether a name is on the mute list, read the way the client's own walks read
/// it: case-blind against the row's name, and a row with no name never matches.
static bool muteRowNamed(const game::ContactEntry& c, const std::string& name) {
    if (!c.isMuted() || c.name.empty() || name.empty()) return false;
    std::string a = c.name, b = name;
    toLowerInPlace(a); toLowerInPlace(b);
    return a == b;
}

/// Whether a letter can be reported as spam at all - the reference's 0x0056fa70,
/// which CanComplainInboxItem (0x005713c0) answers with and which its own verb
/// (0x0056faf0) asks again before it sends anything. That first asks the index
/// against the client's own count of its letters, which is the row lookup both
/// bindings below do; of the letter itself it asks four things:
///
///   Its mail type is 0 - a player's letter. The other types name an auction
///   house, a creature or an object, and none of those can be reported.
///
///   Its flag dword has no 0x2 in it. This client's own parse reads `read` out
///   of 0x1 of that same dword; 0x2 is the bit the header info answers back as
///   `wasReturned` - that answer takes 0x2 or 0x200 - and the complaint gate
///   tests 0x2 alone.
///
///   It is not an invoice: mail template 61, the same value the header info
///   builds its isInvoice answer from.
///
///   It did not come from this player, and its sender is nobody on the friends
///   list - the client walks its own hundred friend rows for that guid
///   (0x006b3920).
bool mailIsComplainable(game::GameHandler* gh, const game::MailMessage& mail) {
    if (mail.messageType != 0) return false;
    if ((mail.flags & 0x2) != 0) return false;
    if (mail.stationeryId == 0x3d) return false;  // the GM's stationery
    if (mail.senderGuid == gh->getPlayerGuid()) return false;
    for (const auto& contact : gh->getContacts())
        if (contact.isFriend() && contact.guid == mail.senderGuid) return false;
    return true;
}

/// The names in the client's console command table that this client can run,
/// and which `/console` therefore reaches.
///
/// FUN_00769100 registers thirty-four names one at a time, and the console
/// window registers fourteen more in a loop at 0x00766140 (its name table is the
/// pointer array at 0x00adbae8: fontcolor, bgcolor, highlightcolor, fontsize,
/// font, consolelines, clear, proportionaltext, spacing, settings, default,
/// closeconsole, repeat, AppendLogToFile). Cmd_Exec (0x007658a0) answers a line
/// out of that one table, and FrameXML's SlashCmdList["CONSOLE"] passes it
/// whatever was typed after `/console` - `/konsole` in deDE, where
/// SLASH_CONSOLE1 spells it that way - which is how a player without a console
/// window reaches these names at all. Listed below are the ones this client
/// reproduced as its own commands, each documented where it is implemented; the
/// client's own spelling is kept in the comment where it differs.
///
/// What is deliberately not here: the graphics and debug knobs and the two
/// allocator reports, because nothing in this client corresponds to them, and
/// `quit`/`logout`, whose console handlers (0x00768410, 0x006b2030)
/// are the client's exit and logout flows while this client answers those names
/// through FrameXML's own /quit and /logout. `reloadui` and
/// `changePlayerDifficulty` are answered by the binding itself, in front of this
/// check, because each needs its argument read a particular way.
///
/// A name in none of those sets is a miss, and the client's answer to a miss is
/// the one console line `Unknown command` - printed into a window this client
/// has not, so nothing is printed here either.
static bool consoleCommandHere(const std::string& name) {
    static constexpr const char* const kNames[] = {
        "cvarlist", "cvar_reset", "cvar_default",  // 0x00767220 / 0x00767840 / 0x007678f0
        "set", "ver",                              // 0x007681f0 / 0x00768420
        "pitchlimit",                              // "pitchLimit", 0x005fe400
        "togglehelm", "togglecloak",               // 0x00407710 / 0x004077c0
        "memusage", "heapusage2", "setmap",        // all three one stub, 0x008c8de0
        "worldport", "charmport", "setrawpos",     // 0x00407210 / 0x004071f0 / 0x00407520
        "showdetaildoodads",                       // "showDetailDoodads", 0x0077f5b0
        "updatepoi",                               // "UpdatePOI", 0x005e7170 (V769 (b))
    };
    for (const char* candidate : kNames)
        if (name == candidate) return true;
    return false;
}

void registerSocialLuaAPI(lua_State* L) {
    static const struct { const char* name; lua_CFunction func; } api[] = {
                {"BNGetNumFriends",     lua_BNGetNumFriends},
                {"BNConnected",              lua_BNFalse},
                {"BNIsSelf", lua_BNNothing},
                {"BNGetMatureLanguageFilter", lua_BNNothing},
                {"BNGetNumBlocked",          lua_BNZero},
                {"BNGetNumBlockedToons",     lua_BNZero},
                {"BNGetNumFriendToons",      lua_BNZero},
                {"BNGetSelectedFriend",      lua_BNZero},
                {"BNGetSelectedBlock",       lua_BNZero},
                {"BNGetSelectedToonBlock",   lua_BNZero},
                {"BNGetNumFOF", lua_BNNothing},
                // 0x0053a540 / 0x00536970 / 0x00537240: nothing off Battle.net.
                {"BNGetBlockedInfo",         lua_BNNothing},
                {"BNGetBlockedToonInfo",     lua_BNNothing},
                {"BNGetFOFInfo",             lua_BNNothing},
                {"BNGetInfo", lua_BNNothing},
                // 0x00539d70 / 0x00535aa0: off Battle.net (0x00533c40) nothing
                // at all - FrameXML asks only once BNConnected() and takes a
                // nil table for an empty one.
                {"BNGetFriendToonInfo",      lua_BNNothing},
                {"BNGetCustomMessageTable",  lua_BNNothing},
                // The verbs. Nothing to send them to, and a name that is not
                // there raises where a verb that does nothing simply does
                // nothing - which is the truth for a client with no
                // Battle.net.
                {"BNSetSelectedFriend",      lua_BNNothing},
                {"BNSetSelectedBlock",       lua_BNNothing},
                {"BNSetSelectedToonBlock",   lua_BNNothing},
                {"BNSetBlocked",             lua_BNNothing},
                {"BNSetCustomMessage",       lua_BNNothing},
                {"BNSetFriendNote",          lua_BNNothing},
                {"BNSetAFK",                 lua_BNNothing},
                {"BNSetDND",                 lua_BNNothing},
                {"BNSendFriendInvite",       lua_BNNothing},
                {"BNSendFriendInviteByID",   lua_BNNothing},
                {"BNDeclineFriendInvite",    lua_BNNothing},
                // 0x005355c0: only with the Battle.net connection up (its
                // state 1, 0x006b0990) - never here - and then not even a
                // usage error.
                {"BNAcceptFriendInvite",     lua_BNNothing},
                {"BNRemoveFriend",           lua_BNNothing},
                {"BNReportPlayer",           lua_BNNothing},
                {"BNCreateConversation",     lua_BNNothing},
                {"GetGMTicket",         lua_GetGMTicket},
                // UpdateGMTicket(text) - rewrite the ticket already open.
                // Creating one carries the player's position because a new
                // ticket records where it was raised; editing does not move it,
                // and the request is the text alone.
                {"UpdateGMTicket", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* text = luaL_optstring(L, 1, "");
            if (!taint::allowed(L, 0x11)) return 0;   // see NewGMTicket
            if (gh && text && gmTicketTextAllowed(gh, text)) gh->updateGmTicket(text);
            return 0;
        }},
                {"GetNumMacroIcons",    lua_GetNumMacroIcons},
                {"GetMacroIconInfo",    lua_GetMacroIconInfo},
                {"GetNumGuildEvents",   lua_GetNumGuildEvents},
                {"GetGuildEventInfo",   lua_GetGuildEventInfo},
                {"GetPetitionInfo",     lua_GetPetitionInfo},
                {"CanSignPetition",     lua_CanSignPetition},
                {"GetNumPetitionNames", lua_GetNumPetitionNames},
                {"GetPetitionNameInfo", lua_GetPetitionNameInfo},
                {"SignPetition",        lua_SignPetition},
                {"OfferPetition",       lua_OfferPetition},
                {"ClosePetition",       lua_ClosePetition},
                // GMResponseResolve() - the "close this reply" button on a GM
                // ticket's answer. An empty packet; the server replies by
                // deciding whether to ask for a survey. Unbound, the button
                // raised and the reply could not be dismissed.
                {"GMResponseResolve", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->resolveGMResponse();
            return 0;
        }},
                // GetPetitionItemInfo(index) → name, texture, price.
                //
                // The arena registrar prices whichever tab is open, and its
                // three tabs are the three charters the vendor listed - the
                // two, three and five person teams. It calls this on opening a
                // tab and waits for a callback when the answer is nothing,
                // which is what happens before the item query comes back.
                {"GetPetitionItemInfo", [](lua_State* L) -> int {
            // 0x005a1fb0
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: GetPetitionItemInfo(index)");
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 1)) - 1;
            uint32_t itemId = 0, displayId = 0, cost = 0;
            // An unknown row or an item not yet known: nil, nil, 0.
            const auto none = [L]() { lua_pushnil(L); lua_pushnil(L); lua_pushnumber(L, 0); return 3; };
            if (!gh || !gh->getPetitionCharter(index, itemId, displayId, cost)) return none();
            const auto* info = gh->getItemInfo(itemId);
            // Asked for; the answer raises PETITION_VENDOR_UPDATE (0x005a1f30).
            if (!info || !info->valid) { askItemForEvent(gh, itemId, "PETITION_VENDOR_UPDATE"); return none(); }
            lua_pushstring(L, info->name.c_str());
            lua_pushstring(L, gh->getItemIconPath(
                displayId ? displayId : info->displayInfoId).c_str());
            lua_pushnumber(L, cost);
            return 3;
        }},
                // TurnInArenaPetition(teamSize, bgR,bgG,bgB, icon,
                // iconR,iconG,iconB, border, borderR,borderG,borderB)
                // (0x005a26d0 -> 0x006dd680), at an arena registrar: the
                // carried charter for that team size - backpack, then bags -
                // goes out with the banner after its guid, each colour packed
                // 0xAARRGGBB with full alpha (0x0061be50 -> 0x0048bd20) and
                // the icon and border as numbers; with any of the eleven
                // missing, all five words are -1. No such charter:
                // ERR_NO_ARENA_CHARTER.
                {"TurnInArenaPetition", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // The team size is rounded (0x005a26d0's ROUND); not a number,
            // the usage error.
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: TurnInArenaPetition(teamSize)");
            const int teamSize = static_cast<int>(std::nearbyint(lua_tonumber(L, 1)));
            if (!gh || gh->getPetitionNpcGuid() == 0) return 0;
            std::array<uint32_t, 5> design{0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
            bool complete = true;
            for (int i = 2; i <= 12; ++i) complete = complete && lua_isnumber(L, i);
            if (complete) {
                auto channel = [&](int idx) {
                    const double v = std::clamp(lua_tonumber(L, idx), 0.0, 1.0);
                    return static_cast<uint32_t>(std::nearbyint(v * 255.0 + 0.5)) & 0xFFu;
                };
                auto colour = [&](int first) {
                    return 0xFF000000u | (channel(first) << 16) | (channel(first + 1) << 8) | channel(first + 2);
                };
                design = {colour(2), static_cast<uint32_t>(static_cast<int32_t>(lua_tonumber(L, 5))), colour(6),
                          static_cast<uint32_t>(static_cast<int32_t>(lua_tonumber(L, 9))), colour(10)};
            }
            // The 2v2, 3v3 and 5v5 charters.
            const uint32_t charter = teamSize == 2 ? 23560u : teamSize == 3 ? 23561u : teamSize == 5 ? 23562u : 0u;
            const uint64_t guid = charter ? carriedCharterGuid(gh, {charter}) : 0;
            if (guid == 0) {
                gh->playGameErrorSound("ERR_NO_ARENA_CHARTER");
                gh->addUIError(game::interfaceString("ERR_NO_ARENA_CHARTER", "You don't have an arena charter."));
                return 0;
            }
            gh->turnInArenaPetition(guid, design);
            return 0;
        }},
                // --- The guild registrar ---
                //
                // Reachable since PETITION_SHOWLIST started firing an event,
                // which is what made these three matter: the panel opened and
                // its Purchase button raised.
                //
                // BuyGuildCharter takes the name typed into the frame; the
                // vendor is whichever one this client is standing at.
                {"BuyGuildCharter", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: BuyGuildCharter(guildName)");   // 0x0059a130
            auto* gh = getGameHandler(L);
            const char* name = luaL_optstring(L, 1, "");
            if (gh && name && *name && gh->getPetitionNpcGuid() != 0 && guildCharterPurchaseAllowed(gh))
                gh->buyPetition(gh->getPetitionNpcGuid(), name);
            return 0;
        }},
                // BuyPetition(index, name) - the arena registrar's Purchase.
                // The index is the tab that was open, which is the arena slot
                // plus one, and it is the only thing telling the server a
                // five-person charter from a two-person one.
                {"BuyPetition", [](lua_State* L) -> int {
            // 0x005a2530
            if (!lua_isnumber(L, 1) || !lua_isstring(L, 2))
                return luaL_error(L, "Usage: BuyPetition(index, name)");
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(std::lround(lua_tonumber(L, 1)));
            const char* name = lua_tostring(L, 2);
            // The team name passes the client's name rules first (0x007e1f60);
            // a refused one is worded on the error line and answers nil.
            if (const uint32_t reason = game::name_rules::checkCharterName(name)) {
                if (gh) gh->showNameError(reason);
                lua_pushnil(L);
                return 1;
            }
            if (gh && index >= 1 && gh->getPetitionNpcGuid() != 0 && petitionPurchaseAllowed(gh, index - 1))
                gh->buyPetition(gh->getPetitionNpcGuid(), name, static_cast<uint32_t>(index));
            lua_pushnumber(L, 1);
            return 1;
        }},
                {"CloseGuildRegistrar", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->closeRegistrarWindow(true);   // 0x00599f00
            return 0;
        }},
                // What the charter costs, in copper, as the offer said. This
                // was noise until the showlist was read properly: the count is
                // one byte and there is an index in front of every charter,
                // and reading neither put the cost three bytes out.
                {"GetGuildCharterCost", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->getPetitionCost() : 0);
            return 1;
        }},
                // RenamePetition(name) - the Accept on the rename dialog,
                // which is how a charter gets the guild or team name it will
                // be turned in under. The petition being renamed is the one
                // whose window is open.
                {"RenamePetition", [](lua_State* L) -> int {
            // 0x005cf450
            if (!lua_isstring(L, 1))
                return luaL_error(L, "Usage(RenamePetition(\"name\")");
            auto* gh = getGameHandler(L);
            const char* newName = luaL_optstring(L, 1, "");
            // With a petition open (0x00c22b20) the name passes the charter
            // name rules first (0x00599ed0 -> 0x007e1f60); a refused one -
            // an empty one too - is worded on the error line (0x005218c0)
            // and nothing is sent.
            if (!gh || gh->getPetitionInfo().petitionGuid == 0) return 0;
            if (const uint32_t reason = game::name_rules::checkCharterName(newName ? newName : "")) {
                gh->showNameError(reason);
                return 0;
            }
            gh->renamePetition(gh->getPetitionInfo().petitionGuid, newName);
            return 0;
        }},
                // --- Arena team invitations, and disbanding one ---
                //
                // All three sit on a static popup's buttons, so each was a
                // raise on the click rather than on the window: the invite
                // arrived, the dialog appeared, and answering it took the
                // interface down. Accept and decline carry no payload; the
                // server answers from the invite it is already holding.
                {"AcceptArenaTeam", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->acceptArenaTeamInvite();
            return 0;
        }},
                {"DeclineArenaTeam", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->declineArenaTeamInvite();
            return 0;
        }},
                // ArenaTeamDisband(team) (0x00516130): the team's row, rounded,
                // gives its id, as for the other team commands. This passed the
                // row itself as the id, so the disband asked for team 1, 2 or 3.
                {"ArenaTeamDisband", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: ArenaTeamDisband(team)");
            if (auto* gh = getGameHandler(L))
                gh->disbandArenaTeam(arenaTeamIdAtIndex(gh, static_cast<int>(std::lround(lua_tonumber(L, 1)))));
            return 0;
        }},
                // DeclineInvite("channel") (0x004ffcc0) turns down an invitation
                // to a chat channel: CMSG_DECLINE_CHANNEL_INVITE with the
                // channel's name. It was bound to DeclineGroup, so declining a
                // channel invitation refused whatever party invitation was
                // pending instead. (The party popup's own Decline is DeclineGroup.)
                {"DeclineInvite", [](lua_State* L) -> int {
            return channelNameCommand(L, game::Opcode::CMSG_DECLINE_CHANNEL_INVITE, "DeclineInvite");
        }},
                // ComplainInboxItem(index) - reporting a letter as spam. The
                // reference asks the same question here that CanComplainInboxItem
                // answers, before it reports anything: a row the button would
                // never have offered is not reported here either. What happens
                // next - which reports it refuses, whose report it remembers,
                // and the inbox it asks for again - is at reportMailSpam.
                {"ComplainInboxItem", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: ComplainInboxItem(index)");   // 0x00571350
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0)) - 1;
            if (!gh) return 0;
            const auto& inbox = gh->getMailInbox();
            if (index < 0 || index >= static_cast<int>(inbox.size())) return 0;
            if (!mailIsComplainable(gh, inbox[index])) return 0;
            gh->reportMailSpam(inbox[index].senderGuid, inbox[index].messageId);
            return 0;
        }},
                // ComplainChat(lineID) - reporting a chat line as spam.
                //
                // The line id is a chat frame's own numbering for a message it
                // is still holding, and this client keeps no such number: the
                // report would have to name the sender, the language, the
                // channel and the text, and none of that can be recovered from
                // an id nothing recorded. Sending it with a zero guid would
                // report nobody, which is worse than not sending - so this
                // takes the click and does nothing, and the popup closes.
                // Report a chat line as spam. The unit menu offers it on a
                // right-click of a name in chat and hands back the line id from
                // the player link; the popup that confirms it calls this with
                // the same id.
                //
                // The report itself was already built - CMSG_COMPLAIN, which
                // this server has a real handler for - and reachable only from
                // this client's own window, because every chat line carried the
                // id zero and CanComplainChat is asked about that id before the
                // entry is shown at all.
                // ComplainChat(lineID), (name) or (name, text) (0x0050ed00):
                // the same line lookup CanComplainChat makes (0x004fb300).
                {"ComplainChat", [](lua_State* L) -> int {
            std::string name, text;
            uint32_t lineId = 0;
            if (lua_isnumber(L, 1)) {
                lineId = static_cast<uint32_t>(std::llround(lua_tonumber(L, 1)));
            } else if (lua_isstring(L, 1)) {
                name = lua_tostring(L, 1);
                if (lua_isstring(L, 2)) text = lua_tostring(L, 2);
            } else {
                return luaL_error(L, "Usage: ComplainChat(lineID) or ComplainChat(name) or ComplainChat(name, text)");
            }
            auto* gh = getGameHandler(L);
            if (!gh || (lineId == 0 && name.empty())) return 0;
            gh->complainChat(name, text, lineId);
            return 0;
        }},
                // The petition *vendor* - the guild master or arena
                // registrar offering a charter - as opposed to the charter
                // itself, which ClosePetition above shuts. 0x005a24f0 lets
                // go of the arena registrar only (0x00c0f7c8) and says
                // PETITION_VENDOR_CLOSED; the guild registrar's window is
                // CloseGuildRegistrar's.
                {"ClosePetitionVendor", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->closeRegistrarWindow(false);
            return 0;
        }},
                // HasFilledPetition() (0x005a2820 -> 0x006dd680 with no team
                // size): whether the player carries an arena charter, the
                // backpack walked first and then the worn bags, said nothing
                // either way. A guild charter does not count. The client tells charters apart by the petition
                // query's type; here they are told apart by their fixed item
                // ids, the 2v2, 3v3 and 5v5 charters.
                {"HasFilledPetition", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const bool carrying = gh && carriedCharterGuid(gh, {23560, 23561, 23562}) != 0;
            luaPushOneOrNil(L, carrying ? 1 : 0);
            return 1;
        }},
                // TurnInGuildCharter() (0x0059a1c0 -> 0x006dd3a0): the first
                // guild charter carried - backpack, then bags - is turned in
                // (CMSG_TURN_IN_PETITION with its guid); with none,
                // ERR_NO_GUILD_CHARTER.
                {"TurnInGuildCharter", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            if (const uint64_t guid = carriedCharterGuid(gh, {5863}); guid != 0) {
                gh->turnInPetition(guid);
            } else {
                gh->playGameErrorSound("ERR_NO_GUILD_CHARTER");
                gh->addUIError(game::interfaceString("ERR_NO_GUILD_CHARTER", "You don't have a guild charter."));
            }
            return 0;
        }},
                // The guild bank tab dialog picks from the same icons under a
                // name of its own.
                {"GetNumMacroItemIcons", lua_GetNumMacroItemIcons},
                {"GetMacroItemIconInfo", lua_GetMacroItemIconInfo},
                {"NewGMTicket",         lua_NewGMTicket},
                {"DeleteGMTicket",      lua_DeleteGMTicket},
                // The long-form guild information, which is a different field
                // from the message of the day and has its own opcode. The
                // roster already carries the current text.
                {"GetGuildInfoText", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return luaReturnNil(L);
            lua_pushstring(L, gh->getGuildRoster().guildInfo.c_str());
            return 1;
        }},
                {"SetGuildInfoText", [](lua_State* L) -> int {
            // 0x005cb820
            if (!lua_isstring(L, 1))
                return luaL_error(L, "Usage: SetGuildInfoText(text)");
            auto* gh = getGameHandler(L);
            const char* text = luaL_optstring(L, 1, "");
            // Taken as 0x005cb820 takes it, 0x007e1830(text, buf, 0x1f5,
            // 0x7d4, 0): every '|' left out, cut where its 501st character
            // starts, line breaks kept.
            if (gh && text) gh->setGuildInfoText(game::clientTextCopy(text, 0x1f5, 0x7d4, false));
            return 0;
        }},
                // Whether the roster lists members who are offline. A display
                // choice the client does not keep, and the roster it is given
                // holds everyone either way - so the list shows them, which is
                // what answering true says.
                {"GetGuildRosterShowOffline", [](lua_State* L) -> int {
            luaPushOneOrNil(L, guildShowOffline() ? 1 : 0);
            return 1;
        }},
                {"SetGuildRosterShowOffline", [](lua_State* L) -> int {
            // No argument shows them; 0 and "0" hide (0x005ca1b0). It writes
            // the guildShowOffline CVar ("%d", 0x00766940 - no CVAR_UPDATE);
            // the CVar's setter (0x00512730 -> 0x005ca870, see
            // guildShowOfflineCVarSet) does the rest.
            const bool show = luaClientSwitchArg(L, 1, true);
            setCVarFromConsole(L, "guildShowOffline", show ? "1" : "0");
            return 0;
        }},
                // SortWho(field) - name, zone, guild, race, level, class or
                // group, from a column header or the sort dropdown. Same
                // contract as SortGuildRoster: the same field twice reverses.
                {"SortWho", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: SortWho(\"type\")");   // 0x006b4eb0
            // The key without case, an unknown one as "name". The first key
            // asked again turns round; another moves to the front with the
            // direction it had. The list redraws at once (WHO_LIST_UPDATE).
            std::string field = lua_tostring(L, 1);
            toLowerInPlace(field);
            WhoKey key = WhoKey::Name;
            if (field == "level") key = WhoKey::Level;
            else if (field == "class") key = WhoKey::Class;
            else if (field == "group") key = WhoKey::Group;
            else if (field == "race") key = WhoKey::Race;
            else if (field == "zone") key = WhoKey::Zone;
            else if (field == "guild") key = WhoKey::Guild;
            auto& keys = whoSortKeys();
            const auto at = std::find_if(keys.begin(), keys.end(), [key](const WhoSortKey& k) { return k.key == key; });
            if (at == keys.begin()) keys.front().reverse = !keys.front().reverse;
            else if (at != keys.end()) std::rotate(keys.begin(), at, at + 1);
            if (auto* gh = getGameHandler(L)) gh->fireAddonEvent("WHO_LIST_UPDATE", {});
            return 0;
        }},
                // Voice again: nothing can be muted, so nothing is added to the
                // list and there is no list to update.
                // The last two the social frame reaches for, both belonging to
                // systems this server has no counterpart to: Battle.net
                // presence, and picking which voice channel is live.
                {"GetAutoCompletePresenceID", [](lua_State* L) -> int {
                    if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GetAutoCompletePresenceID(\"name\")");   // 0x0057b500
                    return luaReturnNil(L);
                }},
                // SetActiveVoiceChannelBySessionID(id) (0x007db280): an id
                // under 1 leaves the active voice channel and answers 1; with
                // no voice sessions any other is nil.
                {"SetActiveVoiceChannelBySessionID", [](lua_State* L) -> int {
            if (lua_isnumber(L, 1) && luaToClientInt(L, 1) < 1) { lua_pushnumber(L, 1); return 1; }
            lua_pushnil(L);
            return 1;
        }},
                // AddMute(name) - 0x006b6c30, which hands the argument to
                // 0x006b62c0. That walks the client's mute array and asks the
                // realm by NAME (CMSG_ADD_VOICE_IGNORE, 0x3db) only for a name
                // the walk ran past; a name already on the list gets
                // ERR_VOICE_IGNORE_ALREADY_S and no request at all. The list
                // itself changes on the next contact list, so nothing here
                // answers and nothing here changes.
                {"AddMute", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* name = lua_tostring(L, 1);   // nil: nothing (0x006b6c30)
            if (gh && name) gh->addVoiceIgnore(name);
            return 0;
        }},
                // MutedList_Update() is not a client binding at all: the name
                // is in the 12340 binary nowhere (not in its strings, and no
                // entry in any method table), because in the interface the
                // client was shipped with it is a Lua function - the one that
                // fills the squelch frame's rows of muted names. This tree has
                // no SquelchFrame anywhere and draws the ignore list itself
                // (friendsframe.lua:451 reads the count, :541 the names), yet
                // friendsframe.lua:1341 still calls the old name from
                // FriendsFrameMuteButton_OnClick. Nothing here has a list to
                // fill, and without a binding the press would raise - visibly
                // so now, since an error a script raises goes to the handler
                // the interface installs.
                {"MutedList_Update", [](lua_State* L) -> int { (void)L; return 0; }},

                // ---- Guild rank permissions ----
                //
                // SMSG_GUILD_ROSTER carries a rights bitmask per rank and names
                // which rank each member holds. Both were already parsed and
                // stored; nothing read them, so every one of these answered
                // through the missing-API fallback and the guild panel offered
                // actions the player may not have.
                //
                // The bits are the server's own: invite 0x10, remove 0x20,
                // promote 0x80, demote 0x100, set MOTD 0x1000, edit public note
                // 0x2000, view officer note 0x4000, edit officer note 0x8000.
                {"CanGuildInvite",      [](lua_State* L) -> int { return luaGuildRight(L, 0x00000010u); }},
                {"CanGuildRemove",      [](lua_State* L) -> int { return luaGuildRight(L, 0x00000020u); }},
                {"CanGuildPromote",     [](lua_State* L) -> int { return luaGuildRight(L, 0x00000080u); }},
                {"CanGuildDemote",      [](lua_State* L) -> int { return luaGuildRight(L, 0x00000100u); }},
                {"CanEditMOTD",         [](lua_State* L) -> int { return luaGuildRight(L, 0x00001000u); }},
                {"CanEditPublicNote",   [](lua_State* L) -> int { return luaGuildRight(L, 0x00002000u); }},
                {"CanViewOfficerNote",  [](lua_State* L) -> int { return luaGuildRight(L, 0x00004000u); }},
                {"CanEditOfficerNote",  [](lua_State* L) -> int { return luaGuildRight(L, 0x00008000u); }},
                {"CanEditGuildInfo",    [](lua_State* L) -> int { return luaGuildRight(L, 0x00010000u); }},

                // GetGuildRosterLastOnline(index) → how long since that member
                // was last seen, as years, months, days, hours.
                {"GetGuildRosterLastOnline", [](lua_State* L) -> int {
            // 0x005cabb0
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: GetGuildRosterLastOnline(index)");
            auto* gh = getGameHandler(L);
            const int idx = static_cast<int>(luaL_optnumber(L, 1, 0));
            // Out of range, or a member online now: four nils (0x005cabb0).
            const auto none = [L]() { for (int i = 0; i < 4; ++i) lua_pushnil(L); return 4; };
            if (!gh || idx < 1) return none();
            const auto view = guildRosterView(gh);
            if (idx > static_cast<int>(view.size())) return none();
            if (view[static_cast<size_t>(idx) - 1]->online) return none();
            // The roster reports it in days, fractionally.
            const float days = view[static_cast<size_t>(idx) - 1]->lastOnline;
            const int totalDays = static_cast<int>(days);
            lua_pushnumber(L, totalDays / 365);          // years
            lua_pushnumber(L, (totalDays % 365) / 30);   // months
            lua_pushnumber(L, (totalDays % 365) % 30);   // days
            lua_pushnumber(L, static_cast<int>((days - totalDays) * 24.0f)); // hours
            return 4;
        }},
                // GetGuildEventInfo is registered once, further up, with the
                // implementation that reads the log. A second entry here
                // answered nil and, being later, won - so the reader above it
                // could never run and the tab was empty whatever arrived. The
                // note that stood here said the request is never made, which
                // was true of the request and not of the reader.
                // UnitIsSameServer("unit","otherUnit") (0x00612670) answers
                // **nil or true and never false** - the interface reads the nil
                // as "another server" and writes the name as "Name-Realm". The
                // two arguments are unit tokens compared case-blindly
                // (0x0076e780 is _strnicmp); equal tokens are true. Otherwise
                // each token resolves to a guid (0x0060c1c0 - a guid, not a
                // realm part of one, contra the note that stood here) and equal
                // guids are true. Different guids go to the guid-keyed name
                // cache (0x0067d770), and the pair is same-server only when both
                // records exist and their strings at +0x34 compare equal
                // case-sensitively (0x0076e760 is _strncmp, unlike the token
                // compare above). That string is the server name, and not by
                // inference: UnitName (0x0060e740) returns `record + 0x34` as its
                // **second** value, which is the "Name-Realm" half the two call
                // sites below then compare against this answer. A record whose
                // string there is empty counts as no record, which is why one
                // realm answers true for everyone this client can name - the
                // player's own second return is nil outright - and a known server
                // that does not match answers nil. Which of the two answers is
                // asked for is decided by that same field, and here it is never
                // set: UnitName above pushes the nil second value for every unit
                // it can name, and the only other way the menu's `server` gets a
                // value is a name split as "Name-Server" off a typed string
                // (unitpopup.lua:196-202) - and that path has no `unit` at all, so
                // the `not unit` test in front of this one answers first.
                {"UnitIsSameServer", [](lua_State* L) -> int { luaPushOneOrNil(L, 1); return 1; }},
                // Recruit-a-Friend summoning: the summon half of the feature
                // CanGrantLevel was adjudicated against above, and each row here
                // is what the reference client already does on a realm that never
                // taught it the summon spell.
                //
                // CanSummonFriend (0x0051d2b0) turns its one unit token into a
                // guid (0x0060c1c0) and asks 0x006d7630, pushing 1.0 when that
                // answers 0 and nothing at all otherwise - never false.
                // 0x006d7630 answers in this order: no guid (8); the linked test
                // behind IsReferAFriendLinked failing (1); a guid in neither the
                // party (0x0052c680) nor the raid roster (0x005726f0) (9); then
                // off whatever record the guid has - a party slot's stats record
                // (0x0052bee0) or a raid one (0x005727b0), or the unit's own
                // fields when it is a player in sight - offline (record +0x8
                // bit 0 clear; 13, records only), level 61 or over
                // (row +0x18 as a word, UNIT_FIELD_LEVEL at blob +0xc0 for a
                // player; 10), and a summon cooldown still running (11). The leg
                // that answers here is the second, and it is one bit:
                // UNIT_DYNAMIC_FLAGS 0x40, the same read IsReferAFriendLinked now
                // makes in lua_unit_api.cpp, which no realm of this client's asks
                // for. So nil rather than the flat false that stood here: same
                // truthiness, and the shape the client pushes.
                //
                // SummonFriend (0x00523260) re-asks that gate. A refusal other
                // than 9 or 13 is said on the spot by 0x005219e0, which picks the
                // line out of the same ERR_REFER_A_FRIEND_* table this repository
                // already carries for the server's SMSG_REFER_A_FRIEND_FAILURE;
                // 9 and 13 ask the guid-keyed name cache (0x0067d770) first and
                // say it once the name arrives. Neither is reachable through the
                // UI here in any case - unitpopup.lua:787 hides both menu entries
                // unless IsReferAFriendLinked answers.
                //
                // A clean answer casts a spell: the summonee is made the target
                // (0x00518dc0) if they are not already, DAT_00be7d88 is cast at
                // them (0x0080da40 -> 0x0080cce0), and the target is put back.
                // DAT_00be7d88 is no constant, and nothing in the client names
                // it: it is the id of whichever spell the client was *taught*,
                // recorded in the SMSG_LEARNED_SPELL path (handler 0x006e7d60 ->
                // 0x006e7b00 -> 0x00542030) for a row carrying 0x98 in one
                // particular column of the spell record, read at offset 0x11c
                // there and again by the cooldown query 0x00807980, which refuses
                // a spell carrying 0x4e or 0x2f in it, while 0x006e7b00 compares
                // the same column against 0x28, 0x3c, 0x65 and 0x9b - a column of
                // effect ids, whose name the binary never states. Nothing else
                // writes the global, so where no such spell is taught the id stays
                // 0, 0x0080cce0 fails to fetch the row of spell 0 and returns
                // without writing a packet: the no-op this row is, packet for
                // packet. GetSummonFriendCooldown reads its numbers for that same
                // id out of the same store the gate's cooldown leg asks
                // (0x00809000, store 0), so all three names hang off one spell the
                // realm would have to supply - see lua_system_api.cpp.
                //
                // T514: both ask GameHandler::referAFriendSummonCheck, whose
                // link test is the whole of 0x006d7590 (object flag, party/raid
                // stats record status 0x100, friend row status 0x08) and whose
                // records are the party slots' and the raid's (0x0052bee0,
                // 0x005727b0 - not the guild's): offline 13, record level 10.
                {"CanSummonFriend", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* unit = luaL_optstring(L, 1, "");
            const uint64_t guid = gh ? resolveUnitGuid(gh, lowered(unit)) : 0;
            if (gh && gh->getEntityManager().getEntity(gh->getPlayerGuid()) &&
                gh->referAFriendSummonCheck(guid) == 0)
                lua_pushnumber(L, 1.0);
            else
                lua_pushnil(L);
            return 1;
        }},
                // SummonFriend (0x00523260) - GameHandler::summonFriend: a
                // refusal said (9 and 13 with the name, once known); a clean one
                // sends CMSG_SET_SELECTION for the friend when it is not the
                // target (0x00518dc0 - the target itself stays), casts the
                // summon spell (0x0080da40 - none taught: nothing) and sends the
                // selection back.
                {"SummonFriend", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const char* unit = luaL_optstring(L, 1, "");
            gh->summonFriend(resolveUnitGuid(gh, lowered(unit)));
            return 0;
        }},
                // The voice mute list, which is the third list SMSG_CONTACT_LIST
                // fills (mask bit 0x4) and which the friends panel's mute tab
                // reads exactly like the ignore tab.
                //
                // GetSelectedMute (0x006b4a40) answers the selected row's
                // position in the sorted list, or 0 - the client's lookup answers
                // -1 for "no GUID stored, or that GUID is no longer a row" and
                // the binding adds one to whatever it gets.
                {"GetSelectedMute", [](lua_State* L) -> int {
            const uint64_t want = selectedMuteGuid();
            int answer = 0;
            if (want != 0) {
                const auto rows = mutedRows(getGameHandler(L));
                for (size_t i = 0; i < rows.size(); ++i) {
                    if (rows[i]->guid != want) continue;
                    answer = static_cast<int>(i) + 1;
                    break;
                }
            }
            lua_pushnumber(L, answer);
            return 1;
        }},
                // SetSelectedMute(index) (0x006b4950) stores that row's GUID, and
                // an index off either end of the array stores nothing at all -
                // which is why the next GetSelectedMute reads 0 rather than
                // keeping the row that was selected before.
                {"SetSelectedMute", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetSelectedMute(index)");   // 0x006b4950
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            selectedMuteGuid() = 0;
            if (index >= 1 && index <= 50) {
                const auto rows = mutedRows(getGameHandler(L));
                if (index - 1 < static_cast<int>(rows.size()))
                    selectedMuteGuid() = rows[index - 1]->guid;
            }
            return 0;
        }},
                // GetNumMutes (0x006b45c0) - however many rows the client's mute
                // array holds, and always a number: the row count is what an
                // empty store answers too. The mute tab's own update opens with
                // it, next to GetNumIgnores and the Battle.net blocked count.
                {"GetNumMutes", [](lua_State* L) -> int {
            lua_pushnumber(L, static_cast<lua_Number>(mutedRows(getGameHandler(L)).size()));
            return 1;
        }},
                {"GetMuteName",     lua_GetMuteName},
                // DelMute(name) - 0x006b7da0 → 0x006b7120, the same walk in the
                // other direction. It can only ask by GUID (0x3dc), because the
                // row it found is the only place this client ever had one.
                {"DelMute", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* name = lua_tostring(L, 1);   // nil: nothing (0x006b7da0)
            if (gh && name) gh->removeVoiceIgnore(name);
            return 0;
        }},
                // GetGuildBankTabPermissions(tab) → canView, canDeposit,
                //   canUpdateText, withdrawPerDay, for the rank being edited
                // (0x005cb560): 1 or nil for the bits view 0x01, deposit 0x02,
                // update text 0x04, then the items a day - off that rank's
                // row, which the roster and MSG_GUILD_PERMISSIONS fill. A tab
                // past six, or a rank with no row, has neither: nil, nil, nil, 0.
                {"GetGuildBankTabPermissions", [](lua_State* L) -> int {
            // T490: the client's usage line, not luaL's.
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetGuildBankTabPermissions(tab)");
            auto* gh = getGameHandler(L);
            const int tab = static_cast<int>(std::lround(luaL_checknumber(L, 1))) - 1;
            uint32_t flags = 0;
            int32_t perDay = 0;
            if (gh && tab >= 0 && tab < 6) {
                const int sel = gh->getSelectedGuildRank();
                if (const auto* rank = sel >= 1 ? gh->getGuildRankRow(static_cast<uint32_t>(sel) - 1) : nullptr) {
                    flags = rank->bankTabRights[static_cast<size_t>(tab)];
                    perDay = static_cast<int32_t>(rank->bankTabSlotsPerDay[static_cast<size_t>(tab)]);
                }
            }
            for (const uint32_t bit : {0x01u, 0x02u, 0x04u}) {
                if (flags & bit) lua_pushnumber(L, 1); else lua_pushnil(L);
            }
            lua_pushnumber(L, perDay);
            return 4;
        }},
                // GetGuildBankWithdrawLimit() → the edited rank's gold a day,
                // in gold: the row holds copper and is divided by 10000, -1
                // (no limit) left as it is (0x005cb700).
                {"GetGuildBankWithdrawLimit",  [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            int32_t limit = 0;
            if (gh) {
                const int sel = gh->getSelectedGuildRank();
                if (const auto* rank = sel >= 1 ? gh->getGuildRankRow(static_cast<uint32_t>(sel) - 1) : nullptr)
                    limit = static_cast<int32_t>(rank->goldLimit);
            }
            if (limit >= 0) limit /= 10000;
            lua_pushnumber(L, limit);
            return 1;
        }},
                // The three that stage the bank half of a rank edit. Bits are
                // view 0x01, deposit 0x02, update text 0x04 - the same the
                // roster reports.
                {"SetGuildBankTabPermissions", [](lua_State* L) -> int {
            // 0x005cb470
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: SetGuildTabPermissions(tab, index, enabled)");
            auto* gh = getGameHandler(L);
            const int tab  = static_cast<int>(luaL_optnumber(L, 1, 0));
            const int perm = static_cast<int>(luaL_optnumber(L, 2, 0));
            const bool on  = luaClientSwitchArg(L, 3, false);   // 0 is off
            if (!gh || tab < 1 || tab > 6 || perm < 1 || perm > 3) return 0;
            const uint32_t bit = 1u << (perm - 1);
            auto& p = gh->pendingGuildRankRef();
            if (on) p.tabRights[static_cast<size_t>(tab) - 1] |= bit;
            else    p.tabRights[static_cast<size_t>(tab) - 1] &= ~bit;
            return 0;
        }},
                {"SetGuildBankTabWithdraw", [](lua_State* L) -> int {
            // 0x005cb760
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: SetGuildBankTabWithdraw(tab, amount)");
            auto* gh = getGameHandler(L);
            const int tab = static_cast<int>(luaL_optnumber(L, 1, 0));
            // At most 100000 (0x005cb760).
            const auto n  = std::min<uint32_t>(static_cast<uint32_t>(luaL_optnumber(L, 2, 0)), 100000u);
            if (!gh || tab < 1 || tab > 6) return 0;
            gh->pendingGuildRankRef().tabSlots[static_cast<size_t>(tab) - 1] = n;
            return 0;
        }},
                // SetGuildBankWithdrawLimit(gold) - the edited rank's gold a
                // day, in gold and at most 1000000000; GuildControlSaveRank
                // sends it times 10000 (0x005cb6a0, 0x005cb170).
                {"SetGuildBankWithdrawLimit", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const auto gold = static_cast<uint32_t>(static_cast<int64_t>(luaL_checknumber(L, 1)));
            if (gh) gh->pendingGuildRankRef().goldLimit = std::min<uint32_t>(gold, 1000000000u);
            return 0;
        }},

                // ---- Mail: invoices, stationery, and the spam report ----
                //
                // GetInboxInvoiceInfo(index) (0x0056e9b0) → invoiceType,
                //   itemName, playerName, bid, buyout, deposit, consignment,
                //   moneyDelay, etaHour, etaMin; for a letter that is none nil
                //   three times and four zeros.
                {"GetInboxInvoiceInfo", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetInboxInvoiceInfo(index)");
            auto* gh = getGameHandler(L);
            const int index = luaToClientInt(L, 1);
            const auto none = [L] {
                for (int i = 0; i < 3; ++i) lua_pushnil(L);
                for (int i = 0; i < 4; ++i) lua_pushnumber(L, 0);
                return 7;
            };
            if (!gh || index < 1 || index > static_cast<int>(gh->getMailInbox().size())) return none();
            const auto& mail = gh->getMailInbox()[static_cast<size_t>(index) - 1];
            game::AuctionMailSubject subject;
            game::AuctionMailInvoice invoice;
            const bool parsed = game::parseAuctionMailSubject(mail.subject, subject);
            const auto* info = parsed ? gh->getItemInfo(subject.itemEntry) : nullptr;
            if (mail.body.empty() || !game::mail_text::isInvoice(mail, info != nullptr) ||
                !game::parseAuctionMailBody(mail.body, invoice))
                return none();
            // Which side of the sale the letter is decides the panel drawn.
            lua_pushstring(L, game::mail_text::invoiceType(subject.response));
            lua_pushstring(L, info->name.c_str());
            // The other party's name, "" until it is known - not nil, which
            // would keep FrameXML's panel shut.
            std::string other = gh->lookupName(invoice.ownerGuid);
            if (other.empty() && invoice.ownerGuid != 0)
                gh->askNameThen(invoice.ownerGuid, "mail invoice", [gh](bool found, const std::string&) {
                    if (found) gh->fireAddonEvent("MAIL_INBOX_UPDATE", {});
                });
            lua_pushstring(L, other.c_str());
            lua_pushnumber(L, invoice.bid);
            lua_pushnumber(L, invoice.buyout);
            lua_pushnumber(L, invoice.deposit);
            lua_pushnumber(L, invoice.consignment);
            lua_pushnumber(L, invoice.moneyDelay);
            const game::WowDate eta = game::unpackWowPackedTime(invoice.eta);
            lua_pushnumber(L, eta.hour);
            lua_pushnumber(L, eta.minute);
            return 10;
        }},
                // Stationery is the paper a letter is written on, and the list
                // of them is Stationery.dbc itself: the row whose flag bit 0
                // says a letter needs no bought paper, plus every row whose item
                // the player is carrying. That is the client's rule, not one
                // invented here (0x0056fc80 asks its own inventory counts -
                // 0x00754a20 - for each of the table's seven rows, and keeps the
                // ones that answer). Which rows a player sees is therefore what
                // they have bought, and the popup is the only place most of
                // those items are ever named, so reading the list also asks the
                // server for the templates. See InventoryHandler::
                // stationeryOptions for the whole thing in one place.
                //
                // GetStationeryInfo(index) → name, texture, cost, as
                // mailframe.lua unpacks them: the row's label, the icon its
                // popup button draws, and a price or nil.
                // The client's own version of the triple is two strings and a
                // number (0x0056df80), the second built as "%s%s%s" from a
                // StringLookups value, a backslash or nothing, and an item-name
                // getter - an icon path - so the label is the item's name and
                // the texture the item's icon; the table's art column is only
                // the letter background (GetSelectedStationeryTexture). The
                // price is nil for a paper already in the bags,
                // which the frame draws with no price at all, and the vendor's
                // buy price otherwise - a number this client used to read off
                // the item query and drop on the floor.
                {"GetStationeryInfo", [](lua_State* L) -> int {
                    auto* gh = getGameHandler(L);
                    auto* inv = gh ? gh->getInventoryHandler() : nullptr;
                    const uint32_t index = static_cast<uint32_t>(luaL_optnumber(L, 1, 0));
                    if (!inv || index < 1) return luaReturnNil(L);
                    const auto& options = inv->stationeryOptions();
                    if (index > options.size()) return luaReturnNil(L);
                    const auto& row = options[index - 1];
                    lua_pushstring(L, row.name.c_str());
                    // The popup draws this as the row's icon (mailframe.lua:1037,
                    // StationeryPopupButtonNIcon:SetTexture), so it is the paper's
                    // item icon (0x0056e520) - not the art name, which only the
                    // letter background pastes into STATIONERY_PATH.
                    const auto* item = row.itemId ? gh->getItemInfo(row.itemId) : nullptr;
                    const std::string icon = item && item->displayInfoId
                        ? gh->getItemIconPath(item->displayInfoId) : std::string();
                    if (!icon.empty()) lua_pushstring(L, icon.c_str());
                    else               lua_pushnil(L);
                    if (row.hasCost) lua_pushnumber(L, row.cost);
                    else             lua_pushnil(L);                 // free
                    return 3;
                }},
                // Guarded with `if ( texture )` before being pasted into a path,
                // so nil leaves the paper that is already up rather than
                // building a texture name out of nothing. The chosen id is
                // looked up in the table and not in the offered list, as the
                // client does (0x0056e170): a paper stays chosen after the last
                // one of it leaves the bags.
                {"GetSelectedStationeryTexture", [](lua_State* L) -> int {
                    auto* gh = getGameHandler(L);
                    auto* inv = gh ? gh->getInventoryHandler() : nullptr;
                    if (!inv) return luaReturnNil(L);
                    const auto art = inv->stationeryArt(inv->selectedStationery());
                    if (!art || art->empty()) return luaReturnNil(L);
                    lua_pushstring(L, art->c_str());
                    return 1;
                }},
                // The frame keeps its own highlighted index and hands the choice
                // here; what lands on this side is the Stationery.dbc id the
                // send packet carries, which is the part the realm remembers.
                // Out of range clears it, which is what the client's
                // SelectStationery does (0x0056e0e0) and what puts the Send
                // button back under the three-check gate.
                {"SelectStationery", [](lua_State* L) -> int {
                    // 0x0056e0e0 (T490): a number or the usage line.
                    if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SelectStationery(index)");
                    auto* gh = getGameHandler(L);
                    if (auto* inv = gh ? gh->getInventoryHandler() : nullptr)
                        inv->selectStationery(static_cast<uint32_t>(luaL_optnumber(L, 1, 0)));
                    return 0;
                }},
                // CanComplainInboxItem(index) - whether this letter can be
                // reported as spam, which is the whole of what puts the Report
                // Spam button under an open letter: mailframe.lua's
                // OpenMail_Update enables and shows OpenMailReportSpamButton on
                // this call alone, and hides it on a false answer.
                //
                // Answered as the client answers it (0x005713c0): the number 1,
                // or false - and false for an index the inbox does not have, and
                // for no player at all, where the reference's own cast to the
                // player comes back null and its predicate stops right there.
                {"CanComplainInboxItem", [](lua_State* L) -> int {
                    auto* gh = getGameHandler(L);
                    const int index = static_cast<int>(luaL_optnumber(L, 1, 0)) - 1;
                    bool can = false;
                    if (gh) {
                        const auto& inbox = gh->getMailInbox();
                        if (index >= 0 && index < static_cast<int>(inbox.size()))
                            can = mailIsComplainable(gh, inbox[index]);
                    }
                    if (can) lua_pushnumber(L, 1); else luaPushOneOrNil(L, 0);
                    return 1;
                }},
                // Turning a letter into a keepable item. Called from the mail
                // frame's XML rather than its Lua, which is why a scan of the
                // Lua alone never reported it.
                {"TakeInboxTextItem", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: TakeInboxTextItem(index)");   // 0x0056eef0
            // By the letter's own id, of a letter that has a text not taken yet.
            auto* gh = getGameHandler(L);
            const int index = luaToClientInt(L, 1);
            if (!gh || index < 1 || index > static_cast<int>(gh->getMailInbox().size())) return 0;
            const auto& mail = gh->getMailInbox()[static_cast<size_t>(index) - 1];
            if ((!mail.body.empty() || mail.mailTemplateId != 0) &&
                (mail.flags & game::mail_text::kFlagTextTaken) == 0)
                gh->takeInboxTextItem(mail.messageId);
            return 0;
        }},
                // SetSendMailShowing(showing) - the send-mail tab is open, or
                // is not.
                //
                // This client does hold a draft: the letter's attachments live
                // on its side, and clicking an item in a bag attaches it only
                // while the compose frame is up. Discarding this left that flag
                // false for as long as FrameXML owned the mail window, so a
                // click on a bag item went to the branch below it and used the
                // item instead - the food got eaten rather than posted.
                {"SetSendMailShowing", [](lua_State* L) -> int {
                    if (lua_type(L, 1) != LUA_TBOOLEAN) return luaL_error(L, "Usage: SetSendMailShowing(bool)");   // 0x0056d570
                    auto* gh = getGameHandler(L);
                    if (gh) gh->setMailComposeShowing(lua_toboolean(L, 1) != 0);
                    return 0;
                }},

                // ---- The help frame's GM requests ----
                //
                // There is no GM to reach: tickets are submitted through
                // NewGMTicket, and these three are the paths beside it - asking
                // for a lag report, saying an answer did not help, and polling
                // whether a GM is available. Answered rather than left missing
                // because the help frame calls the last one from its OnLoad.
                // Stuck() - the help frame's "I'm stuck" button.
                //
                // In WoW this casts the Stuck spell, which the server answers
                // by moving the character to a graveyard. Cast rather than
                // stubbed, because the button hides the help frame straight
                // after and a no-op would look like the request was made.
                {"Stuck", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // 0x00510410 -> 0x0080da40: the cast asks the taint check.
            if (gh && !spellCastAllowed(L, gh, 7355)) return 0;
            if (gh) gh->castSpell(7355);
            return 0;
        }},
                // GMReportLag(type) - the help frame's /lagro (helpframe.lua:455).
                // 0x005acf30 sends CMSG_GM_REPORT_LAG (0x502): the type one
                // below what Lua passes, the map (+0xcc), then the position
                // the player object's vtable slot 0x2c gives.
                {"GMReportLag", [](lua_State* L) -> int {
            // 0x005ad020
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: GMReportLag(number)");
            if (auto* gh = getGameHandler(L)) gh->reportLag(static_cast<uint32_t>(luaToClientInt(L, 1) - 1));
            return 0;
        }},
                // GMResponseNeedMoreHelp(ticketDescription) - the button under
                // a GM's answer that says the answer did not settle it.
                //
                // Not a different request: 0x005ad150 calls the same sender as
                // NewGMTicket with its two choices fixed - asking for a reply,
                // and the "more help" byte set - and that byte is the only
                // thing on the wire between the two (opcode 0x205 either way).
                // Unbound, the button the help frame puts up did nothing at all:
                // the answer stayed answered and the ticket stayed closed.
                //
                // The reference refuses when no GM answer is in hand, which it
                // knows from a flag only SMSG_GMRESPONSE_RECEIVED sets; this
                // client fires that event and keeps no state from it, so the
                // request goes out whenever the button is pressed and the realm
                // decides. That is the same shape as NewGMTicket's own
                // already-open refusal - see ChatHandler::submitGmTicket.
                {"GMResponseNeedMoreHelp", [](lua_State* L) -> int {
            // 0x005ad150 (T490): a text or the usage line.
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GMResponseNeedMoreHelp(newTicketDescription)");
            auto* gh = getGameHandler(L);
            const char* text = luaL_optstring(L, 1, "");
            if (!taint::allowed(L, 0x11)) return 0;   // see NewGMTicket
            if (gh && text && *text) gh->submitGmTicket(text, true, true);
            return 0;
        }},
                // GetGMStatus() - ask whether the ticket queue is open.
                //
                // A request, not a getter: the answer comes back as
                // UPDATE_GM_STATUS. The help frame calls this from OnShow and
                // waits for the event, so a no-op here meant it waited forever
                // and kept whatever it was last told.
                {"GetGMStatus", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->requestGmSystemStatus();
            return 0;
        }},

                // ---- Guild rank editing ----
                // GuildControlGetNumRanks() - how many ranks the guild has.
                //
                // This answered zero, and every other verb in this block
                // worked. The panel builds its rank dropdown with
                // `for i = 1, GuildControlGetNumRanks()`, so the loop never ran
                // once: an empty dropdown, no rank to select, and therefore no
                // rank to edit, promote to or demote to. friendsframe also
                // takes `GuildControlGetNumRanks() - 1` as the lowest rank
                // index, which was minus one.
                //
                // Counted from the roster's ranks rather than the ten name
                // slots in the guild query, because that is where
                // GuildControlGetRankFlags reads rights from - a rank listed
                // here whose flags come back empty is worse than one not
                // listed. The query's names fill in before any roster has
                // arrived, and it pads to ten with empty strings, so those are
                // counted only up to the last one that has a name.
                {"GuildControlGetNumRanks", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return luaReturnZero(L);
            lua_pushnumber(L, static_cast<double>(guildRankCount(gh)));
            return 1;
        }},
                {"GuildControlGetRankName", [](lua_State* L) -> int {
            // 0x005ccc90
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: GuildControlGetRankName(index)");
            auto* gh = getGameHandler(L);
            // Rounded (0x005ccc90), and "" past the rank count (DAT_00c22ab8,
            // what GuildControlGetNumRanks answers): a deleted rank's name
            // stays in the cache entry and is not answered (T437).
            const int idx = static_cast<int>(std::lround(lua_tonumber(L, 1)));
            if (!gh || idx < 1 || idx > guildRankCount(gh)) { lua_pushstring(L, ""); return 1; }
            const auto& ranks = gh->getGuildRankNames();
            if (idx > static_cast<int>(ranks.size())) { lua_pushstring(L, ""); return 1; }
            lua_pushstring(L, ranks[static_cast<size_t>(idx) - 1].c_str());
            return 1;
        }},
                // GuildControlSetRank(index) - which rank the panel is editing.
                // Remembered rather than sent: GuildControlGetRankFlags below
                // takes no argument, so this is the only thing that says which
                // rank it is being asked about.
                {"GuildControlSetRank", [](lua_State* L) -> int {
            // 0x005ca260
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: GuildControlSetRank(rank)");
            auto* gh = getGameHandler(L);
            const int idx = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (gh && idx >= 1) gh->setSelectedGuildRank(idx);
            return 0;
        }},
                // GuildControlGetRankFlags() → one boolean per permission
                // checkbox, in the panel's order. See kGuildRankFlagBits for
                // what that order is and why it is not the mask's.
                //
                // All seventeen, because the consumer loops select('#', ...)
                // and finds each checkbox by counting: an answer thirteen long
                // never reaches boxes 15 and 16, the guild bank's repair and
                // withdraw-gold rights, and WithdrawGoldEditBox_Update enables
                // itself off their checked state. Stopping short does not leave
                // those two clear, it leaves them showing the previous rank's.
                {"GuildControlGetRankFlags", [](lua_State* L) -> int {
            // Always the full set, all nil without a rank (0x005cc3e0).
            auto* gh = getGameHandler(L);
            const int sel = gh ? gh->getSelectedGuildRank() : 0;
            const auto* rank = (gh && sel >= 1) ? gh->getGuildRankRow(static_cast<uint32_t>(sel) - 1) : nullptr;
            const uint32_t rights = rank ? rank->rights : 0u;
            for (uint32_t bit : kGuildRankFlagBits) luaPushOneOrNil(L, (rights & bit) ? 1 : 0);
            return static_cast<int>(kGuildRankFlagCount);
        }},
                // CONFIRM_BUY_GUILDBANK_TAB's accept, from the guild bank's
                // "purchase tab" button. Same story: the packet builder and
                // the handler verb were both here already.
                {"BuyGuildBankTab", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->buyGuildBankTab();
            return 0;
        }},
                // CONFIRM_GUILD_DISBAND's accept. The verb has existed the
                // whole time; nothing named it.
                {"GuildDisband", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->disbandGuild();
            return 0;
        }},
                // GuildControlAddRank(name) (0x005cb330): a non-empty name is
                // taken as 0x007e1830(name, buf, 16, 64, 1) takes it (no '|',
                // one line, cut at the 16th character) and CMSG_GUILD_ADD_RANK
                // goes only while the guild has fewer than ten ranks
                // (DAT_00c22ab8).
                {"GuildControlAddRank", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1))
                return luaL_error(L, "Usage: GuildControlAddRank(name)");
            auto* gh = getGameHandler(L);
            const char* name = luaL_optstring(L, 1, "");
            if (gh && name && *name && guildRankCount(gh) < 10)
                gh->addGuildRank(game::clientTextCopy(name, 0x10, 0x40, true));
            return 0;
        }},
                // GuildControlDelRank() (0x005cb3f0): CMSG_GUILD_DEL_RANK only
                // while the guild has more than five ranks.
                {"GuildControlDelRank", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh && guildRankCount(gh) > 5) gh->delGuildRank();
            return 0;
        }},
                // GuildControlSetRankFlag(checkboxIndex, checked) - stage one
                // permission. Called from the checkbox's own OnClick in the
                // XML, which is why it never appeared in a scan of the Lua.
                //
                // Same order as GuildControlGetRankFlags reads them, off the
                // same table, and for the same reason: the panel's order is not
                // the bit order.
                {"GuildControlSetRankFlag", [](lua_State* L) -> int {
            // 0x005ca2b0
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: GuildControlSetRankFlag(index, enabled)");
            auto* gh = getGameHandler(L);
            const int idx = static_cast<int>(luaL_optnumber(L, 1, 0));
            const bool on = luaClientSwitchArg(L, 2, false);   // 0 is off
            if (!gh || idx < 1 || idx > static_cast<int>(kGuildRankFlagCount)) return 0;
            const uint32_t bit = kGuildRankFlagBits[static_cast<size_t>(idx) - 1];
            // Slot 14 has no bit to set. Nothing calls it - the checkbox that
            // would is not in the frame - but a zero bit here would clear
            // nothing on the way in and revoke nothing on the way out, so the
            // early return keeps that accident from ever being silent.
            if (bit == 0) return 0;
            auto& p = gh->pendingGuildRankRef();
            if (on) p.rights |= bit; else p.rights &= ~bit;
            return 0;
        }},
                // GuildControlSaveRank(name) - commit the staged rank.
                //
                // One packet rewrites the rank whole: rights, name, gold per
                // day and all six bank tabs. A field left at zero is not
                // "unchanged", it is revoked - which is why the staging copy is
                // seeded from the rank as it stands when the panel selects it,
                // and only what the panel edits moves.
                //
                // 0x005cb170: the name taken as GuildControlAddRank takes it,
                // and the packet only for a rank the guild has (the edited
                // index below DAT_00c22ab8).
                {"GuildControlSaveRank", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* name = luaL_optstring(L, 1, "");
            if (gh && name && *name && gh->getSelectedGuildRank() <= guildRankCount(gh))
                gh->saveGuildRank(game::clientTextCopy(name, 0x10, 0x40, true));
            return 0;
        }},
                // JoinPermanentChannel(name, password, frameId, permanent)
                //   → zoneChannel, channelName
                //
                // The same join as JoinChannelByName, plus the chat frame the
                // channel should show in - which is the one argument here that
                // is read by nobody, for the reason written out above the
                // binding: this client has no per-frame channel list on the C
                // side, and the interface routes channel lines off its own
                // `channelList` tables.
                //
                // What 0x0050d900 answers: the ChatChannels.dbc id of the
                // channel joined - zero for one of the player's own, which is
                // still true in Lua - and the row's shortcut where it is a
                // zone channel. Nothing at all when nothing was joined, and
                // /join then says the name is invalid. A nil first value was
                // answered for every join, so every /join said so.
                {"JoinPermanentChannel", lua_JoinChannelByName},
                // GetChannelList() → id, name per channel, and a disabled
                // flag with them from 4.0 on.
                //
                // Three was answered to every interface, and 1.12 through
                // 3.3.5 all read two at a time - so the flag was taken for the
                // next channel's id. 1.12's FCFDropDown_LoadChannels is
                // `for i=1, arg.n, 2` and writes `info.value = "CHANNEL"..arg[i]`;
                // 3.3.5's CreateChatChannelList is that same loop written with
                // select. From the second channel on, both concatenated a
                // boolean and took the handler down with them: the chat menu's
                // channel list on turtle, and the chat config panel's on wotlk.
                //
                // The flag is 4.x's, so 4.x keeps it. Nothing here has been
                // read against a 4.3.4 interface and the answer it already had
                // is the one it should keep until something has.
                //
                // 0x004fe650: each joined slot's number and, for a zone
                // channel, its row's shortcut - "Allgemein", not "Allgemein -
                // Dalaran" - and the slot's name for any other.
                {"GetChannelList", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            auto* ch = gh ? gh->getChatHandler() : nullptr;
            if (!ch) return 0;
            const int per = interfaceVersion(L) >= 40000 ? 3 : 2;
            const auto& slots = ch->channelSlots().all();
            // Lua guarantees a C function twenty free slots and no more, so
            // seven channels ran past the end of three-value answers and ten
            // runs past it for two - and the default set plus a couple of
            // custom ones is more than either.
            if (!slots.empty() &&
                !lua_checkstack(L, static_cast<int>(slots.size()) * per)) {
                return 0;
            }
            int pushed = 0;
            for (const auto& s : slots) {
                if (s.number == 0 || s.pending) continue;
                std::string shown = s.name;
                for (const auto& r : ch->channelRows())
                    if (s.zoneChannelId != 0 && r.id == s.zoneChannelId) shown = r.shortcut;
                lua_pushnumber(L, static_cast<lua_Number>(s.number));
                lua_pushstring(L, shown.c_str());
                if (per == 3) lua_pushboolean(L, 0);   // disabled
                pushed += per;
            }
            return pushed;
        }},
                // Channel moderation is not modelled, so the player owns none.
                // IsDisplayChannelOwner lives in lua_system_api.cpp, beside
                // the selected-channel state it has to read. Two registrations
                // of one name would be settled by load order.
                // ChangeChatColor(type, r, g, b) (0x004feaf0): the type's colour
                // in the chat colour table, each part kept as a byte, and
                // UPDATE_CHAT_COLOR with what was kept when a type of that name
                // exists. FrameXML's handler fills ChatTypeInfo from the event.
                //
                // Three decimal places, because an event argument is only read
                // back as a number when it is under twelve characters.
                {"ChangeChatColor", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1) || !lua_isnumber(L, 2) || !lua_isnumber(L, 3) ||
                !lua_isnumber(L, 4)) {
                return luaL_error(L, "Usage: ChangeChatColor(chatType, r, g, b)");
            }
            const std::string type = lua_tostring(L, 1);
            const auto toByte = [](double v) {
                return static_cast<uint8_t>(static_cast<int>(std::lrint(v * 255.0)) & 0xff);
            };
            const uint8_t r = toByte(lua_tonumber(L, 2));
            const uint8_t g = toByte(lua_tonumber(L, 3));
            const uint8_t b = toByte(lua_tonumber(L, 4));
            if (!chatColorTable().setColor(type, r, g, b)) return 0;
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            char rs[16], gs[16], bs[16];
            std::snprintf(rs, sizeof(rs), "%.3f", r / 255.0);
            std::snprintf(gs, sizeof(gs), "%.3f", g / 255.0);
            std::snprintf(bs, sizeof(bs), "%.3f", b / 255.0);
            gh->fireAddonEvent("UPDATE_CHAT_COLOR", {type, rs, gs, bs});
            return 0;
        }},
                // UnitIsRaidOfficer(unit) → whether that unit is an assistant.
                // The bit rides along with the group list, same as the main
                // tank and main assist flags read above.
                {"UnitIsRaidOfficer", [](lua_State* L) -> int {
            // 0x0060c8a0: the unit's raid roster row (0x00549670) with a rank
            // above 0 - an assistant (1) or the leader (2), as
            // GetRaidRosterInfo ranks them. Only the other members' rows were
            // searched, by their assistant flag: the leader and the player
            // were never officers.
            auto* gh = getGameHandler(L);
            const char* unit = luaL_optstring(L, 1, "");
            if (!gh || !unit || !*unit) return luaReturnNil(L);
            std::string uid(unit);
            toLowerInPlace(uid);
            const uint64_t guid = resolveUnitGuid(gh, uid);
            const int row = guid != 0 ? gh->raidRosterIndex(guid) : 0;
            const auto member = row != 0 ? gh->raidRosterMember(row) : std::nullopt;
            if (!member) return luaReturnNil(L);
            const bool officer = member->guid == gh->getPartyData().leaderGuid || (member->flags & 0x01) != 0;
            luaPushOneOrNil(L, officer ? 1 : 0);
            return 1;
        }},
                // ---- Loot rules and party assignments ----
                //
                // SetLootMethod(method, masterPlayer) and SetLootThreshold(q)
                // both write CMSG_LOOT_METHOD, which carries all three settings
                // at once - so each resends the other two as they stand rather
                // than clearing them.
                //
                // 0x0052dc20 leads with the group gates - no group, then not the
                // leader - before it reads the argument at all, and an unknown
                // method is a Lua error rather than a method: the five names are
                // compared case-blind and anything else raises "Invalid loot
                // method". Falling through to free-for-all answered a typo as
                // though the player had asked for it.
                //
                // "master" with nobody named is its own complaint (0xfc), and a
                // name the group does not have is 0x51 with the name put into it.
                // That is what the roster search is for: the loot master has to
                // be somebody in the group, and saying so beats choosing a person
                // the argument never named - which is what the old fallback to
                // the player did.
                {"SetLootMethod", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            if (!inAGroup(gh)) { gh->sayGameError(server_notice::kNotInGroup); return 0; }
            if (!isGroupLeader(gh)) { gh->sayGameError(server_notice::kNotLeader); return 0; }
            if (!lua_isstring(L, 1) && !lua_isnumber(L, 1))
                return luaL_error(L, "Usage: SetLootMethod(\"method\" [,master])");
            std::string method(lua_tostring(L, 1));
            toLowerInPlace(method);
            const int m = lootMethodFromToken(method);
            if (m < 0) return luaL_error(L, "Invalid loot method");

            const auto& pd = gh->getPartyData();
            uint64_t masterGuid = 0;
            if (m == 2) {
                // The second argument is a unit id or a name, depending on who
                // is calling - the loot dropdown passes a name - and both are
                // what 0x00520190 takes, so it is tried as a token first.
                if (!lua_isstring(L, 2) && !lua_isnumber(L, 2)) {
                    gh->sayGameError(server_notice::kSpecifyMasterLooter);
                    return 0;
                }
                const char* who = lua_tostring(L, 2);
                if (!who || !*who) {
                    gh->sayGameError(server_notice::kSpecifyMasterLooter);
                    return 0;
                }
                // Arg 3 is the exactMatch flag here too (0x00815500(L,3,0)),
                // which the loot dropdown never passes and /loot does not either.
                masterGuid = resolveGroupMember(gh, who, luaClientSwitchArg(L, 3, false));
                // The resolver searched the group's list, but its token step can
                // still name somebody outside it - "target" at a stranger - and
                // the reference confirms membership afterwards (0x0052c680 for
                // the party, 0x005726f0 for the raid) and answers the same 0x51.
                const bool inGroup = masterGuid != 0 &&
                    (masterGuid == gh->getPlayerGuid() ||
                     std::any_of(pd.members.begin(), pd.members.end(),
                                 [&](const auto& mem) { return mem.guid == masterGuid; }));
                if (!inGroup) {
                    gh->sayGameError(server_notice::kTargetNotInGroupS, {who});
                    return 0;
                }
            }
            gh->setLootMethod(static_cast<uint8_t>(m), masterGuid, pd.lootThreshold);
            return 0;
        }},
                // 0x0052de60: the same two group gates first, and this pair has
                // no raid-officer escape - an assistant may set the assignments
                // (0x0052e1b0 lets its rank through) and may not move the loot
                // threshold. Then the number: 2..6, and a number outside that is
                // the Lua error rather than a clipped quality.
                {"SetLootThreshold", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            if (!inAGroup(gh)) { gh->sayGameError(server_notice::kNotInGroup); return 0; }
            if (!isGroupLeader(gh)) { gh->sayGameError(server_notice::kNotLeader); return 0; }
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: SetLooThreshold(threshold)");  // sic, as 0x0052de60 spells it
            const int quality = static_cast<int>(lua_tonumber(L, 1));  // 0x0088b9c0's integer of the same read
            if (quality < 2 || quality > 6)
                return luaL_error(L, "SetLootThreshold(): threshold must be between %d and %d", 2, 6);
            const auto& pd = gh->getPartyData();
            gh->setLootMethod(pd.lootMethod, pd.looterGuid, static_cast<uint8_t>(quality));
            return 0;
        }},
                // GetPartyAssignment(assignment, unit) → whether that unit
                // holds it. The flags come with the group list.
                //
                // Three things the reading of it missed, all of them 0x0052ca00
                // and its raid twin 0x00572950:
                //
                //   * The second argument is a name as much as a unit token, and
                //     the third is exactMatch - see resolveGroupMember. Answering
                //     false for "whoever the interface named" is how the raid
                //     frames and the right-click menu lost the tick they were
                //     drawing: unitpopup.lua passes the member's name.
                //   * With no second argument it does not answer a yes-or-no at
                //     all: it returns the *numbers* of the members who hold the
                //     assignment, numbered as the client numbers them - a raid by
                //     its roster from one, a party by its four slots, which are
                //     the members besides the player and are what the flag array
                //     it walks (DAT_00bd0cff, indices 1 to 4) is indexed by.
                //   * A name the group does not have is not a false: it is row
                //     0x51 with the name in it and **no return values**, which is
                //     why the caller's `if GetPartyAssignment(...) then` sees nil
                //     rather than a no.
                //
                // An assignment of neither name raises, as it does there
                // ("GetPartyAssignment(): Invalid party assignment"), rather than
                // answering no for a spelling the client does not have.
                {"GetPartyAssignment", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            if (!lua_isstring(L, 1) && !lua_isnumber(L, 1))
                return luaL_error(L, "Usage: GetPartyAssignment(\"assignment\" [,\"raidmember\"] [,exactMatch])");
            std::string what(lua_tostring(L, 1));
            toLowerInPlace(what);
            const uint8_t bit = (what == "maintank") ? 0x02
                              : (what == "mainassist") ? 0x04 : 0x00;
            if (bit == 0) return luaL_error(L, "GetPartyAssignment(): Invalid party assignment");

            const auto& pd = gh->getPartyData();
            const bool raid = game::groupIsRaid(pd.groupType);
            if (!lua_isstring(L, 2) && !lua_isnumber(L, 2)) {
                // Every member holding it is a return value, and the roster is
                // longer than Lua's default stack: the client asks for room
                // before each push (0x0084dab0 inside the loop), which is what
                // lets a 25-man roster answer all of its holders at all.
                if (!lua_checkstack(L, static_cast<int>(pd.members.size()) + 1)) return 0;
                int held = 0;
                if (raid) {
                    for (int i = 1, size = gh->raidRosterSize(); i <= size; ++i)
                        if (const auto member = gh->raidRosterMember(i); member && (member->flags & bit))
                            { lua_pushnumber(L, i); ++held; }
                } else {
                    int slot = 0;
                    for (const auto& mem : pd.members) {
                        if (mem.guid == 0 || mem.guid == gh->getPlayerGuid()) continue;
                        if (++slot > 4) break;   // the client only has four slots to walk
                        if (mem.flags & bit) { lua_pushnumber(L, slot); ++held; }
                    }
                }
                return held;
            }
            const char* who = lua_tostring(L, 2);
            const uint64_t guid = resolveGroupMember(gh, who ? who : "", lua_toboolean(L, 3) != 0);
            if (guid == 0) {
                gh->sayGameError(server_notice::kTargetNotInGroupS, {who ? who : ""});
                return 0;
            }
            // 1 or nil, not a boolean (T442): the number 1.0 where the flag is
            // set (0x0084e2a0), nil where not (0x0084e280) - 0x0052ca00 and
            // 0x00572950 alike.
            const auto answer = [L](bool held) {
                if (held) lua_pushnumber(L, 1);
                else lua_pushnil(L);
                return 1;
            };
            for (const auto& mem : pd.members) {
                if (mem.guid == guid) return answer((mem.flags & bit) != 0);
            }
            if (raid && guid == gh->getPlayerGuid()) return answer((pd.flags & bit) != 0);
            // A token that named somebody outside the roster: the reference reads
            // the flags of the unit it resolved, finds none, and answers no.
            return answer(false);
        }},
                // The pair, and the two are not the same shape. Set is
                // 0x0052e1b0 and asks the taint check (kind 4); Clear is
                // 0x0052e400 -> 0x0052df40(0) and does not - the shared body
                // tests its own argument first (`if (param_1 == 0 || taint(4))`)
                // and only runs the check for the applying half. Both then want a
                // group (0x50) and the leader, or a raid officer (0x54 with
                // 0x00572740, which accepts a raid roster rank of 1 or above).
                //
                // The member argument is optional, and "nobody named" is not the
                // same as "anybody": the reference resolves nothing and sends a
                // guid of nought, which the realm reads as the sender - so
                // SetPartyAssignment("MAINTANK") is the player marking themselves,
                // and it used to do nothing at all here. Named, it is a token or a
                // name in the group (0x00520190 with mode 6, the raid roster
                // included, and arg 3 as exactMatch). Not found, the complaint is
                // "unknown unit" (0x13a) or "no target" (199) for the word
                // "target" - not 0x51: the group gates have already passed, so the
                // only thing wrong is that the text names nobody this client knows.
                //
                // Two things it does here are not modelled. The unresolved path
                // first tries the text against players outside the group
                // (0x00520190 with type mask 8 and no candidate list) and answers
                // row 0x1d2, ERR_MEETING_STONE_TARGET_NOT_IN_PARTY, if it finds
                // one - which this client has no way to tell a name from. And
                // 0x0052bae0 refuses a second change inside 0x2ee ticks of the last
                // (DAT_00bd199c, the tick it stamped), quietly and with no line;
                // the realm throttles these itself.
                {"SetPartyAssignment", [](lua_State* L) -> int {
            if (!taint::allowed(L, 4)) return 0;
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            if (!inAGroup(gh)) { gh->sayGameError(server_notice::kNotInGroup); return 0; }
            if (!maySetPartyAssignment(gh)) { gh->sayGameError(server_notice::kNotLeader); return 0; }
            if (!lua_isstring(L, 1) && !lua_isnumber(L, 1))
                return luaL_error(L, "Usage: %s(\"assignment\" [,\"raidmember\"] [,exactMatch])",
                                  "SetPartyAssignment");
            std::string what(lua_tostring(L, 1));
            toLowerInPlace(what);
            const int assignment = (what == "maintank") ? 0 : (what == "mainassist") ? 1 : -1;
            if (assignment < 0) return luaL_error(L, "Invalid Party assignment");
            uint64_t guid = 0;
            if (lua_isstring(L, 2) || lua_isnumber(L, 2)) {
                std::string who(lua_tostring(L, 2) ? lua_tostring(L, 2) : "");
                guid = resolveGroupMember(gh, who, luaClientSwitchArg(L, 3, false));
                if (guid == 0) {
                    // "target", or nothing at all, is the other complaint - and
                    // compared case-blind, as it is in 0x0052e1b0 and 0x0052df40.
                    std::string lower = who;
                    toLowerInPlace(lower);
                    gh->sayGameError(lower.empty() || lower == "target"
                                         ? server_notice::kNoTarget
                                         : server_notice::kUnitNotFound);
                    return 0;
                }
            }
            gh->setPartyAssignment(static_cast<uint8_t>(assignment), guid, true);
            return 0;
        }},
                {"ClearPartyAssignment", [](lua_State* L) -> int {
            // No taint check: see SetPartyAssignment for why the pair differs.
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            if (!inAGroup(gh)) { gh->sayGameError(server_notice::kNotInGroup); return 0; }
            if (!maySetPartyAssignment(gh)) { gh->sayGameError(server_notice::kNotLeader); return 0; }
            if (!lua_isstring(L, 1) && !lua_isnumber(L, 1))
                return luaL_error(L, "Usage: %s(\"assignment\" [,\"raidmember\"] [,exactMatch])",
                                  "ClearPartyAssignment");
            std::string what(lua_tostring(L, 1));
            toLowerInPlace(what);
            const int assignment = (what == "maintank") ? 0 : (what == "mainassist") ? 1 : -1;
            if (assignment < 0) return luaL_error(L, "Invalid Party assignment");
            uint64_t guid = 0;
            if (lua_isstring(L, 2) || lua_isnumber(L, 2)) {
                std::string who(lua_tostring(L, 2) ? lua_tostring(L, 2) : "");
                guid = resolveGroupMember(gh, who, lua_toboolean(L, 3) != 0);
                if (guid == 0) {
                    // "target", or nothing at all, is the other complaint - and
                    // compared case-blind, as it is in 0x0052e1b0 and 0x0052df40.
                    std::string lower = who;
                    toLowerInPlace(lower);
                    gh->sayGameError(lower.empty() || lower == "target"
                                         ? server_notice::kNoTarget
                                         : server_notice::kUnitNotFound);
                    return 0;
                }
            }
            gh->setPartyAssignment(static_cast<uint8_t>(assignment), guid, false);
            return 0;
        }},
                // ---- Raid group management ----
                // SetRaidSubgroup(raidIndex, group) - move a member into a
                // different group of eight. SwapRaidSubgroup exchanges two,
                // which is what the raid UI uses when the destination is full.
                // The group number stays as the interface counts it, from one.
                // SocialHandler::setRaidSubgroup takes 1..8 and writes group - 1
                // itself - subtracting here as well makes Group 1 a zero, which
                // that function then rejects, and every other group land one
                // short. The wire is zero-based; the conversion is just already
                // done a layer down.
                {"SetRaidSubgroup", [](lua_State* L) -> int {
            // 0x00573b50: two numbers or the usage line; then the taint
            // check (kind 0xb: not insecure code in combat lockdown); a group
            // outside 1-8 is the usage line again. A member already in that
            // group is not sent.
            constexpr const char* kUsage = "Usage: SetRaidSubgroup(index, subgroup)";
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2)) return luaL_error(L, kUsage);
            if (!taint::allowed(L, 0xb)) return 0;
            auto* gh = getGameHandler(L);
            const int idx   = static_cast<int>(lua_tonumber(L, 1));
            const int group = static_cast<int>(lua_tonumber(L, 2));
            if (group < 1 || group > 8) return luaL_error(L, kUsage);
            if (!gh || idx < 1) return 0;
            if (const auto member = gh->raidRosterMember(idx); member && member->subGroup + 1 != group)
                gh->setRaidSubgroup(member->name, static_cast<uint8_t>(group));
            return 0;
        }},
                {"SwapRaidSubgroup", [](lua_State* L) -> int {
            // 0x00573c90: two numbers or the usage line, the taint check, and
            // nothing sent for two members of one group.
            if (!lua_isnumber(L, 1) || !lua_isnumber(L, 2))
                return luaL_error(L, "Usage: SwapRaidSubgroup(index1, index2)");
            if (!taint::allowed(L, 0xb)) return 0;
            auto* gh = getGameHandler(L);
            // Both indices rounded (ROUND), not cut.
            const int a = static_cast<int>(std::nearbyint(lua_tonumber(L, 1)));
            const int b = static_cast<int>(std::nearbyint(lua_tonumber(L, 2)));
            if (!gh || a < 1 || b < 1) return 0;
            const auto first = gh->raidRosterMember(a), second = gh->raidRosterMember(b);
            if (first && second && first->subGroup != second->subGroup)
                gh->swapRaidSubgroup(first->name, second->name);
            return 0;
        }},
                // Which raid member the roster has highlighted, kept by guid
                // (0x00beb610) so it follows the member as the roster moves.
                // SetRaidRosterSelection(index) (0x00572bc0) takes the
                // index-th raid member, or nobody past the end;
                // GetRaidRosterSelection() (0x00572c50) answers where that
                // member is now, from one, or 0. Nothing is sent for either.
                {"SetRaidRosterSelection", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetRaidRosterSelection(index)");
            auto* gh = getGameHandler(L);
            const int64_t index = std::llround(lua_tonumber(L, 1)) - 1;
            // Which group is a raid is what game::groupIsRaid exists to answer;
            // `== 1` is the old convention and reads a WotLK raid (type 2) as no
            // raid at all, which is why the roster had nothing to select.
            raidRosterSelection() = gh && index >= 0 && index < 40
                                        ? gh->raidRosterGuid(static_cast<int>(index) + 1) : 0;
            return 0;
        }},
                {"GetRaidRosterSelection", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->raidRosterIndex(raidRosterSelection()) : 0);
            return 1;
        }},
                // IsMuted(name) - 0x006b6cf0: the name is turned into a player
                // record (0x004fb580, name cache first and a unit token second),
                // and that player is looked for in the mute array (0x006b5350).
                // One or nil, never false - the same shape as IsIgnored, which
                // is the same function over the other array.
                {"IsMuted",             lua_IsIgnoredContact<0x4>},
                // UnitIsSilenced and ChannelSilenceVoice stay where they were:
                // those are voice-chat silencing, a different thing from the mute
                // list, which is what the wire calls a "voice ignore".
                //
                // Answering no is unreachable, which is why it stays a no.
                // 0x004fccf0 resolves the *name* it is handed to a voice roster
                // record and reads bit 8 of that record's flags through
                // 0x007db600 - state with no packet behind it here - and every
                // consumer asks from behind the voice switch: unitpopup.lua
                // hides each of the six SILENCE and UNSILENCE entries it builds
                // for party, raid and battleground when
                // `not IsVoiceChatEnabled() or not GetVoiceStatus(name)`, and
                // blizzard_raidui.lua's pullout entry sits inside its own
                // IsVoiceChatEnabled() block (1331, asking at 1377).  This
                // client answers IsVoiceChatEnabled false, so the menus that
                // would ask this one do not offer them at all.
                {"UnitIsSilenced",      luaReturnNil},
                // AddOrDelMute(name) - 0x006b6bd0 → 0x006b6130, the toggle the
                // raid panels' speaker icon uses. One walk over the mute rows
                // decides which request to send: found, and that row's GUID goes
                // out as the unmute; run past the end of the array and the name
                // goes out as the mute. Neither answer is an error the way
                // AddMute's and DelMute's are, which is the point of a toggle.
                //
                // The argument is read as a name, not as a unit token, because
                // that is what the client does with it: 0x006b6130 compares the
                // string it was handed against each row. blizzard_raidui.lua
                // hands it `unit` (1366) while showing the state from
                // IsMuted(UnitName(unit)) (1359), and the real client's mute
                // button sends the literal token out; that stays as it is.
                {"AddOrDelMute", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* arg = lua_tostring(L, 1);   // T508: nil only is nothing (0x006b6bd0)
            if (!gh || !arg) return 0;
            const std::string name = arg;
            for (const auto& c : gh->getContacts()) {
                if (!muteRowNamed(c, name)) continue;
                gh->removeVoiceIgnore(name);
                return 0;
            }
            gh->addVoiceIgnore(name);
            return 0;
        }},
                // ChannelSilenceVoice / ChannelUnSilenceVoice("channel", "name")
                // (0x00501140 and its twin 0x005012f0): a chat channel's member
                // through the shared channel command; the group's own voice
                // channels - Party, Raid, Battleground - through SilenceMember's
                // body (0x00500d80), see channelSilenceVoice.
                {"ChannelSilenceVoice", [](lua_State* L) -> int {
            return channelSilenceVoice(L, game::Opcode::CMSG_CHANNEL_SILENCE_VOICE, true, "ChannelSilenceVoice");
        }},
                // ChannelSilenceAll / ChannelUnSilenceAll("channel", "name")
                // (0x00501250, 0x00501400) - see ChatHandler::channelSilenceAll.
                {"ChannelSilenceAll", [](lua_State* L) -> int {
            return channelSilenceAll(L, true, "ChannelSilenceAll");
        }},
                {"ChannelUnSilenceAll", [](lua_State* L) -> int {
            return channelSilenceAll(L, false, "ChannelUnSilenceAll");
        }},
                // SetChannelWatch("channel") / ClearChannelWatch() (0x004ffc30,
                // 0x004ffc50).
                {"SetChannelWatch", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: SetChannelWatch(\"channel\")");
            auto* gh = getGameHandler(L);
            if (auto* chat = gh ? gh->getChatHandler() : nullptr) chat->setChannelWatch(lua_tostring(L, 1));
            return 0;
        }},
                {"ClearChannelWatch", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (auto* chat = gh ? gh->getChatHandler() : nullptr) chat->clearChannelWatch();
            return 0;
        }},
                // EnumerateServerChannels() → the zone's server channels by
                // name (0x004ff200).
                {"EnumerateServerChannels", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            auto* chat = gh ? gh->getChatHandler() : nullptr;
            if (!chat) return 0;
            const auto names = chat->serverChannelNames();
            if (!lua_checkstack(L, static_cast<int>(names.size()) + 1)) return 0;
            for (const auto& n : names) lua_pushstring(L, n.c_str());
            return static_cast<int>(names.size());
        }},
                // SilenceMember / UnSilenceMember("name") (0x0052d9c0,
                // 0x0052daf0) - see SocialHandler::silenceGroupMember.
                {"SilenceMember", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L); gh && lua_isstring(L, 1)) {
                const std::string who = lua_tostring(L, 1);
                gh->silenceGroupMember(who, resolveSilenceMember(gh, who), true);
            }
            return 0;
        }},
                {"UnSilenceMember", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L); gh && lua_isstring(L, 1)) {
                const std::string who = lua_tostring(L, 1);
                gh->silenceGroupMember(who, resolveSilenceMember(gh, who), false);
            }
            return 0;
        }},
                {"ChannelUnSilenceVoice", [](lua_State* L) -> int {
            return channelSilenceVoice(L, game::Opcode::CMSG_CHANNEL_UNSILENCE_VOICE, false, "ChannelUnSilenceVoice");
        }},
                // Vehicles are not modelled in the raid frames.
                // UnitTargetsVehicleInRaidUI(unit) (0x00613780): the unit's
                // seat has VehicleSeat flagsB 0x8; false without one.
                {"UnitTargetsVehicleInRaidUI", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* uid = lua_tostring(L, 1);
            std::string u(uid ? uid : "");
            toLowerInPlace(u);
            const uint64_t guid = gh ? resolveUnitGuid(gh, u) : 0;
            const auto* seat = guid ? gh->vehicleRoster().seatOf(guid) : nullptr;
            lua_pushboolean(L, seat && (seat->flagsB & 0x8u) ? 1 : 0);
            return 1;
        }},
                {"GetNumLanguages",   lua_GetNumLanguages},
                // The 1.12 client's own spelling, and not a typo on this side:
                // stock ChatFrame.lua opens LanguageMenu_LoadLanguages with
                // `local numLanguages = GetNumLaguages();`, so the client it
                // was written against must answer to that name. Missing, the
                // no-op fallback answered something that is not a number and
                // the next line - `for i = 1, numLanguages` - raised, leaving
                // the language menu empty. Reported in #132.
                {"GetNumLaguages",    lua_GetNumLanguages},
                {"GetLanguageByIndex", lua_GetLanguageByIndex},
                {"SendChatMessage",   lua_SendChatMessage},
                {"SendAddonMessage",  lua_SendAddonMessage},
                {"IsInGuild",               lua_IsInGuild},
                {"GetGuildInfo",            lua_GetGuildInfoFunc},
                {"GetNumGuildMembers",      lua_GetNumGuildMembers},
                {"GuildRoster", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->requestGuildRosterThrottled();   // 0x005ca9b0
            return 0;
        }},
                // SortGuildRoster(field) - one of name, zone, level, class,
                // rank, note, online, from whichever column header was
                // clicked. Clicking the same one again reverses it, which is
                // the header's only way of saying so: it sends the field and
                // nothing else, and expects the API to remember.
                {"SortGuildRoster", [](lua_State* L) -> int {
            // 0x005cb000
            if (!lua_isstring(L, 1))
                return luaL_error(L, "Usage: SortGuildRoster(\"type\")");
            // The key without case; "name" and any unknown one is the name.
            // 0x005ca8b0: the first key asked again turns round, another
            // moves to the front with its own direction; the roster sorted
            // and GUILD_ROSTER_UPDATE raised every time - the column headers
            // call nothing else, the panel redraws from the event.
            std::string field = lua_tostring(L, 1);
            toLowerInPlace(field);
            GuildKey key = GuildKey::Name;
            if (field == "level") key = GuildKey::Level;
            else if (field == "class") key = GuildKey::Class;
            else if (field == "group") key = GuildKey::Group;
            else if (field == "rank") key = GuildKey::Rank;
            else if (field == "zone") key = GuildKey::Zone;
            else if (field == "online") key = GuildKey::Online;
            else if (field == "note") key = GuildKey::Note;
            auto& keys = guildSortKeys();
            const auto at = std::find_if(keys.begin(), keys.end(), [key](const GuildSortKey& k) { return k.key == key; });
            if (at == keys.begin()) keys.front().reverse = !keys.front().reverse;
            else if (at != keys.end()) std::rotate(keys.begin(), at, at + 1);
            if (auto* gh = getGameHandler(L)) gh->fireAddonEvent("GUILD_ROSTER_UPDATE", {});
            return 0;
        }},
                // The three answers to a battlefield manager prompt. All were
                // unbound, so FrameXML's BFMGR dialogs raised on accept - and
                // the client fires the events that put them on screen.
                {"BattlefieldMgrEntryInviteResponse", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            // 0x0054e160: the battle named, truncated, and the answer.
            gh->respondBfMgrEntryInvite(static_cast<uint32_t>(luaToClientInt(L, 1)),
                                        luaClientSwitchArg(L, 2, false));
            return 0;
        }},
                {"BattlefieldMgrQueueInviteResponse", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            // 0x0054e1c0: as the entry answer - the battle truncated, the
            // answer by 0x00815500(L,2,0), so 0 declines.
            gh->respondBfMgrQueueInvite(static_cast<uint32_t>(luaToClientInt(L, 1)),
                                        luaClientSwitchArg(L, 2, false));
            return 0;
        }},
                // BattlefieldMgrQueueRequest(battleId) (0x0054e1a0 ->
                // 0x0054d590): CMSG_BATTLEFIELD_MGR_QUEUE_REQUEST with it.
                {"BattlefieldMgrQueueRequest", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->requestBfMgrQueue(static_cast<uint32_t>(luaToClientInt(L, 1)));
            return 0;
        }},
                // BattlefieldMgrExitRequest(battleId) (0x0054e200 ->
                // 0x0054d6d0): the number as lua_tonumber and __ftol2 make it
                // - nothing or a word is 0 - sent as it is, with the player
                // there. No battle of the client's own put in for a 0.
                {"BattlefieldMgrExitRequest", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            gh->requestBfMgrExit(static_cast<uint32_t>(luaToClientInt(L, 1)));
            return 0;
        }},
                // The area spirit healer, which is how anyone gets up again
                // in a battleground. None of the three existed, and
                // UIParent_OnEvent calls the first of them the moment the
                // healer is in range.
                //
                // The client's whole side of this is two sends and they are the
                // two here: the query (0x2e2) goes when the healer's guid is
                // first remembered - not on a timer - and the queue (0x2e3) on
                // the accept (0x005262d0, a thunk to 0x00524b60, which writes it
                // with the guid pair it kept).
                {"AcceptAreaSpiritHeal", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->queueAreaSpiritHeal();
            return 0;
        }},
                // There is no opcode for leaving the queue - AzerothCore drops
                // a player from it when they leave the battleground and at no
                // other time - so this accepts the click and does nothing,
                // which is the honest answer rather than a raise. The client
                // agrees: its cancel (0x0051f710 behind a thunk at 0x00522fa0)
                // sends no packet either, and what it does instead is tear the
                // "SPIRIT_HEALER_RELEASE_RED" effect off the player - the visual
                // the 0x378 packet starts (0x0051f690 -> 0x007f4a00) and which
                // this client draws no part of. The countdown therefore keeps
                // running off the server's stamp: 0x00516b90 answers
                // (stamp - now) / 1000 off one absolute ms stamp, and only a
                // change of healer guid clears that stamp (0x00523eb0).
                {"CancelAreaSpiritHeal", [](lua_State* L) -> int { (void)L; return 0; }},
                {"GetAreaSpiritHealerTime", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->getAreaSpiritHealerTime() : 0);
            return 1;
        }},
                {"GetGuildRosterInfo",      lua_GetGuildRosterInfo},
                {"SetGuildRosterSelection", [](lua_State* L) -> int {
            // 0x005caf40
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: SetGuildRosterSelection(index)");
            selectedGuildMember().select(guildRosterView(getGameHandler(L)), luaToClientInt(L, 1), guildMemberKey);
            return 0;
        }},
                {"GetGuildRosterSelection", [](lua_State* L) -> int {
            lua_pushnumber(L, selectedGuildMember().index(guildRosterView(getGameHandler(L)), guildMemberKey));
            return 1;
        }},
                // The two note editors. Both dialogs read the selection to
                // know whose note they are editing and then send by index;
                // this client's own verbs take a name, so the row is resolved
                // here. Neither was bound at all, so both dialogs accepted
                // text and threw it away.
                // 0x005cad00 / 0x005cae20: the index rounded, the note cut
                // as 0x007e1830 cuts it (32 characters, 128 bytes, one line),
                // and sent only where the text given differs from the row's
                // note (0x0076e760).
                {"GuildRosterSetPublicNote", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) || !lua_isstring(L, 2))
                return luaL_error(L, "Usage: GuildRosterSetPublicNote(index, note)");
            auto* gh = getGameHandler(L);
            const auto view = guildRosterView(gh);
            const long index = std::lrint(lua_tonumber(L, 1));
            if (index < 1 || index > static_cast<long>(view.size())) return 0;
            const auto* member = view[static_cast<size_t>(index - 1)];
            const std::string note = lua_tostring(L, 2);
            if (note == member->publicNote) return 0;
            gh->setGuildPublicNote(member->name, game::clientTextCopy(note, 32, 128, true));
            return 0;
        }},
                {"GuildRosterSetOfficerNote", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1) || !lua_isstring(L, 2))
                return luaL_error(L, "Usage: GuildRosterSetOfficerNote(index, note)");
            auto* gh = getGameHandler(L);
            const auto view = guildRosterView(gh);
            const long index = std::lrint(lua_tonumber(L, 1));
            if (index < 1 || index > static_cast<long>(view.size())) return 0;
            const auto* member = view[static_cast<size_t>(index - 1)];
            const std::string note = lua_tostring(L, 2);
            if (note == member->officerNote) return 0;
            gh->setGuildOfficerNote(member->name, game::clientTextCopy(note, 32, 128, true));
            return 0;
        }},
                {"GetGuildRosterMOTD",      lua_GetGuildRosterMOTD},
                {"GetNumFriends",           lua_GetNumFriends},
                {"GetFriendInfo",           lua_GetFriendInfo},
                // SetFriendNotes(index or name, note) - the note dialog's
                // accept. Unbound, so typing a note and pressing Okay did
                // nothing and the old note came back on the next roster
                // update.
                {"SetFriendNotes", [](lua_State* L) -> int {
            // 0x006b7c90: the notes must be a string, and the friend an index or a name
            // (a number is also a string to that test).
            if (!lua_isstring(L, 2) || !lua_isstring(L, 1))
                return luaL_error(L, "Usage: SetFriendNotes([\"name\"] or [index], [\"notes\"])");
            auto* gh = getGameHandler(L);
            const char* note = lua_tostring(L, 2);
            if (!gh || !note) return 0;
            std::string name;
            if (lua_isstring(L, 1) && !lua_isnumber(L, 1)) {
                name = lua_tostring(L, 1);
            } else {
                // Rounded as the FPU rounds (0x006b7c90), the row GetFriendInfo
                // gives for that index.
                const int idx = static_cast<int>(std::lrint(luaL_optnumber(L, 1, 0)));
                int found = 0;
                for (const auto& c : gh->getContacts()) {
                    if (!c.isFriend()) continue;
                    if (++found == idx) { name = c.name; break; }
                }
            }
            if (!name.empty()) gh->setFriendNote(name, note);
            return 0;
        }},
                {"GetNumIgnores",           lua_GetNumIgnores},
                {"GetIgnoreName",           lua_GetIgnoreName},
                {"GuildInvite", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (const char* name = guildCommandName(L, gh); name && gh) gh->inviteToGuild(name);
            return 0;
        }},
                {"GuildUninvite", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (const char* name = guildCommandName(L, gh); name && gh) gh->kickGuildMember(name);
            return 0;
        }},
                {"GuildPromote", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (const char* name = guildCommandName(L, gh); name && gh) gh->promoteGuildMember(name);
            return 0;
        }},
                {"GuildDemote", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (const char* name = guildCommandName(L, gh); name && gh) gh->demoteGuildMember(name);
            return 0;
        }},
                {"GuildLeave", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->leaveGuild();
            return 0;
        }},
                // DoEmote(token) - every emote FrameXML offers, and there
                // are three hundred and twenty-three of them.
                //
                // This was a hand-written map of thirty-one names, and a token
                // outside it fell off the end of the lookup and returned
                // having done nothing at all: no packet, no animation, no
                // text. /rasp, /moo, /train and roughly two hundred and ninety
                // others simply did not happen, and nothing said so.
                //
                // It went unnoticed because this client's own chat never
                // called DoEmote - it has an emote fallthrough of its own that
                // reads the same registry directly. Handing chat over made
                // DoEmote the only route, and shrank the emote set to
                // thirty-one on the way through.
                //
                // EmoteRegistry keys its table on lower-cased command names
                // out of EmotesText.dbc; FrameXML's tokens are upper case.
                //
                // Only the id is needed: the server echoes SMSG_EMOTE back and
                // chat_handler plays the animation from it, and SMSG_TEXT_EMOTE
                // carries the wording. Sending is the whole of the client's
                // part.
                {"DoEmote", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1))   // 0x00500980
                return luaL_error(L, "Usage: DoEmote(\"emote\"[, \"target\"])");
            auto* gh = getGameHandler(L);
            const char* token = lua_tostring(L, 1);
            if (!gh || !token) return 0;
            std::string name(token);
            toLowerInPlace(name);
            const uint32_t emoteId = rendering::AnimationController::getEmoteDbcId(name);
            if (emoteId == 0) return 0;
            // The second argument is whoever the emote is aimed at, and it was
            // read by nothing - so "/wave Bob" waved at the current target, or
            // at nobody, whatever Bob was standing there. chatframe hands over
            // the text after the command, which may be a unit token or a name.
            //
            // The current target when none is named, which is what the emote
            // buttons and a bare "/dance" mean.
            // 0x00500980: none, "" or one starting with % (an unexpanded
            // %t) is the current target; anything else names the unit.
            const char* aimedAt = lua_isstring(L, 2) ? lua_tostring(L, 2) : "";
            const bool current = !*aimedAt || *aimedAt == '%';
            uint64_t target = current ? 0 : resolveUnitOrName(gh, aimedAt);
            if (current) {
                target = gh->hasTarget() ? gh->getTargetGuid() : 0;
            }
            // 0x006dd9e0: sending it plays it on the player where 0x00724410
            // lets it (on the move), else the server's SMSG_EMOTE does
            // (0x006cfe70) - both behind GameHandler::sendTextEmote.
            gh->sendTextEmote(emoteId, target);
            return 0;
        }},
                // AddFriend / AddIgnore / DelIgnore do nothing for an
                // argument that is not a string (0x006b6af0, 0x006b6c00,
                // 0x006b7d70).
                {"AddFriend", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* name = lua_tostring(L, 1);
            const char* note = lua_isstring(L, 2) ? lua_tostring(L, 2) : "";
            if (gh && name) gh->addFriend(name, note);
            return 0;
        }},
                {"RemoveFriend", [](lua_State* L) -> int {
            // 0x006b7bd0: an index or a name - a number is also a string to that test.
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: RemoveFriend([\"name\"] or [index])");
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            // A number is a friend's index (rounded, 1..100), removed by its
            // entry; anything else a name.
            if (lua_isnumber(L, 1)) {
                if (const auto* c = contactAt(gh, 0x1, static_cast<int>(std::lround(lua_tonumber(L, 1)))))
                    gh->removeFriend(c->name);
                return 0;
            }
            gh->removeFriend(lua_tostring(L, 1));
            return 0;
        }},
                {"AddIgnore", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* name = lua_tostring(L, 1);
            if (gh && name) gh->addIgnore(name);
            return 0;
        }},
                {"DelIgnore", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* name = lua_tostring(L, 1);
            if (gh && name) gh->removeIgnore(name);
            return 0;
        }},
                // ShowFriends() - not a panel verb despite the name: it asks
                // the server to resend the friend, ignore and mute lists, and
                // FriendsFrame_Update calls it every time the list redraws.
                // It did nothing, on the reading that the panel is drawn by
                // this client rather than by Lua - but what it is for is the
                // request, and without it the list was whatever had last been
                // pushed, with an online column that went stale and stayed
                // stale until a friend happened to log in or out.
                //
                // CMSG_CONTACT_LIST was in all three opcode maps with nothing
                // building it.
                {"ShowFriends", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->requestContactList();
            return 0;
        }},
                {"GetNumWhoResults", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) { lua_pushnumber(L, 0); lua_pushnumber(L, 0); return 2; }
            lua_pushnumber(L, gh->getWhoResults().size());
            lua_pushnumber(L, gh->getWhoOnlineCount());
            return 2;
        }},
                {"GetWhoInfo", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetWhoInfo(index)");   // 0x006b4a80
            // GetWhoInfo(index) → name, guild, level, race, class, zone, classFileName
            auto* gh = getGameHandler(L);
            // Rounded; out of range: nil, nil, 0 and four nils (0x006b4a80).
            const auto none = [L]() {
                lua_pushnil(L); lua_pushnil(L); lua_pushnumber(L, 0);
                for (int i = 0; i < 4; ++i) lua_pushnil(L);
                return 7;
            };
            int index = static_cast<int>(std::lround(lua_tonumber(L, 1)));
            if (!gh || index < 1) { return none(); }
            const auto view = whoResultsView(gh);
            if (index > static_cast<int>(view.size())) { return none(); }
            const auto& w = *view[static_cast<size_t>(index) - 1];


            // The race and class by their localized names and the zone by its
            // own, as the panel shows them (the zone was always empty, and
            // the race and class English).
            // In the row's gender (0x00715970 / 0x007159e0 with the
            // gender the realm sent: Name_male, Name_female, Name); a race,
            // class or zone the tables lack is the localized UNKNOWN.
            const std::string unknown = game::interfaceString("UNKNOWN", "Unknown");
            std::string raceName = localizedRaceName(gh, w.raceId, w.gender);
            if (raceName.empty()) raceName = gh->getWhoRaceName(w.raceId);
            std::string className = localizedClassName(gh, w.classId, w.gender);
            if (className.empty()) className = gh->getWhoClassName(w.classId);
            std::string zoneName = gh->getWhoAreaName(w.zoneId);
            if (raceName.empty()) raceName = unknown;
            if (className.empty()) className = unknown;
            if (zoneName.empty()) zoneName = unknown;
            lua_pushstring(L, w.name.c_str());
            lua_pushstring(L, w.guildName.c_str());
            lua_pushnumber(L, w.level);
            lua_pushstring(L, raceName.c_str());
            lua_pushstring(L, className.c_str());
            lua_pushstring(L, zoneName.c_str());
            // The who list reads this exactly as the guild roster does, so it
            // gets the same answer from the same place. It used to keep a
            // private copy of the token table with a fallback of "WARRIOR",
            // which paints an unknown class a confident wrong colour.
            luaPushClassToken(L, w.classId);
            return 7;
        }},
                {"SendWho", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: SendWho(\"filter\")");   // 0x006b6b50
            auto* gh = getGameHandler(L);
            const char* query = luaL_optstring(L, 1, "");
            if (gh) gh->queryWho(query);
            return 0;
        }},
                // SetWhoToUI(toUI) - where a /who answer should go.
                //
                // FriendsFrame turns this on while its Who tab is up and off
                // again on the way out. A no-op meant the client never printed
                // results to chat, so a /who typed with the panel closed
                // answered nothing at all: the rows were parsed and stored and
                // kept, which looks exactly like a search the server ignored.
                {"SetWhoToUI", [](lua_State* L) -> int {
            // A number, not a boolean: FrameXML passes 1 and 0, and zero is
            // true in Lua, so lua_toboolean would read "off" as "on" and this
            // would be a no-op with extra steps.
            if (auto* gh = getGameHandler(L)) {
                gh->setWhoToUI(luaClientSwitchArg(L, 1, false));   // 0x006b3430
            }
            return 0;
        }},
                {"GetNumGossipOptions", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? gh->gossipTables().options.size() : 0);   // 0x0058a920
            return 1;
        }},
                // The gossip window's two quest lists. Both are flat runs of
                // values rather than tables - five per available quest and four
                // per active one, which is the stride GossipFrame reads them at.
                {"GetGossipAvailableQuests", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            // Five values per quest, and the quest count is the server's. Room
            // first: pushing past the stack top corrupts the heap rather than
            // raising.
            if (!lua_checkstack(
                    L, static_cast<int>(gh->gossipTables().quests.size()) * 5 + 1)) {
                return 0;
            }
            int n = 0;
            for (const auto& q : gh->gossipTables().quests) {
                if (!gossipQuestIsAvailable(q.questIcon)) continue;
                lua_pushstring(L, q.title.c_str());
                lua_pushnumber(L, q.questLevel);
                // Trivial greys the title out, by the client's grey table
                // (0x0058aba0) as IsAvailableQuestTrivial answers it.
                luaPushOneOrNil(L, greetingQuestIsTrivial(gh, q.questLevel) ? 1 : 0);
                luaPushOneOrNil(L, (q.questFlags & kQuestFlagsDaily) ? 1 : 0);
                luaPushOneOrNil(L, q.isRepeatable ? 1 : 0);
                n += 5;
            }
            return n;
        }},
                {"GetGossipActiveQuests", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            // Five values per quest, and the quest count is the server's. Room
            // first: pushing past the stack top corrupts the heap rather than
            // raising.
            if (!lua_checkstack(
                    L, static_cast<int>(gh->gossipTables().quests.size()) * 5 + 1)) {
                return 0;
            }
            int n = 0;
            for (const auto& q : gh->gossipTables().quests) {
                if (!gossipQuestIsActive(q.questIcon)) continue;
                lua_pushstring(L, q.title.c_str());
                lua_pushnumber(L, q.questLevel);
                luaPushOneOrNil(L, greetingQuestIsTrivial(gh, q.questLevel) ? 1 : 0);   // 0x0058b490
                luaPushOneOrNil(L, gossipQuestIsComplete(gh, q) ? 1 : 0);
                n += 4;
            }
            return n;
        }},
                {"SelectGossipAvailableQuest", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SelectGossipAvailableQuest(index)");   // 0x0058b600
            return selectGossipQuestAt(L, /*available=*/true, QuestList::Gossip);
        }},
                {"SelectGossipActiveQuest", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SelectGossipActiveQuest(index)");   // 0x0058b670
            return selectGossipQuestAt(L, /*available=*/false, QuestList::Gossip);
        }},
                // The greeting panel, shown when a quest giver has several
                // quests and nothing else to say. It reads the same list as the
                // gossip window - this client routes both through one - but
                // asks for it a quest at a time rather than all at once.
                // GetGreetingText (0x0058bd30): the static buffer the list
                // wrote (0x0058c5a0 kind 0, an empty text as " "), kept after
                // the window closes; the next list or leaving the world
                // replaces it (QuestFrameTexts::greeting).
                {"GetGreetingText", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushstring(L, gh ? gh->questFrameTexts().greeting.c_str() : "");
            return 1;
        }},
                // GetNumAvailableQuests / GetNumActiveQuests (0x0058bdd0 /
                // 0x0058be00): the counts 0x00c0d69c / 0x00c0d6a0 of the
                // greeting's two tables, kept after the window closes.
                {"GetNumAvailableQuests", [](lua_State* L) -> int {
            lua_pushnumber(L, countGossipQuests(L, /*available=*/true, QuestList::Greeting));
            return 1;
        }},
                {"GetNumActiveQuests", [](lua_State* L) -> int {
            lua_pushnumber(L, countGossipQuests(L, /*available=*/false, QuestList::Greeting));
            return 1;
        }},
                {"GetAvailableTitle", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetAvailableTitle(index)");   // 0x0058be30
            return pushGossipQuestTitle(L, /*available=*/true);
        }},
                {"GetActiveTitle", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetActiveTitle(index)");   // 0x0058bed0
            return pushGossipQuestTitle(L, /*available=*/false);
        }},
                {"SelectAvailableQuest", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SelectAvailableQuest(index)");   // 0x0058d4d0
            return selectGossipQuestAt(L, /*available=*/true, QuestList::Greeting);
        }},
                {"SelectActiveQuest", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SelectActiveQuest(index)");   // 0x0058d540
            // 0x0058ccb0: the greeting's one, unlike the gossip's, triggers
            // tutorial 0x21 as it hands the quest in.
            if (auto* gh = getGameHandler(L); gh && lua_isnumber(L, 1) && lua_tonumber(L, 1) >= 1)
                gh->triggerTutorial(0x21);
            return selectGossipQuestAt(L, /*available=*/false, QuestList::Greeting);
        }},
                // Greys the title of a quest the player has outlevelled, by
                // the client's own table rather than the server's formula.
                {"IsActiveQuestTrivial",    lua_GreetingQuestTrivial<false>},
                {"IsAvailableQuestTrivial", lua_GreetingQuestTrivial<true>},
                {"GetAvailableLevel",       lua_GreetingQuestLevel<true>},
                {"GetActiveLevel",          lua_GreetingQuestLevel<false>},
                // GetAvailableQuestInfo(index) (0x0058dbc0): isTrivial,
                // isDaily, isRepeatable, each 1 or nil - which icon the
                // greeting panel puts beside an offered quest. Grey by the
                // client's own table (0x0058aba0), as IsAvailableQuestTrivial.
                {"GetAvailableQuestInfo", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetAvailableQuestInfo(index)");
            const int index = static_cast<int>(lua_tonumber(L, 1));
            const auto* q = gossipQuestAt(L, /*available=*/true, index);
            const auto pushFlag = [L](bool on) { if (on) lua_pushnumber(L, 1); else lua_pushnil(L); };
            pushFlag(greetingQuestIsTrivial(getGameHandler(L), q ? q->questLevel : 0));
            pushFlag(q && (q->questFlags & kQuestFlagsDaily));
            pushFlag(q && q->isRepeatable);
            return 3;
        }},
                // GuildSetMOTD(text) - what /gmotd does
                //
                // The rest of the guild commands were already bound; this one
                // was not, and the server refuses it from a rank without the
                // right, which is where that decision belongs while nothing
                // here reads rank rights.
                // GuildSetMOTD("message") (0x00515a90): a string or the usage
                // error, kept to the client's 128 characters.
                {"GuildSetMOTD", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: GuildSetMOTD(\"message\")");
            std::string motd = lua_tostring(L, 1);
            if (motd.size() > 128) motd.resize(128);
            if (auto* gh = getGameHandler(L)) gh->setGuildMotd(motd);
            return 0;
        }},
                {"SendSystemMessage",   lua_SendSystemMessage},
                {"GetSelectedFriend", [](lua_State* L) -> int {
            lua_pushnumber(L, contactIndexOf(getGameHandler(L), 0x1, selectedFriendGuid())); return 1; }},
                {"SetSelectedFriend", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetSelectedFriend(index)");   // 0x006b4400
            // Rounded; outside 1..101 clears the selection.
            const auto* c = contactAt(getGameHandler(L), 0x1, static_cast<int>(std::lround(lua_tonumber(L, 1))));
            selectedFriendGuid() = c ? c->guid : 0;
            return 0; }},
                {"GetSelectedIgnore", [](lua_State* L) -> int {
            lua_pushnumber(L, contactIndexOf(getGameHandler(L), 0x2, selectedIgnoreGuid())); return 1; }},
                {"SetSelectedIgnore", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetSelectedIgnore(index)");   // 0x006b48a0
            const auto* c = contactAt(getGameHandler(L), 0x2, static_cast<int>(std::lround(lua_tonumber(L, 1))));
            selectedIgnoreGuid() = c ? c->guid : 0;
            return 0; }},
                {"AddOrRemoveFriend",   lua_AddOrRemoveFriend},
                {"AddOrDelIgnore",      lua_AddOrDelIgnore},
                // DoReadyCheck() - what /readycheck does
                {"DoReadyCheck", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->initiateReadyCheck();
            return 0;
        }},
                // ConfirmReadyCheck(ready) - the Yes and No buttons on
                // FrameXML's ReadyCheckFrame. readycheck.xml passes 1 for yes
                // and passes NOTHING for no, so the absent argument has to read
                // as false rather than as a missing parameter.
                {"ConfirmReadyCheck", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) {
                gh->respondToReadyCheck(luaClientSwitchArg(L, 1, false));
                gh->dismissReadyCheck();
            }
            return 0;
        }},
                // The buttons on FrameXML's summon and talent-wipe popups.
                // Both prompts are raised - uiparent.lua answers CONFIRM_SUMMON
                // and CONFIRM_TALENT_WIPE, and this client fires both - so
                // without these the popup appeared and neither button did
                // anything. The client's own dialogs were the only way to
                // answer either, which is the shape this branch keeps finding:
                // a capability reachable from one of this client's own windows
                // and from nowhere else.
                {"ConfirmSummon", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->acceptSummon();
            return 0;
        }},
                {"CancelSummon", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->declineSummon();
            return 0;
        }},
                // The popup's own OnCancel only hides the talent frame, so
                // there is no DeclineTalentWipe to bind - cancelTalentWipe is
                // this client's bookkeeping and runs when the popup goes.
                {"ConfirmTalentWipe", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->confirmTalentWipe();
            return 0;
        }},
                {"AcceptGroup",         lua_AcceptGroup},
                {"DeclineGroup",        lua_DeclineGroup},
                {"AcceptGuild",         lua_AcceptGuild},
                {"DeclineGuild",        lua_DeclineGuild},
                {"AcceptResurrect",     lua_AcceptResurrect},
                // --- The spirit healer ---
                //
                // Its prompt is the XP_LOSS popup, raised from CONFIRM_XP_LOSS.
                // activateSpiritHealer had exactly one caller, this client's
                // own gossip window, so with gossip handed over nothing could
                // reach it and standing at a spirit healer did nothing.
                // 0x0051b6a0 -> 0x006db010(guid 0): only a ghost, and only
                // within the remembered healer's UNIT_FIELD_COMBATREACH
                // (+0xf0 of its fields, wire 66) + 4 yards, measured in 3D; else nothing
                // is sent (CMSG_SPIRIT_HEALER_ACTIVATE 0x21c).
                {"AcceptXPLoss", [](lua_State* L) -> int {
            // The spirit healer CONFIRM_XP_LOSS named (0x00c9eb10), never a
            // resurrect offer (T540: it activated the healer for a bot's res).
            if (auto* gh = getGameHandler(L)) gh->confirmSpiritHealer(0);
            return 0;
        }},
                // CheckSpiritHealerDist (0x0051b6e0 -> 0x006d1fc0): the distance
                // to the spirit healer the offer came from, as the other npc
                // dialogs measure it. The popup hides itself and closes the
                // gossip when this turns false. It answered true for as long
                // as the offer stood, however far the player walked.
                {"CheckSpiritHealerDist", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            luaPushOneOrNil(L, gh && gh->spiritHealerInReach() ? 1 : 0);
            return 1;
        }},
                // GetResSicknessDuration() → how long the sickness lasts, as
                // the text this goes into is "%s of Resurrection Sickness".
                //
                // The server's own rule (Player::ResurrectPlayer): below the
                // sickness level there is none, 11 to 19 is a minute for each
                // level above ten, and twenty and up is the full ten minutes.
                // nil is what "none" looks like here, and it picks the
                // no-sickness wording rather than printing "0 min".
                {"GetResSicknessDuration", [](lua_State* L) -> int {
            // 0x006118c0: the player's race's sickness spell (ChrRaces
            // field 9, else 15007), its SpellDuration at the player's level
            // (base + per level, at most the maximum) through the player's
            // duration modifiers; a second or more as INT_GENERAL_DURATION,
            // else nil.
            auto* gh = getGameHandler(L);
            if (!gh) { lua_pushnil(L); return 1; }
            uint32_t spell = 15007;
            const auto me = gh->getEntityManager().getEntity(gh->getPlayerGuid());
            if (me) {
                const uint32_t race = me->getField(game::fieldIndex(game::UF::UNIT_FIELD_BYTES_0)) & 0xFFu;
                auto* am = gh->services().assetManager;
                const auto* layouts = pipeline::getActiveDBCLayout();
                const auto* layout = layouts ? layouts->getLayout("ChrRaces") : nullptr;
                const uint32_t f = layout ? layout->tryField("ResSicknessSpellID") : 0xFFFFFFFFu;
                auto dbc = am && am->isInitialized() ? am->loadDBCOptional("ChrRaces.dbc") : nullptr;
                if (dbc && dbc->isLoaded() && f < dbc->getFieldCount())
                    for (uint32_t r = 0; r < dbc->getRecordCount(); ++r)
                        if (dbc->getUInt32(r, 0) == race) { if (const uint32_t s = dbc->getUInt32(r, f)) spell = s; break; }
            }
            gh->getSpellName(spell);
            const auto& cache = gh->spellNameCacheRef();
            const auto it = cache.find(spell);
            if (it == cache.end() || (it->second.durationBaseMs == 0 && it->second.durationMaxMs == 0)) { lua_pushnil(L); return 1; }
            const auto& e = it->second;
            int32_t ms = e.durationBaseMs + e.durationPerLevelMs * static_cast<int32_t>(gh->getPlayerLevel());
            if (e.durationMaxMs <= ms) ms = e.durationMaxMs;
            ms = static_cast<int32_t>(game::spell_mods::apply(static_cast<float>(ms),
                gh->getSpellModifiers(spell, game::GameHandler::SpellModOp::Duration)));
            if (ms <= 999) { lua_pushnil(L); return 1; }
            const game::difficulty_change::Duration d = game::difficulty_change::intDuration(static_cast<uint32_t>(ms));
            const std::string key = std::string("INT_GENERAL_DURATION") + d.suffix;
            lua_getglobal(L, key.c_str());
            const std::string fmt = lua_isstring(L, -1) ? lua_tostring(L, -1) : "%d";
            lua_pop(L, 1);
            char buf[128];
            std::snprintf(buf, sizeof(buf), fmt.c_str(), static_cast<int>(d.value));
            lua_pushstring(L, buf);
            return 1;
        }},
                {"DeclineResurrect",    lua_DeclineResurrect},
                {"AcceptDuel",          lua_AcceptDuel},
                {"CancelDuel",          lua_CancelDuel},
                {"GetAutoCompleteResults", lua_GetAutoCompleteResults},
                // Every "faction index" below is a position in the *drawn*
                // rows, not in the flat list the server sent: headers are rows
                // too, and a collapsed one takes its children out of the list
                // entirely. Resolving one against the flat list would act on
                // whatever faction happened to sit at that offset instead.
                {"GetNumFactions", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? static_cast<double>(gh->getReputationRows().size()) : 0.0);
            return 1;
        }},
                // name, description, standingID, barMin, barMax, barValue,
                // atWarWith, canToggleAtWar, isHeader, isCollapsed, hasRep,
                // isWatched, isChild
                {"GetFactionInfo", [](lua_State* L) -> int {
            // 0x005d1150
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: GetFactionInfo(index)");
            auto* gh = getGameHandler(L);
            const long long index = luaTruncated(lua_tonumber(L, 1));  // 0x005d1187
            if (!gh) return pushNoFaction(L, gh, 0);
            const auto& rows = gh->getReputationRows();
            // Past the rows (either way) 0x005d1150 asks 0x005d0da0 of faction 0.
            if (index < 1 || index > static_cast<long long>(rows.size())) return pushNoFaction(L, gh, 0);
            return pushFactionRow(L, gh, rows[static_cast<size_t>(index) - 1]);
        }},
                // The reputation tab's controls. Every one of these has a verb
                // on GameHandler and none had a binding, so the tab could show
                // a standing and change nothing about it - this client's own
                // reputation panel was the only way to declare war on a faction
                // or pick which bar to watch.
                //
                // All take a position in the drawn rows above. A header row
                // the player has no standing with carries reputationIndex 0
                // and cannot be acted on, which is why each checks hasRep
                // before sending anything: declaring war on "Classic" is not a
                // request the server has an answer for.
                {"SetWatchedFactionIndex", [](lua_State* L) -> int {
            // 0x005d1420
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: SetWatchedFactionIndex(index)");
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (!gh) return 0;
            // Zero is FrameXML's "watch nothing", not a missing argument.
            if (index < 1) { gh->setWatchedFactionId(0); return 0; }
            const auto& rows = gh->getReputationRows();
            if (index <= static_cast<int>(rows.size())) {
                const auto& row = rows[static_cast<size_t>(index) - 1];
                if (row.hasRep) gh->setWatchedFactionId(row.factionId);
            }
            return 0;
        }},
                {"FactionToggleAtWar", [](lua_State* L) -> int {
            // 0x005d1390
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: FactionToggleAtWar(index)");
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (!gh || index < 1) return 0;
            const auto& rows = gh->getReputationRows();
            if (index > static_cast<int>(rows.size())) return 0;
            const auto& f = rows[static_cast<size_t>(index) - 1];
            if (!f.hasRep) return 0;
            // 0x005d0a10 returns for a faction found in the list of headings
            // (DAT_00c23370, filled by 0x005cfe70 as the rows are built) at
            // any place but the first: a heading with a standing of its own
            // (Horde Expedition and the like) is not put at war.
            if (f.isHeader) {
                const auto first = std::find_if(rows.begin(), rows.end(), [](const auto& r) { return r.isHeader; });
                if (first != rows.end() && &*first != &f) return 0;
            }
            const bool atWar = (f.flags & game::GameHandler::FACTION_FLAG_AT_WAR) != 0;
            gh->setFactionAtWar(f.reputationIndex, !atWar);
            return 0;
        }},
                {"SetFactionActive", [](lua_State* L) -> int {
            // 0x005d1ee0
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: SetFactionActive(index)");
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (!gh || index < 1) return 0;
            const auto& rows = gh->getReputationRows();
            if (index <= static_cast<int>(rows.size())) {
                const auto& row = rows[static_cast<size_t>(index) - 1];
                // Not a group (0x005d1c10): it goes nowhere.
                if (row.hasRep && !row.isHeader) gh->setFactionInactive(row.reputationIndex, false);
            }
            return 0;
        }},
                {"SetFactionInactive", [](lua_State* L) -> int {
            // 0x005d1e50
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: SetFactionInactive(index)");
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            if (!gh || index < 1) return 0;
            const auto& rows = gh->getReputationRows();
            if (index <= static_cast<int>(rows.size())) {
                const auto& row = rows[static_cast<size_t>(index) - 1];
                if (row.hasRep && !row.isHeader) gh->setFactionInactive(row.reputationIndex, true);
            }
            return 0;
        }},
                // Opening and closing a group (header_fold.hpp).
                {"ExpandFactionHeader", [](lua_State* L) -> int {
            // 0x005d2000
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: ExpandFactionHeader(index)");
            return factionHeaderSetCollapsed(L, false);
        }},
                {"CollapseFactionHeader", [](lua_State* L) -> int {
            // 0x005d1f70
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: CollapseFactionHeader(index)");
            return factionHeaderSetCollapsed(L, true);
        }},
                // CollapseAllFactionHeaders / ExpandAllFactionHeaders
                // (0x005d1fc0, 0x005d1fe0 -> 0x005d1d20 past the last row):
                // the mask of open top-level groups (0x00ad0ae4) emptied or
                // filled - every top-level heading closed or opened, the
                // groups inside them left as they were.
                {"CollapseAllFactionHeaders", [](lua_State* L) -> int {
            return allTopFactionHeadersSetCollapsed(L, true);
        }},
                {"ExpandAllFactionHeaders", [](lua_State* L) -> int {
            return allTopFactionHeadersSetCollapsed(L, false);
        }},
                {"IsFactionInactive", [](lua_State* L) -> int {
            // 0x005d0740
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: IsFactionInactive(index)");
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_checknumber(L, 1));
            const auto* rows = gh ? &gh->getReputationRows() : nullptr;
            const bool inactive = rows && index >= 1 &&
                index <= static_cast<int>(rows->size()) &&
                ((*rows)[index - 1].flags & game::GameHandler::FACTION_FLAG_INACTIVE) != 0;
            luaPushOneOrNil(L, inactive ? 1 : 0);
            return 1;
        }},
                {"GetSelectedFaction", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushnumber(L, gh ? selectedFaction().index(gh->getReputationRows(), factionRowKey) : 0);
            return 1;
        }},
                {"SetSelectedFaction", [](lua_State* L) -> int {
            // 0x005d07b0
            if (!lua_isnumber(L, 1))
                return luaL_error(L, "Usage: SetSelectedFaction(index)");
            if (auto* gh = getGameHandler(L))
                selectedFaction().select(gh->getReputationRows(), luaToClientInt(L, 1), factionRowKey);
            return 0;
        }},
                // ForceGossip() is a question and not an instruction, whatever
                // the name says. FUN_0058ab50 casts the current gossip target's
                // guid pair to a unit - the same checked-cast type 8 the hover
                // height watcher uses - and answers bit 27 of the flag dword at
                // +0xc of the record hung off that unit at +0x964. That record
                // is the per-entry creature info a query response fills, which
                // is what getCreatureInfoCache holds, and the two sides are
                // reading one field: this repository already names bit 5
                // (kCreatureTypeFlagMoreAudible, 0x20) and bit 25
                // (kTypeFlagNoShadowBlob, 0x02000000, which the client reads as
                // `>> 0x19 & 1` of that same dword), and the client tests the
                // field across its whole width - `& 0x1f` at one end, bit 27 at
                // the other. It is not a column of CreatureDisplayInfo.dbc
                // either: no column of that table carries that bit family, so
                // the record arrives rather than being looked up locally.
                //
                // gossipframe.lua:12 asks `not ForceGossip()` inside the test
                // that clicks a lone gossip option for you when the window has
                // one option and no quests, so an NPC whose template sets the
                // flag keeps its window instead of an instant pick. An entry
                // with no query record answers no, which is what the client
                // answers when its +0x964 pointer is null - and that, not a
                // hardcoded no, is why an ordinary vendor still opens straight
                // up.
                {"ForceGossip", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            bool forced = false;
            const uint64_t npc = gh ? gh->getCurrentGossip().npcGuid : 0;
            const std::shared_ptr<game::Entity> entity =
                npc ? gh->getEntityManager().getEntity(npc) : nullptr;
            if (entity && entity->getType() == game::ObjectType::UNIT) {
                const auto& creatures = gh->getCreatureInfoCache();
                const auto it = creatures.find(static_cast<game::Unit*>(entity.get())->getEntry());
                if (it != creatures.end())
                    forced = (it->second.typeFlags & kTypeFlagForceGossip) != 0;
            }
            lua_pushboolean(L, forced ? 1 : 0);
            return 1;
        }},
                {"GetGossipOptions", [](lua_State* L) -> int {
            // Returns pairs of (text, type) for each option (0x0058a9e0)
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const auto& opts = gh->gossipTables().options;
            // Two values per option, and the option count is the server's.
            // Room first: pushing past the stack top corrupts the heap rather
            // than raising.
            if (!lua_checkstack(L, static_cast<int>(opts.size()) * 2 + 1)) return 0;
            int n = 0;
            for (const auto& o : opts) {
                lua_pushstring(L, o.text.c_str());
                lua_pushstring(L, game::gossipIconName(o.icon));
                n += 2;
            }
            return n;
        }},
                // SelectGossipOption(index, text, confirmed)
                //
                // An option can come with a confirmation box: SMSG_GOSSIP_MESSAGE
                // carries boxText and boxMoney per option, and this client has
                // parsed both for as long as it has read the packet. Nothing
                // raised the prompt, so an option costing a thousand gold - the
                // dual talent specialisation, a guild tabard - was bought by
                // the click that selected it, with no confirmation at all.
                //
                // The third argument is FrameXML saying the player has now
                // answered: GOSSIP_CONFIRM's Accept calls back with it true.
                {"SelectGossipOption", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SelectGossipOption(index)");   // 0x0058b590
            auto* gh = getGameHandler(L);
            int index = static_cast<int>(luaL_checknumber(L, 1));
            if (!gh || index < 1) return 0;
            const auto& opts = gh->getCurrentGossip().options;
            if (index > static_cast<int>(opts.size())) return 0;
            const auto& opt = opts[static_cast<size_t>(index - 1)];
            const bool confirmed = luaClientSwitchArg(L, 3, false);

            // 0x0058af10, in its order: an option with a box asks first;
            // then a coded one with no code typed asks for it, answered or
            // not; then one costing more than the player has is refused.
            // "With a box" is its text: 0x0058b1b0 keeps no pointer for an
            // empty one (0x00c00bf4 = 0), and a price alone asks nothing.
            if (!confirmed && !opt.boxText.empty()) {
                // arg1 is handed straight back to this function as the index,
                // so it is the position rather than the option's id.
                gh->fireAddonEvent("GOSSIP_CONFIRM",
                                   {std::to_string(index), opt.boxText,
                                    std::to_string(opt.boxMoney)});
                return 0;
            }
            const char* code = luaL_optstring(L, 2, "");
            if (opt.isCoded && (!code || *code == '\0')) {
                gh->fireAddonEvent("GOSSIP_ENTER_CODE", {std::to_string(index)});
                return 0;
            }
            if (gh->getMoneyCopper() < opt.boxMoney) {
                // 0x005216f0(0x28): ERR_NOT_ENOUGH_MONEY.
                gh->addUIError(game::interfaceString("ERR_NOT_ENOUGH_MONEY", "You don't have enough money."));
                gh->playGameErrorSound("ERR_NOT_ENOUGH_MONEY");
                return 0;
            }
            gh->selectGossipOption(opt.id, code);
            // GOSSIP_CONFIRM_CANCEL (282) after the send, which is where the
            // client raises it - 0x0058af10, just past the write of
            // CMSG_GOSSIP_SELECT_OPTION (0x17c) - and with no argument at all.
            // uiparent.lua:935 answers it exactly as it answers GOSSIP_CLOSED:
            // hide the price dialog and the code dialog both. Without it an
            // unanswered popup of the other kind stays on screen through the
            // option that was actually taken, and its button then answers a
            // conversation that has already moved on.
            gh->fireAddonEvent("GOSSIP_CONFIRM_CANCEL");
            return 0;
        }},
                {"GetNumGossipAvailableQuests", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) { return luaReturnZero(L); }
            // 0x0058a960 -> 0x0058a5d0: every icon but 3 and 4, the same split
            // as the list itself (the count left icon 3 in both lists).
            lua_pushnumber(L, countGossipQuests(L, /*available=*/true, QuestList::Gossip));
            return 1;
        }},
                {"GetNumGossipActiveQuests", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) { return luaReturnZero(L); }
            // 0x0058a9a0 -> 0x0058a6c0: icon 3 or 4.
            lua_pushnumber(L, countGossipQuests(L, /*available=*/false, QuestList::Gossip));
            return 1;
        }},
                {"CloseGossip", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->closeGossip();
            return 0;
        }},
                // InviteUnit(unit or name), UninviteUnit(unit or name): a
                // unit token invites that unit by its name (unit_or_name.hpp).
                // InviteUnit(unit or name [, tank, healer, damage]) (0x0051a6e0):
                // a name past 48 characters is "Name too long", and the three
                // flags, read as the client reads one, ride in the invite as
                // its role mask - 2, 4 and 8.
                {"InviteUnit", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh || !lua_isstring(L, 1)) return 0;
            const std::string name = unitOrNameArg(L, gh, lua_tostring(L, 1));
            if (name.size() > 48) return luaL_error(L, "Name too long");
            gh->inviteToGroup(name, groupRolesArg(L, 2));
            return 0;
        }},
                // UninviteUnit(name [, reason]) - the reason is argument two, and
                // it is not decoration. 0x0051a7a0 reads it into a buffer of its
                // own before it resolves the name, and the packet it then builds
                // (0x006d43c0) puts that buffer behind the guid: the reason of a
                // kick rides to the realm in the same send as the kick itself.
                // The one caller that types one is the boot-vote popup
                // (staticpopup.lua:2777,2791, `maxLetters = 64`), which is also
                // the client's own length limit on the field.
                {"UninviteUnit", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // 0x0051a7a0: insecure code only inside a hardware event.
            if (gh && !taint::allowedInHardwareEvent(L)) return 0;
            if (!gh) return 0;
            // A number reads as its own text, as FUN_0084e0e0's tostring-style
            // read of argument two does; nothing there rejects a type.
            const std::string reason = lua_isstring(L, 2) ? lua_tostring(L, 2) : std::string();
            // No unit is the target (0x0060abf0 with its third argument 1).
            const char* who = lua_tostring(L, 1);
            std::string token = who && *who ? who : "target";
            toLowerInPlace(token);
            // A unit token is its unit (T499 b: 'player' is the player's own
            // guid); anything else a name, resolved or not sent at all.
            if (const uint64_t guid = resolveUnitGuid(gh, token)) gh->uninviteGuid(guid, reason);
            else gh->uninvitePlayer(unitOrNameArg(L, gh, who && *who ? who : "target"), reason);
            return 0;
        }},
                {"LeaveParty", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh) gh->leaveGroup();
            return 0;
        }},
                // FollowUnit(unit, exactMatch) - and this one matters more than
                // it looks.
                //
                // FrameXML owns every follow command: SLASH_FOLLOW1 through 7
                // are /f, /follow and /fol, and the client's chat tries
                // SlashCmdList before its own registry and returns as soon as a
                // handler is found - so all three landed on this no-op and the
                // client's working /follow never ran. Following was simply
                // broken from chat.
                //
                // 0x005224c0 hands the argument to the name resolver twice: as
                // a player first (mask 0x10, mode 3) and only then as any unit
                // (mask 8, mode 0), which is what "/follow Bob" reaching the
                // player rather than somebody's pet comes from. The two lines a
                // follow can end on are kNoTarget and kUnitNotFound - the first
                // for an empty argument or the word "target", the second for a
                // name nobody near answers - and which one it is comes out of
                // that same pair.
                {"FollowUnit", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            std::string who(luaL_optstring(L, 1, ""));
            toLowerInPlace(who);
            const bool exact = luaClientSwitchArg(L, 2, false);
            // An empty text and the word "target" are both answered by the
            // token half of the resolver - 0x0060abf0 with its third argument
            // set hands back the unit the client is looking at - and
            // followTarget() is the routine that says ERR_GENERIC_NO_TARGET when
            // there is none, so the complaint stays with it. Every other token
            // goes through resolveUnitGuid before the walk does.
            if (who.empty() || who == "target") { gh->followTarget(); return 0; }
            uint64_t guid = resolveUnitGuid(gh, who);
            if (!guid) guid = resolveNamedUnit(gh, who, exact, true);
            if (!guid) guid = resolveNamedUnit(gh, who, exact, false);
            if (guid) {
                gh->followGuid(guid);
                return 0;
            }
            gh->sayGameError(server_notice::kUnitNotFound);
            gh->playGameErrorSound(server_notice::kUnitNotFound.key);
            return 0;
        }},
                // Inspect and duel, both of which unitpopup.lua calls straight
                // out of the unit right-click menu - and neither was bound at
                // all, so choosing either raised. A missing global is worse
                // than a stub: an unanswered call throws where an unfired event
                // only goes unheard.
                {"InspectUnit", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* unit = luaL_optstring(L, 1, "target");
            if (!gh || !unit) return 0;
            std::string uid(unit);
            toLowerInPlace(uid);
            if (const uint64_t guid = resolveUnitGuid(gh, uid)) gh->inspectUnit(guid);
            return 0;
        }},
                // The achievement comparison the same menu offers. The query
                // goes out with the inspect above, and there is no comparison
                // window to show it in - but it is bound rather than absent so
                // that picking it does nothing instead of throwing.
                {"InspectAchievements", [](lua_State* L) -> int { (void)L; return 0; }},

                // ---- The rest of what the unit right-click menu calls ----
                //
                // UnitPopup_ShowMenu asks several of these while deciding which
                // entries to show, so a missing one does not skip an entry - it
                // throws part way through building the menu and there is no
                // menu at all. Right-clicking the player's own frame reached
                // GetPVPDesired that way.
                //
                // Everything here is either answered properly or answered
                // safely. A conservative answer hides a menu entry; a missing
                // global breaks the whole menu.
                {"GetPVPDesired", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            bool on = false;
            if (gh) {
                // 0x0051bca0: PLAYER_FLAGS 0x200, the player's own wish for PvP
                // (PLAYER_FLAGS_IN_PVP), not whether the unit is flagged now.
                const uint16_t idx = game::fieldIndex(game::UF::PLAYER_FLAGS);
                if (auto e = gh->getEntityManager().getEntity(gh->getPlayerGuid()); e && idx != 0xFFFF)
                    on = (e->getField(idx) & 0x200u) != 0;
            }
            lua_pushnumber(L, on ? 1 : 0);   // the menu compares it against 1 and 0
            return 1;
        }},
                // SetPVP(state) (0x005168b0): CMSG_TOGGLE_PVP always carrying
                // the state - the number rounded, as a byte, and 0 for anything
                // else, SetPVP(true) included - which the server sets rather
                // than toggles. (WoWee toggled when the state differed.)
                {"SetPVP", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const uint8_t state = lua_isnumber(L, 1)
                ? static_cast<uint8_t>(std::lround(lua_tonumber(L, 1)) & 0xff) : 0;
            gh->setPvpState(state);
            return 0;
        }},
                {"UnitIsInMyGuild", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: UnitIsInMyGuild(\"name\")");   // 0x0060c550
            auto* gh = getGameHandler(L);
            if (!gh) return luaReturnNil(L);
            // A player in sight by its guild; else the name of the unit - the
            // target for "" - or the text itself, in the roster.
            std::string name = lua_tostring(L, 1);
            const auto unit = unitAskedOrTarget(L, gh, 1);
            if (unit && !game::unit_target::askedNoUnit(*unit)) {
                const uint32_t mine = gh->getEntityGuildId(gh->getPlayerGuid());
                if (mine != 0 && gh->getEntityGuildId(*unit) == mine) { luaPushOneOrNil(L, 1); return 1; }
                if (const std::string n = gh->lookupName(*unit); !n.empty()) name = n;
            }
            const std::string wanted = [&name] { std::string n = name; toLowerInPlace(n); return n; }();
            bool found = false;
            for (const auto& m : gh->getGuildRoster().members) {
                std::string n = m.name;
                toLowerInPlace(n);
                if (n == wanted) { found = true; break; }
            }
            luaPushOneOrNil(L, found);
            return 1;
        }},
                // Answered no rather than left missing. Each hides one menu
                // entry, which is what should happen for something this client
                // cannot do - party promotion and demotion, channel moderation,
                // granting levels, reporting chat, and the recruit-a-friend and
                // Battle.net pieces have no client support behind them.
                // A pet can be named once, after the first tame, and the
                // client has tracked that all along - PET_RENAMEABLE is fired
                // and this answered no regardless, so the unit menu never
                // offered it.
                // PetCanBeRenamed() (0x005d38c0): the pet (the first of the
                // player's controlled units, 0x00c23500) summoned by the player
                // (its UNIT_FIELD_SUMMONEDBY, +0x20 of its unit fields) with
                // UNIT_CAN_BE_RENAMED - bit 0x01 of UNIT_FIELD_BYTES_2's third
                // byte (+0x1d2) - set by the server. Not the one-shot
                // SMSG_PET_RENAMEABLE note (T350): it was nil for a renameable
                // pet after a relog and 1 for any pet once one was offered.
                {"PetCanBeRenamed", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            bool can = false;
            if (gh && gh->getPetGuid() != 0) {
                const auto pet = gh->getEntityManager().getEntity(gh->getPetGuid());
                const uint16_t lo = game::fieldIndex(game::UF::UNIT_FIELD_SUMMONEDBY_LO);
                const uint16_t hi = game::fieldIndex(game::UF::UNIT_FIELD_SUMMONEDBY_HI);
                const uint16_t bytes2 = game::fieldIndex(game::UF::UNIT_FIELD_BYTES_2);
                if (pet && pet->isUnit() && lo != 0xFFFF && hi != 0xFFFF && bytes2 != 0xFFFF) {
                    const uint64_t summoner = static_cast<uint64_t>(pet->getField(lo)) |
                                              (static_cast<uint64_t>(pet->getField(hi)) << 32);
                    can = summoner == gh->getPlayerGuid() && ((pet->getField(bytes2) >> 16) & 0x01u) != 0;
                }
            }
            luaPushOneOrNil(L, can ? 1 : 0);
            return 1;
        }},
                // The other end: PETRENAMECONFIRM's accept calls this, so the
                // naming dialog appeared, took a name, asked for confirmation
                // and then raised on an unbound global. The packet has existed
                // the whole time.
                {"PetRename", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // T506: 0x005d5670's pet checks come first, then a missing or
            // empty name says ERR_NAME_NO_NAME (renamePet).
            const char* name = luaL_optstring(L, 1, "");
            if (gh) gh->renamePet(name ? name : "");
            return 0;
        }},
                // Recruit-a-friend: whether this player may hand a level to that
                // one (0x0051d230, one unit token, answering 1.0 or nothing -
                // never false): the player there and 0x006de9e0 answering 0
                // (GameHandler::referAFriendGrantCheck - reasons 8, 4, 1, 5, 7,
                // 2, 6 and 3, the last the levels left to grant, PLAYER_FIELD_BYTES
                // byte 1: the descriptor block at +0x1008 starts at UNIT_END, so
                // +0x1065 is that byte, which the realm fills) (T514).
                {"CanGrantLevel", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* unit = luaL_optstring(L, 1, "");
            const uint64_t guid = gh ? resolveUnitGuid(gh, lowered(unit)) : 0;
            if (gh && gh->getEntityManager().getEntity(gh->getPlayerGuid()) &&
                gh->referAFriendGrantCheck(guid) == 0)
                lua_pushnumber(L, 1.0);
            else
                lua_pushnil(L);
            return 1;
        }},
                // Whether that line can be reported: it has to be one this
                // client still remembers the sender of, and not one of the
                // player's own. CanComplainChat(lineID), (name) or (name, text)
                // (0x00500c80): the line by its id - rounded - or the newest
                // one that name said, that text when given (0x004fb300).
                {"CanComplainChat", [](lua_State* L) -> int {
            std::string name, text;
            uint32_t lineId = 0;
            if (lua_isnumber(L, 1)) {
                lineId = static_cast<uint32_t>(std::llround(lua_tonumber(L, 1)));
            } else if (lua_isstring(L, 1)) {
                name = lua_tostring(L, 1);
                if (lua_isstring(L, 2)) text = lua_tostring(L, 2);
            } else {
                return luaL_error(L, "Usage: CanComplainChat(lineID) or CanComplainChat(name) or CanComplainChat(name, text)");
            }
            auto* gh = getGameHandler(L);
            auto* chat = gh ? gh->getChatHandler() : nullptr;
            const uint64_t guid = (chat && (lineId || !name.empty()))
                ? chat->findChatLineSender(name, text, lineId) : 0;
            luaPushOneOrNil(L, (guid != 0 && guid != gh->getPlayerGuid()) ? 1 : 0);
            return 1;
        }},
                // 0x0052d000: whether the player may change the difficulty
                // (0x0052cbc0), and whether the last change's cooldown is over.
                {"CanChangePlayerDifficulty", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            lua_pushboolean(L, gh && gh->canChangePlayerDifficulty() ? 1 : 0);
            lua_pushboolean(L, gh && gh->isPlayerDifficultyCoolingDown() ? 0 : 1);
            return 2;
        }},
                // 0x0052e420: a number is required; one who may change it
                // (0x0052cbc0) sends 0 normal or 1 heroic (0x0052d8d0).
                {"ChangePlayerDifficulty", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetPlayerDifficulty(\"difficulty\")");
            auto* gh = getGameHandler(L);
            if (!gh || !gh->canChangePlayerDifficulty()) return 0;
            const uint32_t difficulty = static_cast<uint32_t>(lua_tonumber(L, 1));
            if (difficulty < 2) gh->changePlayerDifficulty(difficulty);
            return 0;
        }},
                // IsSilenced(name) (0x004ffb50): whether the named player may
                // not speak in the channel the panel has selected. The name
                // becomes a guid pair - off a unit object when one answers it,
                // else from the name alone (0x0060abf0) - and that pair is
                // looked for in the roster rows the selected channel was filled
                // with (stride 0x18, guid pair at +8/+0xc, flags byte at +0x10):
                // a row with bit 0x10 clear answers 1, a row with the bit set
                // and no row at all both answer nil.
                //
                // It is a voice mute, and nothing here has voice chat to mute:
                // its two consumers are the unit menu's CHAT_SILENCE and
                // CHAT_UNSILENCE (unitpopup.lua:854,866), and both are hidden
                // before the question is asked, by IsVoiceChatEnabled() and
                // GetVoiceStatus(name). IsDisplayChannelModerator is asked by
                // those same two branches and has a menu of its own elsewhere,
                // so it is answered for real - in lua_system_api.cpp, beside the
                // selected-channel state it reads. One name is registered once;
                // two registrations of it would be settled by load order.
                {"IsSilenced", [](lua_State* L) -> int { luaPushOneOrNil(L, 0); return 1; }},
                // PromoteToLeader(name, exactMatch) - /promote, /pr, and the
                // unit menu's "Promote to Leader". The client had no outgoing
                // side for this at all: SMSG_GROUP_SET_LEADER was handled and
                // CMSG was never sent, so leadership could be received and never
                // given.
                //
                // 0x00573e10 wants a string for the first argument and raises
                // its Usage line when it does not get one; the second argument
                // is the exactMatch flag, which the menu sets and a typed
                // "/pr Bo" does not.
                {"PromoteToLeader", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            if (!lua_isstring(L, 1))
                return luaL_error(L, "Usage: PromoteToLeader(name)");
            const std::string name(lua_tostring(L, 1));
            // The client's walk scores *every* candidate at a zero-length text,
            // which is a choice between strangers rather than between members;
            // the roster-scoped version below would have to guess which member
            // that meant, so an empty argument asks for nothing.
            if (name.empty()) return 0;
            if (const uint64_t guid =
                    resolveGroupMember(gh, name, luaClientSwitchArg(L, 2, false)))
                gh->promoteToLeader(guid);
            return 0;
        }},
                // Raid assistant, given and taken. The unit menu passes a
                // *name* rather than a unit token - PromoteToAssistant(fullname,
                // 1) - and the group roster is the one place a name can be
                // turned into a guid here, which is also the only place it needs
                // to be: assistant is a thing only a group member can hold.
                //
                // Both were no-ops while the opcode sat in all three expansion
                // maps, so the entry appeared in the menu and did nothing.
                {"PromoteToAssistant", [](lua_State* L) -> int {
            setGroupAssistantByName(L, true);
            return 0;
        }},
                {"DemoteAssistant", [](lua_State* L) -> int {
            setGroupAssistantByName(L, false);
            return 0;
        }},
                // GrantLevel (0x00523160): one unit token, 0x006de9e0 asked
                // again; a clean answer with the player there sends
                // CMSG_GRANT_LEVEL with the packed guid, any other is said on
                // the spot (0x005219e0, no name) and nothing goes (T514).
                {"GrantLevel", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) return 0;
            const char* unit = luaL_optstring(L, 1, "");
            const uint64_t guid = resolveUnitGuid(gh, lowered(unit));
            const int reason = gh->referAFriendGrantCheck(guid);
            if (reason == 0 && gh->getEntityManager().getEntity(gh->getPlayerGuid())) {
                gh->grantLevel(guid);
                return 0;
            }
            gh->sayReferAFriendError(reason, "");
            return 0;
        }},
                // Whether the player passes on every loot roll. The setter
                // accepted and forgot, and the getter beside it answered a
                // flat false - so the unit menu's "Opt out of loot" entry
                // never showed a tick and never turned itself off again.
                {"SetOptOutOfLoot", [](lua_State* L) -> int {
            // 0x0052cf00: kept, sent, and said in the chat frame.
            const bool out = lua_toboolean(L, 1) != 0;
            optOutOfLoot() = out;
            if (auto* gh = getGameHandler(L)) {
                gh->sendOptOutOfLoot(out);
                gh->addSystemChatMessage(out
                    ? game::interfaceString("OPT_OUT_LOOT_TOGGLE_ON", "You are now passing on all loot.")
                    : game::interfaceString("OPT_OUT_LOOT_TOGGLE_OFF", "You are no longer passing on all loot."));
            }
            return 0;
        }},
                {"GetOptOutOfLoot", [](lua_State* L) -> int {
            luaPushOneOrNil(L, optOutOfLoot() ? 1 : 0);
            return 1;
        }},
                // Both send a real opcode now; sendSetDifficulty used to write
                // CMSG_CHANGEPLAYER_DIFFICULTY, which the server reads off the
                // wire and throws away.
                // The menu row, which counts from one, less one for the wire,
                // which counts from zero. Sent as it came, picking Normal set
                // Heroic, and picking Heroic sent 2 - which the server tests
                // against MAX_DUNGEON_DIFFICULTY and drops, so it did nothing.
                // SetDungeonDifficulty (0x00526050): the row less one, 0 or 1,
                // kept before the server is asked.
                {"SetDungeonDifficulty", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetDungeonDifficulty(difficulty)");
            auto* gh = getGameHandler(L);
            const auto difficulty = static_cast<uint32_t>(std::llround(lua_tonumber(L, 1) - 1.0));
            if (gh) gh->setDungeonDifficulty(difficulty);
            return 0;
        }},
                // SetRaidDifficulty (0x005261a0): the row less one, 0 to 3,
                // kept before the server is asked; the leader's only.
                {"SetRaidDifficulty", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: SetRaidDifficulty(difficulty)");
            auto* gh = getGameHandler(L);
            const auto difficulty = static_cast<uint32_t>(std::llround(lua_tonumber(L, 1) - 1.0));
            if (gh) gh->setRaidDifficulty(difficulty);
            return 0;
        }},
                                {"ChannelBan", [](lua_State* L) -> int { return channelCommand(L, game::Opcode::CMSG_CHANNEL_BAN, "ChannelBan"); }},
                                {"ChannelKick", [](lua_State* L) -> int { return channelCommand(L, game::Opcode::CMSG_CHANNEL_KICK, "ChannelKick"); }},
                                {"ChannelModerator", [](lua_State* L) -> int { return channelCommand(L, game::Opcode::CMSG_CHANNEL_MODERATOR, "ChannelModerator"); }},
                                {"ChannelUnmoderator", [](lua_State* L) -> int { return channelCommand(L, game::Opcode::CMSG_CHANNEL_UNMODERATOR, "ChannelUnmoderator"); }},
                // SetChannelOwner(channel, name) - the same two strings the
                // eight moderation commands send, on an opcode that was mapped
                // and never built.
                {"SetChannelOwner", [](lua_State* L) -> int { return channelCommand(L, game::Opcode::CMSG_CHANNEL_SET_OWNER, "SetChannelOwner"); }},
                {"BNSetToonBlocked",          [](lua_State* L) -> int { (void)L; return 0; }},

                // ---- What the summon and resurrect popups read ----
                //
                // These two prompts were handed to FrameXML so they would stop
                // being asked twice, and that put their text and timer
                // functions on a live path for the first time. Both were
                // missing, so the summon popup threw in its OnShow and
                // ShowResurrectRequest threw before it could show anything -
                // the handover fixed a duplicate and replaced it with a raise.
                // The client reads this one out of its guid store on every call
                // (0x00516510), so a name learned between the request and the
                // popup still lands in the sentence; an unknown caster answers the
                // empty string there, which is what this does rather than naming
                // the guid.
                {"GetSummonConfirmSummoner", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            std::string who = gh ? gh->getSummonerName() : std::string();
            if (who.empty() && gh) who = gh->lookupName(gh->getSummonerGuid());
            lua_pushstring(L, who.c_str());
            return 1;
        }},
                // Whole seconds, because that is what the client answers: it keeps
                // the request's end as one absolute stamp (`now + the ms length`,
                // 0x00513bf0) and hands back `(stamp - clock) / 1000` with integer
                // division (0x005164b0). The popup reads this once in OnShow and
                // counts down on its own afterwards, then ceils what it prints -
                // so the fraction WoWee's own timer carries would round the first
                // sentence a second up from what the client shows.
                {"GetSummonConfirmTimeLeft", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const float sec = gh ? gh->getSummonTimeoutSec() : 0.0f;
            lua_pushnumber(L, sec > 0.0f ? static_cast<double>(static_cast<int>(sec)) : 0.0);
            return 1;
        }},
                // The destination's name, read from the area the request carried
                // (kept now, not thrown away with the log line). The popup
                // formats it into "X is summoning you to Y", so this answers the
                // empty string rather than nil - nil would concatenate into a
                // raise - which is also exactly the client's own answer for an id
                // its AreaTable cache has no row for (0x00516580, and 0x009e14ff
                // is a bare NUL).
                {"GetSummonConfirmAreaName", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const std::string area = gh ? gh->getAreaName(gh->getSummonAreaId()) : std::string();
            lua_pushstring(L, area.c_str());
            return 1;
        }},
                // Asked every frame by the summon popup's OnUpdate, which
                // greys the accept button on `UnitAffectingCombat("player") or
                // (not PlayerCanTeleport())`. The client does second-guess the
                // realm here, off one dword: 0x0060d8f0 casts the local player
                // object, reads UNIT_FIELD_FLAGS (blob +0xd4, wire 0x3b - the
                // same dword GetPVPDesired two rows above reads 0x1000 out of),
                // and answers true only while none of 0x40000, 0x400000 and
                // 0x800000 stands - the three states a character is not in
                // control of their own movement in, which this repository
                // already names stunned / confused / fleeing (pet_action.hpp,
                // appearance_composer.cpp). A summon landing on a character in
                // one of them would drop them wherever the spell put them, so
                // the popup waits out the crowd control instead of offering the
                // button; a flat true here offered it anyway.
                {"PlayerCanTeleport", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const uint16_t flags = game::fieldIndex(game::UF::UNIT_FIELD_FLAGS);
            const auto e = gh && flags != 0xFFFF
                               ? gh->getEntityManager().getEntity(gh->getPlayerGuid())
                               : nullptr;
            if (!e) { lua_pushboolean(L, 0); return 1; }
            constexpr uint32_t kOutOfControl = 0x40000u | 0x400000u | 0x800000u;
            const bool can = (e->getField(flags) & kOutOfControl) == 0;
            lua_pushboolean(L, can ? 1 : 0);
            return 1;
        }},
                // Which of three resurrect popups to raise. Both false picks
                // RESURRECT_NO_TIMER, the plain "accept?" prompt, which is the
                // right one for a player casting a resurrect - sickness and the
                // release timer belong to the spirit healer path, which this
                // client answers itself.
                // Which of the three resurrect dialogs is raised. Both
                // answered false, so ShowResurrectRequest always took the last
                // branch and offered the no-timer one - the variant that does
                // not warn about sickness and does not run out. The flag that
                // decides has been on the wire the whole time, four bytes past
                // where this client was reading.
                {"IsIgnored",        lua_IsIgnoredContact<0x2>},
                {"IsIgnoredOrMuted", lua_IsIgnoredContact<0x2 | 0x4>},
                {"ResurrectHasSickness", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            luaPushOneOrNil(L, (gh && gh->resurrectHasSickness()) ? 1 : 0);
            return 1;
        }},
                {"ResurrectHasTimer", [](lua_State* L) -> int {
            // 0x00515a00: never on an arena's map (0x00bea570 == 4), else the
            // offer's timer flag (0x00c9eac4).
            auto* gh = getGameHandler(L);
            luaPushOneOrNil(L, (gh && gh->currentMapInstanceType() != 4 && gh->resurrectHasTimer()) ? 1 : 0);
            return 1;
        }},
                // ResurrectGetOfferer() (0x00515950): the name cache's name for
                // the caster SMSG_RESURRECT_REQUEST named (DAT_00c9eab8, set at
                // 0x006dbd00, let go once answered, 0x006d1d30); nil without
                // one or a name for it. A spirit healer's offer is not one.
                {"ResurrectGetOfferer", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const uint64_t caster = gh ? gh->resurrectCasterGuidRef() : 0;
            if (caster != 0 && gh->resurrectRequestPendingRef()) {
                const std::string& name = gh->lookupName(caster);
                if (!name.empty()) { lua_pushstring(L, name.c_str()); return 1; }
                // Asked for, and the answer raises RESURRECT_REQUEST with the
                // name it found (0x00515900).
                gh->askNameThen(caster, "ResurrectGetOfferer", [gh](bool, const std::string& found) {
                    if (!found.empty()) gh->fireAddonEvent("RESURRECT_REQUEST", {found});
                });
            }
            lua_pushnil(L);
            return 1;
        }},
                // StaticPopup_Show calls this on *every* popup, before it does
                // anything else: `if ( InCinematic() and not
                // info.interruptCinematic )`. It was unbound, so every popup
                // raised there and none of them appeared - and handing the
                // confirmation prompts to FrameXML is what put that call on a
                // live path. The resurrect dialog was the visible half; the
                // group invite, the summon, the talent wipe and the delete-item
                // confirmation were all going the same way.
                //
                // 1 while a cinematic runs, else nil (0x00516760).
                // ---- The death and release popup ----
                //
                // StaticPopupDialogs["DEATH"] is raised every time the player
                // dies, and its OnShow calls HasSoulstone while its OnAccept
                // calls RepopMe and CannotBeResurrected. All three were
                // unbound, so the release popup raised in OnShow and never
                // appeared - and releasing spirit from it was impossible even
                // if it had.
                {"RepopMe", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->releaseSpirit();
            return 0;
        }},
                // The text for the second button, or nil for no button at all
                // (staticpopup.lua:1131 sets the label, :1183 decides whether the
                // button is there, :1174 whether it is enabled).
                //
                // 0x0051acd0 answers only while the local player is dead - the
                // test is health below one, the field blob's +0x48 being
                // UNIT_FIELD_HEALTH (blob dword 18, wire 24; a ghost has 1, and
                // the client answers nil for it) - and what it answers is a spell
                // name, not a phrase: the id sitting in PLAYER_SELF_RES_SPELL,
                // queried through the spell store, or "UNKNOWN" when that query
                // fails.  A soulstone is therefore its own button, with no packet
                // involved at all.  With the field empty the client scans the
                // spellbook for a self-resurrect spell (0x006d6640 -> 0x006d6560)
                // and names that; here the SMSG_PRE_RESURRECT WoWee already listens
                // for stands in for the scan, and the word is the popup's own
                // USE_SOULSTONE rather than an English literal, so a client in
                // another language keeps the label it gave the button at
                // staticpopup.lua:1128 before OnShow reaches it.
                {"HasSoulstone", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh || !gh->isPlayerDead()) { lua_pushnil(L); return 1; }
            if (const uint32_t spellId = gh->getSelfResSpellId(); spellId != 0) {
                const std::string& name = gh->getSpellName(spellId);
                lua_pushstring(L, name.empty() ? game::interfaceString("UNKNOWN", "Unknown").c_str() : name.c_str());
                return 1;
            }
            if (gh->canSelfRes()) {
                const std::string label = game::interfaceString("USE_SOULSTONE", "Use Soulstone");
                lua_pushstring(L, label.c_str());
                return 1;
            }
            lua_pushnil(L);
            return 1;
        }},
                {"UseSoulstone", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->useSelfRes();
            return 0;
        }},
                // False: the corpse is always recoverable here. Answering true
                // would make the death popup close itself.
                // CannotBeResurrected() (0x00802270): 1 while the player has
                // an aura of type 314 (PREVENT_RESURRECTION), else nil.
                {"CannotBeResurrected", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const auto* sh = gh ? gh->getSpellHandler() : nullptr;
            luaPushOneOrNil(L, sh && sh->unitHasAuraType(gh->getPlayerGuid(), 314));
            return 1;
        }},
                // IsActiveBattlefieldArena is not here. lua_system_api has the
                // one that answers it - whether the current map is an arena,
                // in the two values the caller unpacks - and registers after
                // this file, so it was already the one in use. This copy was a
                // flat false in a single value, dead and one value short of
                // the contract if it had ever won.
                // GetReleaseTimeRemaining (0x00516210) answers one of three
                // things, and none of them is sent as a countdown: seconds left,
                // -1 for "nothing will force a release", or nought. UIParent's
                // PLAYER_DEAD branch shows the death popup on `> 0 or == -1`
                // (uiparent.lua:488), so nought is the one answer that shows no
                // popup at all, and the popup's own OnShow takes the value as
                // its countdown (staticpopup.lua:1130) and swaps in
                // DEATH_RELEASE_NOTIMER when it hears -1. -1 is the answer here:
                // the popup shows, prompt and no countdown.
                //
                // Which of the three the reference picks is decided at the
                // player's death rather than at a release. FUN_006dc070 - run
                // from the local-player branch of the player-state change
                // handler 0x006dc0f0, and from the 0x37a =
                // SMSG_FORCED_DEATH_UPDATE case (0x006e0000.c:2494) - branches
                // on two bits of one byte and one of PLAYER_FLAGS: the byte's
                // 0x10 answers nought, its 0x08 with PLAYER_FLAGS 0x4000 clear
                // stamps a 360000 ms countdown, anything else says there is no
                // timer. The countdown is a tick stamp - FUN_00513a30 writes
                // clock + duration and forces a stamp of nought to 1 so that the
                // "no timer" state stays tellable apart from an expired one - and
                // FUN_00513a60 is what clears it, zeroing the stamp and setting a
                // byte that the binding then reads as -1000 ms, i.e. -1 seconds.
                //
                // Two things this note used to have wrong. The byte is named: it
                // is PLAYER_FIELD_BYTES' first byte, the field blob's dword at
                // +0x1064 - index 1197 of update_fields.json, the same blob whose
                // +8 dword is PLAYER_FLAGS - and WoWee already reads that byte
                // (cast_checks.hpp:175, spell_handler.cpp:2584). Its other
                // readers take bit 1 (0x006d0000.c:9716) and bit 2
                // (0x00730000.c:6651), and 0x00710000.c:11053 hands the whole
                // byte out. And "no instruction raises PLAYER_FLAGS 0x4000" was
                // no evidence that half of the branch is dead: the realm writes
                // PLAYER_FLAGS, as the IsOutOfBounds row below records, so a
                // player the realm puts out of bounds is exactly the case in
                // which the reference answers -1 where it would otherwise have
                // started six minutes.
                //
                // All three answers are answered from here, off the pair
                // GameHandler::decideReleaseTimer writes at a death - see that
                // function for what it reads and for the stamp-forced-to-1 trick
                // that keeps -1 and 0 apart. On the realm WoWee plays against
                // neither of the two bits is set, so the answer in practice is
                // still the -1 it always gave; what changed is that the
                // countdown and the nought are reachable at all, and that a
                // character which has not died answers nought the way the
                // original's zeroed pair does. The decision is stamped before
                // PLAYER_DEAD is fired, which is when the interface asks.
                {"GetReleaseTimeRemaining", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            // With no game handler there has been no death to decide at, and a
            // pair nobody has written is the reference's start-up state: nought.
            lua_pushnumber(L, gh ? gh->releaseTimeRemainingSec() : 0);
            return 1;
        }},
                // Asked from an OnUpdate, so this runs on every frame the
                // popup is up rather than once.
                //
                // The reference (0x006123c0) answers 1 or nil off one bit of the
                // local player's own status dword, and that bit is this very API:
                // taking every "shift and test one bit" of that dword in the
                // decompile and naming the function around it through the
                // client's method tables gives bit 1 AFK, 4 ghost, 5 resting, 9
                // PvP-desired, 12 partial play time, 13 no play time, 14 out of
                // bounds, 17 taxi benchmark, 18 the PvP timer, 25 XP disabled.
                //
                // That dword is the PLAYER_FLAGS update field, reached the way
                // WoWee's own headers write it - the player object's field blob at
                // +0x1008, this dword at +8 (cast_checks.hpp:359,
                // spell_unit_target.hpp:52) - and the bits that list names are the
                // ones the entity watcher already takes off the wire: resting 0x20,
                // PvP 0x200, the play-time pair 0x3000, low-level raid 0x10000,
                // taxi benchmark 0x20000, XP off 0x2000000 (entity_controller.cpp
                // :1768-1835), with 0x40000 the PvP timer lua_IsPVPTimerRunning
                // answers. An earlier reading of this row had it the other way
                // round, as state the client keeps for itself, and took "no
                // instruction carries 0x4000 into that dword" as proof the bit is
                // never raised; the writer is the realm, which is just as well
                // hidden from a scan of the client. So this reads the field the way
                // its siblings do - pushPlayerFlagBit answers 1 with the bit set
                // and nil without it, which is the 0x3ff0000000000000 / pushnil
                // pair the two branches push.
                //
                // WoWee's realm never sets 0x4000, so in play the answer is still
                // nil: nothing here implements out of bounds at all - no test
                // anywhere compares a position to a map's bounds, and no message
                // names the state. The binding was the missing half on this side;
                // the state itself is a realm feature of its own.
                //
                // The one live caller negates it - staticpopup.lua's death popup
                // asks `IsFalling() and not IsOutOfBounds()` at :1171 and disables
                // both buttons while the player falls unless it is already out of
                // bounds - where nil and false read the same.
                {"IsOutOfBounds", [](lua_State* L) -> int {
            return pushPlayerFlagBit(L, 0x4000);
        }},
                {"CheckTalentMasterDist", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            luaPushOneOrNil(L,
                gh && npcWithinInteractRange(gh, gh->getTalentWipeNpcGuid()) ? 1 : 0);
            return 1;
        }},
                // ---- Reached through FrameXML's own calls, not directly ----
                //
                // Found by walking outward from each unbound name to the live
                // file that reaches it, rather than judging by the file the
                // call is written in. That distinction had already cost two
                // live raises: GetQuestGreenRange is written in uiparent.lua
                // and reached from the target frame, GetBindingByKey the same
                // way from static popups.
                //
                // The Battle.net set arrives through the unit menu:
                // UnitPopup_OnUpdate asks CanCooperateWithToon, which calls
                // BNGetToonInfo with nothing guarding it. Answering nothing
                // makes the comparison that follows false, which is the same
                // outcome as having no Battle.net friends.
                {"BNGetToonInfo",               [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNGetFriendInfo",             [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNGetFriendInfoByID",         [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNGetFriendInviteInfo",       [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNGetNumConversationMembers", [](lua_State* L) -> int { lua_pushnumber(L, 0); return 1; }},
                {"BNGetConversationMemberInfo", [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNRequestFOFInfo",            [](lua_State* L) -> int { (void)L; return 0; }},
                // The battleground invitation's countdown, read in a loop from the
                // minimap's battlefield icon while a queue is invited
                // (battlefieldframe.lua:129-150), and the only thing that frame
                // puts on screen: the lowest expiration among the queues, and the
                // bare number under it once ten seconds are left.
                //
                // The client's body is 0x00549b80: the slot (1 and 2 — its store
                // is two records 0x40 apart from DAT_00bea4b8), that record's
                // +0x28 as an absolute millisecond stamp, and the answer
                // `(stamp - 0x0086ae20()) / 1000` in whole seconds, zero for an
                // empty or already-past stamp. That stamp is written only by the
                // status handler for a queue in the invited state — `now + the
                // length the packet carries`, re-armed on every status tick and
                // zeroed in every other state (0x0054ae40, 00540000.c:8544-8548) —
                // and that is a quantity WoWee already parses as
                // BattlefieldStatusData::inviteTimeoutMs and threw away here, so a
                // player invited into a battleground never saw it tick down.
                // A missing or out-of-range index answers 0; the client prints its
                // usage line for no argument and reads nothing, which the interface
                // never reaches (every call site is the loop over the queues).
                {"GetBattlefieldPortExpiration", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: GetBattlefieldPortExpiration(index)");   // 0x00549b80
            auto* gh = getGameHandler(L);
            const int index = static_cast<int>(luaL_optnumber(L, 1, 0));
            const int32_t seconds = (gh && index >= 1) ? gh->battlefieldPortExpirationSec(
                static_cast<size_t>(index - 1)) : 0;
            lua_pushnumber(L, seconds);
            return 1;
        }},
                // The innkeeper's prompt: CONFIRM_BINDER's accept sends the
                // reply, and its OnUpdate hides the popup when the player walks
                // away. Distance to the innkeeper is not tracked, and staying
                // up is the lesser wrong - the server refuses a bind from too
                // far off anyway.
                // 0x0051bf90 -> 0x006d2120 with no guid: the binder held
                // (0x00c9eb20), sent only while within its reach + 4 yards.
                {"ConfirmBinder", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh && npcWithinInteractRange(gh, gh->getBinderGuid())) gh->confirmBinder();
            return 0;
        }},
                // Both are asked from the confirmation's own OnUpdate and both
                // used to answer a flat yes, so neither dialog ever closed
                // itself: walking away from the innkeeper left the bind
                // confirmation on screen, and the server refuses the request
                // that button then sends.
                //
                // Five yards is what the server means by interacting -
                // AzerothCore's INTERACTION_DISTANCE - measured against the
                // npc each dialog names. A dialog whose npc has gone out of
                // sight has no entity to measure, and that answers no for the
                // same reason: it is no longer there to talk to.
                {"CheckBinderDist", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            luaPushOneOrNil(L, gh && npcWithinInteractRange(gh, gh->getBinderGuid()) ? 1 : 0);
            return 1;
        }},
                {"InCinematic", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (gh && gh->inCinematic()) lua_pushnumber(L, 1);
            else lua_pushnil(L);
            return 1;
        }},
                // StopCinematic() (0x00524980): whether or not one runs, the
                // end a cinematic has (0x0051d7c0).
                {"StopCinematic", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->stopCinematic();
            return 0;
        }},
                // UnitIsControlling used to sit here answering false, which the
                // resurrect popups' OnCancel read as "not driving anything" and
                // so re-opened the death dialog. It is answered where the
                // charm-or-summon guid pair is read - lua_unit_api.cpp, beside
                // UnitIsPossessed - and a name registered in two places is
                // settled by load order, so it is registered once.

                // ---- What chatframe.lua's slash commands call ----
                //
                // Forty-eight names in that file were unbound, and unlike the
                // Battle.net set they sit behind no feature flag: each is a
                // slash command handler, so each is a raise the moment someone
                // types that command. That is what kept "chat" out of the
                // candidate list, and binding them is what lets it back in.
                //
                // Implemented where this client can do the thing, answered
                // safely where it cannot. A safe answer makes the command do
                // nothing, which is the honest outcome for a feature that is
                // not there; a missing name takes the chat frame down with it.

                {"GuildInfo", [](lua_State* L) -> int {
            if (auto* gh = getGameHandler(L)) gh->requestGuildInfo();
            return 0;
        }},
                {"GuildSetLeader", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (const char* name = guildCommandName(L, gh); name && gh) gh->setGuildLeader(name);
            return 0;
        }},
                // LoggingChat([on]) (0x004fbc60 with index 0): with an
                // argument, the chat lines written to Logs\WoWChatLog.txt or
                // not; 1 while they are, nil otherwise.
                {"LoggingChat", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            std::optional<bool> enable;
            if (lua_gettop(L) > 0) enable = luaClientSwitchArg(L, 1, false);
            auto* chat = gh ? gh->getChatHandler() : nullptr;
            if (chat && chat->loggingChat(enable)) lua_pushnumber(L, 1);
            else lua_pushnil(L);
            return 1;
        }},
                // LoggingCombat([on]) (0x004fbc60): with an argument, the
                // combat log's lines written to Logs\WoWCombatLog.txt or not;
                // 1 while they are, nil otherwise.
                {"LoggingCombat", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            std::optional<bool> enable;
            if (lua_gettop(L) > 0) enable = luaClientSwitchArg(L, 1, false);
            if (gh && gh->combatLogFeed().loggingCombat(enable)) lua_pushnumber(L, 1);
            else lua_pushnil(L);
            return 1;
        }},
                {"BNIsFriend", lua_BNNothing},
                {"BNIsToonBlocked", lua_BNNothing},
                {"BNGetNumFriendInvites", [](lua_State* L) -> int { lua_pushnumber(L, 0); return 1; }},
                // The three pet-autocast slash commands. They pass the spell by
                // *name*, since that is what the player typed and what
                // SecureCmdOptionParse hands back - the pet bar's own toggle
                // takes a slot and is bound separately.
                //
                // All three through 0x005d5e10 (-1 turns over, 1 / 0 set),
                // which asks the taint check (kind 2) first; the packet carries
                // the state, so enabling one already on sends 1 again.
                {"EnableSpellAutocast",  [](lua_State* L) -> int {
            if (!taint::allowed(L, 2)) return 0;
            return setPetAutocast(L, 1);
        }},
                {"DisableSpellAutocast", [](lua_State* L) -> int {
            if (!taint::allowed(L, 2)) return 0;
            return setPetAutocast(L, 0);
        }},
                {"ToggleSpellAutocast",  [](lua_State* L) -> int {
            if (!taint::allowed(L, 2)) return 0;
            return setPetAutocast(L, -1);
        }},
                // The four chat-window list editors moved to
                // lua_system_api.cpp, beside the chat window store they write
                // to. Two registrations of one name would be settled by load
                // order, so they are not also here.
                                // The eight channel moderation commands. Every one is the
                // same packet - channel name then player name - and none of
                // them was ever sent: the opcodes existed and nothing built
                // them, so /cinvite and the channel entries on the unit menu
                // reached bindings with nothing behind them.
                {"ChannelInvite", [](lua_State* L) -> int { return channelCommand(L, game::Opcode::CMSG_CHANNEL_INVITE, "ChannelInvite"); }},
                                {"ChannelMute", [](lua_State* L) -> int { return channelCommand(L, game::Opcode::CMSG_CHANNEL_MUTE, "ChannelMute"); }},
                                {"ChannelUnmute", [](lua_State* L) -> int { return channelCommand(L, game::Opcode::CMSG_CHANNEL_UNMUTE, "ChannelUnmute"); }},
                                {"ChannelUnban", [](lua_State* L) -> int { return channelCommand(L, game::Opcode::CMSG_CHANNEL_UNBAN, "ChannelUnban"); }},
                // 0x004fea50, 0x004fe830: the channel's name on its opcode.
                {"ChannelToggleAnnouncements", [](lua_State* L) -> int {
            return channelNameCommand(L, game::Opcode::CMSG_CHANNEL_ANNOUNCEMENTS, "ChannelToggleAnnouncements");
        }},
                {"DisplayChannelOwner", [](lua_State* L) -> int {
            return channelNameCommand(L, game::Opcode::CMSG_CHANNEL_OWNER, "DisplayChannelOwner");
        }},
                {"ListChannels", [](lua_State* L) -> int {
                    // /chatlist. The client knows exactly this - which channels
                    // it is in and what number each one has - and answered
                    // nothing, so the command printed nothing and read as a
                    // command that does not exist.
                    //
                    // Members are a separate question this client cannot answer,
                    // which is why ListChannelByName is still inert: it lists who
                    // is in one, and the server is never asked.
                    //
                    // As 0x0050dae0 words it: every joined channel as
                    // "[%d. %s] ", run together into one CHAT_MSG_CHANNEL_LIST
                    // line. This printed "N. Name" lines and "You are not in any
                    // channels." as system lines, in English. With no channel
                    // the client's line is empty, and nothing is shown here.
                    auto* gh = getGameHandler(L);
                    if (!gh) return 0;
                    auto* ch = gh->getChatHandler();
                    if (!ch) return 0;
                    std::string line;
                    for (const auto& s : ch->channelSlots().all()) {
                        if (s.number == 0 || s.pending) continue;
                        line += "[" + std::to_string(s.number) + ". " + s.name + "] ";
                    }
                    gh->addLocalChatLine(game::ChatType::CHANNEL_LIST, line);
                    return 0;
                }},
                // ListChannelByName (0x004fe630): CMSG_CHANNEL_LIST, the roster
                // arriving as SMSG_CHANNEL_LIST.
                {"ListChannelByName", [](lua_State* L) -> int {
            return channelNameCommand(L, game::Opcode::CMSG_CHANNEL_LIST, "ListChannelByName");
        }},
                // SetChannelPassword(channel, password) - the same shape again,
                // and the one place an empty second string is meant: sending
                // no password is how a channel's password is taken off.
                {"SetChannelPassword", [](lua_State* L) -> int {
            // 0x004fe720: two strings, or the usage error.
            if (!lua_isstring(L, 1) || !lua_isstring(L, 2))
                return luaL_error(L, "Usage: SetChannelPassword(\"name\", \"password\")");
            // The channel as 0x004fe160 makes it: a number is the joined
            // channel with that number, one naming none sends nothing.
            auto* gh = getGameHandler(L);
            auto* chat = gh ? gh->getChatHandler() : nullptr;
            const char* ch = lua_tostring(L, 1);
            const char* pass = lua_tostring(L, 2);
            const std::string channel = chat && ch ? chat->resolveChannelArg(ch) : std::string();
            if (!channel.empty())
                gh->channelModeration(game::Opcode::CMSG_CHANNEL_PASSWORD, channel,
                                      pass ? pass : "", /*allowEmptyTarget=*/true);
            return 0;
        }},
                // The four arena team commands. Each is named by a static
                // popup's button and by a slash command - /teaminvite,
                // /teamquit, /teamkick, /teamcaptain - and all four did
                // nothing: the popup closed, the command was accepted, and no
                // packet was sent. The opcodes have been in the maps the whole
                // time with nothing building them.
                //
                // The first argument is the team's position in the list, which
                // is how the interface counts the three bracket sizes; the wire
                // is addressed by the team's own id.
                // ArenaTeamInviteByName / UninviteByName / SetLeaderByName(team,
                // name) and ArenaTeamLeave(team) (0x00515cc0, 0x00515eb0,
                // 0x00515ff0, 0x00515dd0): the team's row, rounded, gives its id -
                // 0 for a row with none, which is still sent - a name, past 48
                // characters "Name too long", none at all nothing sent; each
                // with its usage error.
                {"ArenaTeamInviteByName", [](lua_State* L) -> int {
            return arenaTeamNameCommand(L, "Usage: ArenaTeamInviteByName(team, name)",
                [](game::GameHandler* gh, uint32_t id, const char* n) { gh->arenaTeamInvite(id, n); });
        }},
                {"ArenaTeamLeave", [](lua_State* L) -> int {
            if (!lua_isnumber(L, 1)) return luaL_error(L, "Usage: ArenaTeamLeave(team)");
            auto* gh = getGameHandler(L);
            if (gh) gh->arenaTeamLeave(arenaTeamIdAtIndex(gh, static_cast<int>(std::lround(lua_tonumber(L, 1)))));
            return 0;
        }},
                {"ArenaTeamSetLeaderByName", [](lua_State* L) -> int {
            return arenaTeamNameCommand(L, "Usage: ArenaTeamSetLeaderByName(team, name)",
                [](game::GameHandler* gh, uint32_t id, const char* n) { gh->arenaTeamSetLeader(id, n); });
        }},
                {"ArenaTeamUninviteByName", [](lua_State* L) -> int {
            return arenaTeamNameCommand(L, "Usage: ArenaTeamUninviteByName(team, name)",
                [](game::GameHandler* gh, uint32_t id, const char* n) { gh->arenaTeamRemove(id, n); });
        }},
                {"BNGetConversationInfo",    [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNInviteToConversation",   [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNLeaveConversation",      [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNListConversation",       [](lua_State* L) -> int { (void)L; return 0; }},
                {"BNSendConversationMessage",[](lua_State* L) -> int { (void)L; return 0; }},
                {"BNSendWhisper",            [](lua_State* L) -> int { (void)L; return 0; }},
                // ConsoleExec(command) - the client's console entry point, and
                // the only one this client has, having no console window. FrameXML
                // calls it from two of its own slash commands: SlashCmdList
                // ["RELOAD"] with the single word "reloadui", and SlashCmdList
                // ["CONSOLE"] with whatever was typed after /console (/konsole),
                // which is the whole line, command and argument together.
                //
                // The RELOAD leg: this client's chat tries SlashCmdList before
                // its own registry, so /reload, /reloadui and /rl all landed here
                // and did nothing while the client's own reload sat behind them.
                // Routed to the same request ReloadUI makes.
                {"ConsoleExec", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: ConsoleExec(\"console_command\")");   // 0x00608270
            const std::string typed(luaL_optstring(L, 1, ""));
            std::string cmd = typed;
            toLowerInPlace(cmd);
            if (cmd == "reloadui") {
                if (auto* svc = getLuaServices(L); svc && svc->requestReloadUI) {
                    svc->requestReloadUI();
                }
            }
            // changePlayerDifficulty <0|1> (0x0052d060): sent as it is, with
            // none of ChangePlayerDifficulty's checks; anything else is
            // "Invalid difficulty" on the console, which this client has not.
            namespace dc = wowee::game::difficulty_change;
            const dc::ConsoleLine line = dc::splitConsoleLine(cmd);
            if (line.command == "changeplayerdifficulty") {
                if (const auto difficulty = dc::consoleDifficulty(line.args)) {
                    if (auto* gh = getGameHandler(L)) gh->sendChangePlayerDifficulty(*difficulty);
                } else {
                    LOG_WARNING("Console: Invalid difficulty");
                }
            }
            // The console's own command table, which the line `/console <name>
            // [args]` carries here whole. Cut the way Cmd_Exec cuts it
            // (0x00768900): the command off the front, everything after it as one
            // argument with the spaces taken off both ends. What the command is
            // named by is listed above; those names are this client's commands as
            // well, so they go to the registry rather than being reimplemented
            // here.
            //
            // The argument keeps the case it was typed with while the command is
            // folded: the client compares a name case-insensitively but stores it
            // as spelled, so `/console set MyCVar 1` registers `MyCVar` and
            // answers GetCVar for that spelling from then on. Lowering the whole
            // line - which is what this binding used to do, and what the two legs
            // above still do, harmlessly, since neither reads anything but digits
            // and lowercase letters out of the rest - would have registered
            // `mycvar` instead.
            const dc::ConsoleLine command = dc::splitConsoleLine(typed);
            if (!command.command.empty()) {
                std::string name(command.command);
                toLowerInPlace(name);
                if (consoleCommandHere(name)) {
                    if (auto* svc = getLuaServices(L); svc && svc->runClientChatCommand)
                        svc->runClientChatCommand(name, std::string(command.args));
                } else if (!command.args.empty() && name != "reloadui" &&
                           name != "changeplayerdifficulty") {
                    // Every CVar is a console command of its own name as well
                    // (`/console scriptErrors 1`): with a value it sets the
                    // CVar. Handed to SetCVar, as the options panels set them,
                    // under the name as it was typed (upstream c2ca1927).
                    lua_getglobal(L, "SetCVar");
                    if (lua_isfunction(L, -1)) {
                        const std::string cvarName(command.command);
                        const std::string cvarValue(command.args);
                        lua_pushstring(L, cvarName.c_str());
                        lua_pushstring(L, cvarValue.c_str());
                        if (lua_pcall(L, 2, 0, 0) != 0) lua_pop(L, 1);
                    } else {
                        lua_pop(L, 1);
                    }
                }
            }
            return 0;
        }},
                // The two buttons under the AddOns list. EnableAddOn and
                // DisableAddOn have driven the real setting for a while; these
                // two were left discarding the click, so "Disable All" looked
                // like a button that does not work. They are the same
                // instruction, once per addon.
                //
                // The character argument is ignored for the same reason
                // EnableAddOn ignores it: this client keeps one enabled list,
                // not one per character.
                {"DisableAllAddOns",         [](lua_State* L) -> int {
                    return setAllAddOnsEnabled(L, false);
                }},
                {"EnableAllAddOns",          [](lua_State* L) -> int {
                    return setAllAddOnsEnabled(L, true);
                }},
                // SetTaxiBenchmarkMode([on]) (0x00517b50):
                // CMSG_SET_TAXI_BENCHMARK_MODE and the switch, one byte; the
                // server answers in PLAYER_FLAGS 0x20000.
                {"SetTaxiBenchmarkMode",     [](lua_State* L) -> int {
                    auto* gh = getGameHandler(L);
                    if (!gh || game::wireOpcode(game::Opcode::CMSG_SET_TAXI_BENCHMARK_MODE) == 0xFFFF) return 0;
                    network::Packet packet(game::wireOpcode(game::Opcode::CMSG_SET_TAXI_BENCHMARK_MODE));
                    packet.writeUInt8(luaClientSwitchArg(L, 1, true) ? 1 : 0);
                    gh->sendInterfaceRequest(packet);
                    return 0;
                }},
                // 0x00564b90 asks the taint check (kind 3) before stopping.
                {"StopMacro",                [](lua_State* L) -> int {
                    if (!taint::allowed(L, 3)) return 0;
                    runningMacro().running = false;
                    runningMacro().index = 0;
                    return 0;
                }},
                // The targeting variants this client has no equivalent for.
                // targetEnemy and targetFriend do not filter to players, and
                // one last-target is tracked rather than one per side - so
                // wiring these to the nearest thing would target the wrong
                // unit, which is worse than not answering the command.
                {"TargetLastEnemy", [](lua_State* L) -> int {
                    // Through CGGameUI__Target (0x00524bf0): refused to
                    // insecure code.
                    if (!taint::allowedSecureOnly(L)) return 0;
                    if (auto* gh = getGameHandler(L)) gh->targetLastEnemy();
                    return 0;
                }},
                {"TargetLastFriend", [](lua_State* L) -> int {
                    // Through CGGameUI__Target (0x00524bf0): refused to
                    // insecure code.
                    if (!taint::allowedSecureOnly(L)) return 0;
                    if (auto* gh = getGameHandler(L)) gh->targetLastFriend();
                    return 0;
                }},
                {"TargetNearestEnemyPlayer", [](lua_State* L) -> int {
                    if (!taint::allowedSecureOnly(L)) return 0;   // 0x00524fc0
                    if (auto* gh = getGameHandler(L)) gh->targetNearestEnemyPlayer(wantsReverseArg(L));
                    return 0;
                }},
                {"TargetNearestFriendPlayer", [](lua_State* L) -> int {
                    if (!taint::allowedSecureOnly(L)) return 0;   // 0x00524fc0
                    if (auto* gh = getGameHandler(L)) gh->targetNearestFriendPlayer(wantsReverseArg(L));
                    return 0;
                }},
                {"TargetNearestPartyMember", [](lua_State* L) -> int {
                    if (!taint::allowedSecureOnly(L)) return 0;   // 0x00524fc0
                    if (auto* gh = getGameHandler(L)) gh->targetNearestPartyMember(wantsReverseArg(L));
                    return 0;
                }},
                {"TargetNearestRaidMember", [](lua_State* L) -> int {
                    if (!taint::allowedSecureOnly(L)) return 0;   // 0x00524fc0
                    if (auto* gh = getGameHandler(L)) gh->targetNearestRaidMember(wantsReverseArg(L));
                    return 0;
                }},
                // The duel challenge, from the unit menu and from "/duel Bob"
                // alike: 0x005cf950 puts the argument through the name resolver
                // with mask 0x10 (players only - a duel is not something one
                // starts with a bobcat) and the verb's second argument as the
                // exactMatch flag, which unitpopup sets because it passes a
                // whole name.
                {"StartDuel", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            const char* unit = luaL_optstring(L, 1, "target");
            if (!gh || !unit) return 0;
            std::string uid(unit);
            toLowerInPlace(uid);
            const bool exact = luaClientSwitchArg(L, 2, false);
            uint64_t guid = resolveUnitGuid(gh, uid);
            if (!guid) guid = resolveNamedUnit(gh, uid, exact, true);
            if (guid) gh->proposeDuel(guid);
            return 0;
        }},
                // RandomRoll("min", "max") (0x00516610): both strings - numbers
                // count - or the usage error, each read as atoi reads one; 0
                // and 0, a negative minimum, a minimum past the maximum or a
                // maximum past 1000000 send nothing. No defaults: the slash
                // command supplies them.
                {"RandomRoll", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1) || !lua_isstring(L, 2))
                return luaL_error(L, "Usage: RandomRoll(\"max\") or RandomRoll(\"min\", \"max\")");
            const int mn = std::atoi(lua_tostring(L, 1));
            const int mx = std::atoi(lua_tostring(L, 2));
            if ((mn == 0 && mx == 0) || mn < 0 || mn > mx || mx > 1000000) return 0;
            if (auto* gh = getGameHandler(L))
                gh->randomRoll(static_cast<uint32_t>(mn), static_cast<uint32_t>(mx));
            return 0;
        }},
                {"JoinChannelByName", lua_JoinChannelByName},
                {"JoinTemporaryChannel", lua_JoinChannelByName},
                // 0x005096d0: a string or the usage error.
                {"LeaveChannelByName", [](lua_State* L) -> int {
            if (!lua_isstring(L, 1)) return luaL_error(L, "Usage: LeaveChannelByName(\"name\")");
            auto* gh = getGameHandler(L);
            const char* name = lua_tostring(L, 1);
            if (gh) gh->leaveChannel(name);
            return 0;
        }},
                // GetChannelName(indexOrName) → id, name, instanceID
                //
                // Three values, and the first is a NUMBER. This was returning
                // the seven-value shape GetChannelDisplayInfo uses, so the
                // channel number came back as the channel's name and
                // chatframe.lua compared a string to a number -
                // `if ( channelNum <= 0 )` - which raises rather than failing
                // quietly. Addressing a channel by number, "/1 hello", went
                // through exactly that line.
                //
                // Zero means "not in that channel", which is what every caller
                // tests for.
                {"GetChannelName", [](lua_State* L) -> int {
            auto* gh = getGameHandler(L);
            if (!gh) { lua_pushnumber(L, 0); lua_pushnil(L); lua_pushnumber(L, 0); return 3; }
            auto* ch = gh->getChatHandler();
            // 0x004fe850: a number is the joined slot with that number, a
            // name any slot of that name; the answer is the slot's number,
            // its name - the server's, "Allgemein - Dalaran" - and its
            // instance.
            const game::chat_channels::Slot* slot = nullptr;
            if (ch && lua_isnumber(L, 1)) {
                slot = ch->channelSlots().joinedByNumber(static_cast<int>(lua_tonumber(L, 1)));
            } else if (const char* wanted = ch ? lua_tostring(L, 1) : nullptr) {
                slot = ch->channelSlots().byName(wanted);
            }
            if (!slot) {
                lua_pushnumber(L, 0);
                lua_pushnil(L);
                lua_pushnumber(L, 0);
                return 3;
            }
            lua_pushnumber(L, slot->number);
            lua_pushstring(L, slot->name.c_str());
            lua_pushnumber(L, slot->instanceId);
            return 3;
        }},
    };
    for (const auto& [name, func] : api) {
        lua_pushcfunction(L, func);
        lua_setglobal(L, name);
    }
}

} // namespace wowee::addons
