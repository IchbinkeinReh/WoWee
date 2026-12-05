#include "core/app_clock.hpp"
#include "core/crt_round.hpp"
#include "game/client_text_copy.hpp"
#include "game/lfg_roles.hpp"
#include "game/group_defines.hpp"
#include "core/local_time.hpp"
#include "game/item_text.hpp"
#include "game/social_handler.hpp"
#include "game/reaction_refresh.hpp"
#include "game/battleground_flag.hpp"
#include "core/config_paths.hpp"
#include <string_view>
#include "addons/lua_api_registrations.hpp"
#include "ui/framexml_takeover.hpp"
#include "game/game_handler.hpp"
#include "mcp/gate.hpp"
#include "game/game_utils.hpp"
#include "game/interface_text.hpp"
#include "game/inventory_handler.hpp"
#include "game/entity.hpp"
#include "game/packet_parsers.hpp"
#include "game/power_prediction.hpp"
#include "game/reputation_standing.hpp"
#include "game/update_field_table.hpp"
#include "game/chr_names.hpp"
#include "game/opcode_table.hpp"
#include "audio/audio_coordinator.hpp"
#include "audio/ui_sound_manager.hpp"
#include "network/world_socket.hpp"
#include "rendering/renderer.hpp"
#include "core/logger.hpp"
#include "core/application.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/dbc_loader.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <set>
#include <utility>
#include <vector>

namespace wowee {
namespace game {

namespace {

std::filesystem::path guildNameCachePath() {
    // The config folder, as settings.cfg: $HOME/.wowee cannot be written on iOS.
    return std::filesystem::path(core::getConfigRoot()) / "guild_names.tsv";
}

// The three places 0x005216f0 sends a game error, as its table at 0x00ac8af0
// says for each one: a system line (0x00509dd0, CHAT_MSG_SYSTEM), the yellow
// UI_INFO_MESSAGE (event 0xbc) or the red UI_ERROR_MESSAGE (event 0xbb). The
// words are the interface's ERR_* string with the arguments put in.
enum class ErrTo { Chat, Info, Error };

void showGameError(GameHandler& gh, ErrTo to, const std::string& text) {
    if (text.empty()) return;
    switch (to) {
        case ErrTo::Chat:  gh.addSystemChatMessage(text); break;
        case ErrTo::Info:  gh.addUIInfoMessage(text); break;
        case ErrTo::Error: gh.addUIError(text); break;
    }
}

void gameError(GameHandler& gh, ErrTo to, const char* key, const char* enUS,
               const std::vector<std::string>& args = {}) {
    // Its sound first - the character's line, or the row's named sound -
    // as 0x005216f0 plays it before the words are made, wherever they go.
    gh.playGameErrorSound(key);
    showGameError(gh, to, interfaceFormat(key, enUS, args));
}

/// A duration in milliseconds as 0x0061a9e0 words it with the
/// INT_SPELL_DURATION prefix and rounding up: seconds under a minute, then
/// minutes, hours and days, sixty minutes reading as one hour and twenty-four
/// hours as one day.
std::string spellDurationText(uint64_t ms) {
    constexpr uint64_t kMinute = 60000, kHour = kMinute * 60, kDay = kHour * 24;
    const auto up = [](uint64_t v, uint64_t unit) { return v == 0 ? 0 : (v - 1) / unit + 1; };
    const char* key = "INT_SPELL_DURATION_SEC";
    const char* enUS = "%d sec";
    uint64_t n = ms / 1000;
    if (ms >= kDay) {
        n = up(ms, kDay); key = "INT_SPELL_DURATION_DAYS"; enUS = "%d |4day:days;";
    } else if (ms >= kHour) {
        n = up(ms, kHour);
        if (n == 24) { n = 1; key = "INT_SPELL_DURATION_DAYS"; enUS = "%d |4day:days;"; }
        else { key = "INT_SPELL_DURATION_HOURS"; enUS = "%d |4hour:hours;"; }
    } else if (ms >= kMinute) {
        n = up(ms, kMinute);
        if (n == 60) { n = 1; key = "INT_SPELL_DURATION_HOURS"; enUS = "%d |4hour:hours;"; }
        else { key = "INT_SPELL_DURATION_MIN"; enUS = "%d min"; }
    }
    return interfaceFormat(key, enUS, {std::to_string(n)});
}

/// An instance's name as 0x004fe070 gives it: Map.dbc's, followed by the
/// difficulty (DUNGEON_NAME_WITH_DIFFICULTY) where MapDifficulty.dbc names one
/// for that map and difficulty - "Naxxramas (25 Spieler)". The map's number
/// where Map.dbc has no name, as 0x0050ccd0 prints it.
std::string instanceLabel(GameHandler& gh, uint32_t mapId, uint32_t difficulty) {
    std::string name = gh.getMapName(mapId);
    if (name.empty()) return std::to_string(mapId);
    auto* am = gh.services().assetManager;
    auto dbc = am && am->isInitialized() ? am->loadDBC("MapDifficulty.dbc") : nullptr;
    if (!dbc || !dbc->isLoaded() || dbc->getFieldCount() <= 22) return name;
    // 0=ID, 1=MapID, 2=Difficulty, 22=Difficultystring (a GlobalStrings key).
    for (uint32_t i = 0; i < dbc->getRecordCount(); ++i) {
        if (dbc->getUInt32(i, 1) != mapId || dbc->getUInt32(i, 2) != difficulty) continue;
        const std::string key = dbc->getString(i, 22);
        if (key.empty()) break;
        return interfaceFormat("DUNGEON_NAME_WITH_DIFFICULTY", "%1$s (%2$s)",
                               {name, interfaceString(key.c_str(), key.c_str())});
    }
    return name;
}

/// The player's own name, for the handlers that word a line differently when
/// it is about the player.
std::string ownName(GameHandler& gh) {
    std::string name = gh.lookupName(gh.getPlayerGuid());
    if (name.empty())
        if (const Character* ch = gh.getActiveCharacter()) name = ch->name;
    return name;
}

/// The four party slots (0xbd1948) a roster fills, in order.
std::vector<uint64_t> partySlotsOf(const GroupListData& group, uint64_t self) {
    std::vector<uint64_t> slots;
    for (int slot = 1; slot <= 4; ++slot)
        if (const uint64_t guid = partySlotGuid(group, self, slot)) slots.push_back(guid);
    return slots;
}

/// 0x0052d6e0 emptying the slots: each slot's unit in sight, then the player,
/// judged again with the units answering to them (0x0071f8f0(1)).
void judgeEmptiedPartySlots(GameHandler& gh, const std::vector<uint64_t>& slots) {
    for (const uint64_t guid : slots) {
        const auto entity = gh.getEntityManager().getEntity(guid);
        if (entity && entity->isUnit()) unitReactionChanged(gh, guid, true);
    }
    unitReactionChanged(gh, gh.getPlayerGuid(), true);
}

/// 0x0052d410 filling a slot: the member if it is a player in sight, and the
/// player while the party count held (0xbd1998, written after the slots) is
/// none (0x0071f8f0(1) each).
void judgeFilledPartySlot(GameHandler& gh, uint64_t guid, bool partyCountWasNone) {
    const auto entity = gh.getEntityManager().getEntity(guid);
    if (entity && entity->getType() == ObjectType::PLAYER) unitReactionChanged(gh, guid, true);
    if (partyCountWasNone) unitReactionChanged(gh, gh.getPlayerGuid(), true);
}

} // namespace

static bool parseInspectEquipmentPayload(network::Packet& packet,
                                         uint64_t& outGuid,
                                         std::array<uint32_t, 19>& outItems,
                                         std::array<uint16_t, 19>& outEnchants) {
    const size_t start = packet.getReadPos();
    constexpr size_t kGearBytes = 19 * sizeof(uint32_t);
    constexpr uint32_t kEquipmentSlotMask = (1u << 19) - 1u;

    auto reset = [&]() {
        packet.setReadPos(start);
        outGuid = 0;
        outItems.fill(0);
        outEnchants.fill(0);
    };

    auto countSlots = [](uint32_t mask) {
        int count = 0;
        for (int slot = 0; slot < 19; ++slot) {
            if (mask & (1u << slot)) ++count;
        }
        return count;
    };

    auto parseMaskedItems = [&](const char* guidEncoding) -> bool {
        if (!packet.hasRemaining(sizeof(uint32_t))) return false;
        const uint32_t slotMask = packet.readUInt32();
        if ((slotMask & ~kEquipmentSlotMask) != 0) return false;

        const int slotCount = countSlots(slotMask);
        if (slotCount <= 0) return false;

        const size_t remaining = packet.getRemainingSize();
        const size_t candidateRecordSizes[] = {24, 20, 16, 12, 8, 4};
        size_t recordSize = 0;
        for (size_t candidate : candidateRecordSizes) {
            if (remaining == static_cast<size_t>(slotCount) * candidate) {
                recordSize = candidate;
                break;
            }
        }
        if (recordSize == 0) {
            // Some cores append a tiny trailer. Prefer the largest plausible
            // record that fits cleanly, but do not consume packets that are
            // clearly not the masked inspect format.
            for (size_t candidate : candidateRecordSizes) {
                const size_t needed = static_cast<size_t>(slotCount) * candidate;
                if (remaining >= needed && remaining - needed <= 8) {
                    recordSize = candidate;
                    break;
                }
            }
        }
        if (recordSize < sizeof(uint32_t)) return false;

        int nonZero = 0;
        for (int slot = 0; slot < 19; ++slot) {
            if ((slotMask & (1u << slot)) == 0) continue;
            if (!packet.hasRemaining(recordSize)) return false;

            const size_t recordStart = packet.getReadPos();
            const uint32_t itemEntry = packet.readUInt32();
            uint16_t enchantId = 0;
            if (recordSize >= sizeof(uint32_t) + sizeof(uint16_t) &&
                packet.hasRemaining(sizeof(uint16_t))) {
                enchantId = packet.readUInt16();
            }
            packet.setReadPos(recordStart + recordSize);

            outItems[slot] = itemEntry;
            outEnchants[slot] = enchantId;
            if (itemEntry != 0) ++nonZero;
        }

        if (nonZero == 0) return false;
        LOG_INFO("SMSG_INSPECT_RESULTS_UPDATE masked gear: guidEncoding=", guidEncoding,
                 " mask=0x", std::hex, slotMask, std::dec,
                 " slots=", slotCount, " recordSize=", recordSize,
                 " nonZero=", nonZero);
        return true;
    };

    auto readItems = [&]() -> bool {
        for (uint32_t& item : outItems) {
            if (!packet.hasRemaining(sizeof(uint32_t))) return false;
            item = packet.readUInt32();
        }
        return true;
    };

    reset();
    if (packet.hasRemaining(sizeof(uint64_t))) {
        outGuid = packet.readUInt64();
        if (outGuid != 0 && parseMaskedItems("uint64")) {
            return true;
        }
    }

    reset();
    if (packet.hasFullPackedGuid()) {
        outGuid = packet.readPackedGuid();
        if (outGuid != 0 && parseMaskedItems("packed")) {
            return true;
        }
    }

    reset();
    if (packet.getRemainingSize() >= sizeof(uint64_t) + kGearBytes) {
        outGuid = packet.readUInt64();
        if (outGuid != 0 && readItems()) {
            LOG_INFO("SMSG_INSPECT_RESULTS_UPDATE flat gear: guidEncoding=uint64 slots=19");
            return true;
        }
    }

    reset();
    if (packet.hasFullPackedGuid()) {
        outGuid = packet.readPackedGuid();
        if (outGuid != 0 && packet.getRemainingSize() >= kGearBytes && readItems()) {
            LOG_INFO("SMSG_INSPECT_RESULTS_UPDATE flat gear: guidEncoding=packed slots=19");
            return true;
        }
    }

    reset();
    return false;
}

static bool isTbcInspectTalentBitSet(const std::vector<uint8_t>& bitfield, uint32_t bitIndex) {
    const uint32_t slot = bitIndex / 7u;
    const uint32_t offset = bitIndex % 7u;
    return slot < bitfield.size() && (bitfield[slot] & (1u << offset)) != 0;
}

static bool decodeTbcInspectTalentBitfield(GameHandler& owner,
                                           uint8_t classId,
                                           const std::vector<uint8_t>& bitfield,
                                           std::array<uint32_t, 3>& outTreePoints,
                                           uint32_t& outSpentTalents) {
    outTreePoints.fill(0);
    outSpentTalents = 0;
    if (classId == 0 || bitfield.empty()) return false;

    owner.loadTalentDbc();

    const uint32_t classMask = raceClassBit(classId);
    std::vector<const TalentTabEntry*> classTabs;
    for (const auto& [tabId, tab] : owner.getAllTalentTabs()) {
        if (tab.classMask & classMask) {
            classTabs.push_back(&tab);
        }
    }
    std::sort(classTabs.begin(), classTabs.end(),
              [](const auto* a, const auto* b) { return a->orderIndex < b->orderIndex; });
    if (classTabs.empty()) return false;

    uint32_t tabBitStart = 0;
    for (size_t tabIndex = 0; tabIndex < classTabs.size() && tabIndex < outTreePoints.size(); ++tabIndex) {
        std::vector<const TalentEntry*> talents;
        for (const auto& [talentId, talent] : owner.getAllTalents()) {
            if (talent.tabId == classTabs[tabIndex]->tabId && talent.maxRank > 0) {
                talents.push_back(&talent);
            }
        }
        std::sort(talents.begin(), talents.end(), [](const auto* a, const auto* b) {
            if (a->row != b->row) return a->row < b->row;
            if (a->column != b->column) return a->column < b->column;
            return a->talentId < b->talentId;
        });

        uint32_t tabBits = 0;
        for (const auto* talent : talents) {
            uint8_t rank = 0;
            for (uint8_t r = 1; r <= talent->maxRank; ++r) {
                if (isTbcInspectTalentBitSet(bitfield, tabBitStart + tabBits + (r - 1u))) {
                    rank = r;
                }
            }
            outTreePoints[tabIndex] += rank;
            outSpentTalents += rank;
            tabBits += talent->maxRank;
        }
        tabBitStart += tabBits;
    }

    return true;
}

static bool parseTbcInspectTalentPayload(network::Packet& packet,
                                         GameHandler& owner,
                                         uint8_t classId,
                                         uint32_t& outUnspentTalents,
                                         uint32_t& outSpentTalents,
                                         std::array<uint32_t, 3>& outTreePoints,
                                         bool& outHasTreePoints) {
    const size_t start = packet.getReadPos();
    outUnspentTalents = 0;
    outSpentTalents = 0;
    outTreePoints.fill(0);
    outHasTreePoints = false;

    const size_t payloadSize = packet.getRemainingSize();
    if (payloadSize < sizeof(uint32_t)) {
        packet.setReadPos(start);
        return false;
    }

    auto parseTalentRecords = [](network::Packet& p, size_t count) {
        uint32_t spent = 0;
        for (size_t i = 0; i < count; ++i) {
            const uint32_t talentId = p.readUInt32();
            const uint8_t rank = p.readUInt8();
            if (talentId == 0) continue;
            spent += static_cast<uint32_t>(rank) + 1u;
        }
        return spent;
    };

    const uint32_t firstValue = packet.readUInt32();

    // TBC/CMaNGOS sends SMSG_INSPECT_TALENT as:
    //   uint32 byteCount, byte[byteCount] compact talent bitfield.
    // Older attempts treated byteCount (0x3d) as talent points; keep the
    // fallback list-style parser below for other 2.x cores, but prefer this
    // server-authored bitfield when the size lines up exactly.
    if (firstValue > 0 && firstValue <= 256 && packet.getRemainingSize() == firstValue) {
        std::vector<uint8_t> bitfield;
        bitfield.reserve(firstValue);
        for (uint32_t i = 0; i < firstValue; ++i) {
            bitfield.push_back(packet.readUInt8());
        }

        outHasTreePoints = decodeTbcInspectTalentBitfield(owner, classId, bitfield, outTreePoints, outSpentTalents);
        if (!outHasTreePoints) {
            outSpentTalents = 0;
        }
        LOG_INFO("SMSG_INSPECT_TALENT (TBC): parsed cmangos bitfield bytes=", firstValue,
                 " spent=", outSpentTalents,
                 " trees=", outTreePoints[0], "/", outTreePoints[1], "/", outTreePoints[2],
                 " class=", static_cast<int>(classId),
                 " decoded=", (outHasTreePoints ? "yes" : "no"),
                 " trailingBytes=", packet.getRemainingSize());
        return true;
    }

    // The regular talents-info packet uses uint32 unspent + uint8 count.
    // Accept that shape too so different 2.x cores still render something useful.
    if (packet.hasRemaining(1)) {
        const uint8_t nextByte = packet.readUInt8();
        const size_t afterHeaderBytes = packet.getRemainingSize();

        if (afterHeaderBytes > 0 && (afterHeaderBytes % 5u) == 0u) {
            const size_t recordCount = afterHeaderBytes / 5u;
            const uint32_t rankSpent = parseTalentRecords(packet, recordCount);
            outUnspentTalents = 0;
            outSpentTalents = firstValue != 0 ? firstValue : rankSpent;
            LOG_INFO("SMSG_INSPECT_TALENT (TBC): parsed cmangos talents records=", recordCount,
                     " spent=", outSpentTalents, " rankSpent=", rankSpent,
                     " unk=", static_cast<int>(nextByte),
                     " trailingBytes=", packet.getRemainingSize());
            return true;
        }

        const uint8_t talentCount = nextByte;
        if (packet.hasRemaining(static_cast<size_t>(talentCount) * 5u)) {
            const uint32_t spentTalents = parseTalentRecords(packet, talentCount);
            outUnspentTalents = firstValue;
            outSpentTalents = spentTalents;
            LOG_INFO("SMSG_INSPECT_TALENT (TBC): parsed talents count=", static_cast<int>(talentCount),
                     " spent=", spentTalents, " unspent=", firstValue,
                     " trailingBytes=", packet.getRemainingSize());
            return true;
        }
    }

    if ((payloadSize % 5u) == 0u) {
        packet.setReadPos(start);
        const size_t recordCount = payloadSize / 5u;
        outSpentTalents = parseTalentRecords(packet, recordCount);
        LOG_INFO("SMSG_INSPECT_TALENT (TBC): parsed bare talents records=", recordCount,
                 " spent=", outSpentTalents,
                 " trailingBytes=", packet.getRemainingSize());
        return true;
    }

    packet.setReadPos(start);
    return false;
}

static const std::string kEmptyString;

SocialHandler::SocialHandler(GameHandler& owner)
    : owner_(owner) {
    loadGuildNameCache();
}

void SocialHandler::loadGuildNameCache() {
    std::ifstream in(guildNameCachePath());
    if (!in.is_open()) return;

    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        const auto separator = line.find('\t');
        if (separator == std::string::npos) continue;

        try {
            const uint32_t guildId = static_cast<uint32_t>(std::stoul(line.substr(0, separator)));
            std::string guildName = line.substr(separator + 1);
            if (guildId != 0 && !guildName.empty()) {
                guildNameCache_[guildId] = std::move(guildName);
            }
        } catch (...) {
            // Ignore stale or hand-edited cache lines.
        }
    }
}

void SocialHandler::saveGuildNameCache() const {
    const std::filesystem::path path = guildNameCachePath();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);

    std::ofstream out(path);
    if (!out.is_open()) {
        LOG_WARNING("Could not save guild name cache to ", path.string());
        return;
    }

    for (const auto& [guildId, guildName] : guildNameCache_) {
        if (guildId != 0 && !guildName.empty()) {
            out << guildId << '\t' << guildName << '\n';
        }
    }
}

void SocialHandler::rememberGuildName(uint32_t guildId, const std::string& guildName) {
    if (guildId == 0 || guildName.empty()) return;

    auto it = guildNameCache_.find(guildId);
    if (it != guildNameCache_.end() && it->second == guildName) return;

    guildNameCache_[guildId] = guildName;
    saveGuildNameCache();
}

// ============================================================
// registerOpcodes
// ============================================================

void SocialHandler::registerOpcodes(DispatchTable& table) {
    // ---- Player info queries / social ----
    table[Opcode::SMSG_QUERY_TIME_RESPONSE] = [this](network::Packet& packet) {
        if (owner_.getState() == WorldState::IN_WORLD) handleQueryTimeResponse(packet);
    };
    table[Opcode::SMSG_PLAYED_TIME] = [this](network::Packet& packet) {
        if (owner_.getState() == WorldState::IN_WORLD) handlePlayedTime(packet);
    };
    table[Opcode::SMSG_WHO] = [this](network::Packet& packet) {
        if (owner_.getState() == WorldState::IN_WORLD) handleWho(packet);
    };
    table[Opcode::SMSG_WHOIS] = [](network::Packet& packet) {
        // The game console's and nobody else's (0x006b3280 hands the text to
        // the console, 0x00765270) - this printed it into chat as "[Whois]".
        if (packet.getReadPos() < packet.getSize()) {
            std::string whoisText = packet.readString();
            if (!whoisText.empty()) LOG_INFO("SMSG_WHOIS: ", whoisText);
        }
    };
    table[Opcode::SMSG_FRIEND_STATUS] = [this](network::Packet& packet) {
        if (owner_.getState() == WorldState::IN_WORLD) handleFriendStatus(packet);
    };
    table[Opcode::SMSG_CONTACT_LIST] = [this](network::Packet& packet) { handleContactList(packet); };
    table[Opcode::SMSG_FRIEND_LIST] = [this](network::Packet& packet) { handleFriendList(packet); };
    table[Opcode::SMSG_IGNORE_LIST] = [this](network::Packet& packet) {
        // Format: uint8 count + count × uint64 guid (no name strings in packet).
        // Names are resolved via SMSG_NAME_QUERY_RESPONSE after the list arrives.
        if (!packet.hasRemaining(1)) return;
        uint8_t ignCount = packet.readUInt8();
        owner_.ignoreListGuidsRef().clear();
        for (uint8_t i = 0; i < ignCount; ++i) {
            if (!packet.hasRemaining(8)) break;
            uint64_t ignGuid = packet.readUInt64();
            if (ignGuid != 0) {
                owner_.ignoreListGuidsRef().insert(ignGuid);
                // Query name so UI can display it later
                owner_.queryPlayerName(ignGuid);
            }
        }
        LOG_DEBUG("SMSG_IGNORE_LIST: loaded ", (int)ignCount, " ignored players");
    };
    table[Opcode::MSG_RANDOM_ROLL] = [this](network::Packet& packet) {
        if (owner_.getState() == WorldState::IN_WORLD) handleRandomRoll(packet);
    };

    // ---- Logout ----
    table[Opcode::SMSG_LOGOUT_RESPONSE] = [this](network::Packet& packet) { handleLogoutResponse(packet); };
    table[Opcode::SMSG_LOGOUT_COMPLETE] = [this](network::Packet& packet) { handleLogoutComplete(packet); };

    // ---- Inspect ----
    table[Opcode::SMSG_INSPECT_TALENT] = [this](network::Packet& packet) { handleInspectResults(packet); };
    // The honour tab's own answer, on the same opcode it was asked with.
    // AzerothCore replies with the target's guid, the honour byte, the packed
    // kill counter and three totals - MiscHandler.cpp, HandleInspectHonorStats.
    table[Opcode::MSG_INSPECT_HONOR_STATS] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(8 + 1 + 16)) return;
        const uint64_t guid = packet.readUInt64();
        // Only for the inspect target (0x005e7a50 against 0x00c24220).
        if (guid == 0 || guid != inspectTarget_) return;
        inspectResult_.honorRank = packet.readUInt8();
        // One field holds both days: PAIR32_LOPART is today and the high half
        // is yesterday, which is how the server rolls the counter over -
        // MAKE_PAIR32(0, kills_today) at midnight.
        const uint32_t kills = packet.readUInt32();
        inspectResult_.honorTodayKills     = kills & 0xFFFFu;
        inspectResult_.honorYesterdayKills = kills >> 16;
        inspectResult_.honorTodayContribution     = packet.readUInt32();
        inspectResult_.honorYesterdayContribution = packet.readUInt32();
        inspectResult_.honorLifetimeKills         = packet.readUInt32();
        inspectResult_.hasHonorData = true;
        inspectHonorAskedFor_ = 0;
        if (owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("INSPECT_HONOR_UPDATE", {});
    };
    table[Opcode::SMSG_INSPECT_RESULTS_UPDATE] = [this](network::Packet& packet) { handleInspectResults(packet); };

    // ---- Group ----
    table[Opcode::SMSG_GROUP_INVITE] = [this](network::Packet& packet) { handleGroupInvite(packet); };
    table[Opcode::SMSG_GROUP_DECLINE] = [this](network::Packet& packet) { handleGroupDecline(packet); };
    table[Opcode::SMSG_GROUP_LIST] = [this](network::Packet& packet) { handleGroupList(packet); };
    table[Opcode::SMSG_GROUP_DESTROYED] = [this](network::Packet& /*packet*/) {
        // The client asks its own party slots whether the player is in a group -
        // 0x0052bd10 counts the four guids at 0xbd1948 - and shows the line only
        // when one of them holds someone (0x006cbe40, error 0x4b). This said
        // ERR_GROUP_DISBANDED twice, on screen and in chat, in English.
        const bool wasInGroup = !partyData.members.empty();
        const bool wasRaid = groupIsRaid(partyData.groupType);
        const std::vector<uint64_t> slots = partySlotsOf(partyData, owner_.getPlayerGuid());
        const DifficultiesInForce difficultiesBefore = difficultiesInForce();
        partyData.members.clear();
        partyData.memberCount = 0;
        partyData.groupType = 0;   // a raid of one is a group too (isEmpty)
        partyData.leaderGuid = 0;
        ownRolesHeld_ = 0;   // 0x0052d6e0
        if (wasInGroup)
            gameError(owner_, ErrTo::Chat, "ERR_GROUP_DISBANDED", "Your group has been disbanded.");
        // 0x0052d6e0(1): the slots and the player judged again, then its events.
        judgeEmptiedPartySlots(owner_, slots);
        firePartyClearedEvents(wasRaid, difficultiesBefore);
        // That handler then drops the pending summon (0x0055b120) and fires
        // CANCEL_SUMMON (455) whatever was pending: a summon offer dies with the
        // group. Both handlers that empty the party this way do it, at
        // 0x006cbe5a-0x006cbe66 and 0x006cbe1e-0x006cbe2f; Ghidra never cut these
        // two handlers out of the file as functions, so the disassembly of the exe
        // at those addresses is what shows it. 0x0055b120 is the dungeon
        // finder's leave too: party locks, a beginning role check, a proposal.
        leaveLfgGroup();
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("CANCEL_SUMMON", {});
    };
    table[Opcode::SMSG_GROUP_CANCEL] = [this](network::Packet& /*packet*/) {
        // PARTY_INVITE_CANCEL and nothing said (0x006cbd10 -> 0x00512560,
        // event 0x108): UIParent hides the invitation popup on it. This printed
        // "Group invite cancelled." and left the popup up.
        pendingGroupInvite = false;
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("PARTY_INVITE_CANCEL", {});
    };
    table[Opcode::SMSG_GROUP_UNINVITE] = [this](network::Packet& packet) { handleGroupUninvite(packet); };
    table[Opcode::SMSG_PARTY_COMMAND_RESULT] = [this](network::Packet& packet) { handlePartyCommandResult(packet); };
    table[Opcode::SMSG_PARTY_MEMBER_STATS] = [this](network::Packet& packet) { handlePartyMemberStats(packet, false); };
    table[Opcode::SMSG_PARTY_MEMBER_STATS_FULL] = [this](network::Packet& packet) { handlePartyMemberStats(packet, true); };

    // ---- Ready check ----
    table[Opcode::MSG_RAID_READY_CHECK] = [this](network::Packet& packet) {
        pendingReadyCheck_ = true;
        readyCheckReadyCount_ = 0;
        readyCheckNotReadyCount_ = 0;
        readyCheckInitiator_.clear();
        readyCheckResults_.clear();
        bool initiatedHere = false;
        // The deadline, 30 s out, and who started it (0x00574d50). The
        // initiator stands ready and every other member waits.
        readyCheckDeadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        readyCheckInitiatorGuid_ = 0;
        readyCheckAnswers_.clear();
        if (packet.hasRemaining(8)) {
            uint64_t initiatorGuid = packet.readUInt64();
            readyCheckInitiatorGuid_ = initiatorGuid;
            initiatedHere = initiatorGuid == owner_.getPlayerGuid();
            auto entity = owner_.getEntityManager().getEntity(initiatorGuid);
            if (auto* unit = dynamic_cast<Unit*>(entity.get()))
                readyCheckInitiator_ = unit->getName();
        }
        if (readyCheckInitiator_.empty() && partyData.leaderGuid != 0) {
            for (const auto& member : partyData.members) {
                if (member.guid == partyData.leaderGuid) { readyCheckInitiator_ = member.name; break; }
            }
        }
        // READY_CHECK_START, a system line for the one who started it and
        // nobody else (0x00574d50); the others get the popup READY_CHECK opens.
        for (const auto& member : partyData.members) {
            if (member.guid == readyCheckInitiatorGuid_) readyCheckAnswers_[member.guid] = {false, true};
            else readyCheckAnswers_[member.guid] = {true, false};
        }
        const uint64_t self = owner_.getPlayerGuid();
        readyCheckAnswers_[self] = self == readyCheckInitiatorGuid_
            ? ReadyCheckAnswer{false, true} : ReadyCheckAnswer{true, false};
        if (initiatedHere)
            owner_.addSystemChatMessage(interfaceString("READY_CHECK_START", "Starting ready check..."));
        // READY_CHECK carries the initiator and the seconds left (0x005747d0),
        // and everyone but the initiator is told who started it -
        // ERR_RAID_LEADER_READY_CHECK_START_S, a chat line. Both wait for the
        // initiator's name from the name cache, which is asked for when it
        // has none (0x00574d50 -> 0x00574d00).
        const auto announce = [this](const std::string& name) {
            readyCheckInitiator_ = name;
            if (owner_.addonEventCallbackRef())
                owner_.addonEventCallbackRef()("READY_CHECK", {name, std::to_string(readyCheckSecondsLeft())});
            if (readyCheckInitiatorGuid_ != owner_.getPlayerGuid())
                gameError(owner_, ErrTo::Chat, "ERR_RAID_LEADER_READY_CHECK_START_S",
                          "%s has initiated a ready check.", {name});
        };
        const uint64_t initiator = readyCheckInitiatorGuid_;
        if (initiator == 0) {
            announce(readyCheckInitiator_);
        } else if (const std::string& cached = owner_.lookupName(initiator); !cached.empty()) {
            announce(cached);
        } else {
            owner_.askNameThen(initiator, "ready check", [this, initiator, announce](bool found, const std::string& name) {
                if (found && !name.empty() && readyCheckInitiatorGuid_ == initiator) announce(name);
            });
        }
    };
    table[Opcode::MSG_RAID_READY_CHECK_CONFIRM] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(9)) { packet.skipAll(); return; }
        uint64_t respGuid = packet.readUInt64();
        uint8_t  isReady  = packet.readUInt8();
        if (isReady) ++readyCheckReadyCount_; else ++readyCheckNotReadyCount_;
        // The member's answer (0x005744f0).
        if (auto it = readyCheckAnswers_.find(respGuid); it != readyCheckAnswers_.end())
            it->second = {false, isReady != 0};
        auto nit = owner_.getPlayerNameCache().find(respGuid);
        std::string rname;
        if (nit != owner_.getPlayerNameCache().end()) rname = nit->second;
        else {
            // Only cast to Unit if the entity actually is one - a raw
            // static_pointer_cast on a GameObject would be undefined behavior.
            auto ent = owner_.getEntityManager().getEntity(respGuid);
            if (ent && (ent->getType() == ObjectType::UNIT || ent->getType() == ObjectType::PLAYER))
                rname = std::static_pointer_cast<game::Unit>(ent)->getName();
        }
        if (!rname.empty()) {
            bool found = false;
            for (auto& r : readyCheckResults_) {
                if (r.name == rname) { r.ready = (isReady != 0); found = true; break; }
            }
            if (!found) readyCheckResults_.push_back({ .name = rname, .ready = isReady != 0 });
            // RAID_MEMBER_NOT_READY for a "no" and nothing for a "yes"
            // (0x005744f0) - in a raid only to whoever started the check.
            // This announced every answer either way, in English.
            const bool initiatedHere = !readyCheckInitiator_.empty() &&
                                       readyCheckInitiator_ == ownName(owner_);
            if (!isReady && (!groupIsRaid(partyData.groupType) || initiatedHere))
                owner_.addSystemChatMessage(
                    interfaceFormat("RAID_MEMBER_NOT_READY", "%s is not ready", {rname}));
        }
        // READY_CHECK_CONFIRM "%s%b" (0x005724e0): once for every unit token
        // naming the member who answered, with whether they are ready - and
        // only for a member of the group (0x005744f0 raises it from its walk
        // of the party or the raid list).
        const bool member = std::any_of(partyData.members.begin(), partyData.members.end(),
                                        [respGuid](const GroupMember& m) { return m.guid == respGuid; });
        if (member) {
            for (const auto& unit : owner_.unitTokensForGuid(respGuid))
                owner_.fireAddonEvent("READY_CHECK_CONFIRM", {unit, eventBool(isReady != 0)});
        }
        // Only after its member loop (LAB_005747a6), with no online member
        // left waiting, the check ends at once: its deadline goes a moment
        // into the past - so at READY_CHECK_CONFIRM the last answer is still
        // readable through GetReadyCheckStatus (T385).
        if (readyCheckRunning()) {
            bool anyWaiting = false;
            for (const auto& member : partyData.members) {
                auto it = readyCheckAnswers_.find(member.guid);
                if (member.isOnline && it != readyCheckAnswers_.end() && it->second.waiting)
                    anyWaiting = true;
            }
            if (!anyWaiting)
                readyCheckDeadline_ = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
        }
    };
    table[Opcode::MSG_RAID_READY_CHECK_FINISHED] = [this](network::Packet& /*packet*/) {
        // No tally on the server's word. The original's summary -
        // RAID_MEMBERS_AFK, READY_CHECK_ALL_READY or READY_CHECK_FINISHED - comes
        // from its own timer, for the one who started the check (0x00573390);
        // this printed an English count to everybody instead.
        pendingReadyCheck_ = false;
        readyCheckReadyCount_ = 0;
        readyCheckNotReadyCount_ = 0;
        readyCheckResults_.clear();
        // The deadline and the initiator are forgotten (0x00572560).
        readyCheckDeadline_.reset();
        readyCheckInitiatorGuid_ = 0;
        readyCheckAnswers_.clear();
        // The one argument is readycheck.lua's `local preempted = ...`: when
        // it is not set and the viewer is not the one who started the check,
        // that handler adds READY_CHECK_YOU_WERE_AFK to the chat frame. This
        // handler (0x00572560, a label Ghidra never cut: push 0, push "%d",
        // push 0x1db) says it with 0 - the check ran out, and a member still
        // asked was away. The "1" comes only from 0x00574880, where a group
        // list ends the check (handleGroupList).
        if (owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("READY_CHECK_FINISHED", {"0"});
    };
    table[Opcode::SMSG_RAID_INSTANCE_INFO] = [this](network::Packet& packet) { handleRaidInstanceInfo(packet); };

    // ---- Duels ----
    table[Opcode::SMSG_DUEL_REQUESTED] = [this](network::Packet& packet) { handleDuelRequested(packet); };
    table[Opcode::SMSG_DUEL_COMPLETE] = [this](network::Packet& packet) { handleDuelComplete(packet); };
    table[Opcode::SMSG_DUEL_WINNER] = [this](network::Packet& packet) { handleDuelWinner(packet); };
    table[Opcode::SMSG_DUEL_OUTOFBOUNDS] = [this](network::Packet& /*packet*/) {
        // The event alone (0x005cf910, event 0x172): UIParent shows the
        // DUEL_OUTOFBOUNDS popup with its ten-second countdown to a forfeit.
        // This put the same English line on screen twice besides.
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("DUEL_OUTOFBOUNDS", {});
    };
    table[Opcode::SMSG_DUEL_INBOUNDS] = [this](network::Packet& /*packet*/) {
        // Stops that countdown. Handled as a no-op before, so a duellist who
        // stepped back inside kept a timer that was no longer true.
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("DUEL_INBOUNDS", {});
    };
    table[Opcode::SMSG_DUEL_COUNTDOWN] = [this](network::Packet& packet) {
        if (packet.hasRemaining(4)) {
            uint32_t ms = packet.readUInt32();
            duelCountdownMs_ = (ms > 0 && ms <= 30000) ? ms : 3000;
            duelCountdownStartedAt_ = std::chrono::steady_clock::now();
            // 0x005cfa50: the whole seconds, said at once and then once a
            // second (0x005cf870, the "ProcessCountdown" timer).
            duelCountdownSecondsLeft_ = static_cast<int32_t>(ms / 1000);
            sayDuelCountdown();
        }
    };
    table[Opcode::SMSG_PARTYKILLLOG] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(16)) return;
        uint64_t killerGuid = packet.readUInt64();
        uint64_t victimGuid = packet.readUInt64();
        // A combat log entry and nothing in chat (0x00750c90): PARTY_KILL
        // for the combat log to word - "X tötet Y" is its line, not a system
        // message.
        owner_.combatLogFeed().partyKill(killerGuid, victimGuid);
    };

    // ---- Guild ----
    table[Opcode::SMSG_GUILD_INFO] = [this](network::Packet& packet) { handleGuildInfo(packet); };
    table[Opcode::SMSG_GUILD_ROSTER] = [this](network::Packet& packet) { handleGuildRoster(packet); };
    table[Opcode::MSG_GUILD_PERMISSIONS] = [this](network::Packet& packet) { handleGuildPermissions(packet); };
    table[Opcode::SMSG_GUILD_QUERY_RESPONSE] = [this](network::Packet& packet) { handleGuildQueryResponse(packet); };
    table[Opcode::SMSG_GUILD_EVENT] = [this](network::Packet& packet) { handleGuildEvent(packet); };
    table[Opcode::SMSG_GUILD_INVITE] = [this](network::Packet& packet) { handleGuildInvite(packet); };
    table[Opcode::SMSG_GUILD_COMMAND_RESULT] = [this](network::Packet& packet) { handleGuildCommandResult(packet); };
    table[Opcode::SMSG_PETITION_SHOWLIST] = [this](network::Packet& packet) { handlePetitionShowlist(packet); };
    table[Opcode::SMSG_TURN_IN_PETITION_RESULTS] = [this](network::Packet& packet) { handleTurnInPetitionResults(packet); };
    table[Opcode::SMSG_OFFER_PETITION_ERROR] = [this](network::Packet& packet) {
        // The player the charter was offered to, and ERR_ALREADY_IN_ARENA_TEAM_S
        // naming them as a system line when the name is known (0x005cea00).
        // This read a reason code where the server sends a guid, and answered
        // in English.
        if (packet.hasRemaining(8)) {
            const std::string name = owner_.lookupName(packet.readUInt64());
            if (!name.empty())
                gameError(owner_, ErrTo::Chat, "ERR_ALREADY_IN_ARENA_TEAM_S",
                          "%s is already in an arena team of that size.", {name});
        }
    };
    table[Opcode::MSG_PETITION_DECLINE] = [this](network::Packet& packet) {
        // Someone declined to sign: ERR_PETITION_DECLINED_S naming them, a
        // system line, when the name is known (0x006cf140). Nothing read it.
        if (packet.hasRemaining(8)) {
            const std::string name = owner_.lookupName(packet.readUInt64());
            if (!name.empty())
                gameError(owner_, ErrTo::Chat, "ERR_PETITION_DECLINED_S", "%s has declined to sign your charter.", {name});
        }
    };
    table[Opcode::MSG_GUILD_EVENT_LOG_QUERY] = [this](network::Packet& packet) { handleGuildEventLog(packet); };
    table[Opcode::MSG_GUILD_BANK_LOG_QUERY] = [this](network::Packet& packet) { handleGuildBankLog(packet); };
    table[Opcode::SMSG_PETITION_QUERY_RESPONSE] = [this](network::Packet& packet) { handlePetitionQueryResponse(packet); };
    table[Opcode::SMSG_PETITION_SHOW_SIGNATURES] = [this](network::Packet& packet) { handlePetitionShowSignatures(packet); };
    // The charter's new name, as the server took it (0x006dd270): the item's
    // guid and the name. The client finds the charter the item holds in its
    // petition cache, writes the name over it and raises PETITION_SHOW; here
    // the charter is the one this client knows, petitionInfo_.
    table[Opcode::MSG_PETITION_RENAME] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(9)) return;
        const uint64_t itemGuid = packet.readUInt64();
        std::string name = packet.readString();
        if (name.empty() || itemGuid == 0) return;
        if (const auto item = owner_.onlineItemsRef().find(itemGuid); item != owner_.onlineItemsRef().end()) {
            if (const auto known = petitions_.find(item->second.permanentEnchantId); known != petitions_.end())
                known->second.name = name;
        }
        if (petitionInfo_.petitionGuid != itemGuid) return;
        petitionInfo_.guildName = std::move(name);
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("PETITION_SHOW", {});
    };
    table[Opcode::SMSG_PETITION_SIGN_RESULTS] = [this](network::Packet& packet) { handlePetitionSignResults(packet); };

    // ---- Battlefield / BG ----
    table[Opcode::SMSG_BATTLEFIELD_STATUS] = [this](network::Packet& packet) { handleBattlefieldStatus(packet); };
    table[Opcode::SMSG_BATTLEFIELD_LIST] = [this](network::Packet& packet) { handleBattlefieldList(packet); };
    table[Opcode::SMSG_BATTLEFIELD_PORT_DENIED] = [this](network::Packet& /*packet*/) {
        // ERR_PLAYER_DEAD on screen, whenever there is a player to say it to
        // (0x0054d4b0). This said "Battlefield port denied." on screen and in
        // chat.
        gameError(owner_, ErrTo::Error, "ERR_PLAYER_DEAD", "You can't do that when you're dead.");
    };
    table[Opcode::MSG_BATTLEGROUND_PLAYER_POSITIONS] = [this](network::Packet& packet) {
        // Canonical, as every reader takes them: the wire's x and y were
        // kept as they came, X and Y the wrong way round.
        bgPlayerPositions_.clear();
        for (const auto& read : BattlegroundPlayerPositionsParser::parse(packet)) {
            BgPlayerPosition pos;
            pos.guid = read.guid;
            pos.wowX = read.canonicalX;
            pos.wowY = read.canonicalY;
            pos.group = read.group;
            bgPlayerPositions_.push_back(pos);
        }
    };
    table[Opcode::SMSG_REMOVED_FROM_PVP_QUEUE] = [this](network::Packet& packet) {
        // The reason, and the refusal on screen that names it (0x00526530 ->
        // 0x00522180); nothing for a reason it has no words for. This printed
        // one English line whatever the reason.
        if (!packet.hasRemaining(4)) return;
        switch (packet.readUInt32()) {
            case 0: gameError(owner_, ErrTo::Error, "ERR_REMOVE_FROM_PVP_QUEUE_GRANT_LEVEL",
                              "You have been removed from a PvP queue because you have been granted a level."); break;
            case 1: gameError(owner_, ErrTo::Error, "ERR_REMOVE_FROM_PVP_QUEUE_XP_GAIN",
                              "You have been removed from a PvP queue because you changed your experience gain settings."); break;
            // Row 0x2a3: 12340's GlobalStrings.lua carries only the _NONE
            // line, so FrameScript_GetText words this "" and nothing shows.
            case 2: gameError(owner_, ErrTo::Error, "ERR_REMOVE_FROM_PVP_QUEUE_FACTION_CHANGE", nullptr); break;
            default: break;
        }
    };
    // The answer to a join, and most often a refusal. A positive value is the
    // battleground joined; the negative ones are the reasons a queue was
    // refused. It was read as "joined" whatever it said, so a Deserter or a
    // third queue was reported as success and nothing appeared on the minimap.
    table[Opcode::SMSG_GROUP_JOINED_BATTLEGROUND] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(4)) return;
        bgJoinPendingType_ = 0;  // answered
        const int32_t result = static_cast<int32_t>(packet.readUInt32());
        // Each answer as 0x0054b1c0 words it: the ERR_* string for the
        // refusal, a joined queue as yellow ERR_GROUP_JOIN_BATTLEGROUND_S, and
        // the deserter refusal, oddly, yellow too - the table at 0x00ac8af0
        // routes it to UI_INFO_MESSAGE. These were English, each said twice.
        LOG_INFO("SMSG_GROUP_JOINED_BATTLEGROUND: ", result);
        switch (result) {
            case -1: return;  // nothing to say
            case -2:  gameError(owner_, ErrTo::Info, "ERR_GROUP_JOIN_BATTLEGROUND_DESERTERS",
                                "You cannot join the battleground yet because you or one of your party members is flagged as a Deserter."); break;
            case -3:  gameError(owner_, ErrTo::Error, "ERR_ARENA_TEAM_PARTY_SIZE", "Incorrect party size for this arena."); break;
            case -4:  gameError(owner_, ErrTo::Error, "ERR_BATTLEGROUND_TOO_MANY_QUEUES", "You can only be queued for 2 battles at once"); break;
            case -5:  gameError(owner_, ErrTo::Error, "ERR_BATTLEGROUND_CANNOT_QUEUE_FOR_RATED",
                                "You cannot queue for a rated match while queued for other battles"); break;
            case -6:  gameError(owner_, ErrTo::Error, "ERR_BATTLEDGROUND_QUEUED_FOR_RATED",
                                "You cannot queue for another battle while queued for a rated arena match"); break;
            case -7:  gameError(owner_, ErrTo::Error, "ERR_BATTLEGROUND_TEAM_LEFT_QUEUE", "Your team has left the arena queue"); break;
            case -8:  gameError(owner_, ErrTo::Error, "ERR_BATTLEGROUND_NOT_IN_BATTLEGROUND", "You can't do that in a battleground."); break;
            // Row 0x29c (raised at 0x0054b1c0): the one refusal in this
            // family 12340's own GlobalStrings.lua has no line for, and
            // FrameScript_GetText (0x00819d40) is a rawget on _G - so 12340
            // shows nothing here.
            case -9:  gameError(owner_, ErrTo::Error, "ERR_BATTLEGROUND_JOIN_XP_GAIN", nullptr); break;
            case -10: gameError(owner_, ErrTo::Error, "ERR_BATTLEGROUND_JOIN_RANGE_INDEX",
                                "Cannot join the queue unless all members of your party are in the same battleground level range."); break;
            case -11:
            case -12: {
                // Both carry the member who held it up; named when known,
                // ERR_BATTLEGROUND_JOIN_FAILED when not.
                std::string who;
                if (packet.hasRemaining(8)) who = owner_.lookupName(packet.readUInt64());
                if (who.empty())
                    gameError(owner_, ErrTo::Error, "ERR_BATTLEGROUND_JOIN_FAILED", "Join as a group failed");
                else
                    gameError(owner_, ErrTo::Error, "ERR_BATTLEGROUND_JOIN_TIMED_OUT",
                              "%s was unavailable to join the queue.", {who});
                break;
            }
            case -13: gameError(owner_, ErrTo::Error, "ERR_LFG_CANT_USE_BATTLEGROUND",
                                "You cannot queue for a battleground or arena while using the dungeon system."); break;
            case -14: gameError(owner_, ErrTo::Error, "ERR_IN_RANDOM_BG", "Can't do that while in a Random Battleground queue."); break;
            case -15: gameError(owner_, ErrTo::Error, "ERR_IN_NON_RANDOM_BG",
                                "Can't queue for Random Battleground while in another Battleground queue."); break;
            default: {
                // A battleground by BattlemasterList.dbc's name, or
                // ERR_GROUP_JOIN_BATTLEGROUND_FAIL where there is none - which
                // is where a zero lands too.
                const GameHandler::BattlemasterEntry* bg =
                    result > 0 ? owner_.getBattlemasterInfo(static_cast<uint32_t>(result)) : nullptr;
                if (bg && !bg->name.empty())
                    gameError(owner_, ErrTo::Info, "ERR_GROUP_JOIN_BATTLEGROUND_S",
                              "Your group has joined the queue for %s", {bg->name});
                else
                    gameError(owner_, ErrTo::Error, "ERR_GROUP_JOIN_BATTLEGROUND_FAIL",
                              "Your group has joined a battleground queue, but you are not eligible");
                break;
            }
        }
    };
    // No handler in the original at all, so nothing to say: this printed
    // "You have joined the battleground queue." The queue itself arrives as
    // SMSG_BATTLEFIELD_STATUS.
    table[Opcode::SMSG_JOINED_BATTLEGROUND_QUEUE] = [](network::Packet& /*packet*/) {};
    // ERR_BG_PLAYER_JOINED_SS and ERR_BG_PLAYER_LEFT_S, system lines naming
    // the player (0x0054b510) - "Name-Realm" for one from another realm,
    // which a name from the cache already is. These were English.
    // A name not known yet is asked for with the line as its callback
    // (0x0067d770 with 0x0054a530 / 0x0054a5c0), said when the answer finds
    // it; this said nothing for a player not met before.
    const auto bgPlayerLine = [this](uint64_t guid, bool joined) {
        const auto say = [this, joined](const std::string& name) {
            if (joined)
                gameError(owner_, ErrTo::Chat, "ERR_BG_PLAYER_JOINED_SS",
                          "|Hplayer:%s|h[%s]|h has joined the battle", {name, name});
            else
                gameError(owner_, ErrTo::Chat, "ERR_BG_PLAYER_LEFT_S", "%s has left the battle", {name});
        };
        if (const std::string& name = owner_.lookupName(guid); !name.empty()) {
            say(name);
            return;
        }
        owner_.askNameThen(guid, joined ? "bg player joined" : "bg player left",
                           [say](bool found, const std::string& name) {
                               if (found && !name.empty()) say(name);
                           });
    };
    table[Opcode::SMSG_BATTLEGROUND_PLAYER_JOINED] = [bgPlayerLine](network::Packet& packet) {
        if (packet.hasRemaining(8)) bgPlayerLine(packet.readUInt64(), true);
    };
    table[Opcode::SMSG_BATTLEGROUND_PLAYER_LEFT] = [bgPlayerLine](network::Packet& packet) {
        if (packet.hasRemaining(8)) bgPlayerLine(packet.readUInt64(), false);
    };

    // ---- Instance ----
    table[Opcode::SMSG_INSTANCE_DIFFICULTY] = [this](network::Packet& packet) { handleInstanceDifficulty(packet); };
    table[Opcode::MSG_SET_DUNGEON_DIFFICULTY] = [this](network::Packet& packet) { handleSetDungeonDifficulty(packet); };
    table[Opcode::MSG_SET_RAID_DIFFICULTY] = [this](network::Packet& packet) { handleSetRaidDifficulty(packet); };

    // ---- Guild / RAF / PvP AFK (moved from GameHandler) ----
    table[Opcode::SMSG_GUILD_DECLINE] = [this](network::Packet& packet) {
        if (packet.hasData()) {
            // ERR_GUILD_DECLINE_S, a system line (0x006cc410).
            std::string name = packet.readString();
            gameError(owner_, ErrTo::Chat, "ERR_GUILD_DECLINE_S", "%s declines your guild invitation.", {name});
        }
    };
    table[Opcode::SMSG_REFER_A_FRIEND_EXPIRED] = [this](network::Packet& packet) {
        // The friend whose link ran out, and a friends-list refresh - nothing
        // said (0x00526530, which fires FRIENDLIST_UPDATE). This printed an
        // English line. The link's marks go first: MEMBER_STATUS_RAF 0x100 on
        // the member's party and raid records (0x0052c080, 0x00572a90) and
        // FRIEND_STATUS_RAF 0x08 on the friend row (0x006b3f90), which
        // IsReferAFriendLinked reads.
        const uint64_t guid = packet.hasRemaining(8) ? packet.readUInt64() : 0;
        packet.skipAll();
        if (guid != 0) {
            for (auto& m : partyData.members)
                if (m.guid == guid) m.onlineStatus = static_cast<decltype(m.onlineStatus)>(m.onlineStatus & ~0x100u);
            for (auto& c : owner_.contactsRef())
                if (c.isFriend() && c.guid == guid) c.status = static_cast<decltype(c.status)>(c.status & ~0x08u);
        }
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("FRIENDLIST_UPDATE", {});
    };
    table[Opcode::SMSG_REFER_A_FRIEND_FAILURE] = [this](network::Packet& packet) {
        // The reason, and a name only for reason 9; each said on screen as
        // 0x005219e0 picks the ERR_ string, nothing for the rest. This printed
        // "Recruit-A-Friend: " and an English reason of its own numbering.
        if (packet.hasRemaining(4)) {
            const uint32_t reason = packet.readUInt32();
            std::string name;
            if (reason == 9 && packet.getReadPos() < packet.getSize()) name = packet.readString();
            sayReferAFriendError(reason, name);
        }
        packet.skipAll();
    };
    table[Opcode::SMSG_REPORT_PVP_AFK_RESULT] = [this](network::Packet& packet) {
        // Only the reporting system being switched on (5) or off (6) is said,
        // as PVP_REPORT_AFK_SYSTEM_ENABLED / _DISABLED system lines
        // (0x006e2e90); any other result is silent. This announced every
        // report in English, or refused it on screen. Each is a change of
        // the CVar enablePVPNotifyAFK (DAT_00bd09e0, set by 0x00766940): one
        // that finds the CVar already so is not said at all.
        if (packet.hasRemaining(1)) {
            const uint8_t result = packet.readUInt8();
            const bool on = addons::storedCVarValue("enablePVPNotifyAFK", "1") != "0";
            if (result == 5 && !on) {
                addons::setStoredCVar("enablePVPNotifyAFK", "1");
                owner_.addSystemChatMessage(interfaceString("PVP_REPORT_AFK_SYSTEM_ENABLED", "The notification system has been enabled."));
            } else if (result == 6 && on) {
                addons::setStoredCVar("enablePVPNotifyAFK", "0");
                owner_.addSystemChatMessage(interfaceString("PVP_REPORT_AFK_SYSTEM_DISABLED", "The notification system has been disabled."));
            }
        }
        packet.skipAll();
    };
    table[Opcode::SMSG_INSTANCE_SAVE_CREATED] = [this](network::Packet& packet) {
        // INSTANCE_SAVED, a system line, for the zero the server sends
        // (0x0052bb10; a one is a debug-only lock notice). This printed
        // "You are now saved to this instance."
        // The zero also ends a lock question still asked (0x00513b20(0, 0, 0):
        // INSTANCE_LOCK_STOP 0x279) before the line; the one is the line
        // "(Debug-Only Lock Notice) " and INSTANCE_SAVED.
        const uint32_t kind = packet.hasRemaining(4) ? packet.readUInt32() : 0;
        const std::string saved = interfaceString("INSTANCE_SAVED", "You are now saved to this instance");
        if (kind == 0) {
            instanceLock_ = InstanceLockPrompt{};
            owner_.fireAddonEvent("INSTANCE_LOCK_STOP", {});
            owner_.addSystemChatMessage(saved);
        } else if (kind == 1) {
            owner_.addSystemChatMessage("(Debug-Only Lock Notice) " + saved);
        }
    };
    table[Opcode::SMSG_RAID_INSTANCE_MESSAGE] = [this](network::Packet& packet) {
        // The type, the map, its difficulty and a time, worded by 0x0050ca80:
        // 1 RAID_INSTANCE_WARNING_HOURS, 2 _MIN, 3 _MIN_SOON, 5
        // RAID_INSTANCE_EXPIRED - system lines - and 4, the welcome, as
        // RAID_INSTANCE_WELCOME for UIParent to word itself. The types were
        // read one place out here and answered in English.
        if (!packet.hasRemaining(12)) return;
        const uint32_t msgType = packet.readUInt32();
        const uint32_t mapId   = packet.readUInt32();
        const uint32_t diff    = packet.readUInt32();
        const uint32_t timeLeft = packet.hasRemaining(4) ? packet.readUInt32() : 0;
        const std::string mapLabel = instanceLabel(owner_, mapId, diff);
        switch (msgType) {
            case 1:
                owner_.addSystemChatMessage(interfaceFormat("RAID_INSTANCE_WARNING_HOURS",
                    "WARNING! Your save for '%s' will expire in %d |4hour:hours;.",
                    {mapLabel, std::to_string(timeLeft / 3600)}));
                break;
            case 2:
                owner_.addSystemChatMessage(interfaceFormat("RAID_INSTANCE_WARNING_MIN",
                    "WARNING! Your save for '%s' will expire in %d |4minute:minutes;!",
                    {mapLabel, std::to_string(timeLeft / 60)}));
                break;
            case 3:
                owner_.addSystemChatMessage(interfaceFormat("RAID_INSTANCE_WARNING_MIN_SOON",
                    "WARNING! Your save for '%s' will expire in %d |4minute:minutes;.",
                    {mapLabel, std::to_string(timeLeft / 60)}));
                break;
            case 4: {
                const bool locked   = packet.hasRemaining(1) && packet.readUInt8() != 0;
                const bool extended = packet.hasRemaining(1) && packet.readUInt8() != 0;
                if (owner_.addonEventCallbackRef())
                    owner_.addonEventCallbackRef()("RAID_INSTANCE_WELCOME", {
                        mapLabel, std::to_string(timeLeft), locked ? "1" : "0", extended ? "1" : "0"});
                break;
            }
            case 5:
                owner_.addSystemChatMessage(interfaceFormat("RAID_INSTANCE_EXPIRED",
                    "Your save for %s has expired.", {mapLabel}));
                break;
            default: break;
        }
    };
    table[Opcode::SMSG_INSTANCE_RESET] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(4)) return;
        uint32_t mapId = packet.readUInt32();
        auto it = std::remove_if(instanceLockouts_.begin(), instanceLockouts_.end(),
            [mapId](const InstanceLockout& lo){ return lo.mapId == mapId; });
        instanceLockouts_.erase(it, instanceLockouts_.end());
        // INSTANCE_RESET_SUCCESS, a system line naming the map from Map.dbc,
        // or its number (0x0050ccd0).
        std::string mapLabel = owner_.getMapName(mapId);
        if (mapLabel.empty()) mapLabel = std::to_string(mapId);
        owner_.addSystemChatMessage(interfaceFormat("INSTANCE_RESET_SUCCESS", "%s has been reset.", {mapLabel}));
    };
    table[Opcode::SMSG_INSTANCE_RESET_FAILED] = [this](network::Packet& packet) {
        // The reason first and then the map - read the other way round here -
        // and a system line for the three reasons 0x0050cda0 has words for:
        // INSTANCE_RESET_FAILED (players inside), _OFFLINE, _ZONING. This said
        // it on screen and in chat, in English.
        if (!packet.hasRemaining(8)) return;
        const uint32_t reason = packet.readUInt32();
        const uint32_t mapId  = packet.readUInt32();
        std::string mapLabel = owner_.getMapName(mapId);
        if (mapLabel.empty()) mapLabel = std::to_string(mapId);
        switch (reason) {
            case 0: owner_.addSystemChatMessage(interfaceFormat("INSTANCE_RESET_FAILED",
                        "Cannot reset %s.  There are players still inside the instance.", {mapLabel})); break;
            case 1: owner_.addSystemChatMessage(interfaceFormat("INSTANCE_RESET_FAILED_OFFLINE",
                        "Cannot reset %s.  There are players offline in your party.", {mapLabel})); break;
            case 2: owner_.addSystemChatMessage(interfaceFormat("INSTANCE_RESET_FAILED_ZONING",
                        "Cannot reset %s.  There are players in your party attempting to zone into an instance.", {mapLabel})); break;
            default: break;
        }
    };
    table[Opcode::SMSG_INSTANCE_LOCK_WARNING_QUERY] = [this](network::Packet& packet) {
        // Nine bytes: a countdown in milliseconds, the mask of encounters
        // already completed in this instance, and whether the player was
        // previously saved to it.
        //
        // What was here read a map id, a difficulty, a time and a flag across
        // seventeen bytes, so the guard alone kept the handler from ever
        // running against the nine the server sends. It also answered on the
        // player's behalf - always accept - which is the one thing this packet
        // is asking them.
        if (!packet.hasRemaining(9)) { packet.skipAll(); return; }
        const uint32_t timerMs = packet.readUInt32();
        const uint32_t completedMask = packet.readUInt32();
        const uint8_t previouslySaved = packet.readUInt8();

        // 0x00513b20 branches on the countdown instead of storing it: with
        // milliseconds left it stamps clock + duration, keeps the mask and the
        // saved flag, and says INSTANCE_LOCK_START (0x278); with none it clears
        // all three and says INSTANCE_LOCK_STOP (0x279). A zero-length query is
        // the realm *withdrawing* the question, not a question with no time on
        // it, and this announced a START either way - which re-opened the dialog
        // the realm had just taken away, and left the prompt active for a frame
        // until the lapse tick closed it (below, where the same STOP is said).
        // A signed test there (0 < int), so a countdown with its top bit set
        // withdraws too.
        if (static_cast<int32_t>(timerMs) <= 0) {
            instanceLock_ = InstanceLockPrompt{};
            LOG_INFO("SMSG_INSTANCE_LOCK_WARNING_QUERY: withdrawn, ",
                     previouslySaved ? "was" : "was not", " previously saved, mask 0x",
                     std::hex, completedMask, std::dec);
            owner_.fireAddonEvent("INSTANCE_LOCK_STOP", {});
            return;
        }

        instanceLock_.active = true;
        instanceLock_.secondsLeft = static_cast<float>(timerMs) / 1000.0f;
        instanceLock_.previouslySaved = (previouslySaved != 0);
        instanceLock_.completedEncounterMask = completedMask;

        LOG_INFO("SMSG_INSTANCE_LOCK_WARNING_QUERY: ", timerMs / 1000,
                 "s to decide, completed mask 0x", std::hex, completedMask, std::dec,
                 previouslySaved ? ", previously saved" : "");

        owner_.fireAddonEvent("INSTANCE_LOCK_START", {});
    };

    // ---- LFG ----
    table[Opcode::SMSG_LFG_JOIN_RESULT] = [this](network::Packet& packet) { handleLfgJoinResult(packet); };
    table[Opcode::SMSG_LFG_QUEUE_STATUS] = [this](network::Packet& packet) { handleLfgQueueStatus(packet); };
    table[Opcode::SMSG_LFG_PROPOSAL_UPDATE] = [this](network::Packet& packet) { handleLfgProposalUpdate(packet); };
    table[Opcode::SMSG_LFG_ROLE_CHECK_UPDATE] = [this](network::Packet& packet) { handleLfgRoleCheckUpdate(packet); };
    // Two opcodes, two bodies. They were sharing a handler, and the party one
    // carries a join flag and three more bytes of padding the player one does
    // not - so every party update read the wrong byte as the queue flag.
    table[Opcode::SMSG_LFG_UPDATE_PLAYER] = [this](network::Packet& packet) { handleLfgUpdatePlayer(packet); };
    table[Opcode::SMSG_LFG_UPDATE_PARTY]  = [this](network::Packet& packet) { handleLfgUpdateParty(packet); };
    table[Opcode::SMSG_LFG_PLAYER_REWARD] = [this](network::Packet& packet) { handleLfgPlayerReward(packet); };
    table[Opcode::SMSG_LFG_BOOT_PROPOSAL_UPDATE] = [this](network::Packet& packet) { handleLfgBootProposalUpdate(packet); };
    table[Opcode::SMSG_LFG_TELEPORT_DENIED] = [this](network::Packet& packet) { handleLfgTeleportDenied(packet); };
    table[Opcode::SMSG_LFG_DISABLED] = [this](network::Packet& /*packet*/) {
        // 0x0055bdc0 case 0x398: everything the dungeon finder held is
        // dropped - the proposal, both queue bodies, the locks - then
        // LFG_UPDATE false and ERR_SYSTEM_DISABLED.
        clearLfgProposal();
        lfgPlayerUpdate_ = LfgUpdateBody{};
        lfgPartyUpdate_ = LfgUpdateBody{};
        lfgLocks_.clear();
        lfgPartyLocks_.clear();
        lfgPlayerLocksReceived_ = false;
        lfgPartyLocksReceived_ = false;
        lfgState_ = LfgState::None;
        owner_.fireAddonEvent("LFG_UPDATE", {eventBool(false)});
        gameError(owner_, ErrTo::Error, "ERR_SYSTEM_DISABLED", "This system is currently disabled.");
    };
    table[Opcode::SMSG_LFG_OFFER_CONTINUE] = [this](network::Packet& packet) {
        // uint32 dungeon entry, which the handler used to skip entirely - and
        // then fired the event with nothing. lfgframe.lua opens with
        // NORMAL_FONT_COLOR_CODE..displayName.."|r", and concatenating nil
        // raises, so the offer took its own handler down every time.
        //
        // The entry packs both halves the way LFGDungeonData::Entry builds it:
        // id in the low twenty-four bits, type in the top eight.
        uint32_t dungeonId = 0, typeId = 0;
        if (packet.hasRemaining(4)) {
            const uint32_t entry = packet.readUInt32();
            dungeonId = entry & 0x00FFFFFFu;
            typeId    = (entry >> 24) & 0xFFu;
        }
        // LFG_OFFER_CONTINUE alone; the dialog it opens says the rest
        // (0x0055bdc0). This printed "Dungeon Finder: You may continue ...".
        std::string name = owner_.getLfgDungeonName(dungeonId);
        // A dungeon with no LFGDungeons.dbc row says nothing (0x0055bdc0 :10039).
        if (name.empty()) return;
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("LFG_OFFER_CONTINUE",
                                           {name, std::to_string(dungeonId),
                                            std::to_string(typeId)});
        }
    };
    table[Opcode::SMSG_LFG_ROLE_CHOSEN] = [this](network::Packet& packet) {
        if (!packet.hasRemaining(13)) { packet.skipAll(); return; }
        uint64_t roleGuid = packet.readUInt64();
        uint8_t  ready    = packet.readUInt8();
        uint32_t roles    = packet.readUInt32();
        std::string pName = owner_.lookupName(roleGuid);
        if (pName.empty())
            if (auto e = owner_.getEntityManager().getEntity(roleGuid))
                if (auto u = std::dynamic_pointer_cast<Unit>(e))
                    pName = u->getName();
        // Nothing said for a choice; a refusal is
        // ERR_LFG_PLAYER_DECLINED_ROLE_CHECK, a system line naming the player
        // (0x0055bdc0, case 699), and the event is for a choice only. This
        // printed "X has chosen: Tank Healer" in English.
        if (pName.empty()) { packet.skipAll(); return; }
        if (!ready) {
            gameError(owner_, ErrTo::Chat, "ERR_LFG_PLAYER_DECLINED_ROLE_CHECK",
                      "%s has declined the role check.", {pName});
            packet.skipAll();
            return;
        }
        // The role-check window lists who has picked what as they pick it,
        // and it learns that from this event alone; it was never fired, so
        // the list stayed blank.
        //
        // Booleans through eventBool: "0" is a number and true in Lua, so a
        // false argument in front of a true one cannot be spelled as text.
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("LFG_ROLE_CHECK_ROLE_CHOSEN", {
                pName,
                eventBool((roles & 0x02) != 0),
                eventBool((roles & 0x04) != 0),
                eventBool((roles & 0x08) != 0)
            });
        }
        packet.skipAll();
    };
    // The one that carries the locks. Skipped wholesale until now, which is
    // why the dungeon finder listed every dungeon as queueable and left the
    // server to refuse.
    table[Opcode::SMSG_LFG_PLAYER_INFO] = [this](network::Packet& packet) {
        handleLfgPlayerInfo(packet);
    };
    table[Opcode::SMSG_LFG_PARTY_INFO] = [this](network::Packet& packet) {
        handleLfgPartyInfo(packet);
    };
    // The raid browser's browse list, which lfrframe.lua fills through
    // SearchLFGGetResults. The packet names the list it describes as a type and
    // an id, and is dropped unless those repack to the list this client asked to
    // join; parseLfgList reads the rest (0x0055b770).
    table[Opcode::SMSG_LFG_UPDATE_SEARCH] = [this](network::Packet& packet) {
        handleLfgUpdateSearch(packet);
    };
    table[Opcode::SMSG_UPDATE_LFG_LIST] = [this](network::Packet& packet) {
        handleUpdateLfgList(packet);
    };
    table[Opcode::SMSG_OPEN_LFG_DUNGEON_FINDER] = [this](network::Packet& packet) {
        // One uint32: the dungeon the server means. The client (0x005528d0,
        // registered for this opcode at 0x006b0b80(0x515,…)) reads it and raises
        // LFG_OPEN_FROM_GOSSIP with it, and lfdframe.lua:91 does the rest from
        // that one number - marks LFDParentFrame.fromGossip, which is what
        // closes the window again when the gossip that asked for it closes
        // (LFDParentFrame's own GOSSIP_CLOSED handler), shows the panel, and
        // sets LFDQueueFrame.type to that dungeon so the panel opens on it
        // rather than on the random queue. Opening the window here instead threw
        // the number away and left the window belonging to nobody.
        uint32_t dungeonId = 0;
        if (packet.hasRemaining(4)) dungeonId = packet.readUInt32();
        packet.skipAll();
        // That flow is FrameXML's from end to end, the gossip window included -
        // so it is the interface's only while the interface draws the gossip.
        // Otherwise the gossip is this client's own window, and so is the
        // dungeon finder it opens: the one the callback brings up, as before.
        if (ui::frameXmlOwns(ui::UiElement::Gossip)) {
            if (owner_.addonEventCallbackRef()) {
                owner_.addonEventCallbackRef()("LFG_OPEN_FROM_GOSSIP",
                                               {std::to_string(dungeonId)});
            }
        } else if (owner_.openLfgCallbackRef()) {
            owner_.openLfgCallbackRef()();
        }
    };

    // ---- Arena ----
    table[Opcode::SMSG_ARENA_TEAM_COMMAND_RESULT] = [this](network::Packet& packet) { handleArenaTeamCommandResult(packet); };
    table[Opcode::SMSG_ARENA_TEAM_QUERY_RESPONSE] = [this](network::Packet& packet) { handleArenaTeamQueryResponse(packet); };
    table[Opcode::SMSG_ARENA_TEAM_ROSTER] = [this](network::Packet& packet) { handleArenaTeamRoster(packet); };
    table[Opcode::SMSG_ARENA_TEAM_INVITE] = [this](network::Packet& packet) { handleArenaTeamInvite(packet); };
    table[Opcode::SMSG_ARENA_TEAM_EVENT] = [this](network::Packet& packet) { handleArenaTeamEvent(packet); };
    table[Opcode::SMSG_ARENA_TEAM_STATS] = [this](network::Packet& packet) { handleArenaTeamStats(packet); };
    table[Opcode::SMSG_ARENA_ERROR] = [this](network::Packet& packet) { handleArenaError(packet); };
    table[Opcode::MSG_PVP_LOG_DATA] = [this](network::Packet& packet) { handlePvpLogData(packet); };

    // ---- Factions / group leader ----
    table[Opcode::SMSG_INITIALIZE_FACTIONS] = [this](network::Packet& p) { handleInitializeFactions(p); };
    table[Opcode::SMSG_SET_FACTION_STANDING] = [this](network::Packet& p) { handleSetFactionStanding(p); };
    table[Opcode::SMSG_SET_FACTION_ATWAR] = [this](network::Packet& p) { handleSetFactionAtWar(p); };
    table[Opcode::SMSG_SET_FACTION_VISIBLE] = [this](network::Packet& p) { handleSetFactionVisible(p); };
    table[Opcode::SMSG_GROUP_SET_LEADER] = [this](network::Packet& p) { handleGroupSetLeader(p); };
}

// ============================================================
// Non-inline accessors requiring GameHandler
// ============================================================

std::string SocialHandler::getWhoAreaName(uint32_t zoneId) const {
    return owner_.getAreaName(zoneId);
}

std::string SocialHandler::getCurrentLfgDungeonName() const {
    return owner_.getLfgDungeonName(lfgDungeonId_);
}

uint32_t SocialHandler::ownGuildId() const {
    // The player's own field first: it is what the server keeps current, and
    // the character list's copy was taken at login - before any guild joined
    // or left since.
    if (const uint32_t live = getEntityGuildId(owner_.getPlayerGuid())) return live;
    const Character* ch = owner_.getActiveCharacter();
    return ch ? ch->guildId : 0;
}

bool SocialHandler::isInGuild() const {
    // Three records, and the newest wins: a guild joined this session is in
    // none of the others until the next login.
    if (inGuild_) return true;
    if (!guildName_.empty()) return true;
    return ownGuildId() != 0;
}

uint32_t SocialHandler::getEntityGuildId(uint64_t guid) const {
    auto entity = owner_.getEntityManager().getEntity(guid);
    if (!entity || entity->getType() != ObjectType::PLAYER) return 0;
    const uint16_t ufUnitEnd = fieldIndex(UF::UNIT_END);
    if (ufUnitEnd == 0xFFFF) return 0;
    return entity->getField(ufUnitEnd + 3);
}

std::optional<GuildEmblem> SocialHandler::lookupGuildEmblem(uint32_t guildId) {
    if (guildId == 0) return std::nullopt;
    if (auto it = guildEmblems_.find(guildId); it != guildEmblems_.end()) return it->second;
    const auto now = std::chrono::steady_clock::now();
    auto pendingIt = pendingGuildNameQueries_.find(guildId);
    if (pendingIt == pendingGuildNameQueries_.end() ||
        std::chrono::duration_cast<std::chrono::seconds>(now - pendingIt->second).count() >= 2) {
        pendingGuildNameQueries_[guildId] = now;
        queryGuildInfo(guildId);
    }
    return std::nullopt;
}

const std::string& SocialHandler::lookupGuildName(uint32_t guildId) {
    if (guildId == 0) return kEmptyString;
    auto it = guildNameCache_.find(guildId);
    if (it != guildNameCache_.end()) return it->second;

    const auto now = std::chrono::steady_clock::now();
    auto pendingIt = pendingGuildNameQueries_.find(guildId);
    const bool shouldQuery =
        pendingIt == pendingGuildNameQueries_.end() ||
        std::chrono::duration_cast<std::chrono::seconds>(now - pendingIt->second).count() >= 2;
    if (shouldQuery) {
        pendingGuildNameQueries_[guildId] = now;
        queryGuildInfo(guildId);
    }
    return kEmptyString;
}

void SocialHandler::askGuildInfoFor(uint32_t guildId, uint64_t playerGuid) {
    if (guildId == 0 || playerGuid == 0 || guildNameCache_.count(guildId)) return;
    guildInfoWaits_[guildId].push_back(playerGuid);
    (void)lookupGuildName(guildId);
}

// ============================================================
// Inspection
// ============================================================

void SocialHandler::inspectTarget() { inspectUnit(owner_.getTargetGuid()); }

// Any player, not only the targeted one: FrameXML's unit menus name the unit
// the menu was opened on, and on a party frame that is not the target.
void SocialHandler::requestInspectHonorData(uint64_t guid) {
    if (guid == 0) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // 0x005e9140: not once the honour is in (0x00c24228) nor while it is
    // asked for (0x00c2422c); then both the honour and the arena teams.
    if (inspectResult_.hasHonorData || inspectHonorAskedFor_ == guid) return;
    const uint32_t wire = wireOpcode(Opcode::MSG_INSPECT_HONOR_STATS);
    if (wire == 0xFFFF) return;
    network::Packet pkt(static_cast<uint16_t>(wire));
    pkt.writeUInt64(guid);
    owner_.getSocket()->send(pkt);
    if (const uint32_t teams = wireOpcode(Opcode::MSG_INSPECT_ARENA_TEAMS); teams != 0xFFFF) {
        network::Packet arena(static_cast<uint16_t>(teams));
        arena.writeUInt64(guid);
        owner_.getSocket()->send(arena);
    }
    inspectHonorAskedFor_ = guid;
}

void SocialHandler::inspectUnit(uint64_t guid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) {
        LOG_WARNING("Cannot inspect: not in world or not connected");
        return;
    }
    // Nothing is said for a unit that cannot be inspected, nor for the
    // request going out: NotifyInspect (0x00522870) returns quietly when
    // CanInspect fails. These were English lines - "You must target a player
    // to inspect.", "You can only inspect players.", "Inspecting X...".
    if (guid == 0) return;
    auto entity = owner_.getEntityManager().getEntity(guid);
    if (!entity || entity->getType() != ObjectType::PLAYER) return;
    // CMSG_INSPECT alone (0x114): the achievements are asked only by
    // SetAchievementComparisonUnit (0x005b1ab0), the one writer of 0x46b.
    auto packet = InspectPacket::build(guid);
    owner_.getSocket()->send(packet);
    // 0x005e76b0: a new inspect target forgets the honour figures and asks.
    if (guid != inspectTarget_) {
        inspectResult_.hasHonorData = false;
        inspectHonorAskedFor_ = 0;
        // ...and the three arena slots' team ids (0x00c241c0, +0x18, +0x30):
        // the last target's teams are not this one's (T552).
        for (auto& team : inspectResult_.arenaTeams) team = {};
        inspectTarget_ = guid;
    }
    auto player = std::static_pointer_cast<Player>(entity);
    LOG_INFO("Sent inspect request for player: ", player->getName(), " (GUID: 0x", std::hex, guid, std::dec, ")");
}

void SocialHandler::clearInspectPlayer() {
    // 0x005e7890: the target pair and the honour state zeroed; its call to
    // the talent code with the emptied pair (0x005c9f70) reaches nothing.
    if (inspectTarget_ == 0) return;
    inspectTarget_ = 0;
    inspectResult_.hasHonorData = false;
    inspectHonorAskedFor_ = 0;
}

void SocialHandler::handleInspectResults(network::Packet& packet) {
    if (isActiveExpansion("tbc") && packet.getOpcode() == wireOpcode(Opcode::SMSG_INSPECT_RESULTS_UPDATE)) {
        uint64_t guid = 0;
        std::array<uint32_t, 19> items{};
        std::array<uint16_t, 19> enchantIds{};
        if (parseInspectEquipmentPayload(packet, guid, items, enchantIds)) {
            // These cores' fixed-size records carry one enchant per slot and
            // nothing else, so the row has the permanent enchant and no gems,
            // property or seed - the shape WotLK's inspect block also leaves
            // when a mask bit is clear.
            std::array<ItemLinkInstance, 19> gear{};
            for (size_t s = 0; s < gear.size(); ++s) gear[s].enchantId = enchantIds[s];
            owner_.cacheInspectedPlayerEquipment(guid, items, gear);

            auto entity = owner_.getEntityManager().getEntity(guid);
            std::string playerName = "Target";
            if (entity) {
                auto player = std::dynamic_pointer_cast<Player>(entity);
                if (player && !player->getName().empty()) playerName = player->getName();
            }

            // TBC servers send inspected gear separately from talent data. Make the
            // gear-only response visible to the Inspect window immediately while
            // preserving talents if a matching talent response already arrived.
            if (inspectResult_.guid != guid) {
                inspectResult_ = InspectResult{};
                inspectResult_.guid = guid;
            }
            inspectResult_.playerName = playerName;
            inspectResult_.itemEntries = items;
            inspectResult_.enchantIds = enchantIds;

            LOG_INFO("SMSG_INSPECT_RESULTS_UPDATE (TBC gear): ", playerName, " has gear in ",
                     std::count_if(items.begin(), items.end(),
                                   [](uint32_t e) { return e != 0; }), "/19 slots");
            if (owner_.addonEventCallbackRef()) {
                // The inspect paperdoll refreshes on UNIT_INVENTORY_CHANGED for
                // the unit it is showing. INSPECT_READY, which this used to fire,
                // is a later expansion's name: not in this client's event-id
                // table, not once in Wow.exe, and no frame of this interface
                // registers it - the gear arrived and the window was never told,
                // keeping whatever it had when it opened. Fired for the unit
                // token this guid answers to, and only when it answers to one: an
                // inspected player who is not the target has no token for the
                // interface to match against.
                const std::string inspectUnit = owner_.guidToUnitId(guid);
                if (!inspectUnit.empty()) {
                    owner_.addonEventCallbackRef()("UNIT_INVENTORY_CHANGED", {inspectUnit});
                }
            }
            return;
        }
        LOG_DEBUG("SMSG_INSPECT_RESULTS_UPDATE (TBC gear): unrecognized payload size=",
                  packet.getSize());
    }

    if (isActiveExpansion("tbc") &&
        packet.getOpcode() == wireOpcode(Opcode::SMSG_INSPECT_TALENT)) {
        if (!packet.hasFullPackedGuid()) return;
        uint64_t guid = packet.readPackedGuid();
        if (guid == 0) return;

        auto entity = owner_.getEntityManager().getEntity(guid);
        std::string playerName = "Target";
        if (entity) {
            auto player = std::dynamic_pointer_cast<Player>(entity);
            if (player && !player->getName().empty()) playerName = player->getName();
        }

        if (inspectResult_.guid != guid) {
            inspectResult_ = InspectResult{};
            inspectResult_.guid = guid;
        }
        inspectResult_.playerName = playerName;

        uint32_t unspentTalents = 0;
        uint32_t spentTalents = 0;
        std::array<uint32_t, 3> treePoints{};
        bool hasTreePoints = false;
        const uint8_t classId = owner_.lookupPlayerClass(guid);
        const size_t talentPayloadStart = packet.getReadPos();
        if (parseTbcInspectTalentPayload(packet, owner_, classId, unspentTalents, spentTalents,
                                         treePoints, hasTreePoints)) {
            inspectResult_.totalTalents = spentTalents;
            inspectResult_.unspentTalents = unspentTalents;
            inspectResult_.hasTalentData = true;
            inspectResult_.hasTalentTreePoints = hasTreePoints;
            inspectResult_.talentTreePoints = treePoints;
            inspectResult_.talentGroups = 1;
            inspectResult_.activeTalentGroup = 0;
        } else {
            packet.setReadPos(talentPayloadStart);
            LOG_INFO("SMSG_INSPECT_TALENT (TBC): ", playerName,
                     " unparsed payload bytes=", packet.getRemainingSize());
        }

        auto gearIt = owner_.inspectedPlayerItemEntriesRef().find(guid);
        if (gearIt != owner_.inspectedPlayerItemEntriesRef().end()) {
            inspectResult_.itemEntries = gearIt->second;
        }

        LOG_INFO("SMSG_INSPECT_TALENT (TBC): ", playerName,
                 " gearCached=", (gearIt != owner_.inspectedPlayerItemEntriesRef().end() ? "yes" : "no"),
                 " payload bytes remaining=", packet.getRemainingSize());
        if (owner_.addonEventCallbackRef()) {
            // The talents of a TBC inspect client arrive on this packet too, and
            // the tab that shows them waits for INSPECT_TALENT_READY (556).
            if (inspectResult_.hasTalentData) owner_.addonEventCallbackRef()("INSPECT_TALENT_READY", {});
            const std::string inspectUnit = owner_.guidToUnitId(guid);
            if (!inspectUnit.empty()) {
                owner_.addonEventCallbackRef()("UNIT_INVENTORY_CHANGED", {inspectUnit});
            }
        }
        return;
    }

    // SMSG_INSPECT_TALENT (WotLK) is a packed guid, then
    // BuildPlayerTalentsInfoData and BuildEnchantmentsInfoData. There is no
    // leading discriminator, and reading one ate the packed guid's mask byte
    // and put everything after it a byte out.
    //
    // The branch that used to sit behind that byte re-parsed the player's own
    // talents into a second set of members on GameHandler. Nothing read them -
    // SpellHandler keeps the ones the talent frame draws from - and this
    // opcode never carries them anyway.
    const bool talentTbc = isPreWotlk();
    if (packet.getRemainingSize() < (talentTbc ? 8u : 2u)) return;
    uint64_t guid = talentTbc
        ? packet.readUInt64() : packet.readPackedGuid();
    if (guid == 0) return;
    // 0x006ce0c0: an answer for anyone but the inspect target (0x00c24220,
    // NotifyInspect) is dropped whole - no talents, no gear record, no event.
    if (!talentTbc && guid != inspectTarget_) {
        LOG_INFO("Inspect talents for 0x", std::hex, guid, " dropped: the inspect target is 0x", inspectTarget_,
                 std::dec);
        packet.skipAll();
        return;
    }

    size_t bytesLeft = packet.getRemainingSize();
    if (bytesLeft < 6) {
        // Before WotLK the guid is the whole answer - a 1.12 realm sends eight
        // bytes and nothing after them, which is the shape and not a
        // truncation. Reported as one, every inspect on turtle wrote a warning
        // into a log that is read for faults.
        if (talentTbc) {
            LOG_INFO("Inspect: this realm answers with the guid alone, so there "
                     "are no talents to show");
        } else {
            LOG_WARNING("SMSG_TALENTS_INFO: too short after guid, ", bytesLeft, " bytes");
        }
        // Said in the log only - this printed "Inspecting X (no talent data
        // available)." into chat, which the original has no line for.
        return;
    }

    uint32_t unspentTalents = packet.readUInt32();
    uint8_t talentGroupCount = packet.readUInt8();
    uint8_t activeTalentGroup = packet.readUInt8();

    auto entity = owner_.getEntityManager().getEntity(guid);
    std::string playerName = "Target";
    if (entity) {
        auto player = std::dynamic_pointer_cast<Player>(entity);
        if (player && !player->getName().empty()) playerName = player->getName();
    }

    // Every spec is sent. Counting all of them reported a dual-spec character
    // as having spent roughly twice what they have - the count stays with the
    // active group - but every group's list is kept, because the client reads
    // the group back out of the argument the talent frame passes it
    // (0x005c57d0), and 0x005c6080 picks the inspect record for that group out
    // of a per-group array of its own.
    uint32_t totalTalents = 0;
    std::array<std::unordered_map<uint32_t, uint8_t>, 2> inspectTalents;
    for (uint8_t g = 0; g < talentGroupCount && g < 2; ++g) {
        bytesLeft = packet.getRemainingSize();
        if (bytesLeft < 1) break;
        uint8_t talentCount = packet.readUInt8();
        for (uint8_t t = 0; t < talentCount; ++t) {
            bytesLeft = packet.getRemainingSize();
            if (bytesLeft < 5) break;
            const uint32_t talentId = packet.readUInt32();
            const uint8_t rank = packet.readUInt8();
            // Rank is zero-based on the wire, as it is for the player's own
            // talents. The inspect talent tab was counting these and
            // throwing them away, so it drew the viewer's own tree with the
            // target's name over it.
            inspectTalents[g][talentId] = static_cast<uint8_t>(rank + 1u);
            if (g == activeTalentGroup) totalTalents++;
        }
        bytesLeft = packet.getRemainingSize();
        if (bytesLeft < 1) break;
        uint8_t glyphCount = packet.readUInt8();
        for (uint8_t gl = 0; gl < glyphCount; ++gl) {
            bytesLeft = packet.getRemainingSize();
            if (bytesLeft < 2) break;
            packet.readUInt16();
        }
    }

    // BuildEnchantmentsInfoData, as 0x006cdf30 reads it.
    std::array<uint32_t, 19> itemEntries{};
    std::array<ItemLinkInstance, 19> gear{};
    const bool sawGear = readInspectEnchantments(packet, itemEntries, gear);

    // A different player means the honour figures in hand are somebody else's.
    // The fields here are assigned one at a time rather than as a whole struct,
    // so anything not named survives - and the honour tab reads
    // HasInspectHonorData to decide whether to ask, so a stale true would show
    // the last player's kills against this one's name and never correct itself.
    // The inspect target's own figures stay: inspectUnit already let the last
    // target's go (0x005e76b0), and its honour answer may have come first.
    if (inspectResult_.guid != guid && guid != inspectTarget_) {
        inspectResult_.hasHonorData = false;
        inspectResult_.honorTodayKills = 0;
        inspectResult_.honorYesterdayKills = 0;
        inspectResult_.honorTodayContribution = 0;
        inspectResult_.honorYesterdayContribution = 0;
        inspectResult_.honorLifetimeKills = 0;
        inspectResult_.honorRank = 0;
    }
    inspectResult_.guid              = guid;
    inspectResult_.playerName        = playerName;
    inspectResult_.totalTalents      = totalTalents;
    inspectResult_.unspentTalents    = unspentTalents;
    inspectResult_.hasTalentData     = true;
    inspectResult_.hasTalentTreePoints = false;
    inspectResult_.talentTreePoints  = {};
    inspectResult_.talentGroups      = talentGroupCount;
    inspectResult_.activeTalentGroup = activeTalentGroup;
    inspectResult_.talentRanksByGroup = std::move(inspectTalents);
    // T551: the inspected player's class, as 0x005c9f70 -> 0x005c64d0 takes it
    // from the unit object itself (UNIT_FIELD_BYTES_0's class byte) to build
    // the inspect tabs (0x00c2112c). The name cache alone was empty for a
    // player whose name came another way, and the tabs fell back to the
    // viewer's own class.
    uint8_t inspectedClass = 0;
    if (entity) {
        if (const uint16_t i = fieldIndex(UF::UNIT_FIELD_BYTES_0); i != 0xFFFF)
            inspectedClass = static_cast<uint8_t>((entity->getField(i) >> 8) & 0xFFu);
    }
    inspectResult_.classId = inspectedClass != 0 ? inspectedClass : owner_.lookupPlayerClass(guid);

    LOG_INFO("Inspect results for ", playerName, ": ", totalTalents, " talents, ",
             unspentTalents, " unspent, ", (int)talentGroupCount, " specs");
    // 0x006ce0c0: the talents (0x005c9ff0) and then INSPECT_TALENT_READY (556),
    // the name the talent tab of the inspect window redraws on, BEFORE
    // 0x006cdf30 clears and refills the gear record - a handler still sees the
    // gear the last answer left. No UNIT_INVENTORY_CHANGED here: the inspect
    // paperdoll's slots read the unit's visible-item fields (0x006de360) and
    // refresh on that event only when those fields change (0x0070aa40).
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("INSPECT_TALENT_READY", {});

    // The permanent enchant of each slot, which is what the inspect window's
    // own row keeps; the gems, the property and the seed the same block
    // carried go to the gear cache, where the links and tooltips ask for them.
    for (size_t s = 0; s < gear.size(); ++s)
        inspectResult_.enchantIds[s] = static_cast<uint16_t>(gear[s].enchantId);

    // The gear is in this packet. It used to be looked up from the cache that
    // Classic's SMSG_INSPECT and TBC's SMSG_INSPECT_RESULTS_UPDATE fill, and
    // nothing filled it on WotLK, so inspecting anyone showed an empty
    // paperdoll however well equipped they were.
    if (sawGear) {
        inspectResult_.itemEntries = itemEntries;
        owner_.cacheInspectedPlayerEquipment(guid, itemEntries, gear);
    } else {
        auto gearIt = owner_.inspectedPlayerItemEntriesRef().find(guid);
        inspectResult_.itemEntries =
            (gearIt != owner_.inspectedPlayerItemEntriesRef().end()) ? gearIt->second
                                                                     : std::array<uint32_t, 19>{};
    }
}

// ============================================================
// Server Info / Who / Social
// ============================================================

void SocialHandler::queryServerTime(bool announce) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    announceServerTime_ = announce;
    auto packet = QueryTimePacket::build();
    owner_.getSocket()->send(packet);
    LOG_INFO("Requested server time");
}

void SocialHandler::requestPlayedTime(bool forChat) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = RequestPlayedTimePacket::build(forChat);
    owner_.getSocket()->send(packet);
    LOG_INFO("Requested played time");
}

// The filter as the client reads it (0x006b5630, who_filter::parse): its
// tags in the client's language, its zones, races and classes by their
// localized names. This sent the whole text as a name with the levels 0 to
// 0, which no character is, so every /who came back empty.
void SocialHandler::queryWho(const std::string& filter) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    who_filter::Tags tags;
    tags.name = interfaceString("WHO_TAG_NAME", "n-");
    tags.guild = interfaceString("WHO_TAG_GUILD", "g-");
    tags.zone = interfaceString("WHO_TAG_ZONE", "z-");
    tags.race = interfaceString("WHO_TAG_RACE", "r-");
    tags.cls = interfaceString("WHO_TAG_CLASS", "c-");
    const WhoNames& names = whoNames();
    const who_filter::Request request = who_filter::parse(filter, tags, names.zones, names.races, names.classes);
    auto packet = WhoPacket::build(request);
    owner_.getSocket()->send(packet);
    LOG_INFO("Sent WHO query \"", filter, "\": levels ", request.minLevel, "-", request.maxLevel,
             " name=\"", request.name, "\" guild=\"", request.guild, "\" zones=", request.zones.size(),
             " words=", request.strings.size());
}

const SocialHandler::WhoNames& SocialHandler::whoNames() const {
    if (whoNames_.loaded) return whoNames_;
    auto* am = owner_.services().assetManager;
    const auto* layouts = pipeline::getActiveDBCLayout();
    if (!am || !am->isInitialized()) return whoNames_;
    whoNames_.loaded = true;
    // Zones: AreaTable's rows with no parent (0x006b5630 takes those whose
    // +0x8 is 0), by the name getAreaName reads (field 11).
    if (auto area = am->loadDBCOptional("AreaTable.dbc"); area && area->isLoaded() && area->getFieldCount() > 11) {
        const auto* layout = layouts ? layouts->getLayout("AreaTable") : nullptr;
        const uint32_t parentF = layout ? layout->tryField("ParentAreaNum") : 2u;
        for (uint32_t r = 0; r < area->getRecordCount(); ++r) {
            if (parentF < area->getFieldCount() && area->getUInt32(r, parentF) != 0) continue;
            const uint32_t id = area->getUInt32(r, 0);
            std::string name = area->getString(r, 11);
            if (id != 0 && !name.empty()) whoNames_.zones.push_back({id, std::move(name)});
        }
    }
    const auto read = [&](const char* file, const char* layoutName, std::vector<who_filter::Named>& out) {
        const auto* layout = layouts ? layouts->getLayout(layoutName) : nullptr;
        if (!layout) return;
        const uint32_t idF = layout->tryField("ID");
        const uint32_t nameF = layout->tryField("Name");
        if (idF == 0xFFFFFFFFu || nameF == 0xFFFFFFFFu) return;
        auto dbc = am->loadDBCOptional(file);
        if (!dbc || !dbc->isLoaded() || nameF >= dbc->getFieldCount()) return;
        for (uint32_t r = 0; r < dbc->getRecordCount(); ++r) {
            std::string name = dbc->getString(r, nameF);
            if (!name.empty()) out.push_back({dbc->getUInt32(r, idF), std::move(name)});
        }
    };
    read("ChrRaces.dbc", "ChrRaces", whoNames_.races);
    read("ChrClasses.dbc", "ChrClasses", whoNames_.classes);
    return whoNames_;
}

std::string SocialHandler::getWhoRaceName(uint32_t raceId) const {
    for (const auto& r : whoNames().races) {
        if (r.id == raceId) return r.name;
    }
    return getRaceName(static_cast<Race>(raceId));
}

std::string SocialHandler::getWhoClassName(uint32_t classId) const {
    for (const auto& c : whoNames().classes) {
        if (c.id == classId) return c.name;
    }
    return getClassName(static_cast<Class>(classId));
}

void SocialHandler::addFriend(const std::string& playerName, const std::string& note) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // 0x006b5400 first marks tutorial 0x15 seen (0x00530450, its
    // CMSG_TUTORIAL_FLAG the first time).
    owner_.flagTutorial(0x15);
    // The request goes out without a word (0x006b6e10); the server's answer,
    // SMSG_FRIEND_STATUS, is what is said. An empty name goes too (T501):
    // 0x006b6af0 sends whatever string it is given, and 0x006b5400 copies
    // the name to 0x130 and the note to 0x1ff bytes (0x0076ed20).
    auto packet = AddFriendPacket::build(playerName.substr(0, 0x130), note.substr(0, 0x1ff));
    owner_.getSocket()->send(packet);
    LOG_INFO("Sent friend request to: ", playerName);
}

void SocialHandler::removeFriend(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // A name not on the list is ERR_FRIEND_NOT_FOUND, a system line, and the
    // removal itself goes out silently (0x006b6f00). These were English.
    // T508: '' is a name like any other - it matches no named row.
    const uint64_t guid = contactGuidByName(playerName, 0x1);
    if (guid == 0) {
        gameError(owner_, ErrTo::Chat, "ERR_FRIEND_NOT_FOUND", "Player not found.");
        return;
    }
    auto packet = DelFriendPacket::build(guid);
    owner_.getSocket()->send(packet);
    LOG_INFO("Sent remove friend request for: ", playerName);
}

void SocialHandler::setFriendNote(const std::string& playerName, const std::string& note) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // As for a removal (0x006b6f70): ERR_FRIEND_NOT_FOUND for a stranger,
    // and nothing for the note being set.
    if (playerName.empty()) return;
    const uint64_t guid = contactGuidByName(playerName, 0x1);
    if (guid == 0) {
        gameError(owner_, ErrTo::Chat, "ERR_FRIEND_NOT_FOUND", "Player not found.");
        return;
    }
    // 0x006b5540: the row keeps the note at once (its 0x200-byte field) and
    // FRIENDLIST_UPDATE is raised before CMSG_SET_CONTACT_NOTES goes; the
    // realm does not answer it.
    for (auto& c : owner_.contactsRef()) {
        if (c.guid != guid || !c.isFriend()) continue;
        c.note = note.substr(0, 0x1ff);
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("FRIENDLIST_UPDATE", {});
        break;
    }
    auto packet = SetContactNotesPacket::build(guid, note);
    owner_.getSocket()->send(packet);
}

static bool sameMuteName(const std::string& a, const std::string& b);

/// The guid of the row of `listMask` whose name matches, case-blind
/// (0x0076ea40), the row's own name or the name cache's for its guid; the
/// exact cache entry first. 0 for none.
uint64_t SocialHandler::contactGuidByName(const std::string& playerName, uint32_t listMask) const {
    if (playerName.empty()) return 0;   // no named row matches ''
    const auto& cache = listMask == 0x1 ? owner_.friendsCacheRef() : owner_.ignoreCacheRef();
    if (const auto it = cache.find(playerName); it != cache.end()) return it->second;
    for (const auto& c : owner_.contactsRef()) {
        if ((c.flags & listMask) == 0) continue;
        std::string name = c.name;
        if (name.empty()) {
            const auto nit = owner_.getPlayerNameCache().find(c.guid);
            if (nit != owner_.getPlayerNameCache().end()) name = nit->second;
        }
        if (sameMuteName(name, playerName)) return c.guid;
    }
    return 0;
}

// AddIgnore (0x006b5f70): a name already on the ignore list - compared
// case-blind against each row's name - gets ERR_IGNORE_ALREADY_S naming that
// row (0x005216f0(0x120, record)) and nothing is sent; otherwise the name
// goes out as CMSG_ADD_IGNORE (0x6c), silent until SMSG_FRIEND_STATUS.
void SocialHandler::addIgnore(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    const auto already = [this](const std::string& name) {
        gameError(owner_, ErrTo::Chat, "ERR_IGNORE_ALREADY_S", "%s is already being ignored.", {name});
    };
    for (const auto& c : owner_.contactsRef()) {
        if (!c.isIgnored() || !sameMuteName(c.name, playerName)) continue;
        already(c.name);
        return;
    }
    for (const auto& [name, guid] : owner_.ignoreCacheRef()) {
        if (!owner_.ignoreListGuidsRef().count(guid) || !sameMuteName(name, playerName)) continue;
        already(name);
        return;
    }
    auto packet = AddIgnorePacket::build(playerName);
    owner_.getSocket()->send(packet);
    LOG_INFO("Sent ignore request for: ", playerName);
}

void SocialHandler::removeIgnore(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // ERR_IGNORE_NOT_FOUND for a name not on the list (0x006b7040), and
    // nothing for the request going out. These were English.
    const uint64_t guid = contactGuidByName(playerName, 0x2);
    if (guid == 0) {
        gameError(owner_, ErrTo::Chat, "ERR_IGNORE_NOT_FOUND", "Player not found.");
        return;
    }
    auto packet = DelIgnorePacket::build(guid);
    owner_.getSocket()->send(packet);
    // The list lets the row go when SMSG_FRIEND_STATUS 0x10 says so
    // (0x006b73a0), not here.
    LOG_INFO("Sent remove ignore request for: ", playerName);
}

/// A name as the contact lists match one. Both mute walks compare with
/// 0x0076ea40 - case-blind, against the "%s-%s" display name the record cache
/// holds - so the row a player typed differs from the row the realm sent only in
/// case. Rows whose name was never resolved are not compared at all: the walk
/// skips them when the record lookup answers nothing.
static bool sameMuteName(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty()) return false;
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) ==
                      std::tolower(static_cast<unsigned char>(y));
           });
}

// AddMute (0x006b6c30 → 0x006b62c0). The walk over the client's own mute array
// decides the whole thing: a name it finds gets ERR_VOICE_IGNORE_ALREADY_S
// naming that row (0x005216f0(0x239, record) → ERR_VOICE_IGNORE_ALREADY_S, the
// 569th row of the error table) and the request is never sent; only a walk that
// runs past all fifty rows sends, and it sends the NAME (0x3db).
void SocialHandler::addVoiceIgnore(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    for (const auto& c : owner_.contactsRef()) {
        if (!c.isMuted()) continue;
        if (!sameMuteName(c.name, playerName)) continue;
        gameError(owner_, ErrTo::Chat, "ERR_VOICE_IGNORE_ALREADY_S",
                  "%s is already muted.", {c.name});
        return;
    }
    auto packet = AddVoiceIgnorePacket::build(playerName);
    owner_.getSocket()->send(packet);
    LOG_INFO("Sent mute request for: ", playerName);
}

// DelMute (0x006b7da0 → 0x006b7120) is the same walk the other way: found, and
// that row's GUID goes out as 0x3dc - the client has no name to send, because
// the row is the only place a GUID for that player was ever given to it. Not
// found, and ERR_VOICE_IGNORE_NOT_FOUND (0x005216f0(0x238)) with no packet.
// Neither path touches the array: the mute list is the realm's, and it changes
// when the next SMSG_CONTACT_LIST says it did.
void SocialHandler::removeVoiceIgnore(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    for (const auto& c : owner_.contactsRef()) {
        if (!c.isMuted() || !sameMuteName(c.name, playerName)) continue;
        auto packet = DelVoiceIgnorePacket::build(c.guid);
        owner_.getSocket()->send(packet);
        LOG_INFO("Sent unmute request for: ", playerName);
        return;
    }
    gameError(owner_, ErrTo::Chat, "ERR_VOICE_IGNORE_NOT_FOUND", "Player not found.");
}

void SocialHandler::randomRoll(uint32_t minRoll, uint32_t maxRoll) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (minRoll > maxRoll) std::swap(minRoll, maxRoll);
    // The client's own ceiling (0x00516610); RandomRoll refuses past it.
    if (maxRoll > 1000000) maxRoll = 1000000;
    auto packet = RandomRollPacket::build(minRoll, maxRoll);
    owner_.getSocket()->send(packet);
    LOG_INFO("Rolled ", minRoll, "-", maxRoll);
}

// ============================================================
// Logout
// ============================================================

void SocialHandler::requestLogout(bool exitAfterLogout) {
    // Exit Game leaves the world tidily first (0x006b1930: CMSG_LOGOUT_REQUEST,
    // quit flag +0x2f58); a realm's refusal keeps the client (0x006b08b0).
    //
    // With no connection there is nobody to ask. At the login screen, or after
    // a disconnect, the button did nothing whatsoever.
    if (!owner_.getSocket()) {
        if (exitAfterLogout && owner_.logoutCompleteCallbackRef()) {
            owner_.logoutCompleteCallbackRef()(true);
        }
        return;
    }
    // Asked again while a logout is pending: nothing, for Logout and Quit
    // alike (0x006b1930 returns on +0x2f59). Leaving at once is ForceQuit's.
    if (loggingOut_) return;
    auto packet = LogoutRequestPacket::build();
    owner_.getSocket()->send(packet);
    loggingOut_ = true;
    exitAfterLogout_ = exitAfterLogout;
    LOG_WARNING("Sent logout request (exitAfterLogout=", exitAfterLogout ? "yes" : "no", ")");  // temporary
}

void SocialHandler::cancelLogout() {
    if (!owner_.getSocket()) return;
    // No line either way: the original's cancel answers with LOGOUT_CANCEL
    // (event 0x105, 0x006b0900), which closes the countdown popup. This
    // printed "Not currently logging out." and "Logout cancelled."
    if (!loggingOut_) return;
    auto packet = LogoutCancelPacket::build();
    owner_.getSocket()->send(packet);
    loggingOut_ = false;
    exitAfterLogout_ = false;
    logoutCountdown_ = 0.0f;
    LOG_INFO("Cancelled logout");
}

void SocialHandler::dropLogoutForNewWorld() {
    // 0x00403b70 -> 0x006b1840: a logout asked (+0x2f59) is over, told by
    // LOGOUT_CANCEL; nothing is sent.
    if (!std::exchange(loggingOut_, false)) return;
    exitAfterLogout_ = false;
    logoutCountdown_ = 0.0f;
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("LOGOUT_CANCEL", {});
}

// ============================================================
// Guild
// ============================================================

void SocialHandler::requestGuildInfo() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildInfoPacket::build();
    owner_.getSocket()->send(packet);
}

// GuildRoster() (0x005ca9b0): sent only when ten seconds have passed since
// the last roster request, whoever made it.
void SocialHandler::requestGuildRosterThrottled() {
    if (std::chrono::steady_clock::now() < guildRosterAllowedAt_) return;
    requestGuildRoster();
}

void SocialHandler::requestGuildRoster() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildRosterPacket::build();
    owner_.getSocket()->send(packet);
    // Every request restarts the ten seconds GuildRoster() waits out
    // (0x00c22ac8 = now + 10000, set by 0x005ca9b0 and 0x005caaf0 alike).
    guildRosterAllowedAt_ = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    // Said in the log, not to the player. This is asked for far more often
    // than a person would ask for it: eight places here request a roster after
    // a guild change, and the interface asks whenever the mail frame or the
    // friends frame opens with an empty one. Every one of those put a line in
    // chat that the real client never writes.
    LOG_DEBUG("Requested guild roster");
}

void SocialHandler::requestGuildPermissions() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::MSG_GUILD_PERMISSIONS));
    owner_.getSocket()->send(packet);
}

void SocialHandler::onPlayerEnteredWorld() {
    // 0x005cb900: rank 0's tab flags and items a day (0x00c21e68..0x00c21e94)
    // to -1, then the rights asked for when the player is in a guild. Only
    // MSG_GUILD_PERMISSIONS here; the money is asked for beside it in
    // 0x00528010 (0x005a56f0).
    guildRankTable_[0].bankTabRights.fill(0xFFFFFFFFu);
    guildRankTable_[0].bankTabSlotsPerDay.fill(0xFFFFFFFFu);
    if (getEntityGuildId(owner_.getPlayerGuid()) != 0) requestGuildPermissions();
}

void SocialHandler::fillRaidPlayerRow() {
    // 0x00572e40: with a raid roster held, its first row with guid 0 - the
    // player's, when the roster came before the player did - takes the
    // player's guid; its name known (the player's own always is) and no
    // other name awaited (WoWee holds the list's names with the roster), the
    // roster says RAID_ROSTER_UPDATE. A roster whose rows are all filled
    // says nothing.
    if (!raidRosterHeld_ || !raidPlayerRowEmpty_) return;
    raidPlayerRowEmpty_ = false;
    owner_.fireAddonEvent("RAID_ROSTER_UPDATE", {});
}

// MSG_GUILD_PERMISSIONS's answer (0x005cb9f0): read only with the player in
// the world. It writes the rank's row of the rank table the roster fills
// (0x00c21e60, 0x38 a rank: rights, gold per day, six tab flags, six item
// counts) and the count of tabs bought (0x00c1dc0c), then raises
// GUILD_ROSTER_UPDATE with nothing (event 400). Everything that reads the
// player's or the edited rank's rights reads that row: the Can* queries,
// CanGuildBankRepair, GetGuildBankTabInfo, GetGuildBankTabPermissions,
// GetGuildBankWithdrawLimit, GuildControlGetRankFlags.
void SocialHandler::handleGuildPermissions(network::Packet& packet) {
    if (!owner_.getEntityManager().getEntity(owner_.getPlayerGuid())) {
        packet.skipAll();
        return;
    }
    GuildPermissionsData data;
    if (!GuildPermissionsParser::parse(packet, data)) {
        packet.skipAll();
        return;
    }
    // Into the rank table by the rank it names, whether or not the roster
    // listed that rank (the client indexes its ten rows unchecked).
    if (data.rankId < guildRankTable_.size()) guildRankTable_[data.rankId] = data.rank;
    owner_.setGuildBankTabCount(data.purchasedTabs);
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("GUILD_ROSTER_UPDATE", {});
}

// The longer "guild information" text, which is a different field from the
// message of the day and has its own opcode.
void SocialHandler::setGuildInfoText(const std::string& text) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_INFO_TEXT));
    packet.writeString(text);
    owner_.getSocket()->send(packet);
    // SetGuildInfoText (0x005cb820) sends this alone; the roster is the
    // interface's to ask for (GuildRoster), not this.
}

void SocialHandler::playerInvalidated(uint64_t guid) {
    // 0x00635400 -> 0x00513da0 -> 0x005caaf0: a member of the guild roster
    // has its roster asked again at once, the ten seconds GuildRoster()
    // waits restarted.
    if (guid == 0) return;
    for (const auto& m : guildRoster_.members) {
        if (m.guid != guid) continue;
        requestGuildRoster();
        break;
    }
    // Then 0x005bde60: with the player there, an event of the calendar that
    // player made has the calendar asked for again (0x005bbb40, which marks
    // it asked) - whether or not it was asked before.
    if (!owner_.getEntityManager().getEntity(owner_.getPlayerGuid()) || !owner_.getSocket()) return;
    for (const auto& ev : owner_.getCalendarData().events) {
        if (ev.creatorGuid != guid) continue;
        owner_.getSocket()->send(network::Packet(wireOpcode(Opcode::CMSG_CALENDAR_GET_CALENDAR)));
        calendarAsked_ = true;
        return;
    }
}

// Turn a letter into a readable item, which is what "take" does to a mail whose
// body is the thing being kept.
// 0x0056eef0: not while a mail request is unanswered (0x00beb1e4), and the
// copy is one itself - the next mail answer settles it.
void SocialHandler::takeInboxTextItem(uint32_t mailId) {
    auto* inventory = owner_.getInventoryHandler();
    const uint64_t mailbox = inventory ? inventory->getMailboxGuid() : 0;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket() || mailbox == 0) return;
    if (inventory->mailBusy()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_MAIL_CREATE_TEXT_ITEM));
    packet.writeUInt64(mailbox);
    packet.writeUInt32(mailId);
    owner_.getSocket()->send(packet);
    inventory->noteMailRequestOut();
}

void SocialHandler::setGuildMotd(const std::string& motd) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // No line of its own: the new message comes back as the GUILD_MOTD event,
    // which the chat frame prints. This said "Guild MOTD updated." besides.
    auto packet = GuildMotdPacket::build(motd);
    owner_.getSocket()->send(packet);
}

void SocialHandler::promoteGuildMember(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // The guild commands go out silently and the server's answer is what is
    // said - SMSG_GUILD_EVENT or SMSG_GUILD_COMMAND_RESULT. These printed
    // "Promoting X...", "Demoting X...", "Leaving guild...", "Inviting X to
    // guild..." and refused an empty name in English. 0x00522bc0 sends an
    // empty name as it is.
    auto packet = GuildPromotePacket::build(playerName);
    owner_.getSocket()->send(packet);
}

void SocialHandler::demoteGuildMember(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildDemotePacket::build(playerName);   // 0x00522c90: "" too
    owner_.getSocket()->send(packet);
}

void SocialHandler::leaveGuild() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildLeavePacket::build();
    owner_.getSocket()->send(packet);
}

void SocialHandler::inviteToGuild(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // T507: 0x00522a20 sends any string it was handed, '' included, as
    // GuildPromote does (0x00522bc0); the realm answers.
    auto packet = GuildInvitePacket::build(playerName);
    owner_.getSocket()->send(packet);
}

void SocialHandler::kickGuildMember(const std::string& playerName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildRemovePacket::build(playerName);
    owner_.getSocket()->send(packet);
}

void SocialHandler::disbandGuild() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildDisbandPacket::build();
    owner_.getSocket()->send(packet);
}

void SocialHandler::setGuildLeader(const std::string& name) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildLeaderPacket::build(name);
    owner_.getSocket()->send(packet);
}

void SocialHandler::setGuildPublicNote(const std::string& name, const std::string& note) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildSetPublicNotePacket::build(name, note);
    owner_.getSocket()->send(packet);
}

void SocialHandler::setGuildOfficerNote(const std::string& name, const std::string& note) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildSetOfficerNotePacket::build(name, note);
    owner_.getSocket()->send(packet);
}

void SocialHandler::acceptGuildInvite() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    pendingGuildInvite_ = false;
    // What the invite called it, until the guild names itself: the roster that
    // confirms the join does not carry a name, and the query that does needs
    // an id the player only has once the server has moved them.
    joinedGuildName_ = pendingGuildInviteGuildName_;
    auto packet = GuildAcceptPacket::build();
    owner_.getSocket()->send(packet);
    // AcceptGuild 0x0051abd0 -> 0x006d4760 is CMSG_GUILD_ACCEPT alone: no
    // CMSG_GUILD_ROSTER. The join's SMSG_GUILD_EVENT raises
    // GUILD_ROSTER_UPDATE (0x006d92d0 -> 0x005ca0f0(1)) and the guild
    // panel asks for the roster itself (GuildRoster on show / on the event).
}

void SocialHandler::declineGuildInvite() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    pendingGuildInvite_ = false;
    auto packet = GuildDeclineInvitationPacket::build();
    owner_.getSocket()->send(packet);
}

void SocialHandler::noteGuildTimestamp(uint32_t guildId, uint32_t timestamp) {
    if (guildId == 0) return;
    auto [it, fresh] = guildTimestamps_.try_emplace(guildId, timestamp);
    if (!fresh && it->second == timestamp) return;
    it->second = timestamp;
    // The record stays until the answer replaces it; a design that has not
    // changed paints nothing new.
    pendingGuildNameQueries_[guildId] = std::chrono::steady_clock::now();
    queryGuildInfo(guildId);
}

void SocialHandler::queryGuildInfo(uint32_t guildId) {
    // Allow guild queries at the character screen too - the socket is
    // connected and the server accepts CMSG_GUILD_QUERY before login.
    if (!owner_.getSocket()) return;
    auto packet = GuildQueryPacket::build(guildId);
    owner_.getSocket()->send(packet);
}

void SocialHandler::createGuild(const std::string& guildName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildCreatePacket::build(guildName);
    owner_.getSocket()->send(packet);
}

void SocialHandler::addGuildRank(const std::string& rankName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildAddRankPacket::build(rankName);
    owner_.getSocket()->send(packet);
}

void SocialHandler::deleteGuildRank() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildDelRankPacket::build();
    owner_.getSocket()->send(packet);
}

void SocialHandler::requestPetitionShowlist(uint64_t npcGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = PetitionShowlistPacket::build(npcGuid);
    owner_.getSocket()->send(packet);
}

void SocialHandler::buyPetition(uint64_t npcGuid, const std::string& guildName,
                                uint32_t clientIndex) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = PetitionBuyPacket::build(npcGuid, guildName, clientIndex);
    owner_.getSocket()->send(packet);
}

// SignPetition([slot]) 0x005cf140: CMSG_PETITION_SIGN with the charter shown
// and the slot rounded, 1 without one; the charter counts as signed here
// (0x00c22b34 = 1), so closing it declines nothing.
void SocialHandler::signPetition(uint64_t petitionGuid, uint8_t slot) {
    if (!owner_.getSocket() || owner_.getState() != WorldState::IN_WORLD) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_PETITION_SIGN));
    pkt.writeUInt64(petitionGuid);
    pkt.writeUInt8(slot);
    owner_.getSocket()->send(pkt);
    if (petitionInfo_.petitionGuid == petitionGuid) petitionInfo_.signedHere = true;
}

// 0x005ceef0(0, ...): with a charter shown, one known (the petition record
// 0x00c22b40), not signed (0x00c22b34) and not the player's own (record +8)
// is declined - MSG_PETITION_DECLINE (0x1c2) with its guid, which tells the
// owner ERR_PETITION_DECLINED_S - then the charter is let go and
// PETITION_CLOSED (0x17e) raised. ClosePetition (0x005cf020) and a new
// charter shown (0x006d6dda) both come through here.
void SocialHandler::closePetition() {
    if (petitionInfo_.petitionGuid == 0) return;
    if (!petitionInfo_.signedHere && petitionInfo_.queried &&
        petitionInfo_.ownerGuid != owner_.getPlayerGuid() &&
        owner_.getSocket() && owner_.getState() == WorldState::IN_WORLD) {
        network::Packet decline(wireOpcode(Opcode::MSG_PETITION_DECLINE));
        decline.writeUInt64(petitionInfo_.petitionGuid);
        owner_.getSocket()->send(decline);
    }
    petitionInfo_ = PetitionInfo{};
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("PETITION_CLOSED", {});
}

void SocialHandler::turnInPetition(uint64_t petitionGuid, bool blankDesign) {
    if (!owner_.getSocket() || owner_.getState() != WorldState::IN_WORLD) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_TURN_IN_PETITION));
    pkt.writeUInt64(petitionGuid);
    // 0x005a2600: the vendor slot's turn-in carries the five tabard words of a
    // team banner, all -1 - only the arena turn-in designs one.
    if (blankDesign) {
        for (int i = 0; i < 5; ++i) pkt.writeUInt32(0xFFFFFFFFu);
    }
    owner_.getSocket()->send(pkt);
}

void SocialHandler::turnInArenaPetition(uint64_t petitionGuid, const std::array<uint32_t, 5>& design) {
    if (!owner_.getSocket() || owner_.getState() != WorldState::IN_WORLD) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_TURN_IN_PETITION));
    pkt.writeUInt64(petitionGuid);
    for (uint32_t word : design) pkt.writeUInt32(word);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::offerPetition(uint64_t petitionGuid, uint64_t targetGuid, uint32_t leadWord) {
    if (!owner_.getSocket() || owner_.getState() != WorldState::IN_WORLD) return;
    if (petitionGuid == 0 || targetGuid == 0) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_OFFER_PETITION));
    // The leading dword: an arena charter's minSignatures + 1, else 0
    // (0x005cf220); AzerothCore reads it and throws it away.
    pkt.writeUInt32(leadWord);
    pkt.writeUInt64(petitionGuid);
    pkt.writeUInt64(targetGuid);
    owner_.getSocket()->send(pkt);
}

// ============================================================
// Ready Check
// ============================================================

void SocialHandler::initiateReadyCheck() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // DoReadyCheck (0x005732b0): without the lead - or a raid assistant's
    // rank - it returns without a word, and while a check is still running it
    // says ERR_READY_CHECK_IN_PROGRESS. READY_CHECK comes back with the
    // server's MSG_RAID_READY_CHECK.
    if (!leadsOrAssists(owner_.getPartyData(), owner_.getPlayerGuid())) return;
    if (readyCheckRunning()) {
        owner_.addUIError(interfaceString("ERR_READY_CHECK_IN_PROGRESS", "A ready check is already in progress."));
        owner_.playGameErrorSound("ERR_READY_CHECK_IN_PROGRESS");
        return;
    }
    auto packet = ReadyCheckPacket::build();
    owner_.getSocket()->send(packet);
}

void SocialHandler::respondToReadyCheck(bool ready) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // ConfirmReadyCheck (0x005740c0) sends the answer and says nothing. This
    // printed "You are ready." / "You are not ready." Only in a group (a raid,
    // 0x00beb608, or a group guid, 0x00bd1948) and while a ready check runs
    // (0x00beb61c set and not yet reached) - else nothing (T498).
    if (!isInGroup() || !readyCheckRunning()) return;
    auto packet = ReadyCheckConfirmPacket::build(ready);
    owner_.getSocket()->send(packet);
}

// ============================================================
// Duel
// ============================================================

void SocialHandler::acceptDuel() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    pendingDuelRequest_ = false;
    // AcceptDuel and CancelDuel send and say nothing; these printed "You
    // accept the duel." and "You have forfeited the duel."
    // Both send whatever is under way, with the flag DUEL_REQUESTED kept
    // (DAT_00c22b58, zero once DUEL_COMPLETE let it go): 0x005cfdb0 ->
    // 0x005cfbd0 (0x16c) and 0x005cfdc0 -> 0x005cfc50 (0x16d) test nothing.
    auto pkt = DuelAcceptPacket::build(duelArbiterGuid_);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::forfeitDuel() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    pendingDuelRequest_ = false;
    auto packet = DuelCancelPacket::build(duelArbiterGuid_);
    owner_.getSocket()->send(packet);
}

void SocialHandler::proposeDuel(uint64_t targetGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // StartDuel (0x005cf950) sends the challenge without a word, and with
    // no unit nothing at all; ERR_DUEL_REQUESTED comes back with the
    // server's SMSG_DUEL_REQUESTED. These were English lines.
    if (targetGuid == 0) return;
    // 12340 resolves the unit for players only (0x00520190, mask 0x10), so a
    // creature is no unit and nothing goes out. Departure decided by the user
    // (T542): the realm's NPCBots may be challenged. A bot is told by a player
    // race in its UNIT_FIELD_BYTES_0 - hired and wandering bots carry one,
    // guards, vendors, critters and mobs have none (TESTER u5's data) - so
    // every other creature is refused as 12340 refuses all of them.
    if (((targetGuid >> 48) & 0xFFFF) != 0) {
        const auto unit = owner_.getEntityManager().getEntity(targetGuid);
        const uint32_t race = unit
            ? (unit->getField(fieldIndex(UF::UNIT_FIELD_BYTES_0)) & 0xFFu) : 0u;
        if (race == 0 || race >= 12) {
            LOG_INFO("StartDuel: 0x", std::hex, targetGuid, std::dec,
                     " is a creature without a player race (not a bot) - nothing sent");
            return;
        }
    }
    // The challenge is the player's duel spell (the learned one with effect
    // 83, DAT_00be7d90 - 7266) cast through the ordinary cast, 0x0080da40:
    // a mounted player gets down first by autoDismount (0x0080ac90), which
    // building the cast packet here skipped (T543).
    owner_.castSpell(7266, targetGuid);
    duelOpponentGuid_ = targetGuid;
}

void SocialHandler::handleDuelRequested(network::Packet& packet) {
    if (!packet.hasRemaining(16)) { packet.skipAll(); return; }
    // The flag first, then the challenger. Read the other way round, the
    // challenger was the flag - a game object no name lookup could find, so
    // the challenge came from a hex number - and the flag, which the accept
    // and the refusal both have to name, was thrown away.
    duelArbiterGuid_ = packet.readUInt64();
    duelChallengerGuid_ = packet.readUInt64();
    // The server sends this to both players. The one who issued the challenge
    // keeps the flag, to be able to call it off, and is not asked to accept it
    // - but is told ERR_DUEL_REQUESTED, a system line, and answers with its
    // own CMSG_DUEL_ACCEPTED naming the flag (0x005cfcd0 -> 0x005cfbd0, opcode
    // 0x16c), which the realm takes as nothing from the challenger.
    const bool canSend = owner_.getState() == WorldState::IN_WORLD && owner_.getSocket();
    if (duelChallengerGuid_ == owner_.getPlayerGuid()) {
        pendingDuelRequest_ = false;
        gameError(owner_, ErrTo::Chat, "ERR_DUEL_REQUESTED", "You have requested a duel.");
        if (canSend) owner_.getSocket()->send(DuelAcceptPacket::build(duelArbiterGuid_));
        return;
    }
    // A challenger on the ignore list (0x006b52e0) is turned down at once:
    // CMSG_DUEL_CANCELLED with the flag (0x005cfc50, 0x16d), the flag
    // forgotten, nothing shown.
    if (owner_.ignoreListGuidsRef().count(duelChallengerGuid_) != 0) {
        pendingDuelRequest_ = false;
        if (canSend) owner_.getSocket()->send(DuelCancelPacket::build(duelArbiterGuid_));
        duelArbiterGuid_ = 0;
        return;
    }
    duelOpponentGuid_ = duelChallengerGuid_;
    pendingDuelRequest_ = true;
    // The DUEL_REQUESTED popup says it; no chat line (0x005cfcd0). This
    // printed "X challenges you to a duel!" The event goes only for a
    // challenger the client has as a player object (0x004d4db0 type 0x10),
    // with its name (0x0072a000); the challenge is kept either way.
    duelChallengerName_.clear();
    auto entity = owner_.getEntityManager().getEntity(duelChallengerGuid_);
    if (!entity || entity->getType() != ObjectType::PLAYER) return;
    if (auto* unit = dynamic_cast<Unit*>(entity.get()))
        duelChallengerName_ = unit->getName();
    if (duelChallengerName_.empty()) {
        auto nit = owner_.getPlayerNameCache().find(duelChallengerGuid_);
        if (nit != owner_.getPlayerNameCache().end()) duelChallengerName_ = nit->second;
    }
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("DUEL_REQUESTED", {duelChallengerName_});
}

void SocialHandler::handleDuelComplete(network::Packet& packet) {
    if (!packet.hasRemaining(1)) return;
    uint8_t started = packet.readUInt8();
    pendingDuelRequest_ = false;
    duelCountdownMs_ = 0;
    // The countdown's timer is cancelled with the duel (0x005cfa90).
    duelCountdownNextAt_.reset();
    duelOpponentGuid_ = 0;
    // Only for a duel the client knows of - the flag DUEL_REQUESTED named
    // (DAT_00c22b58), which is let go here (0x005cfa90): ERR_DUEL_CANCELLED
    // for one that never began, in yellow on screen as the table routes it,
    // and DUEL_FINISHED. Without a flag, neither.
    if (duelArbiterGuid_ == 0) return;
    duelArbiterGuid_ = 0;
    if (!started)
        gameError(owner_, ErrTo::Info, "ERR_DUEL_CANCELLED", "Duel cancelled.");
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("DUEL_FINISHED", {});
}

void SocialHandler::handleDuelWinner(network::Packet& packet) {
    if (!packet.hasRemaining(3)) return;
    uint8_t duelType = packet.readUInt8();
    std::string winner = packet.readString();
    std::string loser  = packet.readString();
    // DUEL_WINNER_KNOCKOUT, or DUEL_WINNER_RETREAT for a duel fled, the two
    // names in the order they came - a system line (0x005cfb20). These were
    // English.
    owner_.addSystemChatMessage(duelType == 0
        ? interfaceFormat("DUEL_WINNER_KNOCKOUT", "%1$s has defeated %2$s in a duel", {winner, loser})
        : interfaceFormat("DUEL_WINNER_RETREAT", "%2$s has fled from %1$s in a duel", {winner, loser}));
}

// ============================================================
// Party / Raid
// ============================================================

void SocialHandler::inviteToGroup(const std::string& playerName, uint32_t roles) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // 0x006d4300 first marks tutorial 0x11 seen (0x00530450, its
    // CMSG_TUTORIAL_FLAG the first time) - before the self test.
    owner_.flagTutorial(0x11);
    // One's own name, matched without case, is refused before the request
    // (0x006d4300): ERR_INVITE_SELF.
    if (const Character* self = owner_.getActiveCharacter(); self && !playerName.empty()) {
        auto lower = [](std::string v) {
            for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return v;
        };
        if (lower(playerName) == lower(self->name)) {
            gameError(owner_, ErrTo::Error, "ERR_INVITE_SELF", "You can't invite yourself to a group.");
            return;
        }
    }
    LOG_WARNING(">>> Sending CMSG_GROUP_INVITE to '", playerName, "'");
    auto packet = GroupInvitePacket::build(playerName, roles);
    owner_.getSocket()->send(packet);
}

void SocialHandler::acceptGroupInvite(uint32_t roles) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    LOG_WARNING(">>> Sending CMSG_GROUP_ACCEPT");
    pendingGroupInvite = false;
    auto packet = GroupAcceptPacket::build(roles);
    owner_.getSocket()->send(packet);
}

void SocialHandler::declineGroupInvite() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    pendingGroupInvite = false;
    auto packet = GroupDeclinePacket::build();
    owner_.getSocket()->send(packet);
}

void SocialHandler::acceptArenaTeamInvite() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_ARENA_TEAM_ACCEPT));
    owner_.getSocket()->send(packet);
}

void SocialHandler::declineArenaTeamInvite() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_ARENA_TEAM_DECLINE));
    owner_.getSocket()->send(packet);
}

// The four arena team commands that had no sender. Every one is the team id
// and, for three of them, a player name - the shape AzerothCore reads in
// ArenaTeamHandler.cpp: `recvData >> arenaTeamId >> name`. A slot without a
// team is sent as team 0 (0x00515cc0..0x00516130 read the slot table and send
// what is there; the realm answers it). Disband and the two
// invite answers below were already built; these four were named by the
// interface's own popups and slash commands and reached bindings with nothing
// behind them, so the buttons closed and nothing happened.
void SocialHandler::arenaTeamInvite(uint32_t teamId, const std::string& name) {
    if (name.empty()) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_ARENA_TEAM_INVITE));
    packet.writeUInt32(teamId);
    packet.writeString(name);
    owner_.getSocket()->send(packet);
}

void SocialHandler::arenaTeamLeave(uint32_t teamId) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_ARENA_TEAM_LEAVE));
    packet.writeUInt32(teamId);
    owner_.getSocket()->send(packet);
}

void SocialHandler::arenaTeamRemove(uint32_t teamId, const std::string& name) {
    if (name.empty()) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_ARENA_TEAM_REMOVE));
    packet.writeUInt32(teamId);
    packet.writeString(name);
    owner_.getSocket()->send(packet);
}

void SocialHandler::arenaTeamSetLeader(uint32_t teamId, const std::string& name) {
    if (name.empty()) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_ARENA_TEAM_LEADER));
    packet.writeUInt32(teamId);
    packet.writeString(name);
    owner_.getSocket()->send(packet);
}

void SocialHandler::disbandArenaTeam(uint32_t teamId) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_ARENA_TEAM_DISBAND));
    packet.writeUInt32(teamId);
    owner_.getSocket()->send(packet);
}

// A letter reported (0x0056faf0). Type 0 of CMSG_COMPLAIN is mail, and the
// three values after the sender are ones the server logs and ignores: a zero,
// the mail's own id, and another zero.
//
// What the reference does around that packet:
//
//   It refuses when the realm has no complaint system on - the byte of
//   SMSG_FEATURE_SYSTEM_STATUS, the client's 0xbceffc, which the answer to a
//   complaint can switch off again - and when no mailbox stands open in front of
//   the player (that guid pair at 0x00beb030), because the inbox it re-reads
//   below is addressed to that object.
//
//   It refuses a sender this session has already reported, and answers that with
//   the interface's own line and no packet at all. The list it reads is the one
//   every report verb writes into - the calendar's, the chat line's and this one
//   - and it is not the realm's ignore roster beside it. Filling it is the same
//   call's job as reporting: the sender goes in at the head before the packet is
//   built, which is why a second report of the same letter says so rather than
//   sending again.
//
//   It asks for the letters again afterwards: CMSG_GET_MAIL_LIST to the mailbox
//   the window is open at. The letter just reported may not be among them any
//   more, and the mail frame is still looking at it.
void SocialHandler::reportMailSpam(uint64_t senderGuid, uint32_t mailId) {
    if (senderGuid == 0) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // 0x0056faf0: not while a mail request is unanswered (0x00beb1e4).
    if (auto* inventory = owner_.getInventoryHandler(); inventory && inventory->mailBusy()) return;
    if (!owner_.complaintsEnabled()) return;
    if (!owner_.isMailboxOpen()) return;
    if (owner_.reportedBeforeOrNote(senderGuid)) {
        owner_.addSystemChatMessage(
            interfaceString("COMPLAINT_ADDED", "Complaint Registered."));
        return;
    }
    network::Packet packet(wireOpcode(Opcode::CMSG_COMPLAIN));
    packet.writeUInt8(0);              // 0 = mail, 1 = chat
    packet.writeUInt64(senderGuid);
    packet.writeUInt32(0);
    packet.writeUInt32(mailId);
    packet.writeUInt32(0);
    owner_.getSocket()->send(packet);
    // The letter's window closed (CLOSE_INBOX_ITEM, event 0x1c5, with its
    // place from 1), then the inbox asked for again (0x23a).
    const auto& inbox = owner_.getMailInbox();
    for (size_t i = 0; i < inbox.size(); ++i) {
        if (inbox[i].messageId != mailId) continue;
        owner_.fireAddonEvent("CLOSE_INBOX_ITEM", {std::to_string(i + 1)});
        break;
    }
    owner_.refreshMailList();
}

void SocialHandler::leaveGroup() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GroupDisbandPacket::build();
    owner_.getSocket()->send(packet);
    // LeaveParty 0x0052d990 -> 0x006d4540 is CMSG_GROUP_DISBAND alone. The
    // client empties the group only when the realm answers - SMSG_GROUP_DESTROYED
    // for a disband (with ERR_GROUP_DISBANDED, which an early clear here
    // swallowed), an empty roster otherwise - and the events come out of that.
}

void SocialHandler::forgetLfgDungeonOnWorldport(uint32_t mapId) {
    if (partyData.lfgDungeonEntry == 0) return;
    std::optional<uint32_t> dungeonMapId;
    const uint32_t row = partyData.lfgDungeonEntry & 0xFFFFFFu;
    for (const LfgDungeon& d : owner_.getLfgDungeons()) {
        if (d.id == row) {
            dungeonMapId = d.mapId;
            break;
        }
    }
    if (!worldportForgetsLfgDungeon(partyData, owner_.getPlayerGuid(), dungeonMapId, mapId)) return;
    partyData.lfgDungeonEntry = 0;
    owner_.fireAddonEvent("LFG_UPDATE", {});
}

void SocialHandler::convertToRaid() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // ConvertToRaid (0x00574a00) does nothing at all unless the player
    // leads a party, and says nothing about it. These were English refusals.
    if (!isInGroup()) return;
    if (partyData.leaderGuid != owner_.getPlayerGuid()) return;
    if (groupIsRaid(partyData.groupType)) return;
    if (owner_.getPlayerLevel() < 10) return;   // 9 < UNIT_FIELD_LEVEL
    auto packet = GroupRaidConvertPacket::build();
    owner_.getSocket()->send(packet);
    LOG_INFO("Sent CMSG_GROUP_RAID_CONVERT");
}

void SocialHandler::sendSetLootMethod(uint32_t method, uint32_t threshold, uint64_t masterLooterGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = SetLootMethodPacket::build(method, threshold, masterLooterGuid);
    owner_.getSocket()->send(packet);
    LOG_INFO("sendSetLootMethod: method=", method, " threshold=", threshold);
}

// The server checks that this player leads the group and that the target is in
// it, so there is nothing to validate here beyond having a guid to send.
void SocialHandler::setGuildBankTabText(uint8_t tab, const std::string& text) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildBankSetTabTextPacket::build(tab, text);
    owner_.getSocket()->send(packet);
}

void SocialHandler::channelModeration(Opcode op, const std::string& channelName,
                                     const std::string& targetName,
                                     bool allowEmptyTarget) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // An empty second string is meaningless for the moderation commands - there
    // is no player called nothing - but it is how a channel password is
    // cleared, so that one caller says it means it.
    if (channelName.empty() || (targetName.empty() && !allowEmptyTarget)) return;
    auto packet = ChannelModerationPacket::build(op, channelName, targetName);
    owner_.getSocket()->send(packet);
}

void SocialHandler::promoteToLeader(uint64_t guid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (guid == 0) return;
    auto packet = GroupSetLeaderPacket::build(guid);
    owner_.getSocket()->send(packet);
}

// Whose kick this is, by name. The reference resolves the argument before it
// sends anything (0x0060abf0): a unit token comes from the unit tables and a
// bare name from the group's own roster, compared case-blind - the walks there
// compare with 0x0076e780, which is the case-blind compare the mute walks use
// too. A name that walk answers nothing for is never sent at all.
static uint64_t groupMemberGuid(const std::vector<GroupMember>& members,
                                const std::string& playerName) {
    for (const auto& m : members) {
        if (m.name.size() != playerName.size()) continue;
        if (std::equal(m.name.begin(), m.name.end(), playerName.begin(), [](char x, char y) {
                return std::tolower(static_cast<unsigned char>(x)) ==
                       std::tolower(static_cast<unsigned char>(y));
            }))
            return m.guid;
    }
    return 0;
}

void SocialHandler::uninvitePlayer(const std::string& playerName, const std::string& reason) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // UninviteUnit (0x0051a7a0) sends and says nothing; the group's own
    // update announces who left. These were English lines.
    if (playerName.empty()) return;
    // The reference's send is guid + reason (0x006d43c0, CMSG_GROUP_UNINVITE_GUID
    // at 0x76) - the reason is the second argument of the binding, which the
    // boot-vote popup fills in and nothing else on this side has ever passed.
    // So the guid is looked up here first, exactly as that binding looks up the
    // name (0x0060abf0: the roster, else a player in sight - the player too),
    // and the reason goes with it, cut as 0x007e1830 cuts it (0x40 characters,
    // 0x100 bytes, one line). A name nothing resolves sends nothing, as in 12340
    // (T499 b): the name-addressed CMSG_GROUP_UNINVITE is never sent.
    uint64_t guid = groupMemberGuid(partyData.members, playerName);
    if (guid == 0) {
        for (const auto& [g, entity] : owner_.getEntityManager().getEntities()) {
            if (!entity || entity->getType() != ObjectType::PLAYER) continue;
            const std::string name = owner_.lookupName(g);
            if (name.size() == playerName.size() &&
                std::equal(name.begin(), name.end(), playerName.begin(), [](char x, char y) {
                    return std::tolower(static_cast<unsigned char>(x)) ==
                           std::tolower(static_cast<unsigned char>(y));
                })) {
                guid = g;
                break;
            }
        }
    }
    uninviteGuid(guid, reason);
}

void SocialHandler::uninviteGuid(uint64_t guid, const std::string& reason) {
    if (guid == 0 || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GroupUninviteGuidPacket::build(guid, clientTextCopy(reason, 0x40, 0x100, true));
    owner_.getSocket()->send(packet);
}

// CMSG_LOOT_METHOD carries all three settings together, so changing one means
// resending the other two as they stand. The master looter is only meaningful
// for method 2 and is sent as an empty guid otherwise.
// Removes the lowest rank, which is what the server does with this - it takes
// no index, so there is nothing to get wrong about which one goes.
void SocialHandler::delGuildRank() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = GuildDelRankPacket::build();
    owner_.getSocket()->send(packet);
}

void SocialHandler::setLootMethod(uint8_t method, uint64_t masterGuid, uint8_t threshold) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_LOOT_METHOD));
    packet.writeUInt32(method);
    packet.writeUInt64(method == 2 ? masterGuid : 0);
    packet.writeUInt32(threshold);
    owner_.getSocket()->send(packet);
}

// MSG_PARTY_ASSIGNMENT: which assignment (0 main tank, 1 main assist), whether
// it is being given or taken away, and who.
void SocialHandler::setPartyAssignment(uint8_t assignment, uint64_t guid, bool apply) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (guid == 0) return;
    network::Packet packet(wireOpcode(Opcode::MSG_PARTY_ASSIGNMENT));
    packet.writeUInt8(assignment);
    packet.writeUInt8(apply ? 1 : 0);
    packet.writeUInt64(guid);
    owner_.getSocket()->send(packet);
}

// Move a raid member into a different group of eight. The server takes the
// player's name and the destination group as a zero-based index, while the raid
// UI counts its groups from one.
void SocialHandler::setRaidSubgroup(const std::string& playerName, uint8_t group) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (playerName.empty() || group < 1 || group > 8) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_GROUP_CHANGE_SUB_GROUP));
    packet.writeString(playerName);
    packet.writeUInt8(static_cast<uint8_t>(group - 1));
    owner_.getSocket()->send(packet);
}

// Exchange two raid members' places. Used when the destination group is already
// full, which is why it is a separate packet rather than two moves.
void SocialHandler::swapRaidSubgroup(const std::string& firstName, const std::string& secondName) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (firstName.empty() || secondName.empty()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_GROUP_SWAP_SUB_GROUP));
    packet.writeString(firstName);
    packet.writeString(secondName);
    owner_.getSocket()->send(packet);
}

void SocialHandler::leaveParty() {
    // The same packet as LeaveParty (0x0052d990); the realm's answer empties
    // the group.
    leaveGroup();
}

void SocialHandler::setMainTank(uint64_t targetGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // The assignments go out without a word (SetPartyAssignment,
    // 0x0052e1b0, speaks only to refuse). These printed "Main tank set." and
    // the like, and an English refusal for want of a target.
    if (targetGuid == 0) return;
    // CMSG_PARTY_ASSIGNMENT (0x006d7200), as SetPartyAssignment sends it.
    // These sent MSG_RAID_TARGET_UPDATE with icon 0/1 - a star or a circle
    // on the target instead of the role.
    setPartyAssignment(0, targetGuid, true);
}

void SocialHandler::setMainAssist(uint64_t targetGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (targetGuid == 0) return;
    setPartyAssignment(1, targetGuid, true);
}

void SocialHandler::clearMainTank() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    setPartyAssignment(0, 0, false);
}

void SocialHandler::clearMainAssist() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    setPartyAssignment(1, 0, false);
}

void SocialHandler::setRaidMarkLocally(uint64_t guid, uint8_t icon) {
    // Mirrors what the server does for a group: an icon is unique, and a unit
    // carries at most one mark, so placing one clears any previous holder.
    if (icon == 0xFF) {
        for (uint32_t i = 0; i < kRaidMarkCount; ++i) {
            if (raidTargetGuids_[i] == guid) raidTargetGuids_[i] = 0;
        }
    } else if (icon < kRaidMarkCount) {
        for (uint32_t i = 0; i < kRaidMarkCount; ++i) {
            if (raidTargetGuids_[i] == guid) raidTargetGuids_[i] = 0;
        }
        raidTargetGuids_[icon] = guid;
    } else {
        return;
    }
    owner_.fireAddonEvent("RAID_TARGET_UPDATE", {});
}

void SocialHandler::setRaidMark(uint64_t guid, uint8_t icon) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // Out of a group the client keeps the marks itself (SetRaidTarget,
    // 0x00574ab0: no raid and no party, so the slot is written here and
    // RAID_TARGET_UPDATE fired, with nothing sent). Joining a group later is
    // safe: the server's full list replaces these marks wholesale.
    // The icon the unit already wears is taken off rather than put on again
    // (0x005728c0 == the new slot: only 0x00572ed0(old, 0), T500).
    if (!isInGroup()) {
        if (icon < kRaidMarkCount && raidTargetGuids_[icon] == guid) icon = 0xFF;
        setRaidMarkLocally(guid, icon);
        return;
    }
    if (icon == 0xFF) {
        for (int i = 0; i < 8; ++i) {
            if (raidTargetGuids_[i] == guid) {
                auto packet = RaidTargetUpdatePacket::build(static_cast<uint8_t>(i), 0);
                owner_.getSocket()->send(packet);
                break;
            }
        }
    } else if (icon < 8) {
        auto packet = RaidTargetUpdatePacket::build(icon, guid);
        owner_.getSocket()->send(packet);
    }
}

void SocialHandler::setSavedInstanceExtend(uint32_t mapId, uint32_t difficulty, bool extend) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // uint32 mapId, uint32 difficulty, uint8 toggle - HandleSetSavedInstanceExtend.
    // The server ignores it unless the bind is permanent and the flag actually
    // changes, so there is nothing to check here that it does not check better.
    // 0x0050dc10: the lock is marked at once, and the chat says so with the
    // instance's name, before the request goes.
    for (auto& lo : instanceLockouts_) {
        if (lo.mapId == mapId && lo.difficulty == difficulty) lo.extended = extend;
    }
    owner_.addSystemChatMessage(extend
        ? interfaceFormat("RAID_INSTANCE_LOCK_EXTENDED", "Lock for %s has been extended.", {owner_.getMapName(mapId)})
        : interfaceFormat("RAID_INSTANCE_LOCK_NOT_EXTENDED", "Lock for %s will no longer be extended.", {owner_.getMapName(mapId)}));
    network::Packet packet(wireOpcode(Opcode::CMSG_SET_SAVED_INSTANCE_EXTEND));
    packet.writeUInt32(mapId);
    packet.writeUInt32(difficulty);
    packet.writeUInt8(extend ? 1 : 0);
    owner_.getSocket()->send(packet);
}

void SocialHandler::requestPartyMemberStats(uint64_t guid) {
    if (guid == 0 || owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_REQUEST_PARTY_MEMBER_STATS));
    packet.writeUInt64(guid);
    owner_.getSocket()->send(packet);
}

void SocialHandler::playerLeftSight(uint64_t guid) {
    if (guid == owner_.getPlayerGuid()) return;
    // 0x006e6020: the charter shown is closed as ClosePetition closes it
    // (0x005ceef0) when the player going is its owner (0x00c22b28).
    if (petitionInfo_.petitionGuid != 0 && guid == petitionInfo_.ownerGuid) closePetition();
    for (const auto& m : partyData.members) {
        if (m.guid == guid) {
            requestPartyMemberStats(guid);
            return;
        }
    }
}

void SocialHandler::requestRaidInfo() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    auto packet = RequestRaidInfoPacket::build();
    owner_.getSocket()->send(packet);
    // Not said in chat. The interface asks for this at every login - it is what
    // fills the Raid Info panel - so the line was three words of noise in the
    // first frame of every session, describing a request nobody made. The
    // player-facing answer belongs to whoever asked: /raidinfo prints what came
    // back, and the panel draws it.
    LOG_INFO("CMSG_REQUEST_RAID_INFO: asked for saved instance lockouts");
}

// ============================================================
// Group Handlers
// ============================================================

void SocialHandler::handleGroupInvite(network::Packet& packet) {
    GroupInviteResponseData data;
    const bool hasCanAccept = !isPreWotlk();
    if (!GroupInviteResponseParser::parse(packet, data, hasCanAccept)) return;

    // The leading byte is not decoration: AzerothCore sends this same opcode
    // with a zero in it to say "you were invited and it could not be offered,
    // because you are already in a group" - its own comment beside the write,
    // and the interface carries Blizzard's sentence for exactly that case
    // (ERR_INVITED_ALREADY_IN_GROUP_SS).
    //
    // It was read off the wire and then ignored, so that refusal raised the
    // accept/decline popup, played the invitation sound and left an invite
    // pending that the server would never honour. Answering it is a refusal,
    // not an offer.
    //
    // Both are said as 0x006df1a0 says them, as system lines with the inviter
    // linked: ERR_INVITED_ALREADY_IN_GROUP_SS for that refusal, and
    // ERR_INVITED_TO_GROUP_SS beside PARTY_INVITE_REQUEST for an invitation.
    // These were English, the invitation once in chat and again on screen.
    if (!data.canAccept) {
        gameError(owner_, ErrTo::Chat, "ERR_INVITED_ALREADY_IN_GROUP_SS",
                  "|Hplayer:%s|h[%s]|h has invited you to join a group, but you cannot accept because you are already in a group.",
                  {data.inviterName, data.inviterName});
        return;
    }

    pendingGroupInvite = true;
    pendingInviterName = data.inviterName;
    // The event first, then the line (0x006df1a0: 0x00512540, then
    // 0x005216f0(0x41)).
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("PARTY_INVITE_REQUEST", {data.inviterName});
    gameError(owner_, ErrTo::Chat, "ERR_INVITED_TO_GROUP_SS",
              "|Hplayer:%s|h[%s]|h has invited you to join a group.",
              {data.inviterName, data.inviterName});
}

void SocialHandler::handleGroupDecline(network::Packet& packet) {
    GroupDeclineData data;
    if (!GroupDeclineResponseParser::parse(packet, data)) return;
    // ERR_DECLINE_GROUP_S, a system line (0x006cbd40).
    gameError(owner_, ErrTo::Chat, "ERR_DECLINE_GROUP_S", "%s declines your group invitation.",
              {data.playerName});
}

/// The events that go out when the group stops existing.
///
/// The client's own emptier `0x0052d6e0` fires them, and every path that drops
/// the group reaches them through it: PARTY_MEMBERS_CHANGED (181) and then
/// PLAYER_ROLES_ASSIGNED (519), at `00520000.c:10379-10380`. Only when it is
/// called with a non-zero argument - the roster handler empties the party on the
/// way in with `0x0052d6e0(0)` and fires nothing for that (`006d0000.c:6902`),
/// which is why a roster redrawing the group is not a group end.
///
/// RAID_ROSTER_UPDATE (435) is not one of the emptier's events - the client
/// raises it where the raid member list is rebuilt or cleared (`0x00572e40`,
/// `0x00572f90`, and one party-command result at `006c0000.c:10218`) - and it is
/// the only event that reloads the raid pullouts: `raidframe.lua:35` is
/// `RaidFrame_LoadUI(); RaidFrame_Update(); RaidPullout_RenewFrames();`, while
/// its PARTY_MEMBERS_CHANGED branch calls the plain update alone. A raid that
/// ends gets it from the realm's empty list that follows (0x00572f90 with the
/// roster still held), not from here.
///
/// None of these is GROUP_ROSTER_UPDATE, which is what this used to fire. That
/// name belongs to a later expansion and not to this client at all: its script
/// events are an id table (`0x00608880` writes one name per id up from
/// `0x00c24eb0`, 646 of them) and the name is not among them; the string appears
/// nowhere in `Wow.exe`, where RAID_ROSTER_UPDATE and PARTY_MEMBERS_CHANGED each
/// appear once as plaintext; and the FrameXML shipped here has no listener for
/// it. Every fire of it was into the void, and the refresh it was written to
/// cause was taken by nobody.
void SocialHandler::firePartyClearedEvents(bool wasRaid, DifficultiesInForce before) {
    // 0x0052d6e0(1) :10378: the difficulty lines (0x005248e0 with the ones in
    // force as it began) before its two events. The raid roster is not the
    // emptier's to drop, so only the dungeon line can come here.
    sayDifficultyChanges(before);
    if (!owner_.addonEventCallbackRef()) return;
    // Both queued (0x00615020 -> 0x006143f0), raised at the frame's end: a
    // leave list in the same frame says its 0x00572f90 RAID_TARGET_UPDATE and
    // PLAYER_ROLES_ASSIGNED at once, before these two (V827 (a)).
    // No RAID_ROSTER_UPDATE here: the emptier raises none; a raid's roster
    // stays held until the list after it clears it with RAID_ROSTER_UPDATE
    // (0x00572f90) - saying one here as well made two at a raid's leave.
    (void)wasRaid;
    owner_.addonEventCallbackRef()("PARTY_MEMBERS_CHANGED", {});
    owner_.queueAddonEvent("PLAYER_ROLES_ASSIGNED");
}

void SocialHandler::replayGroupEventsForInterface() {
    if (partyData.isEmpty() || partyData.leaderGuid == 0) return;
    owner_.fireAddonEvent("PARTY_LEADER_CHANGED", {});
    owner_.fireAddonEvent("PARTY_MEMBERS_CHANGED", {});
    owner_.fireAddonEvent("PLAYER_ROLES_ASSIGNED", {});
    if (groupIsRaid(partyData.groupType)) owner_.fireAddonEvent("RAID_ROSTER_UPDATE", {});
}

void SocialHandler::handleGroupList(network::Packet& packet) {
    const bool hasRoles = isActiveExpansion("wotlk");
    const bool hasBattleGroupFlag = isActiveExpansion("tbc");
    const uint8_t prevLootMethod = partyData.lootMethod;
    const uint64_t prevLooterGuid = partyData.looterGuid;
    const uint64_t prevLeaderGuid = partyData.leaderGuid;   // DAT_00bd1968 (:6870)
    const uint8_t prevLootThreshold = partyData.lootThreshold;
    const bool wasInGroup = !partyData.isEmpty();
    const bool wasRaid = wasInGroup && groupIsRaid(partyData.groupType);
    // The raid roster's count (DAT_00beb608) as it stood: only this handler's
    // 0x00572f90 clears it, so an uninvite or a disband before the list
    // leaves it held.
    const bool raidHeldBefore = raidRosterHeld_;
    const std::vector<GroupMember> prevMembers = partyData.members;
    const std::vector<uint64_t> prevSlots = partySlotsOf(partyData, owner_.getPlayerGuid());
    const bool partyCountWasNone = realGroup_.partyCount == 0;
    // 0x006d8870 :6865-6866: the dungeon and raid difficulties in force as
    // the list begins (0x005138d0, 0x00513900), for 0x005248e0 at its end.
    const DifficultiesInForce difficultiesBefore = difficultiesInForce();
    GroupListData incoming;
    const bool parsed = GroupListParser::parse(packet, incoming, hasRoles, hasBattleGroupFlag);
    // 0x006d8870 :6814-6845: a roster with a group guid and a send counter is
    // passed over whole - nothing changes, nothing is raised - when it is the
    // same group as the last one taken of its kind (a battleground's, type
    // bit 0, or any other), its counter is not above that one's and that one
    // came less than 60 s ago: a late or repeated copy. Else it is the one
    // remembered.
    if (parsed && incoming.groupGuid != 0 && incoming.updateCounter != 0) {
        GroupListSeen& seen = groupListSeen_[(incoming.groupType & 0x1) != 0 ? 1 : 0];
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        if (seen.guid == incoming.groupGuid && seen.at != 0 && incoming.updateCounter <= seen.counter &&
            now - seen.at < 60) {
            LOG_INFO("SMSG_GROUP_LIST counter ", incoming.updateCounter, " not above ", seen.counter,
                     " of the same group - passed over");
            return;
        }
        seen = GroupListSeen{incoming.groupGuid, incoming.updateCounter, now};
    }
    partyData = std::move(incoming);
    if (!parsed) return;
    // 0x00bd198a: taken before the emptier (0x0052d6e0(0) zeroes it) and set
    // again only from a list with members (0x006d8f8e).
    const uint8_t rolesBefore = ownRolesHeld_;
    ownRolesHeld_ = partyData.memberCount > 0 ? partyData.roles : 0;
    // The members named again keep their stats (T590): an out-of-sight
    // member read 0/0 health after every list until a stats packet came.
    // A new member's block starts empty with health and power 1 of 1
    // (0x0052d410 for a party slot, 0x00574f10 for a raid row), which
    // UnitHealth and its kin read until the stats come.
    for (auto& member : partyData.members) {
        bool listed = false;
        for (const auto& before : prevMembers) {
            if (before.guid != member.guid) continue;
            keepMemberStats(member, before);
            listed = true;
            break;
        }
        if (!listed) {
            member.curHealth = member.maxHealth = 1;
            member.curPower = member.maxPower = 1;
        }
    }
    // 0x006d8870 empties the party slots (0x0052d6e0(0)) and fills them again
    // from the player's subgroup (0x0052d410), each judging reactions again
    // (0x0071f8f0(1): UNIT_FACTION; for the player the quest givers asked
    // again) - before the leader and the counts are set.
    judgeEmptiedPartySlots(owner_, prevSlots);
    for (const uint64_t guid : partySlotsOf(partyData, owner_.getPlayerGuid()))
        judgeFilledPartySlot(owner_, guid, partyCountWasNone);
    // 0x006d8870 empties the party (0x0052d6e0(0), the finder dungeon with
    // it) and then sets the roster's dungeon (0x0052c0a0), which says
    // LFG_UPDATE when that changes it - for every roster of a finder group.
    //
    // The leader is stored the same way one line earlier (0x0052bc80 at
    // 006d0000.c:6992), and its setter is the only thing in the client that
    // fires PARTY_LEADER_CHANGED: it compares the guid it holds with the one
    // coming in and says 182 only on a difference (0x00520000.c:8873-8896). The
    // pre-clear zeroes that stored guid (`:10369-10370`), so the comparison
    // always differs and every roster of a group re-fires it - the same trap the
    // finder dungeon and the restriction flag above fall into. A roster with no
    // leader guid is no group, and firing it there would be the group ending,
    // which this event does not announce.
    if (partyData.leaderGuid != 0) owner_.fireAddonEvent("PARTY_LEADER_CHANGED", {});
    if (partyData.lfgDungeonEntry != 0) owner_.fireAddonEvent("LFG_UPDATE", {});
    // The real group, from a roster that is not a battleground's (0x006d8870
    // :6968-6990, `(type & 1) == 0`): a raid's count is its members and the
    // player, a party's the members of the player's own party; and the leader.
    if ((partyData.groupType & 0x1) == 0) {
        const bool raid = groupIsRaid(partyData.groupType);
        const uint32_t members = static_cast<uint32_t>(partyData.members.size());
        // The raid count is written before the party's - 0x00572530 at
        // 006d0000.c:6985, 0x0052bd60 at :6989 - and the conversion test below
        // reads the counts as they were *before* this roster.  That is not the
        // same as "the previous roster": the party emptier 0x0052d6e0 leaves
        // DAT_00bd1998 alone (its tail at 00520000.c:10367-10377 zeroes the
        // leader pair and the finder globals and nothing else), so a roster
        // arriving over an existing party still sees that party's count, and
        // only the party-store init zeroes it (FUN_0052d0e0, :10004).
        const uint32_t prevPartyCount = realGroup_.partyCount;
        const uint32_t prevRaidCount = realGroup_.raidCount;
        realGroup_.raidCount = raid ? (members == 0 ? 0u : members + 1u) : 0u;
        uint32_t party = members;
        if (raid) {
            party = 0;
            for (const auto& m : partyData.members) if (m.subGroup == partyData.subGroup) ++party;
        }
        if (party < 5) realGroup_.partyCount = party;
        realGroup_.leader = partyData.leaderGuid;
        // PARTY_CONVERTED_TO_RAID (621), and 0x006d8870 is the only thing in the
        // client that raises it.  The decision is taken one line before the raid
        // count is written and says "a party that had no raid" (`DAT_00bd1998 !=
        // 0 && DAT_00beb60c == 0` at :6974-6979 - the raid count has to be the
        // *zero* one, which is what makes this a conversion rather than a raid
        // that gained a member), and it is checked again against the count that
        // was just written (:6986), so a raid of none answers nothing.  No
        // arguments, before the party count is set, and well before the 181 the
        // tail raises.  Who listens: the calendar's raid-invite button, which
        // only learns there that the party-to-raid conversion landed and so can
        // send the invites the party's size had dropped
        // (blizzard_calendar.lua:4399, :4413).
        if (raid && prevPartyCount != 0 && prevRaidCount == 0 && realGroup_.raidCount != 0)
            owner_.fireAddonEvent("PARTY_CONVERTED_TO_RAID", {});
    }
    // The very next call of that same routine is 0x0052c0d0 with the type byte's
    // bit 2 (0x006d8870:6994), the group's *restriction* flag, and it fires
    // PARTY_LFG_RESTRICTED whenever the flag it holds and the bit differ
    // (0x00520000.c:9104-9114). The party was emptied on the way in, which zeroes
    // the flag and fires nothing (0x0052d6e0:10375), so the differ always does for
    // a restricted group: every roster of one re-fires this. What listens -
    // `raidframe.lua:18, :61`, whose roster refresh is the only FrameXML consumer.
    if (partyData.lfgRestricted) owner_.fireAddonEvent("PARTY_LFG_RESTRICTED", {});
    // 0x006d8870 :7057-7073: a group with members sets the party's dungeon
    // and raid difficulties and the player's (0xbd1978, 0xbd197c, 0xbd1980);
    // a list of none leaves them as they were.
    if (partyData.hasPlayerDifficulty && partyData.memberCount > 0) {
        dungeonDifficulty_.group = partyData.difficultyId;
        raidDifficulty_.group = partyData.raidDifficultyId;
        owner_.playerDifficultyRef() = partyData.playerDifficulty;
    }

    // The roster carries online state in isOnline; the per-member stat updates
    // carry it in the onlineStatus bitmask. Seed the bitmask from the roster so
    // both readers agree until the first SMSG_PARTY_MEMBER_STATS arrives -
    // partyData was just reset, so every onlineStatus is otherwise zero and
    // every member would read as offline. A kept block (T590) takes the
    // roster's word too: 0x0052d410 sets or clears bit 0 by it either way.
    for (auto& m : partyData.members) {
        if (m.isOnline) m.onlineStatus |= 0x0001;
        else m.onlineStatus = static_cast<decltype(m.onlineStatus)>(m.onlineStatus & ~0x0001u);
    }

    const bool nowInGroup = !partyData.isEmpty();
    // The raid marks already set are asked for (MSG_RAID_TARGET_UPDATE 0xff)
    // when the player has just come into a group: a party's list with members
    // and no group before (0x006d8870 :7077-7093), a raid's roster with no
    // raid before (0x00574f10, the raid count 0 on the way in). The marks set
    // before the player joined stayed unseen until one changed.
    if (nowInGroup && owner_.getSocket() &&
        (groupIsRaid(partyData.groupType) ? !wasRaid : !wasInGroup)) {
        network::Packet ask(wireOpcode(Opcode::MSG_RAID_TARGET_UPDATE));
        ask.writeUInt8(0xff);
        owner_.getSocket()->send(ask);
    }
    // A raid's list builds its roster (0x006d8870 -> 0x00574f10), which
    // triggers tutorial 0x2d.
    if (nowInGroup && groupIsRaid(partyData.groupType)) owner_.triggerTutorial(0x2d);
    // 0x006d8870 :7114-7131: the raid roster's count (DAT_00beb608) gone from
    // none to some or back - a raid made or left - asks every quest giver's
    // status again, with the player's object (a raid takes no normal quests).
    // The count is the list's own: SMSG_GROUP_DESTROYED before an empty list
    // left it as it was.
    const bool raidNow = nowInGroup && groupIsRaid(partyData.groupType);
    if (raidNow != raidRosterHeld_ && owner_.getEntityManager().getEntity(owner_.getPlayerGuid())) {
        if (auto* quests = owner_.getQuestHandler()) quests->queryAllQuestGiverStatuses();
    }
    raidRosterHeld_ = raidNow;
    // The roster's own row is the active player's guid (0x006d8870 ->
    // 0x00574f10), 0 while there is none - a list before the player's
    // create block; 0x00572e40 fills it at the world entry.
    raidPlayerRowEmpty_ = raidNow && !owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
    // A member new to the roster whose player is not here is asked about
    // (0x0052d410 for the party's, 0x00574f10 for the raid's): a member
    // already listed keeps the stats it had.
    for (const auto& m : partyData.members) {
        if (m.guid == 0 || m.guid == owner_.getPlayerGuid()) continue;
        const bool listed = std::any_of(prevMembers.begin(), prevMembers.end(),
                                        [&](const GroupMember& p) { return p.guid == m.guid; });
        if (!listed && !owner_.getEntityManager().getEntity(m.guid)) requestPartyMemberStats(m.guid);
    }
    // Who came and went, as 0x006d8870 says it for a party (a raid's has its
    // own lines, below): ERR_JOINED_GROUP_S for each
    // member not there before and ERR_LEFT_GROUP_S for each one gone, system
    // lines. A group just formed names its other member to the leader alone.
    // Leaving is said elsewhere (ERR_LEFT_GROUP_YOU, ERR_UNINVITE_YOU,
    // ERR_GROUP_DISBANDED). This printed "You joined a group with: ..." and
    // "You are no longer in a group." in English.
    if (nowInGroup && !groupIsRaid(partyData.groupType)) {
        const auto had = [](const std::vector<GroupMember>& list, uint64_t guid) {
            return std::any_of(list.begin(), list.end(),
                               [guid](const GroupMember& m) { return m.guid == guid; });
        };
        if (wasInGroup) {
            for (const auto& m : partyData.members)
                if (!m.name.empty() && !had(prevMembers, m.guid))
                    gameError(owner_, ErrTo::Chat, "ERR_JOINED_GROUP_S", "%s joins the party.", {m.name});
            for (const auto& m : prevMembers)
                if (!m.name.empty() && !had(partyData.members, m.guid))
                    gameError(owner_, ErrTo::Chat, "ERR_LEFT_GROUP_S", "%s leaves the party.", {m.name});
        } else if (partyData.leaderGuid == owner_.getPlayerGuid() && !partyData.members.empty() &&
                   !partyData.members.back().name.empty()) {
            gameError(owner_, ErrTo::Chat, "ERR_JOINED_GROUP_S", "%s joins the party.",
                      {partyData.members.back().name});
        }
    }
    // 0x006d8870 (006d0000.c:6997): igPlayerInviteAccept when someone came
    // into the player's party slots (its subgroup, the first four besides
    // the player) - anyone, for a player in no group before (no party slot
    // and no raid roster, local_28); else one not in the slots before, in a
    // group that is not a raid.
    {
        const std::vector<uint64_t> nowSlots = partySlotsOf(partyData, owner_.getPlayerGuid());
        const bool hadGroup = !prevSlots.empty() || raidHeldBefore;
        const bool raidList = groupIsRaid(partyData.groupType);
        const bool welcomed = std::any_of(nowSlots.begin(), nowSlots.end(), [&](uint64_t guid) {
            return !hadGroup ||
                   (!raidList && std::find(prevSlots.begin(), prevSlots.end(), guid) == prevSlots.end());
        });
        if (welcomed)
            if (auto* ac = owner_.services().audioCoordinator)
                if (auto* sfx = ac->getUiSoundManager()) sfx->playByName("igPlayerInviteAccept");
    }
    // A raid's are its own lines, said by the raid roster's rebuild
    // (0x00574f10 -> 0x00572d90, 0x00572490) once the raid already had a
    // roster: ERR_RAID_MEMBER_ADDED_S and ERR_RAID_MEMBER_REMOVED_S, system
    // lines. Leaving one is ERR_RAID_YOU_LEFT (0x006d8870 -> 0x00572f90).
    if (nowInGroup && groupIsRaid(partyData.groupType) && wasRaid) {
        const auto had = [](const std::vector<GroupMember>& list, uint64_t guid) {
            return std::any_of(list.begin(), list.end(),
                               [guid](const GroupMember& m) { return m.guid == guid; });
        };
        for (const auto& m : partyData.members)
            if (!m.name.empty() && !had(prevMembers, m.guid))
                gameError(owner_, ErrTo::Chat, "ERR_RAID_MEMBER_ADDED_S", "%s has joined the raid group.", {m.name});
        for (const auto& m : prevMembers)
            if (!m.name.empty() && !had(partyData.members, m.guid))
                gameError(owner_, ErrTo::Chat, "ERR_RAID_MEMBER_REMOVED_S", "%s has left the raid group.", {m.name});
    }
    // A raid roster arriving with none before - joining a raid, or the party
    // turned into one - is ERR_RAID_YOU_JOINED (0x00574f10 at 0x005751e7).
    if (nowInGroup && groupIsRaid(partyData.groupType) && !wasRaid)
        gameError(owner_, ErrTo::Chat, "ERR_RAID_YOU_JOINED", "You have joined a raid group.");
    if (nowInGroup != wasInGroup) LOG_INFO(nowInGroup ? "Joined group" : "Left group");
    // The loot rules, as 0x0052bd90 announces them - on joining a group, and
    // afterwards whenever one changes: ERR_SET_LOOT_* for the method,
    // ERR_NEW_LOOT_MASTER_S for a new master looter and
    // ERR_SET_LOOT_THRESHOLD_S for the threshold, system lines. This printed
    // "Loot method changed to X." in English, and only for the method.
    if (nowInGroup) {
        const bool fresh = !wasInGroup;
        const bool methodChanged = fresh || partyData.lootMethod != prevLootMethod;
        if (methodChanged) {
            switch (partyData.lootMethod) {
                case 0: gameError(owner_, ErrTo::Chat, "ERR_SET_LOOT_FREEFORALL", "Looting changed to free for all."); break;
                case 1: gameError(owner_, ErrTo::Chat, "ERR_SET_LOOT_ROUNDROBIN", "Looting changed to round robin."); break;
                case 2: gameError(owner_, ErrTo::Chat, "ERR_SET_LOOT_MASTER", "Looting changed to master looter."); break;
                case 3: gameError(owner_, ErrTo::Chat, "ERR_SET_LOOT_GROUP", "Looting changed to group loot."); break;
                case 4: gameError(owner_, ErrTo::Chat, "ERR_SET_LOOT_NBG", "Looting changed to need before greed."); break;
                default: break;
            }
        }
        if ((methodChanged || partyData.looterGuid != prevLooterGuid) &&
            partyData.lootMethod == 2 && partyData.looterGuid != 0) {
            // A looter the name cache does not hold yet is asked for, and the
            // line waits for the answer that found the name (0x0052bbc0).
            const std::string looter = owner_.lookupName(partyData.looterGuid);
            if (!looter.empty()) {
                gameError(owner_, ErrTo::Chat, "ERR_NEW_LOOT_MASTER_S", "%s is now the loot master.", {looter});
            } else {
                owner_.askNameThen(partyData.looterGuid, "loot master", [this](bool found, const std::string& name) {
                    if (found && !name.empty())
                        gameError(owner_, ErrTo::Chat, "ERR_NEW_LOOT_MASTER_S", "%s is now the loot master.", {name});
                });
            }
        }
        if (fresh || partyData.lootThreshold != prevLootThreshold) {
            const std::string qualityKey = "ITEM_QUALITY" + std::to_string(partyData.lootThreshold) + "_DESC";
            gameError(owner_, ErrTo::Chat, "ERR_SET_LOOT_THRESHOLD_S", "Loot threshold set to %s.",
                      {interfaceString(qualityKey.c_str(), qualityKey.c_str())});
        }
    }
    // The party frames read the method to decide whether to offer the
    // master-looter menu, and they reread it on this.
    if (wasInGroup && nowInGroup && partyData.lootMethod != prevLootMethod &&
        owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("PARTY_LOOT_METHOD_CHANGED", {});
    // 0x006d0000.c:6996, the tail of the roster handler, is PARTY_MEMBERS-
    // _CHANGED (181); 182, 501 and 518 went out of that handler a few lines
    // earlier (:6992-:6994) - above here, with the state they read - and 519
    // comes from the roles landing on the player object (:7142), which in the
    // client is a field change and so can precede 181. Here it follows it, which
    // is the one position that differs.
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("PARTY_MEMBERS_CHANGED", {});
    // 0x006d8870 :7076-7079 -> 0x00572f90: a list without the raid flag while
    // a raid roster is held, or one that leaves no party member (the empty
    // list the realm sends on leaving), drops the raid's info: a raid roster
    // held says ERR_RAID_YOU_LEFT (0x1b6), is cleared and raises
    // RAID_ROSTER_UPDATE; then the raid marks are cleared whatever was held
    // (also the ones set out of a group) with RAID_TARGET_UPDATE and
    // PLAYER_ROLES_ASSIGNED. The marks stayed on until the next list asked.
    bool rolesSaid = false;
    if (!groupIsRaid(partyData.groupType) &&
        (raidHeldBefore || partySlotsOf(partyData, owner_.getPlayerGuid()).empty())) {
        if (raidHeldBefore) {
            gameError(owner_, ErrTo::Chat, "ERR_RAID_YOU_LEFT", "You have left the raid group.");
            if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("RAID_ROSTER_UPDATE", {});
        }
        raidTargetGuids_.fill(0);
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("RAID_TARGET_UPDATE", {});
            owner_.addonEventCallbackRef()("PLAYER_ROLES_ASSIGNED", {});
        }
        rolesSaid = true;
    }
    (void)rolesSaid;
    // 0x006d8870 :7139-7143 (objdump 0x006d918a-0x006d91bc): a list that
    // makes a group of no group (no party slot and no raid roster before, a
    // party member placed now) or a raid of what was none (no raid roster
    // before, the raid flag now) calls 0x00559310 - the player's and the
    // party's queue bodies cleared (0x00558e60 on 0x00acd9a0 / 0x00acdac0),
    // CMSG_LFG_GET_STATUS (0x00555920) and LFG_UPDATE true.
    const bool groupMade = prevSlots.empty() && !raidHeldBefore &&
                           !partySlotsOf(partyData, owner_.getPlayerGuid()).empty();
    if (groupMade || (!raidHeldBefore && groupIsRaid(partyData.groupType))) {
        lfgPlayerUpdate_ = LfgUpdateBody{};
        lfgPartyUpdate_ = LfgUpdateBody{};
        if (owner_.getSocket() && wireOpcode(Opcode::CMSG_LFG_GET_STATUS) != 0xFFFF) {
            network::Packet status(wireOpcode(Opcode::CMSG_LFG_GET_STATUS));
            owner_.getSocket()->send(status);
        }
        owner_.fireAddonEvent("LFG_UPDATE", {eventBool(true)});
    }
    // :7144: 0x005248e0 - the raid line when the raid difficulty in force
    // changed (a raid roster now held or dropped, or the raid's own setting),
    // then the dungeon line likewise (a party slot filled or emptied, or the
    // party's setting). Joining a group whose leader set another difficulty
    // than the player's own says it here.
    sayDifficultyChanges(difficultiesBefore);
    if (owner_.addonEventCallbackRef()) {
        // PLAYER_ROLES_ASSIGNED when the player's own roles byte differs from
        // the one held before this list (0x006d8870 :7145, 0x00bd198a), apart
        // from 0x00572f90's above.
        if (rolesBefore != ownRolesHeld_) owner_.addonEventCallbackRef()("PLAYER_ROLES_ASSIGNED", {});
        if (groupIsRaid(partyData.groupType))
            owner_.addonEventCallbackRef()("RAID_ROSTER_UPDATE", {});
    }
    // After PLAYER_ROLES_ASSIGNED, before 0x00574880: the bars' usability
    // rewritten (0x005aa470) - a spell that wants
    // a party or a raid - with ACTIONBAR_UPDATE_USABLE where it moved.
    owner_.rewriteActionUsability();
    // The handler's last call, 0x00574880 (also the raid roster's,
    // 0x00574f10): with no raid roster held, no first party slot, or a leader
    // other than the one before this list, any ready check ends - its
    // deadline, its initiator and its timer cleared - with
    // READY_CHECK_FINISHED "1" (preempted: nobody is called away). So every
    // party's list says it, check or none.
    if (!raidRosterHeld_ || partySlotsOf(partyData, owner_.getPlayerGuid()).empty() ||
        partyData.leaderGuid != prevLeaderGuid) {
        pendingReadyCheck_ = false;
        readyCheckDeadline_.reset();
        readyCheckInitiatorGuid_ = 0;
        if (owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("READY_CHECK_FINISHED", {"1"});
    } else if (readyCheckRunning() && leadsOrAssists(partyData, owner_.getPlayerGuid())) {
        // Its other branch (a raid kept, same leader): when this list took
        // members away - the player's party slots shrank (the handler's own
        // call, :7149) or rows left the raid roster (0x00574f10's) - and the
        // player leads or assists (0x00572740), a check with no online member
        // still waiting ends at once: the deadline a moment into the past,
        // then 0x00573390's summary for the initiator, as the confirm handler
        // does for the last answer.
        bool removed = partySlotsOf(partyData, owner_.getPlayerGuid()).size() < prevSlots.size();
        for (const auto& before : prevMembers) {
            if (removed) break;
            removed = std::none_of(partyData.members.begin(), partyData.members.end(),
                                   [&before](const GroupMember& m) { return m.guid == before.guid; });
        }
        // The roster's rows include the player (still waiting when an
        // assistant has not answered).
        const auto self = readyCheckAnswers_.find(owner_.getPlayerGuid());
        bool anyWaiting = self != readyCheckAnswers_.end() && self->second.waiting;
        for (const auto& member : partyData.members) {
            auto it = readyCheckAnswers_.find(member.guid);
            if (member.isOnline && it != readyCheckAnswers_.end() && it->second.waiting) anyWaiting = true;
        }
        if (removed && !anyWaiting)
            readyCheckDeadline_ = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
    }
}

void SocialHandler::handleGroupUninvite(network::Packet& packet) {
    (void)packet;
    const bool wasRaid = groupIsRaid(partyData.groupType);
    const std::vector<uint64_t> slots = partySlotsOf(partyData, owner_.getPlayerGuid());
    const DifficultiesInForce difficultiesBefore = difficultiesInForce();
    partyData = GroupListData{};
    ownRolesHeld_ = 0;   // 0x0052d6e0
    // 0x006cbe10 empties the party first (0x0052d6e0(1), which is where the
    // events come from, after the slots and the player are judged again),
    // then shows ERR_UNINVITE_YOU, then drops the pending summon (0x0055b120)
    // and fires CANCEL_SUMMON (455). The order is the handler's own; the
    // events go out before the line, and 455 after it.
    judgeEmptiedPartySlots(owner_, slots);
    firePartyClearedEvents(wasRaid, difficultiesBefore);
    // ERR_UNINVITE_YOU, a system line (0x006cbe10). This said it in English,
    // on screen and in chat.
    gameError(owner_, ErrTo::Chat, "ERR_UNINVITE_YOU", "You have been removed from the group.");
    leaveLfgGroup();   // 0x0055b120 (0x006cbe1e)
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("CANCEL_SUMMON", {});
}

void SocialHandler::handlePartyCommandResult(network::Packet& packet) {
    PartyCommandResultData data;
    if (!PartyCommandResultParser::parse(packet, data)) return;
    // The value after the result, which the vote-kick cooldowns are counted
    // in (seconds).
    const int32_t value = packet.hasRemaining(4) ? static_cast<int32_t>(packet.readUInt32()) : 0;
    const std::vector<std::string> name = {data.name};
    // Each result as 0x006cbec0 words it, from the ERR_* strings and through
    // the channel the error table gives each - most of them system lines, a
    // few on screen. Success is said too, for an invitation sent
    // (ERR_INVITE_PLAYER_S) and for leaving (ERR_LEFT_GROUP_YOU). These were
    // English, each said on screen and in chat.
    switch (static_cast<uint32_t>(data.result)) {
        case 0:
            if (data.command == PartyCommand::INVITE && !data.name.empty())
                gameError(owner_, ErrTo::Chat, "ERR_INVITE_PLAYER_S", "You have invited %s to join your group.", name);
            else if (data.command == PartyCommand::LEAVE) {
                // 0x006cbec0 empties the party first (0x0052d6e0(1): the
                // slots and the player judged again, then its events), as
                // SMSG_GROUP_UNINVITE does, and only then says the line.
                const bool wasRaid = groupIsRaid(partyData.groupType);
                const std::vector<uint64_t> slots = partySlotsOf(partyData, owner_.getPlayerGuid());
                const DifficultiesInForce difficultiesBefore = difficultiesInForce();
                partyData = GroupListData{};
                ownRolesHeld_ = 0;   // 0x0052d6e0
                judgeEmptiedPartySlots(owner_, slots);
                firePartyClearedEvents(wasRaid, difficultiesBefore);
                gameError(owner_, ErrTo::Chat, "ERR_LEFT_GROUP_YOU", "You leave the group.");
                leaveLfgGroup();   // 0x0055b120
                if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("CANCEL_SUMMON", {});
            }
            break;
        case 1:  gameError(owner_, ErrTo::Chat, "ERR_BAD_PLAYER_NAME_S", "Cannot find player '%s'.", name); break;
        case 2:  gameError(owner_, ErrTo::Chat, "ERR_TARGET_NOT_IN_GROUP_S", "%s is not in your party.", name); break;
        case 3:  gameError(owner_, ErrTo::Chat, "ERR_TARGET_NOT_IN_INSTANCE_S", "%s is not in your instance.", name); break;
        case 4:  gameError(owner_, ErrTo::Chat, "ERR_GROUP_FULL", "Your party is full."); break;
        case 5:  gameError(owner_, ErrTo::Chat, "ERR_ALREADY_IN_GROUP_S", "%s is already in a group.", name); break;
        case 6:  gameError(owner_, ErrTo::Chat, "ERR_NOT_IN_GROUP", "You aren't in a party."); break;
        case 7:  gameError(owner_, ErrTo::Chat, "ERR_NOT_LEADER", "You are not the party leader."); break;
        case 8:  gameError(owner_, ErrTo::Error, "ERR_PLAYER_WRONG_FACTION", "Target is unfriendly."); break;
        case 9:  gameError(owner_, ErrTo::Chat, "ERR_IGNORING_YOU_S", "%s is ignoring you.", name); break;
        case 12: gameError(owner_, ErrTo::Chat, "ERR_LFG_PENDING", "You cannot do that while in the Dungeon Finder queue."); break;
        case 13: gameError(owner_, ErrTo::Chat, "ERR_INVITE_RESTRICTED", "Trial accounts cannot invite characters into groups."); break;
        case 14:
            if (data.command == PartyCommand::SWAP) {
                // 006c0000.c:10217: the failed swap is said, then
                // RAID_ROSTER_UPDATE (0x1b3) - the raid frames put back the
                // member they had moved.
                gameError(owner_, ErrTo::Error, "ERR_GROUP_SWAP_FAILED", "Party member swap failed.");
                owner_.fireAddonEvent("RAID_ROSTER_UPDATE", {});
            } else
                gameError(owner_, ErrTo::Error, "ERR_INVITE_IN_COMBAT", "You can't invite players while in combat.");
            break;
        case 15: gameError(owner_, ErrTo::Error, "ERR_INVITE_UNKNOWN_REALM", "You cannot invite players from that realm."); break;
        case 16: gameError(owner_, ErrTo::Error, "ERR_INVITE_NO_PARTY_SERVER", "Unable to begin party server session."); break;
        case 17: gameError(owner_, ErrTo::Error, "ERR_INVITE_PARTY_BUSY", "The party server is busy."); break;
        case 18: gameError(owner_, ErrTo::Error, "ERR_PARTY_TARGET_AMBIGUOUS", "That name is ambiguous."); break;
        case 19: gameError(owner_, ErrTo::Chat, "ERR_PARTY_LFG_INVITE_RAID_LOCKED",
                           "%s is locked to a different instance of this dungeon.", name); break;
        case 20: gameError(owner_, ErrTo::Error, "ERR_PARTY_LFG_BOOT_LIMIT", "You cannot vote to kick anyone else from this group."); break;
        case 21: gameError(owner_, ErrTo::Error, "ERR_PARTY_LFG_BOOT_COOLDOWN_S",
                           "You must wait %s before starting another vote to kick.",
                           {spellDurationText(static_cast<uint64_t>(value < 0 ? 1 : value) * 1000)}); break;
        case 22: gameError(owner_, ErrTo::Error, "ERR_PARTY_LFG_BOOT_IN_PROGRESS", "A vote to kick is already in progress."); break;
        case 23: gameError(owner_, ErrTo::Error, "ERR_PARTY_LFG_BOOT_TOO_FEW_PLAYERS", "There are not enough players in the group to vote to kick."); break;
        case 24: gameError(owner_, ErrTo::Error, "ERR_PARTY_LFG_BOOT_NOT_ELIGIBLE_S",
                           "This player cannot be kicked for %s.",
                           {spellDurationText(static_cast<uint64_t>(value < 0 ? 1 : value) * 1000)}); break;
        case 25: gameError(owner_, ErrTo::Error, "ERR_RAID_DISALLOWED_BY_LEVEL", "You cannot form a raid group at this level."); break;
        case 26: gameError(owner_, ErrTo::Error, "ERR_PARTY_LFG_BOOT_IN_COMBAT", "You cannot vote to kick while in combat."); break;
        case 27:
            // No line: the vote-kick dialog asks for a reason on this.
            if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("VOTE_KICK_REASON_NEEDED", {data.name});
            break;
        case 28: gameError(owner_, ErrTo::Error, "ERR_PARTY_LFG_BOOT_DUNGEON_COMPLETE", "You cannot vote to kick once the dungeon is complete."); break;
        case 29: gameError(owner_, ErrTo::Error, "ERR_PARTY_LFG_BOOT_LOOT_ROLLS", "You cannot vote to kick while a loot roll is in progress."); break;
        case 30: gameError(owner_, ErrTo::Error, "ERR_PARTY_LFG_TELEPORT_IN_COMBAT", "You cannot teleport to the dungeon while in combat."); break;
        default: break;
    }
}

void SocialHandler::handlePartyMemberStats(network::Packet& packet, bool isFull) {
    auto remaining = [&]() { return packet.getRemainingSize(); };
    const bool isWotLK = isActiveExpansion("wotlk");

    if (isFull) { if (remaining() < 1) return; packet.readUInt8(); }

    const bool pmsTbc = isActiveExpansion("tbc");
    if (remaining() < (pmsTbc ? 8u : 1u)) return;
    uint64_t memberGuid = pmsTbc
        ? packet.readUInt64() : packet.readPackedGuid();
    if (remaining() < 4) return;
    uint32_t updateFlags = packet.readUInt32();

    game::GroupMember* member = nullptr;
    for (auto& m : partyData.members) {
        if (m.guid == memberGuid) { member = &m; break; }
    }
    if (!member) { packet.skipAll(); return; }

    // Track the online transition so it can be announced once the packet is
    // fully read. isOnline is what the Lua bindings read; onlineStatus is what
    // this client's own panels read. Both describe the same fact, so keep them
    // in step here - otherwise UnitIsConnected answers with the stale roster
    // snapshot for as long as the group lasts.
    const bool wasOnline = (member->onlineStatus & 0x0001) != 0;
    bool onlineChanged = false;
    // What the member held before this packet, so the announcements can be
    // gated on what actually moved. The client compares the member's stats block
    // before and after the read (0x006cba60) and works from that difference in
    // the same bit layout as these flags, not from the flags themselves - see
    // the events below.
    const uint16_t prevStatus = member->onlineStatus;
    const uint32_t prevHealth = member->curHealth;
    const uint32_t prevMaxHealth = member->maxHealth;
    const uint8_t prevPowerType = member->powerType;
    const uint16_t prevPower = member->curPower;
    const uint16_t prevMaxPower = member->maxPower;
    const uint16_t prevLevel = member->level;
    // The full packet (0x2f2) reads into a zeroed stats block (0x006cf9b0:
    // memset 0x310): whatever it does not carry is nought, not kept.
    if (isFull) {
        member->onlineStatus = 0;
        member->isOnline = 0;
        onlineChanged = wasOnline;
        member->curHealth = member->maxHealth = 0;
        member->powerType = 0;
        member->curPower = member->maxPower = 0;
        member->level = 0;
        member->zoneId = 0;
        member->posX = member->posY = 0;
        if ((updateFlags & 0x0200) == 0 && memberGuid != owner_.getPlayerGuid() &&
            memberGuid != owner_.getTargetGuid())
            owner_.unitAurasCacheRef().erase(memberGuid);
    }
    if (updateFlags & 0x0001) {
        if (remaining() >= 2) {
            member->onlineStatus = packet.readUInt16();
            const bool nowOnline = (member->onlineStatus & 0x0001) != 0;
            member->isOnline = nowOnline ? 1 : 0;
            onlineChanged = (nowOnline != wasOnline);
        }
    }
    if (updateFlags & 0x0002) {
        if (isWotLK) { if (remaining() >= 4) member->curHealth = packet.readUInt32(); }
        else { if (remaining() >= 2) member->curHealth = packet.readUInt16(); }
    }
    if (updateFlags & 0x0004) {
        if (isWotLK) { if (remaining() >= 4) member->maxHealth = packet.readUInt32(); }
        else { if (remaining() >= 2) member->maxHealth = packet.readUInt16(); }
    }
    if (updateFlags & 0x0008) { if (remaining() >= 1) member->powerType = packet.readUInt8(); }
    if (updateFlags & 0x0010) { if (remaining() >= 2) member->curPower = packet.readUInt16(); }
    if (updateFlags & 0x0020) { if (remaining() >= 2) member->maxPower = packet.readUInt16(); }
    if (updateFlags & 0x0040) { if (remaining() >= 2) member->level = packet.readUInt16(); }
    if (updateFlags & 0x0080) { if (remaining() >= 2) member->zoneId = packet.readUInt16(); }
    if (updateFlags & 0x0100) {
        if (remaining() >= 4) {
            member->posX = static_cast<int16_t>(packet.readUInt16());
            member->posY = static_cast<int16_t>(packet.readUInt16());
        }
    }
    if (updateFlags & 0x0200) {
        if (remaining() >= 8) {
            uint64_t auraMask = packet.readUInt64();
            // 0x006cf9b0: the mask names the slots this packet changes. The
            // full form starts from no auras; the other keeps every slot the
            // mask leaves out, and a spell id of 0 empties a slot. The list
            // is slot-indexed, as SMSG_AURA_UPDATE keeps the same cache.
            // Rebuilt from only the slots named, a party member lost every
            // aura but the one that changed.
            const bool cacheIt = memberGuid != 0 && memberGuid != owner_.getPlayerGuid() &&
                                 memberGuid != owner_.getTargetGuid();
            std::vector<AuraSlot> auras;
            if (!isFull && cacheIt) {
                auto it = owner_.unitAurasCacheRef().find(memberGuid);
                if (it != owner_.unitAurasCacheRef().end()) auras = it->second;
            }
            for (int i = 0; i < 64; ++i) {
                if (auraMask & (uint64_t(1) << i)) {
                    AuraSlot a;
                    if (isWotLK) {
                        if (remaining() < 5) break;
                        a.spellId = packet.readUInt32();
                        a.flags   = packet.readUInt8();
                    } else {
                        if (remaining() < 2) break;
                        a.spellId = packet.readUInt16();
                        uint8_t dt = owner_.getSpellDispelType(a.spellId);
                        if (dt > 0) a.flags = 0x80;
                    }
                    if (auras.size() <= static_cast<size_t>(i)) auras.resize(i + 1);
                    auras[i] = a;
                }
            }
            if (cacheIt) owner_.unitAurasCacheRef()[memberGuid] = std::move(auras);
        }
    }
    // The member's pet guid (0x006cf9b0, flag 0x400). The full packet starts
    // from an empty stats block, so one that does not carry it clears it;
    // partypetN and raidpetN read it while the member is out of range.
    const uint64_t prevPetGuid = member->petGuid;
    const uint32_t prevPetHealth = member->petCurHealth;
    const uint32_t prevPetMaxHealth = member->petMaxHealth;
    const uint8_t prevPetPowerType = member->petPowerType;
    const uint16_t prevPetPower = member->petCurPower;
    const uint16_t prevPetMaxPower = member->petMaxPower;
    const std::string prevPetName = member->petName;
    const uint16_t prevPetModelId = member->petModelId;
    if (isFull) {
        member->petGuid = 0;
        member->petName.clear();
        member->petModelId = 0;
        member->petCurHealth = member->petMaxHealth = 0;
        member->petPowerType = 0;
        member->petCurPower = member->petMaxPower = 0;
    }
    if (updateFlags & 0x0400) { if (remaining() >= 8) member->petGuid = packet.readUInt64(); }
    // The pet's own stats (0x006cf9b0 -> the pet record at +0x160), which
    // the getters answer for the pet out of sight; its model only to see it move.
    if (updateFlags & 0x0800) { if (remaining() > 0) member->petName = packet.readString(); }
    if (updateFlags & 0x1000) { if (remaining() >= 2) member->petModelId = packet.readUInt16(); }
    if (updateFlags & 0x2000) {
        if (isWotLK) { if (remaining() >= 4) member->petCurHealth = packet.readUInt32(); }
        else { if (remaining() >= 2) member->petCurHealth = packet.readUInt16(); }
    }
    if (updateFlags & 0x4000) {
        if (isWotLK) { if (remaining() >= 4) member->petMaxHealth = packet.readUInt32(); }
        else { if (remaining() >= 2) member->petMaxHealth = packet.readUInt16(); }
    }
    if (updateFlags & 0x8000) { if (remaining() >= 1) member->petPowerType = packet.readUInt8(); }
    if (updateFlags & 0x10000) { if (remaining() >= 2) member->petCurPower = packet.readUInt16(); }
    if (updateFlags & 0x20000) { if (remaining() >= 2) member->petMaxPower = packet.readUInt16(); }
    bool petAurasNamed = false;
    if (updateFlags & 0x40000) {
        if (remaining() >= 8) {
            uint64_t petAuraMask = packet.readUInt64();
            petAurasNamed = petAuraMask != 0;
            for (int i = 0; i < 64; ++i) {
                if (petAuraMask & (uint64_t(1) << i)) {
                    if (isWotLK) { if (remaining() < 5) break; packet.readUInt32(); packet.readUInt8(); }
                    else { if (remaining() < 2) break; packet.readUInt16(); }
                }
            }
        }
    }
    // The member's vehicle seat (+0x308 of the block), from an empty block on
    // the full packet like the rest.
    const uint32_t prevSeatId = member->vehicleSeatId;
    if (isFull) member->vehicleSeatId = 0;
    if (isWotLK && (updateFlags & 0x80000)) { if (remaining() >= 4) member->vehicleSeatId = packet.readUInt32(); }

    member->hasPartyStats = true;

    if (owner_.addonEventCallbackRef()) {
        // 0x006cf740 raises through 0x0060bf10: once for every token naming
        // the member (its party or raid slot, and target or focus if it is
        // that), and the pet's events for every token naming the pet.
        const std::vector<std::string> tokens = owner_.unitTokensForGuid(memberGuid);
        const auto fireAll = [&](const std::vector<std::string>& to, const char* name) {
            for (const auto& token : to) owner_.addonEventCallbackRef()(name, {token});
        };
        {
            // Which fields moved, in the client's bit layout (0x006cba60), and
            // the announcements 0x006cf740 raises for each - in its order, which
            // is not the flag order: the level goes out before the health. The
            // flags field (0x1) is what a member who went offline or into a
            // corpse moves, and the client answers it with both the health bar
            // and the member's power, then swallows the two bits it just paid
            // for so the health and power flags do not announce the same thing
            // again.
            uint32_t moved = 0;
            if (member->onlineStatus != prevStatus) moved |= 0x0001;
            if (member->curHealth != prevHealth) moved |= 0x0002;
            if (member->maxHealth != prevMaxHealth) moved |= 0x0004;
            if (member->powerType != prevPowerType) moved |= 0x0008;
            if (member->curPower != prevPower) moved |= 0x0010;
            if (member->maxPower != prevMaxPower) moved |= 0x0020;
            if (member->level != prevLevel) moved |= 0x0040;

            // The power events are named for the power itself, chosen by the
            // member's own power type byte - the one the 0x8 flag writes - and
            // runes (5) name nothing. "UNIT_POWER", which this site used to
            // fire for both, is not a name this client has; see the table in
            // power_prediction.hpp.
            const auto firePower = [&](uint32_t bit, const char* const* events) {
                if ((moved & bit) == 0) return;
                if (member->powerType >= 7) return;
                if (const char* const name = events[member->powerType]) fireAll(tokens, name);
            };
            if (moved & 0x0001) {
                fireAll(tokens, "UNIT_HEALTH");
                firePower(0x0001, power_prediction::kPowerEvents);
                moved &= ~0x0012u;  // 0x006cf740: & 0xffffffed, the health and power flags
            }
            if (moved & 0x0040) fireAll(tokens, "UNIT_LEVEL");
            if (moved & 0x0002) fireAll(tokens, "UNIT_HEALTH");
            if (moved & 0x0004) fireAll(tokens, "UNIT_MAXHEALTH");
            // Which bar to show at all. A member whose power type the packet
            // changes - a shapeshift, a hunter's pet-less form - is shown a
            // different bar, and UNIT_DISPLAYPOWER is the only name that says so.
            if (moved & 0x0008) fireAll(tokens, "UNIT_DISPLAYPOWER");
            firePower(0x0010, power_prediction::kPowerEvents);
            firePower(0x0020, power_prediction::kMaxPowerEvents);
            // A change in bits 1 or 4 of the flags byte - the only two the
            // client tests there (0x006cf740: `^old ^new & 0x12`), and the only
            // way this packet says a member's reaction moved.
            if (((prevStatus ^ member->onlineStatus) & 0x12) != 0) fireAll(tokens, "UNIT_FACTION");
            // Not gated on a change the way the client gates it: it compares all
            // sixty-four aura slots of its own snapshot, while this cache is
            // WoWee's and is dropped for the guids that are not cached. The
            // server's mask already names only the slots that changed. Queued
            // by unit (0x006143f0).
            if (updateFlags & 0x0200) fireAll(tokens, "UNIT_AURA");
            // A pet guid that moved: UNIT_PET for the member (0x0060bf10 with
            // event 0).
            if (member->petGuid != prevPetGuid) fireAll(tokens, "UNIT_PET");
            // The pet's (0x006cf740, while the block names one): its health,
            // maximum, shown power and the power of its own type, and its
            // auras (0x40000, queued) - for every token naming the pet.
            if (member->petGuid != 0) {
                const std::vector<std::string> petTokens = owner_.unitTokensForGuid(member->petGuid);
                const auto fire = [&](const char* name) { fireAll(petTokens, name); };
                // Its name (0x800 -> 0x00512b00: UNIT_NAME_UPDATE) and its
                // model (0x1000 -> 0x00512b50 -> 0x00618110(pet, 3): portrait
                // and model, queued by unit) first.
                if (member->petName != prevPetName) owner_.announceUnitName(member->petGuid);
                if (member->petModelId != prevPetModelId) {
                    fire("UNIT_PORTRAIT_UPDATE");
                    fire("UNIT_MODEL_CHANGED");
                }
                if (member->petCurHealth != prevPetHealth) fire("UNIT_HEALTH");
                if (member->petMaxHealth != prevPetMaxHealth) fire("UNIT_MAXHEALTH");
                if (member->petPowerType != prevPetPowerType) fire("UNIT_DISPLAYPOWER");
                if (member->petPowerType < 7) {
                    if (member->petCurPower != prevPetPower)
                        if (const char* n = power_prediction::kPowerEvents[member->petPowerType]) fire(n);
                    if (member->petMaxPower != prevPetMaxPower)
                        if (const char* n = power_prediction::kMaxPowerEvents[member->petPowerType]) fire(n);
                }
                if (petAurasNamed) fire("UNIT_AURA");
            }
            // A seat that moved, last (0x006cf740 0x80000 -> 0x00749fb0):
            // entering and entered from a VehicleSeat row, else exiting and
            // exited.
            if (member->vehicleSeatId != prevSeatId) owner_.partySeatMoved(memberGuid, member->vehicleSeatId);
        }
        // Fired without arguments, as the retail client does - the interface
        // re-reads the whole roster rather than acting on one member. Not
        // gated on unitId: the player's own stats resolve to no unit token,
        // and a member dropping is worth announcing either way.
        if (onlineChanged) {
            owner_.addonEventCallbackRef()(
                member->isOnline ? "PARTY_MEMBER_ENABLE" : "PARTY_MEMBER_DISABLE", {});
        }
    }
}

// ============================================================
// Guild Handlers
// ============================================================

void SocialHandler::handleGuildInfo(network::Packet& packet) {
    GuildInfoData data;
    const size_t start = packet.getReadPos();
    if (!GuildInfoParser::parse(packet, data)) return;
    // The founding date, which the parser steps over: the packed time after
    // the name (minutes in bits 0-5, hours 6-10, weekday 11-13, day-1 14-19,
    // month-1 20-23, year-2000 24-28), read again from where it sits.
    uint32_t created = 0;
    {
        const size_t end = packet.getReadPos();
        packet.setReadPos(start + data.guildName.size() + 1);
        if (packet.hasRemaining(4)) created = packet.readUInt32();
        packet.setReadPos(end);
    }
    if (!data.guildName.empty()) {
        if (const Character* ch = owner_.getActiveCharacter(); ch && ch->hasGuild()) {
            rememberGuildName(ch->guildId, data.guildName);
            if (guildName_.empty()) guildName_ = data.guildName;
        }
    }
    // The answer to /guildinfo, and only that - nothing here asks for it
    // unprompted - said as 0x006cc440 says it: GUILD_NAME_TEMPLATE and then
    // GUILD_INFO_TEMPLATE with the founding date and the counts, two system
    // lines, every time it is asked. This printed one English line, and
    // only when a figure had changed since the last time.
    guildInfoData_ = data;
    owner_.addSystemChatMessage(interfaceFormat("GUILD_NAME_TEMPLATE", "Guild: %s", {data.guildName}));
    owner_.addSystemChatMessage(interfaceFormat("GUILD_INFO_TEMPLATE",
        "Guild created %1$d/%2$d/%3$d, %4$d players, %5$d accounts",
        {std::to_string(((created >> 20) & 0x0F) + 1), std::to_string(((created >> 14) & 0x3F) + 1),
         std::to_string(((created >> 24) & 0x1F) + 2000),
         std::to_string(data.numMembers), std::to_string(data.numAccounts)}));
}

void SocialHandler::handleGuildRoster(network::Packet& packet) {
    GuildRosterData data;
    if (!owner_.getPacketParsers()->parseGuildRoster(packet, data)) return;
    guildRoster_ = std::move(data);
    hasGuildRoster_ = true;
    // Each member into the name completion (0x005cc5d0 -> 0x0057b7c0): bit 2,
    // with 0x20 online or 0x20 cleared (0x0057b000) offline. Names no longer
    // listed are not dropped here.
    for (const auto& m : guildRoster_.members) {
        if (m.name.empty()) continue;
        auto& c = guildCompletion_[m.name];
        c.guid = m.guid;
        c.online = m.online;
    }
    // Its ranks' rows of the rank table, and the rest of the ten zeroed
    // (0x005cc5d0).
    for (size_t i = 0; i < guildRankTable_.size(); ++i)
        guildRankTable_[i] = i < guildRoster_.ranks.size() ? guildRoster_.ranks[i] : GuildRankInfo{};

    // A roster is only sent to a member, so this is the server saying so.
    //
    // Joining mid-session left every record of membership untouched: the
    // character list's guild id was taken at login and the guild name is only
    // written for a character that already had one. So the social window's
    // guild tab stayed empty for a player who had just accepted an invite, and
    // stayed empty until the next login.
    inGuild_ = true;
    // T609: the client reads its guild's name, ranks and emblem from the
    // guild's cache entry by the player's guild id (0x0067d930) - so a query
    // answered before the world entry (the character list's, or the last
    // login's) serves this one too. WoWee took the answer only while it was
    // already known as the own guild's, and a relog's world entry emptied it:
    // every rank name '' until the next query, which nothing sent.
    if (const uint32_t id = ownGuildId(); id != 0 && guildRankNames_.empty()) {
        if (const auto a = guildAnswers_.find(id); a != guildAnswers_.end()) takeOwnGuildAnswer(a->second);
    }
    if (guildName_.empty() && !joinedGuildName_.empty()) {
        guildName_ = joinedGuildName_;
    }
    if (guildName_.empty()) {
        // The name comes from the guild's own query, which needs the id - and
        // the id is on the player now that the server has moved them.
        // Asked only where no answer is cached or on its way (T492).
        if (const uint32_t id = ownGuildId()) (void)lookupGuildName(id);
    }
    // No PLAYER_GUILD_UPDATE here: 12340 raises it from the player's guild
    // fields (0x006e1bb0, 0x006d1ae0), its creation and the guild's query
    // answer (0x006df7a0), never from a roster.
    // With no argument (0x0081b530(400, 0)): the roster in hand is the fresh
    // one, so nothing should ask again. The argument elsewhere is "you may
    // request a roster", and every reader answers it with
    // `if arg1 then GuildRoster() end` - friendsframe, the guild bank and the
    // calendar all do exactly that. Sending 1 here would have each of them
    // request a roster, whose reply would fire this again, forever.
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("GUILD_ROSTER_UPDATE", {});
}

// CMSG_GUILD_RANK rewrites the rank whole: id, rights, name, gold per day, then
// six pairs of bank tab rights and slots. Everything it carries has to be sent,
// which is why the caller stages from the rank's current values rather than
// from nothing - a field left at zero here is not "unchanged", it is revoked.
void SocialHandler::saveGuildRank(uint32_t rankId, uint32_t rights, const std::string& rankName,
                                  uint32_t goldLimit, const uint32_t* tabRights,
                                  const uint32_t* tabSlots) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_GUILD_RANK));
    packet.writeUInt32(rankId);
    packet.writeUInt32(rights);
    packet.writeString(rankName);
    packet.writeUInt32(goldLimit);
    for (int t = 0; t < 6; ++t) {
        packet.writeUInt32(tabRights ? tabRights[t] : 0);
        packet.writeUInt32(tabSlots ? tabSlots[t] : 0);
    }
    owner_.getSocket()->send(packet);
}

uint32_t SocialHandler::getPlayerGuildRankField() const {
    const auto self = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
    const uint16_t unitEnd = fieldIndex(UF::UNIT_END);
    if (!self || unitEnd == 0xFFFF) return 0xFFFFFFFFu;
    return self->getField(static_cast<uint16_t>(unitEnd + 4));
}

// The client's rank readers take PLAYER_GUILDRANK off the player, in a guild
// by PLAYER_GUILDID (0x005cbca0, 0x005cbcf0 and the Can* beside them); this
// looked for the player's row in the roster, so nothing was known until a
// roster came, and nothing at all when it left the player out.
uint32_t SocialHandler::getPlayerGuildRankIndex() const {
    if (getEntityGuildId(owner_.getPlayerGuid()) == 0) return 0xFFFFFFFFu;
    return getPlayerGuildRankField();
}

uint32_t SocialHandler::getPlayerGuildRankRights() const {
    const GuildRankInfo* row = getGuildRankRow(getPlayerGuildRankIndex());
    return row ? row->rights : 0;
}

void SocialHandler::takeOwnGuildAnswer(const GuildQueryResponseData& data) {
    guildName_ = data.guildName;
    guildQueryData_ = data;
    guildRankNames_.assign(std::begin(data.rankNames), std::end(data.rankNames));
}

void SocialHandler::handleGuildQueryResponse(network::Packet& packet) {
    GuildQueryResponseData data;
    if (!owner_.getPacketParsers()->parseGuildQueryResponse(packet, data)) return;
    // 0x006359e0: an answer with an empty name is a not-found one - the
    // cached guild is dropped (0x0067a4f0 -> 0x00565030) and its waiters told
    // so; nothing is kept and nothing is said.
    if (data.guildId != 0 && data.guildName.empty()) {
        pendingGuildNameQueries_.erase(data.guildId);
        if (guildNameCache_.erase(data.guildId) != 0) saveGuildNameCache();
        guildRankNamesById_.erase(data.guildId);
        guildAnswers_.erase(data.guildId);
        if (guildEmblems_.erase(data.guildId) != 0) ++guildEmblemGeneration_;
        // GetGuildInfo's callbacks (0x005e7760) are told 'not found': nothing.
        guildInfoWaits_.erase(data.guildId);
        return;
    }
    if (data.guildId != 0) {
        pendingGuildNameQueries_.erase(data.guildId);
        if (!data.guildName.empty()) {
            rememberGuildName(data.guildId, data.guildName);
        }
        // The rank names too: the client's guild cache answers them for any
        // player's guild (0x005eaaf0 reads +100 + rank * 0x40).
        guildRankNamesById_[data.guildId].assign(std::begin(data.rankNames), std::end(data.rankNames));
        guildAnswers_[data.guildId] = data;
        const GuildEmblem emblem{.emblemStyle = data.emblemStyle,
                                 .emblemColor = data.emblemColor,
                                 .borderStyle = data.borderStyle,
                                 .borderColor = data.borderColor,
                                 .backgroundColor = data.backgroundColor};
        auto [it, fresh] = guildEmblems_.try_emplace(data.guildId, emblem);
        if (fresh || !(it->second == emblem)) {
            it->second = emblem;
            ++guildEmblemGeneration_;
        }
    }
    // Ours when it names the guild this character is actually in - which is
    // the player's own field once they have joined one, not the character
    // list's copy from login.
    const bool isLocalGuild = (ownGuildId() != 0 && ownGuildId() == data.guildId);
    if (isLocalGuild) {
        takeOwnGuildAnswer(data);
        // The name arriving is news for the interface and not for chat: the
        // original's query answer (0x006359e0) prints nothing. This said
        // "Guild: <Name>".
    }
    // Every player in that guild told so (0x006e1b90 -> 0x006e1b40 for each
    // player object whose PLAYER_GUILDID it is -> 0x006df7a0(0)):
    // TABARD_CANSAVE_CHANGED, then PLAYER_GUILD_UPDATE for its tokens.
    if (data.guildId == 0) return;
    std::vector<uint64_t> members;
    for (const auto& [guid, entity] : owner_.getEntityManager().getEntities())
        if (entity && entity->getType() == ObjectType::PLAYER && getEntityGuildId(guid) == data.guildId)
            members.push_back(guid);
    for (const uint64_t guid : members) {
        owner_.fireAddonEvent("TABARD_CANSAVE_CHANGED", {});
        for (const auto& token : owner_.unitTokensForGuid(guid))
            owner_.fireAddonEvent("PLAYER_GUILD_UPDATE", {token});
    }
    // And GetGuildInfo's own callbacks (0x005e7760 -> 0x0060bf10(unit,
    // 0x150)), one per call that found the guild unknown: PLAYER_GUILD_UPDATE
    // for every token of the unit it was asked about.
    if (const auto waits = guildInfoWaits_.find(data.guildId); waits != guildInfoWaits_.end()) {
        const std::vector<uint64_t> asked = std::move(waits->second);
        guildInfoWaits_.erase(waits);
        for (const uint64_t guid : asked)
            for (const auto& token : owner_.unitTokensForGuid(guid))
                owner_.fireAddonEvent("PLAYER_GUILD_UPDATE", {token});
    }
}

void SocialHandler::handleGuildEvent(network::Packet& packet) {
    GuildEventData data;
    if (!GuildEventParser::parse(packet, data)) return;

    // What the game prints for each, as 0x006d92d0 words it - the ERR_GUILD_*
    // string with the event's strings put in, and the friend list's online
    // and offline lines - all system lines. These were English; before that
    // they went out as guild chat with no sender.
    std::string msg;
    bool guildLine = false;  // the MOTD, which is the one that is guild chat
    const auto s = [&](size_t i) { return i < data.numStrings ? data.strings[i] : std::string(); };
    switch (data.eventType) {
        case GuildEvent::PROMOTION:
            msg = interfaceFormat("ERR_GUILD_PROMOTE_SSS", "%s has promoted %s to %s.", {s(0), s(1), s(2)});
            break;
        case GuildEvent::DEMOTION:
            msg = interfaceFormat("ERR_GUILD_DEMOTE_SSS", "%s has demoted %s to %s.", {s(0), s(1), s(2)});
            break;
        case GuildEvent::MOTD:
            // The interface writes this one itself, from the GUILD_MOTD event
            // fired further down: chatframe.lua formats GUILD_MOTD_TEMPLATE
            // and adds it. Only the client's own window needs a line here.
            if (data.numStrings >= 1 && !ui::frameXmlOwns(ui::UiElement::Chat)) {
                msg = interfaceFormat("GUILD_MOTD_TEMPLATE", "Guild Message of the Day: %s", {data.strings[0]});
                guildLine = true;
            }
            break;
        case GuildEvent::JOINED:
            msg = interfaceFormat("ERR_GUILD_JOIN_S", "%s has joined the guild.", {s(0)});
            // Case 3: the newcomer into the name completion, guild and online
            // (0x0057b7c0(guid, 0x22)).
            if (!s(0).empty()) guildCompletion_[s(0)] = GuildCompletionName{data.guid, true};
            break;
        case GuildEvent::LEFT:
            msg = interfaceFormat("ERR_GUILD_LEAVE_S", "%s has left the guild.", {s(0)});
            // Case 4: the leaver's guild bit dropped (0x0057b000(guid, 2)) -
            // by the guid, the name where the guid is not known.
            std::erase_if(guildCompletion_, [&](const auto& e) {
                return data.guid != 0 && e.second.guid != 0 ? e.second.guid == data.guid : e.first == s(0);
            });
            break;
        case GuildEvent::REMOVED:
            // The member removed, then who removed them - the order the server
            // sends and ERR_GUILD_REMOVE_SS reads them in.
            msg = interfaceFormat("ERR_GUILD_REMOVE_SS", "%s has been kicked out of the guild by %s.", {s(0), s(1)});
            // 0x006d92d0 case 5: the one removed loses the guild bit, by name
            // (0x0057b080(name, 2)); the player removed drops every guild name
            // from the name completion (0x0057b0d0(2)), and the roster goes as
            // at a quit.
            guildCompletion_.erase(s(0));
            if (!s(0).empty() && s(0) == ownName(owner_)) {
                guildRoster_ = GuildRosterData{};
                hasGuildRoster_ = false;
                guildCompletion_.clear();
            }
            break;
        case GuildEvent::LEADER_IS:
            msg = interfaceFormat("ERR_GUILD_LEADER_IS_S", "%s is the leader of your guild.", {s(0)});
            break;
        case GuildEvent::LEADER_CHANGED:
            msg = interfaceFormat("ERR_GUILD_LEADER_CHANGED_SS", "%s has made %s the new Guild Master.", {s(0), s(1)});
            break;
        case GuildEvent::DISBANDED:
            msg = interfaceString("ERR_GUILD_DISBANDED", "Guild has been disbanded.");
            guildName_.clear();
            guildRankNames_.clear();
            guildRoster_ = GuildRosterData{};
            hasGuildRoster_ = false;
            guildCompletion_.clear();   // case 8: 0x0057b0d0(2)
            // 0x006d92d0 case 8: and the vault let go (0x005a4270(0):
            // GUILDBANKFRAME_CLOSED), as at a quit.
            if (auto* inv = owner_.getInventoryHandler()) inv->closeGuildBank();
            break;
        case GuildEvent::SIGNED_ON:
        case GuildEvent::SIGNED_OFF: {
            // 0x006d92d0: ERR_FRIEND_ONLINE_SS / ERR_FRIEND_OFFLINE_S for every
            // one, while Guild Member Notify is on, leaving out the player and
            // anyone on the friends list, whose own notice says it already.
            // The client keeps no idea of a "transition" to hold one back by;
            // the roster's online state is still kept in step.
            // The roster is not touched (only SMSG_GUILD_ROSTER writes it) and
            // no GUILD_ROSTER_UPDATE follows: cases 0xc/0xd return before
            // 0x005ca0f0.
            const bool on = data.eventType == GuildEvent::SIGNED_ON;
            // The name completion's online bit of a known name, by the guid
            // (0x0057b7c0(guid, 0x20) / 0x0057b000(guid, 0x20)); a name it
            // holds no guild bit for stays out of the guild names.
            for (auto& [name, c] : guildCompletion_) {
                if (data.guid != 0 && c.guid != 0 ? c.guid == data.guid : name == s(0)) c.online = on;
            }
            // Registered off (0x00510000 "0" - "Receive notification when guild
            // members log on/off"), so the arrival line is the player's to ask
            // for; the friends-list notices above are not behind it.
            if (data.numStrings >= 1 && addons::storedCVarValue("guildMemberNotify", "0") != "0" &&
                data.strings[0] != ownName(owner_) && !owner_.friendsCacheRef().count(data.strings[0])) {
                msg = on ? interfaceFormat("ERR_FRIEND_ONLINE_SS", "|Hplayer:%s|h[%s]|h has come online.",
                                           {data.strings[0], data.strings[0]})
                         : interfaceFormat("ERR_FRIEND_OFFLINE_S", "%s has gone offline.", {data.strings[0]});
                owner_.playGameErrorSound(on ? "ERR_FRIEND_ONLINE_SS" : "ERR_FRIEND_OFFLINE_S");
            }
            break;
        }
        // The bank's half of the event list. The server broadcasts these to
        // every member whenever anyone touches the bank, so they are frequent,
        // and not one of them is a chat line - they carry the figures the bank
        // panel reads back through its own API. Unhandled, a guild with an
        // active bank filled guild chat with "Guild event 17: 000000000051451B".
        case GuildEvent::BANK_MONEY_SET:
            // 0x006d92d0 case 0x11: the balance, then a fresh ask for what the
            // player may still take (MSG_GUILD_BANK_MONEY_WITHDRAWN).
            if (data.numStrings >= 1)
                owner_.setGuildBankMoney(guildEventMoney(data.strings[0]));
            owner_.requestGuildBankWithdrawMoney();
            break;
        case GuildEvent::BANK_TAB_AND_MONEY:
            // 0x006d92d0 case 0x12 reads nothing out of this one: it asks
            // again for the tab the open vault is showing (0x005a5800, which
            // does nothing with no banker) and sends
            // MSG_GUILD_BANK_MONEY_WITHDRAWN. This used to take a balance out
            // of its first string and raise GUILDBANK_UPDATE_TABS, neither of
            // which the client does.
            owner_.queryGuildBankTab(owner_.getGuildBankActiveTab());
            owner_.requestGuildBankWithdrawMoney();
            break;
        case GuildEvent::RANK_UPDATED: {
            // 0x006d92d0 case 10 first writes the rank into the guild's cache
            // entry (0x0067d930): its name (string 1, as 0x007e1830 keeps it,
            // 16 characters) at the rank (string 0), and the rank count
            // (string 2, +0x2f8) - added and renamed ranks are only told
            // here; the roster carries no names (T433).
            if (data.numStrings >= 3 && !guildName_.empty()) {
                const long rank = std::strtol(data.strings[0].c_str(), nullptr, 10);
                if (rank >= 0 && rank < 10) {
                    const std::string name = clientTextCopy(data.strings[1], 0x10, 0x40, true);
                    guildQueryData_.rankNames[rank] = name;
                    if (static_cast<size_t>(rank) < guildRankNames_.size()) guildRankNames_[rank] = name;
                }
                guildQueryData_.rankCount = static_cast<uint32_t>(std::strtoul(data.strings[2].c_str(), nullptr, 10));
                // The cache entry itself, which a later world entry reads.
                if (const auto a = guildAnswers_.find(guildQueryData_.guildId); a != guildAnswers_.end())
                    a->second = guildQueryData_;
                if (const auto r = guildRankNamesById_.find(guildQueryData_.guildId); r != guildRankNamesById_.end())
                    r->second.assign(std::begin(guildQueryData_.rankNames), std::end(guildQueryData_.rankNames));
            }
            // 0x006d92d0 case 10: when the rank changed is the player's own
            // (PLAYER_GUILDRANK against the first string), its rights are asked
            // for again and so is the money it may take (0x005caa40:
            // MSG_GUILD_PERMISSIONS, MSG_GUILD_BANK_MONEY_WITHDRAWN), then the
            // tab the open vault shows (0x005a5800, nothing with no banker).
            const uint16_t unitEnd = fieldIndex(UF::UNIT_END);
            const auto self = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
            if (data.numStrings >= 1 && unitEnd != 0xFFFF && self &&
                self->getField(static_cast<uint16_t>(unitEnd + 4)) ==
                    static_cast<uint32_t>(std::strtol(data.strings[0].c_str(), nullptr, 10))) {
                owner_.requestGuildPermissions();
                owner_.queryGuildBankTab(owner_.getGuildBankActiveTab());
            }
            break;
        }
        case GuildEvent::BANK_TAB_PURCHASED:
            // 0x006d92d0 case 0xf: one more tab bought (0x00c1dc0c), and
            // GUILDBANK_UPDATE_TABS below.
            owner_.setGuildBankTabCount(static_cast<uint8_t>(owner_.getGuildBankTabCount() + 1));
            break;
        case GuildEvent::BANK_BAG_SLOTS_CHANGED:
            // 0x006d92d0 case 0xe -> 0x005a5800: the open tab asked for again
            // (with a banker), then GUILDBANKBAGSLOTS_CHANGED below.
            owner_.queryGuildBankTab(owner_.getGuildBankActiveTab());
            break;
        case GuildEvent::BANK_TAB_UPDATED:
            // Case 0x10 -> 0x005a4220: the tab (string 0) takes its new name
            // (1) and icon (2), then GUILDBANK_UPDATE_TABS below.
            if (data.numStrings >= 3)
                owner_.storeGuildBankTabInfo(
                    static_cast<uint8_t>(std::strtol(data.strings[0].c_str(), nullptr, 10)),
                    data.strings[1], data.strings[2]);
            break;
        case GuildEvent::RANK_DELETED:
            // Case 0xb: the rank count from string 0 into the guild's cache
            // entry (+0x2f8), then as case 10.
            if (data.numStrings >= 1 && !guildName_.empty()) {
                guildQueryData_.rankCount = static_cast<uint32_t>(std::strtoul(data.strings[0].c_str(), nullptr, 10));
                if (const auto a = guildAnswers_.find(guildQueryData_.guildId); a != guildAnswers_.end())
                    a->second.rankCount = guildQueryData_.rankCount;
            }
            break;
        case GuildEvent::BANK_TEXT_CHANGED:
            // Silent here; the interface events it means are fired below.
            break;
        default:
            // Any other type - the tabard event (9) among them - is
            // ERR_GUILD_INTERNAL with the event's strings, as 0x006d92d0's
            // default says it.
            msg = interfaceFormat("ERR_GUILD_INTERNAL", "Internal guild error.", {s(0), s(1), s(2)});
            break;
    }

    if (!msg.empty()) {
        MessageChatData chatMsg;
        chatMsg.type = guildLine ? ChatType::GUILD : ChatType::SYSTEM;
        chatMsg.language = ChatLanguage::UNIVERSAL;
        chatMsg.message = msg;
        owner_.addLocalChatMessage(chatMsg);
    }

    if (owner_.addonEventCallbackRef()) {
        switch (data.eventType) {
            case GuildEvent::MOTD:
                owner_.addonEventCallbackRef()("GUILD_MOTD", {data.numStrings >= 1 ? data.strings[0] : ""});
                break;
            case GuildEvent::SIGNED_ON: case GuildEvent::SIGNED_OFF:
                break;
            // The bank panel's own events, which are what these types mean.
            // GuildBankFrame_OnEvent returns early unless the frame is
            // visible, so firing them while it is shut costs nothing.
            case GuildEvent::BANK_BAG_SLOTS_CHANGED:
                owner_.addonEventCallbackRef()("GUILDBANKBAGSLOTS_CHANGED", {});
                break;
            case GuildEvent::BANK_TAB_PURCHASED:
            case GuildEvent::BANK_TAB_UPDATED:
                owner_.addonEventCallbackRef()("GUILDBANK_UPDATE_TABS", {});
                break;
            case GuildEvent::BANK_TEXT_CHANGED:
                // The tab, as the server counts them from zero and the panel
                // counts them from one. It answers by querying the new text,
                // which is stale from here (0x006d92d0 case 0x13 -> 0x005a4310).
                if (data.numStrings >= 1) {
                    const long tab = std::strtol(data.strings[0].c_str(), nullptr, 10);
                    if (auto* inv = owner_.getInventoryHandler(); inv && tab >= 0 && tab < 256)
                        inv->markGuildBankTextStale(static_cast<uint8_t>(tab));
                    owner_.addonEventCallbackRef()("GUILDBANK_TEXT_CHANGED", {std::to_string(tab + 1)});
                }
                break;
            default: break;
        }
    }
    // T594: the MOTD case goes on to keep the new message as the guild's
    // (0x005ca060 into 0x00c22868, what GetGuildRosterMOTD 0x005ca190
    // answers) - after GUILD_MOTD, so its handlers still read the old one.
    if (data.eventType == GuildEvent::MOTD) guildRoster_.motd = data.numStrings >= 1 ? data.strings[0] : "";

    // 0x006d92d0 ends every other type (0-11 and the default past 19: the
    // lines, the MOTD, the rank cases) with 0x005ca0f0(1): GuildRoster()'s ten seconds are given up
    // (0x00c22ac8 = 0) and GUILD_ROSTER_UPDATE (400) is raised with 1, "ask
    // when you like". The client asks for no roster itself; the interface's
    // next GuildRoster() does.
    if (data.eventType <= GuildEvent::RANK_DELETED || data.eventType > GuildEvent::BANK_TEXT_CHANGED) {
        guildRosterAllowedAt_ = {};
        if (owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("GUILD_ROSTER_UPDATE", {eventBool(true)});
    }
}

void SocialHandler::handleGuildInvite(network::Packet& packet) {
    GuildInviteResponseData data;
    if (!GuildInviteResponseParser::parse(packet, data)) return;
    pendingGuildInvite_ = true;
    pendingGuildInviterName_ = data.inviterName;
    pendingGuildInviteGuildName_ = data.guildName;
    // GUILD_INVITE_REQUEST first, then ERR_INVITED_TO_GUILD_SSS, a system
    // line with the inviter linked (0x006cc3b0: 0x00512570, then
    // 0x005216f0(0x58)). This was English, and the line came first.
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("GUILD_INVITE_REQUEST", {data.inviterName, data.guildName});
    gameError(owner_, ErrTo::Chat, "ERR_INVITED_TO_GUILD_SSS",
              "|Hplayer:%s|h[%s]|h has invited you to join the guild, %s.",
              {data.inviterName, data.inviterName, data.guildName});
}

void SocialHandler::handleGuildCommandResult(network::Packet& packet) {
    GuildCommandResultData data;
    if (!GuildCommandResultParser::parse(packet, data)) return;
    // 0x005ca0f0(1): GuildRoster()'s wait given up (0x00c22ac8 = 0) and
    // GUILD_ROSTER_UPDATE with 1 - for a note set (0x13 / 0x14) and for
    // error 20 of command 5 (0x006cc590).
    const auto rosterMayBeAsked = [this] {
        guildRosterAllowedAt_ = {};
        if (owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("GUILD_ROSTER_UPDATE", {eventBool(true)});
    };
    if (data.errorCode == 0 && (data.command == 0x13 || data.command == 0x14)) {
        rosterMayBeAsked();
        return;
    }
    if (data.errorCode == 20) {
        if (data.command == 5) rosterMayBeAsked();
        return;
    }
    if (data.errorCode == 0) {
        // Whether the player's own membership changed, which is a different
        // question from whether the command worked: inviting someone succeeds
        // without altering anything the panels read.
        //
        // Said as 0x006cc590 says it, system lines naming the guild or the
        // player: ERR_GUILD_CREATE_S, ERR_GUILD_INVITE_S, ERR_GUILD_QUIT_S
        // (the server's quit is 3), ERR_GUILD_FOUNDER_S. These were English.
        bool membershipChanged = false;
        const std::vector<std::string> name = {data.name};
        switch (data.command) {
            case 0:
                gameError(owner_, ErrTo::Chat, "ERR_GUILD_CREATE_S", "%s created.", name);
                membershipChanged = true;
                break;
            case 1:
                gameError(owner_, ErrTo::Chat, "ERR_GUILD_INVITE_S", "You have invited %s to join your guild.", name);
                break;
            case 2:
            case 3:
                if (data.command == 3) {
                    gameError(owner_, ErrTo::Chat, "ERR_GUILD_QUIT_S", "You are no longer a member of %s.", name);
                    // And the vault let go (0x005a4270(0): GUILDBANKFRAME_CLOSED).
                    if (auto* inv = owner_.getInventoryHandler()) inv->closeGuildBank();
                }
                guildName_.clear(); guildRankNames_.clear();
                guildRoster_ = GuildRosterData{}; hasGuildRoster_ = false;
                guildCompletion_.clear();   // 0x006cc590 case 3: 0x0057b0d0(2)
                membershipChanged = true;
                break;
            case 0x0E:
                gameError(owner_, ErrTo::Chat, "ERR_GUILD_FOUNDER_S",
                          "Congratulations, you are a founding member of %s!", name);
                break;
            default: break;
        }
        // Leaving a guild emptied the name, the ranks and the whole roster and
        // told nobody, so the interface's guild tab kept showing the guild the
        // player had just left - every row of it, until something else
        // happened to fire a roster update. PLAYER_GUILD_UPDATE, which
        // friendsframe and the paperdoll re-check IsInGuild on, is the
        // PLAYER_GUILDID watcher's (0x006e1bb0) when the server clears it.
        //
        // The roster event carries false, which is the established contract
        // here: every reader answers a true with `if arg1 then GuildRoster()
        // end`, and the reply to that would fire this again without end.
        if (membershipChanged && owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("GUILD_ROSTER_UPDATE", {eventBool(false)});
        }
        return;
    }
    // The refusals by the server's numbering, as 0x006cc590 words them -
    // system lines but for the four the error table puts on screen. This had
    // seven English sentences under the wrong numbers and an English "Guild
    // command failed" for the rest, each said on screen and in chat.
    const std::vector<std::string> name = {data.name};
    switch (data.errorCode) {
        case 1:  gameError(owner_, ErrTo::Chat, "ERR_GUILD_INTERNAL", "Internal guild error."); break;
        case 2:  gameError(owner_, ErrTo::Chat, "ERR_ALREADY_IN_GUILD", "You are already in a guild."); break;
        case 3:  gameError(owner_, ErrTo::Chat, "ERR_ALREADY_IN_GUILD_S", "%s is already in a guild.", name); break;
        case 4:  gameError(owner_, ErrTo::Chat, "ERR_INVITED_TO_GUILD", "You have already been invited into a guild."); break;
        case 5:  gameError(owner_, ErrTo::Chat, "ERR_ALREADY_INVITED_TO_GUILD_S", "%s has already been invited into a guild.", name); break;
        case 6:  gameError(owner_, ErrTo::Error, "ERR_NAME_INVALID", "Invalid name"); break;
        case 7:  gameError(owner_, ErrTo::Error, "ERR_GUILD_NAME_EXISTS_S", "There is already a guild named \"%s\".", name); break;
        case 8:
            if (data.command == 3)
                gameError(owner_, ErrTo::Chat, "ERR_GUILD_LEADER_LEAVE", "You must promote a new Guild Master using /gleader before leaving the guild.");
            else
                gameError(owner_, ErrTo::Chat, "ERR_GUILD_PERMISSIONS", "You don't have permission to do that.");
            break;
        case 9:  gameError(owner_, ErrTo::Chat, "ERR_GUILD_PLAYER_NOT_IN_GUILD", "You are not in a guild."); break;
        case 10: gameError(owner_, ErrTo::Chat, "ERR_GUILD_PLAYER_NOT_IN_GUILD_S", "%s is not in your guild.", name); break;
        case 11: gameError(owner_, ErrTo::Chat, "ERR_GUILD_PLAYER_NOT_FOUND_S", "\"%s\" not found.", name); break;
        case 12: gameError(owner_, ErrTo::Chat, "ERR_GUILD_NOT_ALLIED", "You cannot invite players from the opposing alliance"); break;
        case 13: gameError(owner_, ErrTo::Chat, "ERR_GUILD_RANK_TOO_HIGH_S", "%s's rank is too high", name); break;
        case 14: gameError(owner_, ErrTo::Chat, "ERR_GUILD_RANK_TOO_LOW_S", "%s is already at the lowest rank", name); break;
        case 17: gameError(owner_, ErrTo::Chat, "ERR_GUILD_RANKS_LOCKED", "Temporary guild error.  Please try again!"); break;
        case 18: gameError(owner_, ErrTo::Chat, "ERR_GUILD_RANK_IN_USE", "That guild rank is currently in use."); break;
        case 19: gameError(owner_, ErrTo::Chat, "ERR_IGNORING_YOU_S", "%s is ignoring you.", name); break;
        case 25: gameError(owner_, ErrTo::Error, "ERR_GUILD_WITHDRAW_LIMIT", "You cannot withdraw that much from the guild bank."); break;
        case 26: gameError(owner_, ErrTo::Error, "ERR_GUILD_NOT_ENOUGH_MONEY", "The guild bank does not have enough money"); break;
        case 28: gameError(owner_, ErrTo::Error, "ERR_GUILD_BANK_FULL", "This guild bank tab is full"); break;
        case 29: gameError(owner_, ErrTo::Error, "ERR_ITEM_NOT_FOUND", "The item was not found."); break;
        default: break;
    }
}

void SocialHandler::handlePetitionShowlist(network::Packet& packet) {
    PetitionShowlistData data;
    if (!PetitionShowlistParser::parse(packet, data)) return;
    // 0x006d69f0 keeps the list, then opens a window only for a registrar in
    // sight as a unit (0x004d4db0 mask 8).
    const auto unit = std::dynamic_pointer_cast<Unit>(owner_.getEntityManager().getEntity(data.npcGuid));
    if (!unit) {
        petitionCharters_ = data.charters;
        return;
    }
    // Either registrar's window opens with it (0x006d69f0 -> 0x00599e00 or
    // 0x005a22a0), set as the interaction object before the window takes it
    // (0x0051fce0): one open with that registrar already closes first.
    owner_.setInteractionObject(data.npcGuid);
    petitionNpcGuid_ = data.npcGuid;
    petitionCost_ = data.cost;
    // The whole offer, not just the first charter's price. An arena registrar
    // offers three and the panel prices whichever tab is open.
    petitionCharters_ = data.charters;
    showPetitionDialog_ = true;
    // Which window by the registrar's own flags, as 0x006d69f0 picks it: a
    // petitioner that is also a tabard designer (NPC flags 0x40000 and
    // 0x80000) is the guild registrar, any other the arena one.
    petitionIsGuildCharter_ = (unit->getNpcFlags() & 0xC0000u) == 0xC0000u;
    // The vendor panel opens on this. showPetitionDialog_ is what this
    // client's own dialog reads, and the interface's version was told
    // nothing, so walking up to a guild master or an arena registrar opened
    // one of the two windows and never the other.
    //
    // Two panels, one opcode: the guild registrar and the arena registrar are
    // told apart by which charter is on offer, not by what was sent. Firing
    // the arena event at a tabard designer put the wrong window on screen.
    //
    // The arena registrar's show (0x005a22a0) first empties the charter slot
    // (0x00c0f7d8) and says PETITION_VENDOR_UPDATE (0x1e3), then
    // PETITION_VENDOR_SHOW (0x1e1).
    if (!petitionIsGuildCharter_) {
        ++petitionVendorShows_;
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("PETITION_VENDOR_UPDATE", {});
    }
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()(
            petitionIsGuildCharter_ ? "GUILD_REGISTRAR_SHOW" : "PETITION_VENDOR_SHOW", {});
    }
}

void SocialHandler::closePetitionVendor() {
    if (!showPetitionDialog_) return;
    showPetitionDialog_ = false;
    petitionNpcGuid_ = 0;
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()(
            petitionIsGuildCharter_ ? "GUILD_REGISTRAR_CLOSED" : "PETITION_VENDOR_CLOSED", {});
    }
}

void SocialHandler::handlePetitionQueryResponse(network::Packet& packet) {
    auto rem = [&]() { return packet.getRemainingSize(); };
    if (rem() < 4) return;
    const uint32_t id = packet.readUInt32();
    // A number of zero or below is "not found" (0x00635390 -> 0x0067a9b0(-id)): the
    // waiters are told so and the record dropped, so the next look asks again.
    if (static_cast<int32_t>(id) <= 0) {
        petitionsAsked_.erase(static_cast<uint32_t>(-static_cast<int64_t>(static_cast<int32_t>(id))));
        packet.skipAll();
        return;
    }
    if (rem() < 8) return;
    const uint64_t ownerGuid = packet.readUInt64();
    std::string guildName = packet.readString();
    std::string body = packet.readString();

    // The rest of the record as 0x0098d090 reads it: +0x1110 the signatures
    // needed (minSignatures), +0x1114 the most it takes (maxSignatures), five
    // words, a u16, +0x1130 / +0x1134 the signer's level bounds, a count, ten
    // strings, a word and last +0x13bc the type - 0 guild, 1 arena, else
    // "other" (0x005cece0). The type was taken from the fifth word, which
    // AzerothCore happens to fill with the team size.
    auto u32 = [&]() -> uint32_t { return rem() >= 4 ? packet.readUInt32() : 0; };
    const uint32_t minSignatures = u32();
    const uint32_t maxSignatures = u32();
    for (int i = 0; i < 5; ++i) u32();
    if (rem() >= 2) packet.readUInt16();
    const int32_t minLevel = static_cast<int32_t>(u32());
    const int32_t maxLevel = static_cast<int32_t>(u32());
    u32();
    for (int i = 0; i < 10 && rem() > 0; ++i) packet.readString();
    u32();
    const uint32_t charterType = u32();
    packet.skipAll();

    petitions_[id] = {.ownerGuid = ownerGuid, .name = guildName, .isArena = charterType == 1};
    petitionsAsked_.erase(id);

    // The one shown, by its number (0x005cea60): the guid is its owner's. It was taken for the
    // charter's, so the window never opened.
    if (petitionInfo_.petitionGuid == 0 || petitionInfo_.petitionId != id) return;
    petitionInfo_.guildName = guildName;
    petitionInfo_.bodyText = std::move(body);
    petitionInfo_.signaturesRequired = minSignatures;
    petitionInfo_.signaturesMax = maxSignatures;
    petitionInfo_.minLevel = minLevel;
    petitionInfo_.maxLevel = maxLevel;
    petitionInfo_.charterType = charterType;
    petitionInfo_.isArena = charterType == 1;
    petitionInfo_.queried = true;

    // The frame opens on this answer when the signers are already named:
    // the client holds PETITION_SHOW until both have come (0x005cec20), so
    // the charter never shows its blank name and placeholder count.
    showPetitionWhenComplete();
}

void SocialHandler::handlePetitionShowSignatures(network::Packet& packet) {
    auto rem = [&]() { return packet.getRemainingSize(); };
    if (rem() < 21) return;
    // A charter whose owner is on the ignore list shows nothing (0x006d6d20
    // asks 0x006b52e0 before anything else is done).
    {
        const size_t at = packet.getReadPos();
        packet.readUInt64();
        const uint64_t owner = packet.readUInt64();
        packet.setReadPos(at);
        if (owner_.ignoreListGuidsRef().count(owner) != 0) {
            packet.skipAll();
            return;
        }
    }
    // The charter shown before is closed first (0x006d6dda -> 0x005ceef0).
    closePetition();
    petitionInfo_ = PetitionInfo{};
    petitionInfo_.petitionGuid = packet.readUInt64();
    petitionInfo_.ownerGuid    = packet.readUInt64();
    const uint32_t petEntry    = packet.readUInt32();
    petitionInfo_.petitionId   = petEntry;
    uint8_t sigCount           = packet.readUInt8();
    petitionInfo_.signatureCount = sigCount;
    petitionInfo_.signatures.reserve(sigCount);
    for (uint8_t i = 0; i < sigCount; ++i) {
        if (rem() < 12) break;
        PetitionSignature sig;
        sig.playerGuid = packet.readUInt64();
        /*uint32_t unk =*/ packet.readUInt32();
        petitionInfo_.signatures.push_back(sig);
    }
    petitionInfo_.showUI = true;

    // Ask what this charter actually is. Everything the frame needs beyond the
    // signatures - the name, the number of signatures required, and whether it
    // is a guild or an arena charter - comes only from the query reply, and
    // this client never sent the query. The opcode was in the table and the
    // reply had a handler waiting for it; nothing ever asked, so the handler
    // never ran and the frame opened on a nameless charter needing nine
    // signatures whatever it was.
    if (owner_.getSocket()) {
        auto query = PetitionQueryPacket::build(petEntry, petitionInfo_.petitionGuid);
        owner_.getSocket()->send(query);
    }

    // The signature list frame opens on PETITION_SHOW, which waits for the
    // query above and for every signer's name (0x005cea60): a charter shown
    // before them listed its signers as unknown and stayed that way.
    for (const auto& sig : petitionInfo_.signatures) awaitPetitionSigner(sig.playerGuid);
    showPetitionWhenComplete();
}

const Petition* SocialHandler::petition(uint32_t id, uint64_t itemGuid) {
    if (id == 0) return nullptr;
    if (const auto it = petitions_.find(id); it != petitions_.end()) return &it->second;
    if (owner_.getSocket() && petitionsAsked_.insert(id).second)
        owner_.getSocket()->send(PetitionQueryPacket::build(id, itemGuid));
    return nullptr;
}

bool SocialHandler::petitionComplete() const {
    return petitionInfo_.queried && petitionInfo_.namesPending == 0;
}

void SocialHandler::showPetitionWhenComplete() {
    if (petitionComplete() && owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("PETITION_SHOW", {});
}

void SocialHandler::awaitPetitionSigner(uint64_t signer) {
    if (signer == 0 || !owner_.lookupName(signer).empty()) return;
    const uint64_t charter = petitionInfo_.petitionGuid;
    petitionInfo_.namesPending += 1;
    owner_.askNameThen(signer, "petition signer", [this, charter](bool, const std::string&) {
        if (petitionInfo_.petitionGuid != charter || petitionInfo_.namesPending == 0) return;
        petitionInfo_.namesPending -= 1;
        if (petitionInfo_.namesPending == 0) showPetitionWhenComplete();
    });
}

void SocialHandler::handlePetitionSignResults(network::Packet& packet) {
    auto rem = [&]() { return packet.getRemainingSize(); };
    if (rem() < 20) return;
    uint64_t petGuid    = packet.readUInt64();
    uint64_t playerGuid = packet.readUInt64();
    uint32_t result     = packet.readUInt32();
    (void)petGuid;
    // As 0x006cefd0 says it. Someone else's signature goes to 0x005cf710
    // whatever the result and whichever charter: a signer already listed is
    // passed over without a word; a new one joins the list, and is named in
    // ERR_PETITION_SIGNED_S (0x156) when the name is known, else asked for;
    // then PETITION_SHOW once the charter is complete. The player's own is
    // ERR_PETITION_SIGNED, a system line, or the refusal on screen, and
    // nothing for a result it has no words for. These were English.
    if (playerGuid != owner_.getPlayerGuid()) {
        const auto& listed = petitionInfo_.signatures;
        if (std::any_of(listed.begin(), listed.end(),
                        [playerGuid](const PetitionSignature& s) { return s.playerGuid == playerGuid; }))
            return;
        petitionInfo_.signatureCount++;
        PetitionSignature sig; sig.playerGuid = playerGuid;
        petitionInfo_.signatures.push_back(sig);
        const std::string signer = owner_.lookupName(playerGuid);
        if (!signer.empty())
            gameError(owner_, ErrTo::Chat, "ERR_PETITION_SIGNED_S", "%s has signed your charter.", {signer});
        awaitPetitionSigner(playerGuid);
        showPetitionWhenComplete();
        return;
    }
    switch (result) {
        case 0:
            gameError(owner_, ErrTo::Chat, "ERR_PETITION_SIGNED", "Charter signed");
            if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("PETITION_CLOSED", {});
            break;
        case 1:  gameError(owner_, ErrTo::Error, "ERR_PETITION_ALREADY_SIGNED", "You have already signed that charter"); break;
        case 2:  gameError(owner_, ErrTo::Error, "ERR_PETITION_IN_GUILD", "That player is already in a guild"); break;
        case 3:  gameError(owner_, ErrTo::Error, "ERR_PETITION_CREATOR", "You can't sign your own charter"); break;
        case 5:  gameError(owner_, ErrTo::Error, "ERR_PETITION_NOT_SAME_SERVER", "That player is not from your server"); break;
        case 8:  gameError(owner_, ErrTo::Error, "ERR_PETITION_FULL", "That charter is full"); break;
        case 10: gameError(owner_, ErrTo::Error, "ERR_PETITION_ALREADY_SIGNED_OTHER", "You've already signed another guild charter"); break;
        case 11: gameError(owner_, ErrTo::Error, "ERR_PETITION_RESTRICTED_ACCOUNT", "Trial accounts cannot sign guild charters"); break;
        default: break;
    }
}

void SocialHandler::handleTurnInPetitionResults(network::Packet& packet) {
    uint32_t result = 0;
    if (!TurnInPetitionResultsParser::parse(packet, result)) return;
    // As 0x006cf1a0 says it: a charter turned in closes the registrar and
    // says nothing (the guild's own events announce it); 2, 4 and 11 are
    // refusals - ERR_PETITION_IN_GUILD and ERR_PETITION_NOT_ENOUGH_SIGNATURES
    // on screen, ERR_GUILD_PERMISSIONS a system line. This had English
    // sentences under other numbers.
    switch (result) {
        case 0:
            if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("GUILD_REGISTRAR_CLOSED", {});
            break;
        case 2:  gameError(owner_, ErrTo::Error, "ERR_PETITION_IN_GUILD", "That player is already in a guild"); break;
        case 4:  gameError(owner_, ErrTo::Error, "ERR_PETITION_NOT_ENOUGH_SIGNATURES", "You need more signatures"); break;
        case 11: gameError(owner_, ErrTo::Chat, "ERR_GUILD_PERMISSIONS", "You don't have permission to do that."); break;
        default: break;
    }
}

// ============================================================
// Server Info Handlers
// ============================================================

void SocialHandler::handleQueryTimeResponse(network::Packet& packet) {
    QueryTimeResponseData data;
    if (!QueryTimeResponseParser::parse(packet, data)) return;

    // The second word is how long until the daily quests reset -
    // GetNextDailyQuestsResetTime() minus now, in AzerothCore's own terms. It
    // was parsed and dropped, and GetQuestResetTime answered the time until
    // local midnight instead, with a comment saying this was a realm setting
    // nothing sends. It is sent, in the reply to a packet this client already
    // knew how to ask for.
    const time_t now = time(nullptr);
    dailyResetAt_ = now + static_cast<int32_t>(data.timeOffset);
    // DAT_00c23af8: an hour on, or the reset if sooner.
    serverTimeReAskAt_ = std::min<time_t>(now + 3600, dailyResetAt_);
    // 0x005e08a0 -> 0x005dff40: the clock and the reset are kept, then
    // QUEST_LOG_UPDATE (event 0x125) - the daily quests' reset time is the
    // quest log's to show.
    owner_.fireAddonEvent("QUEST_LOG_UPDATE", {});

    // Only /time says it out loud. The login-time ask is for the reset figure
    // and would otherwise greet every player with the clock.
    if (!announceServerTime_) return;
    announceServerTime_ = false;
    time_t serverTime = static_cast<time_t>(data.serverTime);
    const std::tm timeInfo = core::localTime(serverTime);
    char timeStr[64];
    strftime(timeStr, sizeof(timeStr), "%Y-%m-%d %H:%M:%S", &timeInfo);
    owner_.addSystemChatMessage("Server time: " + std::string(timeStr));
}

bool SocialHandler::serverTimeReAskDue() const {
    return serverTimeReAskAt_ != 0 && serverTimeReAskAt_ <= time(nullptr);
}

void SocialHandler::reAskServerTimeIfDue() {
    if (!serverTimeReAskDue()) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    serverTimeReAskAt_ = 0;
    queryServerTime(false);
}

double SocialHandler::questResetTimeLeft() const {
    return static_cast<double>(static_cast<int64_t>(dailyResetAt_) - static_cast<int64_t>(time(nullptr)));
}

int64_t SocialHandler::playedTimeNow() const {
    if (!totalTimePlayedAt_) return -1;
    const auto since = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - *totalTimePlayedAt_).count();
    return static_cast<int64_t>(totalTimePlayed_) + since;
}

// SMSG_PLAYED_TIME: the client's handler is 0x00401390.
void SocialHandler::handlePlayedTime(network::Packet& packet) {
    PlayedTimeData data;
    if (!PlayedTimeParser::parse(packet, data)) return;
    totalTimePlayed_ = data.totalTimePlayed;
    totalTimePlayedAt_ = std::chrono::steady_clock::now();   // 0x006cf470, either way
    levelTimePlayed_ = data.levelTimePlayed;
    if (data.triggerMessage) {
        // TIME_PLAYED_MSG(totalTime, levelTime), in seconds, which is what
        // ChatFrame_SystemEventHandler dispatches to ChatFrame_DisplayTimePlayed
        // - the real client's own answer to /played, down to the localised
        // "days, hours, minutes, seconds" string. The server also sends played
        // time unasked at login, and triggerMessage is what tells the two
        // apart, so this stays inside it.
        owner_.fireAddonEvent("TIME_PLAYED_MSG",
                              {std::to_string(data.totalTimePlayed),
                               std::to_string(data.levelTimePlayed)});
        // ...and the hand-built lines below are what this client says when it
        // is drawing its own chat. With FrameXML drawing it they would be a
        // second, differently worded copy printed beside the real one - the
        // same shape as the gossip binder in quest_handler, where doing the
        // work here as well as letting the interface do it asked twice.
        if (ui::frameXmlOwns(ui::UiElement::Chat)) return;

        //
        // Worded as ChatFrame_DisplayTimePlayed words them: TIME_PLAYED_TOTAL
        // and TIME_PLAYED_LEVEL around TIME_DAYHOURMINUTESECOND. These were
        // English.
        const auto breakdown = [](uint32_t t) {
            return interfaceFormat("TIME_DAYHOURMINUTESECOND",
                "%d |4day:days;, %d |4hour:hours;, %d |4minute:minutes;, %d |4second:seconds;",
                {std::to_string(t / 86400), std::to_string((t % 86400) / 3600),
                 std::to_string((t % 3600) / 60), std::to_string(t % 60)});
        };
        owner_.addSystemChatMessage(interfaceFormat("TIME_PLAYED_TOTAL", "Total time played: %s",
                                                    {breakdown(data.totalTimePlayed)}));
        owner_.addSystemChatMessage(interfaceFormat("TIME_PLAYED_LEVEL", "Time played this level: %s",
                                                    {breakdown(data.levelTimePlayed)}));
    }
}

void SocialHandler::handleWho(network::Packet& packet) {
    const bool hasGender = isActiveExpansion("wotlk");
    uint32_t displayCount = 0;
    uint32_t onlineCount = 0;
    // What was read stands even when the packet ends early.
    WhoResultParser::parse(packet, hasGender, whoResults_, displayCount, onlineCount);
    whoOnlineCount_ = onlineCount;
    // To the chat when nobody is showing a panel, which is what a stock client
    // does and what SetWhoToUI is for. FriendsFrame turns that on while its Who
    // tab is up and off again on the way out, so a /who typed into chat with
    // the panel closed printed nothing at all here: the rows were parsed,
    // stored, and kept.
    //
    // The formats are WoW's own, from globalstrings - and they are the
    // client's to print rather than the interface's, which is why no FrameXML
    // file formats them. The count line carries a |4 escape, which resolves on
    // the way to the screen.
    //
    // Each row is WHO_LIST_FORMAT, or WHO_LIST_GUILD_FORMAT with a guild, and
    // the count WHO_NUM_RESULTS (0x006b5030, 0x006b86b0); the zone is always
    // there, UNKNOWN where it has no name. These were English templates.
    //
    // Only a short answer goes there, though: with the panel closed the rows
    // are printed when there are three or fewer (0x006b8720), and otherwise
    // kept for the panel with WHO_LIST_UPDATE and nothing said in the chat.
    // The panel open, they are its. Either way, never both.
    constexpr uint32_t kChatRows = 3;
    if (!whoToUI_ && whoResults_.size() <= kChatRows) {
        for (const auto& e : whoResults_) {
            std::string zone = owner_.getWhoAreaName(e.zoneId);
            if (zone.empty()) zone = interfaceString("UNKNOWN", "Unknown");
            const std::string level = std::to_string(e.level);
            const std::string race = getWhoRaceName(e.raceId);
            const std::string cls = getWhoClassName(e.classId);
            owner_.addSystemChatMessage(e.guildName.empty()
                ? interfaceFormat("WHO_LIST_FORMAT", "|Hplayer:%s|h[%s]|h: Level %d %s %s - %s",
                                  {e.name, e.name, level, race, cls, zone})
                : interfaceFormat("WHO_LIST_GUILD_FORMAT", "|Hplayer:%s|h[%s]|h: Level %d %s %s <%s> - %s",
                                  {e.name, e.name, level, race, cls, e.guildName, zone}));
        }
        // The rows the server sent, as 0x006b8720 counts them.
        owner_.addSystemChatMessage(interfaceFormat("WHO_NUM_RESULTS", "%d |4player:players; total",
                                                    {std::to_string(displayCount)}));
        return;
    }

    // The who panel redraws its rows on this (FriendsFrame's WhoList_Update).
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("WHO_LIST_UPDATE", {});
}

// ============================================================
// Social (Friend/Ignore/Random Roll) Handlers
// ============================================================

void SocialHandler::handleFriendList(network::Packet& packet) {
    auto rem = [&]() { return packet.getRemainingSize(); };
    if (rem() < 1) return;
    uint8_t count = packet.readUInt8();
    owner_.contactsRef().erase(std::remove_if(owner_.contactsRef().begin(), owner_.contactsRef().end(),
        [](const ContactEntry& e){ return e.isFriend(); }), owner_.contactsRef().end());
    for (uint8_t i = 0; i < count && rem() >= 9; ++i) {
        uint64_t guid   = packet.readUInt64();
        uint8_t  status = packet.readUInt8();
        uint32_t area = 0, level = 0, classId = 0;
        if (status != 0 && rem() >= 12) {
            area    = packet.readUInt32();
            level   = packet.readUInt32();
            classId = packet.readUInt32();
        }
        owner_.friendGuidsRef().insert(guid);
        auto nit = owner_.getPlayerNameCache().find(guid);
        std::string name;
        if (nit != owner_.getPlayerNameCache().end()) {
            name = nit->second;
            owner_.friendsCacheRef()[name] = guid;
        } else {
            owner_.queryPlayerName(guid);
        }
        ContactEntry entry;
        entry.guid = guid; entry.name = name; entry.flags = 0x1;
        entry.status = status; entry.areaId = area; entry.level = level; entry.classId = classId;
        owner_.contactsRef().push_back(std::move(entry));
    }
    // FRIENDLIST_UPDATE (342) and nothing else - the client raises that name
    // from six places around the friend list and has no "show" event at all:
    // FRIENDLIST_SHOW is a 1.12 name, absent from the event-id table and from
    // Wow.exe, and while this interface's frame still registers it (a leftover
    // of the same age) nothing can fire it. The friends frame does the show-time
    // refresh itself in FriendsFrame_OnShow (friendsframe.lua:243-252), which is
    // where FriendsFrame_Update has always been called from.
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("FRIENDLIST_UPDATE", {});
}

void SocialHandler::handleContactList(network::Packet& packet) {
    auto rem = [&]() { return packet.getRemainingSize(); };
    if (rem() < 8) { packet.skipAll(); return; }
    owner_.lastContactListMaskRef()  = packet.readUInt32();
    owner_.lastContactListCountRef() = packet.readUInt32();
    // Only the lists the mask names are replaced (0x006b7dd0): bit 1 empties
    // the friend array, 2 the ignore array, 4 the mute array, and a row joins
    // a list only when its own flags and the mask both name it. ShowFriends
    // asks for the friends alone (flags 1, 0x006b44f0), so emptying every
    // list here took the ignore and mute rows away with each panel redraw.
    const uint32_t mask = owner_.lastContactListMaskRef();
    constexpr uint32_t kLists = 0x7;
    {
        auto& contacts = owner_.contactsRef();
        for (auto& c : contacts) c.flags &= ~(mask & kLists);
        contacts.erase(std::remove_if(contacts.begin(), contacts.end(),
                                      [](const ContactEntry& c) { return (c.flags & kLists) == 0; }),
                       contacts.end());
    }
    if (mask & 0x1) {
        owner_.friendGuidsRef().clear();
        owner_.friendsCacheRef().clear();
    }
    // The ignore rows are the ignore list (0x006b7dd0 fills the ignore array
    // from them): what chat and invites are held against, and what
    // DelIgnore finds by name (T476).
    if (mask & 0x2) {
        owner_.ignoreListGuidsRef().clear();
        owner_.ignoreCacheRef().clear();
    }
    for (uint32_t i = 0; i < owner_.lastContactListCountRef() && rem() >= 8; ++i) {
        uint64_t guid  = packet.readUInt64();
        if (rem() < 4) break;
        const uint32_t rowFlags = packet.readUInt32();
        std::string note = packet.readString();
        uint8_t status = 0; uint32_t areaId = 0, level = 0, classId = 0;
        // A friend row's status is on the wire whatever the mask says; it is
        // kept only when the mask names the friend list.
        if (rowFlags & 0x1) {
            if (rem() < 1) break;
            status = packet.readUInt8();
            if (status != 0 && rem() >= 12) {
                areaId = packet.readUInt32(); level = packet.readUInt32(); classId = packet.readUInt32();
            }
        }
        const uint32_t flags = (rowFlags & kLists & mask) | (rowFlags & ~kLists);
        if ((flags & kLists) == 0) continue;
        if (flags & 0x1) {
            owner_.friendGuidsRef().insert(guid);
            auto nit = owner_.getPlayerNameCache().find(guid);
            if (nit != owner_.getPlayerNameCache().end()) owner_.friendsCacheRef()[nit->second] = guid;
            else owner_.queryPlayerName(guid);
        } else if (owner_.getPlayerNameCache().find(guid) == owner_.getPlayerNameCache().end()) {
            // The ignore and mute branches of that same loop ask for the name
            // too (FUN_007df6f0(hi, lo, 0) in front of every row's record
            // lookup, 0x006b7dd0). Not asking left both lists holding rows with
            // nothing to print, for any player this client had not already met -
            // and the mute list's own comparator counts a row with no name as
            // one it cannot place, so it sorts last and answers UNKNOWN. The
            // client defers the row's EVENT to the name-query callback; this
            // fires the event for the list as it stands and the name is in the
            // cache for the next one, which the friends panel asks for every
            // time it redraws.
            owner_.queryPlayerName(guid);
        }
        std::string name;
        auto nit = owner_.getPlayerNameCache().find(guid);
        if (nit != owner_.getPlayerNameCache().end()) name = nit->second;
        // A row whose name is not cached counts for each list it joins: that
        // list's event waits for the answer (0x006b7dd0: +0xd480 / +0xd7b0 /
        // +0xdae0 when 0x0067d770 had no record). Only while a query is out:
        // one that could not be sent (outside the world) would hold the list
        // for good.
        const bool waits = name.empty() && owner_.playerNameQueryPending(guid);
        for (int list = 0; list < 3 && waits; ++list)
            if ((flags & (1u << list)) != 0) contactNameWaits_[static_cast<size_t>(list)].push_back(guid);
        if (flags & 0x2) {
            // Each row that takes one of the ignore array's 50 slots builds the
            // calendar again without the ignored players' invites
            // (0x005bff30(1): CALENDAR_UPDATE_EVENT_LIST) and says its pending
            // count (CALENDAR_UPDATE_PENDING_INVITES), as the ignore list's own
            // add does (0x006b7dd0, the same pair as 0x006b7200).
            constexpr size_t kIgnoreSlots = 50;
            const bool slotFree = owner_.ignoreListGuidsRef().size() < kIgnoreSlots;
            owner_.ignoreListGuidsRef().insert(guid);
            if (!name.empty()) owner_.ignoreCacheRef()[name] = guid;
            // The login's list comes before WoWee's interface; 12340's hears
            // it (FrameXML loaded before the world entry), so it is owed.
            if (slotFree) {
                for (const char* event : {"CALENDAR_UPDATE_EVENT_LIST", "CALENDAR_UPDATE_PENDING_INVITES"}) {
                    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()(event, {});
                    owner_.oweToInterface(event);
                }
            }
        }
        // One row per player: a list this packet did not name may still
        // hold them.
        auto& contacts = owner_.contactsRef();
        auto cit = std::find_if(contacts.begin(), contacts.end(),
                                [guid](const ContactEntry& e) { return e.guid == guid; });
        if (cit == contacts.end()) {
            contacts.emplace_back();
            cit = contacts.end() - 1;
            cit->guid = guid;
        }
        cit->flags |= flags;
        if (!name.empty()) cit->name = name;
        if (flags & 0x1) {
            cit->note = std::move(note);
            cit->status = status; cit->areaId = areaId; cit->level = level; cit->classId = classId;
        }
    }
    // The one name the client raises for a contact list, 342 again (the ignore
    // and mute lists have their own, 343 and 344, and the mask says which of
    // them this list carried). All three are the tail of the same handler: it
    // qsorts each list the mask named and raises that list's event behind it
    // (0x156, 0x157, 0x158 at 0x006b7dd0's end), and skips the raise for a list
    // whose rows still had a name query outstanding - the row's own query
    // callback raises it once the word arrives instead (contactNameAnswered).
    for (int list = 0; list < 3; ++list)
        if ((mask & (1u << list)) != 0 && contactNameWaits_[static_cast<size_t>(list)].empty()) sayContactList(list);
}

void SocialHandler::sayContactList(int list) {
    static constexpr const char* kEvents[3] = {"FRIENDLIST_UPDATE", "IGNORELIST_UPDATE", "MUTELIST_UPDATE"};
    if (list < 0 || list > 2) return;
    const char* event = kEvents[list];
    // Owed as the calendar pair above when no interface hears them.
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()(event, {});
    owner_.oweToInterface(event);
}

void SocialHandler::contactNameAnswered(uint64_t guid, bool found) {
    // Each row's callback counts one off, found or not (0x006b6760 /
    // 0x006b68b0 / 0x006b69d0), and the one that reaches zero sorts the list
    // and raises its event. A name that came back as nobody, in the world,
    // marks the row deleted (0x006b38d0 / 0x006b3ea0 / 0x006b3f40) and asks
    // the realm to drop it (CMSG_DEL_FRIEND 0x6a, CMSG_DEL_IGNORE 0x6d,
    // CMSG_DEL_VOICE_IGNORE 0x3dc) - the friend list after its count is
    // taken off, the ignore and mute lists before. The realm's removal then
    // says ERR_FRIEND_DELETED / ERR_IGNORE_DELETED (handleFriendStatus).
    const auto dropRow = [this, guid](int list) {
        const uint8_t bit = static_cast<uint8_t>(1u << list);
        for (auto& c : owner_.contactsRef())
            if (c.guid == guid && (c.flags & bit) != 0) c.deleted |= bit;
        if (!owner_.getSocket()) return;
        auto packet = list == 0   ? DelFriendPacket::build(guid)
                      : list == 1 ? DelIgnorePacket::build(guid)
                                  : DelVoiceIgnorePacket::build(guid);
        owner_.getSocket()->send(packet);
    };
    const bool drop = !found && owner_.isInWorld();
    for (int list = 0; list < 3; ++list) {
        auto& waits = contactNameWaits_[static_cast<size_t>(list)];
        const auto before = waits.size();
        waits.erase(std::remove(waits.begin(), waits.end(), guid), waits.end());
        if (waits.size() == before) continue;
        if (drop && list != 0) dropRow(list);
        if (waits.empty()) sayContactList(list);
        if (drop && list == 0) dropRow(list);
    }
}

void SocialHandler::handleFriendStatus(network::Packet& packet) {
    FriendStatusData data;
    if (!FriendStatusParser::parse(packet, data)) return;

    // Single lookup - reuse iterator for name resolution and update/erase below
    auto cit = std::find_if(owner_.contactsRef().begin(), owner_.contactsRef().end(),
        [&](const ContactEntry& e){ return e.guid == data.guid; });

    // Look up player name: contacts_ (populated by SMSG_FRIEND_LIST) > playerNameCache
    std::string playerName;
    if (cit != owner_.contactsRef().end() && !cit->name.empty()) {
        playerName = cit->name;
    } else {
        auto it = owner_.getPlayerNameCache().find(data.guid);
        if (it != owner_.getPlayerNameCache().end()) playerName = it->second;
    }

    // Only update friendsCache when we have a resolved name - inserting an empty
    // key creates a phantom entry that masks the real one when the name arrives.
    if (!playerName.empty()) {
        if (data.status == 1 || data.status == 2) owner_.friendsCacheRef()[playerName] = data.guid;
        else if (data.status == 0) owner_.friendsCacheRef().erase(playerName);
    }

    // AzerothCore's FriendsResult, read off SocialMgr.h rather than guessed.
    // The numbering here was five places out: zero is a database error and not
    // a removal, one is a full list and not an addition, and the three results
    // that matter most - removed, added-online, added-offline - are 5, 6 and 7
    // where this had "already in your list", "list is full" and "is ignoring
    // you". So adding a friend announced that the list was full, and a
    // database error deleted them from it.
    enum : uint8_t {
        kDbError = 0, kListFull = 1, kOnline = 2, kOffline = 3, kNotFound = 4,
        kRemoved = 5, kAddedOnline = 6, kAddedOffline = 7, kAlready = 8,
        kSelf = 9, kEnemy = 10,
    };
    // 0x006b73a0 cases 0xf / 0x10: the ignore list takes the guid
    // (0x006b7200(guid, 1)) or lets it go (0x006b3e50, 0x006b6490) before the
    // line is said (T476: they were only said).
    constexpr uint8_t kIgnoreAdded = 0x0F, kIgnoreRemoved = 0x10;
    // The list event of the result (0x006b73a0): FRIENDLIST_UPDATE for a
    // friend result (2, 3, 5-8; 0x1a / 0x1b at once and without a line),
    // IGNORELIST_UPDATE for an ignore result (0xe-0x10), raised in front of
    // the line once the name is known - else by the name answer's callback
    // (0x006b6760 / 0x006b68b0 -> 0x006b3d90 / 0x006b3dd0), found or not.
    // The ignore list's own add (0x006b7200(guid, 1), with the name known)
    // and removal of a row it held (0x006b6490, name or not) raise it once
    // more first. An error result raises nothing. This raised
    // FRIENDLIST_UPDATE for every result, twice where a name was asked for,
    // and never IGNORELIST_UPDATE.
    const char* listEvent = nullptr;
    switch (data.status) {
        case kOnline: case kOffline: case kRemoved: case kAddedOnline: case kAddedOffline: case kAlready:
        case 0x1A: case 0x1B:
            listEvent = "FRIENDLIST_UPDATE";
            break;
        case 0x0E: case kIgnoreAdded: case kIgnoreRemoved:
            listEvent = "IGNORELIST_UPDATE";
            break;
        default: break;
    }
    const auto raiseList = [this, listEvent] {
        if (listEvent && owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()(listEvent, {});
    };
    const bool wasIgnored = owner_.ignoreListGuidsRef().count(data.guid) != 0;
    // 0x006b73a0 cases 5 / 0x10: a row whose 'deleted' bit is set (its name
    // came back as nobody, 0x006b3880 / 0x006b3e50) is let go and the line is
    // ERR_FRIEND_DELETED / ERR_IGNORE_DELETED at once - no name asked for and
    // no list event of the result's own.
    const bool rowDeleted = cit != owner_.contactsRef().end() &&
        ((data.status == kRemoved && (cit->deleted & 0x1)) ||
         (data.status == kIgnoreRemoved && (cit->deleted & 0x2)));
    if (data.status == kIgnoreAdded) {
        owner_.ignoreListGuidsRef().insert(data.guid);
        if (!playerName.empty()) owner_.ignoreCacheRef()[playerName] = data.guid;
        if (cit != owner_.contactsRef().end()) {
            cit->flags |= 0x2;
        } else {
            ContactEntry entry;
            entry.guid = data.guid; entry.name = playerName; entry.flags = 0x2;
            owner_.contactsRef().push_back(std::move(entry));
        }
    } else if (data.status == kIgnoreRemoved) {
        owner_.ignoreListGuidsRef().erase(data.guid);
        for (auto it = owner_.ignoreCacheRef().begin(); it != owner_.ignoreCacheRef().end();)
            it = it->second == data.guid ? owner_.ignoreCacheRef().erase(it) : std::next(it);
        if (cit != owner_.contactsRef().end()) {
            cit->flags &= ~0x2u;
            cit->deleted &= ~0x2u;
            if (cit->flags == 0) owner_.contactsRef().erase(cit);
        }
    }
    // A row taken (0x006b7200) or one held let go (0x006b6490): the calendar
    // is built again without the ignored players' invites (0x005bff30(1):
    // CALENDAR_UPDATE_EVENT_LIST) and its pending count said
    // (CALENDAR_UPDATE_PENDING_INVITES), before the list's own event.
    if ((data.status == kIgnoreAdded || (data.status == kIgnoreRemoved && wasIgnored)) &&
        owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("CALENDAR_UPDATE_EVENT_LIST", {});
        owner_.addonEventCallbackRef()("CALENDAR_UPDATE_PENDING_INVITES", {});
    }
    if ((data.status == kIgnoreAdded && !playerName.empty()) || (data.status == kIgnoreRemoved && wasIgnored))
        raiseList();
    if (data.status == kRemoved) {
        if (cit != owner_.contactsRef().end())
            owner_.contactsRef().erase(cit);
    } else if (data.status == kOnline || data.status == kOffline ||
               data.status == kAddedOnline || data.status == kAddedOffline) {
        const bool nowOnline =
            (data.status == kOnline || data.status == kAddedOnline);
        // chatFlag is the FriendStatus bitmask the packet carries, and it is
        // what the friends list reads for away and busy. Offline results carry
        // no body, so the flags are cleared rather than left as they were.
        const uint8_t flags = nowOnline ? data.chatFlag : 0;
        if (cit != owner_.contactsRef().end()) {
            if (!playerName.empty() && playerName != "Unknown") cit->name = playerName;
            cit->status = flags;
            if (nowOnline) {
                cit->areaId = data.areaId;
                cit->level = data.level;
                cit->classId = data.classId;
            }
            if (!data.note.empty()) cit->note = data.note;
        } else {
            owner_.friendGuidsRef().insert(data.guid);
            ContactEntry entry;
            entry.guid = data.guid; entry.name = playerName; entry.flags = 0x1;
            entry.status = flags;
            entry.note = data.note;
            entry.areaId = data.areaId; entry.level = data.level;
            entry.classId = data.classId;
            owner_.contactsRef().push_back(std::move(entry));
        }
    }
    if (rowDeleted) {
        if (data.status == kRemoved)
            gameError(owner_, ErrTo::Chat, "ERR_FRIEND_DELETED",
                      "A character no longer exists and has been removed from your friends list.");
        else
            gameError(owner_, ErrTo::Chat, "ERR_IGNORE_DELETED",
                      "A character no longer exists and has been removed from your ignore list.");
        return;
    }
    // Each result as 0x006b73a0 words it, system lines all: the friend
    // list's ERR_FRIEND_* - a database error reads as ERR_FRIEND_NOT_FOUND
    // there too, and the online notice links the name - and the ignore
    // list's ERR_IGNORE_*, which share this packet and said nothing here.
    // The lines that name a player wait for the name, as the original's do.
    // These were English.
    // A line that names a player and has no name yet asks for it, and the
    // answer prints it (0x006b6760 / 0x006b68b0 / 0x006b6630): with the
    // realm as "Name-Realm" when there is one, and the name written into the
    // list's row. An answer that found nobody prints ERR_FRIEND_ERROR, flags
    // the row 'deleted' and asks the realm to drop it (0x006b6760: 0x006b38d0
    // + CMSG_DEL_FRIEND by 0x006b54c0; 0x006b68b0: 0x006b3ea0 + CMSG_DEL_IGNORE
    // by 0x006b60b0); the realm's answer then says ERR_*_DELETED (above). The
    // row stays until that answer - this took it off at once. WoWee asks only
    // for a row still on that list (12340 asks for a row already let go too,
    // which against a realm answering every removal would repeat).
    const uint8_t status = data.status;
    const auto emit = [this, status](const std::string& playerName) {
    const std::vector<std::string> who = {playerName};
    const bool named = !playerName.empty();
    switch (status) {
        case kDbError:
        case kNotFound:     gameError(owner_, ErrTo::Chat, "ERR_FRIEND_NOT_FOUND", "Player not found."); break;
        case kListFull:     gameError(owner_, ErrTo::Chat, "ERR_FRIEND_LIST_FULL", "Your friends list is full."); break;
        case kOnline:
            if (named) gameError(owner_, ErrTo::Chat, "ERR_FRIEND_ONLINE_SS", "|Hplayer:%s|h[%s]|h has come online.",
                                 {playerName, playerName});
            break;
        case kOffline:      if (named) gameError(owner_, ErrTo::Chat, "ERR_FRIEND_OFFLINE_S", "%s has gone offline.", who); break;
        case kRemoved:      if (named) gameError(owner_, ErrTo::Chat, "ERR_FRIEND_REMOVED_S", "%s removed from friends list.", who); break;
        case kAddedOnline:
        case kAddedOffline: if (named) gameError(owner_, ErrTo::Chat, "ERR_FRIEND_ADDED_S", "%s added to friends.", who); break;
        case kAlready:      if (named) gameError(owner_, ErrTo::Chat, "ERR_FRIEND_ALREADY_S", "%s is already your friend.", who); break;
        case kSelf:         gameError(owner_, ErrTo::Chat, "ERR_FRIEND_SELF", "You can't put yourself on your friend list."); break;
        case kEnemy:        gameError(owner_, ErrTo::Chat, "ERR_FRIEND_WRONG_FACTION", "Friends must be part of your alliance."); break;
        case 0x0B:          gameError(owner_, ErrTo::Chat, "ERR_IGNORE_FULL", "You can't ignore any more players."); break;
        case 0x0C:          gameError(owner_, ErrTo::Chat, "ERR_IGNORE_SELF", "You can't ignore yourself."); break;
        case 0x0D:          gameError(owner_, ErrTo::Chat, "ERR_IGNORE_NOT_FOUND", "Player not found."); break;
        case 0x0E:          if (named) gameError(owner_, ErrTo::Chat, "ERR_IGNORE_ALREADY_S", "%s is already being ignored.", who); break;
        case 0x0F:          if (named) gameError(owner_, ErrTo::Chat, "ERR_IGNORE_ADDED_S", "%s is now being ignored.", who); break;
        case 0x10:          if (named) gameError(owner_, ErrTo::Chat, "ERR_IGNORE_REMOVED_S", "%s is no longer being ignored.", who); break;
        case 0x11:          gameError(owner_, ErrTo::Chat, "ERR_IGNORE_AMBIGUOUS", "That name is ambiguous, type more of the player's server name."); break;
        // The mute list's results that name nobody, at once (0x005216f0
        // 0x236 / 0x237 / 0x238 / 0x23c). Its named ones (0x15-0x17) are not
        // handled: the mute rows change only with SMSG_CONTACT_LIST here.
        case 0x12:          gameError(owner_, ErrTo::Chat, "ERR_VOICE_IGNORE_FULL", "You cannot mute any more players."); break;
        case 0x13:          gameError(owner_, ErrTo::Chat, "ERR_VOICE_IGNORE_SELF", "You can't mute yourself."); break;
        case 0x14:          gameError(owner_, ErrTo::Chat, "ERR_VOICE_IGNORE_NOT_FOUND", "Player not found."); break;
        case 0x18:          gameError(owner_, ErrTo::Chat, "ERR_VOICE_IGNORE_AMBIGUOUS", "That name is ambiguous, type more of the player's server name."); break;
        // 0x19 says nothing, 0x1a / 0x1b only update a row; any result past
        // them is ERR_FRIEND_ERROR (0x006b73a0's default, 0x005216f0(0x119)).
        default:
            if (status > 0x1B) gameError(owner_, ErrTo::Chat, "ERR_FRIEND_ERROR", "Unknown friend response from server.");
            break;
    }
    };
    const bool namesPlayer = status == kOnline || status == kOffline || status == kRemoved ||
                             status == kAddedOnline || status == kAddedOffline || status == kAlready ||
                             status == 0x0E || status == 0x0F || status == 0x10;
    if (!namesPlayer || !playerName.empty()) {
        raiseList();
        emit(playerName);
    } else {
        const uint64_t guid = data.guid;
        owner_.askNameThen(guid, "friend status " + std::to_string(status),
                           [this, guid, status, emit, raiseList](bool found, const std::string& name) {
            auto& contacts = owner_.contactsRef();
            const auto row = std::find_if(contacts.begin(), contacts.end(),
                                          [guid](const ContactEntry& e) { return e.guid == guid; });
            if (!found || name.empty()) {
                gameError(owner_, ErrTo::Chat, "ERR_FRIEND_ERROR", "Unknown friend response from server.");
                const bool ignoreResult = status == 0x0E || status == 0x0F || status == 0x10;
                const uint8_t bit = ignoreResult ? 0x2 : 0x1;
                if (row != contacts.end() && (row->flags & bit)) {
                    row->deleted |= bit;
                    if (owner_.getSocket()) {
                        auto packet = ignoreResult ? DelIgnorePacket::build(guid) : DelFriendPacket::build(guid);
                        owner_.getSocket()->send(packet);
                    }
                }
                raiseList();
            } else {
                const std::string& realm = owner_.getCachedPlayerRealm(guid);
                const std::string full = realm.empty() ? name : name + "-" + realm;
                if (row != contacts.end()) {
                    row->name = full;
                    if (row->isFriend()) owner_.friendsCacheRef()[full] = guid;
                    if (row->isIgnored()) owner_.ignoreCacheRef()[full] = guid;
                }
                raiseList();
                emit(full);
            }
        });
    }
}

void SocialHandler::handleRandomRoll(network::Packet& packet) {
    RandomRollData data;
    if (!RandomRollParser::parse(packet, data)) return;
    // 0x006e2e90 case 0x1fb: a roll of a player on the ignore list
    // (0x006b52e0) is not said.
    if (data.rollerGuid != 0 && owner_.ignoreListGuidsRef().count(data.rollerGuid) != 0) return;
    // RANDOM_ROLL_RESULT with the roller's name - the player's own too - the
    // number and the range, a system line (0x006e2e90, MSG_RANDOM_ROLL). A
    // roller whose name is not known yet is asked for and the line waits for
    // the answer (0x006cb990); it is dropped only when no name comes back.
    // This printed "You roll" / "Someone rolls" in English.
    const auto print = [this, data](const std::string& name) {
        owner_.addSystemChatMessage(interfaceFormat("RANDOM_ROLL_RESULT", "%s rolls %d (%d-%d)",
            {name, std::to_string(data.result), std::to_string(data.minRoll),
             std::to_string(data.maxRoll)}));
    };
    std::string rollerName = owner_.lookupName(data.rollerGuid);
    if (rollerName.empty() && data.rollerGuid == owner_.getPlayerGuid()) rollerName = ownName(owner_);
    if (!rollerName.empty()) {
        print(rollerName);
        return;
    }
    if (data.rollerGuid == 0) return;
    // Each roll waits on its own, as each of the client's carries its own
    // copy of the numbers: two from one stranger must both be said.
    static uint32_t rollWaits = 0;
    owner_.askNameThen(data.rollerGuid, "random roll " + std::to_string(++rollWaits),
                       [print](bool found, const std::string& name) {
                           if (found && !name.empty()) print(name);
                       });
}

// ============================================================
// Logout Handlers
// ============================================================

void SocialHandler::handleLogoutResponse(network::Packet& packet) {
    LogoutResponseData data;
    if (!LogoutResponseParser::parse(packet, data)) return;
    if (data.result == 0) {
        // No line: the countdown is the CAMP or QUIT popup below (0x006b08b0
        // fires PLAYER_CAMPING or PLAYER_QUITING and says nothing). This
        // printed "Logging out..." / "Logging out in 20 seconds...".
        logoutCountdown_ = data.instant ? 0.0f : 20.0f;
        if (owner_.addonEventCallbackRef()) {
            // Not PLAYER_LOGOUT: the client raises that only as the world is
            // taken down (0x00528f00), after the server says the character is
            // out (Application::unloadInterface).
            //
            // The timer the server just imposed, announced so the interface can
            // show it. UIParent answers PLAYER_CAMPING with the CAMP popup and
            // PLAYER_QUITING with QUIT, both of which count down and offer to
            // cancel - and it already answers LOGOUT_CANCEL by hiding them, so
            // half of this conversation was wired and the half that starts it
            // was not. Nothing could show the twenty seconds but a line of chat.
            //
            // Which of the two is the difference between /logout and /quit,
            // which this handler already keeps in exitAfterLogout_.
            if (!data.instant) {
                owner_.addonEventCallbackRef()(
                    exitAfterLogout_ ? "PLAYER_QUITING" : "PLAYER_CAMPING", {});
            }
        }
    } else {
        // The server said no: ERR_LOGOUT_FAILED (0x19a) and the pending flag
        // +0x2f59 cleared, nothing else (0x006b08b0) - for /logout and for
        // Quit / Exit Game / /quit alike, the client stays in the world. This
        // closed the program anyway on a refused Quit.
        const bool exiting = exitAfterLogout_;
        loggingOut_ = false; exitAfterLogout_ = false; logoutCountdown_ = 0.0f;
        if (exiting && mcp::gate::quitToolAsked()) {
            // Not the game's: the MCP server's quit tool ends the client even
            // in combat (its testers rely on that).
            LOG_WARNING("Logout refused, but the MCP quit tool asked - closing anyway");
            if (owner_.logoutCompleteCallbackRef()) owner_.logoutCompleteCallbackRef()(true);
        } else {
            gameError(owner_, ErrTo::Error, "ERR_LOGOUT_FAILED", "You can't logout now.");
        }
    }
}

void SocialHandler::handleLogoutComplete(network::Packet& /*packet*/) {
    // The countdown finishing is not the end of it: the server says when the
    // character is actually out of the world, and only then can the client leave -
    // to character select, or out of the game entirely for /quit and /exit.
    // Nothing said - the client leaves the world. This printed "Logout
    // complete." on the way out.
    const bool exiting = exitAfterLogout_;
    loggingOut_ = false; exitAfterLogout_ = false; logoutCountdown_ = 0.0f;
    // The quests' places go with the character (0x005e70d0).
    if (auto* quests = owner_.getQuestHandler()) quests->clearPois();
    owner_.clearLatestUpdatedStats();  // 0x005b4f00
    LOG_WARNING("Logout complete (exiting=", exiting ? "yes" : "no", ")");  // temporary: visible at default log level
    if (owner_.logoutCompleteCallbackRef()) owner_.logoutCompleteCallbackRef()(exiting);
}

// ============================================================
// Battleground Handlers
// ============================================================

// Nothing here is reset on entering a world, and that is the client's own
// behaviour rather than a shortcut taken here: the queue block (two records 0x40
// apart from 0x00bea4b8, plus the selected-slot marker at 0x00acd16c and the
// running-battle pair) is written in exactly two places: the registration
// function 0x0054e720, which zeroes all of it once at startup on the way past
// its FUN_006b0b80 opcode registrations, and the SMSG_BATTLEFIELD_STATUS handler
// 0x0054ae40, itself holding two clear branches - the whole-record zero at
// 00540000.c:8501-8517, and the running-battle pair alone at :8621-8626. No
// transfer or world-entry path touches it, because the realm re-sends every slot's status
// on a zone change and the empty record - the one whose two leading dwords are
// both zero - is what takes a slot's state with it, port-expiration stamp
// included (00540000.c:8501-8517). Leaving these standing across a zone change
// is therefore what the reference does with the same realm; clearing them here
// would answer "no queue" in the seconds between a transfer and the status that
// follows it.

void SocialHandler::handleBattlefieldStatus(network::Packet& packet) {
    BattlefieldStatusData status;
    if (!BattlefieldStatusPacket::parse(packet, status, isClassicLikeExpansion(),
                                        !isPreWotlk())) {
        return;
    }
    const uint32_t queueSlot = status.queueSlot;
    // 0x0054ae40 drops a status for any slot past the second.
    if (!isPreWotlk() && queueSlot > 1) return;
    bgJoinPendingType_ = 0;  // answered
    // One byte for the whole client, the last in-progress status's
    // (0x0054ae40 keeps it at 0x00bea54a).
    if (status.statusId == 3) battlefieldArenaFaction_ = status.arenaFaction;
    const uint8_t arenaType = status.arenaType;
    const uint32_t bgTypeId = status.bgTypeId;
    const uint32_t statusId = status.statusId;
    // 0x0054ae40: a place to join (0x30), a place in a queue (0x2f).
    if (statusId == 2) owner_.triggerTutorial(0x30);
    else if (statusId == 1) owner_.triggerTutorial(0x2f);

    // The name GetBattlefieldStatus answers with, from where 0x0054bc30 takes
    // it: the map's own (Map.dbc) once a place is offered or entered, and the
    // battleground's (BattlemasterList.dbc) while queued - both in the
    // client's language. This was an English table of its own, "2v2 Arena
    // (Nagrand Arena)" for an arena, which the interface showed as it was.
    std::string bgName;
    if ((statusId == 2 || statusId == 3) && status.mapId != 0) bgName = owner_.getMapName(status.mapId);
    if (bgName.empty())
        if (const GameHandler::BattlemasterEntry* bg = owner_.getBattlemasterInfo(bgTypeId)) bgName = bg->name;

    // An invitation with no timeout in it still has to count down from
    // something, and eighty seconds is what the server gives one.
    const uint32_t inviteTimeout =
        status.inviteTimeoutMs ? status.inviteTimeoutMs / 1000 : 80;
    const uint32_t avgWaitSec = status.avgWaitMs / 1000;
    const uint32_t timeInQueueSec = status.timeInQueueMs / 1000;

    // Server pushes SMSG_BATTLEFIELD_STATUS periodically (~30s ticks while queued)
    // and also for each queue slot at zone change / login. Only emit a chat line
    // when the slot's statusId actually transitions; otherwise the same "Queued
    // for X." or "Entered X." spams chat every tick.
    bool statusChanged = false;
    if (queueSlot < bgQueues_.size()) {
        uint32_t prevStatus = bgQueues_[queueSlot].statusId;
        bool wasInvite = (prevStatus == 2);
        statusChanged = (prevStatus != statusId) || (bgQueues_[queueSlot].bgTypeId != bgTypeId);
        bgQueues_[queueSlot].queueSlot = queueSlot;
        bgQueues_[queueSlot].header = status.header;
        bgQueues_[queueSlot].bgTypeId = bgTypeId;
        bgQueues_[queueSlot].arenaType = arenaType;
        bgQueues_[queueSlot].statusId = statusId;
        bgQueues_[queueSlot].bgName = bgName;
        bgQueues_[queueSlot].minLevel = status.minLevel;
        bgQueues_[queueSlot].maxLevel = status.maxLevel;
        bgQueues_[queueSlot].instanceId = status.instanceId;
        bgQueues_[queueSlot].isRated = status.isRated;
        // 0x0054ae40: a queued slot takes the average wait and stamps the
        // clock less the time waited (+0x2c, +0x30); any other state zeroes
        // both, so GetBattlefieldEstimatedWaitTime / GetBattlefieldTimeWaited
        // answer 0 once invited or inside.
        if (statusId == 1) {
            bgQueues_[queueSlot].avgWaitTimeSec = avgWaitSec;
            bgQueues_[queueSlot].timeInQueueSec = timeInQueueSec;
            bgQueues_[queueSlot].avgWaitTimeMs = status.avgWaitMs;
            bgQueues_[queueSlot].timeInQueueMs = status.timeInQueueMs;
            bgQueues_[queueSlot].queueTimeReceivedAt = std::chrono::steady_clock::now();
        } else {
            bgQueues_[queueSlot].avgWaitTimeSec = 0;
            bgQueues_[queueSlot].timeInQueueSec = 0;
            bgQueues_[queueSlot].avgWaitTimeMs = 0;
            bgQueues_[queueSlot].timeInQueueMs = 0;
            bgQueues_[queueSlot].queueTimeReceivedAt = {};
        }
        if (statusId == 2 && !wasInvite) { bgQueues_[queueSlot].inviteTimeout = inviteTimeout; bgQueues_[queueSlot].inviteReceivedTime = std::chrono::steady_clock::now(); }
        // The invitation's end as one absolute stamp per slot, which is how the
        // client holds it: the status handler writes `now + the length the packet
        // carries` for a queue that is invited (0x0054ae40, 00540000.c:8544-8548)
        // — on every status tick, not only on the way in — and zeroes the field
        // for every other state, and for an invitation whose length came as zero.
        // GetBattlefieldPortExpiration answers from nothing else.
        if (queueSlot < bgPortExpiry_.size()) {
            if (statusId == 2 && status.inviteTimeoutMs != 0)
                bgPortExpiry_[queueSlot] = std::chrono::steady_clock::now() +
                                           std::chrono::milliseconds(status.inviteTimeoutMs);
            else
                bgPortExpiry_[queueSlot] = {};
        }
    } else {
        statusChanged = true;
    }

    // The instance's own countdown and its own clock, both made off the two
    // dwords of a running status' tail and both rewritten on every tick of that
    // kind, exactly as the client does it: `clock + remaining` and
    // `clock - elapsed`, so the two timers it later reads are elapsed wall time
    // and not a value that only moves when the server says so
    // (0x0054ae40, 00540000.c:8560-8575). A dword of nought is no stamp at all,
    // which is how a battle with no end time answers nothing rather than
    // counting down from the clock's own reading.
    //
    // One pair for the whole client, with the slot that owns it remembered the
    // way 0x00acd16c does. Any status that is not a running battle zeroes the
    // pair whichever slot it is for, and lets go of the slot when it is the
    // owner's; an empty record, the zero the server sends when the player
    // leaves a queue, takes the battle's map with it as well, but only for the
    // owning slot. The map is the running status' own, kept at 0x00bea564 for
    // GetBattlefieldMapIconScale.
    if (statusId == 3) {
        battlefieldMapId_ = status.mapId;
        const auto now = std::chrono::steady_clock::now();
        battlefieldInstanceExpiry_ = status.instanceRemainingMs
            ? now + std::chrono::milliseconds(status.instanceRemainingMs)
            : std::chrono::steady_clock::time_point{};
        battlefieldInstanceStart_ = status.elapsedMs
            ? now - std::chrono::milliseconds(status.elapsedMs)
            : std::chrono::steady_clock::time_point{};
        battlefieldInstanceSlot_ = static_cast<int32_t>(queueSlot);
        // 0x0054ae40 :8615-8616: the scoreboard shows both sides again
        // (0x00acd170 = -1) and 0x0054aa30 runs - UPDATE_BATTLEFIELD_SCORE
        // unless names are still owed (0x00bea590) - before the
        // UPDATE_BATTLEFIELD_STATUS below.
        bgScoreFaction_ = -1;
        if (bgScorePending_ == 0 && owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("UPDATE_BATTLEFIELD_SCORE", {});
    } else if (statusId == 0) {
        if (battlefieldInstanceSlot_ == static_cast<int32_t>(queueSlot)) {
            battlefieldInstanceExpiry_ = {};
            battlefieldInstanceStart_  = {};
            battlefieldMapId_          = 0;
            battlefieldInstanceSlot_   = -1;
        }
    } else {
        battlefieldInstanceExpiry_ = {};
        battlefieldInstanceStart_  = {};
        if (battlefieldInstanceSlot_ == static_cast<int32_t>(queueSlot)) battlefieldInstanceSlot_ = -1;
    }

    // Said in the log only. The original answers a status with
    // UPDATE_BATTLEFIELD_STATUS and no line (0x0054ae40) - the queue icon and
    // the "enter battle" popup are the interface's. This printed "Queued for
    // X.", "X is ready!" and "Entered X." in English.
    if (statusChanged) {
        LOG_WARNING("Battleground queue ", queueSlot + 1, ": status ", statusId,
                    " for type ", bgTypeId, " (", bgName, "), average wait ",
                    avgWaitSec, " s, waited ", timeInQueueSec, " s");
    }
    // The argument is which queue changed, counted from one, not what it
    // changed to. battlefieldframe.lua takes it as the index and raises the
    // "enter battleground" prompt only for the queue it names - handed the
    // status, an invitation (2) to the first queue named the second, and the
    // prompt never came up however long the player had waited for it.
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("UPDATE_BATTLEFIELD_STATUS", {std::to_string(queueSlot + 1)});
}

int64_t SocialHandler::battlefieldInstanceExpirationMs() const {
    // `stamp - clock`, and nought once the stamp is behind the clock - the
    // client tests the difference's sign before it answers (0x00549c40), so a
    // battle that has already ended reads as no timer at all rather than as a
    // negative one the frame would print as "-1:-1".
    if (battlefieldInstanceExpiry_ == std::chrono::steady_clock::time_point{}) return 0;
    const auto now = std::chrono::steady_clock::now();
    if (now >= battlefieldInstanceExpiry_) return 0;
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        battlefieldInstanceExpiry_ - now).count();
}

int64_t SocialHandler::battlefieldInstanceRunTimeMs() const {
    // `clock - stamp`, which is the elapsed dword put back onto the clock when
    // the status arrived (0x00549cd0 reads DAT_00bea578). The scoreboard counts
    // this up on its own between status ticks, so a stale pair that only moves
    // with the packet would print a frozen run time.
    if (battlefieldInstanceStart_ == std::chrono::steady_clock::time_point{}) return 0;
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - battlefieldInstanceStart_).count();
}

int32_t SocialHandler::battlefieldPortExpirationSec(size_t slot) const {
    // The client's answer is `(stamp - clock) / 1000` in whole seconds, and zero
    // when the stamp is empty or already behind the clock (0x00549b80: the slot
    // must be 1 or 2 — its store is two records 0x40 apart from DAT_00bea4b8 —
    // and its +0x28 non-zero). WoWee keeps three slots for the older expansions'
    // FrameXML, so the bound is the array's own.
    if (slot >= bgPortExpiry_.size()) return 0;
    const auto& expiry = bgPortExpiry_[slot];
    if (expiry == std::chrono::steady_clock::time_point{}) return 0;
    const auto now = std::chrono::steady_clock::now();
    if (now >= expiry) return 0;
    return static_cast<int32_t>(std::chrono::duration_cast<std::chrono::seconds>(expiry - now).count());
}

void SocialHandler::handleBattlefieldList(network::Packet& packet) {
    AvailableBgInfo info;
    if (!isPreWotlk()) {
        // 0x0054e390. This read the type out of the battlemaster's guid and
        // everything after it from the wrong place, so the instance list the
        // panel offers was noise.
        BattlefieldListData data;
        if (!BattlefieldListParser::parse(packet, data)) return;
        info.bgTypeId = data.bgTypeId;
        info.minLevel = data.minLevel;
        info.maxLevel = data.maxLevel;
        info.instanceIds = data.instanceIds;
        lastBattlefieldList_ = data;   // 0x00bea53c onward: the list the panel shows
        LOG_INFO("SMSG_BATTLEFIELD_LIST: bgTypeId=", data.bgTypeId, " instances=", data.instanceIds.size(),
                 " battlemaster=0x", std::hex, data.battlemasterGuid, std::dec);
        bool updated = false;
        for (auto& existing : availableBgs_) { if (existing.bgTypeId == info.bgTypeId) { existing = std::move(info); updated = true; break; } }
        if (!updated) availableBgs_.push_back(std::move(info));
        // The window it opens, as the client picks it: the random
        // battleground from a battlemaster is NPC_PVPQUEUE_ANYWHERE, a list
        // asked for from elsewhere PVPQUEUE_ANYWHERE_SHOW, and otherwise the
        // battlemaster's own list - BATTLEFIELDS_SHOW, the battlemaster the
        // interaction object (0x005496d0).
        constexpr uint32_t kRandomBattleground = GameHandler::kRandomBattleground;
        const uint64_t lastBattlemaster = battlemasterGuid_;
        battlemasterGuid_ = data.battlemasterGuid;  // 0x00bea568
        if (data.bgTypeId == kRandomBattleground && data.battlemasterGuid != 0) {
            owner_.setInteractionObject(data.battlemasterGuid);
            owner_.fireAddonEvent("NPC_PVPQUEUE_ANYWHERE", {});
        } else if (data.fromWhere != 0) {
            owner_.fireAddonEvent("PVPQUEUE_ANYWHERE_SHOW", {});
        } else if (data.battlemasterGuid != 0) {
            owner_.setInteractionObject(data.battlemasterGuid);
            owner_.fireAddonEvent("BATTLEFIELDS_SHOW", {});
        } else {
            // 0x005496d0 with guid 0: BATTLEFIELDS_CLOSED, and the last
            // battlemaster let go where it is the interaction under way
            // (0x00518d50(.., 0): a creature says farewell), then the caller's
            // BATTLEFIELDS_SHOW.
            owner_.fireAddonEvent("BATTLEFIELDS_CLOSED", {});
            if (lastBattlemaster != 0 && owner_.getInteractionObject() == lastBattlemaster)
                owner_.setInteractionObject(0);
            owner_.fireAddonEvent("BATTLEFIELDS_SHOW", {});
        }
        return;
    }
    if (!packet.hasRemaining(5)) return;
    info.bgTypeId = packet.readUInt32();
    info.isRegistered = packet.readUInt8() != 0;
    if (isActiveExpansion("tbc")) { if (!packet.hasRemaining(1)) return; info.isHoliday = packet.readUInt8() != 0; }
    if (!packet.hasRemaining(4)) return;
    uint32_t count = std::min(packet.readUInt32(), 256u);
    info.instanceIds.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (!packet.hasRemaining(4)) break;
        info.instanceIds.push_back(packet.readUInt32());
    }
    bool updated = false;
    for (auto& existing : availableBgs_) { if (existing.bgTypeId == info.bgTypeId) { existing = std::move(info); updated = true; break; } }
    if (!updated) availableBgs_.push_back(std::move(info));
}

bool SocialHandler::hasPendingBgInvite() const {
    for (const auto& slot : bgQueues_) { if (slot.statusId == 2) return true; }
    return false;
}

// A slot's record as the answers about it carry it: 0x0054da10 and 0x0054c250
// write the eight bytes the status brought (0x0054ae40 keeps them whole) as
// one uint64. A status that came without them (pre-WotLK) is rebuilt from its
// parts with zeros where the realm's own bytes would be.
static void writeBgSlotRecord(network::Packet& pkt, const BgQueueSlot& slot) {
    if (slot.header != 0) { pkt.writeUInt64(slot.header); return; }
    pkt.writeUInt8(slot.arenaType); pkt.writeUInt8(0x00); pkt.writeUInt32(slot.bgTypeId);
    pkt.writeUInt16(0x0000);
}

void SocialHandler::acceptBattlefield(uint32_t queueSlot) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    const BgQueueSlot* slot = nullptr;
    if (queueSlot == 0xFFFFFFFF) { for (const auto& s : bgQueues_) { if (s.statusId == 2) { slot = &s; break; } } }
    else if (queueSlot < bgQueues_.size() && bgQueues_[queueSlot].statusId == 2) slot = &bgQueues_[queueSlot];
    // AcceptBattlefieldPort sends the answer and says nothing, and nothing
    // for want of an invitation either. These were English lines.
    if (!slot) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_BATTLEFIELD_PORT));
    writeBgSlotRecord(pkt, *slot);
    pkt.writeUInt8(1);
    owner_.getSocket()->send(pkt);
    // The slot is left as the realm last described it: 0x0054da10 changes
    // nothing of 0x00bea4b8 after sending, and the realm's next status says
    // what became of the answer.
}

// Leave the battleground the player is standing in, which is a different thing
// from declining an invitation to one - that is CMSG_BATTLEFIELD_PORT with a
// refusal, this is the player walking out of a match already joined.
// CMSG_BATTLEMASTER_JOIN: which battlemaster is being spoken to, which
// battleground, which instance of it, and whether the whole group is coming.
// An instance of zero means "first available", which is what the top row of
// the battlefield list is.
void SocialHandler::joinBattlefield(uint64_t battlemasterGuid, uint32_t bgTypeId,
                                    uint32_t instanceId, bool asGroup) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_BATTLEMASTER_JOIN));
    packet.writeUInt64(battlemasterGuid);
    packet.writeUInt32(bgTypeId);
    packet.writeUInt32(instanceId);
    packet.writeUInt8(asGroup ? 1 : 0);
    owner_.getSocket()->send(packet);
    bgJoinPendingType_ = bgTypeId;
    bgJoinWaitSec_ = 5.0f;
}

// 0x0054cc70, the arena branch: opcode 0x2ee + 0x6a, the battlemaster, the
// bracket as a byte where the battleground has its type and instance, then
// the group byte and the rated byte (T467: the arena join went out as a
// battleground's and the realm queued nothing).
void SocialHandler::joinArena(uint64_t battlemasterGuid, uint32_t bgTypeId, uint8_t bracket, bool asGroup,
                              bool rated) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_BATTLEMASTER_JOIN_ARENA));
    packet.writeUInt64(battlemasterGuid);
    packet.writeUInt8(bracket);
    packet.writeUInt8(asGroup ? 1 : 0);
    packet.writeUInt8(rated ? 1 : 0);
    owner_.getSocket()->send(packet);
    bgJoinPendingType_ = bgTypeId;
    bgJoinWaitSec_ = 5.0f;
}

// CMSG_BATTLEFIELD_LIST: ask which instances of one battleground are running.
// The reply is SMSG_BATTLEFIELD_LIST, which this client already handles - it
// just had no way to ask, because nothing reached the frame that asks.
void SocialHandler::requestBattlefieldList(uint32_t bgTypeId) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_BATTLEFIELD_LIST));
    packet.writeUInt32(bgTypeId);
    // WotLK added two bytes: where the request came from, and the player's
    // experience switch. Classic and TBC read the type id alone, and trailing
    // bytes there would be read as the next packet.
    //
    // The one asker is RequestBattlegroundInstanceInfo, the PvP panel's, and
    // 0x0054e5b0 sends 1 for it: "from anywhere". The reply then carries the
    // 1 back and raises PVPQUEUE_ANYWHERE_SHOW, which only refreshes the
    // panel (0x0054e390). This sent 0, the battlemaster's own, so the reply
    // came back with no battlemaster and raised BATTLEFIELDS_SHOW - and
    // PVPBattlegroundFrame asks on PLAYER_ENTERING_WORLD, so every login
    // opened the battlemaster's window for the first battleground,
    // Alterac Valley, with no battlemaster near.
    if (!isPreWotlk()) {
        packet.writeUInt8(1);  // fromWhere: the PvP panel
        // 0x0054e5b0: below PLAYER_FIELD_MAX_LEVEL, the player's
        // PLAYER_FLAGS bit 25 (experience turned off); at it, 0.
        uint8_t noXp = 0;
        const uint16_t levelField = fieldIndex(UF::UNIT_FIELD_LEVEL);
        const uint16_t flagsField = fieldIndex(UF::PLAYER_FLAGS);
        const uint32_t maxLevel = owner_.getPlayerMaxLevel();
        if (const auto self = owner_.getEntityManager().getEntity(owner_.getPlayerGuid());
            self && maxLevel != 0 && levelField != 0xFFFF && flagsField != 0xFFFF) {
            if (self->getField(levelField) < maxLevel)
                noXp = static_cast<uint8_t>((self->getField(flagsField) >> 25) & 1u);
        }
        packet.writeUInt8(noXp);
    }
    owner_.getSocket()->send(packet);
}

// CMSG_REPORT_PVP_AFK: this player is not participating. The reply,
// SMSG_REPORT_PVP_AFK_RESULT, was already handled - the request was the half
// that had no way to be sent.
void SocialHandler::reportPvpAfk(uint64_t playerGuid) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (playerGuid == 0) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_REPORT_PVP_AFK));
    pkt.writeUInt64(playerGuid);
    owner_.getSocket()->send(pkt);
    // 0x006d74b0: then, when the name cache knows the player, a system line
    // saying so.
    const std::string& name = owner_.lookupName(playerGuid);
    if (!name.empty()) {
        owner_.addSystemChatMessage(
            interfaceFormat("REPORT_PVP_AFK_SENT", "You have reported %s as AFK.", {name}));
    }
}

// LeaveBattlefield 0x0054c250: CMSG_LEAVE_BATTLEFIELD with the running
// battle's slot record (0x00acd16c's, as one uint64), or eight zero bytes when
// no battle runs. This sent the opcode alone; the realm reads the eight bytes
// and drops a short packet, so 'Leave Battleground' did nothing (T392).
void SocialHandler::leaveBattlefield() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_LEAVE_BATTLEFIELD));
    const int32_t at = battlefieldInstanceSlot_;
    if (at >= 0 && static_cast<size_t>(at) < bgQueues_.size()) writeBgSlotRecord(pkt, bgQueues_[at]);
    else pkt.writeUInt64(0);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::declineBattlefield(uint32_t queueSlot) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    const BgQueueSlot* slot = nullptr;
    if (queueSlot == 0xFFFFFFFF) { for (const auto& s : bgQueues_) { if (s.statusId == 2) { slot = &s; break; } } }
    // A named queue is left whether it has popped or is still waiting: the
    // server takes the same refusal for both.
    else if (queueSlot < bgQueues_.size() &&
             (bgQueues_[queueSlot].statusId == 1 || bgQueues_[queueSlot].statusId == 2))
        slot = &bgQueues_[queueSlot];
    // Silent, as declining or leaving a queue is in the original - this
    // printed "No battleground invitation pending.", "Battleground
    // invitation declined." and "Left the queue for X.".
    if (!slot) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_BATTLEFIELD_PORT));
    writeBgSlotRecord(pkt, *slot);
    pkt.writeUInt8(0);
    owner_.getSocket()->send(pkt);
    // 0x0054da10 keeps the slot (0x00bea4b8) as it is until the realm's
    // SMSG_BATTLEFIELD_STATUS drops it: clearing it here showed a queue as
    // left that the realm had not let go of (T407; the queue popped later).
    // The one thing a refusal does at once is close the battlemaster's list
    // when it shows the same battleground (slot +0x10 == 0x00bea53c:
    // BATTLEFIELDS_CLOSED, event 0x19c).
    if (lastBattlefieldList_.bgTypeId != 0 && slot->bgTypeId == lastBattlefieldList_.bgTypeId)
        owner_.fireAddonEvent("BATTLEFIELDS_CLOSED", {});
}

// RequestBattlefieldScoreData (Lua 0x0054dca0 -> 0x0054ce30): MSG_PVP_LOG_DATA
// at most once in 5000 ms (0x00bea584 = now + 5000). The first call after a
// world entry (0x0054ca50 zeroes 0x00bea584) always sends; later ones only
// while the last log named no winner (0x00bea588, 0x0054d280) and the running
// battle's map is not an arena (0x00bea570, Map.dbc InstanceType 4). Not tied
// to being in a battle: 0x0054cf60, which this was taken for, is the
// MSG_BATTLEGROUND_PLAYER_POSITIONS request. The scoreboard calls it from
// OnUpdate, every frame (T390: the throttle).
void SocialHandler::requestPvpLog() {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    const auto now = core::steadyNow();
    if (pvpLogNextAllowed_ != std::chrono::steady_clock::time_point{}) {
        if (bgScoreboard_.hasWinner) return;
        if (battlefieldMapId_ != 0 && owner_.mapInstanceType(battlefieldMapId_) == 4) return;
        if (now < pvpLogNextAllowed_) return;
    }
    network::Packet pkt(wireOpcode(Opcode::MSG_PVP_LOG_DATA));
    owner_.getSocket()->send(pkt);
    pvpLogNextAllowed_ = now + std::chrono::milliseconds(5000);
}

// ============================================================
// Instance Handlers
// ============================================================

void SocialHandler::handleRaidInstanceInfo(network::Packet& packet) {
    const bool isTbc = isActiveExpansion("tbc");
    const bool isClassic = isClassicLikeExpansion();
    const bool useTbcFormat = isTbc || isClassic;
    instanceLockouts_.clear();
    if (!useTbcFormat) {
        // 0x00501030: map, difficulty, the u64 instance id, locked, extended,
        // then the u32 seconds left. This took the instance id for the reset
        // time and left the seconds unread, so every save after the first
        // was read four bytes out and each reset was an instance id.
        std::vector<RaidInstanceSave> saves;
        RaidInstanceInfoParser::parse(packet, saves);
        const auto now = static_cast<uint64_t>(std::time(nullptr));
        instanceLockouts_.reserve(saves.size());
        for (const RaidInstanceSave& save : saves) {
            InstanceLockout lo;
            lo.mapId = save.mapId;
            lo.difficulty = save.difficulty;
            lo.instanceId = save.instanceId;
            lo.resetTime = now + save.resetSeconds;
            lo.locked = save.locked;
            lo.extended = save.extended;
            instanceLockouts_.push_back(lo);
        }
        // UPDATE_INSTANCE_INFO (event 0x1de): the saves, and what the minimap's
        // difficulty flag rereads GetInstanceInfo on.
        owner_.fireAddonEvent("UPDATE_INSTANCE_INFO", {});
        return;
    }
    if (!packet.hasRemaining(4)) return;
    uint32_t count = packet.readUInt32();
    instanceLockouts_.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (packet.getRemainingSize() < 13) break;
        InstanceLockout lo;
        lo.mapId = packet.readUInt32(); lo.difficulty = packet.readUInt32();
        lo.resetTime = packet.readUInt32(); lo.locked = packet.readUInt8() != 0; lo.extended = false;
        instanceLockouts_.push_back(lo);
    }
}

// SMSG_INSTANCE_DIFFICULTY (0x00526530 case 0x33b): the instance's difficulty
// (0xbd0894) and the player's (0xbd1980), stored and nothing said - the
// dungeon difficulty the player has chosen is apart from it.
void SocialHandler::handleInstanceDifficulty(network::Packet& packet) {
    if (!packet.hasRemaining(4)) return;
    instanceDifficulty_ = packet.readUInt32();
    if (packet.hasRemaining(4)) owner_.playerDifficultyRef() = packet.readUInt32();
}

// 0x005138d0: the party's dungeon difficulty with a first party slot filled
// (0xbd1948) and no raid roster held (0xbeb608), else the player's own.
bool SocialHandler::inDungeonParty() const {
    return !raidRosterHeld_ && !partySlotsOf(partyData, owner_.getPlayerGuid()).empty();
}

SocialHandler::DifficultiesInForce SocialHandler::difficultiesInForce() const {
    return {dungeonDifficulty_.effective(inDungeonParty()), raidDifficulty_.effective(raidDifficultyFromGroup())};
}

// 0x005248e0(dungeonBefore, raidBefore), from the group list (0x006d8870
// :7144) and the party emptier 0x0052d6e0(1) (:10378): the raid line
// (0x00524780) when the raid difficulty in force changed, then the dungeon
// line (0x00524720) when the dungeon difficulty in force changed.
void SocialHandler::sayDifficultyChanges(DifficultiesInForce before) {
    const DifficultiesInForce now = difficultiesInForce();
    if (before.raid != now.raid) sayRaidDifficulty();
    if (before.dungeon != now.dungeon) sayDungeonDifficulty();
}

// MSG_SET_DUNGEON_DIFFICULTY (0x00526530 case 0x329): the difficulty, whether
// it is the player's own and whether it is the party's, as 0x00525530 keeps
// them; said when the one in force changed (0x00524720).
void SocialHandler::handleSetDungeonDifficulty(network::Packet& packet) {
    if (!packet.hasRemaining(4)) return;
    const uint32_t difficulty = packet.readUInt32();
    // TBC and Classic send the one word.
    const bool own = packet.hasRemaining(4) ? packet.readUInt32() != 0 : true;
    const bool group = packet.hasRemaining(4) ? packet.readUInt32() != 0 : false;
    if (difficulty_change::applyDungeonDifficulty(dungeonDifficulty_, difficulty, own, group, inDungeonParty()))
        sayDungeonDifficulty();
}

void SocialHandler::sayDungeonDifficulty() {
    const std::string key = "DUNGEON_DIFFICULTY" + std::to_string(dungeonDifficulty_.effective(inDungeonParty()) + 1);
    gameError(owner_, ErrTo::Chat, "ERR_DUNGEON_DIFFICULTY_CHANGED_S", "Dungeon difficulty set to %s.",
              {interfaceString(key.c_str(), key.c_str())});
}

bool SocialHandler::setDungeonDifficulty(uint32_t difficulty) {
    if (difficulty > 1) return false;
    // A party's or a raid's: only its leader sets it (ERR_NOT_LEADER, 0x54).
    const bool grouped = !partyData.isEmpty();
    if (grouped && partyData.leaderGuid != owner_.getPlayerGuid()) {
        gameError(owner_, ErrTo::Chat, "ERR_NOT_LEADER", "You are not the party leader.", {});
        return false;
    }
    const uint32_t before = dungeonDifficulty_.effective(inDungeonParty());
    dungeonDifficulty_.personal = difficulty;
    dungeonDifficulty_.group = difficulty;
    if (before != difficulty) sayDungeonDifficulty();
    sendSetDifficulty(difficulty, false);
    return true;
}

// SetRaidDifficulty (0x005261a0): 0 to 3. A group's leader only
// (ERR_NOT_LEADER, 0x54); the setting is applied here as the player's own and
// the group's (0x005255a0 with 1, 1) before the server is told.
bool SocialHandler::setRaidDifficulty(uint32_t difficulty) {
    if (difficulty > 3) return false;
    if (!partyData.isEmpty() && partyData.leaderGuid != owner_.getPlayerGuid()) {
        gameError(owner_, ErrTo::Chat, "ERR_NOT_LEADER", "You are not the party leader.", {});
        return false;
    }
    applyRaidDifficulty(difficulty, true, true);
    sendSetDifficulty(difficulty, true);
    return true;
}

// MSG_SET_RAID_DIFFICULTY (0x00526530 case 0x4eb): the difficulty, whether it
// is the player's own and whether it is the group's - AzerothCore's
// SendRaidDifficulty writes 1 and IsInGroup for the two. Stored as 0x005255a0
// stores it, and said as 0x00524780 says it where the one in force changed.
void SocialHandler::handleSetRaidDifficulty(network::Packet& packet) {
    if (!packet.hasRemaining(12)) return;
    const uint32_t difficulty = packet.readUInt32();
    const bool own = packet.readUInt32() != 0;
    const bool group = packet.readUInt32() != 0;
    applyRaidDifficulty(difficulty, own, group);
}

// 0x005255a0: the difficulty stored, the player's own and/or the group's, and
// said where the one in force changed.
void SocialHandler::applyRaidDifficulty(uint32_t difficulty, bool own, bool group) {
    // The group's is in force with a raid roster held (0x00513900), not in
    // a party: a party's leader's raid setting leaves the members' own.
    const bool fromGroup = raidDifficultyFromGroup();
    const bool dynamicMap = owner_.isDynamicDifficultyMap();
    const auto applied =
        difficulty_change::applyRaidDifficulty(raidDifficulty_, difficulty, own, group, dynamicMap, fromGroup);
    if (applied.askPlayer) owner_.changePlayerDifficulty(*applied.askPlayer);
    if (applied.changed) sayRaidDifficulty();
}

void SocialHandler::sayRaidDifficulty() {
    const bool dynamicMap = owner_.isDynamicDifficultyMap();
    const std::string raidKey =
        "RAID_DIFFICULTY" + std::to_string(raidDifficulty_.effective(raidDifficultyFromGroup()) + 1);
    const std::string raidWords = interfaceString(raidKey.c_str(), raidKey.c_str());
    switch (difficulty_change::raidChangeWords(dynamicMap, owner_.currentMapInstanceType())) {
        case difficulty_change::RaidChangeWords::Lockout: {
            gameError(owner_, ErrTo::Chat, "ERR_RAID_LOCKOUT_CHANGED_S", "Raid Lockout set to %s.", {raidWords});
            const std::string playerKey = "PLAYER_DIFFICULTY" + std::to_string(owner_.playerDifficultyRef() + 1);
            gameError(owner_, ErrTo::Chat, "ERR_PLAYER_DIFFICULTY_CHANGED_S", "Difficulty set to %s.",
                      {interfaceString(playerKey.c_str(), playerKey.c_str())});
            break;
        }
        case difficulty_change::RaidChangeWords::MapDifficulty: {
            // The instance's own row (0x00634950 with 0xbd0894); the client
            // reads it unchecked, and a raid with no row says the difficulty
            // instead of failing.
            std::string words = owner_.savedInstanceDifficultyName(owner_.getCurrentMapId(), instanceDifficulty_);
            if (words.empty()) words = raidWords;
            gameError(owner_, ErrTo::Chat, "ERR_RAID_DIFFICULTY_CHANGED_S", "Raid Difficulty set to %s.", {words});
            break;
        }
        case difficulty_change::RaidChangeWords::RaidDifficulty:
            gameError(owner_, ErrTo::Chat, "ERR_RAID_DIFFICULTY_CHANGED_S", "Raid Difficulty set to %s.",
                      {raidWords});
            break;
    }
}

// ============================================================
// LFG Handlers
// ============================================================

/// A dungeon finder sound, by SoundEntries id, as 0x0055bdc0 plays them
/// through 0x004c8fc0.
void SocialHandler::playLfgSound(uint32_t soundId) {
    if (soundId == 0) return;
    if (auto* ac = owner_.services().audioCoordinator)
        if (auto* sfx = ac->getUiSoundManager()) sfx->playById(soundId);
}

void SocialHandler::handleLfgJoinResult(network::Packet& packet) {
    // Two uint32s, not two bytes. Reading a byte each left the result right by
    // accident - every value in that enum fits in one - and the state wrong
    // always: it came from the second byte of the result, which is zero. So a
    // queue joined successfully set the state to None, and the dungeon finder
    // never knew it was in a queue.
    if (!packet.hasRemaining(8)) return;
    const uint32_t result = packet.readUInt32();
    const uint32_t state  = packet.readUInt32();
    // Result 6, a party member not meeting the requirements, carries the
    // party's locks behind the two, read in place of whatever the party held
    // as SMSG_LFG_PARTY_INFO's are (0x0055ae20, 0x0055b080) - without its
    // events.
    if (result == 6) {
        parseLfgPartyLocks(packet, lfgPartyLocks_);
        lfgPartyLocksReceived_ = true;
    }
    packet.skipAll();
    // A join is said by the queue update that follows it (ERR_LFG_JOINED_QUEUE)
    // and a refusal here, as 0x0055bdc0 picks it from its table at
    // 0x00acdda8 - system lines but for ERR_LFG_CANT_USE_DUNGEONS on screen,
    // and a failed role check named by its reason. These were English
    // ("Dungeon Finder: ..."), refusals said twice.
    //
    // Nothing else: case 0x364 keeps no queue state from it and raises no
    // event - the queue update that follows says what changed (LFG_UPDATE).
    // This took the second uint32 for the queue state, which a join that
    // succeeded sends as 0, so every join set it to None.
    if (result == 1 && state == 3) {
        gameError(owner_, ErrTo::Chat, "ERR_LFG_ROLE_CHECK_FAILED_TIMEOUT", "The Role Check has failed because a group member did not respond.");
    } else if (result == 1 && state == 4) {
        gameError(owner_, ErrTo::Chat, "ERR_LFG_ROLE_CHECK_FAILED_NOT_VIABLE", "The Role Check has failed because your group is not viable.");
    } else {
        switch (result) {
            case 1: case 18:
                    gameError(owner_, ErrTo::Chat, "ERR_LFG_ROLE_CHECK_FAILED", "The Role Check has failed."); break;
            case 2: gameError(owner_, ErrTo::Chat, "ERR_LFG_GROUP_FULL", "Your group is already full."); break;
            case 4: gameError(owner_, ErrTo::Chat, "ERR_LFG_NO_LFG_OBJECT", "Internal LFG Error."); break;
            case 5: gameError(owner_, ErrTo::Chat, "ERR_LFG_NO_SLOTS_PLAYER", "You do not meet the requirements for the chosen dungeons."); break;
            case 6: gameError(owner_, ErrTo::Chat, "ERR_LFG_NO_SLOTS_PARTY", "One or more party members do not meet the requirements for the chosen dungeons."); break;
            case 7: gameError(owner_, ErrTo::Chat, "ERR_LFG_MISMATCHED_SLOTS", "You cannot mix dungeons, raids, and random when picking dungeons."); break;
            case 8: gameError(owner_, ErrTo::Chat, "ERR_LFG_PARTY_PLAYERS_FROM_DIFFERENT_REALMS", "The dungeon you chose does not support players from multiple realms."); break;
            case 9: gameError(owner_, ErrTo::Chat, "ERR_LFG_MEMBERS_NOT_PRESENT", "One or more party members are pending invites or disconnected."); break;
            case 10: gameError(owner_, ErrTo::Chat, "ERR_LFG_GET_INFO_TIMEOUT", "Could not retrieve information about some party members."); break;
            case 11: gameError(owner_, ErrTo::Chat, "ERR_LFG_INVALID_SLOT", "One or more dungeons was not valid."); break;
            case 12: gameError(owner_, ErrTo::Chat, "ERR_LFG_DESERTER_PLAYER", "You can not queue for dungeons until your deserter debuff wears off."); break;
            case 13: gameError(owner_, ErrTo::Chat, "ERR_LFG_DESERTER_PARTY", "One or more party members has a deserter debuff."); break;
            case 14: gameError(owner_, ErrTo::Chat, "ERR_LFG_RANDOM_COOLDOWN_PLAYER", "You can not queue for random dungeons while on random dungeon cooldown."); break;
            case 15: gameError(owner_, ErrTo::Chat, "ERR_LFG_RANDOM_COOLDOWN_PARTY", "One or more party members are on random dungeon cooldown."); break;
            case 16: gameError(owner_, ErrTo::Chat, "ERR_LFG_TOO_MANY_MEMBERS", "You have too many group members to queue for that."); break;
            case 17: gameError(owner_, ErrTo::Error, "ERR_LFG_CANT_USE_DUNGEONS", "You cannot queue for a dungeon or raid while using battlegrounds or arenas."); break;
            default: break;
        }
    }
}

// SMSG_LFG_PLAYER_INFO - what the random dungeons pay out, and what this
// character is not allowed to queue for.
//
// The reward block is kept per random dungeon (the GetLFGDungeonReward*
// calls read it) and walked whole, because the locks are behind it and its
// length depends on how many items each random dungeon rewards.
void SocialHandler::handleLfgPlayerInfo(network::Packet& packet) {
    if (!packet.hasRemaining(1)) { packet.skipAll(); return; }
    const uint8_t randomCount = packet.readUInt8();
    lfgRewards_.clear();
    for (uint8_t i = 0; i < randomCount; ++i) {
        if (!packet.hasRemaining(4 + 1 + 4 * 4 + 1)) { packet.skipAll(); return; }
        LfgReward r;
        // Case 0x36f of 0x0055bdc0: the entry (type in the high byte, the
        // record's key), done, then money, xp, var money, var xp into record
        // +0x14 / +0x18 / +0x1c / +0x20 - all four kept, as
        // GetLFGDungeonRewards answers them (0x00557aa0).
        r.entry         = packet.readUInt32();
        r.dungeonId     = r.entry & 0x00FFFFFFu;
        r.done          = packet.readUInt8() != 0;
        r.money         = packet.readUInt32();
        r.experience    = packet.readUInt32();
        r.moneyVar      = packet.readUInt32();
        r.experienceVar = packet.readUInt32();
        const uint8_t items = packet.readUInt8();
        for (uint8_t j = 0; j < items; ++j) {
            if (!packet.hasRemaining(12)) { packet.skipAll(); return; }
            LfgRewardItem item;
            item.itemId        = packet.readUInt32();
            item.displayInfoId = packet.readUInt32();
            item.count         = packet.readUInt32();
            r.items.push_back(item);
        }
        lfgRewards_.push_back(std::move(r));
    }

    if (!packet.hasRemaining(4)) { packet.skipAll(); return; }
    const uint32_t lockCount = packet.readUInt32();
    lfgLocks_.clear();
    for (uint32_t i = 0; i < lockCount && packet.hasRemaining(8); ++i) {
        // The entry packs the dungeon and its type; the list is keyed by the
        // dungeon alone, which is what the interface asks with.
        const uint32_t entry = packet.readUInt32();
        const uint32_t status = packet.readUInt32();
        lfgLocks_[entry & 0x00FFFFFFu] = status;
    }
    packet.skipAll();
    lfgPlayerLocksReceived_ = true;

    LOG_INFO("SMSG_LFG_PLAYER_INFO: ", randomCount, " random dungeons, ",
             lfgLocks_.size(), " locked");
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("LFG_LOCK_INFO_RECEIVED", {});
        owner_.addonEventCallbackRef()("LFG_UPDATE_RANDOM_INFO", {});
    }
}

// SMSG_LFG_PARTY_INFO - what each party member may not queue for. Skipped
// until now; 0x0055bdc0 (case 0x372, 0x0055b080) reads a count, then per
// member a guid and the same lock list SMSG_LFG_PLAYER_INFO ends with, and
// raises the two events that one does.
void SocialHandler::handleLfgPartyInfo(network::Packet& packet) {
    // In packet order, which is the order GetLFDLockInfo counts members in.
    parseLfgPartyLocks(packet, lfgPartyLocks_);
    lfgPartyLocksReceived_ = true;
    packet.skipAll();
    owner_.fireAddonEvent("LFG_LOCK_INFO_RECEIVED");
    owner_.fireAddonEvent("LFG_UPDATE_RANDOM_INFO");
}

void SocialHandler::handleLfgQueueStatus(network::Packet& packet) {
    // Thirty-one bytes: dungeon, five wait times, three one-byte "needed"
    // counts, and the time queued (0x0055bdc0 case 0x365).
    if (!packet.hasRemaining(31)) return;
    lfgQueueStatusDungeon_ = packet.readUInt32();          // 0x00beaa28
    lfgDungeonId_ = lfgQueueStatusDungeon_;
    // The first wait is the player's own (0x00beaa2c, GetLFGQueueStats' 12th
    // value), the second the average (0x00beaa30, its 8th, and the "Wait" of
    // the client's LFGMessage line). They were read the other way round.
    lfgMyWaitSec_  = static_cast<int32_t>(packet.readUInt32());
    lfgAvgWaitSec_ = static_cast<int32_t>(packet.readUInt32());
    lfgWaitTank_   = static_cast<int32_t>(packet.readUInt32());
    lfgWaitHealer_ = static_cast<int32_t>(packet.readUInt32());
    lfgWaitDps_    = static_cast<int32_t>(packet.readUInt32());
    lfgNeedTank_   = packet.readUInt8();
    lfgNeedHealer_ = packet.readUInt8();
    lfgNeedDps_    = packet.readUInt8();
    // Nobody needed at all reads as one damage dealer needed.
    if (lfgNeedTank_ == 0 && lfgNeedHealer_ == 0 && lfgNeedDps_ == 0) lfgNeedDps_ = 1;
    // Seconds already waited. 12340 turns them into a moment on the GetTime
    // clock when the packet comes (0x00beaa48 = now - seconds * 1000), so the
    // queue timer counts on between packets.
    lfgQueuedSeconds_ = packet.readUInt32();
    lfgQueuedSince_ = core::appTimeSeconds() - static_cast<double>(lfgQueuedSeconds_);
    // The queue state is not touched here and LFG_QUEUE_STATUS_UPDATE is the
    // only event (T418): LFG_UPDATE comes from SMSG_LFG_UPDATE_PLAYER/PARTY
    // and SMSG_LFG_DISABLED alone. WoWee had set the state to queued and
    // raised LFG_UPDATE on every status, every few seconds while queued.
    owner_.fireAddonEvent("LFG_QUEUE_STATUS_UPDATE");
}

namespace {

// 3.3.5 LfgProposalState. Nought is the proposal arriving, not the proposal
// failing: the three were read one place along, so the packet that offers the
// group announced "Group proposal failed" and closed the dialog before it was
// ever shown, and the one that says everyone accepted announced the offer.
// Reported as a group found and then a proposal failed, which is those two
// lines in the order the server sends them.
enum : uint32_t {
    kProposalInitiating = 0,
    kProposalFailed     = 1,
    kProposalSuccess    = 2,
};

}  // namespace

void SocialHandler::handleLfgProposalUpdate(network::Packet& packet) {
    // dungeon(4), state(1), id(4), encounters(4), silent(1), size(1), and a
    // row per member - see parseLfgProposal. This once read three uint32s for
    // the header, so the state came out of the id's bytes.
    LfgProposal proposal;
    if (!parseLfgProposal(packet, proposal)) return;
    packet.skipAll();

    // The entry packs the dungeon and its type, the same way
    // LFGDungeonData::Entry builds it.
    const uint32_t dungeonId = proposal.dungeonEntry & 0x00FFFFFFu;
    lfgProposalMembers_.clear();
    for (const auto& r : proposal.members) {
        LfgProposalMember m;
        m.role = r.roles;
        m.isSelf = r.isSelf;
        m.inDungeon = r.inDungeon;
        m.sameGroup = r.sameGroup;
        m.answered = r.answered;
        m.accepted = r.accepted;
        lfgProposalMembers_.push_back(m);
    }
    lfgDungeonId_ = dungeonId;
    lfgProposalId_ = proposal.id;
    // The proposal's own copy of both, which is what the boss tooltip under the
    // ready dialog reads: 0x00bea980 and 0x00bea98c, written here and cleared
    // with the proposal. lfgDungeonId_ says which dungeon the player is queued
    // for, which is a different question whenever a role check or a queue
    // update has spoken since.
    lfgProposalDungeonId_ = dungeonId;
    lfgProposalEncountersDone_ = proposal.encountersDone;
    // Held until a decline below or a queue update ends it (0x0055bdc0,
    // cases 0x361, 0x367, 0x368).
    lfgProposalValid_ = proposal.dungeonEntry != 0;
    switch (proposal.state) {
        case kProposalInitiating: lfgState_ = LfgState::Proposal;  break;
        case kProposalFailed:     lfgState_ = LfgState::Queued;    break;
        case kProposalSuccess:    lfgState_ = LfgState::InDungeon; break;
        default: break;
    }
    // The state itself announces nothing: LFG_PROPOSAL_FAILED and _SUCCEEDED
    // come from the queue update that ends the proposal (applyLfgUpdate),
    // and from here only on a decline. This fired them off the state, which
    // the client never looks at.
    const LfgProposalOutcome outcome = decideLfgProposal(proposal, shownProposalId_);
    owner_.fireAddonEvent("LFG_PROPOSAL_UPDATE");
    if (outcome.show) owner_.fireAddonEvent("LFG_PROPOSAL_SHOW");
    playLfgSound(outcome.sound);
    if (outcome.declinedLine) {
        if (std::string_view(outcome.declinedLine) == "ERR_LFG_PROPOSAL_DECLINED_PARTY")
            gameError(owner_, ErrTo::Chat, "ERR_LFG_PROPOSAL_DECLINED_PARTY", "A member of your group has declined the proposal.");
        else
            gameError(owner_, ErrTo::Chat, "ERR_LFG_PROPOSAL_DECLINED_SELF", "You have declined the group invitation.");
    }
    if (outcome.failed) {
        clearLfgProposal();
        owner_.fireAddonEvent("LFG_PROPOSAL_FAILED");
    }
}

void SocialHandler::leaveLfgGroup() {
    // 0x0055b120, as the player leaves the group (0x006cbec0, command 2):
    // the party's locks are forgotten (0x0055ae20 on 0x00acdc08); a role check
    // still beginning (0x00beaa4c == 2) is dropped with its dungeons and
    // members and LFG_ROLE_CHECK_HIDE; a proposal held (0x00bea980) is dropped
    // with LFG_PROPOSAL_FAILED. Nothing is said for either that is not there.
    lfgPartyLocks_.clear();
    lfgPartyLocksReceived_ = false;
    if (lfgState_ == LfgState::RoleCheck) {
        lfgState_ = LfgState::None;
        lfgRoleCheckDungeons_.clear();
        lfgRoleCheckMembers_ = 0;
        lfgRoleCheckMemberList_.clear();
        owner_.fireAddonEvent("LFG_ROLE_CHECK_HIDE");
    }
    if (lfgProposalValid_) {
        clearLfgProposal();
        owner_.fireAddonEvent("LFG_PROPOSAL_FAILED");
    }
}

void SocialHandler::clearLfgProposal() {
    lfgProposalValid_ = false;
    lfgProposalId_ = 0;
    // The whole proposal block goes, mask and dungeon with it (0x0055bdc0 clears
    // 0x00bea980 through 0x00bea990 together, and 0x0055d440 does the same on
    // the way out) - otherwise a boss list outlives the offer it belonged to.
    lfgProposalDungeonId_ = 0;
    lfgProposalEncountersDone_ = 0;
    lfgProposalMembers_.clear();
}

void SocialHandler::handleLfgRoleCheckUpdate(network::Packet& packet) {
    // state is the uint32; the uint8 after it says whether the check is only
    // starting. This read the state and threw it away, then took the starting
    // flag for the state - so the branches below ran on 0 or 1 and never saw
    // the values they test for.
    if (!packet.hasRemaining(6)) return;
    const uint32_t roleCheckState = packet.readUInt32();
    const bool initiating = packet.readUInt8() != 0;

    // The dungeons being checked for, and how many are in the group. Both were
    // stopped at: the count was read and the list behind it left on the wire.
    //
    // That is not merely a blank. GetLFGRoleUpdate answered nil for the slot
    // count, and the popup's own tooltip opens with `if ( slots <= 1 )` -
    // comparing nil to a number, which raises. Hovering the role-check popup
    // took the file down.
    //
    // Each dungeon arrives as its LFGDungeons entry, which packs the type into
    // the top byte the same way the queue list does above.
    lfgRoleCheckDungeons_.clear();
    const uint8_t dungeonCount = packet.readUInt8();
    for (uint8_t i = 0; i < dungeonCount && packet.hasRemaining(4); ++i) {
        const uint32_t entry = packet.readUInt32();
        lfgRoleCheckDungeons_.push_back({.dungeonId = entry & 0x00FFFFFFu,
                                         .typeId = static_cast<uint8_t>((entry >> 24) & 0xFFu)});
    }
    lfgRoleCheckMembers_ = packet.hasRemaining(1) ? packet.readUInt8() : 0;
    // Each member: guid, whether they have chosen, their roles and level.
    // The popup is for a player who has not chosen yet (0x0055bdc0, case
    // 0x363) - the server restates the check as each member picks, and
    // showing it whatever the player's own answer raised it again over a
    // choice already made. The first member stands in when the player is
    // not listed, as there.
    bool selfChosen = false;
    lfgRoleCheckMemberList_.clear();
    for (uint8_t i = 0; i < lfgRoleCheckMembers_ && packet.hasRemaining(14); ++i) {
        LfgRoleCheckMember m;
        m.guid = packet.readUInt64();
        m.chosen = packet.readUInt8() != 0;
        m.roles = packet.readUInt32();
        m.level = packet.readUInt8();
        if (i == 0 || m.guid == owner_.getPlayerGuid()) selfChosen = m.chosen;
        // Kept for GetLFGRoleUpdateMember (0x00554750, the list at 0x00beaa68).
        lfgRoleCheckMemberList_.push_back(m);
    }

    if (roleCheckState == 1) lfgState_ = LfgState::Queued;
    else if (roleCheckState == 3) lfgState_ = LfgState::None;
    else if (roleCheckState == 2) lfgState_ = LfgState::RoleCheck;
    // ERR_LFG_ROLE_CHECK_INITIATED when the check starts and
    // ERR_LFG_ROLE_CHECK_ABORTED for state 5, system lines (0x0055bdc0); a
    // failed check is said by the join result. These were English, the
    // missing-role one on screen as well.
    //
    // LFG_DungeonReady with the check starting; LFG_Denied when it ends
    // aborted (5) or with someone choosing no role (6) - not when the popup
    // is shown instead.
    if (initiating) {
        gameError(owner_, ErrTo::Chat, "ERR_LFG_ROLE_CHECK_INITIATED", "A role check has been initiated. Your group will be queued when all members have selected a role.");
        playLfgSound(lfg_sound::kDungeonReady);
        // Then, still in case 0x363, LFG_ROLE_CHECK_ROLE_CHOSEN (0x1fe) for each
        // member who has chosen already - the one who queued the group - with
        // the name from the name cache (0x0067d770, none: nothing) and the
        // tank / healer / damage bits 1, 2, 3. The role-check window learns
        // the leader's choice from this alone.
        if (owner_.addonEventCallbackRef()) {
            for (const auto& m : lfgRoleCheckMemberList_) {
                if (!m.chosen) continue;
                const std::string name = owner_.lookupName(m.guid);
                if (name.empty()) continue;
                owner_.addonEventCallbackRef()("LFG_ROLE_CHECK_ROLE_CHOSEN", {
                    name,
                    eventBool((m.roles & 0x02) != 0),
                    eventBool((m.roles & 0x04) != 0),
                    eventBool((m.roles & 0x08) != 0)
                });
            }
        }
    }
    constexpr uint32_t kRoleCheckBeginning = 2;
    const bool showPopup = roleCheckState == kRoleCheckBeginning && !selfChosen;
    // Likewise GetLFGRoleUpdate, which reports the check in progress. Raised
    // first (0x0055bdc0 case 0x363 :10265); the deny sound and the aborted
    // line come after it, just before the hide.
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("LFG_ROLE_CHECK_UPDATE", {});
    if (!showPopup && (roleCheckState == 5 || roleCheckState == 6))
        playLfgSound(lfg_sound::kDenied);
    if (roleCheckState == 5)
        gameError(owner_, ErrTo::Chat, "ERR_LFG_ROLE_CHECK_ABORTED", "The role check has been aborted.");
    if (owner_.addonEventCallbackRef()) {
        // The role-check popup shows on one event and hides on another, and
        // neither was ever fired - so the interface's own popup could not
        // appear at all, whichever side is drawing it.
        //
        // State 2 is LFG_ROLECHECK_INITIALITING, where the check begins.
        // Everything else is an ending: finished, missing a role, the wrong
        // roles between them, aborted, or someone picking none.
        owner_.addonEventCallbackRef()(showPopup ? "LFG_ROLE_CHECK_SHOW"
                                                 : "LFG_ROLE_CHECK_HIDE", {});
    }
}

/// SMSG_LFG_UPDATE_PLAYER and SMSG_LFG_UPDATE_PARTY - read and decided in
/// game/lfg_update, applied here.
bool SocialHandler::lfgBodyHasRaid(const LfgUpdateBody& body) const {
    if (!body.extraInfo) return false;
    for (uint32_t entry : body.dungeons) {
        const uint32_t id = entry & 0x00FFFFFFu;
        for (const auto& d : owner_.getLfgDungeons()) {
            if (d.id == id && d.typeId == static_cast<uint32_t>(LfgTypeId::Raid)) return true;
        }
    }
    return false;
}

void SocialHandler::handleLfgUpdatePlayer(network::Packet& packet) {
    uint8_t updateType = 0;
    LfgUpdateBody body;
    if (!parseLfgUpdate(packet, /*party=*/false, updateType, body)) return;
    applyLfgUpdate(updateType, body, /*party=*/false);
}

void SocialHandler::handleLfgUpdateParty(network::Packet& packet) {
    uint8_t updateType = 0;
    LfgUpdateBody body;
    if (!parseLfgUpdate(packet, /*party=*/true, updateType, body)) return;
    applyLfgUpdate(updateType, body, /*party=*/true);
}

// The raid browser's two requests. Nothing the server sends asks for them -
// SearchLFGJoin (0x00559400) checks that the type is one of the seven this
// client knows and that the id names an LFGDungeonData row, packs
// type<<24 | id&0xffffff, and hands it to 0x00558ed0, which records it as the
// joined list (0x00beaa14), drops the results held for whatever list came
// before, and sends CMSG_SEARCH_LFG_JOIN (0x35E) with the packed value.
// SearchLFGLeave (0x00558f90) sends CMSG_SEARCH_LFG_LEAVE (0x35F) with the same
// value and clears it. That id is the whole of this client's "listed" state, so
// it is kept here rather than as another LfgState: the client holds it beside
// the queue flags, and FrameXML's GetLFGMode tests the queue before it.
//
// What is fired from here belongs to the list, not to the queue: the client drops the
// window held for whatever list came before it (twice around storing the new id,
// 0x00558ed0:7223-7231), raises UPDATE_LFG_LIST, and only then sends the request — so the
// panel is redrawn empty rather than over the previous list's rows. The join *result* the
// server answers with stays silent on purpose: it is the queue update that follows it that
// reports the queue (see handleLfgJoinResult).
void SocialHandler::lfgSearchJoin(uint32_t typeId, uint32_t lfgId) {
    const uint32_t packed = (typeId << 24) | (lfgId & 0x00FFFFFFu);
    if (packed == lfgJoinedListId_) return;
    if (!owner_.getSocket()) return;
    const uint16_t wire = wireOpcode(Opcode::CMSG_SEARCH_LFG_JOIN);
    if (wire == 0xFFFF) return;
    clearLfgListWindow();
    lfgJoinedListId_ = packed;
    fireLfgListChanged();
    network::Packet packet(wire);
    packet.writeUInt32(packed);
    owner_.getSocket()->send(packet);
}

void SocialHandler::lfgSearchLeave() {
    if (lfgJoinedListId_ == 0) return;
    if (owner_.getSocket()) {
        const uint16_t wire = wireOpcode(Opcode::CMSG_SEARCH_LFG_LEAVE);
        if (wire != 0xFFFF) {
            network::Packet packet(wire);
            packet.writeUInt32(lfgJoinedListId_);
            owner_.getSocket()->send(packet);
        }
    }
    // Leaving drops the rows with the id: 0x00558f90 clears the results held for the list
    // before it sends and again as it clears the id, then raises UPDATE_LFG_LIST
    // (:7271-7278), so a row of the old list is never answered to the new one — and so the
    // panel notices the list went away.
    clearLfgListWindow();
    lfgJoinedListId_ = 0;
    fireLfgListChanged();
}

// SMSG_LFG_UPDATE_SEARCH, case 0x369 of the LFG family routine (0x0055bdc0):
// one byte, and the only thing the client does with it is negative - the byte
// false while a joined list is held drops that list, resets the joined id
// (0x00beaa14) and reports the change; the byte true leaves everything alone,
// because the id it would confirm is the one the client set for itself.
void SocialHandler::handleLfgUpdateSearch(network::Packet& packet) {
    if (!packet.hasRemaining(1)) return;
    const bool listed = packet.readUInt8() != 0;
    packet.skipAll();
    if (listed || lfgJoinedListId_ == 0) return;
    lfgJoinedListId_ = 0;
    // The rows go with the list: the client clears the window it holds, resets the id and
    // clears it once more through 0x00558c30, which is the whole of that branch. The
    // window it leaves in place past the list it belongs to would be answered to the next
    // list's rows, and the name requests its rows registered are unregistered by the same
    // routine (:6967), so those go too.
    clearLfgListWindow();
    // The one event fired is 469: `FUN_00558c30` is a clearing call and a fire, and that
    // fire is what the whole LFG module raises 469 with (:7019). Nothing else is raised,
    // which leaves the queue-side displays that read the "listed" mode through GetLFGMode
    // — and listen to LFG_UPDATE, event 501 — answering the old mode until something else
    // fires it. That is the client's own behaviour at this site, reproduced rather than
    // improved on: it fires no 501 here.
    fireLfgListChanged();
}

// SMSG_UPDATE_LFG_LIST (0x360), the rows of the raid browser's list. The packet is
// dropped whole unless it names the list this client joined (parseLfgList), and the
// client raises its own event only when the packet names a *different* list than
// the window already held - the id is compared before the rows are read
// (0x0055b770:9695-9697) and the event fires at the end (:9978-9981). Same rule
// here: the rows are stored either way, and UPDATE_LFG_LIST is what makes lfrframe.lua
// rebuild the panel (lfrframe.lua:20, :31-34 — the event that runs
// `LFRBrowseFrameList_Update()` while the browse frame is shown).
void SocialHandler::handleUpdateLfgList(network::Packet& packet) {
    if (lfgJoinedListId_ == 0) {
        packet.skipAll();
        return;
    }
    const uint32_t previousWindow = lfgListWindowId_;
    bool wholeList = false;
    bool matched = false;
    parseLfgList(packet, lfgJoinedListId_, lfgListRows_, &wholeList, &matched, lfgListTotals_);
    // An update for a list other than the one held - one already left: the
    // client returns before it touches the window (0x0055b770:9691-9694), and
    // marking the window current here kept the first real packet of the new
    // list from announcing it.
    if (!matched) return;
    // A whole-list packet opens by clearing the window, and that clearing routine is
    // where the client unregisters the name callbacks its rows had registered
    // (0x00558af0:6967). Those answers reach no callback now, so the count of them
    // goes with the window: the client leaves its own count behind there, because
    // unregistering closes no request, and a count left standing would stop the list
    // ever being re-announced for as long as this list is held.
    if (wholeList) {
        lfgNamesAsked_.clear();
        lfgPendingNames_ = 0;
    }
    // Then the names the new rows are missing, which the client asks for row by row
    // as it allocates them (0x0055b770:9931-9937). Nothing is answered from them yet,
    // but the answers are what put a name — and a class — on a row the panel has
    // already drawn.
    requestLfgRowNames();
    lfgListWindowId_ = lfgJoinedListId_;
    // The panel keeps what it was showing until the list is a different one
    // (0x0055b770:9978-9981) or RefreshLFGList asks for what has come since.
    if (previousWindow != 0 && previousWindow == lfgListWindowId_) return;
    refreshLfgList();
}

void SocialHandler::refreshLfgList() {
    lfgShownRows_ = lfgListRows_;
    lfgShownTotals_[0] = lfgListTotals_[0];
    lfgShownTotals_[1] = lfgListTotals_[1];
    // A row is a player record plus the listing attached to it, and the
    // pairing is what 0x00553530 does when the interface asks for an index.
    rebuildLfgBrowserRows();
    fireLfgListChanged();
}

// The rows the browse panel shows, re-paired and then ordered. The name each row
// sorts by is resolved the way the client resolves it for its own name key: the row's
// guid through its name cache (0x0067d770 feeding the strncmp at 0x0076e760), and an
// empty answer is what makes that key say nothing and the walk move on.
void SocialHandler::rebuildLfgBrowserRows() {
    lfgBrowserRows_ = buildLfgBrowserRows(lfgShownRows_, lfgListingsFirst_);
    sortLfgBrowserRows(lfgBrowserRows_, lfgShownRows_, lfgSortKeys_,
                       [this](const LfgListRow& r) { return owner_.lookupName(r.guid); });
}

// A browse-panel column header click (SearchLFGSort, 0x0055d2b0). The client's own
// state is the seven-key list at 0x00bea820 and the array-swap byte at 0x00acd660;
// both live here, and either path ends with it resorting and raising UPDATE_LFG_LIST
// (0x0055b700:9646-9654 for a key, :10709-10710 for the swap) — which is how a header
// click reaches the panel at all: lfrframe.lua:31-34 refills the browse list on that
// event alone. No guard on whether a list is held: the client has none either, and
// resorting nothing costs nothing.
void SocialHandler::sortLfgBrowser(std::string_view word) {
    applyLfgSortHeaderClick(lfgSortKeys_, lfgListingsFirst_, word);
    rebuildLfgBrowserRows();
    fireLfgListChanged();
}

// The names the list's rows are missing. A listing record the client has to allocate
// asks for its guid's name and registers a callback with that request
// (0x0055b770:9931-9937), and it bumps its count of outstanding names only when the
// record was new — a row arriving again over a record that already exists asks twice
// in no case. So the test here is the same one the client's is: a row with no name
// record and no request already out. Only listings are asked for: that request is the
// only one the list handler makes, and the row the panel shows is named by its
// listing, not by its group (0x00553530 takes the group's member[0]).
void SocialHandler::requestLfgRowNames() {
    for (const auto& row : lfgListRows_) {
        if (!row.isListing) continue;
        if (lfgNamesAsked_.count(row.guid)) continue;
        if (!owner_.lookupName(row.guid).empty()) continue;
        lfgNamesAsked_.insert(row.guid);
        ++lfgPendingNames_;
        owner_.queryPlayerName(row.guid);
    }
}

// One name answer arrived for a guid the browser asked about. The client's callback
// (0x005528a0) has no guid to match on — it closes one request off a counter and says
// anything at all only when that count reaches zero — so the panel is re-announced
// once, by the last answer of the batch. It matters that the answer is late rather
// than early: a row drawn before its name arrives answers "UNKNOWN" for the name,
// nothing for the class token, and no class name at all (0x00555fd0:4856-4873), and
// the name is one of the sort keys, so the order changes with it too.
void SocialHandler::onLfgNameAnswered(uint64_t guid) {
    if (!lfgNamesAsked_.erase(guid)) return;
    if (!lfgNameAnswerClosesGate(lfgPendingNames_)) return;
    rebuildLfgBrowserRows();
    // That callback's event is 469 — UPDATE_LFG_LIST, named by the client's own
    // id-to-name table (`kLfgListChangedEvent`), and the one lfrframe.lua refills the
    // browse list on.
    fireLfgListChanged();
}

// The window dropped, as 0x00558af0 drops it: the player rows, the listings and the
// window's own id go with it, and the name callbacks the rows had registered are
// unregistered (:6967) — which is the client's one leak here, since unregistering closes
// no request and its count of them (0x00beaaac) is left standing. WoWee drops the count
// too, because a count that outlives the callbacks answering it can never reach zero and
// the list would never be re-announced again while that list is held.
void SocialHandler::clearLfgListWindow() {
    lfgListRows_.clear();
    lfgShownRows_.clear();
    lfgBrowserRows_.clear();
    lfgNamesAsked_.clear();
    lfgPendingNames_ = 0;
    lfgListWindowId_ = 0;
    lfgListTotals_[0] = lfgListTotals_[1] = 0;
    lfgShownTotals_[0] = lfgShownTotals_[1] = 0;
}

void SocialHandler::fireLfgListChanged() {
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()(std::string(kLfgListChangedEvent), {});
}

void SocialHandler::applyLfgUpdate(uint8_t updateType, const LfgUpdateBody& body, bool party) {
    using namespace lfg_update_type;
    LfgUpdateBody& stored = party ? lfgPartyUpdate_ : lfgPlayerUpdate_;
    // 0x0055bdc0 cases 0x367/0x368 (00550000.c:10363, :10454): "in a party"
    // is a first party slot filled (0x004fb0b0) or a raid roster held
    // (0xbeb608) - not the group list's member count, which an uninvite
    // empties before the list that drops the raid roster.
    const bool grouped = !partySlotsOf(partyData, owner_.getPlayerGuid()).empty() || raidRosterHeld_;
    const LfgUpdateOutcome outcome = decideLfgUpdate(
        updateType, body, stored, party, grouped, lfgProposalValid_,
        [this](const LfgUpdateBody& b) { return lfgBodyHasRaid(b); });

    if (outcome.proposalEnds) {
        clearLfgProposal();
        if (outcome.proposalReturnedLine)
            gameError(owner_, ErrTo::Chat, "ERR_LFG_PROPOSAL_FAILED", "Your group has been returned to the queue.");
        owner_.fireAddonEvent(outcome.proposalEvent);
    }
    if (!outcome.changed) return;

    playLfgSound(outcome.sound);
    if (outcome.line) {
        struct Line { const char* key; const char* enUS; };
        static constexpr Line kLines[] = {
            {"ERR_LFG_JOINED_QUEUE", "You are now queued in the Dungeon Finder."},
            {"ERR_LFG_JOINED_LIST", "You are now listed in the Raid Browser."},
            {"ERR_LFG_LEFT_QUEUE", "You have left the Dungeon Finder queue."},
            {"ERR_LFG_LEFT_LIST", "You have been removed from the Raid Browser."},
        };
        for (const auto& l : kLines)
            if (std::string_view(l.key) == outcome.line) gameError(owner_, ErrTo::Chat, l.key, l.enUS);
    }
    stored = body;
    if (!body.dungeons.empty()) lfgDungeonId_ = body.dungeons.front() & 0x00FFFFFFu;

    // This client's own summary of the queue, which GetLFGMode reads. A
    // proposal is the one state the flags do not tell apart: the server sends
    // it with the queue flag still set. The types are the client's numbering
    // (lfg_update_type); the list this used before ran one high from 5 up,
    // so 14 - the routine status restatement - read as a proposal starting.
    if (updateType == kGroupFound || updateType == kProposalBegin) {
        lfgState_ = LfgState::Proposal;
    } else if (!body.extraInfo) {
        // No body means no queue - except for the types that are not a
        // statement about the queue at all.
        if (updateType != kDefault && updateType != kLeaderUnk1 &&
            updateType != kGroupMemberOffline)
            lfgState_ = LfgState::None;
    } else if (body.queued) {
        lfgState_ = LfgState::Queued;
    } else if (party && body.joined) {
        // The party's join flag covers being in the dungeon as well as being
        // in the queue, so it only means "in a dungeon" when not queued.
        lfgState_ = LfgState::InDungeon;
    }

    // From the side the update is for, a queue no longer queued forgets the
    // last SMSG_LFG_QUEUE_STATUS (0x0055bdc0 -> 0x00552870 on 0x00beaa28:
    // dungeon, the five waits, the three needed counts and the two times all
    // nought), so GetLFGQueueStats answers nothing until a new status names
    // a dungeon - the next queue did not start with the last one's.
    if (outcome.fireUpdate && !body.queued) {
        lfgQueueStatusDungeon_ = 0;
        lfgMyWaitSec_ = lfgAvgWaitSec_ = 0;
        lfgWaitTank_ = lfgWaitHealer_ = lfgWaitDps_ = 0;
        lfgNeedTank_ = lfgNeedHealer_ = lfgNeedDps_ = 0;
        lfgQueuedSeconds_ = 0;
        lfgQueuedSince_ = 0.0;
    }
    // LFG_UPDATE, false, from the side the update is for (0x0055bdc0).
    if (outcome.fireUpdate) owner_.fireAddonEvent("LFG_UPDATE", {eventBool(false)});
}

void SocialHandler::handleLfgPlayerReward(network::Packet& packet) {
    // SMSG_LFG_PLAYER_REWARD, against WorldSession::SendLfgPlayerReward:
    //
    //   uint32 rdungeonEntry   the random entry queued for
    //   uint32 sdungeonEntry   the dungeon actually finished
    //   uint8  done
    //   uint32 1               a constant the server writes and nothing reads
    //   uint32 money           GetRewOrReqMoney(level), in copper
    //   uint32 xp              XPValue(level)
    //   uint32 0
    //   uint32 0
    //   uint8  itemNum
    //   itemNum x { uint32 itemId, uint32 displayId, uint32 count }
    //
    // This read the constant as the money, the money as the XP and the XP as
    // the item count - so the line it printed was always "1c" followed by the
    // real money labelled XP, and then it looped tens of thousands of times
    // over whatever came next looking for items.
    //
    // packet_layout_check does cover this opcode and did not catch it, for a
    // reason worth keeping: it compares field *widths*, and every field misread
    // here is four bytes wide. Delete one of them and it reports the shape
    // change immediately; shift the meaning of five fields that are all uint32
    // and the two readings line up byte for byte. A same-width misalignment is
    // the one shape that sweep cannot see.
    if (!packet.hasRemaining(4 + 4 + 1 + 4 + 4 + 4 + 4 + 4 + 1)) return;
    LfgCompletionReward reward;
    // The slots carry the dungeon's type in the high byte (type << 24 | id),
    // which 0x00557e40 masks off before it looks the row up.
    reward.randomDungeonId = packet.readUInt32() & 0x00FFFFFFu;
    reward.dungeonId       = packet.readUInt32() & 0x00FFFFFFu;
    reward.done            = packet.readUInt8() != 0;
    // 0x0055bdc0 names the four after it: strangers, base money, base XP,
    // variable money, variable XP - the variable parts paid per stranger.
    const uint32_t strangers = packet.readUInt32();
    reward.money           = packet.readUInt32();
    reward.xp              = packet.readUInt32();
    const uint32_t varMoney = packet.readUInt32();
    const uint32_t varXp    = packet.readUInt32();
    reward.strangers = strangers;
    reward.varMoney = varMoney;
    reward.varXp = varXp;
    const uint8_t itemNum = packet.readUInt8();
    for (uint8_t i = 0; i < itemNum && packet.hasRemaining(12); ++i) {
        LfgCompletionReward::Item item;
        item.itemId    = packet.readUInt32();
        item.displayId = packet.readUInt32();
        item.count     = packet.readUInt32();
        reward.items.push_back(item);
    }
    reward.valid = true;
    lfgCompletionReward_ = reward;

    lfgState_ = LfgState::FinishedDungeon;
    // The experience and the money as a quest reward's are said,
    // ERR_QUEST_REWARD_EXP_I and ERR_QUEST_REWARD_MONEY_S, system lines
    // (0x0055bdc0); the items are announced by their own pushes. This built
    // an English "Dungeon Finder reward: ..." it never printed.
    //
    // Each figure on its own line when above zero, in the client's order: the
    // base XP, the variable XP times the strangers, the base money, the
    // variable money times the strangers. Signed, as it compares them.
    const auto sayXp = [&](int32_t xp) {
        if (xp > 0)
            gameError(owner_, ErrTo::Chat, "ERR_QUEST_REWARD_EXP_I", "Experience gained: %d.", {std::to_string(xp)});
    };
    const auto sayMoney = [&](int32_t money) {
        if (money > 0)
            gameError(owner_, ErrTo::Chat, "ERR_QUEST_REWARD_MONEY_S", "Received %s.",
                      {interface_text::moneyText(static_cast<uint32_t>(money),
                                                 [](const char* k, const char* e) { return interfaceString(k, e); })});
    };
    sayXp(static_cast<int32_t>(reward.xp));
    sayXp(static_cast<int32_t>(strangers * varXp));
    sayMoney(static_cast<int32_t>(reward.money));
    sayMoney(static_cast<int32_t>(strangers * varMoney));

    // The reward toast. It carries no arguments - the frame reads the nine
    // values back through GetLFGCompletionReward - so the store above has to
    // be written before this fires.
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("LFG_COMPLETION_REWARD", {});

    // No hand-built chat line: FrameXML announces the reward its own way, in
    // a toast rather than a line, and printing both is two announcements of
    // one reward.
}

void SocialHandler::handleLfgBootProposalUpdate(network::Packet& packet) {
    // The victim's GUID sits between the three flags and the counts, and was
    // not being read - so every number after it came from eight bytes earlier
    // than it should have.
    if (!packet.hasRemaining(27)) return;
    bool inProgress = packet.readUInt8() != 0;
    // Both were read and dropped. The vote dialog needs them: didVote decides
    // whether it shows the buttons or the tally, and myVote which of the two
    // is lit.
    lfgBootDidVote_ = packet.readUInt8() != 0;
    lfgBootMyVote_  = packet.readUInt8() != 0;
    lfgBootInProgress_ = inProgress;
    lfgBootVictimGuid_ = packet.readUInt64();
    uint32_t totalVotes = packet.readUInt32();
    uint32_t bootVotes = packet.readUInt32();
    uint32_t timeLeft = packet.readUInt32();
    uint32_t votesNeeded = packet.readUInt32();
    lfgBootVotes_ = bootVotes; lfgBootTotal_ = totalVotes;
    lfgBootTimeLeft_ = timeLeft; lfgBootNeeded_ = votesNeeded;
    if (packet.getReadPos() < packet.getSize()) lfgBootReason_ = packet.readString();
    // The packet carries one string and it is the reason. The victim is the
    // guid above - AzerothCore writes `data << boot.victim` and then the
    // reason, and nothing else - so a second string was being looked for that
    // is never there, and the name it was meant to fill stayed empty. Resolved
    // from the guid instead, which is how every other name here is found.
    lfgBootTargetName_ = owner_.lookupName(lfgBootVictimGuid_);
    if (lfgBootTargetName_.empty() && lfgBootVictimGuid_ != 0) {
        owner_.queryPlayerName(lfgBootVictimGuid_);
    }
    if (inProgress) { lfgState_ = LfgState::Boot; }
    else {
        const bool bootPassed = (bootVotes >= votesNeeded);
        const std::string victimName = lfgBootTargetName_;
        lfgBootVotes_ = lfgBootTotal_ = lfgBootTimeLeft_ = lfgBootNeeded_ = 0;
        lfgBootTargetName_.clear(); lfgBootReason_.clear();
        lfgBootDidVote_ = lfgBootMyVote_ = lfgBootInProgress_ = false;
        lfgBootVictimGuid_ = 0;
        lfgState_ = LfgState::InDungeon;
        // ERR_PARTY_LFG_BOOT_VOTE_SUCCEEDED or _FAILED naming the player, a
        // system line, when the name is known (0x0055bdc0). This was English.
        if (!victimName.empty()) {
            if (bootPassed)
                gameError(owner_, ErrTo::Chat, "ERR_PARTY_LFG_BOOT_VOTE_SUCCEEDED",
                          "The vote to kick %s has passed.", {victimName});
            else
                gameError(owner_, ErrTo::Chat, "ERR_PARTY_LFG_BOOT_VOTE_FAILED",
                          "The vote to kick %s has failed.", {victimName});
        }
    }
    // The vote-to-kick dialog, whose countdown starts on this.
    if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("LFG_BOOT_PROPOSAL_UPDATE", {});
}

void SocialHandler::handleLfgTeleportDenied(network::Packet& packet) {
    // A uint32, read as a byte. Little-endian kept it working - every reason
    // is a small number - but the read was the wrong width and the next edit
    // to this handler would have inherited it.
    if (!packet.hasRemaining(4)) return;
    const uint32_t reason = packet.readUInt32();
    // On screen, through 0x0055bdc0's jump table at 0x0055d148: dead,
    // falling, locked out, fatigued, an invalid location - which the table
    // follows with "locked out" as well, falling through - and "locked out"
    // for any reason past seven; nothing for 0, 5 and 7. This printed
    // "Dungeon Finder: " and an English reason of its own numbering.
    switch (reason) {
        case 1: gameError(owner_, ErrTo::Error, "ERR_PLAYER_DEAD", "You can't do that when you're dead."); break;
        case 2: gameError(owner_, ErrTo::Error, "ERR_NOT_WHILE_FALLING", "You can't do that while jumping or falling"); break;
        case 4: gameError(owner_, ErrTo::Error, "ERR_NOT_WHILE_FATIGUED", "You can't do that while fatigued"); break;
        case 6:
            gameError(owner_, ErrTo::Error, "ERR_INVALID_TELEPORT_LOCATION", "Invalid teleport location");
            [[fallthrough]];
        case 3: gameError(owner_, ErrTo::Error, "ERR_CLIENT_LOCKED_OUT", "You can't do that right now."); break;
        case 0: case 5: case 7: break;
        default: gameError(owner_, ErrTo::Error, "ERR_CLIENT_LOCKED_OUT", "You can't do that right now."); break;
    }
}

// ============================================================
// LFG Outgoing Packets
// ============================================================

namespace {

/// The client's send throttle (0x005572d0, 0x005539a0): two go out freely,
/// then one more each time the window has passed since the last reset.
bool lfgThrottlePasses(int& sends, double& windowStart, double windowSeconds) {
    ++sends;
    if (sends <= 2) return true;
    const double now = static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now().time_since_epoch()).count()) / 1000.0;
    if (now - windowStart < windowSeconds) return false;
    windowStart = now;
    sends = 0;
    return true;
}

}  // namespace

void SocialHandler::lfgAddSlot(uint32_t slot, int partyMembers) {
    auto& join = lfgLocalJoin_;
    const uint32_t type = slot >> 24;
    const auto typeOf = [](uint32_t s) { return s >> 24; };
    bool keep = false;
    if (type == 1 || type == 5) {
        keep = std::all_of(join.slots.begin(), join.slots.end(),
                           [&](uint32_t s) { return typeOf(s) == 1 || typeOf(s) == 5; });
    } else if (type == 2 && partyMembers == 0) {
        keep = std::all_of(join.slots.begin(), join.slots.end(),
                           [&](uint32_t s) { return typeOf(s) == 2; });
    }
    if (!keep) lfgClearSlots();
    if (std::find(join.slots.begin(), join.slots.end(), slot) != join.slots.end()) return;
    join.slots.push_back(slot);
    join.dirty = true;
}

void SocialHandler::lfgRemoveSlot(uint32_t slot) {
    auto& slots = lfgLocalJoin_.slots;
    auto it = std::find(slots.begin(), slots.end(), slot);
    if (it == slots.end()) return;
    slots.erase(it);
    lfgLocalJoin_.dirty = true;
}

void SocialHandler::lfgClearSlots() {
    lfgLocalJoin_.slots.clear();
    lfgLocalJoin_.dirty = true;
}

void SocialHandler::lfgJoinLocal(uint8_t roles) {
    roles &= lfgClassRoles(owner_.getPlayerClass());  // 0x00553b50
    if (lfgLocalJoin_.slots.empty()) {
        gameError(owner_, ErrTo::Error, "ERR_LFG_NO_SLOTS_SELECTED", "You did not select any valid slots.");
        return;
    }
    if ((roles & 0xfeu) == 0) {
        gameError(owner_, ErrTo::Error, "ERR_LFG_NO_ROLES_SELECTED", "You must select at least one role.");
        return;
    }
    lfgSendJoin(roles);
}

void SocialHandler::lfgSendJoin(uint8_t roles) {
    if (lfgLocalJoin_.joined && !lfgLocalJoin_.dirty) return;
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (wireOpcode(Opcode::CMSG_LFG_JOIN) == 0xFFFF) return;
    if (!lfgThrottlePasses(lfgJoinSends_, lfgJoinWindowStart_, 10.0)) return;
    roles &= lfgClassRoles(owner_.getPlayerClass());  // 0x00553b50
    if ((roles & 0xfeu) == 0) return;
    owner_.getSocket()->send(LfgJoinPacket::build(lfgLocalJoin_.slots, roles, lfgLocalJoin_.comment));
    lfgLocalJoin_.joined = true;
    lfgLocalJoin_.dirty = false;
}

void SocialHandler::lfgStartBackfill(uint32_t entry, uint8_t roles) {
    lfgClearSlots();
    lfgLocalJoin_.slots.push_back(entry);
    lfgSendJoin(roles);
}

void SocialHandler::lfgLeaveLocal() {
    const LfgUpdateBody& body = isInGroup() ? lfgPartyUpdate_ : lfgPlayerUpdate_;
    if (!lfgLocalJoin_.joined && !body.extraInfo) return;
    lfgLocalJoin_.joined = false;
    lfgLocalJoin_.dirty = false;
    if (!owner_.getSocket()) return;
    const uint16_t wire = wireOpcode(Opcode::CMSG_LFG_LEAVE);
    if (wire == 0xFFFF) return;
    // The opcode alone: 0x00553ab0 writes nothing after it.
    owner_.getSocket()->send(network::Packet(wire));
}

void SocialHandler::lfgSetComment(const std::string& comment) {
    // At most sixty-three characters, counted as UTF-8 (0x007e1830 with 64).
    std::string kept;
    int chars = 0;
    for (const char c : comment) {
        if ((static_cast<unsigned char>(c) & 0xc0u) != 0x80u && ++chars == 64) break;
        kept.push_back(c);
    }
    lfgLocalJoin_.comment = std::move(kept);
    if (!lfgLocalJoin_.joined) {
        lfgLocalJoin_.dirty = true;
        return;
    }
    if (!owner_.getSocket()) return;
    const uint16_t wire = wireOpcode(Opcode::CMSG_SET_LFG_COMMENT);
    if (wire == 0xFFFF) return;
    if (!lfgThrottlePasses(lfgCommentSends_, lfgCommentWindowStart_, 2.0)) return;
    network::Packet pkt(wire);
    pkt.writeString(lfgLocalJoin_.comment);
    owner_.getSocket()->send(pkt);
}

uint8_t SocialHandler::getLfgOfferedRoles() const {
    // 0x00552e10: the character's CVar.
    return static_cast<uint8_t>(std::atoi(addons::storedCVarValue("lfgSelectedRoles", "0").c_str()) & 0xff);
}

void SocialHandler::lfgSetRoles(uint8_t roles) {
    // 0x00553d60: those the class may take.
    addons::setStoredCVar("lfgSelectedRoles", std::to_string(roles & lfgClassRoles(owner_.getPlayerClass())));
    // Three frames draw the same three role checkboxes - the dungeon queue, the
    // raid browser queue and the role-check popup - and every one of them ticks
    // from GetLFGRoles when this event arrives. Setting the roles without
    // firing it left whichever frame was clicked correct and the other two
    // showing what they were last drawn with, which is the shape that reads as
    // "it only takes after a relog".
    //
    // Nothing is sent: SetLFGRoles (0x00553d60) only keeps them. The role
    // check's answer is CompleteLFGRoleCheck's.
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("LFG_ROLE_UPDATE", {});
    }
}

int SocialHandler::lfgCompleteRoleCheck(bool accept) {
    if (!lfgThrottlePasses(lfgRoleSends_, lfgRoleWindowStart_, 10.0)) return -1;
    uint8_t roles = 0;
    if (accept) {
        roles = getLfgOfferedRoles() & lfgClassRoles(owner_.getPlayerClass());  // 0x00553b50
        if ((roles & 0x0eu) == 0) {
            gameError(owner_, ErrTo::Error, "ERR_LFG_NO_ROLES_SELECTED", "You must select at least one role.");
            return 0;
        }
    }
    if (owner_.getState() == WorldState::IN_WORLD && owner_.getSocket()) {
        const uint32_t wire = wireOpcode(Opcode::CMSG_LFG_SET_ROLES);
        if (wire != 0xFFFF) {
            network::Packet pkt(static_cast<uint16_t>(wire));
            pkt.writeUInt8(roles);
            owner_.getSocket()->send(pkt);
        }
    }
    return 1;
}

void SocialHandler::lfgAcceptProposal(uint32_t proposalId, bool accept) {
    // 0x00554450 (AcceptProposal / RejectProposal): nothing without a held
    // proposal; at most three answers, then one more only once ten seconds have
    // passed since the last reset (0x00acdd58 counter, 0x00beabb0 stamp).
    if (proposalId == 0) return;
    if (++lfgProposalAnswerCount_ > 2) {
        const double now = core::appTimeSeconds();
        if (now - lfgProposalAnswerStamp_ < 10.0) return;
        lfgProposalAnswerStamp_ = now;
        lfgProposalAnswerCount_ = 0;
    }
    if (owner_.getSocket()) {
        const uint16_t wire = wireOpcode(Opcode::CMSG_LFG_PROPOSAL_RESULT);
        if (wire != 0xFFFF) {   // no dungeon finder before Wrath
            network::Packet pkt(wire);
            pkt.writeUInt32(proposalId); pkt.writeUInt8(accept ? 1 : 0);
            owner_.getSocket()->send(pkt);
        }
    }
    // The client does not wait for the realm to say what it did: a refusal
    // drops the whole proposal at once (0x00bea980..0x00bea990 and the member
    // rows zeroed), an acceptance marks the player's own row answered and
    // accepted - so the ready dialog's very next update (hasResponded) turns
    // to the status view - and either way LFG_PROPOSAL_UPDATE (0x1f6) follows.
    if (!accept) {
        clearLfgProposal();
    } else {
        for (auto& m : lfgProposalMembers_) {
            if (!m.isSelf) continue;
            m.answered = true;
            m.accepted = true;
        }
    }
    owner_.fireAddonEvent("LFG_PROPOSAL_UPDATE");
}

void SocialHandler::lfgTeleport(bool toLfgDungeon) {
    if (!owner_.getSocket()) return;
    const uint16_t wire = wireOpcode(Opcode::CMSG_LFG_TELEPORT);
    if (wire == 0xFFFF) return;   // no dungeon finder before Wrath
    network::Packet pkt(wire);
    // The byte is "out" (0x00556bc0 writes the Lua argument): 0 goes in,
    // 1 comes back out.
    pkt.writeUInt8(toLfgDungeon ? 0 : 1);
    owner_.getSocket()->send(pkt);
}

// SetLFGBootVote (0x00554960): nothing while no vote runs; past the third
// press within ten seconds nothing either. The vote is the player's at once
// (0x00bea860, which GetLFGBootProposal answers), before the realm's tally.
void SocialHandler::lfgSetBootVote(bool vote) {
    if (!lfgBootInProgress_) return;
    if (++lfgBootVotePresses_ > 2) {
        const double now = core::appTimeSeconds();
        if (now - lfgBootVoteLetAt_ < 10.0) return;
        lfgBootVoteLetAt_ = now;
        lfgBootVotePresses_ = 0;
    }
    lfgBootMyVote_ = vote;
    if (!owner_.getSocket()) return;
    uint16_t wireOp = wireOpcode(Opcode::CMSG_LFG_SET_BOOT_VOTE);
    if (wireOp == 0xFFFF) return;
    network::Packet pkt(wireOp);
    pkt.writeUInt8(vote ? 1 : 0);
    owner_.getSocket()->send(pkt);
}

// ============================================================
// Arena Handlers
// ============================================================

// command(4) + team name + player name + error(4).
//
// The player name was never read, so the error came out of the first four
// bytes of it - a name, so never zero, and every command result read as a
// failure however well it had gone. Where the server sends no player name the
// error slid one byte instead, which is the same fault with a different value.
// Both strings are needed anyway: the server names the team and the player
// separately because most of these results are about one acting on the other.
void SocialHandler::handleArenaTeamCommandResult(network::Packet& packet) {
    if (!packet.hasRemaining(10)) return;
    const uint32_t command = packet.readUInt32();
    const std::string teamName = packet.readString();
    const std::string playerName = packet.readString();
    if (!packet.hasRemaining(4)) return;
    const uint32_t error = packet.readUInt32();

    // ArenaTeamCommandTypes (0 create, 1 invite, 3 quit, 0x0E founder) and
    // the refusals, each as 0x006ccb20 words it from the ERR_ARENA_TEAM_*
    // strings with the team or the player put in - system lines all, and
    // nothing for a code it has no words for. This printed "arena team invite
    // succeeded: ..." and English reasons.
    const std::vector<std::string> team = {teamName};
    const std::vector<std::string> player = {playerName};
    if (error == 0) {
        switch (command) {
            case 0x00: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_CREATE_S", "%s created.  To disband, use /teamdisband [2v2, 3v3, 5v5].", team); break;
            case 0x01: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_INVITE_SS", "You have invited %s to join %s", {playerName, teamName}); break;
            case 0x03: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_QUIT_S", "You are no longer a member of %s", team); break;
            case 0x0E: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_FOUNDER_S", "Congratulations, you are a founding member of %s!  To leave, use /teamquit [2v2, 3v3, 5v5].", team); break;
            default: break;
        }
        return;
    }
    switch (error) {
        case 0x01: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_INTERNAL", "Internal arena team error"); break;
        case 0x02: gameError(owner_, ErrTo::Chat, "ERR_ALREADY_IN_ARENA_TEAM", "You are already in an arena team of that size"); break;
        case 0x03: gameError(owner_, ErrTo::Chat, "ERR_ALREADY_IN_ARENA_TEAM_S", "%s is already in an arena team of that size", player); break;
        case 0x04: gameError(owner_, ErrTo::Chat, "ERR_INVITED_TO_ARENA_TEAM", "You have already been invited into an arena team"); break;
        case 0x05: gameError(owner_, ErrTo::Chat, "ERR_ALREADY_INVITED_TO_ARENA_TEAM_S", "%s has already been invited to an arena team", player); break;
        case 0x06: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_NAME_INVALID", "That name contains invalid characters, please enter a new name"); break;
        case 0x07: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_NAME_EXISTS_S", "There is already an arena team named \"%s\"", team); break;
        case 0x08:
            if (command == 0x03)
                gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_LEADER_LEAVE_S", "You must promote a new team captain using /teamcaptain before leaving the team", team);
            else
                gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_PERMISSIONS", "You don't have permission to do that");
            break;
        case 0x09: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_PLAYER_NOT_IN_TEAM", "You are not in an arena team of that size"); break;
        case 0x0A: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_PLAYER_NOT_IN_TEAM_SS", "%s is not in %s", {playerName, teamName}); break;
        case 0x0B: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_PLAYER_NOT_FOUND_S", "\"%s\" not found", player); break;
        case 0x0C: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_NOT_ALLIED", "You cannot invite players from the opposing alliance"); break;
        case 0x13: gameError(owner_, ErrTo::Chat, "ERR_IGNORING_YOU_S", "%s is ignoring you.", player); break;
        case 0x15: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_TARGET_TOO_LOW_S", "%s is not high enough level to join your team", player); break;
        case 0x16: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_TARGET_TOO_HIGH_S", "%s is too high level to join your team", player); break;
        case 0x17: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_TOO_MANY_MEMBERS_S", "%s is full", team); break;
        case 0x1B: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_NOT_FOUND", "Arena team not found"); break;
        case 0x1E: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAMS_LOCKED", "Arena teams are locked"); break;
        default: break;
    }
}

const ArenaTeamQueryData* SocialHandler::arenaTeamQuery(uint32_t teamId) {
    if (teamId == 0) return nullptr;
    if (auto it = arenaTeamQueries_.find(teamId); it != arenaTeamQueries_.end()) return &it->second;
    if (arenaTeamQueriesAsked_.insert(teamId).second && owner_.getSocket()) {
        network::Packet pkt(wireOpcode(Opcode::CMSG_ARENA_TEAM_QUERY));
        pkt.writeUInt32(teamId);
        owner_.getSocket()->send(pkt);
    }
    return nullptr;
}

void SocialHandler::handleArenaTeamQueryResponse(network::Packet& packet) {
    if (!packet.hasRemaining(4)) return;
    uint32_t teamId = packet.readUInt32();
    std::string teamName = packet.readString();
    // 0x00635480: an empty name is the not-found answer - no record is kept
    // and the waiting questions fail (0x0067ad70); a cached one is dropped.
    if (teamName.empty()) {
        arenaTeamQueries_.erase(teamId);
        ownArenaTeamQueriesAsked_.erase(teamId);
        arenaTeamQueriesAsked_.erase(teamId);
        packet.skipAll();
        return;
    }
    uint32_t teamType = 0;
    if (packet.hasRemaining(4)) teamType = packet.readUInt32();
    // The banner: background, emblem and its colour, border and its colour.
    ArenaTeamQueryData& cached = arenaTeamQueries_[teamId];
    cached.name = teamName;
    cached.size = teamType;
    if (packet.hasRemaining(20)) {
        cached.background  = packet.readUInt32();
        cached.emblem      = packet.readUInt32();
        cached.emblemColor = packet.readUInt32();
        cached.border      = packet.readUInt32();
        cached.borderColor = packet.readUInt32();
    }
    // A team asked about for an inspect is somebody else's: it answers the
    // inspect window, not the player's own list - unless GetArenaTeam asked
    // for it as well (0x005a28c0: ARENA_TEAM_UPDATE).
    const bool forOwn = ownArenaTeamQueriesAsked_.erase(teamId) != 0;
    if (arenaTeamQueriesAsked_.erase(teamId)) {
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("INSPECT_HONOR_UPDATE", {});
        if (!forOwn) return;
    }
    bool known = false;
    for (auto& s : arenaTeamStats_) { if (s.teamId == teamId) { s.teamName = teamName; s.teamType = teamType; known = true; break; } }
    if (!known) {
        ArenaTeamStats stub; stub.teamId = teamId; stub.teamName = teamName; stub.teamType = teamType;
        arenaTeamStats_.push_back(std::move(stub));
    }
    // A team's name arriving is what the PvP panel redraws on. Without this the
    // arena tabs kept whatever they were built with, so a team queried after
    // the panel opened stayed nameless until it was closed and opened again.
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("ARENA_TEAM_UPDATE", {});
    }
}

static uint32_t arenaSlotTeam(GameHandler& owner, uint32_t slot);
/// One of the player's three arena team ids (DAT_00c0f840, filled from
/// PLAYER_FIELD_ARENA_TEAM_INFO by 0x005a3700); 0 is none.
static bool isOwnArenaTeam(GameHandler& owner, uint32_t teamId) {
    if (teamId == 0) return false;
    for (uint32_t slot = 0; slot < 3; ++slot)
        if (arenaSlotTeam(owner, slot) == teamId) return true;
    return false;
}

void SocialHandler::handleArenaTeamRoster(network::Packet& packet) {
    // teamId(4) + unk308(1) + memberCount(4) + teamType(4), then the members.
    //
    // The team type was never read, so the first member's guid was taken from
    // four bytes earlier - the type plus the guid's low half - and every
    // member after it followed from there. The roster was wrong from its first
    // row, and nothing about it looked like a length fault: the packet is long
    // enough either way.
    if (!packet.hasRemaining(13)) return;
    const uint32_t teamId = packet.readUInt32();
    // 0x005a3e10: only a roster of one of the player's own teams is kept and
    // told (ARENA_TEAM_ROSTER_UPDATE); any other is dropped.
    if (!isOwnArenaTeam(owner_, teamId)) {
        packet.skipAll();
        return;
    }
    // 3.0.8 added this, and it does more than mark a version: the server writes
    // the two trailing floats per member only when it is set.
    const bool hasTrailingFloats = packet.readUInt8() != 0;
    const uint32_t memberCount = std::min(packet.readUInt32(), 100u);
    /*uint32_t teamType =*/ packet.readUInt32();
    ArenaTeamRoster roster; roster.teamId = teamId; roster.members.reserve(memberCount);
    for (uint32_t i = 0; i < memberCount; ++i) {
        if (!packet.hasRemaining(12)) break;
        ArenaTeamMember m;
        m.guid = packet.readUInt64(); m.online = (packet.readUInt8() != 0); m.name = packet.readString();
        // Captain flag, level and class sit between the name and the record -
        // six bytes this went straight past, so the games played were the
        // captain flag, the wins were the level and class with two bytes of the
        // real figure behind them, and so on down the row.
        if (!packet.hasRemaining(6)) break;
        m.isCaptain = (packet.readUInt32() == 0);   // 0 captain, 1 member
        m.level     = packet.readUInt8();
        m.classId   = packet.readUInt8();
        if (!packet.hasRemaining(20)) break;
        m.weekGames = packet.readUInt32(); m.weekWins = packet.readUInt32();
        m.seasonGames = packet.readUInt32(); m.seasonWins = packet.readUInt32(); m.personalRating = packet.readUInt32();
        // Only when the header said so. Taking them whenever eight bytes were
        // left ate the next member's guid on every roster of more than one.
        if (hasTrailingFloats) {
            if (!packet.hasRemaining(8)) break;
            m.gdfValue1 = packet.readFloat();
            m.gdfValue2 = packet.readFloat();
        }
        roster.members.push_back(std::move(m));
    }
    sortArenaRoster(roster);
    bool replaced = false;
    for (auto& r : arenaTeamRosters_) { if (r.teamId == teamId) { r = std::move(roster); replaced = true; break; } }
    if (!replaced) arenaTeamRosters_.push_back(std::move(roster));

    // The roster is stored and the arena panel is told, which it was not: the
    // team detail window redraws on this event and on nothing else, so a
    // roster that arrived after the window opened was held here and never
    // shown.
    //
    // Fired with no arguments, and that is the whole contract. pvpframe reads
    // arg1 as "the roster you hold is stale, ask for it again" and only
    // redraws from what arrived when arg1 is absent - so any argument at all
    // would answer this roster by requesting another one, forever. A zero
    // would do it too, zero being true in Lua.
    if (owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("ARENA_TEAM_ROSTER_UPDATE", {});
    }
}

void SocialHandler::sortArenaTeamRosters(const std::string& key) {
    // 0x005a3490 -> 0x005a2e80: the column (an unknown name is the name
    // column) to the front of the order, the front one turned round; every
    // roster held sorted again and ARENA_TEAM_ROSTER_UPDATE for each that
    // has rows.
    arena_roster_sort::click(arenaSortOrder_, arena_roster_sort::columnFor(key));
    for (auto& roster : arenaTeamRosters_) {
        if (roster.members.empty()) continue;
        sortArenaRoster(roster);
        owner_.fireAddonEvent("ARENA_TEAM_ROSTER_UPDATE", {});
    }
}

void SocialHandler::sortArenaRoster(ArenaTeamRoster& roster) const {
    namespace ars = arena_roster_sort;
    const bool onlineFirst = !arenaRosterShowOffline_;
    auto* assets = owner_.services().assetManager;
    const auto className = [assets](uint8_t classId) { return chrClassName(assets, classId, 2).name; };
    const auto compare = [&](const ArenaTeamMember& a, const ArenaTeamMember& b, int column) {
        switch (column) {
            case ars::Name: return a.name.compare(b.name);
            case ars::Class: {
                const std::string na = className(a.classId), nb = className(b.classId);
                return na.empty() || nb.empty() ? 0 : compareCaseless(na, nb);
            }
            case ars::Played: return ars::compareNumbers(a.weekGames, b.weekGames);
            case ars::Won: return ars::compareNumbers(a.weekWins, b.weekWins);
            case ars::SeasonPlayed: return ars::compareNumbers(a.seasonGames, b.seasonGames);
            case ars::SeasonWon: return ars::compareNumbers(a.seasonWins, b.seasonWins);
            case ars::Rating: return ars::compareNumbers(a.personalRating, b.personalRating);
            default: return 0;
        }
    };
    std::stable_sort(roster.members.begin(), roster.members.end(),
        [&](const ArenaTeamMember& a, const ArenaTeamMember& b) {
            // 0x005a2bd0: with offline members hidden, whoever is online
            // comes first whatever the column, so the rows GetNumArenaTeamMembers
            // counts are the first ones.
            if (onlineFirst && a.online != b.online) return a.online;
            // Then the columns in their order, each one's direction its own.
            for (const auto& [column, reversed] : arenaSortOrder_.keys) {
                const int r = compare(a, b, column);
                if (r != 0) return reversed ? r > 0 : r < 0;
            }
            return false;
        });
}

void SocialHandler::setArenaRosterShowOffline(bool show) {
    if (show == arenaRosterShowOffline_) return;
    arenaRosterShowOffline_ = show;
    for (auto& roster : arenaTeamRosters_) {
        if (roster.members.empty()) continue;
        sortArenaRoster(roster);
        // No arguments, as on arrival: pvpframe reads one as "ask again".
        if (owner_.addonEventCallbackRef()) {
            owner_.addonEventCallbackRef()("ARENA_TEAM_ROSTER_UPDATE", {});
        }
    }
}

void SocialHandler::handleArenaTeamInvite(network::Packet& packet) {
    std::string playerName = packet.readString();
    std::string teamName = packet.readString();
    // ARENA_TEAM_INVITE_REQUEST for the popup, and a system line in the
    // guild invitation's words, ERR_INVITED_TO_GUILD_SSS - which is what
    // 0x006cc910 prints for this. The line was English and the popup never
    // asked.
    if (owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("ARENA_TEAM_INVITE_REQUEST", {playerName, teamName});
    gameError(owner_, ErrTo::Chat, "ERR_INVITED_TO_GUILD_SSS",
              "|Hplayer:%s|h[%s]|h has invited you to join the guild, %s.",
              {playerName, playerName, teamName});
}

void SocialHandler::handleArenaTeamEvent(network::Packet& packet) {
    if (!packet.hasRemaining(1)) return;
    uint8_t event = packet.readUInt8();
    uint8_t strCount = 0;
    if (packet.hasRemaining(1)) strCount = packet.readUInt8();
    std::vector<std::string> args;
    for (uint8_t i = 0; i < strCount && i < 3 && packet.getSize() > packet.getReadPos(); ++i)
        args.push_back(packet.readString());
    // ArenaTeamEvents, as 0x006cc980 words them, with the event's strings put
    // in - system lines: 3 joined (ERR_ARENA_TEAM_YOU_JOIN_S when it is the
    // player), 4 left, 5 removed, 6 the captain, 7 a new captain, 8
    // disbanded, and ERR_GUILD_INTERNAL for anything else. These were
    // English, numbered from 0.
    const auto a = [&](size_t i) { return i < args.size() ? args[i] : std::string(); };
    switch (event) {
        case 3:
            if (!args.empty() && args[0] == ownName(owner_))
                gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_YOU_JOIN_S",
                          "You have joined %s.  To leave, use /teamquit [2v2, 3v3, 5v5].", {a(1)});
            else
                gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_JOIN_SS", "%s has joined %s", args);
            break;
        case 4: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_LEAVE_SS", "%s has left %s", args); break;
        case 5: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_REMOVE_SSS", "%s has been kicked out of %s by %s.", args); break;
        case 6: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_LEADER_IS_SS", "%s is the captain of %s", args); break;
        case 7: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_LEADER_CHANGED_SSS", "%s has made %s the new captain of %s.", args); break;
        case 8: gameError(owner_, ErrTo::Chat, "ERR_ARENA_TEAM_DISBANDED_S", "%s has disbanded %s.", args); break;
        default: gameError(owner_, ErrTo::Chat, "ERR_GUILD_INTERNAL", "Internal guild error."); break;
    }
    // Then each of the three slots' rosters may be asked for at once and
    // ARENA_TEAM_ROSTER_UPDATE(1) says so (0x005a28e0(slot, 1)).
    for (auto& next : arenaRosterNextMs_) {
        next = 0;
        owner_.fireAddonEvent("ARENA_TEAM_ROSTER_UPDATE", {"1"});
    }
}

void SocialHandler::handleArenaTeamStats(network::Packet& packet) {
    if (!packet.hasRemaining(28)) return;
    ArenaTeamStats stats;
    stats.teamId = packet.readUInt32(); stats.rating = packet.readUInt32();
    stats.weekGames = packet.readUInt32(); stats.weekWins = packet.readUInt32();
    stats.seasonGames = packet.readUInt32(); stats.seasonWins = packet.readUInt32();
    stats.rank = packet.readUInt32();
    // 0x005a2d50: only for one of the player's own teams.
    if (!isOwnArenaTeam(owner_, stats.teamId)) return;
    // ARENA_TEAM_UPDATE, as 0x005a2d50 fires it once the figures are in;
    // the PvP panel's ratings and games redraw on it and on nothing else.
    bool known = false;
    for (auto& s : arenaTeamStats_) {
        if (s.teamId == stats.teamId) { stats.teamName = std::move(s.teamName); stats.teamType = s.teamType; s = std::move(stats); known = true; break; }
    }
    if (!known) arenaTeamStats_.push_back(std::move(stats));
    owner_.fireAddonEvent("ARENA_TEAM_UPDATE", {});
}

void SocialHandler::requestArenaTeamRoster(uint32_t teamId) {
    if (!owner_.getSocket()) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_ARENA_TEAM_ROSTER));
    pkt.writeUInt32(teamId);
    owner_.getSocket()->send(pkt);
}

/// The team id in the player's arena slot (0..2), 0 for none.
static uint32_t arenaSlotTeam(GameHandler& owner, uint32_t slot) {
    const uint16_t base = fieldIndex(UF::PLAYER_FIELD_ARENA_TEAM_INFO_1_1);
    const auto me = owner.getEntityManager().getEntity(owner.getPlayerGuid());
    if (slot >= 3 || !me || base == 0xFFFF) return 0;
    return me->getField(static_cast<uint16_t>(base + slot * 7));
}

void SocialHandler::requestArenaTeamRosterOfSlot(uint32_t slot) {
    const uint32_t teamId = arenaSlotTeam(owner_, slot);
    if (teamId == 0) return;
    const int64_t now = static_cast<int64_t>(core::appTimeSeconds() * 1000.0);
    if (arenaRosterNextMs_[slot] != 0 && now - arenaRosterNextMs_[slot] < 0) return;
    requestArenaTeamRoster(teamId);
    arenaRosterNextMs_[slot] = now + 10000;
}

void SocialHandler::onArenaTeamFieldsChanged() {
    for (uint32_t slot = 0; slot < 3; ++slot) requestArenaTeamRosterOfSlot(slot);
    owner_.fireAddonEvent("ARENA_TEAM_UPDATE", {});
}

const ArenaTeamQueryData* SocialHandler::ownArenaTeamQuery(uint32_t teamId) {
    if (teamId == 0) return nullptr;
    if (const auto* known = knownArenaTeam(teamId)) return known;
    if (ownArenaTeamQueriesAsked_.insert(teamId).second && owner_.getSocket()) {
        network::Packet pkt(wireOpcode(Opcode::CMSG_ARENA_TEAM_QUERY));
        pkt.writeUInt32(teamId);
        owner_.getSocket()->send(pkt);
    }
    return nullptr;
}

void SocialHandler::handleArenaError(network::Packet& packet) {
    if (!packet.hasRemaining(4)) return;
    uint32_t error = packet.readUInt32();
    // On screen, as 0x006cce90 says it: 0 is ERR_ARENA_NO_TEAM_II with the
    // team size after it (twice, "2v2"), 1 ERR_ARENA_EXPIRED_CAIS, 2
    // ERR_LFG_CANT_USE_BATTLEGROUND, and nothing for the rest. These were
    // English reasons of another numbering, in chat.
    switch (error) {
        case 0: {
            const std::string size = packet.hasRemaining(1) ? std::to_string(packet.readUInt8()) : std::string("0");
            gameError(owner_, ErrTo::Error, "ERR_ARENA_NO_TEAM_II", "You are not in a %dv%d arena team", {size, size});
            break;
        }
        case 1: gameError(owner_, ErrTo::Error, "ERR_ARENA_EXPIRED_CAIS", "You may not queue while one or more of your team members is under the effect of restricted play."); break;
        case 2: gameError(owner_, ErrTo::Error, "ERR_LFG_CANT_USE_BATTLEGROUND", "You cannot queue for a battleground or arena while using the dungeon system."); break;
        default: break;
    }
}

void SocialHandler::handlePvpLogData(network::Packet& packet) {
    if (!PvpLogDataParser::parse(packet, bgScoreboard_)) return;
    // Every row's name: from the name cache, or a unit in view.
    const auto fillNames = [this]() {
        for (auto& ps : bgScoreboard_.players) {
            if (const std::string& cached = owner_.lookupName(ps.guid); !cached.empty()) {
                ps.name = cached;
                continue;
            }
            auto ent = owner_.getEntityManager().getEntity(ps.guid);
            if (ent && (ent->getType() == game::ObjectType::PLAYER || ent->getType() == game::ObjectType::UNIT)) {
                auto u = std::static_pointer_cast<game::Unit>(ent);
                if (!u->getName().empty()) ps.name = u->getName();
            }
        }
    };
    fillNames();
    // The scoreboard is drawn from this and asked for it by name -
    // RequestBattlefieldScoreData sends the query, UPDATE_BATTLEFIELD_SCORE is
    // the answer arriving. The client asks for every player it has no name
    // for and announces the board once the last answer is back, found or not
    // (0x0054ca30, then 0x0054aa30); a row announced before its name was a
    // row by nobody until the next update. A newer board takes over.
    const uint32_t generation = ++bgScoreGeneration_;
    bgScorePending_ = 0;
    const auto announce = [this]() {
        if (owner_.addonEventCallbackRef()) owner_.addonEventCallbackRef()("UPDATE_BATTLEFIELD_SCORE", {});
    };
    for (size_t row = 0; row < bgScoreboard_.players.size(); ++row) {
        const auto& ps = bgScoreboard_.players[row];
        if (!ps.name.empty() || ps.guid == 0) continue;
        bgScorePending_ += 1;
        owner_.askNameThen(ps.guid, "pvp log " + std::to_string(generation) + ":" + std::to_string(row),
                           [this, generation, fillNames, announce](bool, const std::string&) {
                               if (generation != bgScoreGeneration_ || bgScorePending_ == 0) return;
                               bgScorePending_ -= 1;
                               bgScoreboard_.namesPending = bgScorePending_;
                               if (bgScorePending_ != 0) return;
                               fillNames();
                               announce();
                           });
    }
    bgScoreboard_.namesPending = bgScorePending_;
    if (bgScorePending_ == 0) announce();
}

// 0x005cf870: DUEL_COUNTDOWN with the seconds left as a system line, then one
// second fewer, and again in a second until none are left. (The client's own
// counter goes on below zero for a countdown under a second; this stops.)
void SocialHandler::sayDuelCountdown() {
    owner_.addSystemChatMessage(interfaceFormat("DUEL_COUNTDOWN", "Duel starting: %d",
                                                {std::to_string(duelCountdownSecondsLeft_)}));
    --duelCountdownSecondsLeft_;
    if (duelCountdownSecondsLeft_ > 0)
        duelCountdownNextAt_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    else
        duelCountdownNextAt_.reset();
}

void SocialHandler::updateDuelCountdown() {
    if (duelCountdownNextAt_ && std::chrono::steady_clock::now() >= *duelCountdownNextAt_) sayDuelCountdown();
}

void SocialHandler::updateReadyCheckTimer() {
    // 0x00573390, run each frame (and at once when the last answer is in,
    // 0x005744f0 / 0x00574880, which the confirm handler above does by moving
    // the deadline into the past). Only for whoever started the check: the
    // summary in chat - who did not answer (RAID_MEMBERS_AFK), else
    // READY_CHECK_ALL_READY or READY_CHECK_FINISHED - and then
    // MSG_RAID_READY_CHECK_FINISHED, which ends the check for everyone.
    if (!readyCheckDeadline_ || std::chrono::steady_clock::now() < *readyCheckDeadline_) return;
    if (readyCheckInitiatorGuid_ == 0 || readyCheckInitiatorGuid_ != owner_.getPlayerGuid()) return;
    readyCheckDeadline_.reset();  // DAT_00beb61c = 0

    std::string afk;
    bool allReady = true;
    for (const auto& member : partyData.members) {
        if (member.guid == owner_.getPlayerGuid()) continue;
        const auto it = readyCheckAnswers_.find(member.guid);
        const ReadyCheckAnswer answer = it != readyCheckAnswers_.end() ? it->second : ReadyCheckAnswer{};
        if (!answer.ready) allReady = false;
        if (answer.waiting && !member.name.empty()) {
            if (!afk.empty()) afk += ", ";  // 0x009fc494
            afk += member.name;
        }
    }
    if (!afk.empty()) {
        owner_.addSystemChatMessage(interfaceFormat("RAID_MEMBERS_AFK", "The following players are Away: %s", {afk}));
    } else if (allReady) {
        owner_.addSystemChatMessage(interfaceString("READY_CHECK_ALL_READY", "Everyone is Ready"));
    } else {
        owner_.addSystemChatMessage(interfaceString("READY_CHECK_FINISHED", "Ready check finished"));
    }

    if (auto* sock = owner_.getSocket(); sock && wireOpcode(Opcode::MSG_RAID_READY_CHECK_FINISHED) != 0xFFFF) {
        network::Packet packet(wireOpcode(Opcode::MSG_RAID_READY_CHECK_FINISHED));
        sock->send(packet);
    }
}

void SocialHandler::updateLogoutCountdown(float deltaTime) {
    // A queue request the server let pass without a word. A realm that keeps
    // a battleground back - ChromieCraft opens the random one at level sixty,
    // and only through a command of its own - drops the join unanswered, and
    // the panel then did nothing at all when its button was pressed.
    if (bgJoinPendingType_ != 0) {
        bgJoinWaitSec_ -= deltaTime;
        if (bgJoinWaitSec_ <= 0.0f) {
            // In the log only: the original has no such notice, and this
            // said an English sentence of its own on screen and in chat.
            LOG_WARNING("Battleground join unanswered: type ", bgJoinPendingType_);
            bgJoinPendingType_ = 0;
        }
    }
    if (loggingOut_ && logoutCountdown_ > 0.0f) {
        logoutCountdown_ -= deltaTime;
        if (logoutCountdown_ < 0.0f) logoutCountdown_ = 0.0f;
    }
    // The bind prompt expires on its own; the server stops asking and the
    // pending bind lapses, so the dialog has to stop offering an answer.
    if (instanceLock_.active) {
        instanceLock_.secondsLeft -= deltaTime;
        if (instanceLock_.secondsLeft <= 0.0f) {
            instanceLock_.secondsLeft = 0.0f;
            instanceLock_.active = false;
            owner_.fireAddonEvent("INSTANCE_LOCK_STOP", {});
        }
    }
}

void SocialHandler::respondInstanceLock(bool accept) {
    // Accepting saves the player to the instance; declining sends them to the
    // graveyard. RespondInstanceLock (0x00613ed0) sends the byte whether a
    // warning runs or not (T512); the realm ignores an answer it did not ask
    // for. A running warning is ended here as before.
    if (!owner_.getSocket()) return;
    network::Packet resp(wireOpcode(Opcode::CMSG_INSTANCE_LOCK_RESPONSE));
    resp.writeUInt8(accept ? 1 : 0);
    owner_.getSocket()->send(resp);

    LOG_INFO("CMSG_INSTANCE_LOCK_RESPONSE: ", accept ? "accepted" : "declined");
    if (!instanceLock_.active) return;
    instanceLock_.active = false;
    owner_.fireAddonEvent("INSTANCE_LOCK_STOP", {});
}

// 0x005219e0: the reason as its line, the name for 9 and 13.
void SocialHandler::sayReferAFriendError(uint32_t reason, const std::string& name) {
    const std::string maxLevel = "60";  // 0x3c, a constant in the original
    switch (reason) {
        case 1: gameError(owner_, ErrTo::Error, "ERR_REFER_A_FRIEND_NOT_REFERRED_BY", "You were not referred by that player."); break;
        case 2: gameError(owner_, ErrTo::Error, "ERR_REFER_A_FRIEND_TARGET_TOO_HIGH", "That player's level is too high."); break;
        case 3: gameError(owner_, ErrTo::Error, "ERR_REFER_A_FRIEND_INSUFFICIENT_GRANTABLE_LEVELS", "You have not earned enough levels to grant any more."); break;
        case 4: gameError(owner_, ErrTo::Error, "ERR_REFER_A_FRIEND_TOO_FAR", "That player is too far away."); break;
        case 5: gameError(owner_, ErrTo::Error, "ERR_REFER_A_FRIEND_DIFFERENT_FACTION", "You cannot grant a level to a character of the opposing faction."); break;
        case 6: gameError(owner_, ErrTo::Error, "ERR_REFER_A_FRIEND_NOT_NOW", "You cannot grant a level to that player right now."); break;
        case 7: gameError(owner_, ErrTo::Error, "ERR_REFER_A_FRIEND_GRANT_LEVEL_MAX_I", "You cannot grant levels to players level %d or higher.", {maxLevel}); break;
        case 8: gameError(owner_, ErrTo::Error, "ERR_GENERIC_NO_TARGET", "You have no target."); break;
        case 9: gameError(owner_, ErrTo::Chat, "ERR_TARGET_NOT_IN_GROUP_S", "%s is not in your party.", {name}); break;
        case 10: gameError(owner_, ErrTo::Error, "ERR_REFER_A_FRIEND_SUMMON_LEVEL_MAX_I", "You can only summon players of level %d or lower.", {maxLevel}); break;
        case 11: gameError(owner_, ErrTo::Error, "ERR_REFER_A_FRIEND_SUMMON_COOLDOWN", "You can only summon your friend once per hour."); break;
        case 12: gameError(owner_, ErrTo::Error, "ERR_REFER_A_FRIEND_INSUF_EXPAN_LVL", "Your friend's account does not have the expansion required."); break;
        case 13: gameError(owner_, ErrTo::Error, "ERR_REFER_A_FRIEND_SUMMON_OFFLINE_S", "%s is offline and cannot be summoned.", {name}); break;
        default: break;
    }
}

void SocialHandler::clearBattlefieldScore() {
    LOG_INFO("Battlefield list and score cleared with the world (0x0054ca50): type was ",
             lastBattlefieldList_.bgTypeId);
    bgScoreboard_ = BgScoreboardData{};
    pvpLogNextAllowed_ = {};   // 0x00bea584: the next score request goes at once
    ++bgScoreGeneration_;   // a name answer for the old board changes nothing
    bgScorePending_ = 0;
    bgScoreFaction_ = -1;
    // The same reset's battlemaster part: no instance selected, no
    // battleground, levels or battlemaster - the list's rewards and its
    // instance ids are left (0x00bea548.., 0x00bea5c0/c4 are not touched).
    selectedBattlefield_ = 0;
    lastBattlefieldList_.bgTypeId = 0;
    lastBattlefieldList_.minLevel = 0;
    lastBattlefieldList_.maxLevel = 0;
    lastBattlefieldList_.battlemasterGuid = 0;
    battlemasterGuid_ = 0;
}

void SocialHandler::resetForWorldEntry() {
    // The server tells a character of its group only when it has one, so the
    // last character's party and raid stayed on the frames of one with none.
    partyData = GroupListData{};
    pendingReadyCheck_ = false;
    readyCheckReadyCount_ = 0;
    readyCheckNotReadyCount_ = 0;
    readyCheckInitiator_.clear();
    readyCheckResults_.clear();
    bgQueues_ = {};
    availableBgs_.clear();
    bgScoreboard_ = BgScoreboardData{};
    bgPlayerPositions_.clear();
    bgJoinPendingType_ = 0;
    arenaTeamStats_.clear();
    arenaTeamRosters_.clear();
    lfgState_ = LfgState::None;
    lfgCompletionReward_ = LfgCompletionReward{};
    lfgDungeonId_ = 0;
    lfgProposalId_ = 0;
    shownProposalId_ = 0;
    lfgProposalValid_ = false;
    lfgProposalDungeonId_ = 0;
    lfgProposalEncountersDone_ = 0;
    lfgPlayerUpdate_ = LfgUpdateBody{};
    lfgPartyUpdate_ = LfgUpdateBody{};
    lfgPartyLocks_.clear();
    lfgPartyLocksReceived_ = false;
    lfgPlayerLocksReceived_ = false;
    lfgWaitTank_ = lfgWaitHealer_ = lfgWaitDps_ = -1;
    lfgNeedTank_ = lfgNeedHealer_ = lfgNeedDps_ = 0;
    lfgBootVictimGuid_ = 0;
    lfgLocks_.clear();
    lfgRewards_.clear();
    lfgProposalMembers_.clear();
    lfgAvgWaitSec_ = lfgMyWaitSec_ = -1;
    lfgQueuedSeconds_ = 0;
    lfgQueuedSince_ = 0.0;
    lfgQueueStatusDungeon_ = 0;
    lfgBootVotes_ = lfgBootTotal_ = lfgBootTimeLeft_ = lfgBootNeeded_ = 0;
    lfgRoleCheckDungeons_.clear();
    lfgRoleCheckMembers_ = 0;
    lfgRoleCheckMemberList_.clear();
    lfgBootInProgress_ = lfgBootDidVote_ = lfgBootMyVote_ = false;
    lfgBootTargetName_.clear();
    lfgBootReason_.clear();
    // The raid browser, as the client's LFG init leaves it (0x0055d440): no
    // list joined and the window empty - else IsListedInLFR held over from
    // the last character and blocked the Dungeon Finder - and the seven sort
    // keys and the listings-first order back as they start.
    clearLfgListWindow();
    lfgJoinedListId_ = 0;
    realGroup_ = RealGroup{};
    groupListSeen_ = {};
    raidRosterHeld_ = false;
    raidPlayerRowEmpty_ = false;
    lfgSortKeys_ = defaultLfgSortKeys();
    lfgListingsFirst_ = true;
}

void SocialHandler::applyRealGroupUpdate(uint8_t groupType, uint32_t count, uint64_t leader) {
    // 0x006cc300: bit 1 of the byte is a raid. Not a raid: the raid count is
    // dropped if there was one and the party count kept (under 5); a raid: its
    // count is the members and the player, 0 for none (under 41). The leader
    // goes with either (0x0052bd60, 0x00572530).
    if ((groupType & 0x2) == 0) {
        realGroup_.raidCount = 0;
        if (count < 5) realGroup_.partyCount = count;
    } else {
        const uint32_t raid = count == 0 ? 0u : count + 1u;
        if (raid < 0x29) realGroup_.raidCount = raid;
    }
    realGroup_.leader = leader;
}

void SocialHandler::resetTransferState() {
    instanceLock_ = InstanceLockPrompt{};
    encounterUnits_.fill(EncounterUnit{});
    raidTargetGuids_.fill(0);
}

// The encounter units (0x00c24300), sorted as 0x005ed750 sorts them with
// 0x005ed5f0 / 0x005ed590: a unit before an empty row, a lower priority
// first, then the earlier place; each unit then takes its row as its place.
void SocialHandler::sortEncounterUnits() {
    std::stable_sort(encounterUnits_.begin(), encounterUnits_.end(),
                     [](const EncounterUnit& a, const EncounterUnit& b) {
                         if (a.guid == 0) return false;
                         if (b.guid == 0) return true;
                         if (a.priority != b.priority) return a.priority < b.priority;
                         return a.place < b.place;
                     });
    for (size_t i = 0; i < encounterUnits_.size(); ++i)
        if (encounterUnits_[i].guid != 0) encounterUnits_[i].place = static_cast<uint8_t>(i);
}

bool SocialHandler::engageEncounterUnit(uint64_t guid, uint8_t priority) {
    // 0x005ed7b0: one already listed is left as it is; else the first empty row.
    for (const auto& u : encounterUnits_)
        if (u.guid == guid) return false;
    for (size_t i = 0; i < encounterUnits_.size(); ++i) {
        if (encounterUnits_[i].guid != 0) continue;
        encounterUnits_[i] = EncounterUnit{guid, priority, static_cast<uint8_t>(i)};
        break;
    }
    sortEncounterUnits();
    return true;
}

bool SocialHandler::disengageEncounterUnit(uint64_t guid) {
    // 0x005ed870: only one listed.
    for (auto& u : encounterUnits_) {
        if (u.guid != guid) continue;
        u = EncounterUnit{};
        sortEncounterUnits();
        return true;
    }
    return false;
}

bool SocialHandler::setEncounterUnitPriority(uint64_t guid, uint8_t priority) {
    // 0x005ed930 type 2: only one listed.
    for (auto& u : encounterUnits_) {
        if (u.guid != guid) continue;
        u.priority = priority;
        sortEncounterUnits();
        return true;
    }
    return false;
}

// ============================================================
// Moved opcode handlers (from GameHandler::registerOpcodeHandlers)
// ============================================================

void SocialHandler::handleInitializeFactions(network::Packet& packet) {
    if (!packet.hasRemaining(4)) return;
    uint32_t count = packet.readUInt32();
    size_t needed = static_cast<size_t>(count) * 5;
    if (!packet.hasRemaining(needed)) { packet.skipAll(); return; }
    owner_.initialFactionsRef().clear();
    owner_.initialFactionsRef().reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        GameHandler::FactionStandingInit fs{};
        fs.flags = packet.readUInt8();
        fs.standing = static_cast<int32_t>(packet.readUInt32());
        owner_.initialFactionsRef().push_back(fs);
    }
    // Also keyed by faction, which is how everything that draws a standing
    // asks for one. This packet is indexed by ReputationListID and the map is
    // indexed by faction id, and only SMSG_SET_FACTION_STANDING wrote to the
    // map - so a standing was known from login and unreadable until it next
    // moved. The reputation tab drew every bar empty at Neutral however much
    // the character had earned, and so did this client's own panel and the
    // watched-faction bar, all three reading the same empty map.
    //
    // And each made whole: the packet carries what has been earned, and the
    // standing is that on top of where the faction starts for this race and
    // class. See factionBaseReputation.
    owner_.loadFactionNameCache();
    for (size_t repListId = 0; repListId < owner_.initialFactionsRef().size(); ++repListId) {
        const uint32_t factionId =
            owner_.getFactionIdByRepListId(static_cast<uint32_t>(repListId));
        if (factionId == 0) continue;
        auto& standing = owner_.initialFactionsRef()[repListId].standing;
        standing += owner_.factionBaseReputation(factionId);
        owner_.factionStandingsRef()[factionId] = standing;
    }
    LOG_INFO("Reputation: ", owner_.initialFactionsRef().size(),
             " factions initialised, ", owner_.factionStandingsRef().size(),
             " resolved to a faction id");
    // Whether each faction with a standing is hostile is the at-war flag this
    // packet carries, so units judged before it arrived are judged again.
    owner_.refreshUnitHostility();
    // 0x005d2e30 ends in event 0x16a, UPDATE_FACTION: the reputation tab and
    // the watched-faction bar redraw from the list that has just arrived.
    owner_.fireAddonEvent("UPDATE_FACTION", {});
}

void SocialHandler::handleSetFactionStanding(network::Packet& packet) {
    // Expansion wire layouts differ before the shared count + entries payload:
    //   Classic: count
    //   TBC:     RAF bonus (float), count
    //   WotLK:   RAF bonus (float), showVisual (uint8), count
    // Treating WotLK's first float byte as showVisual shifted the entire packet,
    // producing bogus counts, faction names, standings, and chat messages.
    float rafBonus = 0.0f;
    bool showVisual = false;
    if (isActiveExpansion("wotlk")) {
        if (!packet.hasRemaining(9)) return;
        rafBonus = packet.readFloat();
        showVisual = packet.readUInt8() != 0;
    } else if (isActiveExpansion("tbc")) {
        if (!packet.hasRemaining(8)) return;
        rafBonus = packet.readFloat();
    } else if (!packet.hasRemaining(4)) {
        return;
    }

    uint32_t count = packet.readUInt32();
    count = std::min(count, 128u);
    owner_.loadFactionNameCache();
    bool rose = false;
    // 0x005d20a0's local flags for the whole packet: a faction newly listed
    // (0x005d08d0 answered 1) keeps every later rank line of the packet quiet,
    // and a rank or at-war change re-judges the reactions once at the end.
    bool listedOne = false;
    bool reactions = false;
    for (uint32_t i = 0; i < count && packet.hasRemaining(8); ++i) {
        // The packet carries Faction.dbc ReputationListID, not the faction ID.
        uint32_t repListId = packet.readUInt32();
        int32_t  standing  = static_cast<int32_t>(packet.readUInt32());

        uint32_t factionId = owner_.getFactionIdByRepListId(repListId);
        if (factionId == 0) {
            LOG_WARNING("SMSG_SET_FACTION_STANDING: unknown repListId=", repListId,
                        " standing=", standing);
            continue;
        }
        // Earned only, as at login: the whole is this on top of the start.
        standing += owner_.factionBaseReputation(factionId);

        int32_t  oldStanding = 0;
        // The faction's flags as the list keeps them (+4 of the entry,
        // 0x00c22b74), for the lines below and the ones this changes.
        uint8_t* flagsAt = repListId < owner_.initialFactionsRef().size()
            ? &owner_.initialFactionsRef()[repListId].flags : nullptr;
        uint8_t flags = flagsAt ? *flagsAt : 0;
        // Which gain line 0x0050b8c0 prints (0x005d20a0): only the packet's
        // first faction, and only one not hidden - the others, spilled over
        // from it, are silent - unless the faction carries 0x40, whose gain
        // is always told: in the generic, amountless form when hidden.
        int gainLine = 0;
        if ((flags & 0x40) == 0) {
            if (i == 0 && (flags & GameHandler::FACTION_FLAG_HIDDEN) == 0) gainLine = 1;
        } else {
            gainLine = (flags & GameHandler::FACTION_FLAG_HIDDEN) ? 2 : 1;
        }
        // SMSG_INITIALIZE_FACTIONS is indexed by ReputationListID and supplies the
        // standing before incremental updates. Without using it, the first message
        // reports the character's entire accumulated reputation as the gained amount.
        if (repListId < owner_.initialFactionsRef().size()) {
            oldStanding = owner_.initialFactionsRef()[repListId].standing;
            owner_.initialFactionsRef()[repListId].standing = standing;
        } else {
            auto it = owner_.factionStandingsRef().find(factionId);
            if (it != owner_.factionStandingsRef().end()) oldStanding = it->second;
        }
        owner_.factionStandingsRef()[factionId] = standing;
        int32_t delta = standing - oldStanding;
        if (delta != 0) {
            std::string name = owner_.getFactionName(factionId);
            // FACTION_STANDING_INCREASED or _DECREASED with the faction and
            // the amount, _INCREASED_BONUS with a Recruit-A-Friend bonus, as
            // CHAT_MSG_COMBAT_FACTION_CHANGE and nothing else (0x0050b8c0).
            // This was English, said twice - once as a system line besides.
            std::string line;
            const std::string amount = std::to_string(std::abs(delta));
            if (gainLine == 2) {
                line = delta < 0
                    ? interfaceFormat("FACTION_STANDING_DECREASED_GENERIC", "Reputation with %s decreased.", {name})
                    : interfaceFormat("FACTION_STANDING_INCREASED_GENERIC", "Reputation with %s increased.", {name});
            } else if (delta < 0) {
                line = interfaceFormat("FACTION_STANDING_DECREASED",
                    "Your %s reputation has decreased by %d.", {name, amount});
            } else if (rafBonus > 0.0f) {
                // The one format with a %.1f, which luaFormat does not take:
                // the bonus goes in first.
                std::string fmt = interfaceString("FACTION_STANDING_INCREASED_BONUS",
                    "Reputation with %s increased by %d. (+%.1f Refer-A-Friend bonus)");
                char bonus[32];
                std::snprintf(bonus, sizeof(bonus), "%.1f", core::halfUp(rafBonus, 1));
                if (const auto at = fmt.find("%.1f"); at != std::string::npos) fmt.replace(at, 4, bonus);
                line = chat_channels::luaFormat(fmt, {name, amount});
            } else {
                line = interfaceFormat("FACTION_STANDING_INCREASED",
                    "Reputation with %s increased by %d.", {name, amount});
            }
            // Nothing watches the faction whose reputation just moved: the
            // original client's watched faction is the realm's field
            // (PLAYER_FIELD_WATCHED_FACTION_INDEX), which only a click on the
            // reputation frame's checkbox and the CMSG it sends can change.
            if (owner_.repChangeCallbackRef()) owner_.repChangeCallbackRef()(name, delta, standing);
            if (gainLine != 0) owner_.addLocalChatLine(ChatType::COMBAT_FACTION_CHANGE, line);
            // 0x0074d460(0x24, ...) beside it, where it has the amount.
            if (gainLine == 1)
                owner_.fireAddonEventValues("COMBAT_TEXT_UPDATE", {
                    combat_log::Arg::str("FACTION"), combat_log::Arg::str(name), combat_log::Arg::num(delta)});
        }
        // The standing's rank, before and after (0x005d0600), and what it
        // does to the flags and the list (0x005d20a0).
        const int oldRank = reputationStandingFor(oldStanding).id - 1;
        const int newRank = reputationStandingFor(standing).id - 1;
        // FACTION_STANDING_CHANGED, a system line (0x0050ba10): the rank's
        // label in the player's gender, and the faction.
        auto standingChanged = [&](int rank) {
            const std::string key = "FACTION_STANDING_LABEL" + std::to_string(rank + 1);
            std::string label;
            if (owner_.lookupPlayerGender(owner_.getPlayerGuid()) == 1)
                label = interfaceString((key + "_FEMALE").c_str(), nullptr);
            if (label.empty()) label = interfaceString(key.c_str(), reputationRankName(static_cast<uint32_t>(rank)));
            owner_.addLocalChatLine(ChatType::SYSTEM,
                interfaceFormat("FACTION_STANDING_CHANGED", "You are now %s with %s.",
                                {label, owner_.getFactionName(factionId)}));
        };
        // A faction neither shown nor hidden is shown from now on, and joins
        // the list with its standing told (0x005d08d0 with 1).
        if (flagsAt && (flags & (GameHandler::FACTION_FLAG_VISIBLE | GameHandler::FACTION_FLAG_HIDDEN)) == 0) {
            flags |= GameHandler::FACTION_FLAG_VISIBLE;
            listedOne = true;
            standingChanged(newRank);
        }
        // Below Unfriendly is war; a rise to Unfriendly or better ends it.
        if (newRank < 2) flags |= GameHandler::FACTION_FLAG_AT_WAR;
        else if (oldRank < newRank) flags &= static_cast<uint8_t>(~GameHandler::FACTION_FLAG_AT_WAR);
        // A new rank is told for a faction not hidden, and not forced
        // invisible unless flag 0x80 says otherwise - but not once any faction
        // of this packet has just joined the list.
        if (newRank != oldRank && (flags & GameHandler::FACTION_FLAG_HIDDEN) == 0 &&
            ((flags & GameHandler::FACTION_FLAG_INVISIBLE_FORCED) == 0 || (flags & 0x80) != 0)) {
            if (!listedOne) standingChanged(newRank);
            rose = rose || newRank > oldRank;
        }
        if (newRank != oldRank) reactions = true;
        if (flagsAt && *flagsAt != flags) {
            if ((*flagsAt ^ flags) & GameHandler::FACTION_FLAG_AT_WAR) reactions = true;
            *flagsAt = flags;
        }
    }
    // 0x005d20a0: with the player's object, a new rank or war re-judges the
    // reactions (0x0071f8f0(0): UNIT_FACTION, quest givers asked again);
    // "HARDCODED Reputation" on the player for a rank risen, where the server
    // says so; reputation's tutorial, past level 9.
    // (reactionsChanged tells nothing without the player's object either.)
    if (reactions) reactionsChanged(owner_);
    if (owner_.getEntityManager().getEntity(owner_.getPlayerGuid())) {
        if (rose && showVisual) owner_.playUnitEffect(owner_.getPlayerGuid(), GameHandler::UnitEffect::Reputation);
        if (owner_.getPlayerLevel() > 9) owner_.triggerTutorial(0xf);
    }
    // UPDATE_FACTION (0x16a) once per packet, whatever it held.
    owner_.fireAddonEvent("UPDATE_FACTION", {});
}

void SocialHandler::handleSetFactionAtWar(network::Packet& packet) {
    if (!packet.hasRemaining(5)) { packet.skipAll(); return; }
    uint32_t repListId = packet.readUInt32();
    uint8_t  setAtWar  = packet.readUInt8();
    if (repListId < owner_.initialFactionsRef().size()) {
        // 0x005d0850 tests the byte's bit 2 (the at-war flag), then says
        // UPDATE_FACTION (0x16a) - the reputation frame's at-war box reads
        // it - and re-judges the reactions (0x0071f8f0(0)).
        if (setAtWar & 0x02)
            owner_.initialFactionsRef()[repListId].flags |=  GameHandler::FACTION_FLAG_AT_WAR;
        else
            owner_.initialFactionsRef()[repListId].flags &= ~GameHandler::FACTION_FLAG_AT_WAR;
        owner_.fireAddonEvent("UPDATE_FACTION", {});
        reactionsChanged(owner_);
    }
}

void SocialHandler::handleSetFactionVisible(network::Packet& packet) {
    // 0x005d2050: the packet is the ReputationListID alone. A faction not yet
    // shown is shown from now on and joins the list with its standing told
    // (0x005d08d0 with 1: FACTION_STANDING_CHANGED). This read a visibility
    // byte after it that the packet does not carry, so it took nothing.
    if (!packet.hasRemaining(4)) { packet.skipAll(); return; }
    const uint32_t repListId = packet.readUInt32();
    packet.skipAll();
    if (repListId >= owner_.initialFactionsRef().size()) return;
    auto& flags = owner_.initialFactionsRef()[repListId].flags;
    if (flags & GameHandler::FACTION_FLAG_VISIBLE) return;
    flags |= GameHandler::FACTION_FLAG_VISIBLE;
    const uint32_t factionId = owner_.getFactionIdByRepListId(repListId);
    if (factionId == 0) return;
    const int rank = reputationStandingFor(owner_.initialFactionsRef()[repListId].standing).id - 1;
    const std::string key = "FACTION_STANDING_LABEL" + std::to_string(rank + 1);
    std::string label;
    if (owner_.lookupPlayerGender(owner_.getPlayerGuid()) == 1)
        label = interfaceString((key + "_FEMALE").c_str(), nullptr);
    if (label.empty()) label = interfaceString(key.c_str(), reputationRankName(static_cast<uint32_t>(rank)));
    owner_.addLocalChatLine(ChatType::SYSTEM,
        interfaceFormat("FACTION_STANDING_CHANGED", "You are now %s with %s.",
                        {label, owner_.getFactionName(factionId)}));
    owner_.fireAddonEvent("UPDATE_FACTION", {});
}

void SocialHandler::handleGroupSetLeader(network::Packet& packet) {
    if (!packet.hasData()) return;
    std::string leaderName = packet.readString();
    const auto& pd = mutablePartyData();
    // 0x006cbd70: the name against the player's own (0x0076ea40, without
    // case) picks ERR_NEW_LEADER_YOU or ERR_NEW_LEADER_S naming them, system
    // lines - and in a dungeon-finder group (the restriction flag at
    // 0xbd19a8, the roster's lfgRestricted) the guide lines ERR_NEW_GUIDE_YOU
    // and ERR_NEW_GUIDE_S instead.
    //
    // It stores nothing and fires nothing: the new leader arrives on the
    // roster the server sends straight after, and that is where
    // PARTY_LEADER_CHANGED comes from (0x0052bc80).
    if (!leaderName.empty()) {
        auto lower = [](std::string v) {
            for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return v;
        };
        const bool you = lower(leaderName) == lower(ownName(owner_));
        if (pd.lfgRestricted) {
            if (you) gameError(owner_, ErrTo::Chat, "ERR_NEW_GUIDE_YOU", "You are now the group guide.");
            else gameError(owner_, ErrTo::Chat, "ERR_NEW_GUIDE_S", "%s is now the group guide.", {leaderName});
        } else {
            if (you) gameError(owner_, ErrTo::Chat, "ERR_NEW_LEADER_YOU", "You are now the group leader.");
            else gameError(owner_, ErrTo::Chat, "ERR_NEW_LEADER_S", "%s is now the group leader.", {leaderName});
        }
    }
}

// ============================================================
// Minimap Ping
// ============================================================

void SocialHandler::sendMinimapPing(float wowX, float wowY) {
    if (owner_.getState() != WorldState::IN_WORLD) return;
    // PingLocation (0x0057ed70) sends only in a party or raid (0xbd1948,
    // 0xbeb608), and announces the ping here either way (0x0057eb80).
    if (owner_.isInGroup()) {
        // MSG_MINIMAP_PING (CMSG direction): float posX + float posY
        // Server convention: posX = east/west axis = canonical Y (west)
        //                    posY = north/south axis = canonical X (north)
        const float serverX = wowY;  // canonical Y (west) → server posX
        const float serverY = wowX;  // canonical X (north) → server posY

        network::Packet pkt(wireOpcode(Opcode::MSG_MINIMAP_PING));
        pkt.writeFloat(serverX);
        pkt.writeFloat(serverY);
        owner_.getSocket()->send(pkt);
    }

    // Add ping locally so the sender sees their own ping immediately
    GameHandler::MinimapPing localPing;
    localPing.senderGuid = owner_.activeCharacterGuidRef();
    localPing.wowX       = wowX;
    localPing.wowY       = wowY;
    localPing.age        = 0.0f;
    owner_.minimapPingsRef().push_back(localPing);
    owner_.announceMinimapPing(localPing.senderGuid, wowX, wowY);
}

// ============================================================
// Summon Request
// ============================================================

void SocialHandler::handleSummonRequest(network::Packet& packet) {
    if (!packet.hasRemaining(16)) return;

    const uint64_t summoner     = packet.readUInt64();
    uint32_t zoneId             = packet.readUInt32();
    uint32_t timeoutMs          = packet.readUInt32();
    // 0x006d8680: a dead player or a ghost (vtable +0x128) answers at once
    // with CMSG_SUMMON_RESPONSE (that summoner, 0) and keeps nothing.
    if (owner_.isPlayerDead() || owner_.isPlayerGhost()) {
        if (owner_.getSocket()) {
            network::Packet pkt(wireOpcode(Opcode::CMSG_SUMMON_RESPONSE));
            pkt.writeUInt64(summoner);
            pkt.writeUInt8(0);
            owner_.getSocket()->send(pkt);
        }
        return;
    }
    owner_.summonerGuidRef()        = summoner;
    // The request names where the player would land, as an AreaTable id. The
    // client keeps all of it - the guid pair, this id, and `now + the length it
    // was given` as one stamp (0x00513bf0, which then fires CONFIRM_SUMMON) - and
    // GetSummonConfirmAreaName (0x00516580) answers that id back as the row's
    // localized name (the name column of the AreaTable record it looks the id up
    // in, +0x2c), or the empty string for an id with no row (0x009e14ff holds a
    // bare NUL). The popup prints the name into a sentence, so an id kept only
    // for the log left the player reading "summoning you to ."
    owner_.summonAreaIdRef()        = zoneId;
    owner_.summonTimeoutSecRef()    = timeoutMs / 1000.0f;
    owner_.pendingSummonRequestRef()= true;

    owner_.summonerNameRef().clear();
    if (auto* unit = owner_.getUnitByGuid(owner_.summonerGuidRef())) {
        owner_.summonerNameRef() = unit->getName();
    }
    if (owner_.summonerNameRef().empty()) {
        owner_.summonerNameRef() = owner_.lookupName(owner_.summonerGuidRef());
    }
    // Nothing to invent when neither the unit nor the name cache knows the
    // caster: GetSummonConfirmSummoner (0x00516510) reads its guid store on every
    // call and answers the empty string when the guid has no record there - and
    // asks that store *without* the flag that would query the server for the name
    // (0x0067d770 queues a query only through that flag). A guid printed as a
    // name is a name the realm never gave; the binding asks again per call, so a
    // name learned in the meantime still reaches the sentence.
    char guidText[32];
    std::snprintf(guidText, sizeof(guidText), "0x%llX",
                  static_cast<unsigned long long>(owner_.summonerGuidRef()));

    // CONFIRM_SUMMON and its popup, which names the summoner and the place;
    // no chat line (0x006d8680). This printed "X is summoning you to Y.".
    LOG_INFO("SMSG_SUMMON_REQUEST: summoner=", owner_.summonerNameRef(), " guid=", guidText,
             " zoneId=", zoneId, " timeout=", owner_.summonTimeoutSecRef(), "s");
    owner_.fireAddonEvent("CONFIRM_SUMMON", {});
}

/// Both answers to a summon: who summoned, then yes or no.
///
/// HandleSummonResponseOpcode reads `ObjectGuid summoner_guid` and then a bool,
/// nine bytes. Both answers were a single byte, so the server had one byte
/// where it wanted eight, ran off the end of the buffer and dropped the packet
/// - accepting a summon has never once reached it, and neither has declining
/// one. The same mistake as the battlefield answers below, made next door.
///
/// The guid is the one SMSG_SUMMON_REQUEST arrived with, which is already kept
/// so the message can name whoever cast it.
//
/// Neither answer forgets the summon (0x0051b050 / 0x0051b110 write nothing):
/// its time left runs on until it ends or SMSG_SUMMON_CANCEL.
void SocialHandler::sendSummonResponse(bool accept) {
    if (!owner_.getSocket()) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_SUMMON_RESPONSE));
    pkt.writeUInt64(owner_.summonerGuidRef());
    pkt.writeUInt8(accept ? 1 : 0);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::acceptSummon() {
    // ConfirmSummon (0x0051b050) asks nothing of a pending summon - it answers
    // the stored summoner, whoever that is - but never while the player is
    // dead or a ghost (vtable +0x128) or UNIT_FIELD_FLAGS holds STUNNED
    // 0x40000, FLEEING 0x800000, CONFUSED 0x400000 or IN_COMBAT 0x80000.
    if (owner_.isPlayerDead() || owner_.isPlayerGhost()) return;
    if (const auto me = owner_.getEntityManager().getEntity(owner_.getPlayerGuid())) {
        const uint16_t flags = fieldIndex(UF::UNIT_FIELD_FLAGS);
        if (flags != 0xFFFF && (me->getField(flags) & (0x40000u | 0x800000u | 0x400000u | 0x80000u)) != 0)
            return;
    }
    // ConfirmSummon and CancelSummon answer and say nothing (0x0051b050,
    // 0x0051b110); these printed "Accepting summon..." and "Summon declined."
    sendSummonResponse(true);
    LOG_INFO("Accepted summon from ", owner_.summonerNameRef());
}

void SocialHandler::declineSummon() {
    sendSummonResponse(false);
}

// ============================================================
// Battlefield Manager
// ============================================================

/// All three battlefield answers carry the battle id first.
///
/// HandleBfEntryInviteResponse reads `uint32 BattleId >> uint8 Accepted` and
/// the exit request reads a battle id alone. Both answers used to be a single
/// byte, so the server read the accept flag as the low byte of a battle id,
/// ran out of buffer and dropped the packet - accepting a Wintergrasp
/// invitation had never once reached it.
void SocialHandler::sendBfMgrResponse(Opcode op, uint32_t battleId, bool accept,
                                      bool withFlag) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    // 0x0054d4f0 / 0x0054d590 / 0x0054d630 / 0x0054d6d0: only with the
    // active player's object (0x004d4db0).
    if (!owner_.getEntityManager().getEntity(owner_.getPlayerGuid())) return;
    network::Packet pkt(wireOpcode(op));
    pkt.writeUInt32(battleId);
    if (withFlag) pkt.writeUInt8(accept ? 1 : 0);
    owner_.getSocket()->send(pkt);
}

// BattlefieldMgrEntryInviteResponse(battleId, accept) (0x0054e160 ->
// 0x0054d4f0): CMSG_BATTLEFIELD_MGR_ENTRY_INVITE_RESPONSE with the battle the
// caller named and the answer, asked whatever is pending.
void SocialHandler::respondBfMgrEntryInvite(uint32_t battleId, bool accept) {
    sendBfMgrResponse(Opcode::CMSG_BATTLEFIELD_MGR_ENTRY_INVITE_RESPONSE, battleId, accept, true);
    owner_.bfMgrInvitePendingRef() = false;
    LOG_INFO("respondBfMgrEntryInvite: battle ", battleId, accept ? " accepted" : " declined");
}

void SocialHandler::respondBfMgrQueueInvite(uint32_t battleId, bool accept) {
    sendBfMgrResponse(Opcode::CMSG_BATTLEFIELD_MGR_QUEUE_INVITE_RESPONSE,
                      battleId, accept, true);
    owner_.bfMgrInvitePendingRef() = false;
    LOG_INFO("respondBfMgrQueueInvite: battle ", battleId,
             accept ? " accepted" : " declined");
}

// SilenceMember / UnSilenceMember (0x0052d9c0 / 0x0052daf0) and the group
// branch of ChannelSilenceVoice / ChannelUnSilenceVoice (0x00500d80): in a
// group only; `target` is what 0x00520190 (mask 0x10, prefix match) made of
// `name` - a unit token first, then the party's or the raid's list - and none
// is ERR_TARGET_NOT_IN_GROUP_S (0x51) with the name.
void SocialHandler::silenceGroupMember(const std::string& name, uint64_t target, bool silence) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (!owner_.isInGroup()) return;
    const auto& party = owner_.getPartyData();
    if (target == 0) {
        gameError(owner_, ErrTo::Chat, "ERR_TARGET_NOT_IN_GROUP_S", "%s is not in your party.", {name});
        return;
    }
    // The party's leader; in a raid its leader or an assistant (0x00572740).
    const uint64_t self = owner_.getPlayerGuid();
    bool allowed = party.leaderGuid == self;
    if (!allowed && party.groupType == 1) {
        constexpr uint8_t kAssistant = 0x01;
        for (const auto& m : party.members) {
            if (m.guid == self) { allowed = (m.flags & kAssistant) != 0; break; }
        }
    }
    if (!allowed) return;
    // The byte after the guid: whether the map is a battleground or an arena
    // (0x00572f50, Map.dbc InstanceType 3 or 4).
    const int instanceType = owner_.currentMapInstanceType();
    network::Packet pkt(wireOpcode(silence ? Opcode::CMSG_PARTY_SILENCE : Opcode::CMSG_PARTY_UNSILENCE));
    pkt.writeUInt64(target);
    pkt.writeUInt8((instanceType == 3 || instanceType == 4) ? 1 : 0);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::requestBfMgrQueue(uint32_t battleId) {
    sendBfMgrResponse(Opcode::CMSG_BATTLEFIELD_MGR_QUEUE_REQUEST, battleId, false, false);
    LOG_INFO("requestBfMgrQueue: battle ", battleId);
}

void SocialHandler::requestBfMgrExit(uint32_t battleId) {
    sendBfMgrResponse(Opcode::CMSG_BATTLEFIELD_MGR_EXIT_REQUEST,
                      battleId, false, false);
    LOG_INFO("requestBfMgrExit: battle ", battleId);
}

// ============================================================
// Calendar
// ============================================================

void SocialHandler::inviteToCalendarEvent(uint64_t eventId, uint64_t inviteId,
                                          const std::string& name,
                                          bool isPreInvite, bool isGuildEvent) {
    if (!owner_.isInWorld()) return;
    // eventId, inviteId, name, isPreInvite, isGuildEvent - CalendarHandler.cpp:515.
    // The two flags are ByteBuffer bools, which are one byte each on the wire.
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_EVENT_INVITE));
    pkt.writeUInt64(eventId);
    pkt.writeUInt64(inviteId);
    pkt.writeString(name);
    pkt.writeUInt8(isPreInvite ? 1 : 0);
    pkt.writeUInt8(isGuildEvent ? 1 : 0);
    owner_.getSocket()->send(pkt);
    LOG_INFO("inviteToCalendarEvent: '", name, "' to event ", eventId,
             isPreInvite ? " (before it is created)" : "");
}

void SocialHandler::massInviteGuildToCalendarEvent(uint32_t minLevel,
                                                   uint32_t maxLevel,
                                                   uint32_t minRank) {
    if (!owner_.isInWorld()) return;
    // Its own opcode, not an invite with the name left out: the server picks
    // the members itself from these three bounds and never sees a name
    // (CalendarHandler.cpp:198, and Guild::MassInviteToEvent behind it).
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_GUILD_FILTER));
    pkt.writeUInt32(minLevel);
    pkt.writeUInt32(maxLevel);
    pkt.writeUInt32(minRank);
    owner_.getSocket()->send(pkt);
    LOG_INFO("massInviteGuildToCalendarEvent: levels ", minLevel, "-", maxLevel,
             ", rank ", minRank, " and above");
}

void SocialHandler::updateCalendarEvent(uint64_t eventId, uint64_t inviteId,
                                        const CalendarEventDraft& draft) {
    if (!owner_.isInWorld()) return;
    // The body of adding up to the flags, with the event and invite ids in
    // front of it and no invite list after (CalendarHandler.cpp:360).
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_UPDATE_EVENT));
    pkt.writeUInt64(eventId);
    pkt.writeUInt64(inviteId);
    pkt.writeString(draft.title);
    pkt.writeString(draft.description);
    pkt.writeUInt8(draft.type);
    pkt.writeUInt8(draft.repeatOption);
    pkt.writeUInt32(draft.maxInvites);
    pkt.writeUInt32(static_cast<uint32_t>(draft.dungeonId));
    pkt.writeUInt32(packWowPackedTime(draft.eventTime));
    pkt.writeUInt32(calendarLockoutPacked(draft));
    pkt.writeUInt32(draft.flags);
    owner_.getSocket()->send(pkt);
    LOG_INFO("updateCalendarEvent: ", eventId, " '", draft.title, "'");
}

void SocialHandler::removeCalendarEvent(uint64_t eventId, uint64_t inviteId, uint32_t trailer,
                                        bool trailerIsByte) {
    if (!owner_.isInWorld()) return;
    // The server reads the id and discards the rest. The client writes the
    // rest as it has it: the open event's removal a byte, whether it is a
    // guild's (0x005f1e30), a calendar row's the row's flags (0x005bc6d0).
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_REMOVE_EVENT));
    pkt.writeUInt64(eventId);
    pkt.writeUInt64(inviteId);
    if (trailerIsByte) pkt.writeUInt8(static_cast<uint8_t>(trailer));
    else pkt.writeUInt32(trailer);
    owner_.getSocket()->send(pkt);
    LOG_INFO("removeCalendarEvent: ", eventId);
}

void SocialHandler::setCalendarInviteStatus(uint64_t inviteeGuid,
                                            uint64_t eventId, uint64_t inviteId,
                                            uint64_t ownInviteId, uint32_t status) {
    if (!owner_.isInWorld()) return;
    // packedGuid invitee, eventId, inviteId, ownerInviteId, status
    // (CalendarHandler.cpp:695). Setting someone *else's* status, which is what
    // an event's owner does to confirm or bench them - the player's own answer
    // is CMSG_CALENDAR_EVENT_RSVP and a different packet entirely.
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_EVENT_STATUS));
    pkt.writePackedGuid(inviteeGuid);
    pkt.writeUInt64(eventId);
    pkt.writeUInt64(inviteId);
    pkt.writeUInt64(ownInviteId);   // the event's +0x28 (0x005f2750)
    // A word, as 0x005f2750 writes it (0x0047b0a0) - not a byte.
    pkt.writeUInt32(status);
    owner_.getSocket()->send(pkt);
    LOG_INFO("setCalendarInviteStatus: invitee ", inviteeGuid, " status ", status);
}

void SocialHandler::setCalendarInviteModerator(uint64_t inviteeGuid,
                                               uint64_t eventId,
                                               uint64_t inviteId, uint64_t ownInviteId,
                                               uint32_t rank) {
    if (!owner_.isInWorld()) return;
    // The same shape with a rank in place of the status
    // (CalendarHandler.cpp:727).
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_EVENT_MODERATOR_STATUS));
    pkt.writePackedGuid(inviteeGuid);
    pkt.writeUInt64(eventId);
    pkt.writeUInt64(inviteId);
    pkt.writeUInt64(ownInviteId);   // the event's +0x28 (0x005f2860)
    // A word, as 0x005f2860 writes it (0x0047b0a0) - not a byte.
    pkt.writeUInt32(rank);
    owner_.getSocket()->send(pkt);
    LOG_INFO("setCalendarInviteModerator: invitee ", inviteeGuid, " rank ", rank);
}

void SocialHandler::requestCalendarEvent(uint64_t eventId) {
    if (!owner_.isInWorld()) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_GET_EVENT));
    pkt.writeUInt64(eventId);
    owner_.getSocket()->send(pkt);
    LOG_INFO("requestCalendarEvent: ", eventId);
}

void SocialHandler::createCalendarEvent(const CalendarEventDraft& draft, uint32_t flags,
                                        const std::vector<CalendarEventInvitee>& invitees) {
    if (!owner_.isInWorld()) return;
    // As 0x005f1b90 writes it, the new event's invite list and all
    // (writeCalendarAddEvent). Without the list the server read past the end
    // of every event but an announcement and made nothing.
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_ADD_EVENT));
    writeCalendarAddEvent(pkt, draft, flags, invitees);
    owner_.getSocket()->send(pkt);
    LOG_INFO("createCalendarEvent: '", draft.title, "' type ", draft.type,
             " on ", draft.eventTime.day, "/", draft.eventTime.month, "/",
             draft.eventTime.fullYear(), ", ", invitees.size(), " invited");
}

void SocialHandler::copyCalendarEvent(uint64_t eventId, uint64_t inviteId, uint32_t packedTime) {
    if (!owner_.isInWorld()) return;
    // CMSG_CALENDAR_COPY_EVENT (0x005bc870): the event, the invite id it was
    // copied with, and the new date.
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_COPY_EVENT));
    pkt.writeUInt64(eventId);
    pkt.writeUInt64(inviteId);
    pkt.writeUInt32(packedTime);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::respondToCalendarInvite(uint64_t eventId, uint64_t inviteId,
                                            uint32_t status) {
    if (!owner_.isInWorld()) return;
    // uint64 eventId, uint64 inviteId, uint32 status - CalendarHandler.cpp:630.
    // The status is a CalendarInviteStatus: 1 accepted, 2 declined, 8
    // tentative, 9 removed. The server answers with an event-status alert and
    // clears the pending action, so nothing is assumed here.
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_EVENT_RSVP));
    pkt.writeUInt64(eventId);
    pkt.writeUInt64(inviteId);
    pkt.writeUInt32(status);
    owner_.getSocket()->send(pkt);
    LOG_INFO("respondToCalendarInvite: event ", eventId, " invite ", inviteId,
             " status ", status);
}

// OpenCalendar (0x005bd7e0): CMSG_CALENDAR_GET_CALENDAR once a session
// (0x005bbb40 sets 0x00c207f1, which only 0x005c4240 clears) - and no
// pending count here (T495): that goes at the first world entry.
void SocialHandler::requestCalendar() {
    if (!owner_.isInWorld() || !owner_.getSocket() || calendarAsked_) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_CALENDAR_GET_CALENDAR));
    owner_.getSocket()->send(pkt);
    calendarAsked_ = true;
    LOG_INFO("requestCalendar: sent CMSG_CALENDAR_GET_CALENDAR");
}

void SocialHandler::requestCalendarPendingCount() {
    if (!owner_.getSocket()) return;
    network::Packet numPkt(wireOpcode(Opcode::CMSG_CALENDAR_GET_NUM_PENDING));
    owner_.getSocket()->send(numPkt);
}

// ============================================================
// Methods moved from GameHandler
// ============================================================

void SocialHandler::sendSetDifficulty(uint32_t difficulty, bool raid) {
    if (!owner_.isInWorld()) {
        LOG_WARNING("Cannot change difficulty: not in world");
        return;
    }

    // MSG_SET_DUNGEON_DIFFICULTY, not CMSG_CHANGEPLAYER_DIFFICULTY. The latter
    // is a real opcode number and the server registers it with Handle_NULL and
    // STATUS_NEVER - it is read off the wire and discarded - so every
    // difficulty change ever sent from here went nowhere. Both of the real ones
    // carry a single uint32 mode.
    const Opcode op = raid ? Opcode::MSG_SET_RAID_DIFFICULTY
                           : Opcode::MSG_SET_DUNGEON_DIFFICULTY;
    network::Packet packet(wireOpcode(op));
    packet.writeUInt32(difficulty);
    owner_.getSocket()->send(packet);
    LOG_INFO(raid ? "MSG_SET_RAID_DIFFICULTY sent: difficulty="
                  : "MSG_SET_DUNGEON_DIFFICULTY sent: difficulty=", difficulty);
}

void SocialHandler::toggleHelm() {
    if (!owner_.isInWorld()) {
        LOG_WARNING("Cannot toggle helm: not in world or not connected");
        return;
    }

    owner_.helmVisibleRef() = !owner_.helmVisibleRef();
    auto packet = ShowingHelmPacket::build(owner_.helmVisibleRef());
    owner_.getSocket()->send(packet);
    // ShowHelm (0x0051c0b0) says nothing; this printed "Helm is now
    // visible/hidden."
    // The flag alone changed nothing on screen: it was set, sent to the server
    // and never read. Mark equipment dirty so the helm model and the hair under
    // it are both rebuilt from it.
    owner_.markOnlineEquipmentDirty();
    LOG_INFO("Helm visibility toggled: ", owner_.helmVisibleRef());
}

void SocialHandler::toggleCloak() {
    if (!owner_.isInWorld()) {
        LOG_WARNING("Cannot toggle cloak: not in world or not connected");
        return;
    }

    owner_.cloakVisibleRef() = !owner_.cloakVisibleRef();
    auto packet = ShowingCloakPacket::build(owner_.cloakVisibleRef());
    owner_.getSocket()->send(packet);
    // ShowCloak (0x0051c100) likewise; this printed "Cloak is now
    // visible/hidden." And as the helm's, the model at once (0x006e0ef0 ->
    // 0x004f2880, 0x006dd1b0 -> 0x004ee6d0), before the packet: when the
    // flag comes back it says nothing new.
    owner_.markOnlineEquipmentDirty();
    LOG_INFO("Cloak visibility toggled: ", owner_.cloakVisibleRef());
}

void SocialHandler::setStandState(uint8_t standState) {
    if (!owner_.isInWorld()) {
        LOG_WARNING("Cannot change stand state: not in world or not connected");
        return;
    }

    auto packet = StandStateChangePacket::build(standState);
    owner_.getSocket()->send(packet);
    LOG_INFO("Changed stand state to: ", static_cast<int>(standState));
}

void SocialHandler::sendAlterAppearance(uint32_t hairStyleEntry, uint32_t hairColor,
                                        uint32_t facialHairEntry, uint32_t skinColorEntry) {
    if (!owner_.isInWorld()) return;
    auto pkt = AlterAppearancePacket::build(hairStyleEntry, hairColor,
                                            facialHairEntry, skinColorEntry);
    owner_.getSocket()->send(pkt);
    LOG_INFO("sendAlterAppearance: hairEntry=", hairStyleEntry,
             " color=", hairColor, " facialEntry=", facialHairEntry,
             " skinEntry=", skinColorEntry);
}

void SocialHandler::deleteGmTicket() {
    if (!owner_.isInWorld()) return;
    // 0x005acc60: only for an open ticket with no GM response yet; the
    // ticket goes when SMSG_GMTICKET_DELETETICKET says so (0x218, 9).
    if (owner_.gmTicketId() == 0 || owner_.gmResponseId() != 0) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_GMTICKET_DELETETICKET));
    owner_.getSocket()->send(pkt);
    LOG_INFO("Deleting GM ticket");
}

void SocialHandler::setGroupAssistant(uint64_t guid, bool apply) {
    if (owner_.getState() != WorldState::IN_WORLD || !owner_.getSocket()) return;
    if (guid == 0) return;
    network::Packet packet(wireOpcode(Opcode::CMSG_GROUP_ASSISTANT_LEADER));
    packet.writeUInt64(guid);
    packet.writeUInt8(apply ? 1 : 0);
    owner_.getSocket()->send(packet);
}

void SocialHandler::requestContactList() {
    if (!owner_.isInWorld() || !owner_.getSocket()) return;
    // Each call sends (0x006b44f0, no throttle): FriendsFrame_Update calls it
    // when the friends tab is drawn, not on FRIENDLIST_UPDATE, so no answer
    // asks again.
    // Two names for one request. Vanilla calls it CMSG_FRIEND_LIST and sends
    // it empty; TBC renamed it CMSG_CONTACT_LIST and gave it a flags word.
    // Checked against the opcode maps: classic names only the first, TBC and
    // WotLK only the second.
    if (isClassicLikeExpansion()) {
        const uint32_t wire = wireOpcode(Opcode::CMSG_FRIEND_LIST);
        if (wire == 0xFFFF) return;
        network::Packet pkt(static_cast<uint16_t>(wire));
        owner_.getSocket()->send(pkt);
        return;
    }
    const uint32_t wire = wireOpcode(Opcode::CMSG_CONTACT_LIST);
    if (wire == 0xFFFF) return;
    network::Packet pkt(static_cast<uint16_t>(wire));
    // Which lists to send back: the friends alone (flags 1, 0x006b44f0). The
    // answer replaces only the lists its mask names (handleContactList), so
    // the ignore and mute lists stay as the login list and the realm's
    // SMSG_FRIEND_STATUS lines left them.
    constexpr uint32_t kSocialFlagFriend = 0x01;
    pkt.writeUInt32(kSocialFlagFriend);
    owner_.getSocket()->send(pkt);
}

void SocialHandler::requestBattlefieldPositions() {
    if (!owner_.isInWorld() || !owner_.getSocket()) return;
    // Only in one. AzerothCore drops the request outright when the player has
    // no battleground, so asking anywhere else is bytes for nothing.
    if (!owner_.isBattlegroundMap(owner_.getCurrentMapId())) return;
    // Once in 5 s (0x0054cf60: 0x00bea5b4 = now + 5000). The interface asks
    // from WorldMapFrame_OnUpdate, so an unthrottled send is one packet per
    // frame for as long as the map is open; this sent one a second, five
    // times the original's rate.
    const auto now = std::chrono::steady_clock::now();
    if (!bg_flag::positionRequestDue(lastBgPositionRequest_, now)) return;
    lastBgPositionRequest_ = now;
    network::Packet pkt(wireOpcode(Opcode::MSG_BATTLEGROUND_PLAYER_POSITIONS));
    owner_.getSocket()->send(pkt);
}

// MSG_GUILD_EVENT_LOG_QUERY: ask, with no payload. The reply is the same
// opcode and is parsed below.
void SocialHandler::requestGuildBankLog(uint8_t tab) {
    if (!owner_.isInWorld() || !owner_.getSocket()) return;
    network::Packet pkt(wireOpcode(Opcode::MSG_GUILD_BANK_LOG_QUERY));
    pkt.writeUInt8(tab);
    owner_.getSocket()->send(pkt);
    LOG_INFO("MSG_GUILD_BANK_LOG_QUERY: tab ", static_cast<int>(tab));
}

// The reply, which shares its opcode with the request.
//
//   uint8 tab
//   uint8 count
//   per entry:
//     int8   type
//     uint64 playerGuid
//     the payload the type calls for - an item and a count, those plus a
//     destination tab for a move, or a sum of money for everything else
//     uint32 secondsAgo
//
// Nothing sent the query, so nothing ever arrived to parse: the guild bank's
// log tab counted zero transactions and drew an empty page over a log the
// server keeps.
void SocialHandler::handleGuildBankLog(network::Packet& packet) {
    if (!packet.hasRemaining(2)) { packet.skipAll(); return; }
    const uint8_t tab = packet.readUInt8();
    const uint8_t count = packet.readUInt8();
    if (tab >= guildBankLogs_.size()) { packet.skipAll(); return; }

    auto& log = guildBankLogs_[tab];
    log.clear();
    log.reserve(count);
    for (uint8_t i = 0; i < count; ++i) {
        if (!packet.hasRemaining(9)) break;
        GuildBankLogEntry e;
        e.type = packet.readUInt8();
        e.playerGuid = packet.readUInt64();
        // 0x005a4800: 4, 5, 6, 8 and 9 are money, in copper; every other
        // type an item and a count, 3 and 7 (moved between tabs) the other
        // tab after them.
        switch (e.type) {
            case 4: case 5: case 6: case 8: case 9:
                if (!packet.hasRemaining(4)) { packet.skipAll(); return; }
                e.count = packet.readUInt32();
                break;
            default:
                if (!packet.hasRemaining(8)) { packet.skipAll(); return; }
                e.itemId = packet.readUInt32();
                e.count  = packet.readUInt32();
                if (e.type == 3 || e.type == 7) {
                    if (!packet.hasRemaining(1)) { packet.skipAll(); return; }
                    e.otherTab = packet.readUInt8();
                }
                break;
        }
        if (!packet.hasRemaining(4)) break;
        e.secondsAgo = packet.readUInt32();
        e.receivedAt = static_cast<int64_t>(std::time(nullptr));
        log.push_back(e);
    }
    packet.skipAll();
    LOG_INFO("MSG_GUILD_BANK_LOG_QUERY reply: tab ", static_cast<int>(tab),
             ", ", log.size(), " entries");

    // Every row's item and player are asked of their caches, and the log is
    // announced once the last answer is in, found or not (0x005a4800 with
    // 0x005a47d0 as the callback); at once when nothing was missing. A log
    // announced before its names read as rows by nobody, and stayed so.
    // A new log takes over from one still waiting.
    const uint32_t generation = ++guildBankLogGeneration_;
    guildBankLogPending_ = 0;
    const auto answered = [this, generation]() {
        if (generation != guildBankLogGeneration_ || guildBankLogPending_ == 0) return;
        guildBankLogPending_ -= 1;
        if (guildBankLogPending_ == 0 && owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("GUILDBANKLOG_UPDATE", {});
    };
    for (size_t row = 0; row < log.size(); ++row) {
        const auto& e = log[row];
        const std::string key = "bank log " + std::to_string(generation) + ":" + std::to_string(row);
        if (e.itemId && !(owner_.getItemInfo(e.itemId) && owner_.getItemInfo(e.itemId)->valid)) {
            guildBankLogPending_ += 1;
            owner_.askItemThen(e.itemId, key, [answered](bool) { answered(); });
        }
        if (e.playerGuid && owner_.lookupName(e.playerGuid).empty()) {
            guildBankLogPending_ += 1;
            owner_.askNameThen(e.playerGuid, key,
                               [answered](bool, const std::string&) { answered(); });
        }
    }
    // At once only while a guild vault is open (0x00c1dc10, its banker);
    // the last answer tells it whatever is open (0x005a47d0).
    const auto* inventory = owner_.getInventoryHandler();
    const bool vaultOpen = inventory && inventory->getGuildBankerGuid() != 0;
    if (guildBankLogPending_ == 0 && vaultOpen && owner_.addonEventCallbackRef()) {
        owner_.addonEventCallbackRef()("GUILDBANKLOG_UPDATE", {});
    }
}

void SocialHandler::requestGuildEventLog() {
    if (!owner_.isInWorld()) return;
    network::Packet pkt(wireOpcode(Opcode::MSG_GUILD_EVENT_LOG_QUERY));
    owner_.getSocket()->send(pkt);
}

// The reply. Two of the five fields are conditional, which is the whole
// difficulty: a reader that always takes the second guid loses eight bytes on
// every join and leave, and those are most of a guild log.
//
// Types, from AzerothCore's GuildEventLogTypes: 1 invite, 2 join, 3 promote,
// 4 demote, 5 remove, 6 leave.
void SocialHandler::handleGuildEventLog(network::Packet& packet) {
    auto rem = [&]() { return packet.getRemainingSize(); };
    if (rem() < 1) return;
    // 0x005ca6a0 keeps at most 100 entries (a larger count reads 100).
    const uint8_t count = std::min<uint8_t>(packet.readUInt8(), 100);
    guildEventLog_.clear();
    guildEventLog_.reserve(count);
    for (uint8_t i = 0; i < count; ++i) {
        if (rem() < 9) break;                 // type + one guid at minimum
        GuildEventLogEntry e;
        e.type = packet.readUInt8();
        e.playerGuid = packet.readUInt64();
        // Everything but join (2) and leave (6) names a second player.
        if (e.type != 2 && e.type != 6) {
            if (rem() < 8) break;
            e.otherGuid = packet.readUInt64();
        }
        // Promote (3) and demote (4) carry the new rank.
        if (e.type == 3 || e.type == 4) {
            if (rem() < 1) break;
            e.newRank = packet.readUInt8();
        }
        if (rem() < 4) break;
        e.secondsAgo = packet.readUInt32();
        guildEventLog_.push_back(e);
    }
    LOG_INFO("Guild event log: ", guildEventLog_.size(), " entries");
    // Each entry's player, and its second where it has one, is asked of the
    // name cache; one not known yet counts, and its answer counts down
    // (0x005ca460). GUILD_EVENT_LOG_UPDATE (0x231) fires at once when every
    // name was known, else when the last answer is in - a log shown before
    // its names read as rows by nobody. A new log drops the old one's waits
    // (0x005ca6a0 unregisters them, 0x0067a3a0).
    const uint32_t generation = ++guildEventLogGeneration_;
    guildEventLogPending_ = 0;
    const auto answered = [this, generation]() {
        if (generation != guildEventLogGeneration_ || guildEventLogPending_ == 0) return;
        guildEventLogPending_ -= 1;
        if (guildEventLogPending_ == 0 && owner_.addonEventCallbackRef())
            owner_.addonEventCallbackRef()("GUILD_EVENT_LOG_UPDATE", {});
    };
    for (size_t row = 0; row < guildEventLog_.size(); ++row) {
        const auto& e = guildEventLog_[row];
        const std::string key = "guild event log " + std::to_string(generation) + ":" + std::to_string(row);
        for (const auto& [guid, which] : {std::pair<uint64_t, const char*>{e.playerGuid, ":a"},
                                          std::pair<uint64_t, const char*>{e.otherGuid, ":b"}}) {
            if (guid == 0 || !owner_.lookupName(guid).empty()) continue;
            guildEventLogPending_ += 1;
            owner_.askNameThen(guid, key + which, [answered](bool, const std::string&) { answered(); });
        }
    }
    if (guildEventLogPending_ == 0 && owner_.addonEventCallbackRef())
        owner_.addonEventCallbackRef()("GUILD_EVENT_LOG_UPDATE", {});
}

// CMSG_GMTICKET_SYSTEMSTATUS: is the ticket queue open at all. The reply,
// SMSG_GMTICKET_SYSTEMSTATUS, was already parsed - asking was the missing half,
// and the help frame asks every time it is shown.
void SocialHandler::requestGmSystemStatus() {
    if (!owner_.isInWorld()) return;
    network::Packet pkt(wireOpcode(Opcode::CMSG_GMTICKET_SYSTEMSTATUS));
    owner_.getSocket()->send(pkt);
}

void SocialHandler::requestGmTicket() {
    if (!owner_.isInWorld()) return;
    // CMSG_GMTICKET_GETTICKET has no payload - server responds with SMSG_GMTICKET_GETTICKET
    network::Packet pkt(wireOpcode(Opcode::CMSG_GMTICKET_GETTICKET));
    owner_.getSocket()->send(pkt);
    LOG_DEBUG("Sent CMSG_GMTICKET_GETTICKET - querying open ticket status");
}

bool SocialHandler::readyCheckRunning() const {
    return readyCheckDeadline_ && std::chrono::steady_clock::now() < *readyCheckDeadline_;
}

uint32_t SocialHandler::readyCheckSecondsLeft() const {
    if (!isInGroup() || !readyCheckRunning()) return 0;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        *readyCheckDeadline_ - std::chrono::steady_clock::now()).count();
    return static_cast<uint32_t>(ms / 1000);
}

const char* SocialHandler::readyCheckStatus(uint64_t guid) const {
    if (guid == 0 || !isInGroup() || !readyCheckRunning()) return nullptr;
    const uint64_t self = owner_.getPlayerGuid();
    const bool inRoster = guid == self ||
        std::any_of(partyData.members.begin(), partyData.members.end(),
                    [guid](const GroupMember& m) { return m.guid == guid; });
    if (groupIsRaid(partyData.groupType)) {
        // A raid's leader or assistants see it (rank > 0), of anyone in the
        // raid; the initiator is ready.
        const bool ranked = partyData.leaderGuid == self || (partyData.flags & 0x01);
        if (!ranked || !inRoster) return nullptr;
        if (guid == readyCheckInitiatorGuid_) return "ready";
    } else {
        // A party's leader alone; one who is not a party member is ready if
        // they started it.
        if (partyData.leaderGuid != self) return nullptr;
        if (guid == self || !inRoster) return guid == readyCheckInitiatorGuid_ ? "ready" : nullptr;
    }
    auto it = readyCheckAnswers_.find(guid);
    if (it == readyCheckAnswers_.end()) return nullptr;
    if (it->second.waiting) return "waiting";
    return it->second.ready ? "ready" : "notready";
}

} // namespace game
} // namespace wowee
